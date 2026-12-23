"""Issue #3 (2.2 forget, 2.4 batch mass): production functions with stubbed state."""
import pathlib
import re
import subprocess
import tempfile

sketch = (pathlib.Path(__file__).resolve().parents[1] /
          "examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino").read_text()


def function(signature):
    start = sketch.index("\n" + signature + " {") + 1
    return sketch[start:sketch.index("\n}\n", start) + 3]


forget = function("bool wifiForgetAllowed()")
restore = function("void restoreBatchMass()")
assert "xQueueOverwrite(batchMassPersistenceQueue, &selectedBatchMassG)" in sketch
assert "if (recipeStorageReady) restoreBatchMass();" in sketch
program = """#include <cassert>
#include <cstdint>
#include <initializer_list>
bool recoveryApActive, recoveryApAutomatic, recoveryWifiTransitionPending, quiet, normal;
bool recoveryQuiescent() { return quiet; }
bool wifiOperationAllowed() { return normal; }
std::uint16_t selectedBatchMassG = 100, stored = 0, published = 0;
const char* kBatchMassPreferenceKey = "batch_mass";
struct { std::uint16_t getUShort(const char*, std::uint16_t) { return stored; } } preferences;
namespace coffeeroast {
bool validBatchMassG(unsigned g) { return g >= 90 && g <= 150; }
float scaledBatchFanPercent(int, std::uint16_t) { return 0; }
}
struct { int fan; } storedCalibration;
struct { void updateBatchMass(std::uint16_t g, float) { published = g; } } networkApi;
""" + forget + restore + """
int main() {
  normal = true; assert(wifiForgetAllowed());                 // no AP
  normal = false; recoveryApActive = true; recoveryApAutomatic = true; quiet = true;
  assert(wifiForgetAllowed());                                // automatic AP, idle
  quiet = false; assert(!wifiForgetAllowed());                // never while busy or roasting
  quiet = true; recoveryApAutomatic = false; assert(!wifiForgetAllowed());  // manual AP
  for (std::uint16_t bad : {0, 89, 151, 65535}) {
    stored = bad; restoreBatchMass(); assert(selectedBatchMassG == 100 && published == 0);
  }
  stored = 130; restoreBatchMass(); assert(selectedBatchMassG == 130 && published == 130);
}
"""
with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory) / "state.cpp"
    path.write_text(program)
    subprocess.run(["c++", "-std=c++17", str(path), "-o", directory + "/state"], check=True)
    subprocess.run([directory + "/state"], check=True)
print("PASS wifi.forget gate and batch mass restore")
