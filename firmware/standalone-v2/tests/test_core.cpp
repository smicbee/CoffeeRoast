#include "coffeeroast/core.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {
int failures = 0;

void fail(const char* test, int line, const std::string& message) {
  ++failures;
  std::cerr << "FAIL " << test << ':' << line << " — " << message << '\n';
}

#define EXPECT_TRUE(value) do { if (!(value)) fail(__func__, __LINE__, "expected true: " #value); } while (false)
#define EXPECT_FALSE(value) do { if ((value)) fail(__func__, __LINE__, "expected false: " #value); } while (false)
#define EXPECT_EQ(actual, expected) do { if (!((actual) == (expected))) fail(__func__, __LINE__, "expected equality: " #actual " == " #expected); } while (false)
#define EXPECT_NEAR(actual, expected, tolerance) do { if (std::fabs(static_cast<double>(actual) - static_cast<double>(expected)) > static_cast<double>(tolerance)) fail(__func__, __LINE__, "expected near: " #actual " ~= " #expected); } while (false)

// Legacy behavior fixtures model a machine with an explicitly persisted 100% limit.
// Missing/invalid-limit semantics are exercised in test_fan_limit.cpp.
coffeeroast::ControllerConfig configuredMachine() {
  coffeeroast::ControllerConfig result{};
  result.absoluteFanLimitPercent = 100.F;
  return result;
}

coffeeroast::Recipe validRecipe() {
  coffeeroast::Recipe recipe{};
  recipe.schemaVersion = 1;
  recipe.revision = 3;
  std::strcpy(recipe.name.data(), "Sanfter Test");
  std::strcpy(recipe.description.data(), "Portabler Langtext für den CRR2-Roundtrip.");
  recipe.pointCount = 4;
  recipe.points[0] = {0, 25.0F, 100.0F};
  recipe.points[1] = {1000, 100.0F, 90.0F};
  recipe.points[2] = {2000, 180.0F, 75.0F};
  recipe.points[3] = {3000, 210.0F, 70.0F};
  recipe.pid = {2.0F, 0.2F, 0.5F, 0.25F, 500, -300.0F, 300.0F};
  return recipe;
}

coffeeroast::SensorFrame frame(float temperature, float fan = 100.0F) {
  return {temperature, true, fan, true, 0U};
}

std::uint32_t testCrc32(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < size; ++index) {
    crc ^= data[index];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xEDB88320U : 0U);
    }
  }
  return ~crc;
}

void updateRecordCrc(std::uint8_t* record, std::size_t recordSize) {
  const std::uint32_t crc = testCrc32(record, recordSize - 4U);
  record[recordSize - 4U] = static_cast<std::uint8_t>(crc);
  record[recordSize - 3U] = static_cast<std::uint8_t>(crc >> 8U);
  record[recordSize - 2U] = static_cast<std::uint8_t>(crc >> 16U);
  record[recordSize - 1U] = static_cast<std::uint8_t>(crc >> 24U);
}

coffeeroast::ControllerConfig escConfig() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.fanControlMode = coffeeroast::FanControlMode::EscServoPwmOpenLoop;
  config.allowOpenLoopHeating = true;
  return config;
}

void testBoundedLineBufferRejectsOverflowWithoutAcceptingTail() {
  coffeeroast::BoundedLineBuffer buffer;
  EXPECT_EQ(buffer.push('h'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('i'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('\r'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('\n'), coffeeroast::LineEvent::Ready);
  EXPECT_TRUE(std::string(buffer.line()) == "hi");
  buffer.consume();

  coffeeroast::LineEvent event = coffeeroast::LineEvent::None;
  for (std::size_t i = 0; i < coffeeroast::kSerialLineCapacity; ++i) {
    event = buffer.push('x');
  }
  EXPECT_EQ(event, coffeeroast::LineEvent::Overflow);
  EXPECT_EQ(buffer.push('s'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('\n'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('o'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('k'), coffeeroast::LineEvent::None);
  EXPECT_EQ(buffer.push('\n'), coffeeroast::LineEvent::Ready);
  EXPECT_TRUE(std::string(buffer.line()) == "ok");
}

void testCommandParserConsumesCompleteBoundedGrammar() {
  using coffeeroast::CommandType;
  EXPECT_EQ(coffeeroast::parseCommand("hello").type, CommandType::Info);
  EXPECT_EQ(coffeeroast::parseCommand("  get info  ").type, CommandType::Info);
  EXPECT_EQ(coffeeroast::parseCommand("status").type, CommandType::Status);
  EXPECT_EQ(coffeeroast::parseCommand("get status").type, CommandType::Status);
  EXPECT_EQ(coffeeroast::parseCommand("recipe commit").type, CommandType::RecipeCommit);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.scan").type, CommandType::WifiScan);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.status").type, CommandType::WifiStatus);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.probe").type, CommandType::WifiProbe);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.test").type, CommandType::WifiTest);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.forget").type, CommandType::WifiForget);
  EXPECT_EQ(coffeeroast::parseCommand("pairing.issue").type, CommandType::PairingIssue);
  EXPECT_EQ(coffeeroast::parseCommand("pairing.list").type, CommandType::PairingList);
  EXPECT_EQ(coffeeroast::parseCommand("esc.identify").type, CommandType::EscIdentify);
  EXPECT_EQ(coffeeroast::parseCommand("esc.identify now").type, CommandType::Unknown);
  const auto revoke = coffeeroast::parseCommand("pairing.revoke android-1");
  EXPECT_EQ(revoke.type, CommandType::PairingRevoke);
  EXPECT_TRUE(std::string(revoke.pairingClientId.data()) == "android-1");
  EXPECT_EQ(coffeeroast::parseCommand("pairing.revoke").type, CommandType::Unknown);
  EXPECT_EQ(coffeeroast::parseCommand("pairing.revokex android-1").type, CommandType::Unknown);
  EXPECT_EQ(coffeeroast::parseCommand("pairing.revoke bad/client").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("start").type, CommandType::Start);
  EXPECT_EQ(coffeeroast::parseCommand("pause").type, CommandType::Pause);
  EXPECT_EQ(coffeeroast::parseCommand("resume").type, CommandType::Resume);
  EXPECT_EQ(coffeeroast::parseCommand("stop").type, CommandType::Stop);
  EXPECT_EQ(coffeeroast::parseCommand("fault reset").type, CommandType::FaultReset);
  EXPECT_EQ(coffeeroast::parseCommand("complete acknowledge").type, CommandType::CompleteAcknowledge);

  const auto begin = coffeeroast::parseCommand("recipe begin 7 4 1.5 0.7 3.55 40000");
  EXPECT_EQ(begin.type, CommandType::RecipeBegin);
  EXPECT_EQ(begin.revision, 7U);
  EXPECT_EQ(begin.pointCount, 4U);
  EXPECT_NEAR(begin.kp, 1.5F, 0.001F);
  EXPECT_NEAR(begin.ki, 0.7F, 0.001F);
  EXPECT_NEAR(begin.kd, 3.55F, 0.001F);
  EXPECT_EQ(begin.futureMs, 40000U);

  const auto point = coffeeroast::parseCommand("recipe point 3 123456 180.5 72.25");
  EXPECT_EQ(point.type, CommandType::RecipePoint);
  EXPECT_EQ(point.pointIndex, 3U);
  EXPECT_EQ(point.pointTimeMs, 123456U);
  EXPECT_NEAR(point.targetC, 180.5F, 0.001F);
  EXPECT_NEAR(point.fanPercent, 72.25F, 0.001F);

  const auto wifi = coffeeroast::parseCommand("wifi.set \"Cafe WLAN\" \"correct horse\"");
  EXPECT_EQ(wifi.type, CommandType::WifiSet);
  EXPECT_TRUE(std::string(wifi.wifiSsid.data()) == "Cafe WLAN");
  EXPECT_TRUE(std::string(wifi.wifiPassphrase.data()) == "correct horse");
  const auto escapedWifi = coffeeroast::parseCommand("wifi.set \"Cafe \\\"Nord\\\"\" \"12345678\"");
  EXPECT_EQ(escapedWifi.type, CommandType::WifiSet);
  EXPECT_TRUE(std::string(escapedWifi.wifiSsid.data()) == "Cafe \"Nord\"");
  EXPECT_EQ(coffeeroast::parseCommand("wifi.set \"Open WLAN\" \"\"").type, CommandType::WifiSet);

  EXPECT_EQ(coffeeroast::parseCommand(nullptr).type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("   ").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("start now").type, CommandType::Unknown);
  EXPECT_EQ(coffeeroast::parseCommand("recipe begin 1 4 1 1 1 0 garbage").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("recipe begin 4294967296 4 1 1 1 0").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("recipe begin 1 129 1 1 1 0").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("recipe point 128 1000 100 50").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("recipe point 0 4294967296 100 50").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.set \"Cafe\" \"short\"").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.set \"Cafe\" \"12345678\" garbage").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("wifi.set \"Cafe\\n\" \"12345678\"").type, CommandType::Invalid);
  EXPECT_EQ(coffeeroast::parseCommand("dance").type, CommandType::Unknown);
  const std::string oversized(coffeeroast::kSerialLineCapacity, 'x');
  EXPECT_EQ(coffeeroast::parseCommand(oversized.c_str()).type, CommandType::Invalid);
}

void testRecipeValidationAndInterpolation() {
  auto recipe = validRecipe();
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_NEAR(coffeeroast::targetAt(recipe, 0), 25.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::targetAt(recipe, 500), 62.5F, 0.001F);
  EXPECT_NEAR(coffeeroast::targetAt(recipe, 2500), 195.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::targetAt(recipe, 9000), 210.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::fanAt(recipe, 1500), 82.5F, 0.001F);

  recipe.schemaVersion = 2;
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::UnsupportedSchema);
  recipe = validRecipe();
  recipe.points[2].timeMs = recipe.points[1].timeMs;
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::NonIncreasingTime);
  recipe = validRecipe();
  recipe.points[1].targetC = 350.0F;
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::TargetOutOfRange);
  recipe = validRecipe();
  recipe.points[2].targetC = recipe.points[1].targetC - 0.5F;
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::TargetNotMonotonic);
  recipe = validRecipe();
  recipe.points[2].targetC = recipe.points[1].targetC;
  EXPECT_EQ(coffeeroast::validateRecipe(recipe), coffeeroast::RecipeError::None);
  recipe = validRecipe();
  recipe.pointCount = coffeeroast::kMaxRecipePoints + 1U;
  EXPECT_EQ(coffeeroast::recipeDurationMs(recipe), 0U);
  EXPECT_EQ(coffeeroast::targetAt(recipe, 1000), 0.0F);
  EXPECT_EQ(coffeeroast::fanAt(recipe, 1000), 0.0F);
}

