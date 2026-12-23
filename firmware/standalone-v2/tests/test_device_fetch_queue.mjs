import assert from 'node:assert/strict';
import fs from 'node:fs';

const html = fs.readFileSync(new URL('../web/device-ui.html', import.meta.url), 'utf8');
const between = (start, end) => {
  const a = html.indexOf(start);
  const b = html.indexOf(end, a);
  assert.ok(a >= 0 && b >= 0, `missing source span: ${start}`);
  return html.slice(a, b);
};

function productionDeviceFetch(nativeFetch) {
  const source = between('const DEVICE_FETCH_MAX_PENDING=', '\nasync function request(');
  return Function('nativeFetch', `${source}\nreturn deviceFetch;`)(nativeFetch);
}

async function expectAbort(promise, label) {
  await assert.rejects(promise, error => error?.name === 'AbortError', label);
}

// Regression coverage starts with the pre-fix RED case recorded in tickets/multiclient-fairness/ui-red.log.
{
  let releaseBody;
  const started = [];
  const nativeFetch = async path => {
    started.push(path);
    if (path === '/blocked') {
      await new Promise(resolve => { releaseBody = resolve; });
    }
    return new Response(path === '/blocked' ? 'blocked' : path);
  };
  const deviceFetch = productionDeviceFetch(nativeFetch);
  const first = deviceFetch('/blocked', { timeoutMs: 40, priority: 'history' });
  await new Promise(resolve => setTimeout(resolve, 0));
  const second = deviceFetch('/fresh-state', { priority: 'state' });
  await new Promise(resolve => setTimeout(resolve, 5));
  assert.deepEqual(started, ['/blocked'], 'next request must wait for blocked body');
  releaseBody();
  await Promise.all([first, second]);
  assert.deepEqual(started, ['/blocked', '/fresh-state'], 'state request must recover after body');
}

{
  const started = [];
  const gates = new Map();
  const nativeFetch = async path => {
    started.push(path);
    await gates.get(path);
    return new Response(path);
  };
  const deviceFetch = productionDeviceFetch(nativeFetch);
  gates.set('/history', Promise.resolve());
  gates.set('/state', Promise.resolve());
  gates.set('/control', Promise.resolve());
  await Promise.all([
    deviceFetch('/history', { priority: 'history' }),
    deviceFetch('/state', { priority: 'state' }),
    deviceFetch('/control', { priority: 'control' }),
  ]);
  assert.deepEqual(started, ['/control', '/state', '/history'], 'fresh/control traffic must outrank history');
}

{
  let calls = 0;
  const nativeFetch = async () => { calls++; return new Response('late'); };
  const deviceFetch = productionDeviceFetch(nativeFetch);
  const controller = new AbortController();
  const queued = deviceFetch('/queued', { signal: controller.signal });
  controller.abort();
  await expectAbort(queued, 'cancel before queue admission must reject');
  assert.equal(calls, 0, 'cancelled queued work must not reach native fetch');
}

{
  let release;
  const nativeFetch = async (_path, options) => {
    const response = new Response('body');
    response.arrayBuffer = () => new Promise((resolve, reject) => {
      release = resolve;
      options.signal.addEventListener('abort', () => reject(new DOMException('aborted', 'AbortError')), { once: true });
    });
    return response;
  };
  const deviceFetch = productionDeviceFetch(nativeFetch);
  const pending = deviceFetch('/body-timeout', { timeoutMs: 10 });
  await expectAbort(pending, 'timeout must cover response body');
  release?.();
}

{
  let release;
  const nativeFetch = async path => {
    if (path === '/active') await new Promise(resolve => { release = resolve; });
    return new Response(path);
  };
  const deviceFetch = productionDeviceFetch(nativeFetch);
  const active = deviceFetch('/active');
  await new Promise(resolve => setTimeout(resolve, 0));
  const queued = Array.from({ length: 30 }, (_, index) => deviceFetch(`/queued-${index}`));
  await assert.rejects(Promise.race([deviceFetch('/overflow'), new Promise((_, fail) => setTimeout(() => fail(new Error('normal request admitted into reserved capacity')),30))]), /ausgelastet/, 'queue must reserve priority capacity');
  queued.push(deviceFetch('/reserved-state', {priority:'state'}));
  queued.push(deviceFetch('/reserved-stop', {priority:'control'}));
  await assert.rejects(deviceFetch('/overflow-control', {priority:'control'}), /ausgelastet/);
  release();
  await Promise.all([active, ...queued]);
}

