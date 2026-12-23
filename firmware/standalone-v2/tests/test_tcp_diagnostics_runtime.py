#!/usr/bin/env python3
"""Host-test the standalone TCP diagnostic sampler with explicit lwIP/ESP mocks."""
from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "examples" / "CoffeeRoastStandalone" / "TcpDiagnostics.cpp"
HEADER_DIR = ROOT / "examples" / "CoffeeRoastStandalone"


def compile_and_run() -> None:
    harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include "TcpDiagnostics.h"
#include "TcpAdmissionSnapshot.h"
extern "C" const volatile uint32_t coffeeroast_tcp_admission_input_v1 = 1;
extern "C" void coffeeroast_tcp_admission_copy(CoffeeRoastTcpAdmission* out) { *out = {}; out->synReceived=17; }

struct esp_timer { void (*callback)(void*); void* arg; };
esp_timer timer{};
bool create_ok = true, start_ok = true, fire_during_start = false;
unsigned create_calls = 0, start_calls = 0, delete_calls = 0;
int queue_mode = 0; // 0 defer, 1 reject, 2 synchronous completion
void (*deferred_fn)(void*) = nullptr;
void* deferred_ctx = nullptr;
std::uint64_t fake_us = 1234000;

struct tcp_pcb_listen;
enum tcp_state { CLOSED = 0, LISTEN = 1, SYN_SENT = 2, SYN_RCVD = 3,
                 ESTABLISHED = 4, FIN_WAIT_1 = 5, FIN_WAIT_2 = 6,
                 CLOSE_WAIT = 7, CLOSING = 8, LAST_ACK = 9, TIME_WAIT = 10,
                 FIN_WAIT_3 = 11 };
struct tcp_pcb {
  tcp_pcb* next = nullptr;
  tcp_state state = CLOSED;
  std::uint16_t local_port = 0;
  tcp_pcb_listen* listener = nullptr;
};
struct tcp_pcb_listen {
  tcp_pcb_listen* next = nullptr;
  tcp_state state = LISTEN;
  std::uint16_t local_port = 0;
  std::uint8_t backlog = 0;
  std::uint8_t accepts_pending = 0;
};
union tcp_listen_pcbs_t { tcp_pcb_listen* listen_pcbs; tcp_pcb* pcbs; };
tcp_pcb* tcp_active_pcbs = nullptr;
tcp_pcb* tcp_tw_pcbs = nullptr;
tcp_pcb* tcp_bound_pcbs = nullptr;
tcp_listen_pcbs_t tcp_listen_pcbs{nullptr};

static void fire_timer() { assert(timer.callback != nullptr); timer.callback(timer.arg); }
static void finish_deferred() {
  assert(deferred_fn != nullptr); auto fn = deferred_fn; auto ctx = deferred_ctx;
  deferred_fn = nullptr; deferred_ctx = nullptr; fn(ctx);
}

