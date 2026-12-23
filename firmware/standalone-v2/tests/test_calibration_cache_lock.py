#!/usr/bin/env python3
"""Regression guard for calibration replay cache lock ownership."""
from pathlib import Path
import re

source = Path(__file__).parents[1] / "examples/CoffeeRoastStandalone/LocalNetworkApi.cpp"
text = source.read_text()
start = text.index("void LocalNetworkApi::sendCalibrationAction")
body = text[start:]
lock = body.index("portENTER_CRITICAL(&controlStateMux_);")
unlock = body.index("portEXIT_CRITICAL(&controlStateMux_);", lock)
critical = body[lock:unlock]
assert "server_.header(" not in critical, "header parsing regressed inside controlStateMux"
assert "server_.hasHeader(" not in critical, "header presence lookup regressed inside controlStateMux"
assert "parseDecimal(" not in critical, "allocator/parsing work regressed inside controlStateMux"
assert "entry.fanPayload == fanPayload" in critical, "replay cache payload comparison missing"
assert "entry.integralMinMicro == replayIntegralMinMicro" in critical, "integral precision replay comparison missing"
print("calibration replay cache critical-section boundary: PASS")
