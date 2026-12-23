import fs from 'node:fs';
import vm from 'node:vm';
import assert from 'node:assert/strict';

// Focused production-function unit tests. HTTP/GPIO behavior is not simulated as
// hardware proof; the full browser fixture also exercises all real event bindings.
const paths = process.argv.slice(2);
if (!paths.length) paths.push(new URL('../web/device-ui.html', import.meta.url).pathname);
for (const path of paths) {
  const source = fs.readFileSync(path, 'utf8');
  const nodes = new Map();
  const $ = id => {
    if (!nodes.has(id)) nodes.set(id, {
      value: '', checked: true, disabled: false, hidden: false, max: '', min: '', style: {}, validityMessage: '',
      classList: {toggle() {}, remove() {}, add() {}, contains() { return true; }},
      matches() { return false; },
      setCustomValidity(message) { this.validityMessage = message; },
      checkValidity() { return !this.validityMessage && this.value !== '' && Number.isFinite(this.valueAsNumber) && (!this.min || this.valueAsNumber >= Number(this.min)) && (!this.max || this.valueAsNumber <= Number(this.max)); },
      get valueAsNumber() { return this.value === '' ? NaN : Number(this.value); },
    });
    return nodes.get(id);
  };
  const writes = [], errors = [];
  let requestNumber = 0;
  const data = {persistence: {saved: true, source: 'MANUAL', beanMassG: 100, startFanPercent: 30, minimumFanPercent: 5, fallbackFanPercent: 30, fanControlMode: 'pwm-open-loop'}, report: {suggestedPid: {kp: 1.00025, ki: .015, kd: 3, futureMs: 0}}};
  const profile = {status: 'IDLE', pidVersion: 1, fanSelectionSupported: true, activeRecipeId: 'r', analysisReport: {}};
  const limit = {supported: true, configured: true, limitCentipercent: 10000, revision: 1, pending: false, failed: false, mutationAllowed: true};
  const ui = {paired: true, activeView: 'system', state: {state: 'READY', fault: 'NONE', fanAppliedPermille: 0, batchMassG: 150}, lastStateAt: Date.now(), calibrationLoaded: true, calibrationAnchor: {mass: 100, fan: 30, minimum: 5}, profileCalibration: profile, recipes: [], activeId: 'r', localWeb: true, fanLimit: {...limit}};
  const ctx = vm.createContext({$, ui, limit, console, Number, Math, Date,
    crypto: {randomUUID: () => 'fixture-request-' + (++requestNumber)},
    clearTimeout() {}, setTimeout(fn) { queueMicrotask(fn); }, document: {hidden: false, activeElement: null},
    ensureLease: async () => 'unit-test-lease',
    request: async (path, options = {}) => {
      const method = options.method || 'GET';
      let body;
      if (method !== 'GET') { writes.push({path, ...options}); body = {accepted: true}; }
      else body = path.endsWith('fan/limit') ? limit : path.endsWith('machine-calibration') ? profile : data;
      return {ok: true, status: 200, json: async () => structuredClone(body)};
    },
    readTemperatureConfig: async () => {}, logTransferActive: () => false,
    toast: (message, bad) => { if (bad) errors.push(message); },
    recipeMeta: () => ({}), humanRecipeName: () => 'Recipe', fmtTime: String, fmtNumber: String,
  });
  const functions = ['formatSetting', 'fanStatusFresh', 'fanAccessibleMaximum', 'selectedDiagnosticFan', 'setDiagnosticFan', 'fanPercentForMass', 'renderFanSettingsControls', 'scaledDiagnosticFan', 'updateDiagnosticFanFromMass', 'updateDiagnosticInputs', 'renderHeaterPulse', 'diagnosticAction', 'renderCalibrationValues', 'fanPreviewValue', 'renderFanPreviewControls', 'fanPreviewAction', 'requestJson', 'readFanLimit', 'renderFanLimit', 'normalCoolingCap', 'renderNormalCooling', 'readNormalCoolingFan', 'pollDiagnostic'];
  for (const name of functions) {
    const line = source.split('\n').find(l => l.startsWith('function ' + name + '(') || l.startsWith('async function ' + name + '('));
    assert(line, `${path}: missing production function ${name}`);
    vm.runInContext(line, ctx);
  }
  const run = code => vm.runInContext(code, ctx);
  await run('pollDiagnostic()');
  $('#diagMass').value = '150';
  run('setDiagnosticFan(43.25);updateDiagnosticFanFromMass()');
  assert.equal($('#diagMass').value, '150');
  assert.equal($('#diagFanNumber').value, '43.25', 'mass edit must not replace manual choice');
  run('setDiagnosticFan(scaledDiagnosticFan(150))');
  assert.equal($('#diagFanNumber').value, '45', 'explicit automation uses saved 30% at100g');
  for (const fan of [30, 45.25, 75, 100]) {
    run(`setDiagnosticFan(${fan})`);
    for (let i = 0; i < 4; i++) await run('pollDiagnostic()');
    assert.equal($('#diagFan').max, '100');
    assert.equal($('#diagFanNumber').value, String(fan));
    assert.equal($('#diagMass').value, '150');
    await run("diagnosticAction('start')");
    const start = writes.at(-1);
    assert.equal(start.headers['X-Calibration-Fan-Centipercent'], String(fan * 100));
    assert.equal(start.headers['X-Bean-Mass-Grams'], '150');
    if (ui.diagnosticPollPromise) await ui.diagnosticPollPromise;
    ui.diagActive = false;
  }
  ui.fanPreviewSource = 'reference';
  $('#calibrationFan').value = '37.5';
  await run("fanPreviewAction('start')");
  assert.equal(writes.at(-1).headers['X-Preview-Fan-Centipercent'], '3750');
  await run("fanPreviewAction('stop')");
  assert(writes.at(-1).path.endsWith('fan-preview/stop'));
  const before = writes.length;
  limit.limitCentipercent = 6000;
  run('renderFanLimit(limit);setDiagnosticFan(61)');
  await run("diagnosticAction('start')");
  assert.equal(writes.length, before, '>C cannot authorize a run');
  assert.equal($('#diagFanNumber').value, '61', 'invalid original is not silently changed');
  assert.equal($('#diagFan').max, '60');
  limit.configured = false; limit.limitCentipercent = null;
  run('renderFanLimit(limit);setDiagnosticFan(30)');
  await run("diagnosticAction('start')");
  assert.equal(writes.length, before, 'unknown limit cannot authorize');
  assert.equal($('#fanLimitPercent').value, '', 'first use stays blank');
  limit.supported = false;
  run('renderFanLimit(limit)');
  assert.equal(run('fanAccessibleMaximum()'), 100, 'proven unsupported firmware retains explicit legacy behavior');
  profile.fanSelectionSupported = false;
  await run('pollDiagnostic()');
  await run("diagnosticAction('start')");
  assert.equal(writes.length, before, 'old firmware cannot silently ignore selected fan');
  assert($('#diagStartBtn').disabled);
  assert(errors.length >= 3);
  assert.equal(data.persistence.startFanPercent, 30);
  assert.equal($('#calibrationKp').value, '1.00025');
  console.log('PASS', path, ': manual precision/polling, explicit scaling, exact preview/PID payloads, configured/unknown/legacy limits and reference preservation');
}
