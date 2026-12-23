#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <array>
#include <cstddef>
#include <cstdint>

class SerialHttpBridge {
 public:
  static constexpr std::size_t kMaximumRequestBytes = 8192U;
  static constexpr std::size_t kChunkBytes = 128U;
  static constexpr std::size_t kMaximumResponseBytes = 131072U;

  bool begin();
  bool handleLine(const char* line);
  bool busy() const;

 private:
  static void taskEntry(void* context);
  void taskLoop();
  void executeRequest(std::uint32_t id, std::size_t length);
  void printAck(std::uint32_t id, bool ok, const char* code,
                std::size_t nextOffset = 0U) const;
  void printResponseEnd(std::uint32_t id, bool ok, const char* code,
                        std::size_t bytes) const;
  static bool decodeHex(const char* source, std::uint8_t* destination,
                        std::size_t capacity, std::size_t& decoded);
  static int hexNibble(char value);

  // Staging and worker execution never overlap: commit marks the bridge busy
  // before waking the worker, and begin/chunk cannot write while it is busy.
  // One bounded buffer therefore avoids a redundant 8 KiB allocation.
  std::uint8_t* buffer_{nullptr};
  std::uint32_t stagingId_{0U};
  std::size_t stagingLength_{0U};
  std::size_t stagingReceived_{0U};
  std::uint32_t requestId_{0U};
  std::size_t requestLength_{0U};
  TaskHandle_t task_{nullptr};
  mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  bool workerBusy_{false};
};
