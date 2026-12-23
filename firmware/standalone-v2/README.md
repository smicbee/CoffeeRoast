# ESP32-S3 Standalone CoffeeRoast Controller

A host-validated standalone firmware and adapter stack that moves roasting control onto the device and exposes a small local API.

## Status
- **Host validation:** core + adapter boundary tests pass (`cmake --build` + `ctest`). The dedicated fault-injection target flips every bit and tests every truncated length of valid Wi-Fi, active-run, pairing-client and MQTT records under ASan/UBSan; corrupted or torn records must never decode successfully.
- **Standalone path:** Web-Serial WLAN provisioning, pairing, run persistence and recovery network paths are implemented in `examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino` and exercised via boundary tests.
- **Reset diagnostics (default on):** The release build enables the low-priority HTTPS reporter automatically. Custom builds can disable it with `COFFEEROAST_RESET_REPORTING=0`. It sends only schema version, random boot/event ID, SHA-256-derived pseudonymous device ID, firmware version, ESP reset reason/code, and uptime to the owned diagnostics intake over certificate-verified HTTPS. It never sends MAC/SSID/IP, credentials, secrets, user data, or core dumps. Local readback is `GET /api/v1/diagnostics/reset`; uploads are bounded to five exponential-backoff attempts and accept HTTP 200/202. No firmware auth secret is embedded.
- **UI transport:** CoffeeRoast V2 can switch between Legacy-WebSerial and Standalone-Device sessions with explicit mode-state guards.
- **Hardware verification:** fan-only cold HIL, real-device REST/WebSocket telemetry, WLAN scan/reconnect/candidate rollback and both mDNS service advertisements pass on `2.0.0-core10`. Recovery-AP BOOT-button timing, active-run router outage, power-loss recovery and an independent runtime airflow interlock remain pending on ESP32-S3. Default RC builds keep roast and calibration heating disabled until that interlock is validated explicitly.

## Profile control and staged calibration

The recipe remains the source of the planned fan schedule. The thermal controller now supports a hardware-specific feed-forward bias from target RoR and fan demand, filtered measured RoR feedback and three bounded PID gain-scheduling regions. A one-sided 0.35 %-per-degree trim reduces model bias only when measured temperature is already above the current trajectory; heat-up below the curve is unchanged. These model terms remain outside the persisted recipe and default to disabled/neutral until supervised hardware measurements exist; this avoids inventing heater power or process gains.

Calibration is split into two explicit API/UI modes:

- `fan-only` / `FAN_ONLY`: the runner requests exactly 0% heater for every phase and records only the commanded/applied fan ramp. This is the first hardware gate while the heater is physically disconnected.
- `thermal-step` / `THERMAL_STEP`: retains the supervised baseline, bounded heater pulse, cooling and IMC-style PID seed analysis. Physical heater output remains independently blocked unless the validated airflow-interlock build policy authorizes it.

`fanAppliedPercent` is the adapter's applied command, not proof of RPM or airflow. The cold report therefore validates command timing only; bean lift/ejection limits still require direct observation and, for release heating, an independent runtime interlock.

## Standalone-API capabilities

- Deterministic protocol v5 transport over serial and REST/WebSocket endpoints in local mode.
- NVS-backed, CRC-checked persistence for Wi-Fi credentials, pairing registry, zero-touch enrollment secret and active run context.
- Recovery-AP workflow:
  - If no WLAN credentials exist, an automatic setup AP starts after one second.
  - If the configured WLAN remains unavailable for 30 seconds, the same setup AP starts while background STA reconnect remains enabled.
  - The automatic AP is named `CoffeeRoast-<device suffix>`, uses WPA2 password/setup code `CoffeeRoast`, serves the device UI at `http://192.168.4.1`, and answers Android/iOS/Windows captive-portal probes through wildcard DNS.
  - `System -> WLAN einrichten` scans nearby networks, accepts manual SSIDs, tests candidates before persistence, and never returns or stores a passphrase in browser storage.
  - A successful association plus read-verified NVS persistence shuts down the automatic AP; a failed candidate keeps/restores the setup path and last known-good credentials.
  - The existing five-second BOOT-button gesture remains available as a ten-minute manual recovery AP with a fresh random WPA/setup code printed only over USB serial.
