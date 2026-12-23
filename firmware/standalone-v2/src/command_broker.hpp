#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace coffeeroast {

constexpr std::size_t kRequestIdCapacity = 97U;
constexpr std::size_t kClientIdCapacity = 65U;
constexpr std::size_t kSessionIdCapacity = 65U;
constexpr std::size_t kBootIdCapacity = 65U;
constexpr std::size_t kRecipeIdCapacity = 65U;
constexpr std::uint64_t kMaxProtocolInteger = 9007199254740991ULL;
constexpr std::uint32_t kCommandDeadlineMs = 5000U;
constexpr std::uint32_t kTerminalRetentionMs = 120000U;

enum class CommandKind : std::uint8_t { Start, Pause, Resume, Stop, Acknowledge };
enum class ExpectedRevision : std::uint8_t { Null, Value };
enum class Lifecycle : std::uint8_t { Empty, Received, Queued, InFlight, Terminal };
enum class Admission : std::uint8_t { Accepted, InFlight, Duplicate, Rejected };
enum class RetryDisposition : std::uint8_t { Retained, NotRetained };
enum class Outcome : std::uint8_t { Applied, NoOp, Stale, Rejected, Conflict, Busy };
enum class ReasonCode : std::uint8_t {
  None,
  AlreadyInState,
  StateRevisionMismatch,
  InvalidState,
  Unsafe,
  OperationLocked,
  ProtocolError,
  RequestIdReused,
  QueueFull
};
enum class SnapshotState : std::uint8_t {
  Idle,
  Ready,
  Preheat,
  Roasting,
  Paused,
  Interrupted,
  Cooling,
  Completed,
  Fault,
  Unknown = 0xffU
};

template <std::size_t N>
using Identifier = std::array<char, N>;

struct SnapshotCore {
  SnapshotState state{SnapshotState::Unknown};
  bool heaterOn{false};
  std::uint8_t fanPwm{0U};
  float temperatureC{0.0F};
  float setpointC{0.0F};
  bool failsafeLatched{false};
  std::uint64_t stateRevision{0U};
  std::uint64_t eventSeq{0U};
  std::uint64_t telemetrySeq{0U};
  bool recipePresent{false};
  Identifier<kRecipeIdCapacity> recipeId{};
  std::uint64_t recipeRevision{0U};
};

struct TypedFingerprint {
  Identifier<kBootIdCapacity> bootId{};
  CommandKind kind{CommandKind::Stop};
  ExpectedRevision expectedStateRevision{ExpectedRevision::Null};
  std::uint64_t stateRevision{0U};
  std::uint64_t recipeRevision{0U};
  Identifier<kRecipeIdCapacity> recipeId{};
};

struct Command {
  Identifier<kRequestIdCapacity> requestId{};
  Identifier<kClientIdCapacity> clientId{};
  Identifier<kSessionIdCapacity> sessionId{};
  Identifier<kBootIdCapacity> bootId{};
  Identifier<kRecipeIdCapacity> recipeId{};
  std::uint8_t sessionIndex{0U};
  CommandKind kind{CommandKind::Stop};
  ExpectedRevision expectedStateRevision{ExpectedRevision::Null};
  std::uint64_t stateRevision{0U};
  std::uint64_t recipeRevision{0U};
  std::uint64_t commandSeq{0U};
};

struct TerminalResult {
  Outcome outcome{Outcome::Rejected};
  bool changed{false};
  ReasonCode reason{ReasonCode::None};
  RetryDisposition disposition{RetryDisposition::Retained};
  SnapshotCore snapshot{};
};

struct AdmissionResult {
  Admission admission{Admission::Rejected};
  RetryDisposition retryDisposition{RetryDisposition::Retained};
  Outcome outcome{Outcome::Rejected};
  ReasonCode reason{ReasonCode::None};
  Lifecycle lifecycle{Lifecycle::Empty};
  std::uint64_t commandSeq{0U};
  bool changed{false};
  bool terminalResultIncluded{false};
  TerminalResult terminalResult{};
};

template <std::size_t N>
void copyIdentifier(Identifier<N>& destination, const char* source) {
  destination.fill('\0');
  if (source == nullptr) {
    return;
  }
  std::size_t index = 0U;
  while (index + 1U < N && source[index] != '\0') {
    destination[index] = source[index];
    ++index;
  }
}

TypedFingerprint typedFingerprint(const Command&);

