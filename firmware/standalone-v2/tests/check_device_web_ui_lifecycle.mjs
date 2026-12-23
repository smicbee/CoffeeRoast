import fs from 'node:fs';
import { createHash } from 'node:crypto';

const htmlUrl = new URL('../web/device-ui.html', import.meta.url);
const html = fs.readFileSync(htmlUrl, 'utf8');

function extract(startMarker, endMarker) {
  const start = html.indexOf(startMarker);
  const end = html.indexOf(endMarker, start);
  if (start < 0 || end < 0) throw new Error(`source span not found: ${startMarker}`);
  return html.slice(start, end);
}

async function checkRepeatedLogListLoad() {
  const source = extract('async function loadLogs()', '\nconst LOG_FRAME_TYPES');
  const calls = [];
  const pending = [];
  const ui = {
    localWeb: true,
    activeView: 'logs',
    logGeneration: 0,
    logListAbort: null,
    logAbort: null,
    logView: null,
    logs: [],
  };
  const host = { innerHTML: '', replaceChildren() {} };
  function $(selector) {
    if (selector !== '#logList') throw new Error(`unexpected selector ${selector}`);
    return host;
  }
  function cancelLogLoad() {}
  function cancelLogListLoad() {
    ui.logListAbort?.abort();
    ui.logListAbort = null;
    ui.logGeneration++;
  }
  function request(path, options = {}) {
    calls.push({ path, options });
    return new Promise((resolve, reject) => {
      const entry = { resolve, reject, options };
      pending.push(entry);
      options.signal?.addEventListener(
        'abort',
        () => reject(new DOMException('aborted', 'AbortError')),
        { once: true },
      );
    });
  }
  async function requestJson(path, options = {}) {
    return (await request(path, options)).json();
  }
  function recipeMeta() { return null; }
  function logSummaryText() { return ''; }
  function logStatusClass() { return ''; }
  function logCardEndLabel() { return ''; }
  function toast() {}
  function viewLog() {}
  const document = { createElement() { return { append() {}, setAttribute() {} }; } };

  const loadLogs = eval(`(${source})`);
  const firstPromise = loadLogs();
  await Promise.resolve();
  if (calls.length !== 1) throw new Error('first list load did not issue one request');
  const firstSignal = calls[0].options.signal;
  const secondPromise = loadLogs();
  await Promise.resolve();
  if (calls.length !== 2) throw new Error('second list load did not issue one new request');
  if (!firstSignal.aborted) throw new Error('second list load did not abort the first request');
  if (ui.logListAbort?.signal !== calls[1].options.signal) {
    throw new Error('second list controller is not current');
  }

  ui.logListAbort?.abort();
  for (const entry of pending) {
    if (!entry.options.signal?.aborted) entry.reject(new DOMException('cleanup', 'AbortError'));
  }
  await Promise.allSettled([firstPromise, secondPromise]);
}

