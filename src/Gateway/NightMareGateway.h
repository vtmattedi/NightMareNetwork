#pragma once
// NightMare Gateway: an ESP-NOW broker for NightMare devices, bridged to an
// MQTT broker, that is itself a NightMare device. Compiled in with
// NM_ENABLE_GATEWAY; see NightMare/Features.h for its flags.
//
//   void setup()
//   {
//       NightMareGatewayConfig config;
//       config.espnowConfig.psk = ...;
//       NightMareGateway_init(config);   // instead of startNightMareESP()
//   }
//
//   void loop()
//   {
//       NightMareGateway_tick();         // instead of tickNightMareESP()
//   }
//
// The gateway owns NightMare's lifecycle: whoever ticks it also ticks
// NightMare, which is what keeps Resources, Configs and the device table on
// one task.

#include <NightMare/Features.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <Gateway/Broker/Message.h>
#include <string>

struct NightMareMqttBrokerConfig 
{
    uint8_t maxClients; //not used do not touch
};

struct NightMareEspNowConfig
{
    // The ESP-NOW network key, shared with every device (16..64 bytes).
    // NightMareGateway_init() copies it: the caller's buffer may be wiped
    // or freed once that returns.
    const uint8_t *psk = nullptr;
    size_t pskLength = 0;
};

// The TCP ingress (NM_GATEWAY_TCP, docs/modules/tcp-link.md).
struct NightMareTcpConfig
{
    // The network key TCP nodes hold, 16..64 bytes; copied like the ESP-NOW
    // one. Null: espnowConfig.psk, which is what the protocol expects of one
    // namespace.
    const uint8_t *key = nullptr;
    size_t keyLength = 0;
    uint16_t port = NM_GATEWAY_TCP_PORT;
};

// Which broker the uplink reaches, as NightMare devices read it in the gateway
// announcement (uplinks.remote_mqtt / uplinks.local_mqtt).
enum class NightMareGatewayUplink : uint8_t
{
    REMOTE,
    LOCAL,
};

// A link toward the gateway's children, which can be switched off at runtime.
// The uplink is not one of these: nothing turns it off remotely.
enum class NightMareDownlink : uint8_t
{
    ESPNOW,
    TCP,
};

// The application's local web dashboard, if it has one. The gateway switches it
// (gateway:web_dashboard); a gateway without these hooks declares no switch.
// All three or none. Called from the gateway tick only.
struct NightMareWebDashboard
{
    // Starts serving; false if it could not (tried again a few seconds later).
    // Only called while ipReady() is true.
    bool (*start)() = nullptr;
    void (*stop)() = nullptr;
    // Where it is reached now, e.g. "http://192.168.1.20/"; "" if unknown.
    std::string (*url)() = nullptr;
};

// NightMareGateway_init() copies every string: the caller's may go away.
struct NightMareMqttConfig
{
    NightMareGatewayUplink uplink = NightMareGatewayUplink::LOCAL;
    const char *host = nullptr; // without a scheme: "mqtt.example.com"
    uint16_t port = 1883;
    // TLS also makes the uplink wait for a valid clock: the broker
    // certificate's dates are checked.
    bool tls = false;
    const char *caCertificate = nullptr; // PEM, for tls
    const char *username = nullptr;
    const char *password = nullptr;
};

// Who runs the gateway, like the Scheduler's run mode.
enum class NightMareGatewayTickMode : uint8_t
{
    TASK,   // its own FreeRTOS task, woken by ESP-NOW and MQTT arrivals
    MANUAL, // only NightMareGateway_tick(), from the application's loop
};

// What the gateway is connected to, for a status indicator.
enum class NightMareGatewayLink : uint8_t
{
    NONE,
    LOCAL,   // children (ESP-NOW or TCP) subscribed, no MQTT uplink
    REMOTE,  // MQTT uplink, no children
    BRIDGED, // both
};

struct NightMareGatewayConfig
{
    // Each side also needs its NM_GATEWAY_* flag compiled in.
    bool espnowBroker = NM_GATEWAY_ESPNOW;
    bool mqttClient = NM_GATEWAY_MQTT;
    // Reach the network through a parent gateway over ESP-NOW, with the network
    // key from creds.h (NM_ESPNOW_PSK).
    bool espnowUplink = NM_GATEWAY_ESPNOW_UPLINK;
    bool mqttBroker = true; // not implemented yet do not implent.
    bool tcpServer = NM_GATEWAY_TCP; // needs ipReady: it opens its port once there is an address
    NightMareEspNowConfig espnowConfig;
    NightMareTcpConfig tcpConfig;
    NightMareMqttConfig mqttConfig;
    NightMareWebDashboard webDashboard;
    // Whether the Wi-Fi driver is started (all ESP-NOW needs) and whether the
    // station has an address (needed by mqttClient). With the library's Wi-Fi
    // compiled in (NM_ENABLE_WIFI_RADIO / NM_ENABLE_WIFI) both default to
    // WiFiRadio and WiFiIP; otherwise the application provides them.
    bool (*radioReady)() = nullptr;
    bool (*ipReady)() = nullptr;
    NightMareGatewayTickMode tickMode =
        NM_GATEWAY_OWN_TASK ? NightMareGatewayTickMode::TASK : NightMareGatewayTickMode::MANUAL;
    // Application work that touches NightMare Resources (reading a sensor into
    // a ManagedSensor, ...): run by every gateway tick, on the task that owns
    // them, whether or not the gateway is on.
    void (*onTick)() = nullptr;
    // Called from the gateway tick when the link changes, and once at start.
    void (*onLinkChange)(NightMareGatewayLink link) = nullptr;
};

