#pragma once

#include "coffeeroast/core.hpp"

namespace coffeeroast {

struct SerialMachineConfigUpdate {
  FanControlMode fanControlMode{FanControlMode::PwmOpenLoop};
  float startFanPercent{30.0F};
  float minimumFanPercent{5.0F};
  float fallbackFanPercent{30.0F};
  PidConfig pid{};
};

// Parses the exact compact JSON object emitted by the public WebSerial portal.
// The complete payload must match; unknown, duplicate, reordered, or trailing
// fields are rejected instead of being silently ignored.
bool parseSerialMachineConfigUpdate(const char* payload,
                                    SerialMachineConfigUpdate& update);

}  // namespace coffeeroast
