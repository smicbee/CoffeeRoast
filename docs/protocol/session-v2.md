# CoffeeRoast Session V2 wire protocol

Status: normative product contract. `session-v2.schema.json` validates message shape; runtime validates ordering, boot identity, state/revision causality, command admission, and retention.

## 1. Transport, endpoint, and authority

HTTP bootstrap discovers supported protocol versions and the version-specific endpoint. A V2 client then opens `/api/v2/session` and sends a V2 `hello`; the endpoint always selects protocol 2. Other protocol versions use their own endpoint and schema. A wrong or non-V2 first WebSocket frame closes with WebSocket code 1002, with no JSON V2 close envelope. JSON `close` is only post-handshake and therefore always protocolVersion 2.

The ESP32 is the sole state and safety authority. Android's native service owns networking; its WebView only renders service state. One station-subnet WebSocket per client carries handshake, snapshots, ordered critical events, replaceable telemetry, commands, acknowledgements, results, keepalive, and resync. HTTP remains for bootstrap, discovery, bulk resources, and V1 fallback; USB is setup/recovery/offline fallback. Six concurrent sessions are supported.

**Shared-LAN threat model (intentional):** V2 runtime control is subnet-authorized, not bearer-authorized. Any source address on the ESP32 station subnet may observe and submit `start`, `pause`, `resume`, `stop`, and `acknowledge`. Firmware rejects V2 upgrade/control from the recovery AP, non-station interfaces, and routed/WAN sources. Admin OTA, calibration, and WLAN operations remain on existing authenticated/token-protected HTTP paths and operation locks; V2 has no admin command. STOP is intentionally available to every station-subnet V2 client. Session/request IDs are not credentials. Local safety/interlocks remain authoritative. Stronger authentication, if wanted, requires a future protocol revision, not divergent V2 behavior.

Frames are UTF-8 JSON objects, at most **4096 bytes** including framing. Unknown fields, types, commands, or messages are rejected; no secrets or personal data may appear in a frame. IDs are bounded ASCII. `reasonCode` and enums are authoritative; human `message` is optional and non-authoritative.

## 2. Handshake and snapshots

Every V2 message has `protocolVersion: 2`, stable `deviceId`, and per-boot `bootId`. `hello.supportedProtocolVersions` must contain 2. `welcome` advertises the fixed initial implementation profile: six sessions, 4096-byte frames, 64 critical events, 16 normal command-queue entries, one independent STOP priority latch with bounded per-session correlation, 32 idempotency records, 120-second terminal retention, 16 per-session critical references, one replaceable telemetry slot, 8192 pending serialized bytes per session, and a 5000 ms runtime-command deadline.

The authoritative firmware vocabulary is lowercase: `idle`, `ready`, `preheat`, `roasting`, `paused`, `interrupted`, `cooling`, `completed`, `fault`. `snapshotCore` and `fullSnapshot` always contain `recipeId` and `recipeRevision`; both are nullable as a pair: both null or both non-null. Retained run context may remain present in `preheat`, `cooling`, `completed`, or `interrupted`; recipe presence is not inferred from state.

```json
{"type":"hello","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","clientInstanceId":"android-michael-01","supportedProtocolVersions":[2]}
```

```json
{"type":"welcome","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","serverSessionId":"sess-7f31","stateRevision":18,"eventSeq":42,"telemetrySeq":901,"capabilities":{"commands":["start","pause","resume","stop","acknowledge"],"maxSessions":6,"maxFrameBytes":4096,"criticalEventRing":64,"commandQueue":16,"stopPriorityLatches":1,"stopCorrelationsPerSession":1,"idempotencyRecords":32,"terminalRetentionSeconds":120,"perSessionCriticalRefs":16,"telemetrySlots":1,"maxPendingSerializedBytes":8192,"commandDeadlineMs":5000,"telemetryHz":2},"snapshot":{"state":"idle","heaterOn":false,"fanPwm":0,"temperatureC":24.2,"setpointC":0,"recipeId":null,"recipeRevision":null,"failsafeLatched":false}}
```

```json
{"type":"snapshot","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","stateRevision":18,"eventSeq":42,"telemetrySeq":901,"snapshot":{"state":"idle","heaterOn":false,"fanPwm":0,"temperatureC":24.2,"setpointC":0,"recipeId":null,"recipeRevision":null,"failsafeLatched":false}}
```

