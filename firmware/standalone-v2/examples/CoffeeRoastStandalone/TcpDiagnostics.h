#pragma once

#include <cstdint>

struct TcpDiagnosticsSnapshot {
  std::uint32_t sampleSeq{0};
  std::uint32_t sampleMs{0};
  std::uint32_t activePcbs{0};
  std::uint32_t timeWaitPcbs{0};
  std::uint32_t boundPcbs{0};
  std::uint32_t listenPcbs{0};
  std::uint32_t httpPending{0};
  std::uint32_t httpBacklog{0};
  std::uint32_t wsPending{0};
  std::uint32_t wsBacklog{0};
  std::uint32_t synReceivedPcbs{0};
  std::uint32_t establishedPcbs{0};
  std::uint32_t closeWaitPcbs{0};
  std::uint32_t httpSynReceivedPcbs{0};
  std::uint32_t httpEstablishedPcbs{0};
  std::uint32_t truncatedLists{0};
  std::uint32_t queueFailures{0};
  std::uint32_t skippedSamples{0};
  bool initialized{false};
};

bool initializeTcpDiagnostics();
TcpDiagnosticsSnapshot copyTcpDiagnostics();
