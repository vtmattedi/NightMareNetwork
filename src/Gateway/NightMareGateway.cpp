#include <Gateway/NightMareGateway.h>
#if NM_ENABLE_GATEWAY
#if NM_GATEWAY_MQTT
#include <Gateway/EspMqtt/espMqtt.h>
#endif
#include <Gateway/EspNow/espBroker.h>
#include <Gateway/Uplink/GatewayUplink.h>
#include <Gateway/Uplink/espNowUplink.h>
#include <string.h>
#include <Gateway/GatewayIngress.h>
#if NM_GATEWAY_TCP
#include <Gateway/Tcp/tcpIngress.h>
#endif
#include <Gateway/Broker/Message.h>
#include <Core/Time.h>
#include <Gateway/GatewayStats.h>
#include <Gateway/HardwareTrace.h>
#include <Network/EspNow/NightMareEspNow/Auth.h>
#include <Gateway/GatewayState.h>
#include <Gateway/GatewayNode.h>
#include <Gateway/GatewayResources.h>
#include <Core/StateStore.h>
#include <Network/NmConnectionInternal.h>
#if NM_ENABLE_WIFI_RADIO
#include <Network/WiFiRadio/NmWifiRadioService.h>
#endif
#if NM_ENABLE_WIFI
#include <Network/WiFiIP/NmWifiService.h>
#endif
#include "cJSON.h"
#include "freertos/queue.h"
#include "esp_task_wdt.h"
#include "esp_system.h"
#include <strings.h>
#include "esp_timer.h"
#include <Core/Logs.h>
#include <Util/TaskMemory.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

static const char *TAG = "gateway";

// Only has to absorb one tick's worth of arrivals, but subscribing to "#" makes
// the broker replay every retained topic at once, so the burst is large.
#define INBOUND_QUEUE_DEPTH 64
#define DEBUG_TOPIC "gateway/debug/in"
#define CONTROL_REQUEST_TOPIC "Control/request"
// How long a downlink or the web dashboard waits after failing to start.
#define SERVICE_RETRY_MS 5000u
// How long children are told to stay away from a downlink that closed.
#define RETRY_AFTER_OFF_S 10
#define RETRY_AFTER_RESTART_S 3
// How long closing a downlink waits for the Last Wills to reach the broker.
#define WILL_FLUSH_MS 1000u

// Where the controls are remembered (PersistentSettings).
static const char *const ESPNOW_KEY = "_gw:downlink:espnow";
static const char *const TCP_KEY = "_gw:downlink:tcp";
static const char *const WEB_KEY = "_gw:web_dashboard";
static const char *const TRACE_KEY = "_gw:hardware_trace";

// TASK mode only; NULL in MANUAL mode, so nothing notifies the application's task.
static TaskHandle_t s_task = NULL;
static NightMareGatewayTickMode s_tickMode = NightMareGatewayTickMode::TASK;
static std::atomic<bool> s_initialized{false};
// Advanced by gatewayStep() only, so by whoever ticks the gateway.
static NightMareGatewayState s_state = NightMareGatewayState::WaitForWifiStack;
static void (*s_onLinkChange)(NightMareGatewayLink link) = nullptr;

static QueueHandle_t s_inbound = NULL; // NightMare::Message* from the uplink's task
static NightMare::MessageVault s_vault;
// The link toward the rest of the network (today the MQTT client), or none.
static const GatewayUplink *s_uplink = nullptr;
static bool s_uplinkStarted = false;
static std::string s_lastPublishedClients;
static std::string s_lastPublishedNetwork;
// Set when something cleared our own retained status, network or clients topic
// on the broker; publishGatewayProjection() then reasserts all three.
static std::atomic<bool> s_projectionStale{false};
static std::atomic<NightMareGatewayState> s_gatewayState{NightMareGatewayState::Stopped};
static std::atomic<bool> s_enabled{true}; // cleared by "gateway off", see NightMareGateway_enable()

// What NightMareGateway_init() kept from its config. The PSK copy only lives
// until the gateway tick hands it to espBroker_init(), which keeps its own.
static bool s_espnowEnabled = true;
static bool s_mqttEnabled = true;
#if NM_GATEWAY_TCP
static bool s_tcpEnabled = true;
#endif
static void (*s_onTick)() = nullptr;
// Wi-Fi is the application's; these say whether it is far enough along.
static bool (*s_radioReady)() = nullptr;
static bool (*s_ipReady)() = nullptr;
static bool s_mqttTls = false;
static std::atomic<bool> s_hardwareTrace{true};
// The controls, as asked for. The gateway tick makes the services follow.
static std::atomic<bool> s_downlinkEspNow{true};
static std::atomic<bool> s_downlinkTcp{true};
static std::atomic<bool> s_webWanted{true};
static NightMareWebDashboard s_web;
static bool s_webRunning = false;
static std::mutex s_webUrlLock;
static std::string s_webUrl; // guarded: commands read it from other tasks
// A restart asked for on another task: the tick says goodbye, then reports back.
static std::atomic<TaskHandle_t> s_tickTask{NULL};
static std::atomic<bool> s_restarting{false};
static std::atomic<bool> s_goodbyeSaid{false};
static uint8_t s_pendingPsk[NightMare::EspNowAuth::MaxPskLength];
static size_t s_pendingPskLength = 0;

// Keeps a copy of anything flagged persistent so a device that subscribes later
// still gets the last value, the way a broker would replay retained messages.
static void retainIfPersistent(const NightMare::Message &message)
{
    if (!message.persistent)
        return;

    if (isHardwareTopic(message.topic))
        HW_TRACE("vault %s '%s' %u B (%s)", message.payload.empty() ? "erase" : "store", message.topic.c_str(),
                 (unsigned)message.payload.size(),
                 message.direction == NightMare::Direction::REMOTE_TO_LOCAL ? "from broker" : "from device");

    s_vault.retainMessage(message.topic, message.payload, (uint32_t)message.payload.size(), message.direction,
                          (uint64_t)(esp_timer_get_time() / 1000));
}

// Where a message came in: the ESP-NOW side (a device published it) or the
// MQTT broker. onMessage() stamps this into Message::direction on arrival.
enum class Origin : uint8_t
{
    Local,
    Remote,
};

