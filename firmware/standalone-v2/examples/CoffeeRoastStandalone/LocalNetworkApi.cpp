#include "LocalNetworkApi.h"
#include "DeviceWebUi.h"
#include "TcpDiagnosticsJson.h"
#include "TcpAdmissionJson.h"
#include "coffeeroast/temperature_correction.hpp"


#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <mbedtls/sha256.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <new>
#include <lwip/sockets.h>

namespace {

// Keep each body inside the target-proven 1 KiB write envelope. UI chunks use
// one short-lived HTTP keep-alive session so loading does not consume one TCP
// PCB per chunk.
constexpr std::size_t kUiChunkBytes = 1'024U;
constexpr std::size_t kUiBootstrapBytes = 1'024U;
constexpr std::size_t kMaximumReliableSingleResponseBytes = 1024U;
constexpr std::size_t kJsonLogFrameLimit = 3U;
constexpr std::size_t kHttpSocketWriteChunkBytes = 256U;
constexpr std::uint32_t kHttpBodyWriteDeadlineMs = 300U;
constexpr std::uint32_t kHttpBodyWritePollMs = 20U;
constexpr std::uint32_t kHttpIdleClientDeadlineMs = 1'000U;
constexpr std::uint32_t kHttpResponseDrainMs = 10U;

enum HttpDiagPhase : std::uint8_t {
  HttpDiagIdle = 0U,
  HttpDiagAccept = 1U,
  HttpDiagParse = 2U,
  HttpDiagHandler = 3U,
  HttpDiagHeaderWrite = 4U,
  HttpDiagBodyWrite = 5U,
  HttpDiagClose = 6U,
  HttpDiagWebSocket = 7U,
};

enum HttpDiagError : std::uint8_t {
  HttpDiagErrorNone = 0U,
  HttpDiagErrorNoData = 1U,
  HttpDiagErrorBadFd = 2U,
  HttpDiagErrorPeerClosed = 3U,
  HttpDiagErrorSend = 4U,
  HttpDiagErrorDeadline = 5U,
  HttpDiagErrorSelect = 6U,
  HttpDiagErrorHeader = 7U,
};

HttpDiagnosticsState* gHttpDiagnostics = nullptr;
bool gHttpWritingHeader = false;

void httpDiagPhase(std::uint8_t phase, std::int32_t fd = -1) {
  if (gHttpDiagnostics == nullptr) return;
  portENTER_CRITICAL(&gHttpDiagnostics->mux);
  gHttpDiagnostics->snapshot.phase = phase;
  gHttpDiagnostics->snapshot.phaseMs = millis();
  gHttpDiagnostics->snapshot.fd = fd;
  portEXIT_CRITICAL(&gHttpDiagnostics->mux);
}

void httpDiagClose(NetworkClient& client, std::uint8_t error = HttpDiagErrorNone) {
  if (gHttpDiagnostics != nullptr) {
    portENTER_CRITICAL(&gHttpDiagnostics->mux);
    gHttpDiagnostics->snapshot.phase = HttpDiagClose;
    gHttpDiagnostics->snapshot.phaseMs = millis();
    gHttpDiagnostics->snapshot.fd = client.fd();
    gHttpDiagnostics->snapshot.lastCloseStartMs = millis();
    if (error != HttpDiagErrorNone) {
      gHttpDiagnostics->snapshot.lastError = error;
      ++gHttpDiagnostics->snapshot.lifecycleReasons[
          static_cast<std::size_t>(coffeeroast::HttpLifecycleReason::WriteFailure)];
    }
    portEXIT_CRITICAL(&gHttpDiagnostics->mux);
  }
  client.stop();
  if (gHttpDiagnostics != nullptr) {
    portENTER_CRITICAL(&gHttpDiagnostics->mux);
    gHttpDiagnostics->snapshot.lastCloseEndMs = millis();
    gHttpDiagnostics->snapshot.fd = -1;
    portEXIT_CRITICAL(&gHttpDiagnostics->mux);
  }
}


bool writeHttpBodyWithinDeadline(NetworkClient& client, const std::uint8_t* data,
                                 std::size_t length) {
  if (length == 0U) return true;
  httpDiagPhase(gHttpWritingHeader ? HttpDiagHeaderWrite : HttpDiagBodyWrite, client.fd());
  if (gHttpDiagnostics != nullptr) {
    portENTER_CRITICAL(&gHttpDiagnostics->mux);
    if (gHttpWritingHeader) {
      // Header bytes are accounted by the caller before the bounded write.
    } else {
      gHttpDiagnostics->snapshot.bodyRequestedBytes += static_cast<std::uint32_t>(length);
    }
    portEXIT_CRITICAL(&gHttpDiagnostics->mux);
  }
  if (data == nullptr) {
    httpDiagClose(client, HttpDiagErrorNoData);
    return false;
  }
  const int descriptor = client.fd();
  if (descriptor < 0) {
    httpDiagClose(client, HttpDiagErrorBadFd);
    return false;
  }

  // Do not call NetworkClient::connected() between a manually written header
  // and body. On the target it can report false after the raw nonblocking
  // header send even though the descriptor is still valid, leaving the client
  // waiting forever for the advertised Content-Length.

  const std::uint32_t startedAt = millis();
  std::size_t offset = 0U;
  while (offset < length) {
    // Partial successful writes must not extend the total response deadline.
    if (millis() - startedAt >= kHttpBodyWriteDeadlineMs) {
      httpDiagClose(client, HttpDiagErrorDeadline);
      return false;
    }
    // lwIP may reject one nonblocking write larger than the currently free
    // TCP send window instead of accepting a partial prefix. Keep each syscall
    // below the target-proven response window so headers and bodies both make
    // bounded progress.
    const std::size_t attempt = std::min(kHttpSocketWriteChunkBytes, length - offset);
    // Cork intermediate chunks; the final write releases the coalesced body.
    // Keep nonblocking backpressure and the original absolute deadline.
    const int flags = MSG_DONTWAIT | (offset + attempt < length ? MSG_MORE : 0);
    const ssize_t written = send(descriptor, data + offset, attempt, flags);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      if (gHttpDiagnostics != nullptr) {
        portENTER_CRITICAL(&gHttpDiagnostics->mux);
        if (gHttpWritingHeader) {
          gHttpDiagnostics->snapshot.headerWrittenBytes += static_cast<std::uint32_t>(written);
        } else {
          gHttpDiagnostics->snapshot.bodyWrittenBytes += static_cast<std::uint32_t>(written);
        }
        portEXIT_CRITICAL(&gHttpDiagnostics->mux);
      }
      continue;
    }
    if (written == 0) {
      httpDiagClose(client, HttpDiagErrorPeerClosed);
      return false;
    }

    const int sendError = errno;
    if (sendError != EAGAIN && sendError != EWOULDBLOCK && sendError != EINTR) {
      httpDiagClose(client, HttpDiagErrorSend);
      return false;
    }
    if (millis() - startedAt >= kHttpBodyWriteDeadlineMs) {
      httpDiagClose(client, HttpDiagErrorDeadline);
      return false;
    }

    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(descriptor, &writable);
    struct timeval wait{};
    wait.tv_usec = static_cast<suseconds_t>(kHttpBodyWritePollMs * 1000U);
    const int ready = select(descriptor + 1, nullptr, &writable, nullptr, &wait);
    if (ready < 0 && errno != EINTR) {
      httpDiagClose(client, HttpDiagErrorSelect);
      return false;
    }
  }
  return true;
}

const char* httpReasonPhrase(int statusCode) {
  switch (statusCode) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Content";
    case 423: return "Locked";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 507: return "Insufficient Storage";
    default: return "Response";
  }
}

bool writeHttpHeaderWithinDeadline(NetworkClient& client, int statusCode,
                                    const char* contentType, std::size_t contentLength,
                                    const char* extraHeaders = "",
                                    bool closeConnection = true) {
  char header[512]{};
  const int length = std::snprintf(
      header, sizeof(header),
      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
      "Connection: %s\r\n%s\r\n",
      statusCode, httpReasonPhrase(statusCode), contentType == nullptr ? "text/plain" : contentType,
      static_cast<unsigned int>(contentLength), closeConnection ? "close" : "keep-alive",
      extraHeaders == nullptr ? "" : extraHeaders);
  if (length < 0 || static_cast<std::size_t>(length) >= sizeof(header)) {
    httpDiagClose(client, HttpDiagErrorHeader);
    return false;
  }
  if (gHttpDiagnostics != nullptr) {
    portENTER_CRITICAL(&gHttpDiagnostics->mux);
    gHttpDiagnostics->snapshot.headerRequestedBytes += static_cast<std::uint32_t>(length);
    portEXIT_CRITICAL(&gHttpDiagnostics->mux);
  }
  httpDiagPhase(HttpDiagHeaderWrite, client.fd());
  (void)client.setNoDelay(true);
  gHttpWritingHeader = true;
  const bool sent = writeHttpBodyWithinDeadline(
      client, reinterpret_cast<const std::uint8_t*>(header), static_cast<std::size_t>(length));
  gHttpWritingHeader = false;
  return sent;
}

std::uint32_t sha256Fingerprint(const std::uint8_t* data, std::size_t length) {
  std::array<std::uint8_t, 32> digest{};
  if (data == nullptr || mbedtls_sha256(data, length, digest.data(), 0) != 0) return 0U;
  return (static_cast<std::uint32_t>(digest[0]) << 24U) |
         (static_cast<std::uint32_t>(digest[1]) << 16U) |
         (static_cast<std::uint32_t>(digest[2]) << 8U) |
         static_cast<std::uint32_t>(digest[3]);
}

