#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::size_t kEscBootResponseCapacity = 24U;

enum class EscProbeStatus : std::uint8_t {
  NoResponse,
  UnsupportedResponse,
  ArmBootloader,
};

struct EscProbeResult {
  EscProbeStatus status{EscProbeStatus::NoResponse};
  std::array<std::uint8_t, 2> signature{};
  std::uint8_t bootVersion{0U};
  std::uint8_t bootPages{0U};
  std::array<std::uint8_t, kEscBootResponseCapacity> response{};
  std::size_t responseLength{0U};
};

EscProbeResult parseEscArmBootResponse(const std::uint8_t* bytes,
                                       std::size_t length);
const char* escProbeStatusName(EscProbeStatus status);

}  // namespace coffeeroast