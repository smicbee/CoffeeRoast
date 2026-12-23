#pragma once
#include <Arduino.h>
#include <coffeeroast/serial_tx_queue.hpp>

// All sketch Print output is control-task owned and assembled into whole lines.
// Bridge frames use enqueueLine directly (one worker + the control task).
class SerialOutput : public Print {
 public:
  using Print::write;
  bool begin(); // setup only: keep large buffers out of Wi-Fi/internal heap
  std::size_t write(std::uint8_t value) override;
  bool enqueueLine(const char* line, std::size_t reserve = 0U);
  bool canAcceptAck();
  void service(); // control-task only, one bounded nonblocking write per loop
 private:
  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  struct Storage {
    coffeeroast::SerialTxQueue<16384U> queue;
    char line[8192U]{};
  };
  Storage* storage_{nullptr};
  std::size_t length_{0U};
  bool overflow_{false};
};
extern SerialOutput serialOutput;
