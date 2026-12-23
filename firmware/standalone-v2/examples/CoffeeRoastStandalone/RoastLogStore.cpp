#include "RoastLogStore.h"

#include <esp_heap_caps.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace {

std::uint16_t toPermille(float percent) {
  if (!std::isfinite(percent)) return 0U;
  const float bounded = std::max(0.0F, std::min(100.0F, percent));
  return static_cast<std::uint16_t>(std::lround(bounded * 10.0F));
}

std::int32_t toMilliC(float temperatureC) {
  if (!std::isfinite(temperatureC)) return 0;
  const float bounded = std::max(-20.0F, std::min(450.0F, temperatureC));
  return static_cast<std::int32_t>(std::lround(bounded * 1000.0F));
}

bool truncateLittleFsPath(const char* path, std::size_t size) {
  if (path == nullptr) return false;
  char mountedPath[48]{};
  const int written = std::snprintf(mountedPath, sizeof(mountedPath), "/littlefs%s", path);
  return written > 0 && static_cast<std::size_t>(written) < sizeof(mountedPath) &&
         ::truncate(mountedPath, static_cast<off_t>(size)) == 0;
}

constexpr const char* kOrderingPath = "/logs/.ordering";
constexpr const char* kOrderingTempPath = "/logs/.ordering.tmp";

}  // namespace

bool RoastLogStore::mount(bool allowInitialFormat) {
  if (LittleFS.begin(false)) return true;
  if (!allowInitialFormat || !LittleFS.format()) return false;
  return LittleFS.begin(false);
}

bool RoastLogStore::ensureLogDirectory() {
  return LittleFS.exists("/logs") || LittleFS.mkdir("/logs");
}

bool RoastLogStore::loadOrderingMetadata() {
  orderingMetadata_ = {};
  orderingHealthy_ = true;
  const bool primaryExists = LittleFS.exists(kOrderingPath);
  const bool recoverTemp = !primaryExists && LittleFS.exists(kOrderingTempPath);
  if (!primaryExists && !recoverTemp) return true;
  File file = LittleFS.open(recoverTemp ? kOrderingTempPath : kOrderingPath, FILE_READ);
  if (!file || file.size() != coffeeroast::roastlog::kMetadataSize) {
    if (file) file.close();
    orderingHealthy_ = false;
    return true;  // Preserve readable journals; retention remains disabled.
  }
  std::array<std::uint8_t, coffeeroast::roastlog::kMetadataSize> bytes{};
  const bool read = file.read(bytes.data(), bytes.size()) == bytes.size();
  file.close();
  orderingHealthy_ = read && coffeeroast::roastlog::decodeOrderingMetadata(
      bytes.data(), bytes.size(), orderingMetadata_);
  if (orderingHealthy_ && recoverTemp && !LittleFS.rename(kOrderingTempPath, kOrderingPath)) {
    orderingHealthy_ = false;
  }
  if (orderingHealthy_) (void)reconcileOrderingMetadata();
  return true;  // Corrupt ordering is fail-closed for deletion, not for reads.
}

bool RoastLogStore::reconcileOrderingMetadata() {
  if (!orderingHealthy_) return false;
  const bool changed = coffeeroast::roastlog::reconcileOrdering(orderingMetadata_,
      [](std::uint64_t id) {
        char path[32]{};
        // Invalid paths must never be interpreted as confirmed missing files.
        return !pathForRun(id, path, sizeof(path)) || LittleFS.exists(path);
      });
  if (changed && !saveOrderingMetadata()) orderingHealthy_ = false;
  return orderingHealthy_;
}

bool RoastLogStore::saveOrderingMetadata() {
  std::array<std::uint8_t, coffeeroast::roastlog::kMetadataSize> bytes{};
  if (!coffeeroast::roastlog::encodeOrderingMetadata(orderingMetadata_, bytes)) return false;
  (void)LittleFS.remove(kOrderingTempPath);
  File temp = LittleFS.open(kOrderingTempPath, FILE_WRITE);
  if (!temp || temp.write(bytes.data(), bytes.size()) != bytes.size()) {
    if (temp) temp.close();
    (void)LittleFS.remove(kOrderingTempPath);
    return false;
  }
  temp.flush();
  temp.close();
  if (!LittleFS.rename(kOrderingTempPath, kOrderingPath)) {
    (void)LittleFS.remove(kOrderingTempPath);
    return false;
  }
  return true;
}

bool RoastLogStore::registerOrdering(std::uint64_t runId) {
  if (!orderingHealthy_) return false;
  std::uint64_t order = 0U;
  if (coffeeroast::roastlog::findOrdering(orderingMetadata_, runId, order)) return true;
  auto candidate = orderingMetadata_;
  std::uint64_t assigned = 0U;
  if (!coffeeroast::roastlog::addOrderingEntry(candidate, runId, assigned)) return false;
  const auto previous = orderingMetadata_;
  orderingMetadata_ = candidate;
  if (saveOrderingMetadata()) return true;
  orderingMetadata_ = previous;
  return false;
}

bool RoastLogStore::begin(bool allowInitialFormat,
                          const coffeeroast::ActiveRunContext* interruptedContext,
                          const coffeeroast::OutputSnapshot& bootSnapshot,
                          const char* firmwareVersion) {
  fsMutex_ = xSemaphoreCreateMutex();
  if (fsMutex_ == nullptr || !mount(allowInitialFormat) || !ensureLogDirectory()) {
    portENTER_CRITICAL(&statusMux_);
    status_.mounted = false;
    status_.writeHealthy = false;
    portEXIT_CRITICAL(&statusMux_);
    return false;
  }
  const std::size_t initialTotalBytes = LittleFS.totalBytes();
  const std::size_t initialUsedBytes = LittleFS.usedBytes();
  portENTER_CRITICAL(&statusMux_);
  status_.mounted = true;
  status_.totalBytes = initialTotalBytes;
  status_.usedBytes = initialUsedBytes;
  portEXIT_CRITICAL(&statusMux_);

  bool recoveryOk = true;
  if (xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) == pdTRUE) {
    recoveryOk = loadOrderingMetadata();
    xSemaphoreGive(fsMutex_);
  } else {
    recoveryOk = false;
  }
  if (recoveryOk && interruptedContext != nullptr) {
    recoveryOk = recoverInterrupted(*interruptedContext, bootSnapshot, firmwareVersion);
  }
  if (xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) == pdTRUE) {
    recoveryOk = recoveryOk && refreshSummaries();
    xSemaphoreGive(fsMutex_);
  } else {
    recoveryOk = false;
  }
  const std::size_t recoveredTotalBytes = LittleFS.totalBytes();
  const std::size_t recoveredUsedBytes = LittleFS.usedBytes();
  portENTER_CRITICAL(&statusMux_);
  status_.recoveryOk = recoveryOk;
  status_.recoveryFinalized = interruptedContext != nullptr && recoveryOk;
  status_.writeHealthy = recoveryOk && orderingHealthy_;
  status_.totalBytes = recoveredTotalBytes;
  status_.usedBytes = recoveredUsedBytes;
  portEXIT_CRITICAL(&statusMux_);
  return recoveryOk;
}

