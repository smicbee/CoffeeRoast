#include "command_broker.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>

#define CHECK(expression)                                                        \
  do {                                                                           \
    if (!(expression)) {                                                         \
      std::fprintf(stderr, "CHECK failed: %s at %d\n", #expression, __LINE__); \
      std::abort();                                                             \
    }                                                                            \
  } while (false)

using namespace coffeeroast;

static SnapshotCore snapshot() {
  SnapshotCore value{};
  value.state = SnapshotState::Roasting;
  value.heaterOn = true;
  value.fanPwm = 128U;
  value.temperatureC = 214.5F;
  value.setpointC = 220.0F;
  value.failsafeLatched = false;
  value.stateRevision = 7U;
  value.eventSeq = 11U;
  value.telemetrySeq = 22U;
  value.recipePresent = true;
  copyIdentifier(value.recipeId, "ethiopia-light");
  value.recipeRevision = 3U;
  return value;
}

static Command command(CommandKind kind, const char* request, const char* boot = "boot-a",
                       unsigned session = 0U) {
  Command value{};
  value.kind = kind;
  value.sessionIndex = static_cast<std::uint8_t>(session);
  value.expectedStateRevision = kind == CommandKind::Stop ? ExpectedRevision::Null
                                                            : ExpectedRevision::Value;
  value.stateRevision = kind == CommandKind::Stop ? 0U : 7U;
  value.recipeRevision = kind == CommandKind::Start ? 3U : 0U;
  copyIdentifier(value.requestId, request);
  copyIdentifier(value.clientId, "client-a");
  copyIdentifier(value.sessionId, "session-a");
  copyIdentifier(value.bootId, boot);
  if (kind == CommandKind::Start) {
    copyIdentifier(value.recipeId, "ethiopia-light");
  }
  return value;
}

static void setBoot(CommandBroker& broker, const char* boot) {
  Identifier<kBootIdCapacity> value{};
  copyIdentifier(value, boot);
  broker.clear(value);
}

static TerminalResult result(Outcome outcome, ReasonCode reason, const SnapshotCore& state) {
  TerminalResult value{};
  value.outcome = outcome;
  value.changed = outcome == Outcome::Applied;
  value.reason = reason;
  value.snapshot = state;
  return value;
}

static void first_admission_and_replay() {
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const SnapshotCore state = snapshot();
  const Command start = command(CommandKind::Start, "r1");
  const AdmissionResult accepted = broker.submit(start, 100U, state);
  CHECK(accepted.admission == Admission::Accepted);
  CHECK(accepted.lifecycle == Lifecycle::Queued && accepted.commandSeq == 1U);
  Command executing{};
  CHECK(broker.poll(executing, 101U));
  const TerminalResult applied = result(Outcome::Applied, ReasonCode::None, state);
  CHECK(broker.complete(accepted.commandSeq, applied, 102U));
  const AdmissionResult replay = broker.submit(start, 103U, state);
  CHECK(replay.admission == Admission::Duplicate);
  CHECK(std::memcmp(&replay.terminalResult, &applied, sizeof(applied)) == 0);
  CHECK(replay.commandSeq == accepted.commandSeq);
}

static void fingerprint_conflict_and_boot() {
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const SnapshotCore state = snapshot();
  const Command original = command(CommandKind::Pause, "same");
  CHECK(broker.submit(original, 0U, state).admission == Admission::Accepted);

  Command different = original;
  different.kind = CommandKind::Resume;
  AdmissionResult conflict = broker.submit(different, 1U, state);
  CHECK(conflict.outcome == Outcome::Conflict);
  CHECK(conflict.reason == ReasonCode::RequestIdReused);
  CHECK(conflict.retryDisposition == RetryDisposition::Retained);
  const AdmissionResult conflictReplay = broker.submit(different, 2U, state);
  CHECK(conflictReplay.admission == Admission::Duplicate);
  CHECK(std::memcmp(&conflict.terminalResult, &conflictReplay.terminalResult,
                    sizeof(TerminalResult)) == 0);

  Command wrongBoot = original;
  copyIdentifier(wrongBoot.bootId, "boot-other");
  const AdmissionResult wrong = broker.submit(wrongBoot, 3U, state);
  CHECK(wrong.outcome == Outcome::Rejected && wrong.reason == ReasonCode::ProtocolError);
  CHECK(wrong.retryDisposition == RetryDisposition::NotRetained);

  different.stateRevision = 8U;
  const AdmissionResult revisionConflict = broker.submit(different, 4U, state);
  CHECK(revisionConflict.outcome == Outcome::Conflict);
  CHECK(revisionConflict.commandSeq != conflict.commandSeq);
}

static void deadline_and_wrap() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const AdmissionResult queued = broker.submit(command(CommandKind::Pause, "deadline"), 0U, state);
  broker.tick(4999U, state);
  CHECK(broker.lifecycle(queued.commandSeq) == Lifecycle::Queued);
  broker.tick(5000U, state);
  CHECK(broker.lifecycle(queued.commandSeq) == Lifecycle::Terminal);
  const AdmissionResult expired = broker.submit(command(CommandKind::Pause, "deadline"), 5000U,
                                                 state);
  CHECK(expired.admission == Admission::Duplicate);
  CHECK(expired.outcome == Outcome::Rejected);
  CHECK(expired.reason == ReasonCode::ProtocolError);
  CHECK(expired.retryDisposition == RetryDisposition::Retained);

  CommandBroker wrapping;
  setBoot(wrapping, "boot-a");
  const AdmissionResult wrapped = wrapping.submit(command(CommandKind::Pause, "wrap"),
                                                   0xfffffff0U, state);
  wrapping.tick(0xfffffff0U + 4999U, state);
  CHECK(wrapping.lifecycle(wrapped.commandSeq) == Lifecycle::Queued);
  wrapping.tick(0x1387U, state);
  CHECK(wrapping.lifecycle(wrapped.commandSeq) == Lifecycle::Terminal);
}

