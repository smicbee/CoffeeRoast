#!/usr/bin/env python3
"""Focused regression checks for the bounded LocalNetworkApi HTTP envelope."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.cpp"
HEADER = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.h"
SKETCH = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino"
source = SOURCE.read_text()
header = HEADER.read_text()
sketch = SKETCH.read_text()


def function_body(name: str) -> str:
    start = source.index(name)
    next_match = re.search(r"\n(?:bool|void|size_t|std::\w+[&*]?|LocalNetworkApi::\w+\s*\()", source[start + len(name):])
    end = start + len(name) + next_match.start() if next_match else len(source)
    return source[start:end]


# The response envelope is byte-framed: a declared Content-Length, one body,
# and deterministic close. This catches regressions where a handler emits a
# header and then leaves the parser/client lifecycle ambiguous.
assert re.search(r'Content-Length: %u\\r\\n', source)
assert re.search(r'Connection: %s\\r\\n%s\\r\\n', source)
assert "MSG_DONTWAIT" in source
assert "select(descriptor + 1" in source
assert "httpDiagClose(client);" in function_body("void LocalNetworkApi::sendJson")

for name in (
    "void LocalNetworkApi::sendRecipe()",
    "void LocalNetworkApi::sendRecipeCurve()",
    "void LocalNetworkApi::sendLogFrames()",
):
    body = function_body(name)
    assert "writeHttpBodyWithinDeadline" in body, name
    assert re.search(r"(?:const bool|bool) sent", body), name
    assert "client.stop();" in body, name

# Keep-alive is reserved for the UI chunk protocol; JSON and binary API
# responses must not accidentally preserve the sole WebServer parser slot.
json_body = function_body("void LocalNetworkApi::sendJson")
assert '"Cache-Control: no-store\\r\\nX-Content-Type-Options: nosniff\\r\\n", true' in json_body
assert "server_.preserveCurrentClient();" not in json_body
chunk_body = function_body("void LocalNetworkApi::sendWebUiChunk")
assert "extraHeaders, closeConnection" in chunk_body
assert 'server_.header("Connection").equalsIgnoreCase("close")' in chunk_body
assert "if (sent && !closeConnection)" in chunk_body
assert "httpDiagClose(client);" in chunk_body
assert "server_.preserveCurrentClient();" in chunk_body

# The custom WebServer subclass must own the write boundary used by both
# Arduino's generated headers and the explicit body path.
assert "class BoundedWebServer final : public WebServer" in header
assert "_currentClientWrite" in header
# Live telemetry is a latest-sample push mailbox: the producer is the sampling
# path, while all socket sends remain owned by the network task.
assert "latestTelemetry_" in header
assert "latestTelemetryPending_" in header
assert "sendLiveTelemetry()" in header
assert "sendLiveTelemetry();" in source
assert source.index("sendLiveTelemetry();") > source.index("webSocketServer_.loop();")
assert "webSocketServer_.sendTXT(client" in source
assert "webSocketClients_[client]" in source
assert "telemetryHistory_.pageAfter" not in function_body("void LocalNetworkApi::sendLiveTelemetry()")

# Diagnostics command is intentionally read-only and has no transport metadata.
assert '"get http"' in sketch
assert '"kind\\":\\"http.diagnostics' in sketch
for field in (
    'iterationStartMs', 'iterationEndMs', 'phaseMs', 'acceptedRequests',
    'headerRequestedBytes', 'headerWrittenBytes', 'bodyRequestedBytes',
    'bodyWrittenBytes', 'lastError', 'lastCloseStartMs', 'lastCloseEndMs',
    'stackFreeBytes', 'stackHighWaterBytes', 'freeHeapBytes',
):
    assert field in sketch, field
version = re.search(r'kFirmwareVersion\[\] = "2\.0\.0-core(\d+)"', sketch)
assert version and int(version.group(1)) >= 199, 'HTTP diagnostics require core199 or newer'
# The large API snapshot and complete recipe index must not be automatic HTTP-task locals.
for name in (
    "void LocalNetworkApi::sendDevice()",
    "void LocalNetworkApi::sendState()",
    "void LocalNetworkApi::sendRecipes()",
    "void LocalNetworkApi::sendCalibrationStatus()",
):
    body = function_body(name)
    assert "snapshotCopyForHttp()" in body, name
    assert "const auto api = snapshotCopy()" not in body, name
assert "std::array<StoredRecipeSummary, kMaximumStoredRecipes> summaries{}" not in function_body("void LocalNetworkApi::sendRecipes()")

assert "std::uint32_t heatingDurationMs{0U};" in header
assert "std::uint32_t heatingRemainingMs{0U};" in header
assert "bool calibrationRequiresCooling{false};" in header
assert "snapshot_.heatingDurationMs = calibration.heatingDurationMs();" in source
assert "snapshot_.heatingRemainingMs = calibration.heatingRemainingMs(millis());" in source
assert "snapshot_.calibrationRequiresCooling = calibration.requiresCooling();" in source

# HeaterPulse is a strict fixed diagnostic program. The production parser must
# require all headers, reject hold/unlimited variants and preserve the legacy
# ThermalStep alias/program unchanged.
assert 'calibrationMode == "heater-pulse"' in source
assert "INVALID_HEATER_PULSE_HEADERS" in source
assert "fanPercent == 100U && heaterPercent == 5U && bounded && durationSeconds == 5U" in source
assert "isHeaterCapableCalibrationMode(confirmations.mode)" in source
assert "plan.heatingMs = 5'000U;" in sketch
assert "plan.minimumCoolingMs = 30'000U;" in sketch
assert "isCalibrationPersistenceEligible(calibrationRunner.mode())" in sketch
assert "isCalibrationPersistenceEligible(calibrationRunner.mode()) &&" in sketch
assert "validBatchFanCalibration(activeCalibrationFan)" in sketch
assert "calibrationRunner.requiresCooling()" in sketch
# Pulse status must not substitute an older persisted calibration report.
assert "const bool pulseRun = calibration.calibrationMode == coffeeroast::CalibrationMode::HeaterPulse;" in source

print("LocalNetworkApi bounded HTTP framing, HeaterPulse contract and diagnostics checks passed")
