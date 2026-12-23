#!/usr/bin/env python3
"""Compile and execute the production HTTP scratch lifecycle methods."""
from __future__ import annotations

import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "examples" / "CoffeeRoastStandalone" / "LocalNetworkApi.cpp"
HEADER = ROOT / "examples" / "CoffeeRoastStandalone" / "LocalNetworkApi.h"
CORE_INCLUDE = ROOT / "src"


def extract_method(text: str, signature: str) -> str:
    match = re.search(re.escape(signature) + r"\s*\{", text)
    if match is None:
        raise AssertionError(f"production method not found: {signature}")
    opening = text.find("{", match.start())
    depth = 0
    for index in range(opening, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[opening + 1:index]
    raise AssertionError(f"unterminated production method: {signature}")


def compile_and_run() -> None:
    source = SOURCE.read_text(encoding="utf-8")
    destructor = extract_method(source, "LocalNetworkApi::~LocalNetworkApi()")
    initializer = extract_method(source, "bool LocalNetworkApi::initializeHttpScratch()")
    snapshot_copy = extract_method(source, "LocalNetworkApi::Snapshot& LocalNetworkApi::snapshotCopyForHttp()")
    ensure_task = extract_method(source, "void LocalNetworkApi::ensureHttpTask()")
    service = extract_method(source, "void LocalNetworkApi::service()")
    start = extract_method(source, "void LocalNetworkApi::start()")
    stop = extract_method(source, "void LocalNetworkApi::stop()")
    harness = fr'''#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <new>
#include "coffeeroast/core.hpp"

struct Snapshot {{ std::uint32_t sequence{{0}}; }};
struct portMUX_TYPE {{}};
#define portENTER_CRITICAL(mux) do {{ (void)(mux); }} while (false)
#define portEXIT_CRITICAL(mux) do {{ (void)(mux); }} while (false)
struct StoredRecipeSummary {{ std::array<char, 16> id{{}}; }};
struct RoastLogStore {{ static constexpr std::size_t kExportFrameLimit = 4; }};
constexpr std::size_t kMaximumStoredRecipes = 3;
constexpr unsigned MALLOC_CAP_SPIRAM = 1U;
constexpr unsigned MALLOC_CAP_8BIT = 2U;
using BaseType_t = int;
constexpr int pdPASS = 1;
constexpr int WL_CONNECTED = 3;
constexpr int ARDUINO_RUNNING_CORE = 1;
static std::uint32_t fakeNow = 0;
std::uint32_t millis() {{ return fakeNow; }}
struct WifiStub {{ int state{{0}}; int status() const {{ return state; }} }} WiFi;
static unsigned taskCreations = 0;
int xTaskCreatePinnedToCore(void (*)(void*), const char*, unsigned, void*, unsigned, void** handle, int) {{
  ++taskCreations;
  *handle = &taskCreations;
  return pdPASS;
}}

struct Allocation {{ void* ptr; std::size_t size; unsigned caps; bool live; }};
static constexpr int kAllocationCount = 8;
static Allocation allocationRecords[kAllocationCount]{{}};
static int fail_at = -1;
static int allocation_attempts = 0;
static int successful_allocations = 0;
static int frees = 0;
static bool allocator_error = false;

void* heap_caps_malloc(std::size_t size, unsigned caps) {{
  const int index = allocation_attempts++;
  if (caps != (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) allocator_error = true;
  if (index == fail_at) return nullptr;
  if (successful_allocations >= kAllocationCount) {{ allocator_error = true; return nullptr; }}
  void* ptr = std::malloc(size);
  if (ptr == nullptr) {{ allocator_error = true; return nullptr; }}
  std::memset(ptr, 0xA5, size);  // placement initialization must clear dirty PSRAM.
  allocationRecords[successful_allocations++] = {{ptr, size, caps, true}};
  return ptr;
}}

void heap_caps_free(void* ptr) {{
  if (ptr == nullptr) return;
  for (auto& record : allocationRecords) {{
    if (record.ptr == ptr) {{
      if (!record.live) allocator_error = true;
      record.live = false;
      ++frees;
      std::free(ptr);
      return;
    }}
  }}
  allocator_error = true;
}}

#define private public
class LocalNetworkApi {{
 public:
  ~LocalNetworkApi();
  bool initializeHttpScratch();
  Snapshot& snapshotCopyForHttp();
  void ensureHttpTask();
  void service();
  void start();
  void stop();
  static void httpTaskEntry(void*) {{}}
  void configureRoutes() {{ ++routeCalls; }}
  void sampleTelemetry(std::uint32_t) {{ ++telemetryCalls; }}
  bool recoveryApAvailable() const {{ return recoveryActive; }}
  unsigned routeCalls{{0}};
  unsigned telemetryCalls{{0}};
  bool recoveryActive{{false}};
  void* httpTaskHandle_{{nullptr}};
  bool httpTaskCreateAttempted_{{false}};
  std::uint32_t lastHttpTaskCreateAttemptMs_{{0}};
  bool httpRequested_{{false}};
  bool running_{{false}};
  portMUX_TYPE lifecycleMux_{{}};
 private:
  Snapshot* httpResponseSnapshot_{{nullptr}};
  std::array<StoredRecipeSummary, kMaximumStoredRecipes>* recipeResponseSummaries_{{nullptr}};
  coffeeroast::Recipe* recipeResponse_{{nullptr}};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>* recipeResponseBuffer_{{nullptr}};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity>* recipeUploadBuffer_{{nullptr}};
  std::array<coffeeroast::RoastLogFrame, RoastLogStore::kExportFrameLimit>* logResponseFrames_{{nullptr}};
  std::array<std::uint8_t, RoastLogStore::kExportFrameLimit * coffeeroast::kRoastLogFrameSize>* logResponseBytes_{{nullptr}};
  std::array<char, 4096U>* recipeCurveResponse_{{nullptr}};
  bool httpScratchReady_{{false}};
  Snapshot snapshot_{{}};
  portMUX_TYPE snapshotMux_{{}};
}};
#undef private

LocalNetworkApi::~LocalNetworkApi() {{
{destructor}
}}
bool LocalNetworkApi::initializeHttpScratch() {{
{initializer}
}}
Snapshot& LocalNetworkApi::snapshotCopyForHttp() {{
{snapshot_copy}
}}

void LocalNetworkApi::ensureHttpTask() {{
{ensure_task}
}}
void LocalNetworkApi::service() {{
{service}
}}
void LocalNetworkApi::start() {{
{start}
}}
void LocalNetworkApi::stop() {{
{stop}
}}

static bool blocked_start_paths(LocalNetworkApi& api) {{
  const auto tasksBefore = taskCreations;
  const auto routesBefore = api.routeCalls;
  const auto allocationsBefore = allocation_attempts;
  const auto samplesBefore = api.telemetryCalls;
  for (int station = 0; station < 2; ++station) {{
    for (int recovery = 0; recovery < 2; ++recovery) {{
      WiFi.state = station ? WL_CONNECTED : 0;
      api.recoveryActive = recovery != 0;
      for (unsigned retry = 0; retry < 3; ++retry) {{
        fakeNow += 5000U;
        api.ensureHttpTask();
        api.start();
        api.service();
        if (taskCreations != tasksBefore || api.routeCalls != routesBefore ||
            api.httpTaskHandle_ != nullptr || api.httpRequested_ ||
            api.httpTaskCreateAttempted_ || allocation_attempts != allocationsBefore) {{
          std::fputs("startup escaped scratch failure gate\n", stderr);
          return false;
        }}
      }}
    }}
  }}
  return api.telemetryCalls == samplesBefore + 12U;
}}

static bool all_zero(const void* data, std::size_t size) {{
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < size; ++i) if (bytes[i] != 0U) return false;
  return true;
}}

static int check_initialized(const LocalNetworkApi& api) {{
  if (!api.httpScratchReady_) return 1;
  if (api.httpResponseSnapshot_->sequence != 0U) return 2;
  if (!all_zero(api.recipeResponseSummaries_, sizeof(*api.recipeResponseSummaries_))) return 3;
  if (api.recipeResponse_->schemaVersion != 1U || api.recipeResponse_->revision != 1U ||
      api.recipeResponse_->pointCount != 0U) return 4;
  if (!all_zero(api.recipeResponseBuffer_, sizeof(*api.recipeResponseBuffer_)) ||
      !all_zero(api.recipeUploadBuffer_, sizeof(*api.recipeUploadBuffer_)) ||
      !all_zero(api.logResponseBytes_, sizeof(*api.logResponseBytes_)) ||
      !all_zero(api.recipeCurveResponse_, sizeof(*api.recipeCurveResponse_))) return 5;
  if (api.logResponseFrames_->at(0).temperatureCorrected ||
      api.logResponseFrames_->at(0).sequence != 0U) return 6;
  return 0;
}}

static bool all_null(const LocalNetworkApi& api) {{
  return api.httpResponseSnapshot_ == nullptr && api.recipeResponseSummaries_ == nullptr &&
      api.recipeResponse_ == nullptr && api.recipeResponseBuffer_ == nullptr &&
      api.recipeUploadBuffer_ == nullptr && api.logResponseFrames_ == nullptr &&
      api.logResponseBytes_ == nullptr && api.recipeCurveResponse_ == nullptr &&
      !api.httpScratchReady_;
}}

int main() {{
  for (int failure = 0; failure < kAllocationCount; ++failure) {{
    fail_at = failure; allocation_attempts = 0; successful_allocations = 0; frees = 0; allocator_error = false;
    auto* api = new LocalNetworkApi();
    if (api->initializeHttpScratch()) return 10 + failure;
    if (!all_null(*api)) return 31 + failure;
    if (frees != 7) return 32 + failure;
    if (successful_allocations != 7) return 33 + failure;
    if (allocator_error) return 34 + failure;
    if (!blocked_start_paths(*api)) {{ delete api; return 35 + failure; }}
    delete api;  // failed and never-initialized destruction must both be harmless.
    if (frees != 7 || allocator_error) return 40 + failure;

    // A second object proves retry on that SAME instance after a failed init;
    // a fresh object's first success would not exercise the rollback state.
    fail_at = failure;
    allocation_attempts = 0; successful_allocations = 0; frees = 0; allocator_error = false;
    auto* retry = new LocalNetworkApi();
    if (retry->initializeHttpScratch() || !all_null(*retry) ||
        frees != 7 || successful_allocations != 7 || allocator_error) return 45 + failure;
    for (const auto& record : allocationRecords) if (record.live) return 46 + failure;
    fail_at = -1;
    allocation_attempts = 0; successful_allocations = 0; frees = 0; allocator_error = false;
    if (!retry->initializeHttpScratch()) return 50 + failure;
    if (check_initialized(*retry) != 0 || allocator_error) return 60 + failure;
    const int attempts_after_success = allocation_attempts;
    if (!retry->initializeHttpScratch() || allocation_attempts != attempts_after_success) return 70 + failure;
    retry->snapshot_.sequence = 42U;
    Snapshot& copy = retry->snapshotCopyForHttp();
    if (&copy != retry->httpResponseSnapshot_ || copy.sequence != 42U) return 80 + failure;
    retry->snapshot_.sequence = 7U;
    if (copy.sequence != 42U) return 90 + failure;
    // Successful allocation still admits STA and recovery-AP service.
    const auto tasksBefore = taskCreations;
    WiFi.state = WL_CONNECTED; retry->recoveryActive = false;
    retry->service();
    if (taskCreations != tasksBefore + 1U || !retry->httpRequested_) return 101 + failure;
    retry->stop();
    WiFi.state = 0; retry->recoveryActive = true;
    retry->service();
    if (taskCreations != tasksBefore + 1U || !retry->httpRequested_) return 102 + failure;
    retry->recoveryActive = false;
    retry->service();
    if (retry->httpRequested_) return 103 + failure;
    delete retry;
    if (frees != successful_allocations || allocator_error) return 100 + failure;
  }}

  // Destruction without initialization is explicitly covered separately.
  auto* untouched = new LocalNetworkApi();
  delete untouched;
  return (frees == successful_allocations && !allocator_error) ? 0 : 110;
}}
'''
    with tempfile.TemporaryDirectory(prefix="http-scratch-") as directory:
        cpp = Path(directory) / "scratch_test.cpp"
        binary = Path(directory) / "scratch_test"
        cpp.write_text(harness, encoding="utf-8")
        result = subprocess.run(
            ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
             "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-I", str(CORE_INCLUDE), str(cpp), "-o", str(binary)],
            text=True, capture_output=True, check=False,
        )
        if result.returncode:
            raise AssertionError(f"lifecycle harness compilation failed:\n{result.stderr}")
        run = subprocess.run([str(binary)], text=True, capture_output=True, check=False)
        if run.returncode:
            raise AssertionError(f"lifecycle harness failed with {run.returncode}: {run.stderr}")