void testRecipeRecordRoundTripRejectsCorruption() {
  const auto original = validRecipe();
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> record{};
  std::size_t recordSize = 0U;
  EXPECT_TRUE(coffeeroast::encodeRecipeRecord(original, record, recordSize));
  EXPECT_TRUE(recordSize > 0U && recordSize <= record.size());

  coffeeroast::Recipe decoded{};
  EXPECT_TRUE(coffeeroast::decodeRecipeRecord(record.data(), recordSize, decoded));
  EXPECT_EQ(decoded.schemaVersion, original.schemaVersion);
  EXPECT_EQ(decoded.revision, original.revision);
  EXPECT_EQ(decoded.pointCount, original.pointCount);
  EXPECT_TRUE(std::string(decoded.name.data()) == std::string(original.name.data()));
  EXPECT_TRUE(std::string(decoded.description.data()) == std::string(original.description.data()));
  EXPECT_NEAR(decoded.pid.kp, original.pid.kp, 0.0001F);
  EXPECT_NEAR(decoded.pid.ki, original.pid.ki, 0.0001F);
  EXPECT_NEAR(decoded.pid.kd, original.pid.kd, 0.0001F);
  for (std::size_t index = 0U; index < original.pointCount; ++index) {
    EXPECT_EQ(decoded.points[index].timeMs, original.points[index].timeMs);
    EXPECT_NEAR(decoded.points[index].targetC, original.points[index].targetC, 0.0001F);
    EXPECT_NEAR(decoded.points[index].fanPercent, original.points[index].fanPercent, 0.0001F);
  }

  record[20] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodeRecipeRecord(record.data(), recordSize, decoded));
  record[20] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodeRecipeRecord(record.data(), recordSize - 1U, decoded));
  EXPECT_FALSE(coffeeroast::decodeRecipeRecord(nullptr, recordSize, decoded));

  auto invalid = original;
  invalid.pointCount = coffeeroast::kMaxRecipePoints + 1U;
  EXPECT_FALSE(coffeeroast::encodeRecipeRecord(invalid, record, recordSize));

  auto maximum = original;
  maximum.pointCount = coffeeroast::kMaxRecipePoints;
  for (std::size_t index = 0U; index < maximum.pointCount; ++index) {
    maximum.points[index] = {static_cast<std::uint32_t>(index * 1000U), 100.0F, 60.0F};
  }
  EXPECT_TRUE(coffeeroast::encodeRecipeRecord(maximum, record, recordSize));
  EXPECT_TRUE(recordSize <= coffeeroast::kRecipeRecordCapacity);
  EXPECT_TRUE(coffeeroast::decodeRecipeRecord(record.data(), recordSize, decoded));
  EXPECT_EQ(decoded.pointCount, coffeeroast::kMaxRecipePoints);

  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> legacy{};
  std::copy_n(record.begin(), 44U, legacy.begin());
  legacy[0] = 'C'; legacy[1] = 'R'; legacy[2] = 'R'; legacy[3] = '1';
  legacy[4] = 1U; legacy[5] = 0U;
  const std::size_t metadataBytes = 4U + std::strlen(maximum.name.data()) +
                                    std::strlen(maximum.description.data());
  const std::size_t legacyPointBytes = maximum.pointCount * 12U;
  std::copy_n(record.begin() + 44U + metadataBytes, legacyPointBytes,
              legacy.begin() + 44U);
  const std::size_t legacySize = 48U + legacyPointBytes;
  updateRecordCrc(legacy.data(), legacySize);
  EXPECT_TRUE(coffeeroast::decodeRecipeRecord(legacy.data(), legacySize, decoded));
  EXPECT_TRUE(std::string(decoded.name.data()).empty());
  EXPECT_TRUE(std::string(decoded.description.data()).empty());

  auto legacyNonMonotonic = legacy;
  const float legacyDip = 20.0F;
  std::uint32_t legacyDipBits = 0U;
  std::memcpy(&legacyDipBits, &legacyDip, sizeof(legacyDipBits));
  const std::size_t secondTargetOffset = 44U + 12U + 4U;
  for (std::size_t byte = 0U; byte < 4U; ++byte) {
    legacyNonMonotonic[secondTargetOffset + byte] =
        static_cast<std::uint8_t>((legacyDipBits >> (byte * 8U)) & 0xFFU);
  }
  updateRecordCrc(legacyNonMonotonic.data(), legacySize);
  EXPECT_TRUE(coffeeroast::decodeRecipeRecord(
      legacyNonMonotonic.data(), legacySize, decoded));
  EXPECT_EQ(coffeeroast::validateRecipe(decoded),
            coffeeroast::RecipeError::TargetNotMonotonic);
}

void testWifiCredentialRecordRoundTripRejectsCorruption() {
  coffeeroast::WifiCredentials credentials{};
  const std::string ssid = "Coffee Lab";
  const std::string passphrase = "correct-horse-battery";
  std::copy(ssid.begin(), ssid.end(), credentials.ssid.begin());
  std::copy(passphrase.begin(), passphrase.end(), credentials.passphrase.begin());
  EXPECT_TRUE(coffeeroast::validWifiCredentials(credentials));

  std::array<std::uint8_t, coffeeroast::kWifiRecordCapacity> record{};
  std::size_t recordSize = 0U;
  EXPECT_TRUE(coffeeroast::encodeWifiRecord(credentials, record, recordSize));
  coffeeroast::WifiCredentials decoded{};
  EXPECT_TRUE(coffeeroast::decodeWifiRecord(record.data(), recordSize, decoded));
  EXPECT_TRUE(std::string(decoded.ssid.data()) == ssid);
  EXPECT_TRUE(std::string(decoded.passphrase.data()) == passphrase);

  record[12] ^= 0x01U;
  EXPECT_FALSE(coffeeroast::decodeWifiRecord(record.data(), recordSize, decoded));
  record[12] ^= 0x01U;
  EXPECT_FALSE(coffeeroast::decodeWifiRecord(record.data(), recordSize - 1U, decoded));
  EXPECT_FALSE(coffeeroast::decodeWifiRecord(nullptr, recordSize, decoded));

  credentials = {};
  std::copy(ssid.begin(), ssid.end(), credentials.ssid.begin());
  const std::string shortPassphrase = "short";
  std::copy(shortPassphrase.begin(), shortPassphrase.end(), credentials.passphrase.begin());
  EXPECT_FALSE(coffeeroast::validWifiCredentials(credentials));
  EXPECT_FALSE(coffeeroast::encodeWifiRecord(credentials, record, recordSize));

  credentials = {};
  std::copy(ssid.begin(), ssid.end(), credentials.ssid.begin());
  const std::string rawPsk(64U, 'a');
  std::copy(rawPsk.begin(), rawPsk.end(), credentials.passphrase.begin());
  EXPECT_TRUE(coffeeroast::validWifiCredentials(credentials));
  EXPECT_TRUE(coffeeroast::encodeWifiRecord(credentials, record, recordSize));
  EXPECT_TRUE(coffeeroast::decodeWifiRecord(record.data(), recordSize, decoded));
  EXPECT_TRUE(std::string(decoded.passphrase.data()) == rawPsk);
  credentials.passphrase[17] = 'g';
  EXPECT_FALSE(coffeeroast::validWifiCredentials(credentials));
}

void testPercentEncodedWifiSsidIsBoundedAndFailClosed() {
  std::array<char, coffeeroast::kWifiSsidCapacity> decoded{};
  const std::string encoded = "Coffee%20Lab%2D5G";
  EXPECT_TRUE(coffeeroast::decodePercentEncoded(encoded.data(), encoded.size(),
                                                decoded.data(), decoded.size()));
  EXPECT_TRUE(std::string(decoded.data()) == "Coffee Lab-5G");

  const std::string utf8Encoded = "M%C3%BChle";
  EXPECT_TRUE(coffeeroast::decodePercentEncoded(utf8Encoded.data(), utf8Encoded.size(),
                                                decoded.data(), decoded.size()));
  EXPECT_TRUE(std::string(decoded.data()) == std::string("M\xC3\xBChle"));

  for (const std::string invalid : {"%", "%0", "%GG", "Lab%00Guest"}) {
    decoded.fill('x');
    EXPECT_FALSE(coffeeroast::decodePercentEncoded(invalid.data(), invalid.size(),
                                                   decoded.data(), decoded.size()));
    EXPECT_EQ(decoded[0], '\0');
  }
  const std::string tooLong(coffeeroast::kWifiSsidCapacity, 'x');
  EXPECT_FALSE(coffeeroast::decodePercentEncoded(tooLong.data(), tooLong.size(),
                                                 decoded.data(), decoded.size()));
  EXPECT_EQ(decoded[0], '\0');
  EXPECT_FALSE(coffeeroast::decodePercentEncoded(nullptr, 1U, decoded.data(), decoded.size()));
  EXPECT_FALSE(coffeeroast::decodePercentEncoded("x", 1U, nullptr, decoded.size()));
}

void testActiveRunRecordRoundTripRejectsCorruption() {
  const coffeeroast::ActiveRunContext expected{0x1122334455667788ULL, 42U, 0x89ABCDEFU};
  std::array<std::uint8_t, coffeeroast::kActiveRunRecordSize> record{};
  EXPECT_TRUE(coffeeroast::encodeActiveRunRecord(expected, record));
  coffeeroast::ActiveRunContext decoded{};
  EXPECT_TRUE(coffeeroast::decodeActiveRunRecord(record.data(), record.size(), decoded));
  EXPECT_EQ(decoded.runId, expected.runId);
  EXPECT_EQ(decoded.recipeRevision, expected.recipeRevision);
  EXPECT_EQ(decoded.startDeviceTimeMs, expected.startDeviceTimeMs);

  auto corrupted = record;
  corrupted[15] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodeActiveRunRecord(corrupted.data(), corrupted.size(), decoded));
  auto nonCanonical = record;
  nonCanonical[6] = 1U;
  updateRecordCrc(nonCanonical.data(), nonCanonical.size());
  EXPECT_FALSE(coffeeroast::decodeActiveRunRecord(nonCanonical.data(), nonCanonical.size(), decoded));
  EXPECT_FALSE(coffeeroast::decodeActiveRunRecord(record.data(), record.size() - 1U, decoded));

  auto invalid = expected;
  invalid.runId = 0U;
  EXPECT_FALSE(coffeeroast::encodeActiveRunRecord(invalid, record));
  invalid = expected;
  invalid.recipeRevision = 0U;
  EXPECT_FALSE(coffeeroast::encodeActiveRunRecord(invalid, record));
}

void testAutoEnrollSecretRecordRoundTripRejectsCorruption() {
  coffeeroast::AutoEnrollSecret expected{};
  for (std::size_t index = 0U; index < expected.size(); ++index) {
    expected[index] = static_cast<std::uint8_t>(index + 1U);
  }
  EXPECT_TRUE(coffeeroast::validAutoEnrollSecret(expected));
  std::array<std::uint8_t, coffeeroast::kAutoEnrollSecretRecordSize> record{};
  EXPECT_TRUE(coffeeroast::encodeAutoEnrollSecretRecord(expected, record));
  EXPECT_EQ(record.size(), 44U);
  coffeeroast::AutoEnrollSecret decoded{};
  EXPECT_TRUE(coffeeroast::decodeAutoEnrollSecretRecord(record.data(), record.size(), decoded));
  EXPECT_TRUE(decoded == expected);

  auto corrupted = record;
  corrupted[17] ^= 0x40U;
  EXPECT_FALSE(coffeeroast::decodeAutoEnrollSecretRecord(corrupted.data(), corrupted.size(), decoded));
  EXPECT_FALSE(coffeeroast::decodeAutoEnrollSecretRecord(record.data(), record.size() - 1U, decoded));
  EXPECT_FALSE(coffeeroast::decodeAutoEnrollSecretRecord(nullptr, record.size(), decoded));

  auto nonCanonical = record;
  nonCanonical[6] = 1U;
  updateRecordCrc(nonCanonical.data(), nonCanonical.size());
  EXPECT_FALSE(coffeeroast::decodeAutoEnrollSecretRecord(nonCanonical.data(), nonCanonical.size(), decoded));

  coffeeroast::AutoEnrollSecret zero{};
  EXPECT_FALSE(coffeeroast::validAutoEnrollSecret(zero));
  EXPECT_FALSE(coffeeroast::encodeAutoEnrollSecretRecord(zero, record));
}

void testConstantTimeHashComparison() {
  std::array<std::uint8_t, 32> left{};
  std::array<std::uint8_t, 32> right{};
  for (std::size_t index = 0U; index < left.size(); ++index) {
    left[index] = static_cast<std::uint8_t>(index);
    right[index] = static_cast<std::uint8_t>(index);
  }
  EXPECT_TRUE(coffeeroast::constantTimeEqual(left.data(), right.data(), left.size()));
  right[0] ^= 0x01U;
  EXPECT_FALSE(coffeeroast::constantTimeEqual(left.data(), right.data(), left.size()));
  right[0] ^= 0x01U;
  right[right.size() - 1U] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::constantTimeEqual(left.data(), right.data(), left.size()));
  EXPECT_FALSE(coffeeroast::constantTimeEqual(nullptr, right.data(), right.size()));
  EXPECT_FALSE(coffeeroast::constantTimeEqual(left.data(), nullptr, left.size()));
}

