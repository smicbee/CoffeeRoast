#pragma once

#include "NetworkDiscovery.h"

#include <Arduino.h>
#include <WebServer.h>
#include "HttpHeaderAdmission.h"
#include <DNSServer.h>

#include "vendor/WebSockets/WebSocketsServer.h"
#include <CoffeeRoastStandaloneCore.h>
#include "coffeeroast/calibration.hpp"
#include "coffeeroast/profile_calibration.hpp"
#include "coffeeroast/ota_policy.hpp"
#include "coffeeroast/mqtt_policy.hpp"
#include "coffeeroast/fan_limit.hpp"
#include "RecipeStore.h"
#include "RoastLogStore.h"
#include "OtaInstaller.h"
#include <array>

// Read-only, bounded transport breadcrumbs.  Values are deliberately numeric
// and contain no request metadata, credentials, addresses, headers, or bodies.
struct HttpDiagnosticsSnapshot {
  std::uint32_t iterationStartMs{0U};
  std::uint32_t iterationEndMs{0U};
  std::uint32_t phaseMs{0U};
  std::uint32_t acceptedRequests{0U};
  std::array<std::uint32_t, 10> lifecycleReasons{};
  std::uint32_t headerRequestedBytes{0U};
  std::uint32_t headerWrittenBytes{0U};
  std::uint32_t bodyRequestedBytes{0U};
  std::uint32_t bodyWrittenBytes{0U};
  std::uint32_t lastCloseStartMs{0U};
  std::uint32_t lastCloseEndMs{0U};
  std::uint32_t stackFreeBytes{0U};
  std::uint32_t stackHighWaterBytes{0U};
  std::uint32_t freeHeapBytes{0U};
  std::uint32_t internalLargestFreeBytes{0U};
  std::uint32_t internalMinimumFreeBytes{0U};
  std::uint32_t psramSizeBytes{0U};
  std::uint32_t psramFreeBytes{0U};
  std::uint32_t liveClientCount{0U};
  std::uint32_t liveClientLimit{0U};
  std::uint32_t lastWebSocketRejectReason{0U};
  std::int32_t fd{-1};
  std::uint8_t phase{0U};
  std::uint8_t lastError{0U};
};

struct HttpDiagnosticsState {
  HttpDiagnosticsSnapshot snapshot{};
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
};

// Small, non-sensitive read-only reset diagnostic. No network identifiers,
// credentials, addresses, or user data are represented here.
enum class ResetDiagnosticsFailureStage : std::uint8_t {
  None = 0U,
  ClockUnavailable = 1U,
  Disconnected = 2U,
  HttpBegin = 3U,
  Transport = 4U,
  HttpResponse = 5U,
};

struct ResetDiagnosticsReport {
  std::uint8_t schemaVersion{2U};
  std::array<char, 33> eventId{};
  std::array<char, 33> deviceId{};
  std::array<char, 32> firmware{};
  std::array<char, 32> resetReason{};
  std::uint32_t resetCode{0U};
  std::uint32_t uptimeMs{0U};
  // Retained loop breadcrumb from the previous watchdog reset. Values in the
  // 110..123 range identify the phase-11 call boundary without exposing data.
  std::uint32_t watchdogLoopPhase{0U};
  std::uint32_t previousUptimeMs{0U};
  bool previousContextValid{false};
  bool uploadEnabled{false};
  bool uploadAttempted{false};
  bool uploadAccepted{false};
  std::uint16_t lastHttpStatus{0U};
  std::uint8_t uploadAttempts{0U};
  // Transport diagnostics stay local; schema2 uploads reset context only.
  ResetDiagnosticsFailureStage failureStage{ResetDiagnosticsFailureStage::None};
  std::int32_t failureCode{0};
  std::int32_t tlsLastError{0};
};

