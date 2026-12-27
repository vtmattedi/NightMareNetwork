// The real ESP-NOW client (EspNowClient.cpp) against the real gateway broker
// (espBroker.cpp) on a PC, over a fake radio with a clock the test moves. What
// is checked here is how a link ends: the goodbye, BUSY, and who may send them.
// Also sealed sessions, old firmware next to new, and the radio's table of peers.
// The radio's own encryption is not modelled.
//
// Built and run by run.py.

#include <string>
// Included, not linked: the test drives the client task's functions by hand.
#include <Network/EspNow/EspNowClient.cpp>

#include <Gateway/EspNow/espBroker.h>
#include <Gateway/NightMareGateway.h>
#include <Gateway/GatewayState.h>
#include <Gateway/HardwareTrace.h>
#include <Gateway/Uplink/espNowUplink.h>
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace NightMare;
namespace Client = NightMare::EspNowClient;

// --- The fake board ------------------------------------------------------------

static uint64_t s_nowUs = 1000000;
int64_t esp_timer_get_time() { return static_cast<int64_t>(s_nowUs); }
void hostAdvanceMs(uint32_t ms) { s_nowUs += static_cast<uint64_t>(ms) * 1000; }

extern "C" void esp_fill_random(void *buffer, size_t length)
{
    static uint32_t state = 12345;
    for (size_t i = 0; i < length; ++i)
    {
        state = state * 1103515245 + 12345;
        static_cast<uint8_t *>(buffer)[i] = static_cast<uint8_t>(state >> 16);
    }
}

namespace NightMare
{
const std::string &Namespace()
{
    static const std::string ns = "home";
    return ns;
}
const std::string &TopicRoot()
{
    static const std::string root = "nm";
    return root;
}
}

static const uint8_t ClientMac[6] = {0x02, 0, 0, 0, 0, 0x01};
static const uint8_t GatewayMac[6] = {0x02, 0, 0, 0, 0, 0xAA};
static const uint8_t StrangerMac[6] = {0x02, 0, 0, 0, 0, 0xEE};
static const uint8_t *s_nextOwnMac = ClientMac;

esp_err_t esp_wifi_get_mac(wifi_interface_t, uint8_t *mac)
{
    memcpy(mac, s_nextOwnMac, 6);
    return ESP_OK;
}

// --- The fake radio --------------------------------------------------------------

struct Packet
{
    bool fromGateway;
    uint8_t to[6];
    std::vector<uint8_t> bytes;
};

static std::vector<Packet> s_air;     // sent, not yet delivered
static std::vector<Packet> s_history; // everything ever sent
static EspNowRadio::ReceiveCallback s_receive[2];
static EspNowRadio::SendCallback s_sent[2];
static int s_sender = 0;

namespace NightMare::EspNowRadio
{
bool attach(Role role, const uint8_t[16], ReceiveCallback onReceive, SendCallback onSent)
{
    s_receive[static_cast<int>(role)] = onReceive;
    s_sent[static_cast<int>(role)] = onSent;
    return true;
}
bool detach(Role role)
{
    s_receive[static_cast<int>(role)] = nullptr;
    return false;
}
bool attached(Role role) { return s_receive[static_cast<int>(role)] != nullptr; }
void setClientLink(const uint8_t *) {}
SendScope::SendScope(Role role) { s_sender = static_cast<int>(role); }
SendScope::~SendScope() {}
}

// The peer table of one radio: 20 entries, 17 of them encrypted. The client and
// the gateway each have their own; the client's is not modelled.
struct Peer
{
    uint8_t mac[6];
    bool encrypt;
};
static std::vector<Peer> s_peers;
static size_t s_mostPeers = 0;
static bool s_sentWithoutPeer = false;

static Peer *findPeer(const uint8_t *mac)
{
    for (Peer &peer : s_peers)
        if (memcmp(peer.mac, mac, 6) == 0)
            return &peer;
    return nullptr;
}
static bool isGateway(const uint8_t *mac) { return memcmp(mac, GatewayMac, 6) == 0; }
static size_t encryptedPeers()
{
    size_t count = 0;
    for (const Peer &peer : s_peers)
        count += peer.encrypt ? 1 : 0;
    return count;
}
bool esp_now_is_peer_exist(const uint8_t *mac) { return findPeer(mac) != nullptr; }
esp_err_t esp_now_add_peer(const esp_now_peer_info_t *peer)
{
    if (isGateway(peer->peer_addr))
        return ESP_OK;
    if (findPeer(peer->peer_addr) != nullptr)
        return ESP_ERR_ESPNOW_EXIST;
    if (s_peers.size() >= 19) // and the broadcast one
        return ESP_ERR_ESPNOW_FULL;
    Peer entry;
    memcpy(entry.mac, peer->peer_addr, 6);
    entry.encrypt = peer->encrypt;
    s_peers.push_back(entry);
    s_mostPeers = std::max(s_mostPeers, s_peers.size());
    return ESP_OK;
}
esp_err_t esp_now_mod_peer(const esp_now_peer_info_t *peer)
{
    if (isGateway(peer->peer_addr))
        return ESP_OK;
    Peer *entry = findPeer(peer->peer_addr);
    if (entry == nullptr)
        return ESP_ERR_ESPNOW_NOT_FOUND;
    if (peer->encrypt && !entry->encrypt && encryptedPeers() >= 17)
        return ESP_ERR_ESPNOW_FULL;
    entry->encrypt = peer->encrypt;
    return ESP_OK;
}
esp_err_t esp_now_del_peer(const uint8_t *mac)
{
    for (size_t i = 0; i < s_peers.size(); ++i)
        if (memcmp(s_peers[i].mac, mac, 6) == 0)
        {
            s_peers.erase(s_peers.begin() + i);
            return ESP_OK;
        }
    return ESP_ERR_ESPNOW_NOT_FOUND;
}

