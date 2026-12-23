#pragma once

#include "coffeeroast/core.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::size_t kProfileCalibrationMaximumSamples = 512U;
constexpr std::size_t kProfileCalibrationMaximumDeadTimeCandidates = 16U;
constexpr std::size_t kProfileCalibrationRecipeIdCapacity = 33U;

// The session is deliberately separate from the trace storage.  It is copied
// into HTTP snapshots and therefore must remain a small, bounded control
// record; the large accumulator storage is owned by the loop in BSS.
enum class ProfileCalibrationSessionStatus : std::uint8_t {
  Idle = 0,
  RunningProfile,
  Analyzing,
  Result,
  Rejected,
};

struct ProfileCalibrationSession {
  ProfileCalibrationSessionStatus status{ProfileCalibrationSessionStatus::Idle};
  std::uint64_t runId{0U};
  std::array<char, kProfileCalibrationRecipeIdCapacity> recipeId{};
  std::uint32_t recipeRevision{0U};
  PidConfig startPid{};
  std::uint32_t startDeviceTimeMs{0U};
  std::uint32_t supervisionDeadlineMs{0U};
  bool operatorSupervised{false};
};

static_assert(sizeof(ProfileCalibrationSession) <= 128U,
              "Profile calibration session must remain a bounded status record");

// This is the canonical, transport-independent representation used by both the
// live run and the journal reader. No heater-current feedback is implied by the
// demand fields: they are the commands sent to the output adapter.
struct CalibrationTraceSample {
  std::uint32_t deviceTimeMs{0U};
  float targetC{0.0F};
  float temperatureC{0.0F};
  float heaterDemandPercent{0.0F};
  float fanDemandPercent{0.0F};
  float fanAppliedPercent{0.0F};
  RoastState state{RoastState::Roasting};
  FaultCode fault{FaultCode::None};
  bool sensorOk{false};
  bool controlEnd{false};
  bool paused{false};
};

enum class PidAnalysisWarning : std::uint8_t {
  None = 0,
  SamplesAggregated,
  HeaterSaturated,
  FanExcitationWeak,
  TargetExcitationWeak,
  PauseExcluded,
  KdUnidentifiable,
};

enum class PidAnalysisReject : std::uint8_t {
  None = 0,
  InvalidConfig,
  PidProvenanceIncomplete,
  EmptyTrace,
  TooFewSamples,
  TooManySamples,
  SensorInvalid,
  FaultPresent,
  NonFiniteSample,
  NonMonotonicTime,
  GapTooLarge,
  EndMarkerMissing,
  TargetExcitationMissing,
  HeaterExcitationMissing,
  FanExcitationMissing,
  HeaterResponseMissing,
  SaturationTooHigh,
  FitNotIdentifiable,
  FitQualityInsufficient,
  HoldoutNotImproved,
  ReplayInvalid,
};

using PidAnalysisWarningMask = std::uint32_t;

constexpr PidAnalysisWarningMask pidAnalysisWarningBit(PidAnalysisWarning warning) {
  return warning == PidAnalysisWarning::None
      ? 0U
      : static_cast<PidAnalysisWarningMask>(1U) << static_cast<unsigned>(warning);
}

struct CalibrationTraceSummary {
  std::size_t receivedSamples{0U};
  std::size_t analyzedSamples{0U};
  std::size_t pausedSamples{0U};
  std::size_t gapCount{0U};
  std::size_t heaterSamples{0U};
  std::size_t heaterSaturatedSamples{0U};
  std::size_t positiveResponseSamples{0U};
  std::uint32_t durationMs{0U};
  std::uint32_t maximumGapMs{0U};
  float baselineTemperatureC{0.0F};
  float finalTemperatureC{0.0F};
  float peakTemperatureC{0.0F};
  float targetSpanC{0.0F};
  float heaterSpanPercent{0.0F};
  float fanSpanPercent{0.0F};
  bool controlEndSeen{false};
  PidAnalysisWarningMask warnings{0U};
};

