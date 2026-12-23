#include "coffeeroast/profile_calibration.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {
int failures = 0;
#define EXPECT_TRUE(value) do { if (!(value)) { std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_TRUE(" #value ") failed\n"; ++failures; } } while (false)
#define EXPECT_EQ(actual, expected) do { const auto a = (actual); const auto e = (expected); if (!(a == e)) { std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_EQ failed\n"; ++failures; } } while (false)
#define EXPECT_NEAR(actual, expected, tolerance) do { const double a = (actual); const double e = (expected); if (std::fabs(a-e) > (tolerance)) { std::cerr << __FILE__ << ':' << __LINE__ << " EXPECT_NEAR failed: " << a << " vs " << e << "\n"; ++failures; } } while (false)

std::vector<coffeeroast::CalibrationTraceSample> loadFixture(const char* path) {
  std::ifstream input(path);
  if (!input) {
    std::string fallback(path);
    input.clear();
    if (fallback.rfind("../", 0U) == 0U) input.open(fallback.substr(3U));
  }
  if (!input) {
    std::cerr << "Unable to open profile-calibration fixture: " << path << '\n';
    std::exit(2);
  }
  std::vector<coffeeroast::CalibrationTraceSample> result;
  std::string line;
  std::getline(input, line);
  while (std::getline(input, line)) {
    if (line.empty()) continue;
    std::replace(line.begin(), line.end(), ',', ' ');
    std::istringstream row(line);
    coffeeroast::CalibrationTraceSample sample{};
    std::string state;
    std::string fault;
    int sensor = 0;
    int marker = 0;
    int paused = 0;
    if (!(row >> sample.deviceTimeMs >> sample.targetC >> sample.temperatureC >>
          sample.heaterDemandPercent >> sample.fanDemandPercent >> sample.fanAppliedPercent >>
          state >> fault >> sensor >> marker >> paused)) {
      std::cerr << "Malformed profile-calibration fixture row: " << line << '\n';
      std::exit(2);
    }
    sample.state = state == "Cooling" ? coffeeroast::RoastState::Cooling
        : (state == "Completed" ? coffeeroast::RoastState::Completed
                                 : coffeeroast::RoastState::Roasting);
    sample.fault = fault == "SensorInvalid" ? coffeeroast::FaultCode::SensorInvalid
                                             : coffeeroast::FaultCode::None;
    sample.sensorOk = sensor != 0;
    sample.controlEnd = marker != 0;
    sample.paused = paused != 0;
    result.push_back(sample);
  }
  if (result.empty()) {
    std::cerr << "Profile-calibration fixture is empty or malformed: " << path << '\n';
    std::exit(2);
  }
  return result;
}

coffeeroast::PidAnalysisConfig config() {
  coffeeroast::PidAnalysisConfig value{};
  value.minimumSamples = 20U;
  value.minimumDurationMs = 20'000U;
  value.maximumGapMs = 5'000U;
  value.minimumTargetSpanC = 20.0F;
  value.minimumFanVariationPercent = 5.0F;
  value.minimumFitR2 = 0.20F;
  value.currentPid.kp = 1.5F;
  value.currentPid.ki = 0.15F;
  value.currentPid.kd = 2.0F;
  value.currentPid.derivativeFilter = 0.25F;
  value.currentPid.integralMin = -5000.0F;
  value.currentPid.integralMax = 5000.0F;
  return value;
}

