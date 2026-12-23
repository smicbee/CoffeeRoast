#include "coffeeroast/esc_debug.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace {

int failures = 0;

#define EXPECT_TRUE(expr) do { if (!(expr)) { \
  std::cerr << __FILE__ << ':' << __LINE__ << ": failed: " #expr "\n"; \
  ++failures; } } while (false)

void testArmBootloaderIdentity() {
  const std::uint8_t response[] = {'4', '7', '1', 'c', 0x12, 0x34, 0x05, 0x20, 0x30};
  const auto parsed = coffeeroast::parseEscArmBootResponse(response, sizeof(response));
  EXPECT_TRUE(parsed.status == coffeeroast::EscProbeStatus::ArmBootloader);
  EXPECT_TRUE(parsed.signature[0] == 0x12 && parsed.signature[1] == 0x34);
  EXPECT_TRUE(parsed.bootVersion == 0x05 && parsed.bootPages == 0x20);
  EXPECT_TRUE(parsed.responseLength == sizeof(response));
  EXPECT_TRUE(parsed.response[0] == '4' && parsed.response[8] == 0x30);
}

void testNoAndUnsupportedResponses() {
  EXPECT_TRUE(coffeeroast::parseEscArmBootResponse(nullptr, 0U).status ==
              coffeeroast::EscProbeStatus::NoResponse);
  const std::uint8_t malformed[] = {'4', '7', '1', 'x', 1, 2, 3, 4, 0x30};
  EXPECT_TRUE(coffeeroast::parseEscArmBootResponse(malformed, sizeof(malformed)).status ==
              coffeeroast::EscProbeStatus::UnsupportedResponse);
  const std::uint8_t failedAck[] = {'4', '7', '1', 'c', 1, 2, 3, 4, 0x31};
  EXPECT_TRUE(coffeeroast::parseEscArmBootResponse(failedAck, sizeof(failedAck)).status ==
              coffeeroast::EscProbeStatus::UnsupportedResponse);
}

}  // namespace

int main() {
  testArmBootloaderIdentity();
  testNoAndUnsupportedResponses();
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}