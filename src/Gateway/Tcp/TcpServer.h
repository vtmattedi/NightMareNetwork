#pragma once
// The gateway side of the NMNW TCP link (spec/links/tcp.md): listener,
// handshake, sessions, subscriptions, Last Wills. Single threaded and never
// blocking: every socket is non-blocking, and one process() call does a bounded
// amount of work. Everything platform- or gateway-specific comes in through
// ServerHooks, so the same code runs in the host test (tests/host/tcp).

#include <NightMare/Features.h>
#if NM_GATEWAY_TCP
#include <Gateway/Broker/Message.h>
#include <Network/Tcp/NmTcpCodec.h>
#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace NightMare::TcpLink
{
struct ServerHooks
{
    // A session published this, or ended leaving it as its Last Will. `sender`
    // identifies the session: pass it to deliver() as `except`. May call
    // deliver(); must not call stop().
    void (*publish)(const void *sender, Message message);
    // Appends the retained messages matching a new subscription's filter.
    void (*retained)(const std::string &filter, std::vector<Message> &out);
    // A message was queued for a subscriber (statistics). May be null.
    void (*delivered)();
    uint64_t (*nowMs)();
    // Cryptographically secure.
    void (*random)(void *out, size_t length);
    // For frame buffers (PSRAM on the device).
    void *(*allocate)(size_t size);
    void (*release)(void *memory);
    // Whether the gateway takes one more client, on any link. May be null.
    bool (*room)() = nullptr;
};

struct ServerConfig
{
    uint16_t port = DefaultPort;
    const uint8_t *key = nullptr; // the network key, 16..64 bytes; copied
    size_t keyLength = 0;
    const char *nsId = ""; // empty: NM protocol 0
    size_t nsIdLength = 0;
    // Longest relative topic a node may publish: MaxTopicLength less the
    // "nm/<namespace>/" prefix the topic gets on the broker.
    size_t maxTopicLength = MaxTopicLength;
    uint8_t gatewayId[ClientIdSize] = {}; // the gateway's base MAC
    uint32_t heartbeatMs = 15000;
    // Bytes a session may have waiting to be sent before it is dropped as not
    // reading.
    size_t sendQueueLimit = 256 * 1024;
};

struct SessionInfo
{
    uint8_t clientId[ClientIdSize] = {};
    uint16_t cid = 0;
    std::string name; // from its "<name>/status", may be empty
    std::string ip;
    size_t subscriptions = 0;
    bool hasLastWill = false;
    Message lastWill;
    uint64_t sessionStartMs = 0;
    uint64_t lastSeenMs = 0;
    uint32_t rxFrames = 0;
    size_t queuedBytes = 0;
};

class Server
{
public:
    static constexpr size_t MaxSessions = 8;
    // Connections still in the handshake. A new one beyond this evicts the
    // oldest, so idle connections cannot keep real nodes out.
    static constexpr size_t MaxPending = 4;
    static constexpr size_t MaxSubscriptions = 128;
    static constexpr uint32_t HandshakeTimeoutMs = 5000;
    static constexpr uint32_t GoodbyeTimeoutMs = 500;
    // What a node is told to wait when every session is taken.
    static constexpr uint16_t FullRetryAfterS = 30;

    Server();
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // False if the key or namespace is unusable. Only while stopped.
    bool configure(const ServerConfig &config, const ServerHooks &hooks);
    bool start();
    // Closes everything and wipes the session keys. No Last Wills, no
    // goodbye: the way the link ends on purpose is publishWills(), then
    // goodbye().
    void stop();
    // Publishes the Last Will of every session and forgets it. Done before the
    // nodes are told, so what a node publishes elsewhere afterwards is newer.
    void publishWills();
    // Stops listening, tells every session DISCONNECT (a connection still in
    // the handshake gets ERROR REJECTED and BUSY), gives the frames up to
    // GoodbyeTimeoutMs to leave, then stop()s. The one call here that blocks.
    void goodbye(LinkReason reason, uint16_t retryAfterS);
    bool listening() const { return listener_ >= 0; }
    uint16_t port() const { return config_.port; }

    // Accepts, reads, writes and times out. True when it stopped early with
    // input still waiting: call again soon.
    bool process();

    // Queues a message to every session subscribed to its topic, except
    // `except`. Never blocks. True if at least one took it.
    bool deliver(const Message &message, const void *except);

    // Open connections, authenticated or not.
    size_t connectionCount() const { return sessions_.size(); }
    size_t sessionCount() const;
    size_t subscriberCount() const; // sessions with at least one subscription
    bool hasNode(const std::string &name) const;
    void snapshot(std::vector<SessionInfo> &out) const;
    // Appends what every session is subscribed to. Server task only.
    void filters(std::vector<std::string> &out) const;

private:
    struct Session;

    void acceptNew();
    bool receive(Session &session);
    void handleHandshake(Session &session);
    void authenticate(Session &session, uint16_t messageId);
    void handleSession(Session &session);
    void handleSubscribe(Session &session, const Header &header, const uint8_t *data);
    void handlePublish(Session &session, const Header &header, const uint8_t *data);
    void handleLastWill(Session &session, const Header &header, const uint8_t *data);
    bool sendFrame(Session &session, FrameType type, uint16_t messageId, const uint8_t *data, size_t length);
    // REJECTED leaves the session open; every other code ends it.
    void sendError(Session &session, uint16_t messageId, ErrorCode code);
    // ERROR REJECTED, which every node understands, then BUSY with the reason
    // and the retry-after. Handshake only; the caller ends the session.
    void refuse(Session &session, uint16_t messageId, LinkReason reason, uint16_t retryAfterS);
    // A DISCONNECT or BUSY frame: both carry reason u8, retryAfterS u16.
    bool sendReason(Session &session, FrameType type, uint16_t messageId, LinkReason reason, uint16_t retryAfterS);
    // `retained` is the wire flag: set on a replay, clear on a live message.
    bool sendMessage(Session &session, const Message &message, bool retained);
    uint8_t *reserve(Session &session, size_t size);
    void push(Session &session, uint8_t *frame, size_t size);
    void flush(Session &session);
    void end(Session &session, const char *reason, bool publishWill);
    void expire();
    void reap();
    void destroy(Session &session);
    uint16_t newMessageId();
    uint8_t version() const { return wireVersion(config_.nsIdLength > 0); }

    ServerConfig config_;
    ServerHooks hooks_ = {};
    uint8_t key_[NightMare::EspNowAuth::MaxPskLength] = {};
    char nsId_[NightMare::EspNowAuth::MaxNamespaceLength + 1] = {};
    uint32_t nsTag_ = 0;
    int listener_ = -1;
    uint16_t nextCid_ = 1;
    uint16_t nextMessageId_ = 1;
    std::vector<std::unique_ptr<Session>> sessions_;
};
}

#endif // NM_GATEWAY_TCP
