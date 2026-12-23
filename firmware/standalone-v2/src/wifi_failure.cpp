#include "coffeeroast/wifi_failure.hpp"

namespace coffeeroast {
const char* wifiFailureName(bool associated, std::uint8_t reason) {
  if (associated) return "NO_IP_ADDRESS";
  switch (reason) {
    case 0U: return "TIMEOUT";
    case 201U: return "NETWORK_NOT_FOUND";
    case 2U:    // AUTH_EXPIRE
    case 14U:   // MIC_FAILURE
    case 15U:   // 4WAY_HANDSHAKE_TIMEOUT
    case 202U:  // AUTH_FAIL
    case 204U:  // HANDSHAKE_TIMEOUT
      return "LOGIN_FAILED";
    default: return "CONNECTION_FAILED";
  }
}
}  // namespace coffeeroast