static Origin originOf(const NightMare::Message &message)
{
    return message.direction == NightMare::Direction::REMOTE_TO_LOCAL ? Origin::Remote : Origin::Local;
}

// The two sides behind their feature flags. Everything below goes through
// these rather than the drivers, so a side compiled out is simply never up.
static bool ipReady()
{
    return s_ipReady != nullptr && s_ipReady();
}

static void remember(const char *key, bool value)
{
    if (!PersistentSettings.set(key, value ? "1" : "0"))
        LOG_WARNING(TAG, "Could not save '%s': it will not survive a reboot", key);
}

static bool remembered(const char *key, bool fallback)
{
    return PersistentSettings.get(key, fallback ? "1" : "0") != "0";
}

void NightMareGateway_setHardwareTrace(bool enabled)
{
    if (s_hardwareTrace.exchange(enabled, std::memory_order_relaxed) != enabled)
        remember(TRACE_KEY, enabled);
}

bool NightMareGateway_hardwareTrace()
{
    return s_hardwareTrace.load(std::memory_order_relaxed);
}

// --- Ingresses ---------------------------------------------------------------

#if NM_GATEWAY_ESPNOW
static bool espNowDeliver(const NightMare::Message &message, const void *except)
{
    // Only compared against ESP-NOW sessions, so another ingress's sender
    // matches none of them.
    return espBroker_broadcastMessage(message, static_cast<const NightMare::Device *>(except));
}

static size_t espNowSessionCount()
{
    return espBroker_deviceCount();
}

static size_t espNowSubscriberCount()
{
    return espBroker_subscriberCount();
}

static void espNowSnapshot(std::vector<GatewayChild> &out)
{
    std::vector<EspBrokerDeviceInfo> devices;
    espBroker_snapshotDevices(devices);
    for (EspBrokerDeviceInfo &device : devices)
    {
        GatewayChild child;
        child.id = std::move(device.mac);
        child.name = std::move(device.name);
        child.transport = "espnow";
        child.connected = device.state == NightMare::SessionState::CONNECTED && !device.suspended;
        child.lastWillTopic = std::move(device.lastWillTopic);
        child.lastWillPayload = std::move(device.lastWillPayload);
        child.lastWillRetained = device.lastWillRetained;
        out.push_back(std::move(child));
    }
}

static const GatewayIngress s_espNowIngress = {"espnow",           espNowDeliver,
                                               espNowSessionCount, espNowSubscriberCount,
                                               espBroker_connectedDeviceNamed, espNowSnapshot};
#endif

// Every way children are reached, null terminated. One that is not running has
// no sessions.
static const GatewayIngress *const s_ingresses[] = {
#if NM_GATEWAY_ESPNOW
    &s_espNowIngress,
#endif
#if NM_GATEWAY_TCP
    &g_tcpIngress,
#endif
    nullptr};

static bool localUp()
{
    for (const GatewayIngress *const *ingress = s_ingresses; *ingress != nullptr; ++ingress)
        if ((*ingress)->subscriberCount() > 0)
            return true;
    return false;
}

static bool childSpeaksFor(const std::string &name)
{
    for (const GatewayIngress *const *ingress = s_ingresses; *ingress != nullptr; ++ingress)
        if ((*ingress)->hasNode(name))
            return true;
    return false;
}

static void snapshotChildren(std::vector<GatewayChild> &children)
{
    children.clear();
    for (const GatewayIngress *const *ingress = s_ingresses; *ingress != nullptr; ++ingress)
        (*ingress)->snapshot(children);
}

static bool remoteUp()
{
    return s_uplink != nullptr && s_uplink->connected();
}

bool NightMareGateway_uplinkConnected()
{
    return remoteUp();
}

// Every connected child with a filter matching the topic, on every ingress,
// except the session that sent it.
static bool sendLocal(const NightMare::Message &message, const void *except = nullptr)
{
    bool sent = false;
    for (const GatewayIngress *const *ingress = s_ingresses; *ingress != nullptr; ++ingress)
        sent = (*ingress)->deliver(message, except) || sent;
    return sent;
}

static bool sendRemote(const NightMare::Message &message)
{
    if (!remoteUp() || !s_uplink->publish(message))
        return false;
    gwCount(g_gatewayStats.msgsToRemote);
    return true;
}

// Only on the gateway's own task: in MANUAL mode the watchdog belongs to the
// application's task, which may not be subscribed to it.
static void feedWatchdog()
{
    if (s_task != NULL)
        esp_task_wdt_reset();
}

static NightMare::Message retainedMessage(const std::string &topic, const std::string &payload)
{
    NightMare::Message message;
    message.topic = topic;
    message.payload.assign(payload.begin(), payload.end());
    message.persistent = true;
    message.direction = NightMare::Direction::LOCAL_TO_REMOTE;
    return message;
}

bool GatewayUplink_prepareSession(bool (*publishNow)(const NightMare::Message &message))
{
    std::vector<NightMare::RetainedEntry> retained;
    s_vault.snapshot(retained);
    for (const NightMare::RetainedEntry &entry : retained)
    {
        if (entry.message.direction == NightMare::Direction::LOCAL_TO_REMOTE && !publishNow(entry.message))
            return false;
    }

    std::vector<GatewayChild> children;
    snapshotChildren(children);
    const NightMare::Message status = retainedMessage(GatewayState::statusTopic(), GatewayState::statusJson(true));
    const NightMare::Message network = retainedMessage(GatewayState::networkTopic(), GatewayState::networkJson(true));
    const NightMare::Message clients = retainedMessage(GatewayState::clientsTopic(), GatewayState::clientsJson(children));
    if (!publishNow(status) || !publishNow(network) || !publishNow(clients))
        return false;
    s_lastPublishedNetwork.assign(network.payload.begin(), network.payload.end());
    s_lastPublishedClients.assign(clients.payload.begin(), clients.payload.end());
    return true;
}

bool publishToAll(const NightMare::Message &message)
{
    retainIfPersistent(message);
    const bool local = sendLocal(message);
    const bool remote = sendRemote(message);
    return local || remote;
}

