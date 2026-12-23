#include "coffeeroast/mqtt_policy.hpp"

#include <cstdio>
#include <cstdlib>

using namespace coffeeroast;

namespace {

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAILED: %s\n", message);
    std::exit(1);
  }
}

MqttConfig config(const char* uri, bool enabled = true) {
  MqttConfig value{};
  value.enabled = enabled;
  std::snprintf(value.brokerUri.data(), value.brokerUri.size(), "%s", uri);
  return value;
}

void testDisabledDefault() {
  MqttConfig value{};
  require(validateMqttConfig(value) == MqttConfigError::None,
          "MQTT must be safely disabled by default");
}

void testLocalBrokers() {
  for (const char* uri : {
      "mqtt://homeassistant.local:1883", "mqtts://ha.home.arpa:8883",
      "mqtt://192.168.1.126", "mqtt://10.0.0.4:1883", "mqtt://172.20.1.2",
      "mqtt://broker", "mqtt://[fe80::1]:1883", "mqtts://[fd12::1]:8883"}) {
    require(validateMqttConfig(config(uri)) == MqttConfigError::None,
            "local MQTT broker must be accepted");
  }
}

void testPublicAndCredentialUrisRejected() {
  require(validateMqttConfig(config("mqtts://broker.example:8883")) ==
              MqttConfigError::NonLocalBroker,
          "public DNS broker must be rejected");
  require(validateMqttConfig(config("mqtt://8.8.8.8:1883")) ==
              MqttConfigError::NonLocalBroker,
          "public IPv4 broker must be rejected");
  require(validateMqttConfig(config("mqtt://user:secret@192.168.1.2")) ==
              MqttConfigError::InvalidBrokerUri,
          "credentials in URI must be rejected");
}

void testMalformedUrisRejected() {
  for (const char* uri : {"http://192.168.1.2", "mqtt://", "mqtt://ha.local/path",
                           "mqtt://ha.local:0", "mqtt://ha.local:65536",
                           "mqtt://ha.local?x=1"}) {
    const auto result = validateMqttConfig(config(uri));
    require(result == MqttConfigError::InvalidBrokerUri ||
                result == MqttConfigError::BrokerRequired,
            "malformed broker URI must be rejected");
  }
}

void testBoundedCredentialsAndPrefix() {
  auto value = config("mqtt://ha.local");
  std::snprintf(value.username.data(), value.username.size(), "%s", "coffee_user");
  std::snprintf(value.password.data(), value.password.size(), "%s", "private passphrase");
  std::snprintf(value.discoveryPrefix.data(), value.discoveryPrefix.size(), "%s", "homeassistant");
  require(validateMqttConfig(value) == MqttConfigError::None,
          "bounded printable credentials must be accepted");
  value.discoveryPrefix[0] = '/';
  require(validateMqttConfig(value) == MqttConfigError::InvalidDiscoveryPrefix,
          "topic prefix separators must be rejected");
  clearMqttPassword(value);
  require(value.password[0] == '\0' && value.password.back() == '\0',
          "password wipe must cover entire buffer");
}

void testPersistentRecord() {
  auto original = config("mqtts://homeassistant.local:8883");
  std::snprintf(original.username.data(), original.username.size(), "%s", "coffee_user");
  std::snprintf(original.password.data(), original.password.size(), "%s", "private passphrase");
  std::array<std::uint8_t, kMqttRecordSize> record{};
  require(encodeMqttRecord(original, record), "valid MQTT config must encode");
  MqttConfig decoded{};
  require(decodeMqttRecord(record.data(), record.size(), decoded),
          "valid MQTT record must decode");
  require(decoded.enabled && decoded.brokerUri == original.brokerUri &&
              decoded.username == original.username && decoded.password == original.password,
          "MQTT record round trip must preserve fields");
  record[40] ^= 0x01U;
  require(!decodeMqttRecord(record.data(), record.size(), decoded),
          "CRC-damaged MQTT record must fail closed");
  require(decoded.password[0] == '\0', "failed decode must not expose a password");
}

}  // namespace

int main() {
  testDisabledDefault();
  testLocalBrokers();
  testPublicAndCredentialUrisRejected();
  testMalformedUrisRejected();
  testBoundedCredentialsAndPrefix();
  testPersistentRecord();
  std::puts("mqtt policy tests passed");
  return 0;
}
