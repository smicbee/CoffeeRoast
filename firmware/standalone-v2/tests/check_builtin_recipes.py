#!/usr/bin/env python3
"""Validate generated built-in recipes and their standalone CRR invariants."""

from __future__ import annotations

import binascii
import importlib.util
import json
import struct
import sys
from pathlib import Path

STANDALONE = Path(__file__).resolve().parents[1]
REPOSITORY = Path(__file__).resolve().parents[3]
GENERATOR_PATH = STANDALONE / "tools" / "generate_builtin_recipes.py"
HEADER = STANDALONE / "examples" / "CoffeeRoastStandalone" / "BuiltInRecipes.h"
CATALOG = STANDALONE / "web" / "builtin-recipes.json"
RECIPE_DIR = REPOSITORY / "CoffeeRoast V2" / "recipes"

spec = importlib.util.spec_from_file_location("builtin_recipe_generator", GENERATOR_PATH)
assert spec and spec.loader
module = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = module
spec.loader.exec_module(module)


def check_record(record: bytes, expected_revision: int) -> None:
    assert 52 <= len(record) <= module.MAX_RECORD
    payload, crc_bytes = record[:-4], record[-4:]
    assert struct.unpack("<I", crc_bytes)[0] == binascii.crc32(payload) & 0xFFFFFFFF
    magic, format_version, schema, count, reserved, revision = struct.unpack("<4sHHHHI", payload[:16])
    assert magic == b"CRR2" and format_version == 2 and schema == 1 and reserved == 0
    assert 2 <= count <= module.MAX_POINTS and revision == expected_revision
    kp, ki, kd, derivative_filter = struct.unpack_from("<ffff", payload, 16)
    assert abs(kp - module.MACHINE_PID_KP) < 1e-6
    assert abs(ki - module.MACHINE_PID_KI) < 1e-6
    assert abs(kd - module.MACHINE_PID_KD) < 1e-6
    assert abs(derivative_filter - module.MACHINE_PID_DERIVATIVE_FILTER) < 1e-6
    assert struct.unpack_from("<I", payload, 32)[0] == module.MACHINE_LOOKAHEAD_MS
    name_length, description_length = struct.unpack_from("<HH", payload, 44)
    assert 1 <= name_length <= module.MAX_NAME_BYTES
    assert description_length <= module.MAX_DESCRIPTION_BYTES
    point_offset = 48 + name_length + description_length
    payload[48:48 + name_length].decode("utf-8")
    payload[48 + name_length:point_offset].decode("utf-8")
    assert len(payload) == point_offset + count * 12
    previous_time = -1
    previous_target = float("-inf")
    previous_fan_factor_percent = 100.0
    for index in range(count):
        time_ms, target_c, fan_percent = struct.unpack_from("<Iff", payload, point_offset + index * 12)
        assert time_ms > previous_time
        assert -10.0 <= target_c <= 300.0
        assert target_c >= previous_target - 1e-4
        assert 50.0 <= fan_percent <= 100.0
        if index == 0:
            assert abs(fan_percent - 100.0) < 1e-6
        assert fan_percent <= previous_fan_factor_percent + 1e-4
        previous_time = time_ms
        previous_target = target_c
        previous_fan_factor_percent = fan_percent
    assert struct.unpack_from("<I", payload, point_offset)[0] == 0


def main() -> None:
    generated_header, generated_catalog = module.generate(RECIPE_DIR)
    assert generated_header == HEADER.read_text(encoding="utf-8")
    assert generated_catalog == json.loads(CATALOG.read_text(encoding="utf-8"))
    assert len(generated_catalog) == 18
    assert len({entry["id"] for entry in generated_catalog}) == 18
    for entry in generated_catalog:
        preview = entry["previewPoints"]
        assert len(preview) == 12
        assert preview[0][0] == 0
        assert preview[-1][0] == entry["durationMs"]
        assert preview[-1][1] == entry["endTempC"]
        assert all(before[0] < after[0] for before, after in zip(preview, preview[1:]))
        assert all(before[1] <= after[1] for before, after in zip(preview, preview[1:]))
    for path in sorted(RECIPE_DIR.glob("*.kpro"), key=lambda item: item.name.casefold()):
        fields = module.parse_fields(path)
        points = module.sampled_points(fields, path.name)
        output_times = {point[0] for point in points}
        temperatures = module.normalized_temperature_points(fields)
        source_times = {
            int(round(point.time_s * 1000.0))
            for point in temperatures
            if point.time_s <= temperatures[-1].time_s
        }
        assert source_times <= output_times
        record = module.encode_record(fields, points)
        check_record(record, module.REVISION)
        assert abs(points[0][2] - 100.0) < 1e-6
        assert all(
            abs(point[2] - module.machine_fan_factor_percent(point[1])) < 1e-6
            for point in points
        )
        assert points[-1][0] == next(
            entry["durationMs"] for entry in generated_catalog if entry["source"] == path.name
        )
    repaired = module.parse_fields(RECIPE_DIR / "1200-1500 m Rest v1.0.kpro")
    damaged = dict(repaired)
    damaged["roast_profile"] = damaged["roast_profile"].replace(
        "0.0,20.0,0,0.0,7.09482,48.823,", "0.0,20.0,", 1
    )
    try:
        module.normalized_temperature_points(damaged)
    except ValueError as error:
        assert "start at zero" in str(error)
    else:
        raise AssertionError("damaged source must not be repaired by generic extrapolation")
    print("built-in recipe validation passed: 18 profiles")


if __name__ == "__main__":
    main()