template <std::size_t Capacity>
class FixedJsonBufferT {
 public:
  FixedJsonBufferT() {
    data_ = static_cast<char*>(heap_caps_malloc(Capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (data_ == nullptr) {
      data_ = static_cast<char*>(heap_caps_malloc(Capacity, MALLOC_CAP_8BIT));
    }
    ok_ = data_ != nullptr;
    if (ok_) data_[0] = '\0';
  }

  ~FixedJsonBufferT() {
    if (data_ != nullptr) heap_caps_free(data_);
  }

  FixedJsonBufferT(const FixedJsonBufferT&) = delete;
  FixedJsonBufferT& operator=(const FixedJsonBufferT&) = delete;

  void append(const char* text) {
    if (!ok_ || text == nullptr) return;
    const std::size_t length = std::strlen(text);
    if (length >= Capacity - used_) {
      ok_ = false;
      return;
    }
    std::memcpy(data_ + used_, text, length);
    used_ += length;
    data_[used_] = '\0';
  }

  void appendFormat(const char* format, ...) {
    if (!ok_) return;
    va_list arguments;
    va_start(arguments, format);
    const int written = std::vsnprintf(data_ + used_, Capacity - used_, format, arguments);
    va_end(arguments);
    if (written < 0 || static_cast<std::size_t>(written) >= Capacity - used_) {
      ok_ = false;
      return;
    }
    used_ += static_cast<std::size_t>(written);
  }

  void appendString(const char* value) {
    append("\"");
    if (!ok_ || value == nullptr) return;
    for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(value); *cursor != '\0'; ++cursor) {
      if (*cursor == '"') append("\\\"");
      else if (*cursor == '\\') append("\\\\");
      else if (*cursor == '\b') append("\\b");
      else if (*cursor == '\f') append("\\f");
      else if (*cursor == '\n') append("\\n");
      else if (*cursor == '\r') append("\\r");
      else if (*cursor == '\t') append("\\t");
      else if (*cursor < 0x20U) appendFormat("\\u%04x", static_cast<unsigned int>(*cursor));
      else appendFormat("%c", static_cast<char>(*cursor));
    }
    append("\"");
  }

  bool ok() const { return ok_; }
  const char* data() const { return data_; }
  std::size_t size() const { return used_; }
  void clearSensitive() {
    volatile char* bytes = data_;
    if (bytes != nullptr) {
      for (std::size_t index = 0U; index < Capacity; ++index) bytes[index] = '\0';
    }
    used_ = 0U;
    ok_ = false;
  }

 private:
  char* data_{nullptr};
  std::size_t used_{0U};
  bool ok_{true};
};

using FixedJsonBuffer = FixedJsonBufferT<2048U>;
using SmallJsonBuffer = FixedJsonBufferT<384U>;

int permille(float percent) {
  const float bounded = std::max(0.0F, std::min(100.0F, percent));
  return static_cast<int>(std::lround(bounded * 10.0F));
}

bool decodeHexNibble(char value, std::uint8_t& decoded) {
  if (value >= '0' && value <= '9') decoded = static_cast<std::uint8_t>(value - '0');
  else if (value >= 'a' && value <= 'f') decoded = static_cast<std::uint8_t>(value - 'a' + 10U);
  else if (value >= 'A' && value <= 'F') decoded = static_cast<std::uint8_t>(value - 'A' + 10U);
  else return false;
  return true;
}

bool parseDecimal(const String& value, std::uint32_t maximum, std::uint32_t& decoded) {
  if (value.isEmpty() || value.length() > 10U) return false;
  std::uint64_t accumulator = 0U;
  for (std::size_t index = 0U; index < value.length(); ++index) {
    const char character = value[index];
    if (character < '0' || character > '9') return false;
    accumulator = accumulator * 10U + static_cast<std::uint64_t>(character - '0');
    if (accumulator > maximum) return false;
  }
  decoded = static_cast<std::uint32_t>(accumulator);
  return true;
}

bool parseSignedDecimal(const String& value, std::int32_t minimum,
                        std::int32_t maximum, std::int32_t& decoded) {
  if (value.isEmpty() || value.length() > 11U) return false;
  std::size_t index = 0U;
  bool negative = false;
  if (value[0] == '-') { negative = true; index = 1U; }
  else if (value[0] == '+') { index = 1U; }
  if (index == value.length()) return false;
  std::uint64_t magnitude = 0U;
  for (; index < value.length(); ++index) {
    const char character = value[index];
    if (character < '0' || character > '9') return false;
    magnitude = magnitude * 10U + static_cast<std::uint64_t>(character - '0');
    if (magnitude > 2'147'483'648ULL) return false;
  }
  const std::int64_t signedValue = negative
      ? -static_cast<std::int64_t>(magnitude)
      : static_cast<std::int64_t>(magnitude);
  if (signedValue < minimum || signedValue > maximum) return false;
  decoded = static_cast<std::int32_t>(signedValue);
  return true;
}

bool parseSignedDecimal64(const String& value, std::int64_t minimum,
                          std::int64_t maximum, std::int64_t& decoded) {
  if (value.isEmpty() || value.length() > 16U) return false;
  std::size_t index = 0U;
  bool negative = false;
  if (value[0] == '-') { negative = true; index = 1U; }
  else if (value[0] == '+') { index = 1U; }
  if (index == value.length()) return false;
  std::uint64_t magnitude = 0U;
  for (; index < value.length(); ++index) {
    const char character = value[index];
    if (character < '0' || character > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(character - '0');
    if (magnitude > (0x7FFFFFFFFFFFFFFFULL - digit) / 10U) return false;
    magnitude = magnitude * 10U + digit;
  }
  const std::int64_t signedValue = negative
      ? -static_cast<std::int64_t>(magnitude) : static_cast<std::int64_t>(magnitude);
  if (signedValue < minimum || signedValue > maximum) return false;
  decoded = signedValue;
  return true;
}

const char* actionName(coffeeroast::ControlAction action) {
  switch (action) {
    case coffeeroast::ControlAction::Start: return "start";
    case coffeeroast::ControlAction::Pause: return "pause";
    case coffeeroast::ControlAction::Resume: return "resume";
    case coffeeroast::ControlAction::Stop: return "stop";
    case coffeeroast::ControlAction::Acknowledge: return "acknowledge";
  }
  return "unknown";
}

void appendTelemetrySample(FixedJsonBuffer& json, const coffeeroast::TelemetrySample& sample) {
  char runId[17]{};
  if (sample.runId != 0U) snprintf(runId, sizeof(runId), "%016llx", static_cast<unsigned long long>(sample.runId));
  json.appendFormat("{\"seq\":%llu,\"runId\":\"%s\",\"deviceTimeMs\":%lu,\"state\":",
                    static_cast<unsigned long long>(sample.sequence),
                    runId,
                    static_cast<unsigned long>(sample.deviceTimeMs));
  json.appendString(coffeeroast::stateName(sample.state));
  json.append(",\"fault\":");
  json.appendString(coffeeroast::faultName(sample.fault));
  json.appendFormat(",\"elapsedMs\":%lu,\"processElapsedMs\":%lu,\"temperatureC\":",
                    static_cast<unsigned long>(sample.elapsedMs),
                    static_cast<unsigned long>(sample.processElapsedMs));
  if (std::isfinite(sample.temperatureC)) json.appendFormat("%.2f", static_cast<double>(sample.temperatureC));
  else json.append("null");
  json.appendFormat(",\"targetC\":%.2f,\"heaterPermille\":%u,\"heaterOn\":%s,"
                    "\"fanDemandPermille\":%u,\"fanAppliedPermille\":%u,\"sensorOk\":%s}",
                    static_cast<double>(sample.targetC), static_cast<unsigned int>(sample.heaterPermille),
                    sample.heaterOn ? "true" : "false", static_cast<unsigned int>(sample.fanDemandPermille),
                    static_cast<unsigned int>(sample.fanAppliedPermille), sample.sensorOk ? "true" : "false");
}

const char* autoStopModeName(AutoStopMode mode) {
  switch (mode) {
    case AutoStopMode::Time: return "time";
    case AutoStopMode::Temperature: return "temperature";
    case AutoStopMode::Disabled: return "disabled";
  }
  return "disabled";
}

const char* scanIssueName(coffeeroast::RoastLogScanIssue issue) {
  switch (issue) {
    case coffeeroast::RoastLogScanIssue::None: return "none";
    case coffeeroast::RoastLogScanIssue::PartialTail: return "partial-tail";
    case coffeeroast::RoastLogScanIssue::CorruptFrame: return "corrupt-frame";
    case coffeeroast::RoastLogScanIssue::InvariantViolation: return "invariant-violation";
    case coffeeroast::RoastLogScanIssue::UnexpectedAfterFinish: return "unexpected-after-finish";
    case coffeeroast::RoastLogScanIssue::CapacityReached: return "capacity-reached";
  }
  return "unknown";
}

bool parseLogAnalysisRunId(const String& uri, std::uint64_t& runId) {
  constexpr char kPrefix[] = "/api/v1/logs/";
  constexpr char kSuffix[] = "/analysis";
  const std::size_t prefixLength = sizeof(kPrefix) - 1U;
  const std::size_t suffixLength = sizeof(kSuffix) - 1U;
  if (uri.length() != prefixLength + 16U + suffixLength ||
      !uri.startsWith(kPrefix) || !uri.endsWith(kSuffix)) return false;
  runId = 0U;
  for (std::size_t index = prefixLength; index < prefixLength + 16U; ++index) {
    const char character = uri.charAt(index);
    std::uint8_t nibble = 0U;
    if (character >= '0' && character <= '9') {
      nibble = static_cast<std::uint8_t>(character - '0');
    } else if (character >= 'a' && character <= 'f') {
      nibble = static_cast<std::uint8_t>(character - 'a' + 10U);
    } else {
      return false;
    }
    runId = (runId << 4U) | nibble;
  }
  return runId != 0U;
}

void appendRoastLogFrame(FixedJsonBuffer& json, const coffeeroast::RoastLogFrame& frame) {
  json.appendFormat("{\"seq\":%lu,\"type\":", static_cast<unsigned long>(frame.sequence));
  json.appendString(coffeeroast::roastLogRecordTypeName(frame.type));
  json.append(",\"temperatureScale\":");
  json.appendString(frame.temperatureCorrected ? "corrected-v1" : "legacy-raw");
  json.appendFormat(",\"deviceTimeMs\":%lu,\"elapsedMs\":%lu,\"temperatureC\":%.3f,"
                    "\"targetC\":%.3f,\"heaterPermille\":%u,\"fanDemandPermille\":%u,"
                    "\"fanAppliedPermille\":%u,\"heaterOn\":%s,\"sensorOk\":%s,\"state\":",
                    static_cast<unsigned long>(frame.deviceTimeMs),
                    static_cast<unsigned long>(frame.elapsedMs),
                    static_cast<double>(frame.temperatureMilliC) / 1000.0,
                    static_cast<double>(frame.targetMilliC) / 1000.0,
                    static_cast<unsigned int>(frame.heaterPermille),
                    static_cast<unsigned int>(frame.fanDemandPermille),
                    static_cast<unsigned int>(frame.fanAppliedPermille),
                    frame.heaterOn ? "true" : "false", frame.sensorOk ? "true" : "false");
  json.appendString(coffeeroast::stateName(frame.state));
  json.append(",\"fault\":");
  json.appendString(coffeeroast::faultName(frame.fault));
  json.append(",\"endReason\":");
  json.appendString(coffeeroast::roastLogEndReasonName(frame.endReason));
  json.append(",\"recipeId\":");
  json.appendString(frame.recipeId.data());
  json.append("}");
}

}  // namespace

size_t BoundedWebServer::_currentClientWrite(const char* data, size_t length) {
  return writeHttpBodyWithinDeadline(
      _currentClient, reinterpret_cast<const std::uint8_t*>(data), length) ? length : 0U;
}

size_t BoundedWebServer::_currentClientWrite_P(PGM_P data, size_t length) {
  return writeHttpBodyWithinDeadline(
      _currentClient, reinterpret_cast<const std::uint8_t*>(data), length) ? length : 0U;
}

bool BoundedWebServer::canPreserveCurrentClient() const {
  // Admission is absolute from accept, not extended by each successful chunk.
  // A response already in progress retains the existing bounded write budget.
  return currentClientRequests_ < kKeepAliveMaxRequests &&
         static_cast<std::uint32_t>(millis() - currentClientAcceptedMs_) <
             kKeepAliveBudgetMs;
}

void BoundedWebServer::closeSlot(std::size_t index, coffeeroast::HttpLifecycleReason reason) {
  auto& slot = pending_[index];
  if (!slot.occupied) return;
  if (diagnostics_ != nullptr) {
    portENTER_CRITICAL(&diagnostics_->mux);
    ++diagnostics_->snapshot.lifecycleReasons[static_cast<std::size_t>(reason)];
    portEXIT_CRITICAL(&diagnostics_->mux);
  }
  httpDiagClose(slot.client);
  slot.client = NetworkClient();
  slot.header.reset();
  slot.occupied = false;
  slot.ready = false;
  slot.requests = 0U;
  slot.acceptedMs = 0U;
}

void BoundedWebServer::close() {
  for (std::size_t i = 0U; i < pending_.size(); ++i)
    closeSlot(i, coffeeroast::HttpLifecycleReason::ServerStop);
  _currentClient = NetworkClient();
  _currentStatus = HC_NONE;
  _currentUpload.reset();
  _currentRaw.reset();
  preserveCurrentClient_ = false;
  currentClientRequests_ = 0U;
  currentClientAcceptedMs_ = 0U;
  nextClient_ = 0U;
  WebServer::close();
}

void BoundedWebServer::handleClient() {
  using Reason = coffeeroast::HttpLifecycleReason;
  using HeaderResult = coffeeroast::HttpHeaderAdmission::Result;
  constexpr std::uint32_t kRequestDeadlineMs = 350U;
  constexpr std::size_t kReadBudgetPerClient = 1024U;

  // Expire before admitting new work. Time is absolute from accept (including
  // idle time), not renewed by arriving bytes or a retained chunk response.
  for (std::size_t i = 0U; i < pending_.size(); ++i) {
    auto& slot = pending_[i];
    if (!slot.occupied) continue;
    if (slot.client.fd() < 0) {
      closeSlot(i, Reason::PeerClosed);
    } else if ((!slot.ready || slot.requests != 0U) &&
               static_cast<std::uint32_t>(millis() - slot.acceptedMs) >=
               (slot.requests ? kKeepAliveBudgetMs : kRequestDeadlineMs)) {
      closeSlot(i, slot.requests || slot.header.size() == 0U ?
                   Reason::IdleExpiry : Reason::HeaderTimeout);
    }
  }

  // At most one accept per worker iteration; no polling loop, no new socket
  // limits. A parked incomplete header cannot monopolize the sole parser.
  for (auto& slot : pending_) {
    if (slot.occupied) continue;
    httpDiagPhase(HttpDiagAccept);
    slot.client = _server.accept();
    if (slot.client.fd() < 0) break;
    slot.acceptedMs = millis();
    slot.occupied = true;
    if (diagnostics_ != nullptr) {
      portENTER_CRITICAL(&diagnostics_->mux);
      ++diagnostics_->snapshot.acceptedRequests;
      ++diagnostics_->snapshot.lifecycleReasons[static_cast<std::size_t>(Reason::Accept)];
      portEXIT_CRITICAL(&diagnostics_->mux);
    }
    break;
  }

  for (std::size_t i = 0U; i < pending_.size(); ++i) {
    auto& slot = pending_[i];
    if (!slot.occupied || slot.ready) continue;
    for (std::size_t bytes = 0U; bytes < kReadBudgetPerClient; ++bytes) {
      if (static_cast<std::uint32_t>(millis() - slot.acceptedMs) >=
          (slot.requests ? kKeepAliveBudgetMs : kRequestDeadlineMs)) {
        closeSlot(i, Reason::HeaderTimeout);
        break;
      }
      if (slot.client.available() <= 0) break;
      const int byte = slot.client.read();
      if (byte < 0) { closeSlot(i, Reason::PeerClosed); break; }
      const auto result = slot.header.append(byte);
      if (result == HeaderResult::Ready) {
        if (static_cast<std::uint32_t>(millis() - slot.acceptedMs) >=
            (slot.requests ? kKeepAliveBudgetMs : kRequestDeadlineMs))
          closeSlot(i, Reason::HeaderTimeout);
        else
          slot.ready = true;
        break;
      }
      if (result != HeaderResult::Pending) {
        closeSlot(i, result == HeaderResult::Oversize ? Reason::HeaderOversize : Reason::MalformedHeader);
        break;
      }
    }
  }

  // Round robin, at most one synchronous parser/body/handler per iteration.
  // Never key stored headers by fd: slot ownership holds the NetworkClient
  // shared socket generation, and every release wipes all framing state.
  for (std::size_t count = 0U; count < pending_.size(); ++count) {
    const std::size_t index = (nextClient_ + count) % pending_.size();
    auto& slot = pending_[index];
    if (!slot.occupied || !slot.ready) continue;
    if (slot.client.fd() < 0) { closeSlot(index, Reason::PeerClosed); continue; }
    // A first header completed in time may wait behind a streaming upload;
    // don't turn the header deadline into a body/queue deadline. Retained
    // connections still obey their absolute 250ms tenure.
    if (slot.requests != 0U &&
        static_cast<std::uint32_t>(millis() - slot.acceptedMs) >= kKeepAliveBudgetMs) {
      closeSlot(index, Reason::IdleExpiry);
      continue;
    }
    nextClient_ = (index + 1U) % pending_.size();
    _currentClient = slot.client;
    _currentStatus = HC_WAIT_READ;
    currentClientAcceptedMs_ = slot.acceptedMs;
    currentClientRequests_ = slot.requests;
    preserveCurrentClient_ = false;
    _currentClient.setTimeout(kRequestDeadlineMs);
    coffeeroast::HttpHeaderReplayClient parserClient(_currentClient, slot.header);
    parserClient.setTimeout(kRequestDeadlineMs);
    httpDiagPhase(HttpDiagParse, _currentClient.fd());
    const bool parsed = _parseRequest(parserClient);
    slot.header.reset();
    slot.ready = false;
    if (parsed) {
      ++currentClientRequests_;
      slot.requests = currentClientRequests_;
      _contentLength = CONTENT_LENGTH_NOT_SET;
      _responseCode = 0;
      _clearResponseHeaders();
      httpDiagPhase(HttpDiagHandler, _currentClient.fd());
      if (_chain) {
        _chain->runChain(*this, [this]() { return _handleRequest(); });
      } else {
        _handleRequest();
      }
    }
    if (!parsed || !preserveCurrentClient_ || !canPreserveCurrentClient() || _currentClient.fd() < 0)
      closeSlot(index, parsed ? Reason::NormalCompletion : Reason::ParserFailure);
    _currentClient = NetworkClient();
    _currentStatus = HC_NONE;
    _currentUpload.reset();
    _currentRaw.reset();
    preserveCurrentClient_ = false;
    return;
  }
}

LocalNetworkApi::LocalNetworkApi(const LocalNetworkApiConfig& config,
                                 RoastLogStore& roastLogStore,
                                 RecipeStore& recipeStore,
                                 NetworkControlHandler controlHandler,
                                 PairingExchangeHandler pairingExchangeHandler,
                                 AutoEnrollIssueHandler autoEnrollIssueHandler,
                                 AutoEnrollAuthenticateHandler autoEnrollAuthenticateHandler,
                                 RecipeMutationHandler recipeMutationHandler,
                                 RecoveryWifiHandler recoveryWifiHandler,
                                 RecoveryWifiScanHandler recoveryWifiScanHandler,
                                 CalibrationHandler calibrationHandler,
                                 OtaLifecycleHandler otaLifecycleHandler,
                                 MqttConfigHandler mqttConfigHandler,
                                 AutoStopHandler autoStopHandler)
    : config_(config), roastLogStore_(roastLogStore), recipeStore_(recipeStore),
      controlHandler_(controlHandler), pairingExchangeHandler_(pairingExchangeHandler),
      autoEnrollIssueHandler_(autoEnrollIssueHandler),
      autoEnrollAuthenticateHandler_(autoEnrollAuthenticateHandler),
      recipeMutationHandler_(recipeMutationHandler), recoveryWifiHandler_(recoveryWifiHandler),
      recoveryWifiScanHandler_(recoveryWifiScanHandler),
      calibrationHandler_(calibrationHandler), otaLifecycleHandler_(otaLifecycleHandler),
      mqttConfigHandler_(mqttConfigHandler), autoStopHandler_(autoStopHandler) {
  gHttpDiagnostics = &httpDiagnostics_;
  server_.setDiagnostics(&httpDiagnostics_);
}

LocalNetworkApi::~LocalNetworkApi() {
  if (httpResponseSnapshot_ != nullptr) {
    heap_caps_free(httpResponseSnapshot_);
  }
  if (recipeResponseSummaries_ != nullptr) {
    heap_caps_free(recipeResponseSummaries_);
  }
  if (recipeResponse_ != nullptr) {
    heap_caps_free(recipeResponse_);
  }
  if (recipeResponseBuffer_ != nullptr) {
    heap_caps_free(recipeResponseBuffer_);
  }
  if (recipeUploadBuffer_ != nullptr) {
    heap_caps_free(recipeUploadBuffer_);
  }
  if (logResponseFrames_ != nullptr) {
    heap_caps_free(logResponseFrames_);
  }
  if (logResponseBytes_ != nullptr) {
    heap_caps_free(logResponseBytes_);
  }
  if (recipeCurveResponse_ != nullptr) {
    heap_caps_free(recipeCurveResponse_);
  }
}

bool LocalNetworkApi::initializeHttpScratch() {
  if (httpScratchReady_) return true;
  auto allocate = [](std::size_t size) -> void* {
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  };
  httpResponseSnapshot_ = static_cast<decltype(httpResponseSnapshot_)>(
      allocate(sizeof(*httpResponseSnapshot_)));
  recipeResponseSummaries_ = static_cast<decltype(recipeResponseSummaries_)>(
      allocate(sizeof(*recipeResponseSummaries_)));
  recipeResponse_ = static_cast<decltype(recipeResponse_)>(
      allocate(sizeof(*recipeResponse_)));
  recipeResponseBuffer_ = static_cast<decltype(recipeResponseBuffer_)>(
      allocate(sizeof(*recipeResponseBuffer_)));
  recipeUploadBuffer_ = static_cast<decltype(recipeUploadBuffer_)>(
      allocate(sizeof(*recipeUploadBuffer_)));
  logResponseFrames_ = static_cast<decltype(logResponseFrames_)>(
      allocate(sizeof(*logResponseFrames_)));
  logResponseBytes_ = static_cast<decltype(logResponseBytes_)>(
      allocate(sizeof(*logResponseBytes_)));
  recipeCurveResponse_ = static_cast<decltype(recipeCurveResponse_)>(
      allocate(sizeof(*recipeCurveResponse_)));
  if (httpResponseSnapshot_ == nullptr || recipeResponseSummaries_ == nullptr ||
      recipeResponse_ == nullptr || recipeResponseBuffer_ == nullptr ||
      recipeUploadBuffer_ == nullptr || logResponseFrames_ == nullptr ||
      logResponseBytes_ == nullptr || recipeCurveResponse_ == nullptr) {
    heap_caps_free(httpResponseSnapshot_);
    heap_caps_free(recipeResponseSummaries_);
    heap_caps_free(recipeResponse_);
    heap_caps_free(recipeResponseBuffer_);
    heap_caps_free(recipeUploadBuffer_);
    heap_caps_free(logResponseFrames_);
    heap_caps_free(logResponseBytes_);
    heap_caps_free(recipeCurveResponse_);
    httpResponseSnapshot_ = nullptr;
    recipeResponseSummaries_ = nullptr;
    recipeResponse_ = nullptr;
    recipeResponseBuffer_ = nullptr;
    recipeUploadBuffer_ = nullptr;
    logResponseFrames_ = nullptr;
    logResponseBytes_ = nullptr;
    recipeCurveResponse_ = nullptr;
    httpScratchReady_ = false;
    return false;
  }
  new (httpResponseSnapshot_) Snapshot{};
  new (recipeResponseSummaries_)
      std::array<StoredRecipeSummary, kMaximumStoredRecipes>{};
  new (recipeResponse_) coffeeroast::Recipe{};
  new (recipeResponseBuffer_)
      std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>{};
  new (recipeUploadBuffer_)
      std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>{};
  new (logResponseFrames_) std::array<coffeeroast::RoastLogFrame, RoastLogStore::kExportFrameLimit>{};
  new (logResponseBytes_) std::array<std::uint8_t,
      RoastLogStore::kExportFrameLimit * coffeeroast::kRoastLogFrameSize>{};
  new (recipeCurveResponse_) std::array<char, 4096U>{};
  httpScratchReady_ = true;
  return true;
}

void LocalNetworkApi::initialize() {
  (void)otaInstaller_.initializeVerifier();
  // Allocate all long-lived HTTP scratch before creating the HTTP task. A
  // failure leaves the network service stopped rather than consuming scarce
  // internal RAM or dereferencing a partial buffer set.
  if (!initializeHttpScratch()) return;
  webSocketServer_.onEvent([this](std::uint8_t client, WStype_t type, std::uint8_t* payload,
                                  std::size_t length) {
    handleWebSocketEvent(client, type, payload, length);
  });
  webSocketServer_.enableHeartbeat(10'000U, 2'000U, 2U);
  configureRoutes();
  ensureHttpTask();
}

bool LocalNetworkApi::running() const {
  portENTER_CRITICAL(&lifecycleMux_);
  const bool value = running_;
  portEXIT_CRITICAL(&lifecycleMux_);
  return value;
}

bool LocalNetworkApi::mdnsRunning() const {
  portENTER_CRITICAL(&lifecycleMux_);
  const bool value = mdnsRunning_;
  portEXIT_CRITICAL(&lifecycleMux_);
  return value;
}

HttpDiagnosticsSnapshot LocalNetworkApi::httpDiagnostics() const {
  HttpDiagnosticsSnapshot copy{};
  portENTER_CRITICAL(&httpDiagnostics_.mux);
  copy = httpDiagnostics_.snapshot;
  portEXIT_CRITICAL(&httpDiagnostics_.mux);
  return copy;
}

void LocalNetworkApi::updateSnapshot(
    const coffeeroast::StandaloneController& controller,
    const coffeeroast::OutputSnapshot& liveOutput, const char* outputOwner,
    float fanAppliedPercent,
    const coffeeroast::PairingClientRegistry& pairingClients, const char* activeRecipeId) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.output = liveOutput;
  snapshot_.outputOwner = outputOwner;
  snapshot_.fanAppliedPercent = fanAppliedPercent;
  snapshot_.hasRecipe = controller.hasRecipe();
  snapshot_.recipeRevision = controller.recipeRevision();
  snapshot_.recipePointCount = controller.recipePointCount();
  snapshot_.recipeDurationMs = controller.activeRecipeDurationMs();
  snapshot_.activeRecipeId.fill('\0');
  if (activeRecipeId != nullptr) {
    std::strncpy(snapshot_.activeRecipeId.data(), activeRecipeId,
                 snapshot_.activeRecipeId.size() - 1U);
  }
  snapshot_.pairingClients = pairingClients;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateActiveRunContext(
    const coffeeroast::ActiveRunContext* context) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.activeRunId = context == nullptr ? 0U : context->runId;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateBatchMass(std::uint16_t massG, float fanPercent) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.activeBatchMassG = massG;
  snapshot_.activeBatchFanPercent = fanPercent;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateRecoveryAp(
    bool active, bool automatic, const char* ssid,
    const std::array<std::uint8_t, 32>& codeDigest) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.recoveryApActive = active;
  snapshot_.recoveryApAutomatic = active && automatic;
  snapshot_.recoveryApSsid.fill('\0');
  if (active && ssid != nullptr) {
    std::strncpy(snapshot_.recoveryApSsid.data(), ssid,
                 snapshot_.recoveryApSsid.size() - 1U);
    snapshot_.recoveryCodeDigest = codeDigest;
  } else {
    snapshot_.recoveryCodeDigest.fill(0U);
  }
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateRecoveryWifiScan(
    bool pending, bool valid,
    const std::array<RecoveryWifiNetwork, kMaximumRecoveryWifiNetworks>& networks,
    std::size_t count) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.recoveryWifiScanPending = pending;
  snapshot_.recoveryWifiScanValid = valid;
  snapshot_.recoveryWifiNetworkCount = std::min(count, networks.size());
  snapshot_.recoveryWifiNetworks = networks;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateCalibration(
    const coffeeroast::CalibrationRunner& calibration,
    const coffeeroast::BatchFanCalibration& storedFan,
    const coffeeroast::CalibrationReport& storedReport,
    coffeeroast::FanControlMode fanControlMode,
    bool persistencePending, bool persistenceFailed,
    bool fanPreviewActive, float fanPreviewTargetPercent) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.calibrationPhase = calibration.phase();
  snapshot_.calibrationError = calibration.error();
  snapshot_.calibrationMode = calibration.mode();
  snapshot_.calibrationSampleCount = calibration.sampleCount();
  snapshot_.calibrationReport = calibration.report();
  snapshot_.heatingDurationMs = calibration.heatingDurationMs();
  snapshot_.heatingRemainingMs = calibration.heatingRemainingMs(millis());
  snapshot_.calibrationRequiresCooling = calibration.requiresCooling();
  snapshot_.storedBatchFanCalibration = storedFan;
  snapshot_.storedCalibrationReport = storedReport;
  snapshot_.fanControlMode = fanControlMode;
  snapshot_.calibrationPersistencePending = persistencePending;
  snapshot_.calibrationPersistenceFailed = persistenceFailed;
  snapshot_.fanPreviewActive = fanPreviewActive;
  snapshot_.fanPreviewTargetPercent = fanPreviewTargetPercent;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateProfileCalibration(
    const coffeeroast::ProfileCalibrationSession& session,
    const coffeeroast::PidAnalysisReport& report,
    std::uint32_t reportId, std::uint32_t pidVersion,
    bool previousPidAvailable) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.profileCalibrationSession = session;
  snapshot_.profileCalibrationReport = report;
  snapshot_.profileCalibrationReportId = reportId;
  snapshot_.pidVersion = pidVersion;
  snapshot_.previousPidAvailable = previousPidAvailable;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateMqttStatus(const coffeeroast::MqttConfig& config,
                                       bool bridgeEnabled, bool connected,
                                       bool persistencePending) {
  portENTER_CRITICAL(&snapshotMux_);
  mqttConfig_ = config;
  mqttBridgeEnabled_ = bridgeEnabled;
  mqttConnected_ = connected;
  mqttPersistencePending_ = persistencePending;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateOtaBootValidation(bool pending) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.otaBootValidationPending = pending;
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateFanLimit(const FanLimitApiState& state, float requested,
                                      float demand, float factor, const char* source) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.fanLimit = state;
  snapshot_.fanRequestedPercent = requested;
  snapshot_.fanEffectivePercent = demand;
  snapshot_.fanRecipeFactor = factor;
  snapshot_.fanSource = source; // only static string literals from the control owner
  portEXIT_CRITICAL(&snapshotMux_);
}

void LocalNetworkApi::updateResetDiagnostics(const ResetDiagnosticsReport& report) {
  portENTER_CRITICAL(&snapshotMux_);
  resetDiagnostics_ = report;
  portEXIT_CRITICAL(&snapshotMux_);
}

LocalNetworkApi::Snapshot LocalNetworkApi::snapshotCopy() {
  Snapshot copy{};
  portENTER_CRITICAL(&snapshotMux_);
  copy = snapshot_;
  portEXIT_CRITICAL(&snapshotMux_);
  return copy;
}

LocalNetworkApi::Snapshot& LocalNetworkApi::snapshotCopyForHttp() {
  portENTER_CRITICAL(&snapshotMux_);
  *httpResponseSnapshot_ = snapshot_;
  portEXIT_CRITICAL(&snapshotMux_);
  return *httpResponseSnapshot_;
}

coffeeroast::RoastState LocalNetworkApi::outputStateCopy() {
  portENTER_CRITICAL(&snapshotMux_);
  const auto state = snapshot_.output.state;
  portEXIT_CRITICAL(&snapshotMux_);
  return state;
}

void LocalNetworkApi::configureRoutes() {
  if (routesConfigured_) return;
  server_.on("/", HTTP_GET, [this]() { sendWebUi(); });
  server_.on("/index.html", HTTP_GET, [this]() { sendWebUi(); });
  server_.on("/api/v1/ui-chunk", HTTP_GET, [this]() { sendWebUiChunk(); });
  server_.on("/api/v1/device", HTTP_GET, [this]() { sendDevice(); });
  server_.on("/api/v1/state", HTTP_GET, [this]() { sendState(); });
  server_.on("/api/v1/fan/limit", HTTP_GET, [this]() { sendFanLimit(); });
  server_.on("/api/v1/fan/limit", HTTP_POST, [this]() { handleFanLimit(); });
  server_.on("/api/v1/fan/normal-cooling", HTTP_GET, [this]() { sendNormalCoolingFan(); });
  server_.on("/api/v1/fan/normal-cooling", HTTP_PUT, [this]() { handleNormalCoolingFan(); });
  server_.on("/api/v1/telemetry", HTTP_GET, [this]() { sendTelemetry(); });
  server_.on("/api/v1/recipes", HTTP_GET, [this]() { sendRecipes(); });
  server_.on("/api/v1/recipe", HTTP_GET, [this]() { sendRecipe(); });
  server_.on("/api/v1/recipe/curve", HTTP_GET, [this]() { sendRecipeCurve(); });
  server_.on("/api/v1/logs", HTTP_GET, [this]() { sendLogs(); });
  server_.on("/api/v1/auth/check", HTTP_GET, [this]() { sendAuthCheck(); });
  server_.on("/api/v1/sensor/config", HTTP_GET, [this]() { sendCalibrationStatus(); });
  server_.on("/api/v1/sensor/config", HTTP_PUT, [this]() { sendCalibrationAction(CalibrationApiAction::TemperatureSave); });
  server_.on("/api/v1/calibration", HTTP_GET, [this]() { sendCalibrationStatus(); });
  server_.on("/api/v1/machine-calibration", HTTP_GET,
             [this]() { sendCalibrationStatus(); });
  server_.on("/api/v1/output-test", HTTP_GET, [this]() { sendCalibrationStatus(); });
  server_.on("/api/v1/ota", HTTP_GET, [this]() { sendOtaStatus(); });
  server_.on("/api/v1/diagnostics/tcp", HTTP_GET, [this]() {
    const auto sample = copyTcpDiagnostics();
    char body[1024]{};
    const int length = formatTcpDiagnosticsJson(sample, millis(), body, sizeof(body));
    if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(body)) {
      sendJson(500, "{\"error\":\"diagnostics_response_overflow\"}");
    } else {
      sendJson(200, body);
    }
  });
  server_.on("/api/v1/diagnostics/tcp-admission", HTTP_GET, [this]() {
    const auto sample = copyTcpAdmission();
    char body[1024]{};
    const int length = formatTcpAdmissionJson(sample, millis(), body, sizeof(body));
    if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(body)) {
      sendJson(500, "{\"error\":\"diagnostics_response_overflow\"}");
    } else {
      sendJson(200, body);
    }
  });
  server_.on("/api/v1/diagnostics/reset", HTTP_GET, [this]() {
    ResetDiagnosticsReport report{};
    portENTER_CRITICAL(&snapshotMux_);
    report = resetDiagnostics_;
    portEXIT_CRITICAL(&snapshotMux_);
    char body[768]{};
    const int length = std::snprintf(
        body, sizeof(body),
        "{\"schemaVersion\":%u,\"eventId\":\"%s\",\"deviceId\":\"%s\","
        "\"firmware\":\"%s\",\"resetReason\":\"%s\",\"resetCode\":%lu,"
        "\"uptimeMs\":%lu,\"watchdogLoopPhase\":%lu,\"previousUptimeMs\":%lu,"
        "\"previousContextValid\":%s,\"uploadEnabled\":%s,\"uploadAttempted\":%s,"
        "\"uploadAccepted\":%s,\"lastHttpStatus\":%u,\"uploadAttempts\":%u,"
        "\"failureStage\":%u,\"failureCode\":%ld,\"tlsLastError\":%ld}",
        static_cast<unsigned int>(report.schemaVersion), report.eventId.data(),
        report.deviceId.data(), report.firmware.data(), report.resetReason.data(),
        static_cast<unsigned long>(report.resetCode), static_cast<unsigned long>(report.uptimeMs),
        static_cast<unsigned long>(report.watchdogLoopPhase),
        static_cast<unsigned long>(report.previousUptimeMs),
        report.previousContextValid ? "true" : "false",
        report.uploadEnabled ? "true" : "false", report.uploadAttempted ? "true" : "false",
        report.uploadAccepted ? "true" : "false", static_cast<unsigned int>(report.lastHttpStatus),
        static_cast<unsigned int>(report.uploadAttempts),
        static_cast<unsigned int>(report.failureStage), static_cast<long>(report.failureCode),
        static_cast<long>(report.tlsLastError));
    if (length < 0 || static_cast<std::size_t>(length) >= sizeof(body)) {
      sendJson(500, "{\"error\":\"diagnostics_response_overflow\"}");
    } else {
      sendJson(200, body);
    }
  });
  server_.on("/api/v1/mqtt", HTTP_GET, [this]() { sendMqttStatus(); });
  server_.on("/api/v1/mqtt", HTTP_PUT, [this]() { handleMqttConfig(); });
  server_.on("/api/v1/auto-stop", HTTP_GET, [this]() { sendAutoStop(); });
  server_.on("/api/v1/auto-stop", HTTP_PUT, [this]() { handleAutoStop(); });
  server_.on("/api/v1/auth/exchange", HTTP_POST, [this]() { sendPairingExchange(); });
  server_.on("/api/v1/auth/enroll", HTTP_POST, [this]() { sendAutoEnroll(); });
  server_.on("/api/v1/recovery/wifi", HTTP_POST, [this]() { sendRecoveryWifi(); });
  server_.on("/api/v1/wifi", HTTP_POST, [this]() { sendRecoveryWifi(); });
  server_.on("/api/v1/wifi", HTTP_DELETE, [this]() { forgetRecoveryWifi(); });
  server_.on("/api/v1/wifi/scan", HTTP_GET, [this]() { sendRecoveryWifiScan(); });
  server_.on("/api/v1/wifi/scan", HTTP_POST, [this]() { startRecoveryWifiScan(); });
  server_.on("/generate_204", HTTP_GET, [this]() { sendWebUi(); });
  server_.on("/hotspot-detect.html", HTTP_GET, [this]() { sendWebUi(); });
  server_.on("/connecttest.txt", HTTP_GET, [this]() { sendWebUi(); });
  server_.on("/ncsi.txt", HTTP_GET, [this]() { sendWebUi(); });

  server_.on("/api/v1/recipe", HTTP_POST, [this]() { sendRecipeUpload(); },
             [this]() { receiveRecipeUpload(); });
  server_.on("/api/v1/ota", HTTP_POST, [this]() { sendOtaUpload(); },
             [this]() { receiveOtaUpload(); });
  server_.on("/api/v1/recipe", HTTP_DELETE, [this]() { sendRecipeDelete(); });
  server_.on("/api/v1/recipe/activate", HTTP_POST, [this]() { sendRecipeActivate(); });
  server_.on("/api/v1/control/lease", HTTP_POST, [this]() { sendLeaseAcquire(); });
  server_.on("/api/v1/control/lease", HTTP_DELETE, [this]() { sendLeaseRelease(); });
  server_.on("/api/v1/control/lease/heartbeat", HTTP_POST, [this]() { sendLeaseHeartbeat(); });
  server_.on("/api/v1/control/start", HTTP_POST,
             [this]() { sendControl(coffeeroast::ControlAction::Start); });
  server_.on("/api/v1/control/pause", HTTP_POST,
             [this]() { sendControl(coffeeroast::ControlAction::Pause); });
  server_.on("/api/v1/control/resume", HTTP_POST,
             [this]() { sendControl(coffeeroast::ControlAction::Resume); });
  server_.on("/api/v1/control/stop", HTTP_POST,
             [this]() { sendControl(coffeeroast::ControlAction::Stop); });
  server_.on("/api/v1/control/ack-failsafe", HTTP_POST,
              [this]() { sendControl(coffeeroast::ControlAction::Acknowledge); });
  server_.on("/api/v1/control/batch", HTTP_PUT,
             [this]() { sendCalibrationAction(CalibrationApiAction::SetBatchMass); });
  server_.on("/api/v1/calibration/start", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Start); });
  server_.on("/api/v1/calibration/supervise", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Supervise); });
  server_.on("/api/v1/calibration/abort", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Abort); });
  server_.on("/api/v1/calibration/config", HTTP_PUT,
             [this]() { sendCalibrationAction(CalibrationApiAction::Save); });
  server_.on("/api/v1/calibration/fan-preview/start", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewStart); });
  server_.on("/api/v1/calibration/fan-preview", HTTP_PUT,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewUpdate); });
  server_.on("/api/v1/calibration/fan-preview/stop", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewStop); });
  server_.on("/api/v1/machine-calibration/start", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Start); });
  server_.on("/api/v1/machine-calibration/supervise", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Supervise); });
  server_.on("/api/v1/machine-calibration/abort", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Abort); });
  server_.on("/api/v1/machine-calibration/fan", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::FanSettingsSave); });
  server_.on("/api/v1/machine-calibration/config", HTTP_PUT,
             [this]() { sendCalibrationAction(CalibrationApiAction::Save); });
  server_.on("/api/v1/machine-calibration/apply-proposal", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::ApplyProposal); });
  server_.on("/api/v1/machine-calibration/restore-previous", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::RestorePrevious); });
  server_.on("/api/v1/output-test/fan-preview/start", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewStart); });
  server_.on("/api/v1/output-test/fan-preview", HTTP_PUT,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewUpdate); });
  server_.on("/api/v1/output-test/fan-preview/stop", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::PreviewStop); });
  server_.on("/api/v1/output-test/start", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Start); });
  server_.on("/api/v1/output-test/supervise", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Supervise); });
  server_.on("/api/v1/output-test/abort", HTTP_POST,
             [this]() { sendCalibrationAction(CalibrationApiAction::Abort); });
  server_.onNotFound([this]() {
    const String uri = server_.uri();
    const bool logAnalysis = uri.startsWith("/api/v1/logs/") &&
        uri.endsWith("/analysis");
    if (logAnalysis && server_.method() == HTTP_GET) {
      sendLogAnalysisStatus();
    } else if (logAnalysis && server_.method() == HTTP_POST) {
      sendCalibrationAction(CalibrationApiAction::AnalyzeLog);
    } else if (server_.method() == HTTP_GET && uri.startsWith("/api/v1/logs/")) {
      sendLogFrames();
    } else if (uri.startsWith("/api/v1/") && server_.method() != HTTP_GET) {
      sendAuthenticatedButLocked();
    } else if (server_.method() == HTTP_GET && recoveryApAvailable()) {
      sendWebUi();
    } else {
      sendNotFound();
    }
  });
  const char* collectedHeaders[] = {
      "Authorization", "X-Client-Id", "X-Control-Lease", "X-Request-Id", "X-Pairing-Code",
      "X-Recipe-Id", "Content-Type", "Accept", "X-Recovery-Code", "X-Wifi-Ssid-Encoded",
      "X-Wifi-Passphrase", "X-Calibration-Confirm", "X-Roaster-Empty",
      "X-Roaster-Prepared", "X-Bean-Mass-Grams",
      "X-Ventilation-Ready", "X-Emergency-Stop-Reachable", "X-Calibration-Mode",
      "X-Diagnostic-Fan-Percent", "X-Diagnostic-Heater-Percent",
      "X-Diagnostic-Duration-Mode", "X-Diagnostic-Duration-Seconds",
      "X-Diagnostic-Hold-Ms", "X-Calibration-Fan-Centipercent",
      "X-Minimum-Fan-Centipercent", "X-Fallback-Fan-Centipercent",
      "X-Preview-Fan-Centipercent", "X-Apply-Confirm",
      "X-Calibration-Report-Id", "X-Expected-Pid-Version",
      "X-Calibration-Kp-Micro", "X-Calibration-Ki-Micro", "X-Calibration-Kd-Micro",
      "X-Calibration-Derivative-Filter-Micro", "X-Calibration-Integral-Min-Milli",
      "X-Calibration-Integral-Max-Milli", "X-Calibration-Integral-Min-Micro",
      "X-Calibration-Integral-Max-Micro", "X-Calibration-Future-Ms", "X-Temperature-Factor-Milli",
      "X-Fan-Control-Mode",
      "X-Fan-Limit-Centipercent", "X-Fan-Limit-Revision", "X-Fan-Limit-Confirm",
      "X-Normal-Cooling-Fan-Centipercent", "X-Normal-Cooling-Fan-Revision", "X-Normal-Cooling-Fan-Confirm",
      "X-OTA-Schema",
      "X-OTA-Hardware", "X-OTA-Version", "X-OTA-Protocol", "X-OTA-Image-Size",
      "X-OTA-Image-SHA256", "X-OTA-Manifest-Signature", "X-MQTT-Enabled",
      "X-MQTT-Broker", "X-MQTT-Username", "X-MQTT-Password",
      "X-MQTT-Clear-Password", "X-MQTT-Discovery-Prefix", "X-CoffeeRoast-Web",
      "X-Auto-Stop-Enabled", "X-Auto-Stop-Mode", "X-Auto-Stop-Elapsed-Ms",
      "X-Auto-Stop-Temperature-Milli-C", "Connection"};
  server_.collectHeaders(collectedHeaders,
                         sizeof(collectedHeaders) / sizeof(collectedHeaders[0]));
  routesConfigured_ = true;
}

