#include "OtaInstaller.h"

#include "OtaPublicKey.h"

#include <cstring>

#include <mbedtls/bignum.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

namespace {

bool constantTimeEqual(const std::uint8_t* left, const std::uint8_t* right,
                       std::size_t length) {
  if (left == nullptr || right == nullptr) return false;
  std::uint8_t difference = 0U;
  for (std::size_t index = 0U; index < length; ++index) {
    difference = static_cast<std::uint8_t>(difference | (left[index] ^ right[index]));
  }
  return difference == 0U;
}

}  // namespace

OtaInstaller::OtaInstaller() = default;

bool OtaInstaller::ensureVerifier() {
  if (imageVerifier_ == nullptr) {
    imageVerifier_ = std::make_unique<UpdaterECDSAVerifier>(
        COFFEEROAST_OTA_PUBLIC_KEY, COFFEEROAST_OTA_PUBLIC_KEY_LEN, HASH_SHA256);
  }
  return imageVerifier_ != nullptr;
}

bool OtaInstaller::initializeVerifier() {
  return ensureVerifier();
}

bool OtaInstaller::verifyManifestSignature(const coffeeroast::OtaManifest& manifest,
                                           const std::uint8_t* signature,
                                           std::size_t signatureLength) {
  if (signature == nullptr || signatureLength < 8U || signatureLength > 80U) return false;
  char canonical[coffeeroast::kOtaCanonicalManifestCapacity]{};
  std::size_t canonicalLength = 0U;
  if (!coffeeroast::canonicalizeOtaManifest(
          manifest, canonical, sizeof(canonical), canonicalLength)) {
    return false;
  }
  std::array<std::uint8_t, 32> digest{};
  const int hashResult = mbedtls_sha256(
      reinterpret_cast<const unsigned char*>(canonical), canonicalLength,
      digest.data(), 0);
  if (hashResult != 0) {
    manifestVerifyResult_ = hashResult;
    return false;
  }

  mbedtls_pk_context verifier;
  mbedtls_pk_init(&verifier);
  int result = mbedtls_pk_parse_public_key(
      &verifier, COFFEEROAST_OTA_PUBLIC_KEY, COFFEEROAST_OTA_PUBLIC_KEY_LEN);
  if (result == 0) {
    result = mbedtls_pk_verify(&verifier, MBEDTLS_MD_SHA256, digest.data(),
                               digest.size(), signature, signatureLength);
  }
  mbedtls_pk_free(&verifier);
  manifestVerifyResult_ = result;
  return result == 0;
}

void OtaInstaller::resetForBegin(const coffeeroast::OtaManifest& manifest) {
  manifest_ = manifest;
  status_ = {};
  status_.active = true;
  status_.expectedBytes = manifest.signedImageSize;
  imageHash_.begin();
}

bool OtaInstaller::begin(const coffeeroast::OtaManifest& manifest) {
  if (status_.active || Update.isRunning()) {
    status_.error = OtaInstallError::Busy;
    return false;
  }
  resetForBegin(manifest);
  if (!ensureVerifier() || !Update.installSignature(imageVerifier_.get()) ||
      !Update.begin(manifest.signedImageSize, U_FLASH)) {
    fail(OtaInstallError::UpdaterRejected);
    return false;
  }
  return true;
}

bool OtaInstaller::write(std::uint8_t* data, std::size_t length) {
  if (!status_.active || data == nullptr || length == 0U) return false;
  const std::uint32_t remaining = status_.expectedBytes - status_.writtenBytes;
  if (length > remaining) {
    fail(OtaInstallError::SizeMismatch);
    return false;
  }
  imageHash_.add(data, length);
  const std::size_t written = Update.write(data, length);
  if (written != length) {
    fail(OtaInstallError::UpdaterRejected);
    return false;
  }
  status_.writtenBytes += static_cast<std::uint32_t>(written);
  return true;
}

bool OtaInstaller::finish() {
  if (!status_.active || status_.writtenBytes != status_.expectedBytes) {
    fail(OtaInstallError::SizeMismatch);
    return false;
  }
  std::array<std::uint8_t, coffeeroast::kOtaSha256Size> actualDigest{};
  imageHash_.calculate();
  imageHash_.getBytes(actualDigest.data());
  if (!constantTimeEqual(actualDigest.data(), manifest_.signedImageSha256.data(),
                         actualDigest.size())) {
    fail(OtaInstallError::ImageDigestMismatch);
    return false;
  }
  if (!Update.end(false) || !Update.isFinished()) {
    fail(OtaInstallError::ImageSignatureInvalid);
    return false;
  }
  status_.active = false;
  status_.complete = true;
  status_.error = OtaInstallError::None;
  return true;
}

void OtaInstaller::abort() {
  if (Update.isRunning()) Update.abort();
  status_.active = false;
  status_.complete = false;
  status_.error = OtaInstallError::Aborted;
}

void OtaInstaller::fail(OtaInstallError error) {
  if (Update.isRunning()) Update.abort();
  status_.active = false;
  status_.complete = false;
  status_.error = error;
}

OtaInstallStatus OtaInstaller::status() const { return status_; }

const char* otaInstallErrorName(OtaInstallError error) {
  switch (error) {
    case OtaInstallError::None: return "NONE";
    case OtaInstallError::Busy: return "BUSY";
    case OtaInstallError::InvalidManifestSignature: return "INVALID_MANIFEST_SIGNATURE";
    case OtaInstallError::UpdaterRejected: return "UPDATER_REJECTED";
    case OtaInstallError::SizeMismatch: return "SIZE_MISMATCH";
    case OtaInstallError::ImageDigestMismatch: return "IMAGE_DIGEST_MISMATCH";
    case OtaInstallError::ImageSignatureInvalid: return "IMAGE_SIGNATURE_INVALID";
    case OtaInstallError::Aborted: return "ABORTED";
  }
  return "UNKNOWN";
}
