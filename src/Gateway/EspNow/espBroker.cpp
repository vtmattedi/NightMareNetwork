#include <Gateway/NightMareGateway.h>
#if NM_GATEWAY_ESPNOW
#include <Gateway/EspNow/espBroker.h>
#include <Gateway/EspNow/espDeviceManager.h>
#include <Network/EspNow/NightMareEspNow/Auth.h>
#include <Network/EspNow/NightMareEspNow/Radio.h>
#include <Network/EspNow/NightMareEspNow/Seal.h>
#if NM_GATEWAY_TCP
#include <Gateway/Tcp/tcpIngress.h>
#endif
#include <Gateway/EspNow/Reassembly.h>
#include <Gateway/Broker/Topic.h>
#include <Gateway/GatewayStats.h>
#include <Gateway/HardwareTrace.h>
#include <Gateway/GatewayState.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include <Core/Logs.h>
#include <Core/TopicFilter.h>
#include <Core/TopicNamespace.h>
#include <Core/DeviceIdentity.h>
#include <string.h>
#include <string>
#include <algorithm>
#include <atomic>
#include <utility>
#include <vector>

static const char *TAG = "espBroker";

// A device (re)connecting sends every subscription plus its last will
// back-to-back, and each SUBSCRIBE costs an ACK and a retained replay to
// handle, so the queue has to absorb a whole burst. Several devices doing that
// at once, each followed by a 20+ fragment hardware manifest, is what sets the
// size (NM_GATEWAY_ESPNOW_RX_QUEUE), not one device.
#define SEND_TIMEOUT_MS 50
#define BEACON_INTERVAL_MS 5000
// Told to every client in CONNACK. A session silent for SESSION_TIMEOUT_MS is
// gone: its last will fires and its cid is released.
#define HEARTBEAT_MS 15000
#define SESSION_TIMEOUT_MS (4 * HEARTBEAT_MS)
// How long a closing link keeps listening, to answer BUSY.
#define ESPNOW_GOODBYE_LINGER_MS 300
// A goodbye that the radio did not get acknowledged is sent again.
#define GOODBYE_SENDS 3
// What a device is told to wait when the session table is full.
#define FULL_RETRY_AFTER_S 30

using NightMare::SessionState;
using NightMare::Device;
using NightMare::ErrorCode;
using NightMare::Frame;
using NightMare::FrameCheck;
using NightMare::FrameType;
namespace Auth = NightMare::EspNowAuth;
namespace Radio = NightMare::EspNowRadio;
namespace Seal = NightMare::EspNowSeal;

static const uint8_t BROADCAST_MAC[MacAddress::Length] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
// Copied in by espBroker_init(); the caller's buffer may go away after that.
static uint8_t s_psk[Auth::MaxPskLength];
static size_t s_pskLength = 0;
// The gateway's namespace, copied at init (empty = legacy, NM protocol 0). A
// change needs a reboot, as everywhere else.
static char s_nsId[Auth::MaxNamespaceLength + 1]; // NUL-terminated for logging
static size_t s_nsIdLength = 0;
static uint32_t s_nsTag = 0;

struct RxPacket
{
    uint8_t mac[MacAddress::Length];
    int8_t rssi;
    uint8_t length;
    // V1 only: a packet over 250 bytes is dropped in the receive callback.
    uint8_t data[NightMare::MaxPacketSizeV1];
};

static QueueHandle_t s_rxQueue = NULL;
// The queue's control block has to be in internal RAM; its slots may be in PSRAM.
static StaticQueue_t s_rxQueueControl;
static uint32_t s_rxQueueDepth = 0;
static std::atomic<uint32_t> s_rxQueuePeak{0}; // deepest it has been since the last report
static SemaphoreHandle_t s_sendDone = NULL;
static espDeviceManager s_devices(SESSION_TIMEOUT_MS);
static ReassemblyTable s_reassembly;
static uint16_t s_nextMessageId = 1;
static std::atomic<uint64_t> s_lastBeaconMs{0};
static std::atomic<bool> s_beaconActive{false};
static std::atomic<uint8_t> s_deviceCount{0};
static std::atomic<uint8_t> s_subscriberCount{0};
static MacAddress s_ownMac;
// Counted where they happen, reported once per beacon interval: logging each
// one is itself a flood when an old-protocol or rogue sender is chattering.
static std::atomic<uint32_t> s_rxDropped{0};
static uint32_t s_invalidFrames = 0;
static uint32_t s_ignoredFrames = 0;

// What the web server may read: the device table belongs to the gateway task,
// so it publishes a copy under this lock instead of letting others walk it.
static SemaphoreHandle_t s_snapshotLock = NULL;
static std::vector<EspBrokerDeviceInfo> s_snapshot;
static uint64_t s_snapshotAtMs = 0;
#define SNAPSHOT_INTERVAL_MS 500
// A session that has missed two heartbeats is on its way to being timed out.
#define DISCONNECT_CANDIDATE_MS (2 * HEARTBEAT_MS)

static uint64_t nowMs(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static uint16_t newMessageId(void)
{
    const uint16_t id = s_nextMessageId++;
    if (s_nextMessageId == 0)
        s_nextMessageId = 1;
    return id;
}

// --- Peers -------------------------------------------------------------------

static esp_now_peer_info_t peerInfo(const MacAddress &mac)
{
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, mac.bytes, sizeof(peer.peer_addr));
    peer.channel = 0; // follow whatever channel the station is on
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    return peer;
}

// ESP-NOW needs a peer entry to send to an address, and has 20 of them. Sealed
// sessions and handshakes take one only when they are sent something; the least
// recently used of these gives way when the table is full. Peers the radio
// encrypts (older firmware) and the broadcast one are not in this list and stay.
static std::vector<MacAddress> s_passingPeers; // least recently used first

static void forgetPassing(const MacAddress &mac)
{
    s_passingPeers.erase(std::remove(s_passingPeers.begin(), s_passingPeers.end(), mac), s_passingPeers.end());
}