void expectEquivalentResult(const coffeeroast::PidAnalysisReport& left,
                            const coffeeroast::PidAnalysisReport& right) {
  EXPECT_EQ(left.reject, right.reject);
  EXPECT_EQ(left.valid, right.valid);
  EXPECT_EQ(left.proposalAvailable, right.proposalAvailable);
  EXPECT_EQ(left.warnings, right.warnings);
  EXPECT_EQ(left.summary.analyzedSamples, right.summary.analyzedSamples);
  EXPECT_EQ(left.summary.durationMs, right.summary.durationMs);
  EXPECT_EQ(left.summary.maximumGapMs, right.summary.maximumGapMs);
  EXPECT_EQ(left.summary.gapCount, right.summary.gapCount);
  EXPECT_EQ(left.summary.pausedSamples, right.summary.pausedSamples);
  EXPECT_EQ(left.summary.heaterSamples, right.summary.heaterSamples);
  EXPECT_EQ(left.summary.heaterSaturatedSamples, right.summary.heaterSaturatedSamples);
  EXPECT_EQ(left.summary.positiveResponseSamples, right.summary.positiveResponseSamples);
  EXPECT_NEAR(left.summary.baselineTemperatureC, right.summary.baselineTemperatureC, 0.0001F);
  EXPECT_NEAR(left.summary.finalTemperatureC, right.summary.finalTemperatureC, 0.0001F);
  EXPECT_NEAR(left.summary.peakTemperatureC, right.summary.peakTemperatureC, 0.0001F);
  EXPECT_EQ(left.model.deadTimeMs, right.model.deadTimeMs);
  EXPECT_EQ(left.model.thermalTimeConstantMs, right.model.thermalTimeConstantMs);
  EXPECT_NEAR(left.model.ambientTemperatureC, right.model.ambientTemperatureC, 0.0001F);
  EXPECT_NEAR(left.model.lossCoefficientPerSecond, right.model.lossCoefficientPerSecond, 0.0001F);
  EXPECT_NEAR(left.model.fitRmseCPerSecond, right.model.fitRmseCPerSecond, 0.0001F);
  EXPECT_NEAR(left.model.fitR2, right.model.fitR2, 0.0001F);
  EXPECT_NEAR(left.model.holdoutRmseCPerSecond, right.model.holdoutRmseCPerSecond, 0.0001F);
  EXPECT_NEAR(left.model.holdoutR2, right.model.holdoutR2, 0.0001F);
  EXPECT_NEAR(left.model.heaterGainCPerPercent, right.model.heaterGainCPerPercent, 0.0001F);
  EXPECT_NEAR(left.model.fanDisturbanceCPerPercent, right.model.fanDisturbanceCPerPercent, 0.0001F);
  EXPECT_NEAR(left.proposedPid.kp, right.proposedPid.kp, 0.0001F);
  EXPECT_NEAR(left.proposedPid.ki, right.proposedPid.ki, 0.0001F);
  EXPECT_NEAR(left.proposedPid.kd, right.proposedPid.kd, 0.0001F);
  EXPECT_NEAR(left.currentReplay.trackingRmseC, right.currentReplay.trackingRmseC, 0.0001F);
  EXPECT_NEAR(left.currentReplay.overshootC, right.currentReplay.overshootC, 0.0001F);
  EXPECT_NEAR(left.currentReplay.saturationFraction, right.currentReplay.saturationFraction, 0.0001F);
  EXPECT_NEAR(left.proposedReplay.trackingRmseC, right.proposedReplay.trackingRmseC, 0.0001F);
  EXPECT_NEAR(left.proposedReplay.overshootC, right.proposedReplay.overshootC, 0.0001F);
  EXPECT_NEAR(left.proposedReplay.saturationFraction, right.proposedReplay.saturationFraction, 0.0001F);
}

void testGoodTraceUsesMarkerAndProducesBoundedProposal() {
  const auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  coffeeroast::PidAnalysisReport report{};
  const auto error = coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), report);

  EXPECT_EQ(error, coffeeroast::PidAnalysisReject::None);
  EXPECT_TRUE(report.valid);
  EXPECT_TRUE(report.proposalAvailable);
  EXPECT_TRUE(report.summary.controlEndSeen);
  EXPECT_EQ(report.summary.analyzedSamples, 56U);
  EXPECT_TRUE(report.model.identifiable);
  EXPECT_TRUE(report.model.deadTimeMs <= config().maximumDeadTimeMs);
  EXPECT_TRUE(report.proposedPid.kp >= report.currentPid.kp * 0.5F && report.proposedPid.kp <= report.currentPid.kp * 1.5F);
  EXPECT_NEAR(report.proposedPid.kd, report.currentPid.kd, 0.0001F);
  EXPECT_TRUE(report.proposedReplay.trackingRmseC <= report.currentReplay.trackingRmseC + 0.0002F);
  EXPECT_TRUE(report.proposedReplay.overshootC <= report.currentReplay.overshootC + 0.0002F);
  EXPECT_TRUE(report.proposedReplay.saturationFraction <= report.currentReplay.saturationFraction + 0.0002F);
}

