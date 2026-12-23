#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace coffeeroast {
// Caller serializes producers/consumer. Enqueue is atomic at the FRAME boundary;
// consume advances only by bytes actually accepted by the transport.
template<std::size_t Capacity> class SerialTxQueue {
 public:
  std::size_t free() const { return Capacity - used_; }
  std::size_t size() const { return used_; }
  bool line(const char* data, std::size_t length, std::size_t reserve = 0U) {
    if (length > Capacity - 2U || reserve > free() || length + 2U > free() - reserve) return false;
    for (std::size_t i = 0; i < length; ++i) append(static_cast<std::uint8_t>(data[i]));
    append('\r'); append('\n');
    return true;
  }
  std::size_t peek(std::uint8_t* out, std::size_t capacity) const {
    const auto count = std::min(capacity, used_);
    for (std::size_t i = 0; i < count; ++i) out[i] = bytes_[(head_ + i) % Capacity];
    return count;
  }
  void consume(std::size_t count) {
    count = std::min(count, used_);
    // Queued pairing responses may contain secrets. Wipe accepted bytes.
    for (std::size_t i = 0; i < count; ++i) {
      volatile std::uint8_t* p = &bytes_[head_]; *p = 0;
      head_ = (head_ + 1U) % Capacity;
    }
    used_ -= count;
  }
 private:
  void append(std::uint8_t value) { bytes_[(head_ + used_++) % Capacity] = value; }
  std::array<std::uint8_t, Capacity> bytes_{};
  std::size_t head_{0U}, used_{0U};
};
} // namespace coffeeroast
