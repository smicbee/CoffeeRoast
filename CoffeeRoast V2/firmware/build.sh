#!/usr/bin/env bash
# Builds the heated RevA.2/RevD image ("prototype-open-loop", local web control) from
# this checkout. Output stays in $OUTPUT; publishing is a separate, signed step.
set -euo pipefail

ARDUINO_CLI="${ARDUINO_CLI:-arduino-cli}"
PYTHON="${PYTHON:-python3}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
LIBRARY="$ROOT/firmware/standalone-v2"
SKETCH="$LIBRARY/examples/CoffeeRoastStandalone"
OUTPUT="${OUTPUT:-$HOME/.cache/coffeeroast-firmware-build}"
ESP32_CORE_DIR="${ESP32_CORE_DIR:-$HOME/.arduino15/packages/esp32/hardware/esp32/3.3.10}"
FQBN='esp32:esp32:esp32s3:CDCOnBoot=cdc,USBMode=hwcdc,FlashMode=qio,FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi'
VERSION="$(sed -n 's/^constexpr char kFirmwareVersion\[\] = "\(.*\)";$/\1/p' "$SKETCH/CoffeeRoastStandalone.ino")"
[[ -n "$VERSION" ]] || { echo 'firmware version not found in sketch' >&2; exit 1; }

"$PYTHON" "$LIBRARY/tools/check_toolchain.py" "$ARDUINO_CLI"
"$PYTHON" "$ROOT/CoffeeRoast V2/tools/check_esc_melody.py"
# The serial transport links only against the reviewed, patched HWCDC.cpp.
"$PYTHON" "$LIBRARY/tools/patch_hwcdc_nonblocking.py" "$ESP32_CORE_DIR/cores/esp32/HWCDC.cpp"

rm -rf -- "$OUTPUT"
mkdir -p "$OUTPUT"
"$ARDUINO_CLI" compile --warnings all --fqbn "$FQBN" \
  --build-property 'compiler.cpp.extra_flags=-DCOFFEEROAST_LOCAL_WEB_CONTROL=1 -DCOFFEEROAST_MDNS_ENABLED=0 -DCOFFEEROAST_PROTOTYPE_OPEN_LOOP_HEATING=1' \
  --library "$LIBRARY" --output-dir "$OUTPUT" "$SKETCH"
APP="$OUTPUT/CoffeeRoastStandalone.ino.bin"
MERGED="$OUTPUT/CoffeeRoastStandalone.ino.merged.bin"
test -s "$APP" && test -s "$MERGED"
grep -aq "$VERSION" "$APP"
printf 'Built %s\n' "$VERSION"
sha256sum "$APP" "$MERGED"