static bool peerAdd(const MacAddress &mac)
{
    esp_now_peer_info_t peer = peerInfo(mac);
    // A peer left over from an earlier session is turned back to plaintext.
    // Asking first avoids esp_now_add_peer() logging "Peer exists" every time.
    esp_err_t err = ESP_OK;
    if (esp_now_is_peer_exist(mac.bytes))
        err = esp_now_mod_peer(&peer);
    else
        while ((err = esp_now_add_peer(&peer)) == ESP_ERR_ESPNOW_FULL && !s_passingPeers.empty())
        {
            esp_now_del_peer(s_passingPeers.front().bytes);
            s_passingPeers.erase(s_passingPeers.begin());
        }
    forgetPassing(mac);
    if (err != ESP_OK)
    {
        LOG_ERROR(TAG, "Peer %s: %s", mac.toString().c_str(), esp_err_to_name(err));
        return false;
    }
    s_passingPeers.push_back(mac);
    return true;
}

// Before every unicast.
static bool peerReady(const MacAddress &mac)
{
    if (!esp_now_is_peer_exist(mac.bytes))
        return peerAdd(mac);
    const auto known = std::find(s_passingPeers.begin(), s_passingPeers.end(), mac);
    if (known != s_passingPeers.end())
        std::rotate(known, known + 1, s_passingPeers.end());
    return true;
}

static bool peerSecure(const MacAddress &mac, const uint8_t *lmk)
{
    esp_now_peer_info_t peer = peerInfo(mac);
    peer.encrypt = true;
    memcpy(peer.lmk, lmk, ESP_NOW_KEY_LEN);
    const esp_err_t err = esp_now_mod_peer(&peer);
    Auth::wipe(peer.lmk, sizeof(peer.lmk));
    if (err != ESP_OK)
        LOG_ERROR(TAG, "Encrypting peer %s: %s", mac.toString().c_str(), esp_err_to_name(err));
    else
        forgetPassing(mac); // it holds a key now: it stays
    return err == ESP_OK;
}

static void peerRemove(const MacAddress &mac)
{
    forgetPassing(mac);
    esp_now_del_peer(mac.bytes);
}

// --- Sending -----------------------------------------------------------------

// The radio's verdict on the frame in flight, stamped as the callback fires so
// sendRawFrame() can time the link-layer ACK without counting task wake-up.
static std::atomic<uint64_t> s_sendDoneUs{0};
static std::atomic<bool> s_sendOk{false};

static void send_cb(const esp_now_send_info_t *info, esp_now_send_status_t status)
{
    (void)info;
    s_sendOk.store(status == ESP_NOW_SEND_SUCCESS, std::memory_order_relaxed);
    s_sendDoneUs.store((uint64_t)esp_timer_get_time(), std::memory_order_relaxed);
    if (status != ESP_NOW_SEND_SUCCESS)
        gwCount(g_gatewayStats.espnowTxFailed);
    xSemaphoreGive(s_sendDone);
}

// Slots in PSRAM when there is some (a few hundred cost nothing there), else a
// small one in internal RAM: the old fixed 32 slots lost frames in a burst.
static QueueHandle_t createRxQueue()
{
    const size_t slot = sizeof(RxPacket);
    const size_t bytes = (size_t)NM_GATEWAY_ESPNOW_RX_QUEUE * slot;
    uint8_t *storage = static_cast<uint8_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (storage != NULL)
    {
        QueueHandle_t queue = xQueueCreateStatic(NM_GATEWAY_ESPNOW_RX_QUEUE, slot, storage, &s_rxQueueControl);
        if (queue != NULL)
        {
            s_rxQueueDepth = NM_GATEWAY_ESPNOW_RX_QUEUE;
            LOG(TAG, "RX queue: %u slots in PSRAM (%u KB)", (unsigned)s_rxQueueDepth, (unsigned)(bytes / 1024));
            return queue;
        }
        heap_caps_free(storage);
    }
    s_rxQueueDepth = NM_GATEWAY_ESPNOW_RX_QUEUE_INTERNAL;
    LOG(TAG, "RX queue: %u slots in internal RAM", (unsigned)s_rxQueueDepth);
    return xQueueCreate(s_rxQueueDepth, slot);
}

static void recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (info == NULL || data == NULL || len <= 0 || len > (int)NightMare::MaxPacketSizeV1)
        return;

    gwCount(g_gatewayStats.espnowRxPackets);
    gwCount(g_gatewayStats.espnowRxBytes, (uint32_t)len);

    RxPacket packet;
    memcpy(packet.mac, info->src_addr, sizeof(packet.mac));
    packet.rssi = info->rx_ctrl != NULL ? (int8_t)info->rx_ctrl->rssi : 0;
    packet.length = (uint8_t)len;
    memcpy(packet.data, data, len);

    if (xQueueSend(s_rxQueue, &packet, 0) != pdTRUE)
    {
        s_rxDropped.fetch_add(1, std::memory_order_relaxed);
        gwCount(g_gatewayStats.espnowRxDropped);
        return;
    }
    const uint32_t waiting = (uint32_t)uxQueueMessagesWaiting(s_rxQueue);
    uint32_t peak = s_rxQueuePeak.load(std::memory_order_relaxed);
    while (waiting > peak && !s_rxQueuePeak.compare_exchange_weak(peak, waiting, std::memory_order_relaxed))
    {
    }
    // Drain now rather than at the next timed tick.
    NightMareGateway_wake();
}

