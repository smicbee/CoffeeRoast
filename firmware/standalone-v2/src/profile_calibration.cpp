#include "coffeeroast/profile_calibration.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>


namespace coffeeroast {
namespace {

constexpr std::uint32_t kForwardLimitMs = 0x7FFFFFFFU;
constexpr std::size_t kRegressionTerms = 4U;
constexpr std::size_t kMaximumReplayCandidates = 25U;

constexpr float kMinimumHeaterGainCPerPercent = 0.0001F;
constexpr float kMaximumHeaterGainCPerPercent = 1.0F;
constexpr float kMinimumLossCoefficientPerSecond = 0.0001F;
constexpr float kMaximumLossCoefficientPerSecond = 0.05F;
constexpr float kMinimumAmbientTemperatureC = -20.0F;
constexpr float kMaximumAmbientTemperatureC = 120.0F;
constexpr float kMinimumFanDisturbanceCPerPercent = -1.0F;
constexpr float kMaximumFanDisturbanceCPerPercent = 0.0F;
// Replay safety comparisons intentionally allow only float-rounding noise;
// they must not turn into a material overshoot or saturation allowance.
constexpr float kReplayMetricEpsilon = 0.0001F;

bool finite(float value) { return std::isfinite(value); }
bool percent(float value) { return finite(value) && value >= 0.0F && value <= 100.0F; }
bool paused(const CalibrationTraceSample& sample) {
  return sample.paused || sample.state == RoastState::Paused;
}
std::uint32_t elapsed(std::uint32_t later, std::uint32_t earlier) { return later - earlier; }

float clampFloat(float value, float low, float high) {
  return std::max(low, std::min(high, value));
}

bool validConfig(const PidAnalysisConfig& config) {
  return config.minimumSamples >= 4U && config.minimumSamples <= kProfileCalibrationMaximumSamples &&
         config.maximumGapMs > 0U && config.maximumGapMs <= kForwardLimitMs &&
         config.minimumDurationMs > 0U && config.deadTimeGridStepMs > 0U &&
         static_cast<std::uint64_t>(config.maximumDeadTimeMs) <=
             static_cast<std::uint64_t>(config.maximumGapMs) * 4U &&
         finite(config.minimumTargetSpanC) && config.minimumTargetSpanC > 0.0F &&
         finite(config.minimumHeaterVariationPercent) && config.minimumHeaterVariationPercent >= 0.0F &&
         finite(config.minimumFanVariationPercent) && config.minimumFanVariationPercent >= 0.0F &&
         percent(config.minimumHeaterDemandPercent) && config.minimumHeaterDemandPercent > 0.0F &&
         finite(config.minimumPositiveResponseC) && config.minimumPositiveResponseC > 0.0F &&
         finite(config.maximumSaturationFraction) && config.maximumSaturationFraction > 0.0F &&
         config.maximumSaturationFraction <= 1.0F && finite(config.minimumFitR2) &&
         config.minimumFitR2 >= 0.0F && config.minimumFitR2 <= 1.0F &&
         finite(config.minimumHoldoutR2) && config.minimumHoldoutR2 >= 0.0F &&
         config.minimumHoldoutR2 <= 1.0F;
}

void warn(PidAnalysisWarningMask& mask, PidAnalysisWarning value) {
  mask |= pidAnalysisWarningBit(value);
}

bool validPid(const PidConfig& pid) {
  return finite(pid.kp) && finite(pid.ki) && finite(pid.kd) && finite(pid.derivativeFilter) &&
         finite(pid.integralMin) && finite(pid.integralMax) && pid.kp >= 0.0F && pid.ki >= 0.0F &&
         pid.kd >= 0.0F && pid.derivativeFilter >= 0.0F && pid.derivativeFilter <= 1.0F &&
         pid.integralMin < pid.integralMax;
}

struct RegressionResult {
  bool valid{false};
  std::array<double, kRegressionTerms> coefficient{};
  double rmse{0.0};
  double r2{0.0};
  std::size_t count{0U};
};

bool solve4(std::array<std::array<double, kRegressionTerms + 1U>, kRegressionTerms>& matrix,
            std::array<double, kRegressionTerms>& result) {
  for (std::size_t column = 0U; column < kRegressionTerms; ++column) {
    std::size_t pivot = column;
    for (std::size_t row = column + 1U; row < kRegressionTerms; ++row) {
      if (std::fabs(matrix[row][column]) > std::fabs(matrix[pivot][column])) pivot = row;
    }
    if (std::fabs(matrix[pivot][column]) < 1.0e-10) return false;
    if (pivot != column) std::swap(matrix[pivot], matrix[column]);
    const double divisor = matrix[column][column];
    for (std::size_t index = column; index <= kRegressionTerms; ++index) {
      matrix[column][index] /= divisor;
    }
    for (std::size_t row = 0U; row < kRegressionTerms; ++row) {
      if (row == column) continue;
      const double factor = matrix[row][column];
      for (std::size_t index = column; index <= kRegressionTerms; ++index) {
        matrix[row][index] -= factor * matrix[column][index];
      }
    }
  }
  for (std::size_t index = 0U; index < kRegressionTerms; ++index) result[index] = matrix[index][kRegressionTerms];
  return true;
}

std::size_t delayedIndex(const CalibrationTraceSample* samples, std::size_t start,
                         std::size_t end, std::size_t index, std::uint32_t delayMs) {
  std::size_t selected = start;
  // The current sample is never an admissible input. Using it for a zero
  // delay leaks the actuator command from the response interval into the
  // regression and makes the fitted gain look better than it is.
  if (index <= start) return start;
  for (std::size_t candidate = start; candidate < index && candidate < end; ++candidate) {
    // A paused interval has no valid actuator command. It must not leak into
    // the delayed regressor, even when the telemetry stream carried a stale
    // non-zero demand while the run was paused.
    if (paused(samples[candidate])) continue;
    const std::uint32_t distance = elapsed(samples[index].deviceTimeMs,
                                            samples[candidate].deviceTimeMs);
    if (distance >= delayMs) selected = candidate;
    else break;
  }
  return selected;
}

RegressionResult regress(const CalibrationTraceSample* samples, std::size_t start,
                         std::size_t end, std::size_t split, std::uint32_t delayMs,
                         std::uint32_t maximumGapMs, bool holdout) {
  RegressionResult result{};
  std::array<std::array<double, kRegressionTerms + 1U>, kRegressionTerms> matrix{};
  double sumY = 0.0;
  std::size_t count = 0U;
  for (std::size_t i = start + 1U; i < end; ++i) {
    const bool inHoldout = i >= split;
    if (inHoldout != holdout || paused(samples[i]) || paused(samples[i - 1U])) continue;
    const std::uint32_t dtMs = elapsed(samples[i].deviceTimeMs, samples[i - 1U].deviceTimeMs);
    if (dtMs == 0U || dtMs > maximumGapMs) continue;
    const double dt = static_cast<double>(dtMs) / 1000.0;
    const std::size_t delayed = delayedIndex(samples, start, end, i, delayMs);
    const double x[kRegressionTerms] = {
        1.0,
        -static_cast<double>(samples[i - 1U].temperatureC) / 100.0,
        static_cast<double>(samples[delayed].heaterDemandPercent) / 100.0,
        static_cast<double>(samples[i - 1U].fanAppliedPercent) / 100.0,
    };
    const double y = (static_cast<double>(samples[i].temperatureC) -
                      static_cast<double>(samples[i - 1U].temperatureC)) / dt;
    if (!std::isfinite(y)) continue;
    if (!holdout) {
      for (std::size_t row = 0U; row < kRegressionTerms; ++row) {
        for (std::size_t column = 0U; column < kRegressionTerms; ++column) {
          matrix[row][column] += x[row] * x[column];
        }
        matrix[row][kRegressionTerms] += x[row] * y;
      }
    }
    sumY += y;
    ++count;
  }
  if (holdout) {
    if (count == 0U) return result;
    result.coefficient.fill(0.0);
  } else if (count < kRegressionTerms + 2U || !solve4(matrix, result.coefficient)) {
    return result;
  }
  double residual = 0.0;
  const double mean = sumY / static_cast<double>(count);
  double total = 0.0;
  for (std::size_t i = start + 1U; i < end; ++i) {
    const bool inHoldout = i >= split;
    if (inHoldout != holdout || paused(samples[i]) || paused(samples[i - 1U])) continue;
    const std::uint32_t dtMs = elapsed(samples[i].deviceTimeMs, samples[i - 1U].deviceTimeMs);
    if (dtMs == 0U || dtMs > maximumGapMs) continue;
    const double dt = static_cast<double>(dtMs) / 1000.0;
    const std::size_t delayed = delayedIndex(samples, start, end, i, delayMs);
    const double x[kRegressionTerms] = {
        1.0,
        -static_cast<double>(samples[i - 1U].temperatureC) / 100.0,
        static_cast<double>(samples[delayed].heaterDemandPercent) / 100.0,
        static_cast<double>(samples[i - 1U].fanAppliedPercent) / 100.0,
    };
    const double y = (static_cast<double>(samples[i].temperatureC) -
                      static_cast<double>(samples[i - 1U].temperatureC)) / dt;
    const double predicted = holdout ? 0.0 : result.coefficient[0] * x[0] +
        result.coefficient[1] * x[1] + result.coefficient[2] * x[2] + result.coefficient[3] * x[3];
    if (!holdout) residual += (y - predicted) * (y - predicted);
    total += (y - mean) * (y - mean);
  }
  if (holdout) {
    // The holdout is evaluated by the caller with the fitted coefficients.
    result.valid = true;
    result.count = count;
    return result;
  }
  result.count = count;
  result.rmse = std::sqrt(residual / static_cast<double>(count));
  result.r2 = total > 1.0e-12 ? 1.0 - residual / total : 0.0;
  result.coefficient[1] /= 100.0;
  result.coefficient[2] /= 100.0;
  result.coefficient[3] /= 100.0;
  result.valid = std::isfinite(result.rmse) && std::isfinite(result.r2);
  return result;
}

double evaluateHoldout(const CalibrationTraceSample* samples, std::size_t start,
                       std::size_t end, std::size_t split, std::uint32_t delayMs,
                       std::uint32_t maximumGapMs, const RegressionResult& fit,
                       double& r2, std::size_t& count) {
  double residual = 0.0;
  double total = 0.0;
  double mean = 0.0;
  count = 0U;
  for (std::size_t i = split; i < end; ++i) {
    if (paused(samples[i]) || paused(samples[i - 1U])) continue;
    const std::uint32_t dtMs = elapsed(samples[i].deviceTimeMs, samples[i - 1U].deviceTimeMs);
    if (dtMs == 0U || dtMs > maximumGapMs) continue;
    const double dt = static_cast<double>(dtMs) / 1000.0;
    const std::size_t delayed = delayedIndex(samples, start, end, i, delayMs);
    const double y = (static_cast<double>(samples[i].temperatureC) -
                      static_cast<double>(samples[i - 1U].temperatureC)) / dt;
    const double x0 = 1.0;
    const double x1 = -static_cast<double>(samples[i - 1U].temperatureC);
    const double x2 = static_cast<double>(samples[delayed].heaterDemandPercent);
    const double x3 = static_cast<double>(samples[i - 1U].fanAppliedPercent);
    const double predicted = fit.coefficient[0] * x0 + fit.coefficient[1] * x1 +
                             fit.coefficient[2] * x2 + fit.coefficient[3] * x3;
    (void)dt;
    mean += y;
    residual += (y - predicted) * (y - predicted);
    ++count;
  }
  if (count == 0U) { r2 = 0.0; return std::numeric_limits<double>::infinity(); }
  mean /= static_cast<double>(count);
  for (std::size_t i = split; i < end; ++i) {
    if (paused(samples[i]) || paused(samples[i - 1U])) continue;
    const std::uint32_t dtMs = elapsed(samples[i].deviceTimeMs, samples[i - 1U].deviceTimeMs);
    if (dtMs == 0U || dtMs > maximumGapMs) continue;
    const double y = (static_cast<double>(samples[i].temperatureC) -
                      static_cast<double>(samples[i - 1U].temperatureC)) /
        (static_cast<double>(dtMs) / 1000.0);
    total += (y - mean) * (y - mean);
  }
  r2 = total > 1.0e-12 ? 1.0 - residual / total : 0.0;
  return std::sqrt(residual / static_cast<double>(count));
}

struct ReplayResult {
  PidReplayMetrics metrics{};
  float finalTemperatureC{0.0F};
};

ReplayResult replay(const CalibrationTraceSample* samples, std::size_t simulationEnd,
                    std::size_t metricStart, std::uint32_t maximumGapMs,
                    const ThermalFopdtModel& model, const PidConfig& pid,
                    const PidAnalysisConfig& config) {
  ReplayResult result{};
  if (simulationEnd <= 2U || metricStart >= simulationEnd || !model.valid) return result;
  ProfileThermalController controller;
  controller.configure(pid, config.thermalControl);
  float temperature = samples[0].temperatureC;
  controller.reset(samples[0].deviceTimeMs, temperature);
  double errorSquared = 0.0;
  double changeSquared = 0.0;
  std::array<float, kProfileCalibrationMaximumSamples> heaterCommands{};
  if (!paused(samples[0])) {
    std::size_t future = 0U;
    for (std::size_t candidate = 0U; candidate < simulationEnd; ++candidate) {
      if (elapsed(samples[candidate].deviceTimeMs, samples[0].deviceTimeMs) >= pid.futureMs) {
        future = candidate;
        break;
      }
    }
    const std::uint32_t actualLookahead = elapsed(
        samples[future].deviceTimeMs, samples[0].deviceTimeMs);
    const ThermalControlResult initialControl = controller.update(
        samples[0].deviceTimeMs, samples[0].targetC, samples[future].targetC,
        actualLookahead, temperature, samples[0].fanDemandPercent);
    if (!finite(initialControl.heaterDemandPercent)) return result;
    heaterCommands[0] = initialControl.heaterDemandPercent;
  }
  float previousOutput = heaterCommands[0];
  std::size_t metricCount = 0U;
  std::size_t saturated = 0U;
  float overshoot = 0.0F;
  bool wasPaused = paused(samples[0]);
  std::size_t activeCommandStart = wasPaused ? 1U : 0U;
  for (std::size_t i = 1U; i < simulationEnd; ++i) {
    const std::uint32_t dtMs = elapsed(samples[i].deviceTimeMs, samples[i - 1U].deviceTimeMs);
    if (dtMs == 0U || dtMs > maximumGapMs) return result;
    const bool currentPaused = paused(samples[i]);
    const bool activeInterval = !wasPaused && !currentPaused;

    // Pausing immediately removes the active heater command. The model still
    // advances with the actual sample interval, but never with heater input.
    float delayedHeater = 0.0F;
    if (activeInterval) {
      for (std::size_t candidate = activeCommandStart; candidate < i; ++candidate) {
        if (elapsed(samples[i].deviceTimeMs, samples[candidate].deviceTimeMs) >= model.deadTimeMs) {
          delayedHeater = heaterCommands[candidate];
        } else {
          break;
        }
      }
    }
    const float derivative = model.lossCoefficientPerSecond *
        (model.ambientTemperatureC - temperature) +
        model.heaterGainCPerPercent * delayedHeater +
        model.fanDisturbanceCPerPercent * samples[i - 1U].fanAppliedPercent;
    temperature += derivative * static_cast<float>(dtMs) / 1000.0F;
    if (!finite(temperature)) return result;

    if (currentPaused) {
      heaterCommands[i] = 0.0F;
      wasPaused = true;
      continue;
    }

    const bool resumed = wasPaused;
    if (resumed) {
      // This is the same state transition as StandaloneController::resume:
      // discard the paused interval from PID integral/derivative timing.
      controller.resume(samples[i].deviceTimeMs, temperature);
      activeCommandStart = i;
    }
    // The target curve is exogenous recipe data known before the run. Looking
    // ahead in targets mirrors the runtime controller and does not expose
    // measured holdout temperatures or actuator responses.
    std::size_t future = i;
    for (std::size_t candidate = i; candidate < simulationEnd; ++candidate) {
      if (elapsed(samples[candidate].deviceTimeMs, samples[i].deviceTimeMs) >= pid.futureMs) {
        future = candidate;
        break;
      }
    }
    const std::uint32_t actualLookahead = elapsed(
        samples[future].deviceTimeMs, samples[i].deviceTimeMs);
    const ThermalControlResult control = controller.update(
        samples[i].deviceTimeMs, samples[i].targetC, samples[future].targetC,
        actualLookahead, temperature, samples[i].fanDemandPercent);
    if (!finite(control.heaterDemandPercent)) return result;
    heaterCommands[i] = control.heaterDemandPercent;

    // Metrics are holdout-only. Do not score the first resumed sample because
    // its state is intentionally reset at the pause/resume boundary.
    if (i >= metricStart && activeInterval && !resumed) {
      const float error = temperature - samples[i].targetC;
      errorSquared += static_cast<double>(error) * static_cast<double>(error);
      overshoot = std::max(overshoot, std::max(0.0F, error));
      const float change = control.heaterDemandPercent - previousOutput;
      changeSquared += static_cast<double>(change) * static_cast<double>(change);
      previousOutput = control.heaterDemandPercent;
      if (control.heaterDemandPercent <= 0.1F ||
          control.heaterDemandPercent >= 99.9F) {
        ++saturated;
      }
      ++metricCount;
    } else if (activeInterval) {
      previousOutput = control.heaterDemandPercent;
    }
    wasPaused = false;
  }
  if (metricCount == 0U) return result;
  result.metrics.valid = true;
  result.metrics.trackingRmseC = static_cast<float>(
      std::sqrt(errorSquared / static_cast<double>(metricCount)));
  result.metrics.overshootC = overshoot;
  result.metrics.saturationFraction = static_cast<float>(saturated) /
      static_cast<float>(metricCount);
  result.metrics.outputChangeRmsPercent = static_cast<float>(
      std::sqrt(changeSquared / static_cast<double>(metricCount)));
  result.finalTemperatureC = temperature;
  return result;
}

bool pidCloseEnough(const PidConfig& left, const PidConfig& right) {
  return std::fabs(left.kp - right.kp) < 0.0001F && std::fabs(left.ki - right.ki) < 0.0001F &&
         std::fabs(left.kd - right.kd) < 0.0001F;
}

}  // namespace

void ProfileCalibrationAccumulator::clear() {
  samples_.fill({});
  size_ = 0U;
  receivedSamples_ = 0U;
  boundaryReached_ = false;
  controlEndSeen_ = false;
  aggregated_ = false;
  previousAcceptedTimeMs_ = 0U;
  observedMaximumGapMs_ = 0U;
  observedGapCount_ = 0U;
  havePreviousAcceptedTime_ = false;
}

void ProfileCalibrationAccumulator::aggregateAdjacent() {
  if (size_ < 3U) return;
  const CalibrationTraceSample first = samples_[0U];
  const CalibrationTraceSample last = samples_[size_ - 1U];
  std::size_t output = 0U;
  samples_[output++] = first;
  for (std::size_t input = 1U; input + 1U < size_ - 1U; input += 2U) {
    const CalibrationTraceSample left = samples_[input];
    const CalibrationTraceSample right = samples_[input + 1U];
    CalibrationTraceSample merged = left;
    merged.deviceTimeMs = left.deviceTimeMs + elapsed(right.deviceTimeMs, left.deviceTimeMs) / 2U;
    merged.targetC = (left.targetC + right.targetC) * 0.5F;
    merged.temperatureC = (left.temperatureC + right.temperatureC) * 0.5F;
    merged.heaterDemandPercent = (left.heaterDemandPercent + right.heaterDemandPercent) * 0.5F;
    merged.fanDemandPercent = (left.fanDemandPercent + right.fanDemandPercent) * 0.5F;
    merged.fanAppliedPercent = (left.fanAppliedPercent + right.fanAppliedPercent) * 0.5F;
    merged.sensorOk = left.sensorOk && right.sensorOk;
    merged.fault = left.fault != FaultCode::None ? left.fault : right.fault;
    merged.controlEnd = left.controlEnd || right.controlEnd;
    merged.paused = left.paused || right.paused || left.state == RoastState::Paused || right.state == RoastState::Paused;
    merged.state = merged.controlEnd ? RoastState::Roasting : (merged.paused ? RoastState::Paused : right.state);
    samples_[output++] = merged;
  }
  samples_[output++] = last;
  size_ = output;
  aggregated_ = true;
}

bool ProfileCalibrationAccumulator::add(const CalibrationTraceSample& sample) {
  ++receivedSamples_;
  if (boundaryReached_) return true;
  if (havePreviousAcceptedTime_) {
    const std::uint32_t gap = elapsed(sample.deviceTimeMs, previousAcceptedTimeMs_);
    observedMaximumGapMs_ = std::max(observedMaximumGapMs_, gap);
    if (gap > gapThresholdMs_) ++observedGapCount_;
  }
  previousAcceptedTimeMs_ = sample.deviceTimeMs;
  havePreviousAcceptedTime_ = true;
  if (size_ == samples_.size()) aggregateAdjacent();
  if (size_ >= samples_.size()) return false;
  samples_[size_++] = sample;
  if (sample.controlEnd) controlEndSeen_ = true;
  if (sample.controlEnd || sample.state == RoastState::Cooling ||
      sample.state == RoastState::Completed) {
    boundaryReached_ = true;
  }
  return true;
}

CalibrationTraceSummary ProfileCalibrationAccumulator::summary() const {
  CalibrationTraceSummary result{};
  result.receivedSamples = receivedSamples_;
  result.analyzedSamples = size_;
  result.controlEndSeen = controlEndSeen_;
  result.maximumGapMs = observedMaximumGapMs_;
  result.gapCount = observedGapCount_;
  if (aggregated_) warn(result.warnings, PidAnalysisWarning::SamplesAggregated);
  if (size_ == 0U) return result;
  result.durationMs = elapsed(samples_[size_ - 1U].deviceTimeMs, samples_[0].deviceTimeMs);
  result.baselineTemperatureC = samples_[0].temperatureC;
  result.finalTemperatureC = samples_[size_ - 1U].temperatureC;
  result.peakTemperatureC = samples_[0].temperatureC;
  float minTargetValue = samples_[0].targetC;
  float maxTargetValue = samples_[0].targetC;
  float minHeater = samples_[0].heaterDemandPercent;
  float maxHeater = minHeater;
  float minFan = samples_[0].fanAppliedPercent;
  float maxFan = minFan;
  for (std::size_t i = 0U; i < size_; ++i) {
    result.peakTemperatureC = std::max(result.peakTemperatureC, samples_[i].temperatureC);
    minTargetValue = std::min(minTargetValue, samples_[i].targetC);
    maxTargetValue = std::max(maxTargetValue, samples_[i].targetC);
    minHeater = std::min(minHeater, samples_[i].heaterDemandPercent);
    maxHeater = std::max(maxHeater, samples_[i].heaterDemandPercent);
    minFan = std::min(minFan, samples_[i].fanAppliedPercent);
    maxFan = std::max(maxFan, samples_[i].fanAppliedPercent);
    if (samples_[i].paused || samples_[i].state == RoastState::Paused) ++result.pausedSamples;
    if (samples_[i].heaterDemandPercent >= 99.0F) ++result.heaterSaturatedSamples;
    if (samples_[i].heaterDemandPercent > 0.0F) ++result.heaterSamples;
  }
  result.targetSpanC = maxTargetValue - minTargetValue;
  result.heaterSpanPercent = maxHeater - minHeater;
  result.fanSpanPercent = maxFan - minFan;
  return result;
}

PidAnalysisReject analyzeProfileCalibration(const ProfileCalibrationAccumulator& trace,
                                            const PidAnalysisConfig& config,
                                            PidAnalysisReport& report) {
  const PidAnalysisReject reject = analyzeProfileCalibration(
      trace.data(), trace.size(), config, report);
  const CalibrationTraceSummary stored = trace.summary();
  // Aggregation bounds storage, not intake metadata. Preserve both in the
  // report so the accumulator remains semantically equivalent to the direct
  // source API.
  report.summary.receivedSamples = trace.receivedSamples();
  report.summary.maximumGapMs = stored.maximumGapMs;
  report.summary.gapCount = stored.gapCount;
  report.summary.warnings |= stored.warnings;
  report.warnings |= stored.warnings;
  if (report.summary.analyzedSamples == 0U && trace.size() > 0U) {
    report.summary.analyzedSamples = trace.size();
  }
  report.summary.controlEndSeen = report.summary.controlEndSeen || stored.controlEndSeen;
  if (stored.controlEndSeen && stored.maximumGapMs > config.maximumGapMs &&
      reject != PidAnalysisReject::EndMarkerMissing &&
      reject != PidAnalysisReject::SensorInvalid &&
      reject != PidAnalysisReject::FaultPresent &&
      reject != PidAnalysisReject::NonFiniteSample &&
      reject != PidAnalysisReject::NonMonotonicTime) {
    report.valid = false;
    report.proposalAvailable = false;
    report.reject = PidAnalysisReject::GapTooLarge;
    return report.reject;
  }
  return reject;
}

PidAnalysisReject analyzeProfileCalibration(const CalibrationTraceSample* samples, std::size_t count,
                                            const PidAnalysisConfig& config, PidAnalysisReport& report) {
  report = {};
  report.currentPid = config.currentPid;
  report.proposedPid = config.currentPid;
  report.summary.receivedSamples = count;
  if (!validConfig(config) || !validPid(config.currentPid)) {
    report.reject = PidAnalysisReject::InvalidConfig;
    return report.reject;
  }
  if (samples == nullptr || count == 0U) {
    report.reject = PidAnalysisReject::EmptyTrace;
    return report.reject;
  }
  if (count > kProfileCalibrationMaximumSamples) {
    report.reject = PidAnalysisReject::TooManySamples;
    return report.reject;
  }

  std::size_t end = count;
  bool marker = false;
  for (std::size_t i = 0U; i < count; ++i) {
    if (samples[i].controlEnd) {
      end = i + 1U;
      marker = true;
      break;
    }
    if (samples[i].state == RoastState::Cooling ||
        samples[i].state == RoastState::Completed) {
      end = i;
      break;
    }
  }
  if (!marker) {
    report.reject = PidAnalysisReject::EndMarkerMissing;
    return report.reject;
  }
  if (end == 0U || end < config.minimumSamples) {
    report.reject = PidAnalysisReject::TooFewSamples;
    return report.reject;
  }
  report.summary.analyzedSamples = end;
  report.summary.controlEndSeen = true;

  float minTemperature = std::numeric_limits<float>::infinity();
  float maxTemperature = -std::numeric_limits<float>::infinity();
  float minTargetValue = std::numeric_limits<float>::infinity();
  float maxTargetValue = -std::numeric_limits<float>::infinity();
  float minHeater = std::numeric_limits<float>::infinity();
  float maxHeater = -std::numeric_limits<float>::infinity();
  float minFan = std::numeric_limits<float>::infinity();
  float maxFan = -std::numeric_limits<float>::infinity();
  double baselineSum = 0.0;
  std::size_t baselineCount = 0U;
  std::size_t positive = 0U;
  std::size_t highDemand = 0U;
  std::size_t activeSamples = 0U;
  std::size_t saturated = 0U;
  std::uint32_t maximumGapMs = 0U;
  std::size_t gaps = 0U;
  bool gapTooLarge = false;
  for (std::size_t i = 0U; i < end; ++i) {
    const auto& sample = samples[i];
    if (!sample.sensorOk) { report.reject = PidAnalysisReject::SensorInvalid; return report.reject; }
    if (sample.fault != FaultCode::None) { report.reject = PidAnalysisReject::FaultPresent; return report.reject; }
    if (!finite(sample.temperatureC) || !finite(sample.targetC) || !percent(sample.heaterDemandPercent) ||
        !percent(sample.fanDemandPercent) || !percent(sample.fanAppliedPercent)) {
      report.reject = PidAnalysisReject::NonFiniteSample;
      return report.reject;
    }
    if (i > 0U) {
      const std::uint32_t dt = elapsed(sample.deviceTimeMs, samples[i - 1U].deviceTimeMs);
      if (dt == 0U || dt > kForwardLimitMs) { report.reject = PidAnalysisReject::NonMonotonicTime; return report.reject; }
      maximumGapMs = std::max(maximumGapMs, dt);
      if (dt > config.maximumGapMs) {
        ++gaps;
        gapTooLarge = true;
      }
      const bool responseWindow =
          samples[i].heaterDemandPercent >= config.minimumHeaterDemandPercent ||
          samples[i - 1U].heaterDemandPercent >= config.minimumHeaterDemandPercent;
      if (responseWindow && !paused(sample) && !paused(samples[i - 1U]) &&
          sample.temperatureC - samples[i - 1U].temperatureC >= config.minimumPositiveResponseC) {
        ++positive;
      }
    }
    if (paused(sample)) continue;
    ++activeSamples;
    minTemperature = std::min(minTemperature, sample.temperatureC);
    maxTemperature = std::max(maxTemperature, sample.temperatureC);
    minTargetValue = std::min(minTargetValue, sample.targetC);
    maxTargetValue = std::max(maxTargetValue, sample.targetC);
    minHeater = std::min(minHeater, sample.heaterDemandPercent);
    maxHeater = std::max(maxHeater, sample.heaterDemandPercent);
    minFan = std::min(minFan, sample.fanAppliedPercent);
    maxFan = std::max(maxFan, sample.fanAppliedPercent);
    if (sample.heaterDemandPercent >= config.minimumHeaterDemandPercent) ++highDemand;
    if (sample.heaterDemandPercent >= 99.0F) ++saturated;
    if (i < std::max<std::size_t>(4U, config.minimumSamples / 4U) || baselineCount == 0U) {
      baselineSum += sample.temperatureC;
      ++baselineCount;
    }
  }
  report.summary.durationMs = elapsed(samples[end - 1U].deviceTimeMs, samples[0].deviceTimeMs);
  report.summary.maximumGapMs = maximumGapMs;
  report.summary.baselineTemperatureC = baselineCount > 0U
      ? static_cast<float>(baselineSum / static_cast<double>(baselineCount))
      : samples[end - 1U].temperatureC;
  report.summary.finalTemperatureC = samples[end - 1U].temperatureC;
  report.summary.peakTemperatureC = maxTemperature;
  report.summary.targetSpanC = maxTargetValue - minTargetValue;
  report.summary.heaterSpanPercent = maxHeater - minHeater;
  report.summary.fanSpanPercent = maxFan - minFan;
  report.summary.positiveResponseSamples = positive;
  report.summary.heaterSamples = highDemand;
  report.summary.heaterSaturatedSamples = saturated;
  report.summary.gapCount = gaps;
  report.summary.pausedSamples = 0U;
  for (std::size_t i = 0U; i < end; ++i) {
    if (samples[i].paused || samples[i].state == RoastState::Paused) ++report.summary.pausedSamples;
  }
  if (report.summary.pausedSamples > 0U) warn(report.warnings, PidAnalysisWarning::PauseExcluded);
  if (gapTooLarge) {
    report.reject = PidAnalysisReject::GapTooLarge;
    return report.reject;
  }
  if (report.summary.targetSpanC < config.minimumTargetSpanC) {
    report.reject = PidAnalysisReject::TargetExcitationMissing; return report.reject;
  }
  if (report.summary.heaterSpanPercent < config.minimumHeaterVariationPercent || highDemand < 3U) {
    report.reject = PidAnalysisReject::HeaterExcitationMissing; return report.reject;
  }
  if (report.summary.fanSpanPercent < config.minimumFanVariationPercent) {
    warn(report.warnings, PidAnalysisWarning::FanExcitationWeak);
    report.reject = PidAnalysisReject::FanExcitationMissing; return report.reject;
  }
  if (highDemand > 0U && positive == 0U) {
    report.reject = PidAnalysisReject::HeaterResponseMissing; return report.reject;
  }
  if (saturated > 0U && activeSamples > 0U &&
      static_cast<float>(saturated) / static_cast<float>(activeSamples) >
          config.maximumSaturationFraction) {
    warn(report.warnings, PidAnalysisWarning::HeaterSaturated);
    report.reject = PidAnalysisReject::SaturationTooHigh; return report.reject;
  }
  if (report.summary.durationMs < config.minimumDurationMs) {
    report.reject = PidAnalysisReject::TooFewSamples; return report.reject;
  }

  const std::size_t minimumTrainingSamples =
      std::max<std::size_t>(8U, config.minimumSamples / 2U);
  const std::size_t minimumHoldoutSamples =
      std::max<std::size_t>(4U, config.minimumSamples / 4U);
  if (end < minimumTrainingSamples + minimumHoldoutSamples) {
    report.reject = PidAnalysisReject::FitNotIdentifiable; return report.reject;
  }
  const std::size_t requestedSplit = (end * 7U) / 10U;
  const std::size_t split = std::max(
      minimumTrainingSamples,
      std::min(end - minimumHoldoutSamples, requestedSplit));
  RegressionResult best{};
  std::uint32_t bestDelay = 0U;
  bool selectedDelay = false;
  double bestTrainingScore = std::numeric_limits<double>::infinity();
  const std::size_t innerSplit = std::max<std::size_t>(
      6U, (split * 7U) / 10U);
  for (std::size_t candidate = 0U; candidate < kProfileCalibrationMaximumDeadTimeCandidates;
       ++candidate) {
    const std::uint64_t delay64 = static_cast<std::uint64_t>(candidate) *
                                   config.deadTimeGridStepMs;
    if (delay64 > config.maximumDeadTimeMs) break;
    const std::uint32_t delay = static_cast<std::uint32_t>(delay64);
    const RegressionResult fit = regress(samples, 0U, split, innerSplit, delay,
                                         config.maximumGapMs, false);
    const double lossCoefficient = fit.coefficient[1];
    const double heaterGain = fit.coefficient[2];
    const double fanDisturbance = fit.coefficient[3];
    const double ambientTemperature = lossCoefficient > 0.0
        ? fit.coefficient[0] / lossCoefficient : std::numeric_limits<double>::quiet_NaN();
    const bool physicallyPlausible =
        fit.valid && std::isfinite(ambientTemperature) &&
        lossCoefficient >= static_cast<double>(kMinimumLossCoefficientPerSecond) &&
        lossCoefficient <= static_cast<double>(kMaximumLossCoefficientPerSecond) &&
        heaterGain >= static_cast<double>(kMinimumHeaterGainCPerPercent) &&
        heaterGain <= static_cast<double>(kMaximumHeaterGainCPerPercent) &&
        fanDisturbance >= static_cast<double>(kMinimumFanDisturbanceCPerPercent) &&
        fanDisturbance <= static_cast<double>(kMaximumFanDisturbanceCPerPercent) &&
        ambientTemperature >= static_cast<double>(kMinimumAmbientTemperatureC) &&
        ambientTemperature <= static_cast<double>(kMaximumAmbientTemperatureC) &&
        fit.r2 >= static_cast<double>(config.minimumFitR2);
    if (!physicallyPlausible) continue;
    double innerValidationR2 = 0.0;
    std::size_t innerValidationCount = 0U;
    const double innerValidationRmse = evaluateHoldout(
        samples, 0U, split, innerSplit, delay, config.maximumGapMs, fit,
        innerValidationR2, innerValidationCount);
    if (innerValidationCount < std::max<std::size_t>(4U, minimumHoldoutSamples / 2U) ||
        !std::isfinite(innerValidationRmse) || !std::isfinite(innerValidationR2)) continue;
    // Model selection is deliberately training-only. The untouched holdout
    // is evaluated exactly once after dead time and coefficients are fixed.
    const double trainingScore = innerValidationRmse + 0.25 * fit.rmse;
    if (!selectedDelay || trainingScore < bestTrainingScore ||
        (trainingScore == bestTrainingScore && fit.r2 > best.r2)) {
      selectedDelay = true;
      bestDelay = delay;
      bestTrainingScore = trainingScore;
      best.r2 = fit.r2;
    }
  }
  if (!selectedDelay) {
    report.reject = PidAnalysisReject::FitNotIdentifiable; return report.reject;
  }
  best = regress(samples, 0U, end, split, bestDelay, config.maximumGapMs, false);
  const double bestLossCoefficient = best.coefficient[1];
  const double bestHeaterGain = best.coefficient[2];
  const double bestFanDisturbance = best.coefficient[3];
  const double bestAmbientTemperature = bestLossCoefficient > 0.0
      ? best.coefficient[0] / bestLossCoefficient : std::numeric_limits<double>::quiet_NaN();
  const bool bestPhysicallyPlausible =
      best.valid && std::isfinite(bestAmbientTemperature) &&
      bestLossCoefficient >= static_cast<double>(kMinimumLossCoefficientPerSecond) &&
      bestLossCoefficient <= static_cast<double>(kMaximumLossCoefficientPerSecond) &&
      bestHeaterGain >= static_cast<double>(kMinimumHeaterGainCPerPercent) &&
      bestHeaterGain <= static_cast<double>(kMaximumHeaterGainCPerPercent) &&
      bestFanDisturbance >= static_cast<double>(kMinimumFanDisturbanceCPerPercent) &&
      bestFanDisturbance <= static_cast<double>(kMaximumFanDisturbanceCPerPercent) &&
      bestAmbientTemperature >= static_cast<double>(kMinimumAmbientTemperatureC) &&
      bestAmbientTemperature <= static_cast<double>(kMaximumAmbientTemperatureC) &&
      best.r2 >= static_cast<double>(config.minimumFitR2);
  if (!bestPhysicallyPlausible) {
    report.reject = PidAnalysisReject::FitNotIdentifiable; return report.reject;
  }
  double holdoutR2 = 0.0;
  std::size_t holdoutCount = 0U;
  const double holdoutRmse = evaluateHoldout(samples, 0U, end, split, bestDelay,
                                               config.maximumGapMs, best, holdoutR2, holdoutCount);

  if (best.r2 < static_cast<double>(config.minimumFitR2) ||
      holdoutCount < minimumHoldoutSamples ||
      !std::isfinite(holdoutRmse) || !std::isfinite(holdoutR2)) {
    report.reject = PidAnalysisReject::FitQualityInsufficient; return report.reject;
  }
  if (holdoutR2 < static_cast<double>(config.minimumHoldoutR2)) {
    report.reject = PidAnalysisReject::FitNotIdentifiable; return report.reject;
  }
  const double tauSeconds = 1.0 / best.coefficient[1];
  const double deadTimeSeconds = static_cast<double>(bestDelay) / 1000.0;
  const double lambdaSeconds = std::max(
      5.0, std::max(2.0 * deadTimeSeconds, tauSeconds * 0.05));
  const float rawSeedKp = static_cast<float>(
      1.0 / (best.coefficient[2] * (lambdaSeconds + deadTimeSeconds)));
  const float kpMinimum = std::max(0.05F, config.currentPid.kp * 0.5F);
  const float kpMaximum = std::max(kpMinimum, config.currentPid.kp * 1.5F);
  const float seedKp = clampFloat(rawSeedKp, kpMinimum, kpMaximum);
  report.model.valid = true;
  report.model.identifiable = true;
  report.model.deadTimeMs = bestDelay;
  report.model.thermalTimeConstantMs = static_cast<std::uint32_t>(std::clamp(
      tauSeconds * 1000.0, 1.0, 3'600'000.0));
  report.model.lossCoefficientPerSecond = static_cast<float>(best.coefficient[1]);
  report.model.heaterGainCPerPercent = static_cast<float>(best.coefficient[2]);
  report.model.fanDisturbanceCPerPercent = static_cast<float>(best.coefficient[3]);
  report.model.ambientTemperatureC = static_cast<float>(best.coefficient[0] / best.coefficient[1]);
  report.model.fitRmseCPerSecond = static_cast<float>(best.rmse);
  report.model.fitR2 = static_cast<float>(best.r2);
  report.model.holdoutRmseCPerSecond = static_cast<float>(holdoutRmse);
  report.model.holdoutR2 = static_cast<float>(holdoutR2);
  report.conservativeSeed = config.currentPid;
  report.conservativeSeed.kp = seedKp;
  const float seedKi = clampFloat(
      seedKp / static_cast<float>(std::max(1.0, tauSeconds)),
      0.0001F, std::max(0.0001F, config.currentPid.ki * 1.5F));
  report.conservativeSeed.ki = seedKi;
  report.conservativeSeed.kd = config.currentPid.kd;
  warn(report.warnings, PidAnalysisWarning::KdUnidentifiable);

  const ReplayResult current = replay(samples, end, split, config.maximumGapMs,
                                       report.model, config.currentPid, config);
  if (!current.metrics.valid) {
    report.reject = PidAnalysisReject::ReplayInvalid; return report.reject;
  }
  report.currentReplay = current.metrics;

  // Candidate search is bounded to the training prefix. Its replay never
  // sees holdout samples or their future target lookahead; the selected PID is
  // then replayed once over the untouched holdout for final acceptance.
  auto replayScore = [](const PidReplayMetrics& metrics) {
    return static_cast<double>(metrics.trackingRmseC) +
           0.15 * static_cast<double>(metrics.overshootC) +
           2.0 * static_cast<double>(metrics.saturationFraction) +
           0.01 * static_cast<double>(metrics.outputChangeRmsPercent);
  };
  PidConfig bestPid = report.conservativeSeed;
  ReplayResult trainingBestReplay = replay(samples, split, 1U, config.maximumGapMs,
                                           report.model, bestPid, config);
  double bestScore = trainingBestReplay.metrics.valid
      ? replayScore(trainingBestReplay.metrics) : std::numeric_limits<double>::infinity();
  const float kpFactors[5] = {0.75F, 0.90F, 1.0F, 1.10F, 1.25F};
  const float kiFactors[5] = {0.50F, 0.75F, 1.0F, 1.25F, 1.50F};
  static_assert(5U * 5U == kMaximumReplayCandidates);
  for (std::size_t kpIndex = 0U; kpIndex < 5U; ++kpIndex) {
    for (std::size_t kiIndex = 0U; kiIndex < 5U; ++kiIndex) {
      PidConfig candidate = report.conservativeSeed;
      candidate.kp = clampFloat(config.currentPid.kp * kpFactors[kpIndex], kpMinimum, kpMaximum);
      candidate.ki = clampFloat(seedKi * kiFactors[kiIndex], 0.0001F,
                                std::max(0.0001F, config.currentPid.ki * 1.5F));
      const ReplayResult replayed = replay(samples, split, 1U, config.maximumGapMs,
                                            report.model, candidate, config);
      if (!replayed.metrics.valid) continue;
      const double score = replayScore(replayed.metrics);
      if (score < bestScore) {
        bestScore = score;
        bestPid = candidate;
        trainingBestReplay = replayed;
      }
    }
  }
  (void)trainingBestReplay;
  const ReplayResult bestReplay = replay(samples, end, split, config.maximumGapMs,
                                         report.model, bestPid, config);
  if (!bestReplay.metrics.valid) {
    report.reject = PidAnalysisReject::ReplayInvalid; return report.reject;
  }
  report.proposedPid = bestPid;
  report.proposedReplay = bestReplay.metrics;
  const bool noWorseOnHoldout =
      report.proposedReplay.trackingRmseC <=
          report.currentReplay.trackingRmseC + kReplayMetricEpsilon &&
      report.proposedReplay.overshootC <=
          report.currentReplay.overshootC + kReplayMetricEpsilon &&
      report.proposedReplay.saturationFraction <=
          report.currentReplay.saturationFraction + kReplayMetricEpsilon;
  const bool strictlyBetter =
      report.proposedReplay.trackingRmseC + kReplayMetricEpsilon <
          report.currentReplay.trackingRmseC ||
      report.proposedReplay.overshootC + kReplayMetricEpsilon <
          report.currentReplay.overshootC ||
      report.proposedReplay.saturationFraction + kReplayMetricEpsilon <
          report.currentReplay.saturationFraction;
  if (!noWorseOnHoldout || !strictlyBetter || pidCloseEnough(report.proposedPid, report.currentPid)) {
    report.reject = PidAnalysisReject::HoldoutNotImproved;
    return report.reject;
  }
  report.valid = true;
  report.proposalAvailable = true;
  report.reject = PidAnalysisReject::None;
  return report.reject;
}

const char* pidAnalysisWarningName(PidAnalysisWarning warning) {
  switch (warning) {
    case PidAnalysisWarning::None: return "NONE";
    case PidAnalysisWarning::SamplesAggregated: return "SAMPLES_AGGREGATED";
    case PidAnalysisWarning::HeaterSaturated: return "HEATER_SATURATED";
    case PidAnalysisWarning::FanExcitationWeak: return "FAN_EXCITATION_WEAK";
    case PidAnalysisWarning::TargetExcitationWeak: return "TARGET_EXCITATION_WEAK";
    case PidAnalysisWarning::PauseExcluded: return "PAUSE_EXCLUDED";
    case PidAnalysisWarning::KdUnidentifiable: return "KD_UNIDENTIFIABLE";
  }
  return "UNKNOWN";
}

const char* pidAnalysisRejectName(PidAnalysisReject reject) {
  switch (reject) {
    case PidAnalysisReject::None: return "NONE";
    case PidAnalysisReject::InvalidConfig: return "INVALID_CONFIG";
    case PidAnalysisReject::PidProvenanceIncomplete: return "PID_PROVENANCE_INCOMPLETE";
    case PidAnalysisReject::EmptyTrace: return "EMPTY_TRACE";
    case PidAnalysisReject::TooFewSamples: return "TOO_FEW_SAMPLES";
    case PidAnalysisReject::TooManySamples: return "TOO_MANY_SAMPLES";
    case PidAnalysisReject::SensorInvalid: return "SENSOR_INVALID";
    case PidAnalysisReject::FaultPresent: return "FAULT_PRESENT";
    case PidAnalysisReject::NonFiniteSample: return "NON_FINITE_SAMPLE";
    case PidAnalysisReject::NonMonotonicTime: return "NON_MONOTONIC_TIME";
    case PidAnalysisReject::GapTooLarge: return "GAP_TOO_LARGE";
    case PidAnalysisReject::EndMarkerMissing: return "END_MARKER_MISSING";
    case PidAnalysisReject::TargetExcitationMissing: return "TARGET_EXCITATION_MISSING";
    case PidAnalysisReject::HeaterExcitationMissing: return "HEATER_EXCITATION_MISSING";
    case PidAnalysisReject::FanExcitationMissing: return "FAN_EXCITATION_MISSING";
    case PidAnalysisReject::HeaterResponseMissing: return "HEATER_RESPONSE_MISSING";
    case PidAnalysisReject::SaturationTooHigh: return "SATURATION_TOO_HIGH";
    case PidAnalysisReject::FitNotIdentifiable: return "FIT_NOT_IDENTIFIABLE";
    case PidAnalysisReject::FitQualityInsufficient: return "FIT_QUALITY_INSUFFICIENT";
    case PidAnalysisReject::HoldoutNotImproved: return "HOLDOUT_NOT_IMPROVED";
    case PidAnalysisReject::ReplayInvalid: return "REPLAY_INVALID";
  }
  return "UNKNOWN";
}

const char* profileCalibrationSessionStatusName(ProfileCalibrationSessionStatus status) {
  switch (status) {
    case ProfileCalibrationSessionStatus::Idle: return "IDLE";
    case ProfileCalibrationSessionStatus::RunningProfile: return "RUNNING_PROFILE";
    case ProfileCalibrationSessionStatus::Analyzing: return "ANALYZING";
    case ProfileCalibrationSessionStatus::Result: return "RESULT";
    case ProfileCalibrationSessionStatus::Rejected: return "REJECTED";
  }
  return "UNKNOWN";
}

}  // namespace coffeeroast
