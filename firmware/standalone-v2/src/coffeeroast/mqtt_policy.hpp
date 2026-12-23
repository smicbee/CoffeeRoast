#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::size_t kMqttBrokerUriCapacity = 128U;
constexpr std::size_t kMqttUsernameCapacity = 33U;
constexpr std::size_t kMqttPasswordCapacity = 65U;
constexpr std::size_t kMqttDiscoveryPrefixCapacity = 65U;
constexpr std::size_t kMqttRecordSize = 303U;

struct MqttConfig {
  bool enabled{false};
  std::array<char, kMqttBrokerUriCapacity> brokerUri{};
  std::array<char, kMqttUsernameCapacity> username{};
  std::array<char, kMqttPasswordCapacity> password{};
  std::array<char, kMqttDiscoveryPrefixCapacity> discoveryPrefix{"homeassistant"};
};

enum class MqttConfigError : std::uint8_t {
  None,
  BrokerRequired,
  InvalidBrokerUri,
  NonLocalBroker,
  InvalidUsername,
  InvalidPassword,
  InvalidDiscoveryPrefix,
};

MqttConfigError validateMqttConfig(const MqttConfig& config);
const char* mqttConfigErrorName(MqttConfigError error);
void clearMqttPassword(MqttConfig& config);
bool encodeMqttRecord(const MqttConfig& config,
                      std::array<std::uint8_t, kMqttRecordSize>& record);
bool decodeMqttRecord(const std::uint8_t* record, std::size_t recordSize,
                      MqttConfig& config);

}  // namespace coffeeroast