// Every esp_now_send() in this file funnels through here: ESP-NOW only accepts
// one transmission in flight at a time, so every caller has to wait for the
// radio. What belongs to a sealed session is sealed here; for older firmware the
// radio encrypts it, because of its peer.
static bool sendRawFrame(const uint8_t *mac, const Frame &plain)
{
    if (plain.header.length > NightMare::MaxFrameDataSize)
        return false;
    Frame frame = plain;
    const bool unicast = memcmp(mac, BROADCAST_MAC, MacAddress::Length) != 0;
    if (unicast)
    {
        Device *device = s_devices.sessionByLink(MacAddress(mac));
        if (device != NULL && device->sealed() && frame.header.cid == device->cid() &&
            !device->sealer().seal(frame))
            return false;
        if (!peerReady(MacAddress(mac)))
            return false;
    }

    // One frame in flight on the radio, whether the gateway or the client side
    // sends it, so the completion below is ours.
    Radio::SendScope scope(Radio::Role::Gateway);

    // Clear any stale completion left behind by a previous timeout.
    xSemaphoreTake(s_sendDone, 0);

    const uint64_t startUs = (uint64_t)esp_timer_get_time();
    const esp_err_t err = esp_now_send(mac, (const uint8_t *)&frame, NightMare::frameSize(frame));
    if (err != ESP_OK)
    {
        LOG_WARNING(TAG, "Send %s failed: %s", NightMare::frameTypeName(frame.header.type), esp_err_to_name(err));
        gwCount(g_gatewayStats.espnowTxFailed);
        return false;
    }
    gwCount(g_gatewayStats.espnowTxPackets);
    gwCount(g_gatewayStats.espnowTxBytes, (uint32_t)NightMare::frameSize(frame));

    const bool done = xSemaphoreTake(s_sendDone, pdMS_TO_TICKS(SEND_TIMEOUT_MS)) == pdTRUE;

    // A unicast that was ACKed doubles as a ping: how long the round trip took.
    if (done && s_sendOk.load(std::memory_order_relaxed) && unicast)
    {
        Device *device = s_devices.sessionByLink(MacAddress(mac));
        const uint64_t doneUs = s_sendDoneUs.load(std::memory_order_relaxed);
        if (device != NULL && doneUs >= startUs)
            device->noteRtt((float)(doneUs - startUs) / 1000.0f);
    }
    return done;
}

static bool sendTo(const MacAddress &mac, FrameType type, uint16_t messageId, uint16_t cid,
                   const void *data = nullptr, size_t length = 0)
{
    Frame frame{};
    return NightMare::makeFrame(frame, type, messageId, cid, data, length) && sendRawFrame(mac.bytes, frame);
}

static bool sendError(const MacAddress &mac, uint16_t cid, uint16_t messageId, ErrorCode code)
{
    const uint8_t payload = (uint8_t)code;
    return sendTo(mac, FrameType::ERROR, messageId, cid, &payload, sizeof(payload));
}

// "I hear you but cannot serve you now", to a sender that has no session. The
// peer only exists long enough to send it.
static void sendBusy(const MacAddress &mac, uint16_t messageId, NightMare::LinkReason reason, uint16_t retryAfterS)
{
    const bool known = s_devices.sessionByLink(mac) != NULL || s_devices.pendingFor(mac) != NULL;
    if (!known && !peerAdd(mac))
        return;
    const NightMare::BusyPayload busy{(uint8_t)reason, retryAfterS};
    sendTo(mac, FrameType::BUSY, messageId, 0, &busy, sizeof(busy));
    if (!known)
        peerRemove(mac);
}

bool espBroker_sendFrame(const Device *device, const Frame &frame)
{
    if (device == NULL || !device->isConnected())
        return false;
    return sendRawFrame(device->linkMac().bytes, frame);
}

static void sendBeacon()
{
    const Frame frame = NightMare::beaconFrame(GatewayState::id().c_str());
    sendRawFrame(BROADCAST_MAC, frame);
}

bool espBroker_sendMessage(const Device *device, const NightMare::Message &message)
{
    if (device == NULL || !device->isConnected())
        return false;

    const std::vector<uint8_t> raw = message.toRawData(!device->sealed());
    if (raw.empty())
        return false;

    const size_t dataSize = device->sealed() ? Seal::MaxData : NightMare::MaxFrameDataSize;
    const size_t totalFrames = (raw.size() + dataSize - 1) / dataSize;
    if (totalFrames == 0 || totalFrames > UINT8_MAX) // the header's fragment fields
        return false;

    const bool trace = isHardwareTopic(message.topic);
    const uint16_t messageId = newMessageId();
    for (size_t i = 0; i < totalFrames; i++)
    {
        const size_t offset = i * dataSize;
        const size_t chunk = std::min(dataSize, raw.size() - offset);

        Frame frame{};
        if (!NightMare::makeFrame(frame, FrameType::MESSAGE, messageId, device->cid(), raw.data() + offset, chunk,
                                  (uint8_t)i, (uint8_t)totalFrames) ||
            !espBroker_sendFrame(device, frame))
        {
            if (trace)
                HW_TRACE("tx espnow to %s: '%s' %u B FAILED at frame %u/%u", device->clientMac().toString().c_str(),
                         message.topic.c_str(), (unsigned)message.payload.size(), (unsigned)(i + 1),
                         (unsigned)totalFrames);
            return false;
        }
    }
    gwCount(g_gatewayStats.msgsToLocal);
    if (trace)
        HW_TRACE("tx espnow to %s: '%s' %u B retained=%d in %u frame(s) ok", device->clientMac().toString().c_str(),
                 message.topic.c_str(), (unsigned)message.payload.size(), (int)message.persistent,
                 (unsigned)totalFrames);
    return true;
}

bool espBroker_broadcastMessage(const NightMare::Message &message, const Device *except)
{
    bool sentAny = false;
    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        Device *device = s_devices.deviceAt(i);
        if (device == NULL || device == except || !device->isConnected())
            continue;
        if (!device->isSubscribedTo(message.topic))
            continue;
        if (espBroker_sendMessage(device, message))
            sentAny = true;
    }
    return sentAny;
}

// --- Handshake ---------------------------------------------------------------

static std::atomic<bool> s_acceptRadioEncryption{true};

void espBroker_acceptRadioEncryption(bool accept)
{
    s_acceptRadioEncryption.store(accept, std::memory_order_relaxed);
}

// Clients of this gateway on its other links: all of them share one limit.
static size_t clientsElsewhere()
{
#if NM_GATEWAY_TCP
    return tcpIngress_sessionCount();
#else
    return 0;
#endif
}

static Auth::HandshakeContext handshakeContext(const espDeviceManager::PendingHandshake &pending)
{
    Auth::HandshakeContext context{};
    Auth::setNamespace(context, s_nsId, s_nsIdLength);
    memcpy(context.clientMac, pending.clientMac.bytes, Auth::MacSize);
    memcpy(context.gatewayMac, s_ownMac.bytes, Auth::MacSize);
    context.clientNonce = pending.clientNonce;
    context.gatewayNonce = pending.gatewayNonce;
    return context;
}

