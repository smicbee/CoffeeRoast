#!/usr/bin/env bash
set -euo pipefail
ARDUINO_CLI="${ARDUINO_CLI:-arduino-cli}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SKETCH="$ROOT/firmware/standalone-v2/examples/CoffeeRoastStandalone"
LIBRARY="$ROOT/firmware/standalone-v2"
OUTPUT="${OUTPUT:-$HOME/.cache/coffeeroast-firmware-build}"
WEB_FIRMWARE="$ROOT/CoffeeRoast V2/firmware"
VERSION="2.0.0-core150"
FQBN='esp32:esp32:esp32s3:CDCOnBoot=cdc,USBMode=hwcdc,FlashMode=qio,FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi'
rm -rf "$OUTPUT"
mkdir -p "$OUTPUT" "$WEB_FIRMWARE"
python3 "$ROOT/CoffeeRoast V2/tools/check_esc_melody.py"
"$ARDUINO_CLI" compile --warnings all --fqbn "$FQBN" \
  --build-property 'compiler.cpp.extra_flags=-DCOFFEEROAST_LOCAL_WEB_CONTROL=1' \
  --library "$LIBRARY" --output-dir "$OUTPUT" "$SKETCH"
APP="$OUTPUT/CoffeeRoastStandalone.ino.bin"
MERGED="$OUTPUT/CoffeeRoastStandalone.ino.merged.bin"
test -s "$APP" && test -s "$MERGED"
grep -aq "$VERSION" "$APP"
cp "$MERGED" "$WEB_FIRMWARE/coffeeroast-reva2-n8r8-v${VERSION}.bin"
(cd "$WEB_FIRMWARE" && sha256sum -c SHA256SUMS --ignore-missing)
