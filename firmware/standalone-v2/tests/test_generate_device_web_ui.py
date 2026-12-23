#!/usr/bin/env python3
"""Regression tests for the deterministic gzip-compressed embedded device UI."""

from __future__ import annotations

import gzip
import importlib.util
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "tools" / "generate_device_web_ui.py"
SOURCE = ROOT / "web" / "device-ui.html"
CATALOG = ROOT / "web" / "builtin-recipes.json"
HEADER = ROOT / "examples" / "CoffeeRoastStandalone" / "DeviceWebUi.h"

spec = importlib.util.spec_from_file_location("generate_device_web_ui", GENERATOR)
assert spec and spec.loader
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class EmbeddedDeviceWebUiTest(unittest.TestCase):
    def test_generated_header_contains_exact_deterministic_gzip(self) -> None:
        expected_html = module.render_html(SOURCE, CATALOG).encode("utf-8")
        generated = module.render(SOURCE, CATALOG)
        self.assertEqual(generated, HEADER.read_text(encoding="utf-8"))

        array_match = re.search(
            r"kDeviceWebUiGzip\[\] PROGMEM = \{(.*?)\n\};",
            generated,
            flags=re.DOTALL,
        )
        if array_match is None:
            self.fail("gzip byte array missing from generated header")
        compressed = bytes(
            int(value, 16)
            for value in re.findall(r"0x([0-9a-f]{2})", array_match.group(1))
        )
        self.assertEqual(gzip.decompress(compressed), expected_html)
        self.assertEqual(compressed, module.deterministic_gzip(expected_html))
        self.assertEqual(compressed[4:8], b"\0\0\0\0")
        self.assertEqual(compressed[9], 255)
        self.assertIn(f"kDeviceWebUiGzipSize = {len(compressed)}U", generated)
        self.assertIn(f"kDeviceWebUiSize = {len(expected_html)}U", generated)
        self.assertLess(len(compressed), len(expected_html) // 3)


if __name__ == "__main__":
    unittest.main()
