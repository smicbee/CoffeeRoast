// Issue #3 (3.2): both pages must keep the heater pulse supervised (15 s dead-man).
import assert from 'node:assert/strict';
import fs from 'node:fs';
const pages = ['../web/device-ui.html', '../../../CoffeeRoast V2/roaster-ui.js'];
const flush = () => new Promise(resolve => setImmediate(resolve));
for (const page of pages) {
  const source = fs.readFileSync(new URL(page, import.meta.url), 'utf8');
  const tail = 'finally{renderHeaterPulse(ui.profileCalibration)}}';
  const start = source.indexOf('function stopHeaterPulseSupervision');
  const end = source.indexOf(tail, start);
  assert.ok(start >= 0 && end > start, page);
  const calls = [];
  let tick = null, period = 0, fail = false;
  const env = {
    ui: {state: {state: 'READY', fault: 'NONE', batchMassG: 100}}, document: {hidden: false},
    crypto: globalThis.crypto, ensureLease: async () => 'lease',
    request: async path => { calls.push(path); if (fail) throw new Error('busy'); },
    setInterval: (fn, ms) => { tick = fn; period = ms; return 1; }, clearInterval: () => { tick = null; },
    fanStatusFresh: () => true, fanAccessibleMaximum: () => 100, toast: () => {},
    $: () => ({checked: true}), pollDiagnostic: async () => {}, renderHeaterPulse: () => {},
  };
  const api = new Function(...Object.keys(env), source.slice(start, end) + tail + ';return {heaterPulseAction};')(...Object.values(env));
  await api.heaterPulseAction('start');
  assert.equal(calls[0], '/api/v1/calibration/start', page);
  assert.ok(period > 0 && period < 15000 / 2);
  tick(); await flush();
  assert.equal(calls[1], '/api/v1/calibration/supervise');
  env.document.hidden = true; tick(); await flush();
  assert.equal(calls.length, 2, 'a hidden page must not count as supervision');
  env.document.hidden = false; fail = true;
  for (let i = 0; i < 3; i++) { tick(); await flush(); }
  assert.equal(tick, null, 'supervision ends once the device rejects it');
  fail = false;
  await api.heaterPulseAction('start'); await api.heaterPulseAction('abort');
  assert.equal(tick, null);
}
console.log('PASS heater pulse supervision (device page and USB page)');
