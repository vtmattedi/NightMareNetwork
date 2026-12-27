#include "TcpClient.h"
#if NM_NETWORK_TCP

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <esp_random.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace NightMare::TcpLink
{
namespace
{
uint64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Waits until the socket can be read or written. False on a timeout.
bool ready(int socket, bool toWrite, uint32_t waitMs)
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(socket, &set);
    timeval wait = {static_cast<time_t>(waitMs / 1000), static_cast<suseconds_t>((waitMs % 1000) * 1000)};
    return select(socket + 1, toWrite ? nullptr : &set, toWrite ? &set : nullptr, nullptr, &wait) > 0;
}

bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
}

bool Client::fail(const std::string &why)
{
    if (error_.empty())
        error_ = why;
    connected_ = false;
    return false;
}

bool Client::dial()
{
    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *found = nullptr;
    if (getaddrinfo(settings_.host.c_str(), std::to_string(settings_.port).c_str(), &hints, &found) != 0 ||
        found == nullptr)
        return fail("cannot find " + settings_.host);
    socket_ = ::socket(found->ai_family, found->ai_socktype, 0);
    bool ok = socket_ >= 0 && fcntl(socket_, F_SETFL, fcntl(socket_, F_GETFL, 0) | O_NONBLOCK) == 0;
    if (ok && ::connect(socket_, found->ai_addr, found->ai_addrlen) != 0)
    {
        int problem = 0;
        socklen_t size = sizeof(problem);
        ok = errno == EINPROGRESS && ready(socket_, true, settings_.timeoutMs) &&
             getsockopt(socket_, SOL_SOCKET, SO_ERROR, &problem, &size) == 0 && problem == 0;
    }
    freeaddrinfo(found);
    if (!ok)
        return fail("no gateway answers at " + settings_.host);
    const int on = 1;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    return true;
}

bool Client::sendAll(const uint8_t *data, size_t length)
{
    while (length != 0)
    {
        const ssize_t sent = ::send(socket_, data, length, MSG_NOSIGNAL);
        if (sent > 0)
        {
            data += sent;
            length -= static_cast<size_t>(sent);
        }
        else if (!wouldBlock() || !ready(socket_, true, settings_.timeoutMs))
            return false;
    }
    return true;
}

bool Client::sendPlain(const Header &header, const uint8_t *data)
{
    uint8_t frame[HandshakeBufferSize];
    return encodePlain(header, version_, data, frame, sizeof(frame)) &&
           sendAll(frame, plainFrameSize(header.dataLength));
}

// Reads until reader_ holds one whole frame.
bool Client::waitFrame(bool sealed, uint32_t timeoutMs)
{
    const uint64_t deadline = nowMs() + timeoutMs;
    while (true)
    {
        const ssize_t got = ::recv(socket_, reader_.writeAt(), reader_.wanted(), 0);
        if (got > 0)
        {
            const Check check = reader_.advance(static_cast<size_t>(got), sealed);
            if (check == Check::Ok)
                return true;
            if (check != Check::Incomplete)
                return fail(std::string("bad frame: ") + checkName(check));
            continue;
        }
        if (got == 0 || !wouldBlock())
            return fail("the gateway closed the connection");
        const uint64_t now = nowMs();
        if (now >= deadline || !ready(socket_, false, static_cast<uint32_t>(deadline - now)))
            return false; // a timeout: not an error by itself
    }
}

// DISCONNECT and BUSY: why, and for how long to stay away.
void Client::readRefusal(const uint8_t *data, size_t length)
{
    uint8_t reason = 0;
    if (length >= 3)
    {
        reason = data[0];
        retryAfterS_ = static_cast<uint32_t>(data[1]) | (static_cast<uint32_t>(data[2]) << 8);
    }
    error_ = std::string("the gateway said goodbye: ") + linkReasonName(reason);
}

