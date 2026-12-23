#!/usr/bin/env python3
"""Build a CoffeeRoast signed OTA image and its cryptographically bound manifest."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import stat
import tempfile
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

SIGNATURE_FIELD_SIZE = 512
HARDWARE_RE = re.compile(r"^[A-Za-z0-9._-]{1,63}$")
VERSION_RE = re.compile(r"^[0-9]+(?:\.[0-9]+){0,2}(?:-[A-Za-z0-9.-]+)?$")


def canonical_manifest(*, hardware_id: str, version: str, protocol: int,
                       size: int, digest_hex: str) -> bytes:
    return (
        "CR-OTA-MANIFEST/1\n"
        f"hardware={hardware_id}\n"
        f"version={version}\n"
        f"protocol={protocol}\n"
        f"size={size}\n"
        f"sha256={digest_hex}\n"
    ).encode("ascii")


def atomic_write(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    temporary = Path(temporary_name)
    try:
        with os.fdopen(descriptor, "wb") as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def load_private_key(path: Path) -> ec.EllipticCurvePrivateKey:
    mode = stat.S_IMODE(path.stat().st_mode)
    if mode & 0o077:
        raise ValueError(f"private key permissions must be 0600 or stricter: {path}")
    key = serialization.load_pem_private_key(path.read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP256R1):
        raise ValueError("OTA key must be ECDSA P-256")
    return key


def build_bundle(*, image_path: Path, key_path: Path, version: str,
                 hardware_id: str, protocol: int, output_directory: Path) -> tuple[Path, Path]:
    if not HARDWARE_RE.fullmatch(hardware_id):
        raise ValueError("hardware-id must contain 1..63 identifier characters")
    if not VERSION_RE.fullmatch(version):
        raise ValueError("version must be a bounded semantic version")
    if protocol < 1 or protocol > 65535:
        raise ValueError("protocol must be in range 1..65535")
    image = image_path.read_bytes()
    if len(image) < 1024 or image[0] != 0xE9:
        raise ValueError("input is not a plausible ESP application image")
    key = load_private_key(key_path)

    image_signature = key.sign(image, ec.ECDSA(hashes.SHA256()))
    if len(image_signature) > SIGNATURE_FIELD_SIZE:
        raise ValueError("ECDSA signature exceeds updater signature field")
    signed_image = image + image_signature + bytes(SIGNATURE_FIELD_SIZE - len(image_signature))
    digest_hex = hashlib.sha256(signed_image).hexdigest()
    canonical = canonical_manifest(
        hardware_id=hardware_id,
        version=version,
        protocol=protocol,
        size=len(signed_image),
        digest_hex=digest_hex,
    )
    manifest_signature = key.sign(canonical, ec.ECDSA(hashes.SHA256()))
    public_der = key.public_key().public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    key_id = hashlib.sha256(public_der).hexdigest()[:16]
    manifest = {
        "schemaVersion": 1,
        "hardwareId": hardware_id,
        "firmwareVersion": version,
        "protocolVersion": protocol,
        "signedImageSize": len(signed_image),
        "signatureSize": SIGNATURE_FIELD_SIZE,
        "signedImageSha256": digest_hex,
        "manifestSignature": base64.b64encode(manifest_signature).decode("ascii"),
        "algorithm": "ECDSA-P256-SHA256",
        "keyId": key_id,
    }

    signed_path = output_directory / f"coffeeroast-{version}-signed.bin"
    manifest_path = output_directory / f"coffeeroast-{version}-manifest.json"
    atomic_write(signed_path, signed_image)
    atomic_write(
        manifest_path,
        (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8"),
    )
    return signed_path, manifest_path


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True, type=Path, dest="image_path")
    parser.add_argument("--key", required=True, type=Path, dest="key_path")
    parser.add_argument("--version", required=True)
    parser.add_argument("--hardware-id", required=True)
    parser.add_argument("--protocol", required=True, type=int)
    parser.add_argument("--out-dir", required=True, type=Path, dest="output_directory")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    signed_path, manifest_path = build_bundle(**vars(args))
    print(json.dumps({
        "signedImage": str(signed_path),
        "manifest": str(manifest_path),
    }, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