```json
{"type":"event","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","eventSeq":43,"stateRevision":19,"eventKind":"roast_started","snapshot":{"state":"preheat","heaterOn":false,"fanPwm":80,"recipeId":"ethiopia-light","recipeRevision":7}}
```

```json
{"type":"telemetry","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","stateRevision":19,"telemetrySeq":902,"sample":{"temperatureC":24.5,"heaterOn":false,"fanPwm":80}}
```

## 3. Streams and resumption

Critical events are ordered in a 64-event ring and carry the resulting `snapshotCore`; they are never coalesced for a healthy client. Telemetry is replaceable and may be coalesced. `resync.eventSeq` and `resync.telemetrySeq` are the client's last applied event and telemetry cursors. A gap, wrong boot, or wrong/old cursor causes `resync`/`resetRequired` and adoption of a full snapshot; old cursors cannot be resumed. A session with 16 critical references, one telemetry slot, or 8192 pending serialized bytes exceeded sends `slow_client` if possible, then closes. State and safety continue locally.

## 4. Commands and exact idempotency

A command contains `requestId`, `bootId`, typed command, `expectedStateRevision`, and payload. `start` has `recipeId` and `recipeRevision`; pause/resume/acknowledge have empty payloads; STOP has an empty payload and may use an integer or null revision. Start, pause, resume, and acknowledge require an integer revision. Execution never blocks STOP on a mismatch, but an observed integer is recorded diagnostically.

The idempotency fingerprint is equality of the parsed typed tuple `(bootId, command, expectedStateRevision, payload fields in schema order)`. Envelope, device, session, and requestId are excluded. ASCII IDs/recipe strings compare byte-for-byte; integers compare as parsed normalized values; JSON whitespace/member order never matters.

The initial profile has exactly 32 fixed idempotency slots. Each slot is a record keyed by the exact composite `(requestId, typedFingerprint)`; lookup compares that composite first. Terminal records are retained for exactly 120 seconds and in-flight records are never evicted. An exact active record reuses its original `commandSeq` and reports `in_flight`; an exact retained terminal record reuses its original sequence and replays the exact stored result as `duplicate`. Every `commandAck` and `commandResult` carries machine-readable `retryDisposition`: `retained` means this exact composite has a record/result and an exact retry inside retention reuses its command sequence/result; `not_retained` means the sole pre-`RECEIVED` full-table overload exception below.

If no exact record exists but any non-expired slot has the same `requestId` with a different fingerprint, the attempt is an ID-reuse conflict. If a free or expired slot exists, reserve a separate conflict record under that composite, allocate one new `commandSeq`, send `rejected`/`request_id_reused`, then terminal `conflict`/`request_id_reused`, and retain that record for exactly 120 seconds. Repeating that exact bad composite replays the same conflict sequence/result; it never alters another record. Each distinct bad fingerprint consumes one of the same 32 slots; there is no unbounded side table.

If all 32 slots are non-expired or in-flight, the sole explicit unrecorded overload exception occurs before `RECEIVED` reservation: allocate a fresh monotonic `commandSeq`, send `rejected`/`queue_full` with `retryDisposition: not_retained`, then terminal `busy`/`queue_full` with the same disposition, without executing or retaining it. After backoff, the same composite may be retried and receives a fresh `commandSeq`/new admission decision. Every other ACK/result, including recorded command-queue busy, has `retryDisposition: retained`. `commandSeq` is monotonic for every syntactically valid command attempt; it is reused only for an exact retained or in-flight composite. All new composites and unrecorded overload replies get a new sequence.

When all records for a `requestId` have individually expired and none is in-flight, a later same-ID command is treated as a new request. Clients violate the retry contract if they reuse it: after terminal expiry they must obtain a fresh snapshot and use a never-before-used `requestId`. `expectedStateRevision` remains the safety guard against stale re-execution.

### Normative lifecycle state machine

For every syntactically and schema-valid command whose `deviceId` and current `bootId` are correct, the sole firmware actor first looks up the exact composite `(requestId, typedFingerprint)`. An exact `RECEIVED`, `QUEUED`, or executing record returns `in_flight` with the original `commandSeq`; an exact retained terminal returns `duplicate` with the original sequence and exact stored result. If there is no exact record, the actor checks for a non-expired same-`requestId` record with a different fingerprint. A free or expired slot permits a separate conflict record under the new composite; it receives one new sequence, `rejected`/`request_id_reused`, then terminal `conflict`/`request_id_reused`, retained for 120 seconds. No record may alter another composite.

