import assert from 'node:assert/strict';
import fs from 'node:fs';
import {gunzipSync} from 'node:zlib';
import {ConfigSerialTransport} from '../src/config-serial.js';

const uiSource = fs.readFileSync(new URL('../roaster-ui.js', import.meta.url), 'utf8');
const bridgeSource = fs.readFileSync(new URL('../src/roaster-usb-bridge.js', import.meta.url), 'utf8');
const embeddedSource = fs.readFileSync(new URL('../../firmware/standalone-v2/web/device-ui.html', import.meta.url), 'utf8');
const embeddedAsset = fs.readFileSync(new URL('../../firmware/standalone-v2/examples/CoffeeRoastStandalone/DeviceWebUi.h', import.meta.url), 'utf8');
const embeddedAssetHtml = gunzipSync(Buffer.from(
  (embeddedAsset.match(/0x([0-9a-f]{2})/gi) || []).map(value => Number.parseInt(value.slice(2), 16)),
)).toString('utf8');

// A late line from an expired command must not become the reply for the next
// command, while a subsequent valid command must still complete normally.
const transport = new ConfigSerialTransport();
transport.connected = true;
const sent = [];
transport.writeRaw = async command => {
  sent.push(command);
  if (command === 'first') setTimeout(() => transport.pushLine('{"kind":"first"}'), 5);
  if (command === 'second') setTimeout(() => transport.pushLine('{"kind":"second"}'), 5);
};
await assert.rejects(
  transport.request('first', line => line.includes('never-matches'), 15),
  /Zeitüberschreitung/,
);
// This is the late reply from the first transaction. request() drains queued
// stale lines, and readMatchingLine also ignores a line arriving in-flight.
transport.pushLine('{"kind":"first"}');
const reply = await transport.request('second', line => line.includes('second'), 100);
assert.equal(reply, '{"kind":"second"}');
assert.deepEqual(sent, ['first', 'second']);

// The public bridge allocates one ID per transaction and deliberately has no
// retry path: an uncertain mutation must never be replayed with a new ID.
assert.match(bridgeSource, /const id = \+\+requestSequence/);
assert.match(bridgeSource, /transport\.runExclusive\(async \(\) =>/);
assert.match(bridgeSource, /coffeeroast-usb-disconnected/);
assert.match(bridgeSource, /coffeeroast-usb-reconnecting/);
assert.doesNotMatch(bridgeSource, /catch[\s\S]{0,300}apiFetch\(/);

// One state timeout is stale UI, not a disconnect. History remains untouched;
// only an actual state response resets the failure counter.
assert.match(uiSource, /function markStateStale\(\)/);
assert.match(uiSource, /ui\.networkFailures=Math\.min\(8/);
assert.match(uiSource, /ui\.networkFailures>=3\?'Keine Verbindung · Wiederverbindung/);
assert.match(uiSource, /ui\.manualDisconnect\|\|logTransferActive\(\)\|\|ui\.stopPending/);
assert.match(uiSource, /ui\.networkFailures\?Math\.min\(4000,500\*2\*\*Math\.min\(ui\.networkFailures,3\)\)/);
assert.match(uiSource, /coffeeroast-usb-disconnected/);
assert.match(uiSource, /ui\.manualDisconnect=true/);
assert.match(uiSource, /ui\.manualDisconnect=false/);
assert.doesNotMatch(uiSource, /function markStateStale[\s\S]{0,500}ui\.history=\[\]/);
assert.doesNotMatch(uiSource, /function markStateStale[\s\S]{0,500}control\('(?:start|stop)'/);

// The embedded standalone UI follows the same contract and the checked-in
// generated asset must carry it too.
for (const source of [embeddedSource, embeddedAssetHtml]) {
  assert.match(source, /networkFailures/);
  assert.match(source, /manualDisconnect/);
  assert.match(source, /requestJson/);
}

console.log('PASS: late USB reply, single timeout recovery, bounded permanent-disconnect state, and mutation no-replay guards');
