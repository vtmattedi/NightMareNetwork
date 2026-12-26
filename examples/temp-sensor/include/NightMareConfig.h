#pragma once

#define NM_FIRMWARE_VERSION "temp-sensor-example"

// Shown by apps as "what hardware is this". Matches include/board.h.
#if defined(BOARD_C3_V1)
#define NM_BOARD_NAME "ESP32-C3 SuperMini rev1"
#elif defined(BOARD_ESP32_V1)
#define NM_BOARD_NAME "ESP32 DevKit v1 rev1"
#endif

#define NM_ENABLE_SETTINGS 1
#define NM_ENABLE_RESOURCES 1
#define NM_ENABLE_NETWORK 1
#define NM_ENABLE_CONSOLE 1
#define NM_ENABLE_WIFI 1
#define NM_ENABLE_MQTT 1
#define NM_ENABLE_TELEMETRY 1
#define NM_ENABLE_SCHEDULER 1
#define NM_ENABLE_JOBS 1
#define NM_ENABLE_TIME_SYNC 0

#define NM_ENABLE_OTA_ARDUINO 0
#define NM_ENABLE_HTTP 0
#define NM_ENABLE_WEBSOCKET 0
#define NM_ENABLE_LVGL 0

#define NM_CONSOLE_BUILTINS 1
#define NM_CONSOLE_SERIAL 1

#define NM_SCHEDULER_OWN_TASK 1
#define NM_LOG_LEVEL 3