void testEndMarkerIsRequiredAndCoolingAfterMarkerIsIgnored() {
  auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  coffeeroast::PidAnalysisReport marked{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), marked),
            coffeeroast::PidAnalysisReject::None);

  auto missing = samples;
  for (auto& sample : missing) sample.controlEnd = false;
  coffeeroast::PidAnalysisReport missingReport{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(missing.data(), missing.size(), config(), missingReport),
            coffeeroast::PidAnalysisReject::EndMarkerMissing);

  auto cooling = samples;
  for (std::size_t i = 0U; i < 12U; ++i) {
    auto sample = samples.back();
    sample.deviceTimeMs += static_cast<std::uint32_t>((i + 1U) * 1000U);
    sample.state = coffeeroast::RoastState::Cooling;
    sample.controlEnd = false;
    sample.sensorOk = false;
    sample.fault = coffeeroast::FaultCode::SensorInvalid;
    sample.temperatureC = std::nanf("");
    cooling.push_back(sample);
  }
  coffeeroast::PidAnalysisReport coolingReport{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(cooling.data(), cooling.size(), config(), coolingReport),
            coffeeroast::PidAnalysisReject::None);
  EXPECT_EQ(coolingReport.summary.analyzedSamples, marked.summary.analyzedSamples);
  EXPECT_EQ(coolingReport.summary.receivedSamples, cooling.size());
  expectEquivalentResult(marked, coolingReport);

  auto prematureBoundary = samples;
  for (auto& sample : prematureBoundary) sample.controlEnd = false;
  prematureBoundary[20].state = coffeeroast::RoastState::Cooling;
  prematureBoundary[40].controlEnd = true;
  coffeeroast::PidAnalysisReport prematureReport{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(
                prematureBoundary.data(), prematureBoundary.size(), config(), prematureReport),
            coffeeroast::PidAnalysisReject::EndMarkerMissing);

  prematureBoundary[20].state = coffeeroast::RoastState::Completed;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(
                prematureBoundary.data(), prematureBoundary.size(), config(), prematureReport),
            coffeeroast::PidAnalysisReject::EndMarkerMissing);
}

void testQualityRejectsSaturationResponseAndGap() {
  const auto saturated = loadFixture("../tests/fixtures/profile_calibration/saturated_profile.csv");
  coffeeroast::PidAnalysisReport report{};
  auto saturatedConfig = config();
  saturatedConfig.maximumSaturationFraction = 0.40F;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(saturated.data(), saturated.size(), saturatedConfig, report),
            coffeeroast::PidAnalysisReject::SaturationTooHigh);

  const auto missing = loadFixture("../tests/fixtures/profile_calibration/heater_missing_profile.csv");
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(missing.data(), missing.size(), config(), report),
            coffeeroast::PidAnalysisReject::HeaterResponseMissing);

  const auto gap = loadFixture("../tests/fixtures/profile_calibration/gap_profile.csv");
  auto gapConfig = config();
  gapConfig.minimumSamples = 8U;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(gap.data(), gap.size(), gapConfig, report),
            coffeeroast::PidAnalysisReject::GapTooLarge);
  EXPECT_TRUE(report.summary.maximumGapMs > gapConfig.maximumGapMs);
  EXPECT_TRUE(report.summary.gapCount > 0U);
}

void testTooManySamplesIsRejectedBeforeParsing() {
  auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  samples.resize(coffeeroast::kProfileCalibrationMaximumSamples + 1U, samples.back());
  coffeeroast::PidAnalysisReport report{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), report),
            coffeeroast::PidAnalysisReject::TooManySamples);
  EXPECT_EQ(std::string(coffeeroast::pidAnalysisRejectName(coffeeroast::PidAnalysisReject::TooManySamples)),
            "TOO_MANY_SAMPLES");
}