bool RoastLogStore::startTask() {
  if (!status().mounted) return false;
  if (taskHandle_ != nullptr) return true;
  const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
  if (xTaskCreatePinnedToCore(taskEntry, "coffeeroast-log", 6144U, this, 1U,
                              &taskHandle_, storageCore) != pdPASS) {
    taskHandle_ = nullptr;
    return false;
  }
  portENTER_CRITICAL(&statusMux_);
  status_.taskReady = true;
  portEXIT_CRITICAL(&statusMux_);
  return true;
}

bool RoastLogStore::retryInterruptedRecovery(
    const coffeeroast::ActiveRunContext& context,
    const coffeeroast::OutputSnapshot& snapshot,
    const char* firmwareVersion) {
  if (context.runId == 0U || context.recipeRevision == 0U || firmwareVersion == nullptr) {
    return false;
  }
  if (fsMutex_ == nullptr) fsMutex_ = xSemaphoreCreateMutex();
  bool mounted = fsMutex_ != nullptr && status().mounted;
  if (!mounted && fsMutex_ != nullptr) {
    mounted = mount(false) && ensureLogDirectory();
    portENTER_CRITICAL(&statusMux_);
    status_.mounted = mounted;
    portEXIT_CRITICAL(&statusMux_);
  }
  bool recovered = false;
  if (mounted && xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) == pdTRUE) {
    recovered = loadOrderingMetadata();
    xSemaphoreGive(fsMutex_);
  }
  if (recovered) recovered = recoverInterrupted(context, snapshot, firmwareVersion);
  if (recovered) {
    if (xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) == pdTRUE) {
      recovered = refreshSummaries();
      xSemaphoreGive(fsMutex_);
    } else {
      recovered = false;
    }
  }
  std::size_t totalBytes = 0U;
  std::size_t usedBytes = 0U;
  if (mounted && xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) == pdTRUE) {
    totalBytes = LittleFS.totalBytes();
    usedBytes = LittleFS.usedBytes();
    xSemaphoreGive(fsMutex_);
  } else if (mounted) {
    recovered = false;
  }
  if (recovered) recovered = startTask();
  portENTER_CRITICAL(&statusMux_);
  status_.recoveryOk = recovered;
  status_.recoveryFinalized = recovered;
  status_.writeHealthy = recovered && orderingHealthy_;
  if (mounted) {
    status_.totalBytes = totalBytes;
    status_.usedBytes = usedBytes;
  }
  portEXIT_CRITICAL(&statusMux_);
  return recovered;
}

coffeeroast::RoastLogFrame RoastLogStore::makeFrame(
    coffeeroast::RoastLogRecordType type, const coffeeroast::ActiveRunContext& context,
    std::uint32_t deviceTimeMs, const coffeeroast::OutputSnapshot& snapshot,
    float fanAppliedPercent, bool sensorOk, coffeeroast::RoastLogEndReason reason,
    const char* firmwareVersion, const char* recipeId) {
  coffeeroast::RoastLogFrame frame{};
  frame.temperatureCorrected = true;
  frame.type = type;
  frame.runId = context.runId;
  frame.deviceTimeMs = deviceTimeMs;
  frame.elapsedMs = snapshot.elapsedMs;
  frame.recipeRevision = context.recipeRevision;
  frame.temperatureMilliC = toMilliC(snapshot.temperatureC);
  frame.targetMilliC = toMilliC(snapshot.targetC);
  frame.heaterPermille = toPermille(snapshot.heaterDemandPercent);
  frame.fanDemandPermille = toPermille(snapshot.fanDemandPercent);
  frame.fanAppliedPermille = toPermille(fanAppliedPercent);
  frame.state = snapshot.state;
  frame.fault = snapshot.fault;
  frame.endReason = reason;
  frame.heaterOn = snapshot.heaterOn;
  frame.sensorOk = sensorOk;
  if (type == coffeeroast::RoastLogRecordType::Start && firmwareVersion != nullptr) {
    std::strncpy(frame.firmwareVersion.data(), firmwareVersion, frame.firmwareVersion.size() - 1U);
    if (recipeId != nullptr) {
      std::strncpy(frame.recipeId.data(), recipeId, frame.recipeId.size() - 1U);
    }
  }
  if (type == coffeeroast::RoastLogRecordType::SafetyEvent ||
      type == coffeeroast::RoastLogRecordType::Finish) {
    frame.heaterOn = false;
    frame.heaterPermille = 0U;
  }
  return frame;
}

bool RoastLogStore::beginRun(const coffeeroast::ActiveRunContext& context,
                             const coffeeroast::OutputSnapshot& snapshot, bool sensorOk,
                             const char* firmwareVersion, const char* recipeId) {
  if (producerActive_ || context.runId == 0U || context.recipeRevision == 0U ||
      firmwareVersion == nullptr || !status().mounted || !status().taskReady ||
      !status().writeHealthy) {
    return false;
  }
  controlEndQueued_ = false;
  portENTER_CRITICAL(&statusMux_);
  controlEndPersisted_ = false;
  portEXIT_CRITICAL(&statusMux_);
  coffeeroast::RoastLogQueueEntry event{};
  event.frame = makeFrame(coffeeroast::RoastLogRecordType::Start, context,
                          context.startDeviceTimeMs, snapshot, 0.0F, sensorOk,
                          coffeeroast::RoastLogEndReason::None, firmwareVersion, recipeId);
  event.frame.state = coffeeroast::RoastState::Preheat;
  event.frame.fault = coffeeroast::FaultCode::None;
  event.frame.heaterOn = false;
  event.frame.heaterPermille = 0U;
  event.critical = true;
  if (!enqueue(event)) return false;
  if (appliedControlProvenanceSet_) {
    coffeeroast::RoastLogQueueEntry pidMetadata{};
    pidMetadata.frame = coffeeroast::makeRoastLogMetadataFrame(
        context, coffeeroast::RoastLogMetadataKind::AppliedPid,
        appliedPid_, appliedThermalControl_);
    pidMetadata.critical = true;
    coffeeroast::RoastLogQueueEntry thermalMetadata{};
    thermalMetadata.frame = coffeeroast::makeRoastLogMetadataFrame(
        context, coffeeroast::RoastLogMetadataKind::AppliedThermalControl,
        appliedPid_, appliedThermalControl_);
    thermalMetadata.critical = true;
    if (!enqueue(pidMetadata) || !enqueue(thermalMetadata)) return false;
  }
  producerContext_ = context;
  producerActive_ = true;
  appliedControlProvenanceSet_ = false;
  portENTER_CRITICAL(&statusMux_);
  status_.active = true;
  portEXIT_CRITICAL(&statusMux_);
  return true;
}