void testPairingClientRegistryAndRecord() {
  coffeeroast::PairingClientRegistry clients;
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digestA{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digestB{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digestC{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digestD{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> digestE{};
  digestA[0] = 1U;
  digestB[0] = 2U;
  digestC[0] = 3U;
  digestD[0] = 4U;
  digestE[0] = 5U;
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> zeroDigest{};
  EXPECT_FALSE(clients.upsert("zero-token", zeroDigest));
  EXPECT_TRUE(clients.upsert("android-1", digestA));
  EXPECT_TRUE(clients.upsert("web-1", digestB));
  EXPECT_FALSE(clients.upsert("duplicate-token", digestA));
  EXPECT_TRUE(clients.upsert("desktop-1", digestC));
  EXPECT_TRUE(clients.upsert("tablet-1", digestD));
  EXPECT_FALSE(clients.upsert("fifth-client", digestE));
  EXPECT_EQ(clients.count(), coffeeroast::kMaximumPairingClients);

  std::array<char, coffeeroast::kPairingClientIdCapacity> authenticatedId{};
  EXPECT_TRUE(clients.authenticate(digestB.data(), authenticatedId));
  EXPECT_TRUE(std::string(authenticatedId.data()) == "web-1");
  EXPECT_FALSE(clients.authenticate(digestE.data(), authenticatedId));
  EXPECT_TRUE(authenticatedId[0] == '\0');

  EXPECT_TRUE(clients.upsert("android-1", digestE));
  EXPECT_FALSE(clients.authenticate(digestA.data(), authenticatedId));
  EXPECT_TRUE(clients.authenticate(digestE.data(), authenticatedId));
  EXPECT_TRUE(std::string(authenticatedId.data()) == "android-1");
  EXPECT_TRUE(clients.revoke("web-1"));
  EXPECT_FALSE(clients.revoke("missing"));
  EXPECT_EQ(clients.count(), 3U);

  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> record{};
  std::size_t recordSize = 0U;
  EXPECT_TRUE(coffeeroast::encodePairingClientRecord(clients, record, recordSize));
  EXPECT_EQ(recordSize, 288U);
  coffeeroast::PairingClientRegistry decoded;
  EXPECT_TRUE(coffeeroast::decodePairingClientRecord(record.data(), recordSize, decoded));
  EXPECT_EQ(decoded.count(), clients.count());
  EXPECT_TRUE(decoded.authenticate(digestC.data(), authenticatedId));
  EXPECT_TRUE(std::string(authenticatedId.data()) == "desktop-1");

  auto duplicateIdRecord = record;
  constexpr std::size_t kSlotSize = 68U;
  constexpr std::size_t kFirstSlot = 12U;
  constexpr std::size_t kThirdSlot = kFirstSlot + 2U * kSlotSize;
  std::memcpy(duplicateIdRecord.data() + kThirdSlot + 2U,
              duplicateIdRecord.data() + kFirstSlot + 2U, 34U);
  updateRecordCrc(duplicateIdRecord.data(), recordSize);
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(duplicateIdRecord.data(), recordSize, decoded));

  auto embeddedNullIdRecord = record;
  embeddedNullIdRecord[kFirstSlot + 4U + 3U] = 0U;
  updateRecordCrc(embeddedNullIdRecord.data(), recordSize);
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(embeddedNullIdRecord.data(), recordSize, decoded));

  auto zeroDigestRecord = record;
  constexpr std::size_t kFirstDigest = kFirstSlot + 4U + 32U;
  std::fill_n(zeroDigestRecord.begin() + static_cast<std::ptrdiff_t>(kFirstDigest),
              coffeeroast::kPairingClientDigestSize, 0U);
  updateRecordCrc(zeroDigestRecord.data(), recordSize);
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(zeroDigestRecord.data(), recordSize, decoded));

  record[24] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(record.data(), recordSize, decoded));
  EXPECT_EQ(decoded.count(), 0U);
  record[24] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(record.data(), recordSize - 1U, decoded));
  EXPECT_FALSE(coffeeroast::decodePairingClientRecord(nullptr, recordSize, decoded));
  clients.clearSensitive();
  EXPECT_EQ(clients.count(), 0U);
}

void testControlLeaseAndRequestIdempotency() {
  EXPECT_TRUE(coffeeroast::validControlIdentifier("android-1", coffeeroast::kControlClientIdCapacity));
  EXPECT_FALSE(coffeeroast::validControlIdentifier("", coffeeroast::kControlClientIdCapacity));
  EXPECT_FALSE(coffeeroast::validControlIdentifier("bad client", coffeeroast::kControlClientIdCapacity));

  coffeeroast::ControlLease lease(100U);
  EXPECT_EQ(lease.acquire(10U, "android-1", 0x1234U), coffeeroast::LeaseAcquireResult::Acquired);
  EXPECT_EQ(lease.acquire(20U, "android-1", 0x9999U), coffeeroast::LeaseAcquireResult::Existing);
  EXPECT_EQ(lease.remainingMs(20U), 90U);
  EXPECT_EQ(lease.token(), 0x1234U);
  EXPECT_EQ(lease.acquire(30U, "web-2", 0x5678U), coffeeroast::LeaseAcquireResult::Busy);
  EXPECT_TRUE(lease.validateAndRenew(40U, "android-1", 0x1234U));
  EXPECT_FALSE(lease.validateAndRenew(50U, "android-1", 0x9999U));
  EXPECT_EQ(lease.remainingMs(50U), 90U);
  EXPECT_FALSE(lease.active(140U));
  EXPECT_EQ(lease.acquire(141U, "web-2", 0x5678U), coffeeroast::LeaseAcquireResult::Acquired);
  EXPECT_TRUE(lease.release(142U, "web-2", 0x5678U));
  EXPECT_FALSE(lease.active(142U));
  EXPECT_EQ(lease.acquire(150U, "android-1", 0x7777U), coffeeroast::LeaseAcquireResult::Acquired);
  lease.revokeClient("web-2");
  EXPECT_TRUE(lease.active(151U));
  lease.revokeClient("android-1");
  EXPECT_FALSE(lease.active(151U));

  coffeeroast::ControlLease wrappingLease(100U);
  EXPECT_EQ(wrappingLease.acquire(0xFFFFFFCEU, "android-1", 0xABCDU),
            coffeeroast::LeaseAcquireResult::Acquired);
  EXPECT_TRUE(wrappingLease.active(20U));
  EXPECT_FALSE(wrappingLease.active(60U));

  coffeeroast::ControlRequestCache cache;
  coffeeroast::CachedControlResult result{};
  EXPECT_EQ(cache.check("android-1", "request-1", coffeeroast::ControlAction::Start, result),
            coffeeroast::RequestCheckResult::NewRequest);
  EXPECT_TRUE(cache.remember("android-1", "request-1", coffeeroast::ControlAction::Start, {true}));
  EXPECT_EQ(cache.check("android-1", "request-1", coffeeroast::ControlAction::Start, result),
            coffeeroast::RequestCheckResult::Duplicate);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(cache.check("android-1", "request-1", coffeeroast::ControlAction::Stop, result),
            coffeeroast::RequestCheckResult::Conflict);
  EXPECT_EQ(cache.check("web-2", "request-1", coffeeroast::ControlAction::Stop, result),
            coffeeroast::RequestCheckResult::NewRequest);
  EXPECT_TRUE(cache.remember("web-2", "request-1", coffeeroast::ControlAction::Stop, {true}));
  cache.forgetClient("android-1");
  EXPECT_EQ(cache.check("android-1", "request-1", coffeeroast::ControlAction::Start, result),
            coffeeroast::RequestCheckResult::NewRequest);
  EXPECT_EQ(cache.check("web-2", "request-1", coffeeroast::ControlAction::Stop, result),
            coffeeroast::RequestCheckResult::Duplicate);
}