- Network pairing:
  - USB-only pairing issue path
  - local exchange of 32-byte code for 64-byte bearer token
  - bounded and capacity-checked token/client registry
  - zero-touch `POST /api/v1/auth/enroll` for directly attached LAN/recovery-AP clients
  - stateless HMAC-SHA256 `local-control` tokens with no per-client slot consumption
  - automatic tokens are confined to roast recipes, logs, auto-stop, lease/control and fan-only output-test routes; OTA, thermal calibration, MQTT and WLAN/recovery administration remain excluded
- Roast run persistence:
  - run start marks active context asynchronously
  - run finish/fault transitions move to cooling and clear context after finalization

## Recovery and WLAN workflow (source of truth)

- `pairing.issue` and pair-exchange follow a quiescent, single-use code policy.
- `wifi.set` performs candidate connect test before persistence.
- Failure and rollback paths are guarded by asynchronous queue tasks to keep the 50 ms control/safety loop non-blocking.
- A Recovery-AP can still be initiated from GPIO hold path and is intentionally disconnected outside recovery mode.

## Known gaps before production handover

- Validate Recovery-AP, run recovery, persistence and power-loss timing on a real ESP32-S3 unit without blocking the control loop.
- Hardware-verify supervised calibration and signed OTA interruption/rollback on ESP32-S3.
- Run Android NSD/Keystore/foreground-service tests on a real phone and MQTT/Home-Assistant router/TLS/reconnect tests against a real local broker.
- Complete Brownout, resource, flash-wear and long-running soak tests before production handover.
- Add and validate an independent runtime airflow interlock. The present RevA2 GPIO2 MOSFET and J6 ESC connections expose no tachometer, current or airflow feedback to firmware.

## Recovery-AP, provisioning and recovery commands

```text
wifi.scan
wifi.set "<ssid>" "<passphrase>"
wifi.status
wifi.test
wifi.forget
pairing.issue
pairing.list
pairing.revoke <client-id>
esc.identify
```

The physical precondition is an externally powered ESC with the motor/three phase leads disconnected and the BEC +5 V lead isolated; the controller provides signal and signal ground only. `esc.identify` is a USB-only, read-only diagnostic available only in the ESC build while the controller is fault-free and quiescent (`IDLE` or `READY`), fan output is zero, and no calibration, OTA, start-persistence, or recipe mutation owns the device. The adapter forces the heater LOW, releases GPIO10 from 50 Hz throttle PWM, sends only the bounded imARM bootloader discovery preamble, reads at most 24 response bytes, and restores verified minimum-throttle output before normal mutations are accepted again. A successful asynchronous `esc.identify` event reports the ARM bootloader signature, bootloader version, and page count. `NO_RESPONSE` or `UNSUPPORTED_RESPONSE` is not proof that no ESC is attached: 8-bit BLHeli_S/Bluejay and proprietary ESCs use other discovery protocols and deliberately remain unsupported by this first read-only probe. The command never erases, programs, or changes ESC settings.

Quotes and backslashes inside SSID or passphrase are escaped as `\"` and `\\`. An empty passphrase selects an open network; otherwise 8–63 bytes are required. `wifi.set` starts a non-blocking 15-second connection test and writes the candidate to NVS only after a real connection succeeds. Provisioning, scan and roast start are mutually excluded, while the 50 ms safety-control loop continues running. Neither `wifi.status` nor `get status` returns the passphrase.

`pairing.issue` is accepted only over USB in quiescent `IDLE`, `READY` or `COMPLETED` state while no WLAN provisioning operation is active and the NVS pairing store is available and valid. It emits a 32-character one-time pairing code that remains only as a SHA-256 digest in RAM, is actively erased after five minutes and is invalidated after five failed exchange attempts. Pairing exchange and revocation use the same quiescent/storage gate so their NVS writes cannot delay active, cooling, interrupted or fault handling. `pairing.list` returns client IDs only. `pairing.revoke <client-id>` atomically removes one client from the persistent record without affecting the others.

The client exchanges the USB code locally with `POST /api/v1/auth/exchange`, passing `X-Client-Id` and `X-Pairing-Code`. The first correctly matching exchange attempt consumes the code even if capacity or persistence later fails; a successful exchange returns that client's 64-character bearer token exactly once. Up to four clients can be paired; exchanging an existing client ID rotates only that client's token. NVS stores a fixed, versioned, CRC-checked record containing client IDs and SHA-256 token digests—never plaintext codes or tokens. Temporary digest records, registry copies and the token response buffer are explicitly wiped. The legacy shared `pair_hash` record is deliberately ignored rather than accepted as a fallback, so upgrading is fail-closed and requires fresh pairing. Tokens and pairing codes are secrets and must not be logged or placed in URLs.

