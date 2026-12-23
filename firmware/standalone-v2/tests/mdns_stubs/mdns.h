#pragma once
#include <cstddef>
#include <cstdint>
using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
struct mdns_txt_item_t { const char* key; const char* value; };
esp_err_t mdns_init();
void mdns_free();
esp_err_t mdns_hostname_set(const char* hostname);
esp_err_t mdns_instance_name_set(const char* instance);
esp_err_t mdns_service_add(const char* instance, const char* service, const char* proto,
                           std::uint16_t port, mdns_txt_item_t* txt, std::size_t count);
