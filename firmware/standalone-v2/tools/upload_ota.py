#!/usr/bin/env python3
"""Upload and independently verify a signed CoffeeRoast OTA bundle.

A successful HTTP upload is only an accepted candidate.  This command exits
successfully only after the target firmware has rebooted, completed pending-
verify validation and reported a safe, healthy state for consecutive polls.
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import secrets
import stat
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Callable

JsonObject = dict[str, object]


def read_token(path: Path) -> str:
    mode = stat.S_IMODE(path.stat().st_mode)
    if mode & 0o077:
        raise ValueError(f"token file permissions must be 0600 or stricter: {path}")
    token = path.read_text(encoding="ascii").strip()
    if len(token) != 64 or any(c not in "0123456789abcdef" for c in token):
        raise ValueError("token must be exactly 64 lowercase hex characters")
    return token


def json_request(
    url: str, *, headers: dict[str, str], method: str = "GET", timeout: float = 10.0
) -> JsonObject:
    request = urllib.request.Request(url, headers=headers, method=method)
    with urllib.request.urlopen(request, timeout=timeout) as response:
        payload = json.load(response)
    if not isinstance(payload, dict):
        raise ValueError(f"expected JSON object from {url}")
    return payload


def safe_state_error(state: JsonObject) -> str | None:
    if state.get("state") not in {"IDLE", "READY", "COMPLETED"}:
        return f"unsafe controller state {state.get('state')!r}"
    if state.get("fault") != "NONE":
        return f"fault is {state.get('fault')!r}"
    if state.get("heaterPermille") != 0 or state.get("heaterOn") is not False:
        return "heater is not confirmed off"
    if state.get("fanDemandPermille") != 0 or state.get("fanAppliedPermille") != 0:
        return "fan demand/applied is not zero"
    if state.get("logActive") is not False:
        return "roast logging is active"
    if state.get("logStorageHealthy") is not True:
        return "log storage is not healthy"
    if state.get("logCriticalPending") is not False:
        return "critical log persistence is pending"
    return None


def rollback_capability_error(device: JsonObject, ota: JsonObject) -> str | None:
    if device.get("otaRollbackBuildCapable") is not True:
        return "device build does not provide OTA rollback capability"
    if device.get("otaRollbackMode") != "bootloader-pending-verify":
        return f"unexpected rollback mode {device.get('otaRollbackMode')!r}"
    if ota.get("rollbackBuildCapable") is not True:
        return "OTA status does not report build-level rollback capability"
    if ota.get("rollbackMode") != "bootloader-pending-verify":
        return f"unexpected OTA rollback mode {ota.get('rollbackMode')!r}"
    return None


def post_boot_health_error(
    device: JsonObject,
    state: JsonObject,
    ota: JsonObject,
    *,
    expected_version: str,
    expected_hardware: str,
) -> str | None:
    if device.get("product") != "CoffeeRoast":
        return f"unexpected product {device.get('product')!r}"
    if device.get("firmware") != expected_version:
        return f"running version is {device.get('firmware')!r}, expected {expected_version!r}"
    if device.get("hardware") != expected_hardware:
        return f"running hardware is {device.get('hardware')!r}"
    capability_error = rollback_capability_error(device, ota)
    if capability_error:
        return capability_error
    if device.get("otaBootValidationPending") is not False:
        return "device boot validation is still pending"
    if ota.get("bootValidationPending") is not False:
        return "OTA boot validation is still pending"
    if ota.get("active") is not False:
        return "OTA installer is still active"
    if ota.get("policyError") != "NONE" or ota.get("installError") != "NONE":
        return "OTA status reports a policy or install error"
    return safe_state_error(state)


def wait_for_post_boot_health(
    *,
    base: str,
    auth: dict[str, str],
    expected_version: str,
    expected_hardware: str,
    timeout_seconds: float,
    poll_interval_seconds: float,
    healthy_polls_required: int,
    request_json: Callable[..., JsonObject] = json_request,
    monotonic: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
) -> tuple[JsonObject, JsonObject, JsonObject]:
    if timeout_seconds <= 0 or poll_interval_seconds <= 0 or healthy_polls_required <= 0:
        raise ValueError("health verification bounds must be positive")
    deadline = monotonic() + timeout_seconds
    healthy_polls = 0
    last_error = "device has not reappeared"
    last_device: JsonObject = {}
    last_state: JsonObject = {}
    last_ota: JsonObject = {}

    def request_timeout() -> float:
        remaining = deadline - monotonic()
        if remaining <= 0:
            raise TimeoutError("post-reboot verification deadline exhausted")
        return min(5.0, remaining)

    while monotonic() < deadline:
        try:
            last_device = request_json(base + "/api/v1/device", headers={}, timeout=request_timeout())
            last_state = request_json(base + "/api/v1/state", headers={}, timeout=request_timeout())
            last_ota = request_json(
                base + "/api/v1/ota", headers=auth, timeout=request_timeout()
            )
            last_error = post_boot_health_error(
                last_device,
                last_state,
                last_ota,
                expected_version=expected_version,
                expected_hardware=expected_hardware,
            ) or ""
            if not last_error:
                healthy_polls += 1
                if healthy_polls >= healthy_polls_required:
                    return last_device, last_state, last_ota
            else:
                healthy_polls = 0
        except (OSError, ValueError, urllib.error.URLError, json.JSONDecodeError) as error:
            healthy_polls = 0
            last_error = f"{type(error).__name__}: {error}"
        remaining = deadline - monotonic()
        if remaining <= 0:
            break
        sleep(min(poll_interval_seconds, remaining))

    diagnostic = {
        "lastError": last_error,
        "lastFirmware": last_device.get("firmware"),
        "lastState": last_state.get("state"),
        "lastFault": last_state.get("fault"),
        "lastBootValidationPending": last_ota.get("bootValidationPending"),
    }
    raise RuntimeError(
        "OTA upload was accepted, but bounded post-reboot health verification failed: "
        + json.dumps(diagnostic, sort_keys=True)
    )


def multipart_body_chunks(
    prefix: bytes,
    image: bytes,
    suffix: bytes,
    *,
    chunk_size: int = 16 * 1024,
    inter_chunk_delay_seconds: float = 0.002,
    sleeper: Callable[[float], None] = time.sleep,
):
    """Yield a multipart OTA body without one monolithic socket send.

    ESP32 WebServer upload callbacks write flash synchronously. Small paced chunks
    let TCP backpressure work and avoid the peer closing a large sendall while a
    flash write is in progress.
    """
    if chunk_size <= 0:
        raise ValueError("chunk_size must be positive")
    yield prefix
    for offset in range(0, len(image), chunk_size):
        yield image[offset : offset + chunk_size]
        if inter_chunk_delay_seconds > 0:
            sleeper(inter_chunk_delay_seconds)
    yield suffix


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--client-id", required=True)
    parser.add_argument("--token-file", required=True, type=Path)
    parser.add_argument("--manifest", required=True, type=Path)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--reboot-timeout", type=float, default=180.0)
    parser.add_argument("--poll-interval", type=float, default=2.0)
    parser.add_argument("--healthy-polls", type=int, default=3)
    args = parser.parse_args()

    token = read_token(args.token_file)
    manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    image = args.image.read_bytes()
    if len(image) != manifest["signedImageSize"]:
        raise ValueError("signed image size does not match manifest")
    if hashlib.sha256(image).hexdigest() != manifest["signedImageSha256"]:
        raise ValueError("signed image SHA-256 does not match manifest")

    base = f"http://{args.host}"
    auth = {"Authorization": f"Bearer {token}", "X-Client-Id": args.client_id}
    device = json_request(base + "/api/v1/device", headers={})
    state = json_request(base + "/api/v1/state", headers={})
    ota = json_request(base + "/api/v1/ota", headers=auth)
    if device.get("hardware") != manifest["hardwareId"]:
        raise RuntimeError("device hardware does not match manifest")
    capability_error = rollback_capability_error(device, ota)
    if capability_error:
        raise RuntimeError(f"OTA rollback preflight failed: {capability_error}")
    if device.get("otaBootValidationPending") is not False or ota.get("bootValidationPending") is not False:
        raise RuntimeError("device still has an unconfirmed boot candidate")
    state_error = safe_state_error(state)
    if state_error:
        raise RuntimeError(f"device is not in an OTA-safe state: {state_error}")

    lease = json_request(base + "/api/v1/control/lease", headers=auth, method="POST")["lease"]
    boundary = "----CoffeeRoastOTA" + secrets.token_hex(16)
    prefix = (
        f"--{boundary}\r\n"
        'Content-Disposition: form-data; name="firmware"; filename="firmware.bin"\r\n'
        "Content-Type: application/octet-stream\r\n\r\n"
    ).encode("ascii")
    suffix = f"\r\n--{boundary}--\r\n".encode("ascii")
    body_length = len(prefix) + len(image) + len(suffix)
    headers = {
        **auth,
        "X-Control-Lease": str(lease),
        "X-Request-Id": secrets.token_hex(16),
        "X-OTA-Schema": str(manifest["schemaVersion"]),
        "X-OTA-Hardware": manifest["hardwareId"],
        "X-OTA-Version": manifest["firmwareVersion"],
        "X-OTA-Protocol": str(manifest["protocolVersion"]),
        "X-OTA-Image-Size": str(manifest["signedImageSize"]),
        "X-OTA-Image-SHA256": manifest["signedImageSha256"],
        "X-OTA-Manifest-Signature": manifest["manifestSignature"],
        "Content-Type": f"multipart/form-data; boundary={boundary}",
        "Content-Length": str(body_length),
    }
    connection = http.client.HTTPConnection(args.host, 80, timeout=90)
    try:
        connection.request(
            "POST",
            "/api/v1/ota",
            body=multipart_body_chunks(prefix, image, suffix),
            headers=headers,
        )
        response = connection.getresponse()
        payload = response.read().decode("utf-8")
    finally:
        connection.close()
    result = json.loads(payload)
    if response.status != 201 or not result.get("accepted") or not result.get("rebootPending"):
        raise RuntimeError(f"OTA rejected: HTTP {response.status}: {payload}")
    if result.get("rollbackBuildCapable") is not True:
        raise RuntimeError("OTA response accepted an image without build-level rollback capability")

    print("OTA candidate accepted; waiting for reboot and independent health verification", file=sys.stderr)
    verified_device, verified_state, _ = wait_for_post_boot_health(
        base=base,
        auth=auth,
        expected_version=manifest["firmwareVersion"],
        expected_hardware=manifest["hardwareId"],
        timeout_seconds=args.reboot_timeout,
        poll_interval_seconds=args.poll_interval,
        healthy_polls_required=args.healthy_polls,
    )
    print(json.dumps({
        "accepted": True,
        "installed": True,
        "verified": True,
        "version": verified_device["firmware"],
        "state": verified_state["state"],
        "fault": verified_state["fault"],
        "heaterPermille": verified_state["heaterPermille"],
        "fanDemandPermille": verified_state["fanDemandPermille"],
        "fanAppliedPermille": verified_state["fanAppliedPermille"],
        "logActive": verified_state["logActive"],
        "writtenBytes": result.get("writtenBytes"),
    }, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