void LocalNetworkApi::start() {
  if (!httpScratchReady_) return;
  if (WiFi.status() != WL_CONNECTED) return;
  configureRoutes();
  portENTER_CRITICAL(&lifecycleMux_);
  httpRequested_ = true;
  portEXIT_CRITICAL(&lifecycleMux_);
}


void LocalNetworkApi::stop() {
  portENTER_CRITICAL(&lifecycleMux_);
  httpRequested_ = false;
  portEXIT_CRITICAL(&lifecycleMux_);
}

void LocalNetworkApi::sampleTelemetry(std::uint32_t nowMs) {
  constexpr std::uint32_t kSampleIntervalMs = 500U;
  if (telemetrySamplingStarted_ &&
      static_cast<std::uint32_t>(nowMs - lastTelemetrySampleMs_) < kSampleIntervalMs) {
    return;
  }
  telemetrySamplingStarted_ = true;
  lastTelemetrySampleMs_ = nowMs;
  coffeeroast::OutputSnapshot state{};
  float fanAppliedPercent = 0.0F;
  std::uint64_t activeRunId = 0U;
  portENTER_CRITICAL(&snapshotMux_);
  state = snapshot_.output;
  fanAppliedPercent = snapshot_.fanAppliedPercent;
  activeRunId = snapshot_.activeRunId;
  portEXIT_CRITICAL(&snapshotMux_);
  coffeeroast::TelemetrySample sample{};
  sample.runId = activeRunId;
  sample.deviceTimeMs = nowMs;
  sample.elapsedMs = state.elapsedMs;
  sample.processElapsedMs = state.processElapsedMs;
  sample.state = state.state;
  sample.fault = state.fault;
  sample.temperatureC = state.temperatureC;
  sample.targetC = state.targetC;
  sample.heaterPermille = static_cast<std::uint16_t>(permille(state.heaterDemandPercent));
  sample.fanDemandPermille = static_cast<std::uint16_t>(permille(state.fanDemandPercent));
  sample.fanAppliedPermille = static_cast<std::uint16_t>(permille(fanAppliedPercent));
  sample.heaterOn = state.heaterOn;
  sample.sensorOk = std::isfinite(state.temperatureC) && state.fault != coffeeroast::FaultCode::SensorInvalid &&
                    state.fault != coffeeroast::FaultCode::SensorStale;
  portENTER_CRITICAL(&telemetryMux_);
  sample.sequence = telemetryHistory_.append(sample);
  latestTelemetry_ = sample;
  latestTelemetryPending_ = true;
  portEXIT_CRITICAL(&telemetryMux_);
}

void LocalNetworkApi::ensureHttpTask() {
  if (!httpScratchReady_ || httpTaskHandle_ != nullptr) return;
  constexpr std::uint32_t kTaskCreateRetryMs = 5'000U;
  const std::uint32_t nowMs = millis();
  if (httpTaskCreateAttempted_ &&
      static_cast<std::uint32_t>(nowMs - lastHttpTaskCreateAttemptMs_) < kTaskCreateRetryMs) {
    return;
  }
  httpTaskCreateAttempted_ = true;
  lastHttpTaskCreateAttemptMs_ = nowMs;
  configureRoutes();
  const BaseType_t networkCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
  // Keep the task small enough to preserve Wi-Fi/TCP heap while using compact
  // response builders for the authenticated output-test path.
  // HTTP and WebSocket parsing share this task, so synchronous network-stack
  // entry is deterministic without cross-task socket races.
  if (xTaskCreatePinnedToCore(httpTaskEntry, "coffeeroast-http", 8192U, this, 2U,
                              &httpTaskHandle_, networkCore) != pdPASS) {
    httpTaskHandle_ = nullptr;
  }
}

void LocalNetworkApi::httpTaskEntry(void* context) {
  static_cast<LocalNetworkApi*>(context)->httpTask();
}

void LocalNetworkApi::httpTask() {
  int pendingIdleClientFd = -1;
  std::uint32_t pendingIdleClientStartedMs = 0U;
  std::uint32_t lastNetworkAvailableMs = millis();
  std::uint32_t lastWebSocketStationConnectedMs = millis();
  bool tcpDiagnosticsInitialized = false;
  bool tcpDiagnosticsAttempted = false;
  std::uint32_t lastTcpDiagnosticsAttemptMs = 0U;
  for (;;) {
    const std::uint32_t iterationStartMs = millis();
    if (gHttpDiagnostics != nullptr) {
      const auto liveCount = static_cast<std::uint32_t>(std::count(webSocketClients_.begin(), webSocketClients_.end(), true));
      const auto freeInternal = ESP.getFreeHeap();
      const auto largestInternal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
      const auto minimumInternal = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
      const auto psramSize = ESP.getPsramSize();
      const auto psramFree = ESP.getFreePsram();
      portENTER_CRITICAL(&gHttpDiagnostics->mux);
      gHttpDiagnostics->snapshot.iterationStartMs = iterationStartMs;
      gHttpDiagnostics->snapshot.liveClientCount = liveCount;
      gHttpDiagnostics->snapshot.liveClientLimit = WEBSOCKETS_SERVER_CLIENT_MAX - 1U;
      gHttpDiagnostics->snapshot.freeHeapBytes = freeInternal;
      gHttpDiagnostics->snapshot.internalLargestFreeBytes = largestInternal;
      gHttpDiagnostics->snapshot.internalMinimumFreeBytes = minimumInternal;
      gHttpDiagnostics->snapshot.psramSizeBytes = psramSize;
      gHttpDiagnostics->snapshot.psramFreeBytes = psramFree;
      gHttpDiagnostics->snapshot.stackFreeBytes =
          static_cast<std::uint32_t>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t));
      gHttpDiagnostics->snapshot.stackHighWaterBytes =
          gHttpDiagnostics->snapshot.stackFreeBytes;
      portEXIT_CRITICAL(&gHttpDiagnostics->mux);
    }
    const bool stationConnected = WiFi.status() == WL_CONNECTED;
    const bool recoveryActive = recoveryApAvailable();
    portENTER_CRITICAL(&lifecycleMux_);
    const bool requested = httpRequested_;
    const bool networkReconfigurationRequested = networkReconfigurationRequested_;
    bool httpRunning = running_;
    portEXIT_CRITICAL(&lifecycleMux_);
    const std::uint32_t nowMs = millis();
    if (stationConnected || recoveryActive) lastNetworkAvailableMs = nowMs;
    // A live interface proves lwIP exists before timer callbacks can enqueue.
    // Diagnostics are optional: initialization failure never changes admission.
    // Creation/retry belongs to this worker, never to the control loop.
    if (!tcpDiagnosticsInitialized &&
        !networkReconfigurationRequested && (stationConnected || recoveryActive) &&
        (!tcpDiagnosticsAttempted ||
         static_cast<std::uint32_t>(nowMs - lastTcpDiagnosticsAttemptMs) >= 5'000U)) {
      tcpDiagnosticsAttempted = true;
      lastTcpDiagnosticsAttemptMs = nowMs;
      tcpDiagnosticsInitialized = initializeTcpDiagnostics();
    }
    constexpr std::uint32_t kTransientNetworkGraceMs = 2'000U;
    const bool transientNetworkGrace = httpRunning && !stationConnected && !recoveryActive &&
        static_cast<std::uint32_t>(nowMs - lastNetworkAvailableMs) < kTransientNetworkGraceMs;
    const bool shouldRun = !networkReconfigurationRequested && requested &&
        (stationConnected || recoveryActive || transientNetworkGrace);
    const IPAddress currentIp = stationConnected ? WiFi.localIP() :
        (recoveryActive ? WiFi.softAPIP() : (transientNetworkGrace ? httpBoundIp_ : IPAddress{}));
    const bool networkChanged = httpRunning &&
        (networkReconfigurationRequested || currentIp != httpBoundIp_);


    if (networkChanged) {
      server_.stop();
      httpRunning = false;
      httpBoundIp_ = IPAddress{};
      ++httpRecoveryCount_;
      portENTER_CRITICAL(&lifecycleMux_);
      running_ = false;
      portEXIT_CRITICAL(&lifecycleMux_);
    }
    if (shouldRun && !httpRunning) {
      server_.begin();
      httpBoundIp_ = currentIp;
      httpRunning = true;
      portENTER_CRITICAL(&lifecycleMux_);
      running_ = true;
      portEXIT_CRITICAL(&lifecycleMux_);
    } else if (!shouldRun && httpRunning) {
      server_.stop();
      httpBoundIp_ = IPAddress{};
      httpRunning = false;
      portENTER_CRITICAL(&lifecycleMux_);
      running_ = false;
      portEXIT_CRITICAL(&lifecycleMux_);
    }

    const bool allowDns = !networkReconfigurationRequested && httpRunning && recoveryActive;
    if (allowDns && !dnsRunning_) {
      dnsRunning_ = dnsServer_.start(53U, "*", WiFi.softAPIP());
    } else if (!allowDns && dnsRunning_) {
      dnsServer_.stop();
      dnsRunning_ = false;
    }
    if (dnsRunning_) dnsServer_.processNextRequest();

    if (httpRunning) {
      server_.handleClient();
      // Arduino WebServer otherwise waits HTTP_MAX_DATA_WAIT (5 s) for an
      // accepted client that sends no request bytes. Several abandoned
      // browser sockets then serialize into the observed multi-second freeze.
      // Valid LAN requests leave this state immediately after dispatch.
      NetworkClient& pendingClient = server_.client();
      const int pendingFd = pendingClient.fd();
      if (pendingFd < 0 || !pendingClient.connected() || pendingClient.available() > 0) {
        pendingIdleClientFd = -1;
        pendingIdleClientStartedMs = 0U;
      } else {
        const std::uint32_t nowMs = millis();
        if (pendingFd != pendingIdleClientFd) {
          pendingIdleClientFd = pendingFd;
          pendingIdleClientStartedMs = nowMs;
        } else if (static_cast<std::uint32_t>(nowMs - pendingIdleClientStartedMs) >=
                   kHttpIdleClientDeadlineMs) {
          pendingClient.stop();
          pendingIdleClientFd = -1;
          pendingIdleClientStartedMs = 0U;
        }
      }
    } else {
      pendingIdleClientFd = -1;
      pendingIdleClientStartedMs = 0U;
    }
    if (stationConnected) lastWebSocketStationConnectedMs = nowMs;
    portENTER_CRITICAL(&lifecycleMux_);
    bool webSocketRunning = webSocketRunning_;
    portEXIT_CRITICAL(&lifecycleMux_);
    const bool webSocketTransientGrace = webSocketRunning && !stationConnected &&
        static_cast<std::uint32_t>(nowMs - lastWebSocketStationConnectedMs) <
            kTransientNetworkGraceMs;
    const bool webSocketShouldRun = !networkReconfigurationRequested &&
        (stationConnected || webSocketTransientGrace);
    const IPAddress webSocketCurrentIp = stationConnected ? WiFi.localIP() : webSocketBoundIp_;
    const bool webSocketNetworkChanged = webSocketRunning &&
        (networkReconfigurationRequested || !webSocketShouldRun ||
         (stationConnected && webSocketCurrentIp != webSocketBoundIp_));
    if (webSocketNetworkChanged) {
      webSocketServer_.disconnect();
      webSocketServer_.close();
      webSocketClients_.fill(false);
      webSocketControlClients_.fill(false);
      webSocketRunning = false;
      webSocketBoundIp_ = IPAddress{};
      portENTER_CRITICAL(&lifecycleMux_);
      webSocketRunning_ = false;
      portEXIT_CRITICAL(&lifecycleMux_);
    }
    if (webSocketShouldRun && !webSocketRunning) {
      webSocketServer_.begin();
      webSocketBoundIp_ = webSocketCurrentIp;
      webSocketRunning = true;
      portENTER_CRITICAL(&lifecycleMux_);
      webSocketRunning_ = true;
      portEXIT_CRITICAL(&lifecycleMux_);
    }
    if (webSocketRunning) {
      httpDiagPhase(HttpDiagWebSocket);
      webSocketServer_.loop();
      sendLiveTelemetry();
    }

    // Responder lifecycle belongs exclusively to this network task. AP DNS
    // remains separate; suspend must withdraw discovery before acknowledging.
    discovery_.update(millis(), !networkReconfigurationRequested && requested &&
                          httpRunning && stationConnected && !recoveryActive,
                      stationConnected ? static_cast<std::uint32_t>(WiFi.localIP()) : 0U,
                      webSocketRunning && stationConnected);
    portENTER_CRITICAL(&lifecycleMux_);
    mdnsRunning_ = discovery_.running();
    httpNetworkQuiesced_ = networkReconfigurationRequested && !running_ &&
        !dnsRunning_ && !mdnsRunning_;
    webSocketNetworkQuiesced_ = networkReconfigurationRequested && !webSocketRunning_;
    portEXIT_CRITICAL(&lifecycleMux_);
    vTaskDelay(pdMS_TO_TICKS(2U));
    if (gHttpDiagnostics != nullptr) {
      portENTER_CRITICAL(&gHttpDiagnostics->mux);
      gHttpDiagnostics->snapshot.iterationEndMs = millis();
      portEXIT_CRITICAL(&gHttpDiagnostics->mux);
    }
  }
}

void LocalNetworkApi::sendLiveTelemetry() {
  coffeeroast::TelemetrySample sample{};
  portENTER_CRITICAL(&telemetryMux_);
  if (!latestTelemetryPending_) {
    portEXIT_CRITICAL(&telemetryMux_);
    return;
  }
  sample = latestTelemetry_;
  latestTelemetryPending_ = false;
  portEXIT_CRITICAL(&telemetryMux_);

  // Keep this frame deliberately smaller than the proven socket envelope and
  // serialize only the one sample copied from the mailbox.  REST owns history
  // pagination; this path must never copy the history or full API snapshot.
  char payload[512]{};
  char runId[17]{};
  char temperature[24]{};
  if (sample.runId != 0U) {
    snprintf(runId, sizeof(runId), "%016llx", static_cast<unsigned long long>(sample.runId));
  }
  if (std::isfinite(sample.temperatureC)) {
    snprintf(temperature, sizeof(temperature), "%.2f", static_cast<double>(sample.temperatureC));
  } else {
    snprintf(temperature, sizeof(temperature), "null");
  }
  const int length = snprintf(
      payload, sizeof(payload),
      "{\"type\":\"telemetry\",\"sample\":{\"seq\":%llu,\"runId\":\"%s\","
      "\"deviceTimeMs\":%lu,\"state\":\"%s\",\"fault\":\"%s\","
      "\"elapsedMs\":%lu,\"processElapsedMs\":%lu,\"temperatureC\":%s,"
      "\"targetC\":%.2f,\"heaterPermille\":%u,\"heaterOn\":%s,"
      "\"fanDemandPermille\":%u,\"fanAppliedPermille\":%u,\"sensorOk\":%s}}",
      static_cast<unsigned long long>(sample.sequence), runId,
      static_cast<unsigned long>(sample.deviceTimeMs), coffeeroast::stateName(sample.state),
      coffeeroast::faultName(sample.fault), static_cast<unsigned long>(sample.elapsedMs),
      static_cast<unsigned long>(sample.processElapsedMs), temperature,
      static_cast<double>(sample.targetC), static_cast<unsigned int>(sample.heaterPermille),
      sample.heaterOn ? "true" : "false", static_cast<unsigned int>(sample.fanDemandPermille),
      static_cast<unsigned int>(sample.fanAppliedPermille), sample.sensorOk ? "true" : "false");
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(payload)) return;
  for (std::size_t client = 0U; client < webSocketClients_.size(); ++client) {
    if (!webSocketClients_[client]) continue;
    if (!webSocketServer_.sendTXT(static_cast<std::uint8_t>(client), payload,
                                  static_cast<std::size_t>(length))) {
      webSocketServer_.disconnect(static_cast<std::uint8_t>(client));
    }
  }
}


void LocalNetworkApi::handleWebSocketEvent(std::uint8_t client, WStype_t type, std::uint8_t* payload,
                                           std::size_t length) {
  if (client >= webSocketClients_.size()) return;
  if (type == WStype_CONNECTED) {
    constexpr char kLivePath[] = "/api/v1/live";
    constexpr char kControlPath[] = "/api/v1/control";
    const bool livePath = payload != nullptr && length == sizeof(kLivePath) - 1U &&
        std::memcmp(payload, kLivePath, sizeof(kLivePath) - 1U) == 0;
    const bool controlPath = payload != nullptr && length == sizeof(kControlPath) - 1U &&
        std::memcmp(payload, kControlPath, sizeof(kControlPath) - 1U) == 0;
    const IPAddress remote = webSocketServer_.remoteIP(client);
    const IPAddress local = WiFi.localIP();
    const IPAddress mask = WiFi.subnetMask();
    bool sameSubnet = config_.localWebControlEnabled && WiFi.status() == WL_CONNECTED;
    for (std::size_t index = 0U; sameSubnet && index < 4U; ++index) {
      sameSubnet = (remote[index] & mask[index]) == (local[index] & mask[index]);
    }
    std::size_t liveCount = 0U;
    for (bool accepted : webSocketClients_) {
      if (accepted) ++liveCount;
    }
    // Reserve one of the two WebSocketsServer client slots for short-lived control RPCs.
    if ((!livePath && !controlPath) || (controlPath && !sameSubnet) ||
        (livePath && liveCount >= WEBSOCKETS_SERVER_CLIENT_MAX - 1U)) {
      if (gHttpDiagnostics != nullptr) {
        portENTER_CRITICAL(&gHttpDiagnostics->mux);
        // 1: path, 2: control subnet, 3: reserved control capacity.
        gHttpDiagnostics->snapshot.lastWebSocketRejectReason =
            (!livePath && !controlPath) ? 1U : ((controlPath && !sameSubnet) ? 2U : 3U);
        portEXIT_CRITICAL(&gHttpDiagnostics->mux);
      }
      webSocketServer_.disconnect(client);
      return;
    }
    webSocketClients_[client] = livePath;
    webSocketControlClients_[client] = controlPath;
    return;
  }
  if (type == WStype_DISCONNECTED || type == WStype_ERROR) {
    webSocketClients_[client] = false;
    webSocketControlClients_[client] = false;
    return;
  }
  if (type == WStype_PING || type == WStype_PONG) return;
  if (type != WStype_TEXT || !webSocketControlClients_[client] || payload == nullptr ||
      length < 12U || length >= 80U) {
    webSocketServer_.disconnect(client);
    return;
  }

  constexpr char kPrefix[] = "CONTROL ";
  if (length <= sizeof(kPrefix) - 1U ||
      std::memcmp(payload, kPrefix, sizeof(kPrefix) - 1U) != 0) {
    webSocketServer_.disconnect(client);
    return;
  }
  const char* message = reinterpret_cast<const char*>(payload);
  const std::size_t actionStart = sizeof(kPrefix) - 1U;
  std::size_t actionEnd = actionStart;
  while (actionEnd < length && message[actionEnd] != ' ') ++actionEnd;
  if (actionEnd == actionStart || actionEnd >= length) {
    webSocketServer_.disconnect(client);
    return;
  }
  coffeeroast::ControlAction action{};
  const std::size_t actionLength = actionEnd - actionStart;
  if (actionLength == 5U && std::memcmp(message + actionStart, "start", 5U) == 0) {
    action = coffeeroast::ControlAction::Start;
  } else if (actionLength == 5U && std::memcmp(message + actionStart, "pause", 5U) == 0) {
    action = coffeeroast::ControlAction::Pause;
  } else if (actionLength == 6U && std::memcmp(message + actionStart, "resume", 6U) == 0) {
    action = coffeeroast::ControlAction::Resume;
  } else if (actionLength == 4U && std::memcmp(message + actionStart, "stop", 4U) == 0) {
    action = coffeeroast::ControlAction::Stop;
  } else if (actionLength == 12U &&
             std::memcmp(message + actionStart, "ack-failsafe", 12U) == 0) {
    action = coffeeroast::ControlAction::Acknowledge;
  } else {
    webSocketServer_.disconnect(client);
    return;
  }

  const std::size_t requestStart = actionEnd + 1U;
  const std::size_t requestLength = length - requestStart;
  std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
  if (requestLength == 0U || requestLength >= requestId.size() ||
      std::memchr(message + requestStart, ' ', requestLength) != nullptr ||
      std::memchr(message + requestStart, '\0', requestLength) != nullptr) {
    webSocketServer_.disconnect(client);
    return;
  }
  std::memcpy(requestId.data(), message + requestStart, requestLength);
  if (!coffeeroast::validControlIdentifier(requestId.data(), requestId.size())) {
    webSocketServer_.disconnect(client);
    return;
  }

  bool duplicate = false;
  const bool accepted = executePriorityControl(action, requestId.data(), duplicate);
  const auto state = snapshotCopyForHttp().output.state;
  char response[192]{};
  const int responseLength = std::snprintf(
      response, sizeof(response),
      "{\"type\":\"control\",\"requestId\":\"%s\",\"action\":\"%s\","
      "\"accepted\":%s,\"duplicate\":%s,\"state\":\"%s\"}",
      requestId.data(), actionName(action), accepted ? "true" : "false",
      duplicate ? "true" : "false", coffeeroast::stateName(state));
  if (responseLength <= 0 || static_cast<std::size_t>(responseLength) >= sizeof(response) ||
      !webSocketServer_.sendTXT(client, response, static_cast<std::size_t>(responseLength))) {
    webSocketServer_.disconnect(client);
  }
}


bool LocalNetworkApi::acquireSharedLocalWebLease(std::uint64_t& token) {
  token = 0U;
  std::uint64_t proposedToken = 0U;
  esp_fill_random(&proposedToken, sizeof(proposedToken));
  if (proposedToken == 0U) proposedToken = 1U;
  const std::uint32_t nowMs = millis();
  coffeeroast::LeaseAcquireResult result{};
  bool renewed = false;
  portENTER_CRITICAL(&controlStateMux_);
  result = controlLease_.acquire(nowMs, "local-web", proposedToken);
  if (result == coffeeroast::LeaseAcquireResult::Acquired) {
    token = controlLease_.token();
    renewed = token != 0U;
  } else if (result == coffeeroast::LeaseAcquireResult::Existing) {
    token = controlLease_.token();
    renewed = token != 0U && controlLease_.validateAndRenew(nowMs, "local-web", token);
  }
  portEXIT_CRITICAL(&controlStateMux_);
  return renewed;
}

bool LocalNetworkApi::executePriorityControl(coffeeroast::ControlAction action,
                                             const char* requestId, bool& duplicate) {
  duplicate = false;
  if (requestId == nullptr || controlHandler_ == nullptr) return false;
  coffeeroast::CachedControlResult cached{};
  coffeeroast::RequestCheckResult requestState{};
  portENTER_CRITICAL(&controlStateMux_);
  requestState = requestCache_.check("local-web", requestId, action, cached);
  portEXIT_CRITICAL(&controlStateMux_);
  if (requestState == coffeeroast::RequestCheckResult::Duplicate) {
    duplicate = true;
    return cached.accepted;
  }
  if (requestState != coffeeroast::RequestCheckResult::NewRequest) return false;

  std::uint64_t leaseToken = 0U;
  if (action != coffeeroast::ControlAction::Stop &&
      !acquireSharedLocalWebLease(leaseToken)) {
    return false;
  }
  const bool accepted = controlHandler_(action, "local-web", leaseToken, false);
  const coffeeroast::CachedControlResult result{
      accepted, static_cast<std::uint16_t>(accepted ? 200U : 409U)};
  portENTER_CRITICAL(&controlStateMux_);
  const bool remembered = requestCache_.remember("local-web", requestId, action, result);
  portEXIT_CRITICAL(&controlStateMux_);
  return remembered && accepted;
}

bool LocalNetworkApi::suspendForNetworkReconfiguration(std::uint32_t timeoutMs) {
  portENTER_CRITICAL(&lifecycleMux_);
  networkReconfigurationRequested_ = true;
  httpNetworkQuiesced_ = httpTaskHandle_ == nullptr;
  webSocketNetworkQuiesced_ = httpTaskHandle_ == nullptr;
  portEXIT_CRITICAL(&lifecycleMux_);
  const std::uint32_t startedMs = millis();
  while (static_cast<std::uint32_t>(millis() - startedMs) < timeoutMs) {
    portENTER_CRITICAL(&lifecycleMux_);
    const bool quiesced = httpNetworkQuiesced_ && webSocketNetworkQuiesced_;
    portEXIT_CRITICAL(&lifecycleMux_);
    if (quiesced) return true;
    vTaskDelay(pdMS_TO_TICKS(5U));
  }
  return false;
}