def main() -> int:
    header = HEADER.read_text(encoding="utf-8")
    source = SOURCE.read_text(encoding="utf-8")
    for name in ("httpResponseSnapshot_", "recipeResponseSummaries_", "recipeResponse_"):
        if not re.search(rf"\*\s*{re.escape(name)}\s*\{{nullptr\}}", header):
            raise AssertionError(f"{name} must be an HTTP scratch pointer in the production header")
    for declaration in (
        r"Snapshot\s+httpResponseSnapshot_\s*\{\}",
        r"std::array<StoredRecipeSummary,\s*kMaximumStoredRecipes>\s+recipeResponseSummaries_\s*\{\}",
        r"coffeeroast::Recipe\s+recipeResponse_\s*\{\}",
    ):
        if re.search(declaration, header):
            raise AssertionError("HTTP-only scratch remains in internal BSS")
    initializer = extract_method(source, "bool LocalNetworkApi::initializeHttpScratch()")
    if initializer.count("allocate(sizeof") != 8:
        raise AssertionError("initializer must have exactly eight PSRAM allocations")
    compile_and_run()
    print("HTTP scratch lifecycle test passed: caps, dirty placement, 8 fail points, same-instance retry, idempotence, snapshot copy, teardown, STA/AP fail-closed startup and normal admission")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
