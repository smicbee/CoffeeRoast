"""Static backend contract tests for HTTP/USB machine settings parity.

LocalNetworkApi is Arduino-bound and is not part of the host CMake target, so
these tests pin the source-level wire contract and persistence handoff.
"""
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CPP = (ROOT / "examples/CoffeeRoastStandalone/LocalNetworkApi.cpp").read_text()
HEADER = (ROOT / "examples/CoffeeRoastStandalone/LocalNetworkApi.h").read_text()


def test_all_pid_headers_are_collected_and_optional_fields_are_parsed():
    collected = CPP[CPP.index("const char* collectedHeaders[]") : CPP.index("server_.collectHeaders")]
    for name in (
        "X-Calibration-Kp-Micro",
        "X-Calibration-Ki-Micro",
        "X-Calibration-Kd-Micro",
        "X-Calibration-Derivative-Filter-Micro",
        "X-Calibration-Future-Ms",
        "X-Calibration-Integral-Min-Milli",
        "X-Calibration-Integral-Max-Milli",
    ):
        assert f'"{name}"' in collected
    assert "parseSignedDecimal" in CPP
    assert "1'000'000U, derivativeFilterMicro" in CPP
    assert "-100'000'000, 100'000'000, integralMinMilli" in CPP
    assert "-100'000'000, 100'000'000, integralMaxMilli" in CPP


def test_omitted_optional_pid_headers_preserve_the_existing_record():
    save = CPP[CPP.index("} else if (action == CalibrationApiAction::Save)") : CPP.index("    result = calibrationHandler_", CPP.index("} else if (action == CalibrationApiAction::Save)"))]
    assert "confirmations.manualCalibration.report = snapshot_.storedCalibrationReport" in save
    assert "if (derivativeFilterPresent)" in save
    assert "if (integralMinPresent)" in save
    assert "if (integralMaxPresent)" in save
    assert "calibration.report.suggestedPid.derivativeFilter" in save
    assert "calibration.report.suggestedPid.integralMin" in save
    assert "calibration.report.suggestedPid.integralMax" in save
    assert "validPersistentBatchFanCalibration(calibration)" in save


def test_status_exposes_complete_pid_under_report_suggested_pid():
    status = CPP[CPP.index('"\\\"report\\\":{') : CPP.index("sendJson(json.ok()", CPP.index('"\\\"report\\\":{'))]
    for field in ("kp", "ki", "kd", "derivativeFilter", "futureMs", "integralMin", "integralMax"):
        assert field in status


def test_request_cache_tracks_optional_pid_values_for_idempotency():
    for field in (
        "derivativeFilterPresent",
        "integralMinPresent",
        "integralMaxPresent",
        "derivativeFilterMicro",
        "integralMinMilli",
        "integralMaxMilli",
    ):
        assert field in HEADER
    assert "sameOptionalPid" in CPP
    assert "action != CalibrationApiAction::Save || sameOptionalPid" in CPP


def test_safe_queue_and_lease_path_remains_in_front_of_handler():
    action = CPP[CPP.index("void LocalNetworkApi::sendCalibrationAction") : CPP.index("if (!duplicate) {", CPP.index("void LocalNetworkApi::sendCalibrationAction"))]
    assert "authenticatedClientHeader" in action
    assert "readIdentifierHeader(\"X-Request-Id\"" in action
    assert "controlLease_.validateAndRenew" in action
