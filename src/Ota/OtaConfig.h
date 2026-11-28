#pragma once
// Build switch shared by every Ota/ source. In a firmware build it is the
// NM_ENABLE_OTA_STREAM feature flag; the host unit tests (tests/host) define
// NM_OTA_HOST_TEST instead, which builds the portable parts without the framework.
#include <stddef.h>
#include <stdint.h>
#ifdef NM_OTA_HOST_TEST
#define NM_OTA_BUILD 1
#else
#include <NightMare/Features.h>
#define NM_OTA_BUILD NM_ENABLE_OTA_STREAM
#endif
