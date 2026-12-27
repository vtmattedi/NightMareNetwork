#pragma once
// Where task stacks live: PSRAM on a gateway, internal RAM everywhere else.
//
// ESP-IDF normally switches the cache off while it writes or reads flash, and
// PSRAM is reached through that cache: a task with its stack in PSRAM that
// touches NVS, a file or an OTA slot then panics. Running code and constants
// from PSRAM (CONFIG_SPIRAM_XIP_FROM_PSRAM) keeps the cache on, so those calls
// are safe from any task. Stacks only move when the build has that.
//
// One thing still needs an internal stack: mapping flash into the address space
// (esp_partition_mmap, and so esp_ota_begin/end/set_boot_partition and
// mark_app_valid), and on ESP-IDF 5 so does esp_ota_get_running_partition() and
// whatever calls it. onInternalStack() runs such a call on a short-lived task.

#include <NightMare/Features.h>
#include <esp_attr.h>
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// 1 asks for PSRAM stacks. It has no effect unless the build can do it safely.
#ifndef NM_PSRAM_STACKS
#define NM_PSRAM_STACKS NM_ENABLE_GATEWAY
#endif

#if NM_PSRAM_STACKS && defined(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM) && \
    defined(CONFIG_SPIRAM_FETCH_INSTRUCTIONS) && defined(CONFIG_SPIRAM_RODATA)
#define NM_PSRAM_STACKS_ACTIVE 1
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <freertos/idf_additions.h>
#else
#define NM_PSRAM_STACKS_ACTIVE 0
#endif

// For a large zero-initialised global: PSRAM instead of internal RAM, where the
// build allows it (CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY).
#if NM_PSRAM_STACKS_ACTIVE
#define NM_PSRAM_BSS EXT_RAM_BSS_ATTR
#else
#define NM_PSRAM_BSS
#endif

namespace NightMare
{
namespace TaskMemory
{
// xTaskCreate(), with the stack in PSRAM when that is active and there is room.
// The task must end itself with endCurrentTask(), never vTaskDelete().
inline BaseType_t create(TaskFunction_t entry, const char *name, uint32_t stackBytes, void *arg,
                         UBaseType_t priority, TaskHandle_t *handle)
{
#if NM_PSRAM_STACKS_ACTIVE
    if (xTaskCreateWithCaps(entry, name, stackBytes, arg, priority, handle,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS)
        return pdPASS;
#endif
    return xTaskCreate(entry, name, stackBytes, arg, priority, handle);
}

inline bool stackIsExternal()
{
#if NM_PSRAM_STACKS_ACTIVE
    volatile char here = 0;
    return esp_ptr_external_ram(const_cast<const char *>(&here));
#else
    return false;
#endif
}

inline void endCurrentTask()
{
#if NM_PSRAM_STACKS_ACTIVE
    if (stackIsExternal())
        vTaskDeleteWithCaps(nullptr); // frees the stack too
#endif
    vTaskDelete(nullptr);
}

// Runs work() on a stack in internal RAM and waits for it: at once when the
// caller already has one. False when the helper task could not be made, and
// work() then did not run.
template <typename Work>
bool onInternalStack(Work &&work, uint32_t stackBytes = 6144)
{
    if (!stackIsExternal())
    {
        work();
        return true;
    }
    struct Call
    {
        Work *work;
        SemaphoreHandle_t done;
    } call{&work, xSemaphoreCreateBinary()};
    if (call.done == nullptr)
        return false;
    const bool started = xTaskCreate(
                             [](void *arg) {
                                 Call *c = static_cast<Call *>(arg);
                                 (*c->work)();
                                 xSemaphoreGive(c->done);
                                 vTaskDelete(nullptr);
                             },
                             "nm_flash", stackBytes, &call, uxTaskPriorityGet(nullptr), nullptr) == pdPASS;
    if (started)
        xSemaphoreTake(call.done, portMAX_DELAY);
    vSemaphoreDelete(call.done);
    return started;
}
}
}
