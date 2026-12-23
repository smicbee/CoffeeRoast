"""Issue #3 (2.5): /api/v1/device must fit the single-response limit in the worst case.

Compiles the production sendDevice() with longest-case values (setup AP active).
"""
import json
import pathlib
import subprocess
import tempfile

source = (pathlib.Path(__file__).resolve().parents[1] /
          "examples/CoffeeRoastStandalone/LocalNetworkApi.cpp").read_text()
limit = source[source.index("constexpr std::size_t kMaximumReliableSingleResponseBytes"):]
limit = limit[:limit.index("\n") + 1]
start = source.index("template <std::size_t Capacity>\nclass FixedJsonBufferT")
buffer = source[start:source.index("using SmallJsonBuffer", start)]
start = source.index("void LocalNetworkApi::sendDevice()")
method = source[start:source.index("\n}\n", start) + 3]
program = r"""
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
void* heap_caps_malloc(std::size_t n, int) { return std::malloc(n); }
void heap_caps_free(void* p) { std::free(p); }
""" + limit + buffer + r"""
struct Count { unsigned count() const { return 4; } };
struct Name { const char* data() const { return "CoffeeRoast-ffffff"; } };
struct Api { Count pairingClients; bool recoveryApActive = true, recoveryApAutomatic = false,
             otaBootValidationPending = false; Name recoveryApSsid; };
struct Status { bool mounted = false, writeHealthy = false, recoveryOk = false, criticalPending = false; };
struct Store { Status status() const { return {}; } };
struct Config {
  const char* hostname = "coffeeroast-ffffff";
  const char* firmwareVersion = "2.0.0-core999";
  const char* hardwareId = "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8";
  const char* deviceId = "rd-ffffffffffffffff";
  unsigned protocolVersion = 255;
  bool validatedAirflowInterlock = true, prototypeOpenLoopHeating = false,
       localWebControlEnabled = false, autoEnrollmentEnabled = false,
       bootloaderRollbackBuildEnabled = true, fanLimitSupported = false;
  unsigned builtInRecipeCount = 255;
};
struct LocalNetworkApi {
  Config config_; Store roastLogStore_; int lifecycleMux_ = 0; bool webSocketRunning_ = false;
  Api snapshotCopyForHttp() { return {}; }
  void sendJson(int code, const char* body) { std::printf("%d\n%s", code, body); }
  void sendDevice();
};
""" + method + "int main() { LocalNetworkApi api; api.sendDevice(); }\n"
with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory) / "device.cpp"
    path.write_text(program)
    subprocess.run(["c++", "-std=c++17", str(path), "-o", directory + "/device"], check=True)
    output = subprocess.run([directory + "/device"], check=True, capture_output=True, text=True).stdout
status, body = output.split("\n", 1)
assert status == "200", output
document = json.loads(body)
assert document["recoveryAp"] is True and document["builtInRecipeCount"] == 255
print(f"PASS /api/v1/device worst case {len(body)} bytes")
