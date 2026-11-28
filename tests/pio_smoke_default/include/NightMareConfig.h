#pragma once

#define NM_ENABLE_SETTINGS 1
#define NM_ENABLE_RESOURCES 1
#define NM_ENABLE_NETWORK 1
#define NM_ENABLE_CONSOLE 1
#define NM_ENABLE_WIFI 1
#define NM_ENABLE_MQTT 1
#define NM_ENABLE_TELEMETRY 1
#define NM_ENABLE_SCHEDULER 1
#define NM_ENABLE_JOBS 1
#define NM_ENABLE_TIME_SYNC 1

// OTA stream (NM_SMOKE_OTA): the public test key of tests/vectors/ota_vectors.py, not a credential.
#ifdef NM_SMOKE_OTA
#define NM_ENABLE_OTA_STREAM 1
#define NM_OTA_TRUSTED_KEYS {"nm-test", "10b4be62c167a68af72c5b75ab053e0449bb649feb893239f48f41d365e079ce"},
#endif
