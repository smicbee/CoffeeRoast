#!/usr/bin/env python3
"""Generate standalone CRR records and web metadata from shipped .kpro profiles."""

from __future__ import annotations

import argparse
import binascii
import json
import math
import re
import struct
from dataclasses import dataclass
from pathlib import Path

REVISION = 20260809
MAX_POINTS = 128
MAX_RECORD = 2432
MAX_NAME_BYTES = 64
MAX_DESCRIPTION_BYTES = 768
# The .kpro files remain the source of the desired temperature trajectory and
# metadata only. Kaffelogic PID, heater-power and fan values describe different
# hardware and must not be copied into this roaster's control domain.
MACHINE_PID_KP = 0.55
MACHINE_PID_KI = 0.010
MACHINE_PID_KD = 1.50
MACHINE_PID_DERIVATIVE_FILTER = 0.25
MACHINE_LOOKAHEAD_MS = 25_000
MACHINE_FAN_BASE_PERCENT = 78.0

IDS = {
    "0-1200m RTD v1.0.kpro": "0-1200m-rtd",
    "0-1200m Rest v1.0.kpro": "0-1200m-rest",
    "1200-1500 m Rest v1.0.kpro": "1200-1500m-rest",
    "1200-1500m RTD v1.0.kpro": "1200-1500m-rtd",
    "1500-2000m RTD v1.0.kpro": "1500-2000m-rtd",
    "1500-2000m Rest v1.0.kpro": "1500-2000m-rest",
    "2000-2700m RTD v1.0.kpro": "2000-2700m-rtd",
    "2000-2700m Rest v1.0.kpro": "2000-2700m-rest",
    "Cupping v1.0.kpro": "cupping",
    "D-Roast.kpro": "d-roast",
    "Decaf v1.0.kpro": "decaf",
    "Filter Origin.kpro": "filter-origin",
    "Peanut.kpro": "peanut",
    "Popcorn v1.0.kpro": "popcorn-v1",
    "Raost v5.kpro": "raost-v5",
    "Robusta v1.0.kpro": "robusta-v1",
    "Super dark v1.0.kpro": "super-dark-v1",
    "WBRC competition.kpro": "wbrc-sidra-gle",
}


@dataclass(frozen=True)
class Point:
    time_s: float
    value: float


def parse_fields(path: Path) -> dict[str, str]:
    fields: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        key, separator, value = line.partition(":")
        if separator and key.strip():
            fields[key.strip()] = value.strip()
    return fields


def number(fields: dict[str, str], key: str, fallback: float) -> float:
    try:
        value = float(fields.get(key, ""))
        return value if math.isfinite(value) else fallback
    except ValueError:
        return fallback


def raw_pairs(value: str) -> list[Point]:
    values: list[float] = []
    for raw in value.split(","):
        try:
            parsed = float(raw)
        except ValueError:
            continue
        if math.isfinite(parsed):
            values.append(parsed)
    return [Point(values[index], values[index + 1]) for index in range(0, len(values) - 1, 2)]


def normalized_temperature_points(fields: dict[str, str]) -> list[Point]:
    pairs = raw_pairs(fields.get("roast_profile", ""))
    # Match the established CoffeeRoast V2 parser: omit the leading and trailing
    # Kaffelogic envelope pairs, then sort and let the last duplicate time win.
    selected = pairs[1:-1] if len(pairs) >= 4 else pairs
    by_time: dict[float, float] = {}
    for point in selected:
        if 0.0 <= point.time_s <= 3600.0 and -10.0 <= point.value <= 300.0:
            by_time[point.time_s] = point.value
    result = [Point(time_s, value) for time_s, value in sorted(by_time.items())]
    if len(result) < 2:
        raise ValueError("temperature curve has fewer than two valid points")
    if not math.isclose(result[0].time_s, 0.0, abs_tol=1e-9):
        raise ValueError("temperature curve must start at zero; repair the source explicitly")
    for previous, current in zip(result, result[1:]):
        if current.value < previous.value:
            raise ValueError(
                f"temperature curve decreases at {previous.time_s:.3f}s -> {current.time_s:.3f}s; "
                "repair the .kpro source explicitly"
            )
    return result


def machine_fan_percent(target_c: float) -> float:
    """Hardware-owned airflow schedule; deliberately independent of .kpro fan units."""
    return max(60.0, min(MACHINE_FAN_BASE_PERCENT,
                         MACHINE_FAN_BASE_PERCENT - 0.10 * max(0.0, target_c - 60.0)))


def machine_fan_factor_percent(target_c: float) -> float:
    """Legacy CRR wire percent for a factor relative to the recipe's 1.0 start."""
    return 100.0 * machine_fan_percent(target_c) / MACHINE_FAN_BASE_PERCENT