enum class NightMareGatewayState : uint8_t
{
    Stopped,
    WaitForWifiStack,
    StartEspNow,
    Running,
};

// The application owns the config source (creds.h, provisioning, ...); the
// gateway keeps what it needs from `config` and not the struct itself.
// Bind the application's Resources first: this runs startNightMareESP(), on
// the gateway task in TASK mode or on the caller in MANUAL mode. False when the
// config is unusable (espnowBroker without a valid PSK, mqttClient without a
// host or ipReady, tcpServer without a valid key or ipReady, a webDashboard
// with hooks missing or without ipReady, no radioReady, a side that is not
// compiled in), the task cannot start, or it was already initialized.
bool NightMareGateway_init(const NightMareGatewayConfig &config);

// One pass of the gateway and of NightMare (tickNightMareESP()). MANUAL mode
// only: in TASK mode the gateway's task does this and the call returns at once,
// so a loop can call it either way. Call it often: ESP-NOW and MQTT arrivals
// wait for it, and the beacon and session pruning are timed off it.
void NightMareGateway_tick();

// For the gateway's own drivers: work has arrived. Wakes the gateway task in
// TASK mode; in MANUAL mode the next NightMareGateway_tick() picks it up.
void NightMareGateway_wake();
// Republish the gateway's status and gateway/network documents on the next
// tick (the device stack's "publish status" request lands here: a gateway's
// status is its own presence document).
void NightMareGateway_requestPresence();

// Thread-safe views of the retained-message vault, for the web UI.
size_t NightMareGateway_vaultSnapshot(std::vector<NightMare::RetainedEntry> &out, uint32_t *version = nullptr);
// Changes whenever the vault does; see MessageVault::version().
uint32_t NightMareGateway_vaultVersion();
size_t NightMareGateway_vaultSize();

// "gateway off": says goodbye to every child, then stops the downlinks and the
// uplink. "on" starts them again; devices have to reconnect. It takes the
// uplink down, so the only command that reaches it is on the serial console; it
// is not a Resource and does not survive a reboot. Asynchronous: the gateway
// tick does the work, watch NightMareGateway_state() for Stopped / Running.
void NightMareGateway_enable(bool enabled);
bool NightMareGateway_enabled();

// --- Controls ----------------------------------------------------------------
// What can be switched on a running gateway, also as Resources
// (GatewayResources.h). Each is remembered across reboots and is on until
// someone turns it off. Setters are applied by the next gateway tick; they
// return false for something this gateway does not have. Valid after
// NightMareGateway_init().

// A downlink switched off stops listening: its children are told to go
// (DISCONNECT), their Last Wills are published, and nothing is served on it
// until it is switched on again. The uplink and Wi-Fi are not touched.
bool NightMareGateway_hasDownlink(NightMareDownlink downlink);
bool NightMareGateway_setDownlink(NightMareDownlink downlink, bool enabled);
bool NightMareGateway_downlinkEnabled(NightMareDownlink downlink);

bool NightMareGateway_hasWebDashboard();
bool NightMareGateway_setWebDashboard(bool enabled);
bool NightMareGateway_webDashboardEnabled();
// "" while the dashboard is off or there is no address.
std::string NightMareGateway_webDashboardUrl();

// The third control, the <device>/hardware trace, is in HardwareTrace.h.

NightMareGatewayState NightMareGateway_state();
const char *NightMareGateway_stateName(NightMareGatewayState state);

// Publishes a gateway-originated message to everyone: the MQTT broker (when
// connected) and every connected child (ESP-NOW or TCP) that has at least one
// subscription filter matching the topic. Retains it in the vault if flagged
// persistent. Must be called from the gateway tick (it walks the device
// table). True if it reached at least one side (a local send, or queued for MQTT).
bool publishToAll(const NightMare::Message &message);

// Answers a "<x>/in" request on "<x>/out" -- the same convention a
// NightMareNetwork device's own console uses -- reaching whoever is
// subscribed to the reply topic, locally and/or over MQTT. Exposed for any
// future gateway/... command handler to reuse, not just the debug one.
// By default the answer goes back only to the side `current` came from (an
// ESP-NOW device -> local subscribers; MQTT -> the broker); Both publishes it
// everywhere like publishToAll().
enum class ReplyTarget : uint8_t
{
    Source,
    Both,
};
void replyMessage(const NightMare::Message &current, const NightMare::Message &response,
                  ReplyTarget target = ReplyTarget::Source);

// Same delivery rule as replyMessage, but `response` keeps the topic it already
// has (no "/in" -> "/out" rewrite).
bool respondTo(const NightMare::Message &current, const NightMare::Message &response,
               ReplyTarget target = ReplyTarget::Source);
