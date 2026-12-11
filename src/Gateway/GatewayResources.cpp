#include <Gateway/NightMareGateway.h>
#if NM_ENABLE_GATEWAY
#include <Gateway/GatewayResources.h>

#include <Core/NetResources.h>
#include <Core/PlatformClock.h>
#include <Gateway/GatewayStats.h>
#include <Gateway/HardwareTrace.h>
#if NM_GATEWAY_ESPNOW
#include <Gateway/EspNow/espBroker.h>
#endif
#include <Gateway/Uplink/GatewayUplink.h>
#if NM_GATEWAY_TCP
#include <Gateway/Tcp/tcpIngress.h>
#endif
#include <string>

#ifndef NM_GATEWAY_STATUS_INTERVAL_MS
#define NM_GATEWAY_STATUS_INTERVAL_MS 5000UL
#endif

namespace
{
ManagedSensor<int> clients("gateway:clients");
ManagedSensor<bool> uplink("gateway:uplink");
ManagedSensor<int> rxDropped("gateway:rx_dropped");
ManagedSensor<int> msgsFromLocal("gateway:msgs_from_local");
ManagedSensor<int> msgsFromRemote("gateway:msgs_from_remote");
ManagedState<bool> hardwareTrace("gateway:hardware_trace");

// Declared by declare(), for what this gateway has; they live as long as it does.
ManagedState<bool> *downlinkEspNow = nullptr;
ManagedState<bool> *downlinkTcp = nullptr;
ManagedState<bool> *webDashboard = nullptr;
ManagedSensor<std::string> *webDashboardUrl = nullptr;

bool writeEspNow(ManagedState<bool> &, const bool &requested)
{
    return NightMareGateway_setDownlink(NightMareDownlink::ESPNOW, requested);
}

bool writeTcp(ManagedState<bool> &, const bool &requested)
{
    return NightMareGateway_setDownlink(NightMareDownlink::TCP, requested);
}

bool writeWebDashboard(ManagedState<bool> &, const bool &requested)
{
    return NightMareGateway_setWebDashboard(requested);
}

bool writeHardwareTrace(ManagedState<bool> &, const bool &requested)
{
    NightMareGateway_setHardwareTrace(requested);
    return true;
}

struct HandlerInstaller
{
    HandlerInstaller() { hardwareTrace.onWrite = writeHardwareTrace; }
};
HandlerInstaller handlerInstaller;

int counter(const std::atomic<uint32_t> &value)
{
    return static_cast<int>(value.load(std::memory_order_relaxed) & 0x7FFFFFFFu);
}

template <typename T, typename R>
void update(R &resource, const T &value)
{
    if (resource.getValue() != value || !resource.available())
        resource.setValue(value);
}
}

namespace GatewayResources
{
void declare(bool espnow, bool tcp, bool web)
{
    if (espnow && downlinkEspNow == nullptr)
    {
        downlinkEspNow = new ManagedState<bool>("gateway:downlink:espnow");
        downlinkEspNow->onWrite = writeEspNow;
    }
    if (tcp && downlinkTcp == nullptr)
    {
        downlinkTcp = new ManagedState<bool>("gateway:downlink:tcp");
        downlinkTcp->onWrite = writeTcp;
    }
    if (web && webDashboard == nullptr)
    {
        webDashboard = new ManagedState<bool>("gateway:web_dashboard");
        webDashboard->onWrite = writeWebDashboard;
        webDashboardUrl = new ManagedSensor<std::string>("gateway:web_dashboard:url");
    }
}

void tick()
{
    // States follow the gateway whoever changed them: these, a GATEWAY command,
    // or the application.
    if (downlinkEspNow != nullptr)
        update(*downlinkEspNow, NightMareGateway_downlinkEnabled(NightMareDownlink::ESPNOW));
    if (downlinkTcp != nullptr)
        update(*downlinkTcp, NightMareGateway_downlinkEnabled(NightMareDownlink::TCP));
    update(hardwareTrace, NightMareGateway_hardwareTrace());
    if (webDashboard != nullptr)
    {
        update(*webDashboard, NightMareGateway_webDashboardEnabled());
        const std::string url = NightMareGateway_webDashboardUrl();
        if (!url.empty())
            update(*webDashboardUrl, url);
        else if (webDashboardUrl->available())
        {
            webDashboardUrl->setValue(url);
            webDashboardUrl->setAvailable(false);
        }
    }

    static bool sampled = false;
    static uint32_t lastMs = 0;
    const uint32_t now = NightMare::Platform::monotonicMillis();
    if (sampled && now - lastMs < NM_GATEWAY_STATUS_INTERVAL_MS)
        return;
    sampled = true;
    lastMs = now;

    size_t sessions = 0;
#if NM_GATEWAY_ESPNOW
    sessions += espBroker_deviceCount();
#endif
#if NM_GATEWAY_TCP
    sessions += g_tcpIngress.sessionCount();
#endif
    update(clients, static_cast<int>(sessions));
    update(uplink, NightMareGateway_uplinkConnected());
    update(rxDropped, counter(g_gatewayStats.espnowRxDropped));
    update(msgsFromLocal, counter(g_gatewayStats.msgsFromLocal));
    update(msgsFromRemote, counter(g_gatewayStats.msgsFromRemote));
}
}

#endif // NM_ENABLE_GATEWAY