esp_err_t esp_now_send(const uint8_t *mac, const uint8_t *data, size_t length)
{
    static const uint8_t everyone[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!isGateway(mac) && memcmp(mac, everyone, 6) != 0 && findPeer(mac) == nullptr)
        s_sentWithoutPeer = true;
    Packet packet;
    packet.fromGateway = s_sender == static_cast<int>(EspNowRadio::Role::Gateway);
    memcpy(packet.to, mac, 6);
    packet.bytes.assign(data, data + length);
    s_air.push_back(packet);
    s_history.push_back(packet);
    if (s_sent[s_sender] != nullptr)
        s_sent[s_sender](nullptr, ESP_NOW_SEND_SUCCESS);
    return ESP_OK;
}

static void receive(int role, const uint8_t *from, const uint8_t *data, size_t length)
{
    if (s_receive[role] == nullptr)
        return;
    uint8_t source[6];
    memcpy(source, from, 6);
    wifi_pkt_rx_ctrl_t control = {-40};
    esp_now_recv_info_t info = {source, nullptr, &control};
    s_receive[role](&info, data, static_cast<int>(length));
}

static const uint8_t Broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static void deliverAir()
{
    std::vector<Packet> flying;
    flying.swap(s_air);
    for (const Packet &packet : flying)
    {
        const uint8_t *target = packet.fromGateway ? ClientMac : GatewayMac;
        if (memcmp(packet.to, target, 6) != 0 && memcmp(packet.to, Broadcast, 6) != 0)
            continue;
        receive(packet.fromGateway ? 0 : 1, packet.fromGateway ? GatewayMac : ClientMac, packet.bytes.data(),
                packet.bytes.size());
    }
}

// What the client task does when woken.
static void runClient()
{
    Client::RxFrame rx;
    while (xQueueReceive(Client::controlQueue, &rx, 0) == pdTRUE)
        Client::handleControl(rx);
    Client::runTimers();
    Client::retryControl();
}

// Both boards run for `ms`, 100 ms at a time.
static void run(uint32_t ms)
{
    for (uint32_t passed = 0; passed < ms; passed += 100)
    {
        for (int round = 0; round < 4; ++round)
        {
            deliverAir();
            runClient();
            espNowUplink_process();
            if (espBroker_beaconActive())
                espBroker_process();
        }
        hostAdvanceMs(100);
    }
}

// --- The gateway around the broker -------------------------------------------------

static std::vector<std::string> s_published; // "topic=payload"

void espBroker_onMessage(Device *, Message message)
{
    s_published.push_back(message.topic + "=" + std::string(message.payload.begin(), message.payload.end()));
}
void espBroker_onSubscribe(const Device *, const std::string &) {}
void NightMareGateway_wake() {}
bool NightMareGateway_hardwareTrace() { return false; }
namespace GatewayState
{
const std::string &id()
{
    static const std::string value = "ESP-NM-GATEWAY";
    return value;
}
const std::string &generation()
{
    static const std::string value = "0123456789abcdef";
    return value;
}
std::string statusTopic() { return id() + "/status"; }
std::string offlineWillJson() { return "offline"; }
}

// --- The gateway around the uplink ---------------------------------------------------

static std::vector<std::string> s_delivered; // reached the child from its parent
static bool s_refuseSetup = false;
static bool s_clockValid = true;
namespace NightMare::Time
{
bool valid() { return s_clockValid; }
}

void GatewayUplink_deliver(Message message)
{
    s_delivered.push_back(message.topic + "=" + std::string(message.payload.begin(), message.payload.end()));
}
bool GatewayUplink_prepareSession(bool (*publishNow)(const Message &message))
{
    if (s_refuseSetup)
        return false;
    return publishNow(Message::fromTopicAndPayload(GatewayState::statusTopic(), {'o', 'n'}, true));
}

// --- Checks ------------------------------------------------------------------------

