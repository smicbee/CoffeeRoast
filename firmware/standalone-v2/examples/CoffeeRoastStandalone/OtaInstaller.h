#pragma once

#include <Arduino.h>
#include <SHA2Builder.h>
#include <Update.h>
#include <Updater_Signing.h>

#include "coffeeroast/ota_policy.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

enum class OtaInstallError : std::uint8_t {
  None,
  Busy,
  InvalidManifestSignature,
  UpdaterRejected,
  SizeMismatch,
  ImageDigestMismatch,
  ImageSignatureInvalid,
  Aborted,
};

struct OtaInstallStatus {
  bool active{false};
  bool complete{false};
  std::uint32_t expectedBytes{0U};
  std::uint32_t writtenBytes{0U};
  OtaInstallError error{OtaInstallError::None};
};

class OtaInstaller {
 public:
  OtaInstaller();

  bool initializeVerifier();
  bool verifyManifestSignature(const coffeeroast::OtaManifest& manifest,
                               const std::uint8_t* signature,
                               std::size_t signatureLength);
  int manifestVerifyResult() const { return manifestVerifyResult_; }
  bool begin(const coffeeroast::OtaManifest& manifest);
  bool write(std::uint8_t* data, std::size_t length);
  bool finish();
  void abort();
  OtaInstallStatus status() const;

 private:
  bool ensureVerifier();
  void fail(OtaInstallError error);
  void resetForBegin(const coffeeroast::OtaManifest& manifest);

  std::unique_ptr<UpdaterECDSAVerifier> imageVerifier_{};
  int manifestVerifyResult_{0};
  SHA256Builder imageHash_{};
  coffeeroast::OtaManifest manifest_{};
  OtaInstallStatus status_{};
};

const char* otaInstallErrorName(OtaInstallError error);