int main(int argc, char**) {
  if (argc > 1) {
    fire_during_start = true; queue_mode = 2;
    assert(initializeTcpDiagnostics());
    auto early = copyTcpDiagnostics();
    assert(early.initialized && early.sampleSeq == 1 && early.sampleMs == fake_us / 1000);
    fire_timer();
    assert(copyTcpDiagnostics().sampleSeq == 2);
    return 0;
  }
  // Timer creation failure and start failure do not advertise a valid sampler.
  create_ok = false;
  assert(!initializeTcpDiagnostics());
  auto s = copyTcpDiagnostics(); assert(!s.initialized && s.sampleSeq == 0 && s.queueFailures == 0);
  create_ok = true; start_ok = false;
  assert(!initializeTcpDiagnostics()); assert(delete_calls == 1);
  start_ok = true;
  assert(initializeTcpDiagnostics());
  const unsigned creates = create_calls;
  assert(initializeTcpDiagnostics()); assert(create_calls == creates && start_calls == 2);

  // Deterministic lists: active counters, state buckets, HTTP listener matching,
  // listener pending/backlog, and no list mutation.
  tcp_pcb httpSyn{nullptr, SYN_RCVD, 80, nullptr};
  tcp_pcb httpEst{nullptr, ESTABLISHED, 80, nullptr};
  tcp_pcb wsEst{nullptr, ESTABLISHED, 81, nullptr};
  tcp_pcb closeWait{nullptr, CLOSE_WAIT, 0, nullptr};
  tcp_pcb_listen httpListener{nullptr, LISTEN, 80, 7, 2};
  tcp_pcb_listen wsListener{nullptr, LISTEN, 81, 4, 1};
  httpSyn.listener = &httpListener; httpEst.listener = &httpListener; wsEst.listener = &wsListener;
  httpSyn.next = &httpEst; httpEst.next = &wsEst; wsEst.next = &closeWait;
  tcp_active_pcbs = &httpSyn;
  tcp_pcb tw{nullptr, TIME_WAIT, 0, nullptr}; tcp_tw_pcbs = &tw;
  tcp_pcb bound{nullptr, CLOSED, 0, nullptr}; tcp_bound_pcbs = &bound;
  httpListener.next = &wsListener; tcp_listen_pcbs.listen_pcbs = &httpListener;
  const auto active_head = tcp_active_pcbs; const auto listener_head = tcp_listen_pcbs.listen_pcbs;

  fake_us = 9000123; queue_mode = 2; fire_timer();
  s = copyTcpDiagnostics();
  assert(s.initialized && s.sampleSeq == 1 && s.sampleMs == 9000);
  auto admission = copyTcpAdmission();
  assert(admission.instrumented && admission.sampleSeq == 1 && admission.sampleMs == 9000 && admission.counters.synReceived == 17);
  assert(s.activePcbs == 4 && s.timeWaitPcbs == 1 && s.boundPcbs == 1 && s.listenPcbs == 2);
  assert(s.synReceivedPcbs == 1 && s.establishedPcbs == 2 && s.closeWaitPcbs == 1);
  assert(s.httpSynReceivedPcbs == 1 && s.httpEstablishedPcbs == 1);
  assert(s.httpPending == 2 && s.httpBacklog == 7 && s.wsPending == 1 && s.wsBacklog == 4);
  assert(s.truncatedLists == 0 && s.queueFailures == 0 && s.skippedSamples == 0);
  assert(tcp_active_pcbs == active_head && tcp_listen_pcbs.listen_pcbs == listener_head);

  // Deferred callback single-flight: the second timer tick is skipped, then the
  // callback clears pending and the next tick can be queued.
  queue_mode = 0; fire_timer(); fire_timer();
  s = copyTcpDiagnostics(); assert(s.sampleSeq == 1 && s.skippedSamples == 1);
  finish_deferred(); s = copyTcpDiagnostics(); assert(s.sampleSeq == 2);
  fire_timer(); finish_deferred(); s = copyTcpDiagnostics(); assert(s.sampleSeq == 3);

  // A rejected queue clears pending and is retryable.
  queue_mode = 1; fire_timer(); s = copyTcpDiagnostics(); assert(s.queueFailures == 1);
  queue_mode = 2; fire_timer(); s = copyTcpDiagnostics(); assert(s.sampleSeq == 4 && s.queueFailures == 1);

  // Four lists over the bound expose four truncations; bounded traversal does
  // not follow beyond entry 128 and never rewrites links.
  std::vector<tcp_pcb> active(129), tws(129), bounds(129);
  std::vector<tcp_pcb_listen> listens(129);
  for (int i = 0; i < 129; ++i) {
    active[i].state = ESTABLISHED; if (i) active[i-1].next = &active[i];
    tws[i].state = TIME_WAIT; if (i) tws[i-1].next = &tws[i];
    bounds[i].state = CLOSED; if (i) bounds[i-1].next = &bounds[i];
    listens[i].local_port = 80; listens[i].backlog = 1; listens[i].accepts_pending = 1;
    if (i) listens[i-1].next = &listens[i];
  }
  tcp_active_pcbs = &active[0]; tcp_tw_pcbs = &tws[0]; tcp_bound_pcbs = &bounds[0]; tcp_listen_pcbs.listen_pcbs = &listens[0];
  queue_mode = 2; fire_timer(); s = copyTcpDiagnostics();
  assert(s.activePcbs == 128 && s.timeWaitPcbs == 128 && s.boundPcbs == 128 && s.listenPcbs == 128);
  assert(s.truncatedLists == 4 && s.httpPending == 128 && s.httpBacklog == 128);
  assert(active[127].next == &active[128] && listens[127].next == &listens[128]);

  // Exactly 128 is complete, not truncated; do not traverse each list twice.
  active[127].next = nullptr; tws[127].next = nullptr;
  bounds[127].next = nullptr; listens[127].next = nullptr;
  fire_timer(); s = copyTcpDiagnostics();
  assert(s.activePcbs == 128 && s.truncatedLists == 0);

  // All-zero initial state remains the public failure state in a fresh process;
  // no controller/API pointer or socket operation is part of this harness.
  return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="tcp-diagnostics-") as directory:
        d = Path(directory)
        (d / "Arduino.h").write_text(r'''
#pragma once
#include <cstdint>
struct portMUX_TYPE {};
#define portMUX_INITIALIZER_UNLOCKED {}
#define portENTER_CRITICAL(m) do { (void)(m); } while (false)
#define portEXIT_CRITICAL(m) do { (void)(m); } while (false)
''')
        (d / "esp_timer.h").write_text(r'''
#pragma once
#include <cstdint>
using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
struct esp_timer { void (*callback)(void*); void* arg; };
using esp_timer_handle_t = esp_timer*;
enum esp_timer_dispatch_t { ESP_TIMER_TASK };
using esp_timer_cb_t = void (*)(void*);
struct esp_timer_create_args_t { esp_timer_cb_t callback; void* arg; esp_timer_dispatch_t dispatch_method; const char* name; bool skip_unhandled_events; };
extern esp_timer timer;
extern bool create_ok, start_ok, fire_during_start;
extern unsigned create_calls, start_calls, delete_calls;
extern std::uint64_t fake_us;
inline std::uint64_t esp_timer_get_time() { return fake_us; }
inline esp_err_t esp_timer_create(const esp_timer_create_args_t* a, esp_timer_handle_t* out) { ++create_calls; if (!create_ok) return -1; timer.callback = a->callback; timer.arg = a->arg; *out = &timer; return ESP_OK; }
inline esp_err_t esp_timer_start_periodic(esp_timer_handle_t, std::uint64_t) { ++start_calls; if (start_ok && fire_during_start) timer.callback(timer.arg); return start_ok ? ESP_OK : -1; }
inline esp_err_t esp_timer_delete(esp_timer_handle_t) { ++delete_calls; return ESP_OK; }
''')
        (d / "lwip").mkdir(); (d / "lwip/priv").mkdir()
        (d / "lwip/err.h").write_text("#pragma once\nusing err_t = int; constexpr err_t ERR_OK = 0;\n")
        (d / "lwip/tcpip.h").write_text(r'''
#pragma once
#include "err.h"
using tcpip_callback_fn = void (*)(void*);
extern int queue_mode;
extern void (*deferred_fn)(void*);
extern void* deferred_ctx;
inline err_t tcpip_try_callback(tcpip_callback_fn fn, void* ctx) {
  if (queue_mode == 1) return -1;
  if (queue_mode == 2) fn(ctx); else { deferred_fn = fn; deferred_ctx = ctx; }
  return ERR_OK;
}
''')
        (d / "lwip/priv/tcp_priv.h").write_text(r'''
#pragma once
#include <cstdint>
#include "../err.h"
enum tcp_state { CLOSED = 0, LISTEN = 1, SYN_SENT = 2, SYN_RCVD = 3, ESTABLISHED = 4, FIN_WAIT_1 = 5, FIN_WAIT_2 = 6, CLOSE_WAIT = 7, CLOSING = 8, LAST_ACK = 9, TIME_WAIT = 10, FIN_WAIT_3 = 11 };
struct tcp_pcb_listen;
struct tcp_pcb { tcp_pcb* next; tcp_state state; std::uint16_t local_port; tcp_pcb_listen* listener; };
struct tcp_pcb_listen { tcp_pcb_listen* next; tcp_state state; std::uint16_t local_port; std::uint8_t backlog; std::uint8_t accepts_pending; };
union tcp_listen_pcbs_t { tcp_pcb_listen* listen_pcbs; tcp_pcb* pcbs; };
extern tcp_pcb* tcp_active_pcbs; extern tcp_pcb* tcp_tw_pcbs; extern tcp_pcb* tcp_bound_pcbs; extern tcp_listen_pcbs_t tcp_listen_pcbs;
''')
        cpp = d / "harness.cpp"
        cpp.write_text(harness)
        binary = d / "harness"
        result = subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(d), "-I", str(HEADER_DIR), str(SOURCE), str(cpp), "-o", str(binary)], text=True, capture_output=True)
        if result.returncode:
            raise AssertionError(f"compile failed:\n{result.stderr}")
        subprocess.run([str(binary), "early-callback"], check=True, capture_output=True, text=True)
        run = subprocess.run([str(binary)], text=True, capture_output=True, check=False)
        if run.returncode:
            raise AssertionError(f"runtime failed ({run.returncode}):\n{run.stderr}")


def main() -> int:
    compile_and_run()
    print("PASS TCP diagnostics: pinned-source interface, timer/start failures, idempotence, deferred/synchronous/rejected queue, single-flight, bounded lists, counters, and no list mutation")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