def endpoint_slope(h0: float, h1: float, d0: float, d1: float) -> float:
    slope = ((2.0 * h0 + h1) * d0 - h0 * d1) / (h0 + h1)
    if slope * d0 <= 0.0:
        return 0.0
    if abs(slope) > 3.0 * abs(d0):
        return 3.0 * d0
    return slope


def pchip(points: list[Point], x: float) -> float:
    if x <= points[0].time_s:
        return points[0].value
    if x >= points[-1].time_s:
        return points[-1].value
    count = len(points)
    h = [points[index + 1].time_s - points[index].time_s for index in range(count - 1)]
    delta = [(points[index + 1].value - points[index].value) / h[index] for index in range(count - 1)]
    slopes = [0.0] * count
    slopes[0] = endpoint_slope(h[0], h[1] if len(h) > 1 else h[0], delta[0], delta[1] if len(delta) > 1 else delta[0])
    slopes[-1] = endpoint_slope(h[-1], h[-2] if len(h) > 1 else h[-1], delta[-1], delta[-2] if len(delta) > 1 else delta[-1])
    for index in range(1, count - 1):
        if delta[index - 1] * delta[index] <= 0.0:
            slopes[index] = 0.0
        else:
            w1 = 2.0 * h[index] + h[index - 1]
            w2 = h[index] + 2.0 * h[index - 1]
            slopes[index] = (w1 + w2) / (w1 / delta[index - 1] + w2 / delta[index])
    segment = 0
    while segment < count - 2 and x > points[segment + 1].time_s:
        segment += 1
    ratio = (x - points[segment].time_s) / h[segment]
    h00 = 2 * ratio**3 - 3 * ratio**2 + 1
    h10 = ratio**3 - 2 * ratio**2 + ratio
    h01 = -2 * ratio**3 + 3 * ratio**2
    h11 = ratio**3 - ratio**2
    return (
        h00 * points[segment].value
        + h10 * h[segment] * slopes[segment]
        + h01 * points[segment + 1].value
        + h11 * h[segment] * slopes[segment + 1]
    )


def linear(points: list[Point], x: float) -> float:
    if x <= points[0].time_s:
        return points[0].value
    if x >= points[-1].time_s:
        return points[-1].value
    for index in range(len(points) - 1):
        left, right = points[index], points[index + 1]
        if x <= right.time_s:
            ratio = (x - left.time_s) / (right.time_s - left.time_s)
            return left.value + ratio * (right.value - left.value)
    return points[-1].value


def sampled_points(fields: dict[str, str], source_name: str) -> list[tuple[int, float, float]]:
    temperatures = normalized_temperature_points(fields)
    duration_ms = int(round(temperatures[-1].time_s * 1000.0))
    # Preserve every source transition exactly, then use the remaining record
    # capacity to approximate the PCHIP temperature curve used by CoffeeRoast V2.
    required_times = {
        int(round(point.time_s * 1000.0))
        for point in temperatures
        if 0.0 <= point.time_s * 1000.0 <= duration_ms
    }
    required_times.update({0, duration_ms})
    if len(required_times) > MAX_POINTS:
        raise ValueError(f"source transition count {len(required_times)} exceeds {MAX_POINTS}")
    remaining = MAX_POINTS - len(required_times)
    for index in range(1, remaining + 1):
        required_times.add(int(round(duration_ms * index / (remaining + 1))))
    times = sorted(required_times)
    if len(times) > MAX_POINTS:
        raise ValueError(f"sample count {len(times)} exceeds {MAX_POINTS}")
    return [
        (
            time_ms,
            target_c := float(max(-10.0, min(300.0, pchip(temperatures, time_ms / 1000.0)))),
            machine_fan_factor_percent(target_c),
        )
        for time_ms in times
    ]


def encode_record(fields: dict[str, str], points: list[tuple[int, float, float]]) -> bytes:
    name = portable_text(fields.get("profile_short_name", ""), MAX_NAME_BYTES).encode("utf-8")
    description = portable_text(fields.get("profile_description", ""), MAX_DESCRIPTION_BYTES).encode("utf-8")
    header = struct.pack(
        "<4sHHHHIffffIff",
        b"CRR2",
        2,
        1,
        len(points),
        0,
        REVISION,
        MACHINE_PID_KP,
        MACHINE_PID_KI,
        MACHINE_PID_KD,
        MACHINE_PID_DERIVATIVE_FILTER,
        MACHINE_LOOKAHEAD_MS,
        -5000.0,
        5000.0,
    )
    metadata = struct.pack("<HH", len(name), len(description)) + name + description
    body = b"".join(struct.pack("<Iff", *point) for point in points)
    payload = header + metadata + body
    record = payload + struct.pack("<I", binascii.crc32(payload) & 0xFFFFFFFF)
    if len(record) > MAX_RECORD:
        raise ValueError(f"encoded record has {len(record)} bytes")
    return record