// Same side the request came from, so a question asked on one side is not
// answered on the other. Delivery is still topic based: there is no
// unicast-to-sender path, so the asker has to be subscribed to the reply topic.
bool respondTo(const NightMare::Message &current, const NightMare::Message &response, ReplyTarget target)
{
    if (target == ReplyTarget::Both)
        return publishToAll(response);

    retainIfPersistent(response);
    return originOf(current) == Origin::Remote ? sendRemote(response) : sendLocal(response);
}

// A request on "<x>/in" is answered on "<x>/out" -- the same convention a
// NightMareNetwork device's own console uses (both the unaddressed console/in
// and the id-addressed console/controlled/<id>/in forms; the id just rides
// along inside <x>). Goes back to the side the request came from (see respondTo),
// unless `target` says Both.
void replyMessage(const NightMare::Message &current, const NightMare::Message &response, ReplyTarget target)
{
    static const std::string suffix = "/in";
    if (current.topic.size() <= suffix.size() ||
        current.topic.compare(current.topic.size() - suffix.size(), suffix.size(), suffix) != 0)
    {
        LOG_WARNING(TAG, "Can't reply to '%s', it doesn't end in /in", current.topic.c_str());
        return;
    }

    NightMare::Message reply = response;
    reply.topic = current.topic.substr(0, current.topic.size() - suffix.size()) + "/out";
    reply.direction = NightMare::Direction::LOCAL_TO_REMOTE;

    respondTo(current, reply, target);
}

// {"wifi":bool,"mqtt":bool,"subscribers":N,"devices":[{"mac","cid","state","subs","lastSeenS","lastWill"},...]}
// TCP sessions are listed too, with "transport":"tcp".
static NightMare::Message buildDebugTelemetry()
{
    std::string json = "{\"wifi\":";
    json += ipReady() ? "true" : "false";
    json += ",\"mqtt\":";
    json += remoteUp() ? "true" : "false";
    size_t subscribers = 0;
    for (const GatewayIngress *const *ingress = s_ingresses; *ingress != nullptr; ++ingress)
        subscribers += (*ingress)->subscriberCount();
    json += ",\"subscribers\":" + std::to_string(subscribers);
    json += ",\"devices\":[";

    const uint64_t nowMs = (uint64_t)(esp_timer_get_time() / 1000);
#if NM_GATEWAY_ESPNOW
    const uint8_t deviceCount = espBroker_deviceCount();
#else
    const uint8_t deviceCount = 0;
#endif
    for (uint8_t i = 0; i < deviceCount; i++)
    {
#if NM_GATEWAY_ESPNOW
        const NightMare::Device *device = espBroker_deviceAt(i);
        if (device == nullptr)
            continue;
        if (i > 0)
            json += ",";

        char row[160];
        snprintf(row, sizeof(row), "{\"mac\":\"%s\",\"cid\":%u,\"state\":\"%s\",\"subs\":%u,\"lastSeenS\":%llu,\"lastWill\":%s}",
                 device->clientMac().toString().c_str(), (unsigned)device->cid(),
                 NightMare::sessionStateName(device->state()), (unsigned)device->subscriptionCount(),
                 (unsigned long long)((nowMs - device->lastSeenAtMs()) / 1000),
                 device->hasLastWill() ? "true" : "false");
        json += row;
#endif
    }
#if NM_GATEWAY_TCP
    std::vector<NightMare::TcpLink::SessionInfo> sessions;
    tcpIngress_snapshotSessions(sessions);
    for (const NightMare::TcpLink::SessionInfo &session : sessions)
    {
        if (json.back() != '[')
            json += ",";
        char row[192];
        snprintf(row, sizeof(row),
                 "{\"mac\":\"%s\",\"cid\":%u,\"state\":\"connected\",\"subs\":%u,\"lastSeenS\":%llu,\"lastWill\":%s,"
                 "\"transport\":\"tcp\"}",
                 MacAddress(session.clientId).toString().c_str(), (unsigned)session.cid, (unsigned)session.subscriptions,
                 (unsigned long long)((nowMs - session.lastSeenMs) / 1000), session.hasLastWill ? "true" : "false");
        json += row;
    }
#endif
    json += "]}";

    NightMare::Message telemetry;
    telemetry.payload.assign(json.begin(), json.end());
    return telemetry;
}

// "Control/request" from a local device, payload naming what it wants. Answers
// go out on "Control/<what>" back to the asking side only; the request is then
// consumed, so a remote Control service does not answer it a second time.
// Returns false to let the request pass through (unknown request, or nothing
// valid to answer with) and be bridged to MQTT.
//   time -> Control/time {"timestamp": <unix seconds, UTC>, "offset": 0}
//           NightMareNetwork's syncTime() requires both fields; it only uses
//           the timestamp.
static bool answerControlRequest(const NightMare::Message &request)
{
    std::string what(request.payload.begin(), request.payload.end());
    while (!what.empty() && isspace((unsigned char)what.back()))
        what.pop_back();

    if (strcasecmp(what.c_str(), "time") == 0)
    {
        if (!NightMare::Time::valid())
        {
            LOG_WARNING(TAG, "Time requested but the clock is not synced yet");
            return false;
        }
        char json[48];
        snprintf(json, sizeof(json), "{\"timestamp\":%lld,\"offset\":0}", (long long)NightMare::Time::now());

        NightMare::Message reply;
        reply.topic = "Control/time";
        reply.payload.assign(json, json + strlen(json));
        reply.direction = NightMare::Direction::LOCAL_TO_REMOTE;
        respondTo(request, reply);
        return true;
    }
    return false;
}

// Messages the gateway can answer itself. A handler returns true when it
// resolved the message (it replied, or deliberately swallowed it): the message
// is then consumed and goes no further. False means "not mine / cannot answer",
// and the message escalates: routed to local subscribers and bridged to MQTT
// as usual. To resolve another request locally, add a row.
struct LocalHandler
{
    const char *filter;
    bool localOnly; // only for messages that came from a child
    bool (*handle)(const NightMare::Message &message);
};

static bool answerDebugRequest(const NightMare::Message &request)
{
    replyMessage(request, buildDebugTelemetry());
    return true;
}