bool RoastLogStore::setAppliedControlProvenance(
    const coffeeroast::PidConfig& appliedPid,
    const coffeeroast::ThermalControlConfig& appliedThermalControl) {
  if (producerActive_) return false;
  appliedPid_ = appliedPid;
  appliedThermalControl_ = appliedThermalControl;
  appliedControlProvenanceSet_ = true;
  return true;
}

bool RoastLogStore::beginRunWithProvenance(
    const coffeeroast::ActiveRunContext& context,
    const coffeeroast::OutputSnapshot& snapshot, bool sensorOk,
    const char* firmwareVersion, const char* recipeId,
    const coffeeroast::PidConfig& appliedPid,
    const coffeeroast::ThermalControlConfig& appliedThermalControl) {
  if (!setAppliedControlProvenance(appliedPid, appliedThermalControl)) return false;
  const bool started = beginRun(context, snapshot, sensorOk, firmwareVersion, recipeId);
  if (!started) appliedControlProvenanceSet_ = false;
  return started;
}

bool RoastLogStore::enqueueSample(std::uint32_t deviceTimeMs,
                                  const coffeeroast::OutputSnapshot& snapshot,
                                  float fanAppliedPercent, bool sensorOk) {
  if (!producerActive_) return false;
  coffeeroast::RoastLogQueueEntry event{};
  event.frame = makeFrame(coffeeroast::RoastLogRecordType::Sample, producerContext_,
                          deviceTimeMs, snapshot, fanAppliedPercent, sensorOk,
                          coffeeroast::RoastLogEndReason::None, nullptr);
  event.critical = false;
  return enqueue(event);
}

bool RoastLogStore::enqueueSafetyEvent(std::uint32_t deviceTimeMs,
                                       const coffeeroast::OutputSnapshot& snapshot,
                                       float fanAppliedPercent, bool sensorOk) {
  if (!producerActive_ || !controlEndQueued_ || !controlEndPersisted() ||
      snapshot.fault == coffeeroast::FaultCode::None) {
    return false;
  }
  coffeeroast::RoastLogQueueEntry event{};
  event.frame = makeFrame(coffeeroast::RoastLogRecordType::SafetyEvent, producerContext_,
                          deviceTimeMs, snapshot, fanAppliedPercent, sensorOk,
                          coffeeroast::RoastLogEndReason::None, nullptr);
  event.frame.state = coffeeroast::RoastState::Fault;
  event.critical = true;
  return enqueue(event);
}

bool RoastLogStore::enqueueControlEnd(std::uint32_t deviceTimeMs,
                                      const coffeeroast::OutputSnapshot& snapshot,
                                      float fanAppliedPercent, bool sensorOk,
                                      coffeeroast::RoastLogEndReason reason) {
  if (!producerActive_ || reason == coffeeroast::RoastLogEndReason::None) return false;
  if (controlEndQueued_) return true;
  coffeeroast::RoastLogQueueEntry event{};
  event.frame = coffeeroast::makeRoastLogControlEndFrame(
      producerContext_, deviceTimeMs, snapshot, fanAppliedPercent, sensorOk, reason);
  event.frame.temperatureCorrected = true;
  event.critical = true;
  if (!enqueue(event)) return false;
  controlEndQueued_ = true;
  return true;
}

bool RoastLogStore::controlEndPersisted() const {
  portENTER_CRITICAL(&statusMux_);
  const bool persisted = controlEndPersisted_;
  portEXIT_CRITICAL(&statusMux_);
  return persisted;
}

bool RoastLogStore::finishRun(std::uint32_t deviceTimeMs,
                              const coffeeroast::OutputSnapshot& snapshot,
                              float fanAppliedPercent, bool sensorOk,
                              coffeeroast::RoastLogEndReason reason) {
  if (!producerActive_ || !controlEndQueued_ || !controlEndPersisted() ||
      reason == coffeeroast::RoastLogEndReason::None) {
    return false;
  }
  coffeeroast::RoastLogQueueEntry event{};
  event.frame = makeFrame(coffeeroast::RoastLogRecordType::Finish, producerContext_,
                          deviceTimeMs, snapshot, fanAppliedPercent, sensorOk, reason, nullptr);
  if (reason == coffeeroast::RoastLogEndReason::Fault) {
    if (snapshot.fault == coffeeroast::FaultCode::None) return false;
    event.frame.state = coffeeroast::RoastState::Fault;
  } else {
    event.frame.fault = coffeeroast::FaultCode::None;
  }
  event.critical = true;
  if (!enqueue(event)) return false;
  producerActive_ = false;
  producerContext_ = {};
  return true;
}

bool RoastLogStore::enqueue(coffeeroast::RoastLogQueueEntry event) {
  coffeeroast::RoastLogQueuePushResult result{};
  portENTER_CRITICAL(&queueMux_);
  result = queue_.push(event);
  portEXIT_CRITICAL(&queueMux_);

  const bool accepted = result == coffeeroast::RoastLogQueuePushResult::Enqueued ||
                        result == coffeeroast::RoastLogQueuePushResult::EnqueuedAfterDroppingSample ||
                        result == coffeeroast::RoastLogQueuePushResult::EnqueuedInReservedCriticalSlot;
  if (result == coffeeroast::RoastLogQueuePushResult::EnqueuedAfterDroppingSample ||
      result == coffeeroast::RoastLogQueuePushResult::SampleRejected) {
    portENTER_CRITICAL(&statusMux_);
    ++status_.droppedSamples;
    portEXIT_CRITICAL(&statusMux_);
  } else if (result == coffeeroast::RoastLogQueuePushResult::CriticalRejected) {
    portENTER_CRITICAL(&statusMux_);
    ++status_.droppedCriticalEvents;
    status_.writeHealthy = false;
    portEXIT_CRITICAL(&statusMux_);
  }
  if (accepted && taskHandle_ != nullptr) xTaskNotifyGive(taskHandle_);
  return accepted;
}