static void capacity_and_stop_priority() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  for (unsigned index = 0U; index < 16U; ++index) {
    char request[32];
    std::snprintf(request, sizeof(request), "queue-%u", index);
    CHECK(broker.submit(command(CommandKind::Pause, request), 0U, state).admission ==
          Admission::Accepted);
  }
  const AdmissionResult queueBusy = broker.submit(command(CommandKind::Pause, "queue-full"), 0U,
                                                    state);
  CHECK(queueBusy.outcome == Outcome::Busy && queueBusy.reason == ReasonCode::QueueFull);
  CHECK(queueBusy.retryDisposition == RetryDisposition::Retained);
  CHECK(broker.submit(command(CommandKind::Pause, "queue-full"), 1U, state).admission ==
        Admission::Duplicate);

  const AdmissionResult stop = broker.submit(command(CommandKind::Stop, "stop"), 2U, state);
  CHECK(stop.admission == Admission::Accepted);
  Command next{};
  CHECK(broker.poll(next, 3U) && next.kind == CommandKind::Stop);
  CHECK(broker.complete(stop.commandSeq, result(Outcome::Applied, ReasonCode::None, state), 4U));
  CHECK(broker.pendingStopCount() == 0U);

  CommandBroker full;
  setBoot(full, "boot-a");
  Command executing{};
  for (unsigned index = 0U; index < 32U; ++index) {
    char request[32];
    std::snprintf(request, sizeof(request), "record-%u", index);
    CHECK(full.submit(command(CommandKind::Pause, request), 0U, state).admission ==
          Admission::Accepted);
    CHECK(full.poll(executing, 0U));
  }
  const AdmissionResult unretained = full.submit(command(CommandKind::Pause, "overflow"), 0U, state);
  CHECK(unretained.outcome == Outcome::Busy && unretained.reason == ReasonCode::QueueFull);
  CHECK(unretained.retryDisposition == RetryDisposition::NotRetained);
}

static void stop_fanout_and_sessions() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  AdmissionResult stops[6]{};
  for (unsigned session = 0U; session < 6U; ++session) {
    char request[32];
    std::snprintf(request, sizeof(request), "stop-%u", session);
    stops[session] = broker.submit(command(CommandKind::Stop, request, "boot-a", session), 0U,
                                   state);
    CHECK(stops[session].admission == Admission::Accepted);
  }
  const AdmissionResult second = broker.submit(command(CommandKind::Stop, "second", "boot-a", 0U),
                                                 1U, state);
  CHECK(second.outcome == Outcome::Busy && second.retryDisposition == RetryDisposition::Retained);
  CHECK(broker.submit(command(CommandKind::Stop, "second", "boot-a", 0U), 2U, state).admission ==
        Admission::Duplicate);
  Command executing{};
  CHECK(broker.poll(executing, 3U));
  const TerminalResult applied = result(Outcome::Applied, ReasonCode::None, state);
  CHECK(broker.complete(executing.commandSeq, applied, 4U));
  for (unsigned session = 0U; session < 6U; ++session) {
    char request[32];
    std::snprintf(request, sizeof(request), "stop-%u", session);
    const AdmissionResult replay = broker.submit(
        command(CommandKind::Stop, request, "boot-a", session), 5U, state);
    CHECK(replay.admission == Admission::Duplicate);
    CHECK(std::memcmp(&replay.terminalResult, &applied, sizeof(applied)) == 0);
  }
}

