#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast {

constexpr std::size_t kMaxRecipePoints = 128;
constexpr std::uint32_t kMaxRecipeDurationMs = 3'600'000U;
constexpr std::size_t kRecipeNameCapacity = 65;
constexpr std::size_t kRecipeDescriptionCapacity = 769;
constexpr std::size_t kSerialLineCapacity = 384;
constexpr std::size_t kRecipeRecordCapacity = 2432;
constexpr std::size_t kWifiSsidCapacity = 33;
// WPA2 accepts either an 8..63 character passphrase or a 64-hex raw PSK.
// Keep one additional byte for the terminating NUL in the latter case.
constexpr std::size_t kWifiPassphraseCapacity = 65;
constexpr std::size_t kWifiRecordCapacity = 128;
constexpr std::size_t kActiveRunRecordSize = 32;
constexpr std::size_t kControlClientIdCapacity = 33;
constexpr std::size_t kControlRequestIdCapacity = 37;
constexpr std::size_t kControlRequestCacheCapacity = 32;
constexpr std::size_t kTelemetryHistoryCapacity = 120;
// Keep the complete HTTP response (headers plus JSON) below the target-proven
// 1 KiB send envelope even while a control WebSocket owns another TCP socket.
constexpr std::size_t kTelemetryPageCapacity = 3;
constexpr std::size_t kPairingClientIdCapacity = 33;
constexpr std::size_t kPairingClientDigestSize = 32;
constexpr std::size_t kMaximumPairingClients = 4;
constexpr std::size_t kPairingClientRecordCapacity = 320;
constexpr std::size_t kAutoEnrollSecretSize = 32;
constexpr std::size_t kAutoEnrollSecretRecordSize = 44;
constexpr std::size_t kRoastLogFrameSize = 96;
constexpr std::size_t kRoastLogFirmwareVersionCapacity = 17;
constexpr std::size_t kRoastLogRecipeIdCapacity = 25;
constexpr std::size_t kMaximumStoredRoastLogs = 20;
constexpr std::size_t kMaximumRoastLogFramesPerRun = 4000;
constexpr std::size_t kRoastLogQueueCapacity = 24;

enum class LineEvent : std::uint8_t {
  None,
  Ready,
  Overflow,
};

class BoundedLineBuffer {
 public:
  LineEvent push(char value);
  const char* line() const { return data_.data(); }
  void consume();

 private:
  std::array<char, kSerialLineCapacity> data_{};
  std::size_t length_{0};
  bool discarding_{false};
  bool ready_{false};
};

enum class CommandType : std::uint8_t {
  Invalid,
  Unknown,
  Info,
  Status,
  RecipeBegin,
  RecipePoint,
  RecipeCommit,
  WifiScan,
  WifiSet,
  WifiStatus,
  WifiProbe,
  WifiTest,
  WifiForget,
  PairingIssue,
  PairingRevoke,
  PairingList,
  EscIdentify,
  Start,
  Pause,
  Resume,
  Stop,
  FaultReset,
  CompleteAcknowledge,
};

struct ParsedCommand {
  CommandType type{CommandType::Invalid};
  std::uint32_t revision{0};
  std::size_t pointCount{0};
  float kp{0.0F};
  float ki{0.0F};
  float kd{0.0F};
  std::uint32_t futureMs{0};
  std::size_t pointIndex{0};
  std::uint32_t pointTimeMs{0};
  float targetC{0.0F};
  float fanPercent{0.0F};
  std::array<char, kWifiSsidCapacity> wifiSsid{};
  std::array<char, kWifiPassphraseCapacity> wifiPassphrase{};
  std::array<char, kPairingClientIdCapacity> pairingClientId{};
};

ParsedCommand parseCommand(const char* line);

enum class RoastState : std::uint8_t {
  Idle,
  Ready,
  Preheat,
  Roasting,
  Paused,
  Interrupted,
  Cooling,
  Completed,
  Fault,
};

