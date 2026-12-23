#include "../examples/CoffeeRoastStandalone/RoastLogRetention.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using coffeeroast::roastlog::OrderingMetadata;
using coffeeroast::roastlog::addOrderingEntry;
using coffeeroast::roastlog::decodeOrderingMetadata;
using coffeeroast::roastlog::encodeOrderingMetadata;
using coffeeroast::roastlog::kMaximumStoredLogs;
using coffeeroast::roastlog::kMetadataSize;
using coffeeroast::roastlog::oldestKnownIndex;
using coffeeroast::roastlog::removeOrderingEntry;

[[noreturn]] void fail(const char* message) {
  std::fprintf(stderr, "roast-log-retention: %s\n", message);
  std::exit(1);
}

void require(bool value, const char* message) { if (!value) fail(message); }

void testNonmonotonicIds() {
  OrderingMetadata metadata{};
  std::uint64_t order = 0U;
  require(addOrderingEntry(metadata, 0xF000U, order) && order == 1U, "first order");
  require(addOrderingEntry(metadata, 0x10U, order) && order == 2U, "second order");
  require(addOrderingEntry(metadata, 0x8000U, order) && order == 3U, "third order");
  const std::uint64_t ids[] = {0x8000U, 0xF000U, 0x10U};
  require(oldestKnownIndex(ids, 3U, metadata) == 1U, "oldest is chronological, not run-id sorted");
}

void testRebootAndTornMetadata() {
  OrderingMetadata input{};
  std::uint64_t order = 0U;
  for (std::uint64_t id : {91U, 7U, 4000000U}) require(addOrderingEntry(input, id, order), "add reboot entry");
  std::array<std::uint8_t, kMetadataSize> encoded{};
  require(encodeOrderingMetadata(input, encoded), "encode metadata");
  OrderingMetadata rebooted{};
  require(decodeOrderingMetadata(encoded.data(), encoded.size(), rebooted), "decode after reboot");
  const std::uint64_t ids[] = {4000000U, 91U, 7U};
  require(oldestKnownIndex(ids, 3U, rebooted) == 1U, "reconstructed order");
  for (std::size_t i = 0U; i < encoded.size(); ++i) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      auto torn = encoded;
      torn[i] ^= static_cast<std::uint8_t>(1U << bit);
      OrderingMetadata rejected{};
      require(!decodeOrderingMetadata(torn.data(), torn.size(), rejected), "CRC rejects every bit corruption");
    }
    require(!decodeOrderingMetadata(encoded.data(), i, rebooted), "every truncation rejected");
  }
}

void testFullStoreNewestPreserved() {
  OrderingMetadata metadata{};
  std::uint64_t order = 0U;
  std::array<std::uint64_t, kMaximumStoredLogs> ids{};
  for (std::size_t i = 0U; i < ids.size(); ++i) {
    ids[i] = (i == 0U) ? 0xFFFFFFFFFFFFFFF0ULL : static_cast<std::uint64_t>(i * 13U + 2U);
    require(addOrderingEntry(metadata, ids[i], order), "fill full store");
  }
  require(oldestKnownIndex(ids.data(), ids.size(), metadata) == 0U, "full store removes oldest");
  require(metadata.entries[kMaximumStoredLogs - 1U].runId == ids[kMaximumStoredLogs - 1U], "newest remains newest");
  require(removeOrderingEntry(metadata, ids[0]), "remove retired log ordinal");
  require(addOrderingEntry(metadata, 0xABCDEFU, order) && order == 21U, "ordinal counter remains monotonic");
  const std::uint64_t unknown[] = {ids[1], ids[2], 1234567890123ULL};
  require(oldestKnownIndex(unknown, 3U, metadata) == 3U, "unknown order refuses deletion");
  std::array<std::uint64_t, 129U> overflow{};
  require(oldestKnownIndex(overflow.data(), overflow.size(), metadata) == overflow.size(), "129 files refuse deletion");
}

void testMissingJournalRecovery() {
  OrderingMetadata metadata{};
  std::uint64_t ordinal = 0;
  // Fail journal creation repeatedly after durable reservation. Capacity must
  // recover on each boot; ordinals must not be reused.
  for (std::uint64_t i = 1; i <= 45; ++i) {
    require(addOrderingEntry(metadata, i, ordinal) && ordinal == i, "reserve failed start");
    std::array<std::uint8_t, kMetadataSize> disk{};
    require(encodeOrderingMetadata(metadata, disk), "persist reservation");
    require(decodeOrderingMetadata(disk.data(), disk.size(), metadata), "boot after failed start");
    require(coffeeroast::roastlog::reconcileOrdering(metadata, [](std::uint64_t) { return false; }), "prune orphan");
    require(metadata.count == 0 && metadata.nextOrder == i, "capacity recovered without counter reset");
  }
  require(addOrderingEntry(metadata, 100, ordinal), "older journal");
  require(addOrderingEntry(metadata, 200, ordinal), "newer journal");
  // Reset after removing older journal, before saving metadata.
  require(coffeeroast::roastlog::reconcileOrdering(metadata, [](std::uint64_t id) { return id == 200; }), "recover deletion");
  require(metadata.count == 1 && metadata.entries[0].runId == 200 && metadata.nextOrder == 47, "newest retained");
  require(!coffeeroast::roastlog::reconcileOrdering(metadata, [](std::uint64_t) { return true; }), "idempotent recovery");
}

int main() {
  testMissingJournalRecovery();
  testNonmonotonicIds();
  testRebootAndTornMetadata();
  testFullStoreNewestPreserved();
  std::puts("durable roast-log retention: OK");
  return 0;
}