// False for a CONNECT that gets no answer at all: another namespace's, or one
// claiming a clientMac it was not sent from.
static bool acceptConnect(const MacAddress &mac, const Frame &frame, MacAddress &clientMac, uint64_t &clientNonce,
                          uint16_t &capabilities)
{
    // validateFrame() already sized the payload for the active protocol.
    clientMac = mac; // protocol 0: the sender is the client
    if (s_nsIdLength > 0)
    {
        NightMare::ConnectPayloadV1 connect;
        memcpy(&connect, frame.data, sizeof(connect));
        // Another namespace's CONNECT (a neighbour's board, or noise): no
        // handshake, no CHALLENGE, no ERROR. The tag is a hint, not security.
        if (connect.nsTag != s_nsTag)
        {
            s_ignoredFrames++;
            gwCount(g_gatewayStats.ignoredFrames);
            return false;
        }
        // Relay support will relax this explicitly. Until then the proof and
        // LMK may only bind the address the radio says sent the frame, so a
        // claimed clientMac is never trusted. Dropped without a reply: an
        // answer would need a peer for an address we have not vetted.
        if (memcmp(connect.clientMac, mac.bytes, MacAddress::Length) != 0)
        {
            LOG_WARNING(TAG, "CONNECT from %s claims another clientMac, ignored", mac.toString().c_str());
            s_ignoredFrames++;
            gwCount(g_gatewayStats.ignoredFrames);
            return false;
        }
        clientNonce = connect.clientNonce;
        capabilities = connect.capabilities;
        clientMac = MacAddress(connect.clientMac);
    }
    else
    {
        // Older firmware leaves its id out.
        NightMare::ConnectPayloadV0Id connect{};
        const bool withId = frame.header.length == sizeof(connect);
        memcpy(&connect, frame.data, frame.header.length);
        if (withId && memcmp(connect.clientMac, mac.bytes, MacAddress::Length) != 0)
            return false;
        clientNonce = connect.clientNonce;
        capabilities = connect.capabilities;
    }
    return true;
}

static void handleConnect(const MacAddress &mac, const Frame &frame)
{
    MacAddress clientMac;
    uint64_t clientNonce = 0;
    uint16_t capabilities = 0;
    if (!acceptConnect(mac, frame, clientMac, clientNonce, capabilities))
        return;
    const bool sealed = (capabilities & NightMare::CAPABILITY_SEALED) != 0;
    if (!sealed && !s_acceptRadioEncryption.load(std::memory_order_relaxed))
    {
        LOG_WARNING(TAG, "%s uses the old encryption, which this gateway is set to refuse: update its firmware",
                    mac.toString().c_str());
        sendBusy(mac, frame.header.messageId, NightMare::LinkReason::UNSPECIFIED, FULL_RETRY_AFTER_S);
        return;
    }
    if (s_devices.full(clientMac, sealed, clientsElsewhere()))
    {
        LOG_WARNING(TAG, "Session table full, telling %s we are busy", mac.toString().c_str());
        sendBusy(mac, frame.header.messageId, NightMare::LinkReason::SESSIONS_FULL, FULL_RETRY_AFTER_S);
        return;
    }

    const uint64_t gatewayNonce = Auth::freshNonce();
    espDeviceManager::PendingHandshake *pending =
        s_devices.beginHandshake(mac, clientMac, clientNonce, capabilities, gatewayNonce, nowMs());
    if (pending == NULL)
        return;

    // The messageId echo is how the client pairs this with its CONNECT.
    // Older firmware takes the nonce alone.
    NightMare::ChallengePayload challenge{gatewayNonce, {}};
    memcpy(challenge.gatewayMac, s_ownMac.bytes, MacAddress::Length);
    if (!sendTo(mac, FrameType::CHALLENGE, frame.header.messageId, 0, &challenge,
                sealed ? sizeof(challenge) : NightMare::OldChallengeSize))
    {
        s_devices.abandonHandshake(mac);
        return;
    }
}

static void handleAuth(const MacAddress &mac, const Frame &frame)
{
    espDeviceManager::PendingHandshake *pending = s_devices.pendingFor(mac);
    if (pending == NULL)
        return;

    NightMare::AuthPayload auth;
    memcpy(&auth, frame.data, sizeof(auth));
    Auth::HandshakeContext context = handshakeContext(*pending);

    uint8_t expected[Auth::ProofSize];
    const bool proofOk = Auth::authProof(s_psk, s_pskLength, context, expected) &&
                         Auth::constantTimeEqual(expected, auth.proof, Auth::ProofSize);
    Auth::wipe(expected, sizeof(expected));
    if (!proofOk)
    {
        LOG(TAG, "client auth failed: %s (wrong network key?)", mac.toString().c_str());
        sendError(mac, 0, frame.header.messageId, ErrorCode::AUTH_FAILED);
        s_devices.abandonHandshake(mac);
        Auth::wipe(&context, sizeof(context));
        return;
    }

    const bool sealed = (pending->capabilities & NightMare::CAPABILITY_SEALED) != 0;
    uint8_t lmk[Auth::LmkSize];
    uint8_t up[Seal::KeySize];
    uint8_t down[Seal::KeySize];
    uint8_t byeKey[Auth::GoodbyeKeySize];
    const bool keysOk = Auth::sessionLmk(s_psk, s_pskLength, context, lmk) &&
                        Seal::deriveKeys(s_psk, s_pskLength, context, up, down) &&
                        Auth::goodbyeKey(s_psk, s_pskLength, context, byeKey);
    Auth::wipe(&context, sizeof(context));
    // The last free session may have gone to someone else since the CONNECT.
    if (keysOk && s_devices.full(pending->clientMac, sealed, clientsElsewhere()))
        sendBusy(mac, frame.header.messageId, NightMare::LinkReason::SESSIONS_FULL, FULL_RETRY_AFTER_S);
    Device *device = keysOk ? s_devices.completeHandshake(mac, nowMs(), sealed, clientsElsewhere()) : NULL;
    if (device != NULL && sealed)
        device->setSealKeys(down, up, NightMare::MaxTopicFilterLength -
                                          NightMare::TopicNamespace::prefixLength(NightMare::TopicRoot(),
                                                                                  NightMare::Namespace()));
    Auth::wipe(up, sizeof(up));
    Auth::wipe(down, sizeof(down));
    if (device == NULL)
    {
        Auth::wipe(lmk, sizeof(lmk));
        Auth::wipe(byeKey, sizeof(byeKey));
        s_devices.abandonHandshake(mac);
        return;
    }
    device->setGoodbyeKey(byeKey);
    Auth::wipe(byeKey, sizeof(byeKey));

    // Sealed: CONNACK is the first frame under the new keys, and the session is
    // in use from here, as on every link. Older firmware: CONNACK is the last
    // plaintext frame, so it goes out before the peer is encrypted, and the
    // client's encrypted PING that follows finishes the session.
    const NightMare::ConnAckPayload ack{sealed ? (uint16_t)NightMare::CAPABILITY_SEALED : (uint16_t)0, HEARTBEAT_MS};
    const bool sent = sendTo(mac, FrameType::CONNACK, frame.header.messageId, device->cid(), &ack, sizeof(ack));
    if (sent && sealed)
    {
        device->setState(SessionState::CONNECTED);
        LOG(TAG, "client connected: %s cid=%u", device->label().c_str(), (unsigned)device->cid());
    }
    else if (sent)
        s_devices.secureSession(*device, lmk);
    Auth::wipe(lmk, sizeof(lmk));
    if (!sent)
        s_devices.endSession(device->clientMac());
}

