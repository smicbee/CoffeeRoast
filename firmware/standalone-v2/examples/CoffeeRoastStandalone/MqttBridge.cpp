#include "MqttBridge.h"

#include <esp_crt_bundle.h>

#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
constexpr std::uint32_t kPublishIntervalMs = 2'000U;

bool safeToken(const char* value, std::size_t capacity) {
  if (value == nullptr) return false;
  const std::size_t length = ::strnlen(value, capacity);
  if (length == 0U || length >= capacity) return false;
  for (std::size_t index = 0U; index < length; ++index) {
    const char c = value[index];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  }
  return true;
}
}  // namespace

bool MqttBridge::begin(const MqttBridgeConfig& config, const char* deviceId) {
  if (enabled_ || !config.enabled ||
      coffeeroast::validateMqttConfig(config) != coffeeroast::MqttConfigError::None ||
      !safeToken(deviceId, deviceId_.size()) ||
      !safeToken(config.discoveryPrefix.data(), config.discoveryPrefix.size())) return false;
  config_ = config;
  std::snprintf(deviceId_.data(), deviceId_.size(), "%s", deviceId);
  std::snprintf(baseTopic_.data(), baseTopic_.size(), "coffeeroast/%s", deviceId_.data());
  std::snprintf(stateTopic_.data(), stateTopic_.size(), "%s/state", baseTopic_.data());
  std::snprintf(availabilityTopic_.data(), availabilityTopic_.size(), "%s/availability",
                baseTopic_.data());

  esp_mqtt_client_config_t mqtt{};
  mqtt.broker.address.uri = config_.brokerUri.data();
  if (std::strncmp(config_.brokerUri.data(), "mqtts://", 8U) == 0) {
    mqtt.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
  }
  mqtt.credentials.client_id = deviceId_.data();
  mqtt.credentials.username = config_.username[0] == '\0' ? nullptr : config_.username.data();
  mqtt.credentials.authentication.password =
      config_.password[0] == '\0' ? nullptr : config_.password.data();
  mqtt.session.last_will.topic = availabilityTopic_.data();
  mqtt.session.last_will.msg = "offline";
  mqtt.session.last_will.qos = 1;
  mqtt.session.last_will.retain = 1;
  mqtt.session.keepalive = 30;
  mqtt.network.reconnect_timeout_ms = 5'000;
  mqtt.network.timeout_ms = 2'000;
  mqtt.task.priority = 2;
  mqtt.task.stack_size = 5'120;
  mqtt.buffer.size = 1'024;
  mqtt.buffer.out_size = 1'024;
  mqtt.outbox.limit = 8'192U;
  client_ = esp_mqtt_client_init(&mqtt);
  if (client_ == nullptr) return false;
  (void)esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, eventThunk, this);
  enabled_ = true;
  if (xTaskCreatePinnedToCore(publisherTaskThunk, "coffeeroast-mqtt-pub", 4'096U,
                              this, 1U, &publisherTask_, ARDUINO_RUNNING_CORE == 0 ? 1 : 0) != pdPASS ||
      esp_mqtt_client_start(client_) != ESP_OK) {
    stop();
    return false;
  }
  return true;
}

void MqttBridge::update(const MqttTelemetry& telemetry) {
  portENTER_CRITICAL(&telemetryMux_);
  telemetry_ = telemetry;
  portEXIT_CRITICAL(&telemetryMux_);
}

void MqttBridge::stop() {
  enabled_ = false;
  connected_ = false;
  if (publisherTask_ != nullptr) {
    vTaskDelete(publisherTask_);
    publisherTask_ = nullptr;
  }
  if (client_ != nullptr) {
    (void)esp_mqtt_client_stop(client_);
    (void)esp_mqtt_client_destroy(client_);
    client_ = nullptr;
  }
  config_.password.fill('\0');
}

void MqttBridge::eventThunk(void* argument, esp_event_base_t, std::int32_t id, void*) {
  static_cast<MqttBridge*>(argument)->handleEvent(id);
}