enum class FaultCode : std::uint8_t {
  None,
  SensorInvalid,
  SensorStale,
  OverTemperature,
  FanInsufficient,
  ControlLoopStall,
  AdapterFailure,
};

enum class FanControlMode : std::uint8_t {
  PwmOpenLoop,
  EscServoPwmOpenLoop,
};

enum class RecipeError : std::uint8_t {
  None,
  UnsupportedSchema,
  PointCount,
  FirstPointNotZero,
  NonIncreasingTime,
  DurationOutOfRange,
  TargetOutOfRange,
  TargetNotMonotonic,
  FanOutOfRange,
  InvalidPid,
  InvalidMetadata,
  Busy,
};

struct ProfilePoint {
  std::uint32_t timeMs{0};
  float targetC{0.0F};
  float fanPercent{0.0F};
};

struct PidConfig {
  float kp{1.0F};
  float ki{0.15F};
  float kd{3.55F};
  float derivativeFilter{0.25F};
  std::uint32_t futureMs{10'000U};
  float integralMin{-5'000.0F};
  float integralMax{5'000.0F};
};

// Hardware-specific model terms stay outside the persisted recipe. An
// uncalibrated machine therefore retains feedback-only behavior.
struct ThermalControlConfig {
  bool feedForwardEnabled{false};
  float baseHeaterPercent{0.0F};
  // Compensate the temperature-dependent process heat loss around a named
  // reference instead of forcing the integral term to learn it every run.
  float heaterPercentPerTargetC{0.0F};
  float targetReferenceC{100.0F};
  float heaterPercentPerTargetRoRCPerMin{0.0F};
  float heaterPercentPerFanPercent{0.0F};
  // One-sided model-bias trim: catch-up below the trajectory is untouched,
  // while positive tracking error reduces heat before thermal inertia grows.
  float overshootCorrectionPercentPerC{0.0F};
  float fanReferencePercent{80.0F};
  float rorFeedbackHorizonSeconds{0.0F};
  float rateFilter{0.20F};
  std::uint32_t minimumRateSampleMs{1'000U};
  float middleStageStartC{150.0F};
  float lateStageStartC{190.0F};
  std::array<float, 3> pidGainScale{{1.0F, 1.0F, 1.0F}};
};

struct Recipe {
  std::uint16_t schemaVersion{1};
  std::uint32_t revision{1};
  std::array<char, kRecipeNameCapacity> name{};
  std::array<char, kRecipeDescriptionCapacity> description{};
  std::array<ProfilePoint, kMaxRecipePoints> points{};
  std::size_t pointCount{0};
  PidConfig pid{};
};

RecipeError validateRecipe(const Recipe& recipe);
bool encodeRecipeRecord(const Recipe& recipe, std::array<std::uint8_t, kRecipeRecordCapacity>& record,
                        std::size_t& recordSize);
bool decodeRecipeRecord(const std::uint8_t* record, std::size_t recordSize, Recipe& recipe);

struct WifiCredentials {
  std::array<char, kWifiSsidCapacity> ssid{};
  std::array<char, kWifiPassphraseCapacity> passphrase{};
};

bool validWifiCredentials(const WifiCredentials& credentials);
bool encodeWifiRecord(const WifiCredentials& credentials, std::array<std::uint8_t, kWifiRecordCapacity>& record,
                      std::size_t& recordSize);
bool decodeWifiRecord(const std::uint8_t* record, std::size_t recordSize, WifiCredentials& credentials);
bool constantTimeEqual(const std::uint8_t* left, const std::uint8_t* right, std::size_t size);
bool decodePercentEncoded(const char* encoded, std::size_t encodedSize,
                          char* destination, std::size_t capacity);

struct ActiveRunContext {
  std::uint64_t runId{0U};
  std::uint32_t recipeRevision{0U};
  std::uint32_t startDeviceTimeMs{0U};
};

bool encodeActiveRunRecord(const ActiveRunContext& context,
                           std::array<std::uint8_t, kActiveRunRecordSize>& record);
bool decodeActiveRunRecord(const std::uint8_t* record, std::size_t recordSize,
                           ActiveRunContext& context);

using AutoEnrollSecret = std::array<std::uint8_t, kAutoEnrollSecretSize>;
bool validAutoEnrollSecret(const AutoEnrollSecret& secret);
bool encodeAutoEnrollSecretRecord(
    const AutoEnrollSecret& secret,
    std::array<std::uint8_t, kAutoEnrollSecretRecordSize>& record);
bool decodeAutoEnrollSecretRecord(const std::uint8_t* record, std::size_t recordSize,
                                  AutoEnrollSecret& secret);

struct PairingClient {
  std::array<char, kPairingClientIdCapacity> id{};
  std::array<std::uint8_t, kPairingClientDigestSize> digest{};
  bool occupied{false};
};

class PairingClientRegistry {
 public:
  std::size_t count() const;
  const PairingClient* at(std::size_t index) const;
  bool upsert(const char* clientId, const std::array<std::uint8_t, kPairingClientDigestSize>& digest);
  bool revoke(const char* clientId);
  bool authenticate(const std::uint8_t* digest, std::array<char, kPairingClientIdCapacity>& clientId) const;
  void clearSensitive();

 private:
  std::array<PairingClient, kMaximumPairingClients> clients_{};
};

bool encodePairingClientRecord(const PairingClientRegistry& clients,
                               std::array<std::uint8_t, kPairingClientRecordCapacity>& record,
                               std::size_t& recordSize);
bool decodePairingClientRecord(const std::uint8_t* record, std::size_t recordSize,
                               PairingClientRegistry& clients);

enum class ControlAction : std::uint8_t { Start, Pause, Resume, Stop, Acknowledge };
enum class LeaseAcquireResult : std::uint8_t { Acquired, Existing, Busy, Invalid };
enum class RequestCheckResult : std::uint8_t { NewRequest, Duplicate, Conflict, Invalid };

bool validControlIdentifier(const char* value, std::size_t capacity);

class ControlLease {
 public:
  explicit ControlLease(std::uint32_t timeoutMs = 15'000U) : timeoutMs_(timeoutMs) {}
  LeaseAcquireResult acquire(std::uint32_t nowMs, const char* clientId, std::uint64_t proposedToken);
  bool validateAndRenew(std::uint32_t nowMs, const char* clientId, std::uint64_t token);
  bool release(std::uint32_t nowMs, const char* clientId, std::uint64_t token);
  void revokeClient(const char* clientId);
  bool active(std::uint32_t nowMs);
  std::uint64_t token() const { return token_; }
  std::uint32_t remainingMs(std::uint32_t nowMs) const;

 private:
  void expireIfNeeded(std::uint32_t nowMs);
  std::array<char, kControlClientIdCapacity> clientId_{};
  std::uint64_t token_{0U};
  std::uint32_t lastActivityMs_{0U};
  std::uint32_t timeoutMs_{15'000U};
  bool active_{false};
};

struct CachedControlResult {
  bool accepted{false};
  std::uint16_t statusCode{200U};
};

class ControlRequestCache {
 public:
  RequestCheckResult check(const char* clientId, const char* requestId, ControlAction action,
                           CachedControlResult& result) const;
  bool remember(const char* clientId, const char* requestId, ControlAction action, CachedControlResult result);
  void forgetClient(const char* clientId);

 private:
  struct Entry {
    std::array<char, kControlClientIdCapacity> clientId{};
    std::array<char, kControlRequestIdCapacity> requestId{};
    ControlAction action{ControlAction::Start};
    CachedControlResult result{};
    bool occupied{false};
  };
  std::array<Entry, kControlRequestCacheCapacity> entries_{};
  std::size_t next_{0U};
};

float targetAt(const Recipe& recipe, std::uint32_t elapsedMs);
float fanAt(const Recipe& recipe, std::uint32_t elapsedMs);
std::uint32_t recipeDurationMs(const Recipe& recipe);

class PidController {
 public:
  void configure(const PidConfig& config);
  void reset(std::uint32_t nowMs, float measurement);
  void resume(std::uint32_t nowMs, float measurement);
  float update(std::uint32_t nowMs, float setpoint, float measurement);
  float update(std::uint32_t nowMs, float setpoint, float measurement,
               float outputBiasPercent, float gainScale);
  float integral() const { return integral_; }

 private:
  PidConfig config_{};
  std::uint32_t previousTimeMs_{0};
  float previousMeasurement_{0.0F};
  float integral_{0.0F};
  float filteredDerivative_{0.0F};
  bool initialized_{false};
};

struct ThermalControlResult {
  float heaterDemandPercent{0.0F};
  float feedForwardPercent{0.0F};
  float targetRoRCPerMin{0.0F};
  float measuredRoRCPerMin{0.0F};
};

class ProfileThermalController {
 public:
  void configure(const PidConfig& pid, const ThermalControlConfig& thermal);
  void reset(std::uint32_t nowMs, float measurement);
  void resume(std::uint32_t nowMs, float measurement);
  ThermalControlResult update(std::uint32_t nowMs, float targetC, float futureTargetC,
                              std::uint32_t lookaheadMs, float measurementC,
                              float fanDemandPercent);

 private:
  float gainScale(float targetC) const;
  void updateMeasuredRate(std::uint32_t nowMs, float measurementC);

  PidController pid_{};
  ThermalControlConfig config_{};
  std::uint32_t previousRateTimeMs_{0U};
  float previousRateMeasurementC_{0.0F};
  float measuredRoRCPerMin_{0.0F};
  bool rateInitialized_{false};
};

class HeaterWindow {
 public:
  explicit HeaterWindow(std::uint32_t windowMs = 500U, std::uint32_t minimumPulseMs = 100U);
  void reset(std::uint32_t nowMs);
  bool update(std::uint32_t nowMs, float powerPercent, bool enabled);
  std::uint32_t windowMs() const { return windowMs_; }
  std::uint32_t minimumPulseMs() const { return minimumPulseMs_; }

 private:
  std::uint32_t windowMs_;
  std::uint32_t minimumPulseMs_;
  std::uint32_t windowStartMs_{0};
  std::uint32_t latchedOnMs_{0};
  float remainderMs_{0.0F};
  bool initialized_{false};
  bool wasEnabled_{false};
};

struct SensorFrame {
  float temperatureC{0.0F};
  bool temperatureValid{false};
  float fanAppliedPercent{0.0F};
  bool fanFeedbackValid{false};
  std::uint32_t temperatureAgeMs{0};
  float rawTemperatureC{0.0F};
  bool rawTemperaturePresent{false};
};

struct ControllerConfig {
  FanControlMode fanControlMode{FanControlMode::PwmOpenLoop};
  bool allowOpenLoopHeating{false};
  // Machine/batch reference airflow. Recipe fan values are stored as a
  // backward-compatible percentage of this base (100 % == factor 1.0).
  float batchBaseFanPercent{30.0F};
  // Independent safety floor while heating is possible. This must not be
  // overwritten by the batch calibration.
  float minimumHeatingFanPercent{5.0F};
  // Demand used if no recipe-specific airflow reference is available.
  float fallbackFanPercent{30.0F};
  // Zero means not configured: never infer a safe 100% during migration.
  float absoluteFanLimitPercent{0.0F};
  // Zero means legacy mode: normal post-roast/manual-stop cooling keeps the
  // historical batchBaseFanPercent until this machine setting is saved.
  float normalCoolingFanPercent{0.0F};
  // Runtime batch/reference ratio, frozen at start; never persisted as a setting.
  float normalCoolingFanMassFactor{1.0F};
  float coolingCompleteC{60.0F};
  // Reject one-sample false lows without reintroducing a general temperature
  // plausibility filter.
  std::uint32_t coolingCompleteStableMs{10'000U};
  float maximumTemperatureC{250.0F};
  std::uint32_t temperatureStaleMs{1500U};
  std::uint32_t fanReadyStableMs{500U};
  std::uint32_t fanStartTimeoutMs{10'000U};
  std::uint32_t fanFailureGraceMs{2'000U};
  std::uint32_t maximumPauseMs{120'000U};
  std::uint32_t heaterWindowMs{500U};
  std::uint32_t heaterMinimumPulseMs{100U};
  ThermalControlConfig thermalControl{};
};

struct OutputSnapshot {
  RoastState state{RoastState::Idle};
  FaultCode fault{FaultCode::None};
  std::uint32_t elapsedMs{0};
  std::uint32_t processElapsedMs{0};
  float temperatureC{0.0F};
  float targetC{0.0F};
  float heaterDemandPercent{0.0F};
  bool heaterOn{false};
  float fanDemandPercent{0.0F};
  float fanRequestedPercent{0.0F};
  float recipeFanFactor{0.0F};
  bool fanLimitActive{false};
  float feedForwardPercent{0.0F};
  float targetRoRCPerMin{0.0F};
  float measuredRoRCPerMin{0.0F};
};

struct TelemetrySample {
  std::uint64_t sequence{0U};
  // Device-authoritative roast identity. Zero means no active/recoverable run.
  std::uint64_t runId{0U};
  std::uint32_t deviceTimeMs{0U};
  std::uint32_t elapsedMs{0U};
  std::uint32_t processElapsedMs{0U};
  RoastState state{RoastState::Idle};
  FaultCode fault{FaultCode::None};
  float temperatureC{0.0F};
  float targetC{0.0F};
  std::uint16_t heaterPermille{0U};
  std::uint16_t fanDemandPermille{0U};
  std::uint16_t fanAppliedPermille{0U};
  bool heaterOn{false};
  bool sensorOk{false};
};

struct TelemetryPage {
  std::array<TelemetrySample, kTelemetryPageCapacity> samples{};
  std::size_t count{0U};
  std::uint64_t oldestSequence{0U};
  std::uint64_t newestSequence{0U};
  std::uint64_t nextAfterSequence{0U};
  bool gap{false};
  bool more{false};
};

enum class RoastLogRecordType : std::uint8_t {
  Start = 1,
  Sample = 2,
  SafetyEvent = 3,
  Finish = 4,
  // Critical pre-transition snapshot; unlike FINISH it preserves active output.
  ControlEnd = 5,
  // Fixed-size provenance records.  These are deliberately separate from
  // telemetry so old v1-v3 frames retain their original meaning.
  Metadata = 6,
};

enum class RoastLogMetadataKind : std::uint8_t {
  None = 0,
  AppliedPid = 1,
  AppliedThermalControl = 2,
};

enum class RoastLogEndReason : std::uint8_t {
  None = 0,
  RecipeCompleted = 1,
  UserStopped = 2,
  Fault = 3,
  Interrupted = 4,
  PauseTimeout = 5,
  AutoStopped = 6,
};

enum class RoastLogScanIssue : std::uint8_t {
  None,
  PartialTail,
  CorruptFrame,
  InvariantViolation,
  UnexpectedAfterFinish,
  CapacityReached,
};

struct RoastLogFrame {
  bool temperatureCorrected{false}; // CRLG v5: frozen process scale, never rescale
  RoastLogRecordType type{RoastLogRecordType::Start};
  std::uint32_t sequence{0U};
  std::uint64_t runId{0U};
  std::uint32_t deviceTimeMs{0U};
  std::uint32_t elapsedMs{0U};
  std::uint32_t recipeRevision{0U};
  std::int32_t temperatureMilliC{0};
  std::int32_t targetMilliC{0};
  std::uint16_t heaterPermille{0U};
  std::uint16_t fanDemandPermille{0U};
  std::uint16_t fanAppliedPermille{0U};
  RoastState state{RoastState::Idle};
  FaultCode fault{FaultCode::None};
  RoastLogEndReason endReason{RoastLogEndReason::None};
  bool heaterOn{false};
  bool sensorOk{false};
  bool paused{false};
  std::array<char, kRoastLogFirmwareVersionCapacity> firmwareVersion{};
  // Stored only in START frames. Version-1 journals decode with an empty ID.
  std::array<char, kRoastLogRecipeIdCapacity> recipeId{};
  // Stored only in Metadata frames.  The complete thermal record is bounded
  // and explicitly serialized; it is not a compiler-layout snapshot.
  RoastLogMetadataKind metadataKind{RoastLogMetadataKind::None};
  PidConfig appliedPid{};
  ThermalControlConfig appliedThermalControl{};
};

struct RoastLogJournalState {
  bool temperatureCorrected{false};
  bool valid{false};
  bool finished{false};
  bool tailDiscarded{false};
  bool capacityReached{false};
  bool controlEndSeen{false};
  bool appliedPidSeen{false};
  bool appliedThermalControlSeen{false};
  PidConfig appliedPid{};
  ThermalControlConfig appliedThermalControl{};
  RoastLogScanIssue issue{RoastLogScanIssue::None};
  std::size_t invalidOffset{0U};
  std::size_t validBytes{0U};
  std::size_t frameCount{0U};
  std::uint32_t nextSequence{0U};
  std::uint64_t runId{0U};
  RoastLogEndReason endReason{RoastLogEndReason::None};
};

struct RoastLogQueueEntry {
  RoastLogFrame frame{};
  bool critical{false};
};

enum class RoastLogQueuePushResult : std::uint8_t {
  Enqueued,
  EnqueuedAfterDroppingSample,
  EnqueuedInReservedCriticalSlot,
  SampleRejected,
  CriticalRejected,
};

class RoastLogEventQueue {
 public:
  RoastLogQueuePushResult push(const RoastLogQueueEntry& entry);
  bool pop(RoastLogQueueEntry& entry);
  std::size_t size() const { return size_ + (reservedCriticalOccupied_ ? 1U : 0U); }

 private:
  std::array<RoastLogQueueEntry, kRoastLogQueueCapacity> entries_{};
  std::size_t size_{0U};
  RoastLogQueueEntry reservedCritical_{};
  bool reservedCriticalOccupied_{false};
};

bool encodeRoastLogFrame(const RoastLogFrame& frame,
                         std::array<std::uint8_t, kRoastLogFrameSize>& encoded);
bool decodeRoastLogFrame(const std::uint8_t* encoded, std::size_t size, RoastLogFrame& frame);
RoastLogJournalState scanRoastLogJournal(const std::uint8_t* bytes, std::size_t size);
RoastLogFrame makeRoastLogControlEndFrame(
    const ActiveRunContext& context, std::uint32_t deviceTimeMs,
    const OutputSnapshot& snapshot, float fanAppliedPercent, bool sensorOk,
    RoastLogEndReason reason);
RoastLogFrame makeRoastLogMetadataFrame(
    const ActiveRunContext& context, RoastLogMetadataKind kind,
    const PidConfig& appliedPid, const ThermalControlConfig& appliedThermalControl);
const char* roastLogRecordTypeName(RoastLogRecordType type);
const char* roastLogEndReasonName(RoastLogEndReason reason);

class TelemetryHistory {
 public:
  std::uint64_t append(TelemetrySample sample);
  std::size_t size() const { return size_; }
  std::uint64_t oldestSequence() const;
  std::uint64_t newestSequence() const;
  const TelemetrySample* at(std::size_t chronologicalIndex) const;
  TelemetryPage pageAfter(std::uint64_t afterSequence) const;

 private:
  std::array<TelemetrySample, kTelemetryHistoryCapacity> samples_{};
  std::size_t nextIndex_{0U};
  std::size_t size_{0U};
  std::uint64_t nextSequence_{1U};
};

class StandaloneController {
 public:
  explicit StandaloneController(ControllerConfig config = {});

  void boot(std::uint32_t nowMs, const SensorFrame& sensors);
  void markInterrupted();
  RecipeError loadRecipe(const Recipe& recipe);
  bool start(std::uint32_t nowMs);
  bool pause(std::uint32_t nowMs);
  bool resume(std::uint32_t nowMs, const SensorFrame& sensors);
  bool stop(std::uint32_t nowMs);
  // Returns the boundary that tick() is about to cross, allowing the adapter
  // to journal the active snapshot before tick changes outputs/state.
  RoastLogEndReason controlEndReasonBeforeTick(std::uint32_t nowMs,
                                               const SensorFrame& sensors) const;
  bool resetFault(std::uint32_t nowMs, const SensorFrame& sensors);
  bool acknowledgeCompleted();
  bool setAbsoluteFanLimitPercent(float percent);
  void invalidateAbsoluteFanLimit();
  bool fanLimitConfigured() const;
  float absoluteFanLimitPercent() const;
  bool setBatchBaseFanPercent(float percent);
  bool setNormalCoolingFanPercent(float percent);
  bool setNormalCoolingFanBatchMass(std::uint16_t beanMassG, std::uint16_t referenceMassG);
  bool normalCoolingFanConfigured() const;
  float normalCoolingFanPercent() const;
  bool setMinimumHeatingFanPercent(float percent);
  bool setFanSpeedSettings(float minimumPercent, float fallbackPercent);
  void emergencyFault(FaultCode fault);

  OutputSnapshot tick(std::uint32_t nowMs, const SensorFrame& sensors);
  const OutputSnapshot& snapshot() const { return output_; }
  bool hasRecipe() const { return hasRecipe_; }
  std::uint32_t recipeRevision() const { return hasRecipe_ ? recipe_.revision : 0U; }
  std::size_t recipePointCount() const { return hasRecipe_ ? recipe_.pointCount : 0U; }
  std::uint32_t activeRecipeDurationMs() const { return hasRecipe_ ? recipeDurationMs(recipe_) : 0U; }

 private:
  void setSafeOutput(RoastState state, float fanPercent);
  void latchFault(FaultCode fault);
  bool sensorFrameSafe(const SensorFrame& sensors) const;
  bool fanCommandSufficient(const SensorFrame& sensors) const;
  bool coolingCompleteStable(std::uint32_t nowMs, float temperatureC);
  void beginPostRoastCooling(std::uint32_t nowMs);
  float activeFanDemand(std::uint32_t elapsedMs) const;
  void setFanDemand(float requestedPercent, float recipeFactor = 0.0F);
  void setActiveFanDemand(std::uint32_t elapsedMs);

  ControllerConfig config_;
  Recipe recipe_{};
  bool hasRecipe_{false};
  ProfileThermalController thermalController_{};
  HeaterWindow heaterWindow_;
  OutputSnapshot output_{};
  SensorFrame lastSensors_{};
  std::uint32_t roastStartMs_{0};
  std::uint32_t processStartMs_{0};
  std::uint32_t pausedElapsedMs_{0};
  std::uint32_t pauseStartedMs_{0};
  std::uint32_t preheatStartedMs_{0};
  std::uint32_t fanReadySinceMs_{0};
  std::uint32_t fanLowSinceMs_{0};
  std::uint32_t coolingBelowSinceMs_{0};
  bool fanReadyTiming_{false};
  bool fanLowTiming_{false};
  bool coolingBelowTiming_{false};
  bool processTimingActive_{false};
  // Retained through Completed/Ready to avoid restarting an expired cooldown.
  bool postRoastCoolingCycle_{false};
  std::uint32_t postRoastCoolingStartedMs_{0};
};

const char* stateName(RoastState state);
const char* faultName(FaultCode fault);

}  // namespace coffeeroast
