#pragma once

#include "coffeeroast/core.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::uint16_t kMinimumBatchMassG = 90U;
constexpr std::uint16_t kMaximumBatchMassG = 150U;
// The saved calibration anchor supports the complete batch-mass range.
constexpr std::uint16_t kCalibrationAnchorMaximumBeanMassG = kMaximumBatchMassG;
constexpr bool validBatchMassG(std::uint32_t massG) {
  return massG >= kMinimumBatchMassG && massG <= kMaximumBatchMassG;
}

enum class CalibrationMode : std::uint8_t {
  FanOnly,
  ThermalStep,
  HeaterPulse,
};

enum class CalibrationDurationMode : std::uint8_t {
  Bounded,
  Unlimited,
};

enum class CalibrationError : std::uint8_t {
  None,
  InvalidConfig,
  ConfirmationRequired,
  PreparationRequired,
  ControllerBusy,
  SensorInvalid,
  TemperatureUnsafe,
  AirflowInterlockRequired,
  InsufficientSamples,
  InvalidSample,
  NonMonotonicTime,
  SupervisionLost,
  InsufficientResponse,
  Aborted,
};

enum class CalibrationPhase : std::uint8_t {
  Idle,
  FanRamp,
  Baseline,
  Heating,
  Cooling,
  Complete,
  Failed,
  Aborted,
};

