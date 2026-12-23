#include "coffeeroast/core.hpp"
#include "coffeeroast/mqtt_policy.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

[[noreturn]] void fail(const char* label, std::size_t byte, unsigned bit) {
  std::fprintf(stderr, "%s accepted corruption at byte=%zu bit=%u\n", label, byte, bit);
  std::exit(1);
}

template <typename Record, typename Decoder>
void rejectEverySingleBitFlip(const char* label, const Record& valid,
                              std::size_t size, Decoder decoder) {
  for (std::size_t byte = 0U; byte < size; ++byte) {
    for (unsigned bit = 0U; bit < 8U; ++bit) {
      auto corrupted = valid;
      corrupted[byte] ^= static_cast<std::uint8_t>(1U << bit);
      if (decoder(corrupted.data(), size)) fail(label, byte, bit);
    }
  }
}

template <typename Record, typename Decoder>
void rejectEveryTruncation(const char* label, const Record& valid,
                           std::size_t size, Decoder decoder) {
  for (std::size_t truncated = 0U; truncated < size; ++truncated) {
    if (decoder(valid.data(), truncated)) fail(label, truncated, 0U);
  }
  if (decoder(nullptr, size)) fail(label, size, 0U);
}

void testWifiRecord() {
  coffeeroast::WifiCredentials input{};
  std::snprintf(input.ssid.data(), input.ssid.size(), "%s", "CoffeeLab");
  std::snprintf(input.passphrase.data(), input.passphrase.size(), "%s", "correct horse battery staple");
  std::array<std::uint8_t, coffeeroast::kWifiRecordCapacity> record{};
  std::size_t size = 0U;
  if (!coffeeroast::encodeWifiRecord(input, record, size)) std::exit(1);
  auto decode = [](const std::uint8_t* data, std::size_t length) {
    coffeeroast::WifiCredentials output{};
    return coffeeroast::decodeWifiRecord(data, length, output);
  };
  rejectEverySingleBitFlip("wifi", record, size, decode);
  rejectEveryTruncation("wifi", record, size, decode);
}

void testActiveRunRecord() {
  coffeeroast::ActiveRunContext input{0x1020304050607080ULL, 42U, 123456U};
  std::array<std::uint8_t, coffeeroast::kActiveRunRecordSize> record{};
  if (!coffeeroast::encodeActiveRunRecord(input, record)) std::exit(1);
  auto decode = [](const std::uint8_t* data, std::size_t length) {
    coffeeroast::ActiveRunContext output{};
    return coffeeroast::decodeActiveRunRecord(data, length, output);
  };
  rejectEverySingleBitFlip("active-run", record, record.size(), decode);
  rejectEveryTruncation("active-run", record, record.size(), decode);
}

void testPairingRecord() {
  coffeeroast::PairingClientRegistry input{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digest{};
  for (std::size_t index = 0U; index < digest.size(); ++index) digest[index] = static_cast<std::uint8_t>(index + 1U);
  if (!input.upsert("android-fault-test", digest)) std::exit(1);
  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> record{};
  std::size_t size = 0U;
  if (!coffeeroast::encodePairingClientRecord(input, record, size)) std::exit(1);
  auto decode = [](const std::uint8_t* data, std::size_t length) {
    coffeeroast::PairingClientRegistry output{};
    return coffeeroast::decodePairingClientRecord(data, length, output);
  };
  rejectEverySingleBitFlip("pairing", record, size, decode);
  rejectEveryTruncation("pairing", record, size, decode);
  input.clearSensitive();
}

void testMqttRecord() {
  coffeeroast::MqttConfig input{};
  input.enabled = true;
  std::snprintf(input.brokerUri.data(), input.brokerUri.size(), "%s", "mqtts://homeassistant.local:8883");
  std::snprintf(input.username.data(), input.username.size(), "%s", "coffee_user");
  std::snprintf(input.password.data(), input.password.size(), "%s", "private passphrase");
  std::snprintf(input.discoveryPrefix.data(), input.discoveryPrefix.size(), "%s", "homeassistant");
  std::array<std::uint8_t, coffeeroast::kMqttRecordSize> record{};
  if (!coffeeroast::encodeMqttRecord(input, record)) std::exit(1);
  auto decode = [](const std::uint8_t* data, std::size_t length) {
    coffeeroast::MqttConfig output{};
    const bool accepted = coffeeroast::decodeMqttRecord(data, length, output);
    coffeeroast::clearMqttPassword(output);
    return accepted;
  };
  rejectEverySingleBitFlip("mqtt", record, record.size(), decode);
  rejectEveryTruncation("mqtt", record, record.size(), decode);
  coffeeroast::clearMqttPassword(input);
}

}  // namespace

int main() {
  testWifiRecord();
  testActiveRunRecord();
  testPairingRecord();
  testMqttRecord();
  std::puts("deterministic persistence fault injection: OK");
  return 0;
}