// --- Session traffic ---------------------------------------------------------

static void handleMessageFrame(Device *device, const Frame &frame)
{
    std::vector<uint8_t> whole;
    switch (s_reassembly.feed(device->clientMac(), frame.header, frame.data, nowMs(), whole))
    {
    case ReassemblyTable::Result::COMPLETE:
    {
        NightMare::Message message = NightMare::Message::fromRawData(std::move(whole), !device->sealed());
        if (!message.topic.empty() && message.topic.size() <= device->maxTopic())
            espBroker_onMessage(device, std::move(message));
        break;
    }
    case ReassemblyTable::Result::DROPPED:
        LOG_WARNING(TAG, "Session %u: fragment %u/%u of message %u dropped", device->cid(),
                 frame.header.frameIndex + 1, frame.header.totalFrames, frame.header.messageId);
        break;
    case ReassemblyTable::Result::INCOMPLETE:
        break;
    }
}

static void reply(const Device *device, FrameType type, uint16_t messageId)
{
    sendTo(device->linkMac(), type, messageId, device->cid());
}

// Only reached through admit(): right MAC, right cid, and CONNECTED -- or
// SECURING for the PING that completes it.
static void handleSessionFrame(Device *device, const Frame &frame)
{
    switch ((FrameType)frame.header.type)
    {
    case FrameType::PING:
        if (device->state() == SessionState::SECURING)
        {
            // It arrived under the session key: both ends hold the same one.
            device->setState(SessionState::CONNECTED);
            LOG(TAG, "client connected: %s cid=%u", device->label().c_str(), (unsigned)device->cid());
        }
        reply(device, FrameType::PONG, frame.header.messageId);
        break;

    case FrameType::DISCONNECT:
    {
        // A clean goodbye: no last will, like an MQTT DISCONNECT.
        if (device->state() == SessionState::CONNECTED)
            LOG(TAG, "client disconnected: %s cid=%u (said goodbye)", device->label().c_str(),
                     (unsigned)device->cid());
        const MacAddress clientMac = device->clientMac();
        s_devices.endSession(clientMac);
        s_reassembly.drop(clientMac);
        break;
    }

    case FrameType::SUBSCRIBE:
    {
        const std::string filter(reinterpret_cast<const char *>(frame.data), frame.header.length);
        const bool ok = device->subscribeTo(filter);
        if (ok)
        {
            reply(device, FrameType::ACK, frame.header.messageId);
        }
        else
        {
            const char *reason = filter.empty() ? "empty filter"
                                 : filter.size() > device->maxTopic() ? "filter too long"
                                                                           : "subscription table full";
            LOG_WARNING(TAG,
                     "%s rejected SUBSCRIBE request #%u cid=%u filter='%s' length=%u reason=%s "
                     "subscriptions=%u/%u",
                     device->label().c_str(), (unsigned)frame.header.messageId, (unsigned)device->cid(),
                     filter.c_str(), (unsigned)filter.size(), reason, (unsigned)device->subscriptionCount(),
                     (unsigned)device->subscriptionCapacity());
            sendError(device->linkMac(), device->cid(), frame.header.messageId, ErrorCode::REJECTED);
        }
        if (ok)
            espBroker_onSubscribe(device, filter);
        break;
    }

    case FrameType::UNSUBSCRIBE:
    {
        const std::string filter(reinterpret_cast<const char *>(frame.data), frame.header.length);
        // Removing a filter that is not there is success: the client repeats an UNSUBSCRIBE whose ACK
        // was lost, and the repeat must not look like a refusal.
        device->unsubscribeFrom(filter);
        reply(device, FrameType::ACK, frame.header.messageId);
        break;
    }

    case FrameType::MESSAGE:
        handleMessageFrame(device, frame);
        break;

    case FrameType::LAST_WILL:
    {
        // A topic length of 0 removes the will: the device's presence moved to
        // another connection, so losing this session must not mark it offline.
        if (device->sealed() ? frame.header.length >= 2 && frame.data[1] == 0
                             : frame.header.length >= 1 && (frame.data[0] & 0x3F) == 0)
        {
            device->clearLastWill();
            reply(device, FrameType::ACK, frame.header.messageId);
            break;
        }
        // Same encoding as MESSAGE, just stored rather than routed: it only goes out once this device is
        // presumed gone, see publishLastWill().
        const NightMare::Message will = NightMare::Message::fromRawData(frame.data, frame.header.length, !device->sealed());
        const bool ok = device->setLastWill(will);
        if (!ok)
            LOG_WARNING(TAG, "%s last will on '%s' rejected", device->clientMac().toString().c_str(), will.topic.c_str());
        // A "<name>/status" will names the device before it has published any
        // status itself. A real status message still overrides this later.
        if (ok && device->assumedName().empty() && topicMatchesPattern(will.topic, "+/status"))
            device->setAssumedName(will.topic.substr(0, will.topic.size() - strlen("/status")));
        if (ok)
            reply(device, FrameType::ACK, frame.header.messageId);
        else
            sendError(device->linkMac(), device->cid(), frame.header.messageId, ErrorCode::REJECTED);
        break;
    }

    default:
        // PONG, ACK, ERROR from a client: nothing on the gateway waits for them.
        break;
    }
}

