#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
inline void *heap_caps_malloc(size_t, int) { return nullptr; } // no PSRAM here
inline void heap_caps_free(void *) {}
inline size_t heap_caps_get_largest_free_block(int) { return 1u << 20; }