bool Client::handshake()
{
    const bool namespaced = !settings_.nsId.empty();
    version_ = wireVersion(namespaced);
    Connect connect;
    esp_fill_random(&connect.clientNonce, sizeof(connect.clientNonce));
    connect.capabilities = CAPABILITY_SEALED;
    memcpy(connect.clientId, settings_.clientId, ClientIdSize);
    if (namespaced)
        connect.nsTag = EspNowAuth::namespaceTag(settings_.nsId.data(), settings_.nsId.size());
    uint8_t data[20];
    encodeConnect(connect, namespaced, data);
    Header header;
    header.messageId = 1;
    header.type = FrameType::CONNECT;
    header.dataLength = static_cast<uint16_t>(connectSize(namespaced));
    if (!sendPlain(header, data))
        return fail("cannot send");

    // Reads one unencrypted frame, expected to be `type`.
    const auto expect = [&](FrameType type, Header &got) {
        if (!waitFrame(false, settings_.timeoutMs))
        {
            // A gateway of another namespace closes without a word.
            if (type == FrameType::CHALLENGE)
                error_ = "the gateway did not answer the login: another namespace?";
            return fail("no answer to the login");
        }
        if (parseHeader(reader_.frame(), reader_.size(), false, version_, got) != Check::Ok)
            return fail("not a NightMare gateway, or another version");
        if (got.type == FrameType::ERROR)
        {
            const uint8_t code = got.dataLength != 0 ? reader_.frame()[DataOffset] : 0;
            if (code == static_cast<uint8_t>(ErrorCode::AUTH_FAILED))
                return fail("wrong network key");
            return fail("the gateway refused the connection");
        }
        if (got.type == FrameType::BUSY)
        {
            readRefusal(reader_.frame() + DataOffset, got.dataLength);
            if (retryAfterS_ > 30) // anyone could have sent this
                retryAfterS_ = 30;
            return false;
        }
        return got.type == type || fail("unexpected answer to the login");
    };

    Header challenge;
    if (!expect(FrameType::CHALLENGE, challenge))
        return false;
    EspNowAuth::HandshakeContext context = {};
    uint8_t gatewayId[ClientIdSize];
    if (!decodeChallenge(reader_.frame() + DataOffset, challenge.dataLength, context.gatewayNonce, gatewayId))
        return fail("bad challenge");
    memcpy(context.clientMac, settings_.clientId, ClientIdSize);
    memcpy(context.gatewayMac, gatewayId, ClientIdSize);
    context.clientNonce = connect.clientNonce;
    SessionSecrets secrets;
    if (!EspNowAuth::setNamespace(context, settings_.nsId.data(), settings_.nsId.size()) ||
        !deriveSecrets(reinterpret_cast<const uint8_t *>(settings_.key.data()), settings_.key.size(), context,
                       secrets) ||
        !up_.init(secrets.keyUp) || !down_.init(secrets.keyDown))
        return fail("cannot derive the session keys");
    reader_.next();
    header.messageId = 2;
    header.type = FrameType::AUTH;
    header.dataLength = AuthSize;
    if (!sendPlain(header, secrets.proof))
        return fail("cannot send");

    // CONNACK is the first encrypted frame; a refusal is not encrypted. Their
    // lengths differ, so the length rule for each tells them apart: every
    // CONNACK is 36 bytes, an ERROR 11 and a BUSY 13.
    uint8_t length[LengthSize];
    size_t have = 0;
    const uint64_t deadline = nowMs() + settings_.timeoutMs;
    while (have < LengthSize)
    {
        const ssize_t got = ::recv(socket_, length + have, LengthSize - have, 0);
        if (got > 0)
            have += static_cast<size_t>(got);
        else if (got == 0 || !wouldBlock())
            return fail("the gateway closed the connection");
        else if (nowMs() >= deadline || !ready(socket_, false, static_cast<uint32_t>(deadline - nowMs())))
            return fail("no answer to the login");
    }
    const bool sealed = (length[0] | (length[1] << 8)) == HeaderSize + ConnAckSize + SealSize;
    memcpy(reader_.writeAt(), length, LengthSize);
    const Check check = reader_.advance(LengthSize, sealed);
    if (check != Check::Incomplete)
        return fail(std::string("bad frame: ") + checkName(check));
    Header answer;
    if (!sealed)
    {
        expect(FrameType::ERROR, answer);
        return fail("the gateway refused the connection");
    }
    uint16_t capabilities;
    if (!waitFrame(true, settings_.timeoutMs))
        return fail("no answer to the login");
    if (down_.open(reader_.frame(), reader_.size(), version_, answer) != Check::Ok ||
        answer.type != FrameType::CONNACK || answer.cid == 0 ||
        !decodeConnAck(reader_.frame() + SealedDataOffset, answer.dataLength, capabilities, heartbeatMs_) ||
        (capabilities & CAPABILITY_SEALED) == 0)
        return fail("the gateway does not hold the network key");
    reader_.next();
    cid_ = answer.cid;
    if (heartbeatMs_ < 100)
        heartbeatMs_ = 100;
    char id[2 * ClientIdSize + 1];
    for (size_t i = 0; i < ClientIdSize; ++i)
        snprintf(id + 2 * i, 3, "%02X", gatewayId[i]);
    gatewayId_ = std::string("ESP-NM-") + id;
    return true;
}

