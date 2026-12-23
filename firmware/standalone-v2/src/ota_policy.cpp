#include "coffeeroast/ota_policy.hpp"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace coffeeroast {
namespace {

struct ParsedVersion {
  std::uint32_t components[3]{0U, 0U, 0U};
  const char* prerelease{nullptr};
  bool valid{false};
};

bool boundedTerminated(const char* value, std::size_t capacity) {
  return value != nullptr && capacity > 1U && value[0] != '\0' &&
         strnlen(value, capacity) < capacity;
}

bool validPrerelease(const char* value) {
  if (value == nullptr || value[0] == '\0') return false;
  for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(value);
       *cursor != '\0'; ++cursor) {
    if (!std::isalnum(*cursor) && *cursor != '-' && *cursor != '.') return false;
  }
  return true;
}

ParsedVersion parseVersion(const char* value) {
  ParsedVersion parsed{};
  if (!boundedTerminated(value, kOtaVersionCapacity)) return parsed;
  const std::size_t length = std::strlen(value);
  std::size_t position = 0U;
  std::size_t component = 0U;
  while (component < 3U) {
    if (position >= length || value[position] < '0' || value[position] > '9') return parsed;
    std::uint32_t number = 0U;
    while (position < length && value[position] >= '0' && value[position] <= '9') {
      const std::uint32_t digit = static_cast<std::uint32_t>(value[position] - '0');
      if (number > 100'000U) return parsed;
      number = number * 10U + digit;
      ++position;
    }
    parsed.components[component++] = number;
    if (position == length) {
      parsed.valid = true;
      return parsed;
    }
    if (value[position] == '-') {
      parsed.prerelease = value + position + 1U;
      parsed.valid = validPrerelease(parsed.prerelease);
      return parsed;
    }
    if (value[position] != '.' || component >= 3U) return parsed;
    ++position;
  }
  return parsed;
}

bool safeOtaState(RoastState state) {
  return state == RoastState::Idle || state == RoastState::Ready ||
         state == RoastState::Completed;
}

bool hasNonZeroDigest(const std::array<std::uint8_t, kOtaSha256Size>& digest) {
  for (const std::uint8_t value : digest) {
    if (value != 0U) return true;
  }
  return false;
}

}  // namespace

int compareSemanticVersions(const char* left, const char* right) {
  const ParsedVersion parsedLeft = parseVersion(left);
  const ParsedVersion parsedRight = parseVersion(right);
  if (!parsedLeft.valid || !parsedRight.valid) return kInvalidVersionComparison;
  for (std::size_t index = 0U; index < 3U; ++index) {
    if (parsedLeft.components[index] > parsedRight.components[index]) return 1;
    if (parsedLeft.components[index] < parsedRight.components[index]) return -1;
  }
  if (parsedLeft.prerelease == nullptr && parsedRight.prerelease != nullptr) return 1;
  if (parsedLeft.prerelease != nullptr && parsedRight.prerelease == nullptr) return -1;
  if (parsedLeft.prerelease == nullptr) return 0;
  const int ordering = std::strcmp(parsedLeft.prerelease, parsedRight.prerelease);
  return ordering > 0 ? 1 : (ordering < 0 ? -1 : 0);
}