A safe, non-heating transport test profile is:

```text
recipe begin 1 2 1.5 0.7 3.55 0
recipe point 0 0 0 60
recipe point 1 10000 0 60
recipe commit
start
```

Neither J6 nor the GPIO2 MOSFET path supplies speed or airflow feedback. Therefore the normal release build does **not** authorize roast or calibration heating from the fan command alone: without valid feedback it remains in preheat and latches `FAN_INSUFFICIENT` after the configured timeout.

`COFFEEROAST_VALIDATED_AIRFLOW_INTERLOCK` may be added to `build_opt.h` only for a hardware variant whose independent runtime interlock has passed the HIL cases in `docs/validation/2026-07-31-standalone-hil-acceptance-plan.md`. A bench observation that the fan happened to spin is not sufficient; stalled, disconnected and blocked-airflow cases must force the physical heater path off. The default GPIO2 and ESC RC binaries intentionally omit this flag.

The build script additionally produces a separately labelled, supervised-prototype image with `COFFEEROAST_PROTOTYPE_OPEN_LOOP_HEATING=1` and `COFFEEROAST_LOCAL_WEB_CONTROL=1`. This image implements the accepted A16 prototype policy: the fan and heater commands are trusted without independent airflow, SSR-state or heater-power feedback. Its ESP32-hosted same-origin UI can operate without pairing; the normal and ESC builds retain bearer authentication. The embedded UI exposes this as `prototype-open-loop` and labels displayed fan/heater values as commands. This image is not a normal release or unattended-operation profile; thermal calibration remains gated by the independently validated interlock.

Every command returns one JSON line. Status includes the authoritative state, fault, elapsed time, temperature, target, heater demand, actual SSR command, fan demand/applied command, WLAN state, SSID, IP and RSSI—but never the WLAN passphrase.

## Embedded direct-roast UI and built-in recipes

`GET /` serves a responsive, single-file device UI generated from `web/device-ui.html`. In the supervised prototype build a recipe selection activates that recipe immediately; the UI acquires/renews a control lease, starts or stops a run, displays the actual/target curve through the end of Cooling and keeps the completed trace until the next start. Cooling completion is acknowledged internally; the visible acknowledgement control is reserved for faults. Per-recipe Auto-Stop can be disabled or configured by roast time or measured temperature. The recipe page presents every installed built-in and custom profile in one searchable catalog. Its compact editor creates a new temperature/fan curve from ordered support points, can clone an installed profile as a starting point, serializes the existing CRC-protected `CRR1` record and then selects the new recipe. The previous raw CRR file upload is intentionally absent. The log page resolves the stored recipe ID to its profile name and renders the complete run in an integrated viewer. The browser never contains a PID controller or direct GPIO/output API; the ESP32 controller remains authoritative and continues autonomously when the page disconnects.

This convenience is an explicit trust decision: every client that can directly reach the prototype on the local network can reproduce the dedicated `X-CoffeeRoast-Web` request header and control the roaster. The header plus absent permissive CORS prevents ordinary cross-origin browser forms/scripts from silently driving it, but it is not authentication against another LAN client. Keep the roaster on a trusted WLAN. Bearer pairing remains available for the desktop/app contract and remains mandatory in non-prototype builds.

All 18 versioned `.kpro` profiles under `CoffeeRoast V2/recipes/` are converted deterministically at build time into CRC-checked CRR records and compiled into flash. The `.kpro` files provide the desired temperature trajectory and descriptive metadata only. Their Kaffelogic PID gains, heater-power fields and fan commands are intentionally ignored because they describe a different heater, fan and sensor geometry. Built-ins use a CoffeeRoast-owned airflow schedule plus two-degree-of-freedom control on the ESP32: bounded target-RoR/airflow feed-forward, PI-D feedback with anti-windup and derivative-on-measurement, and temperature-dependent gain scheduling. The store installs missing/outdated built-ins at boot and holds up to 32 recipes, leaving room for recipes generated by the embedded editor. Generator `--check` mode and host tests reject stale output, a non-zero first temperature point, non-machine PID/fan values, inventory drift, oversized records and CRC errors. The current coefficients are conservative model-based seeds from the core13 run and still require supervised thermal validation; they do not change the open-loop prototype limitations.

