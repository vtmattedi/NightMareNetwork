#include <NightMare/Features.h>
#if NM_GATEWAY_TCP
#include <Gateway/Tcp/tcpIngress.h>

#include <Core/DeviceIdentity.h>
#include <Core/Logs.h>
#include <Core/TopicNamespace.h>
#if NM_GATEWAY_ESPNOW
#include <Gateway/EspNow/espBroker.h>
#endif
#include <Gateway/GatewayStats.h>
#include <Network/EspNow/NightMareEspNow/macAddress.h>
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include <atomic>
#include <mutex>
#include <string.h>
#include <utility>

namespace Tcp = NightMare::TcpLink;

namespace
{
const char *TAG = "tcpLink";
constexpr uint64_t StartRetryMs = 5000;
constexpr uint64_t SnapshotIntervalMs = 500;

// Owned by the gateway tick.
Tcp::Server s_server;
uint8_t s_key[NightMare::EspNowAuth::MaxPskLength];
size_t s_keyLength = 0;
bool s_busy = false;
uint64_t s_nextStartMs = 0;

// What other tasks (MQTT session setup, the web server) read.
std::atomic<uint16_t> s_port{Tcp::DefaultPort};
std::atomic<bool> s_listening{false};
std::mutex s_snapshotLock;
std::vector<Tcp::SessionInfo> s_snapshot;
uint64_t s_snapshotAtMs = 0;
size_t s_snapshotSessions = 0;

uint64_t nowMs()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

void randomBytes(void *out, size_t length)
{
    esp_fill_random(out, length);
}

// Frame buffers live in PSRAM when the board has any.
void *allocate(size_t size)
{
    void *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return memory != nullptr ? memory : heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

void release(void *memory)
{
    heap_caps_free(memory);
}

void publish(const void *sender, NightMare::Message message)
{
    GatewayIngress_publish(sender, std::move(message));
}

void delivered()
{
    gwCount(g_gatewayStats.msgsToLocal);
}

void refreshSnapshot()
{
    const uint64_t now = nowMs();
    const size_t sessions = s_server.sessionCount();
    if (sessions == s_snapshotSessions && now - s_snapshotAtMs < SnapshotIntervalMs)
        return;
    std::vector<Tcp::SessionInfo> fresh;
    s_server.snapshot(fresh);
    std::lock_guard<std::mutex> guard(s_snapshotLock);
    s_snapshot.swap(fresh);
    s_snapshotAtMs = now;
    s_snapshotSessions = sessions;
}

// ESP-NOW and TCP clients share one limit.
static bool room()
{
#if NM_GATEWAY_ESPNOW
    return s_server.sessionCount() + espBroker_deviceCount() < NM_GATEWAY_MAX_CLIENTS;
#else
    return true;
#endif
}

bool start()
{
    const std::string &ns = NightMare::Namespace();
    Tcp::ServerConfig config;
    config.port = s_port.load();
    config.key = s_key;
    config.keyLength = s_keyLength;
    config.nsId = ns.c_str();
    config.nsIdLength = ns.length();
    config.maxTopicLength = Tcp::MaxTopicLength - NightMare::TopicNamespace::prefixLength(NightMare::TopicRoot(), ns);
    config.heartbeatMs = NM_GATEWAY_TCP_HEARTBEAT_MS;
    config.sendQueueLimit = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 ? NM_GATEWAY_TCP_SEND_QUEUE
                                                                           : NM_GATEWAY_TCP_SEND_QUEUE_INTERNAL;
    if (esp_read_mac(config.gatewayId, ESP_MAC_EFUSE_FACTORY) != ESP_OK)
        return false;
    const Tcp::ServerHooks hooks = {publish, GatewayIngress_retained, delivered, nowMs, randomBytes, allocate, release, room};
    if (!s_server.configure(config, hooks))
    {
        LOG_ERROR(TAG, "Unusable TCP configuration (key length %u, namespace '%s')", (unsigned)s_keyLength, ns.c_str());
        return false;
    }
    return s_server.start();
}

bool deliver(const NightMare::Message &message, const void *except)
{
    return s_server.deliver(message, except);
}

size_t sessionCount()
{
    return s_server.sessionCount();
}

size_t subscriberCount()
{
    return s_server.subscriberCount();
}

bool hasNode(const std::string &name)
{
    return s_server.hasNode(name);
}

void snapshot(std::vector<GatewayChild> &out)
{
    std::vector<Tcp::SessionInfo> sessions;
    tcpIngress_snapshotSessions(sessions);
    for (Tcp::SessionInfo &session : sessions)
    {
        GatewayChild child;
        child.id = MacAddress(session.clientId).toString();
        child.name = std::move(session.name);
        child.transport = g_tcpIngress.transport;
        child.connected = true;
        if (session.hasLastWill)
        {
            child.lastWillTopic = std::move(session.lastWill.topic);
            child.lastWillPayload = std::move(session.lastWill.payload);
            child.lastWillRetained = session.lastWill.persistent;
        }
        out.push_back(std::move(child));
    }
}
}

const GatewayIngress g_tcpIngress = {"tcp", deliver, sessionCount, subscriberCount, hasNode, snapshot};

bool tcpIngress_configure(const uint8_t *key, size_t keyLength, uint16_t port)
{
    if (key == nullptr || keyLength < NightMare::EspNowAuth::MinPskLength ||
        keyLength > NightMare::EspNowAuth::MaxPskLength || port == 0)
        return false;
    memcpy(s_key, key, keyLength);
    s_keyLength = keyLength;
    s_port.store(port);
    return true;
}

void tcpIngress_process(bool ipReady)
{
    if (s_keyLength == 0)
        return;
    if (!s_server.listening())
    {
        if (!ipReady || nowMs() < s_nextStartMs)
            return;
        s_nextStartMs = nowMs() + StartRetryMs;
        if (!start())
            return;
        s_listening.store(true, std::memory_order_release);
    }
    s_busy = s_server.process();
    refreshSnapshot();
}

void tcpIngress_publishWills()
{
    s_server.publishWills();
}

void tcpIngress_stop(NightMare::LinkReason reason, uint16_t retryAfterS)
{
    s_server.goodbye(reason, retryAfterS);
    s_server.stop(); // if it never got to listen
    s_busy = false;
    s_nextStartMs = 0;
    s_listening.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> guard(s_snapshotLock);
    s_snapshot.clear();
    s_snapshotSessions = 0;
}

bool tcpIngress_busy()
{
    return s_busy;
}

bool tcpIngress_hasConnections()
{
    return s_server.connectionCount() != 0;
}

void tcpIngress_filters(std::vector<std::string> &out) { s_server.filters(out); }

size_t tcpIngress_sessionCount()
{
    return s_server.sessionCount();
}

bool tcpIngress_listening()
{
    return s_listening.load(std::memory_order_acquire);
}

uint16_t tcpIngress_port()
{
    return s_port.load();
}

size_t tcpIngress_snapshotSessions(std::vector<Tcp::SessionInfo> &out)
{
    std::lock_guard<std::mutex> guard(s_snapshotLock);
    out = s_snapshot;
    return out.size();
}

#endif // NM_GATEWAY_TCP