def cpp_identifier(recipe_id: str) -> str:
    return "kRecipe_" + re.sub(r"[^A-Za-z0-9]", "_", recipe_id)


def portable_text(value: str, maximum_bytes: int) -> str:
    text = re.sub(r"\s+", " ", value.replace("\\v", " ")).strip()
    encoded = text.encode("utf-8")
    if len(encoded) <= maximum_bytes:
        return text
    clipped = encoded[:maximum_bytes].decode("utf-8", errors="ignore").rstrip()
    return clipped.rsplit(" ", 1)[0] if " " in clipped else clipped


def short_description(value: str) -> str:
    return portable_text(value, MAX_DESCRIPTION_BYTES)


def preview_temperature_points(
    points: list[tuple[int, float, float]], count: int = 12
) -> list[list[float | int]]:
    """Return a tiny deterministic curve for immediate browser-side previews."""
    if len(points) <= count:
        return [[time_ms, round(temperature_c, 1)] for time_ms, temperature_c, _ in points]
    duration_ms = points[-1][0]
    preview: list[list[float | int]] = []
    segment = 1
    for index in range(count):
        time_ms = round(duration_ms * index / (count - 1))
        while segment < len(points) - 1 and points[segment][0] < time_ms:
            segment += 1
        before = points[segment - 1]
        after = points[segment]
        span_ms = after[0] - before[0]
        ratio = 0.0 if span_ms <= 0 else (time_ms - before[0]) / span_ms
        temperature_c = before[1] + ratio * (after[1] - before[1])
        preview.append([time_ms, round(temperature_c, 1)])
    return preview


def generate(recipe_dir: Path) -> tuple[str, list[dict[str, object]]]:
    files = sorted(recipe_dir.glob("*.kpro"), key=lambda path: path.name.casefold())
    if set(path.name for path in files) != set(IDS):
        missing = sorted(set(IDS) - set(path.name for path in files))
        extra = sorted(set(path.name for path in files) - set(IDS))
        raise ValueError(f"recipe inventory mismatch; missing={missing}, extra={extra}")
    arrays: list[str] = []
    descriptors: list[str] = []
    catalog: list[dict[str, object]] = []
    for path in files:
        fields = parse_fields(path)
        points = sampled_points(fields, path.name)
        record = encode_record(fields, points)
        recipe_id = IDS[path.name]
        symbol = cpp_identifier(recipe_id)
        chunks = [record[index : index + 16] for index in range(0, len(record), 16)]
        bytes_text = ",\n".join("    " + ", ".join(f"0x{value:02x}" for value in chunk) for chunk in chunks)
        arrays.append(f"static const std::uint8_t {symbol}[] PROGMEM = {{\n{bytes_text}\n}};")
        descriptors.append(
            f'    {{"{recipe_id}", {symbol}, sizeof({symbol}), {REVISION}U}},'
        )
        catalog.append(
            {
                "id": recipe_id,
                "name": fields.get("profile_short_name") or path.stem,
                "designer": fields.get("profile_designer", ""),
                "description": short_description(fields.get("profile_description", "")),
                "durationMs": points[-1][0],
                "endTempC": round(points[-1][1], 1),
                "firstCrackC": number(fields, "expect_fc", 0.0),
                "previewPoints": preview_temperature_points(points),
                "source": path.name,
            }
        )
    header = """#pragma once

#include <Arduino.h>
#include <cstddef>
#include <cstdint>

struct BuiltInRecipeDescriptor {
  const char* id;
  const std::uint8_t* record;
  std::size_t recordSize;
  std::uint32_t revision;
};

""" + "\n\n".join(arrays) + "\n\nstatic const BuiltInRecipeDescriptor kBuiltInRecipes[] = {\n" + "\n".join(descriptors) + "\n};\n\nconstexpr std::size_t kBuiltInRecipeCount = sizeof(kBuiltInRecipes) / sizeof(kBuiltInRecipes[0]);\n"
    return header, catalog


def write_or_check(path: Path, content: str, check: bool) -> None:
    if check:
        if not path.exists() or path.read_text(encoding="utf-8") != content:
            raise SystemExit(f"generated file is stale: {path}")
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--recipes", type=Path, required=True)
    parser.add_argument("--header", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, required=True)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    header, catalog = generate(args.recipes)
    catalog_text = json.dumps(catalog, ensure_ascii=False, indent=2) + "\n"
    write_or_check(args.header, header, args.check)
    write_or_check(args.catalog, catalog_text, args.check)
    print(f"built-in recipes: {len(catalog)}")


if __name__ == "__main__":
    main()
