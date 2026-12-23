#include "coffeeroast/runtime_snapshot.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace coffeeroast {
namespace {
constexpr bool validState(RoastState value) {
  return value >= RoastState::Idle && value <= RoastState::Fault;
}
constexpr bool validFault(FaultCode value) {
  return value >= FaultCode::None && value <= FaultCode::AdapterFailure;
}
bool validPercent(float value) { return std::isfinite(value) && value >= 0.0F && value <= 100.0F; }
bool validTemperature(float value) { return std::isfinite(value) && value >= -40.0F && value <= 350.0F; }

bool sameSemantic(const RuntimeSnapshot& a, const RuntimeSnapshot& b) {
  return a.state == b.state && a.fault == b.fault &&
         a.activeRecipeId == b.activeRecipeId && a.recipeRevision == b.recipeRevision &&
         a.adminEnabled == b.adminEnabled;
}
} // namespace

RuntimeSnapshotStore::RuntimeSnapshotStore() {
  for (auto& ownership : ownership_) ownership.store(0U, std::memory_order_relaxed);
}

bool RuntimeSnapshotStore::validIdentifier(const char* value) {
  if (value == nullptr || value[0] == '\0') return false;
  std::size_t length = 0U;
  for (; length < kRuntimeIdentifierCapacity; ++length) {
    const unsigned char c = static_cast<unsigned char>(value[length]);
    if (c == '\0') return length > 0U;
    const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    const bool digit = c >= '0' && c <= '9';
    if (!alpha && !digit && c != '-' && c != '_') return false;
  }
  return false;
}

bool RuntimeSnapshotStore::valid(const RuntimeSnapshotInput& value) {
  if (!validIdentifier(value.bootId.data())) return false;
  if (value.stateRevision > kRuntimeCounterMaximum || value.eventSeq > kRuntimeCounterMaximum ||
      value.telemetrySeq > kRuntimeCounterMaximum) return false;
  if (!validState(value.state) || !validFault(value.fault) ||
      !validTemperature(value.temperatureC) || !validTemperature(value.targetC) ||
      !validPercent(value.heaterDemandPercent) || !validPercent(value.heaterAppliedPercent) ||
      !validPercent(value.fanDemandPercent) || !validPercent(value.fanAppliedPercent)) return false;
  if (!validIdentifier(value.activeRecipeId.data())) {
    // Empty recipe identity is valid only when there is no recipe revision.
    if (value.activeRecipeId[0] != '\0' || value.recipeRevision != 0U) return false;
  } else if (value.recipeRevision == 0U) {
    return false;
  }
  return true;
}

bool RuntimeSnapshotStore::claimSlot(std::size_t& slot) {
  const std::size_t active = published_.load(std::memory_order_acquire);
  for (std::size_t index = 0U; index < kSlotCount; ++index) {
    if (index == active) continue;
    std::uint32_t expected = 0U;
    if (ownership_[index].compare_exchange_strong(expected, kWriterBit,
                                                    std::memory_order_acquire,
                                                    std::memory_order_relaxed)) {
      // A reader may have pinned this slot between the active read and CAS;
      // CAS only succeeds from zero, so ownership is now exclusive.
      slot = index;
      return true;
    }
  }
  return false;
}

bool RuntimeSnapshotStore::resetBootId(const char* bootId) {
  if (!validIdentifier(bootId)) return false;
  // Claim before changing the authoritative writer state.  A reset is a
  // publication too, so it must be failure-atomic when all slots are leased.
  std::size_t slot = 0U;
  if (!claimSlot(slot)) return false;
  RuntimeSnapshot next{};
  std::strncpy(next.bootId.data(), bootId, next.bootId.size() - 1U);
  slots_[slot] = next;
  current_ = next;
  initialized_ = true;
  published_.store(static_cast<std::uint32_t>(slot), std::memory_order_release);
  ownership_[slot].store(0U, std::memory_order_release);
  return true;
}

bool RuntimeSnapshotStore::publish(const RuntimeSnapshotInput& candidate) {
  if (!initialized_ || !valid(candidate) ||
      std::strcmp(candidate.bootId.data(), current_.bootId.data()) != 0) return false;
  if (current_.stateRevision == kRuntimeCounterMaximum ||
      current_.eventSeq == kRuntimeCounterMaximum || current_.telemetrySeq == kRuntimeCounterMaximum) return false;
  RuntimeSnapshot next = candidate;
  next.stateRevision = current_.stateRevision +
      (sameSemantic(next, current_) ? 0U : 1U);
  next.eventSeq = current_.eventSeq +
      (sameSemantic(next, current_) ? 0U : 1U);
  next.telemetrySeq = current_.telemetrySeq + 1U;
  next.bootId = current_.bootId;
  std::size_t slot = 0U;
  if (!claimSlot(slot)) return false;
  slots_[slot] = next;
  published_.store(static_cast<std::uint32_t>(slot), std::memory_order_release);
  ownership_[slot].store(0U, std::memory_order_release);
  current_ = next;
  return true;
}

bool RuntimeSnapshotStore::acquireReadLease(ReadLease& lease) const {
  lease = ReadLease{};
  for (std::size_t attempt = 0U; attempt < 8U; ++attempt) {
    const std::size_t slot = published_.load(std::memory_order_acquire);
    std::uint32_t owners = ownership_[slot].load(std::memory_order_relaxed);
    while ((owners & kWriterBit) == 0U && (owners & ~kWriterBit) != 0x7FFFFFFFU) {
      if (ownership_[slot].compare_exchange_weak(owners, owners + 1U,
                                                   std::memory_order_acquire,
                                                   std::memory_order_relaxed)) {
        if (published_.load(std::memory_order_acquire) == slot) {
          lease.store_ = const_cast<RuntimeSnapshotStore*>(this);
          lease.slot_ = slot;
          lease.snapshot_ = &slots_[slot];
          return true;
        }
        ownership_[slot].fetch_sub(1U, std::memory_order_release);
        break;
      }
    }
  }
  return false;
}

bool RuntimeSnapshotStore::read(RuntimeSnapshot& destination) const {
  ReadLease lease;
  if (!acquireReadLease(lease)) return false;
  destination = lease.get();
  return true;
}

void RuntimeSnapshotStore::releaseReader(std::size_t slot) const {
  ownership_[slot].fetch_sub(1U, std::memory_order_release);
}

RuntimeSnapshotStore::ReadLease::ReadLease(ReadLease&& other) noexcept
    : store_(other.store_), slot_(other.slot_), snapshot_(other.snapshot_) {
  other.store_ = nullptr; other.snapshot_ = nullptr;
}
RuntimeSnapshotStore::ReadLease& RuntimeSnapshotStore::ReadLease::operator=(ReadLease&& other) noexcept {
  if (this != &other) {
    if (store_ != nullptr) store_->releaseReader(slot_);
    store_ = other.store_; slot_ = other.slot_; snapshot_ = other.snapshot_;
    other.store_ = nullptr; other.snapshot_ = nullptr;
  }
  return *this;
}
RuntimeSnapshotStore::ReadLease::~ReadLease() {
  if (store_ != nullptr) store_->releaseReader(slot_);
}

} // namespace coffeeroast
