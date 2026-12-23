#!/usr/bin/env python3
from __future__ import annotations

import importlib.util
import unittest
from pathlib import Path

MODULE_PATH = Path(__file__).resolve().parents[1] / "tools" / "upload_ota.py"
SPEC = importlib.util.spec_from_file_location("upload_ota", MODULE_PATH)
assert SPEC is not None and SPEC.loader is not None
upload_ota = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(upload_ota)


def healthy_device() -> dict[str, object]:
    return {
        "product": "CoffeeRoast",
        "firmware": "2.0.0-core51",
        "hardware": "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
        "otaRollbackBuildCapable": True,
        "otaRollbackHilVerified": False,
        "otaRollbackMode": "bootloader-pending-verify",
        "otaBootValidationPending": False,
    }


def healthy_state() -> dict[str, object]:
    return {
        "state": "READY",
        "fault": "NONE",
        "heaterPermille": 0,
        "heaterOn": False,
        "fanDemandPermille": 0,
        "fanAppliedPermille": 0,
        "logActive": False,
        "logStorageHealthy": True,
        "logCriticalPending": False,
    }


def healthy_ota() -> dict[str, object]:
    return {
        "active": False,
        "policyError": "NONE",
        "installError": "NONE",
        "rollbackBuildCapable": True,
        "rollbackHilVerified": False,
        "rollbackMode": "bootloader-pending-verify",
        "bootValidationPending": False,
    }


class FakeClock:
    def __init__(self) -> None:
        self.value = 0.0

    def monotonic(self) -> float:
        return self.value

    def sleep(self, seconds: float) -> None:
        self.value += seconds


class UploadOtaHealthTests(unittest.TestCase):
    def test_multipart_body_is_reconstructed_from_bounded_chunks(self) -> None:
        pauses: list[float] = []
        prefix = b"prefix"
        image = bytes(range(251)) * 200
        suffix = b"suffix"
        chunks = list(upload_ota.multipart_body_chunks(
            prefix,
            image,
            suffix,
            chunk_size=4096,
            inter_chunk_delay_seconds=0.001,
            sleeper=pauses.append,
        ))
        self.assertEqual(b"".join(chunks), prefix + image + suffix)
        self.assertEqual(chunks[0], prefix)
        self.assertEqual(chunks[-1], suffix)
        self.assertTrue(all(len(chunk) <= 4096 for chunk in chunks[1:-1]))
        self.assertEqual(len(pauses), len(chunks) - 2)

    def test_multipart_body_rejects_non_positive_chunk_size(self) -> None:
        with self.assertRaisesRegex(ValueError, "chunk_size"):
            list(upload_ota.multipart_body_chunks(b"p", b"i", b"s", chunk_size=0))

    def test_safe_state_requires_every_output_and_storage_signal(self) -> None:
        self.assertIsNone(upload_ota.safe_state_error(healthy_state()))
        for key, bad_value in (
            ("heaterOn", True),
            ("heaterPermille", 1),
            ("fanDemandPermille", 1),
            ("fanAppliedPermille", 1),
            ("logActive", True),
            ("logStorageHealthy", False),
            ("logCriticalPending", True),
        ):
            state = healthy_state()
            state[key] = bad_value
            self.assertIsNotNone(upload_ota.safe_state_error(state), key)

    def test_health_rejects_accepted_but_unconfirmed_candidate(self) -> None:
        device = healthy_device()
        device["otaBootValidationPending"] = True
        error = upload_ota.post_boot_health_error(
            device,
            healthy_state(),
            healthy_ota(),
            expected_version="2.0.0-core51",
            expected_hardware="CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
        )
        self.assertIn("pending", error or "")

    def test_health_rejects_rollback_to_previous_version(self) -> None:
        device = healthy_device()
        device["firmware"] = "2.0.0-core49"
        error = upload_ota.post_boot_health_error(
            device,
            healthy_state(),
            healthy_ota(),
            expected_version="2.0.0-core51",
            expected_hardware="CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
        )
        self.assertIn("core49", error or "")

    def test_wait_requires_consecutive_healthy_polls(self) -> None:
        clock = FakeClock()
        calls = 0

        def request(url: str, **_: object) -> dict[str, object]:
            nonlocal calls
            calls += 1
            if url.endswith("/device"):
                return healthy_device()
            if url.endswith("/state"):
                return healthy_state()
            return healthy_ota()

        device, state, ota = upload_ota.wait_for_post_boot_health(
            base="http://device",
            auth={},
            expected_version="2.0.0-core51",
            expected_hardware="CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
            timeout_seconds=10,
            poll_interval_seconds=1,
            healthy_polls_required=3,
            request_json=request,
            monotonic=clock.monotonic,
            sleep=clock.sleep,
        )
        self.assertEqual(calls, 9)
        self.assertEqual(device["firmware"], "2.0.0-core51")
        self.assertEqual(state["fault"], "NONE")
        self.assertFalse(ota["bootValidationPending"])

    def test_wait_fails_closed_after_bounded_unreachability(self) -> None:
        clock = FakeClock()

        def request(*_: object, **__: object) -> dict[str, object]:
            raise OSError("offline")

        with self.assertRaisesRegex(RuntimeError, "accepted.*bounded post-reboot"):
            upload_ota.wait_for_post_boot_health(
                base="http://device",
                auth={},
                expected_version="2.0.0-core51",
                expected_hardware="CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
                timeout_seconds=3,
                poll_interval_seconds=1,
                healthy_polls_required=2,
                request_json=request,
                monotonic=clock.monotonic,
                sleep=clock.sleep,
            )
        self.assertEqual(clock.value, 3)

    def test_wait_caps_each_request_to_global_deadline(self) -> None:
        clock = FakeClock()
        observed_timeouts: list[float] = []

        def request(*_: object, **kwargs: object) -> dict[str, object]:
            raw_timeout = kwargs["timeout"]
            assert isinstance(raw_timeout, (int, float))
            timeout = float(raw_timeout)
            observed_timeouts.append(timeout)
            clock.value += timeout
            raise OSError("blocking offline endpoint")

        with self.assertRaisesRegex(RuntimeError, "bounded post-reboot"):
            upload_ota.wait_for_post_boot_health(
                base="http://device",
                auth={},
                expected_version="2.0.0-core51",
                expected_hardware="CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
                timeout_seconds=2,
                poll_interval_seconds=1,
                healthy_polls_required=2,
                request_json=request,
                monotonic=clock.monotonic,
                sleep=clock.sleep,
            )
        self.assertEqual(observed_timeouts, [2.0])
        self.assertEqual(clock.value, 2.0)


if __name__ == "__main__":
    unittest.main()
