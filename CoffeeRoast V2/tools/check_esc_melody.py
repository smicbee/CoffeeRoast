#!/usr/bin/env python3
"""Validate immutable CoffeeRoast ESC startup-melody assets."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ASSET = ROOT / "firmware" / "esc-melodies" / "imperial-march-bluejay.json"


def main() -> int:
    document = json.loads(ASSET.read_text(encoding="utf-8"))
    required = {"schema", "name", "sourceFormat", "rtttl", "encoding", "length", "sha256", "payloadHex"}
    if set(document) != required:
        raise SystemExit(f"unexpected melody schema keys: {sorted(set(document) ^ required)}")
    if document["schema"] != 1 or document["encoding"] != "bluejay-startup-melody-v1":
        raise SystemExit("unsupported melody schema/encoding")
    if not document["rtttl"].startswith("imperial1:"):
        raise SystemExit("unexpected RTTTL melody identity")
    try:
        payload = bytes.fromhex(document["payloadHex"])
    except ValueError as exc:
        raise SystemExit(f"invalid payloadHex: {exc}") from exc
    if len(payload) != document["length"] or len(payload) != 128:
        raise SystemExit(f"melody payload must be exactly 128 bytes, got {len(payload)}")
    digest = hashlib.sha256(payload).hexdigest()
    if digest != document["sha256"]:
        raise SystemExit(f"melody SHA-256 mismatch: {digest}")
    if not any(payload) or payload[-1] != 0:
        raise SystemExit("melody payload does not have the expected bounded zero-padded form")
    print(f"PASS: {ASSET.name} (128 bytes, sha256={digest})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
