"""Issue #3 (2.1): recipe changes over USB while the automatic setup AP is on.

Compiles the production gate code with stubbed controller state.
"""
import pathlib
import re
import subprocess
import tempfile

sketch = (pathlib.Path(__file__).resolve().parents[1] /
          "examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino").read_text()


def function(signature):
    start = sketch.index(signature + " {")
    return sketch[start:sketch.index("\n}\n", start) + 3]


start = sketch.index("  const bool builtInImmutable", sketch.index("xQueueReceive(recipeAuthorizationQueue"))
gate = sketch[start:sketch.index("  if (xQueueOverwrite(recipeAuthorizationDecisionQueue", start)]
load = function("bool controllerAllowsRecipeLoad()")
flags = sorted(set(re.findall(r"\b\w+(?:Pending|Active|Queued|Valid)\b", gate + load)) |
               {"recoveryApActive", "recoveryApAutomatic"})
flags = [name for name in flags if not re.search(r"\b" + name + r"\s*\(", gate + load)
         and name != "activeConflict"]
program = """#include <cassert>
#include <cstdint>
namespace coffeeroast { enum class RoastState { Idle, Ready, Completed, Roasting }; }
struct Snapshot { coffeeroast::RoastState state; };
struct { coffeeroast::RoastState state{}; Snapshot snapshot() { return {state}; } } controller;
enum class RecipeMutationAction { Upsert, Activate, Delete };
enum class RecipeStoreResult { Ok, Busy, StorageUnavailable, BuiltInImmutable, ActiveConflict };
%s
bool recipeMutationBusy() { return false; }
bool escDebugIsActive() { return false; }
void setRecipeMutationBusy(bool) {}
bool isBuiltInRecipeId(const char*) { return false; }
int activeRecipe = 0; bool recipeLoaded = false;
struct Id { const char* data() const { return "x"; } };
struct Request { RecipeMutationAction action{RecipeMutationAction::Activate}; bool usbSelfRequest{}; std::uint32_t deadlineMs{10}; Id id; };
struct Decision { RecipeStoreResult result{RecipeStoreResult::Busy}; int previousRecipe{}; bool hadPreviousRecipe{}; };
%s
%s
RecipeStoreResult authorize(bool usb) {
  Request request; request.usbSelfRequest = usb; Decision decision; std::uint32_t nowMs = 0;
  const bool quiescent = controller.state != coffeeroast::RoastState::Roasting;
  const bool activeConflict = false;
%s
  return decision.result;
}
int main() {
  controller.state = coffeeroast::RoastState::Ready;
  assert(authorize(false) == RecipeStoreResult::Ok);       // no AP
  recoveryApActive = true; recoveryApAutomatic = true;
  assert(authorize(true) == RecipeStoreResult::Ok);        // automatic AP, USB
  assert(controllerAllowsRecipeLoad());
  assert(authorize(false) == RecipeStoreResult::Busy);     // automatic AP, radio client
  controller.state = coffeeroast::RoastState::Roasting;
  assert(authorize(true) == RecipeStoreResult::Busy);      // never during a roast
  assert(!controllerAllowsRecipeLoad());
  controller.state = coffeeroast::RoastState::Ready; recoveryApAutomatic = false;
  assert(authorize(true) == RecipeStoreResult::Busy);      // manual recovery AP
  assert(!controllerAllowsRecipeLoad());
}
""" % ("".join(f"bool {name} = false;\n" for name in flags),
       function("bool recoveryApAllowsControl(bool usbSelfRequest)"), load, gate)
with tempfile.TemporaryDirectory() as directory:
    source = pathlib.Path(directory) / "gate.cpp"
    source.write_text(program)
    subprocess.run(["c++", "-std=c++17", str(source), "-o", directory + "/gate"], check=True)
    subprocess.run([directory + "/gate"], check=True)
print("PASS recovery AP recipe gate")
