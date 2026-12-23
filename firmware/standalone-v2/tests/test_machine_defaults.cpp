#include "coffeeroast/calibration.hpp"
#include <cassert>
#include <cmath>
int main() {
  using namespace coffeeroast;
  const PidConfig pid{};
  assert(pid.kp == 1.0F && pid.ki == 0.15F && pid.kd == 3.55F);
  assert(pid.futureMs == 10000U);
  for (const auto mode : {FanControlMode::PwmOpenLoop, FanControlMode::EscServoPwmOpenLoop}) {
    const auto defaults = defaultMachineCalibration(mode);
    assert(validPersistentBatchFanCalibration(defaults));
    assert(defaults.fan.anchorFanPercent == (mode == FanControlMode::PwmOpenLoop ? 100.F : 30.F));
    assert(defaults.fan.minimumFanPercent == 5.F && defaults.fan.fallbackFanPercent == 30.F);
    assert(defaults.report.suggestedPid.futureMs == 10000U);
    PersistentBatchFanCalibrationRecord blob{};
    assert(encodePersistentBatchFanCalibration(defaults, blob));
    PersistentBatchFanCalibration restored{};
    assert(decodePersistentBatchFanCalibration(blob.data(), blob.size(), restored));
    assert(restored.fan.anchorFanPercent == defaults.fan.anchorFanPercent);
    restored.report.suggestedPid.kp = 2.25F;
    restored.report.suggestedPid.futureMs = 27000U;
    const auto selected = machinePidOrDefault(restored);
    assert(selected.kp == 2.25F && selected.futureMs == 27000U);
    restored.report.mode = CalibrationMode::FanOnly;
    assert(machinePidOrDefault(restored).kp == 1.F);
  }
  const auto fresh = machinePidOrDefault(PersistentBatchFanCalibration{});
  assert(fresh.kp == 1.F && fresh.ki == .15F && fresh.futureMs == 10000U);
}