bool Client::open(const Settings &settings)
{
    close(false);
    settings_ = settings;
    error_.clear();
    retryAfterS_ = 0;
    if (settings_.key.size() < EspNowAuth::MinPskLength || settings_.key.size() > EspNowAuth::MaxPskLength)
        return fail("the network key must have 16 to 64 bytes");
    buffer_.resize(SessionBufferSize);
    reader_.attach(buffer_.data(), buffer_.size());
    if (!dial() || !handshake())
    {
        const std::string why = error_;
        const uint32_t retry = retryAfterS_;
        close(false);
        error_ = why;
        retryAfterS_ = retry;
        return false;
    }
    lastHeardMs_ = lastPingMs_ = nowMs();
    rttMs_ = 0;
    {
        std::lock_guard<std::mutex> guard(sendLock_);
        asked_.clear();
    }
    connected_ = true;
    return true;
}

void Client::close(bool goodbye)
{
    if (goodbye && connected_)
        sendSealed(FrameType::DISCONNECT, nullptr, 0);
    connected_ = false;
    std::lock_guard<std::mutex> guard(sendLock_);
    if (socket_ >= 0)
        ::close(socket_);
    socket_ = -1;
    up_.clear();
    down_.clear();
    buffer_.clear();
    buffer_.shrink_to_fit();
}

bool Client::poll(uint32_t waitMs)
{
    if (!connected_)
        return false;
    // Everything already here, but not for ever: heartbeats must go out too.
    for (int frames = 0; frames < 32; ++frames)
    {
        if (!waitFrame(true, frames == 0 ? waitMs : 0))
            break;
        if (!handleFrame())
            return false;
    }
    if (!connected_)
        return false;
    const uint64_t now = nowMs();
    if (now - lastHeardMs_ > 3ull * heartbeatMs_)
        return fail("the gateway went silent");
    if (now - lastPingMs_ >= heartbeatMs_)
    {
        lastPingMs_ = now;
        if (!sendSealed(FrameType::PING, nullptr, 0, &pingId_))
            return fail("cannot send");
    }
    return true;
}

bool Client::handleFrame()
{
    Header header;
    const Check check = down_.open(reader_.frame(), reader_.size(), version_, header);
    if (check != Check::Ok)
        return fail(std::string("bad frame: ") + checkName(check));
    lastHeardMs_ = nowMs();
    const bool alive = header.cid != cid_ || handleSessionFrame(header, reader_.frame() + SealedDataOffset);
    reader_.next();
    return alive;
}