void testRoastLogFrameCodecAndJournalRecovery() {
  coffeeroast::RoastLogFrame start{};
  start.type = coffeeroast::RoastLogRecordType::Start;
  start.sequence = 0U;
  start.runId = 0x1020304050607080ULL;
  start.deviceTimeMs = 1234U;
  start.recipeRevision = 7U;
  start.temperatureMilliC = 24'750;
  start.targetMilliC = 0;
  start.fanAppliedPermille = 1000U;
  start.state = coffeeroast::RoastState::Preheat;
  start.sensorOk = true;
  std::strncpy(start.firmwareVersion.data(), "2.0.0-core9", start.firmwareVersion.size() - 1U);
  std::strncpy(start.recipeId.data(), "filter-origin", start.recipeId.size() - 1U);

  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encodedStart{};
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(start, encodedStart));
  coffeeroast::RoastLogFrame decoded{};
  EXPECT_TRUE(coffeeroast::decodeRoastLogFrame(encodedStart.data(), encodedStart.size(), decoded));
  EXPECT_EQ(decoded.type, coffeeroast::RoastLogRecordType::Start);
  EXPECT_EQ(decoded.runId, start.runId);
  EXPECT_EQ(decoded.recipeRevision, 7U);
  EXPECT_EQ(decoded.temperatureMilliC, 24'750);
  EXPECT_TRUE(decoded.sensorOk);
  EXPECT_TRUE(std::string(decoded.firmwareVersion.data()) == "2.0.0-core9");
  EXPECT_TRUE(std::string(decoded.recipeId.data()) == "filter-origin");

  auto legacyStart = encodedStart;
  legacyStart[4] = 1U;
  legacyStart[5] = 0U;
  std::fill(legacyStart.begin() + 67, legacyStart.begin() + 92, 0U);
  updateRecordCrc(legacyStart.data(), legacyStart.size());
  EXPECT_TRUE(coffeeroast::decodeRoastLogFrame(legacyStart.data(), legacyStart.size(), decoded));
  EXPECT_TRUE(std::string(decoded.recipeId.data()).empty());

  auto brokenCrc = encodedStart;
  brokenCrc[32] ^= 0x80U;
  EXPECT_FALSE(coffeeroast::decodeRoastLogFrame(brokenCrc.data(), brokenCrc.size(), decoded));
  auto invalidStart = start;
  invalidStart.sequence = 1U;
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidStart, encodedStart));
  invalidStart.sequence = std::numeric_limits<std::uint32_t>::max();
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidStart, encodedStart));
  invalidStart = start;
  invalidStart.firmwareVersion.fill('\0');
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidStart, encodedStart));
  invalidStart = start;
  invalidStart.firmwareVersion[12] = 'x';
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidStart, encodedStart));
  auto nonCanonical = encodedStart;
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(start, nonCanonical));
  nonCanonical[70] = 1U;
  updateRecordCrc(nonCanonical.data(), nonCanonical.size());
  EXPECT_FALSE(coffeeroast::decodeRoastLogFrame(nonCanonical.data(), nonCanonical.size(), decoded));
  for (std::size_t enumOffset : {46U, 47U, 48U}) {
    auto unknownEnum = encodedStart;
    EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(start, unknownEnum));
    unknownEnum[enumOffset] = 0x7FU;
    updateRecordCrc(unknownEnum.data(), unknownEnum.size());
    EXPECT_FALSE(coffeeroast::decodeRoastLogFrame(unknownEnum.data(), unknownEnum.size(), decoded));
  }
  std::array<std::uint8_t, 13> partialOnly{};
  auto partialState = coffeeroast::scanRoastLogJournal(partialOnly.data(), partialOnly.size());
  EXPECT_FALSE(partialState.valid);
  EXPECT_TRUE(partialState.tailDiscarded);
  EXPECT_EQ(partialState.issue, coffeeroast::RoastLogScanIssue::PartialTail);

  coffeeroast::RoastLogFrame sample{};
  sample.type = coffeeroast::RoastLogRecordType::Sample;
  sample.sequence = 1U;
  sample.runId = start.runId;
  sample.deviceTimeMs = 2234U;
  sample.elapsedMs = 1000U;
  sample.recipeRevision = 7U;
  sample.temperatureMilliC = 100'125;
  sample.targetMilliC = 101'000;
  sample.heaterPermille = 650U;
  sample.fanDemandPermille = 800U;
  sample.fanAppliedPermille = 790U;
  sample.state = coffeeroast::RoastState::Roasting;
  sample.heaterOn = true;
  sample.sensorOk = true;
  auto capacitySample = sample;
  capacitySample.sequence = static_cast<std::uint32_t>(coffeeroast::kMaximumRoastLogFramesPerRun);
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> capacityEncoded{};
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(capacitySample, capacityEncoded));

  coffeeroast::RoastLogFrame safety = sample;
  safety.type = coffeeroast::RoastLogRecordType::SafetyEvent;
  safety.sequence = 2U;
  safety.deviceTimeMs = 2300U;
  safety.fault = coffeeroast::FaultCode::FanInsufficient;
  safety.heaterPermille = 0U;
  safety.heaterOn = false;
  safety.state = coffeeroast::RoastState::Fault;

  coffeeroast::RoastLogFrame finish = safety;
  finish.type = coffeeroast::RoastLogRecordType::Finish;
  finish.sequence = 3U;
  finish.deviceTimeMs = 2350U;
  finish.endReason = coffeeroast::RoastLogEndReason::Fault;
  auto invalidFinish = finish;
  invalidFinish.fault = coffeeroast::FaultCode::None;
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> invalidEncoded{};
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidFinish, invalidEncoded));
  invalidFinish = finish;
  invalidFinish.endReason = coffeeroast::RoastLogEndReason::UserStopped;
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidFinish, invalidEncoded));
  auto invalidSafety = safety;
  invalidSafety.heaterOn = true;
  EXPECT_FALSE(coffeeroast::encodeRoastLogFrame(invalidSafety, invalidEncoded));

  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encodedSample{};
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encodedSafety{};
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encodedFinish{};
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(start, encodedStart));
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(sample, encodedSample));
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(safety, encodedSafety));
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(finish, encodedFinish));

  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize * 4U> journal{};
  std::memcpy(journal.data(), encodedStart.data(), encodedStart.size());
  std::memcpy(journal.data() + coffeeroast::kRoastLogFrameSize, encodedSample.data(), encodedSample.size());
  std::memcpy(journal.data() + coffeeroast::kRoastLogFrameSize * 2U, encodedSafety.data(), encodedSafety.size());
  std::memcpy(journal.data() + coffeeroast::kRoastLogFrameSize * 3U, encodedFinish.data(), encodedFinish.size());

  auto state = coffeeroast::scanRoastLogJournal(journal.data(), journal.size());
  EXPECT_TRUE(state.valid);
  EXPECT_TRUE(state.finished);
  EXPECT_FALSE(state.tailDiscarded);
  EXPECT_FALSE(state.capacityReached);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::None);
  EXPECT_EQ(state.frameCount, 4U);
  EXPECT_EQ(state.validBytes, journal.size());
  EXPECT_EQ(state.nextSequence, 4U);
  EXPECT_EQ(state.runId, start.runId);
  EXPECT_EQ(state.endReason, coffeeroast::RoastLogEndReason::Fault);

  state = coffeeroast::scanRoastLogJournal(journal.data(), journal.size() - 17U);
  EXPECT_TRUE(state.valid);
  EXPECT_FALSE(state.finished);
  EXPECT_TRUE(state.tailDiscarded);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::PartialTail);
  EXPECT_EQ(state.invalidOffset, coffeeroast::kRoastLogFrameSize * 3U);
  EXPECT_EQ(state.frameCount, 3U);
  EXPECT_EQ(state.validBytes, coffeeroast::kRoastLogFrameSize * 3U);

  auto corruptedJournal = journal;
  corruptedJournal[coffeeroast::kRoastLogFrameSize + 8U] ^= 1U;
  state = coffeeroast::scanRoastLogJournal(corruptedJournal.data(), corruptedJournal.size());
  EXPECT_TRUE(state.valid);
  EXPECT_TRUE(state.tailDiscarded);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::CorruptFrame);
  EXPECT_EQ(state.invalidOffset, coffeeroast::kRoastLogFrameSize);
  EXPECT_EQ(state.frameCount, 1U);
  EXPECT_EQ(state.validBytes, coffeeroast::kRoastLogFrameSize);

  auto gapSample = sample;
  gapSample.sequence = 2U;
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(gapSample, encodedSample));
  std::memcpy(corruptedJournal.data(), encodedStart.data(), encodedStart.size());
  std::memcpy(corruptedJournal.data() + coffeeroast::kRoastLogFrameSize,
              encodedSample.data(), encodedSample.size());
  state = coffeeroast::scanRoastLogJournal(corruptedJournal.data(), corruptedJournal.size());
  EXPECT_EQ(state.frameCount, 1U);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::InvariantViolation);

  auto foreignSample = sample;
  foreignSample.runId += 1U;
  foreignSample.sequence = 1U;
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(foreignSample, encodedSample));
  std::memcpy(corruptedJournal.data() + coffeeroast::kRoastLogFrameSize,
              encodedSample.data(), encodedSample.size());
  state = coffeeroast::scanRoastLogJournal(corruptedJournal.data(), corruptedJournal.size());
  EXPECT_EQ(state.frameCount, 1U);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::InvariantViolation);

  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize * 5U> afterFinish{};
  std::memcpy(afterFinish.data(), journal.data(), journal.size());
  sample.sequence = 4U;
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(sample, encodedSample));
  std::memcpy(afterFinish.data() + journal.size(), encodedSample.data(), encodedSample.size());
  state = coffeeroast::scanRoastLogJournal(afterFinish.data(), afterFinish.size());
  EXPECT_TRUE(state.finished);
  EXPECT_TRUE(state.tailDiscarded);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::UnexpectedAfterFinish);
  EXPECT_EQ(state.invalidOffset, journal.size());
  EXPECT_EQ(state.frameCount, 4U);
  EXPECT_EQ(state.validBytes, journal.size());

  std::vector<std::uint8_t> atCapacity(
      coffeeroast::kMaximumRoastLogFramesPerRun * coffeeroast::kRoastLogFrameSize);
  std::memcpy(atCapacity.data(), encodedStart.data(), encodedStart.size());
  for (std::size_t index = 1U; index < coffeeroast::kMaximumRoastLogFramesPerRun; ++index) {
    sample.sequence = static_cast<std::uint32_t>(index);
    EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(sample, encodedSample));
    std::memcpy(atCapacity.data() + index * coffeeroast::kRoastLogFrameSize,
                encodedSample.data(), encodedSample.size());
  }
  state = coffeeroast::scanRoastLogJournal(atCapacity.data(), atCapacity.size());
  EXPECT_TRUE(state.valid);
  EXPECT_FALSE(state.finished);
  EXPECT_TRUE(state.capacityReached);
  EXPECT_FALSE(state.tailDiscarded);
  EXPECT_EQ(state.issue, coffeeroast::RoastLogScanIssue::CapacityReached);
  EXPECT_EQ(state.frameCount, coffeeroast::kMaximumRoastLogFramesPerRun);
  EXPECT_EQ(state.validBytes, atCapacity.size());
  EXPECT_EQ(state.nextSequence, coffeeroast::kMaximumRoastLogFramesPerRun);

  coffeeroast::RoastLogEventQueue queue;
  coffeeroast::RoastLogQueueEntry queued{};
  queued.frame.type = coffeeroast::RoastLogRecordType::Sample;
  for (std::size_t index = 0U; index < coffeeroast::kRoastLogQueueCapacity; ++index) {
    queued.frame.sequence = static_cast<std::uint32_t>(index);
    EXPECT_EQ(queue.push(queued), coffeeroast::RoastLogQueuePushResult::Enqueued);
  }
  EXPECT_EQ(queue.size(), coffeeroast::kRoastLogQueueCapacity);
  EXPECT_EQ(queue.push(queued), coffeeroast::RoastLogQueuePushResult::SampleRejected);
  coffeeroast::RoastLogQueueEntry terminal{};
  terminal.frame.type = coffeeroast::RoastLogRecordType::Finish;
  terminal.critical = true;
  EXPECT_EQ(queue.push(terminal),
            coffeeroast::RoastLogQueuePushResult::EnqueuedAfterDroppingSample);
  coffeeroast::RoastLogQueueEntry popped{};
  EXPECT_TRUE(queue.pop(popped));
  EXPECT_EQ(popped.frame.sequence, 1U);
  for (std::size_t index = 1U; index < coffeeroast::kRoastLogQueueCapacity; ++index) {
    EXPECT_TRUE(queue.pop(popped));
  }
  EXPECT_EQ(popped.frame.type, coffeeroast::RoastLogRecordType::Finish);
  EXPECT_FALSE(queue.pop(popped));

  coffeeroast::RoastLogEventQueue criticalQueue;
  for (std::size_t index = 0U; index < coffeeroast::kRoastLogQueueCapacity; ++index) {
    EXPECT_EQ(criticalQueue.push(terminal), coffeeroast::RoastLogQueuePushResult::Enqueued);
  }
  EXPECT_EQ(criticalQueue.push(terminal),
            coffeeroast::RoastLogQueuePushResult::EnqueuedInReservedCriticalSlot);
  EXPECT_EQ(criticalQueue.push(terminal),
            coffeeroast::RoastLogQueuePushResult::CriticalRejected);

  EXPECT_TRUE(std::string(coffeeroast::roastLogRecordTypeName(coffeeroast::RoastLogRecordType::Finish)) == "FINISH");
  EXPECT_TRUE(std::string(coffeeroast::roastLogEndReasonName(coffeeroast::RoastLogEndReason::Interrupted)) ==
              "INTERRUPTED");
}

void testControlEndMarkerPreservesLastActiveSnapshotAndLegacyFrames() {
  // Cooling belongs to the journal, but never to the active thermal trace.
  std::array<coffeeroast::RoastLogFrame, 4> frames{};
  for (std::size_t i = 0; i < frames.size(); ++i) {
    frames[i].runId = 42U;
    frames[i].recipeRevision = 9U;
    frames[i].sequence = static_cast<std::uint32_t>(i);
    frames[i].state = coffeeroast::RoastState::Cooling;
  }
  frames[0].type = coffeeroast::RoastLogRecordType::Start;
  frames[0].state = coffeeroast::RoastState::Preheat;
  std::strcpy(frames[0].firmwareVersion.data(), "test");
  frames[1].state = coffeeroast::RoastState::Roasting;
  frames[1].type = coffeeroast::RoastLogRecordType::ControlEnd;
  frames[1].endReason = coffeeroast::RoastLogEndReason::UserStopped;
  frames[2].type = coffeeroast::RoastLogRecordType::Sample;
  frames[3].type = coffeeroast::RoastLogRecordType::Finish;
  frames[3].state = coffeeroast::RoastState::Completed;
  frames[3].endReason = coffeeroast::RoastLogEndReason::UserStopped;
  auto scanFrames = [&]() {
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize * 4> bytes{};
    for (std::size_t i = 0; i < frames.size(); ++i) {
      std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
      EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(frames[i], encoded));
      std::copy(encoded.begin(), encoded.end(), bytes.begin() + i * encoded.size());
    }
    return coffeeroast::scanRoastLogJournal(bytes.data(), bytes.size());
  };
  EXPECT_EQ(scanFrames().issue, coffeeroast::RoastLogScanIssue::None);
  EXPECT_TRUE(scanFrames().finished);
  frames[2].state = coffeeroast::RoastState::Roasting;
  EXPECT_EQ(scanFrames().issue, coffeeroast::RoastLogScanIssue::InvariantViolation);
  frames[2].state = coffeeroast::RoastState::Cooling;
  frames[2].heaterPermille = 100U;
  EXPECT_EQ(scanFrames().issue, coffeeroast::RoastLogScanIssue::InvariantViolation);

  const coffeeroast::ActiveRunContext context{0x8877665544332211ULL, 9U, 0xFFFFFFF0U};
  coffeeroast::OutputSnapshot snapshot{};
  snapshot.state = coffeeroast::RoastState::Paused;
  snapshot.temperatureC = 184.25F;
  snapshot.targetC = 185.0F;
  snapshot.heaterDemandPercent = 41.5F;
  snapshot.heaterOn = true;
  snapshot.fanDemandPercent = 73.0F;
  auto marker = coffeeroast::makeRoastLogControlEndFrame(
      context, 0x00000020U, snapshot, 68.5F, false,
      coffeeroast::RoastLogEndReason::PauseTimeout);
  marker.sequence = 1U;
  EXPECT_EQ(marker.type, coffeeroast::RoastLogRecordType::ControlEnd);
  EXPECT_EQ(marker.runId, context.runId);
  EXPECT_EQ(marker.deviceTimeMs, 0x20U);
  EXPECT_EQ(marker.temperatureMilliC, 184250);
  EXPECT_EQ(marker.targetMilliC, 185000);
  EXPECT_EQ(marker.heaterPermille, 415U);
  EXPECT_EQ(marker.fanDemandPermille, 730U);
  EXPECT_EQ(marker.fanAppliedPermille, 685U);
  EXPECT_TRUE(marker.heaterOn);
  EXPECT_TRUE(marker.paused);
  EXPECT_FALSE(marker.sensorOk);

  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};

  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(marker, encoded));
  coffeeroast::RoastLogFrame decoded{};
  EXPECT_TRUE(coffeeroast::decodeRoastLogFrame(encoded.data(), encoded.size(), decoded));
  EXPECT_EQ(decoded.type, coffeeroast::RoastLogRecordType::ControlEnd);
  EXPECT_TRUE(decoded.paused);
  EXPECT_TRUE(decoded.heaterOn);
  EXPECT_EQ(decoded.endReason, coffeeroast::RoastLogEndReason::PauseTimeout);

  coffeeroast::RoastLogFrame legacy{};
  legacy.type = coffeeroast::RoastLogRecordType::Start;
  legacy.runId = context.runId;
  legacy.recipeRevision = context.recipeRevision;
  legacy.state = coffeeroast::RoastState::Preheat;
  std::strncpy(legacy.firmwareVersion.data(), "legacy", legacy.firmwareVersion.size() - 1U);
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> legacyEncoded{};
  EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(legacy, legacyEncoded));
  legacyEncoded[4] = 1U;
  legacyEncoded[5] = 0U;
  updateRecordCrc(legacyEncoded.data(), legacyEncoded.size());
  EXPECT_TRUE(coffeeroast::decodeRoastLogFrame(legacyEncoded.data(), legacyEncoded.size(), decoded));
  EXPECT_EQ(decoded.type, coffeeroast::RoastLogRecordType::Start);
  EXPECT_TRUE(std::string(decoded.recipeId.data()).empty());
}