{
  const started = [];
  let body;
  const deviceFetch = productionDeviceFetch(async path => {
    started.push(path);
    return path === '/body' ? new Response(new ReadableStream({start(controller){body=controller}}), {status:202,headers:{'X-Test':'retained'}}) : new Response(path);
  });
  const first = deviceFetch('/body');
  await new Promise(resolve => setTimeout(resolve, 0));
  const second = deviceFetch('/after-body');
  await new Promise(resolve => setTimeout(resolve, 5));
  assert.deepEqual(started, ['/body'], 'headers alone must never release the queue');
  body.enqueue(new TextEncoder().encode('complete')); body.close();
  const response = await first;
  assert.equal(response.status,202); assert.equal(response.headers.get('X-Test'),'retained');
  assert.equal(await response.text(),'complete');
  await second;
  assert.deepEqual(started,['/body','/after-body']);
}

{
  const deviceFetch = productionDeviceFetch(async path => new Response(null,{status:Number(path.slice(1))}));
  for(const status of [204,205,304]){
    const response = await deviceFetch('/'+status);
    assert.equal(response.status,status);
    assert.equal(response.body,null,'null-body HTTP status must remain null-bodied');
  }
}

{
  const started=[];
  const deviceFetch=productionDeviceFetch(async path=>{started.push(path);return new Response(path)});
  for(let i=0;i<3;i++)await deviceFetch('/prime'+i,{priority:'state'});
  await Promise.all([deviceFetch('/history',{priority:'history'}),deviceFetch('/stop',{priority:'control'})]);
  assert.deepEqual(started.slice(-2),['/stop','/history'],'history fairness must never jump ahead of Stop');
}

{
  const started=[];
  const deviceFetch=productionDeviceFetch(async (path,options)=>{
    started.push(path);
    if(path==='/timeout')return new Response(new ReadableStream({start(controller){options.signal.addEventListener('abort',()=>controller.error(new DOMException('aborted','AbortError')),{once:true})}}));
    return new Response(path);
  });
  const first=deviceFetch('/timeout',{timeoutMs:10});
  const rejected=expectAbort(first,'body timeout must reject');
  const next=deviceFetch('/recovered');
  await rejected;assert.equal(await (await next).text(),'/recovered');
  assert.deepEqual(started,['/timeout','/recovered'],'body timeout must release queue exactly once');
}

{
  const started=[];
  const deviceFetch=productionDeviceFetch(async path=>{started.push(path);return new Response(path)});
  await Promise.all([
    deviceFetch('/ordinary'),
    deviceFetch('/api/v1/state?fresh=1'),
    deviceFetch('/api/v1/control/lease',{method:'POST'}),
    deviceFetch('/api/v1/control/batch',{method:'POST'}),
  ]);
  assert.deepEqual(started,['/api/v1/control/lease','/api/v1/control/batch','/api/v1/state?fresh=1','/ordinary'],
    'all status/control call sites must receive priority without caller opt-in');
}

{
  const start = html.indexOf('async function pollTelemetry');
  const end = html.indexOf('\nfunction scaledDiagnosticFan', start);
  const source = html.slice(start, end);
  const ui = { activeView: 'live', stopPending: false, history: [], afterSeq: 0,
    historyFrozen: false, activeRunId: '', telemetryAbort: null };
  const pages = Array.from({ length: 4 }, (_, page) => ({
    samples: [{ seq: page + 1, runId: 1, state: 'ROASTING', processElapsedMs: page * 1000 }],
    nextAfterSeq: page + 1, more: page < 3,
  }));
  let page = 0;
  let timer;
  const deviceFetch = async () => ({ json: async () => pages[page++] });
  const logTransferActive = () => false;
  const activeTelemetryRunChanged = sample => { ui.activeRunId = String(sample.runId); };
  const setTimeout = callback => { timer = callback; return 1; };
  const clearTimeout = () => {};
  const pollTelemetry = Function('ui', 'deviceFetch', 'logTransferActive',
    'activeTelemetryRunChanged', 'setTimeout', 'clearTimeout', `${source}\nreturn pollTelemetry;`)
    (ui, deviceFetch, logTransferActive, activeTelemetryRunChanged, setTimeout, clearTimeout);
  await pollTelemetry();
  assert.equal(page, 2, 'catch-up must yield after a small fair batch');
  assert.ok(timer, 'remaining history must be scheduled for a later fair batch');
}

console.log('device fetch queue GREEN checks passed');
