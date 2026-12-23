#include "coffeeroast/calibration.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

namespace {

int failures = 0;

#define EXPECT_TRUE(value) do { if (!(value)) { \
  std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_TRUE(" #value ") failed\n"; ++failures; \
} } while (false)
#define EXPECT_EQ(actual, expected) do { const auto actual_value = (actual); const auto expected_value = (expected); \
  if (!(actual_value == expected_value)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_EQ(" #actual ", " #expected ") failed\n"; ++failures; \
  } \
} while (false)
#define EXPECT_NEAR(actual, expected, tolerance) do { const double actual_value = static_cast<double>(actual); \
  const double expected_value = static_cast<double>(expected); const double tolerance_value = static_cast<double>(tolerance); \
  if (std::fabs(actual_value - expected_value) > tolerance_value) { \
    std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_NEAR(" #actual ", " #expected ") failed: " \
              << actual_value << " vs " << expected_value << '\n'; ++failures; \
  } \
} while (false)

std::uint32_t calibrationRecordCrc(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < size; ++index) {
    crc ^= data[index];
    for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

void updateCalibrationRecordCrc(
    coffeeroast::PersistentBatchFanCalibrationRecord& record) {
  const std::uint32_t crc = calibrationRecordCrc(record.data(), record.size() - 4U);
  for (std::size_t byte = 0U; byte < 4U; ++byte) {
    record[record.size() - 4U + byte] =
        static_cast<std::uint8_t>(crc >> (byte * 8U));
  }
}

coffeeroast::CalibrationPreflight safePreflight() {
  coffeeroast::CalibrationPreflight value{};
  value.operatorConfirmed = true;
  value.roasterPrepared = true;
  value.ventilationReady = true;
  value.emergencyStopReachable = true;
  value.controllerQuiescent = true;
  value.sensorOk = true;
  value.temperatureC = 25.0F;
  return value;
}

void testPreflightIsFailClosed() {
  const coffeeroast::CalibrationConfig config{};
  auto preflight = safePreflight();
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::None);

  preflight.operatorConfirmed = false;
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::ConfirmationRequired);
  preflight = safePreflight();
  preflight.roasterPrepared = false;
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::PreparationRequired);
  preflight = safePreflight();
  preflight.controllerQuiescent = false;
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::ControllerBusy);
  preflight = safePreflight();
  preflight.sensorOk = false;
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::SensorInvalid);
  preflight = safePreflight();
  preflight.temperatureC = config.maximumStartTemperatureC + 0.1F;
  EXPECT_EQ(coffeeroast::validateCalibrationPreflight(preflight, config),
            coffeeroast::CalibrationError::TemperatureUnsafe);
}

void testBatchFanCalibrationScalesLinearlyAndClamps() {
  const coffeeroast::BatchFanCalibration calibration{
      true, 100U, 30.0F, 5.0F, 30.0F};
  EXPECT_TRUE(coffeeroast::validBatchFanCalibration(calibration));
  EXPECT_EQ(coffeeroast::kMinimumBatchMassG, 90U);
  EXPECT_EQ(coffeeroast::kMaximumBatchMassG, 150U);
  EXPECT_EQ(coffeeroast::kCalibrationAnchorMaximumBeanMassG, 150U);
  EXPECT_TRUE(coffeeroast::validBatchMassG(150U));
  EXPECT_TRUE(!coffeeroast::validBatchMassG(151U));
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(calibration, 0U), 30.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(calibration, 90U), 27.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(calibration, 100U), 30.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(calibration, 120U), 36.0F, 0.001F);
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(calibration, 150U), 45.0F, 0.001F);
  const coffeeroast::BatchFanCalibration minimum{true, 120U, 10.0F, 8.0F, 10.0F};
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(minimum, 90U), 8.0F, 0.001F);
  const coffeeroast::BatchFanCalibration maximum{true, 100U, 80.0F, 5.0F, 80.0F};
  EXPECT_TRUE(coffeeroast::validBatchFanCalibration(maximum));
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(maximum, 150U), 100.0F, 0.001F);
  auto invalid = calibration;
  invalid.minimumFanPercent = 4.9F;
  EXPECT_TRUE(!coffeeroast::validBatchFanCalibration(invalid));
  EXPECT_NEAR(coffeeroast::scaledBatchFanPercent(invalid, 100U), 30.0F, 0.001F);
  invalid = calibration;
  invalid.fallbackFanPercent = 100.1F;
  EXPECT_TRUE(!coffeeroast::validBatchFanCalibration(invalid));
}