static int s_checks = 0;
static int s_failures = 0;
#define CHECK(condition)                                         \
    do                                                           \
    {                                                            \
        ++s_checks;                                              \
        if (!(condition))                                        \
        {                                                        \
            ++s_failures;                                        \
            printf("FAIL line %d: %s\n", __LINE__, #condition);  \
        }                                                        \
    } while (0)

static const uint8_t Key[] = NM_ESPNOW_PSK;

static void startGateway()
{
    s_nextOwnMac = GatewayMac;
    CHECK(espBroker_init(Key, sizeof(Key) - 1));
}

static void connectClient(uint32_t withinMs = 10000)
{
    run(withinMs);
    CHECK(Client::state() == Client::State::CONNECTED);
}

// The newest frame of a type the gateway has sent.
static const Packet *lastFromGateway(FrameType type)
{
    for (size_t i = s_history.size(); i-- > 0;)
        if (s_history[i].fromGateway && s_history[i].bytes[3] == static_cast<uint8_t>(type))
            return &s_history[i];
    return nullptr;
}

static void injectToClient(const uint8_t *from, const Frame &frame)
{
    receive(0, from, reinterpret_cast<const uint8_t *>(&frame), frameSize(frame));
    runClient();
}

template <typename T>
static Frame build(FrameType type, uint16_t messageId, uint16_t cid, const T &payload)
{
    Frame frame{};
    CHECK(makeFrame(frame, type, messageId, cid, &payload, sizeof(payload)));
    return frame;
}

static Frame buildEmpty(FrameType type, uint16_t messageId, uint16_t cid)
{
    Frame frame{};
    CHECK(makeFrame(frame, type, messageId, cid, nullptr, 0));
    return frame;
}

// --- Tests -------------------------------------------------------------------------

// What a receiver makes of a frame of this type, session id and data length.
static FrameCheck received(uint8_t type, uint16_t cid, size_t length)
{
    Frame frame{};
    const uint8_t data[16] = {};
    CHECK(makeFrame(frame, static_cast<FrameType>(type), 1, cid, data, length));
    return validateFrame(reinterpret_cast<const uint8_t *>(&frame), frameSize(frame));
}

static void testFrames()
{
    const uint8_t busy = static_cast<uint8_t>(FrameType::BUSY);
    const uint8_t bye = static_cast<uint8_t>(FrameType::DISCONNECT);
    CHECK(busy == 15 && sizeof(BusyPayload) == 3 && sizeof(GoodbyePayload) == 11);
    CHECK(received(busy, 0, 3) == FrameCheck::OK);
    CHECK(received(busy, 5, 3) == FrameCheck::BAD_CID); // BUSY has no session
    CHECK(received(busy, 0, 2) == FrameCheck::BAD_PAYLOAD);
    CHECK(received(bye, 5, 0) == FrameCheck::OK);  // the device's
    CHECK(received(bye, 5, 3) == FrameCheck::OK);  // the gateway's
    CHECK(received(bye, 5, 11) == FrameCheck::OK); // the gateway's, to older firmware
    CHECK(received(bye, 5, 4) == FrameCheck::BAD_PAYLOAD);
    CHECK(received(static_cast<uint8_t>(FrameType::CHALLENGE), 0, 14) == FrameCheck::OK);
    CHECK(received(static_cast<uint8_t>(FrameType::CHALLENGE), 0, 8) == FrameCheck::OK);
    CHECK(received(static_cast<uint8_t>(FrameType::CHALLENGE), 0, 9) == FrameCheck::BAD_PAYLOAD);
    CHECK(received(bye, 0, 11) == FrameCheck::BAD_CID);
    // A type from the future is told apart from a broken frame, and dropped.
    CHECK(received(16, 0, 3) == FrameCheck::UNKNOWN_TYPE);
    CHECK(std::string(linkReasonName(1)) != linkReasonName(2));
    CHECK(linkReasonName(200) != nullptr);
}

// The goodbye proof as docs/modules/espnow-protocol.md writes it, computed
// separately (Python, hashlib/hmac) from the same inputs.
static void testGoodbyeVector()
{
    static const uint8_t byeKey[EspNowAuth::GoodbyeKeySize] = {0xc6, 0xed, 0xad, 0xc1, 0x7b, 0x5b, 0x80, 0x98, 0x4a, 0x18, 0x68, 0xf9, 0x25, 0xb8, 0xc2, 0x39};
    static const uint8_t tag[EspNowAuth::GoodbyeTagSize] = {0x80, 0xc4, 0x69, 0xfa, 0x9c, 0x9b, 0xf6, 0xe9};
    EspNowAuth::HandshakeContext context{};
    EspNowAuth::setNamespace(context, "home", 4);
    memcpy(context.clientMac, ClientMac, 6);
    memcpy(context.gatewayMac, GatewayMac, 6);
    context.clientNonce = 0x1122334455667788ull;
    context.gatewayNonce = 0x99AABBCCDDEEFF00ull;
    uint8_t derived[EspNowAuth::GoodbyeKeySize];
    uint8_t made[EspNowAuth::GoodbyeTagSize];
    CHECK(EspNowAuth::goodbyeKey(Key, sizeof(Key) - 1, context, derived));
    CHECK(memcmp(derived, byeKey, sizeof(byeKey)) == 0);
    CHECK(EspNowAuth::goodbyeTag(derived, 0x1234, 2, 3, made));
    CHECK(memcmp(made, tag, sizeof(tag)) == 0);
}

static void testBackoff()
{
    GatewayBackoff backoff;
    const uint8_t a[6] = {1}, b[6] = {2};
    backoff.block(a, 0, 10, GatewayBackoff::MaxBusyS);
    CHECK(backoff.blocked(a, 9999999));
    CHECK(!backoff.blocked(a, 10000000));
    CHECK(!backoff.blocked(b, 0));
    backoff.block(b, 0, 65535, GatewayBackoff::MaxBusyS); // capped
    CHECK(backoff.blocked(b, 29999999));
    CHECK(!backoff.blocked(b, 30000000));
    backoff.block(a, 0, 0, GatewayBackoff::MaxBusyS); // at least a second
    backoff.clear();
    CHECK(!backoff.blocked(a, 0));
    // A flood of addresses cannot grow it.
    for (int i = 0; i < 100; ++i)
    {
        const uint8_t mac[6] = {9, static_cast<uint8_t>(i)};
        backoff.block(mac, 0, 5, GatewayBackoff::MaxBusyS);
        CHECK(backoff.blocked(mac, 0));
    }
}

static void testGoodbye()
{
    connectClient();
    const uint16_t session = Client::sessionId();
    const char will[] = "offline";
    CHECK(Client::setLastWill("node/status", reinterpret_cast<const uint8_t *>(will), strlen(will), true));
    run(1000);

    // Nobody can end the session without the session's proof.
    injectToClient(GatewayMac, buildEmpty(FrameType::DISCONNECT, 7, session));
    GoodbyePayload forged{static_cast<uint8_t>(LinkReason::DOWNLINK_OFF), 60, {1, 2, 3, 4, 5, 6, 7, 8}};
    injectToClient(GatewayMac, build(FrameType::DISCONNECT, 8, session, forged));
    injectToClient(StrangerMac, build(FrameType::DISCONNECT, 9, session, forged));
    CHECK(Client::state() == Client::State::CONNECTED);

    // Nor does a BUSY touch an established session.
    const BusyPayload busy{static_cast<uint8_t>(LinkReason::SESSIONS_FULL), 30};
    injectToClient(GatewayMac, build(FrameType::BUSY, Client::hs.connectId, 0, busy));
    injectToClient(GatewayMac, build(FrameType::BUSY, Client::hs.authId, 0, busy));
    CHECK(Client::state() == Client::State::CONNECTED);

    s_published.clear();
    espBroker_publishWills();
    CHECK(s_published.size() == 1 && s_published[0] == "node/status=offline");
    s_air.clear();
    const uint64_t before = s_nowUs;
    espBroker_shutdown(LinkReason::DOWNLINK_OFF, 10);
    CHECK(s_nowUs - before < 1000000);
    CHECK(!espBroker_beaconActive());
    CHECK(s_published.size() == 1); // once

    const Packet *goodbye = lastFromGateway(FrameType::DISCONNECT);
    CHECK(goodbye != nullptr && goodbye->bytes.size() == FrameHeaderSize + sizeof(BusyPayload) + EspNowSeal::Overhead);
    const std::vector<uint8_t> captured = goodbye != nullptr ? goodbye->bytes : std::vector<uint8_t>();
    // The client leaves at once: no heartbeat has to be missed.
    deliverAir();
    runClient();
    CHECK(Client::state() == Client::State::SEARCHING);

    // The gateway comes straight back, but was told to be left alone for 10 s.
    startGateway();
    run(8000);
    CHECK(Client::state() != Client::State::CONNECTED);
    connectClient(10000);

    // The old goodbye, replayed into the new session, does nothing.
    receive(0, GatewayMac, captured.data(), captured.size());
    runClient();
    CHECK(Client::state() == Client::State::CONNECTED);
    // Even with the new session's cid written into it.
    std::vector<uint8_t> rewritten = captured;
    const uint16_t now = Client::sessionId();
    memcpy(&rewritten[4], &now, sizeof(now));
    receive(0, GatewayMac, rewritten.data(), rewritten.size());
    runClient();
    CHECK(Client::state() == Client::State::CONNECTED);
}

// Ends the session so the next test starts from a client that is searching.
static void closeAndForget()
{
    espBroker_publishWills();
    espBroker_shutdown(LinkReason::DOWNLINK_OFF, 1);
    deliverAir();
    runClient();
    CHECK(Client::state() == Client::State::SEARCHING);
    s_air.clear();
    hostAdvanceMs(2000);
    Client::gatewayBackoff.clear();
}

static void testBusyWhileClosing()
{
    closeAndForget();
    startGateway();
    // The client asks to connect, and the downlink is switched off before the
    // gateway gets to it.
    Client::hs.deadlineUs = 0;
    runClient();
    CHECK(!s_air.empty());
    deliverAir();
    espBroker_shutdown(LinkReason::DOWNLINK_OFF, 20);
    const Packet *busy = lastFromGateway(FrameType::BUSY);
    CHECK(busy != nullptr);
    deliverAir();
    runClient();
    CHECK(Client::gatewayBackoff.blocked(GatewayMac, s_nowUs));
    CHECK(Client::state() == Client::State::SEARCHING);
    // Its beacons and challenges are ignored meanwhile.
    startGateway();
    run(15000);
    CHECK(Client::state() == Client::State::SEARCHING);
    connectClient(10000);
}

static void testBusyFromStranger()
{
    closeAndForget();
    // A stranger that guesses nothing is ignored.
    const BusyPayload busy{static_cast<uint8_t>(LinkReason::SESSIONS_FULL), 65535};
    injectToClient(StrangerMac, build(FrameType::BUSY, static_cast<uint16_t>(Client::hs.connectId + 1000), 0, busy));
    CHECK(!Client::gatewayBackoff.blocked(StrangerMac, s_nowUs));
    // One that heard our CONNECT costs us that address, for 30 s at most.
    Client::hs.deadlineUs = 0;
    runClient();
    s_air.clear();
    injectToClient(StrangerMac, build(FrameType::BUSY, Client::hs.connectId, 0, busy));
    CHECK(Client::gatewayBackoff.blocked(StrangerMac, s_nowUs));
    CHECK(Client::gatewayBackoff.blocked(StrangerMac, s_nowUs + 29000000));
    CHECK(!Client::gatewayBackoff.blocked(StrangerMac, s_nowUs + 31000000));
    CHECK(!Client::gatewayBackoff.blocked(GatewayMac, s_nowUs));
    // The real gateway still gets us.
    startGateway();
    connectClient();
}

// A device made of its frames alone, with old or with current firmware.
struct FakeDevice
{
    uint8_t mac[6] = {0x02, 0, 0, 0, 1, 0};
    bool sealed;
    uint16_t cid = 0;
    EspNowSeal::Sealer sealer;
    EspNowSeal::Opener opener;

    FakeDevice(uint8_t number, bool sealedSession) : sealed(sealedSession) { mac[5] = number; }

    void send(Frame frame)
    {
        if (sealed && frame.header.cid != 0)
            CHECK(sealer.seal(frame));
        receive(1, mac, reinterpret_cast<const uint8_t *>(&frame), frameSize(frame));
        espBroker_process();
    }
    // The newest frame sent to this device, opened if need be.
    bool last(FrameType type, Frame &out)
    {
        for (size_t i = s_history.size(); i-- > 0;)
        {
            const Packet &packet = s_history[i];
            if (!packet.fromGateway || memcmp(packet.to, mac, 6) != 0 || packet.bytes[3] != static_cast<uint8_t>(type))
                continue;
            if (decodeFrame(out, packet.bytes.data(), packet.bytes.size()) != FrameCheck::OK)
                return false;
            return !isSealed(out.header) || opener.open(out);
        }
        return false;
    }
    bool join()
    {
        ConnectPayloadV1 connect{};
        connect.clientNonce = 1000u + mac[5];
        connect.capabilities = sealed ? CAPABILITY_SEALED : 0;
        connect.nsTag = Client::nsTag;
        memcpy(connect.clientMac, mac, 6);
        s_history.clear();
        send(build(FrameType::CONNECT, 100, 0, connect));
        Frame answer{};
        if (!last(FrameType::CHALLENGE, answer))
            return false;
        CHECK(answer.header.length == (sealed ? sizeof(ChallengePayload) : OldChallengeSize));
        ChallengePayload challenge{};
        memcpy(&challenge, answer.data, answer.header.length);
        EspNowAuth::HandshakeContext context{};
        EspNowAuth::setNamespace(context, "home", 4);
        memcpy(context.clientMac, mac, 6);
        memcpy(context.gatewayMac, GatewayMac, 6);
        context.clientNonce = connect.clientNonce;
        context.gatewayNonce = challenge.gatewayNonce;
        AuthPayload auth{};
        CHECK(EspNowAuth::authProof(Key, sizeof(Key) - 1, context, auth.proof));
        send(build(FrameType::AUTH, 101, 0, auth));
        uint8_t up[32], down[32];
        CHECK(EspNowSeal::deriveKeys(Key, sizeof(Key) - 1, context, up, down));
        sealer.init(up);
        opener.init(down);
        if (!last(FrameType::CONNACK, answer))
            return false;
        ConnAckPayload ack;
        memcpy(&ack, answer.data, sizeof(ack));
        CHECK(((ack.capabilities & CAPABILITY_SEALED) != 0) == sealed);
        cid = answer.header.cid;
        send(buildEmpty(FrameType::PING, 102, cid));
        return last(FrameType::PONG, answer) && answer.header.messageId == 102;
    }
    void subscribe(const char *filter)
    {
        Frame frame{};
        CHECK(makeFrame(frame, FrameType::SUBSCRIBE, 103, cid, filter, strlen(filter)));
        send(frame);
        Frame ack{};
        CHECK(last(FrameType::ACK, ack));
    }
    Frame message(uint16_t id, const std::string &topic, const std::string &payload)
    {
        const std::string raw = (sealed ? std::string(1, 0) : std::string()) +
                                std::string(1, static_cast<char>(topic.size())) + topic + payload;
        Frame frame{};
        CHECK(makeFrame(frame, FrameType::MESSAGE, id, cid, raw.data(), raw.size()));
        return frame;
    }
};

static bool contains(const std::vector<std::string> &list, const std::string &entry)
{
    for (const std::string &item : list)
        if (item == entry)
            return true;
    return false;
}

static Message text(const std::string &topic, const std::string &payload, bool retained = false)
{
    return Message::fromTopicAndPayload(topic, std::vector<uint8_t>(payload.begin(), payload.end()), retained);
}

static void testSeal()
{
    EspNowAuth::HandshakeContext context{};
    EspNowAuth::setNamespace(context, "home", 4);
    uint8_t up[32], down[32], lmk[16];
    CHECK(EspNowSeal::deriveKeys(Key, sizeof(Key) - 1, context, up, down));
    CHECK(EspNowAuth::sessionLmk(Key, sizeof(Key) - 1, context, lmk));
    CHECK(memcmp(up, down, 32) != 0 && memcmp(up, lmk, 16) != 0);
    EspNowSeal::Sealer sealer;
    EspNowSeal::Opener opener;
    Frame frame = buildEmpty(FrameType::PING, 1, 5);
    CHECK(!sealer.seal(frame) && !opener.open(frame)); // no keys yet
    sealer.init(up);
    opener.init(up);

    const std::string longest(EspNowSeal::MaxData, 'x');
    Frame big{};
    CHECK(makeFrame(big, FrameType::MESSAGE, 2, 5, longest.data(), longest.size(), 1, 3));
    CHECK(sealer.seal(big) && frameSize(big) == MaxPacketSizeV1);
    CHECK(memmem(&big, sizeof(big), "xxxx", 4) == nullptr);
    CHECK(validateFrame(reinterpret_cast<const uint8_t *>(&big), frameSize(big)) == FrameCheck::OK);
    // Any changed bit is noticed, in the header too.
    for (size_t bit = 0; bit < 8 * frameSize(big); ++bit)
    {
        Frame altered = big;
        reinterpret_cast<uint8_t *>(&altered)[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        if (opener.open(altered))
            CHECK(!"an altered frame was accepted");
    }
    Frame copy = big;
    CHECK(opener.open(copy) && copy.header.length == longest.size() && copy.header.frameIndex == 1);
    CHECK(memcmp(copy.data, longest.data(), longest.size()) == 0 && !isSealed(copy.header));
    copy = big;
    CHECK(!opener.open(copy)); // once
    Frame tooBig{};
    CHECK(makeFrame(tooBig, FrameType::MESSAGE, 2, 5, (longest + "x").data(), longest.size() + 1));
    CHECK(!sealer.seal(tooBig));

    // Late is fine, too late or twice is not.
    std::vector<Frame> sent;
    for (int i = 0; i < 70; ++i)
    {
        sent.push_back(buildEmpty(FrameType::PING, static_cast<uint16_t>(i), 5));
        CHECK(sealer.seal(sent.back()));
    }
    const auto open = [&](int i) { Frame f = sent[i]; return opener.open(f); };
    CHECK(open(69) && !open(69) && open(68) && !open(68) && open(6) && !open(6) && !open(5) && !open(0));
    // The other direction's key does not open it.
    opener.init(down);
    CHECK(!open(10));
}

static void testSessionsFull()
{
    closeAndForget();
    startGateway();
    // Boards with old firmware: 16, as many as the radio can encrypt for.
    std::vector<std::unique_ptr<FakeDevice>> devices;
    int old = 0;
    while (old < 200)
    {
        devices.push_back(std::make_unique<FakeDevice>(static_cast<uint8_t>(old), false));
        if (!devices.back()->join())
            break;
        ++old;
    }
    devices.pop_back();
    CHECK(old == 16 && encryptedPeers() == 16);
    CHECK(lastFromGateway(FrameType::BUSY) != nullptr);
    // The rest of the 64 have current firmware.
    int current = 0;
    while (current < 200)
    {
        devices.push_back(std::make_unique<FakeDevice>(static_cast<uint8_t>(100 + current), true));
        if (!devices.back()->join())
            break;
        ++current;
    }
    devices.pop_back();
    CHECK(old + current == NM_GATEWAY_MAX_CLIENTS);
    printf("one gateway holds %d with old firmware and %d with current\n", old, current);

    // Every one of them hears a message, through a table of 20 peers.
    for (auto &device : devices)
        device->subscribe("sherlock/#");
    s_history.clear();
    espBroker_broadcastMessage(text("sherlock/resource/led:power/state", "true"));
    size_t heard = 0;
    for (auto &device : devices)
    {
        Frame frame{};
        if (device->last(FrameType::MESSAGE, frame) &&
            memcmp(frame.data + (device->sealed ? 2 : 1), "sherlock/resource/led:power/statetrue", 37) == 0)
            ++heard;
    }
    CHECK(heard == devices.size());
    CHECK(encryptedPeers() == 16 && s_mostPeers <= 19 && !s_sentWithoutPeer);
    // And each can still speak.
    s_published.clear();
    for (size_t i = 0; i < devices.size(); ++i)
        devices[i]->send(devices[i]->message(static_cast<uint16_t>(200 + i), "n" + std::to_string(i) + "/x", "1"));
    CHECK(s_published.size() == devices.size());

    s_air.clear();
    s_history.clear();
    Client::hs.deadlineUs = 0;
    runClient();
    deliverAir();
    espBroker_process();
    const Packet *busy = lastFromGateway(FrameType::BUSY);
    CHECK(busy != nullptr);
    if (busy != nullptr)
    {
        BusyPayload payload;
        memcpy(&payload, busy->bytes.data() + FrameHeaderSize, sizeof(payload));
        CHECK(payload.reason == static_cast<uint8_t>(LinkReason::SESSIONS_FULL));
        CHECK(payload.retryAfterS == 30);
    }
    deliverAir();
    runClient();
    CHECK(Client::gatewayBackoff.blocked(GatewayMac, s_nowUs));
    CHECK(Client::state() == Client::State::SEARCHING);
}

// What someone nearby can and cannot do to a sealed session.
static void testSealedSession()
{
    closeAndForget();
    startGateway();
    connectClient();
    s_history.clear();
    s_published.clear();
    CHECK(Client::subscribe("adler/#"));
    CHECK(Client::publish("sherlock/resource/door/state", reinterpret_cast<const uint8_t *>("closed"), 6, true));
    run(200);
    CHECK(contains(s_published, "sherlock/resource/door/state=closed"));
    // Nothing readable on the air.
    for (const Packet &packet : s_history)
        CHECK(memmem(packet.bytes.data(), packet.bytes.size(), "sherlock", 8) == nullptr &&
              memmem(packet.bytes.data(), packet.bytes.size(), "adler", 5) == nullptr);

    // A plain frame with the right address and session, to either side.
    FakeDevice thief(0, true);
    memcpy(thief.mac, ClientMac, 6);
    thief.cid = Client::sessionId();
    const Frame plain = thief.message(9, "sherlock/resource/door/state", "open");
    s_published.clear();
    receive(1, ClientMac, reinterpret_cast<const uint8_t *>(&plain), frameSize(plain));
    espBroker_process();
    CHECK(s_published.empty());
    static int delivered;
    delivered = 0;
    Client::onMessage([](const char *, const uint8_t *, size_t, bool) { ++delivered; });
    injectToClient(GatewayMac, thief.message(9, "adler/resource/fan/state", "on"));
    const uint8_t code = static_cast<uint8_t>(ErrorCode::INVALID_SESSION);
    Frame error{};
    CHECK(makeFrame(error, FrameType::ERROR, 1, 0, &code, 1));
    injectToClient(GatewayMac, error);
    CHECK(delivered == 0 && Client::state() == Client::State::CONNECTED);

    // Recorded and played again, to either side.
    const std::vector<Packet> recorded = s_history;
    for (const Packet &packet : recorded)
        if (packet.bytes[4] != 0 || packet.bytes[5] != 0)
            receive(packet.fromGateway ? 0 : 1, packet.fromGateway ? GatewayMac : ClientMac, packet.bytes.data(),
                    packet.bytes.size());
    espBroker_process();
    runClient();
    CHECK(s_published.empty() && delivered == 0);

    // A spoofed CONNECT used to pause the session for five seconds.
    ConnectPayloadV1 connect{};
    connect.clientNonce = 1;
    connect.nsTag = Client::nsTag;
    memcpy(connect.clientMac, ClientMac, 6);
    const Frame spoofed = build(FrameType::CONNECT, 1, 0, connect);
    receive(1, ClientMac, reinterpret_cast<const uint8_t *>(&spoofed), frameSize(spoofed));
    espBroker_process();
    espBroker_broadcastMessage(text("adler/resource/fan/state", "on"));
    run(200);
    CHECK(delivered == 1);
    CHECK(Client::publish("sherlock/x", nullptr, 0, false));
    run(200);
    CHECK(contains(s_published, "sherlock/x="));

    // Topics as long as on TCP. The old limit was 63.
    const std::string deep = "sherlock/" + std::string(170, 'd');
    s_published.clear();
    CHECK(Client::publish(deep.c_str(), reinterpret_cast<const uint8_t *>("1"), 1, true));
    CHECK(Client::subscribe(("adler/" + std::string(170, 'e')).c_str()));
    run(200);
    CHECK(contains(s_published, deep + "=1"));
    // With nm/home/ in front, 192 bytes at most: the gateway drops the rest.
    s_published.clear();
    CHECK(Client::publish(std::string(185, 'f').c_str(), nullptr, 0, false));
    CHECK(Client::publish(std::string(184, 'g').c_str(), nullptr, 0, false));
    run(200);
    CHECK(s_published.size() == 1 && contains(s_published, std::string(184, 'g') + "="));

    // A long message takes several frames, and arrives whole.
    std::string whole(5000, 'y');
    s_published.clear();
    CHECK(Client::publish("sherlock/long", reinterpret_cast<const uint8_t *>(whole.data()), whole.size(), false));
    run(500);
    CHECK(contains(s_published, "sherlock/long=" + whole));
    static size_t longest;
    longest = 0;
    Client::onMessage([](const char *, const uint8_t *, size_t length, bool) { longest = length; });
    espBroker_broadcastMessage(text("adler/long", std::string(4000, 'z')));
    run(500);
    CHECK(longest == 4000);
    Client::onMessage(nullptr);
}

// Boards and gateways of different ages.
static void testOldAndNew()
{
    // A gateway that cannot seal is refused, and left alone for a while.
    closeAndForget();
    startGateway();
    Client::hs.deadlineUs = 0;
    for (int i = 0; i < 20 && Client::state() != Client::State::AUTHENTICATING; ++i)
    {
        runClient();
        deliverAir();
        runClient();
        espBroker_process();
    }
    CHECK(Client::state() == Client::State::AUTHENTICATING);
    s_air.clear();
    // A readable CONNACK does nothing, nor does one under another key.
    const ConnAckPayload old{CAPABILITY_SEALED, 15000};
    Frame forged = build(FrameType::CONNACK, Client::hs.authId, 9, old);
    injectToClient(GatewayMac, forged);
    EspNowSeal::Sealer other;
    const uint8_t wrong[32] = {1};
    other.init(wrong);
    CHECK(other.seal(forged));
    injectToClient(GatewayMac, forged);
    CHECK(Client::state() == Client::State::AUTHENTICATING && Client::sessionId() == 0);
    // Older gateways are known by their CHALLENGE.
    Client::enterSearching();
    Client::hs.deadlineUs = 0;
    runClient();
    s_air.clear();
    Frame oldChallenge{};
    const uint64_t nonce = 5;
    CHECK(makeFrame(oldChallenge, FrameType::CHALLENGE, Client::hs.connectId, 0, &nonce, sizeof(nonce)));
    injectToClient(GatewayMac, oldChallenge);
    CHECK(Client::state() == Client::State::SEARCHING && Client::sessionId() == 0);
    CHECK(Client::gatewayBackoff.blocked(GatewayMac, s_nowUs));
    // One that names another address than it came from is not taken.
    Client::gatewayBackoff.clear();
    ChallengePayload lying{5, {9, 9, 9, 9, 9, 9}};
    injectToClient(GatewayMac, build(FrameType::CHALLENGE, Client::hs.connectId, 0, lying));
    CHECK(Client::state() != Client::State::AUTHENTICATING);
    Client::gatewayBackoff.clear();

    // Once told to, the gateway refuses old boards, and only those.
    FakeDevice before(1, false), after(2, true), late(3, false);
    CHECK(before.join());
    espBroker_acceptRadioEncryption(false);
    CHECK(!late.join() && lastFromGateway(FrameType::BUSY) != nullptr);
    CHECK(after.join());
    espBroker_acceptRadioEncryption(true);
    CHECK(late.join());
    // A board that is updated takes over its own session.
    FakeDevice updated(1, true);
    CHECK(updated.join() && encryptedPeers() == 1);
}

static void testRestartReason()
{
    closeAndForget();
    startGateway();
    connectClient();
    espBroker_shutdown(LinkReason::RESTARTING, 3);
    deliverAir();
    runClient();
    CHECK(Client::state() == Client::State::SEARCHING);
    startGateway(); // back after the restart
    run(2000);
    CHECK(Client::state() != Client::State::CONNECTED);
    connectClient(10000);
    // Shutting down twice, or when never up, is harmless.
    espBroker_shutdown(LinkReason::STOPPING, 10);
    espBroker_shutdown(LinkReason::STOPPING, 10);
    espBroker_publishWills();
}

// A gateway behind a gateway: the real uplink against the real broker.
static void testGatewayUplink()
{
    Client::end();
    Client::gatewayBackoff.clear();
    s_air.clear();
    s_published.clear();
    startGateway(); // the test before this one shut it down
    s_nextOwnMac = ClientMac;
    const GatewayUplink &uplink = espNow_uplink();
    CHECK(!uplink.connected());
    CHECK(!uplink.publish(text("zb-1/status", "x")));

    // It is not up until the parent has its state.
    s_refuseSetup = true;
    uplink.start();
    run(8000);
    CHECK(Client::state() == Client::State::CONNECTED);
    CHECK(!uplink.connected());
    s_refuseSetup = false;
    run(3000);
    CHECK(uplink.connected());
    CHECK(contains(s_published, "ESP-NM-GATEWAY/status=on"));

    // Without a clock it asks its parent, again every minute until it has one.
    const std::string request = "Control/request=time";
    CHECK(!contains(s_published, request));
    s_clockValid = false;
    run(1000);
    CHECK(contains(s_published, request));
    s_published.clear();
    run(30000);
    CHECK(!contains(s_published, request));
    run(31000);
    CHECK(contains(s_published, request));
    s_clockValid = true;
    s_published.clear();
    run(61000);
    CHECK(!contains(s_published, request));

    // Up: a node behind it, by its own name.
    CHECK(uplink.publish(text("zb-00158d0001a2b3c4/resource/sensor:temperature/state", "21.5", true)));
    run(200);
    CHECK(contains(s_published, "zb-00158d0001a2b3c4/resource/sensor:temperature/state=21.5"));
    CHECK(uplink.flush(100));
    // A payload of several frames arrives whole.
    const std::string manifest(1500, 'm');
    CHECK(uplink.publish(text("zb-00158d0001a2b3c4/manifest/msgpack", manifest, true)));
    run(200);
    CHECK(contains(s_published, "zb-00158d0001a2b3c4/manifest/msgpack=" + manifest));

    // Down: requests for any node, and nothing else of theirs.
    s_delivered.clear();
    espBroker_broadcastMessage(text("zb-00158d0001a2b3c4/resource/light:power/set", "1"));
    espBroker_broadcastMessage(text("vacuum/resource/vacuum:go_home/invoke", ""));
    espBroker_broadcastMessage(text("ESP-NM-GATEWAY/console/in", "PING"));
    espBroker_broadcastMessage(text("sherlock/resource/led:power/state", "1"));
    run(200);
    CHECK(s_delivered.size() == 3);
    CHECK(contains(s_delivered, "zb-00158d0001a2b3c4/resource/light:power/set=1"));
    CHECK(contains(s_delivered, "ESP-NM-GATEWAY/console/in=PING"));

    // What a node behind it asks for is asked of the parent, and dropped again.
    const Message theirs = text("sherlock/resource/led:power/state", "1");
    CHECK(uplink.subscribe("sherlock/resource/led:power/state"));
    run(200);
    s_delivered.clear();
    espBroker_broadcastMessage(theirs);
    run(200);
    CHECK(contains(s_delivered, "sherlock/resource/led:power/state=1"));
    CHECK(uplink.unsubscribe("sherlock/resource/led:power/state"));
    run(200);
    s_delivered.clear();
    espBroker_broadcastMessage(theirs);
    run(200);
    CHECK(s_delivered.empty());
    // More than the parent keeps: it widens and nothing is lost.
    std::vector<std::string> asked;
    for (int i = 0; i < 160; ++i)
        asked.push_back("sherlock/resource/v" + std::to_string(i) + "/state");
    for (const std::string &filter : asked)
        CHECK(uplink.subscribe(filter.c_str()));
    run(2000);
    s_delivered.clear();
    espBroker_broadcastMessage(text("sherlock/resource/v159/state", "9"));
    run(200);
    CHECK(contains(s_delivered, "sherlock/resource/v159/state=9"));
    for (const std::string &filter : asked)
        CHECK(uplink.unsubscribe(filter.c_str()));
    run(2000);

    // Limits.
    CHECK(!uplink.publish(text(std::string(193, 't'), "x")));
    CHECK(uplink.publish(text(std::string(183, 't'), "x")));
    for (int i = 1; i < NM_GATEWAY_ESPNOW_UPLINK_QUEUE; ++i)
        CHECK(uplink.publish(text("burst", "x")));
    CHECK(!uplink.publish(text("burst", "x"))); // full: refused, not blocked
    run(200);
    CHECK(uplink.flush(100));

    // The parent restarts: the uplink returns and sends its state again.
    closeAndForget();
    CHECK(!uplink.connected());
    s_published.clear();
    startGateway();
    run(12000);
    CHECK(uplink.connected());
    CHECK(contains(s_published, "ESP-NM-GATEWAY/status=on"));

    // The child dies: the parent publishes its Last Will.
    s_published.clear();
    espBroker_publishWills();
    CHECK(contains(s_published, "ESP-NM-GATEWAY/status=offline"));

    uplink.stop();
    CHECK(!uplink.connected());
}

int main()
{
    testBackoff();
    testGoodbyeVector();
    s_nextOwnMac = ClientMac;
    CHECK(Client::begin());
    startGateway();
    testFrames();
    testGoodbye();
    testBusyWhileClosing();
    testBusyFromStranger();
    testSeal();
    testSealedSession();
    testOldAndNew();
    testSessionsFull();
    testRestartReason();
    testGatewayUplink();
    printf("espnow link: %d checks, %d failure(s)\n", s_checks, s_failures);
    return s_failures == 0 ? 0 : 1;
}
