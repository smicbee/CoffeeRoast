#include "../examples/CoffeeRoastStandalone/NetworkDiscovery.h"
#include <mdns.h>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; std::exit(1); } } while (0)
namespace {
int calls = 0, frees = 0, failAt = 0, inits = 0;
struct Service { std::string name; unsigned port; std::map<std::string, std::string> txt; };
std::vector<Service> services;
esp_err_t step() { return ++calls == failAt ? -1 : ESP_OK; }
void reset(int failure = 0) { calls = frees = inits = 0; failAt = failure; services.clear(); }
NetworkDiscovery make() { return NetworkDiscovery("coffeeroast", "cr-d497f6020f3c", "2.0.0-core223", 2); }
}
esp_err_t mdns_init() { ++inits; return step(); }
void mdns_free() { ++frees; }
esp_err_t mdns_hostname_set(const char* h) { CHECK(std::string(h) == "coffeeroast"); return step(); }
esp_err_t mdns_instance_name_set(const char* h) { CHECK(std::string(h) == "cr-d497f6020f3c"); return step(); }
esp_err_t mdns_service_add(const char* instance, const char* name, const char* proto,
                          std::uint16_t port, mdns_txt_item_t* txt, std::size_t count) {
  CHECK(instance == nullptr); CHECK(std::string(proto) == "_tcp");
  Service s{name, port, {}};
  for (std::size_t i = 0; i < count; ++i) s.txt[txt[i].key] = txt[i].value;
  services.push_back(s); return step();
}
int main() {
  reset(); auto d = make();
  d.update(0, false, 0, false); d.update(1, true, 0, true); CHECK(calls == 0);
  d.update(100, true, 1, true); d.update(2099, true, 1, true); CHECK(calls == 0);
  d.update(2100, true, 1, true); CHECK(d.running()); CHECK(inits == 1);
  CHECK(services.size() == 3);
  CHECK(services[0].name == "_http" && services[0].port == 80 && services[0].txt.at("path") == "/");
  CHECK(services[1].name == "_coffeeroast" && services[1].port == 80);
  CHECK(services[1].txt.at("api") == "/api/v1" && services[1].txt.at("version") == "1");
  CHECK(services[1].txt.at("protocol") == "2" && services[1].txt.at("firmware") == "2.0.0-core223");
  for (const auto& s : services) CHECK(s.txt.at("deviceId") == "cr-d497f6020f3c");
  CHECK(services[2].name == "_coffeeroast-live" && services[2].port == 81 && services[2].txt.at("path") == "/api/v1/live");
  d.update(100000, true, 1, true); CHECK(inits == 1);
  d.update(100001, true, 2, true); CHECK(!d.running() && frees == 1);
  d.update(102001, true, 2, true); CHECK(d.running() && inits == 2);
  d.update(102002, true, 2, false); CHECK(!d.running() && frees == 2);
  d.update(104002, true, 2, false); CHECK(inits == 2);
  services.clear(); d.update(132001, true, 2, false); CHECK(d.running() && services.size() == 2);
  d.update(132002, false, 2, false); CHECK(!d.running() && frees == 3);
  d.update(132003, false, 0, false); CHECK(frees == 3);
  d.update(132004, true, 2, false); d.update(134004, true, 2, false); CHECK(inits == 3);
  d.update(162001, true, 2, false); CHECK(d.running() && inits == 4);
  d.update(162002, true, 0, false); CHECK(!d.running());
  // Inject each IDF failure including every service registration; retry is
  // bounded even after link flaps. Partial allocations must always be freed.
  for (int failure = 1; failure <= 6; ++failure) {
    reset(failure); auto f = make();
    f.update(0, true, 1, true); f.update(2000, true, 1, true);
    CHECK(!f.running() && frees == 1 && calls == failure);
    f.update(2001, false, 0, false); CHECK(frees == 1);
    f.update(2002, true, 1, true); f.update(31999, true, 1, true); CHECK(inits == 1);
    failAt = 0; f.update(32000, true, 1, true); CHECK(f.running() && inits == 2);
    f.update(32001, false, 0, false); CHECK(frees == 2);
  }
  reset(1); auto wrap = make();
  const std::uint32_t start = 0xfffffc00U;
  wrap.update(start, true, 1, true);
  wrap.update(start + 1999U, true, 1, true); CHECK(inits == 0);
  wrap.update(start + 2000U, true, 1, true); CHECK(inits == 1);
  failAt = 0; wrap.update(start + 31999U, true, 1, true); CHECK(inits == 1);
  wrap.update(start + 32000U, true, 1, true); CHECK(wrap.running() && inits == 2);
  wrap.update(start + 32001U, false, 0, false);
  std::cout << "PASS discovery metadata, lifecycle, partial failures, cooldown and timer wrap\n";
}
