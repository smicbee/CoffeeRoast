import fs from 'node:fs';

const sources = [
  ['desktop', new URL('../../../CoffeeRoast V2/roaster-ui.js', import.meta.url)],
  ['embedded', new URL('../web/device-ui.html', import.meta.url)],
];

function sourceBetween(source, start, end) {
  const a = source.indexOf(start);
  const b = source.indexOf(end, a);
  if (a < 0 || b < 0) throw new Error(`missing source span ${start}`);
  return source.slice(a, b);
}

async function checkJournalRehydration(name, source) {
  const fn = sourceBetween(source, 'async function rehydrateJournal', '\nasync function rehydrateLatestJournal');
  const ui = { journalRunId: '', journalLoading: false, logGeneration: 0, history: [], afterSeq: 0,
    activeRunId: '', historyFrozen: false, lastRor: 0 };
  const pending = new Map();
  function fetchLogFrames(id, _onPage, signal) {
    return new Promise(resolve => pending.set(id, { resolve, signal }));
  }
  function drawChart() {}
  const retainHistory = eval('(' + sourceBetween(source, 'function retainHistory(', '\n}') + '\n})');
  function toast(message) { throw new Error(`${name}: unexpected toast: ${message}`); }
  const rehydrateJournal = eval(`(${fn})`);
  const first = rehydrateJournal('run-old');
  const second = rehydrateJournal('run-new');
  if (pending.size !== 2) throw new Error(`${name}: journal requests were not independently issued`);
  if (!pending.get('run-old').signal?.aborted) throw new Error(`${name}: superseded journal request was not cancelled`);
  pending.get('run-old').resolve([{ type: 'SAMPLE', seq: 1, temperatureC: 10 }]);
  pending.get('run-new').resolve(Array.from({ length: 130 }, (_, i) => ({
    type: 'SAMPLE', seq: i + 100, deviceTimeMs: 1000 + i * 1000, temperatureC: 100 + i,
  })).concat([{ type: 'FINISH', seq: 230 }]));
  await Promise.all([first, second]);
  if (ui.history.length !== 130 || ui.history[0].runId !== 'run-new') {
    throw new Error(`${name}: stale journal response replaced the current run`);
  }
  if (ui.afterSeq !== 0 || !ui.historyFrozen || ui.journalRunId !== 'run-new') {
    throw new Error(`${name}: paginated journal rehydration did not commit the complete run`);
  }
}

async function checkJournalCapAndEndpointPreservation(name, source) {
  const fn = sourceBetween(source, 'async function rehydrateJournal', '\nasync function rehydrateLatestJournal');
  const ui = { journalRunId: '', journalLoading: false, journalLoadingRunId: '', logGeneration: 0, logAbort: null,
    history: [{ runId: 'run-cap', seq: 7, deviceTimeMs: 5000, temperatureC: 99 }], afterSeq: 7,
    activeRunId: 'run-cap', historyFrozen: false, lastRor: 0 };
  let resolveFrames;
  function fetchLogFrames(id) {
    if (id !== 'run-cap') throw new Error(`${name}: unexpected journal id`);
    return new Promise(resolve => { resolveFrames = resolve; });
  }
  function drawChart() {}
  const retainHistory = eval('(' + sourceBetween(source, 'function retainHistory(', '\n}') + '\n})');
  function toast(message) { throw new Error(`${name}: unexpected toast: ${message}`); }
  const rehydrateJournal = eval(`(${fn})`);
  const load = rehydrateJournal('run-cap');
  const frames = Array.from({ length: 21605 }, (_, i) => ({
    type: 'SAMPLE', seq: i + 1, deviceTimeMs: 10000 + i * 1000, temperatureC: 120 + i,
  })).concat([{ type: 'FINISH', seq: 21606 }]);
  resolveFrames(frames);
  await load;
  if (ui.history.length > 720 || ui.history[0].deviceTimeMs !== 10000 ||
      ui.history.at(-1).deviceTimeMs !== 10000 + 21604 * 1000 || !ui.historyFrozen) {
    throw new Error(`${name}: journal retention did not preserve exact first/last samples`);
  }
}

