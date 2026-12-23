#include "coffeeroast/core.hpp"
#include "coffeeroast/fan_limit.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>

namespace coffeeroast {
namespace {

template <typename T>
T clampValue(T value, T minimum, T maximum) {
  return std::max(minimum, std::min(maximum, value));
}

bool finite(float value) {
  return std::isfinite(value);
}

bool validFanPercent(float value) {
  return finite(value) && value >= 0.0F && value <= 100.0F;
}

bool onlyWhitespaceAfter(const char* text, int consumed) {
  if (consumed < 0) {
    return false;
  }
  for (const char* cursor = text + consumed; *cursor != '\0'; ++cursor) {
    if (!std::isspace(static_cast<unsigned char>(*cursor))) {
      return false;
    }
  }
  return true;
}

bool exactCommand(const char* text, const char* expected) {
  return std::strcmp(text, expected) == 0;
}

bool parseQuotedField(const char*& cursor, char* destination, std::size_t capacity) {
  while (std::isspace(static_cast<unsigned char>(*cursor))) {
    ++cursor;
  }
  if (*cursor != '"' || capacity == 0U) {
    return false;
  }
  ++cursor;
  std::size_t length = 0U;
  while (*cursor != '\0' && *cursor != '"') {
    unsigned char value = static_cast<unsigned char>(*cursor++);
    if (value == '\\') {
      if (*cursor != '"' && *cursor != '\\') {
        return false;
      }
      value = static_cast<unsigned char>(*cursor++);
    }
    if (value < 0x20U || length + 1U >= capacity) {
      return false;
    }
    destination[length++] = static_cast<char>(value);
  }
  if (*cursor != '"') {
    return false;
  }
  ++cursor;
  destination[length] = '\0';
  return true;
}

std::uint32_t elapsedSince(std::uint32_t nowMs, std::uint32_t thenMs) {
  return nowMs - thenMs;
}

template <std::size_t Capacity>
std::size_t recipeTextLength(const std::array<char, Capacity>& text) {
  std::size_t length = 0U;
  while (length < text.size() && text[length] != '\0') {
    if (static_cast<unsigned char>(text[length]) < 0x20U) return text.size();
    ++length;
  }
  return length;
}

float interpolate(const Recipe& recipe, std::uint32_t elapsedMs, bool fan) {
  if (recipe.pointCount == 0U || recipe.pointCount > kMaxRecipePoints) {
    return 0.0F;
  }
  const ProfilePoint& first = recipe.points[0];
  if (elapsedMs <= first.timeMs) {
    return fan ? first.fanPercent : first.targetC;
  }
  const ProfilePoint& last = recipe.points[recipe.pointCount - 1U];
  if (elapsedMs >= last.timeMs) {
    return fan ? last.fanPercent : last.targetC;
  }
  for (std::size_t i = 1U; i < recipe.pointCount; ++i) {
    const ProfilePoint& right = recipe.points[i];
    if (elapsedMs <= right.timeMs) {
      const ProfilePoint& left = recipe.points[i - 1U];
      const std::uint32_t segmentMs = right.timeMs - left.timeMs;
      const float ratio = static_cast<float>(elapsedMs - left.timeMs) / static_cast<float>(segmentMs);
      const float leftValue = fan ? left.fanPercent : left.targetC;
      const float rightValue = fan ? right.fanPercent : right.targetC;
      return leftValue + (rightValue - leftValue) * ratio;
    }
  }
  return fan ? last.fanPercent : last.targetC;
}

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0; index < size; ++index) {
    crc ^= data[index];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xEDB88320U : 0U);
    }
  }
  return ~crc;
}

void secureZero(void* data, std::size_t size) {
  volatile std::uint8_t* bytes = static_cast<volatile std::uint8_t*>(data);
  for (std::size_t index = 0U; index < size; ++index) bytes[index] = 0U;
}

struct SensitiveDigest {
  std::array<std::uint8_t, kPairingClientDigestSize> value{};
  ~SensitiveDigest() { secureZero(value.data(), value.size()); }
};

struct RecordWriter {
  std::uint8_t* data;
  std::size_t capacity;
  std::size_t position{0};
  bool ok{true};

  void bytes(const void* source, std::size_t size) {
    if (!ok || size > capacity - position) {
      ok = false;
      return;
    }
    std::memcpy(data + position, source, size);
    position += size;
  }
  void u16(std::uint16_t value) {
    const std::uint8_t encoded[2] = {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8U)};
    bytes(encoded, sizeof(encoded));
  }
  void u32(std::uint32_t value) {
    const std::uint8_t encoded[4] = {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8U),
                                     static_cast<std::uint8_t>(value >> 16U), static_cast<std::uint8_t>(value >> 24U)};
    bytes(encoded, sizeof(encoded));
  }
  void u64(std::uint64_t value) {
    u32(static_cast<std::uint32_t>(value));
    u32(static_cast<std::uint32_t>(value >> 32U));
  }
  void f32(float value) {
    std::uint32_t bits = 0U;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    u32(bits);
  }
};

struct RecordReader {
  const std::uint8_t* data;
  std::size_t size;
  std::size_t position{0};
  bool ok{true};

  void bytes(void* destination, std::size_t count) {
    if (!ok || count > size - position) {
      ok = false;
      return;
    }
    std::memcpy(destination, data + position, count);
    position += count;
  }
  std::uint16_t u16() {
    std::uint8_t encoded[2]{};
    bytes(encoded, sizeof(encoded));
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(encoded[0]) |
                                      (static_cast<std::uint16_t>(encoded[1]) << 8U));
  }
  std::uint32_t u32() {
    std::uint8_t encoded[4]{};
    bytes(encoded, sizeof(encoded));
    return static_cast<std::uint32_t>(encoded[0]) | (static_cast<std::uint32_t>(encoded[1]) << 8U) |
           (static_cast<std::uint32_t>(encoded[2]) << 16U) | (static_cast<std::uint32_t>(encoded[3]) << 24U);
  }
  std::uint64_t u64() {
    const std::uint64_t low = u32();
    const std::uint64_t high = u32();
    return low | (high << 32U);
  }
  float f32() {
    const std::uint32_t bits = u32();
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }
};

}  // namespace

LineEvent BoundedLineBuffer::push(char value) {
  if (value == '\r') {
    return LineEvent::None;
  }
  if (value == '\n') {
    if (discarding_) {
      discarding_ = false;
      length_ = 0U;
      return LineEvent::None;
    }
    if (length_ == 0U || ready_) {
      return LineEvent::None;
    }
    data_[length_] = '\0';
    ready_ = true;
    return LineEvent::Ready;
  }
  if (discarding_ || ready_) {
    return LineEvent::None;
  }
  if (length_ + 1U >= data_.size()) {
    length_ = 0U;
    discarding_ = true;
    return LineEvent::Overflow;
  }
  data_[length_++] = value;
  return LineEvent::None;
}

void BoundedLineBuffer::consume() {
  length_ = 0U;
  ready_ = false;
  data_[0] = '\0';
}

ParsedCommand parseCommand(const char* line) {
  ParsedCommand parsed{};
  if (line == nullptr) {
    return parsed;
  }

  while (std::isspace(static_cast<unsigned char>(*line))) {
    ++line;
  }
  std::size_t length = std::strlen(line);
  while (length > 0U && std::isspace(static_cast<unsigned char>(line[length - 1U]))) {
    --length;
  }
  if (length == 0U || length >= kSerialLineCapacity) {
    return parsed;
  }

  char text[kSerialLineCapacity]{};
  std::memcpy(text, line, length);
  text[length] = '\0';

  if (exactCommand(text, "hello") || exactCommand(text, "get info")) parsed.type = CommandType::Info;
  else if (exactCommand(text, "status") || exactCommand(text, "get status")) parsed.type = CommandType::Status;
  else if (exactCommand(text, "recipe commit")) parsed.type = CommandType::RecipeCommit;
  else if (exactCommand(text, "wifi.scan")) parsed.type = CommandType::WifiScan;
  else if (exactCommand(text, "wifi.status")) parsed.type = CommandType::WifiStatus;
  else if (exactCommand(text, "wifi.probe")) parsed.type = CommandType::WifiProbe;
  else if (exactCommand(text, "wifi.test")) parsed.type = CommandType::WifiTest;
  else if (exactCommand(text, "wifi.forget")) parsed.type = CommandType::WifiForget;
  else if (exactCommand(text, "pairing.issue")) parsed.type = CommandType::PairingIssue;
  else if (exactCommand(text, "pairing.list")) parsed.type = CommandType::PairingList;
  else if (exactCommand(text, "esc.identify")) parsed.type = CommandType::EscIdentify;
  else if (exactCommand(text, "start")) parsed.type = CommandType::Start;
  else if (exactCommand(text, "pause")) parsed.type = CommandType::Pause;
  else if (exactCommand(text, "resume")) parsed.type = CommandType::Resume;
  else if (exactCommand(text, "stop")) parsed.type = CommandType::Stop;
  else if (exactCommand(text, "fault reset")) parsed.type = CommandType::FaultReset;
  else if (exactCommand(text, "complete acknowledge")) parsed.type = CommandType::CompleteAcknowledge;
  else {
    int pairingConsumed = -1;
    if (std::strncmp(text, "pairing.revoke", 14U) == 0 &&
        std::isspace(static_cast<unsigned char>(text[14]))) {
      const int matched = std::sscanf(text, "pairing.revoke %32s %n", parsed.pairingClientId.data(),
                                      &pairingConsumed);
      if (matched != 1 || !onlyWhitespaceAfter(text, pairingConsumed) ||
          !validControlIdentifier(parsed.pairingClientId.data(), parsed.pairingClientId.size())) {
        return parsed;
      }
      parsed.type = CommandType::PairingRevoke;
      return parsed;
    }

    if (std::strncmp(text, "wifi.set", 8U) == 0) {
      const char* cursor = text + 8U;
      if (!parseQuotedField(cursor, parsed.wifiSsid.data(), parsed.wifiSsid.size()) ||
          !parseQuotedField(cursor, parsed.wifiPassphrase.data(), parsed.wifiPassphrase.size()) ||
          !onlyWhitespaceAfter(cursor, 0)) {
        return parsed;
      }
      WifiCredentials credentials{};
      credentials.ssid = parsed.wifiSsid;
      credentials.passphrase = parsed.wifiPassphrase;
      if (!validWifiCredentials(credentials)) {
        return parsed;
      }
      parsed.type = CommandType::WifiSet;
      return parsed;
    }

    unsigned long long revision = 0U;
    unsigned long long count = 0U;
    unsigned long long futureMs = 0U;
    int consumed = -1;
    if (std::strncmp(text, "recipe begin", 12U) == 0) {
      const int matched = std::sscanf(text, "recipe begin %llu %llu %f %f %f %llu %n", &revision, &count,
                                      &parsed.kp, &parsed.ki, &parsed.kd, &futureMs, &consumed);
      if (matched != 6 || !onlyWhitespaceAfter(text, consumed) ||
          revision > std::numeric_limits<std::uint32_t>::max() || count < 2U ||
          count > kMaxRecipePoints || futureMs > std::numeric_limits<std::uint32_t>::max()) {
        return parsed;
      }
      parsed.type = CommandType::RecipeBegin;
      parsed.revision = static_cast<std::uint32_t>(revision);
      parsed.pointCount = static_cast<std::size_t>(count);
      parsed.futureMs = static_cast<std::uint32_t>(futureMs);
      return parsed;
    }

    unsigned long long index = 0U;
    unsigned long long timeMs = 0U;
    consumed = -1;
    if (std::strncmp(text, "recipe point", 12U) == 0) {
      const int matched = std::sscanf(text, "recipe point %llu %llu %f %f %n", &index, &timeMs,
                                      &parsed.targetC, &parsed.fanPercent, &consumed);
      if (matched != 4 || !onlyWhitespaceAfter(text, consumed) || index >= kMaxRecipePoints ||
          timeMs > std::numeric_limits<std::uint32_t>::max()) {
        return parsed;
      }
      parsed.type = CommandType::RecipePoint;
      parsed.pointIndex = static_cast<std::size_t>(index);
      parsed.pointTimeMs = static_cast<std::uint32_t>(timeMs);
      return parsed;
    }
    parsed.type = CommandType::Unknown;
  }
  return parsed;
}

