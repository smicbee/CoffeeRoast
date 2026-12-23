import assert from 'node:assert/strict';
import {test} from 'node:test';
import fs from 'node:fs';
import {ConfigSerialTransport} from '../src/config-serial.js';

const encode = text => new TextEncoder().encode(text);
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
async function eventually(predicate, timeout = 600) {
  const until = performance.now() + timeout;
  while (!predicate() && performance.now() < until) await sleep(5);
  assert.ok(predicate(), 'bounded receive-loop recovery');
}
async function fixture(onCommand = () => {}) {
  let controller, stream;
  const calls = {open: 0, close: 0, signals: 0, commands: [], logs: []};
  const makeStream = () => new ReadableStream({start(c) { controller = c; }});
  const port = {
    readable: null, writable: null,
    getInfo: () => ({usbVendorId: 0x303a, usbProductId: 0x1001}),
    async open() {
      calls.open++;
      this.readable = stream = makeStream();
      this.writable = new WritableStream({write(bytes) {
        const command = new TextDecoder().decode(bytes).trim();
        calls.commands.push(command);
        onCommand(command);
      }});
    },
    async close() { assert.equal(this.readable?.locked ?? false, false); calls.close++; this.readable = this.writable = null; },
    async setSignals() { calls.signals++; },
  };
  Object.defineProperty(globalThis, 'navigator', {value: {serial: {getPorts: async () => [port]}}, configurable: true});
  const transport = new ConfigSerialTransport(message => calls.logs.push(message));
  // Handshake is covered by config-serial.test.mjs; isolate the production read loop here.
  transport.handshake = async () => {};
  await transport.connect(port);
  return {
    transport, port, calls,
    feed: text => controller.enqueue(encode(text)),
    fail({fatal = false} = {}) {
      const previous = controller;
      port.readable = fatal ? null : stream = makeStream();
      previous.error(new DOMException('Simulated USB receive failure', 'NetworkError'));
    },
  };
}

test('recoverable input error accepts a later status on the same port, without replay/reset', async () => {
  const f = await fixture();
  try {
    f.feed('{"discardedPartial":');
    await sleep(5);
    const result = f.transport.request('fan-request-fixture', line => line.includes('accepted'), 100).then(
      () => ({ok: true}), error => ({error}));
    await eventually(() => f.calls.commands.length === 1);
    f.fail();
    assert.ok((await result).error, 'interrupted command must not claim success');
    await eventually(() => f.port.readable.locked);
    const next = f.transport.request('status', line => line.includes('READY'), 200);
    await eventually(() => f.calls.commands.length === 2);
    f.feed('{"state":"READY"}\n');
    assert.equal(await next, '{"state":"READY"}');
    assert.equal(f.transport.connected, true);
    assert.deepEqual(f.calls.commands, ['fan-request-fixture', 'status']);
    assert.equal(f.calls.open, 1);
    assert.equal(f.calls.signals, 1, 'no reset or re-open signals during recovery');
    assert.equal(f.calls.close, 0);
  } finally { await f.transport.disconnect(); }
});

test('a stream failure between ACK and next write cannot continue the interrupted transaction', async () => {
  const f = await fixture();
  try {
    const operation = f.transport.runExclusive(async () => {
      await f.transport.writeRaw('api.begin 1 10');
      f.fail();
      await sleep(100); // let a replacement reader become available first
      await f.transport.writeRaw('api.commit 1');
    });
    await assert.rejects(operation);
    assert.deepEqual(f.calls.commands, ['api.begin 1 10']);
  } finally { await f.transport.disconnect(); }
});

