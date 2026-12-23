#include "coffeeroast/runtime_snapshot.hpp"

#include <cmath>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

namespace {
int failures = 0;
#define EXPECT_TRUE(value) do { if (!(value)) { std::cerr << __FILE__ << ':' << __LINE__ << " failed: " #value "\n"; ++failures; } } while (false)
#define EXPECT_EQ(actual, expected) do { const auto a=(actual); const auto b=(expected); if (!(a==b)) { std::cerr << __FILE__ << ':' << __LINE__ << " failed equality\n"; ++failures; } } while (false)

coffeeroast::RuntimeSnapshotInput input(const char* boot = "boot-a") {
  coffeeroast::RuntimeSnapshotInput value{};
  std::strncpy(value.bootId.data(), boot, value.bootId.size() - 1U);
  value.temperatureC = 100.0F;
  value.targetC = 120.0F;
  std::strncpy(value.activeRecipeId.data(), "recipe", value.activeRecipeId.size() - 1U);
  value.recipeRevision = 1U;
  return value;
}

void testBasics() {
  coffeeroast::RuntimeSnapshotStore store;
  EXPECT_TRUE(store.resetBootId("boot-a"));
  auto value = input();
  EXPECT_TRUE(store.publish(value));
  coffeeroast::RuntimeSnapshot got{};
  EXPECT_TRUE(store.read(got));
  EXPECT_EQ(std::strcmp(got.bootId.data(), "boot-a"), 0);
  EXPECT_EQ(got.telemetrySeq, 1U);
  EXPECT_EQ(got.stateRevision, 1U);
  value.temperatureC = 101.0F; value.elapsedMs = 42U; value.fanAppliedPercent = 33.0F;
  EXPECT_TRUE(store.publish(value)); EXPECT_TRUE(store.read(got));
  EXPECT_EQ(got.stateRevision, 1U); EXPECT_EQ(got.eventSeq, 1U); EXPECT_EQ(got.telemetrySeq, 2U);
  value.state = coffeeroast::RoastState::Roasting; EXPECT_TRUE(store.publish(value)); EXPECT_TRUE(store.read(got));
  EXPECT_EQ(got.stateRevision, 2U); EXPECT_EQ(got.eventSeq, 2U);
  value.operationLocked = true; EXPECT_TRUE(store.publish(value)); EXPECT_TRUE(store.read(got));
  EXPECT_EQ(got.stateRevision, 2U); EXPECT_EQ(got.eventSeq, 2U);
}

void testValidationAndReset() {
  coffeeroast::RuntimeSnapshotStore store; EXPECT_TRUE(store.resetBootId("boot-a"));
  auto value = input(); value.temperatureC = NAN; EXPECT_TRUE(!store.publish(value));
  value = input(); value.state = static_cast<coffeeroast::RoastState>(99); EXPECT_TRUE(!store.publish(value));
  value = input(); value.bootId[0] = '!'; EXPECT_TRUE(!store.publish(value));
  value = input(); value.telemetrySeq = coffeeroast::kRuntimeCounterMaximum + 1U;
  EXPECT_TRUE(!store.publish(value));
  value = input(); value.activeRecipeId[0] = '\0';
  EXPECT_TRUE(!store.publish(value));
  value = input(); EXPECT_TRUE(store.publish(value));
  EXPECT_TRUE(!store.resetBootId("bad id")); EXPECT_TRUE(store.resetBootId("new"));
  coffeeroast::RuntimeSnapshot got{}; EXPECT_TRUE(store.read(got));
  EXPECT_EQ(std::strcmp(got.bootId.data(), "new"), 0); EXPECT_EQ(got.telemetrySeq, 0U); EXPECT_EQ(got.stateRevision, 0U);
}

void testLeaseBackpressure() {
  coffeeroast::RuntimeSnapshotStore store; EXPECT_TRUE(store.resetBootId("boot"));
  auto value = input("boot"); EXPECT_TRUE(store.publish(value));
  std::vector<coffeeroast::RuntimeSnapshotStore::ReadLease> leases;
  // Pin each successive published slot; all three slots are then leased.
  for (int i = 0; i < 3; ++i) {
    coffeeroast::RuntimeSnapshotStore::ReadLease lease;
    EXPECT_TRUE(store.acquireReadLease(lease));
    leases.push_back(std::move(lease));
    if (i < 2) { value.elapsedMs = static_cast<std::uint32_t>(i + 1); EXPECT_TRUE(store.publish(value)); }
  }
  value.elapsedMs = 3U; EXPECT_TRUE(!store.publish(value));
}

void testConcurrentCoherence() {
  coffeeroast::RuntimeSnapshotStore store; EXPECT_TRUE(store.resetBootId("thread"));
  std::atomic<bool> done{false};
  std::thread writer([&] { auto value=input("thread"); for (std::uint32_t i=1; i<10000U; ++i) { value.elapsedMs=i; value.processElapsedMs=i*2U; value.temperatureC=100.0F + static_cast<float>(i % 200U); if (!store.publish(value)) std::this_thread::yield(); } done.store(true); });
  std::vector<std::thread> readers;
  std::atomic<int> concurrentFailures{0};
  for (int n=0; n<3; ++n) readers.emplace_back([&] {
    coffeeroast::RuntimeSnapshot got{};
    for (int i=0; i<20000; ++i) if (store.read(got) && got.processElapsedMs != got.elapsedMs*2U) ++concurrentFailures;
  });
  writer.join(); for (auto& reader : readers) reader.join();
  failures += concurrentFailures.load();
}
} // namespace

int main() {
  testBasics(); testValidationAndReset(); testLeaseBackpressure(); testConcurrentCoherence();
  if (failures != 0) std::cerr << failures << " failures\n";
  return failures == 0 ? 0 : 1;
}