void LocalNetworkApi::resumeAfterNetworkReconfiguration() {
  portENTER_CRITICAL(&lifecycleMux_);
  networkReconfigurationRequested_ = false;
  httpNetworkQuiesced_ = false;
  webSocketNetworkQuiesced_ = false;
  portEXIT_CRITICAL(&lifecycleMux_);
}

void LocalNetworkApi::service() {
  const std::uint32_t nowMs = millis();
  sampleTelemetry(nowMs);
  // Preserve local telemetry, but neither STA nor recovery AP may start a
  // listener or register handlers after incomplete scratch initialization.
  if (!httpScratchReady_) return;
  ensureHttpTask();
  const bool stationConnected = WiFi.status() == WL_CONNECTED;
  const bool recoveryActive = recoveryApAvailable();
  portENTER_CRITICAL(&lifecycleMux_);
  const bool httpActiveOrRequested = httpRequested_ || running_;
  portEXIT_CRITICAL(&lifecycleMux_);
  if (stationConnected) {
    start();
  } else if (recoveryActive) {
    configureRoutes();
    portENTER_CRITICAL(&lifecycleMux_);
    httpRequested_ = true;
    portEXIT_CRITICAL(&lifecycleMux_);
  } else if (httpActiveOrRequested) {
    stop();
  }
}

bool LocalNetworkApi::recoveryApAvailable() {
  portENTER_CRITICAL(&snapshotMux_);
  const bool active = snapshot_.recoveryApActive;
  portEXIT_CRITICAL(&snapshotMux_);
  return active;
}

void LocalNetworkApi::setAutoEnrollmentAvailable(bool available) {
  config_.autoEnrollmentEnabled = available;
}

void LocalNetworkApi::revokeClientSession(const char* clientId) {
  portENTER_CRITICAL(&controlStateMux_);
  controlLease_.revokeClient(clientId);
  requestCache_.forgetClient(clientId);
  portEXIT_CRITICAL(&controlStateMux_);
}

bool LocalNetworkApi::validateQueuedControl(const char* clientId,
                                            std::uint64_t leaseToken) {
  if (clientId == nullptr || leaseToken == 0U) return false;
  portENTER_CRITICAL(&controlStateMux_);
  const bool valid = controlLease_.validateAndRenew(millis(), clientId, leaseToken);
  portEXIT_CRITICAL(&controlStateMux_);
  return valid;
}

void LocalNetworkApi::sendWebUi() {
  const std::size_t chunkCount =
      (kDeviceWebUiGzipSize + kUiChunkBytes - 1U) / kUiChunkBytes;
  char bootstrap[kUiBootstrapBytes]{};
  const int bootstrapLength = std::snprintf(
      bootstrap, sizeof(bootstrap),
      "<!doctype html><title>CoffeeRoast</title><style>body{background:#17130f;color:#f8eee2;"
      "font:20px system-ui;text-align:center;margin-top:35vh}b{display:block;font-size:30px}"
      "progress{display:block;margin:20px auto;width:70vw;accent-color:#e49a55}</style>"
      "<b>CoffeeRoast</b><progress id=p max=%u></progress><small id=s>Lade</small><script>"
      "(async()=>{let n=%u,a=[];for(let i=0;i<n;i++){let b;for(let t=0;t<5&&!b;t++){try{"
      "let r=await fetch('/api/v1/ui-chunk?index='+i,{cache:'no-store',signal:AbortSignal."
      "timeout(5000)});if(r.ok){let x=await r.arrayBuffer();if(x.byteLength==+r.headers.get("
      "'Content-Length'))b=x}}catch{}if(!b)await new Promise(q=>setTimeout(q,100*(t+1)))}"
      "if(!b)throw 0;a.push(b);p.value=i+1;"
      "s.innerText=Math.round((i+1)/n*100)+'%%'}"
      "h=await new Response(new Blob(a).stream().pipeThrough(new DecompressionStream('gzip')))"
      ".text();document.open();document.write(h);document.close()})()"
      ".catch(()=>s.innerText='Fehler – neu laden')</script>",
      static_cast<unsigned int>(chunkCount), static_cast<unsigned int>(chunkCount));
  if (bootstrapLength < 0 || static_cast<std::size_t>(bootstrapLength) >= sizeof(bootstrap)) {
    server_.send(500, "text/plain", "UI loader exceeds transport limit");
    return;
  }
  NetworkClient& client = server_.client();
  const std::size_t length = static_cast<std::size_t>(bootstrapLength);
  if (writeHttpHeaderWithinDeadline(
          client, 200, "text/html; charset=utf-8", length,
          "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
          "Referrer-Policy: no-referrer\r\n")) {
    (void)writeHttpBodyWithinDeadline(
        client, reinterpret_cast<const std::uint8_t*>(bootstrap), length);
  }
  client.stop();
}

void LocalNetworkApi::sendWebUiChunk() {
  if (!server_.hasArg("index")) {
    server_.send(400, "application/json",
                 "{\"error\":\"missing_parameter\",\"message\":\"index is required\"}");
    return;
  }
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(server_.arg("index").c_str(), &end, 10);
  const std::size_t chunkCount =
      (kDeviceWebUiGzipSize + kUiChunkBytes - 1U) / kUiChunkBytes;
  if (end == nullptr || *end != '\0' || parsed >= chunkCount) {
    server_.send(400, "application/json",
                 "{\"error\":\"invalid_parameter\",\"message\":\"index is out of range\"}");
    return;
  }
  const std::size_t offset = static_cast<std::size_t>(parsed) * kUiChunkBytes;
  const std::size_t length = std::min(kUiChunkBytes, kDeviceWebUiGzipSize - offset);
  NetworkClient& client = server_.client();
  char extraHeaders[144]{};
  const int extraLength = std::snprintf(
      extraHeaders, sizeof(extraHeaders),
      "Cache-Control: no-store\r\nX-UI-Chunk-Count: %u\r\n"
      "Keep-Alive: max=%u\r\n",
      static_cast<unsigned int>(chunkCount),
      static_cast<unsigned int>(BoundedWebServer::kKeepAliveMaxRequests));
  if (extraLength < 0 || static_cast<std::size_t>(extraLength) >= sizeof(extraHeaders)) {
    client.stop();
    return;
  }
  // Complete the current response, then rotate the sole parser slot. Never
  // promise keep-alive in the header when this request exhausted its budget.
  const bool closeConnection = server_.header("Connection").equalsIgnoreCase("close") ||
                               !server_.canPreserveCurrentClient();
  const bool sent = writeHttpHeaderWithinDeadline(
                        client, 200, "application/octet-stream", length,
                        extraHeaders, closeConnection) &&
                    writeHttpBodyWithinDeadline(client, kDeviceWebUiGzip + offset, length);
  if (sent && !closeConnection) server_.preserveCurrentClient();
  else {
    if (sent) vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));
    httpDiagClose(client);
  }
}

void LocalNetworkApi::sendJson(int statusCode, const char* body) {
  if (body == nullptr) body = "";
  NetworkClient& client = server_.client();
  const std::size_t length = std::strlen(body);
  const bool sent = writeHttpHeaderWithinDeadline(
          client, statusCode, "application/json; charset=utf-8", length,
          "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n", true) &&
      writeHttpBodyWithinDeadline(
          client, reinterpret_cast<const std::uint8_t*>(body), length);
  if (sent) {
    vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));
  }
  httpDiagClose(client);
}

void LocalNetworkApi::sendDevice() {
  const auto& api = snapshotCopyForHttp();
  const auto storage = roastLogStore_.status();
  bool liveListenerReady = false;
  portENTER_CRITICAL(&lifecycleMux_);
  liveListenerReady = webSocketRunning_;
  portEXIT_CRITICAL(&lifecycleMux_);
  FixedJsonBuffer json;
  json.append("{\"product\":\"CoffeeRoast\",\"firmware\":");
  json.appendString(config_.firmwareVersion);
  json.appendFormat(",\"protocol\":%u,\"apiVersion\":1,\"hardware\":",
                    static_cast<unsigned int>(config_.protocolVersion));
  json.appendString(config_.hardwareId);
  json.append(",\"deviceId\":");
  json.appendString(config_.deviceId);
  json.append(",\"hostname\":");
  json.appendString(config_.hostname);
  json.appendFormat(",\"localWebControl\":%s,\"autoEnrollment\":%s,"
                    "\"autoEnrollmentPath\":\"/api/v1/auth/enroll\","
                    "\"autoEnrollmentScope\":\"full-access\","
                    "\"pairingConfigured\":%s,"
                    "\"pairedClientCount\":%u,\"pairedClientLimit\":%u,"
                    "\"livePort\":81,\"livePath\":\"/api/v1/live\",\"liveTaskReady\":%s,"
                    "\"priorityControlPort\":81,"
                    "\"priorityControlPath\":\"/api/v1/control\","
                    "\"priorityControlReady\":%s,"
                    "\"roastLogs\":\"littlefs-journal-v1\",\"logStorageMounted\":%s,"
                    "\"logStorageHealthy\":%s,\"logRecoveryOk\":%s,"
                    "\"logCriticalPending\":%s,\"recoveryAp\":%s,\"recoverySsid\":",
                    config_.localWebControlEnabled ? "true" : "false",
                    config_.autoEnrollmentEnabled ? "true" : "false",
                    api.pairingClients.count() > 0U ? "true" : "false",
                    static_cast<unsigned int>(api.pairingClients.count()),
                    static_cast<unsigned int>(coffeeroast::kMaximumPairingClients),
                    liveListenerReady ? "true" : "false",
                    liveListenerReady ? "true" : "false",
                    storage.mounted ? "true" : "false", storage.writeHealthy ? "true" : "false",
                    storage.recoveryOk ? "true" : "false",
                    storage.criticalPending ? "true" : "false",
                    api.recoveryApActive ? "true" : "false");
  json.appendString(api.recoveryApActive ? api.recoveryApSsid.data() : "");
  json.appendFormat(",\"recoveryAutomatic\":%s,\"otaRollbackBuildCapable\":%s,"
                    "\"otaRollbackHilVerified\":false,"
                    "\"otaBootValidationPending\":%s,\"otaRollbackMode\":",
                    api.recoveryApAutomatic ? "true" : "false",
                    config_.bootloaderRollbackBuildEnabled ? "true" : "false",
                    api.otaBootValidationPending ? "true" : "false");
  json.appendString(config_.bootloaderRollbackBuildEnabled
                        ? "bootloader-pending-verify"
                        : "unavailable");
  json.append(",\"heatingPolicy\":");
  json.appendString(config_.validatedAirflowInterlock
                        ? "validated-airflow-interlock"
                        : (config_.prototypeOpenLoopHeating ? "prototype-open-loop"
                                                            : "heater-inhibited"));
  json.appendFormat(",\"heaterPowerFeedback\":false,\"airflowFeedback\":%s,"
                    "\"fanLimitSupported\":%s,\"builtInRecipeCount\":%u}",
                    config_.validatedAirflowInterlock ? "true" : "false",
                    config_.fanLimitSupported ? "true" : "false",
                    static_cast<unsigned int>(config_.builtInRecipeCount));
  const bool responseFitsReliableTransport =
      json.ok() && json.size() <= kMaximumReliableSingleResponseBytes;
  sendJson(responseFitsReliableTransport ? 200 : 500,
           responseFitsReliableTransport ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendFanLimit() {
  FanLimitApiState state{};
  portENTER_CRITICAL(&snapshotMux_);
  state = snapshot_.fanLimit;
  portEXIT_CRITICAL(&snapshotMux_);
  // HTTP reads only the immutable main-loop snapshot; never inspect controller globals here.
  FixedJsonBuffer json;
  json.appendFormat("{\"supported\":%s,\"configured\":%s,\"limitCentipercent\":",
                    state.supported ? "true" : "false", state.configured ? "true" : "false");
  if (state.configured && state.limitCentipercent >= 500U && state.limitCentipercent <= 10000U)
    json.appendFormat("%u", static_cast<unsigned int>(state.limitCentipercent));
  else json.append("null");
  json.appendFormat(",\"revision\":%lu,\"pending\":%s,\"failed\":%s,\"mutationAllowed\":%s}",
                    static_cast<unsigned long>(state.revision), state.pending ? "true" : "false",
                    state.failed ? "true" : "false", state.mutationAllowed ? "true" : "false");
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::handleFanLimit() {
  sendCalibrationAction(CalibrationApiAction::FanLimitSave);
}

void LocalNetworkApi::sendNormalCoolingFan() {
  FanLimitApiState state{};
  portENTER_CRITICAL(&snapshotMux_);
  state = snapshot_.fanLimit;
  portEXIT_CRITICAL(&snapshotMux_);
  FixedJsonBuffer json;
  json.appendFormat("{\"supported\":%s,\"configured\":%s,\"requestedPercent\":",
      state.normalCoolingSupported ? "true" : "false", state.normalCoolingConfigured ? "true" : "false");
  if (state.normalCoolingConfigured) json.appendFormat("%.2f", state.normalCoolingRequestedCentipercent / 100.0);
  else json.append("null");
  json.appendFormat(",\"effectivePercent\":%.2f,\"revision\":%lu,\"pending\":%s,\"failed\":%s,\"recordInvalid\":%s,\"mutationAllowed\":%s,\"minPercent\":10,\"maxPercent\":%.2f,\"referenceMassG\":%u,\"batchMassG\":%u,\"massDependent\":true}",
      state.normalCoolingEffectiveCentipercent / 100.0,
      static_cast<unsigned long>(state.normalCoolingRevision),
      state.normalCoolingPending ? "true" : "false", state.normalCoolingFailed ? "true" : "false",
      state.normalCoolingRecordInvalid ? "true" : "false",
      state.normalCoolingMutationAllowed ? "true" : "false",
      state.configured ? state.limitCentipercent / 100.0 : 0.0,
      static_cast<unsigned>(state.normalCoolingReferenceMassG),
      static_cast<unsigned>(state.normalCoolingBatchMassG));
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}
void LocalNetworkApi::handleNormalCoolingFan() {
  sendCalibrationAction(CalibrationApiAction::NormalCoolingFanSave);
}


void LocalNetworkApi::sendState() {
  const auto& api = snapshotCopyForHttp();
  const auto& state = api.output;
  const auto storage = roastLogStore_.status();
  std::uint64_t newestSequence = 0U;
  portENTER_CRITICAL(&telemetryMux_);
  newestSequence = telemetryHistory_.newestSequence();
  portEXIT_CRITICAL(&telemetryMux_);
  FixedJsonBuffer json;
  json.append("{\"seq\":");
  json.appendFormat("%llu,\"deviceTimeMs\":%lu,\"state\":",
                    static_cast<unsigned long long>(newestSequence),
                    static_cast<unsigned long>(millis()));
  json.appendString(coffeeroast::stateName(state.state));
  json.append(",\"temperatureScale\":\"corrected-v1\",\"outputOwner\":");
  json.appendString(api.outputOwner);
  json.append(",\"fault\":");
  json.appendString(coffeeroast::faultName(state.fault));
  json.appendFormat(",\"elapsedMs\":%lu,\"processElapsedMs\":%lu,\"temperatureC\":",
                    static_cast<unsigned long>(state.elapsedMs),
                    static_cast<unsigned long>(state.processElapsedMs));
  if (std::isfinite(state.temperatureC)) json.appendFormat("%.2f", static_cast<double>(state.temperatureC));
  else json.append("null");
  json.appendFormat(",\"targetC\":%.2f,\"heaterPermille\":%d,\"heaterOn\":%s,"
                    "\"fanDemandPermille\":%d,\"fanAppliedPermille\":%d,\"fanRequestedCentipercent\":%u,"
                    "\"fanLimitActive\":%s,\"fanRecipeFactorMicros\":%lu,\"fanSource\":",
                    static_cast<double>(state.targetC), permille(state.heaterDemandPercent),
                    state.heaterOn ? "true" : "false", permille(state.fanDemandPercent),
                    permille(api.fanAppliedPercent),
                    static_cast<unsigned int>(api.fanRequestedPercent * 100.0F),
                    api.fanLimit.configured && api.fanRequestedPercent > api.fanEffectivePercent ? "true" : "false",
                    static_cast<unsigned long>(api.fanRecipeFactor * 1'000'000.0F));
  json.appendString(api.fanSource);
  json.appendFormat(",\"recipeRevision\":%lu,"
                    "\"wifiRssiDbm\":%ld,\"wifiSsid\":",
                    static_cast<unsigned long>(api.recipeRevision),
                    static_cast<long>(WiFi.RSSI()));
  json.appendString(WiFi.SSID().c_str());
  json.append(",\"ip\":");
  json.appendString(WiFi.localIP().toString().c_str());
  char runId[17]{};
  if (api.activeRunId != 0U) snprintf(runId, sizeof(runId), "%016llx", static_cast<unsigned long long>(api.activeRunId));
  json.appendFormat(",\"activeRunId\":\"%s\",\"batchMassG\":%u,\"batchFanPercent\":%.2f,\"logActive\":%s,\"logStorageHealthy\":%s,\"logCriticalPending\":%s,"
                      "\"logDroppedSamples\":%lu}",
                      runId,
                      static_cast<unsigned int>(api.activeBatchMassG),
                      static_cast<double>(api.activeBatchFanPercent),
                      storage.active ? "true" : "false", storage.writeHealthy ? "true" : "false",
                      storage.criticalPending ? "true" : "false",
                      static_cast<unsigned long>(storage.droppedSamples));
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

bool LocalNetworkApi::readAfterSequence(std::uint64_t& sequence) {
  sequence = 0U;
  if (!server_.hasArg("afterSeq")) return true;
  String value = server_.arg("afterSeq");
  bool valid = value.length() > 0U && value.length() <= 20U;
  for (unsigned int index = 0U; valid && index < value.length(); ++index) {
    const char character = value.charAt(index);
    if (character < '0' || character > '9') {
      valid = false;
      break;
    }
    const std::uint8_t digit = static_cast<std::uint8_t>(character - '0');
    if (sequence > (UINT64_MAX - digit) / 10U) {
      valid = false;
      break;
    }
    sequence = sequence * 10U + digit;
  }
  for (unsigned int index = 0U; index < value.length(); ++index) value.setCharAt(index, '\0');
  if (!valid) sequence = 0U;
  return valid;
}

void LocalNetworkApi::sendTelemetry() {
  std::uint64_t afterSequence = 0U;
  if (!readAfterSequence(afterSequence)) {
    sendJson(400, "{\"error\":\"INVALID_AFTER_SEQUENCE\"}");
    return;
  }
  coffeeroast::TelemetryPage page{};
  portENTER_CRITICAL(&telemetryMux_);
  page = telemetryHistory_.pageAfter(afterSequence);
  portEXIT_CRITICAL(&telemetryMux_);
  FixedJsonBuffer json;
  json.appendFormat("{\"oldestSeq\":%llu,\"newestSeq\":%llu,\"gap\":%s,\"samples\":[",
                    static_cast<unsigned long long>(page.oldestSequence),
                    static_cast<unsigned long long>(page.newestSequence),
                    page.gap ? "true" : "false");
  for (std::size_t index = 0U; index < page.count; ++index) {
    if (index > 0U) json.append(",");
    appendTelemetrySample(json, page.samples[index]);
  }
  json.appendFormat("],\"nextAfterSeq\":%llu,\"more\":%s}",
                    static_cast<unsigned long long>(page.nextAfterSequence),
                    page.more ? "true" : "false");
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendRecipes() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::size_t offset = 0U;
  if (server_.hasArg("offset")) {
    String value = server_.arg("offset");
    bool valid = value.length() > 0U && value.length() <= 3U;
    for (unsigned int index = 0U; valid && index < value.length(); ++index) {
      const char character = value.charAt(index);
      valid = character >= '0' && character <= '9';
      if (valid) offset = offset * 10U + static_cast<std::size_t>(character - '0');
    }
    if (!valid || offset > kMaximumStoredRecipes) {
      sendJson(400, "{\"error\":\"INVALID_OFFSET\"}");
      return;
    }
  }
  const auto& api = snapshotCopyForHttp();
  auto& summaries = *recipeResponseSummaries_;
  const std::size_t total = recipeStore_.list(summaries);
  constexpr std::size_t kPageSize = 8U;
  const std::size_t end = offset < total ? std::min(total, offset + kPageSize) : offset;
  FixedJsonBuffer json;
  json.appendFormat("{\"healthy\":%s,\"count\":%u,\"limit\":%u,\"offset\":%u,\"recipes\":[",
                    recipeStore_.healthy() ? "true" : "false",
                    static_cast<unsigned int>(total),
                    static_cast<unsigned int>(kMaximumStoredRecipes),
                    static_cast<unsigned int>(offset));
  for (std::size_t index = offset; index < end; ++index) {
    if (index > offset) json.append(",");
    json.append("{\"id\":");
    json.appendString(summaries[index].id.data());
    json.appendFormat(",\"revision\":%lu,\"pointCount\":%u,\"durationMs\":%lu,\"active\":%s}",
                      static_cast<unsigned long>(summaries[index].revision),
                      static_cast<unsigned int>(summaries[index].pointCount),
                      static_cast<unsigned long>(summaries[index].durationMs),
                      std::strcmp(summaries[index].id.data(), api.activeRecipeId.data()) == 0
                          ? "true" : "false");
  }
  json.appendFormat("],\"more\":%s,\"nextOffset\":%u}", end < total ? "true" : "false",
                    static_cast<unsigned int>(end));
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

bool LocalNetworkApi::readRecipeId(std::array<char, kRecipeIdCapacity>& id) {
  id.fill('\0');
  return readIdentifierHeader("X-Recipe-Id", id.data(), id.size());
}

void LocalNetworkApi::sendRecipeMutationResult(RecipeStoreResult result) {
  switch (result) {
    case RecipeStoreResult::Ok:
      sendJson(200, "{\"ok\":true}");
      return;
    case RecipeStoreResult::InvalidId:
      sendJson(400, "{\"error\":\"INVALID_RECIPE_ID\"}");
      return;
    case RecipeStoreResult::InvalidRecipe:
      sendJson(422, "{\"error\":\"INVALID_RECIPE\"}");
      return;
    case RecipeStoreResult::NotFound:
      sendJson(404, "{\"error\":\"RECIPE_NOT_FOUND\"}");
      return;
    case RecipeStoreResult::Full:
      sendJson(507, "{\"error\":\"RECIPE_LIBRARY_FULL\"}");
      return;
    case RecipeStoreResult::Busy:
      sendJson(423, "{\"error\":\"RECIPE_MUTATION_LOCKED_WHILE_CONTROLLER_ACTIVE\"}");
      return;
    case RecipeStoreResult::ActiveConflict:
      sendJson(409, "{\"error\":\"ACTIVE_RECIPE_IS_IMMUTABLE\"}");
      return;
    case RecipeStoreResult::BuiltInImmutable:
      sendJson(409, "{\"error\":\"BUILTIN_RECIPE_IMMUTABLE\"}");
      return;
    case RecipeStoreResult::StorageUnavailable:
      sendJson(503, "{\"error\":\"RECIPE_STORAGE_UNAVAILABLE\"}");
      return;
    case RecipeStoreResult::Corrupt:
      sendJson(409, "{\"error\":\"RECIPE_STORAGE_CORRUPT\"}");
      return;
  }
  sendJson(500, "{\"error\":\"RECIPE_OPERATION_FAILED\"}");
}

void LocalNetworkApi::sendRecipe() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, kRecipeIdCapacity> id{};
  if (!readRecipeId(id)) {
    sendJson(400, "{\"error\":\"RECIPE_ID_REQUIRED\"}");
    return;
  }
  *recipeResponse_ = {};
  const auto result = recipeStore_.get(id.data(), *recipeResponse_);
  if (result != RecipeStoreResult::Ok) {
    sendRecipeMutationResult(result);
    return;
  }
  if (!httpScratchReady_) {
    sendJson(503, "{\"error\":\"HTTP_SCRATCH_UNAVAILABLE\"}");
    return;
  }
  recipeResponseBuffer_->fill(0U);
  std::size_t recordSize = 0U;
  if (!coffeeroast::encodeRecipeRecord(*recipeResponse_, *recipeResponseBuffer_, recordSize)) {
    sendJson(500, "{\"error\":\"RECIPE_ENCODING_FAILED\"}");
    return;
  }
  server_.sendHeader("Cache-Control", "no-store");
  server_.sendHeader("X-Content-Type-Options", "nosniff");
  server_.sendHeader("X-Recipe-Id", id.data());
  NetworkClient& client = server_.client();
  (void)client.setNoDelay(true);
  server_.setContentLength(recordSize);
  server_.send(200, "application/vnd.coffeeroast.recipe-record", "");
  const bool sent = writeHttpBodyWithinDeadline(client, recipeResponseBuffer_->data(), recordSize);
  if (sent) vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));
  client.stop();
}

void LocalNetworkApi::sendRecipeCurve() {
  if (!httpScratchReady_) return;
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, kRecipeIdCapacity> id{};
  if (!readRecipeId(id)) {
    sendJson(400, "{\"error\":\"RECIPE_ID_REQUIRED\"}");
    return;
  }
  *recipeResponse_ = {};
  const auto result = recipeStore_.get(id.data(), *recipeResponse_);
  if (result != RecipeStoreResult::Ok) {
    sendRecipeMutationResult(result);
    return;
  }
  const std::uint32_t durationMs = recipeResponse_->pointCount == 0U
      ? 0U : recipeResponse_->points[recipeResponse_->pointCount - 1U].timeMs;
  std::size_t used = 0U;
  const auto append = [this, &used](const char* format, const auto... arguments) {
    const int written = std::snprintf(recipeCurveResponse_->data() + used,
                                      recipeCurveResponse_->size() - used,
                                      format, arguments...);
    if (written < 0 || static_cast<std::size_t>(written) >=
                           recipeCurveResponse_->size() - used) {
      return false;
    }
    used += static_cast<std::size_t>(written);
    return true;
  };
  bool responseOk = append("{\"recipeId\":\"%s\",\"durationMs\":%lu,\"points\":[",
                           id.data(), static_cast<unsigned long>(durationMs));
  for (std::size_t index = 0U; responseOk && index < recipeResponse_->pointCount; ++index) {
    responseOk = append("%s[%lu,%.1f]", index == 0U ? "" : ",",
                        static_cast<unsigned long>(recipeResponse_->points[index].timeMs),
                        static_cast<double>(recipeResponse_->points[index].targetC));
  }
  responseOk = responseOk && append("]}");
  if (!responseOk) {
    sendJson(500, "{\"error\":\"RESPONSE_OVERFLOW\"}");
    return;
  }
  NetworkClient& client = server_.client();
  (void)client.setNoDelay(true);
  server_.setContentLength(used);
  server_.send(200, "application/json; charset=utf-8", "");
  bool sent = true;
  if (used > 0U) {
    sent = writeHttpBodyWithinDeadline(
        client, reinterpret_cast<const std::uint8_t*>(recipeCurveResponse_->data()), used);
  }
  if (sent) vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));
  client.stop();
}

