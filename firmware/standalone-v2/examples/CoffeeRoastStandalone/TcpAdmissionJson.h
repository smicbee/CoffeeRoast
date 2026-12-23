#pragma once
#include "TcpAdmissionSnapshot.h"
#include <cstdio>
#include <cstddef>

// events are chronological tuples [eventSeq,timeMs,synSeq,sourcePort,pending,backlog,reason].
// Consumers deduplicate eventSeq and detect overwritten gaps; reasons:1 backlog,2 allocation.
inline int formatTcpAdmissionJson(const TcpAdmissionSnapshot& s, std::uint32_t now,
                                  char* out, std::size_t capacity) {
  if (!out || !capacity) return -1;
  const auto& c=s.counters;
  int n=std::snprintf(out,capacity,
      "{\"kind\":\"tcp.admission\",\"schemaVersion\":1,\"instrumented\":%s,\"sampleValid\":%s,\"sampleSeq\":%lu,\"sampleMs\":%lu,\"sampleAgeMs\":%lu,\"synReceived\":%lu,\"backlogRejected\":%lu,\"allocationFailed\":%lu,\"admitted\":%lu,\"eventSeq\":%lu,\"events\":[",
      s.instrumented?"true":"false",s.instrumented&&s.sampleSeq?"true":"false",
      (unsigned long)s.sampleSeq,(unsigned long)s.sampleMs,
      (unsigned long)(s.sampleSeq?now-s.sampleMs:0),
      (unsigned long)c.synReceived,(unsigned long)c.backlogRejected,
      (unsigned long)c.allocationFailed,(unsigned long)c.admitted,(unsigned long)c.eventSeq);
  if(n<0 || (std::size_t)n>=capacity) return -1;
  std::size_t used=(std::size_t)n;
  const std::uint32_t count=c.eventCount<COFFEEROAST_TCP_GATE_EVENTS?c.eventCount:COFFEEROAST_TCP_GATE_EVENTS;
  for(std::uint32_t i=0;i<count;++i) {
    const auto& e=c.events[(c.eventSeq-count+i)%COFFEEROAST_TCP_GATE_EVENTS];
    n=std::snprintf(out+used,capacity-used,"%s[%lu,%lu,%lu,%u,%u,%u,%u]",i?",":"",
        (unsigned long)e.eventSeq,(unsigned long)e.timeMs,(unsigned long)e.synSeq,
        (unsigned)e.sourcePort,(unsigned)e.pending,(unsigned)e.backlog,(unsigned)e.reason);
    if(n<0 || (std::size_t)n>=capacity-used) return -1;
    used+=(std::size_t)n;
  }
  n=std::snprintf(out+used,capacity-used,"]}");
  if(n<0 || (std::size_t)n>=capacity-used) return -1;
  return (int)(used+(std::size_t)n);
}
