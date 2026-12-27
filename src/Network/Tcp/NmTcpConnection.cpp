#include <NightMare/Features.h>
#if NM_NETWORK_TCP
#include "NmTcpConnection.h"
#include "TcpClient.h"

#include <Core/Config.h>
#include <Core/DeviceIdentity.h>
#include <Core/Logs.h>
#include <Core/NamespaceId.h>
#include <Network/NmConnectionInternal.h>
#if NM_ENABLE_WIFI
#include <Network/WiFiIP/NmWifiService.h>
#endif
#include <algorithm>
#include <esp_mac.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#if __has_include(<creds.h>)
#include <creds.h>
#endif
#ifndef NM_ESPNOW_PSK
#error "The TCP link needs NM_ESPNOW_PSK (the network key of the gateway) defined in creds.h"
#endif

namespace
{
using NightMare::ConnectionType;
using NightMare::ConnectivityState;

constexpr const char *TAG = "TCP";
constexpr uint32_t StackBytes = 8192;
constexpr uint32_t PollMs = 50;
constexpr uint32_t FirstRetryMs = 2000;
constexpr uint32_t LongestRetryMs = 30000;

bool writeEnabled(Config<bool> &, const bool &requested);
Config<bool> enabledSetting("nightmare:connection:tcp_enabled", NM_TCP_AUTO != 0);
Config<std::string> hostSetting("nightmare:connection:tcp_host", std::string(NM_TCP_GATEWAY_HOST));

NightMare::TcpLink::Client client;
volatile bool serviceEnabled = false;
volatile bool taskRunning = false;
volatile ConnectivityState serviceState = ConnectivityState::STOPPED;
SemaphoreHandle_t willLock = nullptr;
std::string currentWill;

void enter(ConnectivityState state)
{
    if (serviceState == state)
        return;
    serviceState = state;
    NightMare::OnConnectivityStateChanged();
}

bool ipReady()
{
#if NM_ENABLE_WIFI
    return NightMare::WiFiIP_state() == ConnectivityState::CONNECTED;
#else
    return true; // the project brings its own IP link
#endif
}

bool holdsPresence()
{
    return NightMare::GetActiveConnection() == ConnectionType::TCP &&
           NightMare::GetConnectionState() == NightMare::ConnectionState::CONNECTED;
}

bool publishText(const std::string &topic, const std::string &payload, bool retained)
{
    return client.publish(topic.c_str(), reinterpret_cast<const uint8_t *>(payload.data()), payload.size(), retained);
}

void applyLastWill()
{
    if (willLock == nullptr || !client.connected())
        return;
    xSemaphoreTake(willLock, portMAX_DELAY);
    const std::string will = holdsPresence() ? NightMare::ConnectionDeviceStatusJson(false, ConnectionType::TCP) : "";
    if (will != currentWill)
    {
        const std::string topic = gDeviceIdentity.topic("status");
        const bool done = will.empty()
                              ? client.clearLastWill()
                              : client.setLastWill(topic.c_str(), reinterpret_cast<const uint8_t *>(will.data()),
                                                   will.size(), true);
        if (done)
            currentWill = will;
        else
            LOG_WARNING(TAG, "Could not set the last will");
    }
    xSemaphoreGive(willLock);
}

bool connect()
{
    NightMare::TcpLink::Client::Settings settings;
    settings.host = hostSetting.value();
    settings.port = NM_TCP_GATEWAY_PORT;
    settings.key = NM_ESPNOW_PSK;
    settings.nsId = NightMare::Namespace();
    if (settings.host.empty() || esp_base_mac_addr_get(settings.clientId) != ESP_OK)
        return false;
    if (client.open(settings))
        return true;
    LOG_WARNING(TAG, "%s: %s", settings.host.c_str(), client.error().c_str());
    return false;
}

void session()
{
    xSemaphoreTake(willLock, portMAX_DELAY);
    currentWill.clear(); // a new session has none
    xSemaphoreGive(willLock);
    LOG(TAG, "Connected to %s", client.gatewayId().c_str());
    // The state first: routing asks for it.
    enter(ConnectivityState::CONNECTED);
    NightMare::OnConnectedIngress(ConnectionType::TCP);
    while (serviceEnabled && client.poll(PollMs)) {}
    if (serviceEnabled)
        LOG_WARNING(TAG, "Disconnected: %s", client.error().c_str());
    else if (holdsPresence())
        // The goodbye below discards the last will (spec PRES-3).
        publishText(gDeviceIdentity.topic("status"), NightMare::ConnectionDeviceStatusJson(false, ConnectionType::TCP),
                    true);
    const uint32_t retryAfterS = client.retryAfterS();
    client.close(!serviceEnabled);
    enter(serviceEnabled ? ConnectivityState::CONNECTING : ConnectivityState::STOPPED);
    NightMare::OnDisconnectedIngress(ConnectionType::TCP);
    for (uint32_t waited = 0; serviceEnabled && waited < retryAfterS * 1000; waited += PollMs)
        vTaskDelay(pdMS_TO_TICKS(PollMs));
}

void connectionTask(void *)
{
    uint32_t retryMs = FirstRetryMs;
    while (serviceEnabled)
    {
        if (ipReady() && connect())
        {
            retryMs = FirstRetryMs;
            session();
            continue;
        }
        const uint32_t waitMs = ipReady() ? std::max(retryMs, client.retryAfterS() * 1000) : 500;
        for (uint32_t waited = 0; serviceEnabled && waited < waitMs; waited += PollMs)
            vTaskDelay(pdMS_TO_TICKS(PollMs));
        if (ipReady())
            retryMs = std::min(retryMs * 2, LongestRetryMs);
    }
    taskRunning = false;
    vTaskDelete(nullptr);
}

bool applyEnable()
{
    if (serviceEnabled)
        return true;
    if (hostSetting.value().empty())
    {
        LOG_ERROR(TAG, "Set nightmare:connection:tcp_host to the address of the gateway first");
        return false;
    }
    if (willLock == nullptr)
        willLock = xSemaphoreCreateMutex();
    // A task still saying goodbye must finish first.
    for (int i = 0; i < 100 && taskRunning; ++i)
        vTaskDelay(pdMS_TO_TICKS(PollMs));
    if (willLock == nullptr || taskRunning)
        return false;
    gDeviceIdentity.begin();
    gDeviceIdentity.lockAddress();
    client.onMessage([](const std::string &topic, const std::string &payload, bool retained) {
        NightMare::OnMessageIngress(ConnectionType::TCP, topic, payload, retained);
    });
    client.onRefused([](const std::string &filter) {
        NightMare::OnSubscribeRefused(ConnectionType::TCP, filter);
    });
    serviceEnabled = true;
    taskRunning = true;
    if (xTaskCreate(connectionTask, "tcp_conn", StackBytes, nullptr, 3, nullptr) != pdPASS)
    {
        serviceEnabled = false;
        taskRunning = false;
        enter(ConnectivityState::ERROR);
        return false;
    }
    enter(ConnectivityState::CONNECTING);
    return true;
}

bool applyDisable()
{
    serviceEnabled = false; // the task says goodbye and ends
    return true;
}

bool writeEnabled(Config<bool> &, const bool &requested) { return requested ? applyEnable() : applyDisable(); }

struct HandlerInstaller
{
    HandlerInstaller() { enabledSetting.onWrite = writeEnabled; }
} installer;

void saveEnabled(bool enabled)
{
    if (enabledSetting.value() != enabled && !enabledSetting.set(enabled))
        LOG_WARNING(TAG, "Could not save the TCP enable state");
}
}

namespace NmTcpConnection
{
bool publish(const char *topic, const uint8_t *payload, size_t length, bool retained)
{
    return client.publish(topic, payload, length, retained);
}
bool subscribe(const char *topicFilter) { return client.subscribe(topicFilter); }
bool unsubscribe(const char *topicFilter) { return client.unsubscribe(topicFilter); }
void onRoutingChanged() { applyLastWill(); }
}

namespace NightMare
{
bool Tcp_enable()
{
    if (!applyEnable())
        return false;
    saveEnabled(true);
    return true;
}
bool Tcp_disable()
{
    applyDisable();
    saveEnabled(false);
    return true;
}
bool Tcp_savedEnabled() { return enabledSetting.value(); }
bool Tcp_enabled() { return serviceEnabled; }
ConnectivityState Tcp_state() { return serviceState; }
std::string Tcp_gatewayId() { return client.connected() ? client.gatewayId() : std::string(); }
uint32_t Tcp_rttMs() { return client.rttMs(); }
}
#endif // NM_NETWORK_TCP
