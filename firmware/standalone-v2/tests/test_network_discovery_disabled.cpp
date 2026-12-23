#include "../examples/CoffeeRoastStandalone/NetworkDiscovery.h"
#include <iostream>
// Deliberately no IDF header or symbols: a disabled build must link without them.
int main() {
  NetworkDiscovery d("coffeeroast", "cr-test", "test", 2);
  for (auto now : {0U, 2000U, 32000U, 0xffffffffU}) {
    d.update(now, true, 1, true);
    if (d.running()) return 1;
    d.update(now, false, 0, false);
    if (d.running()) return 1;
  }
  std::cout << "PASS disabled discovery links without multicast implementation\n";
}
