#pragma once
#include <freertos/FreeRTOS.h>

inline QueueHandle_t xQueueCreate(UBaseType_t depth, size_t itemSize)
{
    static std::vector<HostQueue *> all; // reachable, so not a leak
    all.push_back(new HostQueue{itemSize, depth, {}});
    return all.back();
}
inline QueueHandle_t xQueueCreateStatic(UBaseType_t depth, size_t itemSize, uint8_t *, StaticQueue_t *)
{
    return xQueueCreate(depth, itemSize);
}
inline BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t)
{
    if (queue->items.size() >= queue->depth)
        return pdFALSE;
    const uint8_t *bytes = static_cast<const uint8_t *>(item);
    queue->items.emplace_back(bytes, bytes + queue->itemSize);
    return pdTRUE;
}
inline BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    if (queue->items.empty())
    {
        if (wait != portMAX_DELAY)
            hostAdvanceMs(wait);
        return pdFALSE;
    }
    memcpy(item, queue->items.front().data(), queue->itemSize);
    queue->items.pop_front();
    return pdTRUE;
}
inline void xQueueReset(QueueHandle_t queue) { queue->items.clear(); }
inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue) { return (UBaseType_t)queue->items.size(); }
