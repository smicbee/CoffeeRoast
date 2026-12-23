#include "TcpAdmissionCounters.h"
#include <esp_timer.h>

static CoffeeRoastTcpAdmission counters;
// Presence is required by the sampler so a stock archive cannot silently satisfy
// a diagnostic build. Final ELF/map verification also checks tcp_input ownership.
const unsigned coffeeroast_tcp_admission_v1 = 1;

void coffeeroast_tcp_syn_seen(uint16_t local_port) {
  if (local_port == 80) ++counters.synReceived;
}
void coffeeroast_tcp_syn_admitted(uint16_t local_port) {
  if (local_port == 80) ++counters.admitted;
}
void coffeeroast_tcp_syn_rejected(uint16_t local_port, uint16_t source_port,
    uint32_t syn_seq, uint8_t pending, uint8_t backlog, uint8_t reason) {
  if (local_port != 80 || (reason != 1 && reason != 2)) return;
  if (reason == 1) ++counters.backlogRejected;
  else ++counters.allocationFailed;
  const uint32_t index = counters.eventSeq % COFFEEROAST_TCP_GATE_EVENTS;
  ++counters.eventSeq;
  if (counters.eventCount < COFFEEROAST_TCP_GATE_EVENTS) ++counters.eventCount;
  CoffeeRoastTcpReject* event = &counters.events[index];
  event->eventSeq = counters.eventSeq;
  event->timeMs = (uint32_t)(esp_timer_get_time() / 1000);
  event->synSeq = syn_seq;
  event->sourcePort = source_port;
  event->pending = pending;
  event->backlog = backlog;
  event->reason = reason;
}
void coffeeroast_tcp_admission_copy(CoffeeRoastTcpAdmission* out) {
  if (out) *out = counters;
}
