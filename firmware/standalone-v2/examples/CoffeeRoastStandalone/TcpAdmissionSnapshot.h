#pragma once
#include "TcpAdmissionCounters.h"
#include <cstdint>

struct TcpAdmissionSnapshot {
  CoffeeRoastTcpAdmission counters{};
  std::uint32_t sampleSeq{0}, sampleMs{0};
  bool instrumented{false};
};
TcpAdmissionSnapshot copyTcpAdmission();