Otherwise, for a new composite, the actor reserves a fixed slot in state `RECEIVED` and allocates the next monotonic `commandSeq` atomically before state lookup or queue operation. The 5000 ms command deadline starts at `RECEIVED`. If no slot can be reserved because all 32 are non-expired or in-flight, the actor takes the sole unrecorded overload path instead: it allocates a fresh sequence, sends `rejected`/`queue_full` with `retryDisposition: not_retained`, then terminal `busy`/`queue_full` with `retryDisposition: not_retained`, without executing or retaining it. After backoff, the same composite may receive a new sequence/new admission decision. No other actor may allocate, reserve, transition, execute, or emit for an admitted record.

An accepted normal command transitions `RECEIVED -> QUEUED` exactly once. The firmware sends `accepted` only after queue admission succeeds; it then executes the command only in the sole firmware actor and emits/retains exactly one terminal result. STOP uses an independent priority latch, but its correlation record still transitions `RECEIVED -> QUEUED -> terminal`; its ACK is sent only after both latch and correlation admission. The single global latch may coalesce concurrent STOP intent, while each of the six sessions has at most one pending STOP correlation; excess distinct per-session STOP attempts are rejected `busy`/`queue_full`. Exact duplicates reuse the original correlation.

An admission rejection may transition `RECEIVED -> terminal` without `QUEUED`; its `rejected` ACK is ordered before its immediate terminal result. The terminal result is retained before it is broadcast or replied on the submitting session. On that submitting session the ACK always precedes the result. `stateRevision` increments if and only if `changed:true`; therefore `applied` is the only changed outcome. The optional human `message` is never authoritative.

### Lifecycle and deterministic result matrix

| Admission | Meaning and required behavior |
|---|---|
| `accepted` | New typed command; reserve ID/sequence, queue once, and emit exactly one terminal result later. |
| `in_flight` | Same ID and typed fingerprint while active; do not queue again. ACK uses original sequence; original terminal result is delivered/replayed. |
| `duplicate` | Same ID/fingerprint with retained terminal result; ACK uses original sequence, then replay the exact stored result. |
| `rejected` | Syntactically valid attempt not queued; ACK has its allocated attempt sequence and `reasonCode`, immediately followed by terminal `rejected`/`busy`/`conflict` with the same sequence. All recorded rejections are `retained`; only the unrecorded full-table overload pair is `not_retained`. |
| same ID, different fingerprint | If a slot is available, rejected ACK with `request_id_reused`; allocate a distinct conflict record and sequence; terminal `conflict`, `changed:false`; retain and replay that exact conflict composite without altering the original. |

Terminal outcomes are `applied`, `no_op`, `stale`, `rejected`, `conflict`, `busy`. The exhaustive outcome/reason matrix is: `applied` => `changed:true`, no reason, `retained`; `no_op` => `changed:false`, `already_in_state`, `retained`; `stale` => `changed:false`, `state_revision_mismatch`, `retained`; `conflict` => `changed:false`, `request_id_reused`, `retained`; `busy` => `changed:false`, `queue_full`, with `retained` for a recorded command-queue busy or `not_retained` only for the unrecorded full-table overload; and `rejected` => `changed:false`, exactly one of `invalid_state`, `unsafe`, `operation_locked`, `protocol_error`, all `retained`. No other outcome/reason/disposition combination is valid. ACKs with `accepted`, `in_flight`, or `duplicate` require `retained` and have no reason. A `rejected` ACK is limited to these admission pairs: `request_id_reused` -> terminal `conflict`/`request_id_reused`/`retained`; `queue_full` -> terminal `busy`/`queue_full`, with `retained` for recorded busy and `not_retained` only for the unrecorded overload; `operation_locked` -> terminal `rejected`/`operation_locked`/`retained`; `protocol_error` -> terminal `rejected`/`protocol_error`/`retained`. ACK and result for one attempt must carry the same disposition, and ACK precedes result. The schema enforces the message-local branches; runtime enforces the ACK-to-terminal pair and disposition equality. Clients branch on `retryDisposition`, never infer retryability from `queue_full` alone. `message` is optional, bounded, and never a branch key. Runtime commands time out at 5000 ms from `RECEIVED` to terminal `rejected`/`protocol_error`; STOP's safety-prioritized latch remains independent.

