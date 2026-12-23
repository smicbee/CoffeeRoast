import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import Ajv2020 from 'ajv/dist/2020.js';

const protocolDir = path.resolve(new URL('../../docs/protocol/', import.meta.url).pathname);
const fixtureDir = path.join(protocolDir, 'fixtures/session-v2');
const index = JSON.parse(fs.readFileSync(path.join(fixtureDir, 'index.json'), 'utf8'));
const names = Object.keys(index.cases);

function canonicalSchemaResults(messages) {
  const ajv = new Ajv2020({ allErrors: true, strict: false });
  const validate = ajv.compile(JSON.parse(fs.readFileSync(path.join(protocolDir, 'session-v2.schema.json'), 'utf8')));
  return messages.map(message => validate(message));
}

function frameValid(raw) { return Buffer.byteLength(raw, 'utf8') <= 4096; }
function field(m, key, expected) { return expected === undefined || m[key] === expected; }
function runtimeValid(m, meta) {
  if (!field(m, 'deviceId', index.expectedDeviceId) || !field(m, 'bootId', index.expectedBoot)) return false;
  if (!field(m, 'stateRevision', meta.expectedStateRevision) || !field(m, 'type', meta.expectedType)) return false;
  if (m.eventSeq !== undefined && !field(m, 'eventSeq', (m.type === 'event' || m.type === 'resetRequired') ? 43 : index.expectedEventSeq)) return false;
  if (m.telemetrySeq !== undefined && !field(m, 'telemetrySeq', (m.type === 'telemetry' || m.type === 'resetRequired') ? 902 : index.expectedTelemetrySeq)) return false;
  if (meta.expectedRequestId !== undefined && (m.requestId !== meta.expectedRequestId || m.commandSeq !== meta.expectedCommandSeq)) return false;
  if (meta.admission !== undefined && m.admission !== meta.admission) return false;
  if (meta.retryDisposition !== undefined && m.retryDisposition !== meta.retryDisposition) return false;
  if (meta.outcome !== undefined && (m.outcome !== meta.outcome || m.changed !== meta.changed || m.retryDisposition !== meta.retryDisposition || m.reasonCode !== meta.reasonCode)) return false;
  if (meta.reason !== undefined && m.reason !== meta.reason) return false;
  if (meta.eventKind !== undefined && m.eventKind !== meta.eventKind) return false;
  return true;
}

const raws = names.map(name => fs.readFileSync(path.join(fixtureDir, index.cases[name].file), 'utf8'));
const messages = raws.map(raw => JSON.parse(raw));
const schemaResults = canonicalSchemaResults(messages);
const message = name => messages[names.indexOf(name)];
const meta = name => index.cases[name];

test('canonical corpus separates schema, exact UTF-8 frame, and runtime classification', () => {
  names.forEach((name, i) => {
    assert.equal(schemaResults[i], meta(name).schema === 'valid', `${name} schema classification`);
    assert.equal(frameValid(raws[i]), meta(name).frame === 'valid', `${name} UTF-8 frame bound`);
    assert.equal(schemaResults[i] && frameValid(raws[i]) && runtimeValid(messages[i], meta(name)), meta(name).runtime === 'valid', `${name} runtime classification`);
  });
});

test('baseline, telemetry advancement, and reset cursors are causally monotone', () => {
  for (const name of ['welcome', 'snapshot']) {
    assert.deepEqual([message(name).deviceId, message(name).bootId, message(name).eventSeq, message(name).telemetrySeq, message(name).stateRevision], ['cr-esp32-01', 'boot-20260901-a', 42, 901, 18]);
  }
  const telemetry = message('telemetry');
  assert.deepEqual([telemetry.deviceId, telemetry.bootId, telemetry.telemetrySeq, telemetry.stateRevision], ['cr-esp32-01', 'boot-20260901-a', 902, 19]);
  const reset = message('reset-required');
  assert.deepEqual([reset.deviceId, reset.bootId, reset.reason, reset.eventSeq, reset.telemetrySeq, reset.stateRevision], ['cr-esp32-01', 'boot-20260901-a', 'cursor_too_old', 43, 902, 19]);
  assert.equal(reset.eventSeq, meta('reset-required').expectedEventSeq);
  assert.equal(reset.telemetrySeq, meta('reset-required').expectedTelemetrySeq);
  assert.equal(reset.stateRevision >= message('snapshot').stateRevision, true);
});

test('ACK precedes and correlates with applied result using all causal metadata', () => {
  const ackIndex = names.indexOf('command-ack');
  const resultIndex = names.indexOf('command-result-applied');
  assert.ok(ackIndex < resultIndex);
  const ack = message('command-ack');
  const result = message('command-result-applied');
  for (const key of ['deviceId', 'bootId', 'requestId', 'commandSeq', 'retryDisposition']) assert.equal(ack[key], result[key], key);
  assert.equal(ack.admission, 'accepted');
  assert.equal(result.outcome, 'applied');
  assert.equal(result.changed, true);
  assert.equal(result.stateRevision, 19);
  assert.equal(meta('command-ack').causalGroup, meta('command-result-applied').causalGroup);
});

test('stale and conflict terminal results preserve exact semantics and identity', () => {
  for (const [name, outcome, changed, reason, requestId, seq] of [
    ['command-result-stale', 'stale', false, 'state_revision_mismatch', 'android-michael-01:000043', 78],
    ['command-result-conflict', 'conflict', false, 'request_id_reused', 'android-michael-01:000044', 79],
  ]) {
    const m = message(name);
    assert.deepEqual([m.deviceId, m.bootId, m.requestId, m.commandSeq, m.outcome, m.changed, m.reasonCode, m.retryDisposition], ['cr-esp32-01', 'boot-20260901-a', requestId, seq, outcome, changed, reason, 'retained']);
  }
});

test('cursor mismatch cases name the expected next cursor and reject wrong boot', () => {
  assert.equal(message('wrong-event-sequence').eventSeq, 44);
  assert.equal(meta('wrong-event-sequence').nextEventSeq, 43);
  assert.equal(message('wrong-telemetry-sequence').telemetrySeq, 904);
  assert.equal(meta('wrong-telemetry-sequence').nextTelemetrySeq, 902);
  assert.notEqual(message('wrong-boot').bootId, index.expectedBoot);
});
