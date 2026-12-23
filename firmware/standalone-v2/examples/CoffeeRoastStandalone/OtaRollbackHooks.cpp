#include <sdkconfig.h>

#if defined(CONFIG_APP_ROLLBACK_ENABLE) && CONFIG_APP_ROLLBACK_ENABLE == 1
// Arduino-ESP32 otherwise validates a PENDING_VERIFY image inside initArduino(),
// before application startup can check storage, sensors, outputs or networking.
// Keep the candidate pending so CoffeeRoast's bounded health gate owns the only
// MarkValid decision.
extern "C" bool verifyRollbackLater() {
  return true;
}
#else
#error "CoffeeRoast OTA requires CONFIG_APP_ROLLBACK_ENABLE"
#endif
