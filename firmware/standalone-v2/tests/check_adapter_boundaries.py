#!/usr/bin/env python3
"""Fail when blocking adapter operations leak back into the control-loop call graph.

This is deliberately a source-boundary check, not a C++ parser.  It confines known
blocking ESP32 APIs and their storage helpers to reviewed worker/setup functions.
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SKETCH = ROOT / "examples" / "CoffeeRoastStandalone" / "CoffeeRoastStandalone.ino"
NETWORK = ROOT / "examples" / "CoffeeRoastStandalone" / "LocalNetworkApi.cpp"
RECIPES = ROOT / "examples" / "CoffeeRoastStandalone" / "RecipeStore.cpp"
RECIPES_HEADER = ROOT / "examples" / "CoffeeRoastStandalone" / "RecipeStore.h"
OTA_INSTALLER = ROOT / "examples" / "CoffeeRoastStandalone" / "OtaInstaller.cpp"
OTA_ROLLBACK_HOOKS = ROOT / "examples" / "CoffeeRoastStandalone" / "OtaRollbackHooks.cpp"
MQTT_BRIDGE = ROOT / "examples" / "CoffeeRoastStandalone" / "MqttBridge.cpp"
BUILD_OPT = ROOT / "examples" / "CoffeeRoastStandalone" / "build_opt.h"
BUILD_SCRIPT = ROOT / "build.sh"
ROAST_LOG_STORE = ROOT / "examples" / "CoffeeRoastStandalone" / "RoastLogStore.cpp"
ROAST_LOG_STORE_HEADER = ROOT / "examples" / "CoffeeRoastStandalone" / "RoastLogStore.h"
CORE = ROOT / "src" / "core.cpp"
DEVICE_WEB_UI = ROOT / "web" / "device-ui.html"
BUILTIN_CATALOG = ROOT / "web" / "builtin-recipes.json"
BUILTIN_HEADER = ROOT / "examples" / "CoffeeRoastStandalone" / "BuiltInRecipes.h"


def function_span(text: str, name: str) -> tuple[int, int]:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;]*?\)\s*\{{", text, re.DOTALL)
    if match is None:
        raise AssertionError(f"function not found: {name}")
    opening = text.find("{", match.start())
    depth = 0
    in_string: str | None = None
    escaped = False
    index = opening
    while index < len(text):
        char = text[index]
        if in_string is not None:
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == in_string:
                in_string = None
        elif char == "'" and index > 0 and index + 1 < len(text) and \
                text[index - 1].isalnum() and text[index + 1].isalnum():
            # C++ digit separator, e.g. 5'000U; not a character literal.
            pass
        elif char in {'"', "'"}:
            in_string = char
        elif char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return match.start(), index + 1
        index += 1
    raise AssertionError(f"unterminated function: {name}")


def assert_confined(text: str, pattern: str, allowed_functions: set[str], source: Path) -> None:
    spans = [function_span(text, name) for name in allowed_functions]
    failures: list[str] = []
    for match in re.finditer(pattern, text):
        if any(start <= match.start() < end for start, end in spans):
            continue
        line = text.count("\n", 0, match.start()) + 1
        failures.append(f"{source}:{line}: {match.group(0)}")
    if failures:
        joined = "\n".join(failures)
        raise AssertionError(f"blocking operation outside approved boundary:\n{joined}")


def assert_in_function(text: str, name: str, pattern: str, source: Path, message: str) -> None:
    start, end = function_span(text, name)
    if re.search(pattern, text[start:end], re.DOTALL) is None:
        raise AssertionError(f"{source}: {message}")


def assert_not_in_function(text: str, name: str, pattern: str, source: Path, message: str) -> None:
    start, end = function_span(text, name)
    if re.search(pattern, text[start:end], re.DOTALL) is not None:
        raise AssertionError(f"{source}: {message}")


def main() -> int:
    sketch = SKETCH.read_text(encoding="utf-8")
    network = NETWORK.read_text(encoding="utf-8")
    network_header = NETWORK.with_suffix(".h").read_text(encoding="utf-8")
    recipes = RECIPES.read_text(encoding="utf-8")
    recipes_header = RECIPES_HEADER.read_text(encoding="utf-8")
    ota_installer = OTA_INSTALLER.read_text(encoding="utf-8")
    ota_rollback_hooks = OTA_ROLLBACK_HOOKS.read_text(encoding="utf-8")
    mqtt_bridge = MQTT_BRIDGE.read_text(encoding="utf-8")
    build_opt = BUILD_OPT.read_text(encoding="utf-8")
    build_script = BUILD_SCRIPT.read_text(encoding="utf-8")
    roast_log_store = ROAST_LOG_STORE.read_text(encoding="utf-8")
    roast_log_store_header = ROAST_LOG_STORE_HEADER.read_text(encoding="utf-8")
    core = CORE.read_text(encoding="utf-8")
    device_web_ui = DEVICE_WEB_UI.read_text(encoding="utf-8")
    builtin_catalog = json.loads(BUILTIN_CATALOG.read_text(encoding="utf-8"))
    builtin_header = BUILTIN_HEADER.read_text(encoding="utf-8")

    config_gate_start, config_gate_end = function_span(sketch, "controllerAllowsConfigWrite")
    config_gate = sketch[config_gate_start:config_gate_end]
    if "recoveryApActive" in config_gate:
        raise AssertionError(
            f"{SKETCH}: steady provisioning AP state must not block serial machine configuration")
    serial_config_start, serial_config_end = function_span(sketch, "handleSerialConfiguration")
    serial_config = sketch[serial_config_start:serial_config_end]
    if "controllerAllowsConfigWrite()" not in serial_config:
        raise AssertionError(
            f"{SKETCH}: config write must use the dedicated provisioning-safe mutation gate")
    command_start, command_end = function_span(sketch, "handleCommand")
    serial_commands = sketch[command_start:command_end]
    for marker in (
        "networkCommand.keepStation = true",
        "recoveryWifiTransitionPending = true",
        "recoveryWifiRequestFromRecovery = true",
    ):
        if marker not in serial_commands:
            raise AssertionError(
                f"{SKETCH}: recovery-AP USB Wi-Fi provisioning is missing {marker}")
    for marker in (
        "recoveryApStartPending && recoveryApAutomatic",
        "recoveryQuiescent(true)",
    ):
        if marker not in serial_commands:
            raise AssertionError(
                f"{SKETCH}: automatic recovery-AP start window must accept USB Wi-Fi provisioning ({marker})")
    transition_start, transition_end = function_span(sketch, "processRecoveryWifiTransition")
    recovery_transition = sketch[transition_start:transition_end]
    for marker in (
        "recoveryApStartPending",
        "recoveryWifiRequestFromRecovery && !recoveryApActive",
    ):
        if marker not in recovery_transition:
            raise AssertionError(
                f"{SKETCH}: staged USB Wi-Fi candidate must wait for active recovery AP ({marker})")
    if "handleRecoveryWifiScan()" in serial_commands or "handleRecoveryWifi(candidate)" in serial_commands:
        raise AssertionError(
            f"{SKETCH}: serial handler must not synchronously wait for main-loop recovery Wi-Fi requests")
    for marker in (
        "CommandType::EscIdentify",
        "escIdentificationAllowed()",
        "ESC_IDENTIFY_STARTED",
    ):
        if marker not in serial_commands:
            raise AssertionError(
                f"{SKETCH}: read-only ESC identity command is missing {marker}")
    assert_in_function(sketch, "escIdentificationAllowed", r"return false;", SKETCH,
                       "raw ESC identification must be disabled without motor-power isolation")
    for name in ("escDebugTaskEntry", "runEscArmBootloaderProbe"):
        assert_not_in_function(sketch, name,
            r"digitalWrite|analogWrite|ledcWrite|ledcDetach|pinMode", SKETCH,
            "blocked ESC diagnostics must not change a signal or pin mux")
    assert_not_in_function(
        sketch, "escDebugReadByte", r"taskYIELD|vTaskDelay|\bdelay\(", SKETCH,
        "ESC receive edge timing must not yield or use scheduler delays",
    )
    assert_in_function(
        sketch, "applyOutput", r"escDebugIsActive\(\).*?writeHeaterOutput\(false, 0\.0F, \"protection\"\).*?return",
        SKETCH, "normal output application must stay heater-off while ESC debug owns the signal pin",
    )
    assert_in_function(
        sketch, "wifiStationHasAddress", r"WL_CONNECTED.*?WiFi\.localIP\(\) != IPAddress\(\)",
        SKETCH, "candidate WLAN must not be accepted before DHCP supplies an address")
    assert_in_function(
        sketch, "processWifi", r"wifiStationHasAddress\(\)", SKETCH,
        "candidate WLAN persistence must wait for a valid station address")
    network_results_start, network_results_end = function_span(sketch, "processRecoveryNetworkResults")
    network_results = sketch[network_results_start:network_results_end]
    ap_failure = network_results[network_results.index("if (result.success)"):]
    for marker in (
        "recoveryWifiTransitionPending = false",
        "recoveryWifiRequestFromRecovery = false",
        "recoveryWifiTransitionMs = 0U",
        "securelyClear(recoveryWifiCredentials.passphrase)",
    ):
        if marker not in ap_failure:
            raise AssertionError(
                f"{SKETCH}: failed recovery-AP start must clear staged Wi-Fi transition ({marker})")
    worker_failure_start, worker_failure_end = function_span(sketch, "processWorkerDeliveryFailures")
    worker_failure = sketch[worker_failure_start:worker_failure_end]
    for marker in (
        "recoveryWifiTransitionPending = false",
        "recoveryWifiRequestFromRecovery = false",
        "securelyClear(recoveryWifiCredentials.passphrase)",
    ):
        if marker not in worker_failure:
            raise AssertionError(
                f"{SKETCH}: recovery-network worker failure must clear staged Wi-Fi transition ({marker})")
    if "makeSerialConfigBootstrapRecord()" not in serial_config or "CONFIG_NOT_READY" in serial_config:
        raise AssertionError(
            f"{SKETCH}: a valid first serial configuration must bootstrap without prior actuator calibration")
    bootstrap_start, bootstrap_end = function_span(sketch, "makeSerialConfigBootstrapRecord")
    bootstrap = sketch[bootstrap_start:bootstrap_end]
    for forbidden in ("digitalWrite", "applyOutput", "setFan", "setHeater", "configureEsc"):
        if forbidden in bootstrap:
            raise AssertionError(
                f"{SKETCH}: serial configuration bootstrap must not actuate hardware ({forbidden})")

    begin_run_start, begin_run_end = function_span(sketch, "beginLoggedRun")
    begin_run = sketch[begin_run_start:begin_run_end]
    for marker in ("calibrationPersistencePending", "setBatchBaseFanPercent"):
        if marker not in begin_run:
            raise AssertionError(
                f"{SKETCH}: beginLoggedRun must gate pending calibration and reapply the persisted batch fan base ({marker})")

    if re.search(r"std::array<IndexedFile,\s*kMaximumIndexedFiles>\s+\w+\s*\{\}",
                 roast_log_store):
        raise AssertionError(
            f"{ROAST_LOG_STORE}: 128-entry file index must not live on loopTask/worker stacks")
    if "std::array<IndexedFile, kMaximumIndexedFiles> indexedFiles_{};" not in roast_log_store_header:
        raise AssertionError(
            f"{ROAST_LOG_STORE_HEADER}: file-index scratch storage must remain a store member")
    for critical_block in re.findall(
            r"portENTER_CRITICAL\s*\(\s*&statusMux_\s*\)\s*;"
            r"(.*?)portEXIT_CRITICAL\s*\(\s*&statusMux_\s*\)\s*;",
            roast_log_store, re.DOTALL):
        if "LittleFS." in critical_block:
            raise AssertionError(
                f"{ROAST_LOG_STORE}: filesystem calls inside statusMux critical sections can deadlock the control loop")
    for marker in ("sampleCount{0U}", "durationMs{0U}", "endTemperatureMilliC{0}"):
        if marker not in roast_log_store_header:
            raise AssertionError(f"{ROAST_LOG_STORE_HEADER}: missing compact log-summary field {marker}")
    for marker in ("summary.sampleCount", "summary.durationMs", "summary.endTemperatureMilliC"):
        if marker not in roast_log_store:
            raise AssertionError(f"{ROAST_LOG_STORE}: missing recovered log-summary value {marker}")
    for marker in ('\\"sampleCount\\"', '\\"durationMs\\"', '\\"endTemperatureC\\"'):
        if marker not in network:
            raise AssertionError(f"{NETWORK}: missing log-summary API field {marker}")
    if "kExportFrameLimit = 10U" not in roast_log_store_header:
        raise AssertionError(
            f"{ROAST_LOG_STORE_HEADER}: binary log pages must remain within the proven 1 KiB response bound")
    if "kJsonLogFrameLimit = 3U" not in network:
        raise AssertionError(f"{NETWORK}: JSON log pages must remain independently response-bounded")

    control_end_store_start, control_end_store_end = function_span(
        roast_log_store, "RoastLogStore::enqueueControlEnd")
    control_end_store = roast_log_store[control_end_store_start:control_end_store_end]
    for marker in (
        "makeRoastLogControlEndFrame",
        "event.critical = true",
        "if (!enqueue(event)) return false",
        "controlEndQueued_ = true",
    ):
        if marker not in control_end_store:
            raise AssertionError(f"{ROAST_LOG_STORE}: ControlEnd enqueue is missing {marker}")
    if "if (controlEndQueued_) return true;" not in control_end_store:
        raise AssertionError(f"{ROAST_LOG_STORE}: ControlEnd enqueue must be idempotent per producer run")
    begin_run_start, begin_run_end = function_span(roast_log_store, "RoastLogStore::beginRun")
    begin_run = roast_log_store[begin_run_start:begin_run_end]
    if begin_run.find("controlEndQueued_ = false;") > begin_run.find("makeFrame("):
        raise AssertionError(f"{ROAST_LOG_STORE}: beginRun must reset the ControlEnd guard before START")
    finish_run_start, finish_run_end = function_span(roast_log_store, "RoastLogStore::finishRun")
    finish_run = roast_log_store[finish_run_start:finish_run_end]
    if "!controlEndQueued_" not in finish_run or "!controlEndPersisted()" not in finish_run:
        raise AssertionError(
            f"{ROAST_LOG_STORE}: Finish must wait for the accepted and durably flushed ControlEnd marker")
    safety_start, safety_end = function_span(roast_log_store, "RoastLogStore::enqueueSafetyEvent")
    safety_event = roast_log_store[safety_start:safety_end]
    if "!controlEndQueued_" not in safety_event or "!controlEndPersisted()" not in safety_event:
        raise AssertionError(
            f"{ROAST_LOG_STORE}: SafetyEvent must wait for the accepted and durably flushed ControlEnd marker")
    enqueue_start, enqueue_end = function_span(roast_log_store, "RoastLogStore::enqueue")
    enqueue_span = roast_log_store[enqueue_start:enqueue_end]
    if "EnqueuedInReservedCriticalSlot" not in enqueue_span or "xTaskNotifyGive(taskHandle_)" not in enqueue_span:
        raise AssertionError(
            f"{ROAST_LOG_STORE}: reserved critical-slot enqueue must be accepted and notified")
    write_event_start, write_event_end = function_span(roast_log_store, "RoastLogStore::writeEvent")
    write_event_span = roast_log_store[write_event_start:write_event_end]
    if "event.frame.type == coffeeroast::RoastLogRecordType::ControlEnd" not in write_event_span:
        raise AssertionError(f"{ROAST_LOG_STORE}: ControlEnd must force a durable flush")
    if "controlEndPersisted_ = true" not in write_event_span:
        raise AssertionError(f"{ROAST_LOG_STORE}: durable ControlEnd write must publish persistence completion")
    read_frames_start, read_frames_end = function_span(roast_log_store, "RoastLogStore::readFrames")
    read_frames_span = roast_log_store[read_frames_start:read_frames_end]
    if "fileSize % coffeeroast::kRoastLogFrameSize != 0U" not in read_frames_span:
        raise AssertionError(f"{ROAST_LOG_STORE}: HTTP reads must reject a partial journal tail")
    if "writerRunId_ == runId && writerFile_" not in read_frames_span or "writerFile_.flush()" not in read_frames_span:
        raise AssertionError(f"{ROAST_LOG_STORE}: active journal reads must flush the writer before opening the file")
    analyze_start, analyze_end = function_span(roast_log_store, "RoastLogStore::analyzeRun")
    analyze_span = roast_log_store[analyze_start:analyze_end]
    unlock_position = analyze_span.find("xSemaphoreGive(fsMutex_);")
    compute_position = analyze_span.find("analyzeProfileCalibration")
    if unlock_position < 0 or compute_position < 0 or unlock_position > compute_position:
        raise AssertionError(
            f"{ROAST_LOG_STORE}: profile analysis must release the filesystem mutex before CPU-heavy fitting")
    if "kMaximumRoastLogFramesPerRun - 3U" not in write_event_span:
        raise AssertionError(f"{ROAST_LOG_STORE}: samples must reserve ControlEnd, SafetyEvent, and Finish capacity")
    for marker in (
        "version == 3U && frame.type == RoastLogRecordType::ControlEnd",
        "result.controlEndSeen",
        "frame.type == RoastLogRecordType::ControlEnd",
    ):
        if marker not in core:
            raise AssertionError(f"{CORE}: scanner/decoder must accept version-3 ControlEnd frames")

    helper_start, helper_end = function_span(sketch, "enqueueControlEndForActiveRun")
    helper = sketch[helper_start:helper_end]
    for marker in (
        "controller.snapshot()",
        "sensors(nowMs)",
        "fanAppliedPercent",
        "controlEndPending",
        "controlEndFinalizer",
    ):
        if marker not in helper:
            raise AssertionError(f"{SKETCH}: ControlEnd helper must retain {marker}")
    if "controlEndQueuedForRun = true" not in helper or "if (controlEndQueuedForRun) return true;" not in helper:
        raise AssertionError(f"{SKETCH}: ControlEnd helper must be idempotent per active run")
    if "pendingControlEndDeviceTimeMs = nowMs" not in helper or \
            "pendingControlEndDeviceTimeMs, pendingControlEndSnapshot" not in helper:
        raise AssertionError(f"{SKETCH}: ControlEnd retries must preserve the original active snapshot timestamp")
    if "ControlEndFinalizer controlEndFinalizer = finalizeProfileCalibrationAtControlEnd;" not in sketch:
        raise AssertionError(f"{SKETCH}: profile analyzer finalizer seam must be concretely registered")
    finalizer_start, finalizer_end = function_span(sketch, "finalizeProfileCalibrationAtControlEnd")
    finalizer = sketch[finalizer_start:finalizer_end]
    for marker in ("sample.controlEnd = true", "profileCalibrationAccumulator.add(sample)",
                   "analyzeProfileCalibration", "profileCalibrationFinalized = true"):
        if marker not in finalizer:
            raise AssertionError(f"{SKETCH}: profile analyzer finalizer is missing {marker}")
    if "controlEndQueuedForRun = false" not in sketch or "pendingControlEndSnapshot = {}" not in sketch:
        raise AssertionError(f"{SKETCH}: ControlEnd marker state must reset on run start/clear")

    def assert_order(function_name: str, first: str, second: str, message: str) -> None:
        start, end = function_span(sketch, function_name)
        span = sketch[start:end]
        first_at = span.find(first)
        second_at = span.find(second)
        if first_at < 0 or second_at < 0 or first_at >= second_at:
            raise AssertionError(f"{SKETCH}: {message}")

    assert_order(
        "executeNetworkControl", "enqueueControlEndForActiveRun", "controller.stop",
        "network stop must mark before controller.stop")
    assert_order(
        "handleCommand", "enqueueControlEndForActiveRun", "controller.stop",
        "serial stop must mark before controller.stop")
    assert_order(
        "executeNetworkControl", "enqueueControlEndForActiveRun(nowMs, preResumeReason)",
        "controller.resume", "pause timeout must mark before resume changes to Cooling")
    assert_order(
        "handleCommand", "enqueueControlEndForActiveRun(nowMs, preResumeReason)",
        "controller.resume", "serial pause timeout must mark before resume changes to Cooling")
    assert_order(
        "loop", "enqueueControlEndForActiveRun(\n              nowMs, coffeeroast::RoastLogEndReason::AutoStopped)",
        "controller.stop", "automatic stop must mark before controller.stop")
    assert_order(
        "processWorkerDeliveryFailures", "enqueueControlEndForActiveRun", "controller.emergencyFault",
        "fault handling must mark before latching the fault")
    if "controlEndReasonBeforeTick" not in sketch:
        raise AssertionError(f"{SKETCH}: recipe, pause-timeout, and sensor/fan fault boundaries need pre-tick marker detection")
    for member in ("logResponseFrames_{nullptr}", "logResponseBytes_{nullptr}"):
        if member not in network_header:
            raise AssertionError(
                f"{NETWORK.parent / 'LocalNetworkApi.h'}: missing off-stack log response scratch {member}")
    send_log_start, send_log_end = function_span(network, "LocalNetworkApi::sendLogFrames")
    send_log_span = network[send_log_start:send_log_end]
    if re.search(r"std::array<coffeeroast::RoastLogFrame", send_log_span):
        raise AssertionError(f"{NETWORK}: log response frames must not live on the HTTP stack")
    if "snapshotCopy()" in send_log_span:
        raise AssertionError(f"{NETWORK}: log export must not copy the full API snapshot onto the HTTP stack")
    if "CONTENT_LENGTH_UNKNOWN" in send_log_span or "server_.sendContent(frameJson.data())" in send_log_span:
        raise AssertionError(
            f"{NETWORK}: log export must not leave Arduino WebServer legacy chunk state live after a client abort")
    for marker in (
            "roastLogStore_.readFrames(runId, afterSequence, *logResponseFrames_, count, more)",
            "coffeeroast::encodeRoastLogFrame((*logResponseFrames_)[index], frameBytes)",
            "std::memcpy(logResponseBytes_->data() + index * frameBytes.size()",
            "writeHttpBodyWithinDeadline(client, logResponseBytes_->data(), encodedSize)",
            "FixedJsonBuffer json",
            "appendRoastLogFrame(json, (*logResponseFrames_)[index])",
            "sendJson(json.ok() ? 200 : 500",
    ):
        if marker not in send_log_span:
            raise AssertionError(f"{NETWORK}: bounded log response path is missing {marker}")
    if send_log_span.find("coffeeroast::encodeRoastLogFrame") > send_log_span.find("server_.send(200"):
        raise AssertionError(f"{NETWORK}: binary log pages must be fully encoded before response headers are sent")
    if "recipeCurveResponse_{nullptr}" not in network_header:
        raise AssertionError(
            f"{NETWORK.parent / 'LocalNetworkApi.h'}: recipe curve response must live off the HTTP stack")
    curve_start, curve_end = function_span(network, "LocalNetworkApi::sendRecipeCurve")
    curve_span = network[curve_start:curve_end]
    if "CONTENT_LENGTH_UNKNOWN" in curve_span or "server_.sendContent" in curve_span:
        raise AssertionError(
            f"{NETWORK}: recipe curve must not use abort-sensitive legacy chunk state")
    for marker in (
            "recipeCurveResponse_->data()",
            "server_.setContentLength(used)",
            "writeHttpBodyWithinDeadline(\n        client, reinterpret_cast<const std::uint8_t*>(recipeCurveResponse_->data()), used)",
    ):
        if marker not in curve_span:
            raise AssertionError(f"{NETWORK}: bounded recipe-curve response is missing {marker}")
    body_write_start, body_write_end = function_span(network, "writeHttpBodyWithinDeadline")
    body_write_span = network[body_write_start:body_write_end]
    close_start, close_end = function_span(network, "httpDiagClose")
    if network[close_start:close_end].count("client.stop();") != 1:
        raise AssertionError(f"{NETWORK}: diagnostic close must actually close exactly once")
    for marker in (
            "kHttpBodyWriteDeadlineMs",
            "MSG_DONTWAIT",
            "select(descriptor + 1",
            "httpDiagClose(client",
            "MSG_MORE",
    ):
        if marker not in body_write_span:
            raise AssertionError(f"{NETWORK}: deadline-bounded HTTP body writer is missing {marker}")
    for function_name in (
            "LocalNetworkApi::sendWebUi",
            "LocalNetworkApi::sendWebUiChunk",
            "LocalNetworkApi::sendJson",
            "LocalNetworkApi::sendRecipe",
            "LocalNetworkApi::sendRecipeCurve",
            "LocalNetworkApi::sendLogFrames",
    ):
        start, end = function_span(network, function_name)
        function_body = network[start:end]
        if "writeHttpBodyWithinDeadline" not in function_body:
            raise AssertionError(
                f"{NETWORK}: {function_name} must use the deadline-bounded HTTP body writer")
        if "client.write(" in function_body or "sendContent(" in function_body or "send_P(" in function_body:
            raise AssertionError(
                f"{NETWORK}: {function_name} must not use Arduino's retry-heavy direct body writer")
    for function_name in (
            "LocalNetworkApi::sendWebUi",
            "LocalNetworkApi::sendJson",
    ):
        start, end = function_span(network, function_name)
        if not any(call in network[start:end] for call in ("client.stop();", "httpDiagClose(client);")):
            raise AssertionError(
                f"{NETWORK}: {function_name} must close the manual HTTP connection after the complete body")
    send_json_start, send_json_end = function_span(network, "LocalNetworkApi::sendJson")
    send_json_span = network[send_json_start:send_json_end]
    for marker in (
            "vTaskDelay(pdMS_TO_TICKS(kHttpResponseDrainMs));",
            "httpDiagClose(client);",
            '"Cache-Control: no-store\\r\\nX-Content-Type-Options: nosniff\\r\\n", true',
    ):
        if marker not in send_json_span:
            raise AssertionError(
                f"{NETWORK}: JSON response lifecycle is missing {marker}")
    if "server_.preserveCurrentClient();" in send_json_span:
        raise AssertionError(f"{NETWORK}: JSON polling must release the sole HTTP parser slot")
    handle_client_start, handle_client_end = function_span(network, "BoundedWebServer::handleClient")
    handle_client_span = network[handle_client_start:handle_client_end]
    for marker in (
            "slot.client.fd() < 0",
            "slot.requests ? kKeepAliveBudgetMs : kRequestDeadlineMs",
            "kRequestDeadlineMs = 350U",
            "!slot.occupied || !slot.ready",
            "HttpHeaderReplayClient parserClient",
            "!preserveCurrentClient_ || !canPreserveCurrentClient()",
            "kReadBudgetPerClient = 1024U",
    ):
        if marker not in handle_client_span:
            raise AssertionError(
                f"{NETWORK}: bounded keep-alive lifecycle is missing {marker}")

    if "// STOP is a safety-idempotent command" not in sketch or \
            'printReply(true, "STOP_COOLING");' not in sketch:
        raise AssertionError(
            f"{SKETCH}: STOP must remain accepted when the controller is already safe")
    begin_candidate_start, begin_candidate_end = function_span(sketch, "recoveryNetworkTaskEntry")
    begin_candidate_body = sketch[begin_candidate_start:begin_candidate_end]
    if "currentMode == WIFI_MODE_APSTA && WiFi.status() != WL_CONNECTED" not in begin_candidate_body or \
            "stationReady = WiFi.mode(WIFI_AP_STA)" not in begin_candidate_body:
        raise AssertionError(
            f"{SKETCH}: AP-only candidate setup must add STA without disconnecting the recovery AP")

    for function_name in ("LocalNetworkApi::httpTask",):
        start, end = function_span(network, function_name)
        function_body = network[start:end]
        if "kTransientNetworkGraceMs" not in function_body:
            raise AssertionError(
                f"{NETWORK}: {function_name} must debounce transient Wi-Fi status loss")
    http_task_start, http_task_end = function_span(network, "LocalNetworkApi::httpTask")
    http_task_body = network[http_task_start:http_task_end]
    if "requestStartedMs" in http_task_body:
        raise AssertionError(
            f"{NETWORK}: a slow bounded request must not restart the listener and drop peers")
    logs_start, logs_end = function_span(network, "LocalNetworkApi::sendLogs")
    if "constexpr std::size_t kPageSize = 3U;" not in network[logs_start:logs_end]:
        raise AssertionError(f"{NETWORK}: log summaries must remain below the reliable HTTP response window")
    chunk_start, chunk_end = function_span(network, "LocalNetworkApi::sendWebUiChunk")
    chunk_span = network[chunk_start:chunk_end]
    handle_start, handle_end = function_span(network, "BoundedWebServer::handleClient")
    handle_span = network[handle_start:handle_end]
    if ("extraHeaders, closeConnection" not in chunk_span or
            'server_.header("Connection").equalsIgnoreCase("close")' not in chunk_span or
            "if (sent && !closeConnection)" not in chunk_span or
            "httpDiagClose(client);" not in chunk_span or
            "server_.preserveCurrentClient();" not in chunk_span or
            "!preserveCurrentClient_ || !canPreserveCurrentClient()" not in handle_span or
            "slot.requests ? kKeepAliveBudgetMs : kRequestDeadlineMs" not in handle_span):
        raise AssertionError(
            f"{NETWORK}: UI chunks must reuse one bounded keep-alive connection")
    forbidden_recipe_stack = (
        r"std::array<std::uint8_t,\s*coffeeroast::kRecipeRecordCapacity>\s+\w+\s*\{\}",
        r"coffeeroast::Recipe\s+\w+\s*\{\}",
        r"std::array<std::array<char,\s*kRecipeIdCapacity>,\s*"
        r"kMaximumStoredRecipes\s*\*\s*2U>\s+\w+\s*\{\}",
    )
    for pattern in forbidden_recipe_stack:
        if re.search(pattern, recipes):
            raise AssertionError(
                f"{RECIPES}: large recipe/recovery scratch must not live on task stacks")
    for member in ("artifactIds_{}", "recipeScratch_{}", "recordScratchA_{}", "recordScratchB_{}"):
        if member not in recipes_header:
            raise AssertionError(f"{RECIPES_HEADER}: missing bounded recipe scratch member {member}")

    handle_start, handle_end = function_span(sketch, "handleRecipeMutation")
    handle_recipe = sketch[handle_start:handle_end]
    if "RecipeMutationRequest request{}" in handle_recipe:
        raise AssertionError(
            f"{SKETCH}: CRR2 mutation request must not live on the HTTP task stack")
    for marker in (
            "RecipeMutationRequest& request = recipeApiRequestScratch",
            "RecipeAuthorizationDecision& decision = recipeAuthorizationDecisionScratch",
            "RecipeActivationCommit& commit = recipeActivationCommitScratch",
            "RecipeMutationRequest& request = recipeStorageRequestScratch",
            "RecipeAuthorizationDecision& decision = recipeStorageDecisionScratch",
            "coffeeroast::Recipe& previousStoredRecipe = recipeStoragePreviousScratch",
            "coffeeroast::Recipe& candidate = recipeStorageCandidateScratch",
            "RecipeActivationCommit& commit = recipeStorageCommitScratch"):
        if marker not in sketch:
            raise AssertionError(f"{SKETCH}: missing off-stack recipe transaction marker {marker}")
    upload_start, upload_end = function_span(network, "LocalNetworkApi::sendRecipeUpload")
    upload_span = network[upload_start:upload_end]
    if re.search(r"coffeeroast::Recipe\s+\w+\s*\{\}", upload_span):
        raise AssertionError(
            f"{NETWORK}: CRR2 upload decode must use bounded member scratch, not HTTP stack")
    if "recipeMutationHandler_(RecipeMutationAction::Upsert, id.data(), recipeResponse_," not in upload_span:
        raise AssertionError(f"{NETWORK}: recipe upload must use the member recipe scratch")

    if "COFFEEROAST_VALIDATED_AIRFLOW_INTERLOCK" in build_opt:
        raise AssertionError(f"{BUILD_OPT}: open-loop heating requires completed hardware airflow acceptance")
    if "COFFEEROAST_LOCAL_WEB_CONTROL" in build_opt:
        raise AssertionError(f"{BUILD_OPT}: unauthenticated local web control must not be a default build flag")
    if "-DCOFFEEROAST_PROTOTYPE_OPEN_LOOP_HEATING=1 -DCOFFEEROAST_LOCAL_WEB_CONTROL=1" not in build_script:
        raise AssertionError(
            f"{BUILD_SCRIPT}: direct local web control must remain confined to the explicit prototype build")
    assert_in_function(
        sketch,
        "controllerConfig",
        r"allowOpenLoopHeating\s*=\s*kOpenLoopHeatingAllowed",
        SKETCH,
        "controller heating authorization must use the explicit validated/prototype gate",
    )
    assert_in_function(
        sketch,
        "printInfo",
        r"fanFeedbackRequired.*?kOpenLoopHeatingAllowed\s*\?\s*\"false\"\s*:\s*\"true\"",
        SKETCH,
        "serial diagnostics must report feedback as optional whenever open-loop heating is enabled",
    )
    if not re.search(
            r"kOpenLoopHeatingAllowed\s*=\s*kAirflowInterlockValidated\s*\|\|\s*"
            r"kPrototypeOpenLoopHeating", sketch):
        raise AssertionError(
            f"{SKETCH}: open-loop prototype heating must remain behind an explicit build gate")
    for marker in (
        "config.thermalControl.feedForwardEnabled = true",
        "config.thermalControl.baseHeaterPercent = 30.0F",
        "config.thermalControl.heaterPercentPerTargetC = 0.30F",
        "config.thermalControl.targetReferenceC = 100.0F",
        "config.thermalControl.heaterPercentPerTargetRoRCPerMin = 0.45F",
        "config.thermalControl.overshootCorrectionPercentPerC = 1.00F",
        "config.thermalControl.rorFeedbackHorizonSeconds = 4.0F",
    ):
        if marker not in sketch:
            raise AssertionError(f"{SKETCH}: missing machine-owned roast controller marker {marker}")
    assert_in_function(
        sketch,
        "applyCalibrationOutput",
        r"heatAllowed\s*=.*?kOpenLoopHeatingAllowed",
        SKETCH,
        "calibration heater must use the same validated/prototype heating build gate as roasting",
    )
    if len(builtin_catalog) != 18 or len({entry.get("id") for entry in builtin_catalog}) != 18:
        raise AssertionError(f"{BUILTIN_CATALOG}: expected 18 unique built-in recipes")
    if builtin_header.count("PROGMEM = {") != 18:
        raise AssertionError(f"{BUILTIN_HEADER}: expected 18 generated PROGMEM records")
    if "kMaximumStoredRecipes = 32U" not in recipes_header:
        raise AssertionError(f"{RECIPES_HEADER}: recipe store must fit built-ins plus custom recipes")
    for marker in (
        "recipeDetailsDialog",
        "encodeRecipeRecord",
        "application/vnd.coffeeroast.recipe-record+hex",
        "/api/v1/auto-stop",
        "/api/v1/recipe/activate",
        "/api/v1/control/",
        "control('start')",
        "control('stop')",
        "/api/v1/control/lease/heartbeat",
        "/api/v1/recipes?offset=",
        "X-CoffeeRoast-Web",
        "localWeb:true",
    ):
        if marker not in device_web_ui:
            raise AssertionError(f"{DEVICE_WEB_UI}: missing direct-roast UI marker {marker}")
    if re.search(r"(?:setHeater|setFan|applyOutputs|PidController)", device_web_ui):
        raise AssertionError(f"{DEVICE_WEB_UI}: browser UI must not implement direct outputs or PID")
    if "let cards=ui.recipes.map" not in device_web_ui or "if(query)cards=cards.filter" not in device_web_ui:
        raise AssertionError(f"{DEVICE_WEB_UI}: an empty recipe search must render every installed recipe")
    if not re.search(
            r"collectHeaders\s*\(\s*collectedHeaders\s*,\s*"
            r"sizeof\s*\(\s*collectedHeaders\s*\)\s*/\s*"
            r"sizeof\s*\(\s*collectedHeaders\s*\[\s*0\s*\]\s*\)\s*\)", network):
        raise AssertionError(f"{NETWORK}: collected HTTP header count must follow the array size")
    if "LocalNetworkApi::localControlRequestAllowed" in network:
        raise AssertionError(
            f"{NETWORK}: authenticated clients must not be split by a route-level local-control scope")
    for function_name in ("LocalNetworkApi::startRecoveryWifiScan", "LocalNetworkApi::sendRecoveryWifiScan"):
        assert_in_function(
            network, function_name, r"wifiScanAuthorized", NETWORK,
            "WLAN discovery must use the zero-touch scan authorization path")
    assert_in_function(
        network, "LocalNetworkApi::wifiScanAuthorized",
        r"authenticatedClientHeader.*?recoveryApAvailable.*?provisioningAuthorized",
        NETWORK,
        "WLAN discovery must accept zero-touch clients while retaining recovery-AP fallback")
    if "wifiScanRequestRetry('/api/v1/wifi/scan'" not in device_web_ui:
        raise AssertionError(f"{DEVICE_WEB_UI}: WLAN scan must stay on its zero-touch request path")
    if "return await wifiScanRequest(path,options)" not in device_web_ui:
        raise AssertionError(
            f"{DEVICE_WEB_UI}: transient WLAN scan retries must preserve the zero-touch request helper")
    usb_self_start, usb_self_end = function_span(network, "LocalNetworkApi::usbSelfRequestAllowed")
    usb_self_gate = network[usb_self_start:usb_self_end]
    for marker in (
        'remote == IPAddress(127U, 0U, 0U, 1U)',
        'remote == WiFi.localIP()',
        'remote == WiFi.softAPIP()',
        'server_.header("X-CoffeeRoast-Web") == "1"',
    ):
        if marker not in usb_self_gate:
            raise AssertionError(
                f"{NETWORK}: USB self-request gate must remain bound to an own interface and explicit header ({marker})")
    local_web_start, local_web_end = function_span(network, "LocalNetworkApi::localWebRequestAllowed")
    local_web_gate = network[local_web_start:local_web_end]
    for marker in (
        'usbSelfRequestAllowed()',
        'config_.localWebControlEnabled',
        'WiFi.status() != WL_CONNECTED',
        'WiFi.subnetMask()',
    ):
        if marker not in local_web_gate:
            raise AssertionError(
                f"{NETWORK}: local web gate must retain station-subnet control and bounded USB self access ({marker})")
    assert_in_function(
        network,
        "LocalNetworkApi::authenticatedClientHeader",
        r"localWebRequestAllowed.*?local-web.*?return true",
        NETWORK,
        "same-subnet LAN access must use one fixed shared identity without pairing headers",
    )
    assert_not_in_function(
        network,
        "LocalNetworkApi::authenticatedClientHeader",
        r"X-CoffeeRoast-Web|Authorization",
        NETWORK,
        "open same-subnet LAN access must not require pairing or authorization headers",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::sendLeaseAcquire",
        r"sharedLocalWebClient.*?controlLease_\.token.*?validateAndRenew",
        NETWORK,
        "all LAN sessions must be able to recover and renew the one shared control lease",
    )
    if build_script.count("-DCOFFEEROAST_LOCAL_WEB_CONTROL=1") < 3:
        raise AssertionError(
            f"{BUILD_SCRIPT}: every ESP32 profile must enable the shared LAN control model")
    assert_in_function(
        network,
        "LocalNetworkApi::autoEnrolledBearerAuthenticated",
        r"autoEnrollmentEnabled.*?autoEnrollAuthenticateHandler_",
        NETWORK,
        "auto-enrolled bearer tokens must use the same authenticated route set as manual bearer tokens",
    )
    assert_not_in_function(
        network,
        "LocalNetworkApi::autoEnrolledBearerAuthenticated",
        r"localControlRequestAllowed|server_\.uri",
        NETWORK,
        "auto-enrolled bearer authentication must not apply route-specific privilege filtering",
    )
    for marker in ('\\"autoEnrollmentScope\\":\\"full-access\\"',
                   '\\"scope\\":\\"full-access\\"'):
        if marker not in network:
            raise AssertionError(f"{NETWORK}: unified enrollment scope marker missing: {marker}")
    if 'constexpr char kDomain[] = "full-access:v1:"' not in sketch:
        raise AssertionError(f"{SKETCH}: auto-enrolled full-access tokens need a distinct derivation domain")
    assert_not_in_function(
        network,
        "LocalNetworkApi::bearerAuthenticated",
        r"snapshotCopy",
        NETWORK,
        "bearer authentication must not copy the full API snapshot on large response routes",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::bearerAuthenticated",
        r"snapshot_\.pairingClients.*?clearSensitive",
        NETWORK,
        "bearer authentication must copy only the pairing registry and clear the temporary copy",
    )
    assert_not_in_function(
        network,
        "LocalNetworkApi::sendCalibrationAction",
        r"autoEnrolledBearerAuthenticated|restrictedLocalControl|REQUIRES_ADMIN",
        NETWORK,
        "calibration authorization must not distinguish manual, Android auto-enrolled, or local-web clients",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::sendCalibrationAction",
        r"machineCalibrationAlias.*?CalibrationMode::ThermalStep.*?MACHINE_CALIBRATION_REQUIRES_THERMAL_STEP.*?heaterPercent\s*!=\s*30U.*?durationSeconds\s*!=\s*45U.*?INVALID_MACHINE_CALIBRATION_PROGRAM",
        NETWORK,
        "the local machine-calibration alias must accept only the fixed 30-percent, 45-second thermal program",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::sendCalibrationAction",
        r"Duration-Mode.*?durationSeconds\s*>=\s*30U.*?durationSeconds\s*%\s*30U.*?unlimited\s*&&\s*!server_\.hasHeader",
        NETWORK,
        "fan diagnostics must use the 30-second allowlist, thermal calibration 45 seconds, and unlimited remains an explicit duration mode",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"nowMs\s*-\s*request\.deadlineMs.*?kOpenLoopHeatingAllowed.*?AirflowInterlockRequired",
        SKETCH,
        "queued heater diagnostics must expire and follow the same heating build policy as roasting",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"CalibrationApiAction::Abort.*?calibrationRunner\.abort.*?writeHeaterOutput\(false, 0\.0F, \"protection\"\).*?else if\s*\(\s*expired\s*\)",
        SKETCH,
        "diagnostic abort must force safe output before any request deadline rejection",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"CalibrationApiAction::PreviewStop.*?!fanPreviewActive.*?CalibrationMode::FanOnly.*?calibrationRunner\.abort",
        SKETCH,
        "preview stop must never abort a non-preview or thermal calibration runner",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"CalibrationApiAction::PreviewStart.*?unpersistedCalibration.*?calibrationPersistenceFailed.*?!unpersistedCalibration",
        SKETCH,
        "preview start must preserve a completed calibration whose persistence failed",
    )
    assert_in_function(
        sketch,
        "processRecipeAuthorizationRequests",
        r"isBuiltInRecipeId.*?RecipeStoreResult::BuiltInImmutable",
        SKETCH,
        "built-in recipes must be immutable in the authoritative mutation path",
    )
    assert_in_function(
        sketch,
        "handleCalibration",
        r"action\s*!=\s*CalibrationApiAction::Abort.*?leaseToken\s*==\s*0U.*?deadlineMs\s*=\s*millis\s*\(\s*\)\s*\+\s*1'500U",
        SKETCH,
        "diagnostic abort must remain available without lease and queued work needs a hard deadline",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::enrollmentClientAllowed",
        r"remoteIP.*?subnetMask.*?softAPIP",
        NETWORK,
        "zero-touch enrollment must require a directly attached LAN or recovery-AP client",
    )
    assert_in_function(
        sketch,
        "restoreOrCreateAutoEnrollSecret",
        r"bootloader_random_enable.*?esp_fill_random.*?bootloader_random_disable",
        SKETCH,
        "first-boot enrollment secret generation must explicitly enable hardware entropy",
    )
    assert_in_function(
        sketch,
        "processAutomaticRecoveryAp",
        r"WL_CONNECTED.*?recoveryApAutomatic.*?stopRecoveryAp.*?kWifiFallbackDelayMs.*?startRecoveryAp\s*\(\s*nowMs\s*,\s*true",
        SKETCH,
        "automatic fallback AP must close after reconnect and open only after the bounded outage delay",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"StartScan.*?command\.keepStation\s*\?\s*WIFI_AP_STA\s*:\s*WIFI_STA.*?scanNetworks",
        SKETCH,
        "WLAN scan must preserve an active recovery AP",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"StartAp.*?keepStation.*?WiFi\.mode\(WIFI_OFF\).*?vTaskDelay.*?"
        r"softAP.*?kRecoveryApMaximumClients.*?setSleep\(false\).*?"
        r"softAPIP.*?softAPSubnetMask",
        SKETCH,
        "recovery AP must expose deterministic IPv4/DHCP configuration and multiple client slots",
    )
    assert_not_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"softAPConfig",
        SKETCH,
        "recovery AP must keep the Arduino-ESP32 default SoftAP netif because reconfiguring it breaks DHCP on target hardware",
    )
    assert_not_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"esp_netif_dhcps_(?:start|stop|option)",
        SKETCH,
        "recovery AP must leave the DHCP lifecycle to Arduino-ESP32",
    )
    assert_not_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"WiFi\.mode\(mode\)",
        SKETCH,
        "softAP must own the AP-enable transition so DHCP starts against the final AP configuration",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"command\.openAp\s*\?\s*nullptr\s*:\s*command\.accessCode\.data\s*\(\s*\)",
        SKETCH,
        "automatic setup AP may be open while manual recovery APs retain WPA",
    )
    assert "command.openAp = automatic;" in sketch
    assert_in_function(
        network,
        "LocalNetworkApi::httpTask",
        r"allowDns.*?dnsServer_\.start.*?processNextRequest",
        NETWORK,
        "captive DNS must be owned and serviced by the HTTP task only",
    )
    assert_in_function(
        sketch,
        "setup",
        r"initializeRecipeLibraryOnWorker\s*\(\s*\).*?lastControlMs\s*=\s*millis\s*\(\s*\)\s*;.*?enableLoopWDT",
        SKETCH,
        "blocking setup migrations must reset the control-loop baseline before the watchdog starts",
    )
    assert_in_function(
        sketch,
        "initializeRecipeLibraryOnWorker",
        r"xTaskCreatePinnedToCore\s*\(\s*recipeInitializationTaskEntry\s*,.*?16384U",
        SKETCH,
        "LittleFS recipe migration must run on the dedicated 16 KiB worker stack",
    )
    assert_not_in_function(
        sketch,
        "setup",
        r"\bprintInfo\s*\(",
        SKETCH,
        "USB serial boot reporting can block setup when no host drains CDC output",
    )

    assert_confined(
        sketch,
        r"WiFi\.(?:mode|begin|disconnect|softAP|softAPConfig|softAPdisconnect|scanNetworks|scanDelete|setAutoReconnect|setHostname)\s*\(",
        {"recoveryNetworkTaskEntry", "restartWifiStationDriver", "connectWifi", "setup"},
        SKETCH,
    )
    assert_confined(
        sketch,
        r"preferences\.(?:putBytes|putUInt|putBool|remove|getBytes|getBytesLength|getUInt|getBool|isKey)\s*\(",
        {
            "restoreAutoStops",
            "persistAutoStopsLocked",
            "removePreferenceKey",
            "persistActiveRunContextStorage",
            "restoreActiveRunContext",
            "clearActiveRunContextStorage",
            "persistRecipe",
            "restorePersistedRecipe",
            "persistWifiCredentials",
            "restoreWifiCredentials",
            "restoreMqttConfig",
            "persistMqttConfig",
            "restoreTemperatureCorrection",
            "persistTemperatureCorrectionLocked",
            "restoreFanLimit",
            "persistFanLimitLocked",
            "restoreNormalCoolingFan",
            "persistNormalCoolingFanLocked",
            "restoreNormalCoolingFanPreferenceLocked",
            "restoreCalibrationRecord",
            "readCalibrationPreference",
            "writeCalibrationPreferenceLocked",
            "persistCalibrationStateLocked",
            "calibrationPersistenceTaskEntry",
            "writePairingRegistryLocked",
            "readPairingRegistryLocked",
            "removePairingTransactionLocked",
            "persistPairingTransaction",
            "promotePairingTransaction",
            "markPairingTransactionHandedOff",
            "finishPairingTransaction",
            "rollbackPairingTransaction",
            "recoverPairingTransaction",
            "restorePairingClients",
            "restoreOrCreateAutoEnrollSecret",
            "setup",
        },
        SKETCH,
    )

    assert_confined(
        network,
        r"ensureHttpTask\s*\(",
        {"LocalNetworkApi::initialize", "LocalNetworkApi::service",
         "LocalNetworkApi::ensureHttpTask"},
        NETWORK,
    )
    assert_in_function(
        sketch,
        "processRecoveryNetworkResults",
        r"RecoveryNetworkAction::BeginCandidate.*?"
        r"if\s*\(result\.recoveryTransition\s*&&\s*wifiConfigured\).*?"
        r"reconnectSavedWifi\s*\(\s*\)",
        SKETCH,
        "failed recovery WiFi candidate must enqueue rejoin of the last persisted network",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"RecoveryNetworkAction::BeginCandidate.*?"
        r"command\.recoveryTransition.*?WiFi\.disconnect\s*\(\s*false\s*,\s*false\s*\).*?"
        r"WiFi\.mode\s*\(\s*WIFI_AP_STA\s*\)",
        SKETCH,
        "recovery candidate testing must retain the recovery AP in AP+STA mode",
    )
    assert_in_function(
        sketch,
        "loop",
        r"processRoastLogging\s*\(\s*nowMs\s*,\s*previousState\s*,\s*output\s*\).*?"
        r"output\.state\s*==\s*coffeeroast::RoastState::Completed\s*&&\s*"
        r"!activeRunContextValid\s*&&\s*!runFinishQueued\s*&&\s*"
        r"!activeRunClearPending\s*&&\s*!runClearPersistencePending\s*&&\s*"
        r"controller\.acknowledgeCompleted\s*\(\s*\)",
        SKETCH,
        "READY must not be published before durable run cleanup finishes",
    )
    assert_in_function(
        sketch,
        "beginWifiTest",
        r"const bool fromRecovery = recoveryApActive;.*?"
        r"command\.recoveryTransition = fromRecovery;.*?"
        r"wifiCandidateFromRecovery = fromRecovery;.*?"
        r"if \(fromRecovery\) recoveryCandidateStartPending = true;.*?"
        r"else wifiCandidateStartPending = true;",
        SKETCH,
        "serial WiFi candidates admitted during recovery must preserve AP+STA ownership",
    )
    assert_not_in_function(
        sketch,
        "processRecoveryNetworkResults",
        r"RecoveryNetworkAction::BeginCandidate.*?clearRecoveryApState\s*\(",
        SKETCH,
        "starting a recovery candidate must not discard the active recovery AP",
    )
    assert_in_function(
        sketch,
        "processWifiPersistenceResults",
        r"result\.success.*?wifiConfigured\s*=\s*true.*?stopRecoveryAp\s*\(\s*\)",
        SKETCH,
        "recovery AP may stop only after candidate persistence succeeds",
    )
    assert_in_function(
        sketch,
        "processRecoveryButton",
        r"!wifiCandidateFromRecovery",
        SKETCH,
        "recovery AP lifetime must not expire during candidate test or persistence",
    )
    assert_in_function(
        sketch,
        "recoveryQuiescent",
        r"!recoveryApStopPending",
        SKETCH,
        "recovery WiFi requests must be rejected while AP shutdown is pending",
    )
    assert_in_function(
        sketch,
        "pairingPersistenceTaskEntry",
        r"persistPairingTransaction\s*\(\s*request\.previous\s*,\s*request\.candidate\s*\).*?"
        r"promotePairingTransaction\s*\(\s*\)",
        SKETCH,
        "pairing candidates must be staged before promotion to the production registry",
    )
    assert_in_function(
        sketch,
        "pairingPersistenceTaskEntry",
        r"promotePairingTransaction\s*\(\s*\).*?"
        r"markPairingTransactionHandedOff\s*\(\s*\).*?"
        r"PairingExchangeResponse::Stage::Final.*?"
        r"xQueueSend\s*\(\s*pairingExchangeResponseQueue",
        SKETCH,
        "pairing commit must be durable before final token success is delivered",
    )
    assert_not_in_function(
        sketch,
        "pairingPersistenceTaskEntry",
        r"persistPairingClients\s*\(\s*request\.candidate\s*\)",
        SKETCH,
        "pairing worker must not write an undisclosed candidate directly to production NVS",
    )
    assert_not_in_function(
        sketch,
        "pairingPersistenceTaskEntry",
        r"xQueueSend\s*\([^;]*portMAX_DELAY",
        SKETCH,
        "pairing worker result delivery must be deadline bounded",
    )
    for worker_name in (
        "runPersistenceTaskEntry",
        "wifiPersistenceTaskEntry",
        "recoveryNetworkTaskEntry",
    ):
        assert_not_in_function(
            sketch,
            worker_name,
            r"xQueueSend\s*\([^;]*portMAX_DELAY",
            SKETCH,
            f"{worker_name} result delivery must be deadline bounded",
        )
    assert_in_function(
        sketch,
        "setup",
        r"recoverPairingTransaction\s*\(\s*\).*?restorePairingClients\s*\(\s*\)",
        SKETCH,
        "boot must reconcile incomplete pairing transactions before restoring clients",
    )
    assert_in_function(
        sketch,
        "processRecoveryNetworkResults",
        r"RecoveryNetworkAction::Disconnect.*?result\.success.*?"
        r"queueWifiPersistence\s*\(\s*WifiPersistenceAction::Remove\s*\)",
        SKETCH,
        "wifi.forget must erase driver state before removing persisted credentials",
    )
    assert_not_in_function(
        sketch,
        "processWifiPersistenceResults",
        r"command\.action\s*=\s*RecoveryNetworkAction::Disconnect",
        SKETCH,
        "wifi persistence success must not acknowledge forget before driver erase",
    )
    assert_in_function(
        sketch,
        "loop",
        r"processWorkerDeliveryFailures\s*\(\s*nowMs\s*\).*?"
        r"processNetworkControlRequests\s*\(\s*nowMs\s*\)",
        SKETCH,
        "worker delivery faults must latch safe state before queued controls execute",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::sendControl",
        r"controlHandler_\s*\(\s*action\s*,\s*clientId\.data\(\)\s*,\s*leaseToken\s*,\s*"
        r"usbSelfRequestAllowed\s*\(\s*\)\s*\)",
        NETWORK,
        "queued control callback must carry authenticated client, lease identity, and bounded USB provenance",
    )

    assert_in_function(
        sketch,
        "processNetworkControlRequests",
        r"validateQueuedControl\s*\(\s*request\.clientId\.data\(\)\s*,\s*"
        r"request\.leaseToken\s*\).*?executeNetworkControl\s*\(\s*request\.action\s*,\s*"
        r"request\.usbSelfRequest\s*\)",
        SKETCH,
        "non-stop controls must revalidate lease identity and carry bounded USB provenance immediately before execution",
    )
    assert_in_function(
        sketch,
        "processNetworkControlRequests",
        r"safetyStop\s*=\s*request\.action\s*==\s*coffeeroast::ControlAction::Stop.*?"
        r"\(\s*safetyStop\s*\|\|\s*!expired\s*\).*?executeNetworkControl",
        SKETCH,
        "an authenticated safety stop must execute even after queue-delay expiry",
    )
    fan_mode_switch = re.search(
        r"bool\s+configureFanOutputMode\s*\([^;]*?\)\s*\{.*?"
        r"analogWrite\s*\(\s*kPwmFanPin\s*,\s*0\s*\).*?"
        r"ledcDetach\s*\(\s*kEscSignalPin\s*\).*?"
        r"digitalWrite\s*\(\s*kPwmFanPin\s*,\s*LOW\s*\).*?"
        r"digitalWrite\s*\(\s*kEscSignalPin\s*,\s*LOW\s*\).*?"
        r"ledcAttach\s*\(\s*kEscSignalPin",
        sketch, re.DOTALL)
    if fan_mode_switch is None:
        raise AssertionError(
            f"{SKETCH}: fan mode changes must disable both paths before enabling ESC throttle")
    esc_resolution = re.search(
        r"kEscPwmResolutionBits\s*=\s*(\d+)U", sketch)
    if esc_resolution is None or int(esc_resolution.group(1)) > 14:
        raise AssertionError(
            f"{SKETCH}: ESP32-S3 ESC LEDC resolution must not exceed 14 bits")
    pwm_ramp = re.search(r"kPwmFanRampPercentPerSecond\s*=\s*([0-9.]+)F", sketch)
    esc_ramp = re.search(r"kEscFanRampPercentPerSecond\s*=\s*([0-9.]+)F", sketch)
    if pwm_ramp is None or esc_ramp is None or float(esc_ramp.group(1)) < 5.0 * float(pwm_ramp.group(1)):
        raise AssertionError(
            f"{SKETCH}: ESC topology must use a strongly accelerated topology-specific slew")
    assert_in_function(sketch, "updateFan",
        r"configuredFanCeilingPercent.*?clampFanOutput\(requestedPercent, ceiling\).*?"
        r"fanRampedPercent = coffeeroast::clampFanOutput.*?writeEscPercent.*?fanPwmDuty",
        SKETCH, "all fan paths must clamp before slew and use floor-quantized final writers")
    assert_in_function(sketch, "writeEscPercent", r"fanEscDuty.*?ledcWrite", SKETCH,
                       "ESC output must use the exact ceiling-aware quantizer")
    assert_confined(sketch, r"persistFanLimitLocked\(",
                    {"persistFanLimitLocked", "calibrationPersistenceTaskEntry"}, SKETCH)
    assert_confined(sketch, r"restoreFanLimit\(", {"restoreFanLimit", "setup"}, SKETCH)

    assert_in_function(
        sketch,
        "updateFan",
        r"fanControlMode\s*==\s*coffeeroast::FanControlMode::EscServoPwmOpenLoop.*?"
        r"writeEscPercent.*?analogWrite\s*\(\s*kPwmFanPin",
        SKETCH,
        "runtime fan output must drive exactly the selected topology",
    )
    for marker in ("kFanControlModePreferenceKey", "X-Fan-Control-Mode",
                   "esc-servo-pwm-open-loop"):
        if marker not in sketch and marker not in network:
            raise AssertionError(f"fan control mode contract is missing {marker}")
    if "WebSocketsServer webSocketServer_{81}" not in network_header:
        raise AssertionError(f"{NETWORK}: control and telemetry need a listener independent of HTTP")
    assert_in_function(
        network,
        "LocalNetworkApi::ensureHttpTask",
        r'xTaskCreatePinnedToCore\s*\(\s*httpTaskEntry\s*,\s*"coffeeroast-http".*?this\s*,\s*2U',
        NETWORK,
        "the combined HTTP/WebSocket service must remain off the control loop",
    )
    http_task_start, http_task_end = function_span(network, "LocalNetworkApi::httpTask")
    http_task_span = network[http_task_start:http_task_end]
    if "server_.handleClient();" not in http_task_span or \
            "webSocketServer_.loop();" not in http_task_span or \
            http_task_span.index("server_.handleClient();") > http_task_span.index("webSocketServer_.loop();"):
        raise AssertionError(
            f"{NETWORK}: HTTP and WebSocket parsers must be serviced serially by the network task")
    assert_in_function(
        network,
        "LocalNetworkApi::handleWebSocketEvent",
        r"remoteIP\s*\(\s*client\s*\).*?subnetMask.*?"
        r"liveCount\s*>=\s*WEBSOCKETS_SERVER_CLIENT_MAX\s*-\s*1U.*?executePriorityControl",
        NETWORK,
        "the LAN-scoped priority channel must reserve one socket and dispatch through the control queue",
    )
    assert_in_function(
        sketch,
        "handleNetworkControl",
        r"xSemaphoreTake\s*\(\s*networkControlRpcMutex.*?xQueueReceive\s*\(\s*networkControlResponseQueue",
        SKETCH,
        "concurrent HTTP and priority-control RPCs must not consume each other's responses",
    )
    if "priorityControl(action,requestId)" not in device_web_ui or \
            "socket.send('CONTROL '+action+' '+requestId)" not in device_web_ui:
        raise AssertionError(f"{DEVICE_WEB_UI}: UI controls must use the priority channel before HTTP fallback")
    assert_in_function(
        recipes,
        "RecipeStore::recoverArtifactsLocked",
        r"targetExists\s*&&\s*decodeFile\s*\(\s*target\s*,.*?\).*?"
        r"decodeFile\s*\(\s*temporary\s*,.*?\).*?"
        r"decodeFile\s*\(\s*backup\s*,",
        RECIPES,
        "recipe recovery must validate target, then temporary, then backup before cleanup",
    )
    assert_confined(
        sketch,
        r"roastLogStore\.retryInterruptedRecovery\s*\(",
        {"runPersistenceTaskEntry"},
        SKETCH,
    )
    assert_in_function(
        sketch,
        "loop",
        r"processInterruptedRunRecovery\s*\(\s*nowMs\s*\).*?"
        r"processNetworkControlRequests\s*\(\s*nowMs\s*\)",
        SKETCH,
        "interrupted-run recovery must remain fault-gated before queued controls execute",
    )
    assert_in_function(
        sketch,
        "setup",
        r"watchdogResetDetected\s*\(\s*\).*?controller\.boot\s*\(.*?"
        r"emergencyFault\s*\(\s*coffeeroast::FaultCode::ControlLoopStall\s*\)",
        SKETCH,
        "watchdog reboot must latch CONTROL_LOOP_STALL before services start",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"validateQueuedControl\s*\(\s*request\.clientId\.data\(\)\s*,\s*"
        r"request\.leaseToken\s*\).*?calibrationRunner\.start\s*\(",
        SKETCH,
        "calibration start must revalidate lease identity in the control loop",
    )
    assert_in_function(
        sketch,
        "processCalibrationRequests",
        r"calibrationRunner\.start\s*\(.*?request\.confirmations\.mode\s*\)",
        SKETCH,
        "calibration mode must cross the queue and be selected by the control loop",
    )
    if '"X-Calibration-Mode"' not in network or "INVALID_CALIBRATION_MODE" not in network:
        raise AssertionError("calibration API must require an explicit bounded mode header")
    assert_in_function(
        sketch,
        "applyCalibrationOutput",
        r"CalibrationPhase::Heating.*?currentSensorOk\s*\(\s*nowMs\s*\).*?"
        r"demand\s*<=\s*50\.0F.*?writeHeaterOutput\(heaterOn, demand, \"diagnostic\"\)",
        SKETCH,
        "calibration heater must require heating phase, a current sensor and bounded demand",
    )
    assert_in_function(
        sketch,
        "loop",
        r"deltaMs\s*>\s*kControlLoopStallMs.*?calibrationRunner\.abort\s*\(\s*\).*?"
        r"FaultCode::ControlLoopStall",
        SKETCH,
        "control-loop stalls must abort calibration before latching the stall fault",
    )
    for route in ("/api/v1/calibration", "/api/v1/calibration/start",
                  "/api/v1/calibration/supervise", "/api/v1/calibration/abort"):
        if route not in network:
            raise AssertionError(f"missing authenticated calibration route: {route}")
    assert_in_function(
        ota_installer,
        "OtaInstaller::begin",
        r"ensureVerifier\s*\(\s*\).*?Update\.installSignature\s*\(\s*imageVerifier_\.get\(\)\s*\).*?"
        r"Update\.begin\s*\(\s*manifest\.signedImageSize",
        OTA_INSTALLER,
        "image signature verifier must be installed before OTA flash begins",
    )
    assert_in_function(
        ota_installer,
        "OtaInstaller::finish",
        r"constantTimeEqual\s*\(.*?manifest_\.signedImageSha256.*?\).*?"
        r"Update\.end\s*\(\s*false\s*\)",
        OTA_INSTALLER,
        "bound signed-image digest must match before updater signature finalization",
    )
    assert_in_function(
        sketch,
        "processOtaLifecycleRequests",
        r"validateQueuedControl\s*\(.*?validateOtaRequest\s*\(.*?otaActive\s*=\s*true",
        SKETCH,
        "OTA must revalidate the lease and policy before claiming output ownership",
    )
    assert_in_function(
        sketch,
        "loop",
        r"processOtaBootValidation\s*\(\s*nowMs\s*\).*?"
        r"processOtaLifecycleRequests\s*\(\s*nowMs\s*\).*?"
        r"processCalibrationRequests\s*\(\s*nowMs\s*\).*?"
        r"processNetworkControlRequests\s*\(\s*nowMs\s*\)",
        SKETCH,
        "OTA safety gates must execute before calibration and normal controls",
    )
    assert_confined(
        sketch,
        r"esp_ota_mark_app_(?:valid_cancel_rollback|invalid_rollback_and_reboot)\s*\(",
        {"otaBootTaskEntry", "rollbackPendingOtaBootEarly"},
        SKETCH,
    )
    if "static_assert(kBootloaderRollbackEnabled" not in sketch:
        raise AssertionError(
            f"{SKETCH}: production target must fail compilation without bootloader rollback")
    if build_script.count('verify_rollback_hook "$ARDUINO_') != 3 or 'symbol_type' not in build_script:
        raise AssertionError(
            f"{BUILD_SCRIPT}: every ESP32 profile must link-check the strong rollback-defer hook")
    if not re.search(r'extern\s+"C"\s+bool\s+verifyRollbackLater\s*\(\s*\)\s*\{\s*return\s+true\s*;',
                     ota_rollback_hooks, re.DOTALL):
        raise AssertionError(
            f"{OTA_ROLLBACK_HOOKS}: Arduino init must defer PENDING_VERIFY confirmation to the application health gate")
    assert_in_function(
        sketch,
        "setup",
        r"forceSafePins\s*\(\s*\).*?initializeOtaBootValidation\s*\(\s*millis\s*\(\s*\)\s*\).*?"
        r"enableLoopWDT\s*\(\s*\).*?preferences\.begin.*?roastLogStore\.begin.*?"
        r"networkApi\.initialize",
        SKETCH,
        "pending-verify detection and watchdog must precede storage and network setup",
    )
    if sketch.count("initializeOtaBootValidation(millis())") != 1:
        raise AssertionError(
            f"{SKETCH}: pending-verify state must be detected exactly once at early setup")
    assert_in_function(
        sketch,
        "feedPendingOtaSetupWatchdog",
        r"rtcLoopPhase\s*=\s*phase.*?feedLoopWDT\s*\(\s*\)",
        SKETCH,
        "pending OTA setup guard must preserve a breadcrumb and feed the loop watchdog",
    )
    assert_in_function(
        sketch,
        "processOtaLifecycleRequests",
        r"context\.rollbackEnabled\s*=\s*kBootloaderRollbackEnabled\s*&&\s*"
        r"esp_ota_get_app_partition_count\s*\(\s*\)\s*>=\s*2U",
        SKETCH,
        "OTA authorization must require both bootloader rollback and two application slots",
    )
    assert_not_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"RecoveryNetworkAction::BeginCandidate\s*:\s*\{(?:(?!break;).)*softAPdisconnect",
        SKETCH,
        "normal Wi-Fi candidate transitions must not race an absent SoftAP teardown",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"RecoveryNetworkAction::BeginCandidate.*?WiFi\.setSleep\s*\(\s*false\s*\).*?"
        r"RecoveryNetworkAction::ConnectSaved.*?WiFi\.setSleep\s*\(\s*false\s*\)",
        SKETCH,
        "station connections must disable modem sleep for deterministic local reachability",
    )
    assert_in_function(
        sketch,
        "recoveryNetworkTaskEntry",
        r"RecoveryNetworkAction::BeginCandidate.*?restartWifiStationDriver\s*\(\s*\).*?"
        r"RecoveryNetworkAction::ConnectSaved.*?restartWifiStationDriver\s*\(\s*\)",
        SKETCH,
        "station reconnects must use the mode-transition-aware driver reset",
    )
    assert_in_function(
        sketch,
        "connectWifi",
        r"restartWifiStationDriver\s*\(\s*\).*?WiFi\.setHostname.*?WiFi\.begin",
        SKETCH,
        "boot-time station connection must clear stale driver state before begin",
    )
    assert_in_function(
        sketch,
        "restartWifiStationDriver",
        r"WiFi\.disconnect\s*\(\s*false\s*,\s*true\s*\).*?"
        r"while\s*\(\s*WiFi\.status\s*\(\s*\)\s*==\s*WL_CONNECTED.*?"
        r"WiFi\.mode\s*\(\s*WIFI_STA\s*\).*?"
        r"WiFi\.getMode\s*\(\s*\)\s*!=\s*WIFI_MODE_STA.*?WiFi\.setSleep",
        SKETCH,
        "station reconnect must preserve the STA netif and await disconnect/mode completion",
    )
    assert_not_in_function(
        sketch,
        "restartWifiStationDriver",
        r"WiFi\.disconnect\s*\(\s*true\s*,",
        SKETCH,
        "station reconnect must not destroy and immediately recreate the STA netif",
    )
    assert_not_in_function(
        sketch,
        "printWifiProbe",
        r"\.connect\s*\(",
        SKETCH,
        "serial Wi-Fi diagnostics run on loopTask and must not perform blocking network I/O",
    )
    if re.search(
            r"suspendForNetworkReconfiguration.*?networkReconfigurationRequested_\s*=\s*true.*?"
            r"httpNetworkQuiesced_.*?webSocketNetworkQuiesced_",
            network, re.DOTALL) is None:
        raise AssertionError(
            f"{NETWORK}: Wi-Fi mode changes must quiesce HTTP/WebSocket network owners first")

    assert_in_function(
        network,
        "LocalNetworkApi::ensureHttpTask",
        r'xTaskCreatePinnedToCore\s*\(\s*httpTaskEntry\s*,\s*"coffeeroast-http"\s*,\s*8192U',
        NETWORK,
        "HTTP task must retain the TCP-heap-compatible 8 KiB stack budget",
    )
    bootstrap_start, bootstrap_end = function_span(network, "LocalNetworkApi::sendWebUi")
    bootstrap = network[bootstrap_start:bootstrap_end]
    for marker in (
        "kUiBootstrapBytes",
        "let b",
        "cache:'no-store'",
        "AbortSignal.",
        "timeout(5000)",
        "byteLength==+r.headers.get(",
        "setTimeout(q,100*(t+1))",
        "if(!b)throw 0",
        "DecompressionStream",
    ):
        if marker not in bootstrap:
            raise AssertionError(
                f"{NETWORK}: robust browser UI bootstrap is missing {marker}")
    assert_in_function(
        network,
        "LocalNetworkApi::httpTask",
        r"server_\.handleClient\s*\(\s*\)",
        NETWORK,
        "the HTTP worker must service the synchronous server",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::httpTask",
        r"server_\.handleClient\s*\(\s*\).*?server_\.client\s*\(\s*\).*?"
        r"pendingClient\.available\s*\(\s*\)\s*>\s*0.*?kHttpIdleClientDeadlineMs.*?"
        r"pendingClient\.stop\s*\(\s*\)",
        NETWORK,
        "the serialized HTTP worker must evict accepted clients that send no request bytes within a bounded deadline",
    )
    if re.search(r"\bmdnsTask\b|coffeeroast-mdns|\bMDNS\.|ESPmDNS|\bNetworkUDP\b|beginMulticast\s*\(|parsePacket\s*\(", network):
        raise AssertionError(
            f"{NETWORK}: discovery must not introduce a parallel Arduino multicast owner")
    assert_in_function(
        network, "LocalNetworkApi::httpTask",
        r"discovery_\.update\(millis\(\), !networkReconfigurationRequested && requested &&"
        r"\s*httpRunning && stationConnected && !recoveryActive,.*?"
        r"mdnsRunning_ = discovery_\.running\(\);.*?"
        r"httpNetworkQuiesced_ = networkReconfigurationRequested && !running_ &&"
        r"\s*!dnsRunning_ && !mdnsRunning_",
        NETWORK, "discovery must be owned and quiesced by the HTTP worker")
    if network.count("discovery_.update(") != 1:
        raise AssertionError("discovery must have exactly one network-task owner")
    if 'char wifiHostname[32]{"coffeeroast"}' not in sketch:
        raise AssertionError("fixed station/mDNS hostname must be coffeeroast")
    for marker in ('std::snprintf(uniqueNetworkName, sizeof(uniqueNetworkName), "coffeeroast-%06lx"',
                   "std::strrchr(uniqueNetworkName, '-')",
                   'std::snprintf(stableDeviceId, sizeof(stableDeviceId), "cr-%012llx"'):
        if marker not in sketch:
            raise AssertionError("unique device/recovery identity must be preserved: " + marker)
    if re.search(r"mqttBridge\.begin\([^;]*wifiHostname", sketch):
        raise AssertionError("fixed hostname must not replace unique MQTT identity")
    assert_in_function(
        network,
        "LocalNetworkApi::sendCalibrationAction",
        r"SmallJsonBuffer\s+json",
        NETWORK,
        "output-test responses must not place the general 2 KiB JSON buffer on the HTTP stack",
    )

    assert_in_function(
        sketch,
        "otaBootSelfTestHealthy",
        r"safeState.*?fanCeiling\s*=\s*configuredFanCeilingPercent\s*\(\s*\).*?"
        r"safeOutputs\s*=\s*!output\.heaterOn.*?output\.heaterDemandPercent\s*<=\s*0\.001F.*?"
        r"output\.fanDemandPercent\s*<=\s*0\.001F.*?std::isfinite\s*\(fanAppliedPercent\).*?"
        r"fanAppliedPercent\s*>=\s*std::max\s*\(0\.0F,\s*fanCeiling\s*-\s*1\.0F\).*?"
        r"fanAppliedPercent\s*<=\s*fanCeiling.*?"
        r"storageHealthy.*?WiFi\.status\s*\(\s*\)\s*==\s*WL_CONNECTED"
        r".*?networkApi\.running\s*\(\s*\).*?currentSensorOk",
        SKETCH,
        "candidate confirmation must require heater-off, ceiling-bounded cooling (including unconfigured zero), storage, sensor and station health",
    )
    assert_in_function(
        sketch,
        "processOtaBootValidation",
        r"kOtaBootValidationDeadlineMs.*?!otaBootSelfTestHealthy.*?otaBootHealthySinceMs\s*=\s*0U"
        r".*?kOtaBootHealthHoldMs.*?OtaBootCommand::MarkValid",
        SKETCH,
        "candidate confirmation must be deadline-bounded and continuously healthy before MarkValid",
    )
    assert_in_function(
        sketch,
        "processOtaBootValidation",
        r"otaBootCommandPending.*?kOtaBootWorkerDeadlineMs.*?ESP_OTA_IMG_VALID.*?"
        r"requestOtaRollbackOrRestart|otaBootCommandPending.*?kOtaBootWorkerDeadlineMs.*?ESP\.restart",
        SKETCH,
        "lost OTA boot-worker results must resolve from partition state or reboot fail-closed",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::sendDevice",
        r"liveListenerReady.*?webSocketRunning_.*?liveTaskReady.*?liveListenerReady",
        NETWORK,
        "liveTaskReady must report bound WebSocket listener state, not task allocation",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::receiveOtaUpload",
        r"readIdentifierHeader\s*\(\s*\"X-Client-Id\".*?readLeaseToken.*?"
        r"authenticatedClientHeader.*?validateQueuedControl.*?"
        r"!directTokenAuthenticated\s*&&\s*!leaseAuthenticated",
        NETWORK,
        "multipart OTA must accept the short-lived client-bound lease obtained with any valid token",
    )
    assert_in_function(
        network,
        "LocalNetworkApi::receiveOtaUpload",
        r"imageFinished.*?otaLifecycleHandler_\s*\(\s*OtaLifecycleAction::Complete.*?"
        r"otaUploadCompleted_\s*=\s*otaPolicyError_\s*==.*?503",
        NETWORK,
        "OTA upload success must require acknowledged lifecycle completion and reboot scheduling",
    )
    for marker in ("otaRollbackBuildCapable", "otaRollbackHilVerified",
                   "otaBootValidationPending", "bootValidationPending",
                   "bootloader-pending-verify", "rollbackBuildCapable",
                   "rollbackHilVerified"):
        if marker not in network:
            raise AssertionError(f"{NETWORK}: missing truthful OTA rollback capability field {marker}")
    for route in ("/api/v1/ota",):
        if route not in network:
            raise AssertionError(f"missing authenticated OTA route: {route}")
    assert_in_function(
        network,
        "LocalNetworkApi::sendTelemetry",
        r"TelemetryPage\s+page.*?pageAfter\s*\(\s*afterSequence\s*\)",
        NETWORK,
        "telemetry responses must snapshot only the bounded four-sample page",
    )
    assert_not_in_function(
        network,
        "LocalNetworkApi::sendTelemetry",
        r"TelemetryHistory\s+history",
        NETWORK,
        "copying the complete 120-sample history on the HTTP task stack reboots the ESP32",
    )
    if "esp_mqtt_client_subscribe" in mqtt_bridge or "/command" in mqtt_bridge:
        raise AssertionError("MQTT bridge must remain publish-only; remote commands are forbidden")
    assert_in_function(
        sketch,
        "updateMqttTelemetry",
        r"mqttBridge\.update\s*\(\s*telemetry\s*\)",
        SKETCH,
        "control loop may only copy MQTT telemetry into the bridge handoff",
    )
    for route in ("/api/v1/mqtt",):
        if route not in network:
            raise AssertionError(f"missing authenticated MQTT configuration route: {route}")
    print("adapter boundary checks passed")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(error, file=sys.stderr)
        raise SystemExit(1)