class BoundedWebServer final : public WebServer {
 public:
  explicit BoundedWebServer(int port) : WebServer(port) {}
  void handleClient();
  void close() override;
  static constexpr std::uint8_t kKeepAliveMaxRequests = 4U;
  static constexpr std::uint32_t kKeepAliveBudgetMs = 250U;
  bool canPreserveCurrentClient() const;
  void preserveCurrentClient() { preserveCurrentClient_ = true; }
  void setDiagnostics(HttpDiagnosticsState* diagnostics) { diagnostics_ = diagnostics; }

 protected:
  size_t _currentClientWrite(const char* data, size_t length) override;
  size_t _currentClientWrite_P(PGM_P data, size_t length) override;

 private:
  // Two parked clients within the existing TCP capacity, not more sockets or
  // backlog. Single worker still owns WebServer, parser and WebSockets.
  struct PendingClient {
    NetworkClient client;
    coffeeroast::HttpHeaderAdmission header;
    std::uint32_t acceptedMs{0U};
    std::uint8_t requests{0U};
    bool occupied{false};
    bool ready{false};
  };
  std::array<PendingClient, 2> pending_{};
  std::size_t nextClient_{0U};
  void closeSlot(std::size_t index, coffeeroast::HttpLifecycleReason reason);
  bool preserveCurrentClient_{false};
  std::uint8_t currentClientRequests_{0U};
  std::uint32_t currentClientAcceptedMs_{0U};
  HttpDiagnosticsState* diagnostics_{nullptr};
};

struct LocalNetworkApiConfig {
  const char* hostname;
  const char* firmwareVersion;
  const char* hardwareId;
  const char* deviceId;
  std::uint8_t protocolVersion;
  bool validatedAirflowInterlock;
  bool prototypeOpenLoopHeating;
  bool localWebControlEnabled;
  bool autoEnrollmentEnabled;
  bool bootloaderRollbackBuildEnabled;
  std::uint8_t builtInRecipeCount;
  bool fanLimitSupported{false};
};

struct FanLimitApiState {
  bool supported{false};
  bool configured{false};
  std::uint16_t limitCentipercent{0U};
  std::uint32_t revision{0U};
  bool pending{false};
  bool failed{false};
  bool mutationAllowed{false};
  bool normalCoolingSupported{false};
  bool normalCoolingConfigured{false};
  std::uint16_t normalCoolingRequestedCentipercent{0U};
  std::uint16_t normalCoolingEffectiveCentipercent{0U};
  std::uint16_t normalCoolingReferenceMassG{100U};
  std::uint16_t normalCoolingBatchMassG{100U};
  std::uint32_t normalCoolingRevision{0U};
  bool normalCoolingPending{false};
  bool normalCoolingFailed{false};
  bool normalCoolingRecordInvalid{false};
  bool normalCoolingMutationAllowed{false};
};

using NetworkControlHandler = bool (*)(coffeeroast::ControlAction action,
                                       const char* clientId,
                                       std::uint64_t leaseToken,
                                       bool usbSelfRequest);
using MqttConfigHandler = bool (*)(const coffeeroast::MqttConfig& config,
                                   const char* clientId, std::uint64_t leaseToken);
using PairingExchangeHandler = bool (*)(const char* clientId, const char* pairingCode,
                                        std::array<char, 65>& issuedToken);
using AutoEnrollIssueHandler = bool (*)(const char* clientId,
                                        std::array<char, 65>& issuedToken);
using AutoEnrollAuthenticateHandler = bool (*)(const char* clientId, const char* token);
enum class RecipeMutationAction : std::uint8_t { Upsert, Activate, Delete, UpsertAndActivate };
using RecipeMutationHandler = RecipeStoreResult (*)(RecipeMutationAction action, const char* id,
                                                     const coffeeroast::Recipe* recipe,
                                                     bool usbSelfRequest);
enum class RecoveryWifiAction : std::uint8_t { Configure, Forget };
using RecoveryWifiHandler = bool (*)(RecoveryWifiAction action,
                                    const coffeeroast::WifiCredentials& credentials);