async function checkSameIdViewerRace() {
  const source = extract('async function viewLog(log)', '\nasync function exportLog');
  const nodes = new Map();
  const noopClassList = { toggle() {}, add() {}, remove() {} };
  function node(selector) {
    if (!nodes.has(selector)) {
      nodes.set(selector, {
        textContent: '',
        dataset: {},
        disabled: false,
        onclick: null,
        classList: noopClassList,
        getContext() { return { clearRect() {} }; },
        width: 1,
        height: 1,
      });
    }
    return nodes.get(selector);
  }
  const dialog = node('#logDetailsDialog');
  dialog.open = false;
  dialog.showModal = () => { dialog.open = true; };
  dialog.focus = () => {};
  const ui = { activeView: 'logs', logAbort: null, logView: null };
  function $(selector) { return selector === '#logDetailsDialog' ? dialog : node(selector); }
  function recipeMeta() { return { name: 'Race recipe' }; }
  function logIssueLabel() { return ''; }
  function fmtTime(value) { return String(value); }
  function fmtNumber(value) { return String(value); }
  function logEndLabel() { return 'Done'; }
  function logDurationMs(log, frames) {
    return Math.max(0, Number(log?.durationMs) || 0,
      ...frames.filter(frame => frame.type === 'SAMPLE').map(frame => Number(frame.elapsedMs) || 0));
  }
  function drawLogChart() {}
  function drawLogOutputChart() {}
  function toast() {}
  function exportLog() {}
  function requestAnimationFrame(callback) { callback(); }
  function cancelLogLoad() {
    ui.logAbort?.abort();
    ui.logAbort = null;
    ui.logView = null;
  }
  const pending = [];
  function fetchLogFrames(id, onPage, signal) {
    return new Promise((resolve, reject) => {
      // Deliberately ignore abort here: a decoded response may win the transport race.
      pending.push({ id, onPage, signal, resolve, reject });
    });
  }

  const viewLog = eval(`(${source})`);
  const log = { id: 'same-id', sampleCount: 1, durationMs: 1000, endTemperatureC: 100 };
  const firstPromise = viewLog(log);
  await Promise.resolve();
  if (pending.length !== 1) throw new Error('first viewer load did not start');
  const firstController = ui.logView?.controller;
  const secondPromise = viewLog(log);
  await Promise.resolve();
  if (pending.length !== 2) throw new Error('second viewer load did not start');
  const secondController = ui.logView?.controller;
  if (!firstController?.signal.aborted) throw new Error('second viewer did not abort the first controller');
  if (!secondController || secondController === firstController) throw new Error('viewer controller identity did not advance');

  const staleFrame = { seq: 1, type: 'SAMPLE', temperatureC: 11 };
  pending[0].onPage([staleFrame], { more: false });
  pending[0].resolve([staleFrame]);
  await firstPromise;
  if (ui.logView?.controller !== secondController || ui.logView.frames.length !== 0) {
    throw new Error('stale same-id response mutated the replacement viewer');
  }

  const currentFrame = { seq: 2, type: 'SAMPLE', temperatureC: 22, elapsedMs: 1000 };
  pending[1].onPage([currentFrame], { more: false });
  if (ui.logView.frames[0] !== currentFrame) throw new Error('current viewer page was rejected');
  pending[1].resolve([currentFrame]);
  await secondPromise;
  if (ui.logView?.controller !== secondController || ui.logView.frames[0] !== currentFrame) {
    throw new Error('current viewer result was not committed');
  }
  if (node('#exportLogBtn').disabled) throw new Error('completed current viewer did not enable export');
}

async function checkSparklineInflightDedup() {
  const source = extract(
    'async function loadRecipeSparklinePoints(id)',
    '\nasync function renderRecipeSparkline',
  );
  const targetCurveCache = new Map();
  const ui = { recipes: [] };
  function interpolatedDisplaySegments(points) { return [points]; }
  const canonicalRecipeCurve = eval(`(${extract('async function canonicalRecipeCurve(id)', '\nasync function loadRecipeCurve')})`);
  const calls = [];
  let resolveRequest;
  function recipeMeta() { return { previewPoints: [] }; }
  function request(path, options) {
    calls.push({ path, options });
    return new Promise(resolve => { resolveRequest = resolve; });
  }

  const loadRecipeSparklinePoints = eval(`(${source})`);
  const first = loadRecipeSparklinePoints('same-recipe');
  const second = loadRecipeSparklinePoints('same-recipe');
  await Promise.resolve();
  if (calls.length !== 1) throw new Error('same recipe issued duplicate in-flight curve requests');
  if (calls[0].options.headers['X-Recipe-Id'] !== 'same-recipe') {
    throw new Error('sparkline curve request lost the recipe identity header');
  }
  resolveRequest({ json: async () => ({ points: [[0, 20], [1000, 100]] }) });
  const [firstPoints, secondPoints] = await Promise.all([first, second]);
  if (JSON.stringify(firstPoints) !== JSON.stringify(secondPoints) || firstPoints.length !== 2) {
    throw new Error('deduplicated sparkline callers did not share the decoded points');
  }
  if (!targetCurveCache.get('same-recipe')?.curve) {
    throw new Error('sparkline request did not transition from in-flight to cache');
  }
  await loadRecipeSparklinePoints('same-recipe');
  if (calls.length !== 1) throw new Error('cached sparkline issued another curve request');
}

