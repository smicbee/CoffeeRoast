#include "NetworkDiscovery.h"

#if COFFEEROAST_MDNS_ENABLED
#include <mdns.h>
#include <cstdio>
#endif

bool NetworkDiscovery::start(bool liveListenerReady) {
#if COFFEEROAST_MDNS_ENABLED
  // Use the checked IDF API, not ESPmDNS.begin(): the Arduino wrapper leaves
  // the responder allocated on hostname failure. Every partial start is freed.
  // This still uses the same underlying IDF multicast stack: HIL is mandatory.
  bool ok = mdns_init() == ESP_OK;
  if (ok) ok = mdns_hostname_set(hostname_) == ESP_OK;
  if (ok) ok = mdns_instance_name_set(deviceId_) == ESP_OK;
  char protocol[4]{};
  std::snprintf(protocol, sizeof(protocol), "%u", static_cast<unsigned int>(protocol_));
  mdns_txt_item_t apiTxt[] = {
      {"api", "/api/v1"}, {"version", "1"}, {"protocol", protocol},
      {"firmware", firmware_}, {"deviceId", deviceId_}};
  mdns_txt_item_t httpTxt[] = {{"path", "/"}, {"deviceId", deviceId_}};
  mdns_txt_item_t liveTxt[] = {{"path", "/api/v1/live"}, {"deviceId", deviceId_}};
  if (ok) ok = mdns_service_add(nullptr, "_http", "_tcp", 80U, httpTxt, 2U) == ESP_OK;
  if (ok) ok = mdns_service_add(nullptr, "_coffeeroast", "_tcp", 80U, apiTxt, 5U) == ESP_OK;
  if (ok && liveListenerReady) {
    ok = mdns_service_add(nullptr, "_coffeeroast-live", "_tcp", 81U, liveTxt, 2U) == ESP_OK;
  }
  if (!ok) mdns_free();
  running_ = ok;
  liveAdvertised_ = ok && liveListenerReady;
  return ok;
#else
  (void)liveListenerReady;
  return false;
#endif
}

void NetworkDiscovery::stop() {
#if COFFEEROAST_MDNS_ENABLED
  if (running_) mdns_free();
#endif
  running_ = false;
  liveAdvertised_ = false;
}

void NetworkDiscovery::update(std::uint32_t nowMs, bool allowed,
                              std::uint32_t stationIp, bool liveListenerReady) {
#if COFFEEROAST_MDNS_ENABLED
  constexpr std::uint32_t kSettleMs = 2'000U;
  constexpr std::uint32_t kRetryMs = 30'000U;
  if (!allowed || stationIp == 0U) {
    stop();
    eligible_ = false;
    boundIp_ = 0U;
    // Do not clear the failure/start cooldown on link flaps.
    return;
  }
  if (!eligible_ || stationIp != boundIp_ ||
      (running_ && liveListenerReady != liveAdvertised_)) {
    stop();
    eligible_ = true;
    boundIp_ = stationIp;
    eligibleSinceMs_ = nowMs;
  }
  if (running_ || static_cast<std::uint32_t>(nowMs - eligibleSinceMs_) < kSettleMs ||
      (attempted_ && static_cast<std::uint32_t>(nowMs - lastAttemptMs_) < kRetryMs)) return;
  // At most one bounded set of API calls per attempt, never a busy retry loop.
  attempted_ = true;
  lastAttemptMs_ = nowMs;
  (void)start(liveListenerReady);
#else
  (void)nowMs;
  (void)allowed;
  (void)stationIp;
  (void)liveListenerReady;
#endif
}