struct RecoveryWifiNetwork {
  std::array<char, coffeeroast::kWifiSsidCapacity> ssid{};
  std::int32_t rssiDbm{0};
  bool encrypted{false};
};
constexpr std::size_t kMaximumRecoveryWifiNetworks = 20U;
using RecoveryWifiScanHandler = bool (*)();
enum class CalibrationApiAction : std::uint8_t {
  Start,
  Supervise,
  Save,
  ApplyProposal,
  RestorePrevious,
  AnalyzeLog,
  Abort,
  PreviewStart,
  PreviewUpdate,
  PreviewStop,
  SetBatchMass,
  TemperatureSave,
  FanLimitSave,
  FanSettingsSave,
  NormalCoolingFanSave,
};
struct CalibrationConfirmations {
  unsigned temperatureFactorMilli{1000};
  std::uint16_t fanLimitCentipercent{0U};
  std::uint32_t expectedFanLimitRevision{0U};
  bool operatorConfirmed{false};
  bool roasterPrepared{false};
  bool ventilationReady{false};
  bool emergencyStopReachable{false};
  std::uint16_t beanMassG{0U};
  coffeeroast::CalibrationMode mode{coffeeroast::CalibrationMode::FanOnly};
  float fanPercent{80.0F};
  float heaterPercent{30.0F};
  coffeeroast::CalibrationDurationMode durationMode{
      coffeeroast::CalibrationDurationMode::Bounded};
  std::uint32_t holdMs{30'000U};
  float previewFanPercent{70.0F};
  std::uint16_t normalCoolingFanCentipercent{0U};
  std::uint32_t expectedNormalCoolingFanRevision{0U};
  coffeeroast::PersistentBatchFanCalibration manualCalibration{};
  coffeeroast::FanControlMode fanControlMode{
      coffeeroast::FanControlMode::PwmOpenLoop};
  bool profileCalibration{false};
  bool profileFanPresent{false};
  std::array<char, kRecipeIdCapacity> activeRecipeId{};
  std::uint32_t activeRecipeRevision{0U};
  std::uint32_t reportId{0U};
  std::uint32_t expectedPidVersion{0U};
  std::uint64_t analysisRunId{0U};
  bool applyConfirmed{false};
  bool usbSelfRequest{false};
};
using CalibrationHandler = coffeeroast::CalibrationError (*)(
    CalibrationApiAction action, const CalibrationConfirmations& confirmations,
    const char* clientId, std::uint64_t leaseToken);
enum class OtaLifecycleAction : std::uint8_t { Authorize, Complete, Failed };
using OtaLifecycleHandler = coffeeroast::OtaPolicyError (*)(
    OtaLifecycleAction action, const coffeeroast::OtaManifest& manifest,
    const char* clientId, std::uint64_t leaseToken);
enum class AutoStopMode : std::uint8_t { Disabled = 0U, Time = 1U, Temperature = 2U };
struct AutoStopConfig {
  bool enabled{false};
  AutoStopMode mode{AutoStopMode::Disabled};
  std::uint32_t elapsedMs{0U};
  float temperatureC{0.0F};
};
enum class AutoStopAction : std::uint8_t { Read, Write };
using AutoStopHandler = bool (*)(AutoStopAction action, const char* recipeId,
                                 const AutoStopConfig& requested,
                                 AutoStopConfig& effective);

class LocalNetworkApi {
 public:
  LocalNetworkApi(const LocalNetworkApiConfig& config, RoastLogStore& roastLogStore,
                  RecipeStore& recipeStore,
                  NetworkControlHandler controlHandler,
                  PairingExchangeHandler pairingExchangeHandler,
                  AutoEnrollIssueHandler autoEnrollIssueHandler,
                  AutoEnrollAuthenticateHandler autoEnrollAuthenticateHandler,
                  RecipeMutationHandler recipeMutationHandler,
                  RecoveryWifiHandler recoveryWifiHandler,
                  RecoveryWifiScanHandler recoveryWifiScanHandler,
                  CalibrationHandler calibrationHandler,
                  OtaLifecycleHandler otaLifecycleHandler,
                  MqttConfigHandler mqttConfigHandler,
                  AutoStopHandler autoStopHandler);
  ~LocalNetworkApi();

