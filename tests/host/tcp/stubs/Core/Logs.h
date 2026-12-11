#pragma once
#include <stdio.h>
// Host stand-in for the library's logger.
#define NM_HOST_LOG(level, module, ...) \
    (fprintf(stderr, "%s %s: ", level, module), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#define LOG_ERROR(module, ...) NM_HOST_LOG("E", module, __VA_ARGS__)
#define LOG_WARNING(module, ...) NM_HOST_LOG("W", module, __VA_ARGS__)
#define LOG(module, ...) NM_HOST_LOG("I", module, __VA_ARGS__)
#define LOG_DEBUG(module, ...) NM_HOST_LOG("D", module, __VA_ARGS__)
