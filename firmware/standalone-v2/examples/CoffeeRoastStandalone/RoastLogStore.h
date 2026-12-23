#pragma once

#include <Arduino.h>
#include <LittleFS.h>
#include <CoffeeRoastStandaloneCore.h>
#include "coffeeroast/profile_calibration.hpp"
#include "RoastLogRetention.h"

#include <array>
#include <cstddef>
#include <cstdint>

struct RoastLogStoreStatus {
  bool mounted{false};
  bool taskReady{false};
  bool recoveryOk{true};
  bool recoveryFinalized{false};
  bool writeHealthy{true};
  bool active{false};
  bool criticalPending{false};
  std::uint32_t droppedSamples{0U};
  std::uint32_t droppedCriticalEvents{0U};
  std::uint32_t writeFailures{0U};
  std::size_t totalBytes{0U};
  std::size_t usedBytes{0U};
};

struct RoastLogSummary {
  std::uint64_t runId{0U};
  std::uint32_t recipeRevision{0U};
  std::array<char, coffeeroast::kRoastLogRecipeIdCapacity> recipeId{};
  std::uint32_t frameCount{0U};
  std::uint32_t sampleCount{0U};
  std::uint32_t durationMs{0U};
  std::int32_t endTemperatureMilliC{0};
  bool temperatureCorrected{false};
  std::uint32_t fileBytes{0U};
  coffeeroast::RoastLogEndReason endReason{coffeeroast::RoastLogEndReason::None};
  coffeeroast::RoastLogScanIssue issue{coffeeroast::RoastLogScanIssue::None};
  bool finished{false};
};

enum class RoastLogReadResult : std::uint8_t {
  Ok,
  NotFound,
  Active,
  StorageUnavailable,
  Corrupt,
};

enum class RoastLogAnalysisStatus : std::uint8_t {
  None = 0,
  Queued,
  Running,
  Ready,
  Rejected,
  NotFound,
  StorageUnavailable,
  Corrupt,
  PartialTail,
};

struct RoastLogAnalysisRequest {
  std::uint64_t runId{0U};
  coffeeroast::PidAnalysisConfig config{};
};

struct RoastLogAnalysisResult {
  RoastLogAnalysisStatus status{RoastLogAnalysisStatus::None};
  std::uint64_t runId{0U};
  std::array<char, coffeeroast::kProfileCalibrationRecipeIdCapacity> recipeId{};
  std::uint32_t recipeRevision{0U};
  coffeeroast::RoastLogScanIssue scanIssue{coffeeroast::RoastLogScanIssue::None};
  coffeeroast::PidAnalysisReport report{};
};

static_assert(sizeof(RoastLogAnalysisRequest) <= 256U,
              "Roast log analysis request must remain bounded");

class RoastLogStore {
 public:
  static constexpr std::size_t kSummaryCapacity = coffeeroast::kMaximumStoredRoastLogs;
  static constexpr std::size_t kExportFrameLimit = 10U;

  bool begin(bool allowInitialFormat, const coffeeroast::ActiveRunContext* interruptedContext,
             const coffeeroast::OutputSnapshot& bootSnapshot, const char* firmwareVersion);
  bool startTask();
  bool retryInterruptedRecovery(const coffeeroast::ActiveRunContext& context,
                                const coffeeroast::OutputSnapshot& snapshot,
                                const char* firmwareVersion);

  bool beginRun(const coffeeroast::ActiveRunContext& context,
                const coffeeroast::OutputSnapshot& snapshot, bool sensorOk,
                const char* firmwareVersion, const char* recipeId = nullptr);
  bool beginRunWithProvenance(
      const coffeeroast::ActiveRunContext& context,
      const coffeeroast::OutputSnapshot& snapshot, bool sensorOk,
      const char* firmwareVersion, const char* recipeId,
      const coffeeroast::PidConfig& appliedPid,
      const coffeeroast::ThermalControlConfig& appliedThermalControl);
  bool setAppliedControlProvenance(
      const coffeeroast::PidConfig& appliedPid,
      const coffeeroast::ThermalControlConfig& appliedThermalControl);
  bool enqueueSample(std::uint32_t deviceTimeMs, const coffeeroast::OutputSnapshot& snapshot,
                     float fanAppliedPercent, bool sensorOk);
  bool enqueueSafetyEvent(std::uint32_t deviceTimeMs,
                          const coffeeroast::OutputSnapshot& snapshot,
                          float fanAppliedPercent, bool sensorOk);
  bool enqueueControlEnd(std::uint32_t deviceTimeMs,
                         const coffeeroast::OutputSnapshot& snapshot,
                         float fanAppliedPercent, bool sensorOk,
                         coffeeroast::RoastLogEndReason reason);
  bool controlEndPersisted() const;
  bool finishRun(std::uint32_t deviceTimeMs, const coffeeroast::OutputSnapshot& snapshot,
                 float fanAppliedPercent, bool sensorOk,
                 coffeeroast::RoastLogEndReason reason);