void testControlEndQueueReserveAndTransitionBoundaries() {
  coffeeroast::RoastLogEventQueue queue;
  coffeeroast::RoastLogQueueEntry critical{};
  critical.critical = true;
  critical.frame.type = coffeeroast::RoastLogRecordType::SafetyEvent;
  for (std::size_t index = 0U; index < coffeeroast::kRoastLogQueueCapacity; ++index) {
    EXPECT_EQ(queue.push(critical), coffeeroast::RoastLogQueuePushResult::Enqueued);
  }
  critical.frame.type = coffeeroast::RoastLogRecordType::ControlEnd;
  EXPECT_EQ(queue.push(critical), coffeeroast::RoastLogQueuePushResult::EnqueuedInReservedCriticalSlot);
  EXPECT_EQ(queue.size(), coffeeroast::kRoastLogQueueCapacity + 1U);
  EXPECT_EQ(queue.push(critical), coffeeroast::RoastLogQueuePushResult::CriticalRejected);
  coffeeroast::RoastLogQueueEntry popped{};
  for (std::size_t index = 0U; index < coffeeroast::kRoastLogQueueCapacity; ++index) {
    EXPECT_TRUE(queue.pop(popped));
  }
  EXPECT_EQ(popped.frame.type, coffeeroast::RoastLogRecordType::SafetyEvent);
  EXPECT_TRUE(queue.pop(popped));
  EXPECT_EQ(popped.frame.type, coffeeroast::RoastLogRecordType::ControlEnd);
  EXPECT_FALSE(queue.pop(popped));

  auto config = escConfig();
  config.maximumPauseMs = 100U;
  config.fanReadyStableMs = 0U;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0xFFFFFF00U, frame(25.0F));
  EXPECT_TRUE(controller.loadRecipe(validRecipe()) == coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0xFFFFFF10U));
  controller.tick(0xFFFFFF10U, frame(25.0F));
  controller.tick(0xFFFFFF20U, frame(25.0F));
  EXPECT_TRUE(controller.pause(0xFFFFFF30U));
  EXPECT_EQ(controller.controlEndReasonBeforeTick(0x00000000U, frame(25.0F)),
            coffeeroast::RoastLogEndReason::PauseTimeout);
  EXPECT_EQ(controller.controlEndReasonBeforeTick(0x00000010U, frame(25.0F)),
            coffeeroast::RoastLogEndReason::PauseTimeout);
}

void testAppliedControlMetadataRoundTripAndJournalProvenance() {
  const coffeeroast::ActiveRunContext context{0x1122334455667788ULL, 17U, 100U};
  coffeeroast::PidConfig pid{};
  pid.kp = 2.125F;
  pid.ki = 0.375F;
  pid.kd = 4.75F;
  pid.derivativeFilter = 0.42F;
  pid.futureMs = 12345U;
  pid.integralMin = -123.5F;
  pid.integralMax = 456.25F;
  coffeeroast::ThermalControlConfig thermal{};
  thermal.feedForwardEnabled = true;
  thermal.baseHeaterPercent = 12.5F;
  thermal.heaterPercentPerTargetC = 0.75F;
  thermal.targetReferenceC = 111.0F;
  thermal.heaterPercentPerTargetRoRCPerMin = 2.5F;
  thermal.heaterPercentPerFanPercent = -0.125F;
  thermal.overshootCorrectionPercentPerC = 3.25F;
  thermal.fanReferencePercent = 77.0F;
  thermal.rorFeedbackHorizonSeconds = 8.5F;
  thermal.rateFilter = 0.33F;
  thermal.minimumRateSampleMs = 2345U;
  thermal.middleStageStartC = 145.0F;
  thermal.lateStageStartC = 193.0F;
  thermal.pidGainScale = {{0.8F, 1.1F, 1.3F}};

  for (const auto kind : {coffeeroast::RoastLogMetadataKind::AppliedPid,
                          coffeeroast::RoastLogMetadataKind::AppliedThermalControl}) {
    auto metadata = coffeeroast::makeRoastLogMetadataFrame(context, kind, pid, thermal);
    metadata.sequence = kind == coffeeroast::RoastLogMetadataKind::AppliedPid ? 1U : 2U;
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
    EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(metadata, encoded));
    coffeeroast::RoastLogFrame decoded{};
    EXPECT_TRUE(coffeeroast::decodeRoastLogFrame(encoded.data(), encoded.size(), decoded));
    EXPECT_EQ(decoded.type, coffeeroast::RoastLogRecordType::Metadata);
    EXPECT_EQ(decoded.metadataKind, kind);
    if (kind == coffeeroast::RoastLogMetadataKind::AppliedPid) {
      EXPECT_NEAR(decoded.appliedPid.kp, pid.kp, 0.0F);
      EXPECT_NEAR(decoded.appliedPid.integralMin, pid.integralMin, 0.0F);
      EXPECT_EQ(decoded.appliedPid.futureMs, pid.futureMs);
    } else {
      EXPECT_TRUE(decoded.appliedThermalControl.feedForwardEnabled);
      EXPECT_NEAR(decoded.appliedThermalControl.heaterPercentPerFanPercent,
                  thermal.heaterPercentPerFanPercent, 0.0F);
      EXPECT_EQ(decoded.appliedThermalControl.minimumRateSampleMs,
                thermal.minimumRateSampleMs);
      EXPECT_NEAR(decoded.appliedThermalControl.pidGainScale[2],
                  thermal.pidGainScale[2], 0.0F);
    }
  }

  coffeeroast::RoastLogFrame start{};
  start.type = coffeeroast::RoastLogRecordType::Start;
  start.sequence = 0U;
  start.runId = context.runId;
  start.recipeRevision = context.recipeRevision;
  start.state = coffeeroast::RoastState::Preheat;
  std::strncpy(start.firmwareVersion.data(), "metadata-test",
               start.firmwareVersion.size() - 1U);
  coffeeroast::OutputSnapshot snapshot{};
  snapshot.state = coffeeroast::RoastState::Roasting;
  snapshot.temperatureC = 120.0F;
  snapshot.targetC = 125.0F;
  snapshot.heaterDemandPercent = 40.0F;
  snapshot.fanDemandPercent = 60.0F;
  snapshot.heaterOn = true;
  auto sample = coffeeroast::makeRoastLogControlEndFrame(
      context, 1000U, snapshot, 55.0F, true,
      coffeeroast::RoastLogEndReason::UserStopped);
  sample.type = coffeeroast::RoastLogRecordType::Sample;
  sample.endReason = coffeeroast::RoastLogEndReason::None;
  sample.sequence = 3U;
  auto controlEnd = coffeeroast::makeRoastLogControlEndFrame(
      context, 2000U, snapshot, 55.0F, true,
      coffeeroast::RoastLogEndReason::UserStopped);
  controlEnd.sequence = 4U;
  auto finish = sample;
  finish.type = coffeeroast::RoastLogRecordType::Finish;
  finish.sequence = 5U;
  finish.endReason = coffeeroast::RoastLogEndReason::UserStopped;
  finish.heaterOn = false;
  finish.heaterPermille = 0U;
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize * 6U> journalBytes{};
  const std::array<coffeeroast::RoastLogFrame, 6U> frames{{
      start, coffeeroast::makeRoastLogMetadataFrame(
                 context, coffeeroast::RoastLogMetadataKind::AppliedPid, pid, thermal),
      coffeeroast::makeRoastLogMetadataFrame(
          context, coffeeroast::RoastLogMetadataKind::AppliedThermalControl, pid, thermal),
      sample, controlEnd, finish}};
  for (std::size_t index = 0U; index < frames.size(); ++index) {
    auto encoded = std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize>{};
    auto frame = frames[index];
    frame.sequence = static_cast<std::uint32_t>(index);
    EXPECT_TRUE(coffeeroast::encodeRoastLogFrame(frame, encoded));
    std::memcpy(journalBytes.data() + index * encoded.size(), encoded.data(), encoded.size());
  }
  const auto journal = coffeeroast::scanRoastLogJournal(
      journalBytes.data(), journalBytes.size());
  EXPECT_TRUE(journal.valid);
  EXPECT_TRUE(journal.finished);
  EXPECT_TRUE(journal.controlEndSeen);
  EXPECT_TRUE(journal.appliedPidSeen);
  EXPECT_TRUE(journal.appliedThermalControlSeen);
  EXPECT_NEAR(journal.appliedPid.kp, pid.kp, 0.0F);
  EXPECT_NEAR(journal.appliedThermalControl.targetReferenceC,
              thermal.targetReferenceC, 0.0F);
}

void testTelemetryHistoryIsBoundedAndChronological() {
  coffeeroast::TelemetryHistory history;
  EXPECT_EQ(history.size(), 0U);
  EXPECT_EQ(history.oldestSequence(), 0U);
  EXPECT_EQ(history.newestSequence(), 0U);
  EXPECT_TRUE(history.at(0U) == nullptr);

  for (std::size_t index = 0U; index < coffeeroast::kTelemetryHistoryCapacity + 5U; ++index) {
    coffeeroast::TelemetrySample sample{};
    sample.deviceTimeMs = static_cast<std::uint32_t>(index * 500U);
    sample.temperatureC = static_cast<float>(index);
    sample.state = coffeeroast::RoastState::Roasting;
    sample.sensorOk = true;
    EXPECT_EQ(history.append(sample), static_cast<std::uint64_t>(index + 1U));
  }

  EXPECT_EQ(history.size(), coffeeroast::kTelemetryHistoryCapacity);
  EXPECT_EQ(history.oldestSequence(), 6U);
  EXPECT_EQ(history.newestSequence(), coffeeroast::kTelemetryHistoryCapacity + 5U);
  const auto* oldest = history.at(0U);
  const auto* newest = history.at(history.size() - 1U);
  EXPECT_TRUE(oldest != nullptr);
  EXPECT_TRUE(newest != nullptr);
  EXPECT_EQ(oldest->deviceTimeMs, 2500U);
  EXPECT_NEAR(oldest->temperatureC, 5.0F, 0.001F);
  EXPECT_TRUE(oldest->sensorOk);
  EXPECT_EQ(newest->sequence, coffeeroast::kTelemetryHistoryCapacity + 5U);
  EXPECT_TRUE(history.at(history.size()) == nullptr);

  const auto firstPage = history.pageAfter(0U);
  EXPECT_TRUE(sizeof(firstPage) < sizeof(history));
  EXPECT_EQ(firstPage.count, coffeeroast::kTelemetryPageCapacity);
  EXPECT_EQ(firstPage.oldestSequence, 6U);
  EXPECT_EQ(firstPage.newestSequence, coffeeroast::kTelemetryHistoryCapacity + 5U);
  EXPECT_EQ(firstPage.samples[0].sequence, 6U);
  EXPECT_EQ(firstPage.samples[coffeeroast::kTelemetryPageCapacity - 1U].sequence,
            5U + coffeeroast::kTelemetryPageCapacity);
  EXPECT_EQ(firstPage.nextAfterSequence, 5U + coffeeroast::kTelemetryPageCapacity);
  EXPECT_TRUE(firstPage.more);
  EXPECT_TRUE(!firstPage.gap);

  const auto gapPage = history.pageAfter(1U);
  EXPECT_TRUE(gapPage.gap);
  EXPECT_EQ(gapPage.samples[0].sequence, 6U);

  const auto tailPage = history.pageAfter(coffeeroast::kTelemetryHistoryCapacity + 3U);
  EXPECT_EQ(tailPage.count, 2U);
  EXPECT_EQ(tailPage.nextAfterSequence, coffeeroast::kTelemetryHistoryCapacity + 5U);
  EXPECT_TRUE(!tailPage.more);
  EXPECT_TRUE(!tailPage.gap);

  const auto emptyPage = history.pageAfter(coffeeroast::kTelemetryHistoryCapacity + 5U);
  EXPECT_EQ(emptyPage.count, 0U);
  EXPECT_EQ(emptyPage.nextAfterSequence, coffeeroast::kTelemetryHistoryCapacity + 5U);
  EXPECT_TRUE(!emptyPage.more);
}

void testPidIsBoundedAndRejectsInvalidMeasurement() {
  coffeeroast::PidController pid;
  pid.configure(validRecipe().pid);
  pid.reset(0, 25.0F);
  const float high = pid.update(500, 200.0F, 25.0F);
  EXPECT_TRUE(high >= 0.0F && high <= 100.0F);
  EXPECT_NEAR(high, 100.0F, 0.001F);
  for (std::uint32_t now = 1000; now <= 30000; now += 500) {
    const float output = pid.update(now, 300.0F, 20.0F);
    EXPECT_TRUE(output >= 0.0F && output <= 100.0F);
  }
  EXPECT_NEAR(pid.update(30500, 180.0F, std::numeric_limits<float>::quiet_NaN()), 0.0F, 0.001F);
  pid.resume(40000, 150.0F);
  EXPECT_TRUE(pid.update(40500, 170.0F, 150.0F) <= 100.0F);
}