void testPausedCommandsDoNotContaminateFitOrReplay() {
  auto pausedZero = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  auto pausedStale = pausedZero;
  for (std::size_t i = 24U; i <= 30U; ++i) {
    pausedZero[i].paused = true;
    pausedZero[i].state = coffeeroast::RoastState::Paused;
    pausedZero[i].heaterDemandPercent = 0.0F;
    pausedStale[i] = pausedZero[i];
    pausedStale[i].heaterDemandPercent = 100.0F;
  }
  coffeeroast::PidAnalysisReport zeroReport{};
  coffeeroast::PidAnalysisReport staleReport{};
  auto pauseConfig = config();
  pauseConfig.minimumHoldoutR2 = 0.0F;
  const auto zeroError = coffeeroast::analyzeProfileCalibration(pausedZero.data(), pausedZero.size(), pauseConfig, zeroReport);
  const auto staleError = coffeeroast::analyzeProfileCalibration(pausedStale.data(), pausedStale.size(), pauseConfig, staleReport);
  EXPECT_EQ(staleError, zeroError);
  EXPECT_TRUE((staleReport.warnings & coffeeroast::pidAnalysisWarningBit(
      coffeeroast::PidAnalysisWarning::PauseExcluded)) != 0U);
  EXPECT_TRUE(staleReport.summary.pausedSamples > 0U);
  EXPECT_NEAR(zeroReport.model.heaterGainCPerPercent, staleReport.model.heaterGainCPerPercent, 0.0001F);
  EXPECT_NEAR(zeroReport.model.fanDisturbanceCPerPercent, staleReport.model.fanDisturbanceCPerPercent, 0.0001F);
  EXPECT_EQ(staleReport.currentReplay.valid, zeroReport.currentReplay.valid);
  EXPECT_EQ(staleReport.proposedReplay.valid, zeroReport.proposedReplay.valid);
}

void testWeakHoldoutIsRejected() {
  auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  const std::size_t split = (samples.size() * 7U) / 10U;
  for (std::size_t i = split; i < samples.size(); ++i) {
    samples[i].temperatureC = samples[split - 1U].temperatureC;
  }
  coffeeroast::PidAnalysisReport report{};
  const auto reject = coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), report);
  EXPECT_EQ(reject, coffeeroast::PidAnalysisReject::FitNotIdentifiable);
  EXPECT_TRUE(!report.valid);
  EXPECT_TRUE(!report.proposalAvailable);
}

void testPhysicallyImplausibleAmbientIsRejected() {
  auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  for (auto& sample : samples) sample.temperatureC += 200.0F;
  coffeeroast::PidAnalysisReport report{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), report),
            coffeeroast::PidAnalysisReject::FitNotIdentifiable);
  EXPECT_TRUE(!report.model.valid);
}