## Local API v1

Once WLAN is connected, the device advertises `_coffeeroast._tcp.local` and serves:

```text
GET /api/v1/device
GET /api/v1/state
GET /api/v1/telemetry?afterSeq=<sequence>
GET  /api/v1/recipes?offset=<offset> (pages of at most 8, store limit 32)
GET  /api/v1/recipe                 (requires `X-Recipe-Id`)
GET  /api/v1/recipe/curve           (full target trajectory)
POST /api/v1/recipe                 (bounded hex record upload)
POST /api/v1/recipe/activate
DELETE /api/v1/recipe
GET  /api/v1/auto-stop              (requires `X-Recipe-Id`)
PUT  /api/v1/auto-stop              (disabled, time or temperature)
GET  /api/v1/logs?offset=<offset>
GET  /api/v1/logs/<run-id>?afterSeq=<sequence>
GET  /api/v1/auth/check
POST /api/v1/auth/exchange
POST /api/v1/recovery/wifi          (Recovery-AP only)
GET  /api/v1/wifi/scan              (paired bearer or active Recovery-AP code)
POST /api/v1/wifi/scan              (starts asynchronous nearby-network scan)
POST /api/v1/wifi                   (tests, then read-verifies and persists candidate)
GET  /api/v1/calibration
POST /api/v1/calibration/start
POST /api/v1/calibration/supervise
POST /api/v1/calibration/abort
POST /api/v1/calibration/fan-preview/start
PUT  /api/v1/calibration/fan-preview
POST /api/v1/calibration/fan-preview/stop
GET  /api/v1/machine-calibration    (same-origin local-web status)
POST /api/v1/machine-calibration/start
POST /api/v1/machine-calibration/supervise
POST /api/v1/machine-calibration/abort
PUT  /api/v1/machine-calibration/config
GET  /api/v1/output-test            (local-web fan-only status alias)
POST /api/v1/output-test/start      (local-web fan-only)
POST /api/v1/output-test/supervise
POST /api/v1/output-test/abort
POST /api/v1/output-test/fan-preview/start
PUT  /api/v1/output-test/fan-preview
POST /api/v1/output-test/fan-preview/stop
GET  /api/v1/ota
POST /api/v1/ota                    (multipart signed image)
```

Calibration start additionally requires `X-Calibration-Mode: fan-only` or `X-Calibration-Mode: thermal-step`. The embedded browser presents one thermische Maschinenkalibrierung and uses the same-origin `/api/v1/machine-calibration*` alias. That alias accepts only the fixed thermal program: a bounded 45-second step at exactly 30% heater output plus the complete operator-confirmation set. Before the first successful thermal measurement, the status API exposes the machine defaults (100 g, 70% start fan and the core PID defaults) as `source: DEFAULT`; the UI shows them immediately and allows a validated manual save, which is reported as `source: MANUAL` until a measured calibration replaces it. Its config route accepts only the same bounded, semantically validated persistent mass, start-fan and PID record as the administrative route; it exposes no generic heater diagnostics. The separate local-web `/api/v1/output-test*` alias remains fan-only and rejects `thermal-step`; the validated airflow policy and all device-side calibration safety gates remain mandatory.

The calibration-value fan preview starts and updates a fan-only runner with
`X-Preview-Fan-Centipercent` (6000–10000). Every update renews its short
supervision window. Missing updates, explicit stop, a page/view change, fault,
or the independent 120-second firmware maximum returns the fan demand to zero;
the hardware adapter's normal slew limiter still controls both acceleration and
deceleration. Preview never enters the heating phase and never persists a
calibration record.

Responses are JSON with `Cache-Control: no-store` and `X-Content-Type-Options: nosniff`. No permissive CORS header is emitted. `GET /api/v1/auth/check` verifies the bearer authorization header together with the bound `X-Client-Id` and returns the authenticated client ID. In the explicit local-web prototype profile, the embedded same-origin UI instead uses `X-CoffeeRoast-Web: 1` with the fixed `X-Client-Id: local-web`. That weaker local-web header is deliberately rejected for WLAN, recovery, MQTT, OTA and generic actuator administration. Its calibration exceptions are the fixed machine-calibration program, its validated persistent calibration record, and the fan-only output-test/preview paths. During an active recovery AP, WLAN scan/configuration instead requires `X-Recovery-Code`; outside recovery it requires a paired bearer client. Missing pairing returns `401 PAIRING_REQUIRED`; missing or invalid credentials return `401 TOKEN_REQUIRED`.