bool Client::handleSessionFrame(const Header &header, const uint8_t *data)
{
    switch (header.type)
    {
    case FrameType::MESSAGE:
    {
        MessageView view;
        if (!decodeMessage(data, header.dataLength, view))
            return fail("bad message");
        if (onMessage_)
            onMessage_(std::string(view.topic, view.topicLength),
                       std::string(reinterpret_cast<const char *>(view.payload), view.payloadLength), view.retained);
        return connected_;
    }
    case FrameType::PONG:
        if (header.messageId == pingId_)
            rttMs_ = static_cast<uint32_t>(nowMs() - lastPingMs_);
        return true;
    case FrameType::DISCONNECT:
        readRefusal(data, header.dataLength);
        connected_ = false;
        return false;
    case FrameType::ACK:
        answered(header.messageId);
        return true;
    case FrameType::ERROR:
    {
        // REJECTED refuses one request; the session goes on.
        if (header.dataLength == 0 || data[0] != static_cast<uint8_t>(ErrorCode::REJECTED))
            return fail("the gateway reported an error");
        const std::string filter = answered(header.messageId);
        if (!filter.empty() && onRefused_)
            onRefused_(filter);
        return true;
    }
    default:
        return true;
    }
}

bool Client::sendSealed(FrameType type, const uint8_t *data, size_t length, uint16_t *messageId,
                        const char *subscribed)
{
    std::vector<uint8_t> frame(sealedFrameSize(length));
    std::lock_guard<std::mutex> guard(sendLock_);
    if (!connected_ || socket_ < 0)
        return false;
    Header header;
    header.messageId = nextMessageId_++;
    header.type = type;
    header.cid = cid_;
    header.dataLength = static_cast<uint16_t>(length);
    if (messageId != nullptr)
        *messageId = header.messageId;
    if (subscribed != nullptr)
        asked_.emplace_back(header.messageId, subscribed);
    // A frame sent in part, or sealed and not sent, breaks the sequence.
    if (up_.seal(header, version_, data, frame.data(), frame.size()) && sendAll(frame.data(), frame.size()))
        return true;
    connected_ = false;
    return false;
}

bool Client::sendMessage(FrameType type, const char *topic, const uint8_t *payload, size_t length, bool retained)
{
    const size_t topicLength = strlen(topic);
    const size_t size = messageSize(topicLength, length);
    if (size > MaxData)
        return false;
    std::vector<uint8_t> data(size);
    return encodeMessage(retained, topic, topicLength, payload, length, data.data(), data.size()) &&
           sendSealed(type, data.data(), data.size());
}

bool Client::publish(const char *topic, const uint8_t *payload, size_t length, bool retained)
{
    return validPublishTopic(topic, strlen(topic)) &&
           sendMessage(FrameType::MESSAGE, topic, payload, length, retained);
}

bool Client::setLastWill(const char *topic, const uint8_t *payload, size_t length, bool retained)
{
    return validPublishTopic(topic, strlen(topic)) &&
           sendMessage(FrameType::LAST_WILL, topic, payload, length, retained);
}

bool Client::clearLastWill() { return sendMessage(FrameType::LAST_WILL, "", nullptr, 0, false); }

bool Client::subscribe(const char *filter)
{
    const size_t length = strlen(filter);
    return length != 0 && length <= MaxTopicLength &&
           sendSealed(FrameType::SUBSCRIBE, reinterpret_cast<const uint8_t *>(filter), length, nullptr, filter);
}

std::string Client::answered(uint16_t messageId)
{
    std::lock_guard<std::mutex> guard(sendLock_);
    for (size_t i = 0; i < asked_.size(); ++i)
        if (asked_[i].first == messageId)
        {
            const std::string filter = asked_[i].second;
            asked_.erase(asked_.begin() + i);
            return filter;
        }
    return std::string();
}

bool Client::unsubscribe(const char *filter)
{
    const size_t length = strlen(filter);
    return length != 0 && length <= MaxTopicLength &&
           sendSealed(FrameType::UNSUBSCRIBE, reinterpret_cast<const uint8_t *>(filter), length);
}
}
#endif // NM_NETWORK_TCP