function checkRecoveredLogTimeline() {
  const source = extract('function logSampleFrames(frames)', '\nasync function viewLog(log)');
  const { logSampleFrames, logDurationMs } = new Function(
    `${source}; return {logSampleFrames,logDurationMs};`,
  )();
  const frames = [
    { seq: 0, type: 'START', deviceTimeMs: 984611, elapsedMs: 0 },
    { seq: 3, type: 'SAMPLE', deviceTimeMs: 985653, elapsedMs: 0 },
    { seq: 442, type: 'SAMPLE', deviceTimeMs: 1424664, elapsedMs: 438061 },
    // Recovery wrote this FINISH after reboot: its device clock and elapsed
    // time must not stretch the chart to roughly 49 days through uint32 wrap.
    { seq: 443, type: 'FINISH', deviceTimeMs: 467, elapsedMs: 0 },
  ];
  const samples = logSampleFrames(frames);
  if (samples.length !== 2 || samples.some(frame => frame.type !== 'SAMPLE')) {
    throw new Error('log chart timeline includes non-sample journal frames');
  }
  if (logDurationMs({ durationMs: 0 }, frames) !== 438061) {
    throw new Error('recovered log duration did not use the maximum persisted sample elapsed time');
  }
}

async function checkStopRefreshAbortIsNonFatal() {
  const source = extract('async function control(action)', '\nfunction requestRoastStop');
  const ui = {
    controlPending: false,
    stopPending: false,
    stateAbort: { abort() {} },
    telemetryAbort: { abort() {} },
  };
  const toasts = [];
  let pollScheduled = false;
  function updateControls() {}
  async function priorityControl() { return { accepted: true }; }
  async function controlAlreadyApplied() { return false; }
  async function request() { throw new Error('HTTP fallback must not run'); }
  async function ensureLease() { return 'lease'; }
  async function deviceFetch() { throw new DOMException('Signal is aborted without a reason', 'AbortError'); }
  function updateState() {}
  function toast(message, bad = false) { toasts.push({ message, bad }); }
  function pollState() {}
  function setTimeout(callback) { pollScheduled = callback === pollState; return 1; }
  const control = eval(`(${source})`);
  const accepted = await control('stop');
  if (!accepted || ui.controlPending || ui.stopPending) {
    throw new Error('successful stop did not release its pending state after an aborted refresh');
  }
  if (!pollScheduled || toasts.length !== 1 || toasts[0].bad || toasts[0].message !== 'Kühlung gestartet.') {
    throw new Error('aborted post-stop refresh leaked as a user-facing control failure');
  }
}

function checkSha256Fallback() {
  const source = extract('function sha256Fallback(buffer)', '\nasync function sha256Hex');
  const sha256Fallback = eval(`(${source})`);
  for (const text of ['', 'abc', 'CoffeeRoast OTA']) {
    const bytes = new TextEncoder().encode(text);
    const expected = createHash('sha256').update(bytes).digest('hex');
    if (sha256Fallback(bytes.buffer) !== expected) {
      throw new Error(`SHA-256 fallback mismatch for ${JSON.stringify(text)}`);
    }
  }
  const bytes = new Uint8Array(1_600_000);
  for (let index = 0; index < bytes.length; index++) bytes[index] = (index * 31 + 17) & 0xff;
  const expected = createHash('sha256').update(bytes).digest('hex');
  if (sha256Fallback(bytes.buffer) !== expected) {
    throw new Error('SHA-256 fallback mismatch for OTA-sized input');
  }
}

async function checkAcceptedStartAbortIsConfirmedByState() {
  const source = extract('async function sendHttpControlFallback(action,requestId,stopping)', '\nasync function control(action)');
  const ui = { stateAbort: null, telemetryAbort: null };
  const calls = [];
  async function ensureLease() { return '0123456789abcdef'; }
  async function request(path, options) {
    calls.push({ path, options });
    throw new DOMException('The operation was aborted', 'AbortError');
  }
  function isAbortLike(error) { return error?.name === 'AbortError'; }
  async function controlAlreadyApplied(action, attempts) {
    return action === 'start' && attempts === 3;
  }
  const sendHttpControlFallback = eval(`(${source})`);
  await sendHttpControlFallback('start', 'start-race', false);
  if (calls.length !== 1 || calls[0].path !== '/api/v1/control/start' || calls[0].options.timeoutMs !== 8000) {
    throw new Error('start fallback did not issue the bounded HTTP control request');
  }
}

await checkRepeatedLogListLoad();
await checkSameIdViewerRace();
await checkSparklineInflightDedup();
await checkStopRefreshAbortIsNonFatal();
await checkAcceptedStartAbortIsConfirmedByState();
checkSha256Fallback();
checkRecoveredLogTimeline();
console.log('device web UI lifecycle races passed');