static const LocalHandler s_localHandlers[] = {
    {DEBUG_TOPIC, false, answerDebugRequest},
    {CONTROL_REQUEST_TOPIC, true, answerControlRequest},
};

static bool resolveLocally(const NightMare::Message &message)
{
    for (const LocalHandler &handler : s_localHandlers)
    {
        if (handler.localOnly && originOf(message) != Origin::Local)
            continue;
        if (topicMatchesPattern(message.topic, handler.filter) && handler.handle(message))
            return true;
    }
    return false;
}

// The one place a message from either side is handled, before it is routed:
// sender == nullptr means it arrived over MQTT, anything else is the session of
// the child that published it, on any ingress. Order: try to resolve it
// locally, and only if the gateway cannot, route and bridge it.
static void onMessage(const void *sender, NightMare::Message message)
{
    gwCount(sender != nullptr ? g_gatewayStats.msgsFromLocal : g_gatewayStats.msgsFromRemote);
    message.direction = sender != nullptr ? NightMare::Direction::LOCAL_TO_REMOTE : NightMare::Direction::REMOTE_TO_LOCAL;

    // Our own retained presence was tombstoned (manual clear, "erase all
    // retained", a broker that lost its store). Reassert it instead of waiting
    // for the next reconnect.
    if (sender == nullptr && message.persistent && message.payload.empty() &&
        (message.topic == GatewayState::statusTopic() || message.topic == GatewayState::networkTopic() ||
         message.topic == GatewayState::clientsTopic()))
    {
        s_projectionStale.store(true, std::memory_order_release);
        return;
    }

    // Another gateway's client list is for readers that show the network. When
    // that gateway goes offline nothing is published for its nodes: its own
    // status says it, and readers work out the rest (spec GW-7, TREE-2).
    if (sender == nullptr && topicMatchesPattern(message.topic, "+/gateway/clients"))
        return;

    // A retained broker status is older than a live authenticated child
    // session. Never let an offline replay overwrite the gateway-owned truth.
    if (sender == nullptr && message.persistent && topicMatchesPattern(message.topic, "+/status"))
    {
        const std::string name = message.topic.substr(0, message.topic.size() - strlen("/status"));
        if (childSpeaksFor(name))
            return;
    }

    // Addressed to the gateway itself as a NightMare device: its Resources and
    // its console.
    if (GatewayNode::handleMessage(message))
        return;

    if (resolveLocally(message))
        return;

    retainIfPersistent(message);

    // Broker stage: every child subscribed to this topic, minus whoever
    // produced it, which is what stops a message bouncing back to its own
    // sender. A remote (MQTT) message has already reached its far side by
    // arriving here at all.
    sendLocal(message, sender);

    if (sender != nullptr)
        sendRemote(message);
}

void GatewayIngress_publish(const void *sender, NightMare::Message message)
{
    onMessage(sender, std::move(message));
}

void GatewayIngress_retained(const std::string &filter, std::vector<NightMare::Message> &out)
{
    s_vault.getMessagesForTopic(filter, out);
}

void GatewayIngress_forget(const std::string &topic)
{
    s_vault.retainMessage(topic, {}, 0, NightMare::Direction::LOCAL_TO_REMOTE, 0);
}

#if NM_GATEWAY_ESPNOW
void espBroker_onMessage(NightMare::Device *device, NightMare::Message message)
{
    if (isHardwareTopic(message.topic))
        HW_TRACE("rx espnow from %s: '%s' %u B retained=%d", device->clientMac().toString().c_str(),
                 message.topic.c_str(), (unsigned)message.payload.size(), (int)message.persistent);

    if (topicMatchesPattern(message.topic, "+/status"))
    {
        // The Last Will says who the session is. A gateway behind this one
        // publishes the status of its nodes too, and those must not rename it.
        const bool named = device != nullptr && topicMatchesPattern(device->lastWillMessage().topic, "+/status");
        const std::string &source = named ? device->lastWillMessage().topic : message.topic;
        std::string name = source.substr(0, source.size() - 7);
        // Do something with the status update, e.g., update a display or trigger an action.
        if (device)
        {
            device->setAssumedName(name);
        }
    }
    onMessage(device, std::move(message));
}

// A device just subscribed, so replay whatever we have retained below its filter.
void espBroker_onSubscribe(const NightMare::Device *device, const std::string &filter)
{
    std::vector<NightMare::Message> retained;
    GatewayIngress_retained(filter, retained);

    for (const NightMare::Message &message : retained)
        espBroker_sendMessage(device, message);
}
#endif

// Runs in the uplink's task, so hand the message to the gateway tick instead of
// touching the device table from here.
void GatewayUplink_deliver(NightMare::Message message)
{
    if (s_inbound == NULL)
        return;
    NightMare::Message *copy = new (std::nothrow) NightMare::Message(std::move(message));
    if (copy == nullptr)
    {
        LOG_WARNING(TAG, "Unable to allocate inbound message envelope");
        return;
    }
    if (xQueueSend(s_inbound, &copy, 0) != pdTRUE)
    {
        LOG_WARNING(TAG, "Inbound queue full, dropping '%s'", message.topic.c_str());
        delete copy;
        return;
    }
    NightMareGateway_wake(); // drain now, not at the next tick
}

static void drainInbound(void)
{
    NightMare::Message *message = NULL;
    while (xQueueReceive(s_inbound, &message, 0) == pdTRUE)
    {
        onMessage(nullptr, std::move(*message));
        delete message;
        // A reconnect replays every retained topic at once, and each one can
        // take several bounded ESP-NOW sends; don't let the burst look like a hang.
        feedWatchdog();
    }
}

static void drainInboundDiscarding(void)
{
    NightMare::Message *message = NULL;
    while (xQueueReceive(s_inbound, &message, 0) == pdTRUE)
        delete message;
}

static void reportLink(void)
{
    if (s_onLinkChange == nullptr)
        return;
    const bool remote = remoteUp();
    const bool local = localUp();
    const NightMareGatewayLink link = remote && local ? NightMareGatewayLink::BRIDGED
                                      : remote        ? NightMareGatewayLink::REMOTE
                                      : local         ? NightMareGatewayLink::LOCAL
                                                      : NightMareGatewayLink::NONE;

    static bool reported = false;
    static NightMareGatewayLink current = NightMareGatewayLink::NONE;
    if (reported && link == current)
        return;
    current = link;
    reported = true;
    s_onLinkChange(link);
}