bool RoastLogStore::dequeue(coffeeroast::RoastLogQueueEntry& event) {
  portENTER_CRITICAL(&queueMux_);
  const bool available = queue_.pop(event);
  portEXIT_CRITICAL(&queueMux_);
  return available;
}

bool RoastLogStore::pathForRun(std::uint64_t runId, char* path, std::size_t capacity) {
  if (runId == 0U || path == nullptr || capacity < 28U) return false;
  const int written = std::snprintf(path, capacity, "/logs/%016llx.crlg",
                                    static_cast<unsigned long long>(runId));
  return written == 27 && static_cast<std::size_t>(written) < capacity;
}

bool RoastLogStore::parseRunPath(const char* path, std::uint64_t& runId) {
  runId = 0U;
  if (path == nullptr) return false;
  const char* base = std::strrchr(path, '/');
  base = base == nullptr ? path : base + 1U;
  if (std::strlen(base) != 21U || std::memcmp(base + 16U, ".crlg", 5U) != 0) return false;
  std::uint64_t value = 0U;
  for (std::size_t index = 0U; index < 16U; ++index) {
    const char character = base[index];
    std::uint8_t nibble = 0U;
    if (character >= '0' && character <= '9') nibble = static_cast<std::uint8_t>(character - '0');
    else if (character >= 'a' && character <= 'f') nibble = static_cast<std::uint8_t>(character - 'a' + 10U);
    else return false;
    value = (value << 4U) | nibble;
  }
  if (value == 0U) return false;
  runId = value;
  return true;
}

std::size_t RoastLogStore::indexFiles(bool& overflow) {
  indexedFiles_.fill({});
  overflow = false;
  File directory = LittleFS.open("/logs");
  if (!directory || !directory.isDirectory()) return 0U;
  std::size_t count = 0U;
  File file = directory.openNextFile();
  while (file) {
    std::uint64_t runId = 0U;
    if (!file.isDirectory() && parseRunPath(file.name(), runId)) {
      if (count < indexedFiles_.size()) {
        indexedFiles_[count].runId = runId;
        indexedFiles_[count].orderKnown =
            coffeeroast::roastlog::findOrdering(orderingMetadata_, runId,
                                                indexedFiles_[count].order);
        std::strncpy(indexedFiles_[count].path.data(), file.path(),
                     indexedFiles_[count].path.size() - 1U);
        ++count;
      } else {
        overflow = true;
      }
    }
    file.close();
    // LittleFS directory traversal can remain runnable through many flash reads.
    // Let the idle task run even when log and network work are continuously queued.
    vTaskDelay(1);
    file = directory.openNextFile();
  }
  directory.close();
  std::sort(indexedFiles_.begin(), indexedFiles_.begin() + count,
            [](const IndexedFile& left, const IndexedFile& right) { return left.runId < right.runId; });
  return count;
}

bool RoastLogStore::applyRetention() {
  bool overflow = false;
  std::size_t count = indexFiles(overflow);
  if (overflow || !orderingHealthy_) return false;
  auto freeBytes = []() {
    const std::size_t total = LittleFS.totalBytes();
    const std::size_t used = LittleFS.usedBytes();
    return total >= used ? total - used : 0U;
  };
  while (count > 0U &&
         (count >= coffeeroast::kMaximumStoredRoastLogs || freeBytes() < kMinimumFreeBytes)) {
    std::array<std::uint64_t, kMaximumIndexedFiles> runIds{};
    for (std::size_t index = 0U; index < count; ++index) runIds[index] = indexedFiles_[index].runId;
    const std::size_t oldest = coffeeroast::roastlog::oldestKnownIndex(
        runIds.data(), count, orderingMetadata_);
    if (oldest >= count || !LittleFS.remove(indexedFiles_[oldest].path.data()) ||
        !coffeeroast::roastlog::removeOrderingEntry(orderingMetadata_, runIds[oldest]) ||
        !saveOrderingMetadata()) return false;
    for (std::size_t index = oldest + 1U; index < count; ++index) {
      indexedFiles_[index - 1U] = indexedFiles_[index];
    }
    --count;
  }
  return count < coffeeroast::kMaximumStoredRoastLogs && freeBytes() >= kMinimumFreeBytes;
}

bool RoastLogStore::appendEncoded(const char* path, const coffeeroast::RoastLogFrame& frame, bool flush) {
  std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
  if (!coffeeroast::encodeRoastLogFrame(frame, encoded)) return false;
  File file = LittleFS.open(path, FILE_APPEND);
  if (!file) return false;
  const std::size_t frameOffset = file.size();
  const std::size_t bytesWritten = file.write(encoded.data(), encoded.size());
  const bool written = bytesWritten == encoded.size();
  if (written && flush) file.flush();
  file.close();
  if (!written) (void)truncateLittleFsPath(path, frameOffset);
  return written;
}

