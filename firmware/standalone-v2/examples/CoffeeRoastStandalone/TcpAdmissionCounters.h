#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define COFFEEROAST_TCP_GATE_EVENTS 8
// All producers and readers MUST execute on the lwIP TCP/IP owner task.
// No addresses or payloads. Port+SYN sequence permit private packet correlation.
typedef struct {
  uint32_t eventSeq, timeMs, synSeq;
  uint16_t sourcePort;
  uint8_t pending, backlog, reason; // 1 backlog, 2 final PCB allocation failure
} CoffeeRoastTcpReject;
typedef struct {
  uint32_t synReceived, backlogRejected, allocationFailed, admitted, eventSeq;
  uint32_t eventCount; // saturates at ring capacity, independent of eventSeq wrap
  CoffeeRoastTcpReject events[COFFEEROAST_TCP_GATE_EVENTS];
} CoffeeRoastTcpAdmission;
extern const volatile uint32_t coffeeroast_tcp_admission_input_v1;
void coffeeroast_tcp_syn_seen(uint16_t local_port);
void coffeeroast_tcp_syn_admitted(uint16_t local_port);
void coffeeroast_tcp_syn_rejected(uint16_t local_port, uint16_t source_port,
    uint32_t syn_seq, uint8_t pending, uint8_t backlog, uint8_t reason);
void coffeeroast_tcp_admission_copy(CoffeeRoastTcpAdmission* out);
#ifdef __cplusplus
}
#endif
