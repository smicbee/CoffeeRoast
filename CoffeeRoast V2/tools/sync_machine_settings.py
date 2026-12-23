#!/usr/bin/env python3
"""Synchronize the shared component, preserving the verified public USB/history shell.

The public shell intentionally uses external scripts/styles for its CSP. Do not
regenerate it from the device's complete inline runtime: that discards independent
USB/reconnect fixes and can start two controller runtimes.
"""
from pathlib import Path
import argparse
import re

ROOT = Path(__file__).resolve().parents[2]
EVENT_PREFIXES = (
    "$('#diagMass').oninput", "$('#diagStartBtn').onclick",
    "for(const id of ['calibrationKp'", "for(const id of ['calibrationMass'",
    "$('#diagFan').oninput", "$('#referenceFanSlider').oninput",
    "$('#referenceFanPreviewBtn').onclick", "$('#calibrationFanPreviewBtn').onclick",
    "$('#saveFanReference').onclick", "$('#saveFanReference').addEventListener",
    "$('#fanLimitPercent').oninput", "$('#fanLimitPercent').addEventListener",
    "$('#fanLimitConfirm').onchange", "$('#saveFanLimit').onclick",
    "$('#saveCalibrationValues').onclick", "$('#fanControlMode').onchange",
)


def element(text, start):
    first = re.match(r'<(section|fieldset|details)\b', text[start:])
    if not first:
        raise ValueError('expected a balanced component element')
    tag, depth = first.group(1), 0
    for match in re.finditer(r'</?' + tag + r'\b[^>]*>', text[start:]):
        depth += -1 if match.group().startswith('</') else 1
        if depth == 0:
            return text[start:start + match.end()]
    raise ValueError('unclosed ' + tag)


def render(source, public):
    shared = source.read_text()
    html = (public / 'roaster.html').read_text()
    js = (public / 'roaster-ui.js').read_text()
    js = js.replace("throw new Error(error.error||('HTTP '+response.status))", "const failure=new Error(error.error||('HTTP '+response.status));failure.status=response.status;throw failure")
    js = re.sub(r'calibrationAnchor:\{mass:100,fan:70,minimum:5,fallback:60\}', 'calibrationAnchor:null', js, count=1)
    for marker in ('<section class="panel diagnostic-panel">',
                   '<section class="panel calibration-values-panel">'):
        html = html.replace(element(html, html.index(marker)),
                            element(shared, shared.index(marker)), 1)
    calibration_marker = '<section class="panel calibration-values-panel">'
    diagnostic_marker = '<section class="panel diagnostic-panel">'
    if html.index(calibration_marker) > html.index(diagnostic_marker):
        panel = element(html, html.index(calibration_marker))
        html = html.replace(panel, '', 1)
        html = html.replace(diagnostic_marker, panel + diagnostic_marker, 1)
    detail_marker = '<details class="fan-live-details">'
    detail = element(shared, shared.index(detail_marker))
    if detail_marker in html:
        html = html.replace(element(html, html.index(detail_marker)), detail, 1)
    else:
        marker = '<div class="state-strip">'
        start = html.index(marker)
        end = html.index('</div>', start) + len('</div>')
        html = html[:end] + detail + html[end:]
    html = html.replace('<span>Lüfter <b id="fan">0,0 %</b></span>',
                        '<span>Ausgegebene Ansteuerung <b id="fan">–</b></span>')
    html = re.sub(r'<script type="module" src="src/settings-layout.js[^>]+></script>\n?', '', html)
    html = re.sub(r'roaster-ui.js\?v=[^"\s]+', 'roaster-ui.js?v=fan-settings234', html)
    html = re.sub(r'roaster-usb-bridge.js\?v=[^"\s]+', 'roaster-usb-bridge.js?v=fan-settings234', html)
    html = re.sub(r'<link rel="stylesheet" href="assets/machine-settings.css[^>]+>\n?', '', html)
    html = html.replace('</head>', '<link rel="stylesheet" href="assets/machine-settings.css?v=fan-settings234">\n</head>')
    # Remove superseded global event handlers before replacing the shared block.
    # New handlers live inside bindFanSettingsControls, which the block invokes once.
    js = '\n'.join(line for line in js.split('\n')
                   if not line.startswith(EVENT_PREFIXES))
    for name in ('scaledDiagnosticFan', 'updateDiagnosticFanFromMass',
                 'updateDiagnosticInputs', 'diagnosticAction', 'loadDevice'):
        pattern = r'^(?:async )?function ' + name + r'\([^\n]*$'
        src, dst = re.search(pattern, shared, re.M), re.search(pattern, js, re.M)
        if not src or not dst:
            raise ValueError('missing shared/public function: ' + name)
        js = js[:dst.start()] + src.group() + js[dst.end():]
    start = shared.index('function formatSetting(')
    end = shared.index('async function applyProfileCalibrationAction(', start)
    block = shared[start:end]
    if 'bindFanSettingsControls();' not in block:
        block += 'bindFanSettingsControls();\n'
    if 'function requestJson(' not in js:
        block = next(line for line in shared.splitlines()
                     if line.startswith('async function requestJson(')) + '\n' + block
    start = js.index('function formatSetting(')
    end = js.index('async function applyProfileCalibrationAction(', start)
    js = js[:start] + block + js[end:]
    # Preserve public updateState/history logic; add only component observers.
    for name, required in (
        ('updateState', ('renderTemperaturePreview();', 'renderFanLiveReason(state);', 'renderFanPreviewControls();')),
        ('markStateStale', ("$('#fan').textContent='unbekannt';", 'renderFanLiveReason(null);', 'renderFanPreviewControls();')),
    ):
        start = js.index('function ' + name + '(')
        end = js.index('\n', start)
        line = js[start:end]
        for call in required:
            if call not in line:
                line = line[:-1] + ';' + call + '}'
        js = js[:start] + line + js[end:]
    initial_view = "if(new URL(location.href).searchParams.get('view')==='system')document.querySelector('[data-view=\"system\"]')?.click();"
    if initial_view not in js:
        js += '\n' + initial_view + '\n'
    styles = shared.split('<style>', 1)[1].split('</style>', 1)[0]
    selected = [next(line for line in styles.splitlines() if line.startswith(prefix))
                for prefix in ('.calibration-values-panel{grid-column', '.temperature-setting{', '.fan-settings{')]
    common = '.calibration-values-panel{grid-column:1/-1}.calibration-value-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:12px}.calibration-value-grid label{display:flex;flex-direction:column;gap:6px;font-size:.82rem;color:var(--muted)}.calibration-value-grid input,.calibration-value-grid select{width:100%;font-variant-numeric:tabular-nums}.calibration-save-status{font-size:.85rem;color:var(--muted)}.calibration-save-status.bad{color:var(--red)}'
    css = '\n'.join((selected[0], common, selected[1], selected[2])) + '\n'
    return {'roaster.html': html, 'roaster-ui.js': js, 'assets/machine-settings.css': css}


def sync(source, public, check=False):
    files = render(source, public)
    for name, content in files.items():
        path = public / name
        if check:
            if not path.exists() or path.read_text() != content:
                raise ValueError('shared component is stale: ' + str(path))
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
    return files


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', type=Path, default=ROOT / 'firmware/standalone-v2/web/device-ui.html')
    parser.add_argument('--public', type=Path, default=ROOT / 'CoffeeRoast V2')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    sync(args.source, args.public, args.check)
    print('Shared machine settings ' + ('verified: ' if args.check else 'synchronized: ') + str(args.public))
