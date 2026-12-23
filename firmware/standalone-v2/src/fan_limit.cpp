#include "coffeeroast/fan_limit.hpp"
#include <algorithm>
#include <cmath>

namespace coffeeroast {
namespace {
std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1U) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
  }
  return ~crc;
}
std::uint32_t u32(const std::uint8_t* bytes) {
  return static_cast<std::uint32_t>(bytes[0]) |
      (static_cast<std::uint32_t>(bytes[1]) << 8U) |
      (static_cast<std::uint32_t>(bytes[2]) << 16U) |
      (static_cast<std::uint32_t>(bytes[3]) << 24U);
}
void put32(std::uint8_t* bytes, std::uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(value >> (i * 8U));
}
}
bool validNormalCoolingFan(const NormalCoolingFan& fan) {
  return fan.revision != 0U && fan.centipercent >= 1000U && fan.centipercent <= 10000U;
}
float normalCoolingFanPercent(const NormalCoolingFan& fan) {
  return validNormalCoolingFan(fan) ? static_cast<float>(fan.centipercent) / 100.F : 0.F;
}
bool encodeNormalCoolingFanRecord(const NormalCoolingFan& fan, NormalCoolingFanRecord& record) {
  record.fill(0U);
  if (!validNormalCoolingFan(fan)) return false;
  record[0] = 'C'; record[1] = 'R'; record[2] = 'N'; record[3] = 'F'; record[4] = 1U;
  record[6] = static_cast<std::uint8_t>(fan.centipercent);
  record[7] = static_cast<std::uint8_t>(fan.centipercent >> 8U);
  put32(record.data() + 8U, fan.revision);
  put32(record.data() + 12U, crc32(record.data(), 12U));
  return true;
}
bool decodeNormalCoolingFanRecord(const std::uint8_t* data, std::size_t size, NormalCoolingFan& fan) {
  fan = {};
  if (!data || size != kNormalCoolingFanRecordSize || data[0] != 'C' || data[1] != 'R' ||
      data[2] != 'N' || data[3] != 'F' || data[4] != 1U || data[5] != 0U ||
      u32(data + 12U) != crc32(data, 12U)) return false;
  const NormalCoolingFan decoded{static_cast<std::uint16_t>(data[6] |
      (static_cast<std::uint16_t>(data[7]) << 8U)), u32(data + 8U)};
  if (!validNormalCoolingFan(decoded)) return false;
  fan = decoded;
  return true;
}
bool validFanLimit(const FanLimit& limit) {
  return limit.revision != 0U && limit.centipercent >= 500U && limit.centipercent <= 10000U;
}
float fanLimitPercent(const FanLimit& limit) {
  return validFanLimit(limit) ? static_cast<float>(limit.centipercent) / 100.F : 0.F;
}
bool encodeFanLimitRecord(const FanLimit& limit, FanLimitRecord& record) {
  record.fill(0U);
  if (!validFanLimit(limit)) return false;
  record[0] = 'C'; record[1] = 'R'; record[2] = 'F'; record[3] = 'L';
  record[4] = 1U; // byte 5 is canonical reserved zero
  record[6] = static_cast<std::uint8_t>(limit.centipercent);
  record[7] = static_cast<std::uint8_t>(limit.centipercent >> 8U);
  put32(record.data() + 8U, limit.revision);
  put32(record.data() + 12U, crc32(record.data(), 12U));
  return true;
}
bool decodeFanLimitRecord(const std::uint8_t* data, std::size_t size, FanLimit& limit) {
  limit = {}; // never leak a previous valid permission after decode failure
  if (!data || size != kFanLimitRecordSize || data[0] != 'C' || data[1] != 'R' ||
      data[2] != 'F' || data[3] != 'L' || data[4] != 1U || data[5] != 0U ||
      u32(data + 12U) != crc32(data, 12U)) return false;
  const FanLimit decoded{static_cast<std::uint16_t>(data[6] |
      (static_cast<std::uint16_t>(data[7]) << 8U)), u32(data + 8U)};
  if (!validFanLimit(decoded)) return false;
  limit = decoded;
  return true;
}
float clampFanOutput(float requested, float ceiling) {
  if (!std::isfinite(requested) || !std::isfinite(ceiling) || ceiling < 5.F || ceiling > 100.F)
    return 0.F;
  return std::max(0.F, std::min(requested, ceiling));
}
std::uint8_t fanPwmDuty(float requested, const FanLimit& limit) {
  if (!validFanLimit(limit)) return 0U;
  const auto desired = static_cast<std::uint32_t>(std::floor(
      static_cast<double>(clampFanOutput(requested, fanLimitPercent(limit))) * 255.0 / 100.0));
  // Integer ceiling is independent of the float representation of e.g. 33.33%.
  const auto maximum = static_cast<std::uint32_t>(limit.centipercent) * 255U / 10000U;
  return static_cast<std::uint8_t>(std::min(desired, maximum));
}
bool fanAppliedMeetsMinimum(float applied, float minimum) {
  if (!std::isfinite(applied) || !std::isfinite(minimum)) return false;
  const double step = std::floor(static_cast<double>(minimum) * 255.0 / 100.0);
  return static_cast<double>(applied) >= step * 100.0 / 255.0 - 0.001;
}
std::uint32_t fanEscDuty(float requested, const FanLimit& limit,
                         std::uint32_t minimum, std::uint32_t maximum,
                         std::uint32_t period, std::uint32_t resolution) {
  // Bound parameters before any integer products/conversions. ESP32 LEDC is <=20 bits.
  if (!period || period > 1000000U || !minimum || minimum > maximum ||
      maximum >= period || !resolution || resolution > 0xFFFFFU) return 0U;
  const double percent = static_cast<double>(clampFanOutput(requested, fanLimitPercent(limit)));
  const auto desired = static_cast<std::uint32_t>(std::floor(
      (static_cast<double>(minimum) + static_cast<double>(maximum - minimum) * percent / 100.0) *
      static_cast<double>(resolution) / static_cast<double>(period)));
  const std::uint64_t ceiling = validFanLimit(limit) ? limit.centipercent : 0U;
  const auto maximumTicks = static_cast<std::uint32_t>(
      ((static_cast<std::uint64_t>(minimum) * 10000U +
        static_cast<std::uint64_t>(maximum - minimum) * ceiling) * resolution) /
      (static_cast<std::uint64_t>(period) * 10000U));
  return std::min(desired, maximumTicks);
}
}  // namespace coffeeroast
