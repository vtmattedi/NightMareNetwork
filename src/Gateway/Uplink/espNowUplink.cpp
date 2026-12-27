#include "espNowUplink.h"
#if NM_GATEWAY_ESPNOW_UPLINK

#include <Core/Logs.h>
#include <Core/SubscriptionPlan.h>
#include <Core/Time.h>
#include <Gateway/GatewayState.h>
#include <Network/EspNow/EspNowClient.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <new>
#include <string>
#include <vector>

namespace
{
namespace Client = NightMare::EspNowClient;

constexpr const char *TAG = "uplink";
constexpr uint32_t TaskStack = 6144;
constexpr UBaseType_t TaskPriority = 4; // below the gateway task, which feeds it
constexpr uint32_t SetupRetryMs = 2000;
constexpr uint32_t TimeRequestMs = 60000;
constexpr int SendTries = 3;

QueueHandle_t s_queue = nullptr;
TaskHandle_t s_task = nullptr;
std::atomic<bool> s_sessionUp{false}; // the parent accepted us
std::atomic<bool> s_ready{false};     // and has our state and our filters
std::atomic<uint32_t> s_unsent{0};    // queued or being sent
uint32_t s_nextSetupMs = 0;
uint32_t s_nextTimeRequestMs = 0;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void wake()
{
    if (s_task != nullptr)
        xTaskNotifyGive(s_task);
}

// ESP-NOW client task.
void onState(Client::State state)
{
    const bool up = state == Client::State::CONNECTED;
    if (!up)
        s_ready = false;
    s_sessionUp = up;
    wake();
}

// ESP-NOW receive task.
void onMessage(const char *topic, const uint8_t *payload, size_t length, bool retained)
{
    NightMare::Message message;
    message.topic = topic;
    message.payload.assign(payload, payload + length);
    message.persistent = retained;
    message.direction = NightMare::Direction::REMOTE_TO_LOCAL;
    GatewayUplink_deliver(std::move(message));
}

bool send(const NightMare::Message &message)
{
    for (int attempt = 0; attempt < SendTries && s_sessionUp; ++attempt)
        if (Client::publish(message.topic.c_str(), message.payload.data(), message.payload.size(), message.persistent))
            return true;
    return false;
}

// What the gateway core asked for beyond the fixed filters, and what the parent
// refused. Both under s_filterLock.
std::mutex s_filterLock;
std::vector<std::string> s_wanted;
std::vector<std::string> s_added; // asked for since the last pass
std::vector<std::string> s_refused;
bool s_filtersChanged = false;
NightMare::SubscriptionSync s_sync(NightMare::LinkFilterLimit); // uplink task only

// Sets, invokes and the gateway's own topics, one wildcard per kind rather than
// one filter per node; then whatever its nodes subscribe to.
std::vector<std::string> declaredFilters()
{
    std::vector<std::string> declared = {"+/resource/+/set", "+/resource/+/invoke", GatewayState::id() + "/#",
                                         "all/console/in", "Control/time",
#if NM_ENABLE_HOSTED_NODES
                                         "+/status", // another host may take over one of our nodes
#endif
    };
    std::lock_guard<std::mutex> guard(s_filterLock);
    declared.insert(declared.end(), s_wanted.begin(), s_wanted.end());
    return declared;
}

bool apply(const std::vector<NightMare::SubscriptionSync::Change> &changes)
{
    bool sent = true;
    for (const auto &change : changes)
        sent = (change.subscribe ? Client::subscribe(change.filter.c_str())
                                 : Client::unsubscribe(change.filter.c_str())) &&
               sent;
    return sent;
}

bool subscribeAll()
{
    {
        std::lock_guard<std::mutex> guard(s_filterLock);
        s_added.clear();
        s_refused.clear();
        s_filtersChanged = false;
    }
    s_sync.reset(); // a new session holds nothing
    return apply(s_sync.update(declaredFilters()));
}

// Filters that came or went since the session opened.
void syncFilters()
{
    if (!s_ready)
        return;
    std::vector<std::string> added, refused;
    bool changed;
    {
        std::lock_guard<std::mutex> guard(s_filterLock);
        added.swap(s_added);
        refused.swap(s_refused);
        changed = s_filtersChanged;
        s_filtersChanged = false;
    }
    for (const std::string &filter : refused)
        changed = s_sync.refused(filter) || changed;
    if (!changed)
        return;
    const std::vector<std::string> declared = declaredFilters();
    // A filter already covered is asked for again, which replays what is retained.
    for (const std::string &filter : added)
        apply(s_sync.update(declared, &filter));
    apply(s_sync.update(declared));
}

// ESP-NOW receive task.
void onRefused(const char *filter)
{
    {
        std::lock_guard<std::mutex> guard(s_filterLock);
        s_refused.emplace_back(filter);
        s_filtersChanged = true;
    }
    wake();
}

// Our state goes up before we subscribe, so the parent's retained replay cannot
// overwrite it.
void openSession()
{
    if (static_cast<int32_t>(nowMs() - s_nextSetupMs) < 0)
        return;
    if (GatewayUplink_prepareSession(send) && subscribeAll())
    {
        s_ready = true;
        LOG(TAG, "Joined the parent gateway, session %u", Client::sessionId());
        return;
    }
    if (s_sessionUp)
        LOG_WARNING(TAG, "The parent did not take our state; trying again");
    s_nextSetupMs = nowMs() + SetupRetryMs;
}

void drainQueue()
{
    NightMare::Message *message = nullptr;
    while (s_ready && xQueueReceive(s_queue, &message, 0) == pdTRUE)
    {
        if (!send(*message))
            LOG_WARNING(TAG, "Lost '%s'", message->topic.c_str());
        delete message;
        --s_unsent;
    }
}

// This gateway has no other source of time, and its boot announcement goes out
// before the uplink exists. Asked again until something answers.
void askForTime()
{
    if (!s_ready || NightMare::Time::valid() || static_cast<int32_t>(nowMs() - s_nextTimeRequestMs) < 0)
        return;
    static const char what[] = "time";
    s_nextTimeRequestMs = nowMs() + TimeRequestMs;
    Client::publish("Control/request", reinterpret_cast<const uint8_t *>(what), sizeof(what) - 1, false);
}

void uplinkTask(void *)
{
    while (true)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        espNowUplink_process();
    }
}