void testProfileThermalControllerCombinesFeedForwardFanAndFilteredRoR() {
  coffeeroast::PidConfig pid{};
  pid.kp = 0.0F;
  pid.ki = 0.0F;
  pid.kd = 0.0F;
  coffeeroast::ThermalControlConfig config{};
  config.feedForwardEnabled = true;
  config.baseHeaterPercent = 10.0F;
  config.heaterPercentPerTargetC = 0.5F;
  config.targetReferenceC = 90.0F;
  config.heaterPercentPerTargetRoRCPerMin = 2.0F;
  config.heaterPercentPerFanPercent = 0.5F;
  config.overshootCorrectionPercentPerC = 1.0F;
  config.fanReferencePercent = 70.0F;
  config.rateFilter = 1.0F;
  config.minimumRateSampleMs = 1'000U;

  coffeeroast::ProfileThermalController controller;
  controller.configure(pid, config);
  controller.reset(0U, 100.0F);
  const auto first = controller.update(0U, 100.0F, 110.0F, 60'000U,
                                       100.0F, 80.0F);
  EXPECT_NEAR(first.targetRoRCPerMin, 10.0F, 0.001F);
  EXPECT_NEAR(first.feedForwardPercent, 40.0F, 0.001F);
  EXPECT_NEAR(first.heaterDemandPercent, 40.0F, 0.001F);

  const auto second = controller.update(1'000U, 100.0F, 110.0F, 60'000U,
                                        101.0F, 80.0F);
  EXPECT_NEAR(second.measuredRoRCPerMin, 60.0F, 0.001F);
  EXPECT_TRUE(second.heaterDemandPercent >= 0.0F && second.heaterDemandPercent <= 100.0F);

  controller.reset(2'000U, 110.0F);
  const auto overshoot = controller.update(2'000U, 100.0F, 110.0F, 60'000U,
                                           110.0F, 80.0F);
  EXPECT_NEAR(overshoot.feedForwardPercent, 30.0F, 0.001F);
  EXPECT_NEAR(overshoot.heaterDemandPercent, 30.0F, 0.001F);
}

void testProfileThermalControllerTargetTemperatureCompensationIsBounded() {
  coffeeroast::PidConfig pid{};
  coffeeroast::ThermalControlConfig config{};
  config.feedForwardEnabled = true;
  config.baseHeaterPercent = 30.0F;
  config.heaterPercentPerTargetC = 0.30F;
  config.targetReferenceC = 100.0F;

  coffeeroast::ProfileThermalController controller;
  controller.configure(pid, config);
  controller.reset(0U, 100.0F);
  const auto low = controller.update(0U, 50.0F, 50.0F, 1'000U, 50.0F, 70.0F);
  EXPECT_NEAR(low.feedForwardPercent, 15.0F, 0.001F);

  controller.reset(1'000U, 200.0F);
  const auto high = controller.update(1'000U, 200.0F, 200.0F, 1'000U,
                                      200.0F, 70.0F);
  EXPECT_NEAR(high.feedForwardPercent, 60.0F, 0.001F);

  config.heaterPercentPerTargetC = 10.0F;
  controller.configure(pid, config);
  controller.reset(2'000U, 250.0F);
  const auto bounded = controller.update(2'000U, 250.0F, 250.0F, 1'000U,
                                         250.0F, 70.0F);
  EXPECT_NEAR(bounded.feedForwardPercent, 100.0F, 0.001F);
}

void testHeaterWindowUsesSlowTimeProportioning() {
  coffeeroast::HeaterWindow window(2000, 100);
  window.reset(0);
  EXPECT_TRUE(window.update(0, 61.2F, true));
  EXPECT_TRUE(window.update(1199, 61.2F, true));
  EXPECT_FALSE(window.update(1200, 61.2F, true));
  EXPECT_FALSE(window.update(1500, 61.2F, false));
  EXPECT_TRUE(window.update(2000, 61.2F, true));

  coffeeroast::HeaterWindow quantizedWindow(2000, 100);
  quantizedWindow.reset(0);
  EXPECT_FALSE(quantizedWindow.update(0, 2.0F, true));
  EXPECT_FALSE(quantizedWindow.update(50, 99.0F, true));
  EXPECT_TRUE(quantizedWindow.update(2000, 99.0F, true));
}

void testHeaterWindowSurvivesMillisWrap() {
  coffeeroast::HeaterWindow window(2000, 100);
  const std::uint32_t start = std::numeric_limits<std::uint32_t>::max() - 500U;
  window.reset(start);
  EXPECT_TRUE(window.update(start + 100U, 50.0F, true));
  const std::uint32_t afterWrap = 700U;
  EXPECT_FALSE(window.update(afterWrap, 50.0F, true));
  EXPECT_TRUE(window.update(1600U, 50.0F, true));
}

void testHeaterWindowLatchesPowerForWholeWindow() {
  coffeeroast::HeaterWindow window(2000, 100);
  window.reset(0);
  EXPECT_TRUE(window.update(0, 80.0F, true));
  EXPECT_TRUE(window.update(1000, 10.0F, true));
  EXPECT_FALSE(window.update(1600, 100.0F, true));
  EXPECT_TRUE(window.update(2000, 10.0F, true));
  EXPECT_FALSE(window.update(2200, 100.0F, true));
}

void testFastHeaterWindowPreservesSmallDemand() {
  EXPECT_EQ(coffeeroast::HeaterWindow{}.windowMs(), 500U);
  EXPECT_EQ(coffeeroast::ControllerConfig{}.heaterMinimumPulseMs, 100U);
  for (const float power : {0.0F, 1.0F, 2.5F, 5.0F, 12.3F, 50.0F, 95.0F, 99.0F, 100.0F}) {
    coffeeroast::HeaterWindow window;
    unsigned onMs = 0U;
    for (unsigned now = 0U; now < 100000U; now += 50U) {
      if (window.update(now, power, true)) onMs += 50U;
    }
    EXPECT_NEAR(static_cast<float>(onMs), 1000.0F * power, 100.0F);
    EXPECT_FALSE(window.update(100000U, power, false));
  }
  coffeeroast::HeaterWindow window;
  EXPECT_TRUE(window.update(0U, 40.0F, true));
  EXPECT_TRUE(window.update(150U, 1.0F, true));
  EXPECT_FALSE(window.update(200U, 99.0F, true));
  EXPECT_TRUE(window.update(500U, 50.0F, true));
  EXPECT_FALSE(window.update(501U, 0.0F, true));
  EXPECT_FALSE(window.update(502U, 1.0F, true));
  EXPECT_FALSE(window.update(503U, std::numeric_limits<float>::quiet_NaN(), true));
  window.reset(UINT32_MAX - 249U);
  EXPECT_TRUE(window.update(UINT32_MAX - 249U, 40.0F, true));
  EXPECT_FALSE(window.update(0U, 50.0F, true));
  EXPECT_TRUE(window.update(250U, 50.0F, true));
}

void testFastHeaterWindowWithSchedulingJitter() {
  for (const float power : {1.0F, 5.0F, 12.3F, 50.0F, 95.0F, 99.0F}) {
    coffeeroast::HeaterWindow window;
    unsigned now = 0U, onMs = 0U;
    bool pin = window.update(now, power, true);
    for (unsigned index = 0U; index < 20000U; ++index) {
      const unsigned dt = 50U + (index * 17U % 11U);
      if (pin) onMs += dt;
      now += dt;
      pin = window.update(now, power, true);
    }
    EXPECT_NEAR(100.0F * static_cast<float>(onMs) / static_cast<float>(now), power, 1.0F);
  }
}

void testControllerBootAndStartSequence() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F, 0.0F));
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Idle);
  EXPECT_FALSE(controller.snapshot().heaterOn);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Ready);
  EXPECT_TRUE(controller.start(0));
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Preheat);
  auto output = controller.tick(0, frame(25.0F, 60.0F));
  EXPECT_FALSE(output.heaterOn);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  output = controller.tick(499, frame(25.0F, 60.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  output = controller.tick(500, frame(25.0F, 60.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Roasting);
  EXPECT_TRUE(output.heaterDemandPercent > 0.0F);
  EXPECT_EQ(output.processElapsedMs, 0U);
  output = controller.tick(1500, frame(40.0F, 60.0F));
  EXPECT_EQ(output.processElapsedMs, 1000U);
  EXPECT_TRUE(controller.stop(1500));
  output = controller.tick(2500, frame(100.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_EQ(output.processElapsedMs, 2000U);
  output = controller.tick(3000, frame(50.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = controller.tick(12999, frame(50.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = controller.tick(13000, frame(30.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Completed);
  EXPECT_EQ(output.processElapsedMs, 12500U);
  output = controller.tick(14000, frame(50.0F, 0.0F));
  EXPECT_EQ(output.processElapsedMs, 12500U);
  EXPECT_TRUE(controller.acknowledgeCompleted());
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Ready);
  EXPECT_EQ(controller.snapshot().processElapsedMs, 12500U);
  EXPECT_TRUE(controller.start(15000));
  EXPECT_EQ(controller.snapshot().processElapsedMs, 0U);
}

void testPauseFreezesRecipeTimeAndResumeIsBumpless() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F));
  controller.tick(500, frame(25.0F));
  auto before = controller.tick(1500, frame(60.0F));
  EXPECT_EQ(before.elapsedMs, 1000U);
  EXPECT_TRUE(controller.pause(1500));
  auto paused = controller.tick(10000, frame(70.0F));
  EXPECT_EQ(paused.state, coffeeroast::RoastState::Paused);
  EXPECT_EQ(paused.elapsedMs, 1000U);
  EXPECT_FALSE(paused.heaterOn);
  EXPECT_TRUE(controller.resume(10000, frame(70.0F)));
  auto resumed = controller.tick(10500, frame(72.0F));
  EXPECT_EQ(resumed.state, coffeeroast::RoastState::Roasting);
  EXPECT_EQ(resumed.elapsedMs, 1500U);
}

void testSensorFaultImmediatelyLatchesSafeOutputs() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F));
  controller.tick(500, frame(25.0F));
  coffeeroast::SensorFrame invalid{std::numeric_limits<float>::quiet_NaN(), false, 100.0F};
  const auto output = controller.tick(1000, invalid);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::SensorInvalid);
  EXPECT_FALSE(output.heaterOn);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
}

void testOvertemperatureFaults() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  const auto output = controller.tick(100, frame(251.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::OverTemperature);
  EXPECT_FALSE(output.heaterOn);
  const coffeeroast::SensorFrame laterInvalid{0.0F, false, 100.0F};
  const auto stillLatched = controller.tick(200, laterInvalid);
  EXPECT_EQ(stillLatched.fault, coffeeroast::FaultCode::OverTemperature);
}

void testExternalControlLoopFaultLatchesSafeOutputs() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.emergencyFault(coffeeroast::FaultCode::ControlLoopStall);
  const auto output = controller.snapshot();
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::ControlLoopStall);
  EXPECT_FALSE(output.heaterOn);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
  controller.emergencyFault(coffeeroast::FaultCode::FanInsufficient);
  EXPECT_EQ(controller.snapshot().fault, coffeeroast::FaultCode::ControlLoopStall);

  coffeeroast::StandaloneController adapterController(configuredMachine());
  adapterController.boot(0, frame(25.0F));
  EXPECT_EQ(adapterController.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(adapterController.start(0));
  adapterController.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
  const auto adapterFault = adapterController.snapshot();
  EXPECT_EQ(adapterFault.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(adapterFault.fault, coffeeroast::FaultCode::AdapterFailure);
  EXPECT_FALSE(adapterFault.heaterOn);
  EXPECT_NEAR(adapterFault.fanDemandPercent, 30.0F, 0.001F);
}

void testFanDropInhibitsHeatThenFaults() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.minimumHeatingFanPercent = 50.0F;
  config.fanFailureGraceMs = 2000;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F, 60.0F));
  controller.tick(500, frame(25.0F, 60.0F));
  auto lowFan = controller.tick(1000, frame(30.0F, 10.0F));
  EXPECT_EQ(lowFan.state, coffeeroast::RoastState::Roasting);
  EXPECT_FALSE(lowFan.heaterOn);
  EXPECT_TRUE(lowFan.heaterDemandPercent > 0.0F);
  lowFan = controller.tick(2999, frame(35.0F, 10.0F));
  EXPECT_EQ(lowFan.state, coffeeroast::RoastState::Roasting);
  lowFan = controller.tick(3000, frame(35.0F, 10.0F));
  EXPECT_EQ(lowFan.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(lowFan.fault, coffeeroast::FaultCode::FanInsufficient);
  EXPECT_FALSE(lowFan.heaterOn);
}