void LocalNetworkApi::receiveRecipeUpload() {
  const bool expectedType = server_.hasHeader("Content-Type") &&
      server_.header("Content-Type").startsWith(
          "application/vnd.coffeeroast.recipe-record+hex");
  if (!expectedType) {
    recipeUploadFailed_ = true;
    recipeUploadComplete_ = false;
    if (server_.clientContentLength() >
        static_cast<int>(2U * coffeeroast::kRecipeRecordCapacity)) {
      server_.client().stop();
    }
    return;
  }
  HTTPRaw& raw = server_.raw();
  if (raw.status == RAW_START) {
    if (!httpScratchReady_) {
      recipeUploadFailed_ = true;
      return;
    }
    recipeUploadBuffer_->fill(0U);
    recipeUploadSize_ = 0U;
    recipeUploadHighNibble_ = 0U;
    recipeUploadHighPending_ = false;
    recipeUploadComplete_ = false;
    const int contentLength = server_.clientContentLength();
    recipeUploadFailed_ = contentLength <= 0 || (contentLength & 1) != 0 ||
        contentLength > static_cast<int>(2U * coffeeroast::kRecipeRecordCapacity);
    if (recipeUploadFailed_ &&
        contentLength > static_cast<int>(2U * coffeeroast::kRecipeRecordCapacity)) {
      server_.client().stop();
    }
    return;
  }
  if (raw.status == RAW_ABORTED) {
    recipeUploadFailed_ = true;
    recipeUploadComplete_ = false;
    return;
  }
  if (raw.status == RAW_WRITE && !recipeUploadFailed_) {
    for (std::size_t index = 0U; index < raw.currentSize; ++index) {
      std::uint8_t nibble = 0U;
      if (!decodeHexNibble(static_cast<char>(raw.buf[index]), nibble)) {
        recipeUploadFailed_ = true;
        break;
      }
      if (!recipeUploadHighPending_) {
        recipeUploadHighNibble_ = nibble;
        recipeUploadHighPending_ = true;
      } else {
        if (recipeUploadSize_ >= recipeUploadBuffer_->size()) {
          recipeUploadFailed_ = true;
          break;
        }
        (*recipeUploadBuffer_)[recipeUploadSize_++] =
            static_cast<std::uint8_t>((recipeUploadHighNibble_ << 4U) | nibble);
        recipeUploadHighPending_ = false;
      }
    }
    return;
  }
  if (raw.status == RAW_END) {
    recipeUploadComplete_ = !recipeUploadFailed_ && !recipeUploadHighPending_ &&
        recipeUploadSize_ > 0U;
  }
}

void LocalNetworkApi::sendRecipeUpload() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, kRecipeIdCapacity> id{};
  if (!readRecipeId(id)) {
    sendJson(400, "{\"error\":\"RECIPE_ID_REQUIRED\"}");
    return;
  }
  if (recipeMutationHandler_ == nullptr) {
    sendJson(503, "{\"error\":\"RECIPE_HANDLER_UNAVAILABLE\"}");
    return;
  }
  if (!server_.hasHeader("Content-Type") ||
      !server_.header("Content-Type").startsWith(
          "application/vnd.coffeeroast.recipe-record+hex")) {
    sendJson(415, "{\"error\":\"RECIPE_HEX_CONTENT_TYPE_REQUIRED\"}");
    return;
  }
  if (recipeUploadFailed_ || !recipeUploadComplete_ || recipeUploadSize_ == 0U ||
      recipeUploadSize_ > recipeUploadBuffer_->size()) {
    sendJson(413, "{\"error\":\"INVALID_RECIPE_RECORD_SIZE\"}");
    return;
  }
  if (!httpScratchReady_ || !coffeeroast::decodeRecipeRecord(recipeUploadBuffer_->data(), recipeUploadSize_,
                                       *recipeResponse_)) {
    sendJson(422, "{\"error\":\"INVALID_RECIPE_RECORD\"}");
    return;
  }
  recipeUploadComplete_ = false;
  recipeUploadSize_ = 0U;
  sendRecipeMutationResult(
      recipeMutationHandler_(RecipeMutationAction::Upsert, id.data(), recipeResponse_,
                             usbSelfRequestAllowed()));
}

void LocalNetworkApi::sendRecipeActivate() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, kRecipeIdCapacity> id{};
  if (!readRecipeId(id)) {
    sendJson(400, "{\"error\":\"RECIPE_ID_REQUIRED\"}");
    return;
  }
  sendRecipeMutationResult(recipeMutationHandler_ == nullptr
      ? RecipeStoreResult::StorageUnavailable
      : recipeMutationHandler_(RecipeMutationAction::Activate, id.data(), nullptr,
                               usbSelfRequestAllowed()));
}

void LocalNetworkApi::sendRecipeDelete() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, kRecipeIdCapacity> id{};
  if (!readRecipeId(id)) {
    sendJson(400, "{\"error\":\"RECIPE_ID_REQUIRED\"}");
    return;
  }
  sendRecipeMutationResult(recipeMutationHandler_ == nullptr
      ? RecipeStoreResult::StorageUnavailable
      : recipeMutationHandler_(RecipeMutationAction::Delete, id.data(), nullptr,
                               usbSelfRequestAllowed()));
}

void LocalNetworkApi::sendLogs() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::size_t offset = 0U;
  if (server_.hasArg("offset")) {
    String value = server_.arg("offset");
    bool valid = value.length() > 0U && value.length() <= 3U;
    for (unsigned int index = 0U; valid && index < value.length(); ++index) {
      const char character = value.charAt(index);
      valid = character >= '0' && character <= '9';
      if (valid) offset = offset * 10U + static_cast<std::size_t>(character - '0');
    }
    if (!valid || offset > RoastLogStore::kSummaryCapacity) {
      sendJson(400, "{\"error\":\"INVALID_OFFSET\"}");
      return;
    }
  }
  std::array<RoastLogSummary, RoastLogStore::kSummaryCapacity> summaries{};
  const std::size_t total = roastLogStore_.list(summaries);
  // Keep the list response below the ESP32 HTTP writer's reliable 1 KiB window.
  constexpr std::size_t kPageSize = 3U;
  const std::size_t end = std::min(total, offset + kPageSize);
  const auto storage = roastLogStore_.status();
  FixedJsonBuffer json;
  json.appendFormat("{\"total\":%u,\"offset\":%u,\"storage\":{\"mounted\":%s,"
                    "\"writeHealthy\":%s,\"recoveryOk\":%s,\"recoveryFinalized\":%s,"
                    "\"active\":%s,\"criticalPending\":%s,"
                    "\"usedBytes\":%u,\"totalBytes\":%u,\"droppedSamples\":%lu,"
                    "\"writeFailures\":%lu},\"logs\":[",
                    static_cast<unsigned int>(total), static_cast<unsigned int>(offset),
                    storage.mounted ? "true" : "false", storage.writeHealthy ? "true" : "false",
                    storage.recoveryOk ? "true" : "false",
                    storage.recoveryFinalized ? "true" : "false",
                    storage.active ? "true" : "false",
                    storage.criticalPending ? "true" : "false",
                    static_cast<unsigned int>(storage.usedBytes),
                    static_cast<unsigned int>(storage.totalBytes),
                    static_cast<unsigned long>(storage.droppedSamples),
                    static_cast<unsigned long>(storage.writeFailures));
  for (std::size_t index = offset; index < end; ++index) {
    if (index > offset) json.append(",");
    const auto& summary = summaries[index];
    json.appendFormat("{\"id\":\"%016llx\",\"recipeId\":",
                      static_cast<unsigned long long>(summary.runId));
    json.appendString(summary.recipeId.data());
    json.append(",\"temperatureScale\":");
    json.appendString(summary.temperatureCorrected ? "corrected-v1" : "legacy-raw");
    json.appendFormat(",\"recipeRevision\":%lu,\"frameCount\":%lu,\"sampleCount\":%lu,"
                      "\"durationMs\":%lu,\"endTemperatureC\":%.1f,"
                      "\"bytes\":%lu,\"finished\":%s,\"endReason\":",
                      static_cast<unsigned long>(summary.recipeRevision),
                      static_cast<unsigned long>(summary.frameCount),
                      static_cast<unsigned long>(summary.sampleCount),
                      static_cast<unsigned long>(summary.durationMs),
                      static_cast<double>(summary.endTemperatureMilliC) / 1000.0,
                      static_cast<unsigned long>(summary.fileBytes),
                      summary.finished ? "true" : "false");
    json.appendString(coffeeroast::roastLogEndReasonName(summary.endReason));
    json.append(",\"issue\":");
    json.appendString(scanIssueName(summary.issue));
    json.append("}");
  }
  json.appendFormat("],\"more\":%s,\"nextOffset\":%u}", end < total ? "true" : "false",
                    static_cast<unsigned int>(end));
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendLogAnalysisStatus() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::uint64_t runId = 0U;
  if (!parseLogAnalysisRunId(server_.uri(), runId)) {
    sendJson(400, "{\"error\":\"INVALID_LOG_ID\"}");
    return;
  }
  if (snapshotCopyForHttp().profileCalibrationSession.runId != runId) {
    sendJson(404, "{\"error\":\"LOG_ANALYSIS_NOT_FOUND\"}");
    return;
  }
  sendCalibrationStatus();
}

void LocalNetworkApi::sendLogFrames() {
  if (!httpScratchReady_) return;
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  // The journal is the device-authoritative source for reconnect recovery. It
  // is safe to read during a run because RoastLogStore serializes readers with
  // the writer and rejects a torn/invalid frame.
  String uri = server_.uri();
  constexpr char kPrefix[] = "/api/v1/logs/";
  if (uri.length() != sizeof(kPrefix) - 1U + 16U) {
    sendNotFound();
    return;
  }
  std::uint64_t runId = 0U;
  bool validId = true;
  for (unsigned int index = sizeof(kPrefix) - 1U; index < uri.length(); ++index) {
    const char character = uri.charAt(index);
    std::uint8_t nibble = 0U;
    if (character >= '0' && character <= '9') nibble = static_cast<std::uint8_t>(character - '0');
    else if (character >= 'a' && character <= 'f') nibble = static_cast<std::uint8_t>(character - 'a' + 10U);
    else {
      validId = false;
      break;
    }
    runId = (runId << 4U) | nibble;
  }
  if (!validId || runId == 0U) {
    sendJson(400, "{\"error\":\"INVALID_LOG_ID\"}");
    return;
  }
  std::uint32_t afterSequence = UINT32_MAX;
  if (server_.hasArg("afterSeq")) {
    std::uint64_t parsed = 0U;
    if (!readAfterSequence(parsed) || parsed > UINT32_MAX) {
      sendJson(400, "{\"error\":\"INVALID_AFTER_SEQUENCE\"}");
      return;
    }
    afterSequence = static_cast<std::uint32_t>(parsed);
  }
  std::size_t count = 0U;
  bool more = false;
  const auto readResult =
      roastLogStore_.readFrames(runId, afterSequence, *logResponseFrames_, count, more);
  if (readResult != RoastLogReadResult::Ok) {
    switch (readResult) {
      case RoastLogReadResult::NotFound:
        sendJson(404, "{\"error\":\"LOG_NOT_FOUND\"}");
        break;
      case RoastLogReadResult::Active:
        sendJson(423, "{\"error\":\"LOG_EXPORT_LOCKED_WHILE_CONTROLLER_ACTIVE\"}");
        break;
      case RoastLogReadResult::Corrupt:
        sendJson(409, "{\"error\":\"LOG_CORRUPT\"}");
        break;
      case RoastLogReadResult::StorageUnavailable:
        sendJson(503, "{\"error\":\"LOG_STORAGE_UNAVAILABLE\"}");
        break;
      case RoastLogReadResult::Ok:
        break;
    }
    return;
  }
  const bool binary = server_.hasHeader("Accept") &&
      server_.header("Accept").indexOf("application/vnd.coffeeroast.roastlog-frames") >= 0;
  const std::size_t responseCount = binary ? count : std::min(count, kJsonLogFrameLimit);
  const bool responseMore = more || responseCount < count;
  const std::uint32_t nextAfter = responseCount > 0U
      ? (*logResponseFrames_)[responseCount - 1U].sequence : afterSequence;
  if (binary) {
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> frameBytes{};
    for (std::size_t index = 0U; index < responseCount; ++index) {
      if (!coffeeroast::encodeRoastLogFrame((*logResponseFrames_)[index], frameBytes)) {
        sendJson(500, "{\"error\":\"LOG_ENCODING_FAILED\"}");
        return;
      }
      std::memcpy(logResponseBytes_->data() + index * frameBytes.size(),
                  frameBytes.data(), frameBytes.size());
    }
    char nextHeader[16]{};
    std::snprintf(nextHeader, sizeof(nextHeader), "%lu", static_cast<unsigned long>(nextAfter));
    const std::size_t encodedSize = responseCount * coffeeroast::kRoastLogFrameSize;
    server_.sendHeader("Cache-Control", "no-store");
    server_.sendHeader("X-Next-After-Seq", nextHeader);
    server_.sendHeader("X-More", responseMore ? "true" : "false");
    NetworkClient& client = server_.client();
    (void)client.setNoDelay(true);
    server_.setContentLength(encodedSize);
    server_.send(200, "application/vnd.coffeeroast.roastlog-frames", "");
    const bool sent = encodedSize == 0U ||
        writeHttpBodyWithinDeadline(client, logResponseBytes_->data(), encodedSize);
    if (sent) vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));
    client.stop();
    return;
  }
  FixedJsonBuffer json;
  json.appendFormat("{\"id\":\"%016llx\",\"frames\":[",
                    static_cast<unsigned long long>(runId));
  for (std::size_t index = 0U; index < responseCount; ++index) {
    if (index > 0U) json.append(",");
    appendRoastLogFrame(json, (*logResponseFrames_)[index]);
  }
  json.appendFormat("],\"nextAfterSeq\":%lu,\"more\":%s}",
                    static_cast<unsigned long>(nextAfter),
                    responseMore ? "true" : "false");
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

