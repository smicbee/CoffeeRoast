#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
namespace coffeeroast {
// Device-owned, fixed reference 20 C; thousandths avoid persistence drift.
constexpr unsigned kMinimumTemperatureFactorMilli = 500U;
constexpr unsigned kMaximumTemperatureFactorMilli = 1500U;
using TemperatureCorrectionRecord = std::array<std::uint8_t, 16>;
bool validTemperatureFactor(unsigned factorMilli);
float correctTemperature(float rawC, unsigned factorMilli);
bool parseTemperatureFactor(const char* text, unsigned& factorMilli);
bool encodeTemperatureCorrection(unsigned factorMilli, TemperatureCorrectionRecord& bytes);
bool decodeTemperatureCorrection(const std::uint8_t* bytes, std::size_t size, unsigned& factorMilli);
}