Telemetry is sampled every 500 ms into a fixed 120-entry RAM ring, providing 60 seconds of reconnect history without flash wear. `elapsedMs` remains recipe-control time, while `processElapsedMs` advances from the beginning of `ROASTING` through `COOLING` and freezes when cooling reaches `COMPLETED`; the embedded graph and main timer use the latter so the cooling trace remains on the same timeline. `afterSeq` is an optional strict unsigned decimal sequence. Each response contains at most four chronological samples plus `oldestSeq`, `newestSeq`, `nextAfterSeq`, `more` and `gap`. Sampling continues when WLAN or mDNS is unavailable; networking never owns the telemetry producer.

Live samples are also available at:

```text
ws://coffeeroast-<short-id>.local:81/api/v1/live
```

The `_coffeeroast-live._tcp.local` mDNS service advertises port 81 and the path only when the WebSocket task was created successfully. The endpoint is read-only and, like the existing status GET routes, intentionally available to local-LAN observers without a control token. The underlying server and the application are both compiled for at most two client slots. Every text frame has the shape `{"type":"telemetry","sample":{...}}` and carries the same sequence number and fields as the REST history. Client data frames and connections to other paths are rejected.

Only the newest sample is retained in the fixed 384-byte handoff buffer. If the WebSocket task or a client falls behind, intermediate frames are not queued: the sequence jump tells the client to recover them through `GET /api/v1/telemetry?afterSeq=...`. Socket processing and TCP writes run in a dedicated FreeRTOS task pinned to the core opposite the Arduino control loop. The vendored stack fixes the TCP timeout at 100 ms and the receive payload at 256 bytes per slot, so the heater/control loop never waits for network progress and an untrusted LAN client cannot trigger the upstream 15-KiB allocation. Only two slots can exist, and all application data frames are rejected immediately after receipt. Ping/pong heartbeat removes stale clients. WLAN loss or an IP-address change closes and recreates the listener; temporary task-creation failures are retried with a five-second backoff.

Authenticated control uses headers rather than a request body:

```text
POST   /api/v1/control/lease
POST   /api/v1/control/lease/heartbeat
DELETE /api/v1/control/lease
POST   /api/v1/control/start
POST   /api/v1/control/pause
POST   /api/v1/control/resume
POST   /api/v1/control/stop
POST   /api/v1/control/ack-failsafe
```

Every control request requires `Authorization` and `X-Client-Id`; the header must exactly match the client identity resolved from the bearer digest. Lease-protected commands additionally require the 16-character value returned in `X-Control-Lease`; commands require a unique `X-Request-Id` of at most 36 characters. A lease expires after 15 seconds without heartbeat or an accepted lease validation. Reacquiring an existing lease requires presenting its current value, so neither another paired client nor a spoofed header can disclose it.

`stop` deliberately requires a paired bearer token and request ID but no lease, allowing any paired client to force Cooling when another controller owns the lease. It still passes through the controller state machine. Start, pause, resume and acknowledgement require the active lease. Duplicate request IDs return the cached acceptance result without invoking the controller again; reusing one ID for another action returns `409 REQUEST_ID_CONFLICT`.

## Signed A/B OTA

`tools/sign_ota.py` signs the raw ESP application image with ECDSA-P256/SHA-256, appends the updater's fixed 512-byte signature field and emits a JSON manifest. The separately signed canonical manifest binds schema, the full `CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8` hardware ID, semantic firmware version, protocol version, signed-image size and SHA-256 of the complete signed image. The private key remains outside the repository; firmware contains only `OtaPublicKey.h`.

`POST /api/v1/ota` requires bearer authentication, bound client ID, active control lease and unique request ID. Manifest fields are supplied through bounded `X-OTA-*` headers and the signed image as one multipart file. Before flash begins the main loop revalidates the lease and rejects wrong hardware, non-newer versions, protocol downgrade, wrong signature layout, oversized images, active run/log/calibration/recovery work or a partition layout without a second application slot. The network task then verifies the manifest signature, streams every chunk through SHA-256 and `Update.write()`, compares the bound complete-image digest and finally lets `Update.end(false)` verify the embedded image signature. Any mismatch or interrupted upload calls `Update.abort()`. `tools/upload_ota.py` performs the safe-state check, lease acquisition and bounded upload while reading the bearer token from a mode-`0600` file.