bool LocalNetworkApi::bearerAuthenticated(
    std::array<char, coffeeroast::kPairingClientIdCapacity>& clientId) {
  clientId.fill('\0');
  coffeeroast::PairingClientRegistry pairingClients{};
  portENTER_CRITICAL(&snapshotMux_);
  pairingClients = snapshot_.pairingClients;
  portEXIT_CRITICAL(&snapshotMux_);
  if (pairingClients.count() == 0U || !server_.hasHeader("Authorization")) {
    pairingClients.clearSensitive();
    return false;
  }
  String authorization = server_.header("Authorization");
  bool validShape = authorization.length() == 71U && authorization.startsWith("Bearer ");
  for (unsigned int index = 7U; validShape && index < authorization.length(); ++index) {
    const char value = authorization.charAt(index);
    validShape = (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
  }

  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digest{};
  bool authenticated = false;
  if (validShape && mbedtls_sha256(reinterpret_cast<const unsigned char*>(authorization.c_str() + 7U), 64U,
                                   digest.data(), 0) == 0) {
    authenticated = pairingClients.authenticate(digest.data(), clientId);
  }
  pairingClients.clearSensitive();
  volatile std::uint8_t* digestBytes = digest.data();
  for (std::size_t index = 0U; index < digest.size(); ++index) digestBytes[index] = 0U;
  for (unsigned int index = 0U; index < authorization.length(); ++index) authorization.setCharAt(index, '\0');
  return authenticated;
}

bool LocalNetworkApi::usbSelfRequestAllowed() {
  const IPAddress remote = server_.client().remoteIP();
  const bool localInterfaceSelfRequest = remote == IPAddress(127U, 0U, 0U, 1U) ||
      (WiFi.status() == WL_CONNECTED && remote == WiFi.localIP()) ||
      (recoveryApAvailable() && remote == WiFi.softAPIP());
  return localInterfaceSelfRequest && server_.hasHeader("X-CoffeeRoast-Web") &&
         server_.header("X-CoffeeRoast-Web") == "1";
}

bool LocalNetworkApi::localWebRequestAllowed() {
  if (usbSelfRequestAllowed()) return true;
  const IPAddress remote = server_.client().remoteIP();
  if (!config_.localWebControlEnabled || WiFi.status() != WL_CONNECTED) return false;
  const IPAddress local = WiFi.localIP();
  const IPAddress mask = WiFi.subnetMask();
  for (std::size_t index = 0U; index < 4U; ++index) {
    if ((remote[index] & mask[index]) != (local[index] & mask[index])) return false;
  }
  return true;
}

bool LocalNetworkApi::autoEnrolledBearerAuthenticated(const char* clientId) {
  if (!config_.autoEnrollmentEnabled || autoEnrollAuthenticateHandler_ == nullptr ||
      clientId == nullptr || !server_.hasHeader("Authorization")) {
    return false;
  }
  String authorization = server_.header("Authorization");
  bool validShape = authorization.length() == 71U && authorization.startsWith("Bearer ");
  for (unsigned int index = 7U; validShape && index < authorization.length(); ++index) {
    const char value = authorization.charAt(index);
    validShape = (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
  }
  std::array<char, 65> token{};
  if (validShape) authorization.substring(7U).toCharArray(token.data(), token.size());
  const bool authenticated = validShape && autoEnrollAuthenticateHandler_(clientId, token.data());
  volatile char* tokenBytes = token.data();
  for (std::size_t index = 0U; index < token.size(); ++index) tokenBytes[index] = '\0';
  for (unsigned int index = 0U; index < authorization.length(); ++index) {
    authorization.setCharAt(index, '\0');
  }
  return authenticated;
}

bool LocalNetworkApi::enrollmentClientAllowed() {
  const IPAddress remote = server_.client().remoteIP();
  const auto sameSubnet = [](const IPAddress& left, const IPAddress& right,
                             const IPAddress& mask) {
    for (std::size_t index = 0U; index < 4U; ++index) {
      if ((left[index] & mask[index]) != (right[index] & mask[index])) return false;
    }
    return true;
  };
  if (WiFi.status() == WL_CONNECTED &&
      sameSubnet(remote, WiFi.localIP(), WiFi.subnetMask())) {
    return true;
  }
  if (recoveryApAvailable()) {
    const IPAddress apMask(255U, 255U, 255U, 0U);
    return sameSubnet(remote, WiFi.softAPIP(), apMask);
  }
  return false;
}

bool LocalNetworkApi::enrollmentRateAllowed(std::uint32_t nowMs) {
  if (autoEnrollRateUpdatedMs_ == 0U) {
    autoEnrollRateUpdatedMs_ = nowMs;
  } else {
    const std::uint32_t elapsed = nowMs - autoEnrollRateUpdatedMs_;
    const std::uint32_t refill = elapsed / 1'000U;
    if (refill > 0U) {
      const std::uint32_t tokens = static_cast<std::uint32_t>(autoEnrollRateTokens_) + refill;
      autoEnrollRateTokens_ = static_cast<std::uint8_t>(tokens > 4U ? 4U : tokens);
      autoEnrollRateUpdatedMs_ += refill * 1'000U;
    }
  }
  if (autoEnrollRateTokens_ == 0U) return false;
  --autoEnrollRateTokens_;
  return true;
}

bool LocalNetworkApi::authenticatedClientHeader(
    std::array<char, coffeeroast::kControlClientIdCapacity>& clientId) {
  if (localWebRequestAllowed()) {
    clientId.fill('\0');
    std::strncpy(clientId.data(), "local-web", clientId.size() - 1U);
    return true;
  }
  if (!readIdentifierHeader("X-Client-Id", clientId.data(), clientId.size())) return false;
  std::array<char, coffeeroast::kPairingClientIdCapacity> authenticatedId{};
  if (bearerAuthenticated(authenticatedId) &&
      std::strncmp(authenticatedId.data(), clientId.data(), authenticatedId.size()) == 0) {
    return true;
  }
  if (autoEnrolledBearerAuthenticated(clientId.data())) return true;
  clientId.fill('\0');
  return false;
}

void LocalNetworkApi::sendPairingRequired() {
  std::size_t pairedClientCount = 0U;
  portENTER_CRITICAL(&snapshotMux_);
  pairedClientCount = snapshot_.pairingClients.count();
  portEXIT_CRITICAL(&snapshotMux_);
  server_.sendHeader("WWW-Authenticate", "Bearer realm=\"CoffeeRoast\"");
  if (config_.autoEnrollmentEnabled || pairedClientCount > 0U) {
    sendJson(401, "{\"error\":\"TOKEN_REQUIRED\"}");
  } else {
    sendJson(401, "{\"error\":\"PAIRING_REQUIRED\"}");
  }
}

bool LocalNetworkApi::provisioningAuthorized() {
  const auto& api = snapshotCopyForHttp();
  if (!api.recoveryApActive) {
    std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
    if (authenticatedClientHeader(clientId)) return true;
    sendPairingRequired();
    return false;
  }
  if (!server_.hasHeader("X-Recovery-Code")) {
    sendJson(401, "{\"error\":\"RECOVERY_CODE_REQUIRED\"}");
    return false;
  }
  String code = server_.header("X-Recovery-Code");
  bool codeShape = code.length() >= 8U && code.length() <= 32U;
  for (unsigned int index = 0U; codeShape && index < code.length(); ++index) {
    const char value = code.charAt(index);
    codeShape = (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
                (value >= '0' && value <= '9');
  }
  std::array<std::uint8_t, 32> digest{};
  const bool valid = codeShape &&
      mbedtls_sha256(reinterpret_cast<const unsigned char*>(code.c_str()), code.length(),
                     digest.data(), 0) == 0 &&
      coffeeroast::constantTimeEqual(digest.data(), api.recoveryCodeDigest.data(), digest.size());
  volatile std::uint8_t* digestBytes = digest.data();
  for (std::size_t index = 0U; index < digest.size(); ++index) digestBytes[index] = 0U;
  for (unsigned int index = 0U; index < code.length(); ++index) code.setCharAt(index, '\0');
  if (!valid) sendJson(401, "{\"error\":\"RECOVERY_CODE_INVALID\"}");
  return valid;
}

bool LocalNetworkApi::wifiScanAuthorized() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (authenticatedClientHeader(clientId)) return true;
  // Recovery AP clients may not have enrolled yet. Keep the bounded setup-code
  // fallback there without forcing normal LAN/app clients through admin pairing.
  if (recoveryApAvailable()) return provisioningAuthorized();
  sendPairingRequired();
  return false;
}

void LocalNetworkApi::sendRecoveryWifi() {
  if (recoveryWifiHandler_ == nullptr) {
    sendJson(503, "{\"error\":\"WIFI_CONFIGURATION_UNAVAILABLE\"}");
    return;
  }
  if (!provisioningAuthorized()) return;
  if (!server_.hasHeader("X-Wifi-Ssid-Encoded") ||
      !server_.hasHeader("X-Wifi-Passphrase")) {
    sendJson(400, "{\"error\":\"WIFI_SSID_AND_PASSPHRASE_REQUIRED\"}");
    return;
  }
  String ssid = server_.header("X-Wifi-Ssid-Encoded");
  String passphrase = server_.header("X-Wifi-Passphrase");
  coffeeroast::WifiCredentials credentials{};
  const bool ssidDecoded = ssid.length() <= 96U &&
      coffeeroast::decodePercentEncoded(ssid.c_str(), ssid.length(),
                                        credentials.ssid.data(), credentials.ssid.size());
  if (passphrase.length() < credentials.passphrase.size()) {
    std::memcpy(credentials.passphrase.data(), passphrase.c_str(), passphrase.length());
  }
  const bool credentialsValid = ssidDecoded && coffeeroast::validWifiCredentials(credentials);
  const bool accepted = credentialsValid &&
      recoveryWifiHandler_(RecoveryWifiAction::Configure, credentials);
  volatile char* passBytes = credentials.passphrase.data();
  for (std::size_t index = 0U; index < credentials.passphrase.size(); ++index) passBytes[index] = '\0';
  for (unsigned int index = 0U; index < passphrase.length(); ++index) passphrase.setCharAt(index, '\0');
  if (!credentialsValid) {
    sendJson(422, "{\"error\":\"WIFI_CREDENTIALS_INVALID\"}");
  } else if (!accepted) {
    sendJson(409, "{\"error\":\"WIFI_CONFIGURATION_BUSY\"}");
  } else {
    sendJson(202, "{\"accepted\":true,\"status\":\"WIFI_TEST_STARTED\"}");
  }
}

void LocalNetworkApi::forgetRecoveryWifi() {
  if (recoveryWifiHandler_ == nullptr) {
    sendJson(503, "{\"error\":\"WIFI_CONFIGURATION_UNAVAILABLE\"}");
    return;
  }
  if (!provisioningAuthorized()) return;
  const coffeeroast::WifiCredentials empty{};
  if (!recoveryWifiHandler_(RecoveryWifiAction::Forget, empty)) {
    sendJson(409, "{\"error\":\"WIFI_CONFIGURATION_BUSY\"}");
    return;
  }
  sendJson(202, "{\"accepted\":true,\"status\":\"WIFI_FORGET_PENDING\"}");
}

void LocalNetworkApi::startRecoveryWifiScan() {
  if (recoveryWifiScanHandler_ == nullptr) {
    sendJson(503, "{\"error\":\"WIFI_SCAN_UNAVAILABLE\"}");
    return;
  }
  if (!wifiScanAuthorized()) return;
  if (!recoveryWifiScanHandler_()) {
    sendJson(409, "{\"error\":\"WIFI_SCAN_BUSY\"}");
    return;
  }
  sendJson(202, "{\"accepted\":true,\"status\":\"WIFI_SCAN_STARTED\"}");
}

void LocalNetworkApi::sendRecoveryWifiScan() {
  if (!wifiScanAuthorized()) return;
  const auto& api = snapshotCopyForHttp();
  FixedJsonBuffer json;
  json.appendFormat("{\"pending\":%s,\"valid\":%s,\"networks\":[",
                    api.recoveryWifiScanPending ? "true" : "false",
                    api.recoveryWifiScanValid ? "true" : "false");
  const std::size_t count = std::min<std::size_t>(api.recoveryWifiNetworkCount, 8U);
  for (std::size_t index = 0U; index < count; ++index) {
    if (index > 0U) json.append(",");
    json.append("{\"ssid\":");
    json.appendString(api.recoveryWifiNetworks[index].ssid.data());
    json.appendFormat(",\"rssiDbm\":%ld,\"encrypted\":%s}",
                      static_cast<long>(api.recoveryWifiNetworks[index].rssiDbm),
                      api.recoveryWifiNetworks[index].encrypted ? "true" : "false");
  }
  json.append("]}");
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendPairingExchange() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (pairingExchangeHandler_ == nullptr ||
      !readIdentifierHeader("X-Client-Id", clientId.data(), clientId.size()) ||
      !server_.hasHeader("X-Pairing-Code")) {
    sendJson(400, "{\"error\":\"CLIENT_ID_AND_PAIRING_CODE_REQUIRED\"}");
    return;
  }
  String codeHeader = server_.header("X-Pairing-Code");
  bool validShape = codeHeader.length() == 32U;
  for (unsigned int index = 0U; validShape && index < codeHeader.length(); ++index) {
    const char value = codeHeader.charAt(index);
    validShape = (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
  }
  std::array<char, 33> pairingCode{};
  if (validShape) codeHeader.toCharArray(pairingCode.data(), pairingCode.size());
  for (unsigned int index = 0U; index < codeHeader.length(); ++index) codeHeader.setCharAt(index, '\0');
  std::array<char, 65> issuedToken{};
  const bool issued = validShape && pairingExchangeHandler_(clientId.data(), pairingCode.data(), issuedToken);
  volatile char* codeBytes = pairingCode.data();
  for (std::size_t index = 0U; index < pairingCode.size(); ++index) codeBytes[index] = '\0';
  if (!issued) {
    volatile char* tokenBytes = issuedToken.data();
    for (std::size_t index = 0U; index < issuedToken.size(); ++index) tokenBytes[index] = '\0';
    sendJson(403, "{\"error\":\"PAIRING_EXCHANGE_FAILED\"}");
    return;
  }
  revokeClientSession(clientId.data());
  FixedJsonBuffer json;
  json.append("{\"ok\":true,\"clientId\":");
  json.appendString(clientId.data());
  json.append(",\"tokenType\":\"Bearer\",\"token\":");
  json.appendString(issuedToken.data());
  json.append("}");
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
  json.clearSensitive();
  volatile char* tokenBytes = issuedToken.data();
  for (std::size_t index = 0U; index < issuedToken.size(); ++index) tokenBytes[index] = '\0';
}

void LocalNetworkApi::sendAutoEnroll() {
  if (!config_.autoEnrollmentEnabled || autoEnrollIssueHandler_ == nullptr) {
    sendJson(503, "{\"error\":\"AUTO_ENROLLMENT_UNAVAILABLE\"}");
    return;
  }
  if (!enrollmentClientAllowed()) {
    sendJson(403, "{\"error\":\"LOCAL_CLIENT_REQUIRED\"}");
    return;
  }
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!readIdentifierHeader("X-Client-Id", clientId.data(), clientId.size())) {
    sendJson(400, "{\"error\":\"CLIENT_ID_REQUIRED\"}");
    return;
  }
  if (!enrollmentRateAllowed(millis())) {
    sendJson(429, "{\"error\":\"AUTO_ENROLLMENT_RATE_LIMITED\"}");
    return;
  }
  std::array<char, 65> issuedToken{};
  const bool issued = autoEnrollIssueHandler_(clientId.data(), issuedToken);
  bool tokenShape = issued && issuedToken[64] == '\0';
  for (std::size_t index = 0U; tokenShape && index < 64U; ++index) {
    const char value = issuedToken[index];
    tokenShape = (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
  }
  if (!tokenShape) {
    volatile char* tokenBytes = issuedToken.data();
    for (std::size_t index = 0U; index < issuedToken.size(); ++index) tokenBytes[index] = '\0';
    sendJson(503, "{\"error\":\"AUTO_ENROLLMENT_FAILED\"}");
    return;
  }
  revokeClientSession(clientId.data());
  FixedJsonBuffer json;
  json.append("{\"token\":");
  json.appendString(issuedToken.data());
  json.append(",\"scope\":\"full-access\",\"persistent\":true}");
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
  json.clearSensitive();
  volatile char* tokenBytes = issuedToken.data();
  for (std::size_t index = 0U; index < issuedToken.size(); ++index) tokenBytes[index] = '\0';
}

void LocalNetworkApi::sendAuthCheck() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  FixedJsonBuffer json;
  json.append("{\"ok\":true,\"authenticated\":true,\"clientId\":");
  json.appendString(clientId.data());
  json.append("}");
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

bool LocalNetworkApi::readIdentifierHeader(const char* name, char* destination, std::size_t capacity) {
  if (name == nullptr || destination == nullptr || capacity < 2U || !server_.hasHeader(name)) return false;
  String value = server_.header(name);
  const bool fits = value.length() > 0U && value.length() < capacity;
  if (fits) value.toCharArray(destination, capacity);
  else destination[0] = '\0';
  const bool valid = fits && coffeeroast::validControlIdentifier(destination, capacity);
  for (unsigned int index = 0U; index < value.length(); ++index) value.setCharAt(index, '\0');
  return valid;
}

bool LocalNetworkApi::readLeaseToken(std::uint64_t& token) {
  token = 0U;
  if (!server_.hasHeader("X-Control-Lease")) return false;
  String value = server_.header("X-Control-Lease");
  bool valid = value.length() == 16U;
  for (unsigned int index = 0U; valid && index < value.length(); ++index) {
    const char character = value.charAt(index);
    std::uint8_t nibble = 0U;
    if (character >= '0' && character <= '9') nibble = static_cast<std::uint8_t>(character - '0');
    else if (character >= 'a' && character <= 'f') nibble = static_cast<std::uint8_t>(character - 'a' + 10);
    else {
      valid = false;
      break;
    }
    token = (token << 4U) | nibble;
  }
  for (unsigned int index = 0U; index < value.length(); ++index) value.setCharAt(index, '\0');
  if (!valid || token == 0U) {
    token = 0U;
    return false;
  }
  return true;
}

void LocalNetworkApi::sendLeaseAcquire() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::uint64_t proposedToken = 0U;
  esp_fill_random(&proposedToken, sizeof(proposedToken));
  if (proposedToken == 0U) proposedToken = 1U;
  coffeeroast::LeaseAcquireResult result{};
  portENTER_CRITICAL(&controlStateMux_);
  result = controlLease_.acquire(millis(), clientId.data(), proposedToken);
  portEXIT_CRITICAL(&controlStateMux_);
  if (result == coffeeroast::LeaseAcquireResult::Busy) {
    sendJson(409, "{\"error\":\"LEASE_BUSY\"}");
    return;
  }
  if (result == coffeeroast::LeaseAcquireResult::Invalid) {
    sendJson(400, "{\"error\":\"LEASE_INVALID\"}");
    return;
  }
  if (result == coffeeroast::LeaseAcquireResult::Existing) {
    std::uint64_t existingToken = 0U;
    bool renewed = false;
    const bool sharedLocalWebClient =
        localWebRequestAllowed() && std::strcmp(clientId.data(), "local-web") == 0;
    if (sharedLocalWebClient) {
      portENTER_CRITICAL(&controlStateMux_);
      existingToken = controlLease_.token();
      renewed = controlLease_.validateAndRenew(millis(), clientId.data(), existingToken);
      portEXIT_CRITICAL(&controlStateMux_);
    } else if (readLeaseToken(existingToken)) {
      portENTER_CRITICAL(&controlStateMux_);
      renewed = controlLease_.validateAndRenew(millis(), clientId.data(), existingToken);
      portEXIT_CRITICAL(&controlStateMux_);
    }
    if (!renewed) {
      sendJson(409, "{\"error\":\"LEASE_BUSY\"}");
      return;
    }
  }
  std::uint64_t issuedToken = 0U;
  std::uint32_t remainingMs = 0U;
  portENTER_CRITICAL(&controlStateMux_);
  issuedToken = controlLease_.token();
  remainingMs = controlLease_.remainingMs(millis());
  portEXIT_CRITICAL(&controlStateMux_);
  FixedJsonBuffer json;
  json.appendFormat("{\"ok\":true,\"lease\":\"%016llx\",\"expiresInMs\":%lu,\"existing\":%s}",
                    static_cast<unsigned long long>(issuedToken),
                    static_cast<unsigned long>(remainingMs),
                    result == coffeeroast::LeaseAcquireResult::Existing ? "true" : "false");
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendLeaseHeartbeat() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::uint64_t token = 0U;
  bool renewed = false;
  std::uint32_t remainingMs = 0U;
  if (readLeaseToken(token)) {
    portENTER_CRITICAL(&controlStateMux_);
    renewed = controlLease_.validateAndRenew(millis(), clientId.data(), token);
    remainingMs = renewed ? controlLease_.remainingMs(millis()) : 0U;
    portEXIT_CRITICAL(&controlStateMux_);
  }
  if (!renewed) {
    sendJson(409, "{\"error\":\"LEASE_INVALID_OR_EXPIRED\"}");
    return;
  }
  FixedJsonBuffer json;
  json.appendFormat("{\"ok\":true,\"expiresInMs\":%lu}",
                    static_cast<unsigned long>(remainingMs));
  sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendLeaseRelease() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::uint64_t token = 0U;
  bool released = false;
  if (readLeaseToken(token)) {
    portENTER_CRITICAL(&controlStateMux_);
    released = controlLease_.release(millis(), clientId.data(), token);
    portEXIT_CRITICAL(&controlStateMux_);
  }
  if (!released) {
    sendJson(409, "{\"error\":\"LEASE_INVALID_OR_EXPIRED\"}");
    return;
  }
  sendJson(200, "{\"ok\":true,\"released\":true}");
}

void LocalNetworkApi::sendMqttStatus() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  coffeeroast::MqttConfig config{};
  bool bridgeEnabled = false;
  bool connected = false;
  bool pending = false;
  portENTER_CRITICAL(&snapshotMux_);
  config = mqttConfig_;
  bridgeEnabled = mqttBridgeEnabled_;
  connected = mqttConnected_;
  pending = mqttPersistencePending_;
  portEXIT_CRITICAL(&snapshotMux_);
  const bool hasPassword = config.password[0] != '\0';
  FixedJsonBuffer json;
  json.appendFormat("{\"enabled\":%s,\"bridgeEnabled\":%s,\"connected\":%s,"
                    "\"persistencePending\":%s,\"remoteStartEnabled\":false,"
                    "\"hasPassword\":%s,\"brokerUri\":",
                    config.enabled ? "true" : "false", bridgeEnabled ? "true" : "false",
                    connected ? "true" : "false", pending ? "true" : "false",
                    hasPassword ? "true" : "false");
  json.appendString(config.brokerUri.data());
  json.append(",\"username\":");
  json.appendString(config.username.data());
  json.append(",\"discoveryPrefix\":");
  json.appendString(config.discoveryPrefix.data());
  json.append("}");
  coffeeroast::clearMqttPassword(config);
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::handleMqttConfig() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
  std::uint64_t leaseToken = 0U;
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  if (!readLeaseToken(leaseToken) ||
      !readIdentifierHeader("X-Request-Id", requestId.data(), requestId.size())) {
    sendJson(409, "{\"error\":\"LEASE_OR_REQUEST_ID_REQUIRED\"}");
    return;
  }
  if (!server_.hasHeader("X-MQTT-Enabled") || !server_.hasHeader("X-MQTT-Broker") ||
      !server_.hasHeader("X-MQTT-Username") ||
      !server_.hasHeader("X-MQTT-Discovery-Prefix")) {
    sendJson(400, "{\"error\":\"MQTT_CONFIG_REQUIRED\"}");
    return;
  }
  coffeeroast::MqttConfig candidate{};
  portENTER_CRITICAL(&snapshotMux_);
  candidate = mqttConfig_;
  portEXIT_CRITICAL(&snapshotMux_);
  const String enabled = server_.header("X-MQTT-Enabled");
  if (enabled == "true") candidate.enabled = true;
  else if (enabled == "false") candidate.enabled = false;
  else {
    coffeeroast::clearMqttPassword(candidate);
    sendJson(400, "{\"error\":\"INVALID_MQTT_CONFIG\"}");
    return;
  }
  const auto copyHeader = [this](const char* name, auto& destination) {
    const String value = server_.header(name);
    if (value.length() >= destination.size()) return false;
    destination.fill('\0');
    std::memcpy(destination.data(), value.c_str(), value.length());
    return true;
  };
  if (!copyHeader("X-MQTT-Broker", candidate.brokerUri) ||
      !copyHeader("X-MQTT-Username", candidate.username) ||
      !copyHeader("X-MQTT-Discovery-Prefix", candidate.discoveryPrefix)) {
    coffeeroast::clearMqttPassword(candidate);
    sendJson(400, "{\"error\":\"INVALID_MQTT_CONFIG\"}");
    return;
  }
  const bool passwordProvided = server_.hasHeader("X-MQTT-Password");
  const bool clearPassword = server_.header("X-MQTT-Clear-Password") == "true";
  if ((passwordProvided && clearPassword) ||
      (passwordProvided && !copyHeader("X-MQTT-Password", candidate.password))) {
    coffeeroast::clearMqttPassword(candidate);
    sendJson(400, "{\"error\":\"INVALID_MQTT_PASSWORD_UPDATE\"}");
    return;
  }
  if (clearPassword) coffeeroast::clearMqttPassword(candidate);
  const auto validation = coffeeroast::validateMqttConfig(candidate);
  if (validation != coffeeroast::MqttConfigError::None) {
    FixedJsonBuffer json;
    json.append("{\"error\":");
    json.appendString(coffeeroast::mqttConfigErrorName(validation));
    json.append("}");
    coffeeroast::clearMqttPassword(candidate);
    sendJson(400, json.ok() ? json.data() : "{\"error\":\"INVALID_MQTT_CONFIG\"}");
    return;
  }
  const bool accepted = mqttConfigHandler_ != nullptr &&
      mqttConfigHandler_(candidate, clientId.data(), leaseToken);
  coffeeroast::clearMqttPassword(candidate);
  if (!accepted) {
    sendJson(503, "{\"error\":\"MQTT_APPLY_FAILED\"}");
    return;
  }
  sendJson(200, "{\"ok\":true,\"remoteStartEnabled\":false}");
}

bool LocalNetworkApi::readOtaManifest(
    coffeeroast::OtaManifest& manifest, std::array<std::uint8_t, 80>& signature,
    std::size_t& signatureLength) {
  manifest = {};
  signature.fill(0U);
  signatureLength = 0U;
  std::uint32_t schema = 0U;
  std::uint32_t protocol = 0U;
  std::uint32_t imageSize = 0U;
  if (!server_.hasHeader("X-OTA-Schema") || !server_.hasHeader("X-OTA-Protocol") ||
      !server_.hasHeader("X-OTA-Image-Size") || !server_.hasHeader("X-OTA-Image-SHA256") ||
      !server_.hasHeader("X-OTA-Manifest-Signature") ||
      !parseDecimal(server_.header("X-OTA-Schema"), UINT16_MAX, schema) || schema != 1U ||
      !parseDecimal(server_.header("X-OTA-Protocol"), UINT16_MAX, protocol) || protocol == 0U ||
      !parseDecimal(server_.header("X-OTA-Image-Size"), UINT32_MAX, imageSize) ||
      !readIdentifierHeader("X-OTA-Hardware", manifest.hardwareId.data(),
                            manifest.hardwareId.size()) ||
      !readIdentifierHeader("X-OTA-Version", manifest.firmwareVersion.data(),
                            manifest.firmwareVersion.size())) {
    return false;
  }
  const String digest = server_.header("X-OTA-Image-SHA256");
  if (digest.length() != coffeeroast::kOtaSha256Size * 2U) return false;
  for (std::size_t index = 0U; index < manifest.signedImageSha256.size(); ++index) {
    std::uint8_t high = 0U;
    std::uint8_t low = 0U;
    if (!decodeHexNibble(digest[index * 2U], high) ||
        !decodeHexNibble(digest[index * 2U + 1U], low)) return false;
    manifest.signedImageSha256[index] = static_cast<std::uint8_t>((high << 4U) | low);
  }
  String encodedSignature = server_.header("X-OTA-Manifest-Signature");
  if (encodedSignature.length() < 12U || encodedSignature.length() > 128U ||
      mbedtls_base64_decode(signature.data(), signature.size(), &signatureLength,
                            reinterpret_cast<const unsigned char*>(encodedSignature.c_str()),
                            encodedSignature.length()) != 0 ||
      signatureLength < 8U || signatureLength > signature.size()) {
    for (unsigned int index = 0U; index < encodedSignature.length(); ++index) {
      encodedSignature.setCharAt(index, '\0');
    }
    return false;
  }
  for (unsigned int index = 0U; index < encodedSignature.length(); ++index) {
    encodedSignature.setCharAt(index, '\0');
  }
  manifest.schemaVersion = static_cast<std::uint16_t>(schema);
  manifest.protocolVersion = static_cast<std::uint16_t>(protocol);
  manifest.signedImageSize = imageSize;
  manifest.signatureSize = coffeeroast::kOtaPaddedSignatureSize;
  return true;
}

void LocalNetworkApi::sendOtaStatus() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  const OtaInstallStatus status = otaInstaller_.status();
  const auto& api = snapshotCopyForHttp();
  FixedJsonBuffer json;
  json.appendFormat("{\"active\":%s,\"complete\":%s,\"expectedBytes\":%lu,"
                    "\"writtenBytes\":%lu,\"progressPermille\":%lu,\"policyError\":",
                    status.active ? "true" : "false", status.complete ? "true" : "false",
                    static_cast<unsigned long>(status.expectedBytes),
                    static_cast<unsigned long>(status.writtenBytes),
                    static_cast<unsigned long>(status.expectedBytes == 0U ? 0U :
                        (static_cast<std::uint64_t>(status.writtenBytes) * 1000U) /
                            status.expectedBytes));
  json.appendString(coffeeroast::otaPolicyErrorName(otaPolicyError_));
  json.append(",\"installError\":");
  json.appendString(otaInstallErrorName(status.error));
  json.appendFormat(",\"rollbackBuildCapable\":%s,\"rollbackHilVerified\":false,"
                    "\"bootValidationPending\":%s,"
                    "\"rollbackMode\":",
                    config_.bootloaderRollbackBuildEnabled ? "true" : "false",
                    api.otaBootValidationPending ? "true" : "false");
  json.appendString(config_.bootloaderRollbackBuildEnabled
                        ? "bootloader-pending-verify"
                        : "unavailable");
  json.append("}");
  if (!json.ok()) sendJson(500, "{\"error\":\"JSON_OVERFLOW\"}");
  else sendJson(200, json.data());
}

void LocalNetworkApi::receiveOtaUpload() {
  HTTPUpload& upload = server_.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaUploadAccepted_ = false;
    otaUploadCompleted_ = false;
    otaUploadHttpStatus_ = 400;
    otaUploadStage_ = "START";
    otaManifestCanonicalFingerprint_ = 0U;
    otaManifestSignatureFingerprint_ = 0U;
    otaManifestSignatureLength_ = 0U;
    otaPolicyError_ = coffeeroast::OtaPolicyError::InvalidManifest;
    otaLeaseToken_ = 0U;
    otaClientId_.fill('\0');
    otaManifest_ = {};
    std::array<std::uint8_t, 80> manifestSignature{};
    std::size_t manifestSignatureLength = 0U;
    std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
    std::array<char, coffeeroast::kControlClientIdCapacity> authenticatedId{};
    if (!readIdentifierHeader("X-Client-Id", otaClientId_.data(), otaClientId_.size()) ||
        !readLeaseToken(otaLeaseToken_) ||
        !readIdentifierHeader("X-Request-Id", requestId.data(), requestId.size())) {
      otaUploadHttpStatus_ = 401;
      otaUploadStage_ = "REQUEST_HEADERS";
      return;
    }
    const bool directTokenAuthenticated =
        authenticatedClientHeader(authenticatedId) &&
        std::strncmp(authenticatedId.data(), otaClientId_.data(),
                     authenticatedId.size()) == 0;
    const bool leaseAuthenticated =
        validateQueuedControl(otaClientId_.data(), otaLeaseToken_);
    authenticatedId.fill('\0');
    if (!directTokenAuthenticated && !leaseAuthenticated) {
      otaUploadHttpStatus_ = 401;
      otaUploadStage_ = "AUTH";
      return;
    }
    if (!readOtaManifest(otaManifest_, manifestSignature, manifestSignatureLength)) {
      otaUploadStage_ = "MANIFEST_HEADERS";
      return;
    }
    char canonical[coffeeroast::kOtaCanonicalManifestCapacity]{};
    std::size_t canonicalLength = 0U;
    if (coffeeroast::canonicalizeOtaManifest(
            otaManifest_, canonical, sizeof(canonical), canonicalLength)) {
      otaManifestCanonicalFingerprint_ = sha256Fingerprint(
          reinterpret_cast<const std::uint8_t*>(canonical), canonicalLength);
    }
    otaManifestSignatureFingerprint_ =
        sha256Fingerprint(manifestSignature.data(), manifestSignatureLength);
    otaManifestSignatureLength_ = manifestSignatureLength;
    if (!otaInstaller_.verifyManifestSignature(
            otaManifest_, manifestSignature.data(), manifestSignatureLength)) {
      otaUploadHttpStatus_ = 403;
      otaUploadStage_ = "MANIFEST_SIGNATURE";
      return;
    }
    if (otaLifecycleHandler_ == nullptr) {
      otaUploadHttpStatus_ = 503;
      otaUploadStage_ = "LIFECYCLE_UNAVAILABLE";
      return;
    }
    otaPolicyError_ = otaLifecycleHandler_(OtaLifecycleAction::Authorize, otaManifest_,
                                           otaClientId_.data(), otaLeaseToken_);
    if (otaPolicyError_ != coffeeroast::OtaPolicyError::None) {
      otaUploadHttpStatus_ = 409;
      otaUploadStage_ = "POLICY";
      return;
    }
    if (!otaInstaller_.begin(otaManifest_)) {
      otaUploadHttpStatus_ = 500;
      otaUploadStage_ = "INSTALL_BEGIN";
      (void)otaLifecycleHandler_(OtaLifecycleAction::Failed, otaManifest_,
                                 otaClientId_.data(), otaLeaseToken_);
      return;
    }
    otaUploadAccepted_ = true;
    otaUploadStage_ = "WRITING";
    otaUploadHttpStatus_ = 500;
    return;
  }
  if (!otaUploadAccepted_) return;
  if (upload.status == UPLOAD_FILE_WRITE) {
    if (!otaInstaller_.write(upload.buf, upload.currentSize)) {
      otaUploadAccepted_ = false;
      otaUploadHttpStatus_ = 422;
      (void)otaLifecycleHandler_(OtaLifecycleAction::Failed, otaManifest_,
                                 otaClientId_.data(), otaLeaseToken_);
    }
    return;
  }
  if (upload.status == UPLOAD_FILE_END) {
    const bool imageFinished = otaInstaller_.finish();
    otaUploadAccepted_ = false;
    otaUploadCompleted_ = false;
    if (!imageFinished) {
      otaUploadHttpStatus_ = 422;
      (void)otaLifecycleHandler_(OtaLifecycleAction::Failed, otaManifest_,
                                 otaClientId_.data(), otaLeaseToken_);
      return;
    }
    otaPolicyError_ = otaLifecycleHandler_(OtaLifecycleAction::Complete, otaManifest_,
                                           otaClientId_.data(), otaLeaseToken_);
    otaUploadCompleted_ = otaPolicyError_ == coffeeroast::OtaPolicyError::None;
    otaUploadHttpStatus_ = otaUploadCompleted_ ? 201 : 503;
    return;
  }
  if (upload.status == UPLOAD_FILE_ABORTED) {
    otaInstaller_.abort();
    otaUploadAccepted_ = false;
    otaUploadHttpStatus_ = 499;
    (void)otaLifecycleHandler_(OtaLifecycleAction::Failed, otaManifest_,
                               otaClientId_.data(), otaLeaseToken_);
  }
}

void LocalNetworkApi::sendOtaUpload() {
  const OtaInstallStatus status = otaInstaller_.status();
  FixedJsonBuffer json;
  json.appendFormat("{\"accepted\":%s,\"rebootPending\":%s,\"writtenBytes\":%lu,"
                    "\"policyError\":",
                    otaUploadCompleted_ ? "true" : "false",
                    otaUploadCompleted_ ? "true" : "false",
                    static_cast<unsigned long>(status.writtenBytes));
  json.appendString(coffeeroast::otaPolicyErrorName(otaPolicyError_));
  json.append(",\"stage\":");
  json.appendString(otaUploadStage_);
  json.appendFormat(",\"canonicalFingerprint\":\"%08lx\","
                    "\"signatureFingerprint\":\"%08lx\",\"signatureLength\":%lu,"
                    "\"manifestVerifyResult\":%d",
                    static_cast<unsigned long>(otaManifestCanonicalFingerprint_),
                    static_cast<unsigned long>(otaManifestSignatureFingerprint_),
                    static_cast<unsigned long>(otaManifestSignatureLength_),
                    otaInstaller_.manifestVerifyResult());
  json.append(",\"installError\":");
  json.appendString(otaInstallErrorName(status.error));
  json.appendFormat(",\"rollbackBuildCapable\":%s,\"rollbackHilVerified\":false,"
                    "\"rollbackMode\":",
                    config_.bootloaderRollbackBuildEnabled ? "true" : "false");
  json.appendString(config_.bootloaderRollbackBuildEnabled
                        ? "bootloader-pending-verify"
                        : "unavailable");
  json.append("}");
  const int responseStatus = otaUploadHttpStatus_;
  otaLeaseToken_ = 0U;
  if (!json.ok()) sendJson(500, "{\"error\":\"JSON_OVERFLOW\"}");
  else sendJson(responseStatus, json.data());
}