struct PidAnalysisConfig {
  std::size_t minimumSamples{12U};
  std::uint32_t maximumGapMs{15'000U};
  std::uint32_t minimumDurationMs{10'000U};
  std::uint32_t deadTimeGridStepMs{1'000U};
  std::uint32_t maximumDeadTimeMs{15'000U};
  float minimumTargetSpanC{5.0F};
  float minimumHeaterVariationPercent{5.0F};
  float minimumFanVariationPercent{3.0F};
  float minimumHeaterDemandPercent{5.0F};
  float minimumPositiveResponseC{0.05F};
  float maximumSaturationFraction{0.92F};
  float minimumFitR2{0.55F};
  float minimumHoldoutR2{0.25F};
  PidConfig currentPid{};
  ThermalControlConfig thermalControl{};
};

struct ThermalFopdtModel {
  bool valid{false};
  bool identifiable{false};
  std::uint32_t deadTimeMs{0U};
  std::uint32_t thermalTimeConstantMs{0U};
  float ambientTemperatureC{0.0F};
  float heaterGainCPerPercent{0.0F};
  float fanDisturbanceCPerPercent{0.0F};
  float lossCoefficientPerSecond{0.0F};
  float fitRmseCPerSecond{0.0F};
  float fitR2{0.0F};
  float holdoutRmseCPerSecond{0.0F};
  float holdoutR2{0.0F};
};

struct PidReplayMetrics {
  bool valid{false};
  float trackingRmseC{0.0F};
  float overshootC{0.0F};
  float saturationFraction{0.0F};
  float outputChangeRmsPercent{0.0F};
};

struct PidAnalysisReport {
  bool valid{false};
  bool proposalAvailable{false};
  PidAnalysisReject reject{PidAnalysisReject::None};
  PidAnalysisWarningMask warnings{0U};
  CalibrationTraceSummary summary{};
  ThermalFopdtModel model{};
  PidConfig currentPid{};
  PidConfig conservativeSeed{};
  PidConfig proposedPid{};
  PidReplayMetrics currentReplay{};
  PidReplayMetrics proposedReplay{};
};

// Fixed-capacity online trace storage. Once full, adjacent samples are merged
// deterministically before accepting the next one. This keeps memory bounded and
// preserves actual (wrap-safe) timestamps rather than inventing a fixed dt.
class ProfileCalibrationAccumulator {
 public:
  static constexpr std::size_t kMaximumSamples = kProfileCalibrationMaximumSamples;
  using Storage = std::array<CalibrationTraceSample, kMaximumSamples>;

  // The caller owns storage so firmware can place the ~16 KiB sample buffer in
  // static/BSS memory instead of a small ESP32 task stack.
  explicit ProfileCalibrationAccumulator(Storage& storage,
                                         std::uint32_t gapThresholdMs = 15'000U)
      : samples_(storage), gapThresholdMs_(gapThresholdMs) {}

  bool add(const CalibrationTraceSample& sample);
  void clear();
  std::size_t size() const { return size_; }
  std::size_t receivedSamples() const { return receivedSamples_; }
  // True once the first ControlEnd/Cooling/Completed boundary has been
  // received. Samples after that boundary are counted as received but are not
  // stored, so callers can prove that the accumulator did not ingest them.
  bool controlEnded() const { return boundaryReached_; }
  const CalibrationTraceSample* data() const { return samples_.data(); }
  CalibrationTraceSample* data() { return samples_.data(); }
  CalibrationTraceSummary summary() const;

 private:
  void aggregateAdjacent();
  Storage& samples_;
  std::size_t size_{0U};
  std::size_t receivedSamples_{0U};
  bool boundaryReached_{false};
  bool controlEndSeen_{false};
  bool aggregated_{false};
  std::uint32_t gapThresholdMs_{15'000U};
  std::uint32_t previousAcceptedTimeMs_{0U};
  std::uint32_t observedMaximumGapMs_{0U};
  std::size_t observedGapCount_{0U};
  bool havePreviousAcceptedTime_{false};
};

static_assert(sizeof(ProfileCalibrationAccumulator) <= 128U,
              "Accumulator control object must remain safe for ESP32 task stacks");

PidAnalysisReject analyzeProfileCalibration(
    const CalibrationTraceSample* samples, std::size_t count,
    const PidAnalysisConfig& config, PidAnalysisReport& report);

PidAnalysisReject analyzeProfileCalibration(
    const ProfileCalibrationAccumulator& trace,
    const PidAnalysisConfig& config, PidAnalysisReport& report);

const char* pidAnalysisWarningName(PidAnalysisWarning warning);
const char* pidAnalysisRejectName(PidAnalysisReject reject);
const char* profileCalibrationSessionStatusName(ProfileCalibrationSessionStatus status);

}  // namespace coffeeroast
