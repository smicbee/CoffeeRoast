#include "coffeeroast/serial_config.hpp"

#include <cstdlib>
#include <iostream>

namespace {
int failures = 0;
#define EXPECT_TRUE(expression) do { if (!(expression)) { std::cerr << "FAIL line " << __LINE__ << ": " #expression "\n"; ++failures; } } while (false)
#define EXPECT_FALSE(expression) EXPECT_TRUE(!(expression))

constexpr const char* kValidPwm =
    "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30,"
    "\"minimumFanPercent\":5,\"fallbackFanPercent\":25,"
    "\"pidKp\":1.5,\"pidKi\":0.7,\"pidKd\":3.55,"
    "\"pidDerivativeFilter\":0.25,\"pidFutureMs\":40000,"
    "\"pidIntegralMin\":-5000,\"pidIntegralMax\":5000}";

void testValidUpdates() {
  coffeeroast::SerialMachineConfigUpdate update{};
  EXPECT_TRUE(coffeeroast::parseSerialMachineConfigUpdate(kValidPwm, update));
  EXPECT_TRUE(update.fanControlMode == coffeeroast::FanControlMode::PwmOpenLoop);
  EXPECT_TRUE(update.startFanPercent == 30.0F);
  EXPECT_TRUE(update.pid.kp == 1.5F);
  EXPECT_TRUE(update.pid.futureMs == 40'000U);

  EXPECT_TRUE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"esc-servo-pwm-open-loop\",\"startFanPercent\":100,"
      "\"minimumFanPercent\":5.5,\"fallbackFanPercent\":40.25,"
      "\"pidKp\":100,\"pidKi\":100,\"pidKd\":1000,"
      "\"pidDerivativeFilter\":1,\"pidFutureMs\":600000,"
      "\"pidIntegralMin\":-100000,\"pidIntegralMax\":100000}", update));
  EXPECT_TRUE(update.fanControlMode ==
              coffeeroast::FanControlMode::EscServoPwmOpenLoop);

  EXPECT_TRUE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30,"
      "\"minimumFanPercent\":5,\"fallbackFanPercent\":25,"
      "\"pidKp\":1.00025,\"pidKi\":0.015625,\"pidKd\":3.550125,"
      "\"pidDerivativeFilter\":0.250001,\"pidFutureMs\":40000,"
      "\"pidIntegralMin\":-1.00025,\"pidIntegralMax\":1.00025}", update));
  EXPECT_TRUE(update.pid.kp == 1.00025F);
  EXPECT_TRUE(update.pid.integralMin == -1.00025F);
  EXPECT_TRUE(update.pid.integralMax == 1.00025F);
}

void testRejectsMalformedOrUnsafeUpdates() {
  coffeeroast::SerialMachineConfigUpdate update{};
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(nullptr, update));
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30}", update));
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30,"
      "\"minimumFanPercent\":5,\"fallbackFanPercent\":25,"
      "\"pidKp\":1.5,\"pidKi\":0.7,\"pidKd\":3.55,"
      "\"pidDerivativeFilter\":0.25,\"pidFutureMs\":40000,"
      "\"pidIntegralMin\":-5000,\"pidIntegralMax\":5000,\"heater\":100}", update));
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30,"
      "\"minimumFanPercent\":31,\"fallbackFanPercent\":25,"
      "\"pidKp\":1.5,\"pidKi\":0.7,\"pidKd\":3.55,"
      "\"pidDerivativeFilter\":0.25,\"pidFutureMs\":40000,"
      "\"pidIntegralMin\":-5000,\"pidIntegralMax\":5000}", update));
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"pwm-open-loop\",\"startFanPercent\":30,"
      "\"minimumFanPercent\":5,\"fallbackFanPercent\":25,"
      "\"pidKp\":1.5,\"pidKi\":0.7,\"pidKd\":3.55,"
      "\"pidDerivativeFilter\":0.25,\"pidFutureMs\":40000,"
      "\"pidIntegralMin\":5000,\"pidIntegralMax\":-5000}", update));
  EXPECT_FALSE(coffeeroast::parseSerialMachineConfigUpdate(
      "{\"fanControlMode\":\"unknown\",\"startFanPercent\":30,"
      "\"minimumFanPercent\":5,\"fallbackFanPercent\":25,"
      "\"pidKp\":1.5,\"pidKi\":0.7,\"pidKd\":3.55,"
      "\"pidDerivativeFilter\":0.25,\"pidFutureMs\":40000,"
      "\"pidIntegralMin\":-5000,\"pidIntegralMax\":5000}", update));
}
}  // namespace

int main() {
  testValidUpdates();
  testRejectsMalformedOrUnsafeUpdates();
  if (failures != 0) return EXIT_FAILURE;
  std::cout << "Serial configuration tests passed\n";
  return EXIT_SUCCESS;
}
