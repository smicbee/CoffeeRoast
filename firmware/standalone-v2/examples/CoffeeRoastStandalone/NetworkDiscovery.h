#pragma once

#include <cstdint>

// Compile out the responder entirely for the paired no-multicast HIL control.
#ifndef COFFEEROAST_MDNS_ENABLED
#define COFFEEROAST_MDNS_ENABLED 1
#endif

// Single owner: LocalNetworkApi's network task. No callbacks into the controller,
// no network work under lifecycleMux_, and no discovery work in the thermal loop.
class NetworkDiscovery {
 public:
  NetworkDiscovery(const char* hostname, const char* deviceId,
                   const char* firmware, std::uint8_t protocol)
      : hostname_(hostname), deviceId_(deviceId), firmware_(firmware), protocol_(protocol) {}
  void update(std::uint32_t nowMs, bool allowed, std::uint32_t stationIp,
              bool liveListenerReady);
  bool running() const { return running_; }

 private:
  bool start(bool liveListenerReady);
  void stop();
  const char* hostname_;
  const char* deviceId_;
  const char* firmware_;
  std::uint8_t protocol_;
  bool running_{false};
  bool liveAdvertised_{false};
  bool eligible_{false};
  bool attempted_{false};
  std::uint32_t boundIp_{0U};
  std::uint32_t eligibleSinceMs_{0U};
  std::uint32_t lastAttemptMs_{0U};
};