static void matrix_and_fail_closed() {
  const SnapshotCore state = snapshot();
  const Outcome outcomes[] = {Outcome::Applied, Outcome::NoOp, Outcome::Stale,
                              Outcome::Rejected, Outcome::Conflict, Outcome::Busy};
  const ReasonCode reasons[] = {ReasonCode::None, ReasonCode::AlreadyInState,
                                ReasonCode::StateRevisionMismatch, ReasonCode::Unsafe,
                                ReasonCode::RequestIdReused, ReasonCode::QueueFull};
  const bool changed[] = {true, false, false, false, false, false};
  for (unsigned index = 0U; index < 6U; ++index) {
    CommandBroker broker;
    setBoot(broker, "boot-a");
    const AdmissionResult accepted = broker.submit(command(CommandKind::Pause, "matrix"), 0U,
                                                   state);
    Command executing{};
    CHECK(broker.poll(executing, 1U));
    TerminalResult valid = result(outcomes[index], reasons[index], state);
    valid.changed = changed[index];
    CHECK(broker.complete(accepted.commandSeq, valid, 2U));
    CHECK(broker.submit(command(CommandKind::Pause, "matrix"), 3U, state).terminalResult.outcome ==
          outcomes[index]);
  }

  CommandBroker invalidBroker;
  setBoot(invalidBroker, "boot-a");
  const AdmissionResult accepted = invalidBroker.submit(command(CommandKind::Pause, "invalid"), 0U,
                                                        state);
  Command executing{};
  CHECK(invalidBroker.poll(executing, 1U));
  TerminalResult invalid = result(Outcome::Applied, ReasonCode::None, state);
  invalid.changed = false;
  CHECK(invalidBroker.complete(accepted.commandSeq, invalid, 2U));
  const AdmissionResult failedClosed = invalidBroker.submit(command(CommandKind::Pause, "invalid"),
                                                             3U, state);
  CHECK(failedClosed.outcome == Outcome::Rejected);
  CHECK(failedClosed.reason == ReasonCode::ProtocolError);
  CHECK(failedClosed.retryDisposition == RetryDisposition::Retained);
}

static void reset_and_widths() {
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const SnapshotCore state = snapshot();
  Command first = command(CommandKind::Pause, "wide");
  first.stateRevision = kMaxProtocolInteger;
  first.recipeRevision = 0U;
  CHECK(broker.submit(first, 0U, state).commandSeq == 1U);
  broker.reset(Identifier<kBootIdCapacity>{});
  CHECK(broker.nextCommandSeq() == 1U);
  Identifier<kBootIdCapacity> boot{};
  copyIdentifier(boot, "boot-b");
  broker.reset(boot, 9U);
  Command fresh = command(CommandKind::Pause, "fresh", "boot-b");
  CHECK(broker.submit(fresh, 0U, state).commandSeq == 1U);

  CommandBroker exhausted;
  setBoot(exhausted, "boot-a");
  Identifier<kBootIdCapacity> exhaustedBoot{};
  copyIdentifier(exhaustedBoot, "boot-a");
  exhausted.reset(exhaustedBoot, 0U, kMaxProtocolInteger);
  CHECK(exhausted.submit(command(CommandKind::Pause, "last"), 0U, state).commandSeq ==
        kMaxProtocolInteger);
  CHECK(exhausted.nextCommandSeq() == 0U);
  CHECK(exhausted.submit(command(CommandKind::Pause, "after"), 1U, state).commandSeq == 0U);
  CHECK(exhausted.nextCommandSeq() == 0U);
}