#ifndef GATEWAY_REASSERT_INTERVAL_MS
#define GATEWAY_REASSERT_INTERVAL_MS 60000u
#endif
static void publishGatewayProjection()
{
    if (!remoteUp())
        return;
#if NM_GATEWAY_TCP
    // Open TCP connections make the tick run more often; the documents are not
    // worth rebuilding faster than before.
    static uint32_t s_lastBuildMs = 0;
    const uint32_t buildMs = (uint32_t)(esp_timer_get_time() / 1000);
    if (buildMs - s_lastBuildMs < NM_GATEWAY_TICK_MS && !s_projectionStale.load(std::memory_order_acquire))
        return;
    s_lastBuildMs = buildMs;
#endif
    std::vector<GatewayChild> children;
    snapshotChildren(children);
    // The broker copies can vanish without us noticing, so they are also
    // reasserted periodically.
    static uint32_t s_lastReassertMs = 0;
    const uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000);
    const bool stale = s_projectionStale.load(std::memory_order_acquire);
    const bool due = nowMs - s_lastReassertMs >= GATEWAY_REASSERT_INTERVAL_MS;
    if (stale || due)
        s_lastPublishedClients.clear();
    const std::string clients = GatewayState::clientsJson(children);
    if (clients != s_lastPublishedClients && s_uplink->publish(retainedMessage(GatewayState::clientsTopic(), clients)))
        s_lastPublishedClients = clients;
    if (stale || due)
    {
        if (s_uplink->publish(retainedMessage(GatewayState::statusTopic(), GatewayState::statusJson(true))))
        {
            s_lastReassertMs = nowMs;
            s_projectionStale.store(false, std::memory_order_release);
            s_lastPublishedNetwork.clear(); // force the network republish below
        }
    }
    const std::string network = GatewayState::networkJson(true);
    if (network != s_lastPublishedNetwork && s_uplink->publish(retainedMessage(GatewayState::networkTopic(), network)))
        s_lastPublishedNetwork = network;
}

// --- Closing downlinks -------------------------------------------------------

static void flushUplink()
{
    if (remoteUp() && s_uplink->flush != nullptr && !s_uplink->flush(WILL_FLUSH_MS))
        LOG_WARNING(TAG, "The uplink did not confirm everything in %u ms", (unsigned)WILL_FLUSH_MS);
    feedWatchdog();
}

// Ends the chosen downlinks on purpose. The order matters: the children's Last
// Wills reach the broker first, and only then are the children told, so what a
// child publishes after moving to another transport is newer than its will.
// The gateway/clients document is republished without them, so no other gateway
// applies the same wills again later.
static void closeDownlinks(bool espnow, bool tcp, NightMare::LinkReason reason)
{
#if NM_GATEWAY_ESPNOW
    espnow = espnow && espBroker_beaconActive();
#else
    espnow = false;
#endif
#if NM_GATEWAY_TCP
    tcp = tcp && tcpIngress_listening();
#else
    tcp = false;
#endif
    if (!espnow && !tcp)
        return;
    const uint16_t retryAfterS =
        reason == NightMare::LinkReason::RESTARTING ? RETRY_AFTER_RESTART_S : RETRY_AFTER_OFF_S;
    LOG_WARNING(TAG, "Closing%s%s: %s", espnow ? " ESP-NOW" : "", tcp ? " TCP" : "",
                NightMare::linkReasonName(static_cast<uint8_t>(reason)));

#if NM_GATEWAY_ESPNOW
    if (espnow)
        espBroker_publishWills();
#endif
#if NM_GATEWAY_TCP
    if (tcp)
        tcpIngress_publishWills();
#endif
    feedWatchdog();
    flushUplink();
#if NM_GATEWAY_ESPNOW
    if (espnow)
        espBroker_shutdown(reason, retryAfterS);
#endif
    feedWatchdog();
#if NM_GATEWAY_TCP
    if (tcp)
        tcpIngress_stop(reason, retryAfterS);
#endif
    feedWatchdog();
    s_projectionStale.store(true, std::memory_order_release);
    publishGatewayProjection();
    flushUplink();
}

// Everything the gateway runs is stopped, so the radio and the broker see
// nothing from it. The vault is kept: it is the gateway's memory, not a session.
static void stopServices(void)
{
    LOG_WARNING(TAG, "Gateway stopping");
    closeDownlinks(true, true, NightMare::LinkReason::STOPPING);
    if (s_uplink != nullptr && s_uplinkStarted)
    {
        s_uplink->stop();
        s_uplinkStarted = false;
    }
    drainInboundDiscarding();
}

// --- Restart -----------------------------------------------------------------

static void goodbyeForRestart()
{
    closeDownlinks(true, true, NightMare::LinkReason::RESTARTING);
    s_goodbyeSaid.store(true, std::memory_order_release);
}

// esp_restart() runs this first, whoever called it (REBOOT, an OTA update, the
// application), so the children hear about it. A crash or a power cut does not
// come through here: heartbeats cover those.
static void onRestart()
{
    if (s_restarting.exchange(true))
        return;
    if (xTaskGetCurrentTaskHandle() == s_tickTask.load())
    {
        goodbyeForRestart();
        return;
    }
    // The sessions belong to the gateway tick: ask it, and wait a little.
    NightMareGateway_wake();
    for (int i = 0; i < 300 && !s_goodbyeSaid.load(std::memory_order_acquire); ++i)
        vTaskDelay(pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1);
}

// Registered once Wi-Fi runs: shutdown handlers run newest first, so this one
// runs while the radio still works.
static void registerRestartGoodbye()
{
    static bool registered = false;
    if (registered)
        return;
    registered = true;
    if (esp_register_shutdown_handler(onRestart) != ESP_OK)
        LOG_WARNING(TAG, "No room for a shutdown handler: a restart will not say goodbye");
}

// --- Web dashboard -----------------------------------------------------------

