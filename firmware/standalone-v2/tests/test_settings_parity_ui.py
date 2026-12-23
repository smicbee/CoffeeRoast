#!/usr/bin/env python3
"""Focused contract checks for device-hosted System/USB settings parity."""
from __future__ import annotations

import re
from html.parser import HTMLParser
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "web" / "device-ui.html"


class Parser(HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.ids: list[str] = []
        self.script: list[str] = []
        self.in_script = False

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        values = dict(attrs)
        if values.get("id"):
            self.ids.append(values["id"] or "")
        if tag == "script":
            self.in_script = True

    def handle_endtag(self, tag: str) -> None:
        if tag == "script":
            self.in_script = False

    def handle_data(self, data: str) -> None:
        if self.in_script:
            self.script.append(data)


def test_system_groups_and_usb_capability_copy() -> None:
    source = SOURCE.read_text(encoding="utf-8")
    assert 'id="chart"' in source
    assert 'id="temperatureCorrectionPanel"' in source
    for heading in ("PID-Regelung", "Erweiterte PID-Werte", "Lüfter und Ansteuerung", "WLAN einrichten", "Home Assistant / MQTT"):
        assert heading in source
    assert "Interne ESC-Parameter" in source
    assert "nicht auslesbar oder einstellbar" in source
    assert "raw command" not in source.lower()


def test_all_candidate_schema_values_have_editors_and_wire_headers() -> None:
    source = SOURCE.read_text(encoding="utf-8")
    parser = Parser()
    parser.feed(source)
    ids = set(parser.ids)
    script = "\n".join(parser.script)
    assert len(parser.ids) == len(ids)
    expected_ids = {
        "fanControlMode", "calibrationMass", "calibrationFan",
        "minimumFanPercent", "fallbackFanPercent", "calibrationKp",
        "calibrationKi", "calibrationKd", "calibrationDerivativeFilter",
        "calibrationIntegralMin", "calibrationIntegralMax", "calibrationLookahead",
        "calibrationSaveStatus", "temperatureFactor", "wifiSsid", "wifiPassword",
    }
    assert expected_ids <= ids
    for header in (
        "X-Calibration-Kp-Micro", "X-Calibration-Ki-Micro",
        "X-Calibration-Kd-Micro", "X-Calibration-Derivative-Filter-Micro",
        "X-Calibration-Integral-Min-Micro", "X-Calibration-Integral-Max-Micro",
        "X-Calibration-Future-Ms", "X-Fan-Control-Mode",
    ):
        assert header in script
    for factor in ("*1000000", "*1000"):
        assert factor in script
    assert "report.suggestedPid||data.persistence?.suggestedPid||data.persistence?.pid" in script
    assert "calibrationReadbackMatches" in script
    assert "persistence.pending" in script and "persistence.failed" in script


def test_no_writes_are_bound_to_editor_input() -> None:
    source = SOURCE.read_text(encoding="utf-8")
    parser = Parser()
    parser.feed(source)
    script = "\n".join(parser.script)
    assert "addEventListener('input',()=>{ui.calibrationDirty=true})" in script
    assert "for(const id of ['calibrationMass'" in script
    listener_start = script.index("for(const id of ['calibrationMass'")
    listener_end = script.index("function fanPreviewValue", listener_start)
    assert "request(" not in script[listener_start:listener_end]
    assert "fetch(" not in script[listener_start:listener_end]


if __name__ == "__main__":
    test_system_groups_and_usb_capability_copy()
    test_all_candidate_schema_values_have_editors_and_wire_headers()
    test_no_writes_are_bound_to_editor_input()
    print("settings parity UI checks passed")