static void terminal_retention_boundaries() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const Command first = command(CommandKind::Pause, "retention");
  const AdmissionResult accepted = broker.submit(first, 0U, state);
  Command executing{};
  CHECK(broker.poll(executing, 1U));
  CHECK(broker.complete(accepted.commandSeq, result(Outcome::NoOp,
                                                    ReasonCode::AlreadyInState, state), 10U));
  CHECK(broker.submit(first, 120009U, state).admission == Admission::Duplicate);
  const AdmissionResult fresh = broker.submit(first, 120010U, state);
  CHECK(fresh.admission == Admission::Accepted && fresh.commandSeq != accepted.commandSeq);

  CommandBroker wrapping;
  setBoot(wrapping, "boot-a");
  const AdmissionResult wrapped = wrapping.submit(command(CommandKind::Pause, "ret-wrap"),
                                                   0xfffffff0U, state);
  CHECK(wrapping.poll(executing, 0xfffffff1U));
  CHECK(wrapping.complete(wrapped.commandSeq,
                          result(Outcome::NoOp, ReasonCode::AlreadyInState, state),
                          0xfffffff2U));
  CHECK(wrapping.submit(command(CommandKind::Pause, "ret-wrap"), 0x0001d4b1U, state).admission ==
        Admission::Duplicate);
  const AdmissionResult afterWrap = wrapping.submit(command(CommandKind::Pause, "ret-wrap"),
                                                    0x0001d4b2U, state);
  CHECK(afterWrap.admission == Admission::Accepted);
}

static void snapshot_validation_and_authoritative_fallback() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const AdmissionResult accepted = broker.submit(command(CommandKind::Pause, "bad-snapshot"), 0U,
                                                 state);
  Command executing{};
  CHECK(broker.poll(executing, 1U));

  const auto checkFallback = [&](SnapshotCore bad) {
    TerminalResult candidate = result(Outcome::Applied, ReasonCode::None, bad);
    CHECK(broker.complete(accepted.commandSeq, candidate, 2U, state));
    const AdmissionResult replay = broker.submit(command(CommandKind::Pause, "bad-snapshot"), 3U,
                                                  state);
    CHECK(replay.outcome == Outcome::Rejected && replay.reason == ReasonCode::ProtocolError);
    CHECK(std::memcmp(&replay.terminalResult.snapshot, &state, sizeof(SnapshotCore)) == 0);
  };

  SnapshotCore bad = state;
  bad.state = static_cast<SnapshotState>(255U);
  checkFallback(bad);

  CommandBroker numeric;
  setBoot(numeric, "boot-a");
  const AdmissionResult numericAccepted = numeric.submit(command(CommandKind::Pause, "bad-num"), 0U,
                                                         state);
  CHECK(numeric.poll(executing, 1U));
  TerminalResult badResult = result(Outcome::Applied, ReasonCode::None, state);
  badResult.snapshot.temperatureC = std::numeric_limits<float>::quiet_NaN();
  CHECK(numeric.complete(numericAccepted.commandSeq, badResult, 2U, state));
  const AdmissionResult numericReplay = numeric.submit(command(CommandKind::Pause, "bad-num"), 3U,
                                                        state);
  CHECK(numericReplay.outcome == Outcome::Rejected);
  CHECK(std::memcmp(&numericReplay.terminalResult.snapshot, &state, sizeof(SnapshotCore)) == 0);

  CommandBroker ranges;
  setBoot(ranges, "boot-a");
  const AdmissionResult rangeAccepted = ranges.submit(command(CommandKind::Pause, "bad-range"), 0U,
                                                       state);
  CHECK(ranges.poll(executing, 1U));
  badResult = result(Outcome::Applied, ReasonCode::None, state);
  badResult.snapshot.setpointC = 601.0F;
  CHECK(ranges.complete(rangeAccepted.commandSeq, badResult, 2U, state));
  CHECK(ranges.submit(command(CommandKind::Pause, "bad-range"), 3U, state).outcome ==
        Outcome::Rejected);

  CommandBroker recipe;
  setBoot(recipe, "boot-a");
  const AdmissionResult recipeAccepted = recipe.submit(command(CommandKind::Pause, "bad-recipe"), 0U,
                                                       state);
  CHECK(recipe.poll(executing, 1U));
  badResult = result(Outcome::Applied, ReasonCode::None, state);
  badResult.snapshot.recipePresent = false;
  badResult.snapshot.recipeRevision = 1U;
  CHECK(recipe.complete(recipeAccepted.commandSeq, badResult, 2U, state));
  CHECK(recipe.submit(command(CommandKind::Pause, "bad-recipe"), 3U, state).outcome ==
        Outcome::Rejected);

  const auto checkInvalidCounter = [&](unsigned counter) {
    CommandBroker counters;
    setBoot(counters, "boot-a");
    const AdmissionResult queued = counters.submit(command(CommandKind::Pause, "bad-counter"), 0U,
                                                   state);
    CHECK(counters.poll(executing, 1U));
    TerminalResult invalid = result(Outcome::NoOp, ReasonCode::AlreadyInState, state);
    if (counter == 0U) invalid.snapshot.stateRevision = kMaxProtocolInteger + 1U;
    if (counter == 1U) invalid.snapshot.eventSeq = kMaxProtocolInteger + 1U;
    if (counter == 2U) invalid.snapshot.telemetrySeq = kMaxProtocolInteger + 1U;
    if (counter == 3U) invalid.snapshot.recipeRevision = 2147483648ULL;
    CHECK(counters.complete(queued.commandSeq, invalid, 2U, state));
    const AdmissionResult replay = counters.submit(command(CommandKind::Pause, "bad-counter"), 3U,
                                                   state);
    CHECK(replay.outcome == Outcome::Rejected && replay.reason == ReasonCode::ProtocolError);
    CHECK(std::memcmp(&replay.terminalResult.snapshot, &state, sizeof(SnapshotCore)) == 0);
  };
  for (unsigned counter = 0U; counter < 4U; ++counter) checkInvalidCounter(counter);

  CommandBroker disposition;
  setBoot(disposition, "boot-a");
  const AdmissionResult dispositionQueued = disposition.submit(command(CommandKind::Pause, "bad-disposition"),
                                                                0U, state);
  CHECK(disposition.poll(executing, 1U));
  TerminalResult notRetained = result(Outcome::Applied, ReasonCode::None, state);
  notRetained.disposition = RetryDisposition::NotRetained;
  CHECK(disposition.complete(dispositionQueued.commandSeq, notRetained, 2U, state));
  const AdmissionResult dispositionReplay = disposition.submit(command(CommandKind::Pause, "bad-disposition"),
                                                               3U, state);
  CHECK(dispositionReplay.outcome == Outcome::Rejected &&
        dispositionReplay.reason == ReasonCode::ProtocolError);
}

