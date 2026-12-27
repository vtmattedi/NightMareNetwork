#pragma once
// The node's end of the NMNW TCP link (spec/links/tcp.md): one connection to a
// gateway, over plain BSD sockets, so tests/host/tcp runs it on a PC against
// the real server.
//
// open(), poll() and close() belong to one task. The rest may be called from
// any task, also from inside the message callback.
#include <NightMare/Features.h>
#if NM_NETWORK_TCP
#include "NmTcpCodec.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace NightMare::TcpLink
{
class Client
{
public:
    struct Settings
    {
        std::string host;
        uint16_t port = DefaultPort;
        std::string key; // the namespace's network key
        std::string nsId;
        uint8_t clientId[ClientIdSize] = {};
        uint32_t timeoutMs = 5000; // for each step of connecting, and for a stuck send
    };
    using MessageCallback =
        std::function<void(const std::string &topic, const std::string &payload, bool retained)>;

    ~Client() { close(false); }

    void onMessage(MessageCallback callback) { onMessage_ = std::move(callback); }
    // The gateway refused a subscribe(). Runs inside poll().
    void onRefused(std::function<void(const std::string &filter)> callback) { onRefused_ = std::move(callback); }
    // Connects and authenticates. On failure error() says why.
    bool open(const Settings &settings);
    // Waits up to `waitMs` for traffic and handles it, heartbeats included.
    // False once the connection is gone: call close(), then open() again.
    bool poll(uint32_t waitMs);
    // With a goodbye the gateway discards the Last Will; without one it publishes it.
    void close(bool goodbye);

    bool connected() const { return connected_; }
    // Why the last open() or poll() failed.
    const std::string &error() const { return error_; }
    // Seconds the gateway asked us to stay away, 0 if it did not say.
    uint32_t retryAfterS() const { return retryAfterS_; }
    // "ESP-NM-AABBCCDDEEFF", for via.gateway.
    std::string gatewayId() const { return gatewayId_; }
    uint32_t rttMs() const { return rttMs_; }

    bool publish(const char *topic, const uint8_t *payload, size_t length, bool retained);
    bool subscribe(const char *filter);
    bool unsubscribe(const char *filter);
    bool setLastWill(const char *topic, const uint8_t *payload, size_t length, bool retained);
    bool clearLastWill();

private:
    bool fail(const std::string &why);
    bool dial();
    bool handshake();
    bool waitFrame(bool sealed, uint32_t timeoutMs);
    bool sendAll(const uint8_t *data, size_t length);
    bool sendPlain(const Header &header, const uint8_t *data);
    // `subscribed`: the filter to remember under the same lock, so its answer cannot come first.
    bool sendSealed(FrameType type, const uint8_t *data, size_t length, uint16_t *messageId = nullptr,
                    const char *subscribed = nullptr);
    bool sendMessage(FrameType type, const char *topic, const uint8_t *payload, size_t length, bool retained);
    bool handleFrame();
    bool handleSessionFrame(const Header &header, const uint8_t *data);
    void readRefusal(const uint8_t *data, size_t length);

    Settings settings_;
    MessageCallback onMessage_;
    std::function<void(const std::string &)> onRefused_;
    // SUBSCRIBEs not answered yet, by message id. Under sendLock_.
    std::vector<std::pair<uint16_t, std::string>> asked_;
    std::string answered(uint16_t messageId);
    int socket_ = -1;
    std::atomic<bool> connected_{false};
    std::string error_;
    std::string gatewayId_;
    std::atomic<uint32_t> rttMs_{0};
    uint32_t retryAfterS_ = 0;
    uint8_t version_ = 0;
    uint16_t cid_ = 0;
    uint32_t heartbeatMs_ = 15000;
    uint64_t lastHeardMs_ = 0;
    uint64_t lastPingMs_ = 0;
    uint16_t pingId_ = 0;
    Cipher down_;
    FrameReader reader_;
    std::vector<uint8_t> buffer_;
    // Everything a sender touches.
    std::mutex sendLock_;
    Cipher up_;
    uint16_t nextMessageId_ = 1;
};
}
#endif // NM_NETWORK_TCP
