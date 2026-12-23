#!/usr/bin/env bash
set -euo pipefail

ARDUINO_CLI="${ARDUINO_CLI:-arduino-cli}"
PYTHON="${PYTHON:-python3}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SOURCE="$ROOT/firmware/standalone-v2"
CACHE_ROOT="${XDG_CACHE_HOME:-$HOME/.cache}"
HOST_BUILD="${HOST_BUILD:-$CACHE_ROOT/coffeeroast-standalone-host-build}"
ARDUINO_BUILD="${ARDUINO_BUILD:-$CACHE_ROOT/coffeeroast-standalone-arduino}"
ARDUINO_PROTOTYPE_BUILD="${ARDUINO_PROTOTYPE_BUILD:-$CACHE_ROOT/coffeeroast-standalone-arduino-prototype}"
ARDUINO_ESC_BUILD="${ARDUINO_ESC_BUILD:-$CACHE_ROOT/coffeeroast-standalone-arduino-esc}"
ARDUINO_TMPDIR="${ARDUINO_TMPDIR:-$CACHE_ROOT/coffeeroast-arduino-tmp}"
FQBN='esp32:esp32:esp32s3:CDCOnBoot=cdc,USBMode=hwcdc,FlashMode=qio,FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi'

safe_clean() {
  local path="$1"
  case "$path" in
    /tmp/coffeeroast-*|"$CACHE_ROOT"/coffeeroast-*) ;;
    *) printf 'Refusing to remove unsafe build path: %s\n' "$path" >&2; exit 2 ;;
  esac
  rm -rf -- "$path"
}

command -v "$ARDUINO_CLI" >/dev/null 2>&1 || {
  if [[ "$ARDUINO_CLI" == "arduino-cli" && -x "$HOME/.local/bin/arduino-cli" ]]; then
    ARDUINO_CLI="$HOME/.local/bin/arduino-cli"
  else
    printf 'arduino-cli not found: %s\n' "$ARDUINO_CLI" >&2
    exit 2
  fi
}

PYTHON_BIN="$(command -v "$PYTHON" || true)"
if [[ -z "$PYTHON_BIN" ]]; then
  printf 'python interpreter not found: %s\n' "$PYTHON" >&2
  exit 2
fi
"$PYTHON_BIN" -c 'import cryptography' >/dev/null 2>&1 || {
  printf 'required Python module cryptography is unavailable in: %s\n' "$PYTHON_BIN" >&2
  exit 2
}
NODE_BIN="$(command -v node || true)"
if [[ -z "$NODE_BIN" ]]; then
  printf 'node is required for the device UI integration tests\n' >&2
  exit 2
fi

