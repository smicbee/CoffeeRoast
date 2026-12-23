#include "coffeeroast/ota_policy.hpp"

#include <cstring>
#include <iostream>

namespace {

int failures = 0;
constexpr const char* kHardwareId = "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8";
#define EXPECT_TRUE(value) do { if (!(value)) { std::cerr << __FILE__ << ':' << __LINE__ \
  << " EXPECT_TRUE(" #value ") failed\n"; ++failures; } } while (false)
#define EXPECT_EQ(actual, expected) do { const auto actual_value = (actual); const auto expected_value = (expected); \
  if (!(actual_value == expected_value)) { std::cerr << __FILE__ << ':' << __LINE__ \
  << " EXPECT_EQ(" #actual ", " #expected ") failed\n"; ++failures; } } while (false)

coffeeroast::OtaManifest validManifest() {
  coffeeroast::OtaManifest manifest{};
  manifest.schemaVersion = 1U;
  std::strncpy(manifest.hardwareId.data(), kHardwareId, manifest.hardwareId.size() - 1U);
  std::strncpy(manifest.firmwareVersion.data(), "2.1.0", manifest.firmwareVersion.size() - 1U);
  manifest.protocolVersion = 4U;
  manifest.signedImageSize = 1'200'000U;
  manifest.signatureSize = 512U;
  for (std::size_t index = 0U; index < manifest.signedImageSha256.size(); ++index) {
    manifest.signedImageSha256[index] = static_cast<std::uint8_t>(index);
  }
  return manifest;
}

coffeeroast::OtaRuntimeContext safeContext() {
  coffeeroast::OtaRuntimeContext context{};
  std::strncpy(context.hardwareId.data(), kHardwareId, context.hardwareId.size() - 1U);
  std::strncpy(context.currentFirmwareVersion.data(), "2.0.0", context.currentFirmwareVersion.size() - 1U);
  context.currentProtocolVersion = 4U;
  context.appSlotSize = 0x330000U;
  context.controllerState = coffeeroast::RoastState::Idle;
  context.rollbackEnabled = true;
  return context;
}

void testSemanticVersionComparison() {
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("2.1.0", "2.0.9") > 0);
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("2.0.0", "2.0.0") == 0);
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("1.9.9", "2.0.0") < 0);
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("2.0", "2.0.0") == 0);
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("2.0.0-rc1", "2.0.0") < 0);
  EXPECT_TRUE(coffeeroast::compareSemanticVersions("garbage", "2.0.0") ==
              coffeeroast::kInvalidVersionComparison);
}

void testCanonicalManifestBindsMetadataAndImageDigest() {
  const auto manifest = validManifest();
  char canonical[coffeeroast::kOtaCanonicalManifestCapacity]{};
  std::size_t written = 0U;
  EXPECT_TRUE(coffeeroast::canonicalizeOtaManifest(
      manifest, canonical, sizeof(canonical), written));
  const char* expected =
      "CR-OTA-MANIFEST/1\n"
      "hardware=CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8\n"
      "version=2.1.0\n"
      "protocol=4\n"
      "size=1200000\n"
      "sha256=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n";
  EXPECT_TRUE(std::strcmp(canonical, expected) == 0);
  EXPECT_EQ(written, std::strlen(expected));
}

void testPolicyAcceptsOnlySafeSignedUpgrade() {
  auto manifest = validManifest();
  auto context = safeContext();
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context), coffeeroast::OtaPolicyError::None);

  manifest.hardwareId[0] = 'x';
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::HardwareMismatch);
  manifest = validManifest();
  std::strncpy(manifest.firmwareVersion.data(), "2.0.0", manifest.firmwareVersion.size() - 1U);
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::VersionNotNewer);
  manifest = validManifest();
  manifest.signatureSize = 64U;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::SignatureLayoutInvalid);
  manifest = validManifest();
  manifest.signedImageSize = context.appSlotSize + 1U;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ImageTooLarge);
}

void testPolicyRejectsBusyOrNonRollbackRuntime() {
  const auto manifest = validManifest();
  auto context = safeContext();
  context.controllerState = coffeeroast::RoastState::Roasting;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ControllerBusy);
  context = safeContext();
  context.activeRunContext = true;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ControllerBusy);
  context = safeContext();
  context.logCriticalPending = true;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ControllerBusy);
  context = safeContext();
  context.calibrationActive = true;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ControllerBusy);
  context = safeContext();
  context.rollbackEnabled = false;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::RollbackUnavailable);
}

void testPolicyRejectsProtocolDowngradeAndMalformedFields() {
  auto manifest = validManifest();
  auto context = safeContext();
  manifest.protocolVersion = static_cast<std::uint16_t>(context.currentProtocolVersion - 1U);
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::ProtocolDowngrade);
  manifest = validManifest();
  manifest.hardwareId.fill('x');
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::InvalidManifest);
  manifest = validManifest();
  manifest.signedImageSize = 512U;
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::InvalidManifest);
  manifest = validManifest();
  manifest.signedImageSha256.fill(0U);
  EXPECT_EQ(coffeeroast::validateOtaRequest(manifest, context),
            coffeeroast::OtaPolicyError::InvalidManifest);
}

}  // namespace

int main() {
  testSemanticVersionComparison();
  testCanonicalManifestBindsMetadataAndImageDigest();
  testPolicyAcceptsOnlySafeSignedUpgrade();
  testPolicyRejectsBusyOrNonRollbackRuntime();
  testPolicyRejectsProtocolDowngradeAndMalformedFields();
  if (failures != 0) {
    std::cerr << failures << " OTA policy assertion(s) failed\n";
    return 1;
  }
  std::cout << "CoffeeRoast OTA policy tests passed\n";
  return 0;
}
