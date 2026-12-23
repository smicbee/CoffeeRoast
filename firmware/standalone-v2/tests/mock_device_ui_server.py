#!/usr/bin/env python3
"""Loopback-only mock for visual QA of the embedded CoffeeRoast device UI."""

from __future__ import annotations

import argparse
import json
import math
import struct
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

STANDALONE = Path(__file__).resolve().parents[1]
SOURCE = STANDALONE / "web" / "device-ui.html"
CATALOG = STANDALONE / "web" / "builtin-recipes.json"
TOKEN = "a" * 64
LEASE = "0123456789abcdef"

catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
html = SOURCE.read_text(encoding="utf-8").replace(
    "__BUILTIN_RECIPE_CATALOG__", json.dumps(catalog, ensure_ascii=False, separators=(",", ":"))
)
recipes = [
    {"id": item["id"], "revision": 20260802, "pointCount": 101,
     "durationMs": item["durationMs"], "active": item["id"] == "filter-origin"}
    for item in catalog
]
recipe_records: dict[str, bytes] = {}


def encode_mock_recipe(duration_ms: int, point_count: int = 8) -> bytes:
    point_count = max(2, min(128, point_count))
    payload = bytearray(b"CRR1")
    payload.extend(struct.pack("<HHHHIffffIff", 1, 1, point_count, 0, 20260804,
                               1.5, 0.7, 3.55, 0.25, 40_000, -5000.0, 5000.0))
    for index in range(point_count):
        fraction = index / (point_count - 1)
        payload.extend(struct.pack("<Iff", round(duration_ms * fraction),
                                   25.0 + 185.0 * fraction ** 0.68, 70.0 + 15.0 * fraction))
    payload.extend(struct.pack("<I", zlib.crc32(payload) & 0xFFFFFFFF))
    return bytes(payload)


def decode_recipe_layout(record: bytes) -> tuple[int, int]:
    if len(record) < 72:
        raise ValueError
    point_count = struct.unpack_from("<H", record, 8)[0]
    if point_count < 2:
        raise ValueError
    if record[:4] == b"CRR1" and struct.unpack_from("<H", record, 4)[0] == 1:
        point_offset = 44
    elif record[:4] == b"CRR2" and struct.unpack_from("<H", record, 4)[0] == 2:
        point_offset = 48 + struct.unpack_from("<H", record, 44)[0] + struct.unpack_from("<H", record, 46)[0]
    else:
        raise ValueError
    if len(record) != point_offset + 12 * point_count + 4:
        raise ValueError
    return point_count, point_offset


for recipe_summary in recipes:
    recipe_records[recipe_summary["id"]] = encode_mock_recipe(
        int(recipe_summary["durationMs"]), int(recipe_summary["pointCount"])
    )

state = {"phase": "READY", "active": "filter-origin", "started": time.monotonic(), "sequence": 0,
         "calibration": "IDLE", "fan_preview": False, "fan_preview_target": 0.0,
         "calibration_source": "MEASURED", "roast_elapsed": 0, "finished_process": 0}
calibration_values = {"beanMassG": 100, "startFanPercent": 70.0,
                      "kp": 1.25, "ki": 0.5, "kd": 2.75,
                      "fanControlMode": "pwm-open-loop"}
auto_stops: dict[str, dict[str, object]] = {}
mock_run_id = "088f2f49556d0694"
mock_frames = []
for index in range(327):
    elapsed_ms = min(max(0, (index - 15) * 1_000), 295_355)
    roasting = 15 <= index < 311
    cooling = 311 <= index < 326
    temperature = (25.0 + 0.47 * min(index, 300) if not cooling
                   else 166.0 - 1.5 * (index - 311))
    target = 0.0 if not roasting else 50.0 + 0.43 * (index - 15)
    mock_frames.append({
        "seq": index,
        "type": "START" if index == 0 else ("FINISH" if index == 326 else "SAMPLE"),
        "deviceTimeMs": 424_752 + index * 1_000,
        "elapsedMs": elapsed_ms,
        "state": "PREHEAT" if index < 15 else ("ROASTING" if roasting else ("COOLING" if cooling else "COMPLETED")),
        "temperatureC": round(0.0 if index == 326 else temperature, 2),
        "targetC": round(target, 2),
        "heaterPermille": 700 if roasting else 0,
        "heaterOn": roasting,
        "fanAppliedPermille": 700 if index < 311 else (1000 if cooling else 0),
        "fault": "NONE",
        "endReason": "USER_STOPPED" if index == 326 else "NONE",
        "recipeId": "1200-1500m-rest" if index == 0 else "",
    })