void testPreheatFanTimeoutFaultsWithoutEverHeating() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.fanStartTimeoutMs = 10000;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0, frame(25.0F, 0.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  auto output = controller.tick(9999, frame(25.0F, 0.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  EXPECT_FALSE(output.heaterOn);
  output = controller.tick(10000, frame(25.0F, 0.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::FanInsufficient);
  EXPECT_FALSE(output.heaterOn);
}

void testOutOfRangeFanSignalCannotAuthorizeHeating() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F, 0.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  auto output = controller.tick(0, frame(25.0F, 1000.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  EXPECT_FALSE(output.heaterOn);
  output = controller.tick(500, frame(25.0F, 1000.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  EXPECT_FALSE(output.heaterOn);
}

void testExplicitlyValidatedEscCommandAuthorizesHeatingWithoutFeedback() {
  coffeeroast::StandaloneController controller(escConfig());
  controller.boot(0, frame(25.0F, 0.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  auto commandedOnly = frame(25.0F, 100.0F);
  commandedOnly.fanFeedbackValid = false;
  auto output = controller.tick(0, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  output = controller.tick(500, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Roasting);
  EXPECT_TRUE(output.heaterDemandPercent > 0.0F);
}

void testDefaultPwmModeRejectsHeatingWithoutFeedback() {
  coffeeroast::StandaloneController controller(configuredMachine());
  auto commandedOnly = frame(25.0F, 100.0F);
  commandedOnly.fanFeedbackValid = false;
  controller.boot(0, commandedOnly);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  auto output = controller.tick(0, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  output = controller.tick(500, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Preheat);
  EXPECT_FALSE(output.heaterOn);
  output = controller.tick(10'000, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::FanInsufficient);
}

void testExplicitlyValidatedPwmModeAuthorizesHeatingWithoutFeedback() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.allowOpenLoopHeating = true;
  coffeeroast::StandaloneController controller(config);
  auto commandedOnly = frame(25.0F, 100.0F);
  commandedOnly.fanFeedbackValid = false;
  controller.boot(0, commandedOnly);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, commandedOnly);
  const auto output = controller.tick(500, commandedOnly);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Roasting);
  EXPECT_TRUE(output.heaterDemandPercent > 0.0F);
}

void testSustainedFanLossFaultsEvenAtZeroHeatDemand() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.minimumHeatingFanPercent = 50.0F;
  config.fanFailureGraceMs = 2000;
  coffeeroast::StandaloneController controller(config);
  auto recipe = validRecipe();
  for (std::size_t i = 0; i < recipe.pointCount; ++i) {
    recipe.points[i].targetC = 0.0F;
  }
  recipe.pid.futureMs = 0U;
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F, 60.0F));
  controller.tick(500, frame(25.0F, 60.0F));
  auto output = controller.tick(1000, frame(25.0F, 10.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Roasting);
  EXPECT_EQ(output.heaterDemandPercent, 0.0F);
  output = controller.tick(3000, frame(25.0F, 10.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::FanInsufficient);
  EXPECT_FALSE(output.heaterOn);
}

void testStaleTemperatureFaultsImmediately() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F));
  controller.tick(500, frame(25.0F));
  auto stale = frame(25.0F);
  stale.temperatureAgeMs = 1501U;
  const auto output = controller.tick(1000, stale);
  EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
  EXPECT_EQ(output.fault, coffeeroast::FaultCode::SensorStale);
  EXPECT_FALSE(output.heaterOn);
}

void testPauseTimeoutEntersCooling() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.maximumPauseMs = 1000;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  controller.tick(0, frame(25.0F));
  controller.tick(500, frame(25.0F));
  EXPECT_TRUE(controller.pause(600));
  const auto output = controller.tick(1601, frame(80.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_FALSE(output.heaterOn);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
}

void testNormalCoolingFanSettingIsIndependentAndBounded() {
  auto config = configuredMachine();
  config.batchBaseFanPercent = 73.0F;
  config.absoluteFanLimitPercent = 80.0F;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0U, frame(25.0F));
  EXPECT_TRUE(controller.setNormalCoolingFanPercent(10.0F));
  EXPECT_NEAR(controller.normalCoolingFanPercent(), 10.0F, 0.001F);
  EXPECT_FALSE(controller.setNormalCoolingFanPercent(9.0F));
  EXPECT_FALSE(controller.setNormalCoolingFanPercent(81.0F));
  EXPECT_FALSE(controller.setNormalCoolingFanPercent(std::numeric_limits<float>::quiet_NaN()));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0U));
  EXPECT_TRUE(controller.stop(100U));
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 10.0F, 0.001F);
  controller.tick(100U, frame(150.0F));
  controller.tick(200U, frame(150.0F));
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 10.0F, 0.001F);

  auto legacy = configuredMachine();
  legacy.batchBaseFanPercent = 73.0F;
  coffeeroast::StandaloneController old(legacy);
  old.boot(0U, frame(25.0F));
  EXPECT_FALSE(old.normalCoolingFanConfigured());
  EXPECT_NEAR(old.normalCoolingFanPercent(), 73.0F, 0.001F);
  EXPECT_TRUE(old.setAbsoluteFanLimitPercent(5.0F) == false);
  old.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
  EXPECT_NEAR(old.snapshot().fanDemandPercent, 73.0F, 0.001F);
}