bool canonicalizeOtaManifest(const OtaManifest& manifest, char* destination,
                             std::size_t capacity, std::size_t& written) {
  written = 0U;
  if (destination == nullptr || capacity == 0U ||
      !validControlIdentifier(manifest.hardwareId.data(), manifest.hardwareId.size()) ||
      !boundedTerminated(manifest.firmwareVersion.data(), manifest.firmwareVersion.size()) ||
      !hasNonZeroDigest(manifest.signedImageSha256)) {
    return false;
  }
  char digestHex[kOtaSha256Size * 2U + 1U]{};
  constexpr char kHex[] = "0123456789abcdef";
  for (std::size_t index = 0U; index < manifest.signedImageSha256.size(); ++index) {
    const std::uint8_t value = manifest.signedImageSha256[index];
    digestHex[index * 2U] = kHex[value >> 4U];
    digestHex[index * 2U + 1U] = kHex[value & 0x0FU];
  }
  const int count = std::snprintf(
      destination, capacity,
      "CR-OTA-MANIFEST/%u\nhardware=%s\nversion=%s\nprotocol=%u\nsize=%u\nsha256=%s\n",
      static_cast<unsigned>(manifest.schemaVersion), manifest.hardwareId.data(),
      manifest.firmwareVersion.data(), static_cast<unsigned>(manifest.protocolVersion),
      static_cast<unsigned>(manifest.signedImageSize), digestHex);
  if (count < 0 || static_cast<std::size_t>(count) >= capacity) {
    destination[0] = '\0';
    return false;
  }
  written = static_cast<std::size_t>(count);
  return true;
}

OtaPolicyError validateOtaRequest(const OtaManifest& manifest,
                                  const OtaRuntimeContext& context) {
  if (manifest.schemaVersion != 1U ||
      !validControlIdentifier(manifest.hardwareId.data(), manifest.hardwareId.size()) ||
      !validControlIdentifier(context.hardwareId.data(), context.hardwareId.size()) ||
      !boundedTerminated(manifest.firmwareVersion.data(), manifest.firmwareVersion.size()) ||
      !boundedTerminated(context.currentFirmwareVersion.data(),
                         context.currentFirmwareVersion.size()) ||
      manifest.protocolVersion == 0U || context.currentProtocolVersion == 0U ||
      manifest.signedImageSize <= manifest.signatureSize || context.appSlotSize == 0U ||
      !hasNonZeroDigest(manifest.signedImageSha256)) {
    return OtaPolicyError::InvalidManifest;
  }
  if (manifest.signatureSize != kOtaPaddedSignatureSize) {
    return OtaPolicyError::SignatureLayoutInvalid;
  }
  if (std::strcmp(manifest.hardwareId.data(), context.hardwareId.data()) != 0) {
    return OtaPolicyError::HardwareMismatch;
  }
  const int versionComparison = compareSemanticVersions(manifest.firmwareVersion.data(),
                                                        context.currentFirmwareVersion.data());
  if (versionComparison == kInvalidVersionComparison) return OtaPolicyError::InvalidManifest;
  if (versionComparison <= 0) return OtaPolicyError::VersionNotNewer;
  if (manifest.protocolVersion < context.currentProtocolVersion) {
    return OtaPolicyError::ProtocolDowngrade;
  }
  if (manifest.signedImageSize > context.appSlotSize) {
    return OtaPolicyError::ImageTooLarge;
  }
  if (!safeOtaState(context.controllerState) || context.activeRunContext ||
      context.logCriticalPending || context.calibrationActive) {
    return OtaPolicyError::ControllerBusy;
  }
  if (!context.rollbackEnabled) return OtaPolicyError::RollbackUnavailable;
  return OtaPolicyError::None;
}

const char* otaPolicyErrorName(OtaPolicyError error) {
  switch (error) {
    case OtaPolicyError::None: return "NONE";
    case OtaPolicyError::InvalidManifest: return "INVALID_MANIFEST";
    case OtaPolicyError::HardwareMismatch: return "HARDWARE_MISMATCH";
    case OtaPolicyError::VersionNotNewer: return "VERSION_NOT_NEWER";
    case OtaPolicyError::ProtocolDowngrade: return "PROTOCOL_DOWNGRADE";
    case OtaPolicyError::SignatureLayoutInvalid: return "SIGNATURE_LAYOUT_INVALID";
    case OtaPolicyError::ImageTooLarge: return "IMAGE_TOO_LARGE";
    case OtaPolicyError::ControllerBusy: return "CONTROLLER_BUSY";
    case OtaPolicyError::RollbackUnavailable: return "ROLLBACK_UNAVAILABLE";
  }
  return "UNKNOWN";
}

}  // namespace coffeeroast
