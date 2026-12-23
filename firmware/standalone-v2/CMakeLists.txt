cmake_minimum_required(VERSION 3.20)
project(coffeeroast_standalone_core LANGUAGES CXX)

option(COFFEEROAST_ENABLE_SANITIZERS "Enable address and undefined behavior sanitizers" OFF)

add_library(coffeeroast_core
  src/core.cpp
  src/fan_limit.cpp
  src/temperature_correction.cpp
  src/calibration.cpp
  src/profile_calibration.cpp
  src/ota_policy.cpp
  src/mqtt_policy.cpp
  src/serial_config.cpp
  src/command_broker.cpp
  src/runtime_snapshot.cpp
  src/esc_debug.cpp
)
target_include_directories(coffeeroast_core PUBLIC src)
target_compile_features(coffeeroast_core PUBLIC cxx_std_17)
target_compile_options(coffeeroast_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)

if(COFFEEROAST_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(coffeeroast_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(coffeeroast_core PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()
add_test(NAME coffeeroast_mobile_autostop_browser
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mobile_autostop_browser.py)
set_tests_properties(coffeeroast_mobile_autostop_browser PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME coffeeroast_normal_cooling_ui
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_normal_cooling_ui.cjs)
add_test(NAME coffeeroast_calibration_cache_lock
  COMMAND /usr/bin/python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_calibration_cache_lock.py)
add_test(NAME coffeeroast_log_fetch_recovery
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/log-recovery/test-log-reader.mjs)
add_executable(coffeeroast_fan_limit_tests tests/test_fan_limit.cpp)
target_link_libraries(coffeeroast_fan_limit_tests PRIVATE coffeeroast_core)
add_test(NAME coffeeroast_fan_limit_tests COMMAND coffeeroast_fan_limit_tests)
add_executable(coffeeroast_fan_minimum_tests tests/test_fan_minimum.cpp src/fan_limit.cpp)
target_include_directories(coffeeroast_fan_minimum_tests PRIVATE src)
target_compile_features(coffeeroast_fan_minimum_tests PRIVATE cxx_std_17)
add_test(NAME coffeeroast_fan_minimum_tests COMMAND coffeeroast_fan_minimum_tests)
add_test(NAME coffeeroast_dialog_toast_and_preview
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dialog_toast_and_preview.py)
set_tests_properties(coffeeroast_dialog_toast_and_preview PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME coffeeroast_device_response_size
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_device_response_size.py)
add_executable(coffeeroast_wifi_failure_tests tests/test_wifi_failure.cpp src/wifi_failure.cpp)
target_include_directories(coffeeroast_wifi_failure_tests PRIVATE src)
target_compile_features(coffeeroast_wifi_failure_tests PRIVATE cxx_std_17)
add_test(NAME coffeeroast_wifi_failure_tests COMMAND coffeeroast_wifi_failure_tests)
add_test(NAME coffeeroast_wifi_forget_and_batch_mass
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wifi_forget_and_batch_mass.py)
add_test(NAME coffeeroast_recovery_recipe_gate
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_recovery_recipe_gate.py)
find_program(COFFEEROAST_NODE node)
add_test(NAME coffeeroast_heater_pulse_supervision
  COMMAND ${COFFEEROAST_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_heater_pulse_supervision.mjs)
add_executable(coffeeroast_machine_defaults_tests tests/test_machine_defaults.cpp)
target_link_libraries(coffeeroast_machine_defaults_tests PRIVATE coffeeroast_core)
add_test(NAME coffeeroast_machine_defaults_tests COMMAND coffeeroast_machine_defaults_tests)
add_executable(coffeeroast_temperature_correction_tests tests/test_temperature_correction.cpp)
target_link_libraries(coffeeroast_temperature_correction_tests PRIVATE coffeeroast_core)
add_test(NAME coffeeroast_temperature_correction_tests COMMAND coffeeroast_temperature_correction_tests)
add_executable(coffeeroast_network_discovery_tests
  tests/test_network_discovery.cpp
  examples/CoffeeRoastStandalone/NetworkDiscovery.cpp)
target_include_directories(coffeeroast_network_discovery_tests PRIVATE tests/mdns_stubs)
target_link_libraries(coffeeroast_network_discovery_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_network_discovery_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME coffeeroast_network_discovery_tests COMMAND coffeeroast_network_discovery_tests)
add_executable(coffeeroast_network_discovery_disabled_tests
  tests/test_network_discovery_disabled.cpp
  examples/CoffeeRoastStandalone/NetworkDiscovery.cpp)
target_compile_definitions(coffeeroast_network_discovery_disabled_tests PRIVATE COFFEEROAST_MDNS_ENABLED=0)
target_link_libraries(coffeeroast_network_discovery_disabled_tests PRIVATE coffeeroast_core)
add_test(NAME coffeeroast_network_discovery_disabled_tests COMMAND coffeeroast_network_discovery_disabled_tests)
add_executable(coffeeroast_core_tests tests/test_core.cpp)
target_link_libraries(coffeeroast_core_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_core_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_core_tests COMMAND coffeeroast_core_tests)

add_executable(coffeeroast_esc_debug_tests tests/test_esc_debug.cpp)
target_link_libraries(coffeeroast_esc_debug_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_esc_debug_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_esc_debug_tests COMMAND coffeeroast_esc_debug_tests)

add_executable(coffeeroast_calibration_tests tests/test_calibration.cpp)
target_link_libraries(coffeeroast_calibration_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_calibration_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_calibration_tests COMMAND coffeeroast_calibration_tests)

add_executable(coffeeroast_profile_calibration_tests tests/test_profile_calibration.cpp)
target_link_libraries(coffeeroast_profile_calibration_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_profile_calibration_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_profile_calibration_tests COMMAND coffeeroast_profile_calibration_tests)
set_tests_properties(coffeeroast_profile_calibration_tests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
add_test(
  NAME coffeeroast_profile_calibration_malformed_fixture
  COMMAND coffeeroast_profile_calibration_tests
          ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/profile_calibration/malformed_profile.csv
)
set_tests_properties(coffeeroast_profile_calibration_malformed_fixture PROPERTIES
  WILL_FAIL TRUE
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

add_executable(coffeeroast_ota_policy_tests tests/test_ota_policy.cpp)
target_link_libraries(coffeeroast_ota_policy_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_ota_policy_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_ota_policy_tests COMMAND coffeeroast_ota_policy_tests)

add_executable(coffeeroast_mqtt_policy_tests tests/test_mqtt_policy.cpp)
target_link_libraries(coffeeroast_mqtt_policy_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_mqtt_policy_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_mqtt_policy_tests COMMAND coffeeroast_mqtt_policy_tests)
add_test(NAME coffeeroast_mqtt_settings
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mqtt_settings.mjs)

add_executable(coffeeroast_serial_config_tests tests/test_serial_config.cpp)
target_link_libraries(coffeeroast_serial_config_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_serial_config_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_serial_config_tests COMMAND coffeeroast_serial_config_tests)

add_executable(coffeeroast_command_broker_tests tests/test_command_broker.cpp)
target_link_libraries(coffeeroast_command_broker_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_command_broker_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_command_broker_tests COMMAND coffeeroast_command_broker_tests)

add_executable(session_protocol tests/test_session_protocol.cpp)
set(COFFEE_ROAST_SESSION_V2_FIXTURE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../docs/protocol/fixtures/session-v2" CACHE PATH "Session-v2 fixture corpus used by the test")
target_compile_definitions(session_protocol PRIVATE COFFEE_ROAST_SESSION_V2_FIXTURE_DIR="${COFFEE_ROAST_SESSION_V2_FIXTURE_DIR}")
target_compile_features(session_protocol PRIVATE cxx_std_17)
target_compile_options(session_protocol PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
if(COFFEEROAST_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(session_protocol PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(session_protocol PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME session_protocol COMMAND session_protocol)

add_executable(coffeeroast_fault_injection_tests tests/test_fault_injection.cpp)
target_link_libraries(coffeeroast_fault_injection_tests PRIVATE coffeeroast_core)
target_compile_options(coffeeroast_fault_injection_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_fault_injection_tests COMMAND coffeeroast_fault_injection_tests)

add_executable(coffeeroast_roast_log_retention_tests
  tests/test_roast_log_retention.cpp
  examples/CoffeeRoastStandalone/RoastLogRetention.cpp)
target_compile_features(coffeeroast_roast_log_retention_tests PRIVATE cxx_std_17)
target_compile_options(coffeeroast_roast_log_retention_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_roast_log_retention_tests COMMAND coffeeroast_roast_log_retention_tests)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME coffeeroast_tcp_admission_counters COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp-admission/test_counters.py)
add_test(NAME coffeeroast_tcp_admission_json COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp-admission/test_json.py)
add_test(NAME coffeeroast_fan_settings_api COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fan_settings_api.py)
add_test(NAME coffeeroast_fan_limit_adapter COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fan_limit_adapter.py)
add_test(NAME coffeeroast_output_telemetry_adapter COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_output_telemetry_adapter.py)
add_test(NAME coffeeroast_machine_defaults_adapter COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_machine_defaults_adapter.py)
add_test(NAME coffeeroast_pid_fan_start
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pid_fan_start.py ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME coffeeroast_pid_fan_selection
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pid_fan_selection.mjs ${CMAKE_CURRENT_SOURCE_DIR}/web/device-ui.html)
add_test(NAME coffeeroast_temperature_persistence COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_temperature_persistence.py)
add_test(NAME coffeeroast_temperature_ui COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_temperature_ui.mjs)
find_package(Threads REQUIRED)
add_executable(coffeeroast_runtime_snapshot_tests tests/test_runtime_snapshot.cpp)
target_link_libraries(coffeeroast_runtime_snapshot_tests PRIVATE coffeeroast_core Threads::Threads)
target_compile_options(coffeeroast_runtime_snapshot_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
add_test(NAME coffeeroast_runtime_snapshot_tests COMMAND coffeeroast_runtime_snapshot_tests)

add_test(
  NAME coffeeroast_adapter_boundaries
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_adapter_boundaries.py
)
add_test(
  NAME coffeeroast_builtin_recipes
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_builtin_recipes.py
)
find_program(COFFEEROAST_NODE_EXECUTABLE NAMES node REQUIRED)
add_test(
  NAME coffeeroast_device_web_ui
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_device_web_ui.py --node ${COFFEEROAST_NODE_EXECUTABLE}
)
add_test(
  NAME coffeeroast_ota_signing
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sign_ota.py
)
add_test(
  NAME coffeeroast_ota_post_boot_verification
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_upload_ota.py
)
add_test(
  NAME coffeeroast_device_web_ui_live_regressions
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_device_web_ui_live_regressions.mjs
)
add_test(
  NAME coffeeroast_active_journal_identity
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_active_journal_identity.mjs
)
add_test(NAME coffeeroast_http_framing
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_local_network_http.py)
add_test(NAME coffeeroast_http_writer_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/test_http_writer_runtime.py)
add_test(NAME coffeeroast_http_lifecycle_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_http_lifecycle_runtime.py)
set(COFFEEROAST_HTTP_PARSER_CORE "" CACHE PATH "Reviewed Arduino ESP32 3.3.10 source for host parser integration")
if(COFFEEROAST_HTTP_PARSER_CORE)
  add_test(NAME coffeeroast_http_pinned_parser
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_http_pinned_parser.py
            ${COFFEEROAST_HTTP_PARSER_CORE})
endif()
add_test(NAME coffeeroast_http_keepalive_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_http_keepalive_runtime.py)
add_test(NAME coffeeroast_http_scratch_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_http_scratch_runtime.py)
add_test(NAME coffeeroast_tcp_diagnostics_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tcp_diagnostics_runtime.py)
add_test(NAME coffeeroast_tcp_diagnostics_integration
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tcp_diagnostics_integration.py)
add_test(NAME coffeeroast_device_fetch_queue
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_device_fetch_queue.mjs)
add_test(NAME coffeeroast_live_telemetry_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/test_live_telemetry_runtime.py)
add_test(NAME coffeeroast_websocket_budget_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_websocket_budget_runtime.py)
add_test(NAME coffeeroast_websocket_cleanup_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_websocket_cleanup_runtime.py)
add_test(NAME coffeeroast_hwcdc_nonblocking
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hwcdc_nonblocking.py)
add_test(NAME coffeeroast_serial_worker_allocation
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_serial_worker_allocation.py)
add_test(NAME coffeeroast_crypto_allocator_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_crypto_allocator_runtime.py)
add_test(NAME coffeeroast_serial_output_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_serial_output_runtime.py)
add_test(NAME coffeeroast_serial_diagnostic_runtime
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/test_serial_diagnostic_runtime.py)

add_test(NAME coffeeroast_reset_reporting
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_reset_reporting.py)
add_test(NAME coffeeroast_batch_mass_selection
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_batch_mass_selection.mjs)
add_test(NAME coffeeroast_journal_process_time
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_journal_process_time.mjs)
add_test(NAME coffeeroast_journal_history_evidence
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/test_journal_history_evidence.py)
add_test(NAME coffeeroast_full_history_density
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_history_density.mjs ${CMAKE_CURRENT_SOURCE_DIR}/web/device-ui.html)
add_test(NAME coffeeroast_curve_interpolation
  COMMAND node ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_curve_interpolation.mjs)
add_test(NAME coffeeroast_hil_evidence
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/test_hil_evidence.py)