static void setWebUrl(std::string url)
{
    std::lock_guard<std::mutex> lock(s_webUrlLock);
    s_webUrl = std::move(url);
}

// Runs the application's dashboard while it is wanted and there is an address.
static void serviceWebDashboard()
{
    if (s_web.start == nullptr)
        return;
    static bool tried = false;
    static uint32_t triedMs = 0;
    static uint32_t urlMs = 0;
    const uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000);

    if (!s_webWanted.load() || !ipReady())
    {
        tried = false;
        if (s_webRunning)
        {
            s_web.stop();
            s_webRunning = false;
            setWebUrl(std::string());
            LOG(TAG, "Web dashboard stopped");
        }
        return;
    }
    if (!s_webRunning)
    {
        if (tried && nowMs - triedMs < SERVICE_RETRY_MS)
            return;
        tried = true;
        triedMs = nowMs;
        if (!s_web.start())
        {
            LOG_ERROR(TAG, "Web dashboard did not start");
            return;
        }
        s_webRunning = true;
        setWebUrl(s_web.url());
        urlMs = nowMs;
        LOG(TAG, "Web dashboard at %s", NightMareGateway_webDashboardUrl().c_str());
    }
    else if (nowMs - urlMs >= 1000) // the address can change under it
    {
        urlMs = nowMs;
        setWebUrl(s_web.url());
    }
}

#if NM_GATEWAY_MQTT
// TLS verifies the broker certificate's validity dates, so connecting before
// SNTP has set the clock fails (-0x2700, cert not yet valid).
static bool mqttClockReady()
{
    return !s_mqttTls || NightMare::Time::valid();
}
#endif // NM_GATEWAY_MQTT

// What the uplink needs before it starts: MQTT needs an IP address, and with
// TLS a valid clock.
static bool uplinkReady()
{
#if NM_GATEWAY_MQTT
    return ipReady() && mqttClockReady();
#elif NM_GATEWAY_ESPNOW_UPLINK
    return true; // it needs only the radio, which is up in the Running state
#else
    return false;
#endif
}

#if NM_GATEWAY_ESPNOW
static void startEspNow()
{
    // The first time the key comes from the config; after that the broker holds
    // its own copy.
    const bool firstStart = s_pendingPskLength != 0;
    const bool up = firstStart ? espBroker_init(s_pendingPsk, s_pendingPskLength) : espBroker_resume();
    if (!up)
        LOG_ERROR(TAG, "ESP-NOW unavailable%s", s_mqttEnabled ? ", running without it" : "");
    NightMare::EspNowAuth::wipe(s_pendingPsk, sizeof(s_pendingPsk));
    s_pendingPskLength = 0;
}

// Makes ESP-NOW follow its switch, then does its work.
static void serviceEspNow()
{
    static bool tried = false;
    static uint32_t triedMs = 0;
    if (!s_downlinkEspNow.load())
    {
        tried = false;
        closeDownlinks(true, false, NightMare::LinkReason::DOWNLINK_OFF);
        return;
    }
    if (!espBroker_beaconActive())
    {
        const uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000);
        if (tried && nowMs - triedMs < SERVICE_RETRY_MS)
            return;
        tried = true;
        triedMs = nowMs;
        startEspNow();
        return;
    }
    espBroker_process();
}
#endif

// What the switches were left at, before anything starts.
static void restoreControls()
{
    s_downlinkEspNow.store(remembered(ESPNOW_KEY, true));
    s_downlinkTcp.store(remembered(TCP_KEY, true));
    s_webWanted.store(remembered(WEB_KEY, true));
    s_hardwareTrace.store(remembered(TRACE_KEY, s_hardwareTrace.load()));
}

// A parent gateway sends only what it is asked for, so this gateway asks for what
// its nodes (and it) subscribe to. An uplink without a limit, MQTT, takes all.
static void forwardSubscriptions()
{
    static std::vector<std::string> asked;
    static uint32_t lastMs = 0;
    const uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_uplink == nullptr || s_uplink->maxFilters == 0 || nowMs - lastMs < 500)
        return;
    lastMs = nowMs;

    std::vector<std::string> wanted = NightMare::DeclaredSubscriptions();
#if NM_GATEWAY_ESPNOW
    if (s_espnowEnabled)
        espBroker_filters(wanted);
#endif
#if NM_GATEWAY_TCP
    if (s_tcpEnabled)
        tcpIngress_filters(wanted);
#endif
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());

    for (const std::string &filter : asked)
        if (!std::binary_search(wanted.begin(), wanted.end(), filter))
            s_uplink->unsubscribe(filter.c_str());
    std::vector<std::string> taken;
    for (const std::string &filter : wanted)
        if (std::binary_search(asked.begin(), asked.end(), filter) || s_uplink->subscribe(filter.c_str()))
            taken.push_back(filter);
    asked.swap(taken);
}

// One pass of everything the gateway does, on whichever task ticks it.
static void gatewayStep()
{
    s_tickTask.store(xTaskGetCurrentTaskHandle());
    if (s_restarting.load())
    {
        // The chip is about to reset: say goodbye once, start nothing again.
        if (!s_goodbyeSaid.load(std::memory_order_acquire))
            goodbyeForRestart();
        return;
    }

    const bool wanted = s_enabled.load(std::memory_order_acquire);
    if (!wanted && s_state != NightMareGatewayState::Stopped)
    {
        stopServices();
        s_state = NightMareGatewayState::Stopped;
    }
    else if (wanted && s_state == NightMareGatewayState::Stopped)
    {
        LOG_DEBUG(TAG, "Gateway starting");
        s_state = NightMareGatewayState::WaitForWifiStack;
    }

    switch (s_state)
    {
    case NightMareGatewayState::WaitForWifiStack:
        // ESP-NOW only needs the radio running, so it comes up before (and
        // independently of) any association with an access point.
        if (s_radioReady())
        {
            registerRestartGoodbye();
            s_state = s_espnowEnabled && s_downlinkEspNow.load() ? NightMareGatewayState::StartEspNow
                                                                 : NightMareGatewayState::Running;
        }
        break;

    case NightMareGatewayState::StartEspNow:
#if NM_GATEWAY_ESPNOW
        startEspNow();
#endif
        s_state = NightMareGatewayState::Running;
        break;

    case NightMareGatewayState::Running:
        if (s_uplink != nullptr && !s_uplinkStarted && uplinkReady())
        {
            LOG_DEBUG(TAG, "Network up, starting the %s uplink", s_uplink->name);
            s_uplink->start();
            s_uplinkStarted = true;
        }
#if NM_GATEWAY_ESPNOW
        if (s_espnowEnabled)
            serviceEspNow();
#endif
#if NM_GATEWAY_TCP
        if (s_tcpEnabled)
        {
            if (s_downlinkTcp.load())
                tcpIngress_process(ipReady());
            else
                closeDownlinks(false, true, NightMare::LinkReason::DOWNLINK_OFF);
        }
#endif
        drainInbound();
        forwardSubscriptions();
        publishGatewayProjection();
        break;

    case NightMareGatewayState::Stopped:
        break;
    }

    s_gatewayState.store(s_state, std::memory_order_release);
    // Not part of the gateway service: it stays reachable with the gateway off.
    serviceWebDashboard();

    if (s_onTick != nullptr)
        s_onTick();
    GatewayResources::tick();
    GatewayNode::tick();
    reportLink();
}