void testStopAndRecipeEndAlwaysCool() {
  coffeeroast::StandaloneController stopped(configuredMachine());
  stopped.boot(0, frame(25.0F));
  EXPECT_EQ(stopped.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(stopped.start(0));
  stopped.tick(0, frame(25.0F));
  stopped.tick(500, frame(25.0F));
  EXPECT_TRUE(stopped.stop(1000));
  auto output = stopped.tick(1000, frame(150.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_FALSE(output.heaterOn);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
  output = stopped.tick(2000, frame(59.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = stopped.tick(12000, frame(30.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Completed);

  coffeeroast::StandaloneController completed(configuredMachine());
  completed.boot(0, frame(25.0F));
  EXPECT_EQ(completed.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(completed.start(0));
  completed.tick(0, frame(25.0F));
  completed.tick(500, frame(25.0F));
  output = completed.tick(3500, frame(205.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_FALSE(output.heaterOn);
}

void testCoolingFaultAndInterruptedUseConfiguredBatchStartFan() {
  auto config = escConfig();
  config.batchBaseFanPercent = 73.0F;

  coffeeroast::StandaloneController hotBoot(config);
  hotBoot.boot(0U, frame(120.0F));
  EXPECT_EQ(hotBoot.snapshot().state, coffeeroast::RoastState::Cooling);
  EXPECT_NEAR(hotBoot.snapshot().fanDemandPercent, 73.0F, 0.001F);

  coffeeroast::StandaloneController stopped(config);
  stopped.boot(0U, frame(25.0F));
  EXPECT_EQ(stopped.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(stopped.start(0U));
  EXPECT_TRUE(stopped.stop(100U));
  EXPECT_NEAR(stopped.snapshot().fanDemandPercent, 73.0F, 0.001F);

  coffeeroast::StandaloneController faulted(config);
  faulted.boot(0U, frame(25.0F));
  faulted.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
  EXPECT_EQ(faulted.snapshot().state, coffeeroast::RoastState::Fault);
  EXPECT_NEAR(faulted.snapshot().fanDemandPercent, 73.0F, 0.001F);

  coffeeroast::StandaloneController interrupted(config);
  interrupted.boot(0U, frame(25.0F));
  interrupted.markInterrupted();
  EXPECT_EQ(interrupted.snapshot().state, coffeeroast::RoastState::Interrupted);
  EXPECT_NEAR(interrupted.snapshot().fanDemandPercent, 73.0F, 0.001F);
}

void testHotBootNeverResumesHeating() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(1234, frame(120.0F));
  const auto output = controller.snapshot();
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_FALSE(output.heaterOn);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
}

void testInterruptedBootNeverAuthorizesHeat() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_EQ(controller.recipeRevision(), validRecipe().revision);
  EXPECT_EQ(controller.recipePointCount(), validRecipe().pointCount);
  EXPECT_EQ(controller.activeRecipeDurationMs(), 3000U);
  controller.markInterrupted();
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Interrupted);
  EXPECT_FALSE(controller.snapshot().heaterOn);
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 30.0F, 0.001F);
  EXPECT_FALSE(controller.start(100U));
  auto output = controller.tick(200U, frame(100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Interrupted);
  EXPECT_FALSE(output.heaterOn);
  output = controller.tick(300U, frame(59.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Interrupted);
  output = controller.tick(10300U, frame(59.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Completed);
  EXPECT_TRUE(controller.acknowledgeCompleted());
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Ready);

  coffeeroast::StandaloneController faulted(configuredMachine());
  faulted.boot(0, coffeeroast::SensorFrame{0.0F, false, 0.0F, false, 0U});
  faulted.markInterrupted();
  EXPECT_EQ(faulted.snapshot().state, coffeeroast::RoastState::Fault);
}

void testHotBootRestoresRecipeWithoutLeavingCooling() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(120.0F));
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Cooling);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.hasRecipe());
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Cooling);
  EXPECT_FALSE(controller.snapshot().heaterOn);
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 30.0F, 0.001F);
  EXPECT_EQ(controller.tick(1000, frame(59.0F)).state, coffeeroast::RoastState::Cooling);
  EXPECT_EQ(controller.tick(11000, frame(59.0F)).state,
            coffeeroast::RoastState::Completed);
  EXPECT_TRUE(controller.acknowledgeCompleted());
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Ready);
}

void testCoolingRejectsTransientLowAndReadyReentersWhenHot() {
  coffeeroast::ControllerConfig config = configuredMachine();
  config.coolingCompleteStableMs = 1000U;
  coffeeroast::StandaloneController controller(config);
  // Qualified cooling remains the hot-boot recovery policy, not post-roast.
  controller.boot(0U, frame(150.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);

  auto output = controller.tick(200U, frame(0.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
  output = controller.tick(700U, frame(150.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = controller.tick(800U, frame(59.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = controller.tick(1799U, frame(59.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  output = controller.tick(1800U, frame(59.0F, 100.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Completed);
  EXPECT_TRUE(controller.acknowledgeCompleted());
  output = controller.tick(1900U, frame(120.0F, 0.0F));
  EXPECT_EQ(output.state, coffeeroast::RoastState::Cooling);
  EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
}

void testMinimumHeatingFanCanOnlyChangeWhileQuiescent() {
  coffeeroast::StandaloneController controller(escConfig());
  controller.boot(0U, frame(25.0F));
  auto recipe = validRecipe();
  recipe.points[0].fanPercent = 50.0F;
  EXPECT_EQ(controller.loadRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.setMinimumHeatingFanPercent(90.0F));
  EXPECT_TRUE(controller.start(0U));
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 30.0F, 0.001F);
  EXPECT_FALSE(controller.setMinimumHeatingFanPercent(85.0F));
  EXPECT_FALSE(controller.setMinimumHeatingFanPercent(4.9F));
}

void testRecipeFanIsFactorOfBatchBaseWithIndependentSafetyFloor() {
  auto config = escConfig();
  config.minimumHeatingFanPercent = 50.0F;
  auto recipe = validRecipe();
  recipe.points[0].fanPercent = 78.0F;  // Stored percent == factor 0.78.
  recipe.points[1].fanPercent = 60.0F;  // Stored percent == factor 0.60.

  coffeeroast::StandaloneController fullBase(config);
  fullBase.boot(0U, frame(25.0F));
  EXPECT_EQ(fullBase.loadRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_TRUE(fullBase.setBatchBaseFanPercent(100.0F));
  EXPECT_TRUE(fullBase.start(0U));
  EXPECT_NEAR(fullBase.snapshot().fanDemandPercent, 78.0F, 0.001F);
  EXPECT_TRUE(fullBase.setBatchBaseFanPercent(80.0F));
  EXPECT_NEAR(fullBase.snapshot().fanDemandPercent, 62.4F, 0.001F);

  coffeeroast::StandaloneController reducedBase(config);
  reducedBase.boot(0U, frame(25.0F));
  EXPECT_EQ(reducedBase.loadRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_TRUE(reducedBase.setBatchBaseFanPercent(80.0F));
  EXPECT_TRUE(reducedBase.start(0U));
  EXPECT_NEAR(reducedBase.snapshot().fanDemandPercent, 62.4F, 0.001F);
  (void)reducedBase.tick(0U, frame(25.0F, 80.0F));
  (void)reducedBase.tick(500U, frame(25.0F, 80.0F));
  const auto later = reducedBase.tick(1500U, frame(25.0F, 80.0F));
  EXPECT_NEAR(later.fanDemandPercent, 50.0F, 0.001F);

  coffeeroast::StandaloneController invalidBase(config);
  invalidBase.boot(0U, frame(25.0F));
  EXPECT_TRUE(invalidBase.setBatchBaseFanPercent(5.0F));
  EXPECT_FALSE(invalidBase.setBatchBaseFanPercent(4.9F));
  EXPECT_FALSE(invalidBase.setBatchBaseFanPercent(101.0F));
}

void testConfigurableMinimumAndFallbackFanSpeeds() {
  auto config = escConfig();
  config.minimumHeatingFanPercent = 5.0F;
  config.fallbackFanPercent = 37.0F;
  coffeeroast::StandaloneController controller(config);
  controller.boot(0U, frame(25.0F));
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 0.0F, 0.001F);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  auto recipe = validRecipe();
  recipe.points[0].fanPercent = 1.0F;
  recipe.points[1].fanPercent = 1.0F;
  EXPECT_EQ(controller.loadRecipe(recipe), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.setFanSpeedSettings(5.0F, 37.0F));
  EXPECT_TRUE(controller.start(0U));
  EXPECT_NEAR(controller.snapshot().fanDemandPercent, 5.0F, 0.001F);
  EXPECT_FALSE(controller.setFanSpeedSettings(6.0F, 38.0F));

  coffeeroast::StandaloneController fallback(config);
  fallback.boot(0U, frame(25.0F));
  EXPECT_TRUE(fallback.start(0U) == false);
  EXPECT_FALSE(fallback.setFanSpeedSettings(4.9F, 37.0F));
  EXPECT_FALSE(fallback.setFanSpeedSettings(5.0F, 100.1F));
}

void testDefaultFanSettingsUseThirtyPercentAbsoluteCeiling() {
  const coffeeroast::ControllerConfig config = configuredMachine();
  EXPECT_NEAR(config.batchBaseFanPercent, 30.0F, 0.001F);
  EXPECT_NEAR(config.minimumHeatingFanPercent, 5.0F, 0.001F);
  EXPECT_NEAR(config.fallbackFanPercent, 30.0F, 0.001F);
}

void testFaultResetRequiresCoolValidSensor() {
  coffeeroast::StandaloneController controller(configuredMachine());
  controller.boot(0, frame(25.0F));
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);
  EXPECT_TRUE(controller.start(0));
  coffeeroast::SensorFrame invalid{0.0F, false, 100.0F};
  controller.tick(100, invalid);
  EXPECT_FALSE(controller.resetFault(200, frame(100.0F)));
  EXPECT_FALSE(controller.resetFault(300, coffeeroast::SensorFrame{0.0F, false, 100.0F}));
  EXPECT_TRUE(controller.resetFault(400, frame(40.0F)));
  EXPECT_EQ(controller.snapshot().state, coffeeroast::RoastState::Ready);
  EXPECT_EQ(controller.snapshot().fault, coffeeroast::FaultCode::None);
}

void testDeterministicCommandAndSensorFuzzPreservesSafetyInvariants() {
  std::mt19937 random(0xC0FFEEU);
  std::uniform_real_distribution<float> temperature(-30.0F, 460.0F);
  std::uniform_real_distribution<float> fan(0.0F, 100.0F);
  std::uniform_int_distribution<int> action(0, 7);
  coffeeroast::StandaloneController controller(configuredMachine());
  std::uint32_t nowMs = 0U;
  auto currentFrame = frame(25.0F, 100.0F);
  controller.boot(nowMs, currentFrame);
  EXPECT_EQ(controller.loadRecipe(validRecipe()), coffeeroast::RecipeError::None);

  for (int iteration = 0; iteration < 20000; ++iteration) {
    nowMs += static_cast<std::uint32_t>(1 + (random() % 250U));
    currentFrame.temperatureC = temperature(random);
    currentFrame.temperatureValid = (random() % 20U) != 0U;
    currentFrame.fanAppliedPercent = fan(random);
    switch (action(random)) {
      case 0: (void)controller.start(nowMs); break;
      case 1: (void)controller.pause(nowMs); break;
      case 2: (void)controller.resume(nowMs, currentFrame); break;
      case 3: (void)controller.stop(nowMs); break;
      case 4: (void)controller.resetFault(nowMs, currentFrame); break;
      case 5: (void)controller.acknowledgeCompleted(); break;
      default: break;
    }
    const auto output = controller.tick(nowMs, currentFrame);
    EXPECT_TRUE(output.heaterDemandPercent >= 0.0F && output.heaterDemandPercent <= 100.0F);
    EXPECT_TRUE(output.fanDemandPercent >= 0.0F && output.fanDemandPercent <= 100.0F);
    if (output.state != coffeeroast::RoastState::Roasting) {
      EXPECT_FALSE(output.heaterOn);
    }
    if (output.fault != coffeeroast::FaultCode::None) {
      EXPECT_EQ(output.state, coffeeroast::RoastState::Fault);
      EXPECT_FALSE(output.heaterOn);
      EXPECT_NEAR(output.fanDemandPercent, 30.0F, 0.001F);
    }
    if (output.heaterOn) {
      EXPECT_EQ(output.state, coffeeroast::RoastState::Roasting);
      EXPECT_EQ(output.fault, coffeeroast::FaultCode::None);
      EXPECT_TRUE(currentFrame.temperatureValid);
      EXPECT_TRUE(currentFrame.fanAppliedPercent >= 5.0F);
      EXPECT_TRUE(output.heaterDemandPercent > 0.0F);
    }
  }
}

}  // namespace

void testPostRoastCoolingRule() {
  using namespace coffeeroast;
  for (const std::uint32_t start : {100U, 0xFFFF0000U}) {
    StandaloneController c(configuredMachine());
    SensorFrame s{}; s.temperatureValid = true; s.temperatureC = 25.0F;
    c.boot(start, s);
    EXPECT_EQ(c.loadRecipe(validRecipe()), RecipeError::None);
    EXPECT_TRUE(c.stop(start));
    s.temperatureC = 80.0F;
    EXPECT_EQ(c.tick(start + 179999U, s).state, RoastState::Cooling);
    const auto done = c.tick(start + 180000U, s);
    EXPECT_EQ(done.state, RoastState::Completed);
    EXPECT_FALSE(done.heaterOn);
    EXPECT_EQ(done.fanDemandPercent, 0.0F);
    EXPECT_TRUE(c.acknowledgeCompleted());
    EXPECT_EQ(c.tick(start + 180100U, s).state, RoastState::Ready);
    EXPECT_EQ(c.tick(start + 300000U, s).fanDemandPercent, 0.0F);
    EXPECT_TRUE(c.stop(start + 300100U));
    EXPECT_EQ(c.tick(start + 300200U, s).state, RoastState::Cooling);
    s.temperatureC = 30.01F;
    EXPECT_EQ(c.tick(start + 300300U, s).state, RoastState::Cooling);
    s.temperatureC = 30.0F;
    EXPECT_EQ(c.tick(start + 300400U, s).state, RoastState::Completed);
  }
  // Recipe completion and both pause-timeout paths start their own deadline.
  for (int mode = 0; mode < 3; ++mode) {
    ControllerConfig cfg = configuredMachine(); cfg.maximumPauseMs = 1000U;
    StandaloneController c(cfg);
    c.boot(0U, frame(25.0F));
    EXPECT_EQ(c.loadRecipe(validRecipe()), RecipeError::None);
    EXPECT_TRUE(c.start(0U));
    c.tick(0U, frame(25.0F)); c.tick(500U, frame(25.0F));
    std::uint32_t end = 500U + recipeDurationMs(validRecipe());
    if (mode != 0) {
      EXPECT_TRUE(c.pause(600U)); end = 1601U;
      if (mode == 1) EXPECT_FALSE(c.resume(end, frame(80.0F)));
      else c.tick(end, frame(80.0F));
    } else c.tick(end, frame(80.0F));
    EXPECT_EQ(c.snapshot().state, RoastState::Cooling);
    EXPECT_FALSE(c.stop(end + 100U)); // repeated stop must not extend cooldown
    EXPECT_EQ(c.tick(end + 179999U, frame(80.0F)).state, RoastState::Cooling);
    EXPECT_EQ(c.tick(end + 180000U, frame(80.0F)).state, RoastState::Completed);
    const auto clock = c.snapshot().processElapsedMs;
    EXPECT_TRUE(c.acknowledgeCompleted());
    EXPECT_EQ(c.tick(end + 200000U, frame(80.0F)).processElapsedMs, clock);
    EXPECT_EQ(c.loadRecipe(validRecipe()), RecipeError::None);
    EXPECT_EQ(c.tick(end + 200001U, frame(80.0F)).state, RoastState::Ready);
  }
  for (int failure = 0; failure < 2; ++failure) {
    StandaloneController c(configuredMachine()); c.boot(0U, frame(25.0F));
    EXPECT_EQ(c.loadRecipe(validRecipe()), RecipeError::None);
    EXPECT_TRUE(c.stop(10U));
    auto bad = frame(failure == 0 ? 30.0F : 260.0F);
    if (failure == 0) bad.temperatureAgeMs = 2000U;
    const auto out = c.tick(180010U, bad);
    EXPECT_EQ(out.state, RoastState::Fault);
    EXPECT_FALSE(out.heaterOn);
    EXPECT_TRUE(out.fanDemandPercent > 0.0F);
  }
  StandaloneController hot(configuredMachine());
  SensorFrame s{}; s.temperatureValid = true; s.temperatureC = 80.0F;
  hot.boot(0U, s);
  EXPECT_EQ(hot.tick(180001U, s).state, RoastState::Cooling);
  hot.markInterrupted();
  EXPECT_EQ(hot.tick(360001U, s).state, RoastState::Interrupted);
  StandaloneController fault(configuredMachine());
  s.temperatureC = 25.0F; fault.boot(0U, s);
  EXPECT_EQ(fault.loadRecipe(validRecipe()), RecipeError::None);
  EXPECT_TRUE(fault.stop(10U));
  s.temperatureValid = false;
  EXPECT_EQ(fault.tick(180010U, s).state, RoastState::Fault);
  EXPECT_FALSE(fault.snapshot().heaterOn);
}

int main() {
  testPostRoastCoolingRule();
  testBoundedLineBufferRejectsOverflowWithoutAcceptingTail();
  testCommandParserConsumesCompleteBoundedGrammar();
  testRecipeValidationAndInterpolation();
  testRecipeRecordRoundTripRejectsCorruption();
  testWifiCredentialRecordRoundTripRejectsCorruption();
  testPercentEncodedWifiSsidIsBoundedAndFailClosed();
  testActiveRunRecordRoundTripRejectsCorruption();
  testAutoEnrollSecretRecordRoundTripRejectsCorruption();
  testConstantTimeHashComparison();
  testPairingClientRegistryAndRecord();
  testControlLeaseAndRequestIdempotency();
  testRoastLogFrameCodecAndJournalRecovery();
  testControlEndMarkerPreservesLastActiveSnapshotAndLegacyFrames();
  testControlEndQueueReserveAndTransitionBoundaries();
  testAppliedControlMetadataRoundTripAndJournalProvenance();
  testTelemetryHistoryIsBoundedAndChronological();
  testPidIsBoundedAndRejectsInvalidMeasurement();
  testProfileThermalControllerCombinesFeedForwardFanAndFilteredRoR();
  testProfileThermalControllerTargetTemperatureCompensationIsBounded();
  testHeaterWindowUsesSlowTimeProportioning();
  testHeaterWindowSurvivesMillisWrap();
  testHeaterWindowLatchesPowerForWholeWindow();
  testFastHeaterWindowPreservesSmallDemand();
  testFastHeaterWindowWithSchedulingJitter();
  testControllerBootAndStartSequence();
  testPauseFreezesRecipeTimeAndResumeIsBumpless();
  testSensorFaultImmediatelyLatchesSafeOutputs();
  testOvertemperatureFaults();
  testExternalControlLoopFaultLatchesSafeOutputs();
  testFanDropInhibitsHeatThenFaults();
  testPreheatFanTimeoutFaultsWithoutEverHeating();
  testOutOfRangeFanSignalCannotAuthorizeHeating();
  testExplicitlyValidatedEscCommandAuthorizesHeatingWithoutFeedback();
  testDefaultPwmModeRejectsHeatingWithoutFeedback();
  testExplicitlyValidatedPwmModeAuthorizesHeatingWithoutFeedback();
  testSustainedFanLossFaultsEvenAtZeroHeatDemand();
  testStaleTemperatureFaultsImmediately();
  testPauseTimeoutEntersCooling();
  testStopAndRecipeEndAlwaysCool();
  testNormalCoolingFanSettingIsIndependentAndBounded();
  testCoolingFaultAndInterruptedUseConfiguredBatchStartFan();
  testHotBootNeverResumesHeating();
  testInterruptedBootNeverAuthorizesHeat();
  testHotBootRestoresRecipeWithoutLeavingCooling();
  testCoolingRejectsTransientLowAndReadyReentersWhenHot();
  testMinimumHeatingFanCanOnlyChangeWhileQuiescent();
  testRecipeFanIsFactorOfBatchBaseWithIndependentSafetyFloor();
  testConfigurableMinimumAndFallbackFanSpeeds();
  testDefaultFanSettingsUseThirtyPercentAbsoluteCeiling();
  testFaultResetRequiresCoolValidSensor();
  testDeterministicCommandAndSensorFuzzPreservesSafetyInvariants();
  if (failures != 0) {
    std::cerr << failures << " test assertion(s) failed\n";
    return 1;
  }
  std::cout << "All CoffeeRoast standalone core tests passed\n";
  return 0;
}
