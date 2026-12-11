#pragma once
#include <stddef.h>
// Host stand-in for the ESP32 hardware RNG (Auth.cpp). Defined by each test.
extern "C" void esp_fill_random(void *buffer, size_t length);