// How long the own task may sleep. ESP-NOW and MQTT wake it; TCP sockets do
// not, so open connections shorten the sleep.
static TickType_t idleTicks()
{
#if NM_GATEWAY_TCP
    // Input left over from this pass: come straight back, but still block, so
    // a flooding node cannot starve the idle task.
    if (tcpIngress_busy())
        return 1;
    if (tcpIngress_hasConnections())
        return std::max<TickType_t>(1, pdMS_TO_TICKS(std::min(NM_GATEWAY_TCP_POLL_MS, NM_GATEWAY_TICK_MS)));
#endif
    return pdMS_TO_TICKS(NM_GATEWAY_TICK_MS);
}

static void gatewayTask(void *)
{
    esp_task_wdt_add(NULL);
    GatewayNode::begin();
    restoreControls();
    while (1)
    {
        gatewayStep();
        esp_task_wdt_reset();
        // Sleeps until work arrives (an ESP-NOW packet or an MQTT message wakes
        // this task), or NM_GATEWAY_TICK_MS at most for the timed work: beacon,
        // pruning, link status.
        ulTaskNotifyTake(pdTRUE, idleTicks());
    }
}

void NightMareGateway_requestPresence()
{
    s_projectionStale.store(true, std::memory_order_release);
    NightMareGateway_wake();
}

#if NM_ENABLE_WIFI_RADIO
static bool libraryRadioReady()
{
    return NightMare::WiFiRadio_state() == NightMare::ConnectivityState::READY;
}
#endif
#if NM_ENABLE_WIFI
static bool libraryIpReady()
{
    return NightMare::WiFiIP_state() == NightMare::ConnectivityState::CONNECTED;
}
#endif

void NightMareGateway_wake()
{
    if (s_task != NULL)
        xTaskNotifyGive(s_task);
}

void NightMareGateway_tick()
{
    if (!s_initialized.load(std::memory_order_acquire) || s_tickMode != NightMareGatewayTickMode::MANUAL)
        return;
    gatewayStep();
}

size_t NightMareGateway_vaultSnapshot(std::vector<NightMare::RetainedEntry> &out, uint32_t *version)
{
    return s_vault.snapshot(out, version);
}

uint32_t NightMareGateway_vaultVersion()
{
    return s_vault.version();
}

size_t NightMareGateway_vaultSize()
{
    return s_vault.size();
}

void NightMareGateway_enable(bool enabled)
{
    s_enabled.store(enabled, std::memory_order_release);
    NightMareGateway_wake(); // act now, not at the next timed tick
}

bool NightMareGateway_hasDownlink(NightMareDownlink downlink)
{
    switch (downlink)
    {
    case NightMareDownlink::ESPNOW:
        return NM_GATEWAY_ESPNOW && s_espnowEnabled && s_initialized.load(std::memory_order_acquire);
    case NightMareDownlink::TCP:
#if NM_GATEWAY_TCP
        return s_tcpEnabled && s_initialized.load(std::memory_order_acquire);
#else
        return false;
#endif
    }
    return false;
}

bool NightMareGateway_setDownlink(NightMareDownlink downlink, bool enabled)
{
    if (!NightMareGateway_hasDownlink(downlink))
        return false;
    const bool espnow = downlink == NightMareDownlink::ESPNOW;
    std::atomic<bool> &wanted = espnow ? s_downlinkEspNow : s_downlinkTcp;
    if (wanted.exchange(enabled) != enabled)
    {
        remember(espnow ? ESPNOW_KEY : TCP_KEY, enabled);
        LOG_WARNING(TAG, "%s downlink %s", espnow ? "ESP-NOW" : "TCP", enabled ? "on" : "off");
    }
    NightMareGateway_wake();
    return true;
}

bool NightMareGateway_downlinkEnabled(NightMareDownlink downlink)
{
    if (!NightMareGateway_hasDownlink(downlink))
        return false;
    return (downlink == NightMareDownlink::ESPNOW ? s_downlinkEspNow : s_downlinkTcp).load();
}

bool NightMareGateway_hasWebDashboard()
{
    return s_web.start != nullptr;
}

bool NightMareGateway_setWebDashboard(bool enabled)
{
    if (!NightMareGateway_hasWebDashboard())
        return false;
    if (s_webWanted.exchange(enabled) != enabled)
        remember(WEB_KEY, enabled);
    NightMareGateway_wake();
    return true;
}

bool NightMareGateway_webDashboardEnabled()
{
    return NightMareGateway_hasWebDashboard() && s_webWanted.load();
}

std::string NightMareGateway_webDashboardUrl()
{
    std::lock_guard<std::mutex> lock(s_webUrlLock);
    return s_webUrl;
}

bool NightMareGateway_enabled()
{
    return s_enabled.load(std::memory_order_acquire);
}

NightMareGatewayState NightMareGateway_state()
{
    return s_gatewayState.load(std::memory_order_acquire);
}

