#pragma once
#include "TcpDiagnostics.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>

// Numeric, non-sensitive snapshot only. Never traverses live lwIP lists or waits
// for a sampler; consumers must inspect sampleValid, age and truncation.
inline int formatTcpDiagnosticsJson(const TcpDiagnosticsSnapshot& sample,
                                    std::uint32_t nowMs, char* body,
                                    std::size_t capacity) {
  const bool valid = sample.initialized && sample.sampleSeq != 0U;
  const std::uint32_t age = valid ? static_cast<std::uint32_t>(nowMs - sample.sampleMs) : 0U;
  return std::snprintf(body, capacity,
      "{\"kind\":\"tcp.diagnostics\",\"schemaVersion\":1,\"initialized\":%s,\"sampleValid\":%s,\"sampleAgeMs\":%lu,\"sampleSeq\":%lu,\"sampleMs\":%lu,\"activePcbs\":%lu,\"timeWaitPcbs\":%lu,\"boundPcbs\":%lu,\"listenPcbs\":%lu,\"httpPending\":%lu,\"httpBacklog\":%lu,\"wsPending\":%lu,\"wsBacklog\":%lu,\"synReceivedPcbs\":%lu,\"establishedPcbs\":%lu,\"closeWaitPcbs\":%lu,\"httpSynReceivedPcbs\":%lu,\"httpEstablishedPcbs\":%lu,\"truncatedLists\":%lu,\"queueFailures\":%lu,\"skippedSamples\":%lu}",
      sample.initialized ? "true" : "false", valid ? "true" : "false",
      static_cast<unsigned long>(age),
      static_cast<unsigned long>(sample.sampleSeq),
      static_cast<unsigned long>(sample.sampleMs),
      static_cast<unsigned long>(sample.activePcbs),
      static_cast<unsigned long>(sample.timeWaitPcbs),
      static_cast<unsigned long>(sample.boundPcbs),
      static_cast<unsigned long>(sample.listenPcbs),
      static_cast<unsigned long>(sample.httpPending),
      static_cast<unsigned long>(sample.httpBacklog),
      static_cast<unsigned long>(sample.wsPending),
      static_cast<unsigned long>(sample.wsBacklog),
      static_cast<unsigned long>(sample.synReceivedPcbs),
      static_cast<unsigned long>(sample.establishedPcbs),
      static_cast<unsigned long>(sample.closeWaitPcbs),
      static_cast<unsigned long>(sample.httpSynReceivedPcbs),
      static_cast<unsigned long>(sample.httpEstablishedPcbs),
      static_cast<unsigned long>(sample.truncatedLists),
      static_cast<unsigned long>(sample.queueFailures),
      static_cast<unsigned long>(sample.skippedSamples));
}