if [[ -z "${ESP32_NM:-}" ]]; then
  ESP32_NM_CANDIDATES=("$HOME"/.arduino15/packages/esp32/tools/esp-x32/*/bin/xtensa-esp32s3-elf-nm)
  ESP32_NM="${ESP32_NM_CANDIDATES[-1]}"
fi
if [[ ! -x "$ESP32_NM" ]]; then
  printf 'ESP32-S3 nm tool not found: %s\n' "$ESP32_NM" >&2
  exit 2
fi

verify_rollback_hook() {
  local build_path="$1"
  local elf="$build_path/CoffeeRoastStandalone.ino.elf"
  [[ -s "$elf" ]] || {
    printf 'Arduino build did not produce ELF: %s\n' "$elf" >&2
    exit 1
  }
  local symbol_type
  symbol_type="$("$ESP32_NM" -g "$elf" | "$PYTHON_BIN" -c '
import sys
matches = [line.split() for line in sys.stdin if line.split()[-1:] == ["verifyRollbackLater"]]
if len(matches) != 1:
    raise SystemExit(f"expected one verifyRollbackLater symbol, found {len(matches)}")
print(matches[0][-2])
')"
  if [[ "$symbol_type" != "T" ]]; then
    printf 'verifyRollbackLater must be a strong linked symbol, got: %s\n' "$symbol_type" >&2
    exit 1
  fi
}

"$ARDUINO_CLI" core list --format json | "$PYTHON_BIN" -c '
import json, sys
platforms = json.load(sys.stdin).get("platforms", [])
if not any(p.get("id") == "esp32:esp32" and p.get("installed_version") == "3.3.10" for p in platforms):
    raise SystemExit("required Arduino core esp32:esp32@3.3.10 is not installed")
'
"$ARDUINO_CLI" lib list --format json | "$PYTHON_BIN" -c '
import json, sys
libraries = json.load(sys.stdin).get("installed_libraries", [])
if not any(x.get("library", {}).get("name") == "MAX6675 library" and
           x.get("library", {}).get("version") == "1.1.2" for x in libraries):
    raise SystemExit("required MAX6675 library@1.1.2 is not installed")
'

# The USB queue depends on truthful zero-timeout acceptance, including line-state
# races. Pin and patch the reviewed core, or fail before producing an artifact.
ESP32_CORE_DIR="${ESP32_CORE_DIR:-$HOME/.arduino15/packages/esp32/hardware/esp32/3.3.10}"
"$PYTHON_BIN" "$SOURCE/tools/patch_hwcdc_nonblocking.py" "$ESP32_CORE_DIR/cores/esp32/HWCDC.cpp"

mkdir -p -- "$ARDUINO_TMPDIR"
export TMPDIR="$ARDUINO_TMPDIR"

safe_clean "$HOST_BUILD"
safe_clean "$ARDUINO_BUILD"
safe_clean "$ARDUINO_PROTOTYPE_BUILD"
safe_clean "$ARDUINO_ESC_BUILD"
"$PYTHON_BIN" "$SOURCE/tools/generate_builtin_recipes.py" \
  --recipes "$ROOT/CoffeeRoast V2/recipes" \
  --header "$SOURCE/examples/CoffeeRoastStandalone/BuiltInRecipes.h" \
  --catalog "$SOURCE/web/builtin-recipes.json" --check
"$PYTHON_BIN" "$SOURCE/tools/generate_device_web_ui.py" \
  --source "$SOURCE/web/device-ui.html" \
  --catalog "$SOURCE/web/builtin-recipes.json" \
  --output "$SOURCE/examples/CoffeeRoastStandalone/DeviceWebUi.h" --check
"$PYTHON_BIN" "$SOURCE/tools/generate_device_web_ui.py" \
  --source "$SOURCE/web/device-ui.html" \
  --catalog "$SOURCE/web/builtin-recipes.json" \
  --output "$ROOT/android/app/src/main/assets/device-ui.html" --html-only --check
"$PYTHON_BIN" "$SOURCE/tests/test_generate_device_web_ui.py"
"$PYTHON_BIN" "$SOURCE/tests/check_device_web_ui.py" --node "$NODE_BIN"
"$NODE_BIN" --test "$ROOT/CoffeeRoast V2/tests/"*.test.mjs
cmake -S "$SOURCE" -B "$HOST_BUILD" -DCOFFEEROAST_ENABLE_SANITIZERS=ON \
  -DPython3_EXECUTABLE="$PYTHON_BIN"
cmake --build "$HOST_BUILD" --parallel
ctest --test-dir "$HOST_BUILD" --output-on-failure

"$ARDUINO_CLI" compile \
  --warnings all \
  --fqbn "$FQBN" \
  --build-property 'compiler.cpp.extra_flags=-DCOFFEEROAST_LOCAL_WEB_CONTROL=1' \
  --library "$SOURCE" \
  --output-dir "$ARDUINO_BUILD" \
  "$SOURCE/examples/CoffeeRoastStandalone"
[[ -s "$ARDUINO_BUILD/CoffeeRoastStandalone.ino.bin" ]] || {
  printf 'Arduino build did not produce application binary: %s\n' "$ARDUINO_BUILD" >&2
  exit 1
}
verify_rollback_hook "$ARDUINO_BUILD"

"$ARDUINO_CLI" compile \
  --warnings all \
  --fqbn "$FQBN" \
  --build-property 'compiler.cpp.extra_flags=-DCOFFEEROAST_PROTOTYPE_OPEN_LOOP_HEATING=1 -DCOFFEEROAST_LOCAL_WEB_CONTROL=1' \
  --library "$SOURCE" \
  --output-dir "$ARDUINO_PROTOTYPE_BUILD" \
  "$SOURCE/examples/CoffeeRoastStandalone"
[[ -s "$ARDUINO_PROTOTYPE_BUILD/CoffeeRoastStandalone.ino.bin" ]] || {
  printf 'Arduino prototype build did not produce application binary: %s\n' "$ARDUINO_PROTOTYPE_BUILD" >&2
  exit 1
}
verify_rollback_hook "$ARDUINO_PROTOTYPE_BUILD"

"$ARDUINO_CLI" compile \
  --warnings all \
  --fqbn "$FQBN" \
  --build-property 'compiler.cpp.extra_flags=-DCOFFEEROAST_EXPERIMENTAL_ESC=1 -DCOFFEEROAST_LOCAL_WEB_CONTROL=1' \
  --library "$SOURCE" \
  --output-dir "$ARDUINO_ESC_BUILD" \
  "$SOURCE/examples/CoffeeRoastStandalone"
[[ -s "$ARDUINO_ESC_BUILD/CoffeeRoastStandalone.ino.bin" ]] || {
  printf 'Arduino ESC build did not produce application binary: %s\n' "$ARDUINO_ESC_BUILD" >&2
  exit 1
}
verify_rollback_hook "$ARDUINO_ESC_BUILD"
