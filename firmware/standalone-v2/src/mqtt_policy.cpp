#include "coffeeroast/mqtt_policy.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace coffeeroast {
namespace {

template <std::size_t Capacity>
bool terminated(const std::array<char, Capacity>& value) {
  return std::memchr(value.data(), '\0', Capacity) != nullptr;
}

bool printableCredential(const char* value, std::size_t capacity) {
  const void* end = std::memchr(value, '\0', capacity);
  if (end == nullptr) return false;
  const auto length = static_cast<const char*>(end) - value;
  for (std::ptrdiff_t index = 0; index < length; ++index) {
    const unsigned char c = static_cast<unsigned char>(value[index]);
    if (c < 0x20U || c > 0x7EU) return false;
  }
  return true;
}

bool safePrefix(const char* value, std::size_t capacity) {
  const void* end = std::memchr(value, '\0', capacity);
  if (end == nullptr || end == value) return false;
  const auto length = static_cast<const char*>(end) - value;
  for (std::ptrdiff_t index = 0; index < length; ++index) {
    const unsigned char c = static_cast<unsigned char>(value[index]);
    if (!(std::isalnum(c) != 0 || c == '_' || c == '-')) return false;
  }
  return true;
}

bool endsWith(const char* value, const char* suffix) {
  const std::size_t valueLength = std::strlen(value);
  const std::size_t suffixLength = std::strlen(suffix);
  return valueLength >= suffixLength &&
      std::strcmp(value + valueLength - suffixLength, suffix) == 0;
}

bool privateIpv4(const char* host) {
  unsigned a = 0U, b = 0U, c = 0U, d = 0U;
  char trailing = '\0';
  if (std::sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &trailing) != 4 ||
      a > 255U || b > 255U || c > 255U || d > 255U) return false;
  return a == 10U || a == 127U || (a == 192U && b == 168U) ||
      (a == 172U && b >= 16U && b <= 31U) || (a == 169U && b == 254U);
}

bool localHost(const char* host) {
  if (std::strcmp(host, "localhost") == 0 || privateIpv4(host)) return true;
  if (host[0] == '[') {
    return std::strncmp(host, "[fe80:", 6U) == 0 ||
        std::strncmp(host, "[fc", 3U) == 0 || std::strncmp(host, "[fd", 3U) == 0 ||
        std::strcmp(host, "[::1]") == 0;
  }
  for (const char* cursor = host; *cursor != '\0'; ++cursor) {
    const unsigned char c = static_cast<unsigned char>(*cursor);
    if (!(std::isalnum(c) != 0 || c == '-' || c == '.')) return false;
  }
  return std::strchr(host, '.') == nullptr || endsWith(host, ".local") ||
      endsWith(host, ".lan") || endsWith(host, ".home.arpa");
}

MqttConfigError validateBroker(const char* uri) {
  const char* authority = nullptr;
  if (std::strncmp(uri, "mqtt://", 7U) == 0) authority = uri + 7U;
  else if (std::strncmp(uri, "mqtts://", 8U) == 0) authority = uri + 8U;
  else return MqttConfigError::InvalidBrokerUri;
  if (*authority == '\0' || std::strchr(authority, '@') != nullptr ||
      std::strchr(authority, '?') != nullptr || std::strchr(authority, '#') != nullptr ||
      std::strchr(authority, '/') != nullptr) return MqttConfigError::InvalidBrokerUri;

  char host[96]{};
  const char* port = nullptr;
  if (*authority == '[') {
    const char* close = std::strchr(authority, ']');
    if (close == nullptr) return MqttConfigError::InvalidBrokerUri;
    const std::size_t hostLength = static_cast<std::size_t>(close - authority + 1);
    if (hostLength >= sizeof(host)) return MqttConfigError::InvalidBrokerUri;
    std::memcpy(host, authority, hostLength);
    if (close[1] == ':') port = close + 2;
    else if (close[1] != '\0') return MqttConfigError::InvalidBrokerUri;
  } else {
    const char* colon = std::strrchr(authority, ':');
    const std::size_t hostLength = colon == nullptr
        ? std::strlen(authority) : static_cast<std::size_t>(colon - authority);
    if (hostLength == 0U || hostLength >= sizeof(host)) return MqttConfigError::InvalidBrokerUri;
    std::memcpy(host, authority, hostLength);
    if (colon != nullptr) port = colon + 1;
  }
  for (char* cursor = host; *cursor != '\0'; ++cursor) {
    *cursor = static_cast<char>(std::tolower(static_cast<unsigned char>(*cursor)));
  }
  if (port != nullptr) {
    unsigned parsedPort = 0U;
    char trailing = '\0';
    if (*port == '\0' || std::sscanf(port, "%u%c", &parsedPort, &trailing) != 1 ||
        parsedPort == 0U || parsedPort > 65'535U) return MqttConfigError::InvalidBrokerUri;
  }
  return localHost(host) ? MqttConfigError::None : MqttConfigError::NonLocalBroker;
}

}  // namespace

