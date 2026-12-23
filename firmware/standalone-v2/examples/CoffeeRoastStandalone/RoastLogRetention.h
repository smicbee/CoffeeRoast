#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace coffeeroast::roastlog {

constexpr std::size_t kMaximumStoredLogs = 20U;
constexpr std::size_t kMetadataSize = 20U + kMaximumStoredLogs * 16U;

struct OrderingEntry {
  std::uint64_t runId{0U};
  std::uint64_t order{0U};
};

struct OrderingMetadata {
  std::uint64_t nextOrder{0U};
  std::array<OrderingEntry, kMaximumStoredLogs> entries{};
  std::size_t count{0U};
};

// The metadata is deliberately a fixed-size, versioned, little-endian record.
bool encodeOrderingMetadata(const OrderingMetadata& metadata,
                            std::array<std::uint8_t, kMetadataSize>& bytes);
bool decodeOrderingMetadata(const std::uint8_t* bytes, std::size_t size,
                            OrderingMetadata& metadata);

bool addOrderingEntry(OrderingMetadata& metadata, std::uint64_t runId,
                      std::uint64_t& assignedOrder);
bool findOrdering(const OrderingMetadata& metadata, std::uint64_t runId,
                  std::uint64_t& order);
bool removeOrderingEntry(OrderingMetadata& metadata, std::uint64_t runId);

// Shared boot/failure reconciliation. Caller must hold filesystem ownership.
// Only missing journals lose their metadata; never rewind the ordinal counter.
template <typename Exists>
bool reconcileOrdering(OrderingMetadata& metadata, Exists exists) {
  bool changed = false;
  for (std::size_t i = 0; i < metadata.count;) {
    if (exists(metadata.entries[i].runId)) { ++i; continue; }
    removeOrderingEntry(metadata, metadata.entries[i].runId);
    changed = true;
  }
  return changed;
}

// Returns the index of the oldest file, or count when deletion is unsafe.
// Unknown historical order is never converted into an arbitrary order.
std::size_t oldestKnownIndex(const std::uint64_t* runIds, std::size_t count,
                             const OrderingMetadata& metadata);

}  // namespace coffeeroast::roastlog