void testAccumulatorIsBoundedAndWrapSafe() {
  coffeeroast::ProfileCalibrationAccumulator::Storage accumulatorStorage{};
  coffeeroast::ProfileCalibrationAccumulator accumulator(
      accumulatorStorage, config().maximumGapMs);
  for (std::uint32_t i = 0U; i < 700U; ++i) {
    coffeeroast::CalibrationTraceSample sample{};
    sample.deviceTimeMs = 0xFFFFF000U + i * 1000U;
    sample.targetC = 30.0F + static_cast<float>(i) * 0.2F;
    sample.temperatureC = 30.0F + static_cast<float>(i) * 0.1F;
    sample.heaterDemandPercent = i < 10U ? 0.0F : 25.0F;
    sample.fanDemandPercent = 60.0F + static_cast<float>(i % 11U);
    sample.fanAppliedPercent = sample.fanDemandPercent;
    sample.sensorOk = true;
    sample.controlEnd = i == 699U;
    EXPECT_TRUE(accumulator.add(sample));
  }
  EXPECT_TRUE(accumulator.size() <= coffeeroast::ProfileCalibrationAccumulator::kMaximumSamples);
  EXPECT_EQ(accumulator.receivedSamples(), 700U);
  EXPECT_TRUE(accumulator.controlEnded());
  EXPECT_TRUE((accumulator.summary().warnings & coffeeroast::pidAnalysisWarningBit(coffeeroast::PidAnalysisWarning::SamplesAggregated)) != 0U);

  auto aggregateConfig = config();
  aggregateConfig.minimumSamples = 8U;
  coffeeroast::PidAnalysisReport aggregateReport{};
  (void)coffeeroast::analyzeProfileCalibration(accumulator, aggregateConfig, aggregateReport);
  EXPECT_EQ(aggregateReport.summary.receivedSamples, 700U);
  EXPECT_TRUE((aggregateReport.warnings & coffeeroast::pidAnalysisWarningBit(
      coffeeroast::PidAnalysisWarning::SamplesAggregated)) != 0U);

  coffeeroast::ProfileCalibrationAccumulator::Storage gappedStorage{};
  coffeeroast::ProfileCalibrationAccumulator gapped(
      gappedStorage, config().maximumGapMs);
  std::uint32_t now = 0U;
  for (std::uint32_t i = 0U; i < 700U; ++i) {
    if (i > 0U) now += i == 350U ? 10'000U : 1'000U;
    coffeeroast::CalibrationTraceSample sample{};
    sample.deviceTimeMs = now;
    sample.targetC = 30.0F + static_cast<float>(i) * 0.2F;
    sample.temperatureC = 30.0F + static_cast<float>(i) * 0.1F;
    sample.heaterDemandPercent = i < 10U ? 0.0F : 25.0F;
    sample.fanDemandPercent = 60.0F + static_cast<float>(i % 11U);
    sample.fanAppliedPercent = sample.fanDemandPercent;
    sample.sensorOk = true;
    sample.controlEnd = i == 699U;
    EXPECT_TRUE(gapped.add(sample));
  }
  EXPECT_EQ(gapped.summary().maximumGapMs, 10'000U);
  EXPECT_EQ(gapped.summary().gapCount, 1U);
  coffeeroast::PidAnalysisReport gappedReport{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(gapped, aggregateConfig, gappedReport),
            coffeeroast::PidAnalysisReject::GapTooLarge);
  EXPECT_EQ(gappedReport.summary.maximumGapMs, 10'000U);
  EXPECT_EQ(gappedReport.summary.gapCount, 1U);

  auto relaxedGapConfig = aggregateConfig;
  relaxedGapConfig.maximumGapMs = 15'000U;
  coffeeroast::PidAnalysisReport relaxedGapReport{};
  const auto relaxedGapResult = coffeeroast::analyzeProfileCalibration(
      gapped, relaxedGapConfig, relaxedGapReport);
  EXPECT_TRUE(relaxedGapResult != coffeeroast::PidAnalysisReject::GapTooLarge);
  EXPECT_EQ(relaxedGapReport.summary.maximumGapMs, 10'000U);
}

void testDirectAccumulatorParityAndAppliedFanModel() {
  const auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  coffeeroast::PidAnalysisReport direct{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(samples.data(), samples.size(), config(), direct),
            coffeeroast::PidAnalysisReject::None);

  coffeeroast::ProfileCalibrationAccumulator::Storage accumulatorStorage{};
  coffeeroast::ProfileCalibrationAccumulator accumulator(
      accumulatorStorage, config().maximumGapMs);
  for (const auto& sample : samples) EXPECT_TRUE(accumulator.add(sample));
  coffeeroast::PidAnalysisReport streamed{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(accumulator, config(), streamed),
            coffeeroast::PidAnalysisReject::None);
  EXPECT_EQ(streamed.summary.receivedSamples, samples.size());
  expectEquivalentResult(direct, streamed);

  auto changedDemand = samples;
  for (auto& sample : changedDemand) sample.fanDemandPercent = 100.0F - sample.fanDemandPercent;
  coffeeroast::PidAnalysisReport demandReport{};
  (void)coffeeroast::analyzeProfileCalibration(
      changedDemand.data(), changedDemand.size(), config(), demandReport);
  EXPECT_NEAR(demandReport.model.fitR2, direct.model.fitR2, 0.0001F);
  EXPECT_NEAR(demandReport.model.fanDisturbanceCPerPercent,
              direct.model.fanDisturbanceCPerPercent, 0.0001F);
}

void testInputValidationAndAnalyzerTimestampWrap() {
  const auto good = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  coffeeroast::PidAnalysisReport report{};

  auto sensor = good;
  sensor[5].sensorOk = false;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(sensor.data(), sensor.size(), config(), report),
            coffeeroast::PidAnalysisReject::SensorInvalid);

  auto fault = good;
  fault[5].fault = coffeeroast::FaultCode::SensorInvalid;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(fault.data(), fault.size(), config(), report),
            coffeeroast::PidAnalysisReject::FaultPresent);

  auto nonFinite = good;
  nonFinite[5].temperatureC = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(
                nonFinite.data(), nonFinite.size(), config(), report),
            coffeeroast::PidAnalysisReject::NonFiniteSample);

  auto nonMonotonic = good;
  nonMonotonic[5].deviceTimeMs = nonMonotonic[4].deviceTimeMs - 1U;
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(
                nonMonotonic.data(), nonMonotonic.size(), config(), report),
            coffeeroast::PidAnalysisReject::NonMonotonicTime);

  coffeeroast::PidAnalysisReport baseline{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(good.data(), good.size(), config(), baseline),
            coffeeroast::PidAnalysisReject::None);
  auto wrapped = good;
  constexpr std::uint32_t shift = 0xFFFF8000U;
  for (auto& sample : wrapped) sample.deviceTimeMs += shift;
  coffeeroast::PidAnalysisReport wrappedReport{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(
                wrapped.data(), wrapped.size(), config(), wrappedReport),
            coffeeroast::PidAnalysisReject::None);
  EXPECT_EQ(wrappedReport.summary.durationMs, baseline.summary.durationMs);
  EXPECT_EQ(wrappedReport.model.deadTimeMs, baseline.model.deadTimeMs);
  EXPECT_NEAR(wrappedReport.model.fitR2, baseline.model.fitR2, 0.0001F);
  EXPECT_NEAR(wrappedReport.proposedPid.kp, baseline.proposedPid.kp, 0.0001F);
}

