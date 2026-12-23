#include "TcpDiagnostics.h"
#include "TcpAdmissionSnapshot.h"

#include <Arduino.h>
#include <cstdint>

#include <esp_timer.h>
#include <lwip/err.h>
#include <lwip/priv/tcp_priv.h>
#include <lwip/tcpip.h>

namespace {

constexpr std::uint32_t kMaxEntriesPerList = 128U;
constexpr std::uint64_t kSamplePeriodUs = 100000ULL;

portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;
esp_timer_handle_t g_timer = nullptr;
TcpDiagnosticsSnapshot g_snapshot{};
TcpAdmissionSnapshot g_admission{};
bool g_initialized = false;
bool g_pending = false;

void incrementQueueFailure() {
  portENTER_CRITICAL(&g_mux);
  ++g_snapshot.queueFailures;
  g_pending = false;
  portEXIT_CRITICAL(&g_mux);
}

void sampleOnTcpipCore(void*) {
  TcpDiagnosticsSnapshot sample{};
  sample.sampleMs = static_cast<std::uint32_t>(esp_timer_get_time() / 1000ULL);

  std::uint32_t truncated = 0U;
  std::uint32_t visited = 0U;
  struct tcp_pcb* tcp_active_pcbs_cursor = tcp_active_pcbs;
  for (auto& pcb = tcp_active_pcbs_cursor; pcb != nullptr && visited < kMaxEntriesPerList;
       pcb = pcb->next, ++visited) {
    ++sample.activePcbs;
    if (pcb->state == SYN_RCVD) {
      ++sample.synReceivedPcbs;
    } else if (pcb->state == ESTABLISHED) {
      ++sample.establishedPcbs;
    } else if (pcb->state == CLOSE_WAIT) {
      ++sample.closeWaitPcbs;
    }

    if (pcb->local_port == 80U) {
      if (pcb->state == SYN_RCVD) {
        ++sample.httpSynReceivedPcbs;
      } else if (pcb->state == ESTABLISHED) {
        ++sample.httpEstablishedPcbs;
      }
    }
  }
  if (tcp_active_pcbs_cursor != nullptr) ++truncated;

  visited = 0U;
  struct tcp_pcb* tcp_tw_pcbs_cursor = tcp_tw_pcbs;
  for (auto& pcb = tcp_tw_pcbs_cursor; pcb != nullptr && visited < kMaxEntriesPerList;
       pcb = pcb->next, ++visited) {
    ++sample.timeWaitPcbs;
  }
  if (tcp_tw_pcbs_cursor != nullptr) ++truncated;

  visited = 0U;
  struct tcp_pcb* tcp_bound_pcbs_cursor = tcp_bound_pcbs;
  for (auto& pcb = tcp_bound_pcbs_cursor; pcb != nullptr && visited < kMaxEntriesPerList;
       pcb = pcb->next, ++visited) {
    ++sample.boundPcbs;
  }
  if (tcp_bound_pcbs_cursor != nullptr) ++truncated;

  visited = 0U;
  struct tcp_pcb_listen* listener = tcp_listen_pcbs.listen_pcbs;
  for (;
       listener != nullptr && visited < kMaxEntriesPerList;
       listener = reinterpret_cast<struct tcp_pcb_listen*>(listener->next), ++visited) {
    ++sample.listenPcbs;
    const std::uint32_t pending = listener->accepts_pending;
    const std::uint32_t backlog = listener->backlog;
    if (listener->local_port == 80U) {
      sample.httpPending += pending;
      sample.httpBacklog += backlog;
    } else if (listener->local_port == 81U) {
      sample.wsPending += pending;
      sample.wsBacklog += backlog;
    }
  }
  if (listener != nullptr) ++truncated;

  TcpAdmissionSnapshot admission{};
  coffeeroast_tcp_admission_copy(&admission.counters);
  admission.instrumented = coffeeroast_tcp_admission_input_v1 == 1;
  admission.sampleMs = sample.sampleMs;
  sample.truncatedLists = truncated;
  portENTER_CRITICAL(&g_mux);
  sample.sampleSeq = g_snapshot.sampleSeq + 1U;
  sample.queueFailures = g_snapshot.queueFailures;
  sample.skippedSamples = g_snapshot.skippedSamples;
  sample.initialized = true;
  g_snapshot = sample;
  admission.sampleSeq = sample.sampleSeq;
  g_admission = admission;
  g_pending = false;
  portEXIT_CRITICAL(&g_mux);
}

void timerCallback(void*) {
  portENTER_CRITICAL(&g_mux);
  if (g_pending) {
    ++g_snapshot.skippedSamples;
    portEXIT_CRITICAL(&g_mux);
    return;
  }
  g_pending = true;
  portEXIT_CRITICAL(&g_mux);

  const err_t result = tcpip_try_callback(sampleOnTcpipCore, nullptr);
  if (result != ERR_OK) {
    incrementQueueFailure();
  }
}

}  // namespace

bool initializeTcpDiagnostics() {
  // The HTTP worker must call this only after lwIP is initialized and while the
  // network is usable (stationConnected || recoveryActive), with network
  // reconfiguration quiesced. The worker owns retries; this function is not a
  // control-loop or controller-lifetime operation.
  portENTER_CRITICAL(&g_mux);
  if (g_initialized) {
    portEXIT_CRITICAL(&g_mux);
    return true;
  }
  portEXIT_CRITICAL(&g_mux);

  const esp_timer_create_args_t args{
      .callback = timerCallback,
      .arg = nullptr,
      .dispatch_method = ESP_TIMER_TASK,
      .name = "tcp_diag",
      .skip_unhandled_events = true,
  };
  esp_timer_handle_t timer = nullptr;
  if (esp_timer_create(&args, &timer) != ESP_OK || timer == nullptr) {
    return false;
  }
  if (esp_timer_start_periodic(timer, kSamplePeriodUs) != ESP_OK) {
    (void)esp_timer_delete(timer);
    return false;
  }

  portENTER_CRITICAL(&g_mux);
  if (!g_initialized) {
    g_timer = timer;
    g_initialized = true;
    g_snapshot.initialized = true;
  }
  portEXIT_CRITICAL(&g_mux);
  return true;
}

TcpAdmissionSnapshot copyTcpAdmission() {
  TcpAdmissionSnapshot copy{};
  portENTER_CRITICAL(&g_mux);
  copy = g_admission;
  portEXIT_CRITICAL(&g_mux);
  return copy;
}

TcpDiagnosticsSnapshot copyTcpDiagnostics() {
  TcpDiagnosticsSnapshot copy{};
  portENTER_CRITICAL(&g_mux);
  copy = g_snapshot;
  portEXIT_CRITICAL(&g_mux);
  return copy;
}
