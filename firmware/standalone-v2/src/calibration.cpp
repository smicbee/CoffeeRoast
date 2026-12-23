#include "coffeeroast/calibration.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace coffeeroast {
PersistentBatchFanCalibration defaultMachineCalibration(FanControlMode mode) {
  PersistentBatchFanCalibration calibration{};
  calibration.fan = {true, 100U,
      mode == FanControlMode::EscServoPwmOpenLoop ? 30.0F : 100.0F,
      5.0F, 30.0F};
  calibration.report.valid = true;
  calibration.report.mode = CalibrationMode::ThermalStep;
  // One sample denotes manual/default configuration, not a measured report.
  calibration.report.sampleCount = 1U;
  return calibration;
}

PidConfig machinePidOrDefault(const PersistentBatchFanCalibration& calibration) {
  if (validPersistentBatchFanCalibration(calibration) &&
      calibration.report.mode == CalibrationMode::ThermalStep) {
    return calibration.report.suggestedPid;
  }
  return PidConfig{};
}

namespace {

constexpr std::uint32_t kMaximumForwardDeltaMs = 0x7FFFFFFFU;

bool finitePercent(float value) {
  return std::isfinite(value) && value >= 0.0F && value <= 100.0F;
}

bool validConfig(const CalibrationConfig& config) {
  return std::isfinite(config.maximumStartTemperatureC) &&
         std::isfinite(config.maximumTestTemperatureC) &&
         std::isfinite(config.responseDeltaC) &&
         config.maximumStartTemperatureC >= -20.0F &&
         config.maximumTestTemperatureC > config.maximumStartTemperatureC &&
         config.maximumTestTemperatureC <= 250.0F &&
         config.responseDeltaC > 0.0F && config.responseDeltaC <= 20.0F &&
         finitePercent(config.minimumHeaterPercent) && config.minimumHeaterPercent > 0.0F &&
         std::isfinite(config.fanSettledRatio) && config.fanSettledRatio > 0.0F &&
         config.fanSettledRatio <= 1.0F && config.maximumSupervisionGapMs > 0U &&
         std::isfinite(config.maximumFanPercent) &&
         config.maximumFanPercent >= 5.0F && config.maximumFanPercent <= 100.0F &&
         config.maximumSupervisionGapMs <= kMaximumForwardDeltaMs &&
         config.minimumHeatingSamples >= 4U;
}

bool validPlan(const CalibrationPlan& plan, const CalibrationConfig& config,
               CalibrationMode mode) {
  if (!finitePercent(plan.fanPercent) || plan.fanPercent < 5.0F ||
      plan.fanPercent > config.maximumFanPercent ||
      plan.fanRampMs == 0U || plan.baselineMs == 0U || plan.samplePeriodMs == 0U) {
    return false;
  }
  if (mode == CalibrationMode::ThermalStep &&
      (!finitePercent(plan.heaterPercent) ||
       plan.heaterPercent < config.minimumHeaterPercent || plan.heaterPercent > 50.0F ||
       plan.heatingMs == 0U || plan.minimumCoolingMs == 0U)) {
    return false;
  }
  if (mode == CalibrationMode::HeaterPulse &&
      (plan.durationMode != CalibrationDurationMode::Bounded ||
       plan.heaterPercent != 5.0F || plan.heatingMs != 5'000U ||
       plan.minimumCoolingMs == 0U)) return false;
  if (plan.durationMode == CalibrationDurationMode::Unlimited) return true;
  const std::uint64_t activeDuration = mode == CalibrationMode::FanOnly
      ? static_cast<std::uint64_t>(plan.fanRampMs) + plan.baselineMs
      : static_cast<std::uint64_t>(plan.fanRampMs) + plan.baselineMs +
            plan.heatingMs + plan.minimumCoolingMs;
  const std::uint64_t maximumSamples =
      static_cast<std::uint64_t>(plan.maximumTotalMs) / plan.samplePeriodMs + 2U;
  if (plan.maximumTotalMs < activeDuration ||
      maximumSamples > CalibrationRunner::kMaximumSamples) return false;
  if (mode != CalibrationMode::ThermalStep) return true;
  const std::uint64_t heatingSamples =
      static_cast<std::uint64_t>(plan.heatingMs) / plan.samplePeriodMs + 1U;
  return heatingSamples >= config.minimumHeatingSamples;
}

std::uint32_t forwardDelta(std::uint32_t later, std::uint32_t earlier) {
  return later - earlier;
}

bool validCalibrationMode(CalibrationMode mode) {
  return mode == CalibrationMode::FanOnly ||
         mode == CalibrationMode::ThermalStep ||
         mode == CalibrationMode::HeaterPulse;
}

bool validCalibrationDurationMode(CalibrationDurationMode mode) {
  return mode == CalibrationDurationMode::Bounded ||
         mode == CalibrationDurationMode::Unlimited;
}

float clampFloat(float value, float minimum, float maximum) {
  return std::max(minimum, std::min(maximum, value));
}

constexpr std::uint32_t kPersistentCalibrationMagic = 0x43524341U;
constexpr std::uint16_t kLegacyPersistentCalibrationSchema = 1U;
constexpr std::uint16_t kMilliPersistentCalibrationSchema = 2U;
constexpr std::uint16_t kPersistentCalibrationSchema = 3U;
constexpr std::size_t kLegacyPersistentCalibrationCrcOffset = 72U;
constexpr std::size_t kPersistentCalibrationCrcOffset = 80U;

void putU16(PersistentBatchFanCalibrationRecord& record, std::size_t offset,
            std::uint16_t value) {
  record[offset] = static_cast<std::uint8_t>(value & 0xFFU);
  record[offset + 1U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
}

void putU32(PersistentBatchFanCalibrationRecord& record, std::size_t offset,
            std::uint32_t value) {
  for (std::size_t byte = 0U; byte < 4U; ++byte) {
    record[offset + byte] =
        static_cast<std::uint8_t>((value >> (byte * 8U)) & 0xFFU);
  }
}

void putI32(PersistentBatchFanCalibrationRecord& record, std::size_t offset,
            std::int32_t value) {
  putU32(record, offset, static_cast<std::uint32_t>(value));
}

void putI64(PersistentBatchFanCalibrationRecord& record, std::size_t offset,
            std::int64_t value) {
  for (std::size_t byte = 0U; byte < 8U; ++byte) {
    record[offset + byte] = static_cast<std::uint8_t>(
        static_cast<std::uint64_t>(value) >> (byte * 8U));
  }
}

std::uint16_t getU16(const std::uint8_t* data, std::size_t offset) {
  return static_cast<std::uint16_t>(data[offset]) |
         (static_cast<std::uint16_t>(data[offset + 1U]) << 8U);
}

std::uint32_t getU32(const std::uint8_t* data, std::size_t offset) {
  std::uint32_t value = 0U;
  for (std::size_t byte = 0U; byte < 4U; ++byte) {
    value |= static_cast<std::uint32_t>(data[offset + byte]) << (byte * 8U);
  }
  return value;
}

std::int32_t getI32(const std::uint8_t* data, std::size_t offset) {
  return static_cast<std::int32_t>(getU32(data, offset));
}

std::int64_t getI64(const std::uint8_t* data, std::size_t offset) {
  std::uint64_t value = 0U;
  for (std::size_t byte = 0U; byte < 8U; ++byte) {
    value |= static_cast<std::uint64_t>(data[offset + byte]) << (byte * 8U);
  }
  return static_cast<std::int64_t>(value);
}

std::uint32_t persistentCalibrationCrc32(const std::uint8_t* data, std::size_t crcOffset) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < crcOffset; ++index) {
    crc ^= data[index];
    for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

}  // namespace

CalibrationError validateCalibrationPreflight(const CalibrationPreflight& preflight,
                                               const CalibrationConfig& config) {
  if (!validConfig(config)) return CalibrationError::InvalidConfig;
  if (!preflight.operatorConfirmed) return CalibrationError::ConfirmationRequired;
  if (!preflight.roasterPrepared || !preflight.ventilationReady ||
      !preflight.emergencyStopReachable) {
    return CalibrationError::PreparationRequired;
  }
  if (!preflight.controllerQuiescent) return CalibrationError::ControllerBusy;
  if (!preflight.sensorOk || !std::isfinite(preflight.temperatureC)) {
    return CalibrationError::SensorInvalid;
  }
  if (preflight.temperatureC < -20.0F ||
      preflight.temperatureC > config.maximumStartTemperatureC) {
    return CalibrationError::TemperatureUnsafe;
  }
  return CalibrationError::None;
}

bool validBatchFanCalibration(const BatchFanCalibration& calibration) {
  return calibration.valid &&
         calibration.anchorBeanMassG >= kMinimumBatchMassG &&
         calibration.anchorBeanMassG <= kCalibrationAnchorMaximumBeanMassG &&
         std::isfinite(calibration.anchorFanPercent) &&
         std::isfinite(calibration.minimumFanPercent) &&
         std::isfinite(calibration.fallbackFanPercent) &&
         calibration.minimumFanPercent >= 5.0F &&
         calibration.minimumFanPercent <= calibration.anchorFanPercent &&
         calibration.fallbackFanPercent >= 5.0F &&
         calibration.fallbackFanPercent <= calibration.anchorFanPercent &&
         calibration.anchorFanPercent >= calibration.minimumFanPercent &&
         calibration.anchorFanPercent <= 100.0F;
}

float scaledBatchFanPercent(const BatchFanCalibration& calibration,
                            std::uint16_t beanMassG) {
  const float fallback = std::isfinite(calibration.fallbackFanPercent) &&
          calibration.fallbackFanPercent >= 5.0F &&
          calibration.fallbackFanPercent <= 100.0F
      ? calibration.fallbackFanPercent
      : 30.0F;
  if (beanMassG == 0U) return fallback;
  if (!validBatchFanCalibration(calibration)) return fallback;
  // The calibrated anchor is an absolute command at anchorBeanMassG.  Scale
  // proportionally for the complete supported batch range, then apply the
  // independent safety floor and the hard command ceiling.
  const float scaled = calibration.anchorFanPercent *
      static_cast<float>(beanMassG) /
      static_cast<float>(calibration.anchorBeanMassG);
  return clampFloat(scaled, calibration.minimumFanPercent, 100.0F);
}

bool validPersistentBatchFanCalibration(
    const PersistentBatchFanCalibration& calibration) {
  const auto& report = calibration.report;
  const auto& pid = report.suggestedPid;
  const bool modeValid = isCalibrationPersistenceEligible(report.mode);
  return validBatchFanCalibration(calibration.fan) && report.valid &&
         modeValid && report.sampleCount > 0U &&
         report.sampleCount <= CalibrationRunner::kMaximumSamples &&
         std::isfinite(report.baselineTemperatureC) &&
         report.baselineTemperatureC >= -20.0F && report.baselineTemperatureC <= 450.0F &&
         std::isfinite(report.peakTemperatureC) &&
         report.peakTemperatureC >= -20.0F && report.peakTemperatureC <= 450.0F &&
         report.deadTimeMs <= 3'600'000U && report.fanRampMs <= 3'600'000U &&
         std::isfinite(report.heatingRateCPerMin) &&
         std::fabs(report.heatingRateCPerMin) <= 1'000.0F &&
         std::isfinite(report.processGainCPerPercent) &&
         std::fabs(report.processGainCPerPercent) <= 100.0F &&
         std::isfinite(pid.kp) && pid.kp >= 0.0F && pid.kp <= 100.0F &&
         std::isfinite(pid.ki) && pid.ki >= 0.0F && pid.ki <= 100.0F &&
         std::isfinite(pid.kd) && pid.kd >= 0.0F && pid.kd <= 1'000.0F &&
         std::isfinite(pid.derivativeFilter) && pid.derivativeFilter >= 0.0F &&
         pid.derivativeFilter <= 1.0F && pid.futureMs <= 600'000U &&
         std::isfinite(pid.integralMin) && std::isfinite(pid.integralMax) &&
         pid.integralMin >= -100'000.0F && pid.integralMax <= 100'000.0F &&
         pid.integralMin <= pid.integralMax;
}

bool encodePersistentBatchFanCalibration(
    const PersistentBatchFanCalibration& calibration,
    PersistentBatchFanCalibrationRecord& record) {
  if (!validPersistentBatchFanCalibration(calibration)) return false;
  record.fill(0U);
  putU32(record, 0U, kPersistentCalibrationMagic);
  putU16(record, 4U, kPersistentCalibrationSchema);
  putU16(record, 8U, calibration.fan.anchorBeanMassG);
  putU16(record, 10U, static_cast<std::uint16_t>(
      std::lround(calibration.fan.anchorFanPercent * 100.0F)));
  record[12U] = 1U;
  record[13U] = static_cast<std::uint8_t>(calibration.report.mode);
  putU16(record, 14U, static_cast<std::uint16_t>(calibration.report.sampleCount));
  putI32(record, 16U, static_cast<std::int32_t>(
      std::lround(calibration.report.baselineTemperatureC * 1000.0F)));
  putI32(record, 20U, static_cast<std::int32_t>(
      std::lround(calibration.report.peakTemperatureC * 1000.0F)));
  putU32(record, 24U, calibration.report.deadTimeMs);
  putU32(record, 28U, calibration.report.fanRampMs);
  putI32(record, 32U, static_cast<std::int32_t>(
      std::lround(calibration.report.heatingRateCPerMin * 1000.0F)));
  putI32(record, 36U, static_cast<std::int32_t>(
      std::lround(calibration.report.processGainCPerPercent * 1'000'000.0F)));
  putI32(record, 40U, static_cast<std::int32_t>(
      std::lround(calibration.report.suggestedPid.kp * 1'000'000.0F)));
  putI32(record, 44U, static_cast<std::int32_t>(
      std::lround(calibration.report.suggestedPid.ki * 1'000'000.0F)));
  putI32(record, 48U, static_cast<std::int32_t>(
      std::lround(calibration.report.suggestedPid.kd * 1'000'000.0F)));
  putI32(record, 52U, static_cast<std::int32_t>(
      std::lround(calibration.report.suggestedPid.derivativeFilter * 1'000'000.0F)));
  putU32(record, 56U, calibration.report.suggestedPid.futureMs);
  putI64(record, 60U, static_cast<std::int64_t>(
      std::llround(static_cast<double>(calibration.report.suggestedPid.integralMin) * 1'000'000.0)));
  putI64(record, 68U, static_cast<std::int64_t>(
      std::llround(static_cast<double>(calibration.report.suggestedPid.integralMax) * 1'000'000.0)));
  putU16(record, 76U, static_cast<std::uint16_t>(
      std::lround(calibration.fan.minimumFanPercent * 100.0F)));
  putU16(record, 78U, static_cast<std::uint16_t>(
      std::lround(calibration.fan.fallbackFanPercent * 100.0F)));
  putU32(record, kPersistentCalibrationCrcOffset,
         persistentCalibrationCrc32(record.data(), kPersistentCalibrationCrcOffset));
  return true;
}

bool decodePersistentBatchFanCalibration(
    const std::uint8_t* data, std::size_t size,
    PersistentBatchFanCalibration& calibration) {
  if (data == nullptr ||
      (size != kPersistentBatchFanCalibrationRecordSize && size != 76U) ||
      getU32(data, 0U) != kPersistentCalibrationMagic || getU16(data, 6U) != 0U ||
      data[12U] != 1U ||
      data[13U] > static_cast<std::uint8_t>(CalibrationMode::ThermalStep)) {
    return false;
  }
  const std::uint16_t schema = getU16(data, 4U);
  const bool legacyMilli = schema == kLegacyPersistentCalibrationSchema ||
                           schema == kMilliPersistentCalibrationSchema;
  if ((!legacyMilli && schema != kPersistentCalibrationSchema) ||
      (schema == kPersistentCalibrationSchema && size != kPersistentBatchFanCalibrationRecordSize) ||
      (legacyMilli && size != 76U)) return false;
  const std::size_t crcOffset = legacyMilli ? kLegacyPersistentCalibrationCrcOffset
                                            : kPersistentCalibrationCrcOffset;
  if (getU32(data, crcOffset) != persistentCalibrationCrc32(data, crcOffset)) return false;
  PersistentBatchFanCalibration candidate{};
  candidate.fan.valid = true;
  candidate.fan.anchorBeanMassG = getU16(data, 8U);
  candidate.fan.anchorFanPercent = static_cast<float>(getU16(data, 10U)) / 100.0F;
  if (schema == kPersistentCalibrationSchema || schema == kMilliPersistentCalibrationSchema) {
    const std::size_t fanOffset = schema == kPersistentCalibrationSchema ? 76U : 68U;
    candidate.fan.minimumFanPercent = static_cast<float>(getU16(data, fanOffset)) / 100.0F;
    candidate.fan.fallbackFanPercent = static_cast<float>(getU16(data, fanOffset + 2U)) / 100.0F;
    candidate.fan.minimumFanPercent =
        std::min(candidate.fan.minimumFanPercent, candidate.fan.anchorFanPercent);
    candidate.fan.fallbackFanPercent =
        std::min(candidate.fan.fallbackFanPercent, candidate.fan.anchorFanPercent);
  } else {
    if (getU32(data, 68U) != 0U) return false;
    candidate.fan.minimumFanPercent = std::min(5.0F, candidate.fan.anchorFanPercent);
    candidate.fan.fallbackFanPercent = std::min(30.0F, candidate.fan.anchorFanPercent);
  }
  candidate.report.valid = true;
  candidate.report.mode = static_cast<CalibrationMode>(data[13U]);
  candidate.report.sampleCount = getU16(data, 14U);
  candidate.report.baselineTemperatureC = static_cast<float>(getI32(data, 16U)) / 1000.0F;
  candidate.report.peakTemperatureC = static_cast<float>(getI32(data, 20U)) / 1000.0F;
  candidate.report.deadTimeMs = getU32(data, 24U);
  candidate.report.fanRampMs = getU32(data, 28U);
  candidate.report.heatingRateCPerMin = static_cast<float>(getI32(data, 32U)) / 1000.0F;
  candidate.report.processGainCPerPercent =
      static_cast<float>(getI32(data, 36U)) / 1'000'000.0F;
  candidate.report.suggestedPid.kp = static_cast<float>(getI32(data, 40U)) / 1'000'000.0F;
  candidate.report.suggestedPid.ki = static_cast<float>(getI32(data, 44U)) / 1'000'000.0F;
  candidate.report.suggestedPid.kd = static_cast<float>(getI32(data, 48U)) / 1'000'000.0F;
  candidate.report.suggestedPid.derivativeFilter =
      static_cast<float>(getI32(data, 52U)) / 1'000'000.0F;
  candidate.report.suggestedPid.futureMs = getU32(data, 56U);
  if (schema == kPersistentCalibrationSchema) {
    candidate.report.suggestedPid.integralMin = static_cast<float>(
        static_cast<double>(getI64(data, 60U)) / 1'000'000.0);
    candidate.report.suggestedPid.integralMax = static_cast<float>(
        static_cast<double>(getI64(data, 68U)) / 1'000'000.0);
  } else {
    candidate.report.suggestedPid.integralMin = static_cast<float>(getI32(data, 60U)) / 1000.0F;
    candidate.report.suggestedPid.integralMax = static_cast<float>(getI32(data, 64U)) / 1000.0F;
  }
  if (!validPersistentBatchFanCalibration(candidate)) return false;
  calibration = candidate;
  return true;
}

CalibrationError analyzeFanCalibration(const CalibrationSample* samples, std::size_t count,
                                       const CalibrationConfig& config,
                                       CalibrationReport& report) {
  report = {};
  report.mode = CalibrationMode::FanOnly;
  if (!validConfig(config)) return CalibrationError::InvalidConfig;
  if (samples == nullptr || count < 3U) return CalibrationError::InsufficientSamples;

  float temperatureSum = 0.0F;
  float peakTemperatureC = -std::numeric_limits<float>::infinity();
  std::size_t fanStepStart = count;
  std::uint32_t fanRampMs = 0U;
  for (std::size_t index = 0U; index < count; ++index) {
    const auto& sample = samples[index];
    if (!sample.sensorOk || !std::isfinite(sample.temperatureC)) {
      return CalibrationError::SensorInvalid;
    }
    if (!finitePercent(sample.fanDemandPercent) ||
        !finitePercent(sample.fanAppliedPercent) ||
        sample.heaterDemandPercent != 0.0F) {
      return CalibrationError::InvalidSample;
    }
    if (index > 0U) {
      const std::uint32_t deltaMs = forwardDelta(sample.deviceTimeMs,
                                                  samples[index - 1U].deviceTimeMs);
      if (deltaMs == 0U || deltaMs > kMaximumForwardDeltaMs) {
        return CalibrationError::NonMonotonicTime;
      }
      if (fanStepStart == count &&
          sample.fanDemandPercent > samples[index - 1U].fanDemandPercent + 5.0F) {
        fanStepStart = index;
      }
    }
    temperatureSum += sample.temperatureC;
    peakTemperatureC = std::max(peakTemperatureC, sample.temperatureC);
  }
  if (fanStepStart == count) return CalibrationError::InsufficientResponse;
  const float settledThreshold = samples[fanStepStart].fanDemandPercent *
                                 config.fanSettledRatio;
  bool settled = false;
  for (std::size_t index = fanStepStart; index < count; ++index) {
    if (samples[index].fanAppliedPercent >= settledThreshold) {
      fanRampMs = forwardDelta(samples[index].deviceTimeMs,
                               samples[fanStepStart].deviceTimeMs);
      settled = true;
      break;
    }
  }
  if (!settled) return CalibrationError::InsufficientResponse;

  report.valid = true;
  report.sampleCount = count;
  report.baselineTemperatureC = temperatureSum / static_cast<float>(count);
  report.peakTemperatureC = peakTemperatureC;
  report.fanRampMs = fanRampMs;
  report.suggestedPid.kp = 0.0F;
  report.suggestedPid.ki = 0.0F;
  report.suggestedPid.kd = 0.0F;
  return CalibrationError::None;
}

CalibrationError analyzeCalibration(const CalibrationSample* samples, std::size_t count,
                                    const CalibrationConfig& config, CalibrationReport& report) {
  report = {};
  report.mode = CalibrationMode::ThermalStep;
  if (!validConfig(config)) return CalibrationError::InvalidConfig;
  if (samples == nullptr || count < config.minimumHeatingSamples + 3U) {
    return CalibrationError::InsufficientSamples;
  }

  if (!samples[0].operatorPresent) return CalibrationError::SupervisionLost;
  std::uint32_t lastSupervisionMs = samples[0].deviceTimeMs;
  float peakTemperatureC = -std::numeric_limits<float>::infinity();
  for (std::size_t index = 0U; index < count; ++index) {
    const auto& sample = samples[index];
    if (!sample.sensorOk || !std::isfinite(sample.temperatureC)) {
      return CalibrationError::SensorInvalid;
    }
    if (!finitePercent(sample.heaterDemandPercent) || !finitePercent(sample.fanDemandPercent) ||
        !finitePercent(sample.fanAppliedPercent) || sample.temperatureC < -20.0F) {
      return CalibrationError::InvalidSample;
    }
    if (sample.temperatureC > config.maximumTestTemperatureC) {
      return CalibrationError::TemperatureUnsafe;
    }
    if (index > 0U) {
      const std::uint32_t deltaMs = forwardDelta(sample.deviceTimeMs,
                                                  samples[index - 1U].deviceTimeMs);
      if (deltaMs == 0U || deltaMs > kMaximumForwardDeltaMs) {
        return CalibrationError::NonMonotonicTime;
      }
    }
    if (sample.operatorPresent) lastSupervisionMs = sample.deviceTimeMs;
    const std::uint32_t supervisionGapMs = forwardDelta(sample.deviceTimeMs, lastSupervisionMs);
    if (supervisionGapMs > config.maximumSupervisionGapMs) {
      return CalibrationError::SupervisionLost;
    }
    peakTemperatureC = std::max(peakTemperatureC, sample.temperatureC);
  }

  std::size_t heaterStart = count;
  std::size_t heaterEnd = 0U;
  for (std::size_t index = 0U; index < count; ++index) {
    if (samples[index].heaterDemandPercent >= config.minimumHeaterPercent) {
      if (heaterStart == count) heaterStart = index;
      heaterEnd = index;
    }
  }
  if (heaterStart < 2U || heaterStart == count || heaterEnd <= heaterStart ||
      heaterEnd - heaterStart + 1U < config.minimumHeatingSamples) {
    return CalibrationError::InsufficientResponse;
  }

  double baselineSum = 0.0;
  for (std::size_t index = 0U; index < heaterStart; ++index) {
    baselineSum += static_cast<double>(samples[index].temperatureC);
  }
  const float baselineTemperatureC = static_cast<float>(
      baselineSum / static_cast<double>(heaterStart));

  std::size_t responseStart = count;
  for (std::size_t index = heaterStart; index <= heaterEnd; ++index) {
    if (samples[index].temperatureC >= baselineTemperatureC + config.responseDeltaC) {
      responseStart = index;
      break;
    }
  }
  if (responseStart == count || heaterEnd - responseStart + 1U < config.minimumHeatingSamples) {
    return CalibrationError::InsufficientResponse;
  }

  std::size_t fanStepStart = count;
  std::uint32_t fanRampMs = 0U;
  for (std::size_t index = 1U; index < count; ++index) {
    if (samples[index].fanDemandPercent > samples[index - 1U].fanDemandPercent + 5.0F) {
      fanStepStart = index;
      break;
    }
  }
  if (fanStepStart != count) {
    const float settledThreshold = samples[fanStepStart].fanDemandPercent * config.fanSettledRatio;
    for (std::size_t index = fanStepStart; index < count; ++index) {
      if (samples[index].fanAppliedPercent >= settledThreshold) {
        fanRampMs = forwardDelta(samples[index].deviceTimeMs,
                                 samples[fanStepStart].deviceTimeMs);
        break;
      }
    }
  }

  const std::uint32_t regressionStartMs = samples[responseStart].deviceTimeMs;
  double sumX = 0.0;
  double sumY = 0.0;
  double sumXX = 0.0;
  double sumXY = 0.0;
  double heaterSum = 0.0;
  std::size_t regressionCount = 0U;
  for (std::size_t index = responseStart; index <= heaterEnd; ++index) {
    if (samples[index].heaterDemandPercent < config.minimumHeaterPercent) continue;
    const double x = static_cast<double>(forwardDelta(samples[index].deviceTimeMs,
                                                       regressionStartMs)) / 1000.0;
    const double y = static_cast<double>(samples[index].temperatureC);
    sumX += x;
    sumY += y;
    sumXX += x * x;
    sumXY += x * y;
    heaterSum += static_cast<double>(samples[index].heaterDemandPercent);
    ++regressionCount;
  }
  if (regressionCount < config.minimumHeatingSamples) {
    return CalibrationError::InsufficientResponse;
  }
  const double n = static_cast<double>(regressionCount);
  const double denominator = n * sumXX - sumX * sumX;
  if (!std::isfinite(denominator) || denominator <= 0.0) {
    return CalibrationError::InsufficientResponse;
  }
  const double slopeCPerSecond = (n * sumXY - sumX * sumY) / denominator;
  if (!std::isfinite(slopeCPerSecond) || slopeCPerSecond <= 0.0) {
    return CalibrationError::InsufficientResponse;
  }

  const float observedDeltaC = samples[heaterEnd].temperatureC - baselineTemperatureC;
  const float averageHeaterPercent = static_cast<float>(heaterSum / n);
  if (!std::isfinite(observedDeltaC) || observedDeltaC <= config.responseDeltaC ||
      averageHeaterPercent <= 0.0F) {
    return CalibrationError::InsufficientResponse;
  }
  const float processGain = observedDeltaC / averageHeaterPercent;
  if (!std::isfinite(processGain) || processGain <= 0.0F) {
    return CalibrationError::InsufficientResponse;
  }

  const float tauTargetC = baselineTemperatureC + observedDeltaC * 0.632F;
  std::uint32_t tauMs = forwardDelta(samples[heaterEnd].deviceTimeMs,
                                     samples[responseStart].deviceTimeMs);
  for (std::size_t index = responseStart; index <= heaterEnd; ++index) {
    if (samples[index].temperatureC >= tauTargetC) {
      tauMs = forwardDelta(samples[index].deviceTimeMs,
                           samples[responseStart].deviceTimeMs);
      break;
    }
  }

  const std::uint32_t deadTimeMs = forwardDelta(samples[responseStart].deviceTimeMs,
                                                samples[heaterStart].deviceTimeMs);
  const float tauSeconds = std::max(1.0F, static_cast<float>(tauMs) / 1000.0F);
  const float thetaSeconds = std::max(0.25F, static_cast<float>(deadTimeMs) / 1000.0F);
  const float lambdaSeconds = std::max(thetaSeconds, tauSeconds);
  PidConfig suggested{};
  suggested.kp = clampFloat(tauSeconds /
                                (processGain * (lambdaSeconds + thetaSeconds)),
                            0.05F, 10.0F);
  suggested.ki = clampFloat(suggested.kp /
                                std::max(1.0F, tauSeconds + 0.5F * thetaSeconds),
                            0.0001F, 5.0F);
  suggested.kd = clampFloat(suggested.kp *
                                ((tauSeconds * thetaSeconds) /
                                 (2.0F * tauSeconds + thetaSeconds)),
                            0.0F, 50.0F);

  report.valid = true;
  report.sampleCount = count;
  report.baselineTemperatureC = baselineTemperatureC;
  report.peakTemperatureC = peakTemperatureC;
  report.deadTimeMs = deadTimeMs;
  report.fanRampMs = fanRampMs;
  report.heatingRateCPerMin = static_cast<float>(slopeCPerSecond * 60.0);
  report.processGainCPerPercent = processGain;
  report.suggestedPid = suggested;
  return CalibrationError::None;
}

bool CalibrationRunner::active() const {
  return phase_ == CalibrationPhase::FanRamp || phase_ == CalibrationPhase::Baseline ||
         phase_ == CalibrationPhase::Heating || phase_ == CalibrationPhase::Cooling;
}

CalibrationError CalibrationRunner::start(std::uint32_t nowMs,
                                          const CalibrationPreflight& preflight,
                                          const CalibrationConfig& config,
                                          const CalibrationPlan& plan,
                                          CalibrationMode mode) {
  if (active() || requiresCooling()) return CalibrationError::ControllerBusy;
  if (!validCalibrationMode(mode) || !validCalibrationDurationMode(plan.durationMode)) {
    error_ = CalibrationError::InvalidConfig;
    phase_ = CalibrationPhase::Failed;
    return error_;
  }
  report_ = {};
  report_.mode = mode;
  samples_.fill({});
  sampleCount_ = 0U;
  sampleStarted_ = false;
  supervisionPulse_ = false;
  lastTickMs_ = nowMs;
  coolingStartedMs_ = nowMs;
  coolingRequired_ = false;
  coolingStartPending_ = false;
  mode_ = mode;
  error_ = validateCalibrationPreflight(preflight, config);
  if (error_ == CalibrationError::None && !validPlan(plan, config, mode)) {
    error_ = CalibrationError::InvalidConfig;
  }
  if (error_ != CalibrationError::None) {
    phase_ = CalibrationPhase::Failed;
    return error_;
  }
  config_ = config;
  plan_ = plan;
  startedMs_ = nowMs;
  lastSampleMs_ = nowMs;
  lastSupervisionMs_ = nowMs;
  supervisionPulse_ = true;
  phase_ = CalibrationPhase::FanRamp;
  return CalibrationError::None;
}

void CalibrationRunner::supervise(std::uint32_t nowMs) {
  if (!active()) return;
  lastSupervisionMs_ = nowMs;
  supervisionPulse_ = true;
}

bool CalibrationRunner::updateFanPercent(float fanPercent) {
  if (!active() || mode_ != CalibrationMode::FanOnly ||
      !finitePercent(fanPercent) || fanPercent < 5.0F ||
      fanPercent > config_.maximumFanPercent) {
    return false;
  }
  plan_.fanPercent = fanPercent;
  return true;
}

bool CalibrationRunner::record(std::uint32_t nowMs, float temperatureC, bool sensorOk,
                               float heaterDemandPercent, float fanDemandPercent,
                               float fanAppliedPercent) {
  if (sampleStarted_ && forwardDelta(nowMs, lastSampleMs_) < plan_.samplePeriodMs) {
    return true;
  }
  if (!std::isfinite(temperatureC) ||
      !finitePercent(heaterDemandPercent) || !finitePercent(fanDemandPercent) ||
      !finitePercent(fanAppliedPercent)) {
    return false;
  }
  if (sampleCount_ >= samples_.size()) {
    if (plan_.durationMode != CalibrationDurationMode::Unlimited) return false;
    supervisionPulse_ = false;
    lastSampleMs_ = nowMs;
    sampleStarted_ = true;
    return true;
  }
  CalibrationSample& sample = samples_[sampleCount_++];
  sample.deviceTimeMs = nowMs;
  sample.temperatureC = temperatureC;
  sample.heaterDemandPercent = heaterDemandPercent;
  sample.fanDemandPercent = fanDemandPercent;
  sample.fanAppliedPercent = fanAppliedPercent;
  sample.sensorOk = sensorOk;
  sample.operatorPresent = supervisionPulse_;
  supervisionPulse_ = false;
  lastSampleMs_ = nowMs;
  sampleStarted_ = true;
  return true;
}

CalibrationControl CalibrationRunner::fail(CalibrationError error, float) {
  error_ = error;
  phase_ = error == CalibrationError::Aborted
      ? CalibrationPhase::Aborted
      : CalibrationPhase::Failed;
  if (mode_ == CalibrationMode::HeaterPulse) {
    coolingRequired_ = true;
    // No timestamped abort/failure API exists; start on the first subsequent tick.
    coolingStartPending_ = true;
  }
  return {phase_, 0.0F,
          isHeaterCapableCalibrationMode(mode_) ? config_.maximumFanPercent : 0.0F,
          false};
}

CalibrationControl CalibrationRunner::tick(std::uint32_t nowMs, float temperatureC,
                                           bool sensorOk, float fanAppliedPercent) {
  if (mode_ == CalibrationMode::HeaterPulse &&
      forwardDelta(nowMs, lastTickMs_) > kMaximumForwardDeltaMs) {
    if (error_ == CalibrationError::None) error_ = CalibrationError::NonMonotonicTime;
    if (active()) phase_ = CalibrationPhase::Failed;
    coolingRequired_ = true;
    // Anchor to the last accepted timestamp, not the invalid sample, so the
    // complete minimum-cooling interval is still required after a rewind.
    coolingStartedMs_ = lastTickMs_;
    coolingStartPending_ = false;
    // Do not advance the accepted-time anchor on an invalid sample.
    return {phase_, 0.0F, config_.maximumFanPercent, false};
  }
  lastTickMs_ = nowMs;
  if (!active()) {
    const bool terminal = phase_ == CalibrationPhase::Failed ||
                          phase_ == CalibrationPhase::Aborted;
    if (terminal && mode_ == CalibrationMode::HeaterPulse && coolingRequired_) {
      if (coolingStartPending_) {
        coolingStartedMs_ = nowMs;
        coolingStartPending_ = false;
      }
      const bool sensorSafe = sensorOk && std::isfinite(temperatureC) &&
                              temperatureC >= -20.0F &&
                              temperatureC <= config_.maximumStartTemperatureC;
      if (sensorSafe && forwardDelta(nowMs, coolingStartedMs_) >= plan_.minimumCoolingMs) {
        coolingRequired_ = false;
        phase_ = CalibrationPhase::Complete;
        return {phase_, 0.0F, 0.0F, false};
      }
      return {phase_, 0.0F, config_.maximumFanPercent, false};
    }
    const bool unsafeForThermal = !std::isfinite(temperatureC) ||
                                  temperatureC > config_.maximumStartTemperatureC;
    const bool terminalCooling = terminal &&
        (mode_ == CalibrationMode::ThermalStep && unsafeForThermal);
    return {phase_, 0.0F,
            terminalCooling ? config_.maximumFanPercent : 0.0F, false};
  }
  if (!sensorOk || !std::isfinite(temperatureC)) {
    return fail(CalibrationError::SensorInvalid, temperatureC);
  }
  if (temperatureC < -20.0F || temperatureC > config_.maximumTestTemperatureC) {
    return fail(CalibrationError::TemperatureUnsafe, temperatureC);
  }
  if (forwardDelta(nowMs, lastSupervisionMs_) > config_.maximumSupervisionGapMs) {
    return fail(CalibrationError::SupervisionLost, temperatureC);
  }

  const std::uint32_t elapsedMs = forwardDelta(nowMs, startedMs_);
  const std::uint64_t baselineStart = plan_.fanRampMs;
  const std::uint64_t heatingStart = baselineStart + plan_.baselineMs;
  const std::uint64_t coolingStart = heatingStart + plan_.heatingMs;
  const std::uint64_t completionStart = coolingStart + plan_.minimumCoolingMs;
  const bool unlimited = plan_.durationMode == CalibrationDurationMode::Unlimited;
  // HeaterPulse's bounded deadline is a nominal run deadline, but it must not
  // pre-empt the first observed heat-off tick.  Once the fixed 5 s pulse is
  // nominally over, the output is already forced off and cooling owns the
  // safety path; its minimum interval is anchored below to that observed tick.
  const bool pulseCoolingEligible = mode_ == CalibrationMode::HeaterPulse &&
      !unlimited && elapsedMs >= coolingStart;
  if (!unlimited && elapsedMs > plan_.maximumTotalMs && !pulseCoolingEligible) {
    return fail(CalibrationError::TemperatureUnsafe, temperatureC);
  }

  CalibrationControl control{};
  control.active = true;
  if (mode_ == CalibrationMode::FanOnly) {
    if (unlimited) {
      phase_ = CalibrationPhase::FanRamp;
      control.fanDemandPercent = plan_.fanPercent;
    } else if (elapsedMs < baselineStart) {
      phase_ = CalibrationPhase::FanRamp;
      control.fanDemandPercent = plan_.fanPercent;
    } else if (elapsedMs < heatingStart) {
      phase_ = CalibrationPhase::Baseline;
      control.fanDemandPercent = plan_.fanPercent;
    } else {
      phase_ = CalibrationPhase::Complete;
      control.active = false;
    }
  } else if (elapsedMs < baselineStart) {
    phase_ = CalibrationPhase::FanRamp;
    control.fanDemandPercent = plan_.fanPercent;
  } else if (elapsedMs < heatingStart) {
    phase_ = CalibrationPhase::Baseline;
    control.fanDemandPercent = plan_.fanPercent;
  } else if (unlimited || elapsedMs < coolingStart) {
    phase_ = CalibrationPhase::Heating;
    control.fanDemandPercent = plan_.fanPercent;
    control.heaterDemandPercent = mode_ != CalibrationMode::HeaterPulse ||
        fanAppliedPercent >= plan_.fanPercent * config_.fanSettledRatio
            ? plan_.heaterPercent : 0.0F;
  } else {
    phase_ = CalibrationPhase::Cooling;
    control.fanDemandPercent = config_.maximumFanPercent;
    if (mode_ == CalibrationMode::HeaterPulse && !unlimited && !coolingRequired_) {
      // This is the first observed heat-off/cooling transition.  Do not use
      // the nominal schedule as the minimum-cooling clock.
      coolingRequired_ = true;
      coolingStartedMs_ = nowMs;
      coolingStartPending_ = false;
    }
  }
  control.phase = phase_;

  const bool firstSample = !sampleStarted_;
  if (!record(nowMs, temperatureC, sensorOk,
              firstSample ? 0.0F : control.heaterDemandPercent,
              firstSample ? 0.0F : control.fanDemandPercent,
              fanAppliedPercent)) {
    return fail(CalibrationError::InvalidSample, temperatureC);
  }

  if (mode_ == CalibrationMode::FanOnly && phase_ == CalibrationPhase::Complete) {
    error_ = analyzeFanCalibration(samples_.data(), sampleCount_, config_, report_);
    if (error_ != CalibrationError::None) return fail(error_, temperatureC);
    return {phase_, 0.0F, 0.0F, false};
  }
  if (mode_ == CalibrationMode::HeaterPulse && !unlimited && coolingRequired_ &&
      !coolingStartPending_ &&
      forwardDelta(nowMs, coolingStartedMs_) >= plan_.minimumCoolingMs &&
      temperatureC <= config_.maximumStartTemperatureC) {
    coolingRequired_ = false;
    phase_ = CalibrationPhase::Complete;
    report_ = {};
    report_.mode = CalibrationMode::HeaterPulse;
    return {phase_, 0.0F, 0.0F, false};
  }
  if (mode_ == CalibrationMode::ThermalStep && !unlimited &&
      elapsedMs >= completionStart && temperatureC <= config_.maximumStartTemperatureC) {
    error_ = analyzeCalibration(samples_.data(), sampleCount_, config_, report_);
    if (error_ != CalibrationError::None) return fail(error_, temperatureC);
    phase_ = CalibrationPhase::Complete;
    return {phase_, 0.0F, 0.0F, false};
  }
  return control;
}

void CalibrationRunner::abort() {
  if (!active()) return;
  error_ = CalibrationError::Aborted;
  phase_ = CalibrationPhase::Aborted;
  if (mode_ == CalibrationMode::HeaterPulse) {
    coolingRequired_ = true;
    // Do not infer the abort time from lastTickMs_; abort may be between ticks.
    coolingStartPending_ = true;
  }
}

std::uint32_t CalibrationRunner::heatingDurationMs() const {
  return mode_ == CalibrationMode::HeaterPulse ? 5'000U : plan_.heatingMs;
}

std::uint32_t CalibrationRunner::heatingRemainingMs(std::uint32_t nowMs) const {
  if (mode_ != CalibrationMode::HeaterPulse || !active()) return 0U;
  const std::uint32_t heatingStart = plan_.fanRampMs + plan_.baselineMs;
  const std::uint32_t elapsed = forwardDelta(nowMs, startedMs_);
  if (elapsed < heatingStart) return heatingDurationMs();
  const std::uint32_t inHeating = elapsed - heatingStart;
  return inHeating >= heatingDurationMs() ? 0U : heatingDurationMs() - inHeating;
}

const char* calibrationModeName(CalibrationMode mode) {
  switch (mode) {
    case CalibrationMode::FanOnly: return "FAN_ONLY";
    case CalibrationMode::ThermalStep: return "THERMAL_STEP";
    case CalibrationMode::HeaterPulse: return "HEATER_PULSE";
  }
  return "UNKNOWN";
}

const char* calibrationErrorName(CalibrationError error) {
  switch (error) {
    case CalibrationError::None: return "NONE";
    case CalibrationError::InvalidConfig: return "INVALID_CONFIG";
    case CalibrationError::ConfirmationRequired: return "CONFIRMATION_REQUIRED";
    case CalibrationError::PreparationRequired: return "PREPARATION_REQUIRED";
    case CalibrationError::ControllerBusy: return "CONTROLLER_BUSY";
    case CalibrationError::SensorInvalid: return "SENSOR_INVALID";
    case CalibrationError::TemperatureUnsafe: return "TEMPERATURE_UNSAFE";
    case CalibrationError::AirflowInterlockRequired: return "AIRFLOW_INTERLOCK_REQUIRED";
    case CalibrationError::InsufficientSamples: return "INSUFFICIENT_SAMPLES";
    case CalibrationError::InvalidSample: return "INVALID_SAMPLE";
    case CalibrationError::NonMonotonicTime: return "NON_MONOTONIC_TIME";
    case CalibrationError::SupervisionLost: return "SUPERVISION_LOST";
    case CalibrationError::InsufficientResponse: return "INSUFFICIENT_RESPONSE";
    case CalibrationError::Aborted: return "ABORTED";
  }
  return "UNKNOWN";
}

const char* calibrationPhaseName(CalibrationPhase phase) {
  switch (phase) {
    case CalibrationPhase::Idle: return "IDLE";
    case CalibrationPhase::FanRamp: return "FAN_RAMP";
    case CalibrationPhase::Baseline: return "BASELINE";
    case CalibrationPhase::Heating: return "HEATING";
    case CalibrationPhase::Cooling: return "COOLING";
    case CalibrationPhase::Complete: return "COMPLETE";
    case CalibrationPhase::Failed: return "FAILED";
    case CalibrationPhase::Aborted: return "ABORTED";
  }
  return "UNKNOWN";
}

}  // namespace coffeeroast