RecipeError validateRecipeInternal(const Recipe& recipe, bool requireMonotonicTarget) {
  if (recipe.schemaVersion != 1U) {
    return RecipeError::UnsupportedSchema;
  }
  if (recipe.pointCount < 2U || recipe.pointCount > kMaxRecipePoints) {
    return RecipeError::PointCount;
  }
  if (recipe.points[0].timeMs != 0U) {
    return RecipeError::FirstPointNotZero;
  }
  std::uint32_t previousTime = recipe.points[0].timeMs;
  float previousTarget = recipe.points[0].targetC;
  for (std::size_t i = 0U; i < recipe.pointCount; ++i) {
    const ProfilePoint& point = recipe.points[i];
    if (i > 0U && point.timeMs <= previousTime) {
      return RecipeError::NonIncreasingTime;
    }
    if (!finite(point.targetC) || point.targetC < 0.0F || point.targetC > 300.0F) {
      return RecipeError::TargetOutOfRange;
    }
    if (requireMonotonicTarget && i > 0U && point.targetC + 0.0001F < previousTarget) {
      return RecipeError::TargetNotMonotonic;
    }
    if (!finite(point.fanPercent) || point.fanPercent < 0.0F || point.fanPercent > 100.0F) {
      return RecipeError::FanOutOfRange;
    }
    previousTime = point.timeMs;
    previousTarget = point.targetC;
  }
  const std::uint32_t durationMs = recipe.points[recipe.pointCount - 1U].timeMs;
  if (durationMs == 0U || durationMs > kMaxRecipeDurationMs) {
    return RecipeError::DurationOutOfRange;
  }
  const PidConfig& pid = recipe.pid;
  if (!finite(pid.kp) || !finite(pid.ki) || !finite(pid.kd) || !finite(pid.derivativeFilter) ||
      !finite(pid.integralMin) || !finite(pid.integralMax) || pid.kp < 0.0F || pid.ki < 0.0F ||
      pid.kd < 0.0F || pid.derivativeFilter < 0.0F || pid.derivativeFilter > 1.0F ||
      pid.integralMin >= pid.integralMax) {
    return RecipeError::InvalidPid;
  }
  if (recipeTextLength(recipe.name) >= recipe.name.size() ||
      recipeTextLength(recipe.description) >= recipe.description.size()) {
    return RecipeError::InvalidMetadata;
  }
  return RecipeError::None;
}

RecipeError validateRecipe(const Recipe& recipe) {
  return validateRecipeInternal(recipe, true);
}

bool encodeRecipeRecord(const Recipe& recipe, std::array<std::uint8_t, kRecipeRecordCapacity>& record,
                        std::size_t& recordSize) {
  record.fill(0U);
  recordSize = 0U;
  if (validateRecipe(recipe) != RecipeError::None) {
    return false;
  }

  RecordWriter writer{record.data(), record.size()};
  const char magic[4] = {'C', 'R', 'R', '2'};
  writer.bytes(magic, sizeof(magic));
  writer.u16(2U);
  writer.u16(recipe.schemaVersion);
  writer.u16(static_cast<std::uint16_t>(recipe.pointCount));
  writer.u16(0U);
  writer.u32(recipe.revision);
  writer.f32(recipe.pid.kp);
  writer.f32(recipe.pid.ki);
  writer.f32(recipe.pid.kd);
  writer.f32(recipe.pid.derivativeFilter);
  writer.u32(recipe.pid.futureMs);
  writer.f32(recipe.pid.integralMin);
  writer.f32(recipe.pid.integralMax);
  const std::size_t nameLength = recipeTextLength(recipe.name);
  const std::size_t descriptionLength = recipeTextLength(recipe.description);
  writer.u16(static_cast<std::uint16_t>(nameLength));
  writer.u16(static_cast<std::uint16_t>(descriptionLength));
  writer.bytes(recipe.name.data(), nameLength);
  writer.bytes(recipe.description.data(), descriptionLength);
  for (std::size_t index = 0U; index < recipe.pointCount; ++index) {
    writer.u32(recipe.points[index].timeMs);
    writer.f32(recipe.points[index].targetC);
    writer.f32(recipe.points[index].fanPercent);
  }
  if (!writer.ok || writer.position + sizeof(std::uint32_t) > writer.capacity) {
    return false;
  }
  writer.u32(crc32(record.data(), writer.position));
  if (!writer.ok) {
    return false;
  }
  recordSize = writer.position;
  return true;
}