void LocalNetworkApi::updateTemperatureCorrection(unsigned factorMilli, float rawC,
    bool valid, bool pending, bool failed, bool calibrationStale) {
  portENTER_CRITICAL(&snapshotMux_);
  snapshot_.temperatureFactorMilli = factorMilli;
  snapshot_.rawTemperatureC = rawC;
  snapshot_.temperatureConfigValid = valid;
  snapshot_.temperatureWritePending = pending;
  snapshot_.temperatureWriteFailed = failed;
  snapshot_.temperatureCalibrationStale = calibrationStale;
  portEXIT_CRITICAL(&snapshotMux_);
}
void LocalNetworkApi::sendCalibrationStatus() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  const auto& calibration = snapshotCopyForHttp();
  if (server_.uri() == "/api/v1/sensor/config") {
    SmallJsonBuffer json;
    json.appendFormat("{\"temperatureFactor\":%.3f,\"referenceC\":20,\"valid\":%s,\"pending\":%s,\"failed\":%s,\"calibrationStale\":%s,\"temperatureScale\":\"corrected-v1\",\"rawTemperatureC\":",
        static_cast<double>(calibration.temperatureFactorMilli)/1000.,
        calibration.temperatureConfigValid ? "true" : "false",
        calibration.temperatureWritePending ? "true" : "false",
        calibration.temperatureWriteFailed ? "true" : "false",
        calibration.temperatureCalibrationStale ? "true" : "false");
    if (std::isfinite(calibration.rawTemperatureC)) json.appendFormat("%.3f",static_cast<double>(calibration.rawTemperatureC)); else json.append("null");
    json.append(",\"temperatureC\":");
    if (std::isfinite(calibration.output.temperatureC)) json.appendFormat("%.3f",static_cast<double>(calibration.output.temperatureC)); else json.append("null");
    json.append("}");
    sendJson(json.ok() ? 200 : 500, json.ok() ? json.data() : "{}");
    return;
  }
  if (server_.uri() == "/api/v1/machine-calibration" ||
      server_.uri().endsWith("/analysis")) {
    const auto& session = calibration.profileCalibrationSession;
    const auto& report = calibration.profileCalibrationReport;
    const std::uint32_t runtimeMs =
        session.status == coffeeroast::ProfileCalibrationSessionStatus::RunningProfile
            ? millis() - session.startDeviceTimeMs
            : report.summary.durationMs;
    FixedJsonBuffer profileJson;
    profileJson.append("{\"fanSelectionSupported\":true,\"status\":");
    profileJson.appendString(coffeeroast::profileCalibrationSessionStatusName(session.status));
    profileJson.append(",\"activeRecipeId\":");
    profileJson.appendString(session.recipeId.data());
    profileJson.appendFormat(",\"activeRecipeRevision\":%lu,\"runId\":\"%016llx\","
                             "\"runtimeMs\":%lu,\"reportId\":%lu,\"pidVersion\":%lu,"
                             "\"previousPidAvailable\":%s,\"currentPid\":{\"kp\":%.6f,"
                             "\"ki\":%.6f,\"kd\":%.6f,\"futureMs\":%lu},"
                             "\"supervision\":{\"required\":true,"
                             "\"supervised\":%s,\"deadlineMs\":%lu},\"analysisReport\":{"
                             "\"valid\":%s,\"reject\":",
                             static_cast<unsigned long>(session.recipeRevision),
                             static_cast<unsigned long long>(session.runId),
                             static_cast<unsigned long>(runtimeMs),
                             static_cast<unsigned long>(calibration.profileCalibrationReportId),
                             static_cast<unsigned long>(calibration.pidVersion),
                             calibration.previousPidAvailable ? "true" : "false",
                             static_cast<double>(session.startPid.kp),
                             static_cast<double>(session.startPid.ki),
                             static_cast<double>(session.startPid.kd),
                             static_cast<unsigned long>(session.startPid.futureMs),
                             session.operatorSupervised ? "true" : "false",
                             static_cast<unsigned long>(session.supervisionDeadlineMs),
                             report.valid ? "true" : "false");
    profileJson.appendString(coffeeroast::pidAnalysisRejectName(report.reject));
    profileJson.appendFormat(",\"proposalAvailable\":%s,\"warnings\":%lu,"
                             "\"sampleCount\":%u,\"analyzedSamples\":%u,"
                             "\"durationMs\":%lu,\"controlEndSeen\":%s,"
                             "\"proposedPid\":{\"kp\":%.6f,\"ki\":%.6f,\"kd\":%.6f},"
                             "\"model\":{\"fitR2\":%.6f,\"holdoutR2\":%.6f,"
                             "\"deadTimeMs\":%lu,\"thermalTimeConstantMs\":%lu},"
                             "\"replay\":{\"currentRmseC\":%.6f,"
                             "\"proposedRmseC\":%.6f}}}",
                             report.proposalAvailable ? "true" : "false",
                             static_cast<unsigned long>(report.warnings),
                             static_cast<unsigned int>(report.summary.receivedSamples),
                             static_cast<unsigned int>(report.summary.analyzedSamples),
                             static_cast<unsigned long>(report.summary.durationMs),
                             report.summary.controlEndSeen ? "true" : "false",
                             static_cast<double>(report.proposedPid.kp),
                             static_cast<double>(report.proposedPid.ki),
                             static_cast<double>(report.proposedPid.kd),
                             static_cast<double>(report.model.fitR2),
                             static_cast<double>(report.model.holdoutR2),
                             static_cast<unsigned long>(report.model.deadTimeMs),
                             static_cast<unsigned long>(report.model.thermalTimeConstantMs),
                             static_cast<double>(report.currentReplay.trackingRmseC),
                             static_cast<double>(report.proposedReplay.trackingRmseC));
    sendJson(profileJson.ok() ? 200 : 500,
             profileJson.ok() ? profileJson.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
    return;
  }
  FixedJsonBuffer json;
  json.append("{\"phase\":");
  json.appendString(coffeeroast::calibrationPhaseName(calibration.calibrationPhase));
  json.append(",\"mode\":");
  json.appendString(coffeeroast::calibrationModeName(calibration.calibrationMode));
  json.append(",\"error\":");
  json.appendString(coffeeroast::calibrationErrorName(calibration.calibrationError));
  const bool storedCalibrationValid =
      coffeeroast::validPersistentBatchFanCalibration(
          {calibration.storedBatchFanCalibration,
           calibration.storedCalibrationReport});
  const auto defaults = coffeeroast::defaultMachineCalibration(calibration.fanControlMode);
  const auto& storedFan = storedCalibrationValid
      ? calibration.storedBatchFanCalibration : defaults.fan;
  const auto& storedReport = storedCalibrationValid
      ? calibration.storedCalibrationReport : defaults.report;
  const bool pulseRun = calibration.calibrationMode == coffeeroast::CalibrationMode::HeaterPulse;
  const auto& report = !pulseRun && calibration.calibrationReport.valid
      ? calibration.calibrationReport : (pulseRun ? calibration.calibrationReport : storedReport);
  const char* calibrationSource = !storedCalibrationValid
      ? "DEFAULT"
      : calibration.storedCalibrationReport.sampleCount == 1U
          ? "MANUAL" : "MEASURED";
  json.appendFormat(",\"active\":%s,\"sampleCount\":%u,\"heatingDurationMs\":%lu,\"heatingRemainingMs\":%lu,\"requiresCooling\":%s,"
                    "\"preview\":{\"active\":%s,\"targetPercent\":%.1f,"
                    "\"maximumMs\":120000},"
                    "\"persistence\":{\"pending\":%s,\"failed\":%s,"
                    "\"saved\":%s,\"source\":\"%s\",\"beanMassG\":%u,"
                    "\"startFanPercent\":%.2f,\"minimumFanPercent\":%.2f,"
                    "\"fallbackFanPercent\":%.2f,\"fanControlMode\":\"%s\"},"
                    "\"report\":{\"valid\":%s,\"mode\":\"%s\",\"sampleCount\":%u,"
                    "\"baselineTemperatureC\":%.3f,\"peakTemperatureC\":%.3f,"
                    "\"deadTimeMs\":%lu,\"fanRampMs\":%lu,\"heatingRateCPerMin\":%.4f,"
                    "\"processGainCPerPercent\":%.6f,\"suggestedPid\":{\"kp\":%.6f,"
                    "\"ki\":%.6f,\"kd\":%.6f,\"derivativeFilter\":%.6f,"
                    "\"futureMs\":%lu,\"integralMin\":%.6f,\"integralMax\":%.6f}}}",
                    calibration.calibrationPhase == coffeeroast::CalibrationPhase::FanRamp ||
                            calibration.calibrationPhase == coffeeroast::CalibrationPhase::Baseline ||
                            calibration.calibrationPhase == coffeeroast::CalibrationPhase::Heating ||
                            calibration.calibrationPhase == coffeeroast::CalibrationPhase::Cooling
                        ? "true" : "false",
                    static_cast<unsigned int>(calibration.calibrationSampleCount),
                    static_cast<unsigned long>(calibration.heatingDurationMs),
                    static_cast<unsigned long>(calibration.heatingRemainingMs),
                    calibration.calibrationRequiresCooling ? "true" : "false",
                    calibration.fanPreviewActive ? "true" : "false",
                    static_cast<double>(calibration.fanPreviewTargetPercent),
                    calibration.calibrationPersistencePending ? "true" : "false",
                    calibration.calibrationPersistenceFailed ? "true" : "false",
                    storedCalibrationValid ? "true" : "false",
                    calibrationSource,
                    static_cast<unsigned int>(storedFan.anchorBeanMassG),
                    static_cast<double>(storedFan.anchorFanPercent),
                    static_cast<double>(storedFan.minimumFanPercent),
                    static_cast<double>(storedFan.fallbackFanPercent),
                    calibration.fanControlMode ==
                            coffeeroast::FanControlMode::EscServoPwmOpenLoop
                        ? "esc-servo-pwm-open-loop" : "pwm-open-loop",
                    report.valid ? "true" : "false",
                    coffeeroast::calibrationModeName(report.mode),
                    static_cast<unsigned int>(report.sampleCount),
                    static_cast<double>(report.baselineTemperatureC),
                    static_cast<double>(report.peakTemperatureC),
                    static_cast<unsigned long>(report.deadTimeMs),
                    static_cast<unsigned long>(report.fanRampMs),
                    static_cast<double>(report.heatingRateCPerMin),
                    static_cast<double>(report.processGainCPerPercent),
                    static_cast<double>(report.suggestedPid.kp),
                    static_cast<double>(report.suggestedPid.ki),
                    static_cast<double>(report.suggestedPid.kd),
                    static_cast<double>(report.suggestedPid.derivativeFilter),
                    static_cast<unsigned long>(report.suggestedPid.futureMs),
                    static_cast<double>(report.suggestedPid.integralMin),
                    static_cast<double>(report.suggestedPid.integralMax));
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendCalibrationAction(CalibrationApiAction action) {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  const bool usbSelfRequest = usbSelfRequestAllowed();
  const bool machineCalibrationAlias =
      server_.uri().startsWith("/api/v1/machine-calibration");
  std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
  if (!readIdentifierHeader("X-Request-Id", requestId.data(), requestId.size())) {
    sendJson(400, "{\"error\":\"REQUEST_ID_REQUIRED\"}");
    return;
  }
  std::uint32_t temperatureFactorMilli = 0;
  if (action == CalibrationApiAction::TemperatureSave &&
    (!server_.hasHeader("X-Temperature-Factor-Milli") ||
     !parseDecimal(server_.header("X-Temperature-Factor-Milli"),
                   coffeeroast::kMaximumTemperatureFactorMilli, temperatureFactorMilli) ||
     temperatureFactorMilli < coffeeroast::kMinimumTemperatureFactorMilli)) {
    sendJson(400, "{\"error\":\"INVALID_TEMPERATURE_FACTOR\"}"); return;
  }
  const bool profileStart = action == CalibrationApiAction::Start && machineCalibrationAlias;
  const bool profileFanPresent = profileStart && server_.hasHeader("X-Calibration-Fan-Centipercent");
  std::uint32_t profileFanCentipercent = 0U;
  std::uint32_t profileBeanMassG = 0U;
  if (profileStart &&
      (!parseDecimal(server_.header("X-Bean-Mass-Grams"), coffeeroast::kMaximumBatchMassG,
                     profileBeanMassG) || !coffeeroast::validBatchMassG(profileBeanMassG) ||
       (profileFanPresent &&
        (!parseDecimal(server_.header("X-Calibration-Fan-Centipercent"), 10'000U,
                       profileFanCentipercent) || profileFanCentipercent < 500U)))) {
    sendJson(400, "{\"error\":\"INVALID_PROFILE_CALIBRATION_INPUTS\"}"); return;
  }
  const bool fanSettingsSave = action == CalibrationApiAction::FanSettingsSave;
  const bool fanLimitSave = action == CalibrationApiAction::FanLimitSave;
  const bool normalCoolingFanSave = action == CalibrationApiAction::NormalCoolingFanSave;
  std::array<char, 192> fanPayload{};
  if (fanSettingsSave || fanLimitSave || normalCoolingFanSave) {
    static const char* normalCoolingHeaders[] = {"X-Normal-Cooling-Fan-Centipercent", "X-Normal-Cooling-Fan-Revision", "X-Normal-Cooling-Fan-Confirm"};
    static const char* limitHeaders[] = {"X-Fan-Limit-Centipercent", "X-Fan-Limit-Revision", "X-Fan-Limit-Confirm"};
    static const char* fanHeaders[] = {"X-Bean-Mass-Grams", "X-Calibration-Fan-Centipercent",
      "X-Minimum-Fan-Centipercent", "X-Fallback-Fan-Centipercent", "X-Fan-Control-Mode", "X-Expected-Pid-Version"};
    const char* const* fields = normalCoolingFanSave ? normalCoolingHeaders : (fanLimitSave ? limitHeaders : fanHeaders);
    const std::size_t count = (fanLimitSave || normalCoolingFanSave) ? 3U : 6U;
    std::size_t used = 0U;
    for (std::size_t i = 0; i < count; ++i) {
      const String value = server_.header(fields[i]);
      if (!server_.hasHeader(fields[i]) || value.length() == 0U || value.length() > 32U || used + value.length() + 2U > fanPayload.size()) {
        sendJson(422, "{\"error\":\"INVALID_FAN_SETTING_HEADERS\"}"); return;
      }
      std::memcpy(fanPayload.data() + used, value.c_str(), value.length());
      used += value.length(); fanPayload[used++] = '|';
    }
    if (fanSettingsSave) {
      static const char* unrelated[] = {"X-Calibration-Kp-Micro", "X-Calibration-Ki-Micro", "X-Calibration-Kd-Micro",
        "X-Calibration-Derivative-Filter-Micro", "X-Calibration-Integral-Min-Micro", "X-Calibration-Integral-Max-Micro",
        "X-Calibration-Integral-Min-Milli", "X-Calibration-Integral-Max-Milli", "X-Calibration-Future-Ms", "X-Temperature-Factor-Milli"};
      for (const auto* field : unrelated) if (server_.hasHeader(field)) {
        sendJson(422, "{\"error\":\"FAN_SAVE_MUST_NOT_INCLUDE_PID_OR_SENSOR_SETTINGS\"}"); return;
      }
    }
  }
  // WebServer::header/hasHeader construct or inspect Arduino String values and may
  // allocate.  Prepare every replay comparison before entering the short cache
  // critical section; the lock below is POD-only and cannot call the server.
  const bool replayDerivativeFilterPresent =
      server_.hasHeader("X-Calibration-Derivative-Filter-Micro");
  const bool replayIntegralMinMicroPresent =
      server_.hasHeader("X-Calibration-Integral-Min-Micro");
  const bool replayIntegralMaxMicroPresent =
      server_.hasHeader("X-Calibration-Integral-Max-Micro");
  const bool replayIntegralMinMilliPresent =
      server_.hasHeader("X-Calibration-Integral-Min-Milli");
  const bool replayIntegralMaxMilliPresent =
      server_.hasHeader("X-Calibration-Integral-Max-Milli");
  std::uint32_t replayDerivativeFilterMicro = 0U;
  std::int64_t replayIntegralMinMicro = 0;
  std::int64_t replayIntegralMaxMicro = 0;
  const bool replayDerivativeFilterValid =
      !replayDerivativeFilterPresent ||
      parseDecimal(server_.header("X-Calibration-Derivative-Filter-Micro"),
                   1'000'000U, replayDerivativeFilterMicro);
  auto replaySigned = [](const String& value, std::int64_t minimum,
                         std::int64_t maximum, std::int64_t& decoded) {
    if (value.length() == 0U || value.length() > 20U) return false;
    char* end = nullptr;
    const long long parsed = std::strtoll(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed < minimum || parsed > maximum) return false;
    decoded = static_cast<std::int64_t>(parsed);
    return true;
  };
  const bool replayIntegralMinValid =
      !(replayIntegralMinMicroPresent && replayIntegralMinMilliPresent) &&
      (!replayIntegralMinMicroPresent && !replayIntegralMinMilliPresent ||
       (replayIntegralMinMicroPresent
            ? replaySigned(server_.header("X-Calibration-Integral-Min-Micro"),
                          -100'000'000'000LL, 100'000'000'000LL, replayIntegralMinMicro)
            : replaySigned(server_.header("X-Calibration-Integral-Min-Milli"),
                          -100'000'000LL, 100'000'000LL, replayIntegralMinMicro)));
  const bool replayIntegralMaxValid =
      !(replayIntegralMaxMicroPresent && replayIntegralMaxMilliPresent) &&
      (!replayIntegralMaxMicroPresent && !replayIntegralMaxMilliPresent ||
       (replayIntegralMaxMicroPresent
            ? replaySigned(server_.header("X-Calibration-Integral-Max-Micro"),
                          -100'000'000'000LL, 100'000'000'000LL, replayIntegralMaxMicro)
            : replaySigned(server_.header("X-Calibration-Integral-Max-Milli"),
                          -100'000'000LL, 100'000'000LL, replayIntegralMaxMicro)));
  if (replayIntegralMinValid && replayIntegralMinMilliPresent && !replayIntegralMinMicroPresent) {
    replayIntegralMinMicro *= 1000LL;
  }
  if (replayIntegralMaxValid && replayIntegralMaxMilliPresent && !replayIntegralMaxMicroPresent) {
    replayIntegralMaxMicro *= 1000LL;
  }
  const bool replayOptionalPidValid = replayDerivativeFilterValid &&
      replayIntegralMinValid && replayIntegralMaxValid;
  bool duplicate = false;
  bool conflict = false;
  coffeeroast::CalibrationError result = coffeeroast::CalibrationError::None;
  portENTER_CRITICAL(&controlStateMux_);
  for (const auto& entry : calibrationRequestCache_) {
    if (!entry.valid || std::strcmp(entry.client.data(), clientId.data()) != 0 ||
        std::strcmp(entry.requestId.data(), requestId.data()) != 0) {
      continue;
    }
    const bool sameOptionalPid =
        replayOptionalPidValid &&
        entry.derivativeFilterPresent == replayDerivativeFilterPresent &&
        entry.integralMinPresent ==
            (replayIntegralMinMicroPresent || replayIntegralMinMilliPresent) &&
        entry.integralMaxPresent ==
            (replayIntegralMaxMicroPresent || replayIntegralMaxMilliPresent) &&
        (!entry.derivativeFilterPresent ||
         entry.derivativeFilterMicro == replayDerivativeFilterMicro) &&
        (!entry.integralMinPresent || entry.integralMinMicro == replayIntegralMinMicro) &&
        (!entry.integralMaxPresent || entry.integralMaxMicro == replayIntegralMaxMicro);
    duplicate = entry.action == action &&
        entry.fanPayload == fanPayload &&
        entry.profileCalibration == profileStart &&
        (!profileStart ||
         (entry.profileBeanMassG == profileBeanMassG &&
          entry.profileFanPresent == profileFanPresent &&
          entry.profileFanCentipercent == profileFanCentipercent)) &&
        (action != CalibrationApiAction::TemperatureSave ||
         entry.temperatureFactorMilli == temperatureFactorMilli) &&
        (action != CalibrationApiAction::Save || sameOptionalPid);
    conflict = !duplicate;
    result = entry.result;
    break;
  }
  portEXIT_CRITICAL(&controlStateMux_);
  if (conflict) {
    sendJson(409, "{\"error\":\"REQUEST_ID_CONFLICT\"}");
    return;
  }

  std::uint64_t leaseToken = 0U;
  if (!duplicate && action != CalibrationApiAction::Abort &&
      action != CalibrationApiAction::PreviewStop) {
    bool leaseValid = false;
    if (readLeaseToken(leaseToken)) {
      portENTER_CRITICAL(&controlStateMux_);
      leaseValid = controlLease_.validateAndRenew(millis(), clientId.data(), leaseToken);
      portEXIT_CRITICAL(&controlStateMux_);
    }
    if (!leaseValid) {
      sendJson(409, "{\"error\":\"LEASE_REQUIRED_OR_EXPIRED\"}");
      return;
    }
  }

  if (!duplicate) {
    if (calibrationHandler_ == nullptr) {
      sendJson(500, "{\"error\":\"CALIBRATION_HANDLER_UNAVAILABLE\"}");
      return;
    }
    CalibrationConfirmations confirmations{};
    confirmations.usbSelfRequest = usbSelfRequest;
    confirmations.temperatureFactorMilli = temperatureFactorMilli;
    std::uint32_t maximumFanCentipercent = 0U;
    if (action == CalibrationApiAction::Start || action == CalibrationApiAction::PreviewStart ||
        action == CalibrationApiAction::PreviewUpdate) {
      const auto& snapshot = snapshotCopyForHttp();
      if (!snapshot.fanLimit.configured) {
        sendJson(409, "{\"error\":\"FAN_LIMIT_SETUP_REQUIRED\"}"); return;
      }
      maximumFanCentipercent = snapshot.fanLimit.limitCentipercent;
      if (profileFanPresent && profileFanCentipercent > maximumFanCentipercent) {
        sendJson(422, "{\"error\":\"FAN_LIMIT_EXCEEDED\"}"); return;
      }
    }
    if (normalCoolingFanSave) {
      std::uint32_t percent = 0U, revision = 0U;
      if (server_.header("X-Normal-Cooling-Fan-Confirm") != "1" ||
          !parseDecimal(server_.header("X-Normal-Cooling-Fan-Centipercent"), 10000U, percent) || percent < 1000U ||
          !parseDecimal(server_.header("X-Normal-Cooling-Fan-Revision"), 0xFFFFFFFFU, revision)) {
        sendJson(422, "{\"error\":\"INVALID_NORMAL_COOLING_FAN_OR_CONFIRMATION\"}"); return;
      }
      confirmations.normalCoolingFanCentipercent = static_cast<std::uint16_t>(percent);
      confirmations.expectedNormalCoolingFanRevision = revision;
    } else if (fanLimitSave) {
      std::uint32_t limit = 0U, revision = 0U;
      if (server_.header("X-Fan-Limit-Confirm") != "1" ||
          !parseDecimal(server_.header("X-Fan-Limit-Centipercent"), 10000U, limit) || limit < 500U ||
          !parseDecimal(server_.header("X-Fan-Limit-Revision"), 0xFFFFFFFFU, revision)) {
        sendJson(422, "{\"error\":\"INVALID_FAN_LIMIT_OR_CONFIRMATION\"}"); return;
      }
      confirmations.fanLimitCentipercent = static_cast<std::uint16_t>(limit);
      confirmations.expectedFanLimitRevision = revision;
    } else if (fanSettingsSave) {
      std::uint32_t mass=0U, fan=0U, minimum=0U, fallback=0U, version=0U;
      const String mode = server_.header("X-Fan-Control-Mode");
      if (!parseDecimal(server_.header("X-Bean-Mass-Grams"),
                       coffeeroast::kCalibrationAnchorMaximumBeanMassG, mass) ||
          !coffeeroast::validBatchMassG(mass) ||
          !parseDecimal(server_.header("X-Calibration-Fan-Centipercent"), 10000U, fan) ||
          !parseDecimal(server_.header("X-Minimum-Fan-Centipercent"), 10000U, minimum) ||
          !parseDecimal(server_.header("X-Fallback-Fan-Centipercent"), 10000U, fallback) ||
          !parseDecimal(server_.header("X-Expected-Pid-Version"), 0xFFFFFFFFU, version) || version == 0U ||
          (mode != "pwm-open-loop" && mode != "esc-servo-pwm-open-loop")) {
        sendJson(422, "{\"error\":\"INVALID_FAN_SETTINGS\"}"); return;
      }
      auto& fanRecord = confirmations.manualCalibration.fan;
      fanRecord.valid = true;
      fanRecord.anchorBeanMassG = static_cast<std::uint16_t>(mass);
      fanRecord.anchorFanPercent = static_cast<float>(fan) / 100.F;
      fanRecord.minimumFanPercent = static_cast<float>(minimum) / 100.F;
      fanRecord.fallbackFanPercent = static_cast<float>(fallback) / 100.F;
      if (!coffeeroast::validBatchFanCalibration(fanRecord)) {
        sendJson(422, "{\"error\":\"INVALID_FAN_REFERENCE_DEPENDENCIES\"}"); return;
      }
      confirmations.fanControlMode = mode == "pwm-open-loop"
          ? coffeeroast::FanControlMode::PwmOpenLoop : coffeeroast::FanControlMode::EscServoPwmOpenLoop;
      confirmations.expectedPidVersion = version;
    } else if (action == CalibrationApiAction::SetBatchMass) {
      const long beanMassG = server_.header("X-Bean-Mass-Grams").toInt();
      if (beanMassG < 0L || !coffeeroast::validBatchMassG(static_cast<std::uint32_t>(beanMassG))) {
        sendJson(400, "{\"error\":\"INVALID_BEAN_MASS_GRAMS\"}");
        return;
      }
      confirmations.beanMassG = static_cast<std::uint16_t>(beanMassG);
    } else if (action == CalibrationApiAction::PreviewStart ||
               action == CalibrationApiAction::PreviewUpdate) {
      std::uint32_t fanCentipercent = 0U;
      if (!server_.hasHeader("X-Preview-Fan-Centipercent") ||
          !parseDecimal(server_.header("X-Preview-Fan-Centipercent"),
                        10'000U, fanCentipercent) ||
          fanCentipercent < 500U ||
          fanCentipercent > maximumFanCentipercent) {
        sendJson(400, "{\"error\":\"INVALID_PREVIEW_FAN_PERCENT\"}");
        return;
      }
      confirmations.previewFanPercent =
          static_cast<float>(fanCentipercent) / 100.0F;
    } else if (action == CalibrationApiAction::AnalyzeLog) {
      if (!parseLogAnalysisRunId(server_.uri(), confirmations.analysisRunId)) {
        sendJson(400, "{\"error\":\"INVALID_LOG_ID\"}");
        return;
      }
    } else if (action == CalibrationApiAction::Start) {
      confirmations.profileCalibration = machineCalibrationAlias;
      if (machineCalibrationAlias) {
        portENTER_CRITICAL(&snapshotMux_);
        confirmations.activeRecipeId = snapshot_.activeRecipeId;
        confirmations.activeRecipeRevision = snapshot_.recipeRevision;
        portEXIT_CRITICAL(&snapshotMux_);
      }
      confirmations.operatorConfirmed = server_.header("X-Calibration-Confirm") == "true";
      confirmations.roasterPrepared =
          server_.header("X-Roaster-Prepared") == "true" ||
          server_.header("X-Roaster-Empty") == "true";
      confirmations.ventilationReady = server_.header("X-Ventilation-Ready") == "true";
      confirmations.emergencyStopReachable =
          server_.header("X-Emergency-Stop-Reachable") == "true";
      std::uint32_t beanMassG = 0U;
      if (!parseDecimal(server_.header("X-Bean-Mass-Grams"),
                        machineCalibrationAlias ? coffeeroast::kMaximumBatchMassG
                                                   : coffeeroast::kCalibrationAnchorMaximumBeanMassG,
                        beanMassG) || !coffeeroast::validBatchMassG(beanMassG)) {
        sendJson(400, "{\"error\":\"INVALID_BEAN_MASS_GRAMS\"}");
        return;
      }
      confirmations.beanMassG = static_cast<std::uint16_t>(beanMassG);
      if (machineCalibrationAlias) {
        // Product PID calibration always runs the authoritative active recipe
        // through StandaloneController. Diagnostic output-program headers are
        // intentionally neither required nor interpreted on this alias.
        confirmations.mode = coffeeroast::CalibrationMode::ThermalStep;
        confirmations.profileFanPresent = profileFanPresent;
        if (profileFanPresent) confirmations.fanPercent =
            static_cast<float>(profileFanCentipercent) / 100.0F;
      } else {
        const String calibrationMode = server_.header("X-Calibration-Mode");
        if (calibrationMode == "fan-only") {
          confirmations.mode = coffeeroast::CalibrationMode::FanOnly;
        } else if (calibrationMode == "thermal-step") {
          confirmations.mode = coffeeroast::CalibrationMode::ThermalStep;
        } else if (calibrationMode == "heater-pulse") {
          confirmations.mode = coffeeroast::CalibrationMode::HeaterPulse;
        } else {
          sendJson(400, "{\"error\":\"INVALID_CALIBRATION_MODE\"}");
          return;
        }
      if (machineCalibrationAlias &&
          confirmations.mode != coffeeroast::CalibrationMode::ThermalStep) {
        sendJson(403, "{\"error\":\"MACHINE_CALIBRATION_REQUIRES_THERMAL_STEP\"}");
        return;
      }
      const bool heaterPulse = confirmations.mode == coffeeroast::CalibrationMode::HeaterPulse;
      if (heaterPulse &&
          (!server_.hasHeader("X-Diagnostic-Fan-Percent") ||
           !server_.hasHeader("X-Diagnostic-Heater-Percent") ||
           !server_.hasHeader("X-Diagnostic-Duration-Mode") ||
           !server_.hasHeader("X-Diagnostic-Duration-Seconds") ||
           server_.hasHeader("X-Diagnostic-Hold-Ms"))) {
        sendJson(400, "{\"error\":\"INVALID_HEATER_PULSE_HEADERS\"}");
        return;
      }
      if (server_.hasHeader("X-Diagnostic-Fan-Percent") ||
          server_.hasHeader("X-Diagnostic-Heater-Percent") ||
          server_.hasHeader("X-Diagnostic-Duration-Mode") ||
          server_.hasHeader("X-Diagnostic-Duration-Seconds") ||
          server_.hasHeader("X-Diagnostic-Hold-Ms")) {
        std::uint32_t fanPercent = 0U;
        std::uint32_t heaterPercent = 0U;
        std::uint32_t durationSeconds = 0U;
        const bool commonValuesValid =
            server_.hasHeader("X-Diagnostic-Fan-Percent") &&
            server_.hasHeader("X-Diagnostic-Heater-Percent") &&
            server_.hasHeader("X-Diagnostic-Duration-Mode") &&
            !server_.hasHeader("X-Diagnostic-Hold-Ms") &&
            parseDecimal(server_.header("X-Diagnostic-Fan-Percent"), 100U, fanPercent) &&
            parseDecimal(server_.header("X-Diagnostic-Heater-Percent"), 50U, heaterPercent) &&
            fanPercent >= 5U && fanPercent * 100U <= maximumFanCentipercent &&
            ((confirmations.mode == coffeeroast::CalibrationMode::FanOnly && heaterPercent == 0U) ||
             (coffeeroast::isHeaterCapableCalibrationMode(confirmations.mode) &&
               heaterPercent >= 5U));
        const String durationMode = server_.header("X-Diagnostic-Duration-Mode");
        const bool bounded = durationMode == "bounded";
        const bool unlimited = durationMode == "unlimited";
        const bool parsedBoundedDuration =
            bounded && server_.hasHeader("X-Diagnostic-Duration-Seconds") &&
            parseDecimal(server_.header("X-Diagnostic-Duration-Seconds"),
                         600U, durationSeconds);
        const bool durationValid =
            (parsedBoundedDuration &&
             ((confirmations.mode == coffeeroast::CalibrationMode::HeaterPulse &&
               bounded && durationSeconds == 5U) ||
              (confirmations.mode == coffeeroast::CalibrationMode::ThermalStep &&
               durationSeconds == 45U) ||
              (confirmations.mode == coffeeroast::CalibrationMode::FanOnly &&
               durationSeconds >= 30U && durationSeconds % 30U == 0U))) ||
            (unlimited && !server_.hasHeader("X-Diagnostic-Duration-Seconds"));
        const bool pulseValuesValid = !heaterPulse ||
            (fanPercent == 100U && heaterPercent == 5U && bounded && durationSeconds == 5U);
        const bool valuesValid = commonValuesValid && durationValid && pulseValuesValid;
        if (!valuesValid) {
          sendJson(400, "{\"error\":\"INVALID_DIAGNOSTIC_OUTPUTS\"}");
          return;
        }
        if (machineCalibrationAlias &&
            (!bounded || heaterPercent != 30U || durationSeconds != 45U)) {
          sendJson(403, "{\"error\":\"INVALID_MACHINE_CALIBRATION_PROGRAM\"}");
          return;
        }
        confirmations.fanPercent = static_cast<float>(fanPercent);
        confirmations.heaterPercent = static_cast<float>(heaterPercent);
        confirmations.durationMode = unlimited
            ? coffeeroast::CalibrationDurationMode::Unlimited
            : coffeeroast::CalibrationDurationMode::Bounded;
        confirmations.holdMs = bounded ? durationSeconds * 1'000U : 30'000U;
      }
      }
    } else if (action == CalibrationApiAction::ApplyProposal ||
               action == CalibrationApiAction::RestorePrevious) {
      if (!machineCalibrationAlias) {
        sendJson(403, "{\"error\":\"CALIBRATION_APPLY_REQUIRES_MACHINE_ROUTE\"}");
        return;
      }
      confirmations.applyConfirmed =
          server_.header("X-Apply-Confirm") == "true";
      std::uint32_t expectedVersion = 0U;
      std::uint32_t reportId = 0U;
      const bool valuesValid = confirmations.applyConfirmed &&
          server_.hasHeader("X-Expected-Pid-Version") &&
          parseDecimal(server_.header("X-Expected-Pid-Version"),
                       0xFFFFFFFFU, expectedVersion) && expectedVersion != 0U &&
          (action == CalibrationApiAction::RestorePrevious ||
           (server_.hasHeader("X-Calibration-Report-Id") &&
            parseDecimal(server_.header("X-Calibration-Report-Id"),
                         0xFFFFFFFFU, reportId) && reportId != 0U));
      if (!valuesValid) {
        sendJson(400, "{\"error\":\"INVALID_CALIBRATION_APPLY_CONFIRMATION\"}");
        return;
      }
      confirmations.expectedPidVersion = expectedVersion;
      confirmations.reportId = reportId;
    } else if (action == CalibrationApiAction::Save) {
      portENTER_CRITICAL(&snapshotMux_);
      confirmations.manualCalibration.fan = snapshot_.storedBatchFanCalibration;
      confirmations.manualCalibration.report = snapshot_.storedCalibrationReport;
      confirmations.fanControlMode = snapshot_.fanControlMode;
      portEXIT_CRITICAL(&snapshotMux_);
      if (!coffeeroast::validPersistentBatchFanCalibration(
              confirmations.manualCalibration)) {
        confirmations.manualCalibration = coffeeroast::defaultMachineCalibration(confirmations.fanControlMode);
      }
      std::uint32_t beanMassG = 0U;
      std::uint32_t fanCentipercent = 0U;
      std::uint32_t minimumFanCentipercent = 0U;
      std::uint32_t fallbackFanCentipercent = 0U;
      std::uint32_t kpMicro = 0U;
      std::uint32_t kiMicro = 0U;
      std::uint32_t kdMicro = 0U;
      std::uint32_t futureMs = 0U;
      std::uint32_t derivativeFilterMicro = 0U;
      std::int64_t integralMinMicro = 0;
      std::int64_t integralMaxMicro = 0;
      const bool derivativeFilterPresent =
          server_.hasHeader("X-Calibration-Derivative-Filter-Micro");
      const bool integralMinMicroPresent = server_.hasHeader("X-Calibration-Integral-Min-Micro");
      const bool integralMaxMicroPresent = server_.hasHeader("X-Calibration-Integral-Max-Micro");
      const bool integralMinMilliPresent = server_.hasHeader("X-Calibration-Integral-Min-Milli");
      const bool integralMaxMilliPresent = server_.hasHeader("X-Calibration-Integral-Max-Milli");
      const bool integralMinPresent = integralMinMicroPresent || integralMinMilliPresent;
      const bool integralMaxPresent = integralMaxMicroPresent || integralMaxMilliPresent;
      const String fanControlMode = server_.header("X-Fan-Control-Mode");
      const bool valuesValid =
          server_.hasHeader("X-Bean-Mass-Grams") &&
          server_.hasHeader("X-Calibration-Fan-Centipercent") &&
          server_.hasHeader("X-Minimum-Fan-Centipercent") &&
          server_.hasHeader("X-Fallback-Fan-Centipercent") &&
          server_.hasHeader("X-Calibration-Kp-Micro") &&
          server_.hasHeader("X-Calibration-Ki-Micro") &&
          server_.hasHeader("X-Calibration-Kd-Micro") &&
          server_.hasHeader("X-Fan-Control-Mode") &&
          parseDecimal(server_.header("X-Bean-Mass-Grams"), coffeeroast::kMaximumBatchMassG, beanMassG) &&
          parseDecimal(server_.header("X-Calibration-Fan-Centipercent"),
                       10'000U, fanCentipercent) &&
          parseDecimal(server_.header("X-Minimum-Fan-Centipercent"),
                       10'000U, minimumFanCentipercent) &&
          parseDecimal(server_.header("X-Fallback-Fan-Centipercent"),
                       10'000U, fallbackFanCentipercent) &&
          parseDecimal(server_.header("X-Calibration-Kp-Micro"),
                       100'000'000U, kpMicro) &&
          parseDecimal(server_.header("X-Calibration-Ki-Micro"),
                       100'000'000U, kiMicro) &&
          parseDecimal(server_.header("X-Calibration-Kd-Micro"),
                       1'000'000'000U, kdMicro) &&
          (!server_.hasHeader("X-Calibration-Future-Ms") ||
           parseDecimal(server_.header("X-Calibration-Future-Ms"),
                        600'000U, futureMs)) &&
          (!derivativeFilterPresent ||
           parseDecimal(server_.header("X-Calibration-Derivative-Filter-Micro"),
                        1'000'000U, derivativeFilterMicro)) &&
          !(integralMinMicroPresent && integralMinMilliPresent) &&
          !(integralMaxMicroPresent && integralMaxMilliPresent) &&
          (!integralMinPresent || (integralMinMicroPresent
              ? parseSignedDecimal64(server_.header("X-Calibration-Integral-Min-Micro"),
                                     -100'000'000'000LL, 100'000'000'000LL, integralMinMicro)
              : parseSignedDecimal64(server_.header("X-Calibration-Integral-Min-Milli"),
                                     -100'000'000LL, 100'000'000LL, integralMinMicro))) &&
          (!integralMaxPresent || (integralMaxMicroPresent
              ? parseSignedDecimal64(server_.header("X-Calibration-Integral-Max-Micro"),
                                     -100'000'000'000LL, 100'000'000'000LL, integralMaxMicro)
              : parseSignedDecimal64(server_.header("X-Calibration-Integral-Max-Milli"),
                                     -100'000'000LL, 100'000'000LL, integralMaxMicro))) &&
          coffeeroast::validBatchMassG(beanMassG) && fanCentipercent >= 500U &&
          minimumFanCentipercent >= 500U &&
          fallbackFanCentipercent >= 500U &&
          minimumFanCentipercent <= fanCentipercent &&
          fallbackFanCentipercent <= fanCentipercent;
      if (fanControlMode == "pwm-open-loop") {
        confirmations.fanControlMode = coffeeroast::FanControlMode::PwmOpenLoop;
      } else if (fanControlMode == "esc-servo-pwm-open-loop") {
        confirmations.fanControlMode =
            coffeeroast::FanControlMode::EscServoPwmOpenLoop;
      } else {
        sendJson(400, "{\"error\":\"INVALID_FAN_CONTROL_MODE\"}");
        return;
      }
      if (!valuesValid) {
        sendJson(400, "{\"error\":\"INVALID_CALIBRATION_CONFIG\"}");
        return;
      }
      auto& calibration = confirmations.manualCalibration;
      if (integralMinPresent && !integralMinMicroPresent) integralMinMicro *= 1000LL;
      if (integralMaxPresent && !integralMaxMicroPresent) integralMaxMicro *= 1000LL;
      calibration.fan.anchorBeanMassG = static_cast<std::uint16_t>(beanMassG);
      calibration.fan.anchorFanPercent =
          static_cast<float>(fanCentipercent) / 100.0F;
      calibration.fan.minimumFanPercent =
          static_cast<float>(minimumFanCentipercent) / 100.0F;
      calibration.fan.fallbackFanPercent =
          static_cast<float>(fallbackFanCentipercent) / 100.0F;
      calibration.report.suggestedPid.kp = static_cast<float>(kpMicro) / 1'000'000.0F;
      calibration.report.suggestedPid.ki = static_cast<float>(kiMicro) / 1'000'000.0F;
      calibration.report.suggestedPid.kd = static_cast<float>(kdMicro) / 1'000'000.0F;
      if (server_.hasHeader("X-Calibration-Future-Ms")) {
        calibration.report.suggestedPid.futureMs = futureMs;
      }
      if (derivativeFilterPresent) {
        calibration.report.suggestedPid.derivativeFilter =
            static_cast<float>(derivativeFilterMicro) / 1'000'000.0F;
      }
      if (integralMinPresent) {
        calibration.report.suggestedPid.integralMin =
            static_cast<float>(static_cast<double>(integralMinMicro) / 1'000'000.0);
      }
      if (integralMaxPresent) {
        calibration.report.suggestedPid.integralMax =
            static_cast<float>(static_cast<double>(integralMaxMicro) / 1'000'000.0);
      }
      if (!coffeeroast::validPersistentBatchFanCalibration(calibration) ||
          ((integralMinPresent || integralMaxPresent) &&
           calibration.report.suggestedPid.integralMin >=
               calibration.report.suggestedPid.integralMax)) {
        sendJson(400, "{\"error\":\"INVALID_CALIBRATION_CONFIG\"}");
        return;
      }
    }
    result = calibrationHandler_(action, confirmations, clientId.data(), leaseToken);
    portENTER_CRITICAL(&controlStateMux_);
    auto& cacheEntry = calibrationRequestCache_[nextCalibrationRequestCache_];
    cacheEntry = {};
    cacheEntry.valid = true;
    cacheEntry.client = clientId;
    cacheEntry.requestId = requestId;
    cacheEntry.action = action;
    cacheEntry.fanPayload = fanPayload;
    cacheEntry.temperatureFactorMilli = temperatureFactorMilli;
    cacheEntry.profileCalibration = profileStart;
    cacheEntry.profileFanPresent = profileFanPresent;
    cacheEntry.profileFanCentipercent = profileFanCentipercent;
    cacheEntry.profileBeanMassG = profileBeanMassG;
    cacheEntry.derivativeFilterPresent = server_.hasHeader("X-Calibration-Derivative-Filter-Micro");
    cacheEntry.integralMinPresent = server_.hasHeader("X-Calibration-Integral-Min-Micro") ||
                                    server_.hasHeader("X-Calibration-Integral-Min-Milli");
    cacheEntry.integralMaxPresent = server_.hasHeader("X-Calibration-Integral-Max-Micro") ||
                                    server_.hasHeader("X-Calibration-Integral-Max-Milli");
    cacheEntry.derivativeFilterMicro = cacheEntry.derivativeFilterPresent
        ? static_cast<std::uint32_t>(server_.header("X-Calibration-Derivative-Filter-Micro").toInt()) : 0U;
    cacheEntry.integralMinMicro = 0;
    cacheEntry.integralMaxMicro = 0;
    if (cacheEntry.integralMinPresent) {
      const bool isMicro = server_.hasHeader("X-Calibration-Integral-Min-Micro");
      (void)parseSignedDecimal64(server_.header(isMicro ? "X-Calibration-Integral-Min-Micro" : "X-Calibration-Integral-Min-Milli"),
                                 -100'000'000'000LL, 100'000'000'000LL,
                                 cacheEntry.integralMinMicro);
      if (!isMicro) cacheEntry.integralMinMicro *= 1000LL;
    }
    if (cacheEntry.integralMaxPresent) {
      const bool isMicro = server_.hasHeader("X-Calibration-Integral-Max-Micro");
      (void)parseSignedDecimal64(server_.header(isMicro ? "X-Calibration-Integral-Max-Micro" : "X-Calibration-Integral-Max-Milli"),
                                 -100'000'000'000LL, 100'000'000'000LL,
                                 cacheEntry.integralMaxMicro);
      if (!isMicro) cacheEntry.integralMaxMicro *= 1000LL;
    }
    cacheEntry.result = result;
    nextCalibrationRequestCache_ =
        (nextCalibrationRequestCache_ + 1U) % calibrationRequestCache_.size();
    portEXIT_CRITICAL(&controlStateMux_);
  }

  const char* actionName = fanLimitSave ? "FAN_LIMIT_SAVE" : fanSettingsSave ? "FAN_SETTINGS_SAVE" : action == CalibrationApiAction::TemperatureSave ? "TEMPERATURE_SAVE" : action == CalibrationApiAction::Start
      ? "START"
      : action == CalibrationApiAction::Supervise
          ? "SUPERVISE"
          : action == CalibrationApiAction::Save
              ? "SAVE"
              : action == CalibrationApiAction::ApplyProposal
                  ? "APPLY_PROPOSAL"
                  : action == CalibrationApiAction::RestorePrevious
                      ? "RESTORE_PREVIOUS"
                      : action == CalibrationApiAction::AnalyzeLog
                          ? "ANALYZE_LOG"
                          : action == CalibrationApiAction::Abort
                          ? "ABORT"
                          : action == CalibrationApiAction::PreviewStart
                              ? "PREVIEW_START"
                              : action == CalibrationApiAction::PreviewUpdate
                                  ? "PREVIEW_UPDATE"
                                  : "PREVIEW_STOP";
  SmallJsonBuffer json;
  json.appendFormat("{\"ok\":%s,\"accepted\":%s,\"duplicate\":%s,\"action\":",
                    result == coffeeroast::CalibrationError::None ? "true" : "false",
                    result == coffeeroast::CalibrationError::None ? "true" : "false",
                    duplicate ? "true" : "false");
  json.appendString(actionName);
  json.append(",\"error\":");
  json.appendString(coffeeroast::calibrationErrorName(result));
  json.append("}");
  sendJson(json.ok() ? (result == coffeeroast::CalibrationError::None ? ((fanLimitSave || fanSettingsSave) ? 202 : 200) : 409) : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendControl(coffeeroast::ControlAction action) {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
  if (!readIdentifierHeader("X-Request-Id", requestId.data(), requestId.size())) {
    sendJson(400, "{\"error\":\"REQUEST_ID_REQUIRED\"}");
    return;
  }

  coffeeroast::CachedControlResult cached{};
  coffeeroast::RequestCheckResult requestState{};
  portENTER_CRITICAL(&controlStateMux_);
  requestState = requestCache_.check(clientId.data(), requestId.data(), action, cached);
  portEXIT_CRITICAL(&controlStateMux_);
  if (requestState == coffeeroast::RequestCheckResult::Invalid) {
    sendJson(400, "{\"error\":\"INVALID_REQUEST_ID\"}");
    return;
  }
  if (requestState == coffeeroast::RequestCheckResult::Conflict) {
    sendJson(409, "{\"error\":\"REQUEST_ID_CONFLICT\"}");
    return;
  }
  if (requestState == coffeeroast::RequestCheckResult::Duplicate) {
    FixedJsonBuffer json;
    json.appendFormat("{\"ok\":%s,\"accepted\":%s,\"duplicate\":true,\"action\":",
                      cached.accepted ? "true" : "false", cached.accepted ? "true" : "false");
    json.appendString(actionName(action));
    json.append(",\"state\":");
    json.appendString(coffeeroast::stateName(snapshotCopyForHttp().output.state));
    json.append("}");
    sendJson(json.ok() ? cached.statusCode : 500,
             json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
    return;
  }

  std::uint64_t leaseToken = 0U;
  if (action != coffeeroast::ControlAction::Stop) {
    bool leaseValid = false;
    if (readLeaseToken(leaseToken)) {
      portENTER_CRITICAL(&controlStateMux_);
      leaseValid = controlLease_.validateAndRenew(millis(), clientId.data(), leaseToken);
      portEXIT_CRITICAL(&controlStateMux_);
    }
    if (!leaseValid) {
      sendJson(409, "{\"error\":\"LEASE_REQUIRED_OR_EXPIRED\"}");
      return;
    }
  }
  if (controlHandler_ == nullptr) {
    sendJson(500, "{\"error\":\"CONTROL_HANDLER_UNAVAILABLE\"}");
    return;
  }

  const bool accepted = controlHandler_(action, clientId.data(), leaseToken,
                                        usbSelfRequestAllowed());
  const coffeeroast::CachedControlResult result{accepted, static_cast<std::uint16_t>(accepted ? 200U : 409U)};
  bool remembered = false;
  portENTER_CRITICAL(&controlStateMux_);
  remembered = requestCache_.remember(clientId.data(), requestId.data(), action, result);
  portEXIT_CRITICAL(&controlStateMux_);
  if (!remembered) {
    sendJson(500, "{\"error\":\"REQUEST_CACHE_FAILED\"}");
    return;
  }
  FixedJsonBuffer json;
  json.appendFormat("{\"ok\":%s,\"accepted\":%s,\"duplicate\":false,\"action\":",
                    accepted ? "true" : "false", accepted ? "true" : "false");
  json.appendString(actionName(action));
  json.append(",\"state\":");
  json.appendString(coffeeroast::stateName(snapshotCopyForHttp().output.state));
  json.append("}");
  sendJson(json.ok() ? result.statusCode : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendAuthenticatedButLocked() {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  sendJson(501, "{\"error\":\"CONTROL_NOT_IMPLEMENTED\",\"authenticated\":true}");
}

void LocalNetworkApi::sendAutoStop() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::array<char, kRecipeIdCapacity> recipeId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  if (!readRecipeId(recipeId)) {
    sendJson(400, "{\"error\":\"INVALID_RECIPE_ID\"}");
    return;
  }
  AutoStopConfig requested{};
  AutoStopConfig effective{};
  if (autoStopHandler_ == nullptr ||
      !autoStopHandler_(AutoStopAction::Read, recipeId.data(), requested, effective)) {
    sendJson(503, "{\"error\":\"AUTO_STOP_UNAVAILABLE\"}");
    return;
  }
  FixedJsonBuffer json;
  json.append("{\"recipeId\":");
  json.appendString(recipeId.data());
  json.append(",\"enabled\":");
  json.append(effective.enabled ? "true" : "false");
  json.append(",\"mode\":");
  json.appendString(autoStopModeName(effective.mode));
  json.appendFormat(",\"elapsedMs\":%lu,\"temperatureC\":%.3f}",
                    static_cast<unsigned long>(effective.elapsedMs),
                    static_cast<double>(effective.temperatureC));
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::handleAutoStop() {
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::array<char, kRecipeIdCapacity> recipeId{};
  if (!authenticatedClientHeader(clientId)) {
    sendPairingRequired();
    return;
  }
  if (!readRecipeId(recipeId) || !server_.hasHeader("X-Auto-Stop-Enabled")) {
    sendJson(400, "{\"error\":\"INVALID_AUTO_STOP\"}");
    return;
  }
  AutoStopConfig requested{};
  const String enabled = server_.header("X-Auto-Stop-Enabled");
  if (enabled == "1") {
    if (!server_.hasHeader("X-Auto-Stop-Mode")) {
      sendJson(400, "{\"error\":\"INVALID_AUTO_STOP_MODE\"}");
      return;
    }
    const String mode = server_.header("X-Auto-Stop-Mode");
    requested.enabled = true;
    if (mode == "time") {
      std::uint32_t elapsedMs = 0U;
      if (!server_.hasHeader("X-Auto-Stop-Elapsed-Ms") ||
          !parseDecimal(server_.header("X-Auto-Stop-Elapsed-Ms"), 86'400'000U, elapsedMs) ||
          elapsedMs < 1'000U) {
        sendJson(400, "{\"error\":\"INVALID_AUTO_STOP_TIME\"}");
        return;
      }
      requested.mode = AutoStopMode::Time;
      requested.elapsedMs = elapsedMs;
    } else if (mode == "temperature") {
      std::uint32_t temperatureMilliC = 0U;
      if (!server_.hasHeader("X-Auto-Stop-Temperature-Milli-C") ||
          !parseDecimal(server_.header("X-Auto-Stop-Temperature-Milli-C"), 250'000U,
                        temperatureMilliC) || temperatureMilliC < 40'000U) {
        sendJson(400, "{\"error\":\"INVALID_AUTO_STOP_TEMPERATURE\"}");
        return;
      }
      requested.mode = AutoStopMode::Temperature;
      requested.temperatureC = static_cast<float>(temperatureMilliC) / 1000.0F;
    } else {
      sendJson(400, "{\"error\":\"INVALID_AUTO_STOP_MODE\"}");
      return;
    }
  } else if (enabled != "0") {
    sendJson(400, "{\"error\":\"INVALID_AUTO_STOP\"}");
    return;
  }
  AutoStopConfig effective{};
  if (autoStopHandler_ == nullptr ||
      !autoStopHandler_(AutoStopAction::Write, recipeId.data(), requested, effective)) {
    sendJson(409, "{\"error\":\"AUTO_STOP_REJECTED\"}");
    return;
  }
  FixedJsonBuffer json;
  json.append("{\"ok\":true,\"recipeId\":");
  json.appendString(recipeId.data());
  json.append(",\"enabled\":");
  json.append(effective.enabled ? "true" : "false");
  json.append(",\"mode\":");
  json.appendString(autoStopModeName(effective.mode));
  json.appendFormat(",\"elapsedMs\":%lu,\"temperatureC\":%.3f}",
                    static_cast<unsigned long>(effective.elapsedMs),
                    static_cast<double>(effective.temperatureC));
  sendJson(json.ok() ? 200 : 500,
           json.ok() ? json.data() : "{\"error\":\"RESPONSE_OVERFLOW\"}");
}

void LocalNetworkApi::sendNotFound() {
  sendJson(404, "{\"error\":\"NOT_FOUND\"}");
}
