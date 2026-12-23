// Issue #3 (2.3): a fan value at the configured minimum must not fault through PWM rounding.
#include <cassert>
#include <cmath>
#include <cstdio>
#include "coffeeroast/fan_limit.hpp"

int main() {
  using coffeeroast::fanAppliedMeetsMinimum;
  for (int minimum = 5; minimum <= 100; ++minimum) {
    const int duty = static_cast<int>(std::floor(minimum * 255.0 / 100.0));
    assert(fanAppliedMeetsMinimum(duty * 100.0F / 255.0F, static_cast<float>(minimum)));
    assert(!fanAppliedMeetsMinimum((duty - 1) * 100.0F / 255.0F, static_cast<float>(minimum)));
  }
  assert(!fanAppliedMeetsMinimum(49.0F, 50.0F));
  assert(!fanAppliedMeetsMinimum(0.0F, 5.0F));
  assert(!fanAppliedMeetsMinimum(NAN, 50.0F));
  std::puts("PASS fan minimum PWM resolution");
}
