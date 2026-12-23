#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {
// Separate from every recipe/calibration record. Empty is deliberately locked.
struct FanLimit {
  std::uint16_t centipercent{0U};
  std::uint32_t revision{0U};
};
struct NormalCoolingFan {
  std::uint16_t centipercent{0U};
  std::uint32_t revision{0U};
};
constexpr std::size_t kFanLimitRecordSize = 16U;
constexpr std::size_t kNormalCoolingFanRecordSize = 16U;
using NormalCoolingFanRecord = std::array<std::uint8_t, kNormalCoolingFanRecordSize>;
using FanLimitRecord = std::array<std::uint8_t, kFanLimitRecordSize>;
bool validFanLimit(const FanLimit& limit);
float fanLimitPercent(const FanLimit& limit);
bool validNormalCoolingFan(const NormalCoolingFan& fan);
float normalCoolingFanPercent(const NormalCoolingFan& fan);
bool encodeNormalCoolingFanRecord(const NormalCoolingFan& fan, NormalCoolingFanRecord& record);
bool decodeNormalCoolingFanRecord(const std::uint8_t* data, std::size_t size, NormalCoolingFan& fan);
bool encodeFanLimitRecord(const FanLimit& limit, FanLimitRecord& record);
bool decodeFanLimitRecord(const std::uint8_t* data, std::size_t size, FanLimit& limit);
float clampFanOutput(float requestedPercent, float ceilingPercent);
std::uint8_t fanPwmDuty(float requestedPercent, const FanLimit& limit);
std::uint32_t fanEscDuty(float requestedPercent, const FanLimit& limit,
                         std::uint32_t minPulseUs, std::uint32_t maxPulseUs,
                         std::uint32_t periodUs, std::uint32_t maxDuty);
// True when the applied fan value reaches the configured minimum within the 8-bit
// PWM resolution: fanPwmDuty() rounds down, so 50 % is applied as 127/255 = 49.8 %.
// One PWM step below that still fails.
bool fanAppliedMeetsMinimum(float appliedPercent, float minimumPercent);
}  // namespace coffeeroast