void start()
{
    if (s_queue == nullptr)
        s_queue = xQueueCreate(NM_GATEWAY_ESPNOW_UPLINK_QUEUE, sizeof(NightMare::Message *));
    if (s_queue == nullptr ||
        (s_task == nullptr && xTaskCreate(uplinkTask, "EspNowUplink", TaskStack, nullptr, TaskPriority, &s_task) != pdPASS))
    {
        LOG_ERROR(TAG, "No memory for the ESP-NOW uplink");
        return;
    }
    Client::onState(onState);
    Client::onMessage(onMessage);
    Client::onRefused(onRefused);
    // The client repeats the will to the parent in every new session.
    const std::string will = GatewayState::offlineWillJson();
    if (!Client::setLastWill(GatewayState::statusTopic().c_str(), reinterpret_cast<const uint8_t *>(will.data()),
                             will.size(), true))
        LOG_ERROR(TAG, "The Last Will does not fit one frame: this gateway will not be shown offline");
    s_nextSetupMs = nowMs();
    s_nextTimeRequestMs = nowMs();
    if (!Client::begin())
        LOG_ERROR(TAG, "The ESP-NOW client did not start");
}

void stop()
{
    s_ready = false;
    Client::end(); // says goodbye, so the parent publishes no will
    s_sessionUp = false;
}

bool connected()
{
    return s_ready;
}

bool publish(NightMare::Message message)
{
    if (!s_ready || s_queue == nullptr)
        return false;
    if (message.topic.empty() || message.topic.size() > NightMare::EspNowClient::MaxTopicLength)
    {
        LOG_WARNING(TAG, "'%s' is too long a topic for ESP-NOW", message.topic.c_str());
        return false;
    }
    NightMare::Message *copy = new (std::nothrow) NightMare::Message(std::move(message));
    if (copy == nullptr)
        return false;
    ++s_unsent;
    if (xQueueSend(s_queue, &copy, 0) != pdTRUE)
    {
        --s_unsent;
        LOG_WARNING(TAG, "Queue full, dropping '%s'", copy->topic.c_str());
        delete copy;
        return false;
    }
    wake();
    return true;
}

bool subscribe(const char *filter)
{
    {
        std::lock_guard<std::mutex> guard(s_filterLock);
        s_wanted.emplace_back(filter);
        s_added.emplace_back(filter);
        s_filtersChanged = true;
    }
    wake();
    return true;
}

bool unsubscribe(const char *filter)
{
    {
        std::lock_guard<std::mutex> guard(s_filterLock);
        const auto it = std::find(s_wanted.begin(), s_wanted.end(), filter);
        if (it == s_wanted.end())
            return false;
        s_wanted.erase(it);
        s_filtersChanged = true;
    }
    wake();
    return true;
}

bool flush(uint32_t timeoutMs)
{
    const uint32_t start = nowMs();
    while (s_unsent != 0 && s_ready && nowMs() - start < timeoutMs)
        vTaskDelay(pdMS_TO_TICKS(10));
    return s_unsent == 0;
}
}

void espNowUplink_process()
{
    if (s_sessionUp && !s_ready)
        openSession();
    syncFilters();
    drainQueue();
    askForTime();
}

const GatewayUplink &espNow_uplink()
{
    static const GatewayUplink uplink = {
        "espnow", start, stop, connected, publish, subscribe, unsubscribe, NightMare::LinkFilterLimit, flush,
    };
    return uplink;
}

#endif // NM_GATEWAY_ESPNOW_UPLINK