bool RoastLogStore::writeEvent(coffeeroast::RoastLogQueueEntry event) {
  if (xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(2000U)) != pdTRUE) return false;
  bool success = false;
  bool createdStartFile = false;
  do {
    if (event.frame.type == coffeeroast::RoastLogRecordType::Start) {
      if (writerRunId_ != 0U || !applyRetention() ||
          !pathForRun(event.frame.runId, writerPath_.data(), writerPath_.size()) ||
          LittleFS.exists(writerPath_.data()) || !registerOrdering(event.frame.runId)) {
        break;
      }
      writerFile_ = LittleFS.open(writerPath_.data(), FILE_WRITE);
      if (!writerFile_) break;
      createdStartFile = true;
      writerRunId_ = event.frame.runId;
      writerNextSequence_ = 0U;
      writerUnrecoverable_ = false;
      samplesSinceFlush_ = 0U;
    } else if (writerRunId_ == 0U || event.frame.runId != writerRunId_ || !writerFile_ ||
               writerUnrecoverable_) {
      break;
    }

    const bool isSample = event.frame.type == coffeeroast::RoastLogRecordType::Sample;
    const std::size_t totalBytes = LittleFS.totalBytes();
    const std::size_t usedBytes = LittleFS.usedBytes();
    const std::size_t freeBytes = totalBytes >= usedBytes ? totalBytes - usedBytes : 0U;
    if ((isSample && freeBytes < 4096U) ||
        (isSample && writerNextSequence_ >= coffeeroast::kMaximumRoastLogFramesPerRun - 3U) ||
        (!isSample && writerNextSequence_ >= coffeeroast::kMaximumRoastLogFramesPerRun)) {
      break;
    }
    event.frame.sequence = writerNextSequence_;
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
    if (!coffeeroast::encodeRoastLogFrame(event.frame, encoded)) {
      break;
    }
    const std::size_t frameOffset = writerFile_.size();
    if (writerFile_.write(encoded.data(), encoded.size()) != encoded.size()) {
      writerFile_.flush();
      writerFile_.close();
      if (!truncateLittleFsPath(writerPath_.data(), frameOffset)) {
        writerUnrecoverable_ = true;
      } else {
        writerFile_ = LittleFS.open(writerPath_.data(), FILE_APPEND);
        writerUnrecoverable_ = !writerFile_;
      }
      break;
    }
    ++writerNextSequence_;
    if (event.critical || event.frame.type == coffeeroast::RoastLogRecordType::ControlEnd ||
        ++samplesSinceFlush_ >= 8U) {
      writerFile_.flush();
      samplesSinceFlush_ = 0U;
    }
    if (event.frame.type == coffeeroast::RoastLogRecordType::ControlEnd) {
      portENTER_CRITICAL(&statusMux_);
      controlEndPersisted_ = true;
      portEXIT_CRITICAL(&statusMux_);
    }
    if (event.frame.type == coffeeroast::RoastLogRecordType::Finish) {
      writerFile_.flush();
      writerFile_.close();
      writerRunId_ = 0U;
      writerNextSequence_ = 0U;
      writerUnrecoverable_ = false;
      writerPath_.fill('\0');
      portENTER_CRITICAL(&statusMux_);
      status_.active = false;
      portEXIT_CRITICAL(&statusMux_);
      (void)refreshSummaries();
    }
    success = true;
  } while (false);

  if (!success && event.frame.type == coffeeroast::RoastLogRecordType::Start &&
      createdStartFile) {
    if (writerFile_) writerFile_.close();
    if (writerPath_[0] != '\0') (void)LittleFS.remove(writerPath_.data());
    writerRunId_ = 0U;
    writerNextSequence_ = 0U;
    writerUnrecoverable_ = false;
    writerPath_.fill('\0');
  } else if (!success && event.frame.type == coffeeroast::RoastLogRecordType::Start &&
             writerRunId_ == 0U) {
    writerPath_.fill('\0');
  }
  if (!success && event.frame.type == coffeeroast::RoastLogRecordType::Start) {
    // A reservation can outlive a failed open/write. Preserve existing files,
    // retire only confirmed absent journals, and keep the counter monotonic.
    (void)reconcileOrderingMetadata();
  }
  const std::size_t totalBytes = LittleFS.totalBytes();
  const std::size_t usedBytes = LittleFS.usedBytes();
  portENTER_CRITICAL(&statusMux_);
  status_.totalBytes = totalBytes;
  status_.usedBytes = usedBytes;
  if (!success) {
    ++status_.writeFailures;
    status_.writeHealthy = false;
  }
  portEXIT_CRITICAL(&statusMux_);
  xSemaphoreGive(fsMutex_);
  return success;
}

bool RoastLogStore::recoverInterrupted(const coffeeroast::ActiveRunContext& context,
                                       const coffeeroast::OutputSnapshot& snapshot,
                                       const char* firmwareVersion) {
  if (xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(2000U)) != pdTRUE) return false;
  bool success = false;
  do {
    char path[32]{};
    if (!pathForRun(context.runId, path, sizeof(path))) break;
    coffeeroast::RoastLogJournalState journal{};
    bool needsSyntheticStart = !LittleFS.exists(path);
    if (!needsSyntheticStart) {
      File file = LittleFS.open(path, FILE_READ);
      if (!file) break;
      const std::size_t size = file.size();
      if (size < coffeeroast::kRoastLogFrameSize) {
        file.close();
        if (!truncateLittleFsPath(path, 0U) || !LittleFS.remove(path)) break;
        needsSyntheticStart = true;
      } else {
        if (size > coffeeroast::kMaximumRoastLogFramesPerRun *
                       coffeeroast::kRoastLogFrameSize) {
          file.close();
          break;
        }
        auto* bytes = static_cast<std::uint8_t*>(
            heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (bytes == nullptr || file.read(bytes, size) != size) {
          if (bytes != nullptr) heap_caps_free(bytes);
          file.close();
          break;
        }
        file.close();
        journal = coffeeroast::scanRoastLogJournal(bytes, size);
        heap_caps_free(bytes);
        if (!journal.valid || journal.runId != context.runId) break;
        if (journal.issue == coffeeroast::RoastLogScanIssue::PartialTail) {
          if (!truncateLittleFsPath(path, journal.validBytes)) break;
        } else if (journal.issue != coffeeroast::RoastLogScanIssue::None) {
          break;
        }
        if (journal.finished || (journal.valid && !journal.temperatureCorrected)) {
          success = true;
          break;
        }
      }
    }
    if (needsSyntheticStart) {
      if (!registerOrdering(context.runId)) break;
      auto start = makeFrame(coffeeroast::RoastLogRecordType::Start, context,
                             context.startDeviceTimeMs, snapshot, 0.0F, false,
                             coffeeroast::RoastLogEndReason::None, firmwareVersion);
      start.sequence = 0U;
      start.state = coffeeroast::RoastState::Preheat;
      start.fault = coffeeroast::FaultCode::None;
      start.heaterOn = false;
      start.heaterPermille = 0U;
      if (!appendEncoded(path, start, true)) break;
      journal.valid = true;
      journal.nextSequence = 1U;
      journal.runId = context.runId;
    }

    auto finish = makeFrame(coffeeroast::RoastLogRecordType::Finish, context, millis(), snapshot,
                            100.0F, std::isfinite(snapshot.temperatureC),
                            coffeeroast::RoastLogEndReason::Interrupted, nullptr);
    finish.sequence = journal.nextSequence;
    finish.state = coffeeroast::RoastState::Interrupted;
    finish.fault = coffeeroast::FaultCode::None;
    finish.heaterOn = false;
    finish.heaterPermille = 0U;
    success = appendEncoded(path, finish, true);
  } while (false);
  xSemaphoreGive(fsMutex_);
  return success;
}