static void snapshot_state_vocabulary_and_invalid_command_collisions() {
  const SnapshotState validStates[] = {
      SnapshotState::Idle, SnapshotState::Ready, SnapshotState::Preheat,
      SnapshotState::Roasting, SnapshotState::Paused, SnapshotState::Interrupted,
      SnapshotState::Cooling, SnapshotState::Completed, SnapshotState::Fault};
  for (const SnapshotState stateValue : validStates) {
    SnapshotCore candidate = snapshot();
    candidate.state = stateValue;
    CommandBroker broker;
    setBoot(broker, "boot-a");
    CHECK(broker.submit(command(CommandKind::Pause, "state"), 0U, candidate).admission ==
          Admission::Accepted);
  }
  for (const SnapshotState invalidState : {SnapshotState::Unknown,
                                            static_cast<SnapshotState>(9U),
                                            static_cast<SnapshotState>(255U)}) {
    SnapshotCore candidate = snapshot();
    candidate.state = invalidState;
    CommandBroker broker;
    setBoot(broker, "boot-a");
    const AdmissionResult rejected = broker.submit(command(CommandKind::Pause, "state"), 0U,
                                                   candidate);
    CHECK(rejected.admission == Admission::Accepted);
    Command executing{};
    CHECK(broker.poll(executing, 1U));
    CHECK(broker.complete(rejected.commandSeq,
                          result(Outcome::Applied, ReasonCode::None, candidate), 2U, candidate));
    const AdmissionResult failedClosed = broker.submit(command(CommandKind::Pause, "state"), 3U,
                                                       candidate);
    CHECK(failedClosed.outcome == Outcome::Rejected &&
          failedClosed.reason == ReasonCode::ProtocolError);
  }

  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  const Command retained = command(CommandKind::Pause, "retained-collision");
  const AdmissionResult retainedAdmission = broker.submit(retained, 0U, state);
  Command executing{};
  CHECK(broker.poll(executing, 1U));
  CHECK(broker.complete(retainedAdmission.commandSeq,
                        result(Outcome::NoOp, ReasonCode::AlreadyInState, state), 2U));
  const Command active = command(CommandKind::Pause, "active-collision");
  const AdmissionResult activeAdmission = broker.submit(active, 3U, state);
  CHECK(activeAdmission.admission == Admission::Accepted);

  Command badClient = active;
  copyIdentifier(badClient.clientId, "bad client");
  const AdmissionResult badClientResult = broker.submit(badClient, 3U, state);
  CHECK(badClientResult.admission == Admission::Rejected &&
        badClientResult.outcome == Outcome::Rejected &&
        badClientResult.reason == ReasonCode::ProtocolError);
  CHECK(broker.poll(executing, 4U));
  CHECK(std::memcmp(executing.requestId.data(), active.requestId.data(),
                    active.requestId.size()) == 0);
  CHECK(executing.kind == active.kind);

  Command badFingerprint = retained;
  badFingerprint.kind = static_cast<CommandKind>(255U);
  const AdmissionResult badFingerprintResult = broker.submit(badFingerprint, 5U, state);
  CHECK(badFingerprintResult.admission == Admission::Rejected &&
        badFingerprintResult.outcome == Outcome::Rejected &&
        badFingerprintResult.reason == ReasonCode::ProtocolError);

  CHECK(broker.submit(active, 6U, state).admission == Admission::InFlight);
  CHECK(broker.submit(retained, 7U, state).admission == Admission::Duplicate);
}

