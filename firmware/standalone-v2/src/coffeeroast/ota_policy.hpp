#pragma once

#include "coffeeroast/core.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::size_t kOtaHardwareIdCapacity = 64U;
constexpr std::size_t kOtaVersionCapacity = 24U;
constexpr std::size_t kOtaSha256Size = 32U;
constexpr std::size_t kOtaCanonicalManifestCapacity = 256U;
constexpr int kInvalidVersionComparison = 2;
constexpr std::uint32_t kOtaPaddedSignatureSize = 512U;

struct OtaManifest {
  std::uint16_t schemaVersion{1U};
  std::array<char, kOtaHardwareIdCapacity> hardwareId{};
  std::array<char, kOtaVersionCapacity> firmwareVersion{};
  std::uint16_t protocolVersion{0U};
  std::uint32_t signedImageSize{0U};
  std::uint32_t signatureSize{kOtaPaddedSignatureSize};
  std::array<std::uint8_t, kOtaSha256Size> signedImageSha256{};
};

struct OtaRuntimeContext {
  std::array<char, kOtaHardwareIdCapacity> hardwareId{};
  std::array<char, kOtaVersionCapacity> currentFirmwareVersion{};
  std::uint16_t currentProtocolVersion{0U};
  std::uint32_t appSlotSize{0U};
  RoastState controllerState{RoastState::Idle};
  bool activeRunContext{false};
  bool logCriticalPending{false};
  bool calibrationActive{false};
  bool rollbackEnabled{false};
};

enum class OtaPolicyError : std::uint8_t {
  None,
  InvalidManifest,
  HardwareMismatch,
  VersionNotNewer,
  ProtocolDowngrade,
  SignatureLayoutInvalid,
  ImageTooLarge,
  ControllerBusy,
  RollbackUnavailable,
};

int compareSemanticVersions(const char* left, const char* right);
bool canonicalizeOtaManifest(const OtaManifest& manifest, char* destination,
                             std::size_t capacity, std::size_t& written);
OtaPolicyError validateOtaRequest(const OtaManifest& manifest,
                                  const OtaRuntimeContext& context);
const char* otaPolicyErrorName(OtaPolicyError error);

}  // namespace coffeeroast
