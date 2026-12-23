#include "SerialOutput.h"
#include <cstring>
#include <new>
#include <esp_heap_caps.h>

// Deliberate link-time gate: an unpatched core must not produce a release.
extern "C" void coffeeroast_hwcdc_nonblocking_v1();
SerialOutput serialOutput;

bool SerialOutput::begin() {
  if (storage_ != nullptr) return true;
  void* memory = heap_caps_malloc(sizeof(Storage), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (memory == nullptr) memory = heap_caps_malloc(sizeof(Storage), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (memory == nullptr) return false;
  storage_ = new (memory) Storage{};
  return true;
}

bool SerialOutput::enqueueLine(const char* line, std::size_t reserve) {
  if (storage_ == nullptr) return false;
  const auto length = std::strlen(line);
  portENTER_CRITICAL(&mux_);
  const bool accepted = storage_->queue.line(line, length, reserve);
  portEXIT_CRITICAL(&mux_);
  return accepted;
}
bool SerialOutput::canAcceptAck() {
  if (storage_ == nullptr) return false;
  portENTER_CRITICAL(&mux_);
  const bool accepted = storage_->queue.free() >= 512U;
  portEXIT_CRITICAL(&mux_);
  return accepted;
}
std::size_t SerialOutput::write(std::uint8_t value) {
  if (storage_ == nullptr) return 0U;
  if (value == '\n') {
    // Diagnostics/legacy replies are best effort but NEVER emit partial lines.
    if (!overflow_) {
      if (length_ && storage_->line[length_ - 1U] == '\r') --length_;
      storage_->line[length_] = '\0';
      enqueueLine(storage_->line, 1024U); // preserve RPC acknowledgement capacity
    }
    volatile char* wipe = storage_->line;
    for (std::size_t i = 0; i <= length_; ++i) wipe[i] = 0;
    length_ = 0U; overflow_ = false;
  } else if (length_ < sizeof(storage_->line) - 1U) {
    storage_->line[length_++] = static_cast<char>(value);
  } else {
    overflow_ = true; // discard through delimiter, never send a corrupt suffix
  }
  return 1U;
}
void SerialOutput::service() {
  coffeeroast_hwcdc_nonblocking_v1();
  if (storage_ == nullptr || !Serial) return; // HWCDC can discard/replace buffered data while disconnected
  std::uint8_t chunk[128]{};
  portENTER_CRITICAL(&mux_);
  const auto count = storage_->queue.peek(chunk, sizeof(chunk));
  portEXIT_CRITICAL(&mux_);
  if (count == 0U) return;
  // Setup configures a zero timeout. Only this owner writes to native USB.
  const auto accepted = Serial.write(chunk, count);
  portENTER_CRITICAL(&mux_);
  storage_->queue.consume(accepted);
  portEXIT_CRITICAL(&mux_);
  volatile std::uint8_t* wipe = chunk;
  for (std::size_t i = 0; i < sizeof(chunk); ++i) wipe[i] = 0;
}
