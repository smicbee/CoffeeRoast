#!/usr/bin/env python3
import base64
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec


def der_length(padded: bytes) -> int:
    if len(padded) < 2 or padded[0] != 0x30 or padded[1] >= 0x80:
        raise AssertionError("unexpected ECDSA DER encoding")
    return 2 + padded[1]


def main() -> int:
    repo = Path(__file__).resolve().parents[3]
    tool = repo / "firmware" / "standalone-v2" / "tools" / "sign_ota.py"
    with tempfile.TemporaryDirectory(prefix="coffeeroast-ota-test-") as directory:
        root = Path(directory)
        key_path = root / "private.pem"
        image_path = root / "firmware.bin"
        output = root / "bundle"
        private_key = ec.generate_private_key(ec.SECP256R1())
        key_path.write_bytes(private_key.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.TraditionalOpenSSL,
            serialization.NoEncryption(),
        ))
        key_path.chmod(0o600)
        image = bytearray((index * 17) % 256 for index in range(4096))
        image[0] = 0xE9
        image = bytes(image)
        image_path.write_bytes(image)
        subprocess.run([
            sys.executable, str(tool), "--bin", str(image_path), "--key", str(key_path),
            "--version", "2.1.0", "--hardware-id", "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
            "--protocol", "4", "--out-dir", str(output),
        ], check=True, capture_output=True, text=True)

        signed_path = output / "coffeeroast-2.1.0-signed.bin"
        manifest_path = output / "coffeeroast-2.1.0-manifest.json"
        signed = signed_path.read_bytes()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        assert signed.startswith(image)
        assert len(signed) == len(image) + 512
        assert manifest["signedImageSize"] == len(signed)
        assert manifest["signatureSize"] == 512
        assert manifest["signedImageSha256"] == hashlib.sha256(signed).hexdigest()

        image_signature_padded = signed[-512:]
        image_signature = image_signature_padded[:der_length(image_signature_padded)]
        private_key.public_key().verify(image_signature, image, ec.ECDSA(hashes.SHA256()))

        canonical = (
            "CR-OTA-MANIFEST/1\n"
            "hardware=CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8\n"
            "version=2.1.0\n"
            "protocol=4\n"
            f"size={len(signed)}\n"
            f"sha256={hashlib.sha256(signed).hexdigest()}\n"
        ).encode("ascii")
        manifest_signature = base64.b64decode(manifest["manifestSignature"], validate=True)
        private_key.public_key().verify(
            manifest_signature, canonical, ec.ECDSA(hashes.SHA256()))

    print("CoffeeRoast OTA signing integration test passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
