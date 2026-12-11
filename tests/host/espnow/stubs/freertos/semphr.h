#pragma once
#include <freertos/FreeRTOS.h>
inline SemaphoreHandle_t xSemaphoreCreateMutex() { static int one; return &one; }
inline SemaphoreHandle_t xSemaphoreCreateBinary() { static int one; return &one; }
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return pdTRUE; }
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t) { return pdTRUE; }