const char *NightMareGateway_stateName(NightMareGatewayState state)
{
    switch (state)
    {
    case NightMareGatewayState::Stopped:
        return "stopped";
    case NightMareGatewayState::WaitForWifiStack:
        return "waiting_for_wifi_stack";
    case NightMareGatewayState::StartEspNow:
        return "starting_esp_now";
    case NightMareGatewayState::Running:
        return "running";
    }
    return "unknown";
}

bool NightMareGateway_init(const NightMareGatewayConfig &config)
{
    if (s_initialized.load(std::memory_order_acquire))
    {
        LOG_ERROR(TAG, "Already initialized");
        return false;
    }
    if (config.espnowBroker && !NM_GATEWAY_ESPNOW)
    {
        LOG_ERROR(TAG, "espnowBroker needs NM_GATEWAY_ESPNOW compiled in");
        return false;
    }
    if (config.mqttClient && !NM_GATEWAY_MQTT)
    {
        LOG_ERROR(TAG, "mqttClient needs NM_GATEWAY_MQTT compiled in");
        return false;
    }
    if (config.tcpServer && !NM_GATEWAY_TCP)
    {
        LOG_ERROR(TAG, "tcpServer needs NM_GATEWAY_TCP compiled in");
        return false;
    }
    // With the library's Wi-Fi compiled in, the gateway follows it unless the
    // application says otherwise.
    bool (*radioReady)() = config.radioReady;
    bool (*ipReadyFn)() = config.ipReady;
#if NM_ENABLE_WIFI_RADIO
    if (radioReady == nullptr)
        radioReady = libraryRadioReady;
#endif
#if NM_ENABLE_WIFI
    if (ipReadyFn == nullptr)
        ipReadyFn = libraryIpReady;
#endif
    if (radioReady == nullptr)
    {
        LOG_ERROR(TAG, "radioReady is required: the gateway waits for the Wi-Fi driver");
        return false;
    }
    const NightMareWebDashboard &web = config.webDashboard;
    const bool anyWeb = web.start != nullptr || web.stop != nullptr || web.url != nullptr;
    if (anyWeb && (web.start == nullptr || web.stop == nullptr || web.url == nullptr || ipReadyFn == nullptr))
    {
        LOG_ERROR(TAG, "webDashboard needs start, stop, url and ipReady");
        return false;
    }
    if (config.mqttClient && (ipReadyFn == nullptr || config.mqttConfig.host == nullptr ||
                              config.mqttConfig.host[0] == '\0'))
    {
        LOG_ERROR(TAG, "mqttClient needs mqttConfig.host and ipReady");
        return false;
    }

#if NM_GATEWAY_TCP
    if (config.tcpServer)
    {
        const bool ownKey = config.tcpConfig.key != nullptr;
        if (ipReadyFn == nullptr ||
            !tcpIngress_configure(ownKey ? config.tcpConfig.key : config.espnowConfig.psk,
                                  ownKey ? config.tcpConfig.keyLength : config.espnowConfig.pskLength,
                                  config.tcpConfig.port))
        {
            LOG_ERROR(TAG, "tcpServer needs ipReady, a port and a %u..%u byte network key",
                      (unsigned)NightMare::EspNowAuth::MinPskLength, (unsigned)NightMare::EspNowAuth::MaxPskLength);
            return false;
        }
    }
    s_tcpEnabled = config.tcpServer;
#endif

    GatewayState::begin();
    GatewayState::setUplink(config.mqttClient, config.mqttConfig.uplink == NightMareGatewayUplink::REMOTE);
    // mqttBroker is not implemented; the flag is ignored.
    s_espnowEnabled = config.espnowBroker;
    s_mqttEnabled = config.mqttClient;
    s_onTick = config.onTick;
    s_onLinkChange = config.onLinkChange;
    s_tickMode = config.tickMode;
    s_radioReady = radioReady;
    s_ipReady = ipReadyFn;
#if NM_GATEWAY_MQTT
    if (s_mqttEnabled)
    {
        s_mqttTls = config.mqttConfig.tls;
        mqtt_configure(config.mqttConfig);
        s_uplink = &mqtt_uplink();
    }
#endif
#if NM_GATEWAY_ESPNOW_UPLINK
    if (config.espnowUplink)
        s_uplink = &espNow_uplink();
#endif
    if (s_espnowEnabled)
    {
        const NightMareEspNowConfig &espnow = config.espnowConfig;
        if (espnow.psk == NULL || espnow.pskLength < NightMare::EspNowAuth::MinPskLength ||
            espnow.pskLength > NightMare::EspNowAuth::MaxPskLength)
        {
            LOG_ERROR(TAG, "ESP-NOW needs a %u..%u byte network key, got %u",
                     (unsigned)NightMare::EspNowAuth::MinPskLength,
                     (unsigned)NightMare::EspNowAuth::MaxPskLength, (unsigned)espnow.pskLength);
            return false;
        }
        memcpy(s_pendingPsk, espnow.psk, espnow.pskLength);
        s_pendingPskLength = espnow.pskLength;
    }

    if (s_inbound == NULL)
        s_inbound = xQueueCreate(INBOUND_QUEUE_DEPTH, sizeof(NightMare::Message *));
    if (s_inbound == NULL)
    {
        LOG_ERROR(TAG, "Failed to allocate inbound queue");
        return false;
    }

    s_web = config.webDashboard;
    // Before NightMare starts, so they are bound and announced with the rest.
    GatewayResources::declare(s_espnowEnabled, config.tcpServer, anyWeb);

    if (s_tickMode == NightMareGatewayTickMode::MANUAL)
    {
        // Resources are bound and announced on the caller: the task that goes
        // on to tick them.
        GatewayNode::begin();
        restoreControls();
        s_initialized.store(true, std::memory_order_release);
        return true;
    }

    s_initialized.store(true, std::memory_order_release);
    if (NightMare::TaskMemory::create(gatewayTask, "GatewayTask", NM_GATEWAY_TASK_STACK, NULL, NM_GATEWAY_TASK_PRIORITY, &s_task) != pdPASS)
    {
        LOG_ERROR(TAG, "Failed to start the gateway task");
        s_task = NULL;
        s_initialized.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

#endif // NM_ENABLE_GATEWAY
