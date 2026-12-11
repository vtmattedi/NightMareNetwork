#pragma once
// Just enough FreeRTOS for one thread: queues are real, locks do nothing, tasks
// never start (the test calls what they would). Waiting moves the test clock.
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <deque>
#include <vector>

typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
typedef struct { size_t itemSize; size_t depth; std::deque<std::vector<uint8_t>> items; } HostQueue;
typedef HostQueue *QueueHandle_t;
typedef struct { int unused; } StaticQueue_t;
typedef struct { int unused; } portMUX_TYPE;

#define portMUX_INITIALIZER_UNLOCKED {0}
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY 0xFFFFFFFFu
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

void hostAdvanceMs(uint32_t ms);
