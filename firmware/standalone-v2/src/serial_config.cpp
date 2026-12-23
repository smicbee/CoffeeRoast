#include "coffeeroast/serial_config.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace coffeeroast {

bool parseSerialMachineConfigUpdate(const char* payload,
                                    SerialMachineConfigUpdate& update) {
  if (payload == nullptr) return false;

  char mode[48]{};
  float startFanPercent = 0.0F;
  float minimumFanPercent = 0.0F;
  float fallbackFanPercent = 0.0F;
  float pidKp = 0.0F;
  float pidKi = 0.0F;
  float pidKd = 0.0F;
  float pidDerivativeFilter = 0.0F;
  unsigned long pidFutureMs = 0UL;
  float pidIntegralMin = 0.0F;
  float pidIntegralMax = 0.0F;
  int consumed = -1;
  const int matched = std::sscanf(
      payload,
      "{\"fanControlMode\":\"%47[^\"]\",\"startFanPercent\":%f,"
      "\"minimumFanPercent\":%f,\"fallbackFanPercent\":%f,"
      "\"pidKp\":%f,\"pidKi\":%f,\"pidKd\":%f,"
      "\"pidDerivativeFilter\":%f,\"pidFutureMs\":%lu,"
      "\"pidIntegralMin\":%f,\"pidIntegralMax\":%f}%n",
      mode, &startFanPercent, &minimumFanPercent, &fallbackFanPercent,
      &pidKp, &pidKi, &pidKd, &pidDerivativeFilter, &pidFutureMs,
      &pidIntegralMin, &pidIntegralMax, &consumed);
  if (matched != 11 || consumed < 0) return false;

  const char* tail = payload + consumed;
  while (*tail != '\0' && std::isspace(static_cast<unsigned char>(*tail)) != 0) {
    ++tail;
  }
  if (*tail != '\0' || !std::isfinite(startFanPercent) ||
      !std::isfinite(minimumFanPercent) || !std::isfinite(fallbackFanPercent) ||
      startFanPercent < 5.0F || startFanPercent > 100.0F ||
      minimumFanPercent < 5.0F || minimumFanPercent > startFanPercent ||
      fallbackFanPercent < 5.0F || fallbackFanPercent > startFanPercent ||
      !std::isfinite(pidKp) || pidKp < 0.0F || pidKp > 100.0F ||
      !std::isfinite(pidKi) || pidKi < 0.0F || pidKi > 100.0F ||
      !std::isfinite(pidKd) || pidKd < 0.0F || pidKd > 1'000.0F ||
      !std::isfinite(pidDerivativeFilter) || pidDerivativeFilter < 0.0F ||
      pidDerivativeFilter > 1.0F || pidFutureMs > 600'000UL ||
      !std::isfinite(pidIntegralMin) || pidIntegralMin < -100'000.0F ||
      !std::isfinite(pidIntegralMax) || pidIntegralMax > 100'000.0F ||
      pidIntegralMin >= pidIntegralMax) {
    return false;
  }

  FanControlMode fanControlMode{};
  if (std::strcmp(mode, "pwm-open-loop") == 0) {
    fanControlMode = FanControlMode::PwmOpenLoop;
  } else if (std::strcmp(mode, "esc-servo-pwm-open-loop") == 0) {
    fanControlMode = FanControlMode::EscServoPwmOpenLoop;
  } else {
    return false;
  }

  PidConfig pid{};
  pid.kp = pidKp;
  pid.ki = pidKi;
  pid.kd = pidKd;
  pid.derivativeFilter = pidDerivativeFilter;
  pid.futureMs = static_cast<std::uint32_t>(pidFutureMs);
  pid.integralMin = pidIntegralMin;
  pid.integralMax = pidIntegralMax;
  update = {fanControlMode, startFanPercent, minimumFanPercent,
            fallbackFanPercent, pid};
  return true;
}

}  // namespace coffeeroast
