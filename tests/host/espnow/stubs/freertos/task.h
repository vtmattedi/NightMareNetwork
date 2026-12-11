#pragma once
#include <freertos/FreeRTOS.h>
inline BaseType_t xTaskCreate(void (*)(void *), const char *, uint32_t, void *, UBaseType_t, TaskHandle_t *handle)
{
    static int task;
    if (handle != nullptr)
        *handle = &task;
    return pdPASS;
}
inline void xTaskNotifyGive(TaskHandle_t) {}
inline uint32_t ulTaskNotifyTake(BaseType_t, TickType_t) { return 0; }
inline void vTaskDelay(TickType_t ticks) { hostAdvanceMs(ticks); }
inline void vTaskDelete(TaskHandle_t) {}
