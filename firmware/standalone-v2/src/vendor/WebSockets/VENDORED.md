# Vendored WebSockets

Upstream: https://github.com/Links2004/arduinoWebSockets
Version: 2.7.2
License: LGPL-2.1-or-later; see `LICENSE` and the upstream source headers.

CoffeeRoast carries the server/core source locally so safety-relevant resource limits are part of the reviewed firmware tree and do not depend on a globally installed Arduino library. Upstream client and Socket.IO sources are intentionally omitted because this firmware only exposes a server.

Local configuration changes:

- `WEBSOCKETS_SERVER_CLIENT_MAX`: 2
- `WEBSOCKETS_MAX_DATA_SIZE`: 256 bytes
- `WEBSOCKETS_TCP_TIMEOUT`: 100 ms

The endpoint is read-only. Application data frames are rejected; the reduced receive limit prevents a client from forcing the upstream 15 KiB payload allocation before rejection.

Local scheduling hardening (Core241):

- Accept at most one connection per `loop()` so a continuously replenished backlog cannot delay the caller's RTOS sleep indefinitely.
- Use one wrap-safe absolute 100 ms budget per synchronous read/write call; partial progress does not restart it. This is not a single budget for an entire frame/handshake containing multiple calls.
- Use `WEBSOCKETS_YIELD_MORE()` (ESP32: `delay(1)`) between unfinished transfers, including backpressure, so lower-priority idle tasks can run.
- Plain ESP32 writes use nonblocking `send(..., MSG_DONTWAIT)` in at-most-256-byte chunks, avoiding Arduino `NetworkClient::write()`'s internal retry/select deadlines. Keep byte order and report short writes normally. TLS, unused by this server, retains the encrypted client path: raw socket writes must never bypass TLS, and the plain-socket deadline guarantee does not cover blocking TLS internals.
- Production-method runtime regression: `tests/test_websocket_budget_runtime.py`, including backpressure, partial progress, byte preservation, socket errors, timer wrap, TLS-path isolation, trickled reads and accept backlog.
- Close terminal-error plaintext transports immediately. On any short frame/header write, abandon the frame and clean the client slot without another close-frame send; never append a payload after a truncated header. Disconnect cleanup is idempotent, including failure while sending an explicit close frame.
- Publish handshake completion only after the full HTTP upgrade response was written; do not emit a CONNECTED callback if the initial ping fails. `tests/test_websocket_cleanup_runtime.py` executes actual write/framing/handshake/sendTXT/broadcast/disconnect bodies, both split and coalesced frames, and verifies per-client isolation plus exactly-once cleanup.

These changes address executable transport liveness defects. They do not prove that these paths caused a particular historical watchdog reset; host tests and target builds are distinct from live hardware acceptance.
