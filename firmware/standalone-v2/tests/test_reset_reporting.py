#!/usr/bin/env python3
"""Static contract checks for the default-on firmware reset reporter."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[3]
SKETCH = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino"
API = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.cpp"
HEADER = ROOT / "firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.h"

sketch = SKETCH.read_text(encoding="utf-8")
api = API.read_text(encoding="utf-8")
header = HEADER.read_text(encoding="utf-8")
assert "#if !defined(COFFEEROAST_RESET_REPORTING) || COFFEEROAST_RESET_REPORTING == 1" in sketch
assert "constexpr bool kResetReportingEnabled = false;" in sketch
assert "https://coffeeroast.michaelbeetz.de/api/diagnostics/reset" in sketch
assert "client.setCACert(kResetReportRootCa);" in sketch
# Parse the actual firmware trust anchor, not just the API call containing it.
from cryptography import x509
from cryptography.hazmat.primitives import hashes
pem_match = re.search(r'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----', sketch, re.S)
assert pem_match is not None
pem = pem_match.group()
certificate = x509.load_pem_x509_certificate(pem.encode('ascii'))
anchors = [x509.load_pem_x509_certificate(value.encode('ascii')) for value in re.findall(r'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----', sketch, re.S)]
assert {c.fingerprint(hashes.SHA256()).hex() for c in anchors} == {
    '96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6',
    '69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470',
}
assert certificate.fingerprint(hashes.SHA256()).hex() == '96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6'
assert 'setInsecure(' not in sketch
assert '"schemaVersion":2' in sketch.replace('\\"', '"')
for field in ('previousUptimeMs', 'previousContextValid', 'watchdogLoopPhase'):
    assert field in sketch and field in api
assert 'rtcLoopUptimeCheck == ~rtcLoopUptimeMs' in sketch
assert 'resetReason != ESP_RST_POWERON' in sketch
assert 'if (report.uploadAttempts < 255U)' in sketch
assert 'attempt < kRetryDelayMs.size()' not in sketch
for field in ("eventId", "deviceId", "firmware", "resetReason", "resetCode", "uptimeMs", "watchdogLoopPhase"):
    assert field in sketch
assert "WiFiClientSecure" in sketch and "HTTPClient" in sketch
assert "xTaskCreatePinnedToCore(resetReportingTaskEntry" in sketch
# Real core218 coredump: reporter's CPU-bound TLS ECDSA starved IDLE0.
# Static priority contract; successful on-device verified TLS upload is the HIL gate.
assert re.search(r'xTaskCreatePinnedToCore\(resetReportingTaskEntry,\s*"coffeeroast-reset-report",\s*8192U, nullptr, tskIDLE_PRIORITY,', sketch)
assert "for (std::uint8_t wait = 0U; !connected && wait < 3U; ++wait)" in sketch
assert "vTaskDelay(pdMS_TO_TICKS(10'000U))" in sketch
assert "status == 200 || status == 202" in sketch
assert "ResetDiagnosticsFailureStage::ClockUnavailable" in sketch
assert "ResetDiagnosticsFailureStage::Disconnected" in sketch
assert "ResetDiagnosticsFailureStage::HttpBegin" in sketch
assert "ResetDiagnosticsFailureStage::Transport" in sketch
assert "client.lastError(nullptr, 0U)" in sketch
assert "ResetDiagnosticsFailureStage::HttpResponse" in sketch
assert "ResetDiagnosticsFailureStage::None" in sketch
assert "ResetDiagnosticsReport report = resetDiagnosticsReport;" in sketch
assert "failureStage" in api and "failureCode" in api and "tlsLastError" in api
assert "resetDiagnostics" in api and "diagnostics/reset" in api
assert "updateResetDiagnostics" in header
assert '"watchdogLoopPhase":%lu' in api.replace('\\"', '"')
assert "Serial.setTxTimeoutMs(0U);" in sketch
loop = sketch[sketch.index("void loop() {"):]
phase_calls = [
    ("processNetworkControlRequests(nowMs)", "111U"),
    ("processPairingPersistenceResults(nowMs)", "112U"),
    ("processPairingExchangeRequests(nowMs)", "113U"),
    ("processWifiPersistenceResults()", "114U"),
    ("processRecoveryNetworkResults(nowMs)", "115U"),
    ("processRecoveryButton(nowMs)", "116U"),
    ("processAutomaticRecoveryAp(nowMs)", "117U"),
    ("processRecoveryWifiRequests(nowMs)", "118U"),
    ("processRecoveryWifiTransition(nowMs)", "119U"),
    ("processRecipeAuthorizationRequests(nowMs)", "121U"),
    ("processRecipeActivationCommits()", "122U"),
    ("processRecipeMutationCompletions()", "123U"),
]
last = -1
for call, phase in phase_calls:
    marker = f"rtcLoopPhase = {phase};"
    position = loop.index(marker)
    assert position < loop.index(call, position)
    assert position > last
    last = position
# The diagnostic route must report the retained value, not only serial info.
assert 'watchdogLoopPhase' in api.replace('\\"', '"')
# The uploaded body is the minimal contract only; no network/user fields or auth.
worker = sketch[sketch.index("void resetReportingTaskEntry"):sketch.index("}  // namespace", sketch.index("void resetReportingTaskEntry"))]
assert "Authorization" not in worker and "ssid" not in worker and "pass" not in worker.lower()
assert "heater" not in worker.lower() and "controller" not in worker
assert "WiFi.reconnect" not in worker and "WiFi.begin" not in worker
payload_section = worker[worker.index("const int payloadLength"):worker.index("if (payloadLength")]
assert "failureStage" not in payload_section and "failureCode" not in payload_section
assert "tlsLastError" not in payload_section
assert '"failureStage"' in api.replace('\\"', '"')
assert '"failureCode"' in api.replace('\\"', '"')
assert '"tlsLastError"' in api.replace('\\"', '"')
assert len(re.findall(r'\\\"[A-Za-z]+\\\":', worker)) >= 6
print("reset reporting default-on, privacy, TLS, retry, and readback checks passed")