class CommandBroker {
 public:
  static constexpr std::size_t kRecordCapacity = 32U;
  static constexpr std::size_t kNormalQueueCapacity = 16U;
  static constexpr std::size_t kSessionCapacity = 6U;

  CommandBroker() = default;

  void clear(const Identifier<kBootIdCapacity>& newBootId = Identifier<kBootIdCapacity>{},
             std::uint32_t epoch = 0U, std::uint64_t nextSequence = 1U);
  void reset(const Identifier<kBootIdCapacity>& newBootId = Identifier<kBootIdCapacity>{},
             std::uint32_t epoch = 0U, std::uint64_t nextSequence = 1U) {
    clear(newBootId, epoch, nextSequence);
  }
  AdmissionResult submit(const Command&, std::uint32_t nowMs,
                         const SnapshotCore& snapshot = SnapshotCore{});
  bool poll(Command&, std::uint32_t nowMs);
  void expire(std::uint32_t nowMs, const SnapshotCore& authoritativeSnapshot);
  void tick(std::uint32_t nowMs, const SnapshotCore& authoritativeSnapshot) {
    expire(nowMs, authoritativeSnapshot);
  }
  bool complete(std::uint64_t, const TerminalResult&, std::uint32_t nowMs);
  bool complete(std::uint64_t, const TerminalResult&, std::uint32_t nowMs,
                const SnapshotCore& currentSnapshot);
  bool complete(std::uint64_t, Outcome, bool changed, std::uint32_t nowMs);
  bool complete(std::uint64_t, Outcome, bool changed, std::uint32_t nowMs,
                const SnapshotCore& currentSnapshot);
  std::uint64_t nextCommandSeq() const { return nextSeq_; }
  const Identifier<kBootIdCapacity>& activeBootId() const { return bootId_; }
  std::uint32_t bootEpoch() const { return bootEpoch_; }
  std::size_t recordCount() const;
  std::size_t pendingQueueCount() const { return queueSize_; }
  std::size_t pendingStopCount() const;
  Lifecycle lifecycle(std::uint64_t) const;

 private:
  struct Record {
    Command command{};
    TerminalResult result{};
    Lifecycle lifecycle{Lifecycle::Empty};
    bool isStop{false};
    std::uint64_t seq{0U};
    std::uint32_t receivedAt{0U};
    std::uint32_t terminalAt{0U};
  };

  std::array<Record, kRecordCapacity> records_{};
  std::array<std::uint8_t, kNormalQueueCapacity> queue_{};
  std::size_t queueHead_{0U};
  std::size_t queueSize_{0U};
  std::uint64_t nextSeq_{1U};
  Identifier<kBootIdCapacity> bootId_{};
  std::uint32_t bootEpoch_{0U};
  bool stopLatched_{false};
  bool stopExecuting_{false};

  static bool validRequestIdentifier(const Identifier<kRequestIdCapacity>&);
  static bool validIdentifier(const Identifier<kBootIdCapacity>&);
  static bool sameFingerprint(const Command&, const Command&);
  static bool sameRequestId(const Command&, const Command&);
  static bool elapsed(std::uint32_t now, std::uint32_t then, std::uint32_t amount);
  static bool validSnapshot(const SnapshotCore&);
  static SnapshotCore safeSnapshot(const SnapshotCore&);
  static bool validTerminal(const TerminalResult&);
  static TerminalResult matrixResult(Outcome, ReasonCode, const SnapshotCore&,
                                     RetryDisposition disposition = RetryDisposition::Retained);
  bool validInput(const Command&) const;
  bool allocateSequence(std::uint64_t& sequence);
  int findExact(const Command&) const;
  int findSameRequest(const Command&) const;
  int reserve(const Command&, std::uint64_t, bool, std::uint32_t);
  AdmissionResult replay(const Record&, Admission) const;
  AdmissionResult terminalize(int, const TerminalResult&, std::uint32_t, Admission);
  AdmissionResult immediate(Outcome, ReasonCode, const SnapshotCore&, std::uint64_t,
                            RetryDisposition) const;
  bool enqueueNormal(std::uint8_t);
  void compactQueue();
};

static_assert(std::is_trivially_copyable<Command>::value, "Command must be fixed storage");
static_assert(std::is_trivially_copyable<SnapshotCore>::value,
              "SnapshotCore must be fixed storage");
static_assert(std::is_trivially_copyable<TerminalResult>::value,
              "TerminalResult must be fixed storage");
static_assert(std::is_trivially_copyable<CommandBroker>::value,
              "CommandBroker must be fixed storage");

}  // namespace coffeeroast