### Client correlation and loss recovery

These cross-message rules are runtime/client logic, intentionally outside JSON Schema. A client correlates every ACK and terminal result by the exact tuple `(bootId, requestId, commandSeq)` and retains the submitted typed fingerprint alongside the request. It must not infer a disposition from `queue_full` alone or fabricate a terminal result.

- **ACK-only:** For `retryDisposition: retained`, if no terminal result arrives by the 5000 ms command deadline plus a bounded transport allowance, reconnect/resync. If `bootId` is unchanged, resend the exact same `requestId` and typed fingerprint (never a new ID) to obtain `in_flight` or `duplicate` plus the stored result. For `not_retained`, the command was never executed; after bounded backoff the client may retry the exact same composite, which receives a new `commandSeq` and admission decision.
- **Result-only:** The terminal result and its `retryDisposition` are authoritative. Apply its snapshot/result once; do not wait for a missing ACK.
- **Neither ACK nor result / connection loss:** Reconnect and obtain an authoritative snapshot first. If the boot is unchanged and the intent is still required, resend the exact same composite; retained storage, the optimistic state revision, or STOP idempotency prevents an unsafe duplicate effect. If the boot changed, never replay the old command; reconcile and issue a fresh command with a new `requestId` only after a user/current-state decision.
- **Inconsistent frames:** An ACK/result with the same `bootId`+`requestId` but different `commandSeq`, or the same correlation tuple with a different `retryDisposition`, is `protocol_error`. Discard neither silently and do not auto-issue a new command: close/reconnect, perform a full resync, then follow the unknown-result procedure above.

```json
{"type":"command","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","requestId":"android-michael-01:000042","command":"start","expectedStateRevision":18,"payload":{"recipeId":"ethiopia-light","recipeRevision":7}}
```

```json
{"type":"commandAck","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","requestId":"android-michael-01:000042","commandSeq":77,"admission":"accepted","retryDisposition":"retained"}
```

```json
{"type":"commandResult","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","requestId":"android-michael-01:000042","commandSeq":77,"outcome":"applied","changed":true,"stateRevision":19,"retryDisposition":"retained","snapshot":{"state":"roasting","heaterOn":false,"fanPwm":80,"temperatureC":24.5,"setpointC":180,"recipeId":"ethiopia-light","recipeRevision":7,"failsafeLatched":false}}
```

```json
{"type":"commandResult","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","requestId":"android-michael-01:000043","commandSeq":78,"outcome":"stale","changed":false,"stateRevision":19,"retryDisposition":"retained","snapshot":{"state":"roasting","heaterOn":false,"fanPwm":80,"temperatureC":24.5,"setpointC":180,"recipeId":"ethiopia-light","recipeRevision":7,"failsafeLatched":false},"reasonCode":"state_revision_mismatch"}
```

```json
{"type":"resetRequired","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","reason":"cursor_too_old","stateRevision":19,"eventSeq":43,"telemetrySeq":902,"snapshot":{"state":"roasting","heaterOn":false,"fanPwm":80,"temperatureC":24.5,"setpointC":180,"recipeId":"ethiopia-light","recipeRevision":7,"failsafeLatched":false}}
```

```json
{"type":"ping","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","nonce":"ping-0001"}
```

```json
{"type":"pong","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","nonce":"ping-0001"}
```

```json
{"type":"resync","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","eventSeq":43,"telemetrySeq":902}
```

```json
{"type":"close","protocolVersion":2,"deviceId":"cr-esp32-01","bootId":"boot-20260901-a","code":"protocol_error","message":"unsupported message"}
```

## 5. Compatibility and errors

Legacy serial/V1 terms such as `running` and `failsafe` are compatibility-history vocabulary only; they are never valid V2 state values. The parity document maps legacy `running` to V2 `roasting` and legacy `failsafe` to V2 `fault` (with `failsafeLatched` retaining the safety latch detail). V1 clients do not participate in V2 resume or idempotency and must use the explicit adapter.

Peers must reject malformed input with protocol error. Post-handshake JSON close messages are bounded and non-secret. Safety does not depend on network authentication.
