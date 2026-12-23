import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';

// Execute the functions shipped in both production artifacts. No parallel
// implementation in src/ may stand in for the firmware/public runtime.
assert.equal(fs.existsSync(new URL('../src/fan-settings.js', import.meta.url)), false,
  'Remove the unused fan-settings helper; tests must execute production code');
const sources = process.argv.slice(2);
if (!sources.length) sources.push(
  new URL('../../firmware/standalone-v2/web/device-ui.html', import.meta.url),
  new URL('../roaster-ui.js', import.meta.url),
);
const functions = ['formatSetting', 'fanPercentForMass', 'limitedFanPercent',
  'fanLimitHeaders', 'fanLimitReadback', 'fanStatusFresh', 'renderFanLiveReason'];
let canonical;
for (const path of sources) {
  const source = fs.readFileSync(path, 'utf8');
  const production = functions.map(name => {
    const matches = source.split('\n').filter(line => line.startsWith(`function ${name}(`));
    assert.equal(matches.length, 1, `${path}: exactly one production ${name}`);
    return matches[0];
  });
  if (canonical) assert.deepEqual(production, canonical, 'Device/public production helper parity');
  else canonical = production;
  const nodes = new Map();
  const $ = id => {
    if (!nodes.has(id)) nodes.set(id, {textContent: ''});
    return nodes.get(id);
  };
  const state = {batchFanPercent: 80, fanRecipeFactorMicros: 1000000,
    fanRequestedCentipercent: 8000, fanDemandPermille: 600, fanAppliedPermille: 555,
    fanSource: 'profile', fanLimitActive: true};
  const ui = {paired: true, state, lastStateAt: Date.now(),
    fanLimit: {configured: true, limitCentipercent: 6000},
    calibrationAnchor: {mass: 100, fan: 30}};
  const ctx = vm.createContext({ui, $, console});
  vm.runInContext(production.join('\n'), ctx);
  const run = code => vm.runInContext(code, ctx);
  assert.equal(run('fanPercentForMass(30, 100, 150)'), 45);
  assert.equal(run('fanPercentForMass(30, 100, 150, 0.8)'), 36);
  assert.equal(run('limitedFanPercent(80, 0.5, 60)'), 40, 'Apply factor before cap');
  assert.equal(run('limitedFanPercent(80, 1, 60)'), 60);
  assert.equal(run('limitedFanPercent(80, 1, 100)'), 80);
  assert.equal(run('limitedFanPercent(-1, 1, 60)'), 0);
  for (const expression of ['fanPercentForMass(30, 0, 150)',
    'fanPercentForMass(30, 100, NaN)', 'fanPercentForMass(30, 100, 150, -1)',
    'limitedFanPercent(80, Infinity, 60)', 'limitedFanPercent(80, 1, -1)']) {
    assert(Number.isNaN(run(expression)), expression);
  }
  assert.deepEqual(JSON.parse(run('JSON.stringify(fanLimitHeaders(60.25, 7))')), {
    'X-Fan-Limit-Centipercent': '6025', 'X-Fan-Limit-Revision': '7', 'X-Fan-Limit-Confirm': '1',
  });
  for (const expression of ['fanLimitHeaders(NaN, 7)', 'fanLimitHeaders(101, 7)',
    'fanLimitHeaders(4, 7)', 'fanLimitHeaders(60, -1)', 'fanLimitHeaders(60, 1.5)']) {
    assert.throws(() => run(expression), /Ungültige Lüfterobergrenze/, expression);
  }
  const good = {supported: true, configured: true, pending: false, failed: false,
    limitCentipercent: 6000, revision: 8};
  ctx.readback = good;
  assert.equal(run('fanLimitReadback(readback, 6000, 7)'), true);
  for (const delta of [{supported: false}, {configured: false}, {pending: true},
    {failed: true}, {limitCentipercent: 6001}, {revision: 7}, {revision: 9}]) {
    ctx.readback = {...good, ...delta};
    assert.equal(run('fanLimitReadback(readback, 6000, 7)'), false, JSON.stringify(delta));
  }
  run('renderFanLiveReason(ui.state)');
  for (const text of ['Gespeicherte Referenz: 30 % bei 100 g', 'Mengenbasis: 80 %',
    'Rezeptfaktor: 1', 'Unbegrenztes Ziel: 80 %', 'Begrenztes Ziel: 60 %',
    'Ausgegeben: 55.5 %', 'Herkunft: Röstprofil', 'Bestätigte Obergrenze: 60 %',
    'durch Obergrenze begrenzt']) assert($('#fanLiveReason').textContent.includes(text), text);
  run('renderFanLiveReason(null)');
  assert.match($('#fanLiveReason').textContent, /Ausgang unbekannt/);
  for (const delta of [{networkFailures: 1}, {manualDisconnect: true}, {paired: false}, {lastStateAt: 0}]) {
    const before = {...ui};
    Object.assign(ui, delta);
    run('renderFanLiveReason(ui.state)');
    assert.match($('#fanLiveReason').textContent, /Ausgang unbekannt/, JSON.stringify(delta));
    assert.doesNotMatch($('#fanLiveReason').textContent, /Ausgegeben: 55/);
    for (const key of Object.keys(delta)) delete ui[key];
    Object.assign(ui, before);
  }
  console.log('PASS production fan UI:', String(path), ': scaling/cap ordering, exact headers, strict readback, raw/limited/applied values, stale/disconnected');
}
for (const file of ['../../firmware/standalone-v2/web/device-ui.html', '../roaster.html']) {
  const html = fs.readFileSync(new URL(file, import.meta.url), 'utf8');
  assert.match(html, /Absolute Lüfterobergrenze/);
  const fan = html.indexOf('id="fanSettings"'), pid = html.indexOf('<legend>PID-Regelung</legend>');
  assert(fan >= 0 && pid > fan, `${file}: fan group must precede PID`);
  assert.match(html, /id="diagAutoFan"[^>]*>Automatik übernehmen/);
}
console.log('PASS fan UI: real device/public helper parity and system group ordering');