bool RoastLogStore::refreshSummaries() {
  bool overflow = false;
  const std::size_t indexed = indexFiles(overflow);
  if (overflow) {
    portENTER_CRITICAL(&statusMux_);
    status_.writeHealthy = false;
    portEXIT_CRITICAL(&statusMux_);
    return false;
  }
  std::array<RoastLogSummary, kSummaryCapacity> refreshed{};
  std::size_t count = 0U;
  for (std::size_t reverse = indexed; reverse > 0U && count < refreshed.size(); --reverse) {
    File file = LittleFS.open(indexedFiles_[reverse - 1U].path.data(), FILE_READ);
    if (!file) continue;
    const std::size_t size = file.size();
    RoastLogSummary summary{};
    summary.runId = indexedFiles_[reverse - 1U].runId;
    summary.fileBytes = static_cast<std::uint32_t>(std::min<std::size_t>(size, UINT32_MAX));
    if (size == 0U) {
      summary.issue = coffeeroast::RoastLogScanIssue::PartialTail;
    } else if (size > coffeeroast::kMaximumRoastLogFramesPerRun *
                              coffeeroast::kRoastLogFrameSize) {
      summary.issue = coffeeroast::RoastLogScanIssue::CapacityReached;
    } else {
      auto* bytes = static_cast<std::uint8_t*>(
          heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (bytes == nullptr || file.read(bytes, size) != size) {
        if (bytes != nullptr) heap_caps_free(bytes);
        summary.issue = coffeeroast::RoastLogScanIssue::CorruptFrame;
      } else {
        const auto journal = coffeeroast::scanRoastLogJournal(bytes, size);
        coffeeroast::RoastLogFrame first{};
        const bool firstDecoded = size >= coffeeroast::kRoastLogFrameSize &&
            coffeeroast::decodeRoastLogFrame(bytes, coffeeroast::kRoastLogFrameSize, first);
        summary.frameCount = static_cast<std::uint32_t>(journal.frameCount);
        summary.finished = journal.finished;
        summary.endReason = journal.endReason;
        summary.issue = journal.issue;
        if (!journal.valid && summary.issue == coffeeroast::RoastLogScanIssue::None) {
          summary.issue = coffeeroast::RoastLogScanIssue::CorruptFrame;
        }
        if (firstDecoded && first.runId == summary.runId) {
          summary.temperatureCorrected = first.temperatureCorrected;
          summary.recipeRevision = first.recipeRevision;
          summary.recipeId = first.recipeId;
        } else if (size >= coffeeroast::kRoastLogFrameSize) {
          summary.issue = coffeeroast::RoastLogScanIssue::CorruptFrame;
        }
        coffeeroast::RoastLogFrame last{};
        std::uint32_t maximumSampleElapsedMs = 0U;
        bool decodedAllValidFrames = journal.frameCount > 0U;
        for (std::size_t frameIndex = 0U; frameIndex < journal.frameCount; ++frameIndex) {
          coffeeroast::RoastLogFrame frame{};
          const std::size_t frameOffset = frameIndex * coffeeroast::kRoastLogFrameSize;
          if (frameOffset + coffeeroast::kRoastLogFrameSize > size ||
              !coffeeroast::decodeRoastLogFrame(
                  bytes + frameOffset, coffeeroast::kRoastLogFrameSize, frame) ||
              frame.runId != summary.runId) {
            decodedAllValidFrames = false;
            break;
          }
          if (frame.type == coffeeroast::RoastLogRecordType::Sample) {
            ++summary.sampleCount;
            maximumSampleElapsedMs = std::max(maximumSampleElapsedMs, frame.elapsedMs);
          }
          last = frame;
        }
        if (decodedAllValidFrames) {
          // A recovered journal can end with a synthetic FINISH frame written
          // after reboot. Its device clock and elapsed time start at zero, so
          // duration must come from the persisted samples instead of the tail.
          summary.durationMs = summary.sampleCount > 0U ? maximumSampleElapsedMs : last.elapsedMs;
          summary.endTemperatureMilliC = last.temperatureMilliC;
        } else if (journal.frameCount > 0U) {
          summary.issue = coffeeroast::RoastLogScanIssue::CorruptFrame;
        }
        heap_caps_free(bytes);
      }
    }
    file.close();
    refreshed[count++] = summary;
  }
  portENTER_CRITICAL(&summaryMux_);
  summaries_ = refreshed;
  summaryCount_ = count;
  portEXIT_CRITICAL(&summaryMux_);
  return true;
}

RoastLogStoreStatus RoastLogStore::status() const {
  RoastLogStoreStatus copy{};
  portENTER_CRITICAL(&statusMux_);
  copy = status_;
  portEXIT_CRITICAL(&statusMux_);
  return copy;
}

bool RoastLogStore::lockStorage(std::uint32_t timeoutMs) {
  return status().mounted && fsMutex_ != nullptr &&
         xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

void RoastLogStore::unlockStorage() {
  if (fsMutex_ != nullptr) xSemaphoreGive(fsMutex_);
}

std::size_t RoastLogStore::list(
    std::array<RoastLogSummary, kSummaryCapacity>& summaries) const {
  portENTER_CRITICAL(&summaryMux_);
  summaries = summaries_;
  const std::size_t count = summaryCount_;
  portEXIT_CRITICAL(&summaryMux_);
  return count;
}

RoastLogReadResult RoastLogStore::readFrames(
    std::uint64_t runId, std::uint32_t afterSequence,
    std::array<coffeeroast::RoastLogFrame, kExportFrameLimit>& frames,
    std::size_t& count, bool& more) {
  frames.fill({});
  count = 0U;
  more = false;
  if (runId == 0U) return RoastLogReadResult::NotFound;
  // Active runs are readable snapshots too. The filesystem mutex excludes the
  // writer; a concurrent final partial frame is reported as corruption rather
  // than being mixed into the reconstructed curve.
  if (fsMutex_ == nullptr || xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(1000U)) != pdTRUE) {
    return RoastLogReadResult::StorageUnavailable;
  }
  // The writer keeps the active journal open and batches ordinary samples.
  // Flush it while holding the same filesystem mutex so a reconnect read sees
  // every accepted sample, not only the last periodic flush boundary.
  if (writerRunId_ == runId && writerFile_) writerFile_.flush();
  RoastLogReadResult result = RoastLogReadResult::StorageUnavailable;
  do {
    char path[32]{};
    if (!pathForRun(runId, path, sizeof(path)) || !LittleFS.exists(path)) {
      result = RoastLogReadResult::NotFound;
      break;
    }
    File file = LittleFS.open(path, FILE_READ);
    if (!file) break;
    const std::size_t fileSize = file.size();
    if (fileSize % coffeeroast::kRoastLogFrameSize != 0U) {
      file.close();
      result = RoastLogReadResult::Corrupt;
      break;
    }
    const std::size_t totalFrames = fileSize / coffeeroast::kRoastLogFrameSize;
    std::size_t index = afterSequence == UINT32_MAX ? 0U :
                        static_cast<std::size_t>(afterSequence) + 1U;
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
    result = RoastLogReadResult::Ok;
    while (index < totalFrames && count < frames.size()) {
      if (!file.seek(index * coffeeroast::kRoastLogFrameSize) ||
          file.read(encoded.data(), encoded.size()) != encoded.size() ||
          !coffeeroast::decodeRoastLogFrame(encoded.data(), encoded.size(), frames[count]) ||
          frames[count].runId != runId || frames[count].sequence != index) {
        result = RoastLogReadResult::Corrupt;
        break;
      }
      ++count;
      ++index;
    }
    more = result == RoastLogReadResult::Ok && index < totalFrames;
    file.close();
  } while (false);
  xSemaphoreGive(fsMutex_);
  return result;
}

bool RoastLogStore::requestAnalysis(const RoastLogAnalysisRequest& request) {
  if (request.runId == 0U || !status().mounted || status().active || taskHandle_ == nullptr) {
    return false;
  }
  bool accepted = false;
  portENTER_CRITICAL(&analysisMux_);
  if (analysisRequestCount_ < analysisRequests_.size() && !analysisResultReady_) {
    analysisRequests_[analysisRequestCount_++] = request;
    accepted = true;
  }
  portEXIT_CRITICAL(&analysisMux_);
  if (accepted) xTaskNotifyGive(taskHandle_);
  return accepted;
}

bool RoastLogStore::pollAnalysis(RoastLogAnalysisResult& result) {
  bool available = false;
  portENTER_CRITICAL(&analysisMux_);
  if (analysisResultReady_) {
    result = analysisResult_;
    analysisResult_ = {};
    analysisResultReady_ = false;
    available = true;
  }
  portEXIT_CRITICAL(&analysisMux_);
  return available;
}

bool RoastLogStore::dequeueAnalysis(RoastLogAnalysisRequest& request) {
  bool available = false;
  portENTER_CRITICAL(&analysisMux_);
  if (analysisRequestCount_ > 0U) {
    request = analysisRequests_[0U];
    analysisRequests_[0U] = {};
    analysisRequestCount_ = 0U;
    available = true;
  }
  portEXIT_CRITICAL(&analysisMux_);
  return available;
}

void RoastLogStore::analyzeRun(const RoastLogAnalysisRequest& request) {
  RoastLogAnalysisResult output{};
  output.runId = request.runId;
  output.status = RoastLogAnalysisStatus::StorageUnavailable;
  if (status().active || fsMutex_ == nullptr ||
      xSemaphoreTake(fsMutex_, pdMS_TO_TICKS(2000U)) != pdTRUE) {
    portENTER_CRITICAL(&analysisMux_);
    analysisResult_ = output;
    analysisResultReady_ = true;
    portEXIT_CRITICAL(&analysisMux_);
    return;
  }
  bool storageLocked = true;

  do {
    char path[32]{};
    if (!pathForRun(request.runId, path, sizeof(path)) || !LittleFS.exists(path)) {
      output.status = RoastLogAnalysisStatus::NotFound;
      break;
    }
    File file = LittleFS.open(path, FILE_READ);
    if (!file) break;
    const std::size_t size = file.size();
    if (size == 0U || (size % coffeeroast::kRoastLogFrameSize) != 0U) {
      output.status = RoastLogAnalysisStatus::PartialTail;
      output.scanIssue = coffeeroast::RoastLogScanIssue::PartialTail;
      file.close();
      break;
    }
    if (size > coffeeroast::kMaximumRoastLogFramesPerRun *
                  coffeeroast::kRoastLogFrameSize) {
      output.status = RoastLogAnalysisStatus::Corrupt;
      output.scanIssue = coffeeroast::RoastLogScanIssue::CapacityReached;
      file.close();
      break;
    }

    coffeeroast::ProfileCalibrationAccumulator trace(analysisStorage_);
    trace.clear();
    std::array<std::uint8_t, coffeeroast::kRoastLogFrameSize> encoded{};
    std::uint32_t expectedSequence = 0U;
    std::uint32_t recipeRevision = 0U;
    bool haveStart = false;
    bool controlEndSeen = false;
    bool finished = false;
    bool pidSeen = false;
    bool thermalSeen = false;
    coffeeroast::PidConfig appliedPid{};
    coffeeroast::ThermalControlConfig appliedThermal{};
    bool valid = true;
    for (std::size_t offset = 0U; offset < size; offset += encoded.size()) {
      if (file.read(encoded.data(), encoded.size()) != encoded.size()) {
        valid = false;
        output.status = RoastLogAnalysisStatus::StorageUnavailable;
        break;
      }
      coffeeroast::RoastLogFrame frame{};
      if (!coffeeroast::decodeRoastLogFrame(encoded.data(), encoded.size(), frame) ||
          frame.runId != request.runId || frame.sequence != expectedSequence) {
        valid = false;
        output.status = RoastLogAnalysisStatus::Corrupt;
        output.scanIssue = coffeeroast::RoastLogScanIssue::CorruptFrame;
        break;
      }
      if (!haveStart) {
        if (frame.type != coffeeroast::RoastLogRecordType::Start || frame.sequence != 0U) {
          valid = false;
          output.status = RoastLogAnalysisStatus::Corrupt;
          output.scanIssue = coffeeroast::RoastLogScanIssue::InvariantViolation;
          break;
        }
        haveStart = true;
        recipeRevision = frame.recipeRevision;
        std::strncpy(output.recipeId.data(), frame.recipeId.data(),
                     output.recipeId.size() - 1U);
        output.recipeRevision = frame.recipeRevision;
      } else if (frame.type != coffeeroast::RoastLogRecordType::Metadata &&
                 frame.recipeRevision != recipeRevision) {
        valid = false;
        output.status = RoastLogAnalysisStatus::Corrupt;
        output.scanIssue = coffeeroast::RoastLogScanIssue::InvariantViolation;
        break;
      }
      if (frame.type == coffeeroast::RoastLogRecordType::Metadata) {
        if (controlEndSeen || trace.receivedSamples() > 0U) {
          valid = false;
          output.status = RoastLogAnalysisStatus::Corrupt;
          output.scanIssue = coffeeroast::RoastLogScanIssue::InvariantViolation;
          break;
        }
        if (frame.metadataKind == coffeeroast::RoastLogMetadataKind::AppliedPid) {
          if (pidSeen) { valid = false; break; }
          pidSeen = true;
          appliedPid = frame.appliedPid;
        } else if (frame.metadataKind == coffeeroast::RoastLogMetadataKind::AppliedThermalControl) {
          if (thermalSeen) { valid = false; break; }
          thermalSeen = true;
          appliedThermal = frame.appliedThermalControl;
        }
      } else if (frame.type == coffeeroast::RoastLogRecordType::Sample ||
                 frame.type == coffeeroast::RoastLogRecordType::ControlEnd ||
                 frame.type == coffeeroast::RoastLogRecordType::SafetyEvent) {
        if (controlEndSeen && frame.type == coffeeroast::RoastLogRecordType::Sample) {
          if (frame.state == coffeeroast::RoastState::Cooling &&
              !frame.heaterOn && frame.heaterPermille == 0U) {
            expectedSequence = frame.sequence + 1U;
            continue;  // Valid journal data, excluded from thermal identification.
          }
          valid = false;
          output.status = RoastLogAnalysisStatus::Corrupt;
          output.scanIssue = coffeeroast::RoastLogScanIssue::InvariantViolation;
          break;
        }
        coffeeroast::CalibrationTraceSample sample{};
        sample.deviceTimeMs = frame.deviceTimeMs;
        sample.targetC = static_cast<float>(frame.targetMilliC) / 1000.0F;
        sample.temperatureC = static_cast<float>(frame.temperatureMilliC) / 1000.0F;
        sample.heaterDemandPercent = static_cast<float>(frame.heaterPermille) / 10.0F;
        sample.fanDemandPercent = static_cast<float>(frame.fanDemandPermille) / 10.0F;
        // The analyzer's disturbance regressor intentionally uses applied fan,
        // never fan demand as a feedback surrogate.
        sample.fanAppliedPercent = static_cast<float>(frame.fanAppliedPermille) / 10.0F;
        sample.state = frame.state;
        sample.fault = frame.fault;
        sample.sensorOk = frame.sensorOk;
        sample.controlEnd = frame.type == coffeeroast::RoastLogRecordType::ControlEnd;
        sample.paused = frame.paused;
        if (!trace.add(sample)) {
          valid = false;
          output.status = RoastLogAnalysisStatus::Corrupt;
          output.scanIssue = coffeeroast::RoastLogScanIssue::CapacityReached;
          break;
        }
        if (sample.controlEnd) controlEndSeen = true;
      } else if (frame.type == coffeeroast::RoastLogRecordType::Finish) {
        finished = true;
      }
      expectedSequence = frame.sequence + 1U;
      if (finished && offset + encoded.size() < size) {
        valid = false;
        output.status = RoastLogAnalysisStatus::Corrupt;
        output.scanIssue = coffeeroast::RoastLogScanIssue::UnexpectedAfterFinish;
        break;
      }
    }
    file.close();
    xSemaphoreGive(fsMutex_);
    storageLocked = false;
    if (!valid) break;
    if (!haveStart || !controlEndSeen) {
      output.status = RoastLogAnalysisStatus::Rejected;
      output.report.reject = coffeeroast::PidAnalysisReject::EndMarkerMissing;
      break;
    }
    if (!pidSeen || !thermalSeen) {
      output.status = RoastLogAnalysisStatus::Rejected;
      output.report.reject = coffeeroast::PidAnalysisReject::PidProvenanceIncomplete;
      break;
    }
    auto config = request.config;
    config.currentPid = appliedPid;
    config.thermalControl = appliedThermal;
    (void)coffeeroast::analyzeProfileCalibration(trace, config, output.report);
    output.status = output.report.reject == coffeeroast::PidAnalysisReject::None
        ? RoastLogAnalysisStatus::Ready : RoastLogAnalysisStatus::Rejected;
  } while (false);
  if (storageLocked) xSemaphoreGive(fsMutex_);
  portENTER_CRITICAL(&analysisMux_);
  analysisResult_ = output;
  analysisResultReady_ = true;
  portEXIT_CRITICAL(&analysisMux_);
}

void RoastLogStore::taskEntry(void* context) {
  static_cast<RoastLogStore*>(context)->taskLoop();
}

void RoastLogStore::taskLoop() {
  coffeeroast::RoastLogQueueEntry event{};
  bool pending = false;
  for (;;) {
    // A queue backlog must not monopolize CPU0 and starve its watchdog-fed idle task.
    // taskYIELD() alone cannot schedule lower-priority tasks.
    vTaskDelay(1);
    if (!pending && !dequeue(event)) {
      RoastLogAnalysisRequest analysisRequest{};
      if (dequeueAnalysis(analysisRequest)) {
        analyzeRun(analysisRequest);
        continue;
      }
      (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000U));
      continue;
    }
    if (writeEvent(event)) {
      pending = false;
      portENTER_CRITICAL(&statusMux_);
      status_.criticalPending = false;
      portEXIT_CRITICAL(&statusMux_);
      continue;
    }
    if (event.critical) {
      pending = true;
      portENTER_CRITICAL(&statusMux_);
      status_.criticalPending = true;
      portEXIT_CRITICAL(&statusMux_);
      vTaskDelay(pdMS_TO_TICKS(250U));
    } else {
      pending = false;
      portENTER_CRITICAL(&statusMux_);
      ++status_.droppedSamples;
      portEXIT_CRITICAL(&statusMux_);
    }
  }
}