bool decodeRecipeRecord(const std::uint8_t* record, std::size_t recordSize, Recipe& recipe) {
  recipe = {};
  if (record == nullptr || recordSize < 48U || recordSize > kRecipeRecordCapacity) {
    return false;
  }
  RecordReader crcReader{record, recordSize, recordSize - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(record, recordSize - sizeof(std::uint32_t))) {
    return false;
  }

  RecordReader reader{record, recordSize - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t formatVersion = reader.u16();
  recipe.schemaVersion = reader.u16();
  const std::uint16_t pointCount = reader.u16();
  (void)reader.u16();
  recipe.revision = reader.u32();
  const bool legacy = std::memcmp(magic, "CRR1", sizeof(magic)) == 0 && formatVersion == 1U;
  const bool metadataRecord = std::memcmp(magic, "CRR2", sizeof(magic)) == 0 && formatVersion == 2U;
  if (!reader.ok || (!legacy && !metadataRecord) ||
      pointCount < 2U || pointCount > kMaxRecipePoints) {
    recipe = {};
    return false;
  }
  recipe.pointCount = pointCount;
  recipe.pid.kp = reader.f32();
  recipe.pid.ki = reader.f32();
  recipe.pid.kd = reader.f32();
  recipe.pid.derivativeFilter = reader.f32();
  recipe.pid.futureMs = reader.u32();
  recipe.pid.integralMin = reader.f32();
  recipe.pid.integralMax = reader.f32();
  if (metadataRecord) {
    const std::uint16_t nameLength = reader.u16();
    const std::uint16_t descriptionLength = reader.u16();
    if (!reader.ok || nameLength >= recipe.name.size() ||
        descriptionLength >= recipe.description.size()) {
      recipe = {};
      return false;
    }
    reader.bytes(recipe.name.data(), nameLength);
    reader.bytes(recipe.description.data(), descriptionLength);
    recipe.name[nameLength] = '\0';
    recipe.description[descriptionLength] = '\0';
  }
  for (std::size_t index = 0U; index < recipe.pointCount; ++index) {
    recipe.points[index].timeMs = reader.u32();
    recipe.points[index].targetC = reader.f32();
    recipe.points[index].fanPercent = reader.f32();
  }
  if (!reader.ok || reader.position != reader.size ||
      validateRecipeInternal(recipe, !legacy) != RecipeError::None) {
    recipe = {};
    return false;
  }
  return true;
}

bool validWifiCredentials(const WifiCredentials& credentials) {
  const auto boundedLength = [](const auto& value) {
    std::size_t length = 0U;
    while (length < value.size() && value[length] != '\0') {
      if (static_cast<unsigned char>(value[length]) < 0x20U) {
        return value.size();
      }
      ++length;
    }
    return length;
  };
  const std::size_t ssidLength = boundedLength(credentials.ssid);
  const std::size_t passphraseLength = boundedLength(credentials.passphrase);
  bool rawPsk = passphraseLength == 64U;
  for (std::size_t index = 0U; rawPsk && index < passphraseLength; ++index) {
    const char value = credentials.passphrase[index];
    rawPsk = (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') ||
             (value >= 'A' && value <= 'F');
  }
  return ssidLength >= 1U && ssidLength < credentials.ssid.size() &&
         passphraseLength < credentials.passphrase.size() &&
         (passphraseLength == 0U || (passphraseLength >= 8U && passphraseLength <= 63U) || rawPsk);
}

bool decodePercentEncoded(const char* encoded, std::size_t encodedSize,
                          char* destination, std::size_t capacity) {
  if (encoded == nullptr || destination == nullptr || encodedSize == 0U || capacity < 2U) {
    return false;
  }
  std::memset(destination, 0, capacity);
  const auto reject = [&]() {
    std::memset(destination, 0, capacity);
    return false;
  };
  const auto nibble = [](char value, std::uint8_t& decoded) {
    if (value >= '0' && value <= '9') decoded = static_cast<std::uint8_t>(value - '0');
    else if (value >= 'a' && value <= 'f') decoded = static_cast<std::uint8_t>(value - 'a' + 10U);
    else if (value >= 'A' && value <= 'F') decoded = static_cast<std::uint8_t>(value - 'A' + 10U);
    else return false;
    return true;
  };
  std::size_t output = 0U;
  for (std::size_t index = 0U; index < encodedSize;) {
    std::uint8_t value = 0U;
    if (encoded[index] == '%') {
      if (index + 2U >= encodedSize) return reject();
      std::uint8_t high = 0U;
      std::uint8_t low = 0U;
      if (!nibble(encoded[index + 1U], high) || !nibble(encoded[index + 2U], low)) return reject();
      value = static_cast<std::uint8_t>((high << 4U) | low);
      index += 3U;
    } else {
      value = static_cast<std::uint8_t>(encoded[index++]);
    }
    if (value == 0U || output + 1U >= capacity) return reject();
    destination[output++] = static_cast<char>(value);
  }
  destination[output] = '\0';
  return output > 0U;
}

bool encodeWifiRecord(const WifiCredentials& credentials, std::array<std::uint8_t, kWifiRecordCapacity>& record,
                      std::size_t& recordSize) {
  record.fill(0U);
  recordSize = 0U;
  if (!validWifiCredentials(credentials)) {
    return false;
  }
  const std::size_t ssidLength = std::strlen(credentials.ssid.data());
  const std::size_t passphraseLength = std::strlen(credentials.passphrase.data());
  RecordWriter writer{record.data(), record.size()};
  writer.bytes("CWF1", 4U);
  writer.u16(1U);
  writer.u16(static_cast<std::uint16_t>(ssidLength));
  writer.u16(static_cast<std::uint16_t>(passphraseLength));
  writer.u16(0U);
  writer.bytes(credentials.ssid.data(), ssidLength);
  writer.bytes(credentials.passphrase.data(), passphraseLength);
  if (!writer.ok || writer.position + sizeof(std::uint32_t) > writer.capacity) {
    return false;
  }
  writer.u32(crc32(record.data(), writer.position));
  if (!writer.ok) {
    return false;
  }
  recordSize = writer.position;
  return true;
}

bool decodeWifiRecord(const std::uint8_t* record, std::size_t recordSize, WifiCredentials& credentials) {
  credentials = {};
  if (record == nullptr || recordSize < 17U || recordSize > kWifiRecordCapacity) {
    return false;
  }
  RecordReader crcReader{record, recordSize, recordSize - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(record, recordSize - sizeof(std::uint32_t))) {
    return false;
  }
  RecordReader reader{record, recordSize - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t formatVersion = reader.u16();
  const std::uint16_t ssidLength = reader.u16();
  const std::uint16_t passphraseLength = reader.u16();
  (void)reader.u16();
  if (!reader.ok || std::memcmp(magic, "CWF1", sizeof(magic)) != 0 || formatVersion != 1U ||
      ssidLength == 0U || ssidLength >= credentials.ssid.size() ||
      passphraseLength >= credentials.passphrase.size() ||
      reader.position + ssidLength + passphraseLength != reader.size) {
    return false;
  }
  reader.bytes(credentials.ssid.data(), ssidLength);
  reader.bytes(credentials.passphrase.data(), passphraseLength);
  if (!reader.ok) {
    credentials = {};
    return false;
  }
  credentials.ssid[ssidLength] = '\0';
  credentials.passphrase[passphraseLength] = '\0';
  if (!validWifiCredentials(credentials)) {
    credentials = {};
    return false;
  }
  return true;
}

bool encodeActiveRunRecord(const ActiveRunContext& context,
                           std::array<std::uint8_t, kActiveRunRecordSize>& record) {
  record.fill(0U);
  if (context.runId == 0U || context.recipeRevision == 0U) return false;
  RecordWriter writer{record.data(), record.size()};
  writer.bytes("CRUN", 4U);
  writer.u16(1U);
  writer.u16(0U);
  writer.u64(context.runId);
  writer.u32(context.recipeRevision);
  writer.u32(context.startDeviceTimeMs);
  writer.u32(0U);
  writer.u32(crc32(record.data(), writer.position));
  return writer.ok && writer.position == record.size();
}

bool decodeActiveRunRecord(const std::uint8_t* record, std::size_t recordSize,
                           ActiveRunContext& context) {
  context = {};
  if (record == nullptr || recordSize != kActiveRunRecordSize) return false;
  RecordReader crcReader{record, recordSize, recordSize - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(record, recordSize - sizeof(std::uint32_t))) return false;
  RecordReader reader{record, recordSize - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t formatVersion = reader.u16();
  const std::uint16_t reservedHeader = reader.u16();
  ActiveRunContext decoded{};
  decoded.runId = reader.u64();
  decoded.recipeRevision = reader.u32();
  decoded.startDeviceTimeMs = reader.u32();
  const std::uint32_t reservedTail = reader.u32();
  if (!reader.ok || reader.position != reader.size || std::memcmp(magic, "CRUN", sizeof(magic)) != 0 ||
      formatVersion != 1U || reservedHeader != 0U || reservedTail != 0U ||
      decoded.runId == 0U || decoded.recipeRevision == 0U) {
    return false;
  }
  context = decoded;
  return true;
}

bool validAutoEnrollSecret(const AutoEnrollSecret& secret) {
  std::uint8_t any = 0U;
  for (const std::uint8_t byte : secret) any = static_cast<std::uint8_t>(any | byte);
  return any != 0U;
}

bool encodeAutoEnrollSecretRecord(
    const AutoEnrollSecret& secret,
    std::array<std::uint8_t, kAutoEnrollSecretRecordSize>& record) {
  record.fill(0U);
  if (!validAutoEnrollSecret(secret)) return false;
  RecordWriter writer{record.data(), record.size()};
  const char magic[4] = {'C', 'A', 'E', 'S'};
  writer.bytes(magic, sizeof(magic));
  writer.u16(1U);
  writer.u16(0U);
  writer.bytes(secret.data(), secret.size());
  writer.u32(crc32(record.data(), writer.position));
  return writer.ok && writer.position == record.size();
}

bool decodeAutoEnrollSecretRecord(const std::uint8_t* record, std::size_t recordSize,
                                  AutoEnrollSecret& secret) {
  secret.fill(0U);
  if (record == nullptr || recordSize != kAutoEnrollSecretRecordSize) return false;
  RecordReader crcReader{record, recordSize, recordSize - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(record, recordSize - sizeof(std::uint32_t))) return false;
  RecordReader reader{record, recordSize - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t version = reader.u16();
  const std::uint16_t reserved = reader.u16();
  AutoEnrollSecret decoded{};
  reader.bytes(decoded.data(), decoded.size());
  if (!reader.ok || reader.position != reader.size ||
      std::memcmp(magic, "CAES", sizeof(magic)) != 0 || version != 1U || reserved != 0U ||
      !validAutoEnrollSecret(decoded)) {
    return false;
  }
  secret = decoded;
  return true;
}

bool constantTimeEqual(const std::uint8_t* left, const std::uint8_t* right, std::size_t size) {
  if (left == nullptr || right == nullptr) {
    return false;
  }
  std::uint8_t difference = 0U;
  for (std::size_t index = 0U; index < size; ++index) {
    difference |= static_cast<std::uint8_t>(left[index] ^ right[index]);
  }
  return difference == 0U;
}

bool validControlIdentifier(const char* value, std::size_t capacity) {
  if (value == nullptr || capacity < 2U) return false;
  std::size_t length = 0U;
  while (length < capacity && value[length] != '\0') {
    const unsigned char character = static_cast<unsigned char>(value[length]);
    const bool allowed = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                         (character >= '0' && character <= '9') || character == '-' || character == '_' ||
                         character == '.';
    if (!allowed) return false;
    ++length;
  }
  return length > 0U && length < capacity;
}

std::size_t PairingClientRegistry::count() const {
  std::size_t result = 0U;
  for (const auto& client : clients_) {
    if (client.occupied) ++result;
  }
  return result;
}

const PairingClient* PairingClientRegistry::at(std::size_t index) const {
  return index < clients_.size() && clients_[index].occupied ? &clients_[index] : nullptr;
}

bool PairingClientRegistry::upsert(
    const char* clientId, const std::array<std::uint8_t, kPairingClientDigestSize>& digest) {
  if (!validControlIdentifier(clientId, kPairingClientIdCapacity)) return false;
  bool nonZeroDigest = false;
  for (std::uint8_t byte : digest) nonZeroDigest |= byte != 0U;
  if (!nonZeroDigest) return false;
  PairingClient* destination = nullptr;
  for (auto& client : clients_) {
    if (client.occupied && std::strncmp(client.id.data(), clientId, client.id.size()) == 0) {
      destination = &client;
    } else if (client.occupied && constantTimeEqual(client.digest.data(), digest.data(), digest.size())) {
      return false;
    } else if (!client.occupied && destination == nullptr) {
      destination = &client;
    }
  }
  if (destination == nullptr) return false;
  secureZero(destination, sizeof(*destination));
  std::strncpy(destination->id.data(), clientId, destination->id.size() - 1U);
  destination->digest = digest;
  destination->occupied = true;
  return true;
}

bool PairingClientRegistry::revoke(const char* clientId) {
  if (!validControlIdentifier(clientId, kPairingClientIdCapacity)) return false;
  for (auto& client : clients_) {
    if (client.occupied && std::strncmp(client.id.data(), clientId, client.id.size()) == 0) {
      secureZero(&client, sizeof(client));
      return true;
    }
  }
  return false;
}

bool PairingClientRegistry::authenticate(
    const std::uint8_t* digest, std::array<char, kPairingClientIdCapacity>& clientId) const {
  clientId.fill('\0');
  if (digest == nullptr) return false;
  const PairingClient* match = nullptr;
  for (const auto& client : clients_) {
    const bool equal = constantTimeEqual(client.digest.data(), digest, kPairingClientDigestSize);
    if (client.occupied && equal) match = &client;
  }
  if (match == nullptr) return false;
  clientId = match->id;
  return true;
}

void PairingClientRegistry::clearSensitive() {
  secureZero(clients_.data(), sizeof(clients_));
}

bool encodePairingClientRecord(const PairingClientRegistry& clients,
                               std::array<std::uint8_t, kPairingClientRecordCapacity>& record,
                               std::size_t& recordSize) {
  record.fill(0U);
  recordSize = 0U;
  RecordWriter writer{record.data(), record.size()};
  const char magic[4] = {'C', 'R', 'P', 'C'};
  writer.bytes(magic, sizeof(magic));
  writer.u16(1U);
  writer.u16(static_cast<std::uint16_t>(kMaximumPairingClients));
  writer.u16(static_cast<std::uint16_t>(clients.count()));
  writer.u16(0U);
  for (std::size_t index = 0U; index < kMaximumPairingClients; ++index) {
    const PairingClient* client = clients.at(index);
    const std::uint16_t occupied = client == nullptr ? 0U : 1U;
    const std::size_t idLength = client == nullptr ? 0U : std::strlen(client->id.data());
    if (client != nullptr && !validControlIdentifier(client->id.data(), client->id.size())) return false;
    writer.u16(occupied);
    writer.u16(static_cast<std::uint16_t>(idLength));
    std::array<char, kPairingClientIdCapacity - 1U> fixedId{};
    if (client != nullptr) std::memcpy(fixedId.data(), client->id.data(), idLength);
    writer.bytes(fixedId.data(), fixedId.size());
    std::array<std::uint8_t, kPairingClientDigestSize> emptyDigest{};
    writer.bytes(client == nullptr ? emptyDigest.data() : client->digest.data(), emptyDigest.size());
  }
  if (!writer.ok || writer.position + sizeof(std::uint32_t) > writer.capacity) return false;
  writer.u32(crc32(record.data(), writer.position));
  if (!writer.ok) return false;
  recordSize = writer.position;
  return true;
}

bool decodePairingClientRecord(const std::uint8_t* record, std::size_t recordSize,
                               PairingClientRegistry& clients) {
  clients.clearSensitive();
  constexpr std::size_t kExpectedSize = 12U + kMaximumPairingClients *
      (4U + (kPairingClientIdCapacity - 1U) + kPairingClientDigestSize) + 4U;
  if (record == nullptr || recordSize != kExpectedSize || recordSize > kPairingClientRecordCapacity) return false;
  RecordReader crcReader{record, recordSize, recordSize - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(record, recordSize - sizeof(std::uint32_t))) return false;
  RecordReader reader{record, recordSize - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t version = reader.u16();
  const std::uint16_t slots = reader.u16();
  const std::uint16_t expectedCount = reader.u16();
  const std::uint16_t reserved = reader.u16();
  if (!reader.ok || std::memcmp(magic, "CRPC", 4U) != 0 || version != 1U ||
      slots != kMaximumPairingClients || expectedCount > kMaximumPairingClients || reserved != 0U) return false;
  for (std::size_t index = 0U; index < kMaximumPairingClients; ++index) {
    const std::uint16_t occupied = reader.u16();
    const std::uint16_t idLength = reader.u16();
    std::array<char, kPairingClientIdCapacity> id{};
    reader.bytes(id.data(), kPairingClientIdCapacity - 1U);
    SensitiveDigest digest{};
    reader.bytes(digest.value.data(), digest.value.size());
    if (!reader.ok || occupied > 1U || idLength >= kPairingClientIdCapacity ||
        (occupied == 0U && idLength != 0U)) {
      clients.clearSensitive();
      return false;
    }
    if (occupied == 0U) {
      bool clean = true;
      for (std::size_t byte = 0U; byte < kPairingClientIdCapacity - 1U; ++byte) clean &= id[byte] == '\0';
      for (std::uint8_t byte : digest.value) clean &= byte == 0U;
      if (!clean) {
        clients.clearSensitive();
        return false;
      }
      continue;
    }
    id[idLength] = '\0';
    for (std::size_t byte = idLength; byte < kPairingClientIdCapacity - 1U; ++byte) {
      if (id[byte] != '\0') {
        clients.clearSensitive();
        return false;
      }
    }
    if (std::strlen(id.data()) != idLength) {
      clients.clearSensitive();
      return false;
    }
    bool nonZeroDigest = false;
    for (std::uint8_t byte : digest.value) nonZeroDigest |= byte != 0U;
    bool duplicateId = false;
    for (std::size_t existingIndex = 0U; existingIndex < kMaximumPairingClients; ++existingIndex) {
      const PairingClient* existing = clients.at(existingIndex);
      duplicateId |= existing != nullptr && std::strncmp(existing->id.data(), id.data(), existing->id.size()) == 0;
    }
    std::array<char, kPairingClientIdCapacity> duplicateDigestId{};
    const bool duplicateDigest = clients.authenticate(digest.value.data(), duplicateDigestId);
    if (!nonZeroDigest || duplicateId || duplicateDigest ||
        !validControlIdentifier(id.data(), id.size()) || !clients.upsert(id.data(), digest.value)) {
      clients.clearSensitive();
      return false;
    }
  }
  if (reader.position != reader.size || clients.count() != expectedCount) {
    clients.clearSensitive();
    return false;
  }
  return true;
}

void ControlLease::expireIfNeeded(std::uint32_t nowMs) {
  if (active_ && static_cast<std::uint32_t>(nowMs - lastActivityMs_) >= timeoutMs_) {
    clientId_.fill('\0');
    token_ = 0U;
    active_ = false;
  }
}

LeaseAcquireResult ControlLease::acquire(std::uint32_t nowMs, const char* clientId, std::uint64_t proposedToken) {
  if (!validControlIdentifier(clientId, clientId_.size()) || proposedToken == 0U) {
    return LeaseAcquireResult::Invalid;
  }
  expireIfNeeded(nowMs);
  if (active_) {
    if (std::strncmp(clientId_.data(), clientId, clientId_.size()) != 0) return LeaseAcquireResult::Busy;
    return LeaseAcquireResult::Existing;
  }
  std::strncpy(clientId_.data(), clientId, clientId_.size() - 1U);
  clientId_[clientId_.size() - 1U] = '\0';
  token_ = proposedToken;
  lastActivityMs_ = nowMs;
  active_ = true;
  return LeaseAcquireResult::Acquired;
}

bool ControlLease::validateAndRenew(std::uint32_t nowMs, const char* clientId, std::uint64_t token) {
  expireIfNeeded(nowMs);
  if (!active_ || token == 0U || !validControlIdentifier(clientId, clientId_.size()) ||
      std::strncmp(clientId_.data(), clientId, clientId_.size()) != 0 || token_ != token) {
    return false;
  }
  lastActivityMs_ = nowMs;
  return true;
}

bool ControlLease::release(std::uint32_t nowMs, const char* clientId, std::uint64_t token) {
  if (!validateAndRenew(nowMs, clientId, token)) return false;
  clientId_.fill('\0');
  token_ = 0U;
  lastActivityMs_ = 0U;
  active_ = false;
  return true;
}

void ControlLease::revokeClient(const char* clientId) {
  if (!active_ || !validControlIdentifier(clientId, clientId_.size()) ||
      std::strncmp(clientId_.data(), clientId, clientId_.size()) != 0) return;
  clientId_.fill('\0');
  token_ = 0U;
  lastActivityMs_ = 0U;
  active_ = false;
}

bool ControlLease::active(std::uint32_t nowMs) {
  expireIfNeeded(nowMs);
  return active_;
}

std::uint32_t ControlLease::remainingMs(std::uint32_t nowMs) const {
  if (!active_) return 0U;
  const std::uint32_t elapsed = static_cast<std::uint32_t>(nowMs - lastActivityMs_);
  return elapsed >= timeoutMs_ ? 0U : timeoutMs_ - elapsed;
}

RequestCheckResult ControlRequestCache::check(const char* clientId, const char* requestId, ControlAction action,
                                              CachedControlResult& result) const {
  if (!validControlIdentifier(clientId, kControlClientIdCapacity) ||
      !validControlIdentifier(requestId, kControlRequestIdCapacity)) {
    return RequestCheckResult::Invalid;
  }
  for (const auto& entry : entries_) {
    if (!entry.occupied || std::strncmp(entry.clientId.data(), clientId, entry.clientId.size()) != 0 ||
        std::strncmp(entry.requestId.data(), requestId, entry.requestId.size()) != 0) {
      continue;
    }
    if (entry.action != action) return RequestCheckResult::Conflict;
    result = entry.result;
    return RequestCheckResult::Duplicate;
  }
  return RequestCheckResult::NewRequest;
}

bool ControlRequestCache::remember(const char* clientId, const char* requestId, ControlAction action,
                                   CachedControlResult result) {
  CachedControlResult ignored{};
  if (check(clientId, requestId, action, ignored) != RequestCheckResult::NewRequest) return false;
  auto& entry = entries_[next_];
  entry = {};
  std::strncpy(entry.clientId.data(), clientId, entry.clientId.size() - 1U);
  std::strncpy(entry.requestId.data(), requestId, entry.requestId.size() - 1U);
  entry.action = action;
  entry.result = result;
  entry.occupied = true;
  next_ = (next_ + 1U) % entries_.size();
  return true;
}

void ControlRequestCache::forgetClient(const char* clientId) {
  if (!validControlIdentifier(clientId, kControlClientIdCapacity)) return;
  for (auto& entry : entries_) {
    if (entry.occupied && std::strncmp(entry.clientId.data(), clientId, entry.clientId.size()) == 0) entry = {};
  }
}

float targetAt(const Recipe& recipe, std::uint32_t elapsedMs) {
  return interpolate(recipe, elapsedMs, false);
}

float fanAt(const Recipe& recipe, std::uint32_t elapsedMs) {
  return interpolate(recipe, elapsedMs, true);
}

std::uint32_t recipeDurationMs(const Recipe& recipe) {
  return recipe.pointCount == 0U || recipe.pointCount > kMaxRecipePoints
             ? 0U
             : recipe.points[recipe.pointCount - 1U].timeMs;
}

void PidController::configure(const PidConfig& config) {
  config_ = config;
}

void PidController::reset(std::uint32_t nowMs, float measurement) {
  previousTimeMs_ = nowMs;
  previousMeasurement_ = finite(measurement) ? measurement : 0.0F;
  integral_ = 0.0F;
  filteredDerivative_ = 0.0F;
  initialized_ = finite(measurement);
}

void PidController::resume(std::uint32_t nowMs, float measurement) {
  previousTimeMs_ = nowMs;
  previousMeasurement_ = finite(measurement) ? measurement : previousMeasurement_;
  filteredDerivative_ = 0.0F;
  initialized_ = finite(measurement);
}

float PidController::update(std::uint32_t nowMs, float setpoint, float measurement) {
  return update(nowMs, setpoint, measurement, 0.0F, 1.0F);
}

float PidController::update(std::uint32_t nowMs, float setpoint, float measurement,
                            float outputBiasPercent, float gainScale) {
  if (!finite(setpoint) || !finite(measurement)) {
    return 0.0F;
  }
  if (!initialized_) {
    reset(nowMs, measurement);
  }

  const float error = setpoint - measurement;
  const float bias = finite(outputBiasPercent)
      ? clampValue(outputBiasPercent, 0.0F, 100.0F) : 0.0F;
  const float scale = finite(gainScale) ? clampValue(gainScale, 0.1F, 5.0F) : 1.0F;
  const float kp = config_.kp * scale;
  const float ki = config_.ki * scale;
  const float kd = config_.kd * scale;
  const std::uint32_t deltaMs = elapsedSince(nowMs, previousTimeMs_);
  if (deltaMs == 0U) {
    return clampValue(bias + kp * error + ki * integral_, 0.0F, 100.0F);
  }

  const float deltaSeconds = static_cast<float>(deltaMs) / 1000.0F;
  const float measurementDerivative = (measurement - previousMeasurement_) / deltaSeconds;
  const float alpha = clampValue(config_.derivativeFilter, 0.0F, 1.0F);
  filteredDerivative_ = alpha * measurementDerivative + (1.0F - alpha) * filteredDerivative_;

  const float candidateIntegral = clampValue(integral_ + error * deltaSeconds,
                                              config_.integralMin, config_.integralMax);
  const float candidateOutput = bias + kp * error + ki * candidateIntegral -
                                kd * filteredDerivative_;
  const bool saturatingHigh = candidateOutput > 100.0F && error > 0.0F;
  const bool saturatingLow = candidateOutput < 0.0F && error < 0.0F;
  if (!saturatingHigh && !saturatingLow) {
    integral_ = candidateIntegral;
  }

  const float output = bias + kp * error + ki * integral_ - kd * filteredDerivative_;
  previousTimeMs_ = nowMs;
  previousMeasurement_ = measurement;
  return clampValue(output, 0.0F, 100.0F);
}

void ProfileThermalController::configure(const PidConfig& pid,
                                         const ThermalControlConfig& thermal) {
  pid_.configure(pid);
  config_ = thermal;
}

void ProfileThermalController::reset(std::uint32_t nowMs, float measurement) {
  pid_.reset(nowMs, measurement);
  previousRateTimeMs_ = nowMs;
  previousRateMeasurementC_ = finite(measurement) ? measurement : 0.0F;
  measuredRoRCPerMin_ = 0.0F;
  rateInitialized_ = finite(measurement);
}

void ProfileThermalController::resume(std::uint32_t nowMs, float measurement) {
  pid_.resume(nowMs, measurement);
  previousRateTimeMs_ = nowMs;
  previousRateMeasurementC_ = finite(measurement) ? measurement : previousRateMeasurementC_;
  measuredRoRCPerMin_ = 0.0F;
  rateInitialized_ = finite(measurement);
}

float ProfileThermalController::gainScale(float targetC) const {
  std::size_t stage = 0U;
  if (targetC >= config_.lateStageStartC) stage = 2U;
  else if (targetC >= config_.middleStageStartC) stage = 1U;
  const float scale = config_.pidGainScale[stage];
  return finite(scale) ? clampValue(scale, 0.1F, 5.0F) : 1.0F;
}

void ProfileThermalController::updateMeasuredRate(std::uint32_t nowMs,
                                                  float measurementC) {
  if (!finite(measurementC)) return;
  if (!rateInitialized_) {
    reset(nowMs, measurementC);
    return;
  }
  const std::uint32_t deltaMs = elapsedSince(nowMs, previousRateTimeMs_);
  const std::uint32_t minimumSampleMs = std::max<std::uint32_t>(
      100U, config_.minimumRateSampleMs);
  if (deltaMs < minimumSampleMs) return;
  const float rawRate = (measurementC - previousRateMeasurementC_) * 60'000.0F /
                        static_cast<float>(deltaMs);
  const float alpha = finite(config_.rateFilter)
      ? clampValue(config_.rateFilter, 0.01F, 1.0F) : 0.20F;
  measuredRoRCPerMin_ = alpha * rawRate + (1.0F - alpha) * measuredRoRCPerMin_;
  previousRateTimeMs_ = nowMs;
  previousRateMeasurementC_ = measurementC;
}

ThermalControlResult ProfileThermalController::update(
    std::uint32_t nowMs, float targetC, float futureTargetC,
    std::uint32_t lookaheadMs, float measurementC, float fanDemandPercent) {
  ThermalControlResult result{};
  if (!finite(targetC) || !finite(futureTargetC) || !finite(measurementC) ||
      !finite(fanDemandPercent)) return result;
  updateMeasuredRate(nowMs, measurementC);
  if (lookaheadMs > 0U) {
    result.targetRoRCPerMin = (futureTargetC - targetC) * 60'000.0F /
                             static_cast<float>(lookaheadMs);
  }
  result.measuredRoRCPerMin = measuredRoRCPerMin_;
  if (config_.feedForwardEnabled) {
    const float overshootC = std::max(0.0F, measurementC - targetC);
    const float targetReferenceC = finite(config_.targetReferenceC)
        ? config_.targetReferenceC : 100.0F;
    const float rawFeedForward = config_.baseHeaterPercent +
        config_.heaterPercentPerTargetC * (targetC - targetReferenceC) +
        config_.heaterPercentPerTargetRoRCPerMin * result.targetRoRCPerMin +
        config_.heaterPercentPerFanPercent *
            (fanDemandPercent - config_.fanReferencePercent) -
        std::max(0.0F, config_.overshootCorrectionPercentPerC) * overshootC;
    result.feedForwardPercent = finite(rawFeedForward)
        ? clampValue(rawFeedForward, 0.0F, 100.0F) : 0.0F;
  }
  const float horizonSeconds = finite(config_.rorFeedbackHorizonSeconds)
      ? clampValue(config_.rorFeedbackHorizonSeconds, 0.0F, 120.0F) : 0.0F;
  const float rateCorrectionC =
      (result.targetRoRCPerMin - result.measuredRoRCPerMin) * horizonSeconds / 60.0F;
  result.heaterDemandPercent = pid_.update(
      nowMs, futureTargetC + rateCorrectionC, measurementC,
      result.feedForwardPercent, gainScale(targetC));
  return result;
}

HeaterWindow::HeaterWindow(std::uint32_t windowMs, std::uint32_t minimumPulseMs)
    : windowMs_(std::max<std::uint32_t>(1U, windowMs)),
      minimumPulseMs_(std::min(std::max<std::uint32_t>(1U, minimumPulseMs), std::max<std::uint32_t>(1U, windowMs_ / 2U))) {}

void HeaterWindow::reset(std::uint32_t nowMs) {
  windowStartMs_ = nowMs;
  latchedOnMs_ = 0U;
  remainderMs_ = 0.0F;
  initialized_ = true;
  wasEnabled_ = false;
}

bool HeaterWindow::update(std::uint32_t nowMs, float powerPercent, bool enabled) {
  const float power = finite(powerPercent) ? clampValue(powerPercent, 0.0F, 100.0F) : 0.0F;
  if (!enabled || power <= 0.0F) {
    remainderMs_ = 0.0F;
    wasEnabled_ = false;
    return false;
  }
  bool latchPower = false;
  if (!initialized_ || !wasEnabled_) {
    windowStartMs_ = nowMs;
    initialized_ = true;
    latchPower = true;
  }
  wasEnabled_ = true;

  const std::uint32_t elapsed = elapsedSince(nowMs, windowStartMs_);
  if (elapsed >= windowMs_) {
    const std::uint32_t completedWindows = elapsed / windowMs_;
    windowStartMs_ += completedWindows * windowMs_;
    latchPower = true;
  }
  if (latchPower) {
    // Match the output service quantum; carry fractional energy into the next
    // window instead of permanently discarding low/high duty requests. This
    // is commanded ON-time, not measured AC power or mains synchronization.
    const float requestedOnMs = static_cast<float>(windowMs_) * power / 100.0F;
    const float budgetMs = requestedOnMs + remainderMs_;
    const float quantumMs = static_cast<float>(minimumPulseMs_);
    const float roundedMs = std::round(budgetMs / quantumMs) * quantumMs;
    latchedOnMs_ = static_cast<std::uint32_t>(
        clampValue(roundedMs, 0.0F, static_cast<float>(windowMs_)));
    if (windowMs_ - latchedOnMs_ < minimumPulseMs_) latchedOnMs_ = windowMs_;
    remainderMs_ = budgetMs - static_cast<float>(latchedOnMs_);
    if (power >= 100.0F) {
      latchedOnMs_ = windowMs_;
      remainderMs_ = 0.0F;
    }
  }
  const std::uint32_t positionMs = elapsedSince(nowMs, windowStartMs_);
  return latchedOnMs_ > 0U && positionMs < latchedOnMs_;
}

namespace {

bool validRoastLogType(RoastLogRecordType type) {
  return type == RoastLogRecordType::Start || type == RoastLogRecordType::Sample ||
         type == RoastLogRecordType::SafetyEvent || type == RoastLogRecordType::Finish ||
         type == RoastLogRecordType::ControlEnd || type == RoastLogRecordType::Metadata;
}

bool validAppliedPid(const PidConfig& pid) {
  return std::isfinite(pid.kp) && std::isfinite(pid.ki) && std::isfinite(pid.kd) &&
         std::isfinite(pid.derivativeFilter) && std::isfinite(pid.integralMin) &&
         std::isfinite(pid.integralMax) && pid.kp >= 0.0F && pid.ki >= 0.0F &&
         pid.kd >= 0.0F && pid.derivativeFilter >= 0.0F && pid.derivativeFilter <= 1.0F &&
         pid.futureMs > 0U && pid.integralMin < pid.integralMax;
}

bool validAppliedThermalControl(const ThermalControlConfig& thermal) {
  return std::isfinite(thermal.baseHeaterPercent) &&
         std::isfinite(thermal.heaterPercentPerTargetC) &&
         std::isfinite(thermal.targetReferenceC) &&
         std::isfinite(thermal.heaterPercentPerTargetRoRCPerMin) &&
         std::isfinite(thermal.heaterPercentPerFanPercent) &&
         std::isfinite(thermal.overshootCorrectionPercentPerC) &&
         std::isfinite(thermal.fanReferencePercent) &&
         std::isfinite(thermal.rorFeedbackHorizonSeconds) &&
         std::isfinite(thermal.rateFilter) && thermal.rateFilter >= 0.0F &&
         thermal.rateFilter <= 1.0F && std::isfinite(thermal.middleStageStartC) &&
         std::isfinite(thermal.lateStageStartC) &&
         std::isfinite(thermal.pidGainScale[0]) && std::isfinite(thermal.pidGainScale[1]) &&
         std::isfinite(thermal.pidGainScale[2]);
}

bool validRoastLogReason(RoastLogEndReason reason) {
  switch (reason) {
    case RoastLogEndReason::None:
    case RoastLogEndReason::RecipeCompleted:
    case RoastLogEndReason::UserStopped:
    case RoastLogEndReason::Fault:
    case RoastLogEndReason::Interrupted:
    case RoastLogEndReason::PauseTimeout:
    case RoastLogEndReason::AutoStopped: return true;
  }
  return false;
}

bool validRoastLogState(RoastState state) {
  switch (state) {
    case RoastState::Idle:
    case RoastState::Ready:
    case RoastState::Preheat:
    case RoastState::Roasting:
    case RoastState::Paused:
    case RoastState::Interrupted:
    case RoastState::Cooling:
    case RoastState::Completed:
    case RoastState::Fault: return true;
  }
  return false;
}

bool validRoastLogFault(FaultCode fault) {
  switch (fault) {
    case FaultCode::None:
    case FaultCode::SensorInvalid:
    case FaultCode::SensorStale:
    case FaultCode::OverTemperature:
    case FaultCode::FanInsufficient:
    case FaultCode::ControlLoopStall:
    case FaultCode::AdapterFailure: return true;
  }
  return false;
}

bool validRoastLogFrame(const RoastLogFrame& frame) {
  if (!validRoastLogType(frame.type) || !validRoastLogReason(frame.endReason) ||
      !validRoastLogState(frame.state) || !validRoastLogFault(frame.fault) || frame.runId == 0U ||
      frame.sequence >= kMaximumRoastLogFramesPerRun ||
      frame.heaterPermille > 1000U || frame.fanDemandPermille > 1000U || frame.fanAppliedPermille > 1000U ||
      frame.temperatureMilliC < -20'000 || frame.temperatureMilliC > 450'000 ||
      frame.targetMilliC < -20'000 || frame.targetMilliC > 300'000) return false;
  if ((frame.type == RoastLogRecordType::Start) != (frame.sequence == 0U)) return false;
  if (frame.type == RoastLogRecordType::Start || frame.type == RoastLogRecordType::Sample) {
    if (frame.fault != FaultCode::None || frame.endReason != RoastLogEndReason::None) return false;
  }
  if (frame.type == RoastLogRecordType::SafetyEvent &&
      (frame.fault == FaultCode::None || frame.endReason != RoastLogEndReason::None || frame.heaterOn)) return false;
  if (frame.type == RoastLogRecordType::Finish) {
    if (frame.endReason == RoastLogEndReason::None || frame.heaterOn ||
        ((frame.endReason == RoastLogEndReason::Fault) != (frame.fault != FaultCode::None))) return false;
  }
  if (frame.type == RoastLogRecordType::ControlEnd) {
    if (frame.endReason == RoastLogEndReason::None ||
        (frame.state == RoastState::Paused && !frame.paused) ||
        (frame.state != RoastState::Preheat && frame.state != RoastState::Roasting &&
         frame.state != RoastState::Paused)) return false;
  }
  if (frame.type == RoastLogRecordType::Metadata) {
    if (frame.metadataKind == RoastLogMetadataKind::None || frame.fault != FaultCode::None ||
        frame.endReason != RoastLogEndReason::None || frame.state != RoastState::Idle ||
        frame.heaterOn || frame.sensorOk || frame.paused ||
        frame.deviceTimeMs != static_cast<std::uint32_t>(frame.metadataKind)) return false;
    if (frame.metadataKind == RoastLogMetadataKind::AppliedPid &&
        !validAppliedPid(frame.appliedPid)) return false;
    if (frame.metadataKind == RoastLogMetadataKind::AppliedThermalControl &&
        !validAppliedThermalControl(frame.appliedThermalControl)) return false;
    if (frame.metadataKind != RoastLogMetadataKind::AppliedPid &&
        frame.metadataKind != RoastLogMetadataKind::AppliedThermalControl) return false;
  }
  if (frame.type != RoastLogRecordType::ControlEnd && frame.paused) return false;
  bool terminated = false;
  std::size_t firmwareLength = 0U;
  for (char character : frame.firmwareVersion) {
    if (character == '\0') {
      terminated = true;
    } else {
      if (terminated || static_cast<unsigned char>(character) < 0x21U ||
          static_cast<unsigned char>(character) > 0x7EU) return false;
      ++firmwareLength;
    }
  }
  if (!terminated) return false;
  bool recipeTerminated = false;
  std::size_t recipeLength = 0U;
  for (char character : frame.recipeId) {
    if (character == '\0') {
      recipeTerminated = true;
    } else {
      const unsigned char value = static_cast<unsigned char>(character);
      const bool allowed = (value >= 'a' && value <= 'z') ||
                           (value >= 'A' && value <= 'Z') ||
                           (value >= '0' && value <= '9') || value == '-' ||
                           value == '_' || value == '.';
      if (recipeTerminated || !allowed) return false;
      ++recipeLength;
    }
  }
  if (!recipeTerminated) return false;
  if (frame.type == RoastLogRecordType::Start) return firmwareLength > 0U;
  return firmwareLength == 0U && recipeLength == 0U;
}

}  // namespace

RoastLogQueuePushResult RoastLogEventQueue::push(const RoastLogQueueEntry& entry) {
  bool droppedSample = false;
  if (size_ == entries_.size()) {
    if (!entry.critical) return RoastLogQueuePushResult::SampleRejected;
    std::size_t removable = size_;
    for (std::size_t index = 0U; index < size_; ++index) {
      if (!entries_[index].critical) {
        removable = index;
        break;
      }
    }
    if (removable == size_) {
      if (reservedCriticalOccupied_) return RoastLogQueuePushResult::CriticalRejected;
      reservedCritical_ = entry;
      reservedCriticalOccupied_ = true;
      return RoastLogQueuePushResult::EnqueuedInReservedCriticalSlot;
    }
    for (std::size_t index = removable + 1U; index < size_; ++index) {
      entries_[index - 1U] = entries_[index];
    }
    --size_;
    droppedSample = true;
  }
  entries_[size_++] = entry;
  return droppedSample ? RoastLogQueuePushResult::EnqueuedAfterDroppingSample
                       : RoastLogQueuePushResult::Enqueued;
}

bool RoastLogEventQueue::pop(RoastLogQueueEntry& entry) {
  if (size_ > 0U) {
    entry = entries_[0];
    for (std::size_t index = 1U; index < size_; ++index) entries_[index - 1U] = entries_[index];
    --size_;
    return true;
  }
  if (reservedCriticalOccupied_) {
    entry = reservedCritical_;
    reservedCritical_ = {};
    reservedCriticalOccupied_ = false;
    return true;
  }
  return false;
}

bool encodeRoastLogFrame(const RoastLogFrame& frame,
                         std::array<std::uint8_t, kRoastLogFrameSize>& encoded) {
  encoded.fill(0U);
  if (!validRoastLogFrame(frame)) return false;
  RecordWriter writer{encoded.data(), encoded.size()};
  writer.bytes("CRLG", 4U);
  const std::uint16_t version = frame.temperatureCorrected ? 5U : frame.type == RoastLogRecordType::ControlEnd ? 3U
      : (frame.type == RoastLogRecordType::Metadata ? 4U : 2U);
  writer.u16(version);
  const std::uint8_t type = static_cast<std::uint8_t>(frame.type);
  const std::uint8_t flags = static_cast<std::uint8_t>((frame.heaterOn ? 1U : 0U) |
                                                       (frame.sensorOk ? 2U : 0U) |
                                                       (frame.paused ? 4U : 0U));
  writer.bytes(&type, 1U);
  writer.bytes(&flags, 1U);
  writer.u32(frame.sequence);
  writer.u64(frame.runId);
  if (frame.type == RoastLogRecordType::Metadata) {
    // Metadata uses the same 96-byte envelope but a distinct v4 payload.  A
    // 64-byte payload is enough for the complete scalar ThermalControlConfig
    // (61 bytes) and leaves no native-layout/padding dependency.
    writer.u32(static_cast<std::uint32_t>(frame.metadataKind));
    std::array<std::uint8_t, 64U> metadata{};
    RecordWriter metadataWriter{metadata.data(), metadata.size()};
    if (frame.metadataKind == RoastLogMetadataKind::AppliedPid) {
      metadataWriter.f32(frame.appliedPid.kp);
      metadataWriter.f32(frame.appliedPid.ki);
      metadataWriter.f32(frame.appliedPid.kd);
      metadataWriter.f32(frame.appliedPid.derivativeFilter);
      metadataWriter.u32(frame.appliedPid.futureMs);
      metadataWriter.f32(frame.appliedPid.integralMin);
      metadataWriter.f32(frame.appliedPid.integralMax);
    } else if (frame.metadataKind == RoastLogMetadataKind::AppliedThermalControl) {
      const auto& thermal = frame.appliedThermalControl;
      const std::uint8_t feedForward = thermal.feedForwardEnabled ? 1U : 0U;
      metadataWriter.bytes(&feedForward, sizeof(feedForward));
      metadataWriter.f32(thermal.baseHeaterPercent);
      metadataWriter.f32(thermal.heaterPercentPerTargetC);
      metadataWriter.f32(thermal.targetReferenceC);
      metadataWriter.f32(thermal.heaterPercentPerTargetRoRCPerMin);
      metadataWriter.f32(thermal.heaterPercentPerFanPercent);
      metadataWriter.f32(thermal.overshootCorrectionPercentPerC);
      metadataWriter.f32(thermal.fanReferencePercent);
      metadataWriter.f32(thermal.rorFeedbackHorizonSeconds);
      metadataWriter.f32(thermal.rateFilter);
      metadataWriter.u32(thermal.minimumRateSampleMs);
      metadataWriter.f32(thermal.middleStageStartC);
      metadataWriter.f32(thermal.lateStageStartC);
      metadataWriter.f32(thermal.pidGainScale[0]);
      metadataWriter.f32(thermal.pidGainScale[1]);
      metadataWriter.f32(thermal.pidGainScale[2]);
    }
    writer.bytes(metadata.data(), metadata.size());
    const std::uint32_t reservedMetadata = 0U;
    writer.u32(reservedMetadata);
  } else {
    writer.u32(frame.deviceTimeMs);
    writer.u32(frame.elapsedMs);
    writer.u32(frame.recipeRevision);
    writer.u32(static_cast<std::uint32_t>(frame.temperatureMilliC));
    writer.u32(static_cast<std::uint32_t>(frame.targetMilliC));
    writer.u16(frame.heaterPermille);
    writer.u16(frame.fanDemandPermille);
    writer.u16(frame.fanAppliedPermille);
    const std::uint8_t state = static_cast<std::uint8_t>(frame.state);
    const std::uint8_t fault = static_cast<std::uint8_t>(frame.fault);
    const std::uint8_t reason = static_cast<std::uint8_t>(frame.endReason);
    const std::uint8_t reservedByte = 0U;
    writer.bytes(&state, 1U);
    writer.bytes(&fault, 1U);
    writer.bytes(&reason, 1U);
    writer.bytes(&reservedByte, 1U);
    writer.bytes(frame.firmwareVersion.data(), frame.firmwareVersion.size());
    writer.bytes(frame.recipeId.data(), frame.recipeId.size());
  }
  if (!writer.ok || writer.position != kRoastLogFrameSize - sizeof(std::uint32_t)) return false;
  writer.u32(crc32(encoded.data(), writer.position));
  return writer.ok && writer.position == encoded.size();
}

bool decodeRoastLogFrame(const std::uint8_t* encoded, std::size_t size, RoastLogFrame& frame) {
  frame = {};
  if (encoded == nullptr || size != kRoastLogFrameSize) return false;
  RecordReader crcReader{encoded, size, size - sizeof(std::uint32_t)};
  const std::uint32_t storedCrc = crcReader.u32();
  if (!crcReader.ok || storedCrc != crc32(encoded, size - sizeof(std::uint32_t))) return false;
  RecordReader reader{encoded, size - sizeof(std::uint32_t)};
  char magic[4]{};
  reader.bytes(magic, sizeof(magic));
  const std::uint16_t version = reader.u16();
  std::uint8_t type = 0U;
  std::uint8_t flags = 0U;
  reader.bytes(&type, 1U);
  reader.bytes(&flags, 1U);
  frame.temperatureCorrected = version == 5U;
  frame.type = static_cast<RoastLogRecordType>(type);
  frame.sequence = reader.u32();
  frame.runId = reader.u64();
  frame.heaterOn = (flags & 1U) != 0U;
  frame.sensorOk = (flags & 2U) != 0U;
  frame.paused = (flags & 4U) != 0U;
  bool reservedClean = (flags & ~7U) == 0U;
  if (frame.type == RoastLogRecordType::Metadata) {
    frame.deviceTimeMs = reader.u32();
    frame.metadataKind = static_cast<RoastLogMetadataKind>(frame.deviceTimeMs);
    std::array<std::uint8_t, 64U> metadata{};
    reader.bytes(metadata.data(), metadata.size());
    reservedClean = reservedClean && reader.u32() == 0U;
    RecordReader metadataReader{metadata.data(), metadata.size()};
    if (frame.metadataKind == RoastLogMetadataKind::AppliedPid) {
      frame.appliedPid.kp = metadataReader.f32();
      frame.appliedPid.ki = metadataReader.f32();
      frame.appliedPid.kd = metadataReader.f32();
      frame.appliedPid.derivativeFilter = metadataReader.f32();
      frame.appliedPid.futureMs = metadataReader.u32();
      frame.appliedPid.integralMin = metadataReader.f32();
      frame.appliedPid.integralMax = metadataReader.f32();
    } else if (frame.metadataKind == RoastLogMetadataKind::AppliedThermalControl) {
      std::uint8_t feedForward = 0U;
      metadataReader.bytes(&feedForward, sizeof(feedForward));
      frame.appliedThermalControl.feedForwardEnabled = feedForward != 0U;
      frame.appliedThermalControl.baseHeaterPercent = metadataReader.f32();
      frame.appliedThermalControl.heaterPercentPerTargetC = metadataReader.f32();
      frame.appliedThermalControl.targetReferenceC = metadataReader.f32();
      frame.appliedThermalControl.heaterPercentPerTargetRoRCPerMin = metadataReader.f32();
      frame.appliedThermalControl.heaterPercentPerFanPercent = metadataReader.f32();
      frame.appliedThermalControl.overshootCorrectionPercentPerC = metadataReader.f32();
      frame.appliedThermalControl.fanReferencePercent = metadataReader.f32();
      frame.appliedThermalControl.rorFeedbackHorizonSeconds = metadataReader.f32();
      frame.appliedThermalControl.rateFilter = metadataReader.f32();
      frame.appliedThermalControl.minimumRateSampleMs = metadataReader.u32();
      frame.appliedThermalControl.middleStageStartC = metadataReader.f32();
      frame.appliedThermalControl.lateStageStartC = metadataReader.f32();
      frame.appliedThermalControl.pidGainScale[0] = metadataReader.f32();
      frame.appliedThermalControl.pidGainScale[1] = metadataReader.f32();
      frame.appliedThermalControl.pidGainScale[2] = metadataReader.f32();
    }
    while (metadataReader.position < metadataReader.size) {
      if (metadata[metadataReader.position++] != 0U) reservedClean = false;
    }
    reservedClean = reservedClean && metadataReader.ok;
  } else {
    frame.deviceTimeMs = reader.u32();
    frame.elapsedMs = reader.u32();
    frame.recipeRevision = reader.u32();
    frame.temperatureMilliC = static_cast<std::int32_t>(reader.u32());
    frame.targetMilliC = static_cast<std::int32_t>(reader.u32());
    frame.heaterPermille = reader.u16();
    frame.fanDemandPermille = reader.u16();
    frame.fanAppliedPermille = reader.u16();
    std::uint8_t state = 0U;
    std::uint8_t fault = 0U;
    std::uint8_t reason = 0U;
    std::uint8_t reservedByte = 0U;
    reader.bytes(&state, 1U);
    reader.bytes(&fault, 1U);
    reader.bytes(&reason, 1U);
    reader.bytes(&reservedByte, 1U);
    frame.state = static_cast<RoastState>(state);
    frame.fault = static_cast<FaultCode>(fault);
    frame.endReason = static_cast<RoastLogEndReason>(reason);
    frame.firmwareVersion.fill('\0');
    reader.bytes(frame.firmwareVersion.data(), frame.firmwareVersion.size());
    std::array<std::uint8_t, kRoastLogRecipeIdCapacity> recipeBytes{};
    reader.bytes(recipeBytes.data(), recipeBytes.size());
    reservedClean = reservedClean && reservedByte == 0U;
    if (version == 1U) {
      for (std::uint8_t value : recipeBytes) reservedClean &= value == 0U;
    } else if (version == 2U || version == 5U) {
      for (std::size_t index = 0U; index < recipeBytes.size(); ++index) {
        frame.recipeId[index] = static_cast<char>(recipeBytes[index]);
      }
    }
  }
  const bool versionTypeValid =
      ((version == 1U || version == 2U) && frame.type != RoastLogRecordType::ControlEnd) ||
      (version == 3U && frame.type == RoastLogRecordType::ControlEnd) ||
      (version == 4U && frame.type == RoastLogRecordType::Metadata) || version == 5U;
  if (!reader.ok || reader.position != reader.size || std::memcmp(magic, "CRLG", 4U) != 0 ||
      !versionTypeValid || !reservedClean || !validRoastLogFrame(frame)) {
    frame = {};
    return false;
  }
  return true;
}

RoastLogFrame makeRoastLogControlEndFrame(
    const ActiveRunContext& context, std::uint32_t deviceTimeMs,
    const OutputSnapshot& snapshot, float fanAppliedPercent, bool sensorOk,
    RoastLogEndReason reason) {
  RoastLogFrame frame{};
  frame.type = RoastLogRecordType::ControlEnd;
  frame.runId = context.runId;
  frame.deviceTimeMs = deviceTimeMs;
  frame.elapsedMs = snapshot.elapsedMs;
  frame.recipeRevision = context.recipeRevision;
  const auto milliC = [](float value) -> std::int32_t {
    if (!std::isfinite(value)) return 0;
    return static_cast<std::int32_t>(std::lround(std::max(-20.0F, std::min(450.0F, value)) * 1000.0F));
  };
  const auto permille = [](float value) -> std::uint16_t {
    if (!std::isfinite(value)) return 0U;
    return static_cast<std::uint16_t>(std::lround(std::max(0.0F, std::min(100.0F, value)) * 10.0F));
  };
  frame.temperatureMilliC = milliC(snapshot.temperatureC);
  frame.targetMilliC = milliC(snapshot.targetC);
  frame.heaterPermille = permille(snapshot.heaterDemandPercent);
  frame.fanDemandPermille = permille(snapshot.fanDemandPercent);
  frame.fanAppliedPermille = permille(fanAppliedPercent);
  frame.state = snapshot.state;
  frame.fault = snapshot.fault;
  frame.endReason = reason;
  frame.heaterOn = snapshot.heaterOn;
  frame.sensorOk = sensorOk;
  frame.paused = snapshot.state == RoastState::Paused;
  return frame;
}

RoastLogFrame makeRoastLogMetadataFrame(
    const ActiveRunContext& context, RoastLogMetadataKind kind,
    const PidConfig& appliedPid, const ThermalControlConfig& appliedThermalControl) {
  RoastLogFrame frame{};
  frame.type = RoastLogRecordType::Metadata;
  frame.runId = context.runId;
  frame.recipeRevision = 0U;  // Metadata carries the run ID; the START owns the revision.
  frame.deviceTimeMs = static_cast<std::uint32_t>(kind);
  frame.metadataKind = kind;
  frame.appliedPid = appliedPid;
  frame.appliedThermalControl = appliedThermalControl;
  return frame;
}

RoastLogJournalState scanRoastLogJournal(const std::uint8_t* bytes, std::size_t size) {
  RoastLogJournalState result{};
  if (bytes == nullptr) {
    if (size != 0U) result.issue = RoastLogScanIssue::InvariantViolation;
    return result;
  }
  if (size < kRoastLogFrameSize) {
    if (size > 0U) {
      result.issue = RoastLogScanIssue::PartialTail;
      result.tailDiscarded = true;
    }
    return result;
  }
  std::uint32_t expectedSequence = 0U;
  std::uint32_t recipeRevision = 0U;
  std::size_t offset = 0U;
  while (offset <= size - kRoastLogFrameSize) {
    if (result.finished) {
      result.issue = RoastLogScanIssue::UnexpectedAfterFinish;
      result.invalidOffset = offset;
      break;
    }
    if (result.frameCount >= kMaximumRoastLogFramesPerRun) {
      result.issue = RoastLogScanIssue::CapacityReached;
      result.invalidOffset = offset;
      result.capacityReached = true;
      break;
    }
    RoastLogFrame frame{};
    if (!decodeRoastLogFrame(bytes + offset, kRoastLogFrameSize, frame)) {
      result.issue = RoastLogScanIssue::CorruptFrame;
      result.invalidOffset = offset;
      break;
    }
    if (result.frameCount == 0U) {
      if (frame.type != RoastLogRecordType::Start || frame.sequence != 0U) {
        result.issue = RoastLogScanIssue::InvariantViolation;
        result.invalidOffset = offset;
        break;
      }
      result.temperatureCorrected = frame.temperatureCorrected;
      result.runId = frame.runId;
      recipeRevision = frame.recipeRevision;
    } else if (frame.type == RoastLogRecordType::Start || frame.sequence != expectedSequence ||
               frame.runId != result.runId ||
               (frame.type != RoastLogRecordType::Metadata && frame.temperatureCorrected != result.temperatureCorrected) ||
               (frame.type != RoastLogRecordType::Metadata && frame.recipeRevision != recipeRevision) ||
               (result.controlEndSeen && frame.type == RoastLogRecordType::Sample &&
                (frame.state != RoastState::Cooling || frame.heaterOn || frame.heaterPermille != 0U)) ||
               (frame.type == RoastLogRecordType::ControlEnd && result.controlEndSeen) ||
               (frame.type == RoastLogRecordType::Metadata &&
                (result.controlEndSeen || result.frameCount > 3U))) {
      result.issue = RoastLogScanIssue::InvariantViolation;
      result.invalidOffset = offset;
      break;
    }
    if (frame.type == RoastLogRecordType::Metadata) {
      if (frame.metadataKind == RoastLogMetadataKind::AppliedPid) {
        if (result.appliedPidSeen) {
          result.issue = RoastLogScanIssue::InvariantViolation;
          result.invalidOffset = offset;
          break;
        }
        result.appliedPidSeen = true;
        result.appliedPid = frame.appliedPid;
      } else if (frame.metadataKind == RoastLogMetadataKind::AppliedThermalControl) {
        if (result.appliedThermalControlSeen) {
          result.issue = RoastLogScanIssue::InvariantViolation;
          result.invalidOffset = offset;
          break;
        }
        result.appliedThermalControlSeen = true;
        result.appliedThermalControl = frame.appliedThermalControl;
      }
    }
    ++result.frameCount;
    offset += kRoastLogFrameSize;
    result.validBytes = offset;
    expectedSequence = frame.sequence + 1U;
    result.nextSequence = expectedSequence;
    if (frame.type == RoastLogRecordType::ControlEnd) result.controlEndSeen = true;
    if (frame.type == RoastLogRecordType::Finish) {
      result.finished = true;
      result.endReason = frame.endReason;
    }
  }
  result.valid = result.frameCount > 0U;
  if (result.issue == RoastLogScanIssue::None && result.frameCount >= kMaximumRoastLogFramesPerRun &&
      !result.finished) {
    result.issue = RoastLogScanIssue::CapacityReached;
    result.invalidOffset = result.validBytes;
    result.capacityReached = true;
  } else if (result.issue == RoastLogScanIssue::None && result.validBytes < size) {
    result.issue = result.finished ? RoastLogScanIssue::UnexpectedAfterFinish : RoastLogScanIssue::PartialTail;
    result.invalidOffset = result.validBytes;
  }
  result.tailDiscarded = result.validBytes < size;
  return result;
}

const char* roastLogRecordTypeName(RoastLogRecordType type) {
  switch (type) {
    case RoastLogRecordType::Start: return "START";
    case RoastLogRecordType::Sample: return "SAMPLE";
    case RoastLogRecordType::SafetyEvent: return "SAFETY_EVENT";
    case RoastLogRecordType::Finish: return "FINISH";
    case RoastLogRecordType::ControlEnd: return "CONTROL_END";
    case RoastLogRecordType::Metadata: return "METADATA";
  }
  return "UNKNOWN";
}

const char* roastLogEndReasonName(RoastLogEndReason reason) {
  switch (reason) {
    case RoastLogEndReason::None: return "NONE";
    case RoastLogEndReason::RecipeCompleted: return "RECIPE_COMPLETED";
    case RoastLogEndReason::UserStopped: return "USER_STOPPED";
    case RoastLogEndReason::Fault: return "FAULT";
    case RoastLogEndReason::Interrupted: return "INTERRUPTED";
    case RoastLogEndReason::PauseTimeout: return "PAUSE_TIMEOUT";
    case RoastLogEndReason::AutoStopped: return "AUTO_STOPPED";
  }
  return "UNKNOWN";
}

std::uint64_t TelemetryHistory::append(TelemetrySample sample) {
  sample.sequence = nextSequence_++;
  samples_[nextIndex_] = sample;
  nextIndex_ = (nextIndex_ + 1U) % samples_.size();
  if (size_ < samples_.size()) ++size_;
  return sample.sequence;
}

std::uint64_t TelemetryHistory::oldestSequence() const {
  const auto* sample = at(0U);
  return sample == nullptr ? 0U : sample->sequence;
}

std::uint64_t TelemetryHistory::newestSequence() const {
  const auto* sample = size_ == 0U ? nullptr : at(size_ - 1U);
  return sample == nullptr ? 0U : sample->sequence;
}

const TelemetrySample* TelemetryHistory::at(std::size_t chronologicalIndex) const {
  if (chronologicalIndex >= size_) return nullptr;
  const std::size_t oldestIndex = size_ < samples_.size() ? 0U : nextIndex_;
  return &samples_[(oldestIndex + chronologicalIndex) % samples_.size()];
}

TelemetryPage TelemetryHistory::pageAfter(std::uint64_t afterSequence) const {
  TelemetryPage page{};
  page.oldestSequence = oldestSequence();
  page.newestSequence = newestSequence();
  page.nextAfterSequence = afterSequence;
  page.gap = afterSequence > 0U && page.oldestSequence > afterSequence &&
             page.oldestSequence - afterSequence > 1U;

  for (std::size_t index = 0U; index < size_ && page.count < page.samples.size(); ++index) {
    const auto* sample = at(index);
    if (sample == nullptr || sample->sequence <= afterSequence) continue;
    page.samples[page.count++] = *sample;
    page.nextAfterSequence = sample->sequence;
  }
  page.more = page.count > 0U && page.nextAfterSequence < page.newestSequence;
  return page;
}

StandaloneController::StandaloneController(ControllerConfig config)
    : config_(config), heaterWindow_(config.heaterWindowMs, config.heaterMinimumPulseMs) {}

void StandaloneController::setSafeOutput(RoastState state, float fanPercent) {
  output_.state = state;
  output_.targetC = 0.0F;
  output_.heaterDemandPercent = 0.0F;
  output_.heaterOn = false;
  setFanDemand(fanPercent);
  output_.feedForwardPercent = 0.0F;
  output_.targetRoRCPerMin = 0.0F;
  output_.measuredRoRCPerMin = 0.0F;
  heaterWindow_.update(0U, 0.0F, false);
}

void StandaloneController::latchFault(FaultCode fault) {
  if (output_.fault == FaultCode::None) {
    output_.fault = fault;
  }
  setSafeOutput(RoastState::Fault, config_.batchBaseFanPercent);
  fanReadyTiming_ = false;
  fanLowTiming_ = false;
  coolingBelowTiming_ = false;
}

namespace {
bool sensorValuesValid(const SensorFrame& sensors) {
  const float raw = sensors.rawTemperaturePresent ? sensors.rawTemperatureC : sensors.temperatureC;
  return sensors.temperatureValid && finite(raw) && raw >= -20.F && raw <= 450.F && finite(sensors.temperatureC);
}
bool sensorOverTemperature(const SensorFrame& sensors, float maximum) {
  const float raw = sensors.rawTemperaturePresent ? sensors.rawTemperatureC : sensors.temperatureC;
  return raw > maximum || (sensors.rawTemperaturePresent && sensors.temperatureC >= maximum);
}
float protectionTemperature(const SensorFrame& sensors) {
  return sensors.rawTemperaturePresent ? std::max(sensors.rawTemperatureC, sensors.temperatureC) : sensors.temperatureC;
}
}
bool StandaloneController::sensorFrameSafe(const SensorFrame& sensors) const {
  return sensorValuesValid(sensors) && sensors.temperatureAgeMs <= config_.temperatureStaleMs;
}

bool StandaloneController::fanCommandSufficient(const SensorFrame& sensors) const {
  if (!fanLimitConfigured() || absoluteFanLimitPercent() < config_.minimumHeatingFanPercent ||
      !validFanPercent(sensors.fanAppliedPercent) ||
      sensors.fanAppliedPercent > absoluteFanLimitPercent() ||
      !fanAppliedMeetsMinimum(sensors.fanAppliedPercent, config_.minimumHeatingFanPercent)) {
    return false;
  }
  return sensors.fanFeedbackValid || config_.allowOpenLoopHeating;
}

void StandaloneController::boot(std::uint32_t nowMs, const SensorFrame& sensors) {
  lastSensors_ = sensors;
  output_ = {};
  postRoastCoolingCycle_ = false;
  output_.temperatureC = sensors.temperatureC;
  output_.fault = FaultCode::None;
  hasRecipe_ = false;
  roastStartMs_ = nowMs;
  preheatStartedMs_ = nowMs;
  pausedElapsedMs_ = 0U;
  fanReadyTiming_ = false;
  fanLowTiming_ = false;
  coolingBelowTiming_ = false;
  thermalController_.reset(nowMs, sensors.temperatureC);
  heaterWindow_.reset(nowMs);

  if (!sensorValuesValid(sensors)) {
    latchFault(FaultCode::SensorInvalid);
  } else if (sensors.temperatureAgeMs > config_.temperatureStaleMs) {
    latchFault(FaultCode::SensorStale);
  } else if (sensorOverTemperature(sensors, config_.maximumTemperatureC)) {
    latchFault(FaultCode::OverTemperature);
  } else if (protectionTemperature(sensors) >= config_.coolingCompleteC) {
    setSafeOutput(RoastState::Cooling, config_.batchBaseFanPercent);
  } else {
    setSafeOutput(RoastState::Idle, 0.0F);
  }
}

void StandaloneController::markInterrupted() {
  postRoastCoolingCycle_ = false;
  if (output_.state == RoastState::Fault) {
    return;
  }
  output_.fault = FaultCode::None;
  setSafeOutput(RoastState::Interrupted, config_.batchBaseFanPercent);
  fanReadyTiming_ = false;
  fanLowTiming_ = false;
  coolingBelowTiming_ = false;
}

RecipeError StandaloneController::loadRecipe(const Recipe& recipe) {
  if (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
      output_.state != RoastState::Cooling && output_.state != RoastState::Completed) {
    return RecipeError::Busy;
  }
  const RecipeError error = validateRecipe(recipe);
  if (error != RecipeError::None) {
    return error;
  }
  const RoastState previousState = output_.state;
  recipe_ = recipe;
  hasRecipe_ = true;
  thermalController_.configure(recipe_.pid, config_.thermalControl);
  output_.state = previousState == RoastState::Cooling ? RoastState::Cooling : RoastState::Ready;
  output_.fault = FaultCode::None;
  output_.elapsedMs = 0U;
  output_.targetC = 0.0F;
  output_.heaterDemandPercent = 0.0F;
  output_.heaterOn = false;
  setFanDemand(previousState == RoastState::Cooling ? config_.batchBaseFanPercent : 0.0F);
  return RecipeError::None;
}

bool StandaloneController::start(std::uint32_t nowMs) {
  if (!fanLimitConfigured() || absoluteFanLimitPercent() < config_.minimumHeatingFanPercent ||
      output_.state != RoastState::Ready || !hasRecipe_ || !sensorFrameSafe(lastSensors_) ||
      sensorOverTemperature(lastSensors_, config_.maximumTemperatureC)) {
    return false;
  }
  postRoastCoolingCycle_ = false;
  output_.state = RoastState::Preheat;
  output_.fault = FaultCode::None;
  output_.elapsedMs = 0U;
  output_.processElapsedMs = 0U;
  output_.targetC = 0.0F;
  output_.heaterDemandPercent = 0.0F;
  output_.heaterOn = false;
  setActiveFanDemand(0U);
  fanReadyTiming_ = false;
  fanLowTiming_ = false;
  coolingBelowTiming_ = false;
  roastStartMs_ = nowMs;
  processStartMs_ = nowMs;
  processTimingActive_ = false;
  preheatStartedMs_ = nowMs;
  heaterWindow_.reset(nowMs);
  return true;
}

bool StandaloneController::pause(std::uint32_t nowMs) {
  if (output_.state != RoastState::Roasting) {
    return false;
  }
  pausedElapsedMs_ = elapsedSince(nowMs, roastStartMs_);
  pauseStartedMs_ = nowMs;
  output_.elapsedMs = pausedElapsedMs_;
  output_.state = RoastState::Paused;
  output_.heaterDemandPercent = 0.0F;
  output_.heaterOn = false;
  setActiveFanDemand(pausedElapsedMs_);
  heaterWindow_.reset(nowMs);
  fanLowTiming_ = false;
  return true;
}

bool StandaloneController::resume(std::uint32_t nowMs, const SensorFrame& sensors) {
  if (output_.state != RoastState::Paused || !sensorFrameSafe(sensors) ||
      sensorOverTemperature(sensors, config_.maximumTemperatureC) || !fanCommandSufficient(sensors)) {
    return false;
  }
  if (elapsedSince(nowMs, pauseStartedMs_) > config_.maximumPauseMs) {
    beginPostRoastCooling(nowMs);
    return false;
  }
  lastSensors_ = sensors;
  roastStartMs_ = nowMs - pausedElapsedMs_;
  output_.state = RoastState::Roasting;
  thermalController_.resume(nowMs, sensors.temperatureC);
  heaterWindow_.reset(nowMs);
  fanLowTiming_ = false;
  return true;
}

bool StandaloneController::stop(std::uint32_t nowMs) {
  if (output_.state != RoastState::Ready && output_.state != RoastState::Preheat &&
      output_.state != RoastState::Roasting && output_.state != RoastState::Paused) {
    return false;
  }
  beginPostRoastCooling(nowMs);
  fanReadyTiming_ = false;
  fanLowTiming_ = false;
  coolingBelowTiming_ = false;
  return true;
}

RoastLogEndReason StandaloneController::controlEndReasonBeforeTick(
    std::uint32_t nowMs, const SensorFrame& sensors) const {
  if (output_.state != RoastState::Preheat && output_.state != RoastState::Roasting &&
      output_.state != RoastState::Paused) {
    return RoastLogEndReason::None;
  }
  if (!sensorValuesValid(sensors) || sensors.temperatureAgeMs > config_.temperatureStaleMs ||
      sensorOverTemperature(sensors, config_.maximumTemperatureC)) {
    return RoastLogEndReason::Fault;
  }
  if (output_.state == RoastState::Preheat &&
      !fanCommandSufficient(sensors) &&
      elapsedSince(nowMs, preheatStartedMs_) >= config_.fanStartTimeoutMs) {
    return RoastLogEndReason::Fault;
  }
  if (output_.state == RoastState::Roasting &&
      !fanCommandSufficient(sensors) && fanLowTiming_ &&
      elapsedSince(nowMs, fanLowSinceMs_) >= config_.fanFailureGraceMs) {
    return RoastLogEndReason::Fault;
  }
  if (output_.state == RoastState::Paused &&
      elapsedSince(nowMs, pauseStartedMs_) > config_.maximumPauseMs) {
    return RoastLogEndReason::PauseTimeout;
  }
  if (output_.state == RoastState::Roasting && hasRecipe_ &&
      elapsedSince(nowMs, roastStartMs_) >= recipeDurationMs(recipe_)) {
    return RoastLogEndReason::RecipeCompleted;
  }
  return RoastLogEndReason::None;
}

bool StandaloneController::resetFault(std::uint32_t nowMs, const SensorFrame& sensors) {
  if (output_.state != RoastState::Fault || !sensorFrameSafe(sensors) ||
      protectionTemperature(sensors) >= config_.coolingCompleteC) {
    return false;
  }
  lastSensors_ = sensors;
  postRoastCoolingCycle_ = false;
  output_.fault = FaultCode::None;
  output_.elapsedMs = 0U;
  setSafeOutput(hasRecipe_ ? RoastState::Ready : RoastState::Idle, 0.0F);
  thermalController_.reset(nowMs, sensors.temperatureC);
  heaterWindow_.reset(nowMs);
  return true;
}

bool StandaloneController::acknowledgeCompleted() {
  if (output_.state != RoastState::Completed) {
    return false;
  }
  // Preserve the finished run clocks until start() resets them, so observers
  // can keep showing the complete roast and cooling timeline while READY.
  processTimingActive_ = false;
  setSafeOutput(hasRecipe_ ? RoastState::Ready : RoastState::Idle, 0.0F);
  return true;
}

bool StandaloneController::fanLimitConfigured() const {
  return finite(config_.absoluteFanLimitPercent) && config_.absoluteFanLimitPercent >= 5.F &&
      config_.absoluteFanLimitPercent <= 100.F;
}
float StandaloneController::absoluteFanLimitPercent() const {
  return fanLimitConfigured() ? config_.absoluteFanLimitPercent : 0.F;
}
bool StandaloneController::setAbsoluteFanLimitPercent(float percent) {
  if (!finite(percent) || percent < 5.F || percent > 100.F ||
      percent < config_.minimumHeatingFanPercent ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Completed) || output_.heaterOn ||
      output_.fanDemandPercent != 0.F || !sensorFrameSafe(lastSensors_) ||
      protectionTemperature(lastSensors_) >= config_.coolingCompleteC ||
      !validFanPercent(lastSensors_.fanAppliedPercent) || lastSensors_.fanAppliedPercent != 0.F)
    return false;
  config_.absoluteFanLimitPercent = percent;
  setFanDemand(output_.fanRequestedPercent, output_.recipeFanFactor);
  return true;
}
void StandaloneController::invalidateAbsoluteFanLimit() {
  config_.absoluteFanLimitPercent = 0.F;
  if (output_.state == RoastState::Preheat || output_.state == RoastState::Roasting ||
      output_.state == RoastState::Paused) {
    latchFault(FaultCode::AdapterFailure);
  } else {
    setSafeOutput(output_.state, 0.F);
  }
}
void StandaloneController::setFanDemand(float requested, float factor) {
  output_.fanRequestedPercent = finite(requested) ? clampValue(requested, 0.F, 100.F) : 0.F;
  output_.recipeFanFactor = finite(factor) ? clampValue(factor, 0.F, 1.F) : 0.F;
  output_.fanDemandPercent = clampFanOutput(requested, absoluteFanLimitPercent());
  output_.fanLimitActive = fanLimitConfigured() &&
      output_.fanRequestedPercent > output_.fanDemandPercent;
}
void StandaloneController::setActiveFanDemand(std::uint32_t elapsedMs) {
  // Retain the nominal base until AFTER the recipe factor and heating floor.
  setFanDemand(activeFanDemand(elapsedMs), hasRecipe_ ? fanAt(recipe_, elapsedMs) / 100.F : 0.F);
}

bool StandaloneController::setMinimumHeatingFanPercent(float percent) {
  if (!finite(percent) || percent < 5.0F || percent > 100.0F ||
      (fanLimitConfigured() && percent > absoluteFanLimitPercent()) ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Cooling &&
       output_.state != RoastState::Completed)) {
    return false;
  }
  config_.minimumHeatingFanPercent = percent;
  return true;
}

bool StandaloneController::setBatchBaseFanPercent(float percent) {
  if (!finite(percent) || percent < 5.0F || percent > 100.0F ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Preheat && output_.state != RoastState::Roasting &&
       output_.state != RoastState::Cooling &&
       output_.state != RoastState::Completed)) {
    return false;
  }
  config_.batchBaseFanPercent = percent;
  // A live batch change must take effect immediately; do not wait for a
  // subsequent profile boundary or browser telemetry round-trip.
  if (output_.state == RoastState::Preheat || output_.state == RoastState::Roasting) {
    setActiveFanDemand(output_.elapsedMs);
  }
  return true;
}

bool StandaloneController::setFanSpeedSettings(float minimumPercent,
                                               float fallbackPercent) {
  if (!finite(minimumPercent) || !finite(fallbackPercent) ||
      minimumPercent < 5.0F || minimumPercent > 100.0F ||
      (fanLimitConfigured() && minimumPercent > absoluteFanLimitPercent()) ||
      fallbackPercent < 5.0F || fallbackPercent > 100.0F ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Cooling &&
       output_.state != RoastState::Completed)) {
    return false;
  }
  config_.minimumHeatingFanPercent = minimumPercent;
  config_.fallbackFanPercent = fallbackPercent;
  return true;
}

bool StandaloneController::normalCoolingFanConfigured() const {
  return finite(config_.normalCoolingFanPercent) && config_.normalCoolingFanPercent >= 10.0F &&
      config_.normalCoolingFanPercent <= 100.0F;
}

float StandaloneController::normalCoolingFanPercent() const {
  if (!normalCoolingFanConfigured()) return config_.batchBaseFanPercent;
  const float factor = finite(config_.normalCoolingFanMassFactor) && config_.normalCoolingFanMassFactor > 0.0F
      ? config_.normalCoolingFanMassFactor : 1.0F;
  const float requested = clampValue(config_.normalCoolingFanPercent * factor, 10.0F, 100.0F);
  return fanLimitConfigured() ? std::min(requested, absoluteFanLimitPercent()) : requested;
}

bool StandaloneController::setNormalCoolingFanBatchMass(std::uint16_t beanMassG,
                                                       std::uint16_t referenceMassG) {
  if (beanMassG == 0U || referenceMassG == 0U ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Completed)) return false;
  config_.normalCoolingFanMassFactor = static_cast<float>(beanMassG) / static_cast<float>(referenceMassG);
  return true;
}

bool StandaloneController::setNormalCoolingFanPercent(float percent) {
  if (!finite(percent) || percent < 10.0F || percent > 100.0F ||
      (fanLimitConfigured() && percent > absoluteFanLimitPercent()) ||
      (output_.state != RoastState::Idle && output_.state != RoastState::Ready &&
       output_.state != RoastState::Completed)) return false;
  config_.normalCoolingFanPercent = percent;
  return true;
}

void StandaloneController::emergencyFault(FaultCode fault) {
  if (fault != FaultCode::None) {
    latchFault(fault);
  }
}

float StandaloneController::activeFanDemand(std::uint32_t elapsedMs) const {
  if (!hasRecipe_) {
    return std::min(config_.fallbackFanPercent, config_.batchBaseFanPercent);
  }
  // Existing CRR1/CRR2 records encode this field as 0..100. Its product
  // meaning is now a factor of 0.00..1.00, preserving every installed recipe
  // byte-for-byte while making the batch calibration the airflow reference.
  const float recipeFanFactor = fanAt(recipe_, elapsedMs) / 100.0F;
  const float factoredDemand = config_.batchBaseFanPercent * recipeFanFactor;
  return clampValue(std::max(config_.minimumHeatingFanPercent, factoredDemand),
                    0.0F, config_.batchBaseFanPercent);
}

void StandaloneController::beginPostRoastCooling(std::uint32_t nowMs) {
  postRoastCoolingCycle_ = true;
  postRoastCoolingStartedMs_ = nowMs;
  coolingBelowTiming_ = false;
  setSafeOutput(RoastState::Cooling, normalCoolingFanPercent());
}

bool StandaloneController::coolingCompleteStable(std::uint32_t nowMs,
                                                 float temperatureC) {
  if (temperatureC >= config_.coolingCompleteC) {
    coolingBelowTiming_ = false;
    return false;
  }
  if (!coolingBelowTiming_) {
    coolingBelowTiming_ = true;
    coolingBelowSinceMs_ = nowMs;
  }
  return elapsedSince(nowMs, coolingBelowSinceMs_) >=
         config_.coolingCompleteStableMs;
}

OutputSnapshot StandaloneController::tick(std::uint32_t nowMs, const SensorFrame& sensors) {
  lastSensors_ = sensors;
  output_.temperatureC = sensors.temperatureC;
  if (processTimingActive_) {
    output_.processElapsedMs = elapsedSince(nowMs, processStartMs_);
  }

  if (!sensorValuesValid(sensors)) {
    latchFault(FaultCode::SensorInvalid);
    return output_;
  }
  if (sensors.temperatureAgeMs > config_.temperatureStaleMs) {
    latchFault(FaultCode::SensorStale);
    return output_;
  }
  if (sensorOverTemperature(sensors, config_.maximumTemperatureC)) {
    latchFault(FaultCode::OverTemperature);
    return output_;
  }
  if (output_.state == RoastState::Fault) {
    setSafeOutput(RoastState::Fault, config_.batchBaseFanPercent);
    return output_;
  }

  if (output_.state == RoastState::Interrupted) {
    if (coolingCompleteStable(nowMs, protectionTemperature(sensors))) {
      setSafeOutput(RoastState::Completed, 0.0F);
    } else {
      setSafeOutput(RoastState::Interrupted, config_.batchBaseFanPercent);
    }
    return output_;
  }
  if (output_.state == RoastState::Cooling) {
    // Sensor freshness/validity and absolute-temperature faults take precedence.
    const bool complete = postRoastCoolingCycle_
        ? (sensors.temperatureC <= 30.0F ||
           elapsedSince(nowMs, postRoastCoolingStartedMs_) >= 180'000U)
        : coolingCompleteStable(nowMs, protectionTemperature(sensors));
    if (complete) {
      setSafeOutput(RoastState::Completed, 0.0F);
      processTimingActive_ = false;
    } else {
      setSafeOutput(RoastState::Cooling,
                    postRoastCoolingCycle_ ? normalCoolingFanPercent()
                                           : config_.batchBaseFanPercent);
    }
    return output_;
  }
  if (output_.state == RoastState::Completed) {
    setSafeOutput(RoastState::Completed, 0.0F);
    return output_;
  }
  if (output_.state == RoastState::Idle) {
    if (!postRoastCoolingCycle_ && protectionTemperature(sensors) >= config_.coolingCompleteC) {
      setSafeOutput(RoastState::Cooling, config_.batchBaseFanPercent);
    } else {
      setSafeOutput(RoastState::Idle, 0.0F);
    }
    return output_;
  }
  if (output_.state == RoastState::Ready) {
    if (!postRoastCoolingCycle_ && protectionTemperature(sensors) >= config_.coolingCompleteC) {
      coolingBelowTiming_ = false;
      setSafeOutput(RoastState::Cooling, config_.batchBaseFanPercent);
    } else {
      setSafeOutput(RoastState::Ready, 0.0F);
    }
    return output_;
  }

  if (output_.state == RoastState::Preheat) {
    output_.targetC = 0.0F;
    output_.heaterDemandPercent = 0.0F;
    output_.heaterOn = false;
    setActiveFanDemand(0U);
    if (fanCommandSufficient(sensors)) {
      if (!fanReadyTiming_) {
        fanReadyTiming_ = true;
        fanReadySinceMs_ = nowMs;
      }
      if (elapsedSince(nowMs, fanReadySinceMs_) >= config_.fanReadyStableMs) {
        output_.state = RoastState::Roasting;
        roastStartMs_ = nowMs;
        processStartMs_ = nowMs;
        processTimingActive_ = true;
        output_.elapsedMs = 0U;
        output_.processElapsedMs = 0U;
        thermalController_.reset(nowMs, sensors.temperatureC);
        heaterWindow_.reset(nowMs);
        fanLowTiming_ = false;
      }
    } else {
      fanReadyTiming_ = false;
    }
    if (output_.state == RoastState::Preheat &&
        elapsedSince(nowMs, preheatStartedMs_) >= config_.fanStartTimeoutMs) {
      latchFault(FaultCode::FanInsufficient);
      return output_;
    }
    if (output_.state != RoastState::Roasting) {
      return output_;
    }
  }

  if (output_.state == RoastState::Paused) {
    if (elapsedSince(nowMs, pauseStartedMs_) > config_.maximumPauseMs) {
      beginPostRoastCooling(nowMs);
      return output_;
    }
    output_.elapsedMs = pausedElapsedMs_;
    output_.targetC = targetAt(recipe_, pausedElapsedMs_);
    output_.heaterDemandPercent = 0.0F;
    output_.heaterOn = false;
    setActiveFanDemand(pausedElapsedMs_);
    return output_;
  }

  if (output_.state != RoastState::Roasting || !hasRecipe_) {
    setSafeOutput(RoastState::Idle, 0.0F);
    return output_;
  }

  const std::uint32_t elapsedMs = elapsedSince(nowMs, roastStartMs_);
  output_.elapsedMs = elapsedMs;
  const std::uint32_t durationMs = recipeDurationMs(recipe_);
  if (elapsedMs >= durationMs) {
    beginPostRoastCooling(nowMs);
    output_.elapsedMs = durationMs;
    return output_;
  }

  output_.targetC = targetAt(recipe_, elapsedMs);
  setActiveFanDemand(elapsedMs);
  const std::uint32_t futureMs = recipe_.pid.futureMs;
  const std::uint32_t lookaheadMs = futureMs >= durationMs - elapsedMs ? durationMs : elapsedMs + futureMs;
  const float controlTargetC = targetAt(recipe_, lookaheadMs);
  const std::uint32_t actualLookaheadMs = lookaheadMs - elapsedMs;
  const ThermalControlResult control = thermalController_.update(
      nowMs, output_.targetC, controlTargetC, actualLookaheadMs,
      sensors.temperatureC, output_.fanDemandPercent);
  output_.heaterDemandPercent = control.heaterDemandPercent;
  output_.feedForwardPercent = control.feedForwardPercent;
  output_.targetRoRCPerMin = control.targetRoRCPerMin;
  output_.measuredRoRCPerMin = control.measuredRoRCPerMin;

  if (!fanCommandSufficient(sensors)) {
    output_.heaterOn = heaterWindow_.update(nowMs, output_.heaterDemandPercent, false);
    if (!fanLowTiming_) {
      fanLowTiming_ = true;
      fanLowSinceMs_ = nowMs;
    }
    if (elapsedSince(nowMs, fanLowSinceMs_) >= config_.fanFailureGraceMs) {
      latchFault(FaultCode::FanInsufficient);
    }
    return output_;
  }

  fanLowTiming_ = false;
  output_.heaterOn = heaterWindow_.update(nowMs, output_.heaterDemandPercent, true);
  return output_;
}

const char* stateName(RoastState state) {
  switch (state) {
    case RoastState::Idle: return "IDLE";
    case RoastState::Ready: return "READY";
    case RoastState::Preheat: return "PREHEAT";
    case RoastState::Roasting: return "ROASTING";
    case RoastState::Paused: return "PAUSED";
    case RoastState::Interrupted: return "INTERRUPTED";
    case RoastState::Cooling: return "COOLING";
    case RoastState::Completed: return "COMPLETED";
    case RoastState::Fault: return "FAULT";
  }
  return "UNKNOWN";
}

const char* faultName(FaultCode fault) {
  switch (fault) {
    case FaultCode::None: return "NONE";
    case FaultCode::SensorInvalid: return "SENSOR_INVALID";
    case FaultCode::SensorStale: return "SENSOR_STALE";
    case FaultCode::OverTemperature: return "OVER_TEMPERATURE";
    case FaultCode::FanInsufficient: return "FAN_INSUFFICIENT";
    case FaultCode::ControlLoopStall: return "CONTROL_LOOP_STALL";
    case FaultCode::AdapterFailure: return "ADAPTER_FAILURE";
  }
  return "UNKNOWN";
}

}  // namespace coffeeroast