struct CalibrationConfig {
  float maximumStartTemperatureC{60.0F};
  float maximumTestTemperatureC{160.0F};
  float responseDeltaC{0.5F};
  float minimumHeaterPercent{5.0F};
  // Absolute ceiling for every calibration/preview/cooling fan request.
  float maximumFanPercent{30.0F};
  float fanSettledRatio{0.95F};
  std::uint32_t maximumSupervisionGapMs{15'000U};
  std::size_t minimumHeatingSamples{12U};
};

struct CalibrationPreflight {
  bool operatorConfirmed{false};
  bool roasterPrepared{false};
  bool ventilationReady{false};
  bool emergencyStopReachable{false};
  bool controllerQuiescent{false};
  bool sensorOk{false};
  float temperatureC{0.0F};
};

struct BatchFanCalibration {
  bool valid{false};
  std::uint16_t anchorBeanMassG{100U};
  float anchorFanPercent{30.0F};
  float minimumFanPercent{5.0F};
  float fallbackFanPercent{30.0F};
};

bool validBatchFanCalibration(const BatchFanCalibration& calibration);
float scaledBatchFanPercent(const BatchFanCalibration& calibration,
                            std::uint16_t beanMassG);

struct CalibrationSample {
  std::uint32_t deviceTimeMs{0U};
  float temperatureC{0.0F};
  float heaterDemandPercent{0.0F};
  float fanDemandPercent{0.0F};
  float fanAppliedPercent{0.0F};
  bool sensorOk{false};
  bool operatorPresent{false};
};

struct CalibrationReport {
  bool valid{false};
  CalibrationMode mode{CalibrationMode::FanOnly};
  std::size_t sampleCount{0U};
  float baselineTemperatureC{0.0F};
  float peakTemperatureC{0.0F};
  std::uint32_t deadTimeMs{0U};
  std::uint32_t fanRampMs{0U};
  float heatingRateCPerMin{0.0F};
  float processGainCPerPercent{0.0F};
  PidConfig suggestedPid{};
};

constexpr std::size_t kPersistentBatchFanCalibrationRecordSize = 84U;
using PersistentBatchFanCalibrationRecord =
    std::array<std::uint8_t, kPersistentBatchFanCalibrationRecordSize>;
struct PersistentBatchFanCalibration {
  BatchFanCalibration fan{};
  CalibrationReport report{};
};

// Machine defaults are independent of recipe-embedded legacy PID values.
PersistentBatchFanCalibration defaultMachineCalibration(FanControlMode mode);
PidConfig machinePidOrDefault(const PersistentBatchFanCalibration& calibration);

bool validPersistentBatchFanCalibration(
    const PersistentBatchFanCalibration& calibration);
bool encodePersistentBatchFanCalibration(
    const PersistentBatchFanCalibration& calibration,
    PersistentBatchFanCalibrationRecord& record);
bool decodePersistentBatchFanCalibration(
    const std::uint8_t* data, std::size_t size,
    PersistentBatchFanCalibration& calibration);

struct CalibrationPlan {
  CalibrationDurationMode durationMode{CalibrationDurationMode::Bounded};
  float fanPercent{30.0F};
  float heaterPercent{30.0F};
  std::uint32_t fanRampMs{5'000U};
  std::uint32_t baselineMs{5'000U};
  std::uint32_t heatingMs{45'000U};
  std::uint32_t minimumCoolingMs{30'000U};
  std::uint32_t maximumTotalMs{120'000U};
  std::uint32_t samplePeriodMs{1'000U};
};

struct CalibrationControl {
  CalibrationPhase phase{CalibrationPhase::Idle};
  float heaterDemandPercent{0.0F};
  float fanDemandPercent{0.0F};
  bool active{false};
};

class CalibrationRunner {
 public:
  static constexpr std::size_t kMaximumSamples = 128U;

  CalibrationError start(std::uint32_t nowMs, const CalibrationPreflight& preflight,
                         const CalibrationConfig& config = {},
                         const CalibrationPlan& plan = {},
                         CalibrationMode mode = CalibrationMode::ThermalStep);
  bool updateFanPercent(float fanPercent);
  void supervise(std::uint32_t nowMs);
  CalibrationControl tick(std::uint32_t nowMs, float temperatureC, bool sensorOk,
                          float fanAppliedPercent);
  void abort();

  CalibrationPhase phase() const { return phase_; }
  CalibrationError error() const { return error_; }
  const CalibrationReport& report() const { return report_; }
  std::size_t sampleCount() const { return sampleCount_; }
  bool active() const;
  // Adapter ownership latch: keep servicing tick() until pulse cooling is safe.
  bool requiresCooling() const { return coolingRequired_; }
  CalibrationMode mode() const { return mode_; }
  std::uint32_t heatingDurationMs() const;
  std::uint32_t heatingRemainingMs(std::uint32_t nowMs) const;

 private:
  bool record(std::uint32_t nowMs, float temperatureC, bool sensorOk,
              float heaterDemandPercent, float fanDemandPercent,
              float fanAppliedPercent);
  CalibrationControl fail(CalibrationError error, float temperatureC);

  CalibrationConfig config_{};
  CalibrationPlan plan_{};
  std::array<CalibrationSample, kMaximumSamples> samples_{};
  CalibrationReport report_{};
  CalibrationPhase phase_{CalibrationPhase::Idle};
  CalibrationError error_{CalibrationError::None};
  CalibrationMode mode_{CalibrationMode::FanOnly};
  std::uint32_t startedMs_{0U};
  std::uint32_t lastSampleMs_{0U};
  std::uint32_t lastSupervisionMs_{0U};
  std::size_t sampleCount_{0U};
  bool sampleStarted_{false};
  bool supervisionPulse_{false};
  std::uint32_t lastTickMs_{0U};
  std::uint32_t coolingStartedMs_{0U};
  bool coolingRequired_{false};
  bool coolingStartPending_{false};
};

CalibrationError validateCalibrationPreflight(const CalibrationPreflight& preflight,
                                               const CalibrationConfig& config = {});
CalibrationError analyzeCalibration(const CalibrationSample* samples, std::size_t count,
                                    const CalibrationConfig& config, CalibrationReport& report);
CalibrationError analyzeFanCalibration(const CalibrationSample* samples, std::size_t count,
                                       const CalibrationConfig& config,
                                       CalibrationReport& report);
const char* calibrationModeName(CalibrationMode mode);
const char* calibrationErrorName(CalibrationError error);
const char* calibrationPhaseName(CalibrationPhase phase);
constexpr bool isHeaterCapableCalibrationMode(CalibrationMode mode) {
  return mode == CalibrationMode::ThermalStep || mode == CalibrationMode::HeaterPulse;
}
constexpr bool isCalibrationPersistenceEligible(CalibrationMode mode) {
  return mode == CalibrationMode::FanOnly || mode == CalibrationMode::ThermalStep;
}

}  // namespace coffeeroast