static void handlePacket(const RxPacket &packet)
{
    const MacAddress mac(packet.mac); // linkMac: the radio peer, where replies go
    // The client the frame speaks for. Until relays exist that is the radio
    // sender (CONNECT enforces it); a relay will resolve it differently here.
    const MacAddress clientMac = mac;
    Frame frame{};
    const FrameCheck check = NightMare::decodeFrame(frame, packet.data, packet.length);
    if (check != FrameCheck::OK)
    {
        s_invalidFrames++;
        gwCount(g_gatewayStats.invalidFrames);
        // Only a sender with a live session is worth answering; anyone else
        // could be an old-protocol device, noise, or an unproven handshake.
        // A sealed session never sends one: whatever this was, it is not from it.
        const Device *device = s_devices.sessionFor(clientMac);
        if (device != NULL && !device->sealed() && !device->isSuspended())
        {
            LOG_WARNING(TAG, "Invalid frame from session %u: %s", device->cid(), NightMare::frameCheckName(check));
            const bool version = check == FrameCheck::UNSUPPORTED_FRAMING || check == FrameCheck::UNSUPPORTED_PROTOCOL ||
                                 check == FrameCheck::UNSUPPORTED_TYPE; // FORWARD: relaying is not built
            sendError(mac, device->cid(), 0, version ? ErrorCode::UNSUPPORTED_VERSION : ErrorCode::INVALID_FRAME);
        }
        return;
    }

    // A sealed session speaks only sealed, and nobody else does. What fails here is
    // forged, repeated or from an earlier session, and leaves no trace.
    Device *owner = s_devices.sessionFor(clientMac);
    const bool ownerSealed = owner != NULL && owner->sealed();
    if (NightMare::isSealed(frame.header)
            ? !ownerSealed || frame.header.cid != owner->cid() || !owner->opener().open(frame) ||
                  NightMare::validateFrame((const uint8_t *)&frame, NightMare::frameSize(frame)) != FrameCheck::OK
            : ownerSealed && frame.header.cid != 0)
    {
        s_ignoredFrames++;
        gwCount(g_gatewayStats.ignoredFrames);
        return;
    }

    const espDeviceManager::Admission admission = s_devices.admit(mac, clientMac, frame.header);
    switch (admission.verdict)
    {
    case espDeviceManager::Verdict::HANDSHAKE:
        if ((FrameType)frame.header.type == FrameType::CONNECT)
            handleConnect(mac, frame);
        else
            handleAuth(mac, frame);
        break;

    case espDeviceManager::Verdict::SESSION:
        admission.device->markSeen(packet.rssi, nowMs());
        handleSessionFrame(admission.device, frame);
        break;

    case espDeviceManager::Verdict::INVALID_SESSION:
        // This MAC holds a session here, but under another cid: the client is
        // out of step and must start a new handshake. cid 0 -- it has no valid
        // one. (A MAC with no session at all, e.g. after this gateway rebooted,
        // is IGNOREd instead: no peer is added just to answer it.)
        LOG_WARNING(TAG, "%s from %s with stale cid %u (session is %u)", NightMare::frameTypeName(frame.header.type),
                 mac.toString().c_str(), frame.header.cid, admission.device->cid());
        sendError(mac, 0, frame.header.messageId, ErrorCode::INVALID_SESSION);
        break;

    case espDeviceManager::Verdict::NOT_CONNECTED:
        sendError(mac, admission.device->cid(), frame.header.messageId, ErrorCode::NOT_CONNECTED);
        break;

    case espDeviceManager::Verdict::IGNORE:
        s_ignoredFrames++;
        gwCount(g_gatewayStats.ignoredFrames);
        break;
    }
}

bool espBroker_init(const uint8_t *psk, size_t pskLength)
{
    if (psk == NULL || pskLength < Auth::MinPskLength || pskLength > Auth::MaxPskLength)
    {
        LOG_ERROR(TAG, "ESP-NOW network key must be %u..%u bytes, got %u",
                 (unsigned)Auth::MinPskLength, (unsigned)Auth::MaxPskLength, (unsigned)pskLength);
        return false;
    }
    memmove(s_psk, psk, pskLength); // psk may be s_psk itself, from espBroker_resume()
    s_pskLength = pskLength;

    // Version policy: a namespaced gateway speaks NM protocol 1 only, a legacy
    // (empty namespace) one protocol 0 only. Frames of the other are invalid and
    // dropped without a reply, as every frame from an unknown sender is.
    const std::string &ns = NightMare::Namespace();
    if (ns.length() > Auth::MaxNamespaceLength)
    {
        LOG_ERROR(TAG, "Namespace '%s' is longer than %u characters", ns.c_str(),
                 (unsigned)Auth::MaxNamespaceLength);
        return false;
    }
    memset(s_nsId, 0, sizeof(s_nsId));
    memcpy(s_nsId, ns.data(), ns.length());
    s_nsIdLength = ns.length();
    s_nsTag = Auth::namespaceTag(s_nsId, s_nsIdLength);
    NightMare::setActiveProtocolVersion(s_nsIdLength > 0 ? NightMare::NM_PROTOCOL_VERSION_NS
                                                        : NightMare::NM_PROTOCOL_VERSION);

    // Kept across espBroker_shutdown()/resume(), so only made the first time.
    if (s_snapshotLock == NULL)
        s_snapshotLock = xSemaphoreCreateMutex();
    if (s_rxQueue == NULL)
        s_rxQueue = createRxQueue();
    if (s_sendDone == NULL)
        s_sendDone = xSemaphoreCreateBinary();
    if (s_rxQueue == NULL || s_sendDone == NULL || s_snapshotLock == NULL)
    {
        LOG_ERROR(TAG, "Failed to allocate ESP-NOW resources");
        return false;
    }

    espDeviceManager::PeerOps ops;
    ops.add = peerAdd;
    ops.secure = peerSecure;
    ops.remove = peerRemove;
    s_devices.setPeerOps(ops);

    // The namespace's own PMK, not Espressif's default; every node of the
    // namespace derives the same one. The radio layer starts ESP-NOW (power
    // save off, PMK, broadcast peer) unless the client side already did.
    uint8_t pmk[Auth::PmkSize];
    const bool pmkOk = Auth::networkPmk(s_psk, s_pskLength, s_nsId, s_nsIdLength, pmk);
    const bool attached = pmkOk && Radio::attach(Radio::Role::Gateway, pmk, recv_cb, send_cb);
    Auth::wipe(pmk, sizeof(pmk));
    if (!attached)
    {
        LOG_ERROR(TAG, pmkOk ? "ESP-NOW could not start" : "Could not derive the ESP-NOW PMK");
        return false;
    }

    esp_wifi_get_mac(WIFI_IF_STA, s_ownMac.bytes);
    LOG_DEBUG(TAG, "ESP-NOW up on %s (protocol %u, namespace '%s', heartbeat %u ms)", s_ownMac.toString().c_str(),
             (unsigned)NightMare::activeProtocolVersion(), s_nsId, (unsigned)HEARTBEAT_MS);

    // Beaconing starts here and runs unconditionally from espBroker_process()
    // from now on -- not gated on any peer being known or subscribed.
    s_beaconActive.store(true, std::memory_order_release);
    s_lastBeaconMs.store(nowMs(), std::memory_order_release);
    return true;
}