MqttConfigError validateMqttConfig(const MqttConfig& config) {
  if (!terminated(config.brokerUri) || !terminated(config.username) ||
      !terminated(config.password) || !terminated(config.discoveryPrefix)) {
    return MqttConfigError::InvalidBrokerUri;
  }
  if (!printableCredential(config.username.data(), config.username.size())) {
    return MqttConfigError::InvalidUsername;
  }
  if (!printableCredential(config.password.data(), config.password.size())) {
    return MqttConfigError::InvalidPassword;
  }
  if (!safePrefix(config.discoveryPrefix.data(), config.discoveryPrefix.size())) {
    return MqttConfigError::InvalidDiscoveryPrefix;
  }
  if (config.brokerUri[0] == '\0') {
    return config.enabled ? MqttConfigError::BrokerRequired : MqttConfigError::None;
  }
  return validateBroker(config.brokerUri.data());
}

const char* mqttConfigErrorName(MqttConfigError error) {
  switch (error) {
    case MqttConfigError::None: return "NONE";
    case MqttConfigError::BrokerRequired: return "BROKER_REQUIRED";
    case MqttConfigError::InvalidBrokerUri: return "INVALID_BROKER_URI";
    case MqttConfigError::NonLocalBroker: return "NON_LOCAL_BROKER";
    case MqttConfigError::InvalidUsername: return "INVALID_USERNAME";
    case MqttConfigError::InvalidPassword: return "INVALID_PASSWORD";
    case MqttConfigError::InvalidDiscoveryPrefix: return "INVALID_DISCOVERY_PREFIX";
  }
  return "INVALID_BROKER_URI";
}

void clearMqttPassword(MqttConfig& config) {
  volatile char* bytes = config.password.data();
  for (std::size_t index = 0U; index < config.password.size(); ++index) bytes[index] = '\0';
}

namespace {
std::uint32_t mqttRecordCrc(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < size; ++index) {
    crc ^= data[index];
    for (unsigned bit = 0U; bit < 8U; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U &
          static_cast<std::uint32_t>(-static_cast<std::int32_t>(crc & 1U)));
    }
  }
  return ~crc;
}

void writeU32(std::uint8_t* destination, std::uint32_t value) {
  for (unsigned index = 0U; index < 4U; ++index) {
    destination[index] = static_cast<std::uint8_t>((value >> (index * 8U)) & 0xFFU);
  }
}

std::uint32_t readU32(const std::uint8_t* source) {
  std::uint32_t value = 0U;
  for (unsigned index = 0U; index < 4U; ++index) {
    value |= static_cast<std::uint32_t>(source[index]) << (index * 8U);
  }
  return value;
}
}  // namespace

bool encodeMqttRecord(const MqttConfig& config,
                      std::array<std::uint8_t, kMqttRecordSize>& record) {
  record.fill(0U);
  if (validateMqttConfig(config) != MqttConfigError::None) return false;
  std::size_t position = 0U;
  const char magic[4] = {'C', 'R', 'M', 'Q'};
  std::memcpy(record.data() + position, magic, sizeof(magic));
  position += sizeof(magic);
  record[position++] = 1U;
  record[position++] = 0U;
  record[position++] = config.enabled ? 1U : 0U;
  record[position++] = 0U;
  auto copy = [&](const auto& field) {
    std::memcpy(record.data() + position, field.data(), field.size());
    position += field.size();
  };
  copy(config.brokerUri);
  copy(config.username);
  copy(config.password);
  copy(config.discoveryPrefix);
  if (position + 4U != record.size()) return false;
  writeU32(record.data() + position, mqttRecordCrc(record.data(), position));
  return true;
}

bool decodeMqttRecord(const std::uint8_t* record, std::size_t recordSize,
                      MqttConfig& config) {
  config = {};
  if (record == nullptr || recordSize != kMqttRecordSize ||
      std::memcmp(record, "CRMQ", 4U) != 0 || record[4] != 1U || record[5] != 0U ||
      record[6] > 1U || record[7] != 0U ||
      readU32(record + recordSize - 4U) != mqttRecordCrc(record, recordSize - 4U)) {
    return false;
  }
  config.enabled = record[6] == 1U;
  std::size_t position = 8U;
  auto copy = [&](auto& field) {
    std::memcpy(field.data(), record + position, field.size());
    position += field.size();
  };
  copy(config.brokerUri);
  copy(config.username);
  copy(config.password);
  copy(config.discoveryPrefix);
  if (validateMqttConfig(config) != MqttConfigError::None) {
    clearMqttPassword(config);
    config = {};
    return false;
  }
  return true;
}

}  // namespace coffeeroast
