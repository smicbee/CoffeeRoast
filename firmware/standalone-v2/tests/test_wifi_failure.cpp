// Issue #3 (2.2): a failed join reports login failures and a missing address separately.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "coffeeroast/wifi_failure.hpp"

int main() {
  using coffeeroast::wifiFailureName;
  assert(std::strcmp(wifiFailureName(true, 0U), "NO_IP_ADDRESS") == 0);
  assert(std::strcmp(wifiFailureName(false, 15U), "LOGIN_FAILED") == 0);
  assert(std::strcmp(wifiFailureName(false, 202U), "LOGIN_FAILED") == 0);
  assert(std::strcmp(wifiFailureName(false, 201U), "NETWORK_NOT_FOUND") == 0);
  assert(std::strcmp(wifiFailureName(false, 0U), "TIMEOUT") == 0);
  assert(std::strcmp(wifiFailureName(false, 200U), "CONNECTION_FAILED") == 0);
  std::puts("PASS Wi-Fi failure names");
}
