#!/usr/bin/env python3
"""Embed the tested single-file device UI and generated recipe catalog in PROGMEM."""

from __future__ import annotations

import argparse
import gzip
import json
from pathlib import Path

TOKEN = "__BUILTIN_RECIPE_CATALOG__"



def render_html(source: Path, catalog_path: Path) -> str:
    html = source.read_text(encoding="utf-8")
    if html.count(TOKEN) != 1:
        raise ValueError(f"expected exactly one {TOKEN} token")
    catalog = json.loads(catalog_path.read_text(encoding="utf-8"))
    if len(catalog) != 18:
        raise ValueError(f"expected 18 built-in recipes, got {len(catalog)}")
    compact = json.dumps(catalog, ensure_ascii=False, separators=(",", ":")).replace("</", "<\\/")
    html = html.replace(TOKEN, compact)
    if not html.endswith("\n"):
        html += "\n"
    return html


def deterministic_gzip(data: bytes) -> bytes:
    compressed = bytearray(gzip.compress(data, compresslevel=9, mtime=0))
    # Python/zlib combinations disagree on the gzip OS byte when mtime=0
    # (3 for Unix versus 255 for unknown). Canonicalize it so builds produced
    # by CMake, the CLI and CI remain byte-identical across interpreters.
    if len(compressed) < 10:
        raise ValueError("gzip stream is unexpectedly short")
    compressed[9] = 255
    return bytes(compressed)


def render(source: Path, catalog_path: Path) -> str:
    html = render_html(source, catalog_path).encode("utf-8")
    compressed = deterministic_gzip(html)
    rows = [
        "  " + ", ".join(f"0x{value:02x}" for value in compressed[offset : offset + 16]) + ","
        for offset in range(0, len(compressed), 16)
    ]
    return (
        "#pragma once\n\n"
        "#include <Arduino.h>\n\n"
        "static const uint8_t kDeviceWebUiGzip[] PROGMEM = {\n"
        + "\n".join(rows)
        + "\n};\n"
        + f"static constexpr size_t kDeviceWebUiGzipSize = {len(compressed)}U;\n"
        + f"static constexpr size_t kDeviceWebUiSize = {len(html)}U;\n"
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--html-only", action="store_true")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    content = render_html(args.source, args.catalog) if args.html_only else render(args.source, args.catalog)
    if args.check:
        if not args.output.exists() or args.output.read_text(encoding="utf-8") != content:
            raise SystemExit(f"generated file is stale: {args.output}")
    else:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(content, encoding="utf-8")
    print(f"device UI: {len(content.encode('utf-8'))} bytes")


if __name__ == "__main__":
    main()
