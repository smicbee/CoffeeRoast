#include "SerialHttpBridge.h"
#include "SerialOutput.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>

namespace {
constexpr std::uint32_t kResponseStartTimeoutMs = 5000U;
constexpr std::uint32_t kResponseIdleTimeoutMs = 3000U;
constexpr std::uint32_t kWorkerStackBytes = 4096U;

// Worker-only backpressure: never wait on the control task. A failed enqueue
// sends no prefix; the client sees an incomplete transaction, never false OK.
bool sendResponseLine(const char* line) {
  const auto started = millis();
  do {
    if (serialOutput.enqueueLine(line, 512U)) return true;
    vTaskDelay(pdMS_TO_TICKS(1U));
  } while (static_cast<std::uint32_t>(millis() - started) < kResponseIdleTimeoutMs);
  return false;
}

bool onlyWhitespace(const char* value) {
  if (value == nullptr) return true;
  while (*value != '\0') {
    if (*value != ' ' && *value != '\t' && *value != '\r') return false;
    ++value;
  }
  return true;
}
}  // namespace

bool SerialHttpBridge::begin() {
  if (task_ != nullptr) return true;
  std::uint32_t stackCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  buffer_ = static_cast<std::uint8_t*>(
      heap_caps_malloc(kMaximumRequestBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (buffer_ == nullptr) {
    // A USB control surface must not disappear merely because PSRAM is absent
    // or fragmented. The single-buffer ownership contract keeps this bounded.
    stackCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    buffer_ = static_cast<std::uint8_t*>(
        heap_caps_malloc(kMaximumRequestBytes, MALLOC_CAP_8BIT));
  }
  if (buffer_ == nullptr) return false;
  const BaseType_t core = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
  if (xTaskCreatePinnedToCoreWithCaps(
          taskEntry, "coffeeroast-usb-http", kWorkerStackBytes, this, 1U,
          &task_, core, stackCaps) == pdPASS) {
    return true;
  }
  heap_caps_free(buffer_);
  buffer_ = nullptr;
  return false;
}

bool SerialHttpBridge::busy() const {
  portENTER_CRITICAL(&mux_);
  const bool value = workerBusy_;
  portEXIT_CRITICAL(&mux_);
  return value;
}

int SerialHttpBridge::hexNibble(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

bool SerialHttpBridge::decodeHex(const char* source, std::uint8_t* destination,
                                 std::size_t capacity, std::size_t& decoded) {
  decoded = 0U;
  if (source == nullptr || destination == nullptr) return false;
  const std::size_t length = std::strlen(source);
  if (length == 0U || (length & 1U) != 0U || length / 2U > capacity) return false;
  for (std::size_t index = 0U; index < length; index += 2U) {
    const int high = hexNibble(source[index]);
    const int low = hexNibble(source[index + 1U]);
    if (high < 0 || low < 0) return false;
    destination[decoded++] = static_cast<std::uint8_t>((high << 4) | low);
  }
  return true;
}

void SerialHttpBridge::printAck(std::uint32_t id, bool ok, const char* code,
                                std::size_t nextOffset) const {
  char line[224]{};
  std::snprintf(line, sizeof(line),
                "{\"kind\":\"api.ack\",\"id\":%lu,\"ok\":%s,\"code\":\"%s\",\"nextOffset\":%u}",
                static_cast<unsigned long>(id), ok ? "true" : "false",
                code == nullptr ? "UNKNOWN" : code,
                static_cast<unsigned>(nextOffset));
  (void)serialOutput.enqueueLine(line);
}

void SerialHttpBridge::printResponseEnd(std::uint32_t id, bool ok, const char* code,
                                        std::size_t bytes) const {
  char line[224]{};
  std::snprintf(line, sizeof(line),
                "{\"kind\":\"api.response.end\",\"id\":%lu,\"ok\":%s,\"code\":\"%s\",\"bytes\":%u}",
                static_cast<unsigned long>(id), ok ? "true" : "false",
                code == nullptr ? "UNKNOWN" : code,
                static_cast<unsigned>(bytes));
  (void)sendResponseLine(line);
}

bool SerialHttpBridge::handleLine(const char* line) {
  if (line == nullptr || std::strncmp(line, "api.", 4U) != 0) return false;

  // Reserve an acknowledgement before any command state/side effect. Worker
  // frames preserve 512 bytes, so they cannot steal this control-task slot.
  if (!serialOutput.canAcceptAck()) return true;

  unsigned long parsedId = 0UL;
  unsigned long parsedValue = 0UL;
  int consumed = 0;
  if (std::sscanf(line, "api.begin %lu %lu %n", &parsedId, &parsedValue, &consumed) == 2 &&
      onlyWhitespace(line + consumed)) {
    // Keep the worker stack out of internal RAM until USB HTTP is actually
    // used. Wi-Fi must reserve its driver task and RX buffers first during
    // boot, especially on an unconfigured device starting the recovery AP.
    if (task_ == nullptr && !begin()) {
      printAck(static_cast<std::uint32_t>(parsedId), false, "WORKER_UNAVAILABLE");
      return true;
    }
    if (parsedId == 0UL || parsedValue == 0UL || parsedValue > kMaximumRequestBytes || busy()) {
      printAck(static_cast<std::uint32_t>(parsedId), false,
               busy() ? "BUSY" : "INVALID_LENGTH");
      return true;
    }
    stagingId_ = static_cast<std::uint32_t>(parsedId);
    stagingLength_ = static_cast<std::size_t>(parsedValue);
    stagingReceived_ = 0U;
    printAck(stagingId_, true, "BEGIN", 0U);
    return true;
  }

  consumed = 0;
  if (std::sscanf(line, "api.chunk %lu %lu %n", &parsedId, &parsedValue, &consumed) == 2) {
    const char* hex = line + consumed;
    std::size_t decoded = 0U;
    std::array<std::uint8_t, kChunkBytes> chunk{};
    const bool valid = static_cast<std::uint32_t>(parsedId) == stagingId_ &&
        static_cast<std::size_t>(parsedValue) == stagingReceived_ &&
        stagingLength_ > 0U && decodeHex(hex, chunk.data(), chunk.size(), decoded) &&
        stagingReceived_ + decoded <= stagingLength_;
    if (!valid) {
      printAck(static_cast<std::uint32_t>(parsedId), false, "INVALID_CHUNK",
               stagingReceived_);
      return true;
    }
    std::memcpy(buffer_ + stagingReceived_, chunk.data(), decoded);
    stagingReceived_ += decoded;
    printAck(stagingId_, true, "CHUNK", stagingReceived_);
    return true;
  }

  consumed = 0;
  if (std::sscanf(line, "api.commit %lu %n", &parsedId, &consumed) == 1 &&
      onlyWhitespace(line + consumed)) {
    const std::uint32_t id = static_cast<std::uint32_t>(parsedId);
    if (id != stagingId_ || stagingLength_ == 0U || stagingReceived_ != stagingLength_ ||
        task_ == nullptr || busy()) {
      printAck(id, false, busy() ? "BUSY" : "INCOMPLETE", stagingReceived_);
      return true;
    }
    requestId_ = id;
    requestLength_ = stagingLength_;
    stagingId_ = 0U;
    stagingLength_ = 0U;
    stagingReceived_ = 0U;
    portENTER_CRITICAL(&mux_);
    workerBusy_ = true;
    portEXIT_CRITICAL(&mux_);
    printAck(id, true, "QUEUED", requestLength_);
    xTaskNotifyGive(task_);
    return true;
  }

  if (std::sscanf(line, "api.cancel %lu %n", &parsedId, &consumed) == 1 &&
      onlyWhitespace(line + consumed)) {
    const std::uint32_t id = static_cast<std::uint32_t>(parsedId);
    if (id == stagingId_) {
      stagingId_ = 0U;
      stagingLength_ = 0U;
      stagingReceived_ = 0U;
    }
    printAck(id, true, "CANCELLED", 0U);
    return true;
  }

  printAck(static_cast<std::uint32_t>(parsedId), false, "INVALID_COMMAND");
  return true;
}

void SerialHttpBridge::taskEntry(void* context) {
  static_cast<SerialHttpBridge*>(context)->taskLoop();
}

void SerialHttpBridge::taskLoop() {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    executeRequest(requestId_, requestLength_);
    requestId_ = 0U;
    requestLength_ = 0U;
    portENTER_CRITICAL(&mux_);
    workerBusy_ = false;
    portEXIT_CRITICAL(&mux_);
  }
}

void SerialHttpBridge::executeRequest(std::uint32_t id, std::size_t length) {
  const bool stationAvailable = WiFi.status() == WL_CONNECTED;
  const bool recoveryApAvailable = WiFi.softAPIP() != IPAddress(0, 0, 0, 0);
  if (!stationAvailable && !recoveryApAvailable) {
    printResponseEnd(id, false, "NETWORK_API_UNAVAILABLE", 0U);
    return;
  }
  WiFiClient client;
  client.setTimeout(kResponseIdleTimeoutMs);
  // Prefer lwIP loopback, but not every ESP32 Arduino/lwIP build routes local
  // TCP through 127.0.0.1. Fall back to the address on which the HTTP task is
  // actually running. Both attempts are bounded and stay in this worker task.
  const IPAddress loopback(127, 0, 0, 1);
  bool connected = client.connect(loopback, 80U, 250);
  if (!connected) {
    client.stop();
    const IPAddress activeAddress = stationAvailable ? WiFi.localIP() : WiFi.softAPIP();
    connected = activeAddress != IPAddress(0, 0, 0, 0) &&
        client.connect(activeAddress, 80U, 500);
  }
  if (!connected) {
    printResponseEnd(id, false, "NETWORK_API_CONNECT_FAILED", 0U);
    return;
  }
  std::size_t written = 0U;
  while (written < length) {
    const std::size_t count = client.write(buffer_ + written, length - written);
    if (count == 0U) {
      client.stop();
      printResponseEnd(id, false, "REQUEST_WRITE_FAILED", written);
      return;
    }
    written += count;
  }
  char beginLine[96]{};
  std::snprintf(beginLine, sizeof(beginLine),
                "{\"kind\":\"api.response.begin\",\"id\":%lu}",
                static_cast<unsigned long>(id));
  if (!sendResponseLine(beginLine)) { client.stop(); return; }

  std::size_t received = 0U;
  std::uint32_t lastDataMs = millis();
  bool sawData = false;
  std::array<std::uint8_t, kChunkBytes> chunk{};
  while (received < kMaximumResponseBytes) {
    const int available = client.available();
    if (available > 0) {
      const std::size_t wanted = std::min<std::size_t>(chunk.size(), static_cast<std::size_t>(available));
      const int count = client.read(chunk.data(), wanted);
      if (count > 0) {
        sawData = true;
        lastDataMs = millis();
        char line[384]{};
        int cursor = std::snprintf(line, sizeof(line),
            "{\"kind\":\"api.response.chunk\",\"id\":%lu,\"offset\":%u,\"data\":\"",
            static_cast<unsigned long>(id), static_cast<unsigned>(received));
        static constexpr char kHex[] = "0123456789abcdef";
        for (int index = 0; index < count && cursor + 2 < static_cast<int>(sizeof(line)); ++index) {
          line[cursor++] = kHex[chunk[index] >> 4U];
          line[cursor++] = kHex[chunk[index] & 0x0FU];
        }
        line[cursor++] = '"';
        line[cursor++] = '}';
        line[cursor] = '\0';
        if (!sendResponseLine(line)) { client.stop(); return; }
        // Only advance after the entire frame has entered the bounded queue.
        // The single TX owner retains every short-write suffix.
        received += static_cast<std::size_t>(count);
        continue;
      }
    }
    if (!client.connected() && client.available() == 0) break;
    const std::uint32_t timeout = sawData ? kResponseIdleTimeoutMs : kResponseStartTimeoutMs;
    if (static_cast<std::uint32_t>(millis() - lastDataMs) >= timeout) {
      client.stop();
      printResponseEnd(id, false, sawData ? "RESPONSE_STALLED" : "RESPONSE_TIMEOUT", received);
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(1U));
  }
  client.stop();
  if (received >= kMaximumResponseBytes) {
    printResponseEnd(id, false, "RESPONSE_TOO_LARGE", received);
    return;
  }
  printResponseEnd(id, sawData, sawData ? "OK" : "EMPTY_RESPONSE", received);
}