test('real USB HTTP framing recovers after lost fan-update response, never replays that write', async () => {
  const requests = [];
  let chunks = [], id = 0;
  const f = await fixture(command => {
    const args = command.split(' ');
    id = Number(args[1]);
    let offset = 0;
    if (args[0] === 'api.begin') chunks = [];
    if (args[0] === 'api.chunk') {
      chunks.push(Buffer.from(args[3], 'hex'));
      offset = Number(args[2]) + chunks.at(-1).length;
    }
    f.feed(JSON.stringify({kind: 'api.ack', id, ok: true, nextOffset: offset}) + '\n');
    if (args[0] !== 'api.commit') return;
    const request = Buffer.concat(chunks).toString();
    requests.push(request.split('\r\n')[0]);
    if (request.startsWith('PUT ')) {
      // The simulated device applied the command; only its reply was lost.
      setTimeout(() => f.fail(), 5);
      return;
    }
    const http = Buffer.from('HTTP/1.1 200 OK\r\nContent-Length: 17\r\n\r\n{"state":"READY"}');
    for (const frame of [
      {kind: 'api.response.begin', id},
      {kind: 'api.response.chunk', id, offset: 0, data: http.toString('hex')},
      {kind: 'api.response.end', id, ok: true, bytes: http.length},
    ]) f.feed(JSON.stringify(frame) + '\n');
  });
  try {
    const source = fs.readFileSync(new URL('../src/roaster-usb-bridge.js', import.meta.url), 'utf8');
    const body = source.slice(0, source.indexOf('globalThis.fetch =')).replace(/^import .*;\n/gm, '');
    const apiFetch = new Function('takeViewTransport', 'ConfigSerialTransport', 'location',
      body + '\nreturn apiFetch;')(() => f.transport, ConfigSerialTransport, {href: 'https://example.test/'});
    await assert.rejects(apiFetch('/api/v1/output-test/fan-preview', {
      method: 'PUT', headers: {'X-Request-Id': 'fixture-only-1', 'X-Preview-Fan-Centipercent': '4400'},
    }), /Simulated USB/);
    await eventually(() => f.port.readable.locked);
    const response = await apiFetch('/api/v1/state');
    assert.deepEqual(await response.json(), {state: 'READY'});
    assert.deepEqual(requests, ['PUT /api/v1/output-test/fan-preview HTTP/1.1', 'GET /api/v1/state HTTP/1.1']);
    assert.equal(f.calls.open, 1);
    assert.equal(f.calls.close, 0);
    assert.equal(f.calls.signals, 1);
  } finally { await f.transport.disconnect(); }
});

test('repeated failures without input exhaust the bounded recovery budget', async () => {
  const f = await fixture();
  try {
    for (let n = 1; n <= 3; n++) {
      f.fail();
      await eventually(() => f.calls.logs.length === n);
      if (n < 3) await eventually(() => f.port.readable.locked);
    }
    await f.transport.readLoopPromise;
    assert.equal(f.calls.logs.length, 3);
    assert.equal(f.port.readable.locked, false);
    await assert.rejects(f.transport.readLine(), /Simulated USB/);
    assert.equal(f.calls.open, 1);
  } finally { await f.transport.disconnect(); }
});

test('reconnect waits for the previous request to unwind instead of inheriting its writer', async () => {
  const f = await fixture();
  let release;
  const gate = new Promise(resolve => { release = resolve; });
  try {
    let active = false;
    const pending = f.transport.runExclusive(async () => {
      active = true;
      await gate;
      await f.transport.writeRaw('old-command');
    }).catch(e => e);
    await eventually(() => active);
    await f.transport.disconnect();
    let reconnected = false;
    const reconnect = f.transport.connect(f.port).then(() => { reconnected = true; });
    await sleep(20);
    assert.equal(reconnected, false);
    release();
    assert.ok(await pending instanceof Error);
    await reconnect;
    assert.deepEqual(f.calls.commands, []);
    assert.equal(f.calls.open, 2);
  } finally { release?.(); await f.transport.disconnect(); }
});

test('fatal input loss rejects waiters promptly and never reopens the device', async () => {
  const f = await fixture();
  try {
    const pending = f.transport.readLine(2000).then(() => 'unexpected', e => e.name);
    f.fail({fatal: true});
    assert.equal(await Promise.race([pending, sleep(300).then(() => 'timeout')]), 'NetworkError');
    await assert.rejects(f.transport.readLine(2000), /Simulated USB/);
    assert.equal(f.calls.open, 1);
  } finally { await f.transport.disconnect(); }
});

test('manual disconnect cancels receive recovery and queued work; next connection has one reader', async () => {
  const f = await fixture();
  let release;
  const gate = new Promise(resolve => { release = resolve; });
  try {
    const active = f.transport.runExclusive(async () => { await gate; });
    const queued = f.transport.runExclusive(() => f.transport.writeRaw('must-not-run'));
    // Attach failure handlers before disconnect rejects in-flight operations.
    const activeResult = active.catch(e => e);
    const queuedResult = queued.catch(e => e);
    f.fail();
    await f.transport.disconnect();
    release();
    await activeResult;
    assert.ok(await queuedResult instanceof Error);
    assert.deepEqual(f.calls.commands, []);
    assert.equal(f.transport.reader, null);
    assert.equal(f.transport.connected, false);
    await f.transport.connect(f.port);
    const status = f.transport.request('status', line => line.includes('READY'), 200);
    await eventually(() => f.calls.commands.length === 1);
    f.feed('{"state":"READY"}\n');
    assert.equal(await status, '{"state":"READY"}');
    assert.equal(f.port.readable.locked, true);
  } finally { release?.(); await f.transport.disconnect(); }
});
