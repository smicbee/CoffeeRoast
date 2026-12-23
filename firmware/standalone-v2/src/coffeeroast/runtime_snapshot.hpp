#pragma once

#include "coffeeroast/core.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace coffeeroast {

// This is deliberately the same bounded, printable identifier shape used by
// control identifiers. A snapshot has no ownership of a recipe or other store.
constexpr std::size_t kRuntimeIdentifierCapacity = 65U;
constexpr std::uint64_t kRuntimeCounterMaximum = 9'007'199'254'740'991ULL; // 2^53-1

struct RuntimeSnapshot {
  std::array<char, kRuntimeIdentifierCapacity> bootId{};
  std::uint64_t stateRevision{0U};
  std::uint64_t eventSeq{0U};
  std::uint64_t telemetrySeq{0U};
  std::uint32_t deviceTimeMs{0U};
  RoastState state{RoastState::Idle};
  FaultCode fault{FaultCode::None};
  float temperatureC{0.0F};
  float targetC{0.0F};
  float heaterDemandPercent{0.0F};
  float heaterAppliedPercent{0.0F};
  bool heaterOn{false};
  float fanDemandPercent{0.0F};
  float fanAppliedPercent{0.0F};
  std::uint32_t elapsedMs{0U};
  std::uint32_t processElapsedMs{0U};
  std::array<char, kRuntimeIdentifierCapacity> activeRecipeId{};
  std::uint32_t recipeRevision{0U};
  bool adminEnabled{false};
  bool operationLocked{false};
};

// Input is fixed-size and caller-owned. The one loop/main-task writer is the
// sole caller of publish/resetBootId; arbitrary readers may call read(). No
// heap, mutex, Arduino, or RTOS primitive is used by this component.
using RuntimeSnapshotInput = RuntimeSnapshot;

class RuntimeSnapshotStore {
 public:
  class ReadLease {
   public:
    ReadLease() = default;
    ReadLease(const ReadLease&) = delete;
    ReadLease& operator=(const ReadLease&) = delete;
    ReadLease(ReadLease&& other) noexcept;
    ReadLease& operator=(ReadLease&& other) noexcept;
    ~ReadLease();
    const RuntimeSnapshot& get() const { return *snapshot_; }
    explicit operator bool() const { return snapshot_ != nullptr; }

   private:
    friend class RuntimeSnapshotStore;
    RuntimeSnapshotStore* store_{nullptr};
    std::size_t slot_{0U};
    const RuntimeSnapshot* snapshot_{nullptr};
  };

  RuntimeSnapshotStore();
  bool resetBootId(const char* bootId);
  bool publish(const RuntimeSnapshotInput& candidate);
  bool read(RuntimeSnapshot& destination) const;
  bool acquireReadLease(ReadLease& lease) const;

  // Test/diagnostic hook: acquireReadLease intentionally keeps a slot pinned,
  // allowing the bounded writer-failure behavior to be exercised.
  static bool validIdentifier(const char* value);
  static bool valid(const RuntimeSnapshotInput& value);

 private:
  static constexpr std::size_t kSlotCount = 3U;
  static constexpr std::uint32_t kWriterBit = 0x80000000U;
  bool claimSlot(std::size_t& slot);
  void releaseReader(std::size_t slot) const;
  std::array<RuntimeSnapshot, kSlotCount> slots_{};
  mutable std::array<std::atomic<std::uint32_t>, kSlotCount> ownership_{};
  std::atomic<std::uint32_t> published_{0U};
  RuntimeSnapshot current_{};
  bool initialized_{false};
};

static_assert(std::is_trivially_copyable<RuntimeSnapshot>::value,
              "RuntimeSnapshot must remain a fixed trivially-copyable payload");

} // namespace coffeeroast