def encode_log_frame(frame: dict[str, Any]) -> bytes:
    type_values = {"START": 1, "SAMPLE": 2, "SAFETY_EVENT": 3, "FINISH": 4, "CONTROL_END": 5}
    state_values = {name: index for index, name in enumerate(
        ["IDLE", "READY", "PREHEAT", "ROASTING", "PAUSED", "INTERRUPTED", "COOLING", "COMPLETED", "FAULT"])}
    reason_values = {"NONE": 0, "RECIPE_COMPLETED": 1, "USER_STOPPED": 2, "FAULT": 3,
                     "INTERRUPTED": 4, "PAUSE_TIMEOUT": 5, "AUTO_STOPPED": 6}
    flags = (1 if frame.get("heaterOn") else 0) | 2
    payload = bytearray(b"CRLG")
    payload.extend(struct.pack("<HBBIQ", 2, type_values[str(frame["type"])], flags,
                               int(frame["seq"]), int(mock_run_id, 16)))
    payload.extend(struct.pack("<IIIiiHHHBBBB", int(frame["deviceTimeMs"]), int(frame["elapsedMs"]), 0,
                               round(float(frame["temperatureC"]) * 1000), round(float(frame["targetC"]) * 1000),
                               int(frame["heaterPermille"]), int(frame.get("fanAppliedPermille", 0)),
                               int(frame.get("fanAppliedPermille", 0)), state_values[str(frame["state"])], 0,
                               reason_values[str(frame["endReason"])], 0))
    payload.extend(b"mock\0".ljust(17, b"\0"))
    payload.extend(str(frame.get("recipeId", "")).encode()[:24].ljust(25, b"\0"))
    assert len(payload) == 92
    payload.extend(struct.pack("<I", zlib.crc32(payload) & 0xFFFFFFFF))
    return bytes(payload)
wifi_networks = [
    {"ssid": "Beispielnetz", "rssiDbm": -42, "encrypted": True},
    {"ssid": "Werkstatt", "rssiDbm": -61, "encrypted": True},
    {"ssid": "Gastnetz", "rssiDbm": -73, "encrypted": False},
]


def mock_process_elapsed() -> int:
    """Advance Cooling to READY and retain the completed process clock."""
    now = time.monotonic()
    if state["phase"] == "COOLING" and now - state.get("cooling_started", now) >= 5.0:
        state["finished_process"] = int((now - state["started"]) * 1000)
        state["phase"] = "READY"
    if state["phase"] in {"ROASTING", "COOLING"}:
        return int((now - state["started"]) * 1000)
    return int(state.get("finished_process", 0))