static void not_retained_and_generation_paths() {
  const SnapshotCore state = snapshot();
  CommandBroker broker;
  setBoot(broker, "boot-a");
  Command wrong = command(CommandKind::Pause, "not-retained", "other-boot");
  const AdmissionResult rejected = broker.submit(wrong, 0U, state);
  CHECK(rejected.retryDisposition == RetryDisposition::NotRetained);
  CHECK(rejected.terminalResultIncluded);
  CHECK(rejected.terminalResult.snapshot.state == SnapshotState::Roasting);

  AdmissionResult stops[6]{};
  for (unsigned session = 0U; session < 6U; ++session) {
    char request[32];
    std::snprintf(request, sizeof(request), "generation-%u", session);
    stops[session] = broker.submit(command(CommandKind::Stop, request, "boot-a", session), 1U, state);
  }
  Command executing{};
  CHECK(broker.poll(executing, 2U));
  CHECK(broker.complete(executing.commandSeq, result(Outcome::Applied, ReasonCode::None, state), 3U));
  CHECK(broker.pendingStopCount() == 0U);
  const AdmissionResult nextGeneration = broker.submit(command(CommandKind::Stop, "next", "boot-a", 0U),
                                                       4U, state);
  CHECK(nextGeneration.admission == Admission::Accepted);
  CHECK(broker.poll(executing, 5U));
  CHECK(executing.requestId[0] == 'n');
}