void MqttBridge::handleEvent(std::int32_t id) {
  if (id == MQTT_EVENT_CONNECTED) {
    connected_ = true;
    discoveryPending_ = true;
  } else if (id == MQTT_EVENT_DISCONNECTED || id == MQTT_EVENT_ERROR) {
    connected_ = false;
  }
}

void MqttBridge::publisherTaskThunk(void* argument) {
  static_cast<MqttBridge*>(argument)->publisherTask();
}

void MqttBridge::publisherTask() {
  while (enabled_) {
    if (connected_) {
      if (discoveryPending_) {
        publishDiscovery();
        discoveryPending_ = false;
      }
      publishTelemetry();
    }
    vTaskDelay(pdMS_TO_TICKS(kPublishIntervalMs));
  }
  vTaskDelete(nullptr);
}

bool MqttBridge::enqueue(const char* topic, const char* payload, bool retain) {
  return client_ != nullptr &&
      esp_mqtt_client_enqueue(client_, topic, payload, 0, 1, retain ? 1 : 0, true) >= 0;
}

void MqttBridge::publishDiscovery() {
  static constexpr const char* entities[][3] = {
      {"temperature", "Bohnentemperatur", "temperatureC"},
      {"target", "Zieltemperatur", "targetC"},
      {"heater", "Heizung", "heaterPermille"},
      {"fan", "Lüfter", "fanPermille"},
      {"wifi", "WLAN Signal", "wifiRssi"},
      {"state", "Röstzustand", "state"},
      {"fault", "Fehler", "fault"},
  };
  char topic[192]{};
  char payload[640]{};
  for (const auto& entity : entities) {
    std::snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config",
                  config_.discoveryPrefix.data(), deviceId_.data(), entity[0]);
    const bool temperature = std::strcmp(entity[0], "temperature") == 0 ||
                             std::strcmp(entity[0], "target") == 0;
    std::snprintf(payload, sizeof(payload),
        "{\"name\":\"%s\",\"unique_id\":\"%s_%s\",\"state_topic\":\"%s\","
        "\"availability_topic\":\"%s\",\"value_template\":\"{{ value_json.%s }}\","
        "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"CoffeeRoast\","
        "\"manufacturer\":\"CoffeeRoast\",\"model\":\"RevA.2 ESP32-S3\"}%s}",
        entity[1], deviceId_.data(), entity[0], stateTopic_.data(),
        availabilityTopic_.data(), entity[2], deviceId_.data(),
        temperature ? ",\"device_class\":\"temperature\",\"unit_of_measurement\":\"°C\"" : "");
    (void)enqueue(topic, payload, true);
  }
  (void)enqueue(availabilityTopic_.data(), "online", true);
}

void MqttBridge::publishTelemetry() {
  MqttTelemetry sample{};
  portENTER_CRITICAL(&telemetryMux_);
  sample = telemetry_;
  portEXIT_CRITICAL(&telemetryMux_);
  char temperature[24]{};
  if (sample.sensorOk && std::isfinite(sample.temperatureC)) {
    std::snprintf(temperature, sizeof(temperature), "%.2f", static_cast<double>(sample.temperatureC));
  } else {
    std::snprintf(temperature, sizeof(temperature), "null");
  }
  char payload[448]{};
  const int length = std::snprintf(payload, sizeof(payload),
      "{\"seq\":%lu,\"deviceTimeMs\":%lu,\"sensorOk\":%s,\"temperatureC\":%s,"
      "\"targetC\":%.2f,\"heaterPermille\":%u,\"heaterOn\":%s,\"fanPermille\":%u,"
      "\"wifiRssi\":%d,\"state\":\"%s\",\"fault\":\"%s\"}",
      static_cast<unsigned long>(sample.sequence),
      static_cast<unsigned long>(sample.deviceTimeMs), sample.sensorOk ? "true" : "false",
      temperature, static_cast<double>(sample.targetC), static_cast<unsigned int>(sample.heaterPermille),
      sample.heaterOn ? "true" : "false", static_cast<unsigned int>(sample.fanPermille),
      sample.wifiRssi, sample.state.data(), sample.fault.data());
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(payload)) return;
  (void)enqueue(stateTopic_.data(), payload, false);
}
