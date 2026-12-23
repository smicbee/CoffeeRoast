# Firmware releases and source state

| Firmware | Source in this repository | Status |
|---|---|---|
| 2.0.0-core250 | tag `v2.0.0-core250` (commit 55f2d30) | published web flasher image, app SHA-256 `cb3ad3a004473b87941fdac089e15c883bee110f88359efba8aa2a2b26a0142e` |
| 2.0.0-core251 | tag `v2.0.0-core251`, built from commit b81dc66 | published and signed (OTA + web flasher), app SHA-256 `ea87c401bee7c86f77d3b3cac454a0d12be72604a7b24c72217c245b05223a7a`, **not tested on hardware** |

`build-info.json` of the core250 image names source commit `e48a4690f810e73ae152a6624beef8ec351474a3`.
That commit belongs to a development branch that was not published. The firmware sources under
`firmware/standalone-v2/` (sketch, `src`, `web`) at commit 55f2d30 are identical to it; only tests and
`CMakeLists.txt` differ. A bit-identical rebuild of the published image has not been demonstrated.

core251 was built on x64 Windows with the pinned toolchain, with the same FQBN, flags
(`LOCAL_WEB_CONTROL=1`, `MDNS_ENABLED=0`, `PROTOTYPE_OPEN_LOOP_HEATING=1`), bootloader and partition
table as core250.

## What belongs together

| Firmware | Web app | Boards |
|---|---|---|
| core250, core251 | `CoffeeRoast V2/roaster.html` from the same commit, or the device's own page | RevA.2 (the image identifies itself as `CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8`) |

RevD Balanced uses the same heater (GPIO1), fan (GPIO2, GPIO10) and thermocouple (GPIO11-13) pins.
An external user reported heating, fan, temperature, stop and cooling working with core250 on one
RevD board. RevD has no separate firmware identity and no formal hardware acceptance.
Check the [RevD back silkscreen warning](../../KiCAD/CoffeeRoast-Control-RevD-Balanced/README.md) before wiring.

## Build from a clean checkout

Pinned: arduino-cli 1.5.1, Arduino core `esp32:esp32@3.3.10`, `MAX6675 library@1.1.2`,
Node 22 (`.nvmrc`), `ajv` via `CoffeeRoast V2/package-lock.json`,
Python packages in `requirements-build.txt`. CMake and a C++17 compiler are needed for the host tests.

```bash
arduino-cli core install esp32:esp32@3.3.10 --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli lib install "MAX6675 library@1.1.2"
python3 -m pip install -r firmware/standalone-v2/requirements-build.txt
bash "CoffeeRoast V2/firmware/build.sh"   # heated image only
bash firmware/standalone-v2/build.sh      # all tests and build profiles
```

Both scripts patch `cores/esp32/HWCDC.cpp` of core 3.3.10 once (a backup is kept next to it).
The builds are unsigned; OTA signing needs the private release key, which is not in the repository.
Signed release files are attached to the GitHub releases.