class Handler(BaseHTTPRequestHandler):
    server_version = "CoffeeRoastUiMock/1"

    def log_message(self, format: str, *args: object) -> None:
        return

    def send_json(self, status: int, body: dict[str, object]) -> None:
        payload = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def authenticated(self) -> bool:
        return (
            self.headers.get("Authorization") == f"Bearer {TOKEN}"
            or (
                self.headers.get("X-CoffeeRoast-Web") == "1"
                and self.headers.get("X-Client-Id") == "local-web"
            )
        )

    def provisioning_authenticated(self) -> bool:
        return self.authenticated() or (
            bool(getattr(self.server, "recovery", False))
            and self.headers.get("X-Recovery-Code") == "CoffeeRoast"
        )

    def do_GET(self) -> None:
        path, _, query = self.path.partition("?")
        if path in {"/", "/index.html"}:
            served_html = html
            if "authed=1" in query:
                served_html = served_html.replace(
                    "<script>\n'use strict';",
                    f"<script>\nsessionStorage.setItem('cr.token','{TOKEN}');\n'use strict';",
                    1,
                )
            if "view=recipes" in query:
                served_html = served_html.replace(
                    "</script>", "\nsetTimeout(()=>showView('recipes'),150);\n</script>", 1
                )
            payload = served_html.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
        if path == "/api/v1/device":
            recovery = bool(getattr(self.server, "recovery", False))
            self.send_json(200, {"product": "CoffeeRoast", "firmware": "2.0.0-core23", "protocol": 5,
                "hardware": "CoffeeRoast-Mock-ESP32-S3", "deviceId": "cr-001122aabbcc",
                "hostname": "coffeeroast-mock",
                "apiVersion": 1, "heatingPolicy": "prototype-open-loop", "localWebControl": True,
                "autoEnrollment": True, "autoEnrollmentPath": "/api/v1/auth/enroll",
                "autoEnrollmentScope": "full-access",
                "heaterPowerFeedback": False, "airflowFeedback": False, "builtInRecipeCount": 18,
                "recoveryAp": recovery, "recoveryAutomatic": recovery,
                "recoverySsid": "CoffeeRoast-a1b2c3" if recovery else ""})
            return
        if path == "/api/v1/state":
            process_elapsed = mock_process_elapsed()
            elapsed = process_elapsed if state["phase"] == "ROASTING" else state.get("roast_elapsed", 0)
            temperature = 25.0 + min(180.0, process_elapsed / 3000.0)
            self.send_json(200, {"seq": state["sequence"], "deviceTimeMs": int(time.monotonic() * 1000),
                "state": state["phase"], "fault": "NONE", "elapsedMs": elapsed,
                "processElapsedMs": process_elapsed,
                "temperatureC": temperature, "targetC": 185.0 if state["phase"] == "ROASTING" else 0,
                "heaterPermille": 610 if state["phase"] == "ROASTING" else 0,
                "heaterOn": state["phase"] == "ROASTING", "fanDemandPermille": 750,
                "fanAppliedPermille": (int(state["fan_preview_target"] * 10)
                                        if state["fan_preview"] else
                                        (750 if state["phase"] == "ROASTING" else 0)),
                "recipeRevision": 20260802, "wifiRssiDbm": -48, "wifiSsid": "Beispielnetz",
                "ip": "127.0.0.1", "logStorageHealthy": True})
            return
        if path == "/api/v1/telemetry":
            state["sequence"] += 1
            sequence = state["sequence"]
            device_ms = int(time.monotonic() * 1000)
            process_elapsed = mock_process_elapsed()
            elapsed = process_elapsed if state["phase"] == "ROASTING" else state.get("roast_elapsed", 0)
            temperature = 25.0 + 12.0 * math.log1p(max(0, process_elapsed) / 1000.0)
            sample = {"seq": sequence, "deviceTimeMs": device_ms, "state": state["phase"], "fault": "NONE",
                "elapsedMs": elapsed, "processElapsedMs": process_elapsed,
                "temperatureC": temperature, "targetC": 185.0 if state["phase"] == "ROASTING" else 0,
                "heaterPermille": 610 if state["phase"] == "ROASTING" else 0, "heaterOn": state["phase"] == "ROASTING",
                "fanDemandPermille": 750, "fanAppliedPermille": 750 if state["phase"] == "ROASTING" else 0,
                "sensorOk": True}
            self.send_json(200, {"oldestSeq": 1, "newestSeq": sequence, "gap": False, "samples": [sample],
                "nextAfterSeq": sequence, "more": False})
            return
        if path == "/api/v1/wifi/scan":
            if not self.provisioning_authenticated():
                self.send_json(401, {"error": "RECOVERY_CODE_INVALID"}); return
            self.send_json(200, {"pending": False, "valid": True, "networks": wifi_networks})
            return
        if path == "/api/v1/auth/check":
            self.send_json(200 if self.authenticated() else 401, {"ok": self.authenticated()})
            return
        if path == "/api/v1/recipes":
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            params = dict(part.split("=", 1) for part in query.split("&") if "=" in part)
            offset = int(params.get("offset", 0)); page = recipes[offset:offset + 8]; end = offset + len(page)
            self.send_json(200, {"healthy": True, "count": len(recipes), "limit": 32, "offset": offset,
                "recipes": page, "more": end < len(recipes), "nextOffset": end})
            return
        if path == "/api/v1/auto-stop":
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            recipe_id = self.headers.get("X-Recipe-Id", "")
            config = auto_stops.get(recipe_id, {"enabled": False, "mode": "disabled",
                                                "elapsedMs": 0, "temperatureC": 0.0})
            self.send_json(200, {"recipeId": recipe_id, **config})
            return
        if path == "/api/v1/recipe":
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            recipe_id = self.headers.get("X-Recipe-Id", "")
            record = recipe_records.get(recipe_id)
            if record is None:
                self.send_json(404, {"error": "RECIPE_NOT_FOUND"}); return
            self.send_response(200)
            self.send_header("Content-Type", "application/vnd.coffeeroast.recipe-record")
            self.send_header("Content-Length", str(len(record)))
            self.end_headers()
            self.wfile.write(record)
            return
        if path == "/api/v1/recipe/curve":
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            recipe_id = self.headers.get("X-Recipe-Id", "")
            recipe = next((item for item in recipes if item["id"] == recipe_id), None)
            if recipe is None:
                self.send_json(404, {"error": "RECIPE_NOT_FOUND"}); return
            record = recipe_records[recipe_id]
            point_count, point_offset = decode_recipe_layout(record)
            points = [[struct.unpack_from("<I", record, point_offset + index * 12)[0],
                       round(struct.unpack_from("<f", record, point_offset + 4 + index * 12)[0], 2)]
                      for index in range(point_count)]
            self.send_json(200, {"recipeId": recipe_id, "durationMs": int(recipe["durationMs"]),
                                 "points": points})
            return
        if path in {"/api/v1/calibration", "/api/v1/machine-calibration",
                    "/api/v1/output-test"}:
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            self.send_json(200, {
                "phase": state["calibration"], "mode": "THERMAL_STEP", "error": "NONE",
                "preview": {"active": state["fan_preview"],
                            "targetPercent": state["fan_preview_target"],
                            "maximumMs": 120000},
                "persistence": {"pending": False, "failed": False,
                                "saved": state["calibration_source"] != "DEFAULT",
                                "source": state["calibration_source"],
                                "beanMassG": calibration_values["beanMassG"],
                                "startFanPercent": calibration_values["startFanPercent"],
                                "fanControlMode": calibration_values["fanControlMode"]},
                "report": {"valid": True, "mode": "THERMAL_STEP", "sampleCount": 124,
                           "baselineTemperatureC": 24.5, "peakTemperatureC": 61.25,
                           "deadTimeMs": 4500, "fanRampMs": 3200,
                           "heatingRateCPerMin": 18.75,
                           "processGainCPerPercent": 1.225,
                           "suggestedPid": {"kp": calibration_values["kp"],
                                            "ki": calibration_values["ki"],
                                            "kd": calibration_values["kd"]}}})
            return
        if path == f"/api/v1/logs/{mock_run_id}":
            if not self.authenticated():
                self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
            params = dict(part.split("=", 1) for part in query.split("&") if "=" in part)
            after = int(params.get("afterSeq", -1))
            remaining = [frame for frame in mock_frames if frame["seq"] > after]
            binary = "application/vnd.coffeeroast.roastlog-frames" in self.headers.get("Accept", "")
            frames = remaining[:10 if binary else 3]
            if binary:
                payload = b"".join(encode_log_frame(frame) for frame in frames)
                self.send_response(200)
                self.send_header("Content-Type", "application/vnd.coffeeroast.roastlog-frames")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("X-Next-After-Seq", str(frames[-1]["seq"] if frames else after))
                self.send_header("X-More", "true" if len(remaining) > len(frames) else "false")
                self.end_headers()
                self.wfile.write(payload)
                return
            self.send_json(200, {"id": mock_run_id, "frames": frames,
                                 "more": len(remaining) > len(frames),
                                 "nextAfterSeq": frames[-1]["seq"] if frames else after})
            return
        if path == "/api/v1/logs":
            self.send_json(200 if self.authenticated() else 401,
                           {"logs": [{"id": mock_run_id, "recipeId": "filter-origin",
                                      "recipeRevision": 20260802, "frameCount": len(mock_frames),
                                      "sampleCount": sum(frame["type"] == "SAMPLE" for frame in mock_frames),
                                      "durationMs": mock_frames[-1]["elapsedMs"],
                                      "endTemperatureC": mock_frames[-1]["temperatureC"],
                                      "bytes": len(mock_frames) * 96, "finished": True,
                                      "endReason": "USER_STOPPED", "issue": "NONE"}],
                            "more": False, "nextOffset": 0} if self.authenticated()
                           else {"error": "PAIRING_REQUIRED"})
            return
        self.send_json(404, {"error": "NOT_FOUND"})

    def do_PUT(self) -> None:
        path = self.path.partition("?")[0]
        if not self.authenticated():
            self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
        if path == "/api/v1/auto-stop":
            recipe_id = self.headers.get("X-Recipe-Id", "")
            enabled = self.headers.get("X-Auto-Stop-Enabled") == "1"
            mode = self.headers.get("X-Auto-Stop-Mode", "disabled") if enabled else "disabled"
            elapsed = int(self.headers.get("X-Auto-Stop-Elapsed-Ms", "0")) if mode == "time" else 0
            temperature = (int(self.headers.get("X-Auto-Stop-Temperature-Milli-C", "0")) / 1000.0
                           if mode == "temperature" else 0.0)
            config = {"enabled": enabled, "mode": mode, "elapsedMs": elapsed,
                      "temperatureC": temperature}
            if enabled:
                auto_stops[recipe_id] = config
            else:
                auto_stops.pop(recipe_id, None)
            self.send_json(200, {"ok": True, "recipeId": recipe_id, **config})
            return
        if path in {"/api/v1/calibration/config", "/api/v1/machine-calibration/config"}:
            try:
                mass = int(self.headers["X-Bean-Mass-Grams"])
                fan = int(self.headers["X-Calibration-Fan-Centipercent"]) / 100.0
                kp = int(self.headers["X-Calibration-Kp-Micro"]) / 1_000_000.0
                ki = int(self.headers["X-Calibration-Ki-Micro"]) / 1_000_000.0
                kd = int(self.headers["X-Calibration-Kd-Micro"]) / 1_000_000.0
                fan_mode = self.headers["X-Fan-Control-Mode"]
                if fan_mode not in {"pwm-open-loop", "esc-servo-pwm-open-loop"}:
                    raise ValueError
            except (KeyError, ValueError):
                self.send_json(422, {"error": "INVALID_CALIBRATION_CONFIG"}); return
            calibration_values.update({"beanMassG": mass, "startFanPercent": fan,
                                       "kp": kp, "ki": ki, "kd": kd,
                                       "fanControlMode": fan_mode})
            state["calibration_source"] = "MANUAL"
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path in {"/api/v1/calibration/fan-preview", "/api/v1/output-test/fan-preview"}:
            try:
                fan = int(self.headers["X-Preview-Fan-Centipercent"]) / 100.0
            except (KeyError, ValueError):
                self.send_json(400, {"error": "INVALID_PREVIEW_FAN_PERCENT"}); return
            if not state["fan_preview"] or fan < 60 or fan > 100:
                self.send_json(409, {"error": "CONTROLLER_BUSY"}); return
            state["fan_preview_target"] = fan
            self.send_json(200, {"ok": True, "accepted": True}); return
        self.send_json(404, {"error": "NOT_FOUND"})

    def do_POST(self) -> None:
        path = self.path.partition("?")[0]
        if path == "/api/v1/auth/exchange":
            self.send_json(200, {"ok": True, "token": TOKEN}); return
        if path == "/api/v1/auth/enroll":
            client_id = self.headers.get("X-Client-Id", "")
            if not client_id:
                self.send_json(400, {"error": "CLIENT_ID_REQUIRED"}); return
            self.send_json(200, {"token": TOKEN, "scope": "full-access", "persistent": True}); return
        if path == "/api/v1/wifi/scan":
            if not self.provisioning_authenticated():
                self.send_json(401, {"error": "RECOVERY_CODE_INVALID"}); return
            self.send_json(202, {"accepted": True, "status": "WIFI_SCAN_STARTED"}); return
        if path == "/api/v1/wifi":
            if not self.provisioning_authenticated():
                self.send_json(401, {"error": "RECOVERY_CODE_INVALID"}); return
            if not self.headers.get("X-Wifi-Ssid-Encoded"):
                self.send_json(422, {"error": "WIFI_CREDENTIALS_INVALID"}); return
            self.send_json(202, {"accepted": True, "status": "WIFI_TEST_STARTED"}); return
        if not self.authenticated():
            self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
        if path == "/api/v1/recipe":
            recipe_id = self.headers.get("X-Recipe-Id", "")
            try:
                size = int(self.headers.get("Content-Length", "0"))
                record = bytes.fromhex(self.rfile.read(size).decode("ascii"))
                valid_crc = struct.unpack_from("<I", record, len(record) - 4)[0] == (zlib.crc32(record[:-4]) & 0xFFFFFFFF)
                point_count, point_offset = decode_recipe_layout(record)
                if not recipe_id or not valid_crc:
                    raise ValueError
                duration_ms = struct.unpack_from("<I", record, point_offset + 12 * (point_count - 1))[0]
            except (UnicodeDecodeError, ValueError, struct.error):
                self.send_json(422, {"error": "RECIPE_INVALID"}); return
            recipe_records[recipe_id] = record
            summary = next((item for item in recipes if item["id"] == recipe_id), None)
            if summary is None:
                recipes.append({"id": recipe_id, "revision": int(time.time()), "pointCount": point_count,
                                "durationMs": duration_ms, "active": False})
            else:
                summary.update({"revision": int(time.time()), "pointCount": point_count,
                                "durationMs": duration_ms})
            self.send_json(201, {"ok": True, "id": recipe_id})
            return
        if path == "/api/v1/recipe/activate":
            recipe_id = self.headers.get("X-Recipe-Id", "")
            if not any(item["id"] == recipe_id for item in recipes):
                self.send_json(404, {"error": "RECIPE_NOT_FOUND"}); return
            state["active"] = recipe_id
            for item in recipes: item["active"] = item["id"] == recipe_id
            state["phase"] = "READY"
            self.send_json(200, {"ok": True}); return
        if path == "/api/v1/control/lease":
            self.send_json(200, {"ok": True, "lease": LEASE, "expiresInMs": 15000}); return
        if path == "/api/v1/control/lease/heartbeat":
            self.send_json(200, {"ok": True, "expiresInMs": 15000}); return
        if path in {"/api/v1/calibration/fan-preview/start", "/api/v1/output-test/fan-preview/start"}:
            state["fan_preview"] = True
            state["fan_preview_target"] = int(
                self.headers.get("X-Preview-Fan-Centipercent", "7000")) / 100.0
            state["calibration"] = "FAN_RAMP"
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path in {"/api/v1/calibration/fan-preview/stop", "/api/v1/output-test/fan-preview/stop"}:
            state["fan_preview"] = False
            state["fan_preview_target"] = 0.0
            state["calibration"] = "ABORTED"
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path in {"/api/v1/calibration/start", "/api/v1/machine-calibration/start",
                    "/api/v1/output-test/start"}:
            if (path == "/api/v1/output-test/start" and
                    self.headers.get("X-Calibration-Mode") != "fan-only"):
                self.send_json(403, {"error": "THERMAL_DIAGNOSTIC_REQUIRES_ADMIN"}); return
            if path == "/api/v1/machine-calibration/start":
                fixed_program = (
                    self.headers.get("X-Calibration-Mode") == "thermal-step" and
                    self.headers.get("X-Diagnostic-Heater-Percent") == "30" and
                    self.headers.get("X-Diagnostic-Duration-Mode") == "bounded" and
                    self.headers.get("X-Diagnostic-Duration-Seconds") == "45")
                if not fixed_program:
                    self.send_json(403, {"error": "INVALID_MACHINE_CALIBRATION_PROGRAM"}); return
            state["calibration"] = "FAN_RAMP"
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path in {"/api/v1/calibration/supervise", "/api/v1/machine-calibration/supervise",
                    "/api/v1/output-test/supervise"}:
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path in {"/api/v1/calibration/abort", "/api/v1/machine-calibration/abort",
                    "/api/v1/output-test/abort"}:
            state["calibration"] = "ABORTED"
            self.send_json(200, {"ok": True, "accepted": True}); return
        if path == "/api/v1/control/start":
            state["phase"] = "ROASTING"; state["started"] = time.monotonic(); state["roast_elapsed"] = 0
            state["finished_process"] = 0; state.pop("cooling_started", None)
            self.send_json(200, {"ok": True}); return
        if path == "/api/v1/control/pause":
            state["phase"] = "PAUSED"; self.send_json(200, {"ok": True}); return
        if path == "/api/v1/control/resume":
            state["phase"] = "ROASTING"; self.send_json(200, {"ok": True}); return
        if path == "/api/v1/control/stop":
            state["roast_elapsed"] = int((time.monotonic() - state["started"]) * 1000)
            state["phase"] = "COOLING"; state["cooling_started"] = time.monotonic()
            self.send_json(200, {"ok": True}); return
        if path == "/api/v1/control/ack-failsafe":
            state["phase"] = "READY"; self.send_json(200, {"ok": True}); return
        self.send_json(404, {"error": "NOT_FOUND"})

    def do_DELETE(self) -> None:
        path = self.path.partition("?")[0]
        if not self.authenticated():
            self.send_json(401, {"error": "PAIRING_REQUIRED"}); return
        if path != "/api/v1/recipe":
            self.send_json(404, {"error": "NOT_FOUND"}); return
        recipe_id = self.headers.get("X-Recipe-Id", "")
        if recipe_id == state["active"]:
            self.send_json(409, {"error": "ACTIVE_RECIPE_IS_IMMUTABLE"}); return
        index = next((index for index, item in enumerate(recipes) if item["id"] == recipe_id), None)
        if index is None:
            self.send_json(404, {"error": "RECIPE_NOT_FOUND"}); return
        recipes.pop(index)
        recipe_records.pop(recipe_id, None)
        auto_stops.pop(recipe_id, None)
        self.send_json(200, {"ok": True})


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--recovery", action="store_true")
    parser.add_argument("--calibration-defaults", action="store_true")
    args = parser.parse_args()
    if args.calibration_defaults:
        state["calibration_source"] = "DEFAULT"
        calibration_values.update({"beanMassG": 100, "startFanPercent": 70.0,
                                   "kp": 1.5, "ki": 0.7, "kd": 3.55})
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    setattr(server, "recovery", args.recovery)
    print(f"CoffeeRoast UI mock: http://127.0.0.1:{args.port}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