void testAccumulatorStopsAtCoolingWithoutInventingMarker() {
  auto samples = loadFixture("../tests/fixtures/profile_calibration/good_profile.csv");
  for (auto& sample : samples) sample.controlEnd = false;
  samples[30].state = coffeeroast::RoastState::Cooling;

  coffeeroast::ProfileCalibrationAccumulator::Storage accumulatorStorage{};
  coffeeroast::ProfileCalibrationAccumulator accumulator(
      accumulatorStorage, config().maximumGapMs);
  for (const auto& sample : samples) EXPECT_TRUE(accumulator.add(sample));
  EXPECT_TRUE(accumulator.controlEnded());
  EXPECT_EQ(accumulator.size(), 31U);
  EXPECT_EQ(accumulator.receivedSamples(), samples.size());
  EXPECT_TRUE(!accumulator.summary().controlEndSeen);

  coffeeroast::PidAnalysisReport report{};
  EXPECT_EQ(coffeeroast::analyzeProfileCalibration(accumulator, config(), report),
            coffeeroast::PidAnalysisReject::EndMarkerMissing);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2) {
    (void)loadFixture(argv[1]);
    return 0;
  }
  testGoodTraceUsesMarkerAndProducesBoundedProposal();
  testEndMarkerIsRequiredAndCoolingAfterMarkerIsIgnored();
  testQualityRejectsSaturationResponseAndGap();
  testTooManySamplesIsRejectedBeforeParsing();
  testPausedCommandsDoNotContaminateFitOrReplay();
  testWeakHoldoutIsRejected();
  testPhysicallyImplausibleAmbientIsRejected();
  testAccumulatorIsBoundedAndWrapSafe();
  testDirectAccumulatorParityAndAppliedFanModel();
  testInputValidationAndAnalyzerTimestampWrap();
  testAccumulatorStopsAtCoolingWithoutInventingMarker();
  if (failures != 0) { std::cerr << failures << " profile calibration assertion(s) failed\n"; return 1; }
  std::cout << "CoffeeRoast profile calibration tests passed\n";
  return 0;
}
