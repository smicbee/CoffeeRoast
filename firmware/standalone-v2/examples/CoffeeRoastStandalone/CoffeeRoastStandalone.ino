#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <atomic>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <esp_attr.h>
#include <esp_partition.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <mbedtls/sha256.h>
#include <mbedtls/platform.h>
#include <mbedtls/md.h>
#include <bootloader_random.h>
#include <max6675.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <CoffeeRoastStandaloneCore.h>
#include <coffeeroast/profile_calibration.hpp>
#include <coffeeroast/runtime_snapshot.hpp>
#include <coffeeroast/serial_config.hpp>
#include <coffeeroast/temperature_correction.hpp>
#include <coffeeroast/esc_debug.hpp>
#include <coffeeroast/wifi_failure.hpp>
#include "LocalNetworkApi.h"
#include "TcpDiagnosticsJson.h"
#include "TcpAdmissionJson.h"
#include "RecipeStore.h"
#include "BuiltInRecipes.h"
#include "RoastLogStore.h"
#include "MqttBridge.h"
#include "SerialHttpBridge.h"
#include "SerialOutput.h"

namespace {

// Set once before any network/crypto worker starts. TLS certificate chains
// include many small MPI allocations, not just large record buffers. Keep the
// complete supported mbedTLS allocation path in PSRAM when present so HTTPS
// diagnostics cannot exhaust the internal heap used by Wi-Fi and OTA.
void* cryptoCalloc(std::size_t count, std::size_t size) {
  if (size != 0U && count > SIZE_MAX / size) return nullptr;
  if (psramFound()) {
    void* external = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (external != nullptr) return external;
  }
  return heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// Queue item buffers are long-lived and several contain complete CRR2 recipes,
// pairing registries, or bounded scan results. Keep them out of the internal
// heap needed by the ESP32-S3 Wi-Fi driver during first AP startup.
QueueHandle_t createRuntimeQueue(UBaseType_t length, UBaseType_t itemSize) {
  if (psramFound()) {
    return xQueueCreateWithCaps(length, itemSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  return ::xQueueCreate(length, itemSize);
}
bool watchdogResetDetected() {
  switch (esp_reset_reason()) {
    case ESP_RST_TASK_WDT:
    case ESP_RST_INT_WDT:
    case ESP_RST_WDT:
      return true;
    default:
      return false;
  }
}

ResetDiagnosticsReport resetDiagnosticsReport{};
TaskHandle_t resetReportingTaskHandle = nullptr;

const char* resetReasonName(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt-watchdog";
    case ESP_RST_TASK_WDT: return "task-watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    case ESP_RST_EFUSE: return "efuse";
    case ESP_RST_PWR_GLITCH: return "power-glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu-lockup";
    default: return "unknown";
  }
}

constexpr int kHeaterPin = 1;
constexpr int kRecoveryButtonPin = 0;
constexpr int kPwmFanPin = 2;
constexpr int kEscSignalPin = 10;
constexpr int kThermoDoPin = 11;
constexpr int kThermoCsPin = 12;
constexpr int kThermoClockPin = 13;
constexpr std::uint32_t kControlPeriodMs = 50;
constexpr std::uint32_t kControlLoopStallMs = 500;
coffeeroast::HeaterWindow calibrationHeaterWindow;
static_assert(kControlPeriodMs == 50U, "Heater pulse quantum expects 50ms control service");
constexpr std::uint32_t kProfileCalibrationSupervisionGapMs = 15'000U;
constexpr std::uint32_t kTemperaturePeriodMs = 500;
constexpr std::uint32_t kFanPwmFrequencyHz = 1000U;
constexpr std::uint8_t kFanPwmResolutionBits = 8U;
constexpr float kPwmFanRampPercentPerSecond = 35.0F;
// The ESC already owns motor commutation and may apply its own soft-start.
// Keep the firmware-side ESC slew short so the motor does not dwell in the
// weak-back-EMF startup band, while retaining a bounded transition.
constexpr float kEscFanRampPercentPerSecond = 250.0F;
constexpr std::size_t kMaximumSerialBytesPerLoop = 64;
#if defined(COFFEEROAST_EXPERIMENTAL_ESC)
constexpr coffeeroast::FanControlMode kDefaultFanControlMode =
    coffeeroast::FanControlMode::EscServoPwmOpenLoop;
#else
constexpr coffeeroast::FanControlMode kDefaultFanControlMode =
    coffeeroast::FanControlMode::PwmOpenLoop;
#endif
#if defined(COFFEEROAST_VALIDATED_AIRFLOW_INTERLOCK)
constexpr bool kAirflowInterlockValidated = true;
#else
constexpr bool kAirflowInterlockValidated = false;
#endif
#if defined(COFFEEROAST_PROTOTYPE_OPEN_LOOP_HEATING)
constexpr bool kPrototypeOpenLoopHeating = true;
#else
constexpr bool kPrototypeOpenLoopHeating = false;
#endif
#if defined(COFFEEROAST_LOCAL_WEB_CONTROL) && COFFEEROAST_LOCAL_WEB_CONTROL == 1
constexpr bool kLocalWebControlEnabled = true;
#else
constexpr bool kLocalWebControlEnabled = false;
#endif
constexpr bool kOpenLoopHeatingAllowed =
    kAirflowInterlockValidated || kPrototypeOpenLoopHeating;
constexpr std::uint32_t kEscPwmFrequencyHz = 50U;
// ESP32-S3 LEDC timers support at most 14-bit duty resolution. Requesting
// 16 bits makes ledcAttach() fail and leaves startup in the safe halt loop.
constexpr std::uint8_t kEscPwmResolutionBits = 14U;
constexpr std::uint32_t kEscMinimumPulseUs = 1000U;
constexpr std::uint32_t kEscMaximumPulseUs = 2000U;
constexpr char kFirmwareVersion[] = "2.0.0-core251";
// Reset reports upload by default. Custom builds can disable reporting
// explicitly with COFFEEROAST_RESET_REPORTING=0.
#if !defined(COFFEEROAST_RESET_REPORTING) || COFFEEROAST_RESET_REPORTING == 1
constexpr bool kResetReportingEnabled = true;
#else
constexpr bool kResetReportingEnabled = false;
#endif
constexpr char kResetReportUrl[] =
    "https://coffeeroast.michaelbeetz.de/api/diagnostics/reset";
// ISRG Root X1; certificate verification is mandatory. No shared firmware
// secret or authentication header is used by this anonymous intake contract.
constexpr char kResetReportRootCa[] PROGMEM = R"PEM(
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw
TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh
cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4
WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu
ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY
MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc
h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+
0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U
A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH
B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC
B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv
KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn
OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn
jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw
qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI
rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ
3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK
NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5
ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur
TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC
jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc
oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq
4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d
emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQsw
CQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2gg
R3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00
MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVTMSkwJwYDVQQKEyBJbnRlcm5ldCBT
ZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNSRyBSb290IFgyMHYw
EAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0HttwW
+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9
ItgKbppbd9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0T
AQH/BAUwAwEB/zAdBgNVHQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZI
zj0EAwMDaAAwZQIwe3lORlCEwkSHRhtFcP9Ymd70/aTSVaYgLXTWNLxBo1BfASdW
tL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5U6VR5CmD1/iQMVtCnwr1
/q4AaOeMSQ+2b1tbFfLn
-----END CERTIFICATE-----
)PEM";
// Main-loop-owned selection for the next run; never changes active roast airflow.
std::uint16_t selectedBatchMassG{100U};
#if defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) && \
    CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE == 1
constexpr bool kBootloaderRollbackEnabled = true;
#else
constexpr bool kBootloaderRollbackEnabled = false;
#endif
static_assert(kBootloaderRollbackEnabled,
              "CoffeeRoast OTA requires bootloader pending-verify rollback");
constexpr std::uint8_t kProtocolVersion = 5;
constexpr const char* kHardwareId = "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8";
constexpr const char* kPreferencesNamespace = "coffeeroast";
constexpr const char* kRecipePreferenceKey = "recipe";
constexpr const char* kLegacyRunActivePreferenceKey = "run_active";
constexpr const char* kRunContextPreferenceKey = "run_ctx";
constexpr const char* kFilesystemInitializedPreferenceKey = "fs_init";
constexpr const char* kWifiPreferenceKey = "wifi_cfg";
constexpr const char* kMqttPreferenceKey = "mqtt_cfg";
constexpr const char* kCalibrationPreferenceKey = "cal_profile";
constexpr const char* kCalibrationPreviousPreferenceKey = "cal_prev";
constexpr const char* kCalibrationVersionPreferenceKey = "cal_ver";
constexpr const char* kFanControlModePreferenceKey = "fan_mode";
constexpr const char* kLegacyPairingHashPreferenceKey = "pair_hash";
constexpr const char* kPairingClientsPreferenceKey = "pair_clients";
constexpr const char* kPairingStagingPreferenceKey = "pair_stage";
constexpr const char* kPairingPreviousPreferenceKey = "pair_prev";
constexpr const char* kPairingTransactionPreferenceKey = "pair_txn";
constexpr const char* kAutoEnrollSecretPreferenceKey = "auto_enroll";
constexpr const char* kFanLimitPreferenceKey = "fan_limit";
constexpr const char* kNormalCoolingFanPreferenceKey = "cool_fan";
// Local browser control and native-client enrollment intentionally coexist:
// the product has one shared LAN access model without roles or pairing UX.
constexpr bool kAutoEnrollmentEnabled = true;
constexpr std::uint32_t kPairingTransactionPrepared = 1U;
constexpr std::uint32_t kPairingTransactionHandedOff = 2U;
constexpr std::uint32_t kWorkerResultSendTimeoutMs = 100U;
constexpr std::uint32_t kOtaBootHealthHoldMs = 5'000U;
constexpr std::uint32_t kOtaBootValidationDeadlineMs = 45'000U;
constexpr std::uint32_t kOtaBootWorkerDeadlineMs = 5'000U;
constexpr std::uint32_t kRunWorkerFailure = 1U << 0U;
constexpr std::uint32_t kWifiWorkerFailure = 1U << 1U;
constexpr std::uint32_t kRecoveryNetworkWorkerFailure = 1U << 2U;
constexpr std::uint32_t kPairingWorkerFailure = 1U << 3U;
constexpr std::uint32_t kMqttWorkerFailure = 1U << 4U;
constexpr std::uint32_t kCalibrationWorkerFailure = 1U << 5U;
constexpr std::uint32_t kEscDebugWorkerFailure = 1U << 6U;
constexpr std::uint32_t kWifiTestTimeoutMs = 15'000U;
constexpr std::uint32_t kPairingCodeLifetimeMs = 300'000U;
constexpr std::uint8_t kMaximumPairingCodeAttempts = 5U;
constexpr std::uint32_t kRoastLogSamplePeriodMs = 1'000U;
constexpr std::uint32_t kRecoveryButtonHoldMs = 5'000U;
constexpr std::uint32_t kRecoveryApLifetimeMs = 600'000U;
constexpr std::uint32_t kWifiFallbackDelayMs = 30'000U;
constexpr std::uint32_t kWifiUnconfiguredFallbackDelayMs = 1'000U;
constexpr char kAutomaticRecoveryCode[] = "CoffeeRoast";
constexpr std::uint8_t kRecoveryApMaximumClients = 4U;

MAX6675 thermocouple(kThermoClockPin, kThermoCsPin, kThermoDoPin);
Preferences preferences;
SemaphoreHandle_t preferencesMutex = nullptr;
SemaphoreHandle_t autoStopMutex = nullptr;
constexpr const char* kAutoStopPreferenceKey = "autostops";
constexpr std::uint32_t kAutoStopMagic = 0x43524153U;  // CRAS
constexpr std::uint16_t kAutoStopSchema = 2U;
constexpr std::uint16_t kLegacyAutoStopSchema = 1U;
struct LegacyAutoStopEntry {
  std::array<char, kRecipeIdCapacity> recipeId{};
  std::uint32_t elapsedMs{0U};
};
struct LegacyAutoStopRecord {
  std::uint32_t magic{kAutoStopMagic};
  std::uint16_t schema{kLegacyAutoStopSchema};
  std::uint16_t count{0U};
  std::array<LegacyAutoStopEntry, kMaximumStoredRecipes> entries{};
  std::uint32_t crc32{0U};
};
struct AutoStopEntry {
  std::array<char, kRecipeIdCapacity> recipeId{};
  AutoStopMode mode{AutoStopMode::Disabled};
  std::array<std::uint8_t, 3> reserved{};
  std::uint32_t elapsedMs{0U};
  std::int32_t temperatureMilliC{0};
};
struct AutoStopRecord {
  std::uint32_t magic{kAutoStopMagic};
  std::uint16_t schema{kAutoStopSchema};
  std::uint16_t count{0U};
  std::array<AutoStopEntry, kMaximumStoredRecipes> entries{};
  std::uint32_t crc32{0U};
};
AutoStopRecord autoStopRecord{};
bool autoStopTriggeredThisRun = false;

using CalibrationPersistenceRecord =
    coffeeroast::PersistentBatchFanCalibration;
using CalibrationStorageBlob =
    coffeeroast::PersistentBatchFanCalibrationRecord;
struct CalibrationPersistentState {
  CalibrationPersistenceRecord current{};
  CalibrationPersistenceRecord previous{};
  std::uint32_t version{1U};
  coffeeroast::FanControlMode fanControlMode{kDefaultFanControlMode};
  bool currentValid{false};
  bool previousValid{false};
};
struct CalibrationPersistenceRequest {
  bool fanLimitOnly{false};
  bool normalCoolingFanOnly{false};
  bool normalCoolingFanRollback{false};
  coffeeroast::NormalCoolingFan normalCoolingFan{};
  coffeeroast::NormalCoolingFan previousNormalCoolingFan{};
  bool previousNormalCoolingFanPresent{false};
  bool fanLimitRollback{false};
  coffeeroast::FanLimit fanLimit{};
  coffeeroast::FanLimit previousFanLimit{};
  bool sensorOnly{false};
  unsigned temperatureFactorMilli{1000};
  unsigned previousTemperatureFactorMilli{1000};
  bool previousTemperatureValid{true};
  CalibrationPersistentState candidate{};
  CalibrationPersistentState rollback{};
};
struct CalibrationPersistenceResult {
  bool fanLimitOnly{false};
  bool normalCoolingFanOnly{false};
  bool normalCoolingFanRollback{false};
  coffeeroast::NormalCoolingFan normalCoolingFan{};
  coffeeroast::NormalCoolingFan previousNormalCoolingFan{};
  bool previousNormalCoolingFanPresent{false};
  bool fanLimitRollback{false};
  coffeeroast::FanLimit fanLimit{};
  coffeeroast::FanLimit previousFanLimit{};
  bool sensorOnly{false};
  unsigned temperatureFactorMilli{1000};
  CalibrationPersistentState state{};
  bool success{false};
  bool storageValid{false};
};
CalibrationPersistenceRecord storedCalibration{};
CalibrationPersistentState calibrationPersistentState{};
coffeeroast::PidConfig activeControllerPid{};
coffeeroast::FanControlMode fanControlMode = kDefaultFanControlMode;
bool escPwmAttached = false;
struct EscDebugTaskResult {
  coffeeroast::EscProbeResult identity{};
  bool outputRestored{false};
};
QueueHandle_t escDebugRequestQueue = nullptr;
QueueHandle_t escDebugResultQueue = nullptr;
TaskHandle_t escDebugTaskHandle = nullptr;
portMUX_TYPE escDebugMux = portMUX_INITIALIZER_UNLOCKED;
bool escDebugActive = false;

bool escDebugIsActive() {
  portENTER_CRITICAL(&escDebugMux);
  const bool active = escDebugActive;
  portEXIT_CRITICAL(&escDebugMux);
  return active;
}

void setEscDebugActive(bool active) {
  portENTER_CRITICAL(&escDebugMux);
  escDebugActive = active;
  portEXIT_CRITICAL(&escDebugMux);
}
coffeeroast::BatchFanCalibration activeCalibrationFan{};
QueueHandle_t calibrationPersistenceRequestQueue = nullptr;
QueueHandle_t calibrationPersistenceResultQueue = nullptr;
TaskHandle_t calibrationPersistenceTaskHandle = nullptr;
bool calibrationPersistencePending = false;
bool calibrationSavedForCurrentRun = false;
bool calibrationPersistenceFailed = false;
bool calibrationPersistenceAttempted = false;
bool serialConfigWritePending = false;
bool fanLimitPersistencePending = false;
bool fanLimitPersistenceFailed = false;
coffeeroast::FanLimit confirmedFanLimit{};
coffeeroast::NormalCoolingFan confirmedNormalCoolingFan{};
bool normalCoolingFanPersistencePending = false;
bool normalCoolingFanPersistenceFailed = false;
bool normalCoolingFanRecordInvalid = false;
bool normalCoolingFanRecordPresent = false;
FanLimitApiState fanLimitApiState{};

coffeeroast::ControllerConfig controllerConfig() {
  coffeeroast::ControllerConfig config{};
  config.absoluteFanLimitPercent = coffeeroast::fanLimitPercent(confirmedFanLimit);
  config.normalCoolingFanPercent = coffeeroast::normalCoolingFanPercent(confirmedNormalCoolingFan);
  config.fanControlMode = kDefaultFanControlMode;
  config.allowOpenLoopHeating = kOpenLoopHeatingAllowed;
  config.batchBaseFanPercent =
      coffeeroast::defaultMachineCalibration(kDefaultFanControlMode).fan.anchorFanPercent;
  config.minimumHeatingFanPercent = 5.0F;
  config.fallbackFanPercent = 30.0F;
  // Machine-owned two-degree-of-freedom control seed. The shipped .kpro files
  // define temperature trajectories only; their Kaffelogic power/fan/PID values
  // are not transferable to this heater, fan and sensor geometry.
  config.thermalControl.feedForwardEnabled = true;
  // Core33 HIL identified a roughly 14 s process delay and a clear
  // temperature-dependent heat-loss term: the old constant 45 % bias ran
  // about 15 C ahead near 60 s, but ended about 13 C behind near 228 s.
  // Keep the early bias conservative and raise model demand gradually with
  // the trajectory temperature. PID remains responsible for residual error.
  config.thermalControl.baseHeaterPercent = 30.0F;
  config.thermalControl.heaterPercentPerTargetC = 0.30F;
  config.thermalControl.targetReferenceC = 100.0F;
  config.thermalControl.heaterPercentPerTargetRoRCPerMin = 0.45F;
  config.thermalControl.heaterPercentPerFanPercent = 0.30F;
  // The valid 100 g Core38 response tracked 4.8 C ahead from 60-225 s.
  // Increase only the one-sided trim conservatively; catch-up demand below
  // the trajectory and the temperature-loss feed-forward remain unchanged.
  config.thermalControl.overshootCorrectionPercentPerC = 1.00F;
  config.thermalControl.fanReferencePercent = 70.0F;
  config.thermalControl.rorFeedbackHorizonSeconds = 4.0F;
  config.thermalControl.rateFilter = 0.20F;
  config.thermalControl.minimumRateSampleMs = 1'000U;
  config.thermalControl.pidGainScale = {{1.0F, 0.80F, 0.65F}};
  return config;
}

coffeeroast::StandaloneController controller(controllerConfig());

// Keep the large assignment temporary out of setup's persistent stack frame.
// It must be gone before nested LittleFS/log initialization on the 8-KiB task.
__attribute__((noinline)) void reconstructControllerForBoot() {
  controller = coffeeroast::StandaloneController(controllerConfig());
}

coffeeroast::RuntimeSnapshotStore runtimeSnapshotStore;
std::array<char, coffeeroast::kRuntimeIdentifierCapacity> runtimeBootId{};
coffeeroast::CalibrationRunner calibrationRunner;
constexpr std::uint32_t kFanPreviewMaximumMs = 120'000U;
bool fanPreviewActive = false;
float fanPreviewTargetPercent = 0.0F;
std::uint32_t fanPreviewStartedMs = 0U;
MqttBridge mqttBridge;
coffeeroast::MqttConfig mqttConfig{};
std::uint32_t mqttTelemetrySequence = 0U;
std::uint32_t lastMqttTelemetryMs = 0U;
coffeeroast::CalibrationControl calibrationControl{};
coffeeroast::Recipe stagingRecipe{};
bool stagingReceived[coffeeroast::kMaxRecipePoints]{};
bool stagingActive = false;
bool recipeLoaded = false;
coffeeroast::Recipe activeRecipe{};
std::array<char, kRecipeIdCapacity> activeRecipeId{};
bool recipeStorageReady = false;
coffeeroast::WifiCredentials savedWifi{};
coffeeroast::WifiCredentials pendingWifi{};
bool wifiConfigured = false;
bool wifiTestPending = false;
bool wifiCandidateStartPending = false;
bool wifiCandidatePending = false;
bool wifiCandidateFromRecovery = false;
bool wifiScanPending = false;
bool wifiForgetDisconnectPending = false;
enum class WifiPersistenceAction : std::uint8_t { Persist, Remove };
struct WifiPersistenceRequest {
  WifiPersistenceAction action{WifiPersistenceAction::Persist};
  coffeeroast::WifiCredentials previous{};
  coffeeroast::WifiCredentials candidate{};
  std::uint32_t requestId{0U};
  bool hadPrevious{false};
};
struct WifiPersistenceResult {
  WifiPersistenceAction action{WifiPersistenceAction::Persist};
  coffeeroast::WifiCredentials candidate{};
  std::uint32_t requestId{0U};
  bool success{false};
  bool storageValid{false};
};
QueueHandle_t wifiPersistenceRequestQueue = nullptr;
QueueHandle_t wifiPersistenceResultQueue = nullptr;
TaskHandle_t wifiPersistenceTaskHandle = nullptr;
bool wifiPersistencePending = false;
std::uint32_t nextWifiPersistenceRequestId = 0U;
std::uint32_t pendingWifiPersistenceRequestId = 0U;
std::uint32_t wifiTestDeadlineMs = 0U;
char wifiHostname[32]{"coffeeroast"};
// Keep the pre-existing MAC-derived MQTT identity and recovery SSID unchanged.
char uniqueNetworkName[32]{};
char stableDeviceId[16]{};
bool recoveryApActive = false;
// Written by the Wi-Fi event task, read when a join test times out.
std::atomic<std::uint8_t> staDisconnectReason{0U};
std::atomic<bool> staAssociated{false};
std::uint8_t lastWifiFailureReason = 0U;
const char* lastWifiFailure = nullptr;
constexpr const char* kBatchMassPreferenceKey = "batch_mass";
QueueHandle_t batchMassPersistenceQueue = nullptr;
bool recoveryApAutomatic = false;
bool wifiDisconnectedTiming = false;
std::uint32_t wifiDisconnectedSinceMs = 0U;
bool recoveryButtonTiming = false;
bool recoveryButtonLatched = false;
std::uint32_t recoveryButtonPressedMs = 0U;
std::uint32_t recoveryApDeadlineMs = 0U;
std::array<char, coffeeroast::kWifiSsidCapacity> recoveryApSsid{};
std::array<char, 17> recoveryCode{};
std::array<std::uint8_t, 32> recoveryCodeDigest{};
enum class RecoveryNetworkAction : std::uint8_t {
  StartAp,
  StopAp,
  BeginCandidate,
  ConnectSaved,
  Disconnect,
  StartScan,
  ProbeConnectivity,
  SetAutoReconnect
};
struct WifiScanEntry {
  std::array<char, coffeeroast::kWifiSsidCapacity> ssid{};
  std::int32_t rssiDbm{0};
  bool encrypted{false};
};
constexpr std::size_t kMaximumReportedWifiNetworks = 20U;
std::array<RecoveryWifiNetwork, kMaximumRecoveryWifiNetworks> recoveryWifiNetworks{};
std::size_t recoveryWifiNetworkCount = 0U;
bool recoveryWifiScanValid = false;
struct RecoveryNetworkCommand {
  RecoveryNetworkAction action{RecoveryNetworkAction::StopAp};
  coffeeroast::WifiCredentials credentials{};
  std::array<char, 33> apSsid{};
  std::array<char, 17> accessCode{};
  std::array<char, 32> hostname{};
  bool keepStation{false};
  bool openAp{false};
  bool recoveryTransition{false};
  bool autoReconnect{false};
  bool eraseDriverConfig{false};
};
struct RecoveryNetworkResult {
  RecoveryNetworkAction action{RecoveryNetworkAction::StopAp};
  std::array<char, 17> accessCode{};
  std::array<WifiScanEntry, kMaximumReportedWifiNetworks> scanEntries{};
  std::size_t scanCount{0U};
  bool recoveryTransition{false};
  bool gatewayTcp53{false};
  bool selfTcp80{false};
  bool success{false};
};
QueueHandle_t recoveryNetworkCommandQueue = nullptr;
QueueHandle_t recoveryNetworkResultQueue = nullptr;
TaskHandle_t recoveryNetworkTaskHandle = nullptr;
bool recoveryApStartPending = false;
bool recoveryApStopPending = false;
bool recoveryCandidateStartPending = false;
bool recoveryWifiTransitionPending = false;
bool wifiConnectivityProbePending = false;
std::uint32_t recoveryWifiTransitionMs = 0U;
coffeeroast::WifiCredentials recoveryWifiCredentials{};
coffeeroast::PairingClientRegistry pairingClients{};
coffeeroast::AutoEnrollSecret autoEnrollSecret{};
bool autoEnrollmentReady = false;
std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> pairingCodeHash{};
std::uint32_t pairingCodeExpiresMs = 0U;
std::uint8_t pairingCodeAttempts = 0U;
bool pairingCodeActive = false;
bool legacyPairingIgnored = false;
bool pairingStorageValid = true;
RoastLogStore roastLogStore;
RecipeStore recipeStore(roastLogStore);
std::array<StoredRecipeSummary, kMaximumStoredRecipes> builtInRecipeSummaries{};
coffeeroast::Recipe builtInRecipeScratch{};
bool builtInRecipeLibraryReady = false;
coffeeroast::ActiveRunContext activeRunContext{};
bool activeRunContextValid = false;
bool interruptedRunRecovery = false;
bool runFinishQueued = false;
bool activeRunClearPending = false;
struct CalibrationApiRequest;
void finalizeProfileCalibrationAtControlEnd(
    const coffeeroast::ActiveRunContext&, std::uint32_t,
    const coffeeroast::OutputSnapshot&, const coffeeroast::SensorFrame&,
    coffeeroast::RoastLogEndReason);
bool beginProfileCalibrationRun(const CalibrationApiRequest& request,
                                std::uint32_t nowMs);
void rejectProfileCalibrationStart(const CalibrationConfirmations& confirmations,
                                   std::uint32_t nowMs);
void recordProfileCalibrationSample(std::uint32_t nowMs,
                                    const coffeeroast::OutputSnapshot& output);
using ControlEndFinalizer = void (*)(const coffeeroast::ActiveRunContext&, std::uint32_t,
                                     const coffeeroast::OutputSnapshot&,
                                     const coffeeroast::SensorFrame&,
                                     coffeeroast::RoastLogEndReason);
ControlEndFinalizer controlEndFinalizer = finalizeProfileCalibrationAtControlEnd;
coffeeroast::ProfileCalibrationAccumulator::Storage profileCalibrationStorage{};
coffeeroast::ProfileCalibrationAccumulator profileCalibrationAccumulator(
    profileCalibrationStorage);
coffeeroast::PidAnalysisConfig profileCalibrationAnalysisConfig{};
coffeeroast::PidAnalysisReport profileCalibrationReport{};
std::uint32_t profileCalibrationReportId = 0U;
coffeeroast::ProfileCalibrationSession profileCalibrationSession{};
coffeeroast::Recipe profileCalibrationRecipeScratch{};
coffeeroast::PidConfig profileCalibrationPendingStartPid{};
float profileCalibrationPendingFanPercent{0.0F};
std::uint16_t profileCalibrationPendingMassG{0U};
std::array<char, kRecipeIdCapacity> profileCalibrationPendingRecipeId{};
std::uint32_t profileCalibrationPendingRecipeRevision = 0U;
bool profileCalibrationSessionActive = false;
bool profileCalibrationStartPending = false;
bool profileCalibrationFinalized = false;
bool profileCalibrationSupervisionExpired = false;
bool controlEndQueuedForRun = false;
bool controlEndPending = false;
std::uint32_t pendingControlEndDeviceTimeMs = 0U;
coffeeroast::OutputSnapshot pendingControlEndSnapshot{};
coffeeroast::SensorFrame pendingControlEndSensors{};
float pendingControlEndFanAppliedPercent = 0.0F;
coffeeroast::RoastLogEndReason pendingControlEndReason = coffeeroast::RoastLogEndReason::None;
enum class RunPersistenceAction : std::uint8_t { PersistStart, Clear, RecoverInterrupted };
struct RunPersistenceRequest {
  RunPersistenceAction action{RunPersistenceAction::Clear};
  coffeeroast::ActiveRunContext context{};
  coffeeroast::OutputSnapshot snapshot{};
  std::uint32_t requestId{0U};
};
struct RunPersistenceResult {
  RunPersistenceAction action{RunPersistenceAction::Clear};
  coffeeroast::ActiveRunContext context{};
  std::uint32_t requestId{0U};
  bool success{false};
};
QueueHandle_t runPersistenceRequestQueue = nullptr;
QueueHandle_t runPersistenceResultQueue = nullptr;
TaskHandle_t runPersistenceTaskHandle = nullptr;
bool runStartPersistencePending = false;
bool runClearPersistencePending = false;
bool interruptedRecoveryPersistencePending = false;
std::uint32_t nextRunPersistenceRequestId = 0U;
std::uint32_t pendingRunStartRequestId = 0U;
std::uint32_t pendingRunClearRequestId = 0U;
std::uint32_t pendingInterruptedRecoveryRequestId = 0U;
std::uint32_t nextInterruptedRecoveryAttemptMs = 0U;
coffeeroast::RoastLogEndReason pendingRunEndReason = coffeeroast::RoastLogEndReason::None;
bool pendingSafetyEvent = false;
std::uint32_t lastRoastLogSampleMs = 0U;
float temperatureC = NAN;
float rawTemperatureC = NAN;
unsigned temperatureFactorMilli = 1000;
bool temperatureConfigValid = true;
bool temperatureWriteFailed = false;
bool temperatureWritePending = false;
bool temperatureCalibrationStale = false;
float fanAppliedPercent = 0.0F;
float fanRampedPercent = 0.0F; // retain sub-tick progress; applied is the quantized signal
// Loop-owned observations of the last actuator write, not physical power/airflow.
float fanOutputDemandPercent = 0.0F;
float heaterOutputDemandPercent = 0.0F;
bool heaterOutputOn = false;
const char* heaterOutputOwner = "protection";
std::uint32_t lastControlMs = 0;
std::uint32_t lastTemperatureMs = 0;
constexpr std::uint32_t kLoopBreadcrumbMagic = 0x43524244U;
RTC_NOINIT_ATTR std::uint32_t rtcLoopBreadcrumbMagic;
RTC_NOINIT_ATTR std::uint32_t rtcLoopPhase;
RTC_NOINIT_ATTR std::uint32_t rtcLoopUptimeMs;
RTC_NOINIT_ATTR std::uint32_t rtcLoopUptimeCheck;
std::uint32_t previousLoopUptimeMs = 0U;
bool previousLoopContextValid = false;
std::uint32_t watchdogLoopPhase = 0U;
coffeeroast::BoundedLineBuffer serialLine;
SerialHttpBridge serialHttpBridge;
struct NetworkControlRequest {
  coffeeroast::ControlAction action{coffeeroast::ControlAction::Stop};
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::uint64_t leaseToken{0U};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
  bool usbSelfRequest{false};
};
struct NetworkControlResponse {
  std::uint32_t requestId{0U};
  bool accepted{false};
};
QueueHandle_t networkControlQueue = nullptr;
QueueHandle_t networkControlResponseQueue = nullptr;
SemaphoreHandle_t networkControlRpcMutex = nullptr;
struct PairingExchangeRequest {
  std::array<char, coffeeroast::kPairingClientIdCapacity> clientId{};
  std::array<char, 33> pairingCode{};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
};
struct PairingExchangeResponse {
  enum class Stage : std::uint8_t { Provisional, Final };
  std::array<char, 65> token{};
  std::uint32_t requestId{0U};
  Stage stage{Stage::Final};
  bool success{false};
};
QueueHandle_t pairingExchangeQueue = nullptr;
QueueHandle_t pairingExchangeResponseQueue = nullptr;
struct PairingPersistenceRequest {
  coffeeroast::PairingClientRegistry previous{};
  coffeeroast::PairingClientRegistry candidate{};
  std::array<char, 65> token{};
  std::array<char, coffeeroast::kPairingClientIdCapacity> revokedClientId{};
  std::uint32_t exchangeRequestId{0U};
  std::uint32_t deadlineMs{0U};
  bool deliverToken{false};
};
enum class PairingPersistenceStage : std::uint8_t { Prepared, Final };
struct PairingPersistenceResult {
  PairingPersistenceStage stage{PairingPersistenceStage::Final};
  coffeeroast::PairingClientRegistry previous{};
  coffeeroast::PairingClientRegistry candidate{};
  std::array<char, coffeeroast::kPairingClientIdCapacity> revokedClientId{};
  std::uint32_t exchangeRequestId{0U};
  std::uint32_t deadlineMs{0U};
  bool success{false};
  bool storageValid{false};
  bool deliverToken{false};
};
struct PairingPersistenceDecision {
  std::uint32_t exchangeRequestId{0U};
  bool commit{false};
};
QueueHandle_t pairingPersistenceRequestQueue = nullptr;
QueueHandle_t pairingPersistenceResultQueue = nullptr;
QueueHandle_t pairingPersistenceDecisionQueue = nullptr;
TaskHandle_t pairingPersistenceTaskHandle = nullptr;
bool pairingPersistencePending = false;
std::uint32_t pendingPairingExchangeRequestId = 0U;
std::uint32_t pendingPairingPersistenceDeadlineMs = 0U;
coffeeroast::PairingClientRegistry pendingPairingPrevious{};
std::uint32_t nextSerialPairingPersistenceRequestId = 0U;
enum class RecoveryWifiApiAction : std::uint8_t { Configure, Scan, Forget };
struct RecoveryWifiRequest {
  RecoveryWifiApiAction action{RecoveryWifiApiAction::Configure};
  coffeeroast::WifiCredentials credentials{};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
};
struct RecoveryWifiResponse {
  std::uint32_t requestId{0U};
  bool accepted{false};
};
QueueHandle_t recoveryWifiQueue = nullptr;
QueueHandle_t recoveryWifiResponseQueue = nullptr;
bool recoveryWifiRequestFromRecovery = false;
struct CalibrationApiRequest {
  CalibrationApiAction action{CalibrationApiAction::Start};
  CalibrationConfirmations confirmations{};
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::uint64_t leaseToken{0U};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
};
struct CalibrationApiResponse {
  coffeeroast::CalibrationError error{coffeeroast::CalibrationError::ControllerBusy};
  std::uint32_t requestId{0U};
};
QueueHandle_t calibrationRequestQueue = nullptr;
QueueHandle_t calibrationResponseQueue = nullptr;
portMUX_TYPE calibrationRequestIdMux = portMUX_INITIALIZER_UNLOCKED;
std::uint32_t nextCalibrationRequestId = 0U;
struct OtaLifecycleRequest {
  OtaLifecycleAction action{OtaLifecycleAction::Authorize};
  coffeeroast::OtaManifest manifest{};
  std::array<char, coffeeroast::kControlClientIdCapacity> clientId{};
  std::uint64_t leaseToken{0U};
  std::uint32_t requestId{0U};
};
struct OtaLifecycleResponse {
  coffeeroast::OtaPolicyError error{coffeeroast::OtaPolicyError::ControllerBusy};
  std::uint32_t requestId{0U};
};
QueueHandle_t otaLifecycleQueue = nullptr;
QueueHandle_t otaLifecycleResponseQueue = nullptr;
portMUX_TYPE otaRequestIdMux = portMUX_INITIALIZER_UNLOCKED;
std::uint32_t nextOtaRequestId = 0U;
bool otaActive = false;
bool otaRebootPending = false;
std::uint32_t otaRebootAtMs = 0U;
enum class OtaBootCommand : std::uint8_t { MarkValid, Rollback };
struct OtaBootResult {
  OtaBootCommand command{OtaBootCommand::MarkValid};
  bool success{false};
};
QueueHandle_t otaBootCommandQueue = nullptr;
QueueHandle_t otaBootResultQueue = nullptr;
TaskHandle_t otaBootTaskHandle = nullptr;
bool otaBootValidationPending = false;
bool otaBootCommandPending = false;
OtaBootCommand otaBootPendingCommand = OtaBootCommand::MarkValid;
std::uint32_t otaBootCommandStartedMs = 0U;
std::uint32_t otaBootValidationStartedMs = 0U;
std::uint32_t otaBootHealthySinceMs = 0U;
bool otaSetupWatchdogArmed = false;
struct MqttPersistenceRequest {
  coffeeroast::MqttConfig candidate{};
  coffeeroast::MqttConfig previous{};
  std::uint32_t requestId{0U};
};
struct MqttPersistenceResult {
  std::uint32_t requestId{0U};
  bool success{false};
};
QueueHandle_t mqttPersistenceRequestQueue = nullptr;
QueueHandle_t mqttPersistenceResultQueue = nullptr;
TaskHandle_t mqttPersistenceTaskHandle = nullptr;
portMUX_TYPE mqttRequestIdMux = portMUX_INITIALIZER_UNLOCKED;
std::uint32_t nextMqttRequestId = 0U;
volatile bool mqttPersistencePending = false;
struct RecipeMutationRequest {
  bool usbSelfRequest{false};
  RecipeMutationAction action{RecipeMutationAction::Upsert};
  std::array<char, kRecipeIdCapacity> id{};
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> record{};
  std::size_t recordSize{0U};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
  bool serialCompletion{false};
};
struct RecipeMutationResponse {
  RecipeStoreResult result{RecipeStoreResult::StorageUnavailable};
  std::uint32_t requestId{0U};
};
struct RecipeAuthorizationRequest {
  RecipeMutationAction action{RecipeMutationAction::Upsert};
  std::array<char, kRecipeIdCapacity> id{};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
  bool usbSelfRequest{false};
};
struct RecipeActivationCommit {
  coffeeroast::Recipe recipe{};
  std::array<char, kRecipeIdCapacity> id{};
  std::uint32_t requestId{0U};
  std::uint32_t deadlineMs{0U};
};
struct RecipeActivationResult {
  std::uint32_t requestId{0U};
  bool committed{false};
};
struct RecipeAuthorizationDecision {
  coffeeroast::Recipe previousRecipe{};
  RecipeStoreResult result{RecipeStoreResult::Busy};
  std::uint32_t requestId{0U};
  bool hadPreviousRecipe{false};
};
struct RecipeMutationCompletion {
  RecipeStoreResult result{RecipeStoreResult::StorageUnavailable};
  std::uint32_t requestId{0U};
};
QueueHandle_t recipeMutationQueue = nullptr;
QueueHandle_t recipeAuthorizationQueue = nullptr;
QueueHandle_t recipeAuthorizationDecisionQueue = nullptr;
QueueHandle_t recipeActivationQueue = nullptr;
QueueHandle_t recipeActivationResultQueue = nullptr;
QueueHandle_t recipeCompletionQueue = nullptr;
QueueHandle_t recipeApiResponseQueue = nullptr;
// These records grew with CRR2. Keep them off the HTTP, storage-worker and loop
// task stacks. Each task consumes at most one recipe transaction at a time.
RecipeMutationRequest recipeApiRequestScratch{};
RecipeAuthorizationDecision recipeAuthorizationDecisionScratch{};
RecipeActivationCommit recipeActivationCommitScratch{};
RecipeMutationRequest recipeStorageRequestScratch{};
RecipeAuthorizationDecision recipeStorageDecisionScratch{};
coffeeroast::Recipe recipeStoragePreviousScratch{};
coffeeroast::Recipe recipeStorageCandidateScratch{};
RecipeActivationCommit recipeStorageCommitScratch{};
portMUX_TYPE recipeRequestIdMux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE recipeMutationGateMux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE workerHealthMux = portMUX_INITIALIZER_UNLOCKED;
std::uint32_t workerDeliveryFailureMask = 0U;
TaskHandle_t recipeStorageTaskHandle = nullptr;
TaskHandle_t recipeInitializationTaskHandle = nullptr;
SemaphoreHandle_t recipeInitializationDone = nullptr;
bool recipeMutationInProgress = false;
bool serialRecipeCommitPending = false;
std::uint32_t serialRecipeCommitRequestId = 0U;
std::uint32_t serialRecipeCommitDeadlineMs = 0U;
std::uint32_t nextRecipeRequestId = 0U;
bool handleNetworkControl(coffeeroast::ControlAction action, const char* clientId,
                          std::uint64_t leaseToken, bool usbSelfRequest);
bool handlePairingExchange(const char* clientId, const char* pairingCode, std::array<char, 65>& issuedToken);
bool handleAutoEnrollIssue(const char* clientId, std::array<char, 65>& issuedToken);
bool handleAutoEnrollAuthenticate(const char* clientId, const char* token);
bool handleRecoveryWifi(RecoveryWifiAction action,
                        const coffeeroast::WifiCredentials& credentials);
coffeeroast::CalibrationError handleCalibration(
    CalibrationApiAction action, const CalibrationConfirmations& confirmations,
    const char* clientId, std::uint64_t leaseToken);
coffeeroast::OtaPolicyError handleOtaLifecycle(
    OtaLifecycleAction action, const coffeeroast::OtaManifest& manifest,
    const char* clientId, std::uint64_t leaseToken);
RecipeStoreResult handleRecipeMutation(RecipeMutationAction action, const char* id,
                                       const coffeeroast::Recipe* recipe, bool usbSelfRequest);
bool recoveryApAllowsControl(bool usbSelfRequest);
bool recipeMutationBusy();
void resetWifiFailure();
bool recoveryQuiescent(bool allowAutomaticApStart = false);
bool wifiOperationAllowed();
void forceSafePins();
bool configureFanOutputMode(coffeeroast::FanControlMode requestedMode);
void initializeOtaBootValidation(std::uint32_t nowMs);
void feedPendingOtaSetupWatchdog(std::uint32_t phase);
[[noreturn]] void rollbackPendingOtaBootEarly();
bool otaBootSelfTestHealthy(std::uint32_t nowMs);
void printReply(bool ok, const char* code);
void printRunStartEvent(bool ok, const char* code);
void printWifiEvent(bool ok, const char* code);
void printPairingEvent(bool ok, const char* code);
void printWifiScanResults(const RecoveryNetworkResult& result);
void printJsonString(const char* value);
bool beginWifiTest(const coffeeroast::WifiCredentials& credentials, bool candidate);
bool reconnectSavedWifi();
bool currentSensorOk(std::uint32_t nowMs);
bool enqueueControlEndForActiveRun(std::uint32_t nowMs,
                                   coffeeroast::RoastLogEndReason reason);
bool handleMqttConfig(const coffeeroast::MqttConfig& config,
                      const char* clientId, std::uint64_t leaseToken);
bool handleAutoStop(AutoStopAction action, const char* recipeId,
                    const AutoStopConfig& requested, AutoStopConfig& effective);
 bool handleRecoveryWifiScan();
 void processAutomaticRecoveryAp(std::uint32_t nowMs);
bool queueWifiPersistence(WifiPersistenceAction action,
                          const coffeeroast::WifiCredentials* candidate = nullptr);
bool queueFanLimitPersistence(std::uint16_t limitCentipercent, std::uint32_t expectedRevision);
void publishFanState();
bool currentSensorOk(std::uint32_t nowMs);
bool calibrationOwnsOutputs();
float configuredFanCeilingPercent();
template <std::size_t Size>
void securelyClearBytes(std::array<std::uint8_t, Size>& value);
LocalNetworkApiConfig networkApiConfig{wifiHostname, kFirmwareVersion, kHardwareId, stableDeviceId,
                                       kProtocolVersion,
                                       kAirflowInterlockValidated, kPrototypeOpenLoopHeating,
                                       kLocalWebControlEnabled, kAutoEnrollmentEnabled,
                                       kBootloaderRollbackEnabled,
                                       static_cast<std::uint8_t>(kBuiltInRecipeCount),
                                       true};
LocalNetworkApi networkApi(networkApiConfig, roastLogStore, recipeStore, handleNetworkControl,
                           handlePairingExchange, handleAutoEnrollIssue,
                           handleAutoEnrollAuthenticate, handleRecipeMutation, handleRecoveryWifi,
                           handleRecoveryWifiScan,
                           handleCalibration, handleOtaLifecycle, handleMqttConfig,
                           handleAutoStop);

void latchWorkerDeliveryFailure(std::uint32_t mask) {
  portENTER_CRITICAL(&workerHealthMux);
  workerDeliveryFailureMask |= mask;
  portEXIT_CRITICAL(&workerHealthMux);
}

std::uint32_t takeWorkerDeliveryFailures() {
  portENTER_CRITICAL(&workerHealthMux);
  const std::uint32_t mask = workerDeliveryFailureMask;
  workerDeliveryFailureMask = 0U;
  portEXIT_CRITICAL(&workerHealthMux);
  return mask;
}

bool validFanControlMode(coffeeroast::FanControlMode mode) {
  return mode == coffeeroast::FanControlMode::PwmOpenLoop ||
         mode == coffeeroast::FanControlMode::EscServoPwmOpenLoop;
}

const char* fanModeName() {
  return fanControlMode == coffeeroast::FanControlMode::EscServoPwmOpenLoop
             ? "esc-servo-pwm-open-loop"
             : "pwm-open-loop";
}

float clampPercent(float value) {
  return std::max(0.0F, std::min(100.0F, value));
}

coffeeroast::SensorFrame sensors(std::uint32_t nowMs) {
  const bool rawValid = std::isfinite(rawTemperatureC) && rawTemperatureC >= -20.F && rawTemperatureC <= 450.F;
  return {temperatureC, rawValid && std::isfinite(temperatureC), fanAppliedPercent,
          false, nowMs - lastTemperatureMs, rawTemperatureC, true};
}

// Keep all heater writes and their observation together. The existing caller
// retains the safety decision; this helper neither authorizes nor pulses heat.
void writeHeaterOutput(bool on, float requestedPercent, const char* owner) {
  digitalWrite(kHeaterPin, on ? HIGH : LOW);
  heaterOutputOn = on;
  heaterOutputDemandPercent =
      std::isfinite(requestedPercent) ? clampPercent(requestedPercent) : 0.0F;
  heaterOutputOwner = owner; // static literals only; copied with the API snapshot
}

coffeeroast::OutputSnapshot liveOutputSnapshot(std::uint32_t nowMs) {
  // Preserve roast state/fault/recipe clocks; a diagnostic is not a roast.
  // Do not tick the parked controller just to make telemetry look current.
  auto output = controller.snapshot();
  output.temperatureC = currentSensorOk(nowMs) ? sensors(nowMs).temperatureC : NAN;
  output.heaterDemandPercent = heaterOutputDemandPercent;
  output.heaterOn = heaterOutputOn;
  output.fanDemandPercent = fanOutputDemandPercent;
  return output;
}

bool controllerAllowsRecipeLoad() {
  const auto state = controller.snapshot().state;
  const bool quiescent = state == coffeeroast::RoastState::Idle ||
                         state == coffeeroast::RoastState::Ready ||
                         state == coffeeroast::RoastState::Completed;
  return quiescent && !fanLimitPersistencePending && !temperatureWritePending && !escDebugIsActive() && !recipeMutationBusy() &&
         recoveryApAllowsControl(true) &&
         !recoveryApStartPending && !recoveryCandidateStartPending &&
         !recoveryWifiTransitionPending && !wifiCandidateStartPending && !runStartPersistencePending &&
         !runClearPersistencePending && !pairingPersistencePending && !wifiPersistencePending;
}

bool controllerAllowsConfigWrite() {
  const auto state = controller.snapshot().state;
  const bool quiescent = state == coffeeroast::RoastState::Idle ||
                         state == coffeeroast::RoastState::Ready ||
                         state == coffeeroast::RoastState::Completed;
  // An active provisioning AP is a steady network state, not a storage
  // mutation. Keep blocking transitions and Preferences writes, but allow a
  // new unprovisioned controller to persist its machine configuration.
  return quiescent && !fanLimitPersistencePending && !temperatureWritePending && !escDebugIsActive() && !recipeMutationBusy() && !recoveryApStartPending &&
         !recoveryCandidateStartPending && !recoveryWifiTransitionPending &&
         !wifiCandidateStartPending && !runStartPersistencePending &&
         !runClearPersistencePending && !pairingPersistencePending &&
         !wifiPersistencePending;
}

bool restoreFanLimit() {
  confirmedFanLimit = {};
  if (!recipeStorageReady || !lockPreferences()) return false;
  coffeeroast::FanLimitRecord record{};
  const bool valid = preferences.getBytesLength(kFanLimitPreferenceKey) == record.size() &&
      preferences.getBytes(kFanLimitPreferenceKey, record.data(), record.size()) == record.size() &&
      coffeeroast::decodeFanLimitRecord(record.data(), record.size(), confirmedFanLimit);
  unlockPreferences();
  if (!valid) confirmedFanLimit = {};
  return valid;
}

bool restoreNormalCoolingFan() {
  confirmedNormalCoolingFan = {};
  normalCoolingFanRecordInvalid = false;
  normalCoolingFanRecordPresent = false;
  if (!recipeStorageReady || !lockPreferences()) return false;
  coffeeroast::NormalCoolingFanRecord record{};
  const bool present = preferences.isKey(kNormalCoolingFanPreferenceKey);
  normalCoolingFanRecordPresent = present;
  const bool valid = preferences.getBytesLength(kNormalCoolingFanPreferenceKey) == record.size() &&
      preferences.getBytes(kNormalCoolingFanPreferenceKey, record.data(), record.size()) == record.size() &&
      coffeeroast::decodeNormalCoolingFanRecord(record.data(), record.size(), confirmedNormalCoolingFan);
  unlockPreferences();
  if (!valid) {
    confirmedNormalCoolingFan = {};
    normalCoolingFanRecordInvalid = present;
  }
  return valid;
}
bool fanMutationAllowed(bool finalizing = false) {
  const auto output = controller.snapshot();
  const bool quiet = output.state == coffeeroast::RoastState::Idle ||
      output.state == coffeeroast::RoastState::Ready || output.state == coffeeroast::RoastState::Completed;
  return recipeStorageReady && quiet && output.fault == coffeeroast::FaultCode::None &&
      currentSensorOk(millis()) && temperatureConfigValid &&
      std::max(rawTemperatureC, temperatureC) < controllerConfig().coolingCompleteC &&
      !output.heaterOn && output.heaterDemandPercent == 0.F &&
      output.fanDemandPercent == 0.F && fanAppliedPercent == 0.F && fanRampedPercent == 0.F &&
      !calibrationRunner.active() && !fanPreviewActive && !activeRunContextValid &&
      !profileCalibrationSessionActive && !profileCalibrationStartPending &&
      !runStartPersistencePending && !runClearPersistencePending && !interruptedRecoveryPersistencePending &&
      (!calibrationPersistencePending || (finalizing && (fanLimitPersistencePending || normalCoolingFanPersistencePending))) &&
      !temperatureWritePending && !pairingPersistencePending && !recipeMutationBusy() &&
      !wifiPersistencePending && !wifiCandidatePending && !wifiCandidateStartPending && !wifiScanPending &&
      !mqttPersistencePending && !recoveryApStartPending && !recoveryApStopPending &&
      !recoveryCandidateStartPending && !recoveryWifiTransitionPending &&
      !otaActive && !otaRebootPending && !escDebugIsActive();
}

void publishFanState() {
  FanLimitApiState state{};
  state.supported = true;
  state.configured = coffeeroast::validFanLimit(confirmedFanLimit);
  state.limitCentipercent = confirmedFanLimit.centipercent;
  state.revision = confirmedFanLimit.revision;
  state.pending = fanLimitPersistencePending;
  state.failed = fanLimitPersistenceFailed;
  state.mutationAllowed = fanMutationAllowed();
  state.normalCoolingSupported = true;
  state.normalCoolingConfigured = coffeeroast::validNormalCoolingFan(confirmedNormalCoolingFan);
  state.normalCoolingRequestedCentipercent = confirmedNormalCoolingFan.centipercent;
  const float coolingReferenceMass = std::max<std::uint16_t>(storedCalibration.fan.anchorBeanMassG, 1U);
  const float coolingMassDemand = coffeeroast::normalCoolingFanPercent(confirmedNormalCoolingFan) *
      static_cast<float>(selectedBatchMassG) / coolingReferenceMass;
  state.normalCoolingEffectiveCentipercent = state.normalCoolingConfigured
      ? static_cast<std::uint16_t>(std::lround(std::min(
          std::max(10.0F, std::min(100.0F, coolingMassDemand)),
          coffeeroast::fanLimitPercent(confirmedFanLimit)) * 100.0F)) : 0U;
  state.normalCoolingReferenceMassG = storedCalibration.fan.anchorBeanMassG;
  state.normalCoolingBatchMassG = selectedBatchMassG;
  state.normalCoolingRevision = confirmedNormalCoolingFan.revision;
  state.normalCoolingPending = normalCoolingFanPersistencePending;
  state.normalCoolingFailed = normalCoolingFanPersistenceFailed;
  state.normalCoolingRecordInvalid = normalCoolingFanRecordInvalid;
  state.normalCoolingMutationAllowed = fanMutationAllowed() && !normalCoolingFanRecordInvalid &&
      coffeeroast::validFanLimit(confirmedFanLimit) && confirmedFanLimit.centipercent >= 1000U;
  const auto output = controller.snapshot();
  float requested = output.fanRequestedPercent;
  float demand = output.fanDemandPercent;
  float factor = output.recipeFanFactor;
  const char* source = "idle";
  if (output.state == coffeeroast::RoastState::Fault || output.state == coffeeroast::RoastState::Interrupted) source = "protection";
  else if (otaActive || otaRebootPending) {
    source = "protection"; requested = configuredFanCeilingPercent(); demand = requested; factor = 0.F;
  } else if (calibrationOwnsOutputs()) {
    source = fanPreviewActive ? "preview" : "diagnostic";
    requested = calibrationControl.fanDemandPercent;
    demand = coffeeroast::clampFanOutput(requested, configuredFanCeilingPercent()); factor = 0.F;
    if (calibrationRunner.error() != coffeeroast::CalibrationError::None) source = "protection";
  } else if (output.state == coffeeroast::RoastState::Cooling) source = "cooling";
  else if (output.state == coffeeroast::RoastState::Preheat || output.state == coffeeroast::RoastState::Roasting || output.state == coffeeroast::RoastState::Paused)
    source = profileCalibrationSessionActive ? "pid-calibration" : "profile";
  requested = std::isfinite(requested) ? clampPercent(requested) : 0.F;
  networkApi.updateFanLimit(state, requested, demand, factor, source);
}

bool queueFanLimitPersistence(std::uint16_t limitCentipercent, std::uint32_t expectedRevision) {
  if (!fanMutationAllowed() || fanLimitPersistencePending ||
      calibrationPersistenceRequestQueue == nullptr || calibrationPersistenceTaskHandle == nullptr ||
      expectedRevision != confirmedFanLimit.revision || expectedRevision == 0xFFFFFFFFU ||
      limitCentipercent < 500U || limitCentipercent > 10000U ||
      static_cast<float>(limitCentipercent) / 100.F < storedCalibration.fan.minimumFanPercent) return false;
  CalibrationPersistenceRequest request{};
  request.fanLimitOnly = true;
  request.fanLimit = {limitCentipercent, expectedRevision + 1U};
  request.previousFanLimit = confirmedFanLimit;
  if (xQueueSend(calibrationPersistenceRequestQueue, &request, 0U) != pdTRUE) return false;
  calibrationPersistencePending = true;
  fanLimitPersistencePending = true;
  fanLimitPersistenceFailed = false;
  return true;
}

bool lockPreferences() {
  return preferencesMutex != nullptr &&
         xSemaphoreTake(preferencesMutex, pdMS_TO_TICKS(1'000U)) == pdTRUE;
}

void unlockPreferences() {
  if (preferencesMutex != nullptr) xSemaphoreGive(preferencesMutex);
}

bool restoreOrCreateAutoEnrollSecret() {
  autoEnrollSecret.fill(0U);
  if (!recipeStorageReady || !lockPreferences()) return false;
  std::array<std::uint8_t, coffeeroast::kAutoEnrollSecretRecordSize> record{};
  const bool recordPresent = preferences.isKey(kAutoEnrollSecretPreferenceKey);
  bool valid = recordPresent &&
      preferences.getBytesLength(kAutoEnrollSecretPreferenceKey) == record.size() &&
      preferences.getBytes(kAutoEnrollSecretPreferenceKey, record.data(), record.size()) == record.size() &&
      coffeeroast::decodeAutoEnrollSecretRecord(record.data(), record.size(), autoEnrollSecret);
  if (!recordPresent) {
    bootloader_random_enable();
    esp_fill_random(autoEnrollSecret.data(), autoEnrollSecret.size());
    bootloader_random_disable();
    valid = coffeeroast::encodeAutoEnrollSecretRecord(autoEnrollSecret, record) &&
        preferences.putBytes(kAutoEnrollSecretPreferenceKey, record.data(), record.size()) == record.size();
    std::array<std::uint8_t, coffeeroast::kAutoEnrollSecretRecordSize> verification{};
    coffeeroast::AutoEnrollSecret decoded{};
    valid = valid && preferences.getBytesLength(kAutoEnrollSecretPreferenceKey) == verification.size() &&
        preferences.getBytes(kAutoEnrollSecretPreferenceKey, verification.data(), verification.size()) ==
            verification.size() &&
        std::memcmp(record.data(), verification.data(), record.size()) == 0 &&
        coffeeroast::decodeAutoEnrollSecretRecord(verification.data(), verification.size(), decoded) &&
        decoded == autoEnrollSecret;
    securelyClearBytes(decoded);
    securelyClearBytes(verification);
  }
  securelyClearBytes(record);
  unlockPreferences();
  if (!valid) securelyClearBytes(autoEnrollSecret);
  return valid;
}

bool deriveAutoEnrollToken(const char* clientId, std::array<char, 65>& token) {
  token.fill('\0');
  if (!autoEnrollmentReady || clientId == nullptr ||
      !coffeeroast::validControlIdentifier(clientId, coffeeroast::kControlClientIdCapacity)) {
    return false;
  }
  constexpr char kDomain[] = "full-access:v1:";
  const std::size_t clientLength = strnlen(clientId, coffeeroast::kControlClientIdCapacity);
  std::array<unsigned char, sizeof(kDomain) - 1U + coffeeroast::kControlClientIdCapacity - 1U> input{};
  std::memcpy(input.data(), kDomain, sizeof(kDomain) - 1U);
  std::memcpy(input.data() + sizeof(kDomain) - 1U, clientId, clientLength);
  std::array<unsigned char, 32> digest{};
  const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  const bool derived = info != nullptr &&
      mbedtls_md_hmac(info, autoEnrollSecret.data(), autoEnrollSecret.size(), input.data(),
                      sizeof(kDomain) - 1U + clientLength, digest.data()) == 0;
  static constexpr char kHex[] = "0123456789abcdef";
  if (derived) {
    for (std::size_t index = 0U; index < digest.size(); ++index) {
      token[index * 2U] = kHex[digest[index] >> 4U];
      token[index * 2U + 1U] = kHex[digest[index] & 0x0FU];
    }
  }
  securelyClearBytes(digest);
  securelyClearBytes(input);
  return derived;
}

bool handleAutoEnrollIssue(const char* clientId, std::array<char, 65>& issuedToken) {
  return deriveAutoEnrollToken(clientId, issuedToken);
}

bool handleAutoEnrollAuthenticate(const char* clientId, const char* token) {
  if (token == nullptr || strnlen(token, 65U) != 64U) return false;
  std::array<char, 65> expected{};
  const bool derived = deriveAutoEnrollToken(clientId, expected);
  const bool authenticated = derived && coffeeroast::constantTimeEqual(
      reinterpret_cast<const std::uint8_t*>(expected.data()),
      reinterpret_cast<const std::uint8_t*>(token), 64U);
  volatile char* expectedBytes = expected.data();
  for (std::size_t index = 0U; index < expected.size(); ++index) expectedBytes[index] = '\0';
  return authenticated;
}

std::uint32_t autoStopCrc32(const AutoStopRecord& record) {
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(&record);
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < offsetof(AutoStopRecord, crc32); ++index) {
    crc ^= bytes[index];
    for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

std::uint32_t legacyAutoStopCrc32(const LegacyAutoStopRecord& record) {
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(&record);
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0U; index < offsetof(LegacyAutoStopRecord, crc32); ++index) {
    crc ^= bytes[index];
    for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
      crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
  }
  return ~crc;
}

bool validCalibrationRecord(const CalibrationPersistenceRecord& record) {
  return coffeeroast::validPersistentBatchFanCalibration(record);
}

bool loadControllerRecipeWithMachineCalibration(
    const coffeeroast::Recipe& recipe,
    const CalibrationPersistenceRecord& calibration,
    coffeeroast::PidConfig* appliedPid = nullptr) {
  // Recipe is about 2.4 KiB. Keeping this scratch object in static storage is
  // intentional: setup() already restores another Recipe on Arduino's 8 KiB
  // loopTask stack, and a second automatic copy trips the ESP32-S3 stack
  // canary before Wi-Fi initialization.
  static coffeeroast::Recipe effective{};
  effective = recipe;
  effective.pid = coffeeroast::machinePidOrDefault(calibration);
  activeControllerPid = effective.pid;
  if (appliedPid != nullptr) *appliedPid = effective.pid;
  return controller.loadRecipe(effective) == coffeeroast::RecipeError::None;
}

bool encodeCalibrationRecord(const CalibrationPersistenceRecord& record,
                             CalibrationStorageBlob& blob) {
  return coffeeroast::encodePersistentBatchFanCalibration(record, blob);
}

bool decodeCalibrationRecord(const CalibrationStorageBlob& blob,
                             CalibrationPersistenceRecord& record) {
  return coffeeroast::decodePersistentBatchFanCalibration(
      blob.data(), blob.size(), record);
}

bool readCalibrationPreference(const char* key,
                               CalibrationPersistenceRecord& record) {
  if (key == nullptr || !preferences.isKey(key)) return false;
  const std::size_t storedSize = preferences.getBytesLength(key);
  if (storedSize != coffeeroast::kPersistentBatchFanCalibrationRecordSize &&
      storedSize != 76U) return false;
  CalibrationStorageBlob blob{};
  return preferences.getBytes(key, blob.data(), storedSize) == storedSize &&
      coffeeroast::decodePersistentBatchFanCalibration(blob.data(), storedSize, record);
}

bool restoreCalibrationRecord() {
  storedCalibration = {};
  calibrationPersistentState = {};
  calibrationPersistentState.version = 1U;
  if (!recipeStorageReady) return false;

  CalibrationPersistenceRecord current{};
  if (preferences.isKey(kCalibrationPreferenceKey)) {
    if (!readCalibrationPreference(kCalibrationPreferenceKey, current)) return false;
    calibrationPersistentState.current = current;
    calibrationPersistentState.currentValid = true;
    storedCalibration = current;
  }
  CalibrationPersistenceRecord previous{};
  if (readCalibrationPreference(kCalibrationPreviousPreferenceKey, previous)) {
    calibrationPersistentState.previous = previous;
    calibrationPersistentState.previousValid = true;
  }
  const std::uint32_t restoredVersion =
      preferences.getUInt(kCalibrationVersionPreferenceKey, 1U);
  calibrationPersistentState.version = restoredVersion == 0U ? 1U : restoredVersion;
  const std::uint8_t storedFanMode = preferences.getUChar(
      kFanControlModePreferenceKey,
      static_cast<std::uint8_t>(kDefaultFanControlMode));
  const auto restoredFanMode = static_cast<coffeeroast::FanControlMode>(storedFanMode);
  if (!validFanControlMode(restoredFanMode)) return false;
  calibrationPersistentState.fanControlMode = restoredFanMode;
  return true;
}

bool validAutoStopRecord(const AutoStopRecord& record) {
  if (record.magic != kAutoStopMagic || record.schema != kAutoStopSchema ||
      record.count > record.entries.size() || record.crc32 != autoStopCrc32(record)) return false;
  for (std::size_t index = 0U; index < record.count; ++index) {
    const auto& entry = record.entries[index];
    const bool modeValid =
        (entry.mode == AutoStopMode::Time && entry.elapsedMs >= 1'000U &&
         entry.temperatureMilliC == 0) ||
        (entry.mode == AutoStopMode::Temperature && entry.elapsedMs == 0U &&
         entry.temperatureMilliC >= 40'000 && entry.temperatureMilliC <= 250'000);
    if (!coffeeroast::validControlIdentifier(entry.recipeId.data(), kRecipeIdCapacity) ||
        !modeValid || entry.reserved != std::array<std::uint8_t, 3>{}) return false;
    for (std::size_t other = index + 1U; other < record.count; ++other) {
      if (std::strcmp(entry.recipeId.data(), record.entries[other].recipeId.data()) == 0) return false;
    }
  }
  return true;
}

bool restoreAutoStops() {
  autoStopRecord = {};
  if (!recipeStorageReady || !preferences.isKey(kAutoStopPreferenceKey)) {
    autoStopRecord.crc32 = autoStopCrc32(autoStopRecord);
    return true;
  }
  const std::size_t storedSize = preferences.getBytesLength(kAutoStopPreferenceKey);
  if (storedSize == sizeof(autoStopRecord) &&
      preferences.getBytes(kAutoStopPreferenceKey, &autoStopRecord,
                           sizeof(autoStopRecord)) == sizeof(autoStopRecord) &&
      validAutoStopRecord(autoStopRecord)) {
    return true;
  }
  if (storedSize == sizeof(LegacyAutoStopRecord)) {
    LegacyAutoStopRecord legacy{};
    bool valid = preferences.getBytes(kAutoStopPreferenceKey, &legacy, sizeof(legacy)) == sizeof(legacy) &&
                 legacy.magic == kAutoStopMagic && legacy.schema == kLegacyAutoStopSchema &&
                 legacy.count <= legacy.entries.size() && legacy.crc32 == legacyAutoStopCrc32(legacy);
    for (std::size_t index = 0U; valid && index < legacy.count; ++index) {
      valid = coffeeroast::validControlIdentifier(legacy.entries[index].recipeId.data(),
                                                   kRecipeIdCapacity) &&
              legacy.entries[index].elapsedMs >= 1'000U;
    }
    if (valid) {
      autoStopRecord.count = legacy.count;
      for (std::size_t index = 0U; index < legacy.count; ++index) {
        std::strncpy(autoStopRecord.entries[index].recipeId.data(),
                     legacy.entries[index].recipeId.data(),
                     autoStopRecord.entries[index].recipeId.size() - 1U);
        autoStopRecord.entries[index].mode = AutoStopMode::Time;
        autoStopRecord.entries[index].elapsedMs = legacy.entries[index].elapsedMs;
      }
      autoStopRecord.crc32 = autoStopCrc32(autoStopRecord);
      return preferences.putBytes(kAutoStopPreferenceKey, &autoStopRecord,
                                  sizeof(autoStopRecord)) == sizeof(autoStopRecord);
    }
  }
  autoStopRecord = {};
  autoStopRecord.crc32 = autoStopCrc32(autoStopRecord);
  return false;
}

bool persistAutoStopsLocked() {
  autoStopRecord.magic = kAutoStopMagic;
  autoStopRecord.schema = kAutoStopSchema;
  autoStopRecord.crc32 = autoStopCrc32(autoStopRecord);
  if (!lockPreferences()) return false;
  const bool stored = preferences.putBytes(kAutoStopPreferenceKey, &autoStopRecord,
                                           sizeof(autoStopRecord)) == sizeof(autoStopRecord);
  unlockPreferences();
  return stored;
}

AutoStopConfig configuredAutoStop(const char* recipeId) {
  AutoStopConfig configured{};
  if (recipeId == nullptr || autoStopMutex == nullptr ||
      xSemaphoreTake(autoStopMutex, 0U) != pdTRUE) return configured;
  for (std::size_t index = 0U; index < autoStopRecord.count; ++index) {
    const auto& entry = autoStopRecord.entries[index];
    if (std::strcmp(entry.recipeId.data(), recipeId) == 0) {
      configured.enabled = true;
      configured.mode = entry.mode;
      configured.elapsedMs = entry.elapsedMs;
      configured.temperatureC = static_cast<float>(entry.temperatureMilliC) / 1000.0F;
      break;
    }
  }
  xSemaphoreGive(autoStopMutex);
  return configured;
}

bool handleAutoStop(AutoStopAction action, const char* recipeId,
                    const AutoStopConfig& requested, AutoStopConfig& effective) {
  effective = {};
  StoredRecipeSummary summary{};
  if (recipeId == nullptr || autoStopMutex == nullptr || !recipeStore.summary(recipeId, summary) ||
      xSemaphoreTake(autoStopMutex, pdMS_TO_TICKS(1'000U)) != pdTRUE) return false;
  std::size_t found = autoStopRecord.count;
  for (std::size_t index = 0U; index < autoStopRecord.count; ++index) {
    if (std::strcmp(autoStopRecord.entries[index].recipeId.data(), recipeId) == 0) {
      found = index;
      break;
    }
  }
  bool ok = true;
  const std::size_t originalFound = found;
  const std::uint16_t originalCount = autoStopRecord.count;
  const AutoStopEntry originalEntry = found < autoStopRecord.count
                                          ? autoStopRecord.entries[found]
                                          : AutoStopEntry{};
  if (action == AutoStopAction::Write) {
    const bool validTime = requested.mode == AutoStopMode::Time &&
                           requested.elapsedMs >= 1'000U &&
                           requested.elapsedMs < summary.durationMs;
    const bool validTemperature = requested.mode == AutoStopMode::Temperature &&
                                  std::isfinite(requested.temperatureC) &&
                                  requested.temperatureC >= 40.0F &&
                                  requested.temperatureC <= 250.0F;
    if (requested.enabled && !validTime && !validTemperature) {
      ok = false;
    } else if (requested.enabled) {
      if (found == autoStopRecord.count) {
        if (autoStopRecord.count >= autoStopRecord.entries.size()) {
          ok = false;
        } else {
          found = autoStopRecord.count++;
          autoStopRecord.entries[found] = {};
          std::strncpy(autoStopRecord.entries[found].recipeId.data(), recipeId,
                       autoStopRecord.entries[found].recipeId.size() - 1U);
        }
      }
      if (ok) {
        auto& entry = autoStopRecord.entries[found];
        entry.mode = requested.mode;
        entry.elapsedMs = validTime ? requested.elapsedMs : 0U;
        entry.temperatureMilliC = validTemperature
            ? static_cast<std::int32_t>(std::lround(requested.temperatureC * 1000.0F)) : 0;
      }
    } else if (found < autoStopRecord.count) {
      for (std::size_t index = found + 1U; index < autoStopRecord.count; ++index) {
        autoStopRecord.entries[index - 1U] = autoStopRecord.entries[index];
      }
      autoStopRecord.entries[--autoStopRecord.count] = {};
      found = autoStopRecord.count;
    }
    if (ok && !persistAutoStopsLocked()) {
      if (originalFound < originalCount) {
        if (autoStopRecord.count < originalCount) {
          for (std::size_t index = autoStopRecord.count; index > originalFound; --index) {
            autoStopRecord.entries[index] = autoStopRecord.entries[index - 1U];
          }
        }
        autoStopRecord.entries[originalFound] = originalEntry;
      } else if (autoStopRecord.count > originalCount) {
        autoStopRecord.entries[originalCount] = {};
      }
      autoStopRecord.count = originalCount;
      autoStopRecord.crc32 = autoStopCrc32(autoStopRecord);
      ok = false;
    }
  }
  if (ok) {
    for (std::size_t index = 0U; index < autoStopRecord.count; ++index) {
      if (std::strcmp(autoStopRecord.entries[index].recipeId.data(), recipeId) == 0) {
        effective.enabled = true;
        effective.mode = autoStopRecord.entries[index].mode;
        effective.elapsedMs = autoStopRecord.entries[index].elapsedMs;
        effective.temperatureC = static_cast<float>(
            autoStopRecord.entries[index].temperatureMilliC) / 1000.0F;
        break;
      }
    }
  }
  xSemaphoreGive(autoStopMutex);
  return ok;
}

bool removePreferenceKey(const char* key) {
  if (!recipeStorageReady || key == nullptr || !lockPreferences()) return false;
  const bool removed = !preferences.isKey(key) || preferences.remove(key);
  unlockPreferences();
  return removed;
}

bool persistActiveRunContextStorage(const coffeeroast::ActiveRunContext& context) {
  if (!recipeStorageReady || !lockPreferences()) return false;
  std::array<std::uint8_t, coffeeroast::kActiveRunRecordSize> record{};
  bool success = coffeeroast::encodeActiveRunRecord(context, record) &&
      preferences.putBytes(kRunContextPreferenceKey, record.data(), record.size()) == record.size();
  std::array<std::uint8_t, coffeeroast::kActiveRunRecordSize> verification{};
  coffeeroast::ActiveRunContext decoded{};
  success = success && preferences.getBytesLength(kRunContextPreferenceKey) == record.size() &&
         preferences.getBytes(kRunContextPreferenceKey, verification.data(), verification.size()) ==
             verification.size() &&
         std::memcmp(record.data(), verification.data(), record.size()) == 0 &&
         coffeeroast::decodeActiveRunRecord(verification.data(), verification.size(), decoded) &&
         decoded.runId == context.runId && decoded.recipeRevision == context.recipeRevision &&
         decoded.startDeviceTimeMs == context.startDeviceTimeMs;
  unlockPreferences();
  return success;
}

bool restoreActiveRunContext(coffeeroast::ActiveRunContext& context) {
  context = {};
  if (!recipeStorageReady ||
      preferences.getBytesLength(kRunContextPreferenceKey) != coffeeroast::kActiveRunRecordSize) {
    return false;
  }
  std::array<std::uint8_t, coffeeroast::kActiveRunRecordSize> record{};
  return preferences.getBytes(kRunContextPreferenceKey, record.data(), record.size()) == record.size() &&
         coffeeroast::decodeActiveRunRecord(record.data(), record.size(), context);
}

bool clearActiveRunContextStorage() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  const bool contextCleared = !preferences.isKey(kRunContextPreferenceKey) ||
                              preferences.remove(kRunContextPreferenceKey);
  const bool legacyCleared = !preferences.isKey(kLegacyRunActivePreferenceKey) ||
                             preferences.remove(kLegacyRunActivePreferenceKey);
  unlockPreferences();
  return contextCleared && legacyCleared;
}

void clearActiveRunContextState() {
  activeRunContext = {};
  activeRunContextValid = false;
  runFinishQueued = false;
  activeRunClearPending = false;
  interruptedRecoveryPersistencePending = false;
  pendingInterruptedRecoveryRequestId = 0U;
  nextInterruptedRecoveryAttemptMs = 0U;
  pendingRunEndReason = coffeeroast::RoastLogEndReason::None;
  pendingSafetyEvent = false;
  controlEndQueuedForRun = false;
  controlEndPending = false;
  pendingControlEndDeviceTimeMs = 0U;
  pendingControlEndSnapshot = {};
  pendingControlEndSensors = {};
  pendingControlEndFanAppliedPercent = 0.0F;
  pendingControlEndReason = coffeeroast::RoastLogEndReason::None;
}

bool createActiveRunContext(std::uint32_t nowMs, coffeeroast::ActiveRunContext& context) {
  context = {};
  if (!recipeStorageReady || !controller.hasRecipe()) return false;
  esp_fill_random(&context.runId, sizeof(context.runId));
  if (context.runId == 0U) context.runId = 1U;
  context.recipeRevision = controller.recipeRevision();
  context.startDeviceTimeMs = nowMs;
  return true;
}

std::uint32_t allocateRunPersistenceRequestId() {
  nextRunPersistenceRequestId = (nextRunPersistenceRequestId + 1U) & 0x7FFFFFFFU;
  if (nextRunPersistenceRequestId == 0U) nextRunPersistenceRequestId = 1U;
  return nextRunPersistenceRequestId;
}

bool requestActiveRunClear() {
  if (runClearPersistencePending || runPersistenceRequestQueue == nullptr ||
      runPersistenceTaskHandle == nullptr) return runClearPersistencePending;
  RunPersistenceRequest request{};
  request.action = RunPersistenceAction::Clear;
  request.requestId = allocateRunPersistenceRequestId();
  if (xQueueSend(runPersistenceRequestQueue, &request, 0U) != pdTRUE) return false;
  runClearPersistencePending = true;
  pendingRunClearRequestId = request.requestId;
  return true;
}

bool requestInterruptedRunRecovery(std::uint32_t nowMs) {
  if (!activeRunContextValid || !interruptedRunRecovery ||
      interruptedRecoveryPersistencePending || runStartPersistencePending ||
      runClearPersistencePending || runPersistenceRequestQueue == nullptr ||
      runPersistenceTaskHandle == nullptr) {
    return false;
  }
  RunPersistenceRequest request{};
  request.action = RunPersistenceAction::RecoverInterrupted;
  request.context = activeRunContext;
  request.snapshot = controller.snapshot();
  request.requestId = allocateRunPersistenceRequestId();
  if (xQueueSend(runPersistenceRequestQueue, &request, 0U) != pdTRUE) {
    nextInterruptedRecoveryAttemptMs = nowMs + 5'000U;
    return false;
  }
  interruptedRecoveryPersistencePending = true;
  pendingInterruptedRecoveryRequestId = request.requestId;
  return true;
}

void runPersistenceTaskEntry(void*) {
  for (;;) {
    RunPersistenceRequest request{};
    if (xQueueReceive(runPersistenceRequestQueue, &request, portMAX_DELAY) != pdTRUE) continue;
    RunPersistenceResult result{};
    result.action = request.action;
    result.context = request.context;
    result.requestId = request.requestId;
    switch (request.action) {
      case RunPersistenceAction::PersistStart:
        result.success = persistActiveRunContextStorage(request.context);
        break;
      case RunPersistenceAction::Clear:
        result.success = clearActiveRunContextStorage();
        break;
      case RunPersistenceAction::RecoverInterrupted:
        result.success = roastLogStore.retryInterruptedRecovery(
            request.context, request.snapshot, kFirmwareVersion);
        break;
    }
    if (xQueueSend(runPersistenceResultQueue, &result,
                   pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) != pdTRUE) {
      latchWorkerDeliveryFailure(kRunWorkerFailure);
    }
  }
}

bool isActiveRunState(coffeeroast::RoastState state) {
  return state == coffeeroast::RoastState::Preheat || state == coffeeroast::RoastState::Roasting ||
         state == coffeeroast::RoastState::Paused;
}

bool recipeMutationBusy() {
  portENTER_CRITICAL(&recipeMutationGateMux);
  const bool busy = recipeMutationInProgress;
  portEXIT_CRITICAL(&recipeMutationGateMux);
  return busy;
}

void setRecipeMutationBusy(bool busy) {
  portENTER_CRITICAL(&recipeMutationGateMux);
  recipeMutationInProgress = busy;
  portEXIT_CRITICAL(&recipeMutationGateMux);
}

std::uint32_t allocateRecipeRequestId() {
  portENTER_CRITICAL(&recipeRequestIdMux);
  nextRecipeRequestId = (nextRecipeRequestId + 1U) & 0x7FFFFFFFU;
  if (nextRecipeRequestId == 0U) nextRecipeRequestId = 1U;
  const std::uint32_t allocated = nextRecipeRequestId;
  portEXIT_CRITICAL(&recipeRequestIdMux);
  return allocated;
}

bool persistRecipe(const coffeeroast::Recipe& recipe) {
  if (!recipeStorageReady || !lockPreferences()) return false;
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> record{};
  std::size_t recordSize = 0U;
  bool success = coffeeroast::encodeRecipeRecord(recipe, record, recordSize) &&
      preferences.putBytes(kRecipePreferenceKey, record.data(), recordSize) == recordSize;
  std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> verification{};
  success = success && preferences.getBytesLength(kRecipePreferenceKey) == recordSize &&
      preferences.getBytes(kRecipePreferenceKey, verification.data(), verification.size()) == recordSize &&
      std::memcmp(record.data(), verification.data(), recordSize) == 0;
  unlockPreferences();
  return success;
}

// Boot-only scratch: setup is the sole caller, before runtime workers start.
static std::array<std::uint8_t, coffeeroast::kRecipeRecordCapacity> bootRecipeRecord{};
static coffeeroast::Recipe bootRestoredRecipe{};
void restorePersistedRecipe() {
  if (!recipeStorageReady) {
    return;
  }
  const std::size_t recordSize = preferences.getBytesLength(kRecipePreferenceKey);
  if (recordSize == 0U || recordSize > coffeeroast::kRecipeRecordCapacity) {
    return;
  }
  auto& record = bootRecipeRecord;
  auto& restored = bootRestoredRecipe;
  record.fill(0U);
  restored = {};
  if (preferences.getBytes(kRecipePreferenceKey, record.data(), record.size()) != recordSize) {
    return;
  }
  if (coffeeroast::decodeRecipeRecord(record.data(), recordSize, restored) &&
      loadControllerRecipeWithMachineCalibration(restored, storedCalibration)) {
    activeRecipe = restored;
    recipeLoaded = true;
  }
}

bool installBuiltInRecipeLibrary() {
  builtInRecipeSummaries.fill({});
  const std::size_t storedCount = recipeStore.list(builtInRecipeSummaries);
  for (const auto& descriptor : kBuiltInRecipes) {
    bool current = false;
    for (std::size_t index = 0U; index < storedCount; ++index) {
      if (std::strcmp(builtInRecipeSummaries[index].id.data(), descriptor.id) == 0 &&
          builtInRecipeSummaries[index].revision == descriptor.revision) {
        current = true;
        break;
      }
    }
    if (current) continue;
    builtInRecipeScratch = {};
    if (!coffeeroast::decodeRecipeRecord(descriptor.record, descriptor.recordSize,
                                         builtInRecipeScratch) ||
        recipeStore.upsert(descriptor.id, builtInRecipeScratch) != RecipeStoreResult::Ok) {
      builtInRecipeScratch = {};
      return false;
    }
  }
  builtInRecipeScratch = {};
  return true;
}

bool isBuiltInRecipeId(const char* id) {
  if (id == nullptr) return false;
  for (const auto& descriptor : kBuiltInRecipes) {
    if (std::strcmp(id, descriptor.id) == 0) return true;
  }
  return false;
}

void initializeRecipeLibrary() {
  activeRecipeId.fill('\0');
  if (!recipeStore.begin()) return;
  builtInRecipeLibraryReady = installBuiltInRecipeLibrary();
  if (!recipeLoaded) return;
  if (recipeStore.findMatching(activeRecipe, activeRecipeId) == RecipeStoreResult::Ok) return;
  for (std::uint8_t attempt = 0U; attempt < kMaximumStoredRecipes; ++attempt) {
    std::array<char, kRecipeIdCapacity> candidateId{};
    std::snprintf(candidateId.data(), candidateId.size(), "legacy-%lu-%u",
                  static_cast<unsigned long>(activeRecipe.revision),
                  static_cast<unsigned int>(attempt + 1U));
    coffeeroast::Recipe existing{};
    if (recipeStore.get(candidateId.data(), existing) != RecipeStoreResult::NotFound) continue;
    if (recipeStore.upsert(candidateId.data(), activeRecipe) == RecipeStoreResult::Ok) {
      activeRecipeId = candidateId;
    }
    return;
  }
}

void recipeInitializationTaskEntry(void*) {
  initializeRecipeLibrary();
  if (recipeInitializationDone != nullptr) xSemaphoreGive(recipeInitializationDone);
  vTaskDelete(nullptr);
}

bool initializeRecipeLibraryOnWorker() {
  recipeInitializationDone = xSemaphoreCreateBinary();
  if (recipeInitializationDone == nullptr) return false;
  const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
  if (xTaskCreatePinnedToCore(recipeInitializationTaskEntry,
                              "coffeeroast-recipe-init", 16384U, nullptr, 1U,
                              &recipeInitializationTaskHandle,
                              storageCore) != pdPASS) {
    vSemaphoreDelete(recipeInitializationDone);
    recipeInitializationDone = nullptr;
    recipeInitializationTaskHandle = nullptr;
    return false;
  }
  while (xSemaphoreTake(recipeInitializationDone, pdMS_TO_TICKS(100U)) != pdTRUE) {
    feedPendingOtaSetupWatchdog(991U);
  }
  vSemaphoreDelete(recipeInitializationDone);
  recipeInitializationDone = nullptr;
  recipeInitializationTaskHandle = nullptr;
  return true;
}

template <std::size_t Size>
void securelyClear(std::array<char, Size>& value) {
  volatile char* cursor = value.data();
  for (std::size_t index = 0U; index < value.size(); ++index) {
    cursor[index] = '\0';
  }
}

bool restartWifiStationDriver();

void recoveryNetworkTaskEntry(void*) {
  for (;;) {
    RecoveryNetworkCommand command{};
    if (xQueueReceive(recoveryNetworkCommandQueue, &command, portMAX_DELAY) != pdTRUE) continue;
    RecoveryNetworkResult result{};
    result.action = command.action;
    result.recoveryTransition = command.recoveryTransition;
    const bool changesNetworkInterfaces = command.action != RecoveryNetworkAction::SetAutoReconnect &&
        command.action != RecoveryNetworkAction::ProbeConnectivity;
    const bool networkServicesSuspended = !changesNetworkInterfaces ||
        networkApi.suspendForNetworkReconfiguration();
    if (networkServicesSuspended) switch (command.action) {
      case RecoveryNetworkAction::StartAp: {
        const IPAddress apAddress(192U, 168U, 4U, 1U);
        const IPAddress apMask(255U, 255U, 255U, 0U);
        // Arduino-ESP32 already creates its SoftAP as 192.168.4.1/24 with a
        // working DHCP server. Leave both address and DHCP lifecycle entirely
        // to the core: forcing either one from the application has produced a
        // server marked STARTED that silently drops every DHCPDISCOVER on the
        // target ESP32-S3/Core 3.3.10. It also leaves the local TCP listener
        // unreachable, even though ICMP to the AP still works.
        bool modeReady = true;
        if (!command.keepStation && WiFi.getMode() != WIFI_MODE_NULL) {
          // The unconfigured fallback starts after the STA netif has already
          // existed. Reusing that half-initialized driver state yields an AP
          // that associates clients but cannot pass DHCP/TCP. Give IDF a
          // bounded, clean driver transition before creating an AP-only netif.
          modeReady = WiFi.mode(WIFI_OFF);
          vTaskDelay(pdMS_TO_TICKS(250U));
        }
        // softAP() must own the AP-enable transition. Calling WiFi.mode(AP)
        // first starts DHCP against the old/default AP configuration and then
        // changes the live Wi-Fi config; the target associates clients but
        // emits neither DHCPOFFER nor usable TCP traffic in that state.
        // The automatic first-boot AP is intentionally open: this target drops
        // WPA group-key broadcast replies, including DHCPOFFER. Configuration
        // mutations remain protected by the separately validated recovery code;
        // manually requested recovery APs retain their random WPA credential.
        result.success = modeReady &&
            WiFi.softAP(command.apSsid.data(),
                        command.openAp ? nullptr : command.accessCode.data(),
                        1, false, kRecoveryApMaximumClients) &&
            WiFi.setSleep(false) &&
            WiFi.softAPIP() == apAddress &&
            WiFi.softAPSubnetMask() == apMask;
        if (!result.success) {
          (void)WiFi.softAPdisconnect(true);
          (void)WiFi.mode(WIFI_STA);
        }
        result.accessCode = command.accessCode;
        break;
      }
      case RecoveryNetworkAction::StopAp:
        (void)WiFi.softAPdisconnect(true);
        result.success = WiFi.mode(WIFI_STA);
        break;
      case RecoveryNetworkAction::BeginCandidate: {
        // A normal station retest is only admitted while no recovery AP is
        // active. Tearing down an absent SoftAP here races the IDF mode
        // transition and can crash inside wifi_softap_start.
        if (command.recoveryTransition) {
          const wifi_mode_t currentMode = WiFi.getMode();
          bool stationReady = false;
          if (currentMode == WIFI_MODE_AP ||
              (currentMode == WIFI_MODE_APSTA && WiFi.status() != WL_CONNECTED)) {
            // AP-only and disconnected AP+STA have no live station session to
            // disconnect. Disconnecting here tears down the station netif while
            // it is being introduced/reused and can prevent association or DHCP.
            stationReady = WiFi.mode(WIFI_AP_STA) &&
                WiFi.getMode() == WIFI_MODE_APSTA;
          } else {
            (void)WiFi.disconnect(false, false);
            const TickType_t disconnectStarted = xTaskGetTickCount();
            const TickType_t disconnectTimeout = pdMS_TO_TICKS(2'000U);
            while (WiFi.status() == WL_CONNECTED &&
                   xTaskGetTickCount() - disconnectStarted < disconnectTimeout) {
              vTaskDelay(pdMS_TO_TICKS(10U));
            }
            stationReady = WiFi.status() != WL_CONNECTED &&
                WiFi.mode(WIFI_AP_STA) && WiFi.getMode() == WIFI_MODE_APSTA;
          }
          result.success = stationReady && WiFi.setSleep(false);
        } else {
          // Application Preferences are authoritative. Do not let the Arduino/IDF
          // driver retain an independent auto-connect profile across resets.
          result.success = restartWifiStationDriver();
        }
        if (result.success) {
          WiFi.setHostname(command.hostname.data());
          WiFi.setAutoReconnect(false);
          result.success = (command.credentials.passphrase[0] == '\0'
              ? WiFi.begin(command.credentials.ssid.data())
              : WiFi.begin(command.credentials.ssid.data(),
                           command.credentials.passphrase.data())) != WL_CONNECT_FAILED;
        }
        break;
      }
      case RecoveryNetworkAction::ConnectSaved:
        result.success = command.keepStation
            ? WiFi.mode(WIFI_AP_STA) && WiFi.setSleep(false)
            : restartWifiStationDriver();
        if (result.success) {
          WiFi.setHostname(command.hostname.data());
          WiFi.setAutoReconnect(command.autoReconnect);
          result.success = (command.credentials.passphrase[0] == '\0'
              ? WiFi.begin(command.credentials.ssid.data())
              : WiFi.begin(command.credentials.ssid.data(),
                           command.credentials.passphrase.data())) != WL_CONNECT_FAILED;
        }
        break;
      case RecoveryNetworkAction::Disconnect:
        result.success = WiFi.disconnect(true, command.eraseDriverConfig);
        break;
      case RecoveryNetworkAction::StartScan: {
        result.success = WiFi.mode(command.keepStation ? WIFI_AP_STA : WIFI_STA);
        const int count = result.success ? WiFi.scanNetworks(false, true) : WIFI_SCAN_FAILED;
        if (count >= 0) {
          result.success = true;
          result.scanCount = std::min<std::size_t>(static_cast<std::size_t>(count),
                                                   result.scanEntries.size());
          for (std::size_t index = 0U; index < result.scanCount; ++index) {
            const String ssid = WiFi.SSID(static_cast<int>(index));
            std::strncpy(result.scanEntries[index].ssid.data(), ssid.c_str(),
                         result.scanEntries[index].ssid.size() - 1U);
            result.scanEntries[index].rssiDbm = WiFi.RSSI(static_cast<int>(index));
            result.scanEntries[index].encrypted =
                WiFi.encryptionType(static_cast<int>(index)) != WIFI_AUTH_OPEN;
          }
        } else {
          result.success = false;
        }
        WiFi.scanDelete();
        break;
      }
      case RecoveryNetworkAction::ProbeConnectivity: {
        const IPAddress gateway = WiFi.gatewayIP();
        WiFiClient gatewayClient;
        result.gatewayTcp53 = gateway != IPAddress() && gatewayClient.connect(gateway, 53, 1'000);
        gatewayClient.stop();
        WiFiClient selfClient;
        result.selfTcp80 = WiFi.localIP() != IPAddress() &&
            selfClient.connect(WiFi.localIP(), 80, 1'000);
        selfClient.stop();
        result.success = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
        break;
      }
      case RecoveryNetworkAction::SetAutoReconnect:
        WiFi.setAutoReconnect(command.autoReconnect);
        result.success = true;
        break;
    }
    if (changesNetworkInterfaces) networkApi.resumeAfterNetworkReconfiguration();
    const bool delivered = xQueueSend(recoveryNetworkResultQueue, &result,
                                      pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) == pdTRUE;
    if (!delivered) {
      if (command.action == RecoveryNetworkAction::StartAp) {
        (void)WiFi.softAPdisconnect(true);
        (void)WiFi.mode(WIFI_STA);
      }
      latchWorkerDeliveryFailure(kRecoveryNetworkWorkerFailure);
    }
    securelyClear(command.credentials.ssid);
    securelyClear(command.credentials.passphrase);
    securelyClear(command.accessCode);
    securelyClear(result.accessCode);
  }
}

bool recoveryQuiescent(bool allowAutomaticApStart) {
  const auto state = controller.snapshot().state;
  return (state == coffeeroast::RoastState::Idle ||
          state == coffeeroast::RoastState::Ready ||
          state == coffeeroast::RoastState::Completed) &&
         !activeRunContextValid && !runFinishQueued && !wifiTestPending && !wifiCandidateStartPending &&
         !wifiForgetDisconnectPending &&
         !wifiScanPending && !recipeMutationBusy() &&
         (!recoveryApStartPending || (allowAutomaticApStart && recoveryApAutomatic)) &&
         !recoveryApStopPending && !recoveryCandidateStartPending && !runStartPersistencePending &&
         !runClearPersistencePending && !pairingPersistencePending && !wifiPersistencePending;
}

void clearRecoveryApState() {
  recoveryApActive = false;
  recoveryApAutomatic = false;
  recoveryApStopPending = false;
  recoveryApDeadlineMs = 0U;
  securelyClear(recoveryCode);
  securelyClearBytes(recoveryCodeDigest);
  recoveryApSsid.fill('\0');
  recoveryWifiScanValid = false;
  recoveryWifiNetworkCount = 0U;
  recoveryWifiNetworks = {};
  networkApi.updateRecoveryAp(false, false, nullptr, recoveryCodeDigest);
  networkApi.updateRecoveryWifiScan(false, false, recoveryWifiNetworks, 0U);
}

bool stopRecoveryAp() {
  if (!recoveryApActive || recoveryNetworkCommandQueue == nullptr) return !recoveryApActive;
  if (recoveryApStopPending) return true;
  RecoveryNetworkCommand command{};
  command.action = RecoveryNetworkAction::StopAp;
  if (xQueueSend(recoveryNetworkCommandQueue, &command, 0U) != pdTRUE) return false;
  recoveryApStopPending = true;
  return true;
}

bool startRecoveryAp(std::uint32_t, bool automatic = false) {
  if (recoveryApActive || !recoveryQuiescent() || recoveryNetworkCommandQueue == nullptr ||
      recoveryNetworkTaskHandle == nullptr) return false;
  recoveryCode.fill('\0');
  if (automatic) {
    std::strncpy(recoveryCode.data(), kAutomaticRecoveryCode, recoveryCode.size() - 1U);
  } else {
    constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (std::size_t index = 0U; index + 1U < recoveryCode.size(); ++index) {
      std::uint8_t randomByte = 255U;
      do {
        esp_fill_random(&randomByte, sizeof(randomByte));
      } while (randomByte >= 248U);
      recoveryCode[index] = kAlphabet[randomByte % 62U];
    }
  }
  if (mbedtls_sha256(reinterpret_cast<const unsigned char*>(recoveryCode.data()),
                     std::strlen(recoveryCode.data()), recoveryCodeDigest.data(), 0) != 0) {
    securelyClear(recoveryCode);
    return false;
  }
  const char* suffix = std::strrchr(uniqueNetworkName, '-');
  suffix = suffix == nullptr ? "device" : suffix + 1;
  std::snprintf(recoveryApSsid.data(), recoveryApSsid.size(), "CoffeeRoast-%s", suffix);
  RecoveryNetworkCommand command{};
  command.action = RecoveryNetworkAction::StartAp;
  command.apSsid = recoveryApSsid;
  command.accessCode = recoveryCode;
  command.openAp = automatic;
  command.keepStation = wifiConfigured || WiFi.status() == WL_CONNECTED;
  const bool queued = xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
  securelyClear(command.accessCode);
  securelyClear(recoveryCode);
  if (!queued) {
    securelyClearBytes(recoveryCodeDigest);
    recoveryApSsid.fill('\0');
    return false;
  }
  recoveryApAutomatic = automatic;
  recoveryApStartPending = true;
  return true;
}

void processRecoveryNetworkResults(std::uint32_t nowMs) {
  if (recoveryNetworkResultQueue == nullptr) return;
  RecoveryNetworkResult result{};
  while (xQueueReceive(recoveryNetworkResultQueue, &result, 0U) == pdTRUE) {
    if (result.action == RecoveryNetworkAction::StartAp) {
      recoveryApStartPending = false;
      if (result.success && recoveryQuiescent()) {
        forceSafePins();
        recoveryApActive = true;
        recoveryApDeadlineMs = recoveryApAutomatic ? 0U : nowMs + kRecoveryApLifetimeMs;
        networkApi.updateRecoveryAp(true, recoveryApAutomatic, recoveryApSsid.data(),
                                    recoveryCodeDigest);
        serialOutput.print("{\"ok\":true,\"code\":\"RECOVERY_AP_STARTED\",\"ssid\":");
        printJsonString(recoveryApSsid.data());
        serialOutput.print(",\"automatic\":");
        serialOutput.print(recoveryApAutomatic ? "true" : "false");
        if (!recoveryApAutomatic) {
          serialOutput.print(",\"password\":");
          printJsonString(result.accessCode.data());
        }
        serialOutput.print(",\"expiresMs\":");
        serialOutput.print(recoveryApAutomatic ? 0U : kRecoveryApLifetimeMs);
        serialOutput.println("}");
      } else {
        if (result.success) {
          forceSafePins();
          recoveryApActive = true;
          recoveryApDeadlineMs = nowMs;
          networkApi.updateRecoveryAp(true, recoveryApAutomatic, recoveryApSsid.data(),
                                      recoveryCodeDigest);
          (void)stopRecoveryAp();
        } else {
          recoveryApAutomatic = false;
          recoveryWifiTransitionPending = false;
          recoveryWifiRequestFromRecovery = false;
          recoveryWifiTransitionMs = 0U;
          securelyClear(recoveryWifiCredentials.ssid);
          securelyClear(recoveryWifiCredentials.passphrase);
          securelyClearBytes(recoveryCodeDigest);
          recoveryApSsid.fill('\0');
        }
        printReply(false, "RECOVERY_AP_START_FAILED");
      }
    } else if (result.action == RecoveryNetworkAction::StopAp) {
      recoveryApStopPending = false;
      if (result.success) {
        clearRecoveryApState();
        if (wifiConfigured && WiFi.status() != WL_CONNECTED) {
          (void)reconnectSavedWifi();
        }
        printReply(true, "RECOVERY_AP_STOPPED");
      } else {
        recoveryApDeadlineMs = nowMs + 1'000U;
        printReply(false, "RECOVERY_AP_STOP_FAILED");
      }
    } else if (result.action == RecoveryNetworkAction::BeginCandidate) {
      if (result.recoveryTransition) {
        recoveryCandidateStartPending = false;
      } else {
        wifiCandidateStartPending = false;
      }
      if (result.success) {
        wifiTestPending = true;
        wifiTestDeadlineMs = nowMs + kWifiTestTimeoutMs;
      } else {
        securelyClear(pendingWifi.ssid);
        securelyClear(pendingWifi.passphrase);
        wifiCandidatePending = false;
        wifiCandidateFromRecovery = false;
        if (result.recoveryTransition && recoveryApActive) {
          recoveryApDeadlineMs = nowMs + kRecoveryApLifetimeMs;
        }
        if (result.recoveryTransition && wifiConfigured) {
          (void)reconnectSavedWifi();
        }
        printReply(false, "WIFI_TEST_START_FAILED");
      }
    } else if (result.action == RecoveryNetworkAction::Disconnect &&
               wifiForgetDisconnectPending) {
      wifiForgetDisconnectPending = false;
      if (result.success) {
        const bool queued = queueWifiPersistence(WifiPersistenceAction::Remove);
        if (!queued) {
          (void)reconnectSavedWifi();
          printWifiEvent(false, "WIFI_FORGET_PERSIST_QUEUE_FULL");
        }
      } else {
        printWifiEvent(false, "WIFI_DISCONNECT_FAILED");
      }
    } else if (result.action == RecoveryNetworkAction::StartScan) {
      wifiScanPending = false;
      recoveryWifiNetworkCount = std::min(result.scanCount, recoveryWifiNetworks.size());
      recoveryWifiNetworks = {};
      for (std::size_t index = 0U; index < recoveryWifiNetworkCount; ++index) {
        recoveryWifiNetworks[index].ssid = result.scanEntries[index].ssid;
        recoveryWifiNetworks[index].rssiDbm = result.scanEntries[index].rssiDbm;
        recoveryWifiNetworks[index].encrypted = result.scanEntries[index].encrypted;
      }
      recoveryWifiScanValid = result.success;
      networkApi.updateRecoveryWifiScan(false, recoveryWifiScanValid, recoveryWifiNetworks,
                                        recoveryWifiNetworkCount);
      if (result.success) printWifiScanResults(result);
      else printReply(false, "WIFI_SCAN_FAILED");
    } else if (result.action == RecoveryNetworkAction::ProbeConnectivity) {
      wifiConnectivityProbePending = false;
      serialOutput.print("{\"ok\":");
      serialOutput.print(result.success ? "true" : "false");
      serialOutput.print(",\"code\":\"WIFI_CONNECTIVITY_PROBE\",\"gatewayTcp53\":");
      serialOutput.print(result.gatewayTcp53 ? "true" : "false");
      serialOutput.print(",\"selfTcp80\":");
      serialOutput.print(result.selfTcp80 ? "true" : "false");
      serialOutput.println("}");
    } else if (result.action == RecoveryNetworkAction::ConnectSaved && !result.success) {
      printReply(false, "WIFI_RECONNECT_START_FAILED");
    }
    securelyClear(result.accessCode);
  }
}

void processRecoveryButton(std::uint32_t nowMs) {
  if (recoveryApActive && !recoveryApAutomatic && !recoveryWifiTransitionPending &&
      !recoveryCandidateStartPending && !wifiCandidateFromRecovery &&
      static_cast<std::int32_t>(nowMs - recoveryApDeadlineMs) >= 0) {
    (void)stopRecoveryAp();
  }
  const bool pressed = digitalRead(kRecoveryButtonPin) == LOW;
  if (!pressed) {
    recoveryButtonTiming = false;
    recoveryButtonLatched = false;
    return;
  }
  if (recoveryButtonLatched) return;
  if (!recoveryButtonTiming) {
    recoveryButtonTiming = true;
    recoveryButtonPressedMs = nowMs;
    return;
  }
  if (static_cast<std::uint32_t>(nowMs - recoveryButtonPressedMs) >= kRecoveryButtonHoldMs) {
    recoveryButtonLatched = true;
    if (!startRecoveryAp(nowMs)) printReply(false, "RECOVERY_AP_NOT_ALLOWED");
  }
}

void processAutomaticRecoveryAp(std::uint32_t nowMs) {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    wifiDisconnectedTiming = false;
    if (recoveryApActive && recoveryApAutomatic && !recoveryApStopPending &&
        !wifiCandidateFromRecovery && !wifiPersistencePending) {
      (void)stopRecoveryAp();
    }
    return;
  }
  if (!wifiDisconnectedTiming) {
    wifiDisconnectedTiming = true;
    wifiDisconnectedSinceMs = nowMs;
  }
  if (recoveryApActive || recoveryApStartPending || recoveryApStopPending ||
      wifiCandidatePending || wifiPersistencePending) return;
  const std::uint32_t delayMs = wifiConfigured ? kWifiFallbackDelayMs
                                                : kWifiUnconfiguredFallbackDelayMs;
  if (static_cast<std::uint32_t>(nowMs - wifiDisconnectedSinceMs) >= delayMs) {
    (void)startRecoveryAp(nowMs, true);
  }
}

bool persistWifiCredentials(const coffeeroast::WifiCredentials& credentials) {
  if (!recipeStorageReady || !lockPreferences()) return false;
  std::array<std::uint8_t, coffeeroast::kWifiRecordCapacity> record{};
  std::size_t recordSize = 0U;
  bool success = coffeeroast::encodeWifiRecord(credentials, record, recordSize) &&
      preferences.putBytes(kWifiPreferenceKey, record.data(), recordSize) == recordSize;
  std::array<std::uint8_t, coffeeroast::kWifiRecordCapacity> verification{};
  success = success && preferences.getBytesLength(kWifiPreferenceKey) == recordSize &&
      preferences.getBytes(kWifiPreferenceKey, verification.data(), verification.size()) == recordSize &&
      std::memcmp(record.data(), verification.data(), recordSize) == 0;
  unlockPreferences();
  return success;
}

std::uint32_t allocateWifiPersistenceRequestId() {
  nextWifiPersistenceRequestId = (nextWifiPersistenceRequestId + 1U) & 0x7FFFFFFFU;
  if (nextWifiPersistenceRequestId == 0U) nextWifiPersistenceRequestId = 1U;
  return nextWifiPersistenceRequestId;
}

bool queueWifiPersistence(WifiPersistenceAction action,
                          const coffeeroast::WifiCredentials* candidate) {
  if (wifiPersistencePending || wifiPersistenceRequestQueue == nullptr ||
      wifiPersistenceTaskHandle == nullptr) return false;
  WifiPersistenceRequest request{};
  request.action = action;
  request.requestId = allocateWifiPersistenceRequestId();
  request.hadPrevious = wifiConfigured;
  request.previous = savedWifi;
  if (candidate != nullptr) request.candidate = *candidate;
  const bool queued = xQueueSend(wifiPersistenceRequestQueue, &request, 0U) == pdTRUE;
  if (queued) {
    wifiPersistencePending = true;
    pendingWifiPersistenceRequestId = request.requestId;
  }
  securelyClear(request.previous.ssid);
  securelyClear(request.previous.passphrase);
  securelyClear(request.candidate.ssid);
  securelyClear(request.candidate.passphrase);
  return queued;
}

void wifiPersistenceTaskEntry(void*) {
  for (;;) {
    WifiPersistenceRequest request{};
    if (xQueueReceive(wifiPersistenceRequestQueue, &request, portMAX_DELAY) != pdTRUE) continue;
    WifiPersistenceResult result{};
    result.action = request.action;
    result.candidate = request.candidate;
    result.requestId = request.requestId;
    if (request.action == WifiPersistenceAction::Persist) {
      result.success = persistWifiCredentials(request.candidate);
      result.storageValid = result.success || (request.hadPrevious
          ? persistWifiCredentials(request.previous)
          : removePreferenceKey(kWifiPreferenceKey));
    } else {
      result.success = removePreferenceKey(kWifiPreferenceKey);
      result.storageValid = result.success;
    }
    if (xQueueSend(wifiPersistenceResultQueue, &result,
                   pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) != pdTRUE) {
      latchWorkerDeliveryFailure(kWifiWorkerFailure);
    }
    securelyClear(request.previous.ssid);
    securelyClear(request.previous.passphrase);
    securelyClear(request.candidate.ssid);
    securelyClear(request.candidate.passphrase);
    securelyClear(result.candidate.ssid);
    securelyClear(result.candidate.passphrase);
  }
}

bool queueCalibrationPersistentState(
    const CalibrationPersistentState& candidate) {
  if (calibrationPersistencePending || calibrationPersistenceRequestQueue == nullptr ||
      calibrationPersistenceTaskHandle == nullptr || !candidate.currentValid ||
      !validCalibrationRecord(candidate.current) || candidate.version == 0U ||
      (coffeeroast::validFanLimit(confirmedFanLimit) &&
       candidate.current.fan.minimumFanPercent > coffeeroast::fanLimitPercent(confirmedFanLimit)) ||
      (candidate.previousValid && !validCalibrationRecord(candidate.previous)) ||
      !validFanControlMode(candidate.fanControlMode)) {
    return false;
  }
  CalibrationPersistenceRequest request{};
  request.candidate = candidate;
  request.rollback = calibrationPersistentState;
  if (xQueueSend(calibrationPersistenceRequestQueue, &request, 0U) != pdTRUE) {
    return false;
  }
  calibrationPersistencePending = true;
  calibrationPersistenceAttempted = true;
  return true;
}

bool queueCalibrationPersistenceRecord(
    const CalibrationPersistenceRecord& record,
    coffeeroast::FanControlMode requestedFanMode) {
  if (!validCalibrationRecord(record) ||
      !validFanControlMode(requestedFanMode) ||
      calibrationPersistentState.version == 0xFFFFFFFFU) {
    return false;
  }
  CalibrationPersistentState candidate = calibrationPersistentState;
  candidate.previous = calibrationPersistentState.current;
  candidate.previousValid = calibrationPersistentState.currentValid;
  candidate.current = record;
  candidate.currentValid = true;
  candidate.fanControlMode = requestedFanMode;
  candidate.version = calibrationPersistentState.version + 1U;
  return queueCalibrationPersistentState(candidate);
}

bool queuePreviousCalibrationRestore() {
  if (!calibrationPersistentState.previousValid ||
      calibrationPersistentState.version == 0xFFFFFFFFU) {
    return false;
  }
  CalibrationPersistentState candidate = calibrationPersistentState;
  candidate.current = calibrationPersistentState.previous;
  candidate.currentValid = true;
  candidate.previous = calibrationPersistentState.current;
  candidate.previousValid = calibrationPersistentState.currentValid;
  candidate.version = calibrationPersistentState.version + 1U;
  return queueCalibrationPersistentState(candidate);
}

bool queueCalibrationPersistence() {
  if (!coffeeroast::isCalibrationPersistenceEligible(calibrationRunner.mode())) {
    return false;
  }
  if (!coffeeroast::validBatchFanCalibration(activeCalibrationFan) ||
      !calibrationRunner.report().valid) {
    return false;
  }
  CalibrationPersistenceRecord record{};
  record.fan = activeCalibrationFan;
  record.report = calibrationRunner.report();
  return queueCalibrationPersistenceRecord(record, fanControlMode);
}

bool writeCalibrationPreferenceLocked(
    const char* key, const CalibrationPersistenceRecord& record, bool valid) {
  if (!valid) {
    return !preferences.isKey(key) || preferences.remove(key);
  }
  CalibrationStorageBlob encoded{};
  CalibrationStorageBlob verification{};
  CalibrationPersistenceRecord decoded{};
  return encodeCalibrationRecord(record, encoded) &&
      preferences.putBytes(key, encoded.data(), encoded.size()) == encoded.size() &&
      preferences.getBytesLength(key) == encoded.size() &&
      preferences.getBytes(key, verification.data(), verification.size()) ==
          verification.size() &&
      std::memcmp(encoded.data(), verification.data(), encoded.size()) == 0 &&
      decodeCalibrationRecord(verification, decoded);
}

bool persistCalibrationStateLocked(const CalibrationPersistentState& state) {
  if ((state.currentValid && !validCalibrationRecord(state.current)) ||
      state.version == 0U ||
      (state.previousValid && !validCalibrationRecord(state.previous)) ||
      !validFanControlMode(state.fanControlMode)) {
    return false;
  }
  const bool previousWritten = writeCalibrationPreferenceLocked(
      kCalibrationPreviousPreferenceKey, state.previous, state.previousValid);
  const bool currentWritten = previousWritten && writeCalibrationPreferenceLocked(
      kCalibrationPreferenceKey, state.current, state.currentValid);
  const auto storedFanMode = static_cast<std::uint8_t>(state.fanControlMode);
  const bool fanModeWritten = currentWritten &&
      preferences.putUChar(kFanControlModePreferenceKey, storedFanMode) ==
          sizeof(std::uint8_t) &&
      preferences.getUChar(kFanControlModePreferenceKey, 0xFFU) == storedFanMode;
  const bool versionWritten = fanModeWritten &&
      preferences.putUInt(kCalibrationVersionPreferenceKey, state.version) ==
          sizeof(std::uint32_t) &&
      preferences.getUInt(kCalibrationVersionPreferenceKey, 0U) == state.version;
  return versionWritten;
}

constexpr const char* kTemperaturePreferenceKey = "temperature";
void restoreTemperatureCorrection() {
  temperatureFactorMilli = 1000;
  temperatureCalibrationStale = false;
  temperatureConfigValid = recipeStorageReady;
  if (!recipeStorageReady || !lockPreferences()) { temperatureConfigValid = false; return; }
  if (preferences.isKey(kTemperaturePreferenceKey)) {
    temperatureCalibrationStale = true; // old reports have no durable scale binding
    coffeeroast::TemperatureCorrectionRecord bytes{};
    temperatureConfigValid = preferences.getBytesLength(kTemperaturePreferenceKey) == bytes.size() &&
        preferences.getBytes(kTemperaturePreferenceKey, bytes.data(), bytes.size()) == bytes.size() &&
        coffeeroast::decodeTemperatureCorrection(bytes.data(), bytes.size(), temperatureFactorMilli);
  }
  unlockPreferences();
  // Historical measured plant reports have no sensor-scale binding. Never claim
  // they are current on a non-default scale, including after reboot.
  temperatureCalibrationStale = temperatureCalibrationStale || temperatureFactorMilli != 1000 || !temperatureConfigValid;
}
bool persistTemperatureCorrectionLocked(unsigned factor) {
  coffeeroast::TemperatureCorrectionRecord bytes{}, verification{};
  unsigned decoded = 0;
  return coffeeroast::encodeTemperatureCorrection(factor, bytes) &&
      preferences.putBytes(kTemperaturePreferenceKey, bytes.data(), bytes.size()) == bytes.size() &&
      preferences.getBytesLength(kTemperaturePreferenceKey) == bytes.size() &&
      preferences.getBytes(kTemperaturePreferenceKey, verification.data(), verification.size()) == verification.size() &&
      bytes == verification && coffeeroast::decodeTemperatureCorrection(verification.data(), verification.size(), decoded) && decoded == factor;
}
bool queueTemperatureCorrection(unsigned factor) {
  const auto state = controller.snapshot();
  if (!coffeeroast::validTemperatureFactor(factor) || !controllerAllowsConfigWrite() ||
      (state.state != coffeeroast::RoastState::Idle && state.state != coffeeroast::RoastState::Ready) ||
      state.fault != coffeeroast::FaultCode::None || !currentSensorOk(millis()) ||
      std::max(rawTemperatureC, temperatureC) >= controllerConfig().coolingCompleteC ||
      state.heaterOn || state.heaterDemandPercent != 0.F || fanAppliedPercent != 0.F ||
      calibrationRunner.active() || activeRunContextValid || calibrationPersistencePending ||
      profileCalibrationSessionActive || profileCalibrationStartPending ||
      wifiScanPending || wifiCandidatePending || mqttPersistencePending ||
      otaActive || otaRebootPending || calibrationPersistenceRequestQueue == nullptr ||
      calibrationPersistenceTaskHandle == nullptr) return false;
  CalibrationPersistenceRequest request{};
  request.sensorOnly = true;
  request.temperatureFactorMilli = factor;
  request.previousTemperatureFactorMilli = temperatureFactorMilli;
  request.previousTemperatureValid = temperatureConfigValid;
  if (xQueueSend(calibrationPersistenceRequestQueue, &request, 0U) != pdTRUE) return false;
  calibrationPersistencePending = true; // existing shared mutation/start gate
  temperatureWritePending = true;
  temperatureWriteFailed = false;
  return true;
}
bool persistNormalCoolingFanLocked(const coffeeroast::NormalCoolingFan& fan) {
  coffeeroast::NormalCoolingFanRecord record{}, verification{};
  coffeeroast::NormalCoolingFan decoded{};
  return coffeeroast::encodeNormalCoolingFanRecord(fan, record) &&
      preferences.putBytes(kNormalCoolingFanPreferenceKey, record.data(), record.size()) == record.size() &&
      preferences.getBytesLength(kNormalCoolingFanPreferenceKey) == record.size() &&
      preferences.getBytes(kNormalCoolingFanPreferenceKey, verification.data(), verification.size()) == verification.size() &&
      record == verification && coffeeroast::decodeNormalCoolingFanRecord(verification.data(), verification.size(), decoded) &&
      decoded.centipercent == fan.centipercent && decoded.revision == fan.revision;
}
bool restoreNormalCoolingFanPreferenceLocked(const coffeeroast::NormalCoolingFan& fan,
                                             bool present) {
  if (present) return persistNormalCoolingFanLocked(fan);
  if (preferences.isKey(kNormalCoolingFanPreferenceKey) &&
      !preferences.remove(kNormalCoolingFanPreferenceKey)) return false;
  return !preferences.isKey(kNormalCoolingFanPreferenceKey);
}

bool queueNormalCoolingFanPersistence(std::uint16_t centipercent, std::uint32_t expectedRevision) {
  if (!fanMutationAllowed() || normalCoolingFanPersistencePending || normalCoolingFanRecordInvalid ||
      calibrationPersistenceRequestQueue == nullptr || calibrationPersistenceTaskHandle == nullptr ||
      expectedRevision != confirmedNormalCoolingFan.revision || expectedRevision == 0xFFFFFFFFU ||
      !coffeeroast::validFanLimit(confirmedFanLimit) || centipercent < 1000U ||
      centipercent > confirmedFanLimit.centipercent) return false;
  CalibrationPersistenceRequest request{};
  request.normalCoolingFanOnly = true;
  request.normalCoolingFan = {centipercent, expectedRevision + 1U};
  request.previousNormalCoolingFan = confirmedNormalCoolingFan;
  request.previousNormalCoolingFanPresent = normalCoolingFanRecordPresent;
  if (xQueueSend(calibrationPersistenceRequestQueue, &request, 0U) != pdTRUE) return false;
  calibrationPersistencePending = true;
  normalCoolingFanPersistencePending = true;
  normalCoolingFanPersistenceFailed = false;
  return true;
}
bool persistFanLimitLocked(const coffeeroast::FanLimit& limit) {
  if (!coffeeroast::validFanLimit(limit)) {
    const bool removed = !preferences.isKey(kFanLimitPreferenceKey) || preferences.remove(kFanLimitPreferenceKey);
    return removed && !preferences.isKey(kFanLimitPreferenceKey);
  }
  coffeeroast::FanLimitRecord record{}, verification{};
  coffeeroast::FanLimit decoded{};
  return coffeeroast::encodeFanLimitRecord(limit, record) &&
      preferences.putBytes(kFanLimitPreferenceKey, record.data(), record.size()) == record.size() &&
      preferences.getBytesLength(kFanLimitPreferenceKey) == record.size() &&
      preferences.getBytes(kFanLimitPreferenceKey, verification.data(), verification.size()) == verification.size() &&
      record == verification && coffeeroast::decodeFanLimitRecord(verification.data(), verification.size(), decoded) &&
      decoded.centipercent == limit.centipercent && decoded.revision == limit.revision;
}

void calibrationPersistenceTaskEntry(void*) {
  for (;;) {
    CalibrationPersistenceRequest request{};
    if (xQueueReceive(calibrationPersistenceRequestQueue, &request,
                      portMAX_DELAY) != pdTRUE) {
      continue;
    }
    CalibrationPersistenceResult result{};
    result.sensorOnly = request.sensorOnly;
    result.fanLimitOnly = request.fanLimitOnly;
    result.normalCoolingFanOnly = request.normalCoolingFanOnly;
    result.normalCoolingFanRollback = request.normalCoolingFanRollback;
    result.normalCoolingFan = request.normalCoolingFan;
    result.previousNormalCoolingFan = request.previousNormalCoolingFan;
    result.previousNormalCoolingFanPresent = request.previousNormalCoolingFanPresent;
    result.fanLimitRollback = request.fanLimitRollback;
    result.fanLimit = request.fanLimit;
    result.previousFanLimit = request.previousFanLimit;
    // Valid only after verified persistence or verified restoration. In particular,
    // a rollback that cannot acquire storage must never bless the candidate/old RAM.
    result.storageValid = false;
    if (lockPreferences()) {
      if (request.normalCoolingFanOnly) {
        if (request.normalCoolingFanRollback) {
          result.success = restoreNormalCoolingFanPreferenceLocked(
              request.previousNormalCoolingFan, request.previousNormalCoolingFanPresent);
          result.storageValid = result.success;
        } else {
          result.success = persistNormalCoolingFanLocked(request.normalCoolingFan);
          result.storageValid = result.success || restoreNormalCoolingFanPreferenceLocked(
              request.previousNormalCoolingFan, request.previousNormalCoolingFanPresent);
        }
      } else if (request.fanLimitOnly) {
        result.success = persistFanLimitLocked(request.fanLimit);
        result.storageValid = result.success || persistFanLimitLocked(request.previousFanLimit);
      } else if (request.sensorOnly) {
        result.sensorOnly = true;
        result.temperatureFactorMilli = request.temperatureFactorMilli;
        result.success = persistTemperatureCorrectionLocked(request.temperatureFactorMilli);
        result.storageValid = result.success || (request.previousTemperatureValid &&
            persistTemperatureCorrectionLocked(request.previousTemperatureFactorMilli));
      } else {
      result.success = persistCalibrationStateLocked(request.candidate);
      if (result.success) {
        result.state = request.candidate;
        result.storageValid = true;
      } else {
        result.storageValid = persistCalibrationStateLocked(request.rollback);
        result.state = request.rollback;
      }
      }
      unlockPreferences();
    }
    if (xQueueSend(calibrationPersistenceResultQueue, &result,
                   pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) != pdTRUE) {
      latchWorkerDeliveryFailure(kCalibrationWorkerFailure);
    }
  }
}

void processCalibrationPersistenceResults() {
  if (calibrationPersistenceResultQueue == nullptr) return;
  CalibrationPersistenceResult result{};
  while (xQueueReceive(calibrationPersistenceResultQueue, &result, 0U) == pdTRUE) {
    if (result.normalCoolingFanOnly) {
      if (result.normalCoolingFanRollback) {
        calibrationPersistencePending = false;
        normalCoolingFanPersistencePending = false;
        if (result.success) {
          confirmedNormalCoolingFan = result.previousNormalCoolingFan;
          normalCoolingFanRecordPresent = result.previousNormalCoolingFanPresent;
          normalCoolingFanRecordInvalid = false;
          normalCoolingFanPersistenceFailed = true;
        } else {
          normalCoolingFanPersistenceFailed = true;
        }
        publishFanState();
        continue;
      }
      if (result.success) {
        if (!fanMutationAllowed(true) ||
            !controller.setNormalCoolingFanPercent(coffeeroast::normalCoolingFanPercent(result.normalCoolingFan))) {
          CalibrationPersistenceRequest rollback{};
          rollback.normalCoolingFanOnly = true;
          rollback.normalCoolingFanRollback = true;
          rollback.previousNormalCoolingFan = result.previousNormalCoolingFan;
          rollback.previousNormalCoolingFanPresent = result.previousNormalCoolingFanPresent;
          normalCoolingFanPersistenceFailed = true;
          if (xQueueSend(calibrationPersistenceRequestQueue, &rollback, 0U) == pdTRUE) continue;
          result.success = false;
          result.storageValid = false;
        }
      }
      calibrationPersistencePending = false;
      normalCoolingFanPersistencePending = false;
      if (result.success) {
        confirmedNormalCoolingFan = result.normalCoolingFan;
        normalCoolingFanRecordPresent = true;
        normalCoolingFanRecordInvalid = false;
        normalCoolingFanPersistenceFailed = false;
      } else {
        normalCoolingFanPersistenceFailed = true;
        if (!result.storageValid) {
          confirmedNormalCoolingFan = {};
          normalCoolingFanRecordInvalid = true;
        }
      }
      publishFanState();
      continue;
    }
    if (result.fanLimitOnly) {
      // Persist/read-verify precedes activation. If the cold/off condition was
      // lost while flash was busy, rollback through the same worker (never NVS here).
      if (result.success && !result.fanLimitRollback &&
          (!fanMutationAllowed(true) ||
           !controller.setAbsoluteFanLimitPercent(coffeeroast::fanLimitPercent(result.fanLimit)))) {
        CalibrationPersistenceRequest rollback{};
        rollback.fanLimitOnly = true;
        rollback.fanLimitRollback = true;
        rollback.fanLimit = result.previousFanLimit;
        rollback.previousFanLimit = result.previousFanLimit;
        fanLimitPersistenceFailed = true;
        if (xQueueSend(calibrationPersistenceRequestQueue, &rollback, 0U) == pdTRUE) continue;
        result.storageValid = false;
        result.success = false;
      }
      calibrationPersistencePending = false;
      fanLimitPersistencePending = false;
      if (result.success && !result.fanLimitRollback) {
        confirmedFanLimit = result.fanLimit;
        fanLimitPersistenceFailed = false;
      } else {
        fanLimitPersistenceFailed = true;
        if (!result.storageValid) {
          confirmedFanLimit = {};
          controller.invalidateAbsoluteFanLimit();
          controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
          forceSafePins();
        }
      }
      // HTTP response stays queued/accepted; clients verify revision/value via GET.
      publishFanState();
      continue;
    }
    calibrationPersistencePending = false;
    if (result.sensorOnly) {
      temperatureWritePending = false;
      temperatureWriteFailed = !result.success;
      if (result.success) {
        temperatureCalibrationStale = temperatureCalibrationStale || temperatureFactorMilli != result.temperatureFactorMilli;
        temperatureFactorMilli = result.temperatureFactorMilli;
        temperatureConfigValid = true;
        temperatureC = coffeeroast::correctTemperature(rawTemperatureC, temperatureFactorMilli);
        profileCalibrationReport = {};
        profileCalibrationReportId = 0;
        profileCalibrationSession = {};
      } else if (!result.storageValid) temperatureConfigValid = false;
      // No second untyped RPC response: HTTP/USB clients read back durable state.
      continue;
    }
    if (result.success && result.state.currentValid &&
        validCalibrationRecord(result.state.current)) {
      if (!configureFanOutputMode(result.state.fanControlMode)) {
        calibrationPersistenceFailed = true;
        controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
        forceSafePins();
        if (serialConfigWritePending) {
          serialConfigWritePending = false;
          serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_APPLY_FAILED\",\"revision\":0}");
        }
        continue;
      }
      calibrationPersistentState = result.state;
      storedCalibration = result.state.current;
      calibrationSavedForCurrentRun = true;
      calibrationPersistenceFailed = false;
      const bool fanSettingsApplied = controller.setFanSpeedSettings(
          storedCalibration.fan.minimumFanPercent,
          storedCalibration.fan.fallbackFanPercent);
      const bool batchFanApplied = controller.setBatchBaseFanPercent(
          coffeeroast::scaledBatchFanPercent(storedCalibration.fan,
                                             storedCalibration.fan.anchorBeanMassG));
      if (!fanSettingsApplied || !batchFanApplied) {
        calibrationPersistenceFailed = true;
        controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
        forceSafePins();
        if (serialConfigWritePending) {
          serialConfigWritePending = false;
          serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_APPLY_FAILED\",\"revision\":0}");
        }
        continue;
      }
      const auto state = controller.snapshot().state;
      if (recipeLoaded &&
          (state == coffeeroast::RoastState::Idle ||
           state == coffeeroast::RoastState::Ready)) {
        (void)loadControllerRecipeWithMachineCalibration(activeRecipe,
                                                         storedCalibration);
      }
      if (serialConfigWritePending) {
        serialConfigWritePending = false;
        serialOutput.print("{\"kind\":\"config.write\",\"ok\":true,\"code\":\"SAVED\",\"revision\":");
        serialOutput.print(result.state.version);
        serialOutput.println("}");
      }
    } else {
      calibrationPersistenceFailed = true;
      if (!result.storageValid) {
        latchWorkerDeliveryFailure(kCalibrationWorkerFailure);
      }
      if (serialConfigWritePending) {
        serialConfigWritePending = false;
        serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_PERSIST_FAILED\",\"revision\":0}");
      }
    }
  }
}

bool restoreWifiCredentials() {
  if (!recipeStorageReady) {
    return false;
  }
  const std::size_t recordSize = preferences.getBytesLength(kWifiPreferenceKey);
  if (recordSize == 0U || recordSize > coffeeroast::kWifiRecordCapacity) {
    return false;
  }
  std::array<std::uint8_t, coffeeroast::kWifiRecordCapacity> record{};
  if (preferences.getBytes(kWifiPreferenceKey, record.data(), record.size()) != recordSize) {
    return false;
  }
  return coffeeroast::decodeWifiRecord(record.data(), recordSize, savedWifi);
}

bool persistMqttConfig(const coffeeroast::MqttConfig& config) {
  if (!recipeStorageReady || !lockPreferences()) return false;
  std::array<std::uint8_t, coffeeroast::kMqttRecordSize> record{};
  std::array<std::uint8_t, coffeeroast::kMqttRecordSize> verification{};
  coffeeroast::MqttConfig decoded{};
  bool success = coffeeroast::encodeMqttRecord(config, record) &&
      preferences.putBytes(kMqttPreferenceKey, record.data(), record.size()) == record.size();
  success = success && preferences.getBytesLength(kMqttPreferenceKey) == record.size() &&
      preferences.getBytes(kMqttPreferenceKey, verification.data(), verification.size()) == record.size() &&
      std::memcmp(record.data(), verification.data(), record.size()) == 0 &&
      coffeeroast::decodeMqttRecord(verification.data(), verification.size(), decoded);
  unlockPreferences();
  coffeeroast::clearMqttPassword(decoded);
  securelyClearBytes(record);
  securelyClearBytes(verification);
  return success;
}

bool restoreMqttConfig() {
  mqttConfig = {};
  if (!recipeStorageReady || !preferences.isKey(kMqttPreferenceKey)) return true;
  if (preferences.getBytesLength(kMqttPreferenceKey) != coffeeroast::kMqttRecordSize) return false;
  std::array<std::uint8_t, coffeeroast::kMqttRecordSize> record{};
  if (preferences.getBytes(kMqttPreferenceKey, record.data(), record.size()) != record.size()) {
    return false;
  }
  return coffeeroast::decodeMqttRecord(record.data(), record.size(), mqttConfig);
}

void mqttPersistenceTaskEntry(void*) {
  for (;;) {
    MqttPersistenceRequest request{};
    if (xQueueReceive(mqttPersistenceRequestQueue, &request, portMAX_DELAY) != pdTRUE) continue;
    MqttPersistenceResult result{};
    result.requestId = request.requestId;
    bool applied = persistMqttConfig(request.candidate);
    if (applied) {
      mqttBridge.stop();
      applied = !request.candidate.enabled || mqttBridge.begin(request.candidate, uniqueNetworkName);
    }
    if (applied) {
      mqttConfig = request.candidate;
    } else {
      const bool rolledBack = persistMqttConfig(request.previous);
      mqttBridge.stop();
      const bool previousStarted = !request.previous.enabled ||
          mqttBridge.begin(request.previous, uniqueNetworkName);
      if (rolledBack && previousStarted) mqttConfig = request.previous;
    }
    result.success = applied;
    mqttPersistencePending = false;
    networkApi.updateMqttStatus(mqttConfig, mqttBridge.enabled(), mqttBridge.connected(), false);
    if (xQueueSend(mqttPersistenceResultQueue, &result,
                   pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) != pdTRUE) {
      latchWorkerDeliveryFailure(kMqttWorkerFailure);
    }
    coffeeroast::clearMqttPassword(request.candidate);
    coffeeroast::clearMqttPassword(request.previous);
  }
}

template <std::size_t Size>
void securelyClearBytes(std::array<std::uint8_t, Size>& value) {
  volatile std::uint8_t* cursor = value.data();
  for (std::size_t index = 0U; index < value.size(); ++index) cursor[index] = 0U;
}

bool writePairingRegistryLocked(const char* key,
                                const coffeeroast::PairingClientRegistry& clients) {
  if (key == nullptr) return false;
  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> record{};
  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> verification{};
  coffeeroast::PairingClientRegistry decoded{};
  std::size_t recordSize = 0U;
  bool success = coffeeroast::encodePairingClientRecord(clients, record, recordSize) &&
      preferences.putBytes(key, record.data(), recordSize) == recordSize;
  success = success && preferences.getBytesLength(key) == recordSize &&
      preferences.getBytes(key, verification.data(), verification.size()) == recordSize &&
      std::memcmp(record.data(), verification.data(), recordSize) == 0 &&
      coffeeroast::decodePairingClientRecord(verification.data(), recordSize, decoded) &&
      decoded.count() == clients.count();
  securelyClearBytes(record);
  securelyClearBytes(verification);
  decoded.clearSensitive();
  return success;
}

bool readPairingRegistryLocked(const char* key,
                               coffeeroast::PairingClientRegistry& clients) {
  clients.clearSensitive();
  if (key == nullptr) return false;
  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> record{};
  const std::size_t recordSize = preferences.getBytesLength(key);
  const bool loaded = recordSize > 0U && recordSize <= record.size() &&
      preferences.getBytes(key, record.data(), record.size()) == recordSize &&
      coffeeroast::decodePairingClientRecord(record.data(), recordSize, clients);
  securelyClearBytes(record);
  return loaded;
}

bool removePairingTransactionLocked() {
  const bool markerRemoved = !preferences.isKey(kPairingTransactionPreferenceKey) ||
                             preferences.remove(kPairingTransactionPreferenceKey);
  const bool stagingRemoved = !preferences.isKey(kPairingStagingPreferenceKey) ||
                              preferences.remove(kPairingStagingPreferenceKey);
  const bool previousRemoved = !preferences.isKey(kPairingPreviousPreferenceKey) ||
                               preferences.remove(kPairingPreviousPreferenceKey);
  return markerRemoved && stagingRemoved && previousRemoved;
}

bool persistPairingTransaction(const coffeeroast::PairingClientRegistry& previous,
                               const coffeeroast::PairingClientRegistry& candidate) {
  if (!recipeStorageReady || !lockPreferences()) return false;
  (void)removePairingTransactionLocked();
  bool success = writePairingRegistryLocked(kPairingPreviousPreferenceKey, previous) &&
      writePairingRegistryLocked(kPairingStagingPreferenceKey, candidate) &&
      preferences.putUInt(kPairingTransactionPreferenceKey,
                          kPairingTransactionPrepared) == sizeof(std::uint32_t) &&
      preferences.getUInt(kPairingTransactionPreferenceKey, 0U) ==
          kPairingTransactionPrepared;
  if (!success) (void)removePairingTransactionLocked();
  unlockPreferences();
  return success;
}

bool promotePairingTransaction() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  coffeeroast::PairingClientRegistry candidate{};
  const bool prepared = preferences.getUInt(kPairingTransactionPreferenceKey, 0U) ==
                        kPairingTransactionPrepared;
  const bool success = prepared &&
      readPairingRegistryLocked(kPairingStagingPreferenceKey, candidate) &&
      writePairingRegistryLocked(kPairingClientsPreferenceKey, candidate);
  candidate.clearSensitive();
  unlockPreferences();
  return success;
}

bool markPairingTransactionHandedOff() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  const bool prepared = preferences.getUInt(kPairingTransactionPreferenceKey, 0U) ==
                        kPairingTransactionPrepared;
  const bool success = prepared &&
      preferences.putUInt(kPairingTransactionPreferenceKey,
                          kPairingTransactionHandedOff) == sizeof(std::uint32_t) &&
      preferences.getUInt(kPairingTransactionPreferenceKey, 0U) ==
          kPairingTransactionHandedOff;
  unlockPreferences();
  return success;
}

bool finishPairingTransaction() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  const bool handedOff = preferences.getUInt(kPairingTransactionPreferenceKey, 0U) ==
                         kPairingTransactionHandedOff;
  const bool success = handedOff && removePairingTransactionLocked();
  unlockPreferences();
  return success;
}

bool rollbackPairingTransaction() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  coffeeroast::PairingClientRegistry previous{};
  const bool restored = readPairingRegistryLocked(kPairingPreviousPreferenceKey, previous) &&
                        writePairingRegistryLocked(kPairingClientsPreferenceKey, previous);
  const bool cleaned = removePairingTransactionLocked();
  previous.clearSensitive();
  unlockPreferences();
  return restored && cleaned;
}

bool recoverPairingTransaction() {
  if (!recipeStorageReady || !lockPreferences()) return false;
  const std::uint32_t state = preferences.getUInt(kPairingTransactionPreferenceKey, 0U);
  bool success = true;
  if (state == kPairingTransactionPrepared) {
    coffeeroast::PairingClientRegistry previous{};
    success = readPairingRegistryLocked(kPairingPreviousPreferenceKey, previous) &&
              writePairingRegistryLocked(kPairingClientsPreferenceKey, previous);
    if (!success) {
      (void)(!preferences.isKey(kPairingClientsPreferenceKey) ||
             preferences.remove(kPairingClientsPreferenceKey));
      success = false;
    }
    previous.clearSensitive();
  } else if (state == kPairingTransactionHandedOff) {
    coffeeroast::PairingClientRegistry current{};
    if (!readPairingRegistryLocked(kPairingClientsPreferenceKey, current)) {
      success = readPairingRegistryLocked(kPairingStagingPreferenceKey, current) &&
                writePairingRegistryLocked(kPairingClientsPreferenceKey, current);
    }
    current.clearSensitive();
  }
  const bool cleaned = removePairingTransactionLocked();
  unlockPreferences();
  return success && cleaned;
}

void pairingPersistenceTaskEntry(void*) {
  for (;;) {
    PairingPersistenceRequest request{};
    if (xQueueReceive(pairingPersistenceRequestQueue, &request, portMAX_DELAY) != pdTRUE) continue;
    PairingPersistenceDecision staleDecision{};
    while (xQueueReceive(pairingPersistenceDecisionQueue, &staleDecision, 0U) == pdTRUE) {}

    bool staged = false;
    bool commitAuthorized = false;
    bool provisionalDelivered = !request.deliverToken;
    bool promoted = false;
    bool handedOff = false;
    bool delivered = false;
    bool storageValid = true;
    if (static_cast<std::int32_t>(millis() - request.deadlineMs) < 0) {
      staged = persistPairingTransaction(request.previous, request.candidate);
    }

    if (staged && static_cast<std::int32_t>(millis() - request.deadlineMs) < 0) {
      PairingPersistenceResult prepared{};
      prepared.stage = PairingPersistenceStage::Prepared;
      prepared.previous = request.previous;
      prepared.candidate = request.candidate;
      prepared.revokedClientId = request.revokedClientId;
      prepared.exchangeRequestId = request.exchangeRequestId;
      prepared.deadlineMs = request.deadlineMs;
      prepared.success = true;
      prepared.storageValid = true;
      prepared.deliverToken = request.deliverToken;
      const bool preparedSent = xQueueSend(
          pairingPersistenceResultQueue, &prepared,
          pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) == pdTRUE;
      if (!preparedSent) latchWorkerDeliveryFailure(kPairingWorkerFailure);
      prepared.previous.clearSensitive();
      prepared.candidate.clearSensitive();

      if (preparedSent) {
        PairingPersistenceDecision decision{};
        for (;;) {
          const std::uint32_t nowMs = millis();
          if (static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0) break;
          const std::uint32_t remainingMs = request.deadlineMs - nowMs;
          const TickType_t waitTicks = std::max<TickType_t>(1U, pdMS_TO_TICKS(remainingMs));
          if (xQueueReceive(pairingPersistenceDecisionQueue, &decision, waitTicks) != pdTRUE) break;
          if (decision.exchangeRequestId != request.exchangeRequestId) continue;
          commitAuthorized = decision.commit &&
              static_cast<std::int32_t>(millis() - request.deadlineMs) < 0;
          break;
        }
      }
    }

    if (commitAuthorized && request.deliverToken) {
      PairingExchangeResponse provisional{};
      provisional.token = request.token;
      provisional.requestId = request.exchangeRequestId;
      provisional.stage = PairingExchangeResponse::Stage::Provisional;
      provisional.success = true;
      provisionalDelivered = xQueueSend(
          pairingExchangeResponseQueue, &provisional,
          pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) == pdTRUE;
      securelyClear(provisional.token);
    }
    if (commitAuthorized && provisionalDelivered &&
        static_cast<std::int32_t>(millis() - request.deadlineMs) < 0) {
      promoted = promotePairingTransaction();
    }
    if (promoted) {
      handedOff = markPairingTransactionHandedOff();
      storageValid = handedOff;
      if (handedOff && request.deliverToken) {
        PairingExchangeResponse committed{};
        committed.requestId = request.exchangeRequestId;
        committed.stage = PairingExchangeResponse::Stage::Final;
        committed.success = true;
        delivered = xQueueSend(
            pairingExchangeResponseQueue, &committed,
            pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) == pdTRUE;
      } else if (handedOff) {
        delivered = true;
      }
    }
    if (delivered && handedOff) {
      (void)finishPairingTransaction();
    }

    if (!delivered && staged) {
      storageValid = rollbackPairingTransaction();
    }
    if (!delivered && request.deliverToken) {
      PairingExchangeResponse response{};
      response.requestId = request.exchangeRequestId;
      response.stage = PairingExchangeResponse::Stage::Final;
      response.success = false;
      (void)xQueueSend(pairingExchangeResponseQueue, &response,
                       pdMS_TO_TICKS(kWorkerResultSendTimeoutMs));
    }

    PairingPersistenceResult finalResult{};
    finalResult.stage = PairingPersistenceStage::Final;
    finalResult.previous = request.previous;
    finalResult.candidate = request.candidate;
    finalResult.revokedClientId = request.revokedClientId;
    finalResult.exchangeRequestId = request.exchangeRequestId;
    finalResult.deadlineMs = request.deadlineMs;
    finalResult.success = delivered;
    finalResult.storageValid = storageValid;
    finalResult.deliverToken = request.deliverToken;
    const bool finalResultDelivered = xQueueSend(
        pairingPersistenceResultQueue, &finalResult,
        pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) == pdTRUE;
    if (!finalResultDelivered) latchWorkerDeliveryFailure(kPairingWorkerFailure);

    securelyClear(request.token);
    request.previous.clearSensitive();
    request.candidate.clearSensitive();
    finalResult.previous.clearSensitive();
    finalResult.candidate.clearSensitive();
  }
}

bool restorePairingClients() {
  if (!recipeStorageReady) return false;
  std::array<std::uint8_t, coffeeroast::kPairingClientRecordCapacity> record{};
  coffeeroast::PairingClientRegistry restored{};
  const std::size_t recordSize = preferences.getBytesLength(kPairingClientsPreferenceKey);
  const bool loaded = recordSize > 0U && recordSize <= coffeeroast::kPairingClientRecordCapacity &&
      preferences.getBytes(kPairingClientsPreferenceKey, record.data(), record.size()) == recordSize &&
      coffeeroast::decodePairingClientRecord(record.data(), recordSize, restored);
  if (loaded) {
    pairingClients.clearSensitive();
    pairingClients = restored;
  }
  securelyClearBytes(record);
  restored.clearSensitive();
  return loaded;
}

bool hashPairingSecret(const char* secret, std::size_t length,
                       std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize>& hash) {
  return secret != nullptr && std::strlen(secret) == length &&
         mbedtls_sha256(reinterpret_cast<const unsigned char*>(secret), length, hash.data(), 0) == 0;
}

void clearPairingCode() {
  securelyClearBytes(pairingCodeHash);
  pairingCodeExpiresMs = 0U;
  pairingCodeAttempts = 0U;
  pairingCodeActive = false;
}

bool restartWifiStationDriver() {
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    // Keep the Arduino/IDF STA netif alive. Destroying it with wifiOff=true and
    // immediately recreating it can leave an associated S3 station with a stale,
    // non-ARP-capable lwIP interface after OTA/runtime reconnects.
    (void)WiFi.disconnect(false, true);
    const std::uint32_t disconnectStartedMs = millis();
    while (WiFi.status() == WL_CONNECTED && millis() - disconnectStartedMs < 2'000U) {
      delay(10U);
    }
    if (WiFi.status() == WL_CONNECTED) return false;
  }
  if (WiFi.getMode() != WIFI_MODE_STA) {
    if (!WiFi.mode(WIFI_STA)) return false;
    const std::uint32_t stationStartedMs = millis();
    while (WiFi.getMode() != WIFI_MODE_STA && millis() - stationStartedMs < 2'000U) {
      delay(10U);
    }
  }
  return WiFi.getMode() == WIFI_MODE_STA && WiFi.setSleep(false);
}

void connectWifi(const coffeeroast::WifiCredentials& credentials) {
  if (!restartWifiStationDriver()) {
    return;
  }
  WiFi.setHostname(wifiHostname);
  if (credentials.passphrase[0] == '\0') {
    WiFi.begin(credentials.ssid.data());
  } else {
    WiFi.begin(credentials.ssid.data(), credentials.passphrase.data());
  }
}

void forceSafePins() {
  fanOutputDemandPercent = 0.0F;
  fanAppliedPercent = 0.F;
  fanRampedPercent = 0.F;
  analogWrite(kPwmFanPin, 0);
  if (escPwmAttached) ledcWrite(kEscSignalPin, 0U);
  writeHeaterOutput(false, 0.0F, "protection");
  digitalWrite(kPwmFanPin, LOW);
  digitalWrite(kEscSignalPin, LOW);
}

void updateTemperature(std::uint32_t nowMs) {
  if (nowMs - lastTemperatureMs < kTemperaturePeriodMs) {
    return;
  }
  lastTemperatureMs = nowMs;
  rawTemperatureC = thermocouple.readCelsius();
  temperatureC = coffeeroast::correctTemperature(rawTemperatureC, temperatureFactorMilli);
}

void writeEscPercent(float percent) {
  const std::uint32_t maximumDuty = (1UL << kEscPwmResolutionBits) - 1UL;
  const std::uint32_t periodUs = 1'000'000U / kEscPwmFrequencyHz;
  const auto duty = coffeeroast::fanEscDuty(percent, confirmedFanLimit,
      kEscMinimumPulseUs, kEscMaximumPulseUs, periodUs, maximumDuty);
  ledcWrite(kEscSignalPin, duty);
  const double pulseUs = static_cast<double>(duty) * periodUs / maximumDuty;
  fanAppliedPercent = std::max(0.F, static_cast<float>((pulseUs - kEscMinimumPulseUs) *
      100.0 / (kEscMaximumPulseUs - kEscMinimumPulseUs)));
}

float configuredFanCeilingPercent() {
  return coffeeroast::fanLimitPercent(confirmedFanLimit);
}

coffeeroast::CalibrationConfig calibrationConfigWithFanCeiling() {
  coffeeroast::CalibrationConfig config{};
  config.maximumFanPercent = configuredFanCeilingPercent();
  return config;
}

bool configureFanOutputMode(coffeeroast::FanControlMode requestedMode) {
  if (!validFanControlMode(requestedMode) || fanAppliedPercent != 0.F || fanRampedPercent != 0.F) return false;

  // Break-before-make: both physical paths are forced inactive before the
  // selected path is configured. The ESC receives minimum throttle only in
  // ESC mode; in transistor mode its signal pin is detached and held LOW.
  analogWrite(kPwmFanPin, 0);
  if (escPwmAttached) {
    writeEscPercent(0.0F);
    ledcDetach(kEscSignalPin);
    escPwmAttached = false;
  }
  pinMode(kPwmFanPin, OUTPUT);
  pinMode(kEscSignalPin, OUTPUT);
  digitalWrite(kPwmFanPin, LOW);
  digitalWrite(kEscSignalPin, LOW);

  if (requestedMode == coffeeroast::FanControlMode::EscServoPwmOpenLoop) {
    if (!ledcAttach(kEscSignalPin, kEscPwmFrequencyHz, kEscPwmResolutionBits)) {
      digitalWrite(kEscSignalPin, LOW);
      return false;
    }
    escPwmAttached = true;
    writeEscPercent(0.0F);
  } else {
    analogWriteFrequency(kPwmFanPin, kFanPwmFrequencyHz);
    analogWriteResolution(kPwmFanPin, kFanPwmResolutionBits);
    analogWrite(kPwmFanPin, 0);
  }
  fanControlMode = requestedMode;
  return true;
}

void updateFan(float requestedPercent, std::uint32_t deltaMs) {
  const float rampPercentPerSecond =
      fanControlMode == coffeeroast::FanControlMode::EscServoPwmOpenLoop
          ? kEscFanRampPercentPerSecond : kPwmFanRampPercentPerSecond;
  const float maximumStep = rampPercentPerSecond * static_cast<float>(deltaMs) / 1000.F;
  const float ceiling = configuredFanCeilingPercent();
  const float target = coffeeroast::clampFanOutput(requestedPercent, ceiling);
  fanOutputDemandPercent = target;
  fanRampedPercent = coffeeroast::clampFanOutput(fanRampedPercent, ceiling);
  if (fanRampedPercent < target) fanRampedPercent = std::min(target, fanRampedPercent + maximumStep);
  else if (fanRampedPercent > target) fanRampedPercent = std::max(target, fanRampedPercent - maximumStep);
  fanRampedPercent = coffeeroast::clampFanOutput(fanRampedPercent, ceiling);
  if (fanControlMode == coffeeroast::FanControlMode::EscServoPwmOpenLoop) {
    writeEscPercent(fanRampedPercent);
  } else {
    const auto duty = coffeeroast::fanPwmDuty(fanRampedPercent, confirmedFanLimit);
    analogWrite(kPwmFanPin, duty);
    fanAppliedPercent = static_cast<float>(duty) * 100.F / 255.F;
  }
}

void applyOutput(const coffeeroast::OutputSnapshot& output, std::uint32_t deltaMs) {
  (void)calibrationHeaterWindow.update(0U, 0.0F, false);
  if (escDebugIsActive()) {
    fanOutputDemandPercent = 0.0F;
    fanAppliedPercent = 0.0F;
    analogWrite(kPwmFanPin, 0);
    writeHeaterOutput(false, 0.0F, "protection");
    return;
  }
  updateFan(output.fanDemandPercent, deltaMs);
  const bool heatAllowed = output.state == coffeeroast::RoastState::Roasting &&
                           output.fault == coffeeroast::FaultCode::None && output.heaterOn &&
                           controller.fanLimitConfigured() &&
                           configuredFanCeilingPercent() >= storedCalibration.fan.minimumFanPercent &&
                           coffeeroast::fanAppliedMeetsMinimum(
                               fanAppliedPercent, storedCalibration.fan.minimumFanPercent);
  writeHeaterOutput(heatAllowed, output.heaterDemandPercent, "controller");
}

bool calibrationOwnsOutputs() {
  const auto phase = calibrationRunner.phase();
  return calibrationRunner.active() ||
         calibrationRunner.requiresCooling() ||
         (calibrationRunner.mode() == coffeeroast::CalibrationMode::ThermalStep &&
          (phase == coffeeroast::CalibrationPhase::Failed ||
           phase == coffeeroast::CalibrationPhase::Aborted));
}

constexpr std::uint32_t kEscDebugBitTimeUs = 52U;
constexpr std::uint32_t kEscDebugFirstByteTimeoutUs = 250'000U;
constexpr std::uint32_t kEscDebugInterByteTimeoutUs = 3'000U;

void escDebugWriteByte(std::uint8_t) {
  // Disabled: no raw ESC signal may bypass the absolute fan ceiling.
  digitalWrite(kEscSignalPin, LOW);
}

bool escDebugReadByte(std::uint8_t& value, std::uint32_t timeoutUs) {
  const std::int64_t deadline = esp_timer_get_time() + timeoutUs;
  while (digitalRead(kEscSignalPin) != LOW) {
    if (esp_timer_get_time() >= deadline) return false;
  }
  noInterrupts();
  delayMicroseconds(kEscDebugBitTimeUs + kEscDebugBitTimeUs / 2U);
  std::uint8_t received = 0U;
  for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
    if (digitalRead(kEscSignalPin) != LOW) {
      received |= static_cast<std::uint8_t>(1U << bit);
    }
    delayMicroseconds(kEscDebugBitTimeUs);
  }
  const bool stopBitHigh = digitalRead(kEscSignalPin) != LOW;
  interrupts();
  if (!stopBitHigh) return false;
  value = received;
  return true;
}

coffeeroast::EscProbeResult runEscArmBootloaderProbe() {
  // Raw bootloader signalling is disabled without independently proved motor-power isolation.
  return {};
}

void escDebugTaskEntry(void*) {
  for (;;) {
    std::uint8_t request = 0U;
    if (xQueueReceive(escDebugRequestQueue, &request, portMAX_DELAY) != pdTRUE) continue;
    EscDebugTaskResult completed{};
    completed.outputRestored = true; // no output or mux state was touched
    if (xQueueSend(escDebugResultQueue, &completed,
                   pdMS_TO_TICKS(kWorkerResultSendTimeoutMs)) != pdTRUE)
      latchWorkerDeliveryFailure(kEscDebugWorkerFailure);
  }
}

bool escIdentificationAllowed() {
  // ESC bitbanging is NOT a bounded throttle signal. No power-isolation proof
  // exists on this board, so raw diagnostic/programming output stays disabled.
  return false;
}

void processEscDebugResult() {
  if (escDebugResultQueue == nullptr) return;
  EscDebugTaskResult completed{};
  while (xQueueReceive(escDebugResultQueue, &completed, 0U) == pdTRUE) {
    if (!completed.outputRestored) {
      controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
      forceSafePins();
    } else {
      setEscDebugActive(false);
    }
    const auto& identity = completed.identity;
    const bool identified = identity.status == coffeeroast::EscProbeStatus::ArmBootloader;
    serialOutput.print("{\"kind\":\"esc.identify\",\"ok\":");
    serialOutput.print(identified && completed.outputRestored ? "true" : "false");
    serialOutput.print(",\"readOnly\":true,\"status\":\"");
    serialOutput.print(coffeeroast::escProbeStatusName(identity.status));
    serialOutput.print("\",\"signature\":\"");
    if (identified) {
      if (identity.signature[0] < 0x10U) serialOutput.print('0');
      serialOutput.print(identity.signature[0], HEX);
      if (identity.signature[1] < 0x10U) serialOutput.print('0');
      serialOutput.print(identity.signature[1], HEX);
    }
    serialOutput.print("\",\"bootVersion\":");
    serialOutput.print(identity.bootVersion);
    serialOutput.print(",\"bootPages\":");
    serialOutput.print(identity.bootPages);
    serialOutput.print(",\"responseBytes\":");
    serialOutput.print(identity.responseLength);
    serialOutput.print(",\"raw\":\"");
    for (std::size_t index = 0U; index < identity.responseLength; ++index) {
      if (identity.response[index] < 0x10U) serialOutput.print('0');
      serialOutput.print(identity.response[index], HEX);
    }
    serialOutput.print('"');
    serialOutput.print(",\"outputRestored\":");
    serialOutput.print(completed.outputRestored ? "true" : "false");
    serialOutput.println("}");
  }
}

void applyCalibrationOutput(const coffeeroast::CalibrationControl& output,
                            std::uint32_t nowMs, std::uint32_t deltaMs) {
  if (escDebugIsActive()) {
    fanOutputDemandPercent = 0.0F;
    fanAppliedPercent = 0.0F;
    analogWrite(kPwmFanPin, 0);
    writeHeaterOutput(false, 0.0F, "protection");
    return;
  }
  updateFan(output.fanDemandPercent, deltaMs);
  const float demand = clampPercent(output.heaterDemandPercent);
  const bool heatAllowed = output.phase == coffeeroast::CalibrationPhase::Heating &&
                           calibrationRunner.error() == coffeeroast::CalibrationError::None &&
                           kOpenLoopHeatingAllowed &&
                           currentSensorOk(nowMs) && demand > 0.0F && demand <= 50.0F &&
                           controller.fanLimitConfigured() &&
                           configuredFanCeilingPercent() >= storedCalibration.fan.minimumFanPercent &&
                           coffeeroast::fanAppliedMeetsMinimum(
                               fanAppliedPercent, storedCalibration.fan.minimumFanPercent);
  const bool heaterOn = calibrationHeaterWindow.update(nowMs, demand, heatAllowed);
  writeHeaterOutput(heaterOn, demand, "diagnostic");
}

bool currentSensorOk(std::uint32_t nowMs) {
  const auto frame = sensors(nowMs);
  return frame.temperatureValid && frame.temperatureAgeMs <= controllerConfig().temperatureStaleMs &&
         controller.snapshot().fault != coffeeroast::FaultCode::SensorInvalid &&
         controller.snapshot().fault != coffeeroast::FaultCode::SensorStale;
}

std::uint32_t mixProfileReportId(std::uint32_t hash, std::uint32_t value) {
  for (std::uint8_t byte = 0U; byte < 4U; ++byte) {
    hash ^= static_cast<std::uint8_t>(value >> (byte * 8U));
    hash *= 16'777'619U;
  }
  return hash;
}

std::uint32_t makeProfileCalibrationReportId() {
  std::uint32_t hash = 2'166'136'261U;
  hash = mixProfileReportId(hash,
      static_cast<std::uint32_t>(profileCalibrationSession.runId));
  hash = mixProfileReportId(hash,
      static_cast<std::uint32_t>(profileCalibrationSession.runId >> 32U));
  hash = mixProfileReportId(hash, profileCalibrationSession.recipeRevision);
  hash = mixProfileReportId(hash,
      static_cast<std::uint32_t>(profileCalibrationReport.summary.receivedSamples));
  hash = mixProfileReportId(hash, profileCalibrationReport.warnings);
  std::uint32_t pidBits = 0U;
  std::memcpy(&pidBits, &profileCalibrationReport.proposedPid.kp, sizeof(pidBits));
  hash = mixProfileReportId(hash, pidBits);
  std::memcpy(&pidBits, &profileCalibrationReport.proposedPid.ki, sizeof(pidBits));
  hash = mixProfileReportId(hash, pidBits);
  std::memcpy(&pidBits, &profileCalibrationReport.proposedPid.kd, sizeof(pidBits));
  hash = mixProfileReportId(hash, pidBits);
  return hash == 0U ? 1U : hash;
}

coffeeroast::PidConfig effectiveMachinePid() {
  return coffeeroast::machinePidOrDefault(storedCalibration);
}

bool samePidConfig(const coffeeroast::PidConfig& left,
                   const coffeeroast::PidConfig& right) {
  constexpr float kTolerance = 0.000002F;
  return std::fabs(left.kp - right.kp) <= kTolerance &&
      std::fabs(left.ki - right.ki) <= kTolerance &&
      std::fabs(left.kd - right.kd) <= kTolerance &&
      std::fabs(left.derivativeFilter - right.derivativeFilter) <= kTolerance &&
      left.futureMs == right.futureMs &&
      std::fabs(left.integralMin - right.integralMin) <= 0.002F &&
      std::fabs(left.integralMax - right.integralMax) <= 0.002F;
}

bool makeProfileProposalCalibration(CalibrationPersistenceRecord& record) {
  if (!profileCalibrationReport.valid ||
      !profileCalibrationReport.proposalAvailable) return false;
  record = validCalibrationRecord(storedCalibration)
      ? storedCalibration : CalibrationPersistenceRecord{};
  if (!validCalibrationRecord(storedCalibration)) {
    record.fan = coffeeroast::BatchFanCalibration{true, 100U, 70.0F};
  }
  auto& report = record.report;
  report.valid = true;
  report.mode = coffeeroast::CalibrationMode::ThermalStep;
  report.sampleCount = std::max<std::size_t>(1U, std::min<std::size_t>(
      coffeeroast::CalibrationRunner::kMaximumSamples,
      profileCalibrationReport.summary.analyzedSamples));
  report.baselineTemperatureC = profileCalibrationReport.summary.baselineTemperatureC;
  report.peakTemperatureC = profileCalibrationReport.summary.peakTemperatureC;
  report.deadTimeMs = profileCalibrationReport.model.deadTimeMs;
  report.fanRampMs = 0U;
  report.heatingRateCPerMin = 0.0F;
  report.processGainCPerPercent =
      profileCalibrationReport.model.heaterGainCPerPercent;
  report.suggestedPid = profileCalibrationReport.proposedPid;
  return validCalibrationRecord(record);
}

void finalizeProfileCalibrationAtControlEnd(
    const coffeeroast::ActiveRunContext&, std::uint32_t deviceTimeMs,
    const coffeeroast::OutputSnapshot& snapshot,
    const coffeeroast::SensorFrame& sensorFrame,
    coffeeroast::RoastLogEndReason) {
  if (!profileCalibrationSessionActive || profileCalibrationFinalized) return;
  coffeeroast::CalibrationTraceSample sample{};
  sample.deviceTimeMs = deviceTimeMs;
  sample.targetC = snapshot.targetC;
  sample.temperatureC = snapshot.temperatureC;
  sample.heaterDemandPercent = snapshot.heaterDemandPercent;
  sample.fanDemandPercent = snapshot.fanDemandPercent;
  sample.fanAppliedPercent = sensorFrame.fanAppliedPercent;
  sample.state = snapshot.state;
  sample.fault = snapshot.fault;
  sample.sensorOk = sensorFrame.temperatureValid &&
      sensorFrame.temperatureAgeMs <= controllerConfig().temperatureStaleMs;
  sample.controlEnd = true;
  sample.paused = snapshot.state == coffeeroast::RoastState::Paused;
  (void)profileCalibrationAccumulator.add(sample);
  (void)coffeeroast::analyzeProfileCalibration(
      profileCalibrationAccumulator, profileCalibrationAnalysisConfig,
      profileCalibrationReport);
  profileCalibrationReportId =
      profileCalibrationReport.valid && profileCalibrationReport.proposalAvailable
          ? makeProfileCalibrationReportId() : 0U;
  profileCalibrationFinalized = true;
  profileCalibrationSessionActive = false;
  profileCalibrationSession.status =
      profileCalibrationReport.valid && profileCalibrationReport.proposalAvailable
          ? coffeeroast::ProfileCalibrationSessionStatus::Result
          : coffeeroast::ProfileCalibrationSessionStatus::Rejected;
}

bool enqueueControlEndForActiveRun(std::uint32_t nowMs,
                                   coffeeroast::RoastLogEndReason reason) {
  if (!activeRunContextValid || reason == coffeeroast::RoastLogEndReason::None) return false;
  if (controlEndQueuedForRun) return true;
  if (!controlEndPending) {
    pendingControlEndDeviceTimeMs = nowMs;
    pendingControlEndSnapshot = controller.snapshot();
    if (!isActiveRunState(pendingControlEndSnapshot.state)) return false;
    pendingControlEndSensors = sensors(nowMs);
    pendingControlEndFanAppliedPercent = fanAppliedPercent;
    pendingControlEndReason = reason;
    controlEndPending = true;
  }
  const bool accepted = roastLogStore.enqueueControlEnd(
      pendingControlEndDeviceTimeMs, pendingControlEndSnapshot,
      pendingControlEndFanAppliedPercent,
      pendingControlEndSensors.temperatureValid &&
          pendingControlEndSensors.temperatureAgeMs <= controllerConfig().temperatureStaleMs,
      pendingControlEndReason);
  if (!accepted) return false;
  controlEndQueuedForRun = true;
  controlEndPending = false;
  if (controlEndFinalizer != nullptr) {
    controlEndFinalizer(activeRunContext, pendingControlEndDeviceTimeMs,
                       pendingControlEndSnapshot, pendingControlEndSensors,
                       pendingControlEndReason);
  }
  return true;
}

void updateMqttTelemetry(std::uint32_t nowMs) {
  if (!mqttBridge.enabled() || nowMs - lastMqttTelemetryMs < 500U) return;
  lastMqttTelemetryMs = nowMs;
  const auto output = liveOutputSnapshot(nowMs);
  MqttTelemetry telemetry{};
  telemetry.sequence = ++mqttTelemetrySequence;
  telemetry.deviceTimeMs = nowMs;
  telemetry.temperatureC = output.temperatureC;
  telemetry.targetC = output.targetC;
  telemetry.heaterPermille = static_cast<std::uint16_t>(
      std::clamp(output.heaterDemandPercent, 0.0F, 100.0F) * 10.0F + 0.5F);
  telemetry.heaterOn = output.heaterOn;
  telemetry.fanPermille = static_cast<std::uint16_t>(
      std::clamp(fanAppliedPercent, 0.0F, 100.0F) * 10.0F + 0.5F);
  telemetry.wifiRssi = WiFi.status() == WL_CONNECTED
      ? static_cast<std::int16_t>(WiFi.RSSI()) : static_cast<std::int16_t>(0);
  telemetry.sensorOk = currentSensorOk(nowMs);
  std::snprintf(telemetry.state.data(), telemetry.state.size(), "%s",
                coffeeroast::stateName(output.state));
  std::snprintf(telemetry.fault.data(), telemetry.fault.size(), "%s",
                coffeeroast::faultName(output.fault));
  mqttBridge.update(telemetry);
  networkApi.updateMqttStatus(mqttConfig, mqttBridge.enabled(), mqttBridge.connected(),
                              mqttPersistencePending);
}

bool recoveryApAllowsControl(bool usbSelfRequest) {
  return !recoveryApActive || (recoveryApAutomatic && usbSelfRequest);
}

bool beginLoggedRun(std::uint32_t nowMs, bool usbSelfRequest) {
  if (!controller.fanLimitConfigured() || fanLimitPersistencePending ||
      configuredFanCeilingPercent() < storedCalibration.fan.minimumFanPercent) return false;
  if (!temperatureConfigValid || temperatureWritePending) return false;
  if (!recoveryApAllowsControl(usbSelfRequest) || recoveryApStartPending ||
      recoveryCandidateStartPending ||
      recoveryWifiTransitionPending || wifiTestPending || wifiCandidateStartPending || wifiScanPending ||
      recipeMutationBusy() || pairingPersistencePending || wifiPersistencePending ||
      calibrationPersistencePending || runStartPersistencePending ||
      runClearPersistencePending ||
      runPersistenceRequestQueue == nullptr || runPersistenceTaskHandle == nullptr) return false;
  if (activeRunContextValid || runFinishQueued) return false;
  // Reapply the durable machine/batch baseline at every transactional start.
  // This also heals a previously deferred runtime apply without ever changing
  // the active run's airflow reference underneath it.
  if (validCalibrationRecord(storedCalibration) &&
      !controller.setBatchBaseFanPercent(
          profileCalibrationStartPending ? profileCalibrationPendingFanPercent :
          coffeeroast::scaledBatchFanPercent(storedCalibration.fan,
                                             selectedBatchMassG))) {
    return false;
  }
  if (!controller.setNormalCoolingFanBatchMass(selectedBatchMassG,
      storedCalibration.fan.anchorBeanMassG)) return false;
  RunPersistenceRequest request{};
  request.action = RunPersistenceAction::PersistStart;
  request.requestId = allocateRunPersistenceRequestId();
  if (!createActiveRunContext(nowMs, request.context) ||
      xQueueSend(runPersistenceRequestQueue, &request, 0U) != pdTRUE) return false;
  runStartPersistencePending = true;
  pendingRunStartRequestId = request.requestId;
  return true;
}

void rejectProfileCalibrationStart(const CalibrationConfirmations& confirmations,
                                   std::uint32_t nowMs) {
  profileCalibrationStartPending = false;
  profileCalibrationSessionActive = false;
  profileCalibrationSession = {};
  profileCalibrationSession.status = coffeeroast::ProfileCalibrationSessionStatus::Rejected;
  profileCalibrationSession.recipeId = confirmations.activeRecipeId;
  profileCalibrationSession.recipeRevision = confirmations.activeRecipeRevision;
  profileCalibrationSession.startDeviceTimeMs = nowMs;
  profileCalibrationSession.startPid = profileCalibrationPendingStartPid;
  profileCalibrationReport = {};
  profileCalibrationReportId = 0U;
  profileCalibrationReport.reject = coffeeroast::PidAnalysisReject::InvalidConfig;
}

bool beginProfileCalibrationRun(const CalibrationApiRequest& request,
                                std::uint32_t nowMs) {
  const auto& confirmations = request.confirmations;
  const auto state = controller.snapshot().state;
  const auto frame = sensors(nowMs);
  const auto logStatus = roastLogStore.status();
  if (profileCalibrationStartPending || profileCalibrationSessionActive ||
      profileCalibrationSession.status ==
          coffeeroast::ProfileCalibrationSessionStatus::RunningProfile ||
      profileCalibrationSession.status ==
          coffeeroast::ProfileCalibrationSessionStatus::Analyzing ||
      activeRunContextValid || runStartPersistencePending || runClearPersistencePending ||
      state != coffeeroast::RoastState::Ready || !recipeLoaded || activeRecipeId[0] == '\0' ||
      !confirmations.operatorConfirmed || !confirmations.roasterPrepared ||
      !confirmations.ventilationReady || !confirmations.emergencyStopReachable ||
      !confirmations.profileCalibration ||
      !coffeeroast::validBatchMassG(confirmations.beanMassG) ||
      !validCalibrationRecord(storedCalibration) ||
      (confirmations.profileFanPresent &&
       (!std::isfinite(confirmations.fanPercent) || confirmations.fanPercent < 5.0F ||
        confirmations.fanPercent > configuredFanCeilingPercent())) ||
      confirmations.activeRecipeId != activeRecipeId ||
      confirmations.activeRecipeRevision == 0U ||
      confirmations.activeRecipeRevision != activeRecipe.revision ||
      !recipeStorageReady || !recipeStore.healthy() || !logStatus.mounted ||
      !logStatus.taskReady || !logStatus.recoveryOk || !logStatus.writeHealthy ||
      logStatus.active || logStatus.criticalPending || recipeMutationBusy() ||
      pairingPersistencePending || wifiPersistencePending || wifiTestPending || wifiScanPending ||
      recoveryApActive || recoveryApStartPending || recoveryApStopPending ||
      recoveryCandidateStartPending || recoveryWifiTransitionPending ||
      wifiCandidateStartPending || wifiCandidatePending || calibrationPersistencePending ||
      calibrationRunner.active() || otaActive || otaRebootPending ||
      !kOpenLoopHeatingAllowed ||
      !currentSensorOk(nowMs) || !frame.temperatureValid || !std::isfinite(frame.temperatureC) ||
      frame.temperatureC > coffeeroast::CalibrationConfig{}.maximumStartTemperatureC) {
    rejectProfileCalibrationStart(confirmations, nowMs);
    return false;
  }
  if (recipeStore.get(activeRecipeId.data(), profileCalibrationRecipeScratch) !=
          RecipeStoreResult::Ok ||
      profileCalibrationRecipeScratch.revision != confirmations.activeRecipeRevision ||
      profileCalibrationRecipeScratch.revision != activeRecipe.revision) {
    rejectProfileCalibrationStart(confirmations, nowMs);
    return false;
  }
  profileCalibrationPendingStartPid = {};
  if (!loadControllerRecipeWithMachineCalibration(
          profileCalibrationRecipeScratch, storedCalibration,
          &profileCalibrationPendingStartPid)) {
    rejectProfileCalibrationStart(confirmations, nowMs);
    return false;
  }
  // Run-local selection: never overwrite the durable reference or normal batch choice.
  profileCalibrationPendingMassG = confirmations.beanMassG;
  profileCalibrationPendingFanPercent = confirmations.profileFanPresent
      ? confirmations.fanPercent
      : coffeeroast::scaledBatchFanPercent(storedCalibration.fan, confirmations.beanMassG);
  profileCalibrationPendingRecipeId = confirmations.activeRecipeId;
  profileCalibrationPendingRecipeRevision = confirmations.activeRecipeRevision;
  profileCalibrationStartPending = true;
  if (!beginLoggedRun(nowMs, request.confirmations.usbSelfRequest)) {
    rejectProfileCalibrationStart(confirmations, nowMs);
    return false;
  }
  return true;
}

void recordProfileCalibrationSample(std::uint32_t nowMs,
                                    const coffeeroast::OutputSnapshot& output) {
  if (!profileCalibrationSessionActive || profileCalibrationFinalized ||
      profileCalibrationAccumulator.controlEnded()) return;
  const auto frame = sensors(nowMs);
  coffeeroast::CalibrationTraceSample sample{};
  sample.deviceTimeMs = nowMs;
  sample.targetC = output.targetC;
  sample.temperatureC = output.temperatureC;
  sample.heaterDemandPercent = output.heaterDemandPercent;
  sample.fanDemandPercent = output.fanDemandPercent;
  sample.fanAppliedPercent = frame.fanAppliedPercent;
  sample.state = output.state;
  sample.fault = output.fault;
  sample.sensorOk = frame.temperatureValid &&
      frame.temperatureAgeMs <= controllerConfig().temperatureStaleMs;
  sample.paused = output.state == coffeeroast::RoastState::Paused;
  (void)profileCalibrationAccumulator.add(sample);
}

void processRunPersistenceResults(std::uint32_t nowMs) {
  if (runPersistenceResultQueue == nullptr) return;
  RunPersistenceResult result{};
  while (xQueueReceive(runPersistenceResultQueue, &result, 0U) == pdTRUE) {
    if (result.action == RunPersistenceAction::PersistStart) {
      if (!runStartPersistencePending || result.requestId != pendingRunStartRequestId) continue;
      runStartPersistencePending = false;
      pendingRunStartRequestId = 0U;
      if (!result.success) {
        if (profileCalibrationStartPending) {
          profileCalibrationStartPending = false;
          profileCalibrationSessionActive = false;
          profileCalibrationSession = {};
          profileCalibrationSession.status =
              coffeeroast::ProfileCalibrationSessionStatus::Rejected;
          profileCalibrationSession.recipeId = profileCalibrationPendingRecipeId;
          profileCalibrationSession.recipeRevision = profileCalibrationPendingRecipeRevision;
          profileCalibrationSession.startPid = profileCalibrationPendingStartPid;
          profileCalibrationSession.startDeviceTimeMs = nowMs;
          profileCalibrationReport = {};
          profileCalibrationReportId = 0U;
          profileCalibrationReport.reject =
              coffeeroast::PidAnalysisReject::InvalidConfig;
        }
        printRunStartEvent(false, "RUN_CONTEXT_PERSIST_FAILED");
        continue;
      }
      activeRunContext = result.context;
      activeRunContextValid = true;
      interruptedRunRecovery = false;
      runFinishQueued = false;
      pendingRunEndReason = coffeeroast::RoastLogEndReason::None;
      pendingSafetyEvent = false;
      controlEndQueuedForRun = false;
      controlEndPending = false;
      pendingControlEndDeviceTimeMs = 0U;
      pendingControlEndSnapshot = {};
      pendingControlEndSensors = {};
      pendingControlEndFanAppliedPercent = 0.0F;
      pendingControlEndReason = coffeeroast::RoastLogEndReason::None;
      if (static_cast<std::uint32_t>(nowMs - lastControlMs) > kControlLoopStallMs) {
        activeRunClearPending = true;
        (void)requestActiveRunClear();
        printRunStartEvent(false, "RUN_START_CONTROL_STALE");
        continue;
      }
      const bool controllerStarted = controller.start(nowMs);
      const auto appliedControllerConfig = controllerConfig();
      const bool loggerStarted = controllerStarted &&
          roastLogStore.beginRunWithProvenance(
              result.context, controller.snapshot(), currentSensorOk(nowMs),
              kFirmwareVersion, activeRecipeId.data(), activeControllerPid,
              appliedControllerConfig.thermalControl);
      if (!loggerStarted) {
        if (controllerStarted) (void)controller.stop(nowMs);
        applyOutput(controller.snapshot(), 0U);
        activeRunClearPending = true;
        (void)requestActiveRunClear();
        if (profileCalibrationStartPending) {
          profileCalibrationStartPending = false;
          profileCalibrationSessionActive = false;
          profileCalibrationSession = {};
          profileCalibrationSession.status =
              coffeeroast::ProfileCalibrationSessionStatus::Rejected;
          profileCalibrationSession.recipeId = profileCalibrationPendingRecipeId;
          profileCalibrationSession.recipeRevision = profileCalibrationPendingRecipeRevision;
          profileCalibrationSession.startPid = profileCalibrationPendingStartPid;
          profileCalibrationSession.startDeviceTimeMs = nowMs;
          profileCalibrationReport = {};
          profileCalibrationReportId = 0U;
          profileCalibrationReport.reject =
              coffeeroast::PidAnalysisReject::InvalidConfig;
        }
        printRunStartEvent(false, "RUN_START_FINALIZE_FAILED");
        continue;
      }
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
      networkApi.updateBatchMass(
          profileCalibrationStartPending ? profileCalibrationPendingMassG : selectedBatchMassG,
          profileCalibrationStartPending ? profileCalibrationPendingFanPercent :
          coffeeroast::scaledBatchFanPercent(storedCalibration.fan,
                                            selectedBatchMassG));
#endif
      if (profileCalibrationStartPending) {
        profileCalibrationAccumulator.clear();
        profileCalibrationReport = {};
        profileCalibrationReportId = 0U;
        profileCalibrationAnalysisConfig.currentPid = profileCalibrationPendingStartPid;
        profileCalibrationSession = {};
        profileCalibrationSession.status =
            coffeeroast::ProfileCalibrationSessionStatus::RunningProfile;
        profileCalibrationSession.runId = result.context.runId;
        profileCalibrationSession.recipeId = profileCalibrationPendingRecipeId;
        profileCalibrationSession.recipeRevision = profileCalibrationPendingRecipeRevision;
        profileCalibrationSession.startPid = profileCalibrationPendingStartPid;
        profileCalibrationSession.startDeviceTimeMs = nowMs;
        profileCalibrationSession.supervisionDeadlineMs =
            nowMs + kProfileCalibrationSupervisionGapMs;
        profileCalibrationSession.operatorSupervised = true;
        profileCalibrationSessionActive = true;
        profileCalibrationStartPending = false;
        profileCalibrationFinalized = false;
        profileCalibrationSupervisionExpired = false;
      }
      lastRoastLogSampleMs = nowMs;
      autoStopTriggeredThisRun = false;
      printRunStartEvent(true, "RUN_STARTED");
    } else if (result.action == RunPersistenceAction::Clear) {
      if (!runClearPersistencePending || result.requestId != pendingRunClearRequestId) continue;
      runClearPersistencePending = false;
      pendingRunClearRequestId = 0U;
      if (result.success) {
        clearActiveRunContextState();
        interruptedRunRecovery = false;
      } else {
        activeRunClearPending = true;
      }
    } else if (result.action == RunPersistenceAction::RecoverInterrupted) {
      if (!interruptedRecoveryPersistencePending ||
          result.requestId != pendingInterruptedRecoveryRequestId) {
        continue;
      }
      interruptedRecoveryPersistencePending = false;
      pendingInterruptedRecoveryRequestId = 0U;
      if (result.success) {
        activeRunClearPending = true;
        nextInterruptedRecoveryAttemptMs = 0U;
      } else {
        nextInterruptedRecoveryAttemptMs = nowMs + 5'000U;
      }
    }
  }
}

void processInterruptedRunRecovery(std::uint32_t nowMs) {
  if (!activeRunContextValid || !interruptedRunRecovery) return;
  if (controller.snapshot().state != coffeeroast::RoastState::Fault) {
    controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
    applyOutput(controller.snapshot(), 0U);
    networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                              activeRecipeId.data());
  }
  const auto logStatus = roastLogStore.status();
  if (logStatus.recoveryFinalized) {
    activeRunClearPending = true;
    if (!runClearPersistencePending && !interruptedRecoveryPersistencePending) {
      (void)requestActiveRunClear();
    }
    return;
  }
  if (!interruptedRecoveryPersistencePending && !runClearPersistencePending &&
      static_cast<std::int32_t>(nowMs - nextInterruptedRecoveryAttemptMs) >= 0) {
    (void)requestInterruptedRunRecovery(nowMs);
  }
}

bool finishLoggedRun(std::uint32_t nowMs, coffeeroast::RoastLogEndReason reason,
                     bool includeSafetyEvent) {
  if (!activeRunContextValid || runFinishQueued || reason == coffeeroast::RoastLogEndReason::None) {
    return false;
  }
  if (pendingRunEndReason == coffeeroast::RoastLogEndReason::None ||
      reason == coffeeroast::RoastLogEndReason::Fault) {
    pendingRunEndReason = reason;
  }
  pendingSafetyEvent = pendingSafetyEvent || includeSafetyEvent;
  if (!enqueueControlEndForActiveRun(nowMs, pendingRunEndReason) ||
      !roastLogStore.controlEndPersisted()) {
    return false;
  }
  const auto snapshot = controller.snapshot();
  const bool sensorOk = currentSensorOk(nowMs);
  if (pendingSafetyEvent) {
    if (!roastLogStore.enqueueSafetyEvent(nowMs, snapshot, fanAppliedPercent, sensorOk)) return false;
    pendingSafetyEvent = false;
  }
  if (!roastLogStore.finishRun(nowMs, snapshot, fanAppliedPercent, sensorOk, pendingRunEndReason)) {
    return false;
  }
  runFinishQueued = true;
  pendingRunEndReason = coffeeroast::RoastLogEndReason::None;
  return true;
}

void processRoastLogging(std::uint32_t nowMs, coffeeroast::RoastState previousState,
                         const coffeeroast::OutputSnapshot& output) {
  const bool loggableState = isActiveRunState(output.state) ||
                             output.state == coffeeroast::RoastState::Cooling;
  if (activeRunContextValid && !runFinishQueued && loggableState &&
      static_cast<std::uint32_t>(nowMs - lastRoastLogSampleMs) >= kRoastLogSamplePeriodMs) {
    lastRoastLogSampleMs = nowMs;
    // Called after applyOutput(): persist the post-gate GPIO command, not the
    // controller's pre-adapter heaterOn request. Existing journal format stays intact.
    (void)roastLogStore.enqueueSample(nowMs, liveOutputSnapshot(nowMs),
                                      fanAppliedPercent, currentSensorOk(nowMs));
  }
  if (activeRunContextValid && !runFinishQueued && output.state == coffeeroast::RoastState::Fault &&
      previousState != coffeeroast::RoastState::Fault) {
    (void)finishLoggedRun(nowMs, coffeeroast::RoastLogEndReason::Fault, true);
  } else if (activeRunContextValid && !runFinishQueued &&
             isActiveRunState(previousState) && output.state == coffeeroast::RoastState::Cooling) {
    if (pendingRunEndReason == coffeeroast::RoastLogEndReason::None) {
      pendingRunEndReason = previousState == coffeeroast::RoastState::Paused
          ? coffeeroast::RoastLogEndReason::PauseTimeout
          : coffeeroast::RoastLogEndReason::RecipeCompleted;
    }
  } else if (activeRunContextValid && !runFinishQueued &&
             previousState == coffeeroast::RoastState::Cooling &&
             output.state == coffeeroast::RoastState::Completed) {
    const auto reason = pendingRunEndReason == coffeeroast::RoastLogEndReason::None
        ? coffeeroast::RoastLogEndReason::RecipeCompleted : pendingRunEndReason;
    (void)finishLoggedRun(nowMs, reason, pendingSafetyEvent);
  }
  if (activeRunContextValid && !runFinishQueued && controlEndPending &&
      pendingControlEndReason != coffeeroast::RoastLogEndReason::None) {
    (void)enqueueControlEndForActiveRun(nowMs, pendingControlEndReason);
  }
  if (activeRunContextValid && !runFinishQueued &&
      pendingRunEndReason != coffeeroast::RoastLogEndReason::None &&
      (output.state == coffeeroast::RoastState::Fault ||
       output.state == coffeeroast::RoastState::Completed)) {
    (void)finishLoggedRun(nowMs, pendingRunEndReason, pendingSafetyEvent);
  }

  const auto logStatus = roastLogStore.status();
  if (activeRunContextValid && runFinishQueued && !interruptedRunRecovery &&
      !logStatus.active && !logStatus.criticalPending) {
    runFinishQueued = false;
    activeRunClearPending = true;
  }
  if (activeRunContextValid && activeRunClearPending && !runClearPersistencePending) {
    (void)requestActiveRunClear();
  }
  if (activeRunContextValid && interruptedRunRecovery &&
      output.state == coffeeroast::RoastState::Fault && logStatus.recoveryFinalized) {
    activeRunClearPending = true;
    (void)requestActiveRunClear();
  }
  if (activeRunContextValid && interruptedRunRecovery &&
      previousState == coffeeroast::RoastState::Interrupted &&
      output.state == coffeeroast::RoastState::Completed) {
    activeRunClearPending = true;
    (void)requestActiveRunClear();
  }
}

bool executeNetworkControl(coffeeroast::ControlAction action,
                           bool usbSelfRequest) {
  const std::uint32_t nowMs = millis();
  if (otaActive || otaRebootPending) {
    forceSafePins();
    return action == coffeeroast::ControlAction::Stop;
  }
  if (calibrationOwnsOutputs()) {
    if (action != coffeeroast::ControlAction::Stop) return false;
    calibrationRunner.abort();
    calibrationControl = calibrationRunner.tick(
        nowMs, sensors(nowMs).temperatureC, currentSensorOk(nowMs), fanAppliedPercent);
    writeHeaterOutput(false, 0.0F, "protection");
    networkApi.updateCalibration(
      calibrationRunner,
      validCalibrationRecord(storedCalibration) ? storedCalibration.fan
                                                : coffeeroast::BatchFanCalibration{},
      validCalibrationRecord(storedCalibration) ? storedCalibration.report
                                                : coffeeroast::CalibrationReport{},
      fanControlMode,
      calibrationPersistencePending, calibrationPersistenceFailed);
    return true;
  }
  bool accepted = false;
  switch (action) {
    case coffeeroast::ControlAction::Start:
      if (wifiTestPending || wifiScanPending ||
          controller.snapshot().state != coffeeroast::RoastState::Ready) {
        return false;
      }
      if (recipeLoaded &&
          !loadControllerRecipeWithMachineCalibration(activeRecipe,
                                                       storedCalibration)) {
        return false;
      }
      accepted = beginLoggedRun(nowMs, usbSelfRequest);
      break;
    case coffeeroast::ControlAction::Pause:
      accepted = controller.pause(nowMs);
      break;
    case coffeeroast::ControlAction::Resume: {
      const auto previousState = controller.snapshot().state;
      const auto preResumeReason = controller.controlEndReasonBeforeTick(nowMs, sensors(nowMs));
      if (preResumeReason == coffeeroast::RoastLogEndReason::PauseTimeout) {
        (void)enqueueControlEndForActiveRun(nowMs, preResumeReason);
      }
      accepted = controller.resume(nowMs, sensors(nowMs));
      if (!accepted && previousState == coffeeroast::RoastState::Paused &&
          controller.snapshot().state == coffeeroast::RoastState::Cooling) {
        pendingRunEndReason = coffeeroast::RoastLogEndReason::PauseTimeout;
      }
      break;
    }
    case coffeeroast::ControlAction::Stop:
      if (activeRunContextValid && isActiveRunState(controller.snapshot().state)) {
        (void)enqueueControlEndForActiveRun(nowMs,
                                             coffeeroast::RoastLogEndReason::UserStopped);
      }
      if (controller.stop(nowMs)) {
        pendingRunEndReason = coffeeroast::RoastLogEndReason::UserStopped;
      }
      // STOP is a safety-idempotent command: an already safe/cooling controller
      // has satisfied it and must not answer with a spurious rejection.
      accepted = true;
      break;
    case coffeeroast::ControlAction::Acknowledge:
      if (controller.snapshot().state == coffeeroast::RoastState::Fault &&
          !interruptedRunRecovery && !activeRunClearPending &&
          !interruptedRecoveryPersistencePending) {
        accepted = controller.resetFault(nowMs, sensors(nowMs));
      } else if (controller.snapshot().state == coffeeroast::RoastState::Completed) {
        accepted = controller.acknowledgeCompleted();
      }
      break;
  }
  applyOutput(controller.snapshot(), 0U);
  return accepted;
}

bool handleNetworkControl(coffeeroast::ControlAction action, const char* clientId,
                          std::uint64_t leaseToken, bool usbSelfRequest) {
  if (networkControlQueue == nullptr || networkControlResponseQueue == nullptr ||
      networkControlRpcMutex == nullptr ||
      xSemaphoreTake(networkControlRpcMutex, pdMS_TO_TICKS(550U)) != pdTRUE) {
    return false;
  }
  const auto finish = [](bool result) {
    xSemaphoreGive(networkControlRpcMutex);
    return result;
  };
  if (action != coffeeroast::ControlAction::Stop &&
      (clientId == nullptr || leaseToken == 0U ||
       !coffeeroast::validControlIdentifier(clientId,
                                             coffeeroast::kControlClientIdCapacity))) {
    return finish(false);
  }
  static std::uint32_t nextRequestId = 0U;
  nextRequestId = (nextRequestId + 1U) & 0x7FFFFFFFU;
  if (nextRequestId == 0U) nextRequestId = 1U;
  NetworkControlResponse stale{};
  while (xQueueReceive(networkControlResponseQueue, &stale, 0U) == pdTRUE) {}
  NetworkControlRequest request{};
  request.action = action;
  if (clientId != nullptr) {
    std::strncpy(request.clientId.data(), clientId, request.clientId.size() - 1U);
  }
  request.leaseToken = leaseToken;
  request.usbSelfRequest = usbSelfRequest;
  request.requestId = nextRequestId;
  request.deadlineMs = millis() + 400U;
  if (xQueueSend(networkControlQueue, &request, 0U) != pdTRUE) return finish(false);
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(500U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) return finish(false);
    NetworkControlResponse response{};
    if (xQueueReceive(networkControlResponseQueue, &response, timeout - elapsed) != pdTRUE) {
      return finish(false);
    }
    if (response.requestId == request.requestId) return finish(response.accepted);
  }
}

void processCalibrationRequests(std::uint32_t nowMs) {
  if (calibrationRequestQueue == nullptr || calibrationResponseQueue == nullptr) return;
  CalibrationApiRequest request{};
  if (xQueueReceive(calibrationRequestQueue, &request, 0U) != pdTRUE) return;

  CalibrationApiResponse response{};
  response.requestId = request.requestId;
  const bool expired = static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0;
  if (escDebugIsActive()) {
    writeHeaterOutput(false, 0.0F, "protection");
    response.error = coffeeroast::CalibrationError::ControllerBusy;
  } else if (request.action == CalibrationApiAction::Abort) {
    if (profileCalibrationSessionActive &&
        isActiveRunState(controller.snapshot().state)) {
      (void)enqueueControlEndForActiveRun(
          nowMs, coffeeroast::RoastLogEndReason::UserStopped);
      if (controller.stop(nowMs)) {
        pendingRunEndReason = coffeeroast::RoastLogEndReason::UserStopped;
      }
      applyOutput(controller.snapshot(), 0U);
    } else {
      calibrationRunner.abort();
      fanPreviewActive = false;
      fanPreviewTargetPercent = 0.0F;
      calibrationControl = calibrationRunner.tick(
          nowMs, sensors(nowMs).temperatureC, currentSensorOk(nowMs), fanAppliedPercent);
      writeHeaterOutput(false, 0.0F, "protection");
    }
    response.error = coffeeroast::CalibrationError::None;
  } else if (request.action == CalibrationApiAction::PreviewStop) {
    if (!fanPreviewActive ||
        calibrationRunner.mode() != coffeeroast::CalibrationMode::FanOnly) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else {
      calibrationRunner.abort();
      fanPreviewActive = false;
      fanPreviewTargetPercent = 0.0F;
      calibrationControl = calibrationRunner.tick(
          nowMs, sensors(nowMs).temperatureC, currentSensorOk(nowMs),
          fanAppliedPercent);
      writeHeaterOutput(false, 0.0F, "protection");
      response.error = coffeeroast::CalibrationError::None;
    }
  } else if (expired) {
    response.error = coffeeroast::CalibrationError::ControllerBusy;
  } else if (request.action != CalibrationApiAction::Abort &&
             request.action != CalibrationApiAction::PreviewStop &&
             !networkApi.validateQueuedControl(request.clientId.data(), request.leaseToken)) {
    response.error = coffeeroast::CalibrationError::ControllerBusy;
  } else if (request.action == CalibrationApiAction::FanLimitSave) {
    response.error = queueFanLimitPersistence(request.confirmations.fanLimitCentipercent,
        request.confirmations.expectedFanLimitRevision)
        ? coffeeroast::CalibrationError::None : coffeeroast::CalibrationError::ControllerBusy;
  } else if (request.action == CalibrationApiAction::NormalCoolingFanSave) {
    response.error = queueNormalCoolingFanPersistence(request.confirmations.normalCoolingFanCentipercent,
        request.confirmations.expectedNormalCoolingFanRevision)
        ? coffeeroast::CalibrationError::None : coffeeroast::CalibrationError::InvalidConfig;
  } else if (request.action == CalibrationApiAction::FanSettingsSave) {
    const auto& incoming = request.confirmations.manualCalibration.fan;
    // Merge onto CURRENT state in the loop, never a stale HTTP-side PID copy.
    CalibrationPersistenceRecord record = storedCalibration;
    record.fan = incoming;
    if (!fanMutationAllowed() || incoming.anchorBeanMassG < coffeeroast::kMinimumBatchMassG ||
        incoming.anchorBeanMassG > coffeeroast::kCalibrationAnchorMaximumBeanMassG ||
        request.confirmations.expectedPidVersion != calibrationPersistentState.version ||
        !validCalibrationRecord(record) ||
        (coffeeroast::validFanLimit(confirmedFanLimit) && incoming.minimumFanPercent > configuredFanCeilingPercent())) {
      response.error = coffeeroast::CalibrationError::InvalidConfig;
    } else {
      calibrationPersistenceFailed = false;
      response.error = queueCalibrationPersistenceRecord(record, request.confirmations.fanControlMode)
          ? coffeeroast::CalibrationError::None : coffeeroast::CalibrationError::ControllerBusy;
    }
  } else if ((request.action == CalibrationApiAction::Start ||
              request.action == CalibrationApiAction::PreviewStart ||
              request.action == CalibrationApiAction::PreviewUpdate) &&
             (!coffeeroast::validFanLimit(confirmedFanLimit) || fanLimitPersistencePending ||
              calibrationPersistencePending ||
              ((request.action == CalibrationApiAction::PreviewStart || request.action == CalibrationApiAction::PreviewUpdate)
                  ? request.confirmations.previewFanPercent > configuredFanCeilingPercent()
                  : (!request.confirmations.profileCalibration &&
                     request.confirmations.fanPercent > configuredFanCeilingPercent()) ||
                    (request.confirmations.profileCalibration && request.confirmations.profileFanPresent &&
                     request.confirmations.fanPercent > configuredFanCeilingPercent())))) {
    response.error = coffeeroast::CalibrationError::InvalidConfig;
  } else if (request.action == CalibrationApiAction::TemperatureSave) {
    response.error = queueTemperatureCorrection(request.confirmations.temperatureFactorMilli)
        ? coffeeroast::CalibrationError::None : coffeeroast::CalibrationError::ControllerBusy;
  } else if ((!temperatureConfigValid || temperatureWritePending) &&
             (request.action == CalibrationApiAction::Start || request.action == CalibrationApiAction::PreviewStart)) {
    response.error = coffeeroast::CalibrationError::ControllerBusy;
  } else if (request.action == CalibrationApiAction::AnalyzeLog) {
    const auto state = controller.snapshot().state;
    const bool quiescent =
        (state == coffeeroast::RoastState::Idle ||
         state == coffeeroast::RoastState::Ready ||
         state == coffeeroast::RoastState::Completed) &&
        !profileCalibrationSessionActive && !profileCalibrationStartPending &&
        !activeRunContextValid && !calibrationRunner.active() &&
        !calibrationPersistencePending && !otaActive && !otaRebootPending;
    RoastLogAnalysisRequest analysis{};
    analysis.runId = request.confirmations.analysisRunId;
    if (!quiescent || analysis.runId == 0U ||
        !roastLogStore.requestAnalysis(analysis)) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else {
      profileCalibrationSession = {};
      profileCalibrationSession.status =
          coffeeroast::ProfileCalibrationSessionStatus::Analyzing;
      profileCalibrationSession.runId = analysis.runId;
      profileCalibrationSession.startDeviceTimeMs = nowMs;
      profileCalibrationReport = {};
      profileCalibrationReportId = 0U;
      response.error = coffeeroast::CalibrationError::None;
    }
  } else if (request.action == CalibrationApiAction::SetBatchMass) {
    const auto state = controller.snapshot().state;
    if (state == coffeeroast::RoastState::Preheat ||
        state == coffeeroast::RoastState::Roasting ||
        state == coffeeroast::RoastState::Paused || runStartPersistencePending ||
        profileCalibrationStartPending) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else if (!coffeeroast::validBatchMassG(request.confirmations.beanMassG) ||
               !coffeeroast::validBatchFanCalibration(storedCalibration.fan)) {
      response.error = coffeeroast::CalibrationError::InvalidConfig;
    } else {
      selectedBatchMassG = request.confirmations.beanMassG;
      if (batchMassPersistenceQueue != nullptr) {
        (void)xQueueOverwrite(batchMassPersistenceQueue, &selectedBatchMassG);
      }
      const float scaled = coffeeroast::scaledBatchFanPercent(
          storedCalibration.fan, selectedBatchMassG);
      networkApi.updateBatchMass(selectedBatchMassG, scaled);
      response.error = coffeeroast::CalibrationError::None;
    }
  } else if (request.action == CalibrationApiAction::Start &&
             request.confirmations.profileCalibration) {
    response.error = beginProfileCalibrationRun(request, nowMs)
        ? coffeeroast::CalibrationError::None
        : (!kOpenLoopHeatingAllowed
              ? coffeeroast::CalibrationError::AirflowInterlockRequired
              : coffeeroast::CalibrationError::ControllerBusy);
  } else if (request.action == CalibrationApiAction::PreviewStart) {
    const auto state = controller.snapshot().state;
    const bool unpersistedCalibration =
        calibrationPersistenceFailed && !calibrationSavedForCurrentRun &&
        coffeeroast::validBatchFanCalibration(activeCalibrationFan) &&
        calibrationRunner.report().valid;
    const bool quiescent =
        (state == coffeeroast::RoastState::Idle ||
         state == coffeeroast::RoastState::Ready) &&
        !calibrationRunner.active() && !activeRunContextValid &&
        !runStartPersistencePending && !runClearPersistencePending &&
        !interruptedRecoveryPersistencePending &&
        recoveryApAllowsControl(request.confirmations.usbSelfRequest) &&
        !recoveryApStartPending && !recoveryApStopPending &&
        !recoveryCandidateStartPending && !recoveryWifiTransitionPending &&
        !wifiTestPending && !wifiCandidateStartPending && !wifiCandidatePending &&
        !wifiScanPending && !wifiPersistencePending && !pairingPersistencePending &&
        !calibrationPersistencePending && !unpersistedCalibration &&
        !recipeMutationBusy() &&
        !otaActive && !otaRebootPending;
    const auto frame = sensors(nowMs);
    coffeeroast::CalibrationPreflight preflight{};
    preflight.operatorConfirmed = true;
    preflight.roasterPrepared = true;
    preflight.ventilationReady = true;
    preflight.emergencyStopReachable = true;
    preflight.controllerQuiescent = quiescent;
    preflight.sensorOk = currentSensorOk(nowMs);
    preflight.temperatureC = frame.temperatureC;
    coffeeroast::CalibrationPlan plan{};
    plan.durationMode = coffeeroast::CalibrationDurationMode::Unlimited;
    plan.fanPercent = request.confirmations.previewFanPercent;
    plan.heaterPercent = 0.0F;
    plan.fanRampMs = 1'000U;
    plan.baselineMs = 1'000U;
    plan.samplePeriodMs = 1'000U;
    response.error = calibrationRunner.start(
        nowMs, preflight, calibrationConfigWithFanCeiling(), plan,
        coffeeroast::CalibrationMode::FanOnly);
    if (response.error == coffeeroast::CalibrationError::None) {
      fanPreviewActive = true;
      fanPreviewTargetPercent = request.confirmations.previewFanPercent;
      fanPreviewStartedMs = nowMs;
      activeCalibrationFan = {};
      calibrationRunner.supervise(nowMs);
    }
  } else if (request.action == CalibrationApiAction::PreviewUpdate) {
    if (!fanPreviewActive ||
        !calibrationRunner.updateFanPercent(
            request.confirmations.previewFanPercent)) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else {
      fanPreviewTargetPercent = request.confirmations.previewFanPercent;
      calibrationRunner.supervise(nowMs);
      response.error = coffeeroast::CalibrationError::None;
    }
  } else if (request.action == CalibrationApiAction::Start &&
             request.confirmations.beanMassG > 0U &&
             !coffeeroast::validBatchFanCalibration(
                 {true, request.confirmations.beanMassG,
                  request.confirmations.fanPercent})) {
    response.error = coffeeroast::CalibrationError::InvalidConfig;
  } else if (request.action == CalibrationApiAction::ApplyProposal ||
             request.action == CalibrationApiAction::RestorePrevious) {
    const auto state = controller.snapshot().state;
    const bool quiescent =
        (state == coffeeroast::RoastState::Idle ||
         state == coffeeroast::RoastState::Ready) &&
        !profileCalibrationSessionActive && !profileCalibrationStartPending &&
        !calibrationRunner.active() && !calibrationRunner.requiresCooling() && !activeRunContextValid &&
        !runStartPersistencePending && !runClearPersistencePending &&
        !calibrationPersistencePending && !recipeMutationBusy() &&
        !otaActive && !otaRebootPending;
    if (!quiescent) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else if (!request.confirmations.applyConfirmed ||
               request.confirmations.expectedPidVersion !=
                   calibrationPersistentState.version) {
      response.error = coffeeroast::CalibrationError::InvalidConfig;
    } else if (request.action == CalibrationApiAction::RestorePrevious) {
      response.error = queuePreviousCalibrationRestore()
          ? coffeeroast::CalibrationError::None
          : coffeeroast::CalibrationError::InvalidConfig;
    } else if (request.confirmations.reportId == 0U ||
               request.confirmations.reportId != profileCalibrationReportId ||
               profileCalibrationSession.status !=
                   coffeeroast::ProfileCalibrationSessionStatus::Result ||
               !samePidConfig(profileCalibrationReport.currentPid,
                              effectiveMachinePid())) {
      response.error = coffeeroast::CalibrationError::InvalidConfig;
    } else {
      CalibrationPersistenceRecord proposal{};
      response.error = makeProfileProposalCalibration(proposal) &&
          queueCalibrationPersistenceRecord(proposal, fanControlMode)
          ? coffeeroast::CalibrationError::None
          : coffeeroast::CalibrationError::InvalidConfig;
    }
  } else if (request.action == CalibrationApiAction::Save) {
    const auto state = controller.snapshot().state;
    const bool quiescent =
        (state == coffeeroast::RoastState::Idle ||
         state == coffeeroast::RoastState::Ready) &&
        !calibrationRunner.active() && !calibrationRunner.requiresCooling() && !fanPreviewActive && !activeRunContextValid &&
        !runStartPersistencePending && !runClearPersistencePending &&
        !calibrationPersistencePending && !recipeMutationBusy() &&
        !otaActive && !otaRebootPending;
    if (!quiescent) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else if (!validCalibrationRecord(
                   request.confirmations.manualCalibration)) {
      response.error = coffeeroast::CalibrationError::InvalidConfig;
    } else {
      calibrationSavedForCurrentRun = false;
      calibrationPersistenceFailed = false;
      calibrationPersistenceAttempted = false;
      response.error = queueCalibrationPersistenceRecord(
          request.confirmations.manualCalibration,
          request.confirmations.fanControlMode)
          ? coffeeroast::CalibrationError::None
          : coffeeroast::CalibrationError::ControllerBusy;
    }
  } else if (request.action == CalibrationApiAction::Start &&
             coffeeroast::isHeaterCapableCalibrationMode(request.confirmations.mode) &&
             !kOpenLoopHeatingAllowed) {
    response.error = coffeeroast::CalibrationError::AirflowInterlockRequired;
  } else if (request.action == CalibrationApiAction::Start) {
    const auto state = controller.snapshot().state;
    const bool quiescent = (state == coffeeroast::RoastState::Idle ||
                            state == coffeeroast::RoastState::Ready) &&
        !activeRunContextValid && !runStartPersistencePending && !runClearPersistencePending &&
        !calibrationRunner.requiresCooling() &&
        !interruptedRecoveryPersistencePending &&
        !calibrationPersistencePending &&
        recoveryApAllowsControl(request.confirmations.usbSelfRequest) &&
        !recoveryApStartPending && !recoveryApStopPending &&
        !recoveryCandidateStartPending && !recoveryWifiTransitionPending &&
        !wifiTestPending && !wifiCandidateStartPending && !wifiCandidatePending &&
        !wifiScanPending && !wifiPersistencePending && !pairingPersistencePending &&
        !recipeMutationBusy() && !otaActive && !otaRebootPending;
    const bool legacyCalibrationReportProtected =
        coffeeroast::isCalibrationPersistenceEligible(calibrationRunner.mode()) &&
        coffeeroast::validBatchFanCalibration(activeCalibrationFan) &&
        calibrationRunner.report().valid &&
        (calibrationPersistencePending || calibrationPersistenceFailed);
    const auto frame = sensors(nowMs);
    coffeeroast::CalibrationPreflight preflight{};
    preflight.operatorConfirmed = request.confirmations.operatorConfirmed;
    preflight.roasterPrepared = request.confirmations.roasterPrepared;
    preflight.ventilationReady = request.confirmations.ventilationReady;
    preflight.emergencyStopReachable = request.confirmations.emergencyStopReachable;
    preflight.controllerQuiescent = quiescent;
    preflight.sensorOk = currentSensorOk(nowMs);
    preflight.temperatureC = frame.temperatureC;
    coffeeroast::CalibrationPlan plan{};
    plan.durationMode = request.confirmations.durationMode;
    plan.fanPercent = request.confirmations.fanPercent;
    plan.heaterPercent = request.confirmations.heaterPercent;
    const bool unlimited = request.confirmations.durationMode ==
        coffeeroast::CalibrationDurationMode::Unlimited;
    if (request.confirmations.mode == coffeeroast::CalibrationMode::FanOnly) {
      plan.fanRampMs = request.confirmations.holdMs;
      plan.baselineMs = 1'000U;
      plan.maximumTotalMs = request.confirmations.holdMs + 2'000U;
    } else if (request.confirmations.mode == coffeeroast::CalibrationMode::HeaterPulse) {
      plan.fanRampMs = 5'000U;
      plan.baselineMs = 5'000U;
      plan.heatingMs = 5'000U;
      plan.minimumCoolingMs = 30'000U;
      plan.maximumTotalMs = 45'000U;
    } else {
      plan.fanRampMs = 5'000U;
      plan.baselineMs = 5'000U;
      plan.heatingMs = request.confirmations.holdMs;
      plan.minimumCoolingMs = 30'000U;
      plan.maximumTotalMs = 45'000U + request.confirmations.holdMs;
    }
    plan.samplePeriodMs = 1'000U;
    if (legacyCalibrationReportProtected) {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    } else {
      if (!unlimited) {
      constexpr std::uint32_t sampleSlots =
          static_cast<std::uint32_t>(coffeeroast::CalibrationRunner::kMaximumSamples - 2U);
      const std::uint32_t requiredPeriodMs =
          (plan.maximumTotalMs + sampleSlots - 1U) / sampleSlots;
      plan.samplePeriodMs =
          std::max<std::uint32_t>(1'000U, ((requiredPeriodMs + 999U) / 1'000U) * 1'000U);
      }
      response.error = calibrationRunner.start(
        nowMs, preflight, calibrationConfigWithFanCeiling(), plan,
        request.confirmations.mode);
    }
    if (response.error == coffeeroast::CalibrationError::None) {
      const auto currentFanSettings = validCalibrationRecord(storedCalibration)
          ? storedCalibration.fan : coffeeroast::BatchFanCalibration{};
      activeCalibrationFan = coffeeroast::isCalibrationPersistenceEligible(request.confirmations.mode) &&
          request.confirmations.beanMassG > 0U
          ? coffeeroast::BatchFanCalibration{
                true, request.confirmations.beanMassG,
                request.confirmations.fanPercent,
                currentFanSettings.minimumFanPercent,
                currentFanSettings.fallbackFanPercent}
          : coffeeroast::BatchFanCalibration{};
      calibrationPersistencePending = false;
      calibrationSavedForCurrentRun = false;
      calibrationPersistenceFailed = false;
      calibrationPersistenceAttempted = false;
      calibrationRunner.supervise(nowMs);
    }
  } else if (request.action == CalibrationApiAction::Supervise) {
    if (profileCalibrationSessionActive) {
      profileCalibrationSession.operatorSupervised = true;
      profileCalibrationSession.supervisionDeadlineMs =
          nowMs + kProfileCalibrationSupervisionGapMs;
      response.error = coffeeroast::CalibrationError::None;
    } else if (calibrationRunner.active()) {
      calibrationRunner.supervise(nowMs);
      response.error = coffeeroast::CalibrationError::None;
    } else {
      response.error = coffeeroast::CalibrationError::ControllerBusy;
    }
  } else {
    response.error = coffeeroast::CalibrationError::ControllerBusy;
  }
  networkApi.updateCalibration(
      calibrationRunner,
      validCalibrationRecord(storedCalibration) ? storedCalibration.fan
                                                : coffeeroast::BatchFanCalibration{},
      validCalibrationRecord(storedCalibration) ? storedCalibration.report
                                                : coffeeroast::CalibrationReport{},
      fanControlMode,
      calibrationPersistencePending, calibrationPersistenceFailed,
      fanPreviewActive, fanPreviewTargetPercent);
  (void)xQueueSend(calibrationResponseQueue, &response, 0U);
  request.clientId.fill('\0');
  request.leaseToken = 0U;
}

void processRoastLogAnalysisResults() {
  RoastLogAnalysisResult result{};
  while (roastLogStore.pollAnalysis(result)) {
    if (profileCalibrationSession.status !=
            coffeeroast::ProfileCalibrationSessionStatus::Analyzing ||
        profileCalibrationSession.runId != result.runId) {
      continue;
    }
    profileCalibrationReport = result.report;
    if (profileCalibrationReport.reject == coffeeroast::PidAnalysisReject::None &&
        result.status != RoastLogAnalysisStatus::Ready) {
      profileCalibrationReport.reject = result.status == RoastLogAnalysisStatus::PartialTail
          ? coffeeroast::PidAnalysisReject::EndMarkerMissing
          : coffeeroast::PidAnalysisReject::InvalidConfig;
    }
    profileCalibrationSession.recipeId = result.recipeId;
    profileCalibrationSession.recipeRevision = result.recipeRevision;
    profileCalibrationSession.startPid = result.report.currentPid;
    profileCalibrationFinalized = true;
    profileCalibrationReportId =
        result.status == RoastLogAnalysisStatus::Ready &&
        result.report.valid && result.report.proposalAvailable
            ? makeProfileCalibrationReportId() : 0U;
    profileCalibrationSession.status = profileCalibrationReportId != 0U
        ? coffeeroast::ProfileCalibrationSessionStatus::Result
        : coffeeroast::ProfileCalibrationSessionStatus::Rejected;
  }
}

void otaBootTaskEntry(void*) {
  for (;;) {
    OtaBootCommand command{OtaBootCommand::MarkValid};
    if (xQueueReceive(otaBootCommandQueue, &command, portMAX_DELAY) != pdTRUE) continue;
    OtaBootResult result{};
    result.command = command;
    if (command == OtaBootCommand::MarkValid) {
      result.success = esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
    } else {
      result.success = false;
      (void)esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    (void)xQueueSend(otaBootResultQueue, &result,
                     pdMS_TO_TICKS(kWorkerResultSendTimeoutMs));
  }
}

bool queueOtaBootCommand(OtaBootCommand command, std::uint32_t nowMs) {
  if (otaBootCommandPending || otaBootCommandQueue == nullptr ||
      otaBootTaskHandle == nullptr) return false;
  if (xQueueSend(otaBootCommandQueue, &command, 0U) != pdTRUE) return false;
  otaBootCommandPending = true;
  otaBootPendingCommand = command;
  otaBootCommandStartedMs = nowMs;
  return true;
}

void requestOtaRollbackOrRestart(std::uint32_t nowMs) {
  if (queueOtaBootCommand(OtaBootCommand::Rollback, nowMs)) return;
  forceSafePins();
  ESP.restart();
}

void initializeOtaBootValidation(std::uint32_t nowMs) {
#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  if (running != nullptr && esp_ota_get_state_partition(running, &state) == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY) {
    otaBootValidationPending = true;
    otaBootValidationStartedMs = nowMs;
    otaActive = true;
    forceSafePins();
  }
#else
  (void)nowMs;
#endif
}

void feedPendingOtaSetupWatchdog(std::uint32_t phase) {
#if defined(COFFEEROAST_DEV_SERIAL_HIL)
  rtcLoopBreadcrumbMagic = kLoopBreadcrumbMagic;
  rtcLoopPhase = phase;
#endif
  if (!otaBootValidationPending) return;
  rtcLoopBreadcrumbMagic = kLoopBreadcrumbMagic;
  rtcLoopPhase = phase;
  feedLoopWDT();
}

[[noreturn]] void rollbackPendingOtaBootEarly() {
  forceSafePins();
  (void)esp_ota_mark_app_invalid_rollback_and_reboot();
  for (;;) {
    forceSafePins();
    delay(1000);
  }
}

bool otaBootSelfTestHealthy(std::uint32_t nowMs) {
  const auto output = controller.snapshot();
  const auto storage = roastLogStore.status();
  const bool safeState = output.state == coffeeroast::RoastState::Idle ||
                         output.state == coffeeroast::RoastState::Ready ||
                         output.state == coffeeroast::RoastState::Completed;
  // OTA cooling is bounded by the confirmed machine ceiling, not a fixed
  // 100%. On first migration the unconfigured ceiling is zero; confirming
  // that safely inhibited boot must not implicitly configure/enable outputs.
  const float fanCeiling = configuredFanCeilingPercent();
  const bool safeOutputs = !output.heaterOn && output.heaterDemandPercent <= 0.001F &&
                           output.fanDemandPercent <= 0.001F &&
                           std::isfinite(fanAppliedPercent) &&
                           fanAppliedPercent >= std::max(0.0F, fanCeiling - 1.0F) &&
                           fanAppliedPercent <= fanCeiling;
  const bool storageHealthy = storage.mounted && storage.writeHealthy && storage.recoveryOk &&
                              !storage.criticalPending && !storage.active;
  const bool stationHealthy = WiFi.status() == WL_CONNECTED && networkApi.running();
  return safeState && output.fault == coffeeroast::FaultCode::None && safeOutputs &&
         currentSensorOk(nowMs) && storageHealthy && stationHealthy &&
         otaBootTaskHandle != nullptr;
}

void processOtaBootValidation(std::uint32_t nowMs) {
  if (!otaBootValidationPending) return;
  OtaBootResult result{};
  if (otaBootResultQueue != nullptr &&
      xQueueReceive(otaBootResultQueue, &result, 0U) == pdTRUE) {
    otaBootCommandPending = false;
    if (result.command == OtaBootCommand::MarkValid && result.success) {
      otaBootValidationPending = false;
      otaActive = false;
      networkApi.updateOtaBootValidation(false);
      return;
    }
    requestOtaRollbackOrRestart(nowMs);
    return;
  }
  if (otaBootCommandPending) {
    if (nowMs - otaBootCommandStartedMs < kOtaBootWorkerDeadlineMs) return;
    if (otaBootPendingCommand == OtaBootCommand::MarkValid) {
      const esp_partition_t* running = esp_ota_get_running_partition();
      esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
      if (running != nullptr && esp_ota_get_state_partition(running, &state) == ESP_OK &&
          state == ESP_OTA_IMG_VALID) {
        otaBootCommandPending = false;
        otaBootValidationPending = false;
        otaActive = false;
        networkApi.updateOtaBootValidation(false);
        return;
      }
      otaBootCommandPending = false;
      if (queueOtaBootCommand(OtaBootCommand::Rollback, nowMs)) return;
    }
    forceSafePins();
    ESP.restart();
    return;
  }
  const std::uint32_t elapsed = nowMs - otaBootValidationStartedMs;
  if (elapsed >= kOtaBootValidationDeadlineMs) {
    requestOtaRollbackOrRestart(nowMs);
    return;
  }
  if (!otaBootSelfTestHealthy(nowMs)) {
    otaBootHealthySinceMs = 0U;
    return;
  }
  if (otaBootHealthySinceMs == 0U) {
    otaBootHealthySinceMs = nowMs;
    return;
  }
  if (nowMs - otaBootHealthySinceMs >= kOtaBootHealthHoldMs) {
    (void)queueOtaBootCommand(OtaBootCommand::MarkValid, nowMs);
  }
}

void processOtaLifecycleRequests(std::uint32_t nowMs) {
  if (otaLifecycleQueue == nullptr || otaLifecycleResponseQueue == nullptr) return;
  OtaLifecycleRequest request{};
  if (xQueueReceive(otaLifecycleQueue, &request, 0U) != pdTRUE) return;
  OtaLifecycleResponse response{};
  response.requestId = request.requestId;
  if (request.action == OtaLifecycleAction::Authorize) {
    const bool leaseValid = networkApi.validateQueuedControl(
        request.clientId.data(), request.leaseToken);
    coffeeroast::OtaRuntimeContext context{};
    std::strncpy(context.hardwareId.data(), kHardwareId, context.hardwareId.size() - 1U);
    std::strncpy(context.currentFirmwareVersion.data(), kFirmwareVersion,
                 context.currentFirmwareVersion.size() - 1U);
    context.currentProtocolVersion = kProtocolVersion;
    const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
    context.appSlotSize = target == nullptr ? 0U : target->size;
    context.controllerState = controller.snapshot().state;
    context.activeRunContext = activeRunContextValid || runStartPersistencePending ||
        runClearPersistencePending || interruptedRecoveryPersistencePending;
    context.logCriticalPending = runStartPersistencePending || runClearPersistencePending ||
        interruptedRecoveryPersistencePending || activeRunClearPending || runFinishQueued ||
        pairingPersistencePending || wifiPersistencePending ||
        recipeMutationBusy() || recoveryApActive || recoveryApStartPending ||
        recoveryApStopPending || recoveryWifiTransitionPending || wifiTestPending ||
        wifiCandidatePending || wifiScanPending;
    context.calibrationActive = calibrationRunner.active() ||
        profileCalibrationSessionActive || profileCalibrationStartPending;
    context.rollbackEnabled = kBootloaderRollbackEnabled &&
                              esp_ota_get_app_partition_count() >= 2U;
    response.error = (!leaseValid || otaActive || otaRebootPending)
        ? coffeeroast::OtaPolicyError::ControllerBusy
        : coffeeroast::validateOtaRequest(request.manifest, context);
    if (response.error == coffeeroast::OtaPolicyError::None) {
      otaActive = true;
      calibrationRunner.abort();
      forceSafePins();
    }
  } else if (request.action == OtaLifecycleAction::Complete) {
    if (otaActive) {
      otaActive = false;
      otaRebootPending = true;
      otaRebootAtMs = nowMs + 1'500U;
      response.error = coffeeroast::OtaPolicyError::None;
    }
  } else {
    otaActive = false;
    response.error = coffeeroast::OtaPolicyError::None;
  }
  if (xQueueSend(otaLifecycleResponseQueue, &response, 0U) != pdTRUE &&
      request.action == OtaLifecycleAction::Authorize) {
    otaActive = false;
  }
  request.clientId.fill('\0');
  request.leaseToken = 0U;
}

void processNetworkControlRequests(std::uint32_t nowMs) {
  if (networkControlQueue == nullptr) return;
  NetworkControlRequest request{};
  std::size_t processed = 0U;
  while (processed < 4U && xQueueReceive(networkControlQueue, &request, 0U) == pdTRUE) {
    const bool expired = static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0;
    const bool safetyStop = request.action == coffeeroast::ControlAction::Stop;
    const bool leaseValid = safetyStop ||
        networkApi.validateQueuedControl(request.clientId.data(), request.leaseToken);
    // A delayed ordinary mutation must expire without side effects. A safety Stop is
    // different: once authenticated by the HTTP owner it must still force safe outputs,
    // even if network/queue contention consumed the normal request deadline.
    const bool accepted = leaseValid && (safetyStop || !expired) &&
                          (safetyStop || !escDebugIsActive()) &&
                          executeNetworkControl(request.action,
                                                request.usbSelfRequest);
    networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients, activeRecipeId.data());
  publishFanState();
    if (networkControlResponseQueue != nullptr) {
      NetworkControlResponse response{};
      response.requestId = request.requestId;
      response.accepted = accepted;
      (void)xQueueSend(networkControlResponseQueue, &response, 0U);
    }
    request.clientId.fill('\0');
    request.leaseToken = 0U;
    ++processed;
  }
}

void printReply(bool ok, const char* code) {
  serialOutput.print("{\"ok\":");
  serialOutput.print(ok ? "true" : "false");
  serialOutput.print(",\"code\":\"");
  serialOutput.print(code);
  serialOutput.println("\"}");
}

void printRunStartEvent(bool ok, const char* code) {
  serialOutput.print("{\"event\":\"run.start\",\"ok\":");
  serialOutput.print(ok ? "true" : "false");
  serialOutput.print(",\"code\":\"");
  serialOutput.print(code);
  serialOutput.println("\"}");
}

void printWifiEvent(bool ok, const char* code) {
  serialOutput.print("{\"event\":\"wifi.persistence\",\"ok\":");
  serialOutput.print(ok ? "true" : "false");
  serialOutput.print(",\"code\":\"");
  serialOutput.print(code);
  serialOutput.println("\"}");
}

void printPairingEvent(bool ok, const char* code) {
  serialOutput.print("{\"event\":\"pairing.persistence\",\"ok\":");
  serialOutput.print(ok ? "true" : "false");
  serialOutput.print(",\"code\":\"");
  serialOutput.print(code);
  serialOutput.println("\"}");
}

void printJsonString(const char* value) {
  if (value == nullptr) {
    serialOutput.print("null");
    return;
  }
  serialOutput.print('"');
  for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(value); *cursor != '\0'; ++cursor) {
    if (*cursor == '"' || *cursor == '\\') {
      serialOutput.print('\\');
      serialOutput.print(static_cast<char>(*cursor));
    } else if (*cursor >= 0x20U) {
      serialOutput.print(static_cast<char>(*cursor));
    }
  }
  serialOutput.print('"');
}

const char* wifiConnectionState() {
  if (wifiTestPending) return "testing";
  if (WiFi.status() == WL_CONNECTED) return "connected";
  return wifiConfigured ? "disconnected" : "unconfigured";
}

void appendWifiStatusFields() {
  serialOutput.print(",\"wifiState\":\"");
  serialOutput.print(wifiConnectionState());
  serialOutput.print("\",\"wifiConfigured\":");
  serialOutput.print(wifiConfigured ? "true" : "false");
  serialOutput.print(",\"wifiSsid\":");
  if (wifiTestPending) printJsonString(pendingWifi.ssid.data());
  else if (wifiConfigured) printJsonString(savedWifi.ssid.data());
  else serialOutput.print("null");
  serialOutput.print(",\"wifiIp\":");
  if (WiFi.status() == WL_CONNECTED) printJsonString(WiFi.localIP().toString().c_str());
  else serialOutput.print("null");
  serialOutput.print(",\"wifiRssiDbm\":");
  if (WiFi.status() == WL_CONNECTED) serialOutput.print(WiFi.RSSI());
  else serialOutput.print("null");
  serialOutput.print(",\"localApiRunning\":");
  serialOutput.print(networkApi.running() ? "true" : "false");
  serialOutput.print(",\"mdnsRunning\":");
  serialOutput.print(networkApi.mdnsRunning() ? "true" : "false");
  serialOutput.print(",\"pairingConfigured\":");
  serialOutput.print(pairingClients.count() > 0U ? "true" : "false");
  serialOutput.print(",\"pairedClientCount\":");
  serialOutput.print(pairingClients.count());
}

void printWifiStatus() {
  serialOutput.print("{\"hostname\":");
  printJsonString(wifiHostname);
  appendWifiStatusFields();
  if (lastWifiFailure != nullptr) {
    serialOutput.print(",\"wifiFailure\":\"");
    serialOutput.print(lastWifiFailure);
    serialOutput.print("\",\"wifiDisconnectReason\":");
    serialOutput.print(static_cast<unsigned int>(lastWifiFailureReason));
  }
  serialOutput.println("}");
}

void printWifiProbe() {
  esp_netif_t* stationNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
  const bool dhcpStatusReadable = stationNetif != nullptr &&
      esp_netif_dhcpc_get_status(stationNetif, &dhcpStatus) == ESP_OK;
  const bool stationNetifUp = stationNetif != nullptr && esp_netif_is_netif_up(stationNetif);
  const IPAddress gateway = WiFi.gatewayIP();
  serialOutput.print("{\"ok\":true,\"wifiStatusCode\":");
  serialOutput.print(static_cast<int>(WiFi.status()));
  serialOutput.print(",\"wifiMode\":");
  serialOutput.print(static_cast<int>(WiFi.getMode()));
  serialOutput.print(",\"stationNetifPresent\":");
  serialOutput.print(stationNetif != nullptr ? "true" : "false");
  serialOutput.print(",\"stationNetifUp\":");
  serialOutput.print(stationNetifUp ? "true" : "false");
  serialOutput.print(",\"dhcpStatus\":");
  if (dhcpStatusReadable) serialOutput.print(static_cast<int>(dhcpStatus));
  else serialOutput.print("null");
  serialOutput.print(",\"staMac\":\"");
  serialOutput.print(WiFi.macAddress());
  serialOutput.print("\",\"ip\":\"");
  serialOutput.print(WiFi.localIP());
  serialOutput.print("\",\"gateway\":\"");
  serialOutput.print(gateway);
  serialOutput.print("\",\"subnet\":\"");
  serialOutput.print(WiFi.subnetMask());
  serialOutput.print("\",\"dns\":\"");
  serialOutput.print(WiFi.dnsIP());
  serialOutput.print("\",\"bssid\":\"");
  serialOutput.print(WiFi.BSSIDstr());
  serialOutput.print("\",\"networkIoProbePerformed\":false");
  serialOutput.println("}");
}

bool wifiOperationAllowed() {
  return !isActiveRunState(controller.snapshot().state) && !wifiTestPending &&
         !wifiCandidateStartPending && !wifiScanPending && !wifiConnectivityProbePending &&
         !wifiForgetDisconnectPending &&
         !recoveryApActive && !recoveryApStartPending && !recoveryCandidateStartPending &&
         !recoveryWifiTransitionPending && !recipeMutationBusy() && !runStartPersistencePending &&
         !runClearPersistencePending && !pairingPersistencePending && !wifiPersistencePending;
}

bool pairingPersistenceAllowed() {
  const auto state = controller.snapshot().state;
  const bool quiescent = state == coffeeroast::RoastState::Idle || state == coffeeroast::RoastState::Ready ||
                         state == coffeeroast::RoastState::Completed;
  return recipeStorageReady && pairingStorageValid && quiescent && !wifiTestPending &&
         !wifiCandidateStartPending &&
         !wifiScanPending && !recoveryApActive && !recoveryApStartPending &&
         !recoveryCandidateStartPending && !recoveryWifiTransitionPending && !recipeMutationBusy() &&
         !runStartPersistencePending && !runClearPersistencePending && !pairingPersistencePending &&
         !wifiPersistencePending && pairingPersistenceTaskHandle != nullptr;
}

void processPairingCode(std::uint32_t nowMs) {
  if (pairingCodeActive && static_cast<std::int32_t>(nowMs - pairingCodeExpiresMs) >= 0) clearPairingCode();
}

bool beginPairingExchangePersistence(const PairingExchangeRequest& exchange) {
  const std::uint32_t nowMs = millis();
  if (!pairingPersistenceAllowed() || !pairingCodeActive ||
      static_cast<std::int32_t>(nowMs - pairingCodeExpiresMs) >= 0 ||
      static_cast<std::int32_t>(nowMs - exchange.deadlineMs) >= 0 ||
      !coffeeroast::validControlIdentifier(exchange.clientId.data(),
                                           coffeeroast::kPairingClientIdCapacity) ||
      pairingPersistenceRequestQueue == nullptr) {
    if (pairingCodeActive && static_cast<std::int32_t>(nowMs - pairingCodeExpiresMs) >= 0) {
      clearPairingCode();
    }
    return false;
  }
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> suppliedCodeHash{};
  const bool hashed = hashPairingSecret(exchange.pairingCode.data(), 32U, suppliedCodeHash);
  const bool codeMatches = hashed && coffeeroast::constantTimeEqual(
      suppliedCodeHash.data(), pairingCodeHash.data(), suppliedCodeHash.size());
  securelyClearBytes(suppliedCodeHash);
  if (!codeMatches) {
    if (++pairingCodeAttempts >= kMaximumPairingCodeAttempts) clearPairingCode();
    return false;
  }
  clearPairingCode();

  PairingPersistenceRequest request{};
  request.previous = pairingClients;
  request.candidate = pairingClients;
  request.exchangeRequestId = exchange.requestId;
  request.deadlineMs = exchange.deadlineMs;
  request.deliverToken = true;
  std::array<std::uint8_t, 32> randomBytes{};
  std::array<std::uint8_t, coffeeroast::kPairingClientDigestSize> tokenHash{};
  constexpr char kHex[] = "0123456789abcdef";
  esp_fill_random(randomBytes.data(), randomBytes.size());
  for (std::size_t index = 0U; index < randomBytes.size(); ++index) {
    request.token[index * 2U] = kHex[randomBytes[index] >> 4U];
    request.token[index * 2U + 1U] = kHex[randomBytes[index] & 0x0FU];
  }
  const bool prepared = hashPairingSecret(request.token.data(), 64U, tokenHash) &&
                        request.candidate.upsert(exchange.clientId.data(), tokenHash);
  const bool queued = prepared &&
      xQueueSend(pairingPersistenceRequestQueue, &request, 0U) == pdTRUE;
  if (queued) {
    pairingPersistencePending = true;
    pendingPairingExchangeRequestId = exchange.requestId;
    pendingPairingPersistenceDeadlineMs = request.deadlineMs + 500U;
    pendingPairingPrevious.clearSensitive();
    pendingPairingPrevious = request.previous;
  }
  securelyClearBytes(randomBytes);
  securelyClearBytes(tokenHash);
  securelyClear(request.token);
  request.previous.clearSensitive();
  request.candidate.clearSensitive();
  return queued;
}

bool beginPairingRegistryPersistence(const coffeeroast::PairingClientRegistry& candidate,
                                     const char* revokedClientId) {
  if (!pairingPersistenceAllowed() || pairingPersistenceRequestQueue == nullptr ||
      revokedClientId == nullptr ||
      !coffeeroast::validControlIdentifier(revokedClientId,
                                           coffeeroast::kPairingClientIdCapacity)) return false;
  nextSerialPairingPersistenceRequestId =
      (nextSerialPairingPersistenceRequestId + 1U) & 0x7FFFFFFFU;
  if (nextSerialPairingPersistenceRequestId == 0U) nextSerialPairingPersistenceRequestId = 1U;
  PairingPersistenceRequest request{};
  request.previous = pairingClients;
  request.candidate = candidate;
  std::strncpy(request.revokedClientId.data(), revokedClientId,
               request.revokedClientId.size() - 1U);
  request.exchangeRequestId = 0x80000000U | nextSerialPairingPersistenceRequestId;
  request.deadlineMs = millis() + 1'200U;
  const bool queued = xQueueSend(pairingPersistenceRequestQueue, &request, 0U) == pdTRUE;
  if (queued) {
    pairingPersistencePending = true;
    pendingPairingExchangeRequestId = request.exchangeRequestId;
    pendingPairingPersistenceDeadlineMs = request.deadlineMs + 500U;
    pendingPairingPrevious.clearSensitive();
    pendingPairingPrevious = request.previous;
  }
  request.previous.clearSensitive();
  request.candidate.clearSensitive();
  return queued;
}

bool handlePairingExchange(const char* clientId, const char* pairingCode,
                           std::array<char, 65>& issuedToken) {
  issuedToken.fill('\0');
  if (pairingExchangeQueue == nullptr || pairingExchangeResponseQueue == nullptr ||
      clientId == nullptr || pairingCode == nullptr ||
      strnlen(clientId, coffeeroast::kPairingClientIdCapacity) >=
          coffeeroast::kPairingClientIdCapacity || strnlen(pairingCode, 33U) != 32U) {
    return false;
  }
  static std::uint32_t nextRequestId = 0U;
  nextRequestId = (nextRequestId + 1U) & 0x7FFFFFFFU;
  if (nextRequestId == 0U) nextRequestId = 1U;
  PairingExchangeResponse stale{};
  while (xQueueReceive(pairingExchangeResponseQueue, &stale, 0U) == pdTRUE) {
    volatile char* staleToken = stale.token.data();
    for (std::size_t index = 0U; index < stale.token.size(); ++index) staleToken[index] = '\0';
  }
  PairingExchangeRequest request{};
  std::strncpy(request.clientId.data(), clientId, request.clientId.size() - 1U);
  std::memcpy(request.pairingCode.data(), pairingCode, 32U);
  request.requestId = nextRequestId;
  request.deadlineMs = millis() + 1'200U;
  const bool queued = xQueueSend(pairingExchangeQueue, &request, 0U) == pdTRUE;
  volatile char* requestCode = request.pairingCode.data();
  for (std::size_t index = 0U; index < request.pairingCode.size(); ++index) requestCode[index] = '\0';
  if (!queued) return false;
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(1'600U);
  bool provisionalReceived = false;
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) {
      securelyClear(issuedToken);
      return false;
    }
    PairingExchangeResponse response{};
    if (xQueueReceive(pairingExchangeResponseQueue, &response, timeout - elapsed) != pdTRUE) {
      securelyClear(issuedToken);
      return false;
    }
    const bool matches = response.requestId == nextRequestId;
    if (matches && response.stage == PairingExchangeResponse::Stage::Provisional &&
        response.success) {
      issuedToken = response.token;
      provisionalReceived = true;
    }
    const bool finalResponse = matches &&
        response.stage == PairingExchangeResponse::Stage::Final;
    volatile char* responseToken = response.token.data();
    for (std::size_t index = 0U; index < response.token.size(); ++index) responseToken[index] = '\0';
    if (finalResponse) {
      const bool success = response.success && provisionalReceived;
      if (!success) securelyClear(issuedToken);
      return success;
    }
  }
}

coffeeroast::CalibrationError handleCalibration(
    CalibrationApiAction action, const CalibrationConfirmations& confirmations,
    const char* clientId, std::uint64_t leaseToken) {
  if (calibrationRequestQueue == nullptr || calibrationResponseQueue == nullptr ||
      clientId == nullptr || escDebugIsActive() ||
      (action != CalibrationApiAction::Abort &&
       action != CalibrationApiAction::PreviewStop && leaseToken == 0U) ||
      !coffeeroast::validControlIdentifier(clientId,
                                           coffeeroast::kControlClientIdCapacity)) {
    return coffeeroast::CalibrationError::ControllerBusy;
  }
  CalibrationApiResponse stale{};
  while (xQueueReceive(calibrationResponseQueue, &stale, 0U) == pdTRUE) {}

  CalibrationApiRequest request{};
  request.action = action;
  request.confirmations = confirmations;
  std::strncpy(request.clientId.data(), clientId, request.clientId.size() - 1U);
  request.leaseToken = leaseToken;
  portENTER_CRITICAL(&calibrationRequestIdMux);
  nextCalibrationRequestId = (nextCalibrationRequestId + 1U) & 0x7FFFFFFFU;
  if (nextCalibrationRequestId == 0U) nextCalibrationRequestId = 1U;
  request.requestId = nextCalibrationRequestId;
  portEXIT_CRITICAL(&calibrationRequestIdMux);
  request.deadlineMs = millis() + 1'500U;
  if (xQueueSend(calibrationRequestQueue, &request, 0U) != pdTRUE) {
    request.clientId.fill('\0');
    request.leaseToken = 0U;
    return coffeeroast::CalibrationError::ControllerBusy;
  }
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(1'600U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) break;
    CalibrationApiResponse response{};
    if (xQueueReceive(calibrationResponseQueue, &response, timeout - elapsed) != pdTRUE) break;
    if (response.requestId == request.requestId) {
      request.clientId.fill('\0');
      request.leaseToken = 0U;
      return response.error;
    }
  }
  request.clientId.fill('\0');
  request.leaseToken = 0U;
  return coffeeroast::CalibrationError::ControllerBusy;
}

coffeeroast::OtaPolicyError handleOtaLifecycle(
    OtaLifecycleAction action, const coffeeroast::OtaManifest& manifest,
    const char* clientId, std::uint64_t leaseToken) {
  if (otaLifecycleQueue == nullptr || otaLifecycleResponseQueue == nullptr ||
      clientId == nullptr || leaseToken == 0U || escDebugIsActive() ||
      !coffeeroast::validControlIdentifier(clientId,
                                           coffeeroast::kControlClientIdCapacity)) {
    return coffeeroast::OtaPolicyError::ControllerBusy;
  }
  OtaLifecycleResponse stale{};
  while (xQueueReceive(otaLifecycleResponseQueue, &stale, 0U) == pdTRUE) {}
  OtaLifecycleRequest request{};
  request.action = action;
  request.manifest = manifest;
  std::strncpy(request.clientId.data(), clientId, request.clientId.size() - 1U);
  request.leaseToken = leaseToken;
  portENTER_CRITICAL(&otaRequestIdMux);
  nextOtaRequestId = (nextOtaRequestId + 1U) & 0x7FFFFFFFU;
  if (nextOtaRequestId == 0U) nextOtaRequestId = 1U;
  request.requestId = nextOtaRequestId;
  portEXIT_CRITICAL(&otaRequestIdMux);
  if (xQueueSend(otaLifecycleQueue, &request, 0U) != pdTRUE) {
    request.clientId.fill('\0');
    request.leaseToken = 0U;
    return coffeeroast::OtaPolicyError::ControllerBusy;
  }
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(1'600U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) break;
    OtaLifecycleResponse response{};
    if (xQueueReceive(otaLifecycleResponseQueue, &response,
                      timeout - elapsed) != pdTRUE) break;
    if (response.requestId == request.requestId) {
      request.clientId.fill('\0');
      request.leaseToken = 0U;
      return response.error;
    }
  }
  request.clientId.fill('\0');
  request.leaseToken = 0U;
  return coffeeroast::OtaPolicyError::ControllerBusy;
}

bool handleMqttConfig(const coffeeroast::MqttConfig& config,
                      const char* clientId, std::uint64_t leaseToken) {
  if (coffeeroast::validateMqttConfig(config) != coffeeroast::MqttConfigError::None ||
      clientId == nullptr || leaseToken == 0U || mqttPersistencePending || escDebugIsActive() ||
      mqttPersistenceRequestQueue == nullptr || mqttPersistenceResultQueue == nullptr ||
      mqttPersistenceTaskHandle == nullptr ||
      !networkApi.validateQueuedControl(clientId, leaseToken)) return false;
  MqttPersistenceResult stale{};
  while (xQueueReceive(mqttPersistenceResultQueue, &stale, 0U) == pdTRUE) {}
  MqttPersistenceRequest request{};
  request.candidate = config;
  request.previous = mqttConfig;
  portENTER_CRITICAL(&mqttRequestIdMux);
  nextMqttRequestId = (nextMqttRequestId + 1U) & 0x7FFFFFFFU;
  if (nextMqttRequestId == 0U) nextMqttRequestId = 1U;
  request.requestId = nextMqttRequestId;
  portEXIT_CRITICAL(&mqttRequestIdMux);
  mqttPersistencePending = true;
  networkApi.updateMqttStatus(mqttConfig, mqttBridge.enabled(), mqttBridge.connected(), true);
  const bool queued = xQueueSend(mqttPersistenceRequestQueue, &request, 0U) == pdTRUE;
  coffeeroast::clearMqttPassword(request.candidate);
  coffeeroast::clearMqttPassword(request.previous);
  if (!queued) {
    mqttPersistencePending = false;
    networkApi.updateMqttStatus(mqttConfig, mqttBridge.enabled(), mqttBridge.connected(), false);
    return false;
  }
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(5'000U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) return false;
    MqttPersistenceResult response{};
    if (xQueueReceive(mqttPersistenceResultQueue, &response,
                      timeout - elapsed) != pdTRUE) return false;
    if (response.requestId == nextMqttRequestId) return response.success;
  }
}

bool handleRecoveryWifi(RecoveryWifiAction action,
                        const coffeeroast::WifiCredentials& credentials) {
  if ((action == RecoveryWifiAction::Configure &&
       !coffeeroast::validWifiCredentials(credentials)) || recoveryWifiQueue == nullptr ||
      recoveryWifiResponseQueue == nullptr) return false;
  static std::uint32_t nextRequestId = 0U;
  nextRequestId = (nextRequestId + 1U) & 0x7FFFFFFFU;
  if (nextRequestId == 0U) nextRequestId = 1U;
  RecoveryWifiResponse stale{};
  while (xQueueReceive(recoveryWifiResponseQueue, &stale, 0U) == pdTRUE) {}
  RecoveryWifiRequest request{};
  request.action = action == RecoveryWifiAction::Forget
      ? RecoveryWifiApiAction::Forget : RecoveryWifiApiAction::Configure;
  if (action == RecoveryWifiAction::Configure) request.credentials = credentials;
  request.requestId = nextRequestId;
  request.deadlineMs = millis() + 400U;
  const bool queued = xQueueSend(recoveryWifiQueue, &request, 0U) == pdTRUE;
  securelyClear(request.credentials.passphrase);
  if (!queued) return false;
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(500U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) return false;
    RecoveryWifiResponse response{};
    if (xQueueReceive(recoveryWifiResponseQueue, &response, timeout - elapsed) != pdTRUE) return false;
    if (response.requestId == nextRequestId) return response.accepted;
  }
}

bool handleRecoveryWifiScan() {
  if (recoveryWifiQueue == nullptr || recoveryWifiResponseQueue == nullptr) return false;
  static std::uint32_t nextRequestId = 0x40000000U;
  nextRequestId = (nextRequestId + 1U) | 0x40000000U;
  RecoveryWifiResponse stale{};
  while (xQueueReceive(recoveryWifiResponseQueue, &stale, 0U) == pdTRUE) {}
  RecoveryWifiRequest request{};
  request.action = RecoveryWifiApiAction::Scan;
  request.requestId = nextRequestId;
  request.deadlineMs = millis() + 400U;
  if (xQueueSend(recoveryWifiQueue, &request, 0U) != pdTRUE) return false;
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(500U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) return false;
    RecoveryWifiResponse response{};
    if (xQueueReceive(recoveryWifiResponseQueue, &response, timeout - elapsed) != pdTRUE) return false;
    if (response.requestId == nextRequestId) return response.accepted;
  }
}

void processRecoveryWifiRequests(std::uint32_t nowMs) {
  if (recoveryWifiQueue == nullptr) return;
  RecoveryWifiRequest request{};
  if (xQueueReceive(recoveryWifiQueue, &request, 0U) != pdTRUE) return;
  const bool expired = static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0;
  bool accepted = false;
  if (!expired && request.action == RecoveryWifiApiAction::Scan) {
    accepted = recoveryQuiescent() && !wifiScanPending && recoveryNetworkCommandQueue != nullptr;
    if (accepted) {
      RecoveryNetworkCommand command{};
      command.action = RecoveryNetworkAction::StartScan;
      command.keepStation = recoveryApActive;
      accepted = xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
      if (accepted) {
        wifiScanPending = true;
        recoveryWifiScanValid = false;
        networkApi.updateRecoveryWifiScan(true, false, recoveryWifiNetworks,
                                          recoveryWifiNetworkCount);
      }
    }
  } else if (!expired && request.action == RecoveryWifiApiAction::Configure) {
    accepted = !recoveryWifiTransitionPending && recoveryQuiescent() &&
        (recoveryApActive || WiFi.status() == WL_CONNECTED) &&
        coffeeroast::validWifiCredentials(request.credentials);
    if (accepted) {
      recoveryWifiCredentials = request.credentials;
      recoveryWifiRequestFromRecovery = recoveryApActive;
      recoveryWifiTransitionPending = true;
      recoveryWifiTransitionMs = nowMs + 500U;
    }
  } else if (!expired && request.action == RecoveryWifiApiAction::Forget) {
    RecoveryNetworkCommand command{};
    command.action = RecoveryNetworkAction::Disconnect;
    command.eraseDriverConfig = true;
    accepted = wifiConfigured && wifiOperationAllowed() &&
        recoveryNetworkCommandQueue != nullptr && recoveryNetworkTaskHandle != nullptr &&
        xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
    wifiForgetDisconnectPending = accepted;
  }
  if (recoveryWifiResponseQueue != nullptr) {
    RecoveryWifiResponse response{};
    response.requestId = request.requestId;
    response.accepted = accepted;
    (void)xQueueSend(recoveryWifiResponseQueue, &response, 0U);
  }
  securelyClear(request.credentials.passphrase);
}

void processRecoveryWifiTransition(std::uint32_t nowMs) {
  if (!recoveryWifiTransitionPending || recoveryCandidateStartPending ||
      recoveryApStartPending || (recoveryWifiRequestFromRecovery && !recoveryApActive) ||
      static_cast<std::int32_t>(nowMs - recoveryWifiTransitionMs) < 0 ||
      recoveryNetworkCommandQueue == nullptr) return;
  RecoveryNetworkCommand command{};
  resetWifiFailure();
  command.action = RecoveryNetworkAction::BeginCandidate;
  command.recoveryTransition = recoveryWifiRequestFromRecovery;
  command.credentials = recoveryWifiCredentials;
  std::strncpy(command.hostname.data(), wifiHostname, command.hostname.size() - 1U);
  if (xQueueSend(recoveryNetworkCommandQueue, &command, 0U) != pdTRUE) {
    securelyClear(command.credentials.passphrase);
    return;
  }
  pendingWifi = recoveryWifiCredentials;
  wifiCandidatePending = true;
  wifiCandidateFromRecovery = recoveryWifiRequestFromRecovery;
  recoveryWifiRequestFromRecovery = false;
  if (wifiCandidateFromRecovery) recoveryCandidateStartPending = true;
  else wifiCandidateStartPending = true;
  recoveryWifiTransitionPending = false;
  recoveryWifiTransitionMs = 0U;
  securelyClear(recoveryWifiCredentials.ssid);
  securelyClear(recoveryWifiCredentials.passphrase);
  securelyClear(command.credentials.passphrase);
}

void processPairingPersistenceResults(std::uint32_t nowMs) {
  if (pairingPersistenceResultQueue == nullptr || pairingPersistenceDecisionQueue == nullptr) return;
  PairingPersistenceResult result{};
  while (xQueueReceive(pairingPersistenceResultQueue, &result, 0U) == pdTRUE) {
    const bool matches = pairingPersistencePending &&
                         result.exchangeRequestId == pendingPairingExchangeRequestId;
    if (result.stage == PairingPersistenceStage::Prepared) {
      PairingPersistenceDecision decision{};
      decision.exchangeRequestId = result.exchangeRequestId;
      decision.commit = matches && result.success &&
                        static_cast<std::int32_t>(nowMs - result.deadlineMs) < 0;
      if (decision.commit) {
        pairingClients.clearSensitive();
        pairingClients = result.candidate;
        pairingStorageValid = true;
        networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                                  activeRecipeId.data());
      }
      if (xQueueSend(pairingPersistenceDecisionQueue, &decision, 0U) != pdTRUE && decision.commit) {
        pairingClients.clearSensitive();
        pairingClients = result.previous;
        networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                                  activeRecipeId.data());
      }
    } else if (matches) {
      pairingPersistencePending = false;
      pendingPairingExchangeRequestId = 0U;
      pendingPairingPersistenceDeadlineMs = 0U;
      pairingStorageValid = result.storageValid;
      if (!result.success) {
        pairingClients.clearSensitive();
        pairingClients = result.previous;
      } else if (result.revokedClientId[0] != '\0') {
        networkApi.revokeClientSession(result.revokedClientId.data());
      }
      pendingPairingPrevious.clearSensitive();
      if (!result.deliverToken) {
        printPairingEvent(result.success, result.success ? "PAIRING_CLIENT_REVOKED"
                                                        : "PAIRING_REVOKE_FAILED");
      }
      networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                                activeRecipeId.data());
    }
    result.previous.clearSensitive();
    result.candidate.clearSensitive();
  }
  if (pairingPersistencePending && pendingPairingPersistenceDeadlineMs != 0U &&
      static_cast<std::int32_t>(nowMs - pendingPairingPersistenceDeadlineMs) >= 0) {
    pairingPersistencePending = false;
    pendingPairingExchangeRequestId = 0U;
    pendingPairingPersistenceDeadlineMs = 0U;
    pairingStorageValid = false;
    pairingClients.clearSensitive();
    pairingClients = pendingPairingPrevious;
    pendingPairingPrevious.clearSensitive();
    networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                              activeRecipeId.data());
  }
}

void processPairingExchangeRequests(std::uint32_t nowMs) {
  if (pairingExchangeQueue == nullptr || pairingExchangeResponseQueue == nullptr) return;
  PairingExchangeRequest request{};
  if (xQueueReceive(pairingExchangeQueue, &request, 0U) != pdTRUE) return;
  const bool expired = static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0;
  const bool queued = !expired && beginPairingExchangePersistence(request);
  if (!queued) {
    PairingExchangeResponse response{};
    response.requestId = request.requestId;
    response.success = false;
    (void)xQueueSend(pairingExchangeResponseQueue, &response, 0U);
  }
  volatile char* requestCode = request.pairingCode.data();
  for (std::size_t index = 0U; index < request.pairingCode.size(); ++index) requestCode[index] = '\0';
}

RecipeStoreResult handleRecipeMutation(RecipeMutationAction action, const char* id,
                                       const coffeeroast::Recipe* recipe, bool usbSelfRequest) {
  if (id == nullptr || !coffeeroast::validControlIdentifier(id, kRecipeIdCapacity)) {
    return RecipeStoreResult::InvalidId;
  }
  if (recipeMutationQueue == nullptr || recipeApiResponseQueue == nullptr ||
      recipeStorageTaskHandle == nullptr) {
    return RecipeStoreResult::StorageUnavailable;
  }
  RecipeMutationRequest& request = recipeApiRequestScratch;
  std::memset(&request, 0, sizeof(request));
  request.action = RecipeMutationAction::Upsert;
  request.action = action;
  request.usbSelfRequest = usbSelfRequest;
  std::strncpy(request.id.data(), id, request.id.size() - 1U);
  if (action == RecipeMutationAction::Upsert ||
      action == RecipeMutationAction::UpsertAndActivate) {
    if (recipe == nullptr || !coffeeroast::encodeRecipeRecord(*recipe, request.record,
                                                               request.recordSize)) {
      return RecipeStoreResult::InvalidRecipe;
    }
  }
  const std::uint32_t requestId = allocateRecipeRequestId();
  RecipeMutationResponse stale{};
  while (xQueueReceive(recipeApiResponseQueue, &stale, 0U) == pdTRUE) {}
  request.requestId = requestId;
  request.deadlineMs = millis() + 8'000U;
  if (xQueueSend(recipeMutationQueue, &request, 0U) != pdTRUE) {
    return RecipeStoreResult::StorageUnavailable;
  }
  const TickType_t started = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(9'000U);
  for (;;) {
    const TickType_t elapsed = xTaskGetTickCount() - started;
    if (elapsed >= timeout) return RecipeStoreResult::StorageUnavailable;
    RecipeMutationResponse response{};
    if (xQueueReceive(recipeApiResponseQueue, &response, timeout - elapsed) != pdTRUE) {
      return RecipeStoreResult::StorageUnavailable;
    }
    if (response.requestId == requestId) return response.result;
  }
}

void publishRecipeMutationResponse(const RecipeMutationRequest& request,
                                   RecipeStoreResult result) {
  if (request.serialCompletion) {
    if (recipeCompletionQueue != nullptr) {
      RecipeMutationCompletion completion{};
      completion.result = result;
      completion.requestId = request.requestId;
      (void)xQueueOverwrite(recipeCompletionQueue, &completion);
    }
    return;
  }
  if (recipeApiResponseQueue != nullptr) {
    RecipeMutationResponse response{};
    response.requestId = request.requestId;
    response.result = result;
    (void)xQueueSend(recipeApiResponseQueue, &response, pdMS_TO_TICKS(100U));
  }
}

void recipeStorageTaskLoop() {
  for (;;) {
    RecipeMutationRequest& request = recipeStorageRequestScratch;
    std::memset(&request, 0, sizeof(request));
    request.action = RecipeMutationAction::Upsert;
    if (xQueueReceive(recipeMutationQueue, &request, portMAX_DELAY) != pdTRUE) continue;

    RecipeAuthorizationRequest authorization{};
    authorization.action = request.action;
    authorization.id = request.id;
    authorization.requestId = request.requestId;
    authorization.deadlineMs = request.deadlineMs;
    authorization.usbSelfRequest = request.usbSelfRequest;
    RecipeStoreResult result = RecipeStoreResult::StorageUnavailable;
    RecipeAuthorizationDecision& decision = recipeStorageDecisionScratch;
    std::memset(&decision, 0, sizeof(decision));
    decision.result = RecipeStoreResult::Busy;
    if (recipeAuthorizationDecisionQueue != nullptr) {
      (void)xQueueReset(recipeAuthorizationDecisionQueue);
    }
    const bool authorizationQueued = recipeAuthorizationQueue != nullptr &&
        xQueueSend(recipeAuthorizationQueue, &authorization, pdMS_TO_TICKS(100U)) == pdTRUE;
    const bool decisionReceived = authorizationQueued && recipeAuthorizationDecisionQueue != nullptr &&
        xQueueReceive(recipeAuthorizationDecisionQueue, &decision, pdMS_TO_TICKS(5'200U)) == pdTRUE &&
        decision.requestId == request.requestId;
    if (!decisionReceived) {
      setRecipeMutationBusy(false);
      publishRecipeMutationResponse(request, result);
      continue;
    }
    result = decision.result;
    if (result != RecipeStoreResult::Ok ||
        static_cast<std::int32_t>(millis() - request.deadlineMs) >= 0) {
      if (result == RecipeStoreResult::Ok) {
        result = RecipeStoreResult::StorageUnavailable;
        setRecipeMutationBusy(false);
      }
      publishRecipeMutationResponse(request, result);
      continue;
    }

    const bool upsertAndActivate = request.action == RecipeMutationAction::UpsertAndActivate;
    bool libraryChanged = false;
    bool hadPreviousStoredRecipe = false;
    coffeeroast::Recipe& previousStoredRecipe = recipeStoragePreviousScratch;
    coffeeroast::Recipe& candidate = recipeStorageCandidateScratch;
    std::memset(&previousStoredRecipe, 0, sizeof(previousStoredRecipe));
    std::memset(&candidate, 0, sizeof(candidate));
    if (request.action == RecipeMutationAction::Upsert) {
      result = coffeeroast::decodeRecipeRecord(request.record.data(), request.recordSize, candidate)
          ? recipeStore.upsert(request.id.data(), candidate)
          : RecipeStoreResult::InvalidRecipe;
    } else if (request.action == RecipeMutationAction::Delete) {
      AutoStopConfig previousAutoStop{};
      AutoStopConfig ignored{};
      const AutoStopConfig disabledAutoStop{};
      const bool autoStopReadable = handleAutoStop(AutoStopAction::Read, request.id.data(),
                                                   disabledAutoStop, previousAutoStop);
      const bool autoStopCleared = autoStopReadable &&
          (!previousAutoStop.enabled ||
           handleAutoStop(AutoStopAction::Write, request.id.data(), disabledAutoStop, ignored));
      if (!autoStopCleared) {
        result = RecipeStoreResult::StorageUnavailable;
      } else {
        result = recipeStore.erase(request.id.data());
        if (result != RecipeStoreResult::Ok && previousAutoStop.enabled &&
            !handleAutoStop(AutoStopAction::Write, request.id.data(), previousAutoStop, ignored)) {
          result = RecipeStoreResult::StorageUnavailable;
        }
      }
    } else {
      if (upsertAndActivate) {
        const RecipeStoreResult previousResult = recipeStore.get(request.id.data(), previousStoredRecipe);
        hadPreviousStoredRecipe = previousResult == RecipeStoreResult::Ok;
        if (previousResult != RecipeStoreResult::Ok && previousResult != RecipeStoreResult::NotFound) {
          result = previousResult;
        } else if (!coffeeroast::decodeRecipeRecord(request.record.data(), request.recordSize, candidate)) {
          result = RecipeStoreResult::InvalidRecipe;
        } else {
          result = recipeStore.upsert(request.id.data(), candidate);
          libraryChanged = result == RecipeStoreResult::Ok;
        }
      } else {
        result = recipeStore.get(request.id.data(), candidate);
      }

      if (result == RecipeStoreResult::Ok) {
        const bool persisted = persistRecipe(candidate);
        if (!persisted) {
          const bool restored = decision.hadPreviousRecipe
              ? persistRecipe(decision.previousRecipe)
              : removePreferenceKey(kRecipePreferenceKey);
          (void)restored;
          result = RecipeStoreResult::StorageUnavailable;
        } else {
          RecipeActivationCommit& commit = recipeStorageCommitScratch;
          std::memset(&commit, 0, sizeof(commit));
          commit.recipe = candidate;
          commit.id = request.id;
          commit.requestId = request.requestId;
          commit.deadlineMs = millis() + 750U;
          RecipeActivationResult staleActivation{};
          while (recipeActivationResultQueue != nullptr &&
                 xQueueReceive(recipeActivationResultQueue, &staleActivation, 0U) == pdTRUE) {}
          const bool commitQueued = recipeActivationQueue != nullptr &&
              recipeActivationResultQueue != nullptr &&
              xQueueSend(recipeActivationQueue, &commit, pdMS_TO_TICKS(100U)) == pdTRUE;
          bool committed = false;
          if (commitQueued) {
            const TickType_t started = xTaskGetTickCount();
            const TickType_t timeout = pdMS_TO_TICKS(900U);
            for (;;) {
              const TickType_t elapsed = xTaskGetTickCount() - started;
              if (elapsed >= timeout) break;
              RecipeActivationResult activation{};
              if (xQueueReceive(recipeActivationResultQueue, &activation,
                                timeout - elapsed) != pdTRUE) break;
              if (activation.requestId == request.requestId) {
                committed = activation.committed;
                break;
              }
            }
          }
          if (!committed) {
            const bool restored = decision.hadPreviousRecipe
                ? persistRecipe(decision.previousRecipe)
                : removePreferenceKey(kRecipePreferenceKey);
            result = restored ? RecipeStoreResult::Busy : RecipeStoreResult::StorageUnavailable;
          }
        }
      }
      if (upsertAndActivate && libraryChanged && result != RecipeStoreResult::Ok) {
        const RecipeStoreResult rollbackResult = hadPreviousStoredRecipe
            ? recipeStore.upsert(request.id.data(), previousStoredRecipe)
            : recipeStore.erase(request.id.data());
        if (rollbackResult != RecipeStoreResult::Ok) result = RecipeStoreResult::StorageUnavailable;
      }
    }
    setRecipeMutationBusy(false);
    publishRecipeMutationResponse(request, result);
  }
}

void recipeStorageTaskEntry(void*) {
  recipeStorageTaskLoop();
}

void processRecipeAuthorizationRequests(std::uint32_t nowMs) {
  if (recipeAuthorizationQueue == nullptr || recipeAuthorizationDecisionQueue == nullptr) return;
  RecipeAuthorizationRequest request{};
  if (xQueueReceive(recipeAuthorizationQueue, &request, 0U) != pdTRUE) return;

  RecipeAuthorizationDecision& decision = recipeAuthorizationDecisionScratch;
  std::memset(&decision, 0, sizeof(decision));
  decision.result = RecipeStoreResult::Busy;
  decision.requestId = request.requestId;
  const auto state = controller.snapshot().state;
  const bool quiescent = state == coffeeroast::RoastState::Idle ||
                         state == coffeeroast::RoastState::Ready ||
                         state == coffeeroast::RoastState::Completed;
  const bool activeConflict =
      (request.action == RecipeMutationAction::Upsert ||
       request.action == RecipeMutationAction::Delete) &&
      activeRecipeId[0] != '\0' && std::strcmp(request.id.data(), activeRecipeId.data()) == 0;
  const bool builtInImmutable =
      (request.action == RecipeMutationAction::Upsert ||
       request.action == RecipeMutationAction::Delete) &&
      isBuiltInRecipeId(request.id.data());
  if (static_cast<std::int32_t>(nowMs - request.deadlineMs) >= 0) {
    decision.result = RecipeStoreResult::StorageUnavailable;
  } else if (builtInImmutable) {
    decision.result = RecipeStoreResult::BuiltInImmutable;
  } else if (activeConflict) {
    decision.result = RecipeStoreResult::ActiveConflict;
  } else if (!quiescent || !recoveryApAllowsControl(request.usbSelfRequest) ||
             recoveryApStartPending || recoveryCandidateStartPending || recoveryWifiTransitionPending || wifiTestPending ||
             wifiCandidateStartPending ||
             wifiScanPending || activeRunContextValid || runFinishQueued || recipeMutationBusy() ||
             runStartPersistencePending || runClearPersistencePending || pairingPersistencePending ||
             wifiPersistencePending) {
    decision.result = RecipeStoreResult::Busy;
  } else {
    setRecipeMutationBusy(true);
    decision.result = RecipeStoreResult::Ok;
    decision.previousRecipe = activeRecipe;
    decision.hadPreviousRecipe = recipeLoaded;
  }
  if (xQueueOverwrite(recipeAuthorizationDecisionQueue, &decision) != pdTRUE &&
      decision.result == RecipeStoreResult::Ok) {
    setRecipeMutationBusy(false);
  }
}

void processRecipeActivationCommits() {
  if (recipeActivationQueue == nullptr) return;
  RecipeActivationCommit& commit = recipeActivationCommitScratch;
  std::memset(&commit, 0, sizeof(commit));
  if (xQueueReceive(recipeActivationQueue, &commit, 0U) != pdTRUE) return;
  const auto state = controller.snapshot().state;
  const bool quiescent = state == coffeeroast::RoastState::Idle ||
                         state == coffeeroast::RoastState::Ready ||
                         state == coffeeroast::RoastState::Completed;
  bool success = false;
  if (static_cast<std::int32_t>(millis() - commit.deadlineMs) < 0 && recipeMutationBusy() &&
      quiescent && !activeRunContextValid && !runFinishQueued &&
      loadControllerRecipeWithMachineCalibration(commit.recipe, storedCalibration)) {
    activeRecipe = commit.recipe;
    activeRecipeId = commit.id;
    recipeLoaded = true;
    success = true;
    networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients, activeRecipeId.data());
  publishFanState();
  }
  if (recipeActivationResultQueue != nullptr) {
    RecipeActivationResult result{};
    result.requestId = commit.requestId;
    result.committed = success;
    (void)xQueueOverwrite(recipeActivationResultQueue, &result);
  }
}

void processRecipeMutationCompletions() {
  if (recipeCompletionQueue == nullptr) return;
  RecipeMutationCompletion completion{};
  const bool received = xQueueReceive(recipeCompletionQueue, &completion, 0U) == pdTRUE;
  if ((!received || completion.requestId != serialRecipeCommitRequestId) &&
      serialRecipeCommitPending &&
      static_cast<std::int32_t>(millis() - serialRecipeCommitDeadlineMs) >= 0) {
    serialRecipeCommitPending = false;
    serialRecipeCommitRequestId = 0U;
    serialRecipeCommitDeadlineMs = 0U;
    printReply(false, "RECIPE_PERSIST_TIMEOUT");
    return;
  }
  if (!received || !serialRecipeCommitPending ||
      completion.requestId != serialRecipeCommitRequestId) return;
  serialRecipeCommitPending = false;
  serialRecipeCommitRequestId = 0U;
  serialRecipeCommitDeadlineMs = 0U;
  switch (completion.result) {
    case RecipeStoreResult::Ok:
      stagingActive = false;
      printReply(true, "RECIPE_COMMITTED_PERSISTENT");
      return;
    case RecipeStoreResult::Busy:
      printReply(false, "CONTROLLER_BUSY");
      return;
    case RecipeStoreResult::InvalidRecipe:
      printReply(false, "RECIPE_REJECTED");
      return;
    case RecipeStoreResult::Full:
      printReply(false, "RECIPE_LIBRARY_FULL");
      return;
    case RecipeStoreResult::ActiveConflict:
      printReply(false, "ACTIVE_RECIPE_CONFLICT");
      return;
    case RecipeStoreResult::BuiltInImmutable:
      printReply(false, "BUILTIN_RECIPE_IMMUTABLE");
      return;
    case RecipeStoreResult::InvalidId:
    case RecipeStoreResult::NotFound:
    case RecipeStoreResult::StorageUnavailable:
    case RecipeStoreResult::Corrupt:
      printReply(false, "RECIPE_PERSIST_FAILED");
      return;
  }
  printReply(false, "RECIPE_PERSIST_FAILED");
}

bool reconnectSavedWifi() {
  if (recoveryNetworkCommandQueue == nullptr || recoveryNetworkTaskHandle == nullptr) return false;
  RecoveryNetworkCommand command{};
  if (wifiConfigured) {
    command.action = RecoveryNetworkAction::ConnectSaved;
    command.credentials = savedWifi;
    command.keepStation = recoveryApActive;
    command.autoReconnect = true;
    std::strncpy(command.hostname.data(), wifiHostname, command.hostname.size() - 1U);
  } else if (recoveryApActive) {
    return true;
  } else {
    command.action = RecoveryNetworkAction::Disconnect;
    command.eraseDriverConfig = false;
  }
  const bool queued = xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
  securelyClear(command.credentials.ssid);
  securelyClear(command.credentials.passphrase);
  return queued;
}

bool beginWifiTest(const coffeeroast::WifiCredentials& credentials, bool candidate) {
  resetWifiFailure();
  if (recoveryNetworkCommandQueue == nullptr || recoveryNetworkTaskHandle == nullptr ||
      wifiCandidateStartPending || recoveryCandidateStartPending ||
      !coffeeroast::validWifiCredentials(credentials)) return false;
  const bool fromRecovery = recoveryApActive;
  RecoveryNetworkCommand command{};
  command.action = RecoveryNetworkAction::BeginCandidate;
  command.recoveryTransition = fromRecovery;
  command.credentials = credentials;
  std::strncpy(command.hostname.data(), wifiHostname, command.hostname.size() - 1U);
  if (xQueueSend(recoveryNetworkCommandQueue, &command, 0U) != pdTRUE) {
    securelyClear(command.credentials.ssid);
    securelyClear(command.credentials.passphrase);
    return false;
  }
  pendingWifi = credentials;
  wifiCandidatePending = candidate;
  wifiCandidateFromRecovery = fromRecovery;
  if (fromRecovery) recoveryCandidateStartPending = true;
  else wifiCandidateStartPending = true;
  securelyClear(command.credentials.ssid);
  securelyClear(command.credentials.passphrase);
  return true;
}

void printWifiScanResults(const RecoveryNetworkResult& result) {
  serialOutput.print("{\"ok\":true,\"code\":\"WIFI_SCAN_RESULTS\",\"networks\":[");
  for (std::size_t index = 0U; index < result.scanCount; ++index) {
    if (index > 0U) serialOutput.print(',');
    serialOutput.print("{\"ssid\":");
    printJsonString(result.scanEntries[index].ssid.data());
    serialOutput.print(",\"rssiDbm\":");
    serialOutput.print(result.scanEntries[index].rssiDbm);
    serialOutput.print(",\"encrypted\":");
    serialOutput.print(result.scanEntries[index].encrypted ? "true" : "false");
    serialOutput.print('}');
  }
  serialOutput.println("]}");
}

void processWifiPersistenceResults() {
  if (wifiPersistenceResultQueue == nullptr) return;
  WifiPersistenceResult result{};
  while (xQueueReceive(wifiPersistenceResultQueue, &result, 0U) == pdTRUE) {
    if (!wifiPersistencePending || result.requestId != pendingWifiPersistenceRequestId) {
      securelyClear(result.candidate.ssid);
      securelyClear(result.candidate.passphrase);
      continue;
    }
    wifiPersistencePending = false;
    pendingWifiPersistenceRequestId = 0U;
    if (result.action == WifiPersistenceAction::Persist) {
      if (result.success) {
        securelyClear(savedWifi.ssid);
        securelyClear(savedWifi.passphrase);
        savedWifi = result.candidate;
        wifiConfigured = true;
        const bool recoveryCandidate = wifiCandidateFromRecovery;
        wifiCandidateFromRecovery = false;
        if (recoveryCandidate && !stopRecoveryAp()) {
          recoveryApDeadlineMs = millis() + 1'000U;
          printWifiEvent(false, "RECOVERY_AP_STOP_QUEUE_FULL");
        }
        RecoveryNetworkCommand command{};
        command.action = RecoveryNetworkAction::SetAutoReconnect;
        command.autoReconnect = true;
        const bool queued = recoveryNetworkCommandQueue != nullptr &&
            xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
        printWifiEvent(queued, queued ? "WIFI_CONNECTED" : "WIFI_AUTORECONNECT_FAILED");
      } else {
        if (wifiCandidateFromRecovery) {
          wifiCandidateFromRecovery = false;
          recoveryApDeadlineMs = millis() + kRecoveryApLifetimeMs;
        }
        printWifiEvent(false, result.storageValid ? "WIFI_PERSIST_FAILED"
                                                  : "WIFI_STORAGE_RECOVERY_FAILED");
        (void)reconnectSavedWifi();
      }
    } else {
      if (result.success) {
        wifiConfigured = false;
        securelyClear(savedWifi.ssid);
        securelyClear(savedWifi.passphrase);
        securelyClear(pendingWifi.ssid);
        securelyClear(pendingWifi.passphrase);
        printWifiEvent(true, "WIFI_FORGOTTEN");
      } else {
        (void)reconnectSavedWifi();
        printWifiEvent(false, "WIFI_FORGET_FAILED");
      }
    }
    securelyClear(result.candidate.ssid);
    securelyClear(result.candidate.passphrase);
  }
}

void onWifiStationEvent(arduino_event_id_t event, arduino_event_info_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    staAssociated = true;
  } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    const auto reason = info.wifi_sta_disconnected.reason;
    // 8 = ASSOC_LEAVE: our own disconnect before the candidate join.
    if (reason == 8U) return;
    staAssociated = false;
    staDisconnectReason = static_cast<std::uint8_t>(reason);
  }
}

void resetWifiFailure() {
  staDisconnectReason = 0U;
  staAssociated = false;
  lastWifiFailureReason = 0U;
  lastWifiFailure = nullptr;
}

void reportWifiTestFailure() {
  lastWifiFailureReason = staDisconnectReason;
  lastWifiFailure = coffeeroast::wifiFailureName(staAssociated, lastWifiFailureReason);
  serialOutput.print("{\"ok\":false,\"code\":\"WIFI_TEST_FAILED\",\"reason\":\"");
  serialOutput.print(lastWifiFailure);
  serialOutput.print("\",\"disconnectReason\":");
  serialOutput.print(static_cast<unsigned int>(lastWifiFailureReason));
  serialOutput.println("}");
}

// wifi.forget also works while the automatic setup AP is on.
bool wifiForgetAllowed() {
  if (recoveryApActive && recoveryApAutomatic) {
    return recoveryQuiescent() && !recoveryWifiTransitionPending;
  }
  return wifiOperationAllowed();
}

void batchMassPersistenceTaskEntry(void*) {
  for (;;) {
    std::uint16_t massG = 0U;
    if (xQueueReceive(batchMassPersistenceQueue, &massG, portMAX_DELAY) != pdTRUE) continue;
    while (!lockPreferences()) vTaskDelay(pdMS_TO_TICKS(100U));
    preferences.putUShort(kBatchMassPreferenceKey, massG);
    unlockPreferences();
  }
}

// The last chosen batch mass survives a restart. Anything outside 90-150 g is ignored.
void restoreBatchMass() {
  const std::uint16_t massG = preferences.getUShort(kBatchMassPreferenceKey, 0U);
  if (!coffeeroast::validBatchMassG(massG)) return;
  selectedBatchMassG = massG;
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  networkApi.updateBatchMass(
      massG, coffeeroast::scaledBatchFanPercent(storedCalibration.fan, massG));
#endif
}

bool wifiStationHasAddress() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
}

void processWifi(std::uint32_t nowMs) {
  if (!wifiTestPending) {
    return;
  }
  if (wifiStationHasAddress()) {
    const bool candidate = wifiCandidatePending;
    wifiTestPending = false;
    wifiCandidatePending = false;
    if (candidate) {
      const bool queued = queueWifiPersistence(WifiPersistenceAction::Persist, &pendingWifi);
      securelyClear(pendingWifi.ssid);
      securelyClear(pendingWifi.passphrase);
      if (!queued) {
        if (wifiCandidateFromRecovery) {
          wifiCandidateFromRecovery = false;
          recoveryApDeadlineMs = nowMs + kRecoveryApLifetimeMs;
        }
        printWifiEvent(false, "WIFI_PERSIST_QUEUE_FULL");
        (void)reconnectSavedWifi();
      }
      return;
    }
    securelyClear(pendingWifi.ssid);
    securelyClear(pendingWifi.passphrase);
    RecoveryNetworkCommand command{};
    command.action = RecoveryNetworkAction::SetAutoReconnect;
    command.autoReconnect = true;
    const bool queued = recoveryNetworkCommandQueue != nullptr &&
        xQueueSend(recoveryNetworkCommandQueue, &command, 0U) == pdTRUE;
    printReply(queued, queued ? "WIFI_CONNECTED" : "WIFI_AUTORECONNECT_FAILED");
    return;
  }
  if (static_cast<std::int32_t>(nowMs - wifiTestDeadlineMs) >= 0) {
    wifiTestPending = false;
    wifiCandidatePending = false;
    if (wifiCandidateFromRecovery) {
      wifiCandidateFromRecovery = false;
      recoveryApDeadlineMs = nowMs + kRecoveryApLifetimeMs;
    }
    securelyClear(pendingWifi.passphrase);
    reportWifiTestFailure();
    reconnectSavedWifi();
  }
}

void invalidateFanLimitAfterWorkerFailure() {
  if (!fanLimitPersistencePending) return;
  // Worker may have written a different ceiling; its result did not reach the owner.
  // Do not continue output against an unverified durable record.
  fanLimitPersistencePending = false;
  fanLimitPersistenceFailed = true;
  confirmedFanLimit = {};
  controller.invalidateAbsoluteFanLimit();
  forceSafePins();
  publishFanState();
}

bool processWorkerDeliveryFailures(std::uint32_t nowMs) {
  const std::uint32_t failures = takeWorkerDeliveryFailures();
  if (failures == 0U) return false;
  const auto previousState = controller.snapshot().state;
  if (activeRunContextValid && isActiveRunState(previousState)) {
    (void)enqueueControlEndForActiveRun(nowMs, coffeeroast::RoastLogEndReason::Fault);
  }
  calibrationRunner.abort();
  writeHeaterOutput(false, 0.0F, "protection");
  if ((failures & kRunWorkerFailure) != 0U) {
    runStartPersistencePending = false;
    runClearPersistencePending = false;
    interruptedRecoveryPersistencePending = false;
    pendingRunStartRequestId = 0U;
    pendingRunClearRequestId = 0U;
    pendingInterruptedRecoveryRequestId = 0U;
    nextInterruptedRecoveryAttemptMs = nowMs + 5'000U;
  }
  if ((failures & kWifiWorkerFailure) != 0U) {
    wifiPersistencePending = false;
    pendingWifiPersistenceRequestId = 0U;
    wifiForgetDisconnectPending = false;
    (void)reconnectSavedWifi();
  }
  if ((failures & kRecoveryNetworkWorkerFailure) != 0U) {
    recoveryApStartPending = false;
    recoveryApStopPending = false;
    recoveryCandidateStartPending = false;
    recoveryWifiTransitionPending = false;
    recoveryWifiRequestFromRecovery = false;
    recoveryWifiTransitionMs = 0U;
    wifiCandidateStartPending = false;
    wifiScanPending = false;
    wifiForgetDisconnectPending = false;
    wifiTestPending = false;
    wifiCandidatePending = false;
    clearRecoveryApState();
    securelyClear(recoveryWifiCredentials.ssid);
    securelyClear(recoveryWifiCredentials.passphrase);
    securelyClear(pendingWifi.ssid);
    securelyClear(pendingWifi.passphrase);
  }
  if ((failures & kPairingWorkerFailure) != 0U) {
    pairingPersistencePending = false;
    pendingPairingExchangeRequestId = 0U;
    pendingPairingPersistenceDeadlineMs = 0U;
    pairingStorageValid = false;
    pairingClients.clearSensitive();
    pairingClients = pendingPairingPrevious;
    pendingPairingPrevious.clearSensitive();
  }
  if ((failures & kCalibrationWorkerFailure) != 0U) {
    invalidateFanLimitAfterWorkerFailure();
    calibrationPersistencePending = false;
    calibrationPersistenceFailed = true;
    calibrationPersistenceAttempted = true;
    if (serialConfigWritePending) {
      serialConfigWritePending = false;
      serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_WORKER_FAILED\",\"revision\":0}");
    }
  }
  controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
  applyOutput(controller.snapshot(), 0U);
  processRoastLogging(nowMs, previousState, controller.snapshot());
  networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients,
                            activeRecipeId.data());
  serialOutput.print("{\"ok\":false,\"code\":\"ADAPTER_WORKER_FAILURE\",\"mask\":");
  serialOutput.print(failures);
  serialOutput.println("}");
  return true;
}

void printInfo() {
  serialOutput.print("{\"product\":\"CoffeeRoast\",\"firmware\":\"");
  serialOutput.print(kFirmwareVersion);
  serialOutput.print("\",\"protocol\":");
  serialOutput.print(kProtocolVersion);
  serialOutput.print(",\"hardware\":\"");
  serialOutput.print(kHardwareId);
  serialOutput.print("\",\"heaterMode\":\"zero-cross-window\",\"heaterWindowMs\":500,\"fanMode\":\"");
  serialOutput.print(fanModeName());
  serialOutput.print("\",\"fanFeedbackRequired\":");
  serialOutput.print(kOpenLoopHeatingAllowed ? "false" : "true");
  serialOutput.print(",\"fanPwmHz\":");
  serialOutput.print(kFanPwmFrequencyHz);
  serialOutput.print(",\"controlLoopStallMs\":");
  serialOutput.print(kControlLoopStallMs);
  serialOutput.print(",\"watchdogLoopPhase\":");
  serialOutput.print(watchdogLoopPhase);
  serialOutput.print(",\"usbHttpBridge\":true,\"usbHttpBridgeVersion\":1,\"usbHttpMaxRequestBytes\":8192,\"usbHttpMaxResponseBytes\":131072");
  serialOutput.print(",\"recipePersistence\":\"nvs-crc32\",\"recipeStorageReady\":");
  serialOutput.print(recipeStorageReady ? "true" : "false");
  serialOutput.print(",\"wifiProvisioning\":\"usb-serial\",\"localApi\":\"control-v1\",\"telemetry\":\"poll-history-v1+websocket-v1\",\"pairingConfigured\":");
  serialOutput.print(pairingClients.count() > 0U ? "true" : "false");
  serialOutput.print(",\"pairedClientCount\":");
  serialOutput.print(pairingClients.count());
  serialOutput.print(",\"pairedClientLimit\":");
  serialOutput.print(coffeeroast::kMaximumPairingClients);
  serialOutput.print(",\"pairingStorageValid\":");
  serialOutput.print(pairingStorageValid ? "true" : "false");
  serialOutput.print(",\"legacySharedPairingIgnored\":");
  serialOutput.print(legacyPairingIgnored ? "true" : "false");
  serialOutput.print(",\"hostname\":");
  printJsonString(wifiHostname);
  serialOutput.println("}");
}

void printStatus() {
  const auto status = liveOutputSnapshot(millis());
  serialOutput.print("{\"state\":\"");
  serialOutput.print(coffeeroast::stateName(status.state));
  serialOutput.print("\",\"fault\":\"");
  serialOutput.print(coffeeroast::faultName(status.fault));
  serialOutput.print("\",\"elapsedMs\":");
  serialOutput.print(status.elapsedMs);
  serialOutput.print(",\"temperatureC\":");
  if (std::isfinite(status.temperatureC)) serialOutput.print(status.temperatureC, 2); else serialOutput.print("null");
  serialOutput.print(",\"targetC\":");
  serialOutput.print(status.targetC, 2);
  serialOutput.print(",\"heaterDemandPercent\":");
  serialOutput.print(status.heaterDemandPercent, 2);
  serialOutput.print(",\"heaterOn\":");
  serialOutput.print(status.heaterOn ? "true" : "false");
  serialOutput.print(",\"fanDemandPercent\":");
  serialOutput.print(status.fanDemandPercent, 2);
  serialOutput.print(",\"fanAppliedPercent\":");
  serialOutput.print(fanAppliedPercent, 2);
  serialOutput.print(",\"fanFeedbackValid\":");
  serialOutput.print("false");
  serialOutput.print(",\"recipeLoaded\":");
  serialOutput.print(recipeLoaded ? "true" : "false");
  appendWifiStatusFields();
  serialOutput.println("}");
}

void beginRecipe(const coffeeroast::ParsedCommand& command) {
  if (serialRecipeCommitPending) {
    printReply(false, "RECIPE_COMMIT_PENDING");
    return;
  }
  stagingRecipe = {};
  stagingRecipe.schemaVersion = 1;
  stagingRecipe.revision = command.revision;
  stagingRecipe.pointCount = command.pointCount;
  stagingRecipe.pid.kp = command.kp;
  stagingRecipe.pid.ki = command.ki;
  stagingRecipe.pid.kd = command.kd;
  stagingRecipe.pid.futureMs = command.futureMs;
  std::fill(std::begin(stagingReceived), std::end(stagingReceived), false);
  stagingActive = true;
  printReply(true, "RECIPE_STAGING_STARTED");
}

void addRecipePoint(const coffeeroast::ParsedCommand& command) {
  if (serialRecipeCommitPending) {
    printReply(false, "RECIPE_COMMIT_PENDING");
    return;
  }
  if (!stagingActive || command.pointIndex >= stagingRecipe.pointCount) {
    printReply(false, "INVALID_RECIPE_POINT");
    return;
  }
  stagingRecipe.points[command.pointIndex] = {command.pointTimeMs, command.targetC, command.fanPercent};
  stagingReceived[command.pointIndex] = true;
  printReply(true, "RECIPE_POINT_ACCEPTED");
}

void commitRecipe() {
  if (serialRecipeCommitPending) {
    printReply(false, "RECIPE_COMMIT_PENDING");
    return;
  }
  if (!stagingActive) {
    printReply(false, "NO_STAGED_RECIPE");
    return;
  }
  for (std::size_t index = 0; index < stagingRecipe.pointCount; ++index) {
    if (!stagingReceived[index]) {
      printReply(false, "MISSING_RECIPE_POINT");
      return;
    }
  }
  if (!controllerAllowsRecipeLoad()) {
    printReply(false, "CONTROLLER_BUSY");
    return;
  }
  if (coffeeroast::validateRecipe(stagingRecipe) != coffeeroast::RecipeError::None) {
    printReply(false, "RECIPE_REJECTED");
    return;
  }
  if (recipeStorageTaskHandle == nullptr || recipeMutationQueue == nullptr ||
      recipeCompletionQueue == nullptr) {
    printReply(false, "RECIPE_PERSIST_FAILED");
    return;
  }
  RecipeMutationRequest request{};
  request.action = RecipeMutationAction::UpsertAndActivate;
  std::strncpy(request.id.data(), "serial", request.id.size() - 1U);
  if (!coffeeroast::encodeRecipeRecord(stagingRecipe, request.record, request.recordSize)) {
    printReply(false, "RECIPE_REJECTED");
    return;
  }
  request.requestId = allocateRecipeRequestId();
  request.deadlineMs = millis() + 5'000U;
  request.serialCompletion = true;
  request.usbSelfRequest = true;
  serialRecipeCommitPending = true;
  serialRecipeCommitRequestId = request.requestId;
  serialRecipeCommitDeadlineMs = request.deadlineMs + 2'000U;
  if (xQueueSend(recipeMutationQueue, &request, 0U) != pdTRUE) {
    serialRecipeCommitPending = false;
    serialRecipeCommitRequestId = 0U;
    serialRecipeCommitDeadlineMs = 0U;
    printReply(false, "RECIPE_PERSIST_FAILED");
  }
}

void printConfigSchema() {
  serialOutput.println("{\"kind\":\"config.schema\",\"schemaVersion\":1,\"revision\":1,\"groups\":[{\"id\":\"fan\",\"label\":\"Lüfter\",\"settings\":[{\"key\":\"fanControlMode\",\"label\":\"Ansteuerung\",\"type\":\"enum\",\"exportable\":true,\"options\":[\"pwm-open-loop\",\"esc-servo-pwm-open-loop\"]},{\"key\":\"startFanPercent\",\"label\":\"Startwert und Obergrenze\",\"type\":\"number\",\"exportable\":true,\"unit\":\"%\",\"min\":5,\"max\":100,\"step\":0.1},{\"key\":\"minimumFanPercent\",\"label\":\"Mindestwert\",\"type\":\"number\",\"exportable\":true,\"unit\":\"%\",\"min\":5,\"max\":100,\"step\":0.1},{\"key\":\"fallbackFanPercent\",\"label\":\"Fallback-Wert\",\"type\":\"number\",\"exportable\":true,\"unit\":\"%\",\"min\":5,\"max\":100,\"step\":0.1}]},{\"id\":\"pid\",\"label\":\"PID-Regler\",\"settings\":[{\"key\":\"pidKp\",\"label\":\"Proportionalanteil Kp\",\"type\":\"number\",\"exportable\":true,\"min\":0,\"max\":100,\"step\":0.000001},{\"key\":\"pidKi\",\"label\":\"Integralanteil Ki\",\"type\":\"number\",\"exportable\":true,\"min\":0,\"max\":100,\"step\":0.000001},{\"key\":\"pidKd\",\"label\":\"Differentialanteil Kd\",\"type\":\"number\",\"exportable\":true,\"min\":0,\"max\":1000,\"step\":0.000001},{\"key\":\"pidDerivativeFilter\",\"label\":\"D-Filter\",\"type\":\"number\",\"exportable\":true,\"min\":0,\"max\":1,\"step\":0.000001},{\"key\":\"pidFutureMs\",\"label\":\"Vorschauzeit\",\"type\":\"number\",\"exportable\":true,\"unit\":\"ms\",\"min\":0,\"max\":600000,\"step\":1},{\"key\":\"pidIntegralMin\",\"label\":\"Integralgrenze unten\",\"type\":\"number\",\"exportable\":true,\"min\":-100000,\"max\":99999,\"step\":0.000001},{\"key\":\"pidIntegralMax\",\"label\":\"Integralgrenze oben\",\"type\":\"number\",\"exportable\":true,\"min\":-99999,\"max\":100000,\"step\":0.000001}]},{\"id\":\"sensor\",\"label\":\"Temperaturkorrektur: 20 + Faktor × (Rohwert − 20)\",\"settings\":[{\"key\":\"temperatureFactor\",\"label\":\"Gerätefaktor\",\"type\":\"number\",\"exportable\":true,\"min\":0.5,\"max\":1.5,\"step\":0.001,\"default\":1}]}]}");
}

void printConfigValues() {
  const auto& fan = calibrationPersistentState.currentValid ? calibrationPersistentState.current.fan : activeCalibrationFan;
  const float base = fan.valid ? fan.anchorFanPercent :
      coffeeroast::defaultMachineCalibration(fanControlMode).fan.anchorFanPercent;
  const float minimum = fan.valid ? fan.minimumFanPercent : controllerConfig().minimumHeatingFanPercent;
  const float fallback = fan.valid ? fan.fallbackFanPercent : controllerConfig().fallbackFanPercent;
  const auto pid = coffeeroast::machinePidOrDefault(calibrationPersistentState.current);
  serialOutput.print("{\"kind\":\"config.values\",\"schemaVersion\":1,\"revision\":"); serialOutput.print(calibrationPersistentState.version);
  serialOutput.print(",\"temperatureConfigValid\":"); serialOutput.print(temperatureConfigValid ? "true" : "false");
  serialOutput.print(",\"temperaturePending\":"); serialOutput.print(temperatureWritePending ? "true" : "false");
  serialOutput.print(",\"temperatureFailed\":"); serialOutput.print(temperatureWriteFailed ? "true" : "false");
  serialOutput.print(",\"values\":{\"fanControlMode\":\""); serialOutput.print(fanModeName());
  serialOutput.print("\",\"startFanPercent\":"); serialOutput.print(base, 2);
  serialOutput.print(",\"minimumFanPercent\":"); serialOutput.print(minimum, 2); serialOutput.print(",\"fallbackFanPercent\":"); serialOutput.print(fallback, 2);
  serialOutput.print(",\"pidKp\":"); serialOutput.print(pid.kp, 6); serialOutput.print(",\"pidKi\":"); serialOutput.print(pid.ki, 6); serialOutput.print(",\"pidKd\":"); serialOutput.print(pid.kd, 6);
  serialOutput.print(",\"pidDerivativeFilter\":"); serialOutput.print(pid.derivativeFilter, 6); serialOutput.print(",\"pidFutureMs\":"); serialOutput.print(pid.futureMs);
  serialOutput.print(",\"pidIntegralMin\":"); serialOutput.print(pid.integralMin, 6); serialOutput.print(",\"pidIntegralMax\":"); serialOutput.print(pid.integralMax, 6);
  serialOutput.print(",\"temperatureFactor\":"); serialOutput.print(static_cast<float>(temperatureFactorMilli)/1000.F, 3); serialOutput.println("}}");
}

CalibrationPersistenceRecord makeSerialConfigBootstrapRecord() {
  CalibrationPersistenceRecord record = coffeeroast::defaultMachineCalibration(fanControlMode);
  record.fan.minimumFanPercent = controllerConfig().minimumHeatingFanPercent;
  record.fan.fallbackFanPercent = controllerConfig().fallbackFanPercent;
  record.report.valid = true;
  record.report.mode = coffeeroast::CalibrationMode::ThermalStep;
  // The persistent wire format predates manual machine configuration and
  // requires one report sample. This bootstrap records only the current safe
  // idle temperature; it performs no heater, fan, or ESC action.
  record.report.sampleCount = 1U;
  const float safeTemperature = std::isfinite(temperatureC)
      ? std::max(-20.0F, std::min(450.0F, temperatureC))
      : 0.0F;
  record.report.baselineTemperatureC = safeTemperature;
  record.report.peakTemperatureC = safeTemperature;
  return record;
}

void printRecoveryApDiagnostics() {
  esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
  esp_netif_t* apInterface = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  const bool dhcpStatusValid = apInterface != nullptr &&
      esp_netif_dhcps_get_status(apInterface, &dhcpStatus) == ESP_OK;
  wifi_sta_list_t stationList{};
  const bool stationListValid = esp_wifi_ap_get_sta_list(&stationList) == ESP_OK;
  std::array<esp_netif_pair_mac_ip_t, kRecoveryApMaximumClients> clients{};
  const std::size_t clientCount = stationListValid
      ? std::min<std::size_t>(stationList.num, clients.size()) : 0U;
  for (std::size_t index = 0U; index < clientCount; ++index) {
    std::memcpy(clients[index].mac, stationList.sta[index].mac, sizeof(clients[index].mac));
  }
  const bool clientIpsValid = apInterface != nullptr && clientCount > 0U &&
      esp_netif_dhcps_get_clients_by_mac(apInterface, static_cast<int>(clientCount),
                                        clients.data()) == ESP_OK;
  serialOutput.print("{\"kind\":\"wifi.ap\",\"active\":");
  serialOutput.print(recoveryApActive ? "true" : "false");
  serialOutput.print(",\"automatic\":");
  serialOutput.print(recoveryApAutomatic ? "true" : "false");
  serialOutput.print(",\"ssid\":");
  printJsonString(recoveryApActive ? recoveryApSsid.data() : nullptr);
  serialOutput.print(",\"ip\":\"");
  serialOutput.print(WiFi.softAPIP());
  serialOutput.print("\",\"subnet\":\"");
  serialOutput.print(WiFi.softAPSubnetMask());
  serialOutput.print("\",\"stations\":");
  serialOutput.print(WiFi.softAPgetStationNum());
  serialOutput.print(",\"maxStations\":");
  serialOutput.print(kRecoveryApMaximumClients);
  serialOutput.print(",\"clientIps\":[");
  for (std::size_t index = 0U; index < clientCount; ++index) {
    if (index > 0U) serialOutput.print(',');
    if (!clientIpsValid || clients[index].ip.addr == 0U) serialOutput.print("null");
    else {
      serialOutput.print('"');
      serialOutput.print(IPAddress(clients[index].ip.addr));
      serialOutput.print('"');
    }
  }
  serialOutput.print(']');
  serialOutput.print(",\"dhcp\":\"");
  serialOutput.print(!dhcpStatusValid ? "unknown" :
      (dhcpStatus == ESP_NETIF_DHCP_STARTED ? "started" :
       (dhcpStatus == ESP_NETIF_DHCP_STOPPED ? "stopped" : "init")));
  serialOutput.println("\"}");
}

void printHttpDiagnostics() {
  // Read-only best-effort diagnostic: never wait for a stopped USB reader.
  // The bridge owns concurrent TX while busy; do not interleave its framing.
  if (serialHttpBridge.busy()) return;
  const auto diagnostic = networkApi.httpDiagnostics();
  char line[1024]{};
  const int length = snprintf(line, sizeof(line),
      "{\"kind\":\"http.diagnostics\",\"iterationStartMs\":%lu,\"iterationEndMs\":%lu,\"phaseMs\":%lu,\"phase\":%lu,\"fd\":%ld,\"acceptedRequests\":%lu,\"headerRequestedBytes\":%lu,\"headerWrittenBytes\":%lu,\"bodyRequestedBytes\":%lu,\"bodyWrittenBytes\":%lu,\"lastError\":%lu,\"lastCloseStartMs\":%lu,\"lastCloseEndMs\":%lu,\"stackFreeBytes\":%lu,\"stackHighWaterBytes\":%lu,\"freeHeapBytes\":%lu,\"internalLargestFreeBytes\":%lu,\"internalMinimumFreeBytes\":%lu,\"psramSizeBytes\":%lu,\"psramFreeBytes\":%lu,\"liveClientCount\":%lu,\"liveClientLimit\":%lu,\"lastWebSocketRejectReason\":%lu,\"lifecycleReasons\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu]}\n",
      static_cast<unsigned long>(diagnostic.iterationStartMs),
      static_cast<unsigned long>(diagnostic.iterationEndMs),
      static_cast<unsigned long>(diagnostic.phaseMs),
      static_cast<unsigned long>(diagnostic.phase),
      static_cast<long>(diagnostic.fd),
      static_cast<unsigned long>(diagnostic.acceptedRequests),
      static_cast<unsigned long>(diagnostic.headerRequestedBytes),
      static_cast<unsigned long>(diagnostic.headerWrittenBytes),
      static_cast<unsigned long>(diagnostic.bodyRequestedBytes),
      static_cast<unsigned long>(diagnostic.bodyWrittenBytes),
      static_cast<unsigned long>(diagnostic.lastError),
      static_cast<unsigned long>(diagnostic.lastCloseStartMs),
      static_cast<unsigned long>(diagnostic.lastCloseEndMs),
      static_cast<unsigned long>(diagnostic.stackFreeBytes),
      static_cast<unsigned long>(diagnostic.stackHighWaterBytes),
      static_cast<unsigned long>(diagnostic.freeHeapBytes),
      static_cast<unsigned long>(diagnostic.internalLargestFreeBytes),
      static_cast<unsigned long>(diagnostic.internalMinimumFreeBytes),
      static_cast<unsigned long>(diagnostic.psramSizeBytes),
      static_cast<unsigned long>(diagnostic.psramFreeBytes),
      static_cast<unsigned long>(diagnostic.liveClientCount),
      static_cast<unsigned long>(diagnostic.liveClientLimit),
      static_cast<unsigned long>(diagnostic.lastWebSocketRejectReason),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[0]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[1]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[2]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[3]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[4]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[5]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[6]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[7]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[8]),
      static_cast<unsigned long>(diagnostic.lifecycleReasons[9]));
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(line)) return;
  // All native USB output has a single owner; diagnostics cannot interleave
  // a partially transmitted RPC frame. Drop only complete unqueued diagnostics.
  line[length - 1] = '\0'; // serializer's terminal newline is supplied by queue
  (void)serialOutput.enqueueLine(line, 1024U);
}

void printTcpDiagnostics() {
  // Snapshot-only, bounded and best effort; no lwIP access or waiting here.
  if (serialHttpBridge.busy()) return;
  const auto sample = copyTcpDiagnostics();
  char line[1024]{};
  const int length = formatTcpDiagnosticsJson(sample, millis(), line, sizeof(line));
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(line)) return;
  (void)serialOutput.enqueueLine(line, sizeof(line));
}

void printTcpAdmission() {
  // Snapshot-only, bounded and best effort; no lwIP access or waiting here.
  if (serialHttpBridge.busy()) return;
  const auto sample = copyTcpAdmission();
  char line[1024]{};
  const int length = formatTcpAdmissionJson(sample, millis(), line, sizeof(line));
  if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(line)) return;
  (void)serialOutput.enqueueLine(line, sizeof(line));
}

bool handleSerialConfiguration(const char* line) {
  if (std::strcmp(line, "get tcp-gates") == 0) { printTcpAdmission(); return true; }
  if (std::strcmp(line, "get tcp") == 0) { printTcpDiagnostics(); return true; }
  if (std::strcmp(line, "wifi ap diag") == 0) { printRecoveryApDiagnostics(); return true; }
  if (std::strcmp(line, "get http") == 0) { printHttpDiagnostics(); return true; }
  if (std::strcmp(line, "config schema") == 0) { printConfigSchema(); return true; }
  if (std::strcmp(line, "config read") == 0) { printConfigValues(); return true; }
  if (std::strncmp(line, "config temperature ", 19U) == 0) {
    unsigned factor = 0;
    const bool valid = coffeeroast::parseTemperatureFactor(line + 19U, factor);
    const bool accepted = valid && queueTemperatureCorrection(factor);
    serialOutput.print("{\"kind\":\"config.temperature\",\"accepted\":");
    serialOutput.print(accepted ? "true" : "false");
    serialOutput.print(",\"code\":\"");
    serialOutput.print(!valid ? "CONFIG_INVALID" : accepted ? "QUEUED_READBACK_REQUIRED" : "CONFIG_BUSY");
    serialOutput.println("\"}");
    return true;
  }
  if (std::strcmp(line, "esc probe") == 0 || std::strcmp(line, "esc read") == 0) { serialOutput.println("{\"kind\":\"esc.identity\",\"supported\":false,\"reason\":\"RC_SERVO_PWM_ONLY\",\"capabilities\":[]}"); return true; }
  if (std::strncmp(line, "esc write ", 10U) == 0) { serialOutput.println("{\"kind\":\"esc.write\",\"ok\":false,\"code\":\"ESC_UNSUPPORTED\",\"revision\":0}"); return true; }
  if (std::strncmp(line, "config write ", 13U) != 0) return false;
  if (!controllerAllowsConfigWrite() || calibrationPersistencePending || serialConfigWritePending) { serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_BUSY\",\"revision\":0}"); return true; }
  coffeeroast::SerialMachineConfigUpdate update{};
  if (!coffeeroast::parseSerialMachineConfigUpdate(line + 13U, update)) { serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_INVALID\",\"revision\":0}"); return true; }
  CalibrationPersistenceRecord record = calibrationPersistentState.currentValid
      ? calibrationPersistentState.current
      : makeSerialConfigBootstrapRecord();
  record.fan.valid = true;
  record.fan.anchorFanPercent = update.startFanPercent;
  record.fan.minimumFanPercent = update.minimumFanPercent;
  record.fan.fallbackFanPercent = update.fallbackFanPercent;
  record.report.suggestedPid = update.pid;
  if (!validCalibrationRecord(record)) { serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_INVALID\",\"revision\":0}"); return true; }
  serialConfigWritePending = queueCalibrationPersistenceRecord(record, update.fanControlMode);
  if (!serialConfigWritePending) serialOutput.println("{\"kind\":\"config.write\",\"ok\":false,\"code\":\"CONFIG_QUEUE_FULL\",\"revision\":0}"); return true;
}

void handleCommand(const char* line) {
  if (serialHttpBridge.handleLine(line)) return;
  if (handleSerialConfiguration(line)) return;
  auto command = coffeeroast::parseCommand(line);
  if (otaActive || otaRebootPending) {
    if (command.type == coffeeroast::CommandType::Stop) {
      forceSafePins();
      printReply(true, "OTA_SAFE_STOP");
      return;
    }
    const bool readOnly = command.type == coffeeroast::CommandType::Info ||
        command.type == coffeeroast::CommandType::Status ||
        command.type == coffeeroast::CommandType::WifiStatus ||
        command.type == coffeeroast::CommandType::PairingList;
    if (!readOnly) {
      securelyClear(command.wifiPassphrase);
      printReply(false, "OTA_BUSY");
      return;
    }
  }
  switch (command.type) {
    case coffeeroast::CommandType::Info:
      printInfo();
      return;
    case coffeeroast::CommandType::Status:
      printStatus();
      return;
    case coffeeroast::CommandType::RecipeBegin:
      beginRecipe(command);
      return;
    case coffeeroast::CommandType::RecipePoint:
      addRecipePoint(command);
      return;
    case coffeeroast::CommandType::RecipeCommit:
      commitRecipe();
      return;
    case coffeeroast::CommandType::WifiStatus:
      printWifiStatus();
      return;
    case coffeeroast::CommandType::WifiProbe:
      printWifiProbe();
      if (wifiConnectivityProbePending || recoveryNetworkCommandQueue == nullptr ||
          recoveryNetworkTaskHandle == nullptr) {
        printReply(false, "WIFI_PROBE_BUSY");
        return;
      }
      {
        RecoveryNetworkCommand request{};
        request.action = RecoveryNetworkAction::ProbeConnectivity;
        if (xQueueSend(recoveryNetworkCommandQueue, &request, 0U) != pdTRUE) {
          printReply(false, "WIFI_PROBE_QUEUE_FULL");
          return;
        }
      }
      wifiConnectivityProbePending = true;
      printReply(true, "WIFI_PROBE_STARTED");
      return;
    case coffeeroast::CommandType::WifiScan: {
      if (recoveryApActive) {
        RecoveryNetworkCommand networkCommand{};
        networkCommand.action = RecoveryNetworkAction::StartScan;
        networkCommand.keepStation = true;
        const bool queued = recoveryQuiescent() && !wifiScanPending &&
            recoveryNetworkCommandQueue != nullptr && recoveryNetworkTaskHandle != nullptr &&
            xQueueSend(recoveryNetworkCommandQueue, &networkCommand, 0U) == pdTRUE;
        if (queued) {
          wifiScanPending = true;
          recoveryWifiScanValid = false;
          networkApi.updateRecoveryWifiScan(true, false, recoveryWifiNetworks,
                                            recoveryWifiNetworkCount);
        }
        printReply(queued, queued ? "WIFI_SCAN_STARTED" : "WIFI_BUSY");
        return;
      }
      if (!wifiOperationAllowed() || wifiScanPending) {
        printReply(false, "WIFI_BUSY");
        return;
      }
      RecoveryNetworkCommand networkCommand{};
      networkCommand.action = RecoveryNetworkAction::StartScan;
      if (recoveryNetworkCommandQueue != nullptr && recoveryNetworkTaskHandle != nullptr &&
          xQueueSend(recoveryNetworkCommandQueue, &networkCommand, 0U) == pdTRUE) {
        wifiScanPending = true;
        printReply(true, "WIFI_SCAN_STARTED");
      } else {
        printReply(false, "WIFI_SCAN_FAILED");
      }
      return;
    }
    case coffeeroast::CommandType::WifiSet: {
      const bool recoveryProvisioning = recoveryApActive ||
          (recoveryApStartPending && recoveryApAutomatic);
      if (recoveryProvisioning) {
        coffeeroast::WifiCredentials candidate{};
        candidate.ssid = command.wifiSsid;
        candidate.passphrase = command.wifiPassphrase;
        securelyClear(command.wifiPassphrase);
        const bool started = !recoveryWifiTransitionPending && recoveryQuiescent(true) &&
            coffeeroast::validWifiCredentials(candidate);
        if (started) {
          recoveryWifiCredentials = candidate;
          recoveryWifiRequestFromRecovery = true;
          recoveryWifiTransitionPending = true;
          recoveryWifiTransitionMs = millis() + 500U;
        }
        securelyClear(candidate.passphrase);
        printReply(started, started ? "WIFI_TEST_STARTED" : "WIFI_TEST_START_FAILED");
        return;
      }
      if (!wifiOperationAllowed()) {
        securelyClear(command.wifiPassphrase);
        printReply(false, "WIFI_BUSY");
        return;
      }
      coffeeroast::WifiCredentials candidate{};
      candidate.ssid = command.wifiSsid;
      candidate.passphrase = command.wifiPassphrase;
      securelyClear(command.wifiPassphrase);
      const bool started = beginWifiTest(candidate, true);
      securelyClear(candidate.passphrase);
      printReply(started, started ? "WIFI_TEST_STARTED" : "WIFI_TEST_START_FAILED");
      return;
    }
    case coffeeroast::CommandType::WifiTest:
      if (!wifiOperationAllowed() || !wifiConfigured) {
        printReply(false, wifiConfigured ? "WIFI_BUSY" : "WIFI_NOT_CONFIGURED");
        return;
      }
      {
        const bool started = beginWifiTest(savedWifi, false);
        printReply(started, started ? "WIFI_TEST_STARTED" : "WIFI_TEST_START_FAILED");
      }
      return;
    case coffeeroast::CommandType::WifiForget: {
      if (!wifiForgetAllowed() || recoveryNetworkCommandQueue == nullptr ||
          recoveryNetworkTaskHandle == nullptr) {
        printReply(false, "WIFI_BUSY");
        return;
      }
      RecoveryNetworkCommand request{};
      request.action = RecoveryNetworkAction::Disconnect;
      request.eraseDriverConfig = true;
      const bool queued = xQueueSend(recoveryNetworkCommandQueue, &request, 0U) == pdTRUE;
      wifiForgetDisconnectPending = queued;
      printReply(queued, queued ? "WIFI_FORGET_PENDING" : "WIFI_FORGET_FAILED");
      return;
    }
    case coffeeroast::CommandType::PairingIssue: {
      if (!pairingPersistenceAllowed()) {
        printReply(false, "PAIRING_BUSY");
        return;
      }
      clearPairingCode();
      std::array<std::uint8_t, 16> randomBytes{};
      std::array<char, 33> pairingCode{};
      constexpr char kHex[] = "0123456789abcdef";
      esp_fill_random(randomBytes.data(), randomBytes.size());
      for (std::size_t index = 0U; index < randomBytes.size(); ++index) {
        pairingCode[index * 2U] = kHex[randomBytes[index] >> 4U];
        pairingCode[index * 2U + 1U] = kHex[randomBytes[index] & 0x0FU];
      }
      const bool issued = hashPairingSecret(pairingCode.data(), 32U, pairingCodeHash);
      if (issued) {
        pairingCodeActive = true;
        pairingCodeAttempts = 0U;
        pairingCodeExpiresMs = millis() + kPairingCodeLifetimeMs;
        serialOutput.print("{\"ok\":true,\"code\":\"PAIRING_CODE_ISSUED\",\"expiresInMs\":");
        serialOutput.print(kPairingCodeLifetimeMs);
        serialOutput.print(",\"pairingCode\":");
        printJsonString(pairingCode.data());
        serialOutput.println("}");
      } else {
        clearPairingCode();
        printReply(false, "PAIRING_CODE_FAILED");
      }
      securelyClearBytes(randomBytes);
      volatile char* pairingCodeBytes = pairingCode.data();
      for (std::size_t index = 0U; index < pairingCode.size(); ++index) pairingCodeBytes[index] = '\0';
      return;
    }
    case coffeeroast::CommandType::PairingRevoke: {
      if (!pairingPersistenceAllowed()) {
        printReply(false, "PAIRING_BUSY");
        return;
      }
      coffeeroast::PairingClientRegistry candidate = pairingClients;
      if (!candidate.revoke(command.pairingClientId.data())) {
        candidate.clearSensitive();
        printReply(false, "PAIRING_CLIENT_NOT_FOUND");
        return;
      }
      const bool queued = beginPairingRegistryPersistence(candidate,
                                                          command.pairingClientId.data());
      candidate.clearSensitive();
      printReply(queued, queued ? "PAIRING_REVOKE_PENDING" : "PAIRING_REVOKE_FAILED");
      return;
    }
    case coffeeroast::CommandType::PairingList: {
      serialOutput.print("{\"pairedClients\":[");
      bool first = true;
      for (std::size_t index = 0U; index < coffeeroast::kMaximumPairingClients; ++index) {
        const auto* client = pairingClients.at(index);
        if (client == nullptr) continue;
        if (!first) serialOutput.print(',');
        printJsonString(client->id.data());
        first = false;
      }
      serialOutput.print("],\"count\":");
      serialOutput.print(pairingClients.count());
      serialOutput.print(",\"limit\":");
      serialOutput.print(coffeeroast::kMaximumPairingClients);
      serialOutput.println("}");
      return;
    }
    case coffeeroast::CommandType::EscIdentify: {
      if (!escIdentificationAllowed() || escDebugRequestQueue == nullptr ||
          escDebugResultQueue == nullptr || escDebugTaskHandle == nullptr) {
        printReply(false, "ESC_IDENTIFY_BUSY_OR_UNAVAILABLE");
        return;
      }
      writeHeaterOutput(false, 0.0F, "protection");
      fanAppliedPercent = 0.0F;
      setEscDebugActive(true);
      std::uint8_t request = 1U;
      if (xQueueSend(escDebugRequestQueue, &request, 0U) != pdTRUE) {
        setEscDebugActive(false);
        printReply(false, "ESC_IDENTIFY_QUEUE_FULL");
        return;
      }
      printReply(true, "ESC_IDENTIFY_STARTED");
      return;
    }
    case coffeeroast::CommandType::Start: {
      if (escDebugIsActive() || controller.snapshot().state != coffeeroast::RoastState::Ready ||
          wifiTestPending || wifiScanPending) {
        printReply(false, "COMMAND_REJECTED");
        return;
      }
      const bool accepted = beginLoggedRun(millis(), true);
      applyOutput(controller.snapshot(), 0U);
      printReply(accepted, accepted ? "START" : "COMMAND_REJECTED");
      return;
    }
    case coffeeroast::CommandType::Pause: {
      const bool accepted = controller.pause(millis());
      applyOutput(controller.snapshot(), 0U);
      printReply(accepted, accepted ? "PAUSE" : "COMMAND_REJECTED");
      return;
    }
    case coffeeroast::CommandType::Resume: {
      const std::uint32_t nowMs = millis();
      const auto previousState = controller.snapshot().state;
      const auto preResumeReason = controller.controlEndReasonBeforeTick(nowMs, sensors(nowMs));
      if (preResumeReason == coffeeroast::RoastLogEndReason::PauseTimeout) {
        (void)enqueueControlEndForActiveRun(nowMs, preResumeReason);
      }
      const bool accepted = controller.resume(nowMs, sensors(nowMs));
      if (!accepted && previousState == coffeeroast::RoastState::Paused &&
          controller.snapshot().state == coffeeroast::RoastState::Cooling) {
        pendingRunEndReason = coffeeroast::RoastLogEndReason::PauseTimeout;
      }
      applyOutput(controller.snapshot(), 0U);
      printReply(accepted, accepted ? "RESUME" : "COMMAND_REJECTED");
      return;
    }
    case coffeeroast::CommandType::Stop: {
      const std::uint32_t nowMs = millis();
      if (activeRunContextValid && isActiveRunState(controller.snapshot().state)) {
        (void)enqueueControlEndForActiveRun(nowMs,
                                             coffeeroast::RoastLogEndReason::UserStopped);
      }
      if (controller.stop(nowMs)) {
        pendingRunEndReason = coffeeroast::RoastLogEndReason::UserStopped;
      }
      applyOutput(controller.snapshot(), 0U);
      printReply(true, "STOP_COOLING");
      return;
    }
    case coffeeroast::CommandType::FaultReset: {
      const std::uint32_t nowMs = millis();
      const bool accepted = controller.resetFault(nowMs, sensors(nowMs));
      applyOutput(controller.snapshot(), 0U);
      printReply(accepted, accepted ? "FAULT_RESET" : "COMMAND_REJECTED");
      return;
    }
    case coffeeroast::CommandType::CompleteAcknowledge: {
      const bool accepted = controller.acknowledgeCompleted();
      printReply(accepted, accepted ? "COMPLETED_ACKNOWLEDGED" : "COMMAND_REJECTED");
      return;
    }
    case coffeeroast::CommandType::Invalid:
      printReply(false, "INVALID_COMMAND");
      return;
    case coffeeroast::CommandType::Unknown:
      printReply(false, "UNKNOWN_COMMAND");
      return;
  }
}

void pollSerial() {
  std::size_t processed = 0;
  while (Serial.available() > 0 && processed < kMaximumSerialBytesPerLoop) {
    ++processed;
    const char value = static_cast<char>(Serial.read());
    const auto event = serialLine.push(value);
    if (event == coffeeroast::LineEvent::Overflow) {
      printReply(false, "COMMAND_TOO_LONG");
    } else if (event == coffeeroast::LineEvent::Ready) {
      handleCommand(serialLine.line());
      serialLine.consume();
    }
  }
}

// The network/reader side consumes RuntimeSnapshotStore only.  Keep this
// publication loop-owned and call it after controller output has been applied.
void publishRuntimeSnapshot(std::uint32_t nowMs) {
  const auto output = liveOutputSnapshot(nowMs);
  coffeeroast::RuntimeSnapshotInput value{};
  value.bootId = runtimeBootId;
  value.deviceTimeMs = nowMs;
  value.state = output.state;
  value.fault = output.fault;
  value.temperatureC = output.temperatureC;
  value.targetC = output.targetC;
  value.heaterDemandPercent = output.heaterDemandPercent;
  value.heaterAppliedPercent = output.heaterOn ? output.heaterDemandPercent : 0.0F;
  value.heaterOn = output.heaterOn;
  value.fanDemandPercent = output.fanDemandPercent;
  value.fanAppliedPercent = fanAppliedPercent;
  value.elapsedMs = output.elapsedMs;
  value.processElapsedMs = output.processElapsedMs;
  if (recipeLoaded) {
    std::copy(activeRecipeId.begin(), activeRecipeId.end(), value.activeRecipeId.begin());
    value.recipeRevision = activeRecipe.revision;
  }
  // No separate admin/operation lock owner exists in this firmware build;
  // operation ownership is represented by the authoritative output state.
  value.adminEnabled = false;
  value.operationLocked = otaActive || calibrationOwnsOutputs() || escDebugIsActive();
  (void)runtimeSnapshotStore.publish(value);
}
void resetReportingTaskEntry(void*) {
  if (!kResetReportingEnabled) {
    vTaskDelete(nullptr);
    return;
  }
  // A reset report is best effort and never delays setup/control. Retry only a
  // rate-limited attempts until accepted; late WLAN recovery must not lose it.
  // The report is immutable for this boot; duplicate event IDs are idempotent.
  constexpr std::array<std::uint32_t, 5> kRetryDelayMs{
      5'000U, 15'000U, 60'000U, 300'000U, 900'000U};
  // Own the worker's mutable copy. All publication to the API is by value,
  // under its snapshot lock; the task never races the setup/API-owned copy.
  ResetDiagnosticsReport report = resetDiagnosticsReport;
  char payload[512]{};
  const int payloadLength = std::snprintf(
      payload, sizeof(payload),
      "{\"schemaVersion\":2,\"eventId\":\"%s\",\"deviceId\":\"%s\","
      "\"firmware\":\"%s\",\"resetReason\":\"%s\",\"resetCode\":%lu,"
      "\"uptimeMs\":%lu,\"watchdogLoopPhase\":%lu,\"previousUptimeMs\":%lu,"
      "\"previousContextValid\":%s}", report.eventId.data(), report.deviceId.data(),
      report.firmware.data(), report.resetReason.data(),
      static_cast<unsigned long>(report.resetCode),
      static_cast<unsigned long>(report.uptimeMs),
      static_cast<unsigned long>(report.watchdogLoopPhase),
      static_cast<unsigned long>(report.previousUptimeMs),
      report.previousContextValid ? "true" : "false");
  if (payloadLength < 0 || static_cast<std::size_t>(payloadLength) >= sizeof(payload)) {
    vTaskDelete(nullptr);
    return;
  }
  for (std::size_t attempt = 0U; ; attempt = std::min(attempt + 1U, kRetryDelayMs.size() - 1U)) {
    vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs[attempt]));
    if (report.uploadAttempts < 255U) ++report.uploadAttempts;
    report.uploadAttempted = true;
    bool connected = WiFi.status() == WL_CONNECTED;
    for (std::uint8_t wait = 0U; !connected && wait < 3U; ++wait) {
      vTaskDelay(pdMS_TO_TICKS(10'000U));
      connected = WiFi.status() == WL_CONNECTED;
    }
    if (!connected) {
      report.lastHttpStatus = 0U;
      report.uploadAccepted = false;
      report.failureStage = ResetDiagnosticsFailureStage::Disconnected;
      report.failureCode = static_cast<std::int32_t>(WiFi.status());
      report.tlsLastError = 0;
      networkApi.updateResetDiagnostics(report);
      continue;
    }
    // TLS date validation needs a real clock; never disable certificate checks.
    if (time(nullptr) < 1700000000) {
      configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
      for (unsigned wait = 0; wait < 20 && time(nullptr) < 1700000000; ++wait)
        vTaskDelay(pdMS_TO_TICKS(500));
      if (time(nullptr) < 1700000000) {
        report.failureStage = ResetDiagnosticsFailureStage::ClockUnavailable;
        report.failureCode = -1;
        report.tlsLastError = 0;
        networkApi.updateResetDiagnostics(report);
        continue;
      }
    }
    WiFiClientSecure client;
    // The rotating public chain can contain multiple ECDSA intermediates.
    // Verification runs at idle priority; allow that worker time without
    // increasing priority or weakening the control-task watchdog/TLS checks.
    client.setHandshakeTimeout(20);
    client.setTimeout(5000);
    client.setCACert(kResetReportRootCa);
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    const bool began = http.begin(client, kResetReportUrl);
    if (began) http.addHeader("Content-Type", "application/json");
    const int status = began ? http.POST(reinterpret_cast<std::uint8_t*>(payload),
                                         static_cast<std::size_t>(payloadLength)) : -1;
    const int tlsLastError = client.lastError(nullptr, 0U);
    if (began) http.end();
    report.lastHttpStatus = status > 0 ? static_cast<std::uint16_t>(status) : 0U;
    report.uploadAccepted = status == 200 || status == 202;
    report.tlsLastError = static_cast<std::int32_t>(tlsLastError);
    if (!began) {
      report.failureStage = ResetDiagnosticsFailureStage::HttpBegin;
      report.failureCode = -1;
    } else if (status < 0) {
      report.failureStage = ResetDiagnosticsFailureStage::Transport;
      report.failureCode = static_cast<std::int32_t>(status);
    } else if (!report.uploadAccepted) {
      report.failureStage = ResetDiagnosticsFailureStage::HttpResponse;
      report.failureCode = status;
    } else {
      report.failureStage = ResetDiagnosticsFailureStage::None;
      report.failureCode = 0;
    }
    networkApi.updateResetDiagnostics(report);
    if (report.uploadAccepted) break;
  }
  vTaskDelete(nullptr);
}

}  // namespace

void setup() {
  mbedtls_platform_set_calloc_free(cryptoCalloc, heap_caps_free);
  pinMode(kHeaterPin, OUTPUT);
  pinMode(kRecoveryButtonPin, INPUT_PULLUP);
  pinMode(kPwmFanPin, OUTPUT);
  pinMode(kEscSignalPin, OUTPUT);
  forceSafePins();

  if (!configureFanOutputMode(kDefaultFanControlMode)) {
    while (true) {
      forceSafePins();
      delay(1000);
    }
  }

#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  // Enough space for an atomic bounded diagnostic line, allocated before tasks.
  Serial.setTxBufferSize(1024);
#endif
  Serial.begin(115200);
  // USB CDC writes must never hold the real-time loop on an undrained host.
  // HWCDC's default retry budget can be many seconds per print when the host
  // remains connected but stops reading; short writes are preferable to a
  // control-loop watchdog reset and the serial protocol already tolerates
  // unsolicited event loss.
  Serial.setTxTimeoutMs(0U);
  (void)serialOutput.begin();
  std::snprintf(runtimeBootId.data(), runtimeBootId.size(), "%08lx%08lx",
                static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
  (void)runtimeSnapshotStore.resetBootId(runtimeBootId.data());
  delay(300);
  initializeOtaBootValidation(millis());
  if (otaBootValidationPending) {
    enableLoopWDT();
    otaSetupWatchdogArmed = true;
    feedPendingOtaSetupWatchdog(900U);
  }
  preferencesMutex = xSemaphoreCreateMutex();
  autoStopMutex = xSemaphoreCreateMutex();
  networkControlQueue = createRuntimeQueue(4U, sizeof(NetworkControlRequest));
  networkControlResponseQueue = createRuntimeQueue(4U, sizeof(NetworkControlResponse));
  networkControlRpcMutex = xSemaphoreCreateMutex();
  pairingExchangeQueue = createRuntimeQueue(2U, sizeof(PairingExchangeRequest));
  pairingExchangeResponseQueue = createRuntimeQueue(2U, sizeof(PairingExchangeResponse));
  pairingPersistenceRequestQueue = createRuntimeQueue(1U, sizeof(PairingPersistenceRequest));
  pairingPersistenceResultQueue = createRuntimeQueue(2U, sizeof(PairingPersistenceResult));
  pairingPersistenceDecisionQueue = createRuntimeQueue(1U, sizeof(PairingPersistenceDecision));
  recoveryWifiQueue = createRuntimeQueue(1U, sizeof(RecoveryWifiRequest));
  recoveryWifiResponseQueue = createRuntimeQueue(2U, sizeof(RecoveryWifiResponse));
  calibrationRequestQueue = createRuntimeQueue(1U, sizeof(CalibrationApiRequest));
  calibrationResponseQueue = createRuntimeQueue(2U, sizeof(CalibrationApiResponse));
  otaLifecycleQueue = createRuntimeQueue(1U, sizeof(OtaLifecycleRequest));
  otaLifecycleResponseQueue = createRuntimeQueue(2U, sizeof(OtaLifecycleResponse));
  otaBootCommandQueue = createRuntimeQueue(1U, sizeof(OtaBootCommand));
  otaBootResultQueue = createRuntimeQueue(1U, sizeof(OtaBootResult));
  recoveryNetworkCommandQueue = createRuntimeQueue(4U, sizeof(RecoveryNetworkCommand));
  recoveryNetworkResultQueue = createRuntimeQueue(4U, sizeof(RecoveryNetworkResult));
  wifiPersistenceRequestQueue = createRuntimeQueue(1U, sizeof(WifiPersistenceRequest));
  wifiPersistenceResultQueue = createRuntimeQueue(1U, sizeof(WifiPersistenceResult));
  mqttPersistenceRequestQueue = createRuntimeQueue(1U, sizeof(MqttPersistenceRequest));
  mqttPersistenceResultQueue = createRuntimeQueue(1U, sizeof(MqttPersistenceResult));
  escDebugRequestQueue = createRuntimeQueue(1U, sizeof(std::uint8_t));
  escDebugResultQueue = createRuntimeQueue(1U, sizeof(EscDebugTaskResult));
  calibrationPersistenceRequestQueue =
      createRuntimeQueue(1U, sizeof(CalibrationPersistenceRequest));
  calibrationPersistenceResultQueue =
      createRuntimeQueue(1U, sizeof(CalibrationPersistenceResult));
  runPersistenceRequestQueue = createRuntimeQueue(2U, sizeof(RunPersistenceRequest));
  runPersistenceResultQueue = createRuntimeQueue(2U, sizeof(RunPersistenceResult));
  recipeMutationQueue = createRuntimeQueue(2U, sizeof(RecipeMutationRequest));
  recipeAuthorizationQueue = createRuntimeQueue(1U, sizeof(RecipeAuthorizationRequest));
  recipeAuthorizationDecisionQueue = createRuntimeQueue(1U, sizeof(RecipeAuthorizationDecision));
  recipeActivationQueue = createRuntimeQueue(1U, sizeof(RecipeActivationCommit));
  recipeActivationResultQueue = createRuntimeQueue(1U, sizeof(RecipeActivationResult));
  recipeCompletionQueue = createRuntimeQueue(1U, sizeof(RecipeMutationCompletion));
  recipeApiResponseQueue = createRuntimeQueue(4U, sizeof(RecipeMutationResponse));
  if (otaBootCommandQueue != nullptr && otaBootResultQueue != nullptr) {
    const BaseType_t otaCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(otaBootTaskEntry, "coffeeroast-ota-boot", 4096U,
                                nullptr, 1U, &otaBootTaskHandle, otaCore) != pdPASS) {
      otaBootTaskHandle = nullptr;
    }
  }
  if (escDebugRequestQueue != nullptr && escDebugResultQueue != nullptr) {
    const BaseType_t debugCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(escDebugTaskEntry, "coffeeroast-esc-id", 4096U,
                                nullptr, 1U, &escDebugTaskHandle,
                                debugCore) != pdPASS) {
      escDebugTaskHandle = nullptr;
    }
  }
  if (otaBootValidationPending && otaBootTaskHandle == nullptr) {
    rollbackPendingOtaBootEarly();
  }
  feedPendingOtaSetupWatchdog(910U);
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  if (recoveryNetworkCommandQueue != nullptr && recoveryNetworkResultQueue != nullptr) {
    const BaseType_t networkCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(recoveryNetworkTaskEntry, "coffeeroast-recovery-net", 6144U,
                                nullptr, 1U, &recoveryNetworkTaskHandle,
                                networkCore) != pdPASS) {
      recoveryNetworkTaskHandle = nullptr;
    }
  }
#endif
  WiFi.onEvent(onWifiStationEvent);
  batchMassPersistenceQueue = createRuntimeQueue(1U, sizeof(std::uint16_t));
  if (batchMassPersistenceQueue != nullptr && preferencesMutex != nullptr &&
      xTaskCreatePinnedToCore(batchMassPersistenceTaskEntry, "coffeeroast-mass-nvs", 3072U,
                              nullptr, 1U, nullptr,
                              ARDUINO_RUNNING_CORE == 0 ? 1 : 0) != pdPASS) {
    batchMassPersistenceQueue = nullptr;
  }
  if (runPersistenceRequestQueue != nullptr && runPersistenceResultQueue != nullptr &&
      preferencesMutex != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(runPersistenceTaskEntry, "coffeeroast-run-nvs", 4096U,
                                nullptr, 1U, &runPersistenceTaskHandle,
                                storageCore) != pdPASS) {
      runPersistenceTaskHandle = nullptr;
    }
  }
  if (wifiPersistenceRequestQueue != nullptr && wifiPersistenceResultQueue != nullptr &&
      preferencesMutex != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(wifiPersistenceTaskEntry, "coffeeroast-wifi-nvs", 4096U,
                                nullptr, 1U, &wifiPersistenceTaskHandle,
                                storageCore) != pdPASS) {
      wifiPersistenceTaskHandle = nullptr;
    }
  }
  if (mqttPersistenceRequestQueue != nullptr && mqttPersistenceResultQueue != nullptr &&
      preferencesMutex != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(mqttPersistenceTaskEntry, "coffeeroast-mqtt-nvs", 6144U,
                                nullptr, 1U, &mqttPersistenceTaskHandle,
                                storageCore) != pdPASS) {
      mqttPersistenceTaskHandle = nullptr;
    }
  }
  if (calibrationPersistenceRequestQueue != nullptr &&
      calibrationPersistenceResultQueue != nullptr && preferencesMutex != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(calibrationPersistenceTaskEntry,
                                "coffeeroast-cal-nvs", 4096U, nullptr, 1U,
                                &calibrationPersistenceTaskHandle,
                                storageCore) != pdPASS) {
      calibrationPersistenceTaskHandle = nullptr;
    }
  }
  if (pairingPersistenceRequestQueue != nullptr && pairingPersistenceResultQueue != nullptr &&
      pairingPersistenceDecisionQueue != nullptr && pairingExchangeResponseQueue != nullptr &&
      preferencesMutex != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(pairingPersistenceTaskEntry, "coffeeroast-pairing-nvs", 5120U,
                                nullptr, 1U, &pairingPersistenceTaskHandle,
                                storageCore) != pdPASS) {
      pairingPersistenceTaskHandle = nullptr;
    }
  }
  feedPendingOtaSetupWatchdog(920U);
  recipeStorageReady = preferences.begin(kPreferencesNamespace, false);
  restoreTemperatureCorrection();
  rawTemperatureC = thermocouple.readCelsius();
  temperatureC = coffeeroast::correctTemperature(rawTemperatureC, temperatureFactorMilli);
  const std::uint32_t nowMs = millis();
  lastControlMs = nowMs;
  lastTemperatureMs = nowMs;
  const bool watchdogReset = watchdogResetDetected();
  const auto resetReason = esp_reset_reason();
  previousLoopContextValid = resetReason != ESP_RST_POWERON &&
      resetReason != ESP_RST_BROWNOUT && resetReason != ESP_RST_DEEPSLEEP &&
      rtcLoopBreadcrumbMagic == kLoopBreadcrumbMagic &&
      rtcLoopUptimeCheck == ~rtcLoopUptimeMs;
  if (previousLoopContextValid) {
    watchdogLoopPhase = rtcLoopPhase;
    previousLoopUptimeMs = rtcLoopUptimeMs;
  }
  rtcLoopUptimeMs = nowMs;
  rtcLoopUptimeCheck = ~nowMs;
  rtcLoopBreadcrumbMagic = kLoopBreadcrumbMagic;
  rtcLoopPhase = 100U;
  // A hot boot must see the stored ceiling before the first cooling demand.
  (void)restoreFanLimit();
  (void)restoreNormalCoolingFan();
  reconstructControllerForBoot();
  controller.boot(nowMs, sensors(nowMs));
  if (watchdogReset) {
    controller.emergencyFault(coffeeroast::FaultCode::ControlLoopStall);
    applyOutput(controller.snapshot(), 0U);
  }
  feedPendingOtaSetupWatchdog(930U);
  autoEnrollmentReady = kAutoEnrollmentEnabled && restoreOrCreateAutoEnrollSecret();
  networkApi.setAutoEnrollmentAvailable(autoEnrollmentReady);
  if (kAutoEnrollmentEnabled && !autoEnrollmentReady) {
    serialOutput.println("{\"ok\":false,\"code\":\"AUTO_ENROLLMENT_STORAGE_UNAVAILABLE\"}");
  }
  feedPendingOtaSetupWatchdog(940U);
  // Restore machine-owned PID before any recipe is loaded, including hot boot.
  // loadRecipe preserves Cooling; a later Idle-only reload would lose the saved PID.
  const bool calibrationStorageValid = restoreCalibrationRecord();
  restorePersistedRecipe();
  if (recipeStorageReady) restoreBatchMass();
  const bool autoStopStorageValid = restoreAutoStops();
  feedPendingOtaSetupWatchdog(950U);
  if (!autoStopStorageValid) serialOutput.println("{\"ok\":false,\"code\":\"AUTO_STOP_STORAGE_RESET\"}");
  if (!calibrationStorageValid) {
    serialOutput.println("{\"ok\":false,\"code\":\"CALIBRATION_STORAGE_INVALID\"}");
  } else if (!configureFanOutputMode(calibrationPersistentState.fanControlMode)) {
    serialOutput.println("{\"ok\":false,\"code\":\"FAN_MODE_APPLY_FAILED\"}");
    controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
    forceSafePins();
  } else if (validCalibrationRecord(storedCalibration)) {
    if (!controller.setFanSpeedSettings(
            storedCalibration.fan.minimumFanPercent,
            storedCalibration.fan.fallbackFanPercent) ||
        !controller.setBatchBaseFanPercent(
            coffeeroast::scaledBatchFanPercent(storedCalibration.fan,
                                               storedCalibration.fan.anchorBeanMassG))) {
      serialOutput.println("{\"ok\":false,\"code\":\"FAN_SETTINGS_APPLY_FAILED\"}");
      controller.emergencyFault(coffeeroast::FaultCode::AdapterFailure);
      forceSafePins();
    }
    const auto state = controller.snapshot().state;
    if (recipeLoaded &&
        (state == coffeeroast::RoastState::Idle ||
         state == coffeeroast::RoastState::Ready)) {
      (void)loadControllerRecipeWithMachineCalibration(activeRecipe,
                                                       storedCalibration);
    }
  }
  feedPendingOtaSetupWatchdog(960U);
  const bool pairingTransactionRecovered = recipeStorageReady && recoverPairingTransaction();
  const bool pairingRecordPresent = recipeStorageReady && preferences.isKey(kPairingClientsPreferenceKey);
  pairingStorageValid = recipeStorageReady && pairingTransactionRecovered &&
      (!pairingRecordPresent || restorePairingClients());
  legacyPairingIgnored = recipeStorageReady && preferences.isKey(kLegacyPairingHashPreferenceKey);

  activeRunContextValid = restoreActiveRunContext(activeRunContext);
  const bool legacyRunActive = recipeStorageReady &&
                               preferences.getBool(kLegacyRunActivePreferenceKey, false);
  if (!activeRunContextValid && legacyRunActive && recipeLoaded) {
    activeRunContextValid = createActiveRunContext(nowMs, activeRunContext) &&
                            persistActiveRunContextStorage(activeRunContext);
  }
  interruptedRunRecovery = activeRunContextValid;
  const bool filesystemPreviouslyInitialized = recipeStorageReady &&
      preferences.getBool(kFilesystemInitializedPreferenceKey, false);
  feedPendingOtaSetupWatchdog(970U);
#if !defined(COFFEEROAST_DEV_NO_FILESYSTEM)
  (void)roastLogStore.begin(!filesystemPreviouslyInitialized,
                            activeRunContextValid ? &activeRunContext : nullptr,
                            controller.snapshot(), kFirmwareVersion);
#endif
  feedPendingOtaSetupWatchdog(980U);
  const auto logStorageStatus = roastLogStore.status();
  if (activeRunContextValid && controller.snapshot().state == coffeeroast::RoastState::Fault &&
      logStorageStatus.recoveryFinalized && clearActiveRunContextStorage()) {
    clearActiveRunContextState();
    interruptedRunRecovery = false;
  }
  if (recipeStorageReady && logStorageStatus.mounted && !filesystemPreviouslyInitialized) {
    (void)preferences.putBool(kFilesystemInitializedPreferenceKey, true);
  }
  feedPendingOtaSetupWatchdog(990U);
#if !defined(COFFEEROAST_DEV_NO_FILESYSTEM)
  if (!initializeRecipeLibraryOnWorker()) {
    serialOutput.println("{\"ok\":false,\"code\":\"RECIPE_LIBRARY_INIT_TASK_FAILED\"}");
  }
#endif
  feedPendingOtaSetupWatchdog(1000U);
#if !defined(COFFEEROAST_DEV_NO_FILESYSTEM)
  (void)roastLogStore.startTask();
#endif
  if (recipeMutationQueue != nullptr && recipeAuthorizationQueue != nullptr &&
      recipeAuthorizationDecisionQueue != nullptr && recipeActivationQueue != nullptr &&
      recipeActivationResultQueue != nullptr && recipeCompletionQueue != nullptr &&
      recipeApiResponseQueue != nullptr) {
    const BaseType_t storageCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(recipeStorageTaskEntry, "coffeeroast-recipes", 16384U, nullptr, 1U,
                                &recipeStorageTaskHandle, storageCore) != pdPASS) {
      recipeStorageTaskHandle = nullptr;
    }
  }

  const std::uint64_t deviceMac = ESP.getEfuseMac() & 0xFFFFFFFFFFFFULL;
  std::snprintf(uniqueNetworkName, sizeof(uniqueNetworkName), "coffeeroast-%06lx",
                static_cast<unsigned long>(deviceMac & 0xFFFFFFULL));
  std::snprintf(stableDeviceId, sizeof(stableDeviceId), "cr-%012llx",
                static_cast<unsigned long long>(deviceMac));
  resetDiagnosticsReport = {};
  resetDiagnosticsReport.schemaVersion = 2U;
  std::strncpy(resetDiagnosticsReport.eventId.data(), runtimeBootId.data(),
               resetDiagnosticsReport.eventId.size() - 1U);
  std::array<std::uint8_t, 32> resetDeviceDigest{};
  (void)mbedtls_sha256(reinterpret_cast<const std::uint8_t*>(stableDeviceId),
                       std::strlen(stableDeviceId), resetDeviceDigest.data(), 0);
  std::snprintf(resetDiagnosticsReport.deviceId.data(),
                resetDiagnosticsReport.deviceId.size(), "rd-%02x%02x%02x%02x%02x%02x%02x%02x",
                resetDeviceDigest[0], resetDeviceDigest[1], resetDeviceDigest[2], resetDeviceDigest[3],
                resetDeviceDigest[4], resetDeviceDigest[5], resetDeviceDigest[6], resetDeviceDigest[7]);
  securelyClearBytes(resetDeviceDigest);
  std::strncpy(resetDiagnosticsReport.firmware.data(), kFirmwareVersion,
               resetDiagnosticsReport.firmware.size() - 1U);
  std::strncpy(resetDiagnosticsReport.resetReason.data(),
               resetReasonName(esp_reset_reason()),
               resetDiagnosticsReport.resetReason.size() - 1U);
  resetDiagnosticsReport.resetCode = static_cast<std::uint32_t>(esp_reset_reason());
  resetDiagnosticsReport.uptimeMs = millis();
  resetDiagnosticsReport.watchdogLoopPhase = watchdogLoopPhase;
  resetDiagnosticsReport.previousUptimeMs = previousLoopUptimeMs;
  resetDiagnosticsReport.previousContextValid = previousLoopContextValid;
  resetDiagnosticsReport.uploadEnabled = kResetReportingEnabled;
  networkApi.updateResetDiagnostics(resetDiagnosticsReport);
#if defined(COFFEEROAST_DEV_SERIAL_HIL)
  applyOutput(controller.snapshot(), 0U);
  lastControlMs = millis();
  lastTemperatureMs = lastControlMs;
  enableLoopWDT();
  return;
#endif
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  if (!restoreMqttConfig()) mqttConfig = {};
  if (mqttConfig.enabled && !mqttBridge.begin(mqttConfig, uniqueNetworkName)) {
    mqttConfig.enabled = false;
  }
  feedPendingOtaSetupWatchdog(1010U);
  WiFi.persistent(false);
  wifiConfigured = restoreWifiCredentials();
  if (wifiConfigured) {
    WiFi.setAutoReconnect(true);
    connectWifi(savedWifi);
  }
#endif
  if (activeRunContextValid && controller.snapshot().state != coffeeroast::RoastState::Fault) {
    controller.markInterrupted();
  }
  applyOutput(controller.snapshot(), 0U);
  networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients, activeRecipeId.data());
  publishFanState();
  networkApi.updateCalibration(
      calibrationRunner,
      validCalibrationRecord(storedCalibration) ? storedCalibration.fan
                                                : coffeeroast::BatchFanCalibration{},
      validCalibrationRecord(storedCalibration) ? storedCalibration.report
                                                : coffeeroast::CalibrationReport{},
      fanControlMode,
      calibrationPersistencePending, calibrationPersistenceFailed);
  networkApi.updateProfileCalibration(
      profileCalibrationSession, profileCalibrationReport,
      profileCalibrationReportId, calibrationPersistentState.version,
      calibrationPersistentState.previousValid);
  networkApi.updateMqttStatus(mqttConfig, mqttBridge.enabled(), mqttBridge.connected(),
                              mqttPersistencePending);
  networkApi.updateOtaBootValidation(otaBootValidationPending);
  feedPendingOtaSetupWatchdog(1020U);
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  networkApi.initialize();
  if (kResetReportingEnabled) {
    // TLS ECDSA chain verification can stay CPU-bound beyond the task-WDT
    // window. Equal idle priority lets FreeRTOS time-slice IDLE0 during crypto;
    // keep certificate verification and all watchdog limits intact.
    const BaseType_t reportingCore = ARDUINO_RUNNING_CORE == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(resetReportingTaskEntry, "coffeeroast-reset-report",
                                8192U, nullptr, tskIDLE_PRIORITY, &resetReportingTaskHandle,
                                reportingCore) != pdPASS) {
      resetReportingTaskHandle = nullptr;
    }
  }
#endif
  feedPendingOtaSetupWatchdog(1030U);
  // setup performs bounded but potentially multi-second flash migrations. They
  // precede the real-time loop and must not be diagnosed as a runtime control-loop
  // stall on the first loop iteration. Device info remains available through the
  // explicit `hello` / `get info` serial commands rather than a blocking boot print.
  if (otaBootValidationPending) otaBootValidationStartedMs = millis();
  lastControlMs = millis();
  lastTemperatureMs = lastControlMs;
  if (otaSetupWatchdogArmed) feedLoopWDT();
  else enableLoopWDT();
}

void loop() {
  rtcLoopUptimeMs = millis();
  rtcLoopUptimeCheck = ~rtcLoopUptimeMs;
  serialOutput.service();
#if defined(COFFEEROAST_DEV_SERIAL_HIL)
  pollSerial();
  feedLoopWDT();
  delay(1);
  return;
#endif
  rtcLoopPhase = 1U;
  const std::uint32_t nowMs = millis();
  rtcLoopPhase = 2U;
  updateTemperature(nowMs);
  processEscDebugResult();
  rtcLoopPhase = 3U;
  if (processWorkerDeliveryFailures(nowMs)) {
    processPairingCode(nowMs);
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
    networkApi.service();
#endif
    pollSerial();
    return;
  }
  rtcLoopPhase = 4U;
  processRunPersistenceResults(nowMs);
  rtcLoopPhase = 5U;
  processInterruptedRunRecovery(nowMs);
  processOtaBootValidation(nowMs);
  processOtaLifecycleRequests(nowMs);
  if (otaRebootPending && static_cast<std::int32_t>(nowMs - otaRebootAtMs) >= 0) {
    forceSafePins();
    ESP.restart();
    return;
  }
  rtcLoopPhase = 10U;
  processCalibrationRequests(nowMs);
  processRoastLogAnalysisResults();
  processCalibrationPersistenceResults();
  networkApi.updateTemperatureCorrection(temperatureFactorMilli, rawTemperatureC,
      temperatureConfigValid, temperatureWritePending, temperatureWriteFailed,
      temperatureCalibrationStale);
  rtcLoopPhase = 11U;
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  rtcLoopPhase = 111U;
  processNetworkControlRequests(nowMs);
  rtcLoopPhase = 112U;
  processPairingPersistenceResults(nowMs);
  rtcLoopPhase = 113U;
  processPairingExchangeRequests(nowMs);
  rtcLoopPhase = 114U;
  processWifiPersistenceResults();
  rtcLoopPhase = 115U;
  processRecoveryNetworkResults(nowMs);
  rtcLoopPhase = 116U;
  processRecoveryButton(nowMs);
  rtcLoopPhase = 117U;
  processAutomaticRecoveryAp(nowMs);
  rtcLoopPhase = 118U;
  processRecoveryWifiRequests(nowMs);
  rtcLoopPhase = 119U;
  processRecoveryWifiTransition(nowMs);
#endif
  rtcLoopPhase = 121U;
  processRecipeAuthorizationRequests(nowMs);
  rtcLoopPhase = 122U;
  processRecipeActivationCommits();
  rtcLoopPhase = 123U;
  processRecipeMutationCompletions();
  rtcLoopPhase = 20U;
  const std::uint32_t deltaMs = nowMs - lastControlMs;
  if (deltaMs >= kControlPeriodMs) {
    lastControlMs = nowMs;
    if (deltaMs > kControlLoopStallMs) {
      const auto previousState = controller.snapshot().state;
      if (activeRunContextValid && isActiveRunState(previousState)) {
        (void)enqueueControlEndForActiveRun(nowMs, coffeeroast::RoastLogEndReason::Fault);
      }
      calibrationRunner.abort();
      controller.emergencyFault(coffeeroast::FaultCode::ControlLoopStall);
      applyOutput(controller.snapshot(), 0U);
      processRoastLogging(nowMs, previousState, controller.snapshot());
      processPairingCode(nowMs);
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
      processWifi(nowMs);
      networkApi.updateActiveRunContext(
          activeRunContextValid ? &activeRunContext : nullptr);
      networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients, activeRecipeId.data());
  publishFanState();
      networkApi.service();
#endif
      publishRuntimeSnapshot(nowMs);
      pollSerial();
      return;
    }
    if (otaActive || otaRebootPending) {
      writeHeaterOutput(false, 0.0F, "protection");
      updateFan(configuredFanCeilingPercent(), deltaMs);
    } else if (calibrationOwnsOutputs()) {
      if (fanPreviewActive &&
          nowMs - fanPreviewStartedMs >= kFanPreviewMaximumMs) {
        calibrationRunner.abort();
        fanPreviewActive = false;
        fanPreviewTargetPercent = 0.0F;
      }
      const auto frame = sensors(nowMs);
      calibrationControl = calibrationRunner.tick(
          nowMs, frame.temperatureC, currentSensorOk(nowMs), fanAppliedPercent);
      applyCalibrationOutput(calibrationControl, nowMs, deltaMs);
    } else {
      const auto previousState = controller.snapshot().state;
      rtcLoopPhase = 21U;
      const auto preTickReason = controller.controlEndReasonBeforeTick(nowMs, sensors(nowMs));
      if (preTickReason != coffeeroast::RoastLogEndReason::None) {
        (void)enqueueControlEndForActiveRun(nowMs, preTickReason);
      }
      auto output = controller.tick(nowMs, sensors(nowMs));
      if (!autoStopTriggeredThisRun && output.state == coffeeroast::RoastState::Roasting) {
        const AutoStopConfig autoStop = configuredAutoStop(activeRecipeId.data());
        const bool timeReached = autoStop.enabled && autoStop.mode == AutoStopMode::Time &&
                                 output.elapsedMs >= autoStop.elapsedMs;
        const bool temperatureReached = autoStop.enabled &&
            autoStop.mode == AutoStopMode::Temperature &&
            std::isfinite(output.temperatureC) && output.temperatureC >= autoStop.temperatureC;
        if (timeReached || temperatureReached) {
          (void)enqueueControlEndForActiveRun(
              nowMs, coffeeroast::RoastLogEndReason::AutoStopped);
          if (controller.stop(nowMs)) {
            autoStopTriggeredThisRun = true;
            pendingRunEndReason = coffeeroast::RoastLogEndReason::AutoStopped;
            output = controller.snapshot();
          }
        }
      }
      if (profileCalibrationSessionActive &&
          static_cast<std::int32_t>(
              nowMs - profileCalibrationSession.supervisionDeadlineMs) >= 0) {
        profileCalibrationSession.operatorSupervised = false;
        profileCalibrationSupervisionExpired = true;
        (void)enqueueControlEndForActiveRun(
            nowMs, coffeeroast::RoastLogEndReason::UserStopped);
        if (controller.stop(nowMs)) {
          pendingRunEndReason = coffeeroast::RoastLogEndReason::UserStopped;
          output = controller.snapshot();
        }
      }
      recordProfileCalibrationSample(nowMs, output);
      applyOutput(output, deltaMs);
      rtcLoopPhase = 22U;
      processRoastLogging(nowMs, previousState, output);
      if (output.state == coffeeroast::RoastState::Completed &&
          !activeRunContextValid && !runFinishQueued &&
          !activeRunClearPending && !runClearPersistencePending &&
          controller.acknowledgeCompleted()) {
        output = controller.snapshot();
        applyOutput(output, 0U);
      }
    }
  }
  if (fanPreviewActive && !calibrationRunner.active()) {
    fanPreviewActive = false;
    fanPreviewTargetPercent = 0.0F;
  }
  if (calibrationRunner.phase() == coffeeroast::CalibrationPhase::Complete &&
      coffeeroast::isCalibrationPersistenceEligible(calibrationRunner.mode()) &&
      coffeeroast::validBatchFanCalibration(activeCalibrationFan) &&
      !calibrationSavedForCurrentRun && !calibrationPersistencePending &&
      !calibrationPersistenceAttempted) {
    if (!queueCalibrationPersistence()) {
      calibrationPersistenceFailed = true;
      calibrationPersistenceAttempted = true;
    }
  }
  publishRuntimeSnapshot(nowMs);
  rtcLoopPhase = 30U;
  processPairingCode(nowMs);
  rtcLoopPhase = 31U;
#if !defined(COFFEEROAST_DEV_NO_NETWORK)
  processWifi(nowMs);
  rtcLoopPhase = 32U;
  networkApi.updateActiveRunContext(
      activeRunContextValid ? &activeRunContext : nullptr);
  networkApi.updateSnapshot(controller, liveOutputSnapshot(millis()), heaterOutputOwner,
                              fanAppliedPercent, pairingClients, activeRecipeId.data());
  publishFanState();
  networkApi.updateCalibration(
      calibrationRunner,
      validCalibrationRecord(storedCalibration) ? storedCalibration.fan
                                                : coffeeroast::BatchFanCalibration{},
      validCalibrationRecord(storedCalibration) ? storedCalibration.report
                                                : coffeeroast::CalibrationReport{},
      fanControlMode,
      calibrationPersistencePending, calibrationPersistenceFailed,
      fanPreviewActive, fanPreviewTargetPercent);
  networkApi.updateProfileCalibration(
      profileCalibrationSession, profileCalibrationReport,
      profileCalibrationReportId, calibrationPersistentState.version,
      calibrationPersistentState.previousValid);
  rtcLoopPhase = 33U;
  updateMqttTelemetry(nowMs);
  rtcLoopPhase = 34U;
  networkApi.service();
#endif
  rtcLoopPhase = 35U;
  pollSerial();
  rtcLoopPhase = 0U;
}
