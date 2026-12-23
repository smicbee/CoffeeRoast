"""Fail closed unless the pinned CoffeeRoast build tools are installed."""
import json
import re
import subprocess
import sys

ARDUINO_CLI = "1.5.1"
ESP32_CORE = "3.3.10"
MAX6675 = "1.1.2"


def run(*args):
    return subprocess.run([sys.argv[1], *args], check=True, capture_output=True, text=True).stdout


found = re.search(r"Version: (\S+)", run("version"))
if not found or found.group(1) != ARDUINO_CLI:
    raise SystemExit(f"required arduino-cli {ARDUINO_CLI}, found {found.group(1) if found else 'unknown'}")
platforms = json.loads(run("core", "list", "--format", "json")).get("platforms", [])
if not any(p.get("id") == "esp32:esp32" and p.get("installed_version") == ESP32_CORE for p in platforms):
    raise SystemExit(f"required Arduino core esp32:esp32@{ESP32_CORE} is not installed")
libraries = json.loads(run("lib", "list", "--format", "json")).get("installed_libraries", [])
if not any(x.get("library", {}).get("name") == "MAX6675 library" and
           x.get("library", {}).get("version") == MAX6675 for x in libraries):
    raise SystemExit(f"required MAX6675 library@{MAX6675} is not installed")
print(f"toolchain: arduino-cli {ARDUINO_CLI}, esp32 {ESP32_CORE}, MAX6675 library {MAX6675}")
