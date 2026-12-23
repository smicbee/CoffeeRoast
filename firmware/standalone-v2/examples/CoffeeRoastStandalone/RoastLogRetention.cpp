#include "RoastLogRetention.h"

#include <algorithm>

namespace coffeeroast::roastlog {
namespace {
constexpr std::uint32_t kMagic = 0x314F4C52U;  // "RLO1" in little endian.
constexpr std::uint16_t kVersion = 1U;

void put16(std::uint8_t* p, std::uint16_t v) { p[0] = static_cast<std::uint8_t>(v); p[1] = static_cast<std::uint8_t>(v >> 8U); }
void put32(std::uint8_t* p, std::uint32_t v) { for (unsigned i = 0; i < 4U; ++i) p[i] = static_cast<std::uint8_t>(v >> (8U * i)); }
void put64(std::uint8_t* p, std::uint64_t v) { for (unsigned i = 0; i < 8U; ++i) p[i] = static_cast<std::uint8_t>(v >> (8U * i)); }
std::uint16_t get16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8U)); }
std::uint32_t get32(const std::uint8_t* p) { std::uint32_t v = 0U; for (unsigned i = 0; i < 4U; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8U * i); return v; }
std::uint64_t get64(const std::uint8_t* p) { std::uint64_t v = 0U; for (unsigned i = 0; i < 8U; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8U * i); return v; }

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t i = 0U; i < size; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0U; bit < 8U; ++bit) crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
  }
  return ~crc;
}
}  // namespace

bool encodeOrderingMetadata(const OrderingMetadata& metadata, std::array<std::uint8_t, kMetadataSize>& bytes) {
  if (metadata.count > kMaximumStoredLogs || metadata.nextOrder == UINT64_MAX) return false;
  for (std::size_t i = 0U; i < metadata.count; ++i) {
    if (metadata.entries[i].runId == 0U || metadata.entries[i].order == 0U ||
        metadata.entries[i].order > metadata.nextOrder) return false;
    for (std::size_t prior = 0U; prior < i; ++prior) {
      if (metadata.entries[prior].runId == metadata.entries[i].runId ||
          metadata.entries[prior].order == metadata.entries[i].order) return false;
    }
  }
  bytes.fill(0U);
  put32(bytes.data(), kMagic);
  put16(bytes.data() + 4U, kVersion);
  put16(bytes.data() + 6U, static_cast<std::uint16_t>(metadata.count));
  put64(bytes.data() + 8U, metadata.nextOrder);
  for (std::size_t i = 0U; i < metadata.count; ++i) {
    if (metadata.entries[i].runId == 0U || metadata.entries[i].order == 0U) return false;
    put64(bytes.data() + 20U + i * 16U, metadata.entries[i].runId);
    put64(bytes.data() + 28U + i * 16U, metadata.entries[i].order);
  }
  put32(bytes.data() + 16U, crc32(bytes.data(), bytes.size()));
  return true;
}

bool decodeOrderingMetadata(const std::uint8_t* bytes, std::size_t size, OrderingMetadata& metadata) {
  metadata = {};
  if (bytes == nullptr || size != kMetadataSize || get32(bytes) != kMagic ||
      get16(bytes + 4U) != kVersion || get16(bytes + 6U) > kMaximumStoredLogs ||
      get64(bytes + 8U) == UINT64_MAX) return false;
  const std::size_t count = get16(bytes + 6U);
  const std::uint32_t expectedCrc = get32(bytes + 16U);
  std::array<std::uint8_t, kMetadataSize> check{};
  std::copy(bytes, bytes + kMetadataSize, check.begin());
  check[16U] = check[17U] = check[18U] = check[19U] = 0U;
  if (expectedCrc != crc32(check.data(), check.size())) return false;
  metadata.count = count;
  metadata.nextOrder = get64(bytes + 8U);
  for (std::size_t i = 0U; i < count; ++i) {
    metadata.entries[i].runId = get64(bytes + 20U + i * 16U);
    metadata.entries[i].order = get64(bytes + 28U + i * 16U);
    if (metadata.entries[i].runId == 0U || metadata.entries[i].order == 0U ||
        metadata.entries[i].order > metadata.nextOrder) return false;
    for (std::size_t prior = 0U; prior < i; ++prior) {
      if (metadata.entries[prior].runId == metadata.entries[i].runId ||
          metadata.entries[prior].order == metadata.entries[i].order) return false;
    }
  }
  return true;
}

bool addOrderingEntry(OrderingMetadata& metadata, std::uint64_t runId, std::uint64_t& assignedOrder) {
  assignedOrder = 0U;
  if (runId == 0U || metadata.count >= kMaximumStoredLogs || metadata.nextOrder == UINT64_MAX) return false;
  if (findOrdering(metadata, runId, assignedOrder)) return false;
  assignedOrder = ++metadata.nextOrder;
  metadata.entries[metadata.count++] = {runId, assignedOrder};
  return true;
}

bool findOrdering(const OrderingMetadata& metadata, std::uint64_t runId, std::uint64_t& order) {
  for (std::size_t i = 0U; i < metadata.count; ++i) if (metadata.entries[i].runId == runId) { order = metadata.entries[i].order; return true; }
  order = 0U;
  return false;
}

bool removeOrderingEntry(OrderingMetadata& metadata, std::uint64_t runId) {
  for (std::size_t i = 0U; i < metadata.count; ++i) {
    if (metadata.entries[i].runId != runId) continue;
    for (std::size_t j = i + 1U; j < metadata.count; ++j) metadata.entries[j - 1U] = metadata.entries[j];
    metadata.entries[metadata.count - 1U] = {};
    --metadata.count;
    return true;
  }
  return false;
}

std::size_t oldestKnownIndex(const std::uint64_t* runIds, std::size_t count, const OrderingMetadata& metadata) {
  if (runIds == nullptr || count == 0U || count > kMaximumStoredLogs) return count;
  std::size_t oldest = count;
  std::uint64_t oldestOrder = UINT64_MAX;
  for (std::size_t i = 0U; i < count; ++i) {
    std::uint64_t order = 0U;
    if (!findOrdering(metadata, runIds[i], order)) return count;
    if (order < oldestOrder) { oldestOrder = order; oldest = i; }
  }
  return oldest;
}
}  // namespace coffeeroast::roastlog
