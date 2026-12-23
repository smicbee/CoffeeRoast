import fs from 'node:fs';
import vm from 'node:vm';
import assert from 'node:assert/strict';

// Exercises the shipped production functions with loopback-style mocked I/O only.
const source = fs.readFileSync(new URL('../web/device-ui.html', import.meta.url), 'utf8');
const nodes = new Map();
const $ = selector => {
  const id = selector.slice(1);
  if (!nodes.has(id)) nodes.set(id, {
    value: '', checked: false, disabled: false, hidden: false, textContent: '',
    classList: { add() {}, remove() {}, toggle() {} },
  });
  return nodes.get(id);
};
const writes = [], errors = [];
const profile = {mode: 'IDLE', phase: 'IDLE', active: false, requiresCooling: false, heatingDurationMs: 0, heatingRemainingMs: 0};
const ui = {paired: true, manualDisconnect: false, networkFailures: 0, lastStateAt: Date.now(), state: {state: 'READY', fault: 'NONE', batchMassG: 100}, fanLimit: {supported: true, configured: true, limitCentipercent: 10000}, diagActive: false, fanPreviewActive: false, profileCalibration: profile};
const ctx = vm.createContext({$, ui, profile, Number, Math, Date, console,
  crypto: {randomUUID: () => 'pulse-request'},
  ensureLease: async () => 'pulse-lease',
  request: async (path, options = {}) => { writes.push({path, ...options}); return {ok: true, json: async () => ({})}; },
  toast: (message, bad) => { if (bad) errors.push(message); },
  fanStatusFresh: () => true, fanAccessibleMaximum: () => ui.fanLimit.configured ? ui.fanLimit.limitCentipercent / 100 : NaN,
  fmtTime: ms => `${ms}ms`,
});
for (const name of ['renderHeaterPulse', 'heaterPulseAction']) {
  const line = source.split('\n').find(line => line.startsWith('function ' + name + '(') || line.startsWith('async function ' + name + '('));
  assert(line, `missing shipped production function ${name}`);
  vm.runInContext(line, ctx);
}
const run = code => vm.runInContext(code, ctx);

run("$('#heaterPulseConfirm').checked=false;renderHeaterPulse(profile)");
assert.equal($('#heaterPulseStartBtn').disabled, true, 'confirmation is required');
await run("heaterPulseAction('start')");
assert.equal(writes.length, 0, 'missing confirmation must not call device');

$('#heaterPulseConfirm').checked = true;
await run("heaterPulseAction('start')");
const start = writes.at(-1);
assert.equal(start.path, '/api/v1/machine-calibration/start');
for (const [key, value] of Object.entries({'X-Calibration-Mode':'heater-pulse','X-Diagnostic-Fan-Percent':'100','X-Diagnostic-Heater-Percent':'5','X-Diagnostic-Duration-Mode':'bounded','X-Diagnostic-Duration-Seconds':'5','X-Calibration-Confirm':'true','X-Roaster-Prepared':'true','X-Ventilation-Ready':'true','X-Emergency-Stop-Reachable':'true','X-Bean-Mass-Grams':'100','X-Control-Lease':'pulse-lease','X-Request-Id':'pulse-request'})) assert.equal(start.headers[key], value, key);
assert.equal(Object.hasOwn(start.headers, 'X-Diagnostic-Hold-Ms'), false);

profile.mode = 'HEATER_PULSE'; profile.phase = 'HEATING'; profile.active = true; profile.heatingDurationMs = 5000; profile.heatingRemainingMs = 4999;
run('renderHeaterPulse(profile)');
assert.match($('#heaterPulseStatus').textContent, /4999ms/);
assert.equal($('#heaterPulseStartBtn').disabled, true, 'repeat start is blocked while active');
profile.active = false; profile.phase = 'COOLING'; profile.requiresCooling = true; run('renderHeaterPulse(profile)');
assert.match($('#heaterPulseStatus').textContent, /Kühlung erforderlich/);
assert.equal($('#heaterPulseStartBtn').disabled, true, 'cooling latch blocks repeat start');

ui.fanLimit.limitCentipercent = 9900; profile.phase = 'IDLE'; profile.requiresCooling = false; run('renderHeaterPulse(profile)');
assert.equal($('#heaterPulseStartBtn').disabled, true, 'ceiling below 100% visibly locks start');
assert.equal(writes.length, 1, 'UI has no persistence action');
console.log('PASS heater pulse production UI: exact loopback headers, confirmation/ceiling locks, device countdown, cooling latch, no persistence');