async function checkTelemetryPaginationAndRunChange(name, source) {
  const start = source.indexOf('async function pollTelemetry');
  const ends = ['\nasync function rehydrateJournal', '\nfunction scaledDiagnosticFan']
    .map(marker => source.indexOf(marker, start)).filter(index => index >= 0);
  const fn = source.slice(start, Math.min(...ends));
  const ui = { activeView: 'live', stopPending: false, history: [], afterSeq: 0,
    historyFrozen: false, activeRunId: '', lastRor: 0, telemetryAbort: null };
  let timer;
  const pages = [
    { samples: Array.from({ length: 100 }, (_, i) => ({ seq: i + 1, runId: 42, state: 'ROASTING', processElapsedMs: i * 1000 })), nextAfterSeq: 100, more: true },
    { samples: Array.from({ length: 30 }, (_, i) => ({ seq: i + 101, runId: 42, state: 'ROASTING', processElapsedMs: (i + 100) * 1000 })), nextAfterSeq: 130, more: false },
  ];
  let page = 0;
  const fetchImpl = async () => ({ json: async () => pages[page++] });
  function fetch(path) { if (!path.includes('afterSeq=')) throw new Error(`${name}: malformed telemetry URL`); return fetchImpl(); }
  function deviceFetch(path) { return fetch(path); }
  function logTransferActive() { return false; }
  function activeTelemetryRunChanged(sample) {
    const id = String(sample.runId || '');
    if (ui.activeRunId && ui.activeRunId !== id) ui.history = [];
    ui.activeRunId = id;
  }
  function setTimeout(callback) { timer = callback; return 1; }
  function clearTimeout() {}
  const pollTelemetry = eval(`(${fn})`);
  await pollTelemetry();
  if (ui.history.length !== 130 || ui.afterSeq !== 130 || !timer) {
    throw new Error(`${name}: telemetry pagination did not merge all 130 samples`);
  }
  // A new run must discard the previous run rather than append to it.
  ui.historyFrozen = false;
  ui.afterSeq = 130;
  page = 0;
  pages[0] = { samples: [{ seq: 131, runId: 43, state: 'PREHEAT', processElapsedMs: 0 }], nextAfterSeq: 131, more: false };
  await pollTelemetry();
  if (ui.history.length !== 1 || ui.history[0].runId !== 43 ||
      (name === 'desktop' && ui.activeRunId !== '43')) {
    throw new Error(`${name}: run change retained stale telemetry samples`);
  }
}

async function checkRapidBatchMassReadback(name, source) {
  const liveMassBound = name === 'desktop'
    ? source.includes('Number(state.batchMassG)<=150')
    : source.includes('id="liveMass" type="range" min="90" max="150"');
  if (!liveMassBound) {
    throw new Error(`${name}: live batch control must expose 90..150 g`);
  }
  const scaling = sourceBetween(source, 'function scaledDiagnosticFan', '\nfunction updateDiagnosticFanFromMass');
  if (!scaling.includes('fanPercentForMass(anchor.fan,anchor.mass,Number(mass))') || !scaling.includes('Math.min(100,nominal)') || !source.includes('const maximum=fanAccessibleMaximum(),proposal=scaledDiagnosticFan') || !source.includes('setDiagnosticFan(Math.min(maximum,proposal))')) {
    throw new Error(`${name}: explicit diagnostic proposal must scale from the saved reference and obey confirmed absolute C`);
  }
  if (scaling.includes('Math.min(Number(anchor.fan')) {
    throw new Error(`${name}: diagnostic scaling still caps at anchor fan`);
  }
  const fn = sourceBetween(source, 'function queueLiveBatchMass', "\n$('#liveMass').oninput");
  const input = { value: '100' };
  const ui = { state: { state: 'READY', activeRunId: '' }, batchMassTimer: 0,
    batchMassGeneration: 0, batchMassEditing: false, batchMassBusy: false };
  let timerCallback;
  let requestedMass;
  function $(selector) { if (selector !== '#liveMass') throw new Error(`${name}: unexpected selector`); return input; }
  function renderLiveBatch() {}
  function batchMassLocked() {return false;}
  function updateControls() {}
  function clearTimeout() {}
  function setTimeout(callback) { timerCallback = callback; return 1; }
  async function ensureLease() { return 'lease'; }
  async function request(path, options) {
    if (path.endsWith('/batch')) requestedMass = options.headers['X-Bean-Mass-Grams'];
    return { json: async () => ({ activeRunId: '', state: 'READY', batchMassG: Number(requestedMass), batchFanPercent: 72 }) };
  }
  const queueLiveBatchMass = eval(`(${fn})`);
  input.value = '94'; queueLiveBatchMass();
  input.value = '118'; queueLiveBatchMass();
  await timerCallback();
  if (requestedMass !== '118' || ui.state.batchMassG !== 118 || ui.batchMassEditing || ui.batchMassBusy) {
    throw new Error(`${name}: rapid live-mass changes lost final device readback`);
  }
}

for (const [name, url] of sources) {
  const source = fs.readFileSync(url, 'utf8');
  await checkJournalRehydration(name, source);
  await checkJournalCapAndEndpointPreservation(name, source);
  await checkTelemetryPaginationAndRunChange(name, source);
  await checkRapidBatchMassReadback(name, source);
}
console.log('device web UI live regressions passed for desktop and embedded UIs');