// MQTT LWT semantics: fires once, only once the device is presumed gone --
// never on a clean DISCONNECT or a reconnect.
static void publishLastWill(Device &device)
{
    LOG_DEBUG(TAG, "%s went stale, publishing its last will on '%s'",
             device.clientMac().toString().c_str(), device.lastWillMessage().topic.c_str());
    espBroker_onMessage(&device, device.lastWillMessage());
}

static void refreshSnapshot(void)
{
    const uint64_t now = nowMs();
    if (s_snapshotLock == NULL || now - s_snapshotAtMs < SNAPSHOT_INTERVAL_MS)
        return;

    std::vector<EspBrokerDeviceInfo> fresh;
    fresh.reserve(s_devices.getDeviceCount());
    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        const Device *device = s_devices.deviceAt(i);
        if (device == NULL)
            continue;

        EspBrokerDeviceInfo info;
        info.mac = device->clientMac().toString();
        info.name = device->assumedName();
        info.cid = device->cid();
        info.state = device->state();
        info.suspended = device->isSuspended();
        info.subscriptions = device->subscriptionList();
        info.hasLastWill = device->hasLastWill();
        info.lastWillTopic = device->lastWillMessage().topic;
        info.lastWillPayload = device->lastWillMessage().payload;
        info.lastWillRetained = device->lastWillMessage().persistent;
        info.lastWillPayloadSize = device->lastWillMessage().payload.size();
        info.hasRssi = device->hasRssi();
        info.rssi = device->lastRssi();
        info.avgRssi = device->averageRssi();
        info.rxFrames = device->rxFrames();
        info.hasRtt = device->hasRtt();
        info.rttMs = device->rttMs();
        info.sessionStartMs = device->sessionStartMs();
        info.lastSeenMs = device->lastSeenAtMs();
        const uint64_t silentMs = now > info.lastSeenMs ? now - info.lastSeenMs : 0;
        info.disconnectCandidate = info.suspended || silentMs > DISCONNECT_CANDIDATE_MS;
        fresh.push_back(std::move(info));
    }

    xSemaphoreTake(s_snapshotLock, portMAX_DELAY);
    s_snapshot.swap(fresh);
    s_snapshotAtMs = now;
    xSemaphoreGive(s_snapshotLock);
}

void espBroker_filters(std::vector<std::string> &out)
{
    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        const NightMare::Device *device = s_devices.deviceAt(i);
        if (device == NULL || !device->isConnected())
            continue;
        const std::vector<std::string> filters = device->subscriptionList();
        out.insert(out.end(), filters.begin(), filters.end());
    }
}

void espBroker_process(void)
{
    if (s_rxQueue == NULL)
        return;

    RxPacket packet;
    while (xQueueReceive(s_rxQueue, &packet, 0) == pdTRUE)
        handlePacket(packet);

    const uint32_t dropped = s_rxDropped.exchange(0, std::memory_order_relaxed);
    const uint32_t peak = s_rxQueuePeak.exchange(0, std::memory_order_relaxed);
    if (dropped != 0)
        LOG_WARNING(TAG, "RX queue full (%u slots), dropped %lu packet(s)", (unsigned)s_rxQueueDepth,
                    (unsigned long)dropped);
    else if (peak * 2 > s_rxQueueDepth)
        LOG_WARNING(TAG, "RX queue peaked at %u of %u slots", (unsigned)peak, (unsigned)s_rxQueueDepth);

    s_devices.expire(nowMs(), publishLastWill);
    refreshSnapshot();

    // Lets a device (or a scanner) find this gateway passively.
    const uint64_t now = nowMs();
    if (now - s_lastBeaconMs.load(std::memory_order_relaxed) >= BEACON_INTERVAL_MS)
    {
        sendBeacon();
        s_lastBeaconMs.store(now, std::memory_order_release);
        if (s_invalidFrames != 0 || s_ignoredFrames != 0)
        {
            LOG_WARNING(TAG, "Last %u s: %lu invalid frame(s), %lu from senders without a session",
                     BEACON_INTERVAL_MS / 1000, (unsigned long)s_invalidFrames, (unsigned long)s_ignoredFrames);
            s_invalidFrames = 0;
            s_ignoredFrames = 0;
        }
    }

    // The gateway task owns s_devices. Other tasks consume these snapshots
    // instead of racing vector mutation while serving status requests.
    s_deviceCount.store(s_devices.getDeviceCount(), std::memory_order_release);
    s_subscriberCount.store(s_devices.getSubscriberCount(), std::memory_order_release);
}