std::vector<coffeeroast::CalibrationSample> syntheticRun() {
  std::vector<coffeeroast::CalibrationSample> samples;
  for (std::uint32_t second = 0U; second <= 60U; ++second) {
    coffeeroast::CalibrationSample sample{};
    sample.deviceTimeMs = second * 1000U;
    sample.sensorOk = true;
    sample.operatorPresent = second % 5U == 0U;
    sample.fanDemandPercent = second >= 5U ? 80.0F : 0.0F;
    if (second < 5U) sample.fanAppliedPercent = 0.0F;
    else if (second < 9U) sample.fanAppliedPercent = static_cast<float>(second - 5U) * 20.0F;
    else sample.fanAppliedPercent = 80.0F;
    sample.heaterDemandPercent = second >= 10U && second <= 55U ? 30.0F : 0.0F;
    sample.temperatureC = second <= 15U ? 25.0F : 25.0F + 0.1F * static_cast<float>(second - 15U);
    samples.push_back(sample);
  }
  return samples;
}

void testAnalysisExtractsPhysicalMetricsAndPidSeed() {
  const auto samples = syntheticRun();
  coffeeroast::CalibrationConfig config{};
  config.responseDeltaC = 0.5F;
  config.maximumSupervisionGapMs = 6'000U;
  config.minimumHeatingSamples = 20U;
  coffeeroast::CalibrationReport report{};
  const auto error = coffeeroast::analyzeCalibration(samples.data(), samples.size(), config, report);
  EXPECT_EQ(error, coffeeroast::CalibrationError::None);
  EXPECT_TRUE(report.valid);
  EXPECT_EQ(report.sampleCount, samples.size());
  EXPECT_NEAR(report.baselineTemperatureC, 25.0F, 0.05F);
  EXPECT_NEAR(report.heatingRateCPerMin, 6.0F, 0.2F);
  EXPECT_EQ(report.deadTimeMs, 10'000U);
  EXPECT_EQ(report.fanRampMs, 4'000U);
  EXPECT_TRUE(report.processGainCPerPercent > 0.05F);
  EXPECT_TRUE(report.suggestedPid.kp >= 0.05F && report.suggestedPid.kp <= 10.0F);
  EXPECT_TRUE(report.suggestedPid.ki >= 0.0001F && report.suggestedPid.ki <= 5.0F);
  EXPECT_TRUE(report.suggestedPid.kd >= 0.0F && report.suggestedPid.kd <= 50.0F);
}

void testAnalysisRejectsLostSupervisionAndUnsafeTemperature() {
  auto samples = syntheticRun();
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 3'000U;
  coffeeroast::CalibrationReport report{};
  EXPECT_EQ(coffeeroast::analyzeCalibration(samples.data(), samples.size(), config, report),
            coffeeroast::CalibrationError::SupervisionLost);
  EXPECT_TRUE(!report.valid);

  samples = syntheticRun();
  config.maximumSupervisionGapMs = 6'000U;
  samples[30].temperatureC = config.maximumTestTemperatureC + 1.0F;
  EXPECT_EQ(coffeeroast::analyzeCalibration(samples.data(), samples.size(), config, report),
            coffeeroast::CalibrationError::TemperatureUnsafe);
  EXPECT_TRUE(!report.valid);
}

void testAnalysisRejectsMalformedOrUnresponsiveRuns() {
  auto samples = syntheticRun();
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 6'000U;
  coffeeroast::CalibrationReport report{};

  samples[12].deviceTimeMs = samples[11].deviceTimeMs;
  EXPECT_EQ(coffeeroast::analyzeCalibration(samples.data(), samples.size(), config, report),
            coffeeroast::CalibrationError::NonMonotonicTime);

  samples = syntheticRun();
  for (auto& sample : samples) sample.temperatureC = 25.0F;
  EXPECT_EQ(coffeeroast::analyzeCalibration(samples.data(), samples.size(), config, report),
            coffeeroast::CalibrationError::InsufficientResponse);
}

coffeeroast::CalibrationPlan shortPlan() {
  coffeeroast::CalibrationPlan plan{};
  plan.fanRampMs = 2'000U;
  plan.baselineMs = 2'000U;
  plan.heatingMs = 20'000U;
  plan.minimumCoolingMs = 3'000U;
  plan.maximumTotalMs = 40'000U;
  plan.samplePeriodMs = 1'000U;
  return plan;
}

void testFanOnlyRunnerCompletesWithoutEverRequestingHeat() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 6'000U;
  const auto plan = shortPlan();
  EXPECT_EQ(runner.start(0U, safePreflight(), config, plan,
                         coffeeroast::CalibrationMode::FanOnly),
            coffeeroast::CalibrationError::None);
  float fanApplied = 0.0F;
  for (std::uint32_t second = 0U; second <= 5U && runner.active(); ++second) {
    const std::uint32_t nowMs = second * 1'000U;
    runner.supervise(nowMs);
    fanApplied = std::min(plan.fanPercent, fanApplied + 35.0F);
    const auto control = runner.tick(nowMs, 25.0F, true,
                                     second == 0U ? 0.0F : fanApplied);
    EXPECT_EQ(control.heaterDemandPercent, 0.0F);
  }
  EXPECT_EQ(runner.phase(), coffeeroast::CalibrationPhase::Complete);
  EXPECT_EQ(runner.mode(), coffeeroast::CalibrationMode::FanOnly);
  EXPECT_TRUE(runner.report().valid);
  EXPECT_EQ(runner.report().mode, coffeeroast::CalibrationMode::FanOnly);
  EXPECT_TRUE(runner.report().fanRampMs <= plan.fanRampMs + plan.baselineMs);
  EXPECT_EQ(runner.report().suggestedPid.kp, 0.0F);
}

void testFanOnlyPreviewUpdatesLiveAndStopsOnLostSupervision() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 3'000U;
  auto plan = shortPlan();
  plan.durationMode = coffeeroast::CalibrationDurationMode::Unlimited;
  plan.fanPercent = 25.0F;
  EXPECT_EQ(runner.start(0U, safePreflight(), config, plan,
                         coffeeroast::CalibrationMode::FanOnly),
            coffeeroast::CalibrationError::None);
  EXPECT_EQ(runner.tick(0U, 25.0F, true, 0.0F).fanDemandPercent, 25.0F);
  EXPECT_TRUE(runner.updateFanPercent(30.0F));
  EXPECT_EQ(runner.tick(1'000U, 25.0F, true, 20.0F).fanDemandPercent, 30.0F);
  EXPECT_TRUE(!runner.updateFanPercent(30.1F));
  EXPECT_TRUE(!runner.updateFanPercent(4.9F));
  EXPECT_EQ(runner.tick(3'001U, 25.0F, true, 40.0F).fanDemandPercent, 0.0F);
  EXPECT_EQ(runner.error(), coffeeroast::CalibrationError::SupervisionLost);
  EXPECT_TRUE(!runner.active());
}

void testRunnerCompletesBoundedSupervisedSequence() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 6'000U;
  config.minimumHeatingSamples = 12U;
  EXPECT_EQ(runner.start(0U, safePreflight(), config, shortPlan()),
            coffeeroast::CalibrationError::None);
  EXPECT_TRUE(runner.active());

  coffeeroast::CalibrationControl control{};
  for (std::uint32_t second = 0U; second <= 30U && runner.active(); ++second) {
    const std::uint32_t nowMs = second * 1'000U;
    if (second % 5U == 0U) runner.supervise(nowMs);
    const float temperatureC = second <= 8U
        ? 25.0F
        : 25.0F + 0.2F * static_cast<float>(second - 8U);
    control = runner.tick(nowMs, temperatureC, true,
                          second == 0U ? 0.0F : 80.0F);
    EXPECT_TRUE(control.heaterDemandPercent >= 0.0F &&
                control.heaterDemandPercent <= shortPlan().heaterPercent);
  }
  EXPECT_EQ(runner.phase(), coffeeroast::CalibrationPhase::Complete);
  EXPECT_EQ(runner.error(), coffeeroast::CalibrationError::None);
  EXPECT_TRUE(runner.report().valid);
  EXPECT_TRUE(runner.report().sampleCount >= config.minimumHeatingSamples);
  EXPECT_EQ(control.heaterDemandPercent, 0.0F);
}

void testRunnerFailsSafeWhenSupervisionIsLost() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 3'000U;
  EXPECT_EQ(runner.start(100U, safePreflight(), config, shortPlan()),
            coffeeroast::CalibrationError::None);
  (void)runner.tick(100U, 25.0F, true, 0.0F);
  const auto control = runner.tick(3'101U, 25.0F, true, 80.0F);
  EXPECT_EQ(runner.phase(), coffeeroast::CalibrationPhase::Failed);
  EXPECT_EQ(runner.error(), coffeeroast::CalibrationError::SupervisionLost);
  EXPECT_EQ(control.heaterDemandPercent, 0.0F);
  EXPECT_EQ(control.fanDemandPercent, config.maximumFanPercent);
}

void testRunnerFailsSafeOnTemperatureAndAbort() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  EXPECT_EQ(runner.start(0U, safePreflight(), config, shortPlan()),
            coffeeroast::CalibrationError::None);
  const auto unsafe = runner.tick(1'000U, config.maximumTestTemperatureC + 0.1F,
                                  true, 80.0F);
  EXPECT_EQ(runner.error(), coffeeroast::CalibrationError::TemperatureUnsafe);
  EXPECT_EQ(unsafe.heaterDemandPercent, 0.0F);
  EXPECT_EQ(unsafe.fanDemandPercent, config.maximumFanPercent);

  EXPECT_EQ(runner.start(10'000U, safePreflight(), config, shortPlan()),
            coffeeroast::CalibrationError::None);
  runner.abort();
  const auto aborted = runner.tick(10'001U, 25.0F, true, 0.0F);
  EXPECT_EQ(runner.phase(), coffeeroast::CalibrationPhase::Aborted);
  EXPECT_EQ(runner.error(), coffeeroast::CalibrationError::Aborted);
  EXPECT_EQ(aborted.heaterDemandPercent, 0.0F);
}

void testAllThirtySecondDurationStepsFitBoundedStorage() {
  for (std::uint32_t seconds = 30U; seconds <= 600U; seconds += 30U) {
    coffeeroast::CalibrationRunner runner;
    auto plan = shortPlan();
    plan.heatingMs = seconds * 1'000U;
    plan.maximumTotalMs = plan.fanRampMs + plan.baselineMs +
                          plan.heatingMs + plan.minimumCoolingMs + 1'000U;
    constexpr std::uint32_t slots =
        static_cast<std::uint32_t>(coffeeroast::CalibrationRunner::kMaximumSamples - 2U);
    const std::uint32_t required = (plan.maximumTotalMs + slots - 1U) / slots;
    plan.samplePeriodMs = std::max<std::uint32_t>(
        1'000U, ((required + 999U) / 1'000U) * 1'000U);
    EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan),
              coffeeroast::CalibrationError::None);
    runner.abort();
  }
}

void testUnlimitedThermalRunRemainsBoundedAndSupervised() {
  coffeeroast::CalibrationRunner runner;
  coffeeroast::CalibrationConfig config{};
  config.maximumSupervisionGapMs = 6'000U;
  auto plan = shortPlan();
  plan.durationMode = coffeeroast::CalibrationDurationMode::Unlimited;
  EXPECT_EQ(runner.start(0U, safePreflight(), config, plan),
            coffeeroast::CalibrationError::None);
  coffeeroast::CalibrationControl control{};
  for (std::uint32_t second = 0U; second <= 180U; ++second) {
    const std::uint32_t nowMs = second * 1'000U;
    if (second % 5U == 0U) runner.supervise(nowMs);
    control = runner.tick(nowMs, 25.0F, true, second == 0U ? 0.0F : 80.0F);
  }
  EXPECT_TRUE(runner.active());
  EXPECT_EQ(runner.phase(), coffeeroast::CalibrationPhase::Heating);
  EXPECT_NEAR(control.heaterDemandPercent, plan.heaterPercent, 0.001F);
  EXPECT_EQ(runner.sampleCount(), coffeeroast::CalibrationRunner::kMaximumSamples);
  runner.abort();
  control = runner.tick(181'000U, 25.0F, true, 80.0F);
  EXPECT_EQ(control.heaterDemandPercent, 0.0F);

  plan.heaterPercent = 0.0F;
  EXPECT_EQ(runner.start(200'000U, safePreflight(), config, plan),
            coffeeroast::CalibrationError::InvalidConfig);
}

void testPersistentBatchFanCalibrationRoundTripsAndRejectsCorruption() {
  coffeeroast::PersistentBatchFanCalibration calibration{};
  calibration.fan = {true, 100U, 70.0F, 5.0F, 42.5F};
  calibration.report.valid = true;
  calibration.report.mode = coffeeroast::CalibrationMode::FanOnly;
  calibration.report.sampleCount = 8U;
  calibration.report.baselineTemperatureC = 25.125F;
  calibration.report.peakTemperatureC = 26.875F;
  calibration.report.deadTimeMs = 0U;
  calibration.report.fanRampMs = 4'000U;
  calibration.report.heatingRateCPerMin = 0.0F;
  calibration.report.processGainCPerPercent = 0.0F;

  coffeeroast::PersistentBatchFanCalibrationRecord record{};
  EXPECT_TRUE(coffeeroast::encodePersistentBatchFanCalibration(calibration, record));
  coffeeroast::PersistentBatchFanCalibration decoded{};
  EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(
      record.data(), record.size(), decoded));
  EXPECT_EQ(decoded.fan.anchorBeanMassG, 100U);
  EXPECT_NEAR(decoded.fan.anchorFanPercent, 70.0F, 0.001F);
  EXPECT_NEAR(decoded.fan.minimumFanPercent, 5.0F, 0.001F);
  EXPECT_NEAR(decoded.fan.fallbackFanPercent, 42.5F, 0.001F);
  EXPECT_EQ(decoded.report.sampleCount, 8U);
  EXPECT_NEAR(decoded.report.baselineTemperatureC, 25.125F, 0.001F);
  EXPECT_NEAR(decoded.report.peakTemperatureC, 26.875F, 0.001F);
  EXPECT_EQ(decoded.report.fanRampMs, 4'000U);

  // Lookahead is part of the existing canonical PID record, not app-local state.
  for (const std::uint32_t futureMs : {0U, 12'500U, 40'000U, 600'000U}) {
    auto candidate = calibration;
    candidate.report.suggestedPid.futureMs = futureMs;
    coffeeroast::PersistentBatchFanCalibrationRecord candidateRecord{};
    coffeeroast::PersistentBatchFanCalibration restored{};
    EXPECT_TRUE(coffeeroast::encodePersistentBatchFanCalibration(candidate, candidateRecord));
    EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(
        candidateRecord.data(), candidateRecord.size(), restored));
    EXPECT_EQ(restored.report.suggestedPid.futureMs, futureMs);
    EXPECT_NEAR(restored.report.suggestedPid.kp, candidate.report.suggestedPid.kp, 0.000001F);
    EXPECT_NEAR(restored.fan.anchorFanPercent, candidate.fan.anchorFanPercent, 0.001F);
  }

  auto overCeiling = record;
  overCeiling[10U] = 0xB8U;  // 30.00 % start fan
  overCeiling[11U] = 0x0BU;
  overCeiling[68U] = 0xF4U;  // 5.00 % minimum
  overCeiling[69U] = 0x01U;
  overCeiling[70U] = 0x70U;  // legacy 60.00 % fallback
  overCeiling[71U] = 0x17U;
  updateCalibrationRecordCrc(overCeiling);
  EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(
      overCeiling.data(), overCeiling.size(), decoded));
  EXPECT_NEAR(decoded.fan.anchorFanPercent, 30.0F, 0.001F);
  EXPECT_NEAR(decoded.fan.minimumFanPercent, 5.0F, 0.001F);
  EXPECT_NEAR(decoded.fan.fallbackFanPercent, 30.0F, 0.001F);

  auto legacy = record;
  legacy[4U] = 1U;
  legacy[5U] = 0U;
  for (std::size_t index = 68U; index < 72U; ++index) legacy[index] = 0U;
  coffeeroast::PersistentBatchFanCalibrationRecord legacyRecord{};
  std::copy(legacy.begin(), legacy.begin() + 76U, legacyRecord.begin());
  // Schema 1 is the original 76-byte milli-integral record.
  for (std::size_t index = 60U; index < 68U; ++index) legacyRecord[index] = 0U;
  const std::int32_t oldMinMilli = -5'000'000;
  const std::int32_t oldMaxMilli = 5'000'000;
  for (std::size_t byte = 0U; byte < 4U; ++byte) {
    legacyRecord[60U + byte] = static_cast<std::uint8_t>(
        static_cast<std::uint32_t>(oldMinMilli) >> (byte * 8U));
    legacyRecord[64U + byte] = static_cast<std::uint8_t>(
        static_cast<std::uint32_t>(oldMaxMilli) >> (byte * 8U));
  }
  const std::uint32_t legacyCrc = calibrationRecordCrc(legacyRecord.data(), 72U);
  for (std::size_t byte = 0U; byte < 4U; ++byte) legacyRecord[72U + byte] =
      static_cast<std::uint8_t>(legacyCrc >> (byte * 8U));
  EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(
      legacyRecord.data(), 76U, decoded));
  EXPECT_NEAR(decoded.fan.minimumFanPercent, 5.0F, 0.001F);
  EXPECT_NEAR(decoded.fan.fallbackFanPercent, 30.0F, 0.001F);

  // Schema 2 must migrate with its explicit fan limits and 76-byte CRC.
  legacyRecord[4U] = 2U;
  legacyRecord[68U] = 0xF4U; legacyRecord[69U] = 0x01U; // 5%
  legacyRecord[70U] = 0xB8U; legacyRecord[71U] = 0x0BU; // 30%
  const std::uint32_t schema2Crc = calibrationRecordCrc(legacyRecord.data(), 72U);
  for (std::size_t byte=0U; byte<4U; ++byte) legacyRecord[72U+byte] =
      static_cast<std::uint8_t>(schema2Crc >> (byte*8U));
  EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(legacyRecord.data(), 76U, decoded));
  EXPECT_NEAR(decoded.report.suggestedPid.integralMin, -5000.F, .000001F);
  EXPECT_NEAR(decoded.fan.minimumFanPercent, 5.F, .001F);
  EXPECT_NEAR(decoded.fan.fallbackFanPercent, 30.F, .001F);

  auto precise = calibration;
  precise.report.suggestedPid.kp = 1.00025F;
  precise.report.suggestedPid.integralMin = -1.00025F;
  precise.report.suggestedPid.integralMax = 1.00025F;
  coffeeroast::PersistentBatchFanCalibrationRecord preciseRecord{};
  EXPECT_TRUE(coffeeroast::encodePersistentBatchFanCalibration(precise, preciseRecord));
  EXPECT_EQ(preciseRecord[4U], 3U);
  EXPECT_TRUE(coffeeroast::decodePersistentBatchFanCalibration(
      preciseRecord.data(), preciseRecord.size(), decoded));
  EXPECT_NEAR(decoded.report.suggestedPid.kp, 1.00025F, 0.000001F);
  EXPECT_NEAR(decoded.report.suggestedPid.integralMin, -1.00025F, 0.000001F);
  EXPECT_NEAR(decoded.report.suggestedPid.integralMax, 1.00025F, 0.000001F);

  auto corrupt = record;
  corrupt[20U] ^= 0x01U;
  EXPECT_TRUE(!coffeeroast::decodePersistentBatchFanCalibration(
      corrupt.data(), corrupt.size(), decoded));
  EXPECT_TRUE(!coffeeroast::decodePersistentBatchFanCalibration(
      record.data(), record.size() - 1U, decoded));
  EXPECT_TRUE(!coffeeroast::decodePersistentBatchFanCalibration(
      nullptr, record.size(), decoded));

  auto pulse = calibration;
  pulse.report.mode = coffeeroast::CalibrationMode::HeaterPulse;
  EXPECT_TRUE(!coffeeroast::validPersistentBatchFanCalibration(pulse));
  EXPECT_TRUE(!coffeeroast::encodePersistentBatchFanCalibration(pulse, record));
}

void testHeaterPulseContractAndExactDeviceDeadline() {
  using namespace coffeeroast;
  EXPECT_TRUE(isHeaterCapableCalibrationMode(CalibrationMode::HeaterPulse));
  EXPECT_TRUE(!isCalibrationPersistenceEligible(CalibrationMode::HeaterPulse));
  CalibrationRunner runner;
  auto plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  EXPECT_EQ(runner.heatingDurationMs(), 5'000U);
  auto c = runner.tick(3'999U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.phase, CalibrationPhase::Baseline);
  c = runner.tick(4'000U, 25.0F, true, 5.0F);
  EXPECT_EQ(c.phase, CalibrationPhase::Heating); EXPECT_EQ(c.heaterDemandPercent, 0.0F);
  c = runner.tick(4'001U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.heaterDemandPercent, 5.0F);
  c = runner.tick(8'999U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.phase, CalibrationPhase::Heating); EXPECT_EQ(c.heaterDemandPercent, 5.0F);
  c = runner.tick(9'000U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.phase, CalibrationPhase::Cooling); EXPECT_EQ(c.heaterDemandPercent, 0.0F);
  EXPECT_EQ(runner.heatingRemainingMs(8'999U), 1U);
  EXPECT_EQ(runner.heatingRemainingMs(9'000U), 0U);
}

void testHeaterPulseRejectsUnlimitedAndNonCanonicalPlan() {
  using namespace coffeeroast;
  for (auto mutate : {1, 2, 3}) {
    CalibrationPlan plan = shortPlan();
    if (mutate == 1) plan.durationMode = CalibrationDurationMode::Unlimited;
    if (mutate == 2) plan.heatingMs = 4'999U;
    if (mutate == 3) plan.heaterPercent = 5.1F;
    CalibrationRunner runner;
    EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::InvalidConfig);
  }
}

void testHeaterPulseSafetyCoolingAndNoReportAcrossWrapAndLargeJump() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0xFFFFFF00U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  runner.tick(0x00000E00U, 25.0F, true, 20.0F);
  auto c = runner.tick(0x00002300U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.phase, CalibrationPhase::Cooling); EXPECT_EQ(c.heaterDemandPercent, 0.0F);
  EXPECT_TRUE(!runner.report().valid);
  EXPECT_EQ(runner.tick(0x00002F00U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);

  EXPECT_EQ(runner.start(100'000U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  runner.tick(104'000U, 25.0F, true, 20.0F);
  c = runner.tick(104'001U, 25.0F, false, 20.0F);
  EXPECT_EQ(c.heaterDemandPercent, 0.0F); EXPECT_EQ(c.fanDemandPercent, 30.0F);
  EXPECT_EQ(runner.start(200'000U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::ControllerBusy);
  EXPECT_EQ(runner.tick(107'001U, 25.0F, true, 20.0F).phase, CalibrationPhase::Failed);
  EXPECT_EQ(runner.tick(110'001U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_EQ(runner.start(200'000U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  runner.tick(204'000U, 25.0F, true, 20.0F); runner.abort();
  c = runner.tick(204'001U, 25.0F, true, 20.0F);
  EXPECT_EQ(c.heaterDemandPercent, 0.0F); EXPECT_EQ(c.fanDemandPercent, 30.0F);
}

void testHeaterPulseStartsCoolingOnLateNormalCompletion() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  EXPECT_EQ(runner.tick(4'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Heating);
  const auto late = runner.tick(12'000U, 25.0F, true, 20.0F);
  EXPECT_EQ(late.phase, CalibrationPhase::Cooling);
  EXPECT_EQ(late.heaterDemandPercent, 0.0F);
  EXPECT_EQ(late.fanDemandPercent, 30.0F);
  EXPECT_TRUE(runner.requiresCooling());
  EXPECT_EQ(runner.tick(15'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_TRUE(!runner.requiresCooling());
  EXPECT_TRUE(!runner.report().valid);
}

void testHeaterPulseDeadlineJitterStartsCoolingBeforeApplyingRunTimeout() {
  using namespace coffeeroast;
  // Exact live adapter plan: ordinary control-loop jitter, not a long stall.
  {
    CalibrationPlan live = shortPlan();
    live.fanPercent = 100.0F; live.heaterPercent = 5.0F;
    live.fanRampMs = 5'000U; live.baselineMs = 5'000U;
    live.heatingMs = 5'000U; live.minimumCoolingMs = 30'000U;
    live.maximumTotalMs = 45'000U;
    CalibrationConfig cfg{}; cfg.maximumFanPercent = 100.0F;
    CalibrationRunner actual;
    EXPECT_EQ(actual.start(100'000U, safePreflight(), cfg, live, CalibrationMode::HeaterPulse), CalibrationError::None);
    actual.supervise(110'000U);
    EXPECT_EQ(actual.tick(110'000U, 30.0F, true, 100.0F).heaterDemandPercent, 5.0F);
    actual.supervise(115'010U);
    EXPECT_EQ(actual.tick(115'010U, 30.0F, true, 100.0F).phase, CalibrationPhase::Cooling);
    actual.supervise(145'001U);
    EXPECT_EQ(actual.tick(145'001U, 34.62F, true, 100.0F).phase, CalibrationPhase::Cooling);
    EXPECT_EQ(actual.error(), CalibrationError::None);
    EXPECT_EQ(actual.tick(145'010U, 34.62F, true, 100.0F).phase, CalibrationPhase::Complete);
    EXPECT_EQ(actual.error(), CalibrationError::None);
    EXPECT_TRUE(!actual.requiresCooling());
  }
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 5.0F; plan.heaterPercent = 5.0F; plan.fanRampMs = 5'000U;
  plan.baselineMs = 5'000U; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 30'000U; plan.maximumTotalMs = 45'000U;
  CalibrationConfig config{};
  config.maximumStartTemperatureC = 34.5F;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(100'000U, safePreflight(), config, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  EXPECT_EQ(runner.tick(110'000U, 34.0F, true, 5.0F).phase, CalibrationPhase::Heating);
  runner.supervise(145'000U);
  const auto lateCooling = runner.tick(145'001U, 34.62F, true, 5.0F);
  EXPECT_EQ(lateCooling.phase, CalibrationPhase::Cooling);
  EXPECT_EQ(lateCooling.heaterDemandPercent, 0.0F);
  EXPECT_EQ(lateCooling.fanDemandPercent, 30.0F);
  EXPECT_TRUE(runner.requiresCooling());
  runner.supervise(175'000U);
  EXPECT_EQ(runner.tick(175'001U, 34.6F, true, 5.0F).phase, CalibrationPhase::Cooling);
  EXPECT_EQ(runner.tick(175'001U, 34.6F, true, 5.0F).fanDemandPercent, 30.0F);
  runner.supervise(175'001U);
  EXPECT_EQ(runner.tick(175'002U, 34.0F, true, 5.0F).phase, CalibrationPhase::Complete);
  EXPECT_TRUE(!runner.requiresCooling());
}

void testHeaterPulseInvalidSensorCannotReleaseCooling() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  (void)runner.tick(4'000U, 25.0F, true, 20.0F);
  (void)runner.tick(4'001U, 25.0F, false, 20.0F);
  const auto invalidLate = runner.tick(7'001U, 25.0F, false, 20.0F);
  EXPECT_EQ(invalidLate.phase, CalibrationPhase::Failed);
  EXPECT_EQ(invalidLate.fanDemandPercent, 30.0F);
  EXPECT_TRUE(runner.requiresCooling());
  EXPECT_EQ(runner.tick(7'002U, 25.0F, true, 20.0F).fanDemandPercent, 30.0F);
  EXPECT_EQ(runner.tick(10'002U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_TRUE(!runner.requiresCooling());
}

void testHeaterPulseAbortBetweenTicksUsesConservativeCoolingStart() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  (void)runner.tick(4'000U, 25.0F, true, 20.0F);
  runner.abort(); // The actual abort time is intentionally between ticks.
  EXPECT_TRUE(runner.requiresCooling());
  EXPECT_EQ(runner.start(7'001U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::ControllerBusy);
  EXPECT_EQ(runner.tick(7'001U, 25.0F, true, 20.0F).fanDemandPercent, 30.0F);
  EXPECT_EQ(runner.tick(10'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Aborted);
  EXPECT_EQ(runner.tick(10'001U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_TRUE(!runner.requiresCooling());
}

void testHeaterPulseRejectsStaleSupervisionAndTemperatureFaults() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 30'000U;
  CalibrationConfig config{}; config.maximumSupervisionGapMs = 2'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), config, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  auto c = runner.tick(2'001U, 25.0F, true, 20.0F);
  EXPECT_EQ(runner.error(), CalibrationError::SupervisionLost);
  EXPECT_EQ(c.heaterDemandPercent, 0.0F); EXPECT_EQ(c.fanDemandPercent, 30.0F);
  EXPECT_EQ(runner.start(10'000U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::ControllerBusy);
  EXPECT_EQ(runner.tick(5'001U, 25.0F, true, 20.0F).phase, CalibrationPhase::Failed);
  EXPECT_EQ(runner.tick(8'001U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_EQ(runner.start(10'000U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  c = runner.tick(14'000U, 251.0F, true, 20.0F);
  EXPECT_EQ(runner.error(), CalibrationError::TemperatureUnsafe);
  EXPECT_EQ(c.heaterDemandPercent, 0.0F); EXPECT_EQ(c.fanDemandPercent, 30.0F);
}

void testHeaterPulseRejectsBackwardTicksAndReanchorsCooling() {
  using namespace coffeeroast;
  CalibrationPlan plan = shortPlan();
  plan.fanPercent = 20.0F; plan.heaterPercent = 5.0F; plan.heatingMs = 5'000U;
  plan.minimumCoolingMs = 3'000U; plan.maximumTotalMs = 20'000U;
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, CalibrationMode::HeaterPulse), CalibrationError::None);
  EXPECT_EQ(runner.tick(4'001U, 25.0F, true, 20.0F).heaterDemandPercent, 5.0F);
  EXPECT_EQ(runner.tick(9'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Cooling);
  EXPECT_EQ(runner.tick(10'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Cooling);

  const auto backward = runner.tick(9'999U, 25.0F, true, 20.0F);
  EXPECT_EQ(backward.heaterDemandPercent, 0.0F);
  EXPECT_EQ(backward.fanDemandPercent, 30.0F);
  EXPECT_EQ(backward.phase, CalibrationPhase::Failed);
  EXPECT_EQ(runner.error(), CalibrationError::NonMonotonicTime);
  EXPECT_TRUE(runner.requiresCooling());
  EXPECT_EQ(runner.heatingRemainingMs(9'999U), 0U);
  EXPECT_EQ(runner.tick(12'999U, 25.0F, true, 20.0F).phase, CalibrationPhase::Failed);
  EXPECT_EQ(runner.tick(13'000U, 25.0F, true, 20.0F).phase, CalibrationPhase::Complete);
  EXPECT_TRUE(!runner.requiresCooling());
}

void testCalibrationRejectsUnknownModeAndDurationBeforeActivation() {
  using namespace coffeeroast;
  const auto unknownMode = static_cast<CalibrationMode>(99U);
  const auto unknownDuration = static_cast<CalibrationDurationMode>(99U);
  CalibrationPlan plan = shortPlan();
  CalibrationRunner runner;
  EXPECT_EQ(runner.start(0U, safePreflight(), {}, plan, unknownMode), CalibrationError::InvalidConfig);
  EXPECT_TRUE(!runner.active());

  plan.durationMode = unknownDuration;
  EXPECT_EQ(runner.start(1U, safePreflight(), {}, plan, CalibrationMode::FanOnly), CalibrationError::InvalidConfig);
  EXPECT_TRUE(!runner.active());
}

}  // namespace

int main() {
  testPreflightIsFailClosed();
  testBatchFanCalibrationScalesLinearlyAndClamps();
  testAnalysisExtractsPhysicalMetricsAndPidSeed();
  testAnalysisRejectsLostSupervisionAndUnsafeTemperature();
  testAnalysisRejectsMalformedOrUnresponsiveRuns();
  testFanOnlyRunnerCompletesWithoutEverRequestingHeat();
  testFanOnlyPreviewUpdatesLiveAndStopsOnLostSupervision();
  testRunnerCompletesBoundedSupervisedSequence();
  testRunnerFailsSafeWhenSupervisionIsLost();
  testRunnerFailsSafeOnTemperatureAndAbort();
  testAllThirtySecondDurationStepsFitBoundedStorage();
  testUnlimitedThermalRunRemainsBoundedAndSupervised();
  testPersistentBatchFanCalibrationRoundTripsAndRejectsCorruption();
  testHeaterPulseContractAndExactDeviceDeadline();
  testHeaterPulseRejectsUnlimitedAndNonCanonicalPlan();
  testHeaterPulseSafetyCoolingAndNoReportAcrossWrapAndLargeJump();
  testHeaterPulseStartsCoolingOnLateNormalCompletion();
  testHeaterPulseDeadlineJitterStartsCoolingBeforeApplyingRunTimeout();
  testHeaterPulseInvalidSensorCannotReleaseCooling();
  testHeaterPulseAbortBetweenTicksUsesConservativeCoolingStart();
  testHeaterPulseRejectsStaleSupervisionAndTemperatureFaults();
  testHeaterPulseRejectsBackwardTicksAndReanchorsCooling();
  testCalibrationRejectsUnknownModeAndDurationBeforeActivation();
  if (failures != 0) {
    std::cerr << failures << " calibration assertion(s) failed\n";
    return 1;
  }
  std::cout << "CoffeeRoast calibration tests passed\n";
  return 0;
}