static void malformed_admissions_are_capacity_neutral() {
  const SnapshotCore state = snapshot();

  const char invalidRequestPrefixes[] = {'.', '_', ':', '/', '+', '-'};
  for (const char prefix : invalidRequestPrefixes) {
    CommandBroker identifierBroker;
    setBoot(identifierBroker, "boot-a");
    char requestId[] = "xbad";
    requestId[0] = prefix;
    const AdmissionResult rejected =
        identifierBroker.submit(command(CommandKind::Pause, requestId), 0U, state);
    CHECK(rejected.admission == Admission::Rejected);
    CHECK(rejected.reason == ReasonCode::ProtocolError);
    CHECK(rejected.commandSeq == 0U);
    CHECK(identifierBroker.recordCount() == 0U);
  }

  // Rejected input must not use submit() as an implicit maintenance tick.
  // In particular, it cannot timeout active work or evict retained history.
  CommandBroker guarded;
  setBoot(guarded, "boot-a");
  const Command guardedActive = command(CommandKind::Pause, "guarded-active");
  const AdmissionResult guardedAdmission = guarded.submit(guardedActive, 0U, state);
  Command guardedExecuting{};
  CHECK(guarded.poll(guardedExecuting, 1U));
  Command malformedAtDeadline = guardedActive;
  copyIdentifier(malformedAtDeadline.clientId, "bad client");
  CHECK(guarded.submit(malformedAtDeadline, kCommandDeadlineMs, state).commandSeq == 0U);
  CHECK(guarded.lifecycle(guardedAdmission.commandSeq) == Lifecycle::InFlight);
  Command wrongBootAtDeadline = guardedActive;
  copyIdentifier(wrongBootAtDeadline.bootId, "other-boot");
  CHECK(guarded.submit(wrongBootAtDeadline, kCommandDeadlineMs, state).commandSeq == 0U);
  CHECK(guarded.lifecycle(guardedAdmission.commandSeq) == Lifecycle::InFlight);

  CHECK(guarded.complete(guardedAdmission.commandSeq,
                         result(Outcome::NoOp, ReasonCode::AlreadyInState, state), 2U));
  Command malformedAtRetention = guardedActive;
  copyIdentifier(malformedAtRetention.clientId, "bad client");
  CHECK(guarded.submit(malformedAtRetention, 2U + kTerminalRetentionMs, state)
            .commandSeq == 0U);
  CHECK(guarded.lifecycle(guardedAdmission.commandSeq) == Lifecycle::Terminal);

  CommandBroker broker;
  setBoot(broker, "boot-a");

  Command malformed = command(CommandKind::Pause, "malformed");
  copyIdentifier(malformed.clientId, "bad client");
  for (unsigned attempt = 0U; attempt < 40U; ++attempt) {
    const AdmissionResult rejected = broker.submit(malformed, attempt, state);
    CHECK(rejected.admission == Admission::Rejected);
    CHECK(rejected.retryDisposition == RetryDisposition::NotRetained);
    CHECK(rejected.commandSeq == 0U);
    CHECK(rejected.lifecycle == Lifecycle::Empty);
    CHECK(rejected.terminalResultIncluded);
  }
  CHECK(broker.recordCount() == 0U);
  CHECK(broker.pendingQueueCount() == 0U);
  CHECK(broker.pendingStopCount() == 0U);
  CHECK(broker.nextCommandSeq() == 1U);
  Command polled{};
  CHECK(!broker.poll(polled, 40U));

  const Command terminal = command(CommandKind::Pause, "shared-terminal");
  const AdmissionResult terminalAdmission = broker.submit(terminal, 41U, state);
  CHECK(terminalAdmission.commandSeq == 1U);
  CHECK(broker.poll(polled, 42U));
  CHECK(broker.complete(terminalAdmission.commandSeq,
                        result(Outcome::NoOp, ReasonCode::AlreadyInState, state), 43U));
  Command terminalMalformed = terminal;
  terminalMalformed.kind = static_cast<CommandKind>(255U);
  const AdmissionResult malformedTerminal = broker.submit(terminalMalformed, 44U, state);
  CHECK(malformedTerminal.admission == Admission::Rejected && malformedTerminal.commandSeq == 0U);
  CHECK(broker.submit(terminal, 45U, state).admission == Admission::Duplicate);
  CHECK(broker.nextCommandSeq() == 2U);

  const Command active = command(CommandKind::Pause, "shared-active");
  const AdmissionResult activeAdmission = broker.submit(active, 46U, state);
  CHECK(activeAdmission.admission == Admission::Accepted && activeAdmission.commandSeq == 2U);
  CHECK(broker.poll(polled, 47U));
  Command activeMalformed = active;
  activeMalformed.sessionIndex = static_cast<std::uint8_t>(CommandBroker::kSessionCapacity);
  const AdmissionResult malformedActive = broker.submit(activeMalformed, 47U, state);
  CHECK(malformedActive.admission == Admission::Rejected && malformedActive.commandSeq == 0U);
  CHECK(broker.submit(active, 48U, state).admission == Admission::InFlight);
  CHECK(broker.complete(activeAdmission.commandSeq,
                        result(Outcome::Applied, ReasonCode::None, state), 49U));
  const AdmissionResult fresh = broker.submit(command(CommandKind::Pause, "fresh"), 50U, state);
  CHECK(fresh.admission == Admission::Accepted && fresh.commandSeq == 3U);
}

int main() {
  static_assert(std::is_trivially_copyable<CommandBroker>::value, "fixed broker");
  first_admission_and_replay();
  fingerprint_conflict_and_boot();
  deadline_and_wrap();
  capacity_and_stop_priority();
  stop_fanout_and_sessions();
  matrix_and_fail_closed();
  reset_and_widths();
  terminal_retention_boundaries();
  snapshot_validation_and_authoritative_fallback();
  snapshot_state_vocabulary_and_invalid_command_collisions();
  not_retained_and_generation_paths();
  malformed_admissions_are_capacity_neutral();
}