uint8_t espBroker_subscriberCount(void)
{
    return s_subscriberCount.load(std::memory_order_acquire);
}

bool espBroker_beaconActive(void)
{
    return s_beaconActive.load(std::memory_order_acquire);
}

uint32_t espBroker_secondsSinceLastBeacon(void)
{
    if (!s_beaconActive.load(std::memory_order_acquire))
        return UINT32_MAX;
    return (uint32_t)((nowMs() - s_lastBeaconMs.load(std::memory_order_acquire)) / 1000);
}

uint8_t espBroker_deviceCount(void)
{
    return s_deviceCount.load(std::memory_order_acquire);
}

void espBroker_publishWills(void)
{
    if (!s_beaconActive.load(std::memory_order_acquire))
        return;
    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        Device *device = s_devices.deviceAt(i);
        if (device == NULL || device->state() != SessionState::CONNECTED || !device->hasLastWill())
            continue;
        const NightMare::Message will = device->lastWillMessage();
        device->clearLastWill(); // published once
        LOG_DEBUG(TAG, "%s is losing this gateway, publishing its last will on '%s'",
                  device->clientMac().toString().c_str(), will.topic.c_str());
        espBroker_onMessage(device, will);
    }
}

static void sendGoodbye(const Device &device, NightMare::LinkReason reason, uint16_t retryAfterS)
{
    NightMare::GoodbyePayload goodbye{(uint8_t)reason, retryAfterS, {}};
    uint8_t tag[Auth::GoodbyeTagSize];
    // A sealed frame proves where it comes from; older firmware needs the tag.
    const size_t size = device.sealed() ? sizeof(NightMare::BusyPayload) : sizeof(goodbye);
    if (!device.hasGoodbyeKey() ||
        !Auth::goodbyeTag(device.goodbyeKey(), device.cid(), goodbye.reason, retryAfterS, tag))
        return;
    memcpy(goodbye.tag, tag, sizeof(tag));
    // One id for every repeat. Encrypted like any session frame.
    const uint16_t messageId = newMessageId();
    for (int attempt = 0; attempt < GOODBYE_SENDS; attempt++)
    {
        if (sendTo(device.linkMac(), FrameType::DISCONNECT, messageId, device.cid(), &goodbye, size) &&
            s_sendOk.load(std::memory_order_relaxed))
            return;
    }
    LOG_WARNING(TAG, "%s did not acknowledge the goodbye", device.label().c_str());
}

// A closing link still hears: whoever asks to connect now is told to look
// elsewhere instead of being left to time out.
static void answerBusyWhileClosing(NightMare::LinkReason reason, uint16_t retryAfterS)
{
    const uint64_t until = nowMs() + ESPNOW_GOODBYE_LINGER_MS;
    RxPacket packet;
    while (nowMs() < until)
    {
        if (xQueueReceive(s_rxQueue, &packet, pdMS_TO_TICKS(20)) != pdTRUE)
            continue;
        Frame frame{};
        if (NightMare::decodeFrame(frame, packet.data, packet.length) != FrameCheck::OK)
            continue;
        const MacAddress mac(packet.mac);
        const FrameType type = (FrameType)frame.header.type;
        MacAddress clientMac;
        uint64_t nonce = 0;
        uint16_t capabilities = 0;
        if ((type == FrameType::CONNECT && acceptConnect(mac, frame, clientMac, nonce, capabilities)) ||
            type == FrameType::AUTH)
            sendBusy(mac, frame.header.messageId, reason, retryAfterS);
    }
}

void espBroker_shutdown(NightMare::LinkReason reason, uint16_t retryAfterS)
{
    if (!s_beaconActive.exchange(false, std::memory_order_acq_rel))
        return; // never came up, or already down

    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        const Device *device = s_devices.deviceAt(i);
        if (device == NULL || device->isSuspended() ||
            (device->state() != SessionState::CONNECTED && device->state() != SessionState::SECURING))
            continue;
        sendGoodbye(*device, reason, retryAfterS);
        LOG(TAG, "client disconnected: %s cid=%u (gateway %s)", device->label().c_str(), (unsigned)device->cid(),
            NightMare::linkReasonName((uint8_t)reason));
    }

    for (uint8_t i = 0; i < s_devices.getDeviceCount(); i++)
    {
        const Device *device = s_devices.deviceAt(i);
        if (device != NULL)
            s_reassembly.drop(device->clientMac());
    }
    s_devices.removeAllPeers();
    s_devices.reset();
    s_passingPeers.clear();
    answerBusyWhileClosing(reason, retryAfterS);

    // Deinit drops every peer when the gateway was the radio's only user. Wi-Fi
    // itself stays as it is: only ESP-NOW is torn down.
    Radio::detach(Radio::Role::Gateway);
    xQueueReset(s_rxQueue);

    s_deviceCount.store(0, std::memory_order_release);
    s_subscriberCount.store(0, std::memory_order_release);
    xSemaphoreTake(s_snapshotLock, portMAX_DELAY);
    s_snapshot.clear();
    xSemaphoreGive(s_snapshotLock);
    LOG_DEBUG(TAG, "ESP-NOW stopped, all sessions dropped");
}

bool espBroker_resume(void)
{
    return espBroker_init(s_psk, s_pskLength);
}

size_t espBroker_snapshotDevices(std::vector<EspBrokerDeviceInfo> &out)
{
    if (s_snapshotLock == NULL)
        return 0;
    xSemaphoreTake(s_snapshotLock, portMAX_DELAY);
    out = s_snapshot;
    xSemaphoreGive(s_snapshotLock);
    return out.size();
}

uint32_t espBroker_heartbeatMs(void)
{
    return HEARTBEAT_MS;
}

uint32_t espBroker_sessionTimeoutMs(void)
{
    return SESSION_TIMEOUT_MS;
}

const Device *espBroker_deviceAt(uint8_t index)
{
    return s_devices.deviceAt(index);
}

bool espBroker_connectedDeviceNamed(const std::string &name)
{
    return s_devices.hasConnectedDeviceNamed(name);
}

#endif // NM_GATEWAY_ESPNOW
