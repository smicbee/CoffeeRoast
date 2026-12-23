#include "coffeeroast/temperature_correction.hpp"
#include "coffeeroast/core.hpp"
#include <cmath>
#include <cstring>
#include <cstdlib>
namespace coffeeroast {
namespace {
std::uint32_t crc32(const std::uint8_t* bytes, std::size_t size) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    crc ^= bytes[i];
    for (unsigned bit=0;bit<8;++bit) crc=(crc>>1)^((crc&1U)?0xedb88320U:0U);
  }
  return ~crc;
}
}
bool validTemperatureFactor(unsigned f) {
  return f >= kMinimumTemperatureFactorMilli && f <= kMaximumTemperatureFactorMilli;
}
float correctTemperature(float raw, unsigned f) {
  if (!validTemperatureFactor(f) || !std::isfinite(raw)) return NAN;
  if (f == 1000) return raw;
  const float corrected = 20.F + (static_cast<float>(f) / 1000.F) * (raw - 20.F);
  return std::isfinite(corrected) ? corrected : NAN;
}
bool parseTemperatureFactor(const char* text, unsigned& f) {
  if (!text || !*text) return false;
  char* end = nullptr;
  const double parsed = std::strtod(text, &end);
  if (end == text || *end != '\0' || !std::isfinite(parsed) || parsed < 0.5 || parsed > 1.5) return false;
  const double scaled = parsed * 1000.0;
  const unsigned candidate = static_cast<unsigned>(std::lround(scaled));
  if (std::fabs(scaled - static_cast<double>(candidate)) > 1e-9 || !validTemperatureFactor(candidate)) return false;
  f = candidate;
  return true;
}
bool encodeTemperatureCorrection(unsigned f, TemperatureCorrectionRecord& bytes) {
  bytes.fill(0);
  if (!validTemperatureFactor(f)) return false;
  bytes[0]='C'; bytes[1]='R'; bytes[2]='T'; bytes[3]='C'; bytes[4]=1; bytes[6]=16;
  bytes[8]=static_cast<std::uint8_t>(f); bytes[9]=static_cast<std::uint8_t>(f>>8);
  const auto crc=crc32(bytes.data(),12);
  for (unsigned i=0;i<4;++i) bytes[12+i]=static_cast<std::uint8_t>(crc>>(i*8));
  return true;
}
bool decodeTemperatureCorrection(const std::uint8_t* bytes, std::size_t size, unsigned& f) {
  if (!bytes || size!=16) return false;
  const unsigned candidate=static_cast<unsigned>(bytes[8])|(static_cast<unsigned>(bytes[9])<<8);
  TemperatureCorrectionRecord canonical{};
  if (!encodeTemperatureCorrection(candidate,canonical) || std::memcmp(bytes,canonical.data(),16)) return false;
  f=candidate; return true;
}
}
