#pragma once
#include <cstdint>

namespace coffeeroast {
// Why a Wi-Fi join test failed, from the last station disconnect reason
// (esp_wifi wifi_err_reason_t) and whether association had succeeded.
const char* wifiFailureName(bool associated, std::uint8_t disconnectReason);
}  // namespace coffeeroast
