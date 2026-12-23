#pragma once

#include <Arduino.h>
#include <mqtt_client.h>

#include "coffeeroast/mqtt_policy.hpp"

#include <array>
#include <cstdint>

using MqttBridgeConfig = coffeeroast::MqttConfig;

struct MqttTelemetry {
  std::uint32_t sequence{0U};
  std::uint32_t deviceTimeMs{0U};
  float temperatureC{0.0F};
  float targetC{0.0F};
  std::uint16_t heaterPermille{0U}; // requested duty, not measured electrical power
  bool heaterOn{false}; // post-gate GPIO command, not SSR/current feedback
  std::uint16_t fanPermille{0U};
  std::int16_t wifiRssi{0};
  bool sensorOk{false};
  std::array<char, 16> state{};
  std::array<char, 24> fault{};
};

class MqttBridge {
 public:
  bool begin(const MqttBridgeConfig& config, const char* deviceId);
  void update(const MqttTelemetry& telemetry);
  void stop();
  bool enabled() const { return enabled_; }
  bool connected() const { return connected_; }

 private:
  static void eventThunk(void* argument, esp_event_base_t base, std::int32_t id,
                         void* eventData);
  static void publisherTaskThunk(void* argument);
  void handleEvent(std::int32_t id);
  void publisherTask();
  void publishDiscovery();
  void publishTelemetry();
  bool enqueue(const char* topic, const char* payload, bool retain);

  MqttBridgeConfig config_{};
  std::array<char, 33> deviceId_{};
  std::array<char, 96> baseTopic_{};
  std::array<char, 128> stateTopic_{};
  std::array<char, 128> availabilityTopic_{};
  MqttTelemetry telemetry_{};
  portMUX_TYPE telemetryMux_ = portMUX_INITIALIZER_UNLOCKED;
  esp_mqtt_client_handle_t client_{nullptr};
  TaskHandle_t publisherTask_{nullptr};
  volatile bool enabled_{false};
  volatile bool connected_{false};
  volatile bool discoveryPending_{false};
};
