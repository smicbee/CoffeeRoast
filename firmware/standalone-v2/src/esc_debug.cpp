#include "coffeeroast/esc_debug.hpp"

#include <algorithm>

namespace coffeeroast {

EscProbeResult parseEscArmBootResponse(const std::uint8_t* bytes,
                                       std::size_t length) {
  EscProbeResult result{};
  if (bytes == nullptr || length == 0U) return result;
  result.responseLength = std::min(length, kEscBootResponseCapacity);
  std::copy_n(bytes, result.responseLength, result.response.begin());
  if (length < 9U || bytes[0] != '4' || bytes[1] != '7' ||
      bytes[2] != '1' || bytes[3] != 'c' || bytes[8] != 0x30U) {
    result.status = EscProbeStatus::UnsupportedResponse;
    return result;
  }
  result.status = EscProbeStatus::ArmBootloader;
  result.signature = {bytes[4], bytes[5]};
  result.bootVersion = bytes[6];
  result.bootPages = bytes[7];
  return result;
}

const char* escProbeStatusName(EscProbeStatus status) {
  switch (status) {
    case EscProbeStatus::NoResponse:
      return "NO_RESPONSE";
    case EscProbeStatus::UnsupportedResponse:
      return "UNSUPPORTED_RESPONSE";
    case EscProbeStatus::ArmBootloader:
      return "ARM_BOOTLOADER";
  }
  return "UNKNOWN";
}

}  // namespace coffeeroast