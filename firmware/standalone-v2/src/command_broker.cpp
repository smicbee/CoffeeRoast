#include "command_broker.hpp"

#include <cmath>

namespace coffeeroast {
namespace {

template <std::size_t N>
bool validId(const Identifier<N>& identifier) {
  std::size_t length = 0U;
  while (length < N && identifier[length] != '\0') {
    const unsigned char character = static_cast<unsigned char>(identifier[length]);
    if (character == 0U || character > 0x7eU ||
        (length == 0U && !((character >= 'A' && character <= 'Z') ||
                           (character >= 'a' && character <= 'z') ||
                           (character >= '0' && character <= '9')))) {
      return false;
    }
    const bool allowed = (character >= 'A' && character <= 'Z') ||
                         (character >= 'a' && character <= 'z') ||
                         (character >= '0' && character <= '9') ||
                         character == '.' || character == '_' ||
                         character == ':' || character == '-';
    if (!allowed) {
      return false;
    }
    ++length;
  }
  if (length == 0U || length >= N) {
    return false;
  }
  for (std::size_t index = length + 1U; index < N; ++index) {
    if (identifier[index] != '\0') {
      return false;
    }
  }
  return true;
}

TerminalResult makeResult(Outcome outcome, ReasonCode reason, const SnapshotCore& snapshot,
                          RetryDisposition disposition) {
  TerminalResult result{};
  result.outcome = outcome;
  result.changed = outcome == Outcome::Applied;
  result.reason = reason;
  result.disposition = disposition;
  result.snapshot = snapshot;
  return result;
}

}  // namespace

TypedFingerprint typedFingerprint(const Command& command) {
  TypedFingerprint fingerprint{};
  fingerprint.bootId = command.bootId;
  fingerprint.kind = command.kind;
  fingerprint.expectedStateRevision = command.expectedStateRevision;
  fingerprint.stateRevision = command.stateRevision;
  fingerprint.recipeRevision = command.recipeRevision;
  fingerprint.recipeId = command.recipeId;
  return fingerprint;
}

bool CommandBroker::validIdentifier(const Identifier<kBootIdCapacity>& identifier) {
  return validId(identifier);
}

bool CommandBroker::validRequestIdentifier(
    const Identifier<kRequestIdCapacity>& identifier) {
  std::size_t length = 0U;
  while (length < identifier.size() && identifier[length] != '\0') {
    const unsigned char character = static_cast<unsigned char>(identifier[length]);
    const bool firstAllowed = (character >= 'A' && character <= 'Z') ||
                              (character >= 'a' && character <= 'z') ||
                              (character >= '0' && character <= '9');
    const bool allowed = firstAllowed || character == '.' || character == '_' ||
                         character == ':' || character == '/' || character == '+' ||
                         character == '-';
    if ((length == 0U && !firstAllowed) || !allowed || character > 0x7eU) {
      return false;
    }
    ++length;
  }
  return length > 0U && length < identifier.size();
}

bool CommandBroker::sameRequestId(const Command& first, const Command& second) {
  return first.requestId == second.requestId;
}

bool CommandBroker::sameFingerprint(const Command& first, const Command& second) {
  if (first.bootId != second.bootId || first.kind != second.kind ||
      first.expectedStateRevision != second.expectedStateRevision) {
    return false;
  }
  if (first.expectedStateRevision == ExpectedRevision::Value &&
      first.stateRevision != second.stateRevision) {
    return false;
  }
  if (first.kind == CommandKind::Start &&
      (first.recipeId != second.recipeId || first.recipeRevision != second.recipeRevision)) {
    return false;
  }
  return true;
}

bool CommandBroker::elapsed(std::uint32_t now, std::uint32_t then, std::uint32_t amount) {
  return static_cast<std::uint32_t>(now - then) >= amount;
}

bool CommandBroker::validSnapshot(const SnapshotCore& snapshot) {
  const auto stateValue = static_cast<std::uint8_t>(snapshot.state);
  const bool recipePairValid = snapshot.recipePresent
                                   ? validId(snapshot.recipeId) &&
                                       snapshot.recipeRevision <= 2147483647ULL
                                   : snapshot.recipeId == Identifier<kRecipeIdCapacity>{} &&
                                       snapshot.recipeRevision == 0U;
  return stateValue <= static_cast<std::uint8_t>(SnapshotState::Fault) &&
         std::isfinite(snapshot.temperatureC) && snapshot.temperatureC >= -50.0F &&
         snapshot.temperatureC <= 600.0F && std::isfinite(snapshot.setpointC) &&
         snapshot.setpointC >= 0.0F && snapshot.setpointC <= 600.0F &&
         snapshot.stateRevision <= kMaxProtocolInteger &&
         snapshot.eventSeq <= kMaxProtocolInteger &&
         snapshot.telemetrySeq <= kMaxProtocolInteger &&
         recipePairValid;
}

SnapshotCore CommandBroker::safeSnapshot(const SnapshotCore& candidate) {
  if (CommandBroker::validSnapshot(candidate)) {
    return candidate;
  }
  SnapshotCore safe{};
  safe.state = SnapshotState::Idle;
  return safe;
}

TerminalResult CommandBroker::matrixResult(Outcome outcome, ReasonCode reason,
                                            const SnapshotCore& snapshot,
                                            RetryDisposition disposition) {
  return makeResult(outcome, reason, snapshot, disposition);
}

bool CommandBroker::validTerminal(const TerminalResult& result) {
  if (result.disposition != RetryDisposition::Retained || !validSnapshot(result.snapshot)) {
    return false;
  }
  switch (result.outcome) {
    case Outcome::Applied:
      return result.changed && result.reason == ReasonCode::None;
    case Outcome::NoOp:
      return !result.changed && result.reason == ReasonCode::AlreadyInState;
    case Outcome::Stale:
      return !result.changed && result.reason == ReasonCode::StateRevisionMismatch;
    case Outcome::Rejected:
      return !result.changed &&
             (result.reason == ReasonCode::InvalidState ||
              result.reason == ReasonCode::Unsafe ||
              result.reason == ReasonCode::OperationLocked ||
              result.reason == ReasonCode::ProtocolError);
    case Outcome::Conflict:
      return !result.changed && result.reason == ReasonCode::RequestIdReused;
    case Outcome::Busy:
      return !result.changed && result.reason == ReasonCode::QueueFull;
  }
  return false;
}

void CommandBroker::clear(const Identifier<kBootIdCapacity>& newBootId, std::uint32_t epoch,
                          std::uint64_t nextSequence) {
  records_ = {};
  queue_ = {};
  queueHead_ = 0U;
  queueSize_ = 0U;
  nextSeq_ = nextSequence <= kMaxProtocolInteger ? nextSequence : 0U;
  bootId_ = newBootId;
  bootEpoch_ = epoch;
  stopLatched_ = false;
  stopExecuting_ = false;
}

std::size_t CommandBroker::recordCount() const {
  std::size_t count = 0U;
  for (const Record& record : records_) {
    if (record.lifecycle != Lifecycle::Empty) {
      ++count;
    }
  }
  return count;
}

bool CommandBroker::allocateSequence(std::uint64_t& sequence) {
  if (nextSeq_ == 0U || nextSeq_ > kMaxProtocolInteger) {
    return false;
  }
  sequence = nextSeq_;
  nextSeq_ = sequence == kMaxProtocolInteger ? 0U : sequence + 1U;
  return true;
}

int CommandBroker::findExact(const Command& command) const {
  for (std::size_t index = 0U; index < records_.size(); ++index) {
    const Record& record = records_[index];
    if (record.lifecycle != Lifecycle::Empty && sameRequestId(record.command, command) &&
        sameFingerprint(record.command, command)) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

int CommandBroker::findSameRequest(const Command& command) const {
  for (std::size_t index = 0U; index < records_.size(); ++index) {
    const Record& record = records_[index];
    if (record.lifecycle != Lifecycle::Empty && sameRequestId(record.command, command)) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

int CommandBroker::reserve(const Command& command, std::uint64_t sequence, bool isStop,
                           std::uint32_t now) {
  for (std::size_t index = 0U; index < records_.size(); ++index) {
    Record& record = records_[index];
    if (record.lifecycle == Lifecycle::Empty) {
      record = {};
      record.command = command;
      record.command.commandSeq = sequence;
      record.seq = sequence;
      record.receivedAt = now;
      record.isStop = isStop;
      record.lifecycle = Lifecycle::Received;
      return static_cast<int>(index);
    }
  }
  return -1;
}

AdmissionResult CommandBroker::replay(const Record& record, Admission admission) const {
  AdmissionResult result{};
  result.admission = admission;
  result.retryDisposition = record.result.disposition;
  result.outcome = record.result.outcome;
  result.reason = record.result.reason;
  result.lifecycle = record.lifecycle;
  result.commandSeq = record.seq;
  result.changed = record.result.changed;
  result.terminalResultIncluded = record.lifecycle == Lifecycle::Terminal;
  result.terminalResult = record.result;
  return result;
}

AdmissionResult CommandBroker::immediate(Outcome outcome, ReasonCode reason,
                                         const SnapshotCore& snapshot, std::uint64_t sequence,
                                         RetryDisposition disposition) const {
  AdmissionResult result{};
  result.admission = Admission::Rejected;
  result.retryDisposition = disposition;
  result.outcome = outcome;
  result.reason = reason;
  result.commandSeq = sequence;
  result.terminalResultIncluded = true;
  result.terminalResult = matrixResult(outcome, reason, snapshot, disposition);
  return result;
}

AdmissionResult CommandBroker::terminalize(int index, const TerminalResult& terminal,
                                           std::uint32_t now, Admission admission) {
  Record& record = records_[static_cast<std::size_t>(index)];
  record.result = terminal;
  record.lifecycle = Lifecycle::Terminal;
  record.terminalAt = now;
  return replay(record, admission);
}

bool CommandBroker::validInput(const Command& command) const {
  if (!validRequestIdentifier(command.requestId) || !validId(command.clientId) ||
      !validId(command.sessionId) || !validIdentifier(command.bootId) ||
      command.sessionIndex >= kSessionCapacity ||
      command.stateRevision > kMaxProtocolInteger ||
      command.recipeRevision > 2147483647ULL || command.commandSeq != 0U) {
    return false;
  }
  if (static_cast<std::uint8_t>(command.kind) >
      static_cast<std::uint8_t>(CommandKind::Acknowledge)) {
    return false;
  }
  if (static_cast<std::uint8_t>(command.expectedStateRevision) >
      static_cast<std::uint8_t>(ExpectedRevision::Value)) {
    return false;
  }
  const bool hasRecipe = command.recipeId != Identifier<kRecipeIdCapacity>{};
  if (hasRecipe && !validId(command.recipeId)) {
    return false;
  }
  if (command.kind != CommandKind::Stop &&
      command.expectedStateRevision != ExpectedRevision::Value) {
    return false;
  }
  if (command.expectedStateRevision == ExpectedRevision::Null && command.stateRevision != 0U) {
    return false;
  }
  if (command.kind == CommandKind::Start && !hasRecipe) {
    return false;
  }
  if (command.kind != CommandKind::Start &&
      (hasRecipe || command.recipeRevision != 0U)) {
    return false;
  }
  return true;
}

bool CommandBroker::enqueueNormal(std::uint8_t index) {
  if (queueSize_ >= queue_.size()) {
    return false;
  }
  queue_[(queueHead_ + queueSize_) % queue_.size()] = index;
  ++queueSize_;
  return true;
}

void CommandBroker::compactQueue() {
  std::array<std::uint8_t, kNormalQueueCapacity> compacted{};
  std::size_t count = 0U;
  for (std::size_t offset = 0U; offset < queueSize_; ++offset) {
    const std::uint8_t index = queue_[(queueHead_ + offset) % queue_.size()];
    if (records_[index].lifecycle == Lifecycle::Queued) {
      compacted[count] = index;
      ++count;
    }
  }
  queue_ = compacted;
  queueHead_ = 0U;
  queueSize_ = count;
}

void CommandBroker::expire(std::uint32_t now, const SnapshotCore& snapshot) {
  const SnapshotCore safe = safeSnapshot(snapshot);
  for (std::size_t index = 0U; index < records_.size(); ++index) {
    Record& record = records_[index];
    if (record.lifecycle == Lifecycle::Terminal &&
        elapsed(now, record.terminalAt, kTerminalRetentionMs)) {
      record = {};
      continue;
    }
    if (record.lifecycle != Lifecycle::Empty && record.lifecycle != Lifecycle::Terminal &&
        !record.isStop && elapsed(now, record.receivedAt, kCommandDeadlineMs)) {
      record.result = matrixResult(Outcome::Rejected, ReasonCode::ProtocolError, safe);
      record.lifecycle = Lifecycle::Terminal;
      record.terminalAt = now;
    }
  }
  compactQueue();
}

AdmissionResult CommandBroker::submit(const Command& input, std::uint32_t now,
                                       const SnapshotCore& snapshot) {
  const SnapshotCore safe = safeSnapshot(snapshot);
  if (input.bootId != bootId_) {
    return immediate(Outcome::Rejected, ReasonCode::ProtocolError, safe, 0U,
                     RetryDisposition::NotRetained);
  }

  if (!validInput(input)) {
    return immediate(Outcome::Rejected, ReasonCode::ProtocolError, safe, 0U,
                     RetryDisposition::NotRetained);
  }

  // Invalid or wrong-boot input is observational only: it must not advance
  // deadlines or evict retained history. Valid submissions perform normal
  // broker maintenance before lookup and admission.
  expire(now, safe);
  const int exact = findExact(input);
  if (exact >= 0) {
    const Record& record = records_[static_cast<std::size_t>(exact)];
    return replay(record, record.lifecycle == Lifecycle::Terminal ? Admission::Duplicate
                                                                   : Admission::InFlight);
  }

  std::uint64_t sequence = 0U;
  if (!allocateSequence(sequence)) {
    return immediate(Outcome::Rejected, ReasonCode::ProtocolError, safe, 0U,
                     RetryDisposition::NotRetained);
  }
  if (findSameRequest(input) >= 0) {
    const int index = reserve(input, sequence, false, now);
    if (index < 0) {
      return immediate(Outcome::Busy, ReasonCode::QueueFull, safe, sequence,
                       RetryDisposition::NotRetained);
    }
    return terminalize(index,
                       matrixResult(Outcome::Conflict, ReasonCode::RequestIdReused, safe),
                       now, Admission::Rejected);
  }

  const int index = reserve(input, sequence, input.kind == CommandKind::Stop, now);
  if (index < 0) {
    return immediate(Outcome::Busy, ReasonCode::QueueFull, safe, sequence,
                     RetryDisposition::NotRetained);
  }
  Record& record = records_[static_cast<std::size_t>(index)];

  if (record.isStop) {
    for (const Record& other : records_) {
      if (&other != &record && other.isStop && other.lifecycle != Lifecycle::Empty &&
          other.lifecycle != Lifecycle::Terminal &&
          other.command.sessionIndex == input.sessionIndex) {
        return terminalize(index,
                           matrixResult(Outcome::Busy, ReasonCode::QueueFull, safe), now,
                           Admission::Rejected);
      }
    }
    record.lifecycle = Lifecycle::Queued;
    stopLatched_ = true;
    return replay(record, Admission::Accepted);
  }

  if (!enqueueNormal(static_cast<std::uint8_t>(index))) {
    return terminalize(index,
                       matrixResult(Outcome::Busy, ReasonCode::QueueFull, safe), now,
                       Admission::Rejected);
  }
  record.lifecycle = Lifecycle::Queued;
  return replay(record, Admission::Accepted);
}

bool CommandBroker::poll(Command& command, std::uint32_t now) {
  (void)now;
  if (stopLatched_ && !stopExecuting_) {
    for (Record& record : records_) {
      if (record.isStop && record.lifecycle == Lifecycle::Queued) {
        record.lifecycle = Lifecycle::InFlight;
        stopExecuting_ = true;
        command = record.command;
        return true;
      }
    }
  }
  while (queueSize_ > 0U) {
    const std::uint8_t index = queue_[queueHead_];
    queueHead_ = (queueHead_ + 1U) % queue_.size();
    --queueSize_;
    if (records_[index].lifecycle == Lifecycle::Queued) {
      records_[index].lifecycle = Lifecycle::InFlight;
      command = records_[index].command;
      return true;
    }
  }
  return false;
}

bool CommandBroker::complete(std::uint64_t sequence, const TerminalResult& supplied,
                             std::uint32_t now) {
  return complete(sequence, supplied, now, supplied.snapshot);
}

bool CommandBroker::complete(std::uint64_t sequence, const TerminalResult& supplied,
                             std::uint32_t now, const SnapshotCore& currentSnapshot) {
  const SnapshotCore safe = safeSnapshot(currentSnapshot);
  for (Record& record : records_) {
    if (record.seq == sequence && record.lifecycle == Lifecycle::InFlight) {
      const TerminalResult result = validTerminal(supplied)
                                        ? supplied
                                        : matrixResult(Outcome::Rejected,
                                                       ReasonCode::ProtocolError,
                                                       safe);
      record.result = result;
      record.lifecycle = Lifecycle::Terminal;
      record.terminalAt = now;
      if (record.isStop) {
        for (Record& stop : records_) {
          if (stop.isStop && stop.lifecycle == Lifecycle::Queued) {
            stop.result = result;
            stop.lifecycle = Lifecycle::Terminal;
            stop.terminalAt = now;
          }
        }
        stopLatched_ = false;
        stopExecuting_ = false;
        compactQueue();
      }
      return true;
    }
  }
  return false;
}

bool CommandBroker::complete(std::uint64_t sequence, Outcome outcome, bool changed,
                             std::uint32_t now) {
  return complete(sequence, outcome, changed, now, SnapshotCore{});
}

bool CommandBroker::complete(std::uint64_t sequence, Outcome outcome, bool changed,
                             std::uint32_t now, const SnapshotCore& currentSnapshot) {
  ReasonCode reason = ReasonCode::ProtocolError;
  if (outcome == Outcome::Applied && changed) {
    reason = ReasonCode::None;
  } else if (outcome == Outcome::NoOp && !changed) {
    reason = ReasonCode::AlreadyInState;
  } else if (outcome == Outcome::Stale && !changed) {
    reason = ReasonCode::StateRevisionMismatch;
  } else if (outcome == Outcome::Rejected && !changed) {
    reason = ReasonCode::ProtocolError;
  } else if (outcome == Outcome::Conflict && !changed) {
    reason = ReasonCode::RequestIdReused;
  } else if (outcome == Outcome::Busy && !changed) {
    reason = ReasonCode::QueueFull;
  }
  return complete(sequence, matrixResult(outcome, reason, currentSnapshot), now,
                  currentSnapshot);
}

std::size_t CommandBroker::pendingStopCount() const {
  std::size_t count = 0U;
  for (const Record& record : records_) {
    if (record.isStop && record.lifecycle != Lifecycle::Empty &&
        record.lifecycle != Lifecycle::Terminal) {
      ++count;
    }
  }
  return count;
}

Lifecycle CommandBroker::lifecycle(std::uint64_t sequence) const {
  for (const Record& record : records_) {
    if (record.seq == sequence && record.lifecycle != Lifecycle::Empty) {
      return record.lifecycle;
    }
  }
  return Lifecycle::Empty;
}

}  // namespace coffeeroast