  RoastLogStoreStatus status() const;
  bool lockStorage(std::uint32_t timeoutMs = 1000U);
  void unlockStorage();
  std::size_t list(std::array<RoastLogSummary, kSummaryCapacity>& summaries) const;
  RoastLogReadResult readFrames(
      std::uint64_t runId, std::uint32_t afterSequence,
      std::array<coffeeroast::RoastLogFrame, kExportFrameLimit>& frames,
      std::size_t& count, bool& more);

  // Both methods are bounded and nonblocking. The request is copied into a
  // one-entry worker mailbox; the result is copied out exactly once.
  bool requestAnalysis(const RoastLogAnalysisRequest& request);
  bool pollAnalysis(RoastLogAnalysisResult& result);

 private:
  static constexpr std::size_t kMinimumFreeBytes = 128U * 1024U;
  static constexpr std::size_t kMaximumIndexedFiles = 128U;


  struct IndexedFile {
    std::uint64_t runId{0U};
    std::uint64_t order{0U};
    bool orderKnown{false};
    std::array<char, 32> path{};
  };

  bool mount(bool allowInitialFormat);
  bool ensureLogDirectory();
  bool recoverInterrupted(const coffeeroast::ActiveRunContext& context,
                          const coffeeroast::OutputSnapshot& snapshot,
                          const char* firmwareVersion);
  bool enqueue(coffeeroast::RoastLogQueueEntry event);
  bool dequeue(coffeeroast::RoastLogQueueEntry& event);
  bool writeEvent(coffeeroast::RoastLogQueueEntry event);
  bool dequeueAnalysis(RoastLogAnalysisRequest& request);
  void analyzeRun(const RoastLogAnalysisRequest& request);
  bool appendEncoded(const char* path, const coffeeroast::RoastLogFrame& frame, bool flush);
  bool refreshSummaries();
  bool applyRetention();
  bool loadOrderingMetadata();
  bool saveOrderingMetadata();
  bool reconcileOrderingMetadata();
  bool registerOrdering(std::uint64_t runId);
  std::size_t indexFiles(bool& overflow);
  static bool pathForRun(std::uint64_t runId, char* path, std::size_t capacity);
  static bool parseRunPath(const char* path, std::uint64_t& runId);
  static void taskEntry(void* context);
  void taskLoop();
  static coffeeroast::RoastLogFrame makeFrame(
      coffeeroast::RoastLogRecordType type, const coffeeroast::ActiveRunContext& context,
      std::uint32_t deviceTimeMs, const coffeeroast::OutputSnapshot& snapshot,
      float fanAppliedPercent, bool sensorOk, coffeeroast::RoastLogEndReason reason,
      const char* firmwareVersion, const char* recipeId = nullptr);

  coffeeroast::RoastLogEventQueue queue_{};
  mutable portMUX_TYPE queueMux_ = portMUX_INITIALIZER_UNLOCKED;
  mutable portMUX_TYPE statusMux_ = portMUX_INITIALIZER_UNLOCKED;
  mutable portMUX_TYPE summaryMux_ = portMUX_INITIALIZER_UNLOCKED;
  SemaphoreHandle_t fsMutex_{nullptr};
  TaskHandle_t taskHandle_{nullptr};
  std::array<RoastLogSummary, kSummaryCapacity> summaries_{};
  // The 128-entry retention index is scratch storage used only while fsMutex_
  // is held. Keeping it in the long-lived store avoids overflowing Arduino's
  // loopTask stack during boot-time summary refresh.
  std::array<IndexedFile, kMaximumIndexedFiles> indexedFiles_{};
  coffeeroast::roastlog::OrderingMetadata orderingMetadata_{};
  bool orderingHealthy_{true};
  std::size_t summaryCount_{0U};
  RoastLogStoreStatus status_{};
  coffeeroast::ActiveRunContext producerContext_{};
  bool producerActive_{false};
  std::uint64_t writerRunId_{0U};
  std::uint32_t writerNextSequence_{0U};
  std::array<char, 32> writerPath_{};
  File writerFile_{};
  bool writerUnrecoverable_{false};
  std::uint8_t samplesSinceFlush_{0U};
  bool controlEndQueued_{false};
  bool controlEndPersisted_{false};
  bool appliedControlProvenanceSet_{false};
  coffeeroast::PidConfig appliedPid_{};
  coffeeroast::ThermalControlConfig appliedThermalControl_{};
  static constexpr std::size_t kAnalysisRequestCapacity = 1U;
  std::array<RoastLogAnalysisRequest, kAnalysisRequestCapacity> analysisRequests_{};
  std::size_t analysisRequestCount_{0U};
  mutable portMUX_TYPE analysisMux_ = portMUX_INITIALIZER_UNLOCKED;
  RoastLogAnalysisResult analysisResult_{};
  bool analysisResultReady_{false};
  coffeeroast::ProfileCalibrationAccumulator::Storage analysisStorage_{};
};