  void initialize();
  void updateTemperatureCorrection(unsigned factorMilli, float rawC, bool valid,
                                   bool pending, bool failed, bool calibrationStale);
  void updateSnapshot(const coffeeroast::StandaloneController& controller,
                      const coffeeroast::OutputSnapshot& liveOutput, const char* outputOwner,
                      float fanAppliedPercent,
                      const coffeeroast::PairingClientRegistry& pairingClients,
                      const char* activeRecipeId);
  void updateActiveRunContext(const coffeeroast::ActiveRunContext* context);
  void updateBatchMass(std::uint16_t massG, float fanPercent);
  void updateRecoveryAp(bool active, bool automatic, const char* ssid,
                        const std::array<std::uint8_t, 32>& codeDigest);
  void updateRecoveryWifiScan(bool pending, bool valid,
                              const std::array<RecoveryWifiNetwork,
                                               kMaximumRecoveryWifiNetworks>& networks,
                              std::size_t count);
  void updateCalibration(const coffeeroast::CalibrationRunner& calibration,
                         const coffeeroast::BatchFanCalibration& storedFan,
                         const coffeeroast::CalibrationReport& storedReport,
                         coffeeroast::FanControlMode fanControlMode,
                         bool persistencePending, bool persistenceFailed,
                         bool fanPreviewActive = false,
                         float fanPreviewTargetPercent = 0.0F);
  void updateProfileCalibration(
      const coffeeroast::ProfileCalibrationSession& session,
      const coffeeroast::PidAnalysisReport& report,
      std::uint32_t reportId, std::uint32_t pidVersion,
      bool previousPidAvailable);
  void updateMqttStatus(const coffeeroast::MqttConfig& config, bool bridgeEnabled,
                        bool connected, bool persistencePending);
  void updateOtaBootValidation(bool pending);
  void updateFanLimit(const FanLimitApiState& state, float requested, float demand,
                      float factor, const char* source);
  void updateResetDiagnostics(const ResetDiagnosticsReport& report);
  void service();
  bool suspendForNetworkReconfiguration(std::uint32_t timeoutMs = 2'000U);
  void resumeAfterNetworkReconfiguration();
  void setAutoEnrollmentAvailable(bool available);
  HttpDiagnosticsSnapshot httpDiagnostics() const;
  void revokeClientSession(const char* clientId);
  bool validateQueuedControl(const char* clientId, std::uint64_t leaseToken);
  bool running() const;
  bool mdnsRunning() const;

 private:
  bool initializeHttpScratch();
  bool httpScratchReady() const { return httpScratchReady_; }
  void configureRoutes();
  void start();
  void stop();

  void sendWebUi();
  void sendWebUiChunk();
  void sendDevice();
  void sendState();
  void sendTelemetry();
  void sendRecipes();
  void sendRecipe();
  void sendRecipeCurve();
  void receiveRecipeUpload();
  void sendRecipeUpload();
  void sendRecipeActivate();
  void sendRecipeDelete();
  void sendLogs();
  void sendLogFrames();
  void sendLogAnalysisStatus();
  void sendPairingRequired();
  void sendPairingExchange();
  void sendAutoEnroll();
  void sendAuthCheck();
  void sendRecoveryWifi();
  void forgetRecoveryWifi();
  void sendRecoveryWifiScan();
  void startRecoveryWifiScan();
  void sendAuthenticatedButLocked();
  void sendLeaseAcquire();
  void sendLeaseHeartbeat();
  void sendLeaseRelease();
  void sendControl(coffeeroast::ControlAction action);
  void sendCalibrationStatus();
  void sendCalibrationAction(CalibrationApiAction action);
  void sendOtaStatus();
  void receiveOtaUpload();
  void sendOtaUpload();
  void sendMqttStatus();
  void handleMqttConfig();
  void sendAutoStop();
  void handleAutoStop();
  void sendFanLimit();
  void handleFanLimit();
  void sendNormalCoolingFan();
  void handleNormalCoolingFan();
  void sendNotFound();
  void sendJson(int statusCode, const char* body);
  bool bearerAuthenticated(std::array<char, coffeeroast::kPairingClientIdCapacity>& clientId);
  bool autoEnrolledBearerAuthenticated(const char* clientId);
  bool enrollmentClientAllowed();
  bool enrollmentRateAllowed(std::uint32_t nowMs);
  bool usbSelfRequestAllowed();
  bool localWebRequestAllowed();
  bool authenticatedClientHeader(std::array<char, coffeeroast::kControlClientIdCapacity>& clientId);
  bool readIdentifierHeader(const char* name, char* destination, std::size_t capacity);
  bool readRecipeId(std::array<char, kRecipeIdCapacity>& id);
  void sendRecipeMutationResult(RecipeStoreResult result);
  bool readLeaseToken(std::uint64_t& token);
  bool readAfterSequence(std::uint64_t& sequence);
  bool readOtaManifest(coffeeroast::OtaManifest& manifest,
                       std::array<std::uint8_t, 80>& signature,
                       std::size_t& signatureLength);
  bool recoveryApAvailable();
  bool provisioningAuthorized();
  bool wifiScanAuthorized();
  void sampleTelemetry(std::uint32_t nowMs);
  void ensureHttpTask();
  static void httpTaskEntry(void* context);
  void httpTask();
  void sendLiveTelemetry();
  void handleWebSocketEvent(std::uint8_t client, WStype_t type, std::uint8_t* payload, std::size_t length);
  bool acquireSharedLocalWebLease(std::uint64_t& token);
  bool executePriorityControl(coffeeroast::ControlAction action, const char* requestId,
                              bool& duplicate);

  struct Snapshot {
    unsigned temperatureFactorMilli{1000};
  std::uint16_t fanLimitCentipercent{0U};
  std::uint32_t expectedFanLimitRevision{0U};
    float rawTemperatureC{0.F};
    bool temperatureConfigValid{true};
    bool temperatureWritePending{false};
    bool temperatureWriteFailed{false};
    bool temperatureCalibrationStale{false};
    coffeeroast::OutputSnapshot output{};
    const char* outputOwner{"protection"};
    float fanAppliedPercent{0.0F};
    FanLimitApiState fanLimit{};
    float fanRequestedPercent{0.F};
    float fanEffectivePercent{0.F};
    float fanRecipeFactor{0.F};
    const char* fanSource{"idle"};
    bool hasRecipe{false};
    std::uint32_t recipeRevision{0U};
    std::size_t recipePointCount{0U};
    std::uint32_t recipeDurationMs{0U};
    std::array<char, kRecipeIdCapacity> activeRecipeId{};
    coffeeroast::PairingClientRegistry pairingClients{};
    bool recoveryApActive{false};
    bool recoveryApAutomatic{false};
    std::array<char, coffeeroast::kWifiSsidCapacity> recoveryApSsid{};
    std::array<std::uint8_t, 32> recoveryCodeDigest{};
    bool recoveryWifiScanPending{false};
    bool recoveryWifiScanValid{false};
    std::size_t recoveryWifiNetworkCount{0U};
    std::array<RecoveryWifiNetwork, kMaximumRecoveryWifiNetworks> recoveryWifiNetworks{};
    coffeeroast::CalibrationPhase calibrationPhase{coffeeroast::CalibrationPhase::Idle};
    coffeeroast::CalibrationError calibrationError{coffeeroast::CalibrationError::None};
    coffeeroast::CalibrationMode calibrationMode{coffeeroast::CalibrationMode::FanOnly};
    std::size_t calibrationSampleCount{0U};
    coffeeroast::CalibrationReport calibrationReport{};
    coffeeroast::BatchFanCalibration storedBatchFanCalibration{};
    coffeeroast::CalibrationReport storedCalibrationReport{};
    std::uint32_t heatingDurationMs{0U};
    std::uint32_t heatingRemainingMs{0U};
    bool calibrationRequiresCooling{false};
    coffeeroast::FanControlMode fanControlMode{
        coffeeroast::FanControlMode::PwmOpenLoop};
    bool calibrationPersistencePending{false};
    bool calibrationPersistenceFailed{false};
    bool fanPreviewActive{false};
    float fanPreviewTargetPercent{0.0F};
    coffeeroast::ProfileCalibrationSession profileCalibrationSession{};
    coffeeroast::PidAnalysisReport profileCalibrationReport{};
    std::uint32_t profileCalibrationReportId{0U};
    std::uint32_t pidVersion{0U};
    bool previousPidAvailable{false};
    bool otaBootValidationPending{false};
    std::uint64_t activeRunId{0U};
    std::uint16_t activeBatchMassG{0U};
    float activeBatchFanPercent{0.0F};
  };
  Snapshot snapshotCopy();
  // HTTP handlers run on an 8 KiB task. Keep large response snapshots in
  // object-owned scratch instead of returning automatic copies on that stack.
  Snapshot& snapshotCopyForHttp();
  coffeeroast::RoastState outputStateCopy();

  LocalNetworkApiConfig config_;
  RoastLogStore& roastLogStore_;
  RecipeStore& recipeStore_;
  NetworkControlHandler controlHandler_;
  PairingExchangeHandler pairingExchangeHandler_;
  AutoEnrollIssueHandler autoEnrollIssueHandler_;
  AutoEnrollAuthenticateHandler autoEnrollAuthenticateHandler_;
  RecipeMutationHandler recipeMutationHandler_;
  RecoveryWifiHandler recoveryWifiHandler_;
  RecoveryWifiScanHandler recoveryWifiScanHandler_;
  CalibrationHandler calibrationHandler_;
  OtaLifecycleHandler otaLifecycleHandler_;
  MqttConfigHandler mqttConfigHandler_;
  AutoStopHandler autoStopHandler_;

  struct CalibrationRequestCacheEntry {
    bool valid{false};
    std::array<char, coffeeroast::kControlClientIdCapacity> client{};
    std::array<char, coffeeroast::kControlRequestIdCapacity> requestId{};
    CalibrationApiAction action{CalibrationApiAction::Start};
    unsigned temperatureFactorMilli{0};
    std::array<char, 192> fanPayload{};
    bool profileCalibration{false};
    bool profileFanPresent{false};
    std::uint32_t profileFanCentipercent{0U};
    std::uint32_t profileBeanMassG{0U};
    bool derivativeFilterPresent{false};
    bool integralMinPresent{false};
    bool integralMaxPresent{false};
    std::uint32_t derivativeFilterMicro{0U};
    std::int64_t integralMinMicro{0};
    std::int64_t integralMaxMicro{0};
    coffeeroast::CalibrationError result{coffeeroast::CalibrationError::ControllerBusy};
  };
  static constexpr std::size_t kCalibrationRequestCacheCapacity = 8U;
  std::array<CalibrationRequestCacheEntry, kCalibrationRequestCacheCapacity>
      calibrationRequestCache_{};
  std::size_t nextCalibrationRequestCache_{0U};
  coffeeroast::ControlLease controlLease_{};
  coffeeroast::ControlRequestCache requestCache_{};
  coffeeroast::TelemetryHistory telemetryHistory_{};
  // Latest-sample mailbox: history remains the REST catch-up source, while
  // the network task owns all WebSocket transmission.
  coffeeroast::TelemetrySample latestTelemetry_{};
  bool latestTelemetryPending_{false};
  Snapshot snapshot_{};
  // HTTP-task-owned scratch only; allocated in PSRAM before task creation.
  Snapshot* httpResponseSnapshot_{nullptr};
  std::array<StoredRecipeSummary, kMaximumStoredRecipes>* recipeResponseSummaries_{nullptr};
  coffeeroast::Recipe* recipeResponse_{nullptr};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>* recipeResponseBuffer_{nullptr};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>* recipeUploadBuffer_{nullptr};
  std::array<coffeeroast::RoastLogFrame, RoastLogStore::kExportFrameLimit>* logResponseFrames_{nullptr};
  std::array<std::uint8_t,
             RoastLogStore::kExportFrameLimit * coffeeroast::kRoastLogFrameSize>* logResponseBytes_{nullptr};
  std::array<char, 4096U>* recipeCurveResponse_{nullptr};
  bool httpScratchReady_{false};
  std::size_t recipeUploadSize_{0U};
  std::uint8_t recipeUploadHighNibble_{0U};
  bool recipeUploadHighPending_{false};
  bool recipeUploadFailed_{false};
  bool recipeUploadComplete_{false};
  OtaInstaller otaInstaller_{};
  coffeeroast::OtaManifest otaManifest_{};
  std::array<char, coffeeroast::kControlClientIdCapacity> otaClientId_{};
  std::uint64_t otaLeaseToken_{0U};
  coffeeroast::OtaPolicyError otaPolicyError_{coffeeroast::OtaPolicyError::None};
  int otaUploadHttpStatus_{500};
  const char* otaUploadStage_{"NONE"};
  std::uint32_t otaManifestCanonicalFingerprint_{0U};
  std::uint32_t otaManifestSignatureFingerprint_{0U};
  std::size_t otaManifestSignatureLength_{0U};
  bool otaUploadAccepted_{false};
  bool otaUploadCompleted_{false};
  coffeeroast::MqttConfig mqttConfig_{};
  bool mqttBridgeEnabled_{false};
  bool mqttConnected_{false};
  bool mqttPersistencePending_{false};
  BoundedWebServer server_{80};
  DNSServer dnsServer_{};
  WebSocketsServer webSocketServer_{81};
  TaskHandle_t httpTaskHandle_{nullptr};
  bool httpTaskCreateAttempted_{false};
  std::uint32_t lastHttpTaskCreateAttemptMs_{0U};
  mutable HttpDiagnosticsState httpDiagnostics_{};

  std::array<bool, WEBSOCKETS_SERVER_CLIENT_MAX> webSocketClients_{};
  std::array<bool, WEBSOCKETS_SERVER_CLIENT_MAX> webSocketControlClients_{};

  bool webSocketRunning_{false};
  IPAddress webSocketBoundIp_{};

  std::uint32_t lastTelemetrySampleMs_{0U};
  bool telemetrySamplingStarted_{false};
  bool routesConfigured_{false};
  bool httpRequested_{false};
  bool running_{false};
  IPAddress httpBoundIp_{};
  std::uint32_t httpRecoveryCount_{0U};
  NetworkDiscovery discovery_{config_.hostname, config_.deviceId,
                              config_.firmwareVersion, config_.protocolVersion};
  bool mdnsRunning_{false};
  bool dnsRunning_{false};

  bool networkReconfigurationRequested_{false};
  bool httpNetworkQuiesced_{false};
  bool webSocketNetworkQuiesced_{false};

  std::uint32_t autoEnrollRateUpdatedMs_{0U};
  std::uint8_t autoEnrollRateTokens_{4U};
  ResetDiagnosticsReport resetDiagnostics_{};

  portMUX_TYPE snapshotMux_ = portMUX_INITIALIZER_UNLOCKED;
  portMUX_TYPE telemetryMux_ = portMUX_INITIALIZER_UNLOCKED;
  portMUX_TYPE controlStateMux_ = portMUX_INITIALIZER_UNLOCKED;
  mutable portMUX_TYPE lifecycleMux_ = portMUX_INITIALIZER_UNLOCKED;
};
