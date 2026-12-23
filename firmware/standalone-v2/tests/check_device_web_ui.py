#!/usr/bin/env python3
"""Static DOM/contract checks for the source of the embedded device UI."""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import tempfile
from html.parser import HTMLParser
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "web" / "device-ui.html"
CATALOG = ROOT / "web" / "builtin-recipes.json"


class UiParser(HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.ids: list[str] = []
        self.script_parts: list[str] = []
        self.in_script = False

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        values = dict(attrs)
        if values.get("id"):
            self.ids.append(values["id"] or "")
        if tag == "script":
            self.in_script = True

    def handle_endtag(self, tag: str) -> None:
        if tag == "script":
            self.in_script = False

    def handle_data(self, data: str) -> None:
        if self.in_script:
            self.script_parts.append(data)


def main() -> None:
    arguments = argparse.ArgumentParser()
    arguments.add_argument("--node")
    args = arguments.parse_args()
    source = SOURCE.read_text(encoding="utf-8")
    catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
    assert source.count("__BUILTIN_RECIPE_CATALOG__") == 1
    assert len(catalog) == 18 and len({entry["id"] for entry in catalog}) == 18
    assert all(len(entry.get("previewPoints", [])) == 12 for entry in catalog)
    parser = UiParser()
    parser.feed(source)
    assert len(parser.ids) == len(set(parser.ids)), "duplicate DOM id"
    ids = set(parser.ids)
    script = "\n".join(parser.script_parts)
    referenced_ids = set(re.findall(r"\$\('#([A-Za-z0-9_-]+)'\)", script))
    missing = sorted(referenced_ids - ids)
    assert not missing, f"JavaScript references missing DOM ids: {missing}"
    required = {
        "liveRecipe", "startBtn", "stopBtn", "autoStopBox", "autoStopMode",
        "autoStopTime", "autoStopSeconds", "autoStopTemperature", "saveAutoStopBtn",
        "rememberStopBtn", "disableAutoStopBtn", "rememberStopCheck",
        "diagMass", "diagMassValue", "diagFan", "diagFanValue",
        "diagScale", "diagStartBtn", "diagStopBtn", "calibrationValues",
        "calibrationValuesEmpty", "calibrationMass", "calibrationFan",
        "minimumFanPercent", "fallbackFanPercent",
        "calibrationFanPreviewBtn", "calibrationFanPreviewStatus",
        "calibrationKp", "calibrationKi", "calibrationKd", "fanControlMode",
        "saveCalibrationValues",
        "calibrationSamples", "calibrationBaseline", "calibrationPeak",
        "calibrationDeadTime", "calibrationFanRamp", "calibrationHeatingRate",
        "calibrationGain", "calibrationValidity",
        "calibrationProfileName", "calibrationProfileRevision",
        "calibrationProfileDuration", "profileCalibrationReport",
        "profileCurrentPid", "profileProposedPid", "profileSampleCount",
        "profileFitQuality", "profileReplayQuality", "profileAnalysisResult",
        "applyProfileProposal", "restorePreviousPid",
        "wifiNetwork", "wifiSsid", "wifiPassword", "wifiRecoveryCode", "wifiScanBtn",
        "wifiSaveBtn", "wifiStatus",
        "updateVersion", "updateCurrent", "updateBadge", "updateNotes", "updateProgress",
        "updateStatus", "updateCheckBtn", "updateInstallBtn",
        "chart", "recipeCatalog", "logList", "logDetailsDialog", "logChart",
        "logOutputChart", "analyzeLogBtn",
        "logViewerTitle", "logViewerMeta", "logViewerIssue", "logTechnicalId",
        "exportLogBtn", "closeLogViewer",
        "newRecipeBtn", "importRecipeBtn", "importRecipeFile", "recipeEditor",
        "editorRecipeName", "editorRecipeDescription", "recipeEditorTitle",
        "recipePoints", "recipePreview", "addRecipePoint", "saveRecipeBtn",
        "cancelRecipeEditor", "closeRecipeEditor", "mobileTemp", "mobileTarget",
        "mobileElapsed", "mobileState", "mobileRoastAction",
        "recipeDetailsDialog", "recipeDetailsKind", "recipeDetailsTitle",
        "recipeDetailsFacts", "recipeDetailsDescription", "recipeDetailsChart",
        "recipeDetailsActions", "recipeDetailsActivate", "recipeDetailsClose",
    }
    assert required <= ids, f"missing direct-roast controls: {sorted(required - ids)}"
    assert not {"onboardingBox", "clientId", "pairCode", "pairBtn",
                "pauseBtn", "resumeBtn", "activateBtn", "diagPairBtn", "diagAuth",
                "logoutBtn", "sessionText", "riskBanner", "sysPolicy", "sysFirmware",
                "recipeFile", "recipeId", "uploadRecipe", "refreshRecipes",
                "showActiveRecipe", "refreshLogs", "logViewer"} & ids
    critical_controls = {
        "startBtn", "stopBtn", "mobileRoastAction", "diagStartBtn",
        "diagStopBtn", "calibrationFanPreviewBtn", "saveCalibrationValues",
        "wifiScanBtn", "wifiSaveBtn", "recipeDetailsActivate", "closeLogViewer",
        "exportLogBtn",
    }
    assert critical_controls <= ids, f"missing critical controls: {sorted(critical_controls - ids)}"
    critical_api_paths = (
        "/api/v1/control/",
        "/api/v1/recipes?offset=", "/api/v1/recipe/activate", "/api/v1/logs",
    )
    assert all(path in script for path in critical_api_paths), "critical API path missing"
    for developer_hint in ("Open-Loop-Prototyp", "Messpunkt alle 500 ms", "pairing.issue",
                           "Heizpolicy", "CRC-geprüfte"):
        assert developer_hint not in source
    removed_copy = (
        "Die App ist nicht erforderlich. Einmal koppeln, danach steuerst du die Röstung direkt hier.",
        "Nach der Kopplung stehen die mitgelieferten Profile bereit.",
        "Der Röster ermittelt die Maschinenkennwerte mit dem Thermoelement in einem festen, reproduzierbaren Messprogramm: 5 s Lüfteranlauf, 5 s Baseline, 45 s interner Heizschritt mit 30 % und anschließend mindestens 30 s Kühlung.",
        "Heizleistung und Messdauer sind bewusst nicht einstellbar.",
        "Die Maschinenkalibrierung misst anschließend Lüfteranlauf, Totzeit, Aufheizrate und Prozessverstärkung und berechnet daraus die globalen PID-Werte.",
        "Diese Werte gelten maschinenweit für alle Rezepte. Referenzmenge, Startlüfter und PID-Regler können manuell korrigiert werden; die darunterliegenden Messwerte bleiben als nachvollziehbarer Kalibrierreport erhalten.",
        "Verfügbare Netze suchen oder einen Netzwerknamen von Hand eingeben.",
    )
    assert all(text not in source for text in removed_copy)
    for retained_copy in (
        "Bohnenmenge eingefüllt, Luftweg und Abluft frei, Not-Aus erreichbar und Kalibrierung wird beaufsichtigt",
        "Die Heizung wird ausgeschaltet und der Röster wechselt in die Kühlung.",
        "Manuelle Einstellungen. Eine thermische Messkalibrierung wurde noch nicht durchgeführt.",
        "Thermisch gemessen · global aktiv",
        "Manuell gespeichert · Messkalibrierung ausstehend",
        "Standardwerte · Messkalibrierung ausstehend",
    ):
        assert retained_copy in source or retained_copy in script
    assert "Authorization" not in script
    assert "/api/v1/auth/exchange" not in script and "/api/v1/auth/check" not in script
    assert "X-Client-Id" in script and "clientId:'local-web'" in script
    assert "X-Control-Lease" in script and "X-Request-Id" in script
    assert "cr.token" not in script and "cr.clientId" not in script
    assert "localWeb:true" in script and "paired:true" in script
    assert "selectedId:''" in script and "cr.recipeId" not in script
    assert "await loadDevice();await pollState();await pollTelemetry();await rehydrateLatestJournal();await loadRecipes(true)" in script
    # Poll deadlines now start at queue admission and include the response body.
    # Runtime queue/cancel/timeout behavior is covered by test_device_fetch_queue.mjs.
    assert "timeoutMs:2500,priority:'history'" in script
    assert "timeoutMs:2500,priority:'state'" in script
    assert "const body=await response.arrayBuffer()" in script
    assert "finally{clearTimeout(timer)" in script
    assert "setInterval(()=>{if(ui.activeView==='live'||ui.activeView==='recipes')void loadRecipes(true)},30000)" in script
    assert "if(ui.activeView!=='live'||logTransferActive()||ui.stopPending)" in script
    assert "catch{setTimeout(pollState,100)}" in script
    assert "if(stopping)ui.stopPending=true" in script
    assert "async function sendHttpControlFallback(action,requestId,stopping)" in script
    assert "await controlAlreadyApplied(action,3)" in script
    assert "Nicht erneut starten; Seite neu laden" in script
    assert "async function requestJson(path,options={},attempts=2)" in script
    assert "setInterval(heartbeat,5000)" in script
    assert "if(action!=='stop')" in script
    assert "/api/v1/auto-stop" in script
    assert "/api/v1/recipe/curve" in script
    assert "'/api/v1/calibration'" in script and "'/api/v1/output-test'" in script
    assert "'/api/v1/machine-calibration'" in script
    assert "action==='stop'?'abort':action" in script
    assert "X-Auto-Stop-Enabled" in script and "X-Auto-Stop-Mode" in script
    assert "X-Auto-Stop-Elapsed-Ms" in script
    assert "X-Auto-Stop-Temperature-Milli-C" in script
    assert "mode==='temperature'" in script and "parseStopTime" in script
    assert "function readAutoStopElapsedMs()" in script
    assert 'id="autoStopTime" type="number"' in source and 'id="autoStopSeconds" type="number"' in source
    assert 'placeholder="07:30"' not in source
    assert "X-Diagnostic-Fan-Percent" in script and "X-Diagnostic-Heater-Percent" in script
    assert "X-Bean-Mass-Grams" in script and "X-Roaster-Prepared" in script
    assert "X-Calibration-Report-Id" in script and "X-Expected-Pid-Version" in script
    assert "apply-proposal" in script and "restore-previous" in script
    assert "'/analysis'" in script and "PID-Auswertung läuft" in script
    assert "scaledDiagnosticFan" in script and "calibrationAnchor" in script
    assert "/api/v1/wifi/scan" in script and "/api/v1/wifi" in script
    assert "function transientWifiScanError(error)" in script
    assert "error?.message==='USB-API: NETWORK_API_CONNECT_FAILED'" in script
    assert "async function wifiScanRequestRetry(path,options={})" in script
    assert "if(!transientWifiScanError(error)||attempt===29)throw error" in script
    assert "await wifiScanRequestRetry('/api/v1/wifi/scan',{method:'POST'})" in script
    assert "X-Recovery-Code" in script and "X-Wifi-Ssid-Encoded" in script
    assert "recoveryAutomatic" in script and "CoffeeRoast" in script
    assert re.search(r'<input id="wifiPassword" type="password"', source)
    assert "localStorage.setItem('cr.wifi" not in script and "sessionStorage.setItem('cr.wifi" not in script
    assert "$('#wifiPassword').value=''" in script
    assert "processElapsedMs" in script
    assert "processElapsedMs??state.elapsedMs" in script
    assert "sample.processElapsedMs??sample.elapsedMs" in script
    assert "'COOLING','COMPLETED'" in script
    assert "selectAndActivateRecipe" in script and "viewLog(log)" in script
    assert "deviceFetchQueue" in script and "deviceFetchActive" in script and "nativeFetch" in script
    assert "recipeActivationPromise" in script
    assert "controlPending" in script and "controlAlreadyApplied" in script
    assert "requestRoastStop" in script and "$('#mobileRoastAction').onclick" in script
    assert ".mobile-roast-action{display:none}" in source
    assert "#live .readouts,#live .chart-head,#live .state-strip{display:none}" in source
    assert '<h1>Röstrezepte</h1>' not in source and 'placeholder="Rezepte filtern"' in source
    assert "recipeComparisonScale" in script and "drawComparableRecipeCurve" in script
    assert "Array.isArray(meta.previewPoints)" in script
    assert "recipesPromise" in script and "recipesLoadedAt" in script
    assert "function setPaired(){ui.paired=true;ui.localWeb=true;if(!ui.recipesLoaded)void loadRecipes()}" in script
    set_paired = re.search(r"function setPaired\(\)\{.*?\}\n", script)
    assert set_paired and "loadLogs" not in set_paired.group(0)
    assert "curveTemperatureCrossing" in script and "firstCrackC>0" in script
    assert "#ff5f52" in script and "#e8b85e" in script and "#d4c79b" in script
    assert "temperature=100;temperature<scale.maximumC;temperature+=100" in script
    assert "#recipes .catalog{grid-template-columns:repeat(2,minmax(0,1fr))" in source
    assert "@media(max-width:349px){#recipes .catalog{grid-template-columns:1fr}}" in source
    assert ".recipe-details-dialog{inset:0;width:100vw;height:100dvh;max-width:none;max-height:none;margin:0;border-radius:0}" in source
    assert ".recipe-details-dialog article{height:100%;max-height:none;padding:calc(15px + env(safe-area-inset-top))" in source
    assert "openRecipeDetails(stored.id)" in script and "$('#recipeDetailsActivate').onclick" in script
    assert "activate.textContent=stored.active?'Aktiv':'Aktivieren'" in script
    assert "encodeRecipeRecord" in script and "decodeRecipeRecord" in script
    assert "recipeCrc32" in script and "openRecipeTemplate" in script
    assert "compactEditorPoints" in script and "points.length-1)/19" in script
    assert "generatedRecipeId" in script and "custom-" in script
    assert "smoothRecipePoints" in script and "pchipTarget" in script
    assert "function interpolatedTargetCurve" in script
    assert "function interpolatedDisplaySegments" in script and "samples=384" in script
    assert "pchipTarget(normalized,slopes,timeMs)" in script
    for renderer in ("drawChart", "drawComparableRecipeCurve", "drawCurveOnCanvas", "drawLogChart"):
        body = next(line for line in script.splitlines() if line.startswith(f"function {renderer}("))
        assert "interpolatedDisplaySegments(" in body or "drawInterpolatedDisplayPath(" in body
    # Loading retains authoritative controls; interpolate once at the drawing boundary.
    load_recipe_curve = re.search(r"async function loadRecipeCurve\(.*?\nfunction ", script, re.S)
    assert load_recipe_curve and "interpolatedTargetCurve(" not in load_recipe_curve.group(0)
    assert "shareRecipe" in script and "importRecipe" in script
    assert "CRR2" in script and "TextEncoder" in script and "TextDecoder" in script
    assert "if(custom){actions.append" in script and "if(!stored.active){actions.append" in script
    assert "Das aktive Rezept kann nicht bearbeitet werden" in script
    assert "point.targetC+0.0001<controlPoints[index-1].targetC" in script
    assert "desktop-label" in source and "mobile-label" in source
    assert "grid-template-columns:30px minmax(0,1.15fr)" in source
    assert "mobile-process-overview" in source and "min-height:58px" in source
    assert "LOG_END_LABELS" in script and "logIssueLabel" in script
    assert '<h1>Röstprotokolle</h1>' not in source and "log-card" in source
    assert "logSummaryText" in script and "logStatusClass" in script
    assert "LOG_CARD_END_LABELS" in script and "logCardEndLabel" in script
    assert "drawLogOutputChart" in script and "fanAppliedPermille" in script
    assert "Protokoll wird geladen" in script and "$('#exportLogBtn').disabled=true" in script
    assert "$('#logDetailsDialog').close()" in script
    assert "$('#exportLogBtn').onclick" in script
    assert "deleteRecipe" in script and "method:'DELETE'" in script
    assert "application/vnd.coffeeroast.recipe-record+hex" in script
    assert "Lüfterfaktor" in source
    assert 'data-field="fan" type="number" min="0" max="1" step="0.01"' in script
    assert "fanPercent:Number(row.querySelector('[data-field=\"fan\"]').value)*100" in script
    assert "(Number(point.fanPercent)/100).toFixed(2)" in script
    assert "type=\"file\"" in source
    assert "fetchLogFrames" in script and "drawLogChart" in script
    assert "decodeRoastLogFrames" in script and "application/vnd.coffeeroast.roastlog-frames" in script
    assert "X-Next-After-Seq" in script and "X-More" in script
    assert "onPage=null,signal=null" in script and "Messpunkte geladen" in script
    assert "new AbortController" in script and "ui.logAbort?.abort()" in script
    assert "error.name==='AbortError'" in script
    assert "function logTransferActive()" in script
    assert "ui.logListAbort?.abort()" in script
    assert "ui.logView?.controller===controller" in script
    assert "ui.activeView==='logs'&&dialog.open&&!controller.signal.aborted" in script
    assert "ui.logView?.log?.id===id?ui.logView.frames:await fetchLogFrames(id)" in script
    assert "if(logTransferActive())" in script
    assert "devicePromise" in script and "diagnosticPollPromise" in script
    assert "heartbeatPromise" in script and "diagSuperviseBusy" in script
    assert "logs.reverse()" in script and "visualViewport?.addEventListener('resize',resizeVisibleCharts)" in script
    assert "pages<512" in script and "Ungültige Protokoll-Paginierung" in script
    assert "onPage(frames,{more,pages,retrying:false})" in script
    assert "attempt<=3" in script and "await logReadPause" in script
    assert "expectedFrameCount" in script and "requestLogPage(path,signal)" in script
    assert "onPage(frames.slice()" not in script
    assert "ui.historyFrozen" in script and "sample.state==='ROASTING'" in script
    assert "adminToken" not in script and "adminRequested" not in script
    assert "THERMAL_DIAGNOSTIC_REQUIRES_ADMIN" not in source
    assert "diagPersist" not in ids and "diagAdminBtn" not in ids
    assert "diagMode" not in ids and "diagThermalOption" not in ids
    assert '<h2>PID-Kalibrierung</h2>' in source
    assert "Lüfterprüfung starten" not in source
    assert re.search(
        r'<input id="diagMass" type="range" min="90" max="150" step="1"', source)
    assert "X-Bean-Mass-Grams':String(mass)" in script
    assert "X-Calibration-Fan-Centipercent" in script
    assert "administrative Kopplung" not in source
    assert "diagnosticDuration" not in script and "unbegrenzt" not in script
    assert not {"diagHeater", "diagDuration", "diagHeaterValue", "diagDurationValue"} & ids
    assert "X-Calibration-Mode" in script and "heater-pulse" in script
    assert "X-Diagnostic-Heater-Percent':'5'" in script
    assert "X-Diagnostic-Fan-Percent':'100'" in script
    assert "X-Diagnostic-Duration-Mode':'bounded'" in script
    assert "X-Diagnostic-Duration-Seconds':'5'" in script
    assert "X-Diagnostic-Hold-Ms" not in script
    assert "heaterPulseConfirm" in ids and "heaterPulseStartBtn" in ids
    assert "heatingRemainingMs" in script and "requiresCooling" in script
    assert "keine Speicherung" in source
    assert "calibrationFanPreviewRange" not in ids
    assert "function fanPreviewValue(){const maximum=fanAccessibleMaximum()" in script
    assert 'id="diagFan" type="range" min="0" max="100" step="0.01" value="30"' in source
    assert 'class="fan-scale-ticks"' in source
    assert "<span>0 %</span>" in source and "<span>100 %</span>" in source
    assert "const maximum=fanAccessibleMaximum(),proposal=scaledDiagnosticFan" in script
    assert "setDiagnosticFan(Math.min(maximum,proposal))" in script
    assert "fallbackFan>fan" in script and "minimumFan>fan" in script
    assert "r*m/rm*f" in script  # saved-reference mass ratio, then recipe factor
    assert "Math.min(100" in script
    assert "fanPreviewStarting" in script and "fanPreviewStopRequested" in script
    assert "ui.fanPreviewStopRequested||document.hidden" in script
    assert "ui.fanPreviewActive||ui.fanPreviewStarting" in script
    assert "'/api/v1/machine-calibration'" in script
    assert "['RUNNING_PROFILE','ANALYZING']" in script
    assert "report.proposedPid" in script
    assert "Vorgeschlagene PID-Werte dauerhaft übernehmen?" in script
    assert "+'/config'" in script
    assert "X-Calibration-Fan-Centipercent" in script
    assert "X-Minimum-Fan-Centipercent" in script
    assert "X-Fallback-Fan-Centipercent" in script
    assert "X-Calibration-Kp-Micro" in script
    assert "X-Calibration-Ki-Micro" in script
    assert "X-Calibration-Kd-Micro" in script
    assert "X-Fan-Control-Mode" in script
    assert "esc-servo-pwm-open-loop" in script
    assert "$('#calibrationKp').valueAsNumber" in script
    assert "$('#calibrationKd').valueAsNumber" in script
    assert "'/fan-preview/start'" in script
    assert "'/fan-preview/stop'" in script
    assert "X-Preview-Fan-Centipercent" in script
    assert "queueFanPreviewUpdate" in script
    assert '<a id="conn" aria-disabled="true">' in source
    assert "function normalizedControllerIp(value)" in script
    assert "parts.join('.')==='0.0.0.0'?'':parts.join('.')" in script
    assert "function localControllerIp(value)" in script
    assert "link.href='http://'+ip+'/'" in script
    assert "waitForControllerAddress(status)" in script
    assert "wifiBusy:false" in script and "!ui.wifiBusy&&!ui.diagActive" in script
    assert "state.ip||'Verbunden'" not in script
    assert "visibilitychange" in script and "pagehide" in script
    assert "keepalive:true" in script
    assert "if(id!=='system'&&(ui.fanPreviewActive||ui.fanPreviewStarting))" in script
    assert "Thermisch gemessen · global aktiv" in script
    assert "Standardwerte · Messkalibrierung ausstehend" in script
    assert "Manuell gespeichert · Messkalibrierung ausstehend" in script
    assert "Eine thermische Messkalibrierung wurde noch nicht durchgeführt" in source
    assert not re.search(r"\b(?:setHeater|setFan|applyOutputs|PidController)\b", script)
    if args.node:
        executable = Path(args.node)
        if not executable.exists():
            raise SystemExit(f"node executable not found: {executable}")
        expanded = script.replace(
            "__BUILTIN_RECIPE_CATALOG__",
            json.dumps(catalog, ensure_ascii=False, separators=(",", ":")),
        )
        with tempfile.NamedTemporaryFile("w", suffix=".js", encoding="utf-8") as handle:
            handle.write(expanded)
            handle.flush()
            subprocess.run([str(executable), "--check", handle.name], check=True)
        subprocess.run(
            [str(executable), str(ROOT / "tests" / "check_device_web_ui_lifecycle.mjs")],
            check=True,
        )
        subprocess.run([str(executable), str(ROOT / "tests" / "test_fan_setup_feedback.cjs")], check=True)
        subprocess.run([str(executable), str(ROOT / "tests" / "test_normal_cooling_ui.cjs")], check=True)
    print(f"device web UI static validation passed: {len(ids)} ids, {len(catalog)} recipes")


if __name__ == "__main__":
    main()