The Arduino `default_8MB` partition table has `otadata`, `app0` and `app1`; each application slot is 3264 KiB. During upload and pending reboot the heater is forced LOW, fan cooling is requested and REST plus Legacy-WebSerial mutation paths are locked except idempotent STOP. Production builds now fail at compile time unless `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=1`; OTA authorization additionally requires at least two application slots. A strong `verifyRollbackLater()` override prevents Arduino-ESP32's default `initArduino()` hook from validating `PENDING_VERIFY` before application startup. On a `PENDING_VERIFY` boot, the firmware detects the candidate before Preferences, LittleFS or network initialization, forces safe outputs and arms the loop-task watchdog. Bounded setup checkpoints preserve an RTC phase breadcrumb and feed that watchdog; a hung storage/network initialization therefore resets while the candidate is still pending so the bootloader can select the previous valid slot. After setup, the candidate remains pending until the controller, storage, sensor and output self-test has stayed healthy for the confirmation interval. Missing OTA boot-worker creation, self-test failure or deadline expiry marks the candidate invalid and requests bootloader rollback. `/api/v1/device`, `/api/v1/ota/status` and the OTA upload response report the rollback capability as `bootloader-pending-verify`. Forced-failure, power-loss and previous-slot recovery remain mandatory real-hardware acceptance tests before production handover.

## Roast-log journal format

The host-tested core defines a fixed 96-byte, little-endian `CRLG` journal frame with schema version, record type, per-run sequence, 64-bit run ID, device and recipe time, recipe revision, fixed-point process values, controller state, fault, completion cause, firmware version and CRC32. Schema 2 stores the recipe ID in the former 25-byte reserved START-frame area without changing frame size; schema-1 journals remain readable and expose an empty recipe ID. Record types are `START`, `SAMPLE`, `SAFETY_EVENT` and `FINISH`; explicit finish causes include recipe completion, user stop, Auto-Stop, fault, interrupted reboot and pause timeout. User/Auto-Stop transitions retain their cause while the same journal continues sampling through Cooling and receives `FINISH` only when Cooling actually completes.

`scanRoastLogJournal()` accepts only a canonical `START` frame at sequence zero, then contiguous frames with an unchanged run ID and recipe revision. It reports the valid prefix plus the exact first-invalid offset and distinguishes a torn partial tail, a full CRC-invalid frame, an invariant violation, unexpected data after `FINISH` and frame-capacity exhaustion. Only an explicitly identified partial tail is eligible for automatic truncation by the storage adapter; middle corruption is surfaced rather than disguised as normal recovery. A finished log rejects all following bytes. Encoding and scanning are bounded to 4000 frames per run, and retention is capped at 20 runs before additional free-space policy is applied.

`RoastLogStore` connects this contract to LittleFS through a bounded priority queue and low-priority logger task. It rolls partial appends back to the previous offset, retries terminal/safety records, reconstructs interrupted starts, reserves terminal-frame capacity, honors free-space retention before the 20-run ceiling and exposes at most five summaries or four frames per authenticated response. JSON and unchanged 96-byte binary-frame export are supported. LittleFS writes never run in the Arduino control loop.

## Next implementation slice

1. **DONE in software** Recovery-AP and WLAN fallback behavior; real ESP32-S3 timing, reset and power-loss acceptance remains required.
2. **DONE** Connect CoffeeRoast V2 through the tested standalone `DeviceSession` contract (`Connection mode = Standalone`, persisted controller credentials).
3. **DONE in software** Native Kotlin/Compose Android client with NSD discovery and Android-Keystore credentials; real-device HIL remains required.
4. **DONE in software** Implement supervised calibration; real empty-roaster measurement coverage remains required.
5. **DONE in software** Add signed dual-slot OTA with manifest binding, upload, first-boot confirmation and rollback; interruption/rollback hardware tests remain required.
6. **DONE in software** Optional publish-only MQTT/Home-Assistant telemetry with remote start disabled; broker/router/TLS HIL remains required.
7. **DONE in software** Embedded direct-roast browser UI plus 18 generated built-in recipe records; real-device browser/pairing/control HIL remains required.
8. Bench-verify default GPIO2 MOSFET PWM fan path before expanding ESC arming / J6 operation.
