#include "TcpServer.h"
#if NM_GATEWAY_TCP
#include <Core/Logs.h>
#include <Core/TopicFilter.h>
#ifdef ESP_PLATFORM
#include <lwip/sockets.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <algorithm>
#include <deque>
#include <utility>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace NightMare::TcpLink
{
namespace
{
const char *TAG = "tcpLink";
namespace Auth = NightMare::EspNowAuth;

// Per session and per process() call, so one chatty node cannot hold the
// gateway tick away from everything else.
constexpr size_t FramesPerPass = 16;
constexpr size_t AcceptsPerPass = 4;
// Node names one session is remembered as publishing status for: its own and
// the nodes it hosts.
constexpr size_t MaxNodesPerSession = 16;

bool setNonBlocking(int fd)
{
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool wouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

std::string clientIdText(const uint8_t *id)
{
    char text[18];
    snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", id[0], id[1], id[2], id[3], id[4], id[5]);
    return text;
}

// "<name>/status" -> name.
bool statusNode(const std::string &topic, std::string &name)
{
    if (!NightMare::TopicMatches(topic, "+/status"))
        return false;
    name = topic.substr(0, topic.size() - strlen("/status"));
    return !name.empty();
}
}

struct Server::Session
{
    struct Chunk
    {
        uint8_t *data;
        size_t size;
    };

    int fd = -1;
    std::string ip;
    bool challenged = false;
    bool authenticated = false;
    // Ended: closed and removed by the next reap().
    bool dead = false;
    bool publishWill = false;
    uint64_t openedAtMs = 0;
    uint64_t sessionStartMs = 0;
    uint64_t lastSeenMs = 0;
    uint32_t rxFrames = 0;
    uint16_t cid = 0;
    uint8_t clientId[ClientIdSize] = {};
    Auth::HandshakeContext context = {};
    Cipher up;
    Cipher down;
    FrameReader reader;
    uint8_t handshakeBuffer[HandshakeBufferSize] = {};
    uint8_t *sessionBuffer = nullptr; // from hooks.allocate, once authenticated
    std::deque<Chunk> queue;
    size_t queuedBytes = 0;
    size_t sentOfFirst = 0;
    std::vector<std::string> subscriptions;
    bool hasWill = false;
    Message will;
    std::string name;
    bool namedByWill = false;
    std::vector<std::string> nodes;

    std::string label() const
    {
        std::string text = authenticated ? clientIdText(clientId) : ip;
        return name.empty() ? text : name + " (" + text + ")";
    }

    void addNode(const std::string &node)
    {
        if (std::find(nodes.begin(), nodes.end(), node) == nodes.end() && nodes.size() < MaxNodesPerSession)
            nodes.push_back(node);
    }
};

Server::Server() = default;

Server::~Server()
{
    stop();
    Auth::wipe(key_, sizeof(key_));
}

bool Server::configure(const ServerConfig &config, const ServerHooks &hooks)
{
    if (listening() || config.key == nullptr || config.keyLength < Auth::MinPskLength ||
        config.keyLength > Auth::MaxPskLength || config.nsIdLength > Auth::MaxNamespaceLength ||
        config.maxTopicLength == 0 || config.maxTopicLength > MaxTopicLength ||
        hooks.publish == nullptr || hooks.retained == nullptr || hooks.nowMs == nullptr || hooks.random == nullptr ||
        hooks.allocate == nullptr || hooks.release == nullptr)
        return false;
    config_ = config;
    hooks_ = hooks;
    Auth::wipe(key_, sizeof(key_));
    memcpy(key_, config.key, config.keyLength);
    config_.key = key_;
    memset(nsId_, 0, sizeof(nsId_));
    if (config.nsIdLength > 0)
        memcpy(nsId_, config.nsId, config.nsIdLength);
    config_.nsId = nsId_;
    nsTag_ = Auth::namespaceTag(nsId_, config_.nsIdLength);
    return true;
}

bool Server::start()
{
    if (listening())
        return true;
    if (config_.keyLength == 0)
        return false;
    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0)
    {
        LOG_ERROR(TAG, "No socket for the listener (errno %d)", errno);
        return false;
    }
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(config_.port);
    if (bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        listen(fd, static_cast<int>(MaxPending)) != 0 || !setNonBlocking(fd))
    {
        LOG_ERROR(TAG, "Cannot listen on port %u (errno %d)", (unsigned)config_.port, errno);
        close(fd);
        return false;
    }
    listener_ = fd;
    sessions_.reserve(MaxSessions + MaxPending + 1);
    LOG(TAG, "Listening on port %u (protocol %u, namespace '%s')", (unsigned)config_.port,
        config_.nsIdLength > 0 ? 1u : 0u, nsId_);
    return true;
}

void Server::stop()
{
    for (std::unique_ptr<Session> &session : sessions_)
        destroy(*session);
    sessions_.clear();
    if (listener_ >= 0)
    {
        close(listener_);
        listener_ = -1;
    }
}

void Server::destroy(Session &session)
{
    if (session.fd >= 0)
    {
        close(session.fd);
        session.fd = -1;
    }
    for (Session::Chunk &chunk : session.queue)
        hooks_.release(chunk.data);
    session.queue.clear();
    session.queuedBytes = 0;
    if (session.sessionBuffer != nullptr)
    {
        // It held decrypted traffic.
        Auth::wipe(session.sessionBuffer, SessionBufferSize);
        hooks_.release(session.sessionBuffer);
        session.sessionBuffer = nullptr;
    }
    session.up.clear();
    session.down.clear();
    Auth::wipe(&session.context, sizeof(session.context));
}

uint16_t Server::newMessageId()
{
    const uint16_t id = nextMessageId_++;
    if (nextMessageId_ == 0)
        nextMessageId_ = 1;
    return id;
}

// --- Sending ---------------------------------------------------------------------

// Room for one more frame, or null after ending a session that is not keeping up.
uint8_t *Server::reserve(Session &session, size_t size)
{
    if (session.queuedBytes + size > config_.sendQueueLimit)
    {
        end(session, "not reading, its send queue is full", true);
        return nullptr;
    }
    uint8_t *memory = static_cast<uint8_t *>(hooks_.allocate(size));
    if (memory == nullptr)
        end(session, "out of memory", true);
    return memory;
}

void Server::push(Session &session, uint8_t *frame, size_t size)
{
    session.queue.push_back({frame, size});
    session.queuedBytes += size;
    flush(session);
}

// Writes what the socket will take right now.
void Server::flush(Session &session)
{
    while (session.fd >= 0 && !session.queue.empty())
    {
        const Session::Chunk chunk = session.queue.front();
        const int sent = static_cast<int>(::send(session.fd, chunk.data + session.sentOfFirst,
                                                 chunk.size - session.sentOfFirst, MSG_DONTWAIT | MSG_NOSIGNAL));
        if (sent < 0)
        {
            if (!wouldBlock() && errno != ENOMEM && errno != ENOBUFS)
                end(session, "send failed", true);
            return;
        }
        if (sent == 0)
            return;
        session.sentOfFirst += static_cast<size_t>(sent);
        if (session.sentOfFirst < chunk.size)
            return;
        session.sentOfFirst = 0;
        session.queuedBytes -= chunk.size;
        hooks_.release(chunk.data);
        session.queue.pop_front();
    }
}

bool Server::sendFrame(Session &session, FrameType type, uint16_t messageId, const uint8_t *data, size_t length)
{
    if (session.dead)
        return false;
    const bool sealed = session.authenticated;
    const size_t size = sealed ? sealedFrameSize(length) : plainFrameSize(length);
    uint8_t *frame = reserve(session, size);
    if (frame == nullptr)
        return false;
    Header header;
    header.messageId = messageId;
    header.type = type;
    header.cid = sealed ? session.cid : 0;
    header.dataLength = static_cast<uint16_t>(length);
    const bool ok = sealed ? session.down.seal(header, version(), data, frame, size)
                           : encodePlain(header, version(), data, frame, size);
    if (!ok)
    {
        hooks_.release(frame);
        end(session, "could not encrypt", true);
        return false;
    }
    push(session, frame, size);
    return true;
}

void Server::sendError(Session &session, uint16_t messageId, ErrorCode code)
{
    const uint8_t payload = static_cast<uint8_t>(code);
    sendFrame(session, FrameType::ERROR, messageId, &payload, sizeof(payload));
    if (code != ErrorCode::REJECTED)
        end(session,
            code == ErrorCode::AUTH_FAILED       ? "authentication failed"
            : code == ErrorCode::INVALID_SESSION ? "wrong cid"
                                                 : "invalid frame",
            true);
}

bool Server::sendReason(Session &session, FrameType type, uint16_t messageId, LinkReason reason, uint16_t retryAfterS)
{
    const uint8_t data[3] = {static_cast<uint8_t>(reason), static_cast<uint8_t>(retryAfterS),
                             static_cast<uint8_t>(retryAfterS >> 8)};
    return sendFrame(session, type, messageId, data, sizeof(data));
}

void Server::refuse(Session &session, uint16_t messageId, LinkReason reason, uint16_t retryAfterS)
{
    sendReason(session, FrameType::BUSY, messageId, reason, retryAfterS);
}

bool Server::sendMessage(Session &session, const Message &message, bool retained)
{
    if (session.dead || !session.authenticated || !validPublishTopic(message.topic.data(), message.topic.size()))
        return false;
    const size_t length = messageSize(message.topic.size(), message.payload.size());
    if (length > MaxData)
    {
        LOG_WARNING(TAG, "'%s' (%u B) does not fit a TCP frame, not sent to %s", message.topic.c_str(),
                    (unsigned)message.payload.size(), session.label().c_str());
        return false;
    }
    const size_t size = sealedFrameSize(length);
    uint8_t *frame = reserve(session, size);
    if (frame == nullptr)
        return false;
    Header header;
    header.messageId = newMessageId();
    header.type = FrameType::MESSAGE;
    header.cid = session.cid;
    header.dataLength = static_cast<uint16_t>(length);
    uint8_t *data = frame + SealedDataOffset;
    if (!encodeMessage(retained, message.topic.data(), message.topic.size(), message.payload.data(),
                       message.payload.size(), data, length) ||
        !session.down.seal(header, version(), data, frame, size))
    {
        hooks_.release(frame);
        end(session, "could not encrypt", true);
        return false;
    }
    push(session, frame, size);
    if (hooks_.delivered != nullptr)
        hooks_.delivered();
    return true;
}

bool Server::deliver(const Message &message, const void *except)
{
    bool any = false;
    for (std::unique_ptr<Session> &session : sessions_)
    {
        if (session.get() == except || session->dead || !session->authenticated)
            continue;
        for (const std::string &filter : session->subscriptions)
        {
            if (NightMare::TopicMatches(message.topic, filter))
            {
                any = sendMessage(*session, message, false) || any;
                break;
            }
        }
    }
    return any;
}

// --- Ending ----------------------------------------------------------------------

// Marks only: the session is removed by reap(), so this is safe while the
// session list is being walked.
void Server::end(Session &session, const char *reason, bool publishWill)
{
    if (session.dead)
        return;
    session.dead = true;
    session.publishWill = publishWill && session.authenticated && session.hasWill;
    if (session.authenticated)
        LOG(TAG, "client disconnected: %s cid=%u (%s)", session.label().c_str(), (unsigned)session.cid, reason);
    else
        LOG_DEBUG(TAG, "connection from %s closed: %s", session.ip.c_str(), reason);
}

void Server::reap()
{
    // Publishing a will can end another session (a full send queue), hence the
    // restart after each one.
    for (size_t i = 0; i < sessions_.size();)
    {
        if (!sessions_[i]->dead)
        {
            ++i;
            continue;
        }
        std::unique_ptr<Session> session = std::move(sessions_[i]);
        sessions_.erase(sessions_.begin() + i);
        // Best effort for a last ERROR.
        flush(*session);
        const bool publishWill = session->publishWill;
        destroy(*session);
        if (publishWill)
            hooks_.publish(session.get(), std::move(session->will));
        i = 0;
    }
}

void Server::expire()
{
    const uint64_t now = hooks_.nowMs();
    for (std::unique_ptr<Session> &session : sessions_)
    {
        if (session->dead)
            continue;
        if (!session->authenticated)
        {
            if (now - session->openedAtMs >= HandshakeTimeoutMs)
                end(*session, "did not authenticate in time", false);
        }
        else if (now - session->lastSeenMs >= 4ull * config_.heartbeatMs)
        {
            end(*session, "silent for 4 heartbeats", true);
        }
    }
}

void Server::publishWills()
{
    // Sessions that already ended publish theirs first.
    reap();
    for (size_t i = 0; i < sessions_.size(); ++i)
    {
        Session &session = *sessions_[i];
        if (session.dead || !session.authenticated || !session.hasWill)
            continue;
        session.hasWill = false;
        Message will = std::move(session.will);
        session.will = Message();
        hooks_.publish(&session, std::move(will));
    }
    reap();
}

void Server::goodbye(LinkReason reason, uint16_t retryAfterS)
{
    if (!listening())
        return;
    close(listener_);
    listener_ = -1;
    publishWills();

    for (std::unique_ptr<Session> &session : sessions_)
    {
        if (session->dead)
            continue;
        if (session->authenticated)
        {
            sendReason(*session, FrameType::DISCONNECT, newMessageId(), reason, retryAfterS);
            LOG(TAG, "client disconnected: %s cid=%u (gateway %s)", session->label().c_str(), (unsigned)session->cid,
                NightMare::linkReasonName(static_cast<uint8_t>(reason)));
        }
        else
        {
            refuse(*session, 0, reason, retryAfterS);
        }
    }

    // Each connection: send what is queued, close our direction, then read
    // until the node closes its own. Closing with input unread would reset the
    // connection and could take the goodbye with it.
    const uint64_t deadline = hooks_.nowMs() + GoodbyeTimeoutMs;
    for (;;)
    {
        fd_set readable;
        fd_set writable;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        int highest = -1;
        for (std::unique_ptr<Session> &session : sessions_)
        {
            if (session->fd < 0)
                continue;
            if (!session->dead)
                flush(*session);
            if (!session->dead && !session->queue.empty())
            {
                FD_SET(session->fd, &writable);
            }
            else
            {
                shutdown(session->fd, SHUT_WR);
                uint8_t discard[64];
                int received;
                do
                    received = static_cast<int>(recv(session->fd, discard, sizeof(discard), MSG_DONTWAIT));
                while (received > 0 && hooks_.nowMs() < deadline);
                if (received == 0 || (received < 0 && !wouldBlock()))
                {
                    close(session->fd);
                    session->fd = -1;
                    continue;
                }
                FD_SET(session->fd, &readable);
            }
            highest = std::max(highest, session->fd);
        }
        if (highest < 0 || hooks_.nowMs() >= deadline)
            break;
        timeval wait = {};
        wait.tv_usec = 20000;
        select(highest + 1, &readable, &writable, nullptr, &wait);
    }
    stop();
}

// --- Receiving -------------------------------------------------------------------

void Server::acceptNew()
{
    for (size_t accepted = 0; accepted < AcceptsPerPass; ++accepted)
    {
        sockaddr_in peer = {};
        socklen_t peerSize = sizeof(peer);
        const int fd = accept(listener_, reinterpret_cast<sockaddr *>(&peer), &peerSize);
        if (fd < 0)
            return;

        size_t pending = 0;
        Session *oldest = nullptr;
        Session *oldestSilent = nullptr; // has not even sent CONNECT
        for (std::unique_ptr<Session> &session : sessions_)
        {
            if (session->dead || session->authenticated)
                continue;
            pending++;
            if (oldest == nullptr)
                oldest = session.get();
            if (oldestSilent == nullptr && !session->challenged)
                oldestSilent = session.get();
        }
        if (pending >= MaxPending)
        {
            end(*(oldestSilent != nullptr ? oldestSilent : oldest), "too many unauthenticated connections", false);
            reap();
        }

        std::unique_ptr<Session> session(new Session());
        session->fd = fd;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        session->ip = ip;
        session->openedAtMs = hooks_.nowMs();
        session->reader.attach(session->handshakeBuffer, sizeof(session->handshakeBuffer));
        if (!setNonBlocking(fd))
        {
            destroy(*session);
            continue;
        }
        const int on = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        sessions_.push_back(std::move(session));
    }
}

// True if it stopped at the per-pass limit.
bool Server::receive(Session &session)
{
    size_t frames = 0;
    while (!session.dead)
    {
        if (frames >= FramesPerPass)
            return true;
        const int received = static_cast<int>(
            recv(session.fd, session.reader.writeAt(), session.reader.wanted(), MSG_DONTWAIT));
        if (received == 0)
        {
            end(session, "connection closed", true);
            break;
        }
        if (received < 0)
        {
            if (!wouldBlock())
                end(session, "connection lost", true);
            break;
        }
        const Check check = session.reader.advance(static_cast<size_t>(received), session.authenticated);
        if (check == Check::Incomplete)
            continue;
        if (check != Check::Ok)
        {
            end(session, checkName(check), true);
            break;
        }
        frames++;
        if (!session.authenticated)
        {
            handleHandshake(session);
            // authenticate() has already moved the reader to the session buffer.
            if (!session.authenticated)
                session.reader.next();
        }
        else
        {
            handleSession(session);
            session.reader.next();
        }
    }
    return false;
}

bool Server::process()
{
    if (!listening())
        return false;
    acceptNew();
    bool more = false;
    for (size_t i = 0; i < sessions_.size(); ++i)
    {
        Session &session = *sessions_[i];
        if (!session.dead)
            flush(session);
        if (!session.dead)
            more = receive(session) || more;
    }
    expire();
    reap();
    return more;
}

void Server::handleHandshake(Session &session)
{
    Header header;
    const Check check = parseHeader(session.reader.frame(), session.reader.size(), false, version(), header);
    if (check != Check::Ok)
    {
        end(session, checkName(check), false);
        return;
    }
    const uint8_t *data = session.reader.frame() + DataOffset;
    if (header.cid != 0)
    {
        end(session, "cid in a handshake frame", false);
        return;
    }

    if (!session.challenged)
    {
        const bool namespaced = config_.nsIdLength > 0;
        Connect connect;
        if (header.type != FrameType::CONNECT || !decodeConnect(data, header.dataLength, namespaced, connect))
        {
            end(session, "expected CONNECT", false);
            return;
        }
        // No answer, as over the radio: the client sees the connection close.
        if (namespaced && connect.nsTag != nsTag_)
        {
            LOG(TAG, "client refused: %s from %s is in another namespace", clientIdText(connect.clientId).c_str(),
                session.ip.c_str());
            end(session, "another namespace", false);
            return;
        }
        if ((connect.capabilities & CAPABILITY_SEALED) == 0)
        {
            end(session, "client cannot encrypt", false);
            return;
        }
        Auth::setNamespace(session.context, nsId_, config_.nsIdLength);
        memcpy(session.clientId, connect.clientId, ClientIdSize);
        memcpy(session.context.clientMac, connect.clientId, ClientIdSize);
        memcpy(session.context.gatewayMac, config_.gatewayId, ClientIdSize);
        session.context.clientNonce = connect.clientNonce;
        hooks_.random(&session.context.gatewayNonce, sizeof(session.context.gatewayNonce));
        session.challenged = true;

        uint8_t challenge[ChallengeSize];
        encodeChallenge(session.context.gatewayNonce, config_.gatewayId, challenge);
        sendFrame(session, FrameType::CHALLENGE, header.messageId, challenge, sizeof(challenge));
        return;
    }

    if (header.type != FrameType::AUTH || header.dataLength != AuthSize)
    {
        end(session, "expected AUTH", false);
        return;
    }
    authenticate(session, header.messageId);
}

void Server::authenticate(Session &session, uint16_t messageId)
{
    SessionSecrets secrets;
    const uint8_t *proof = session.reader.frame() + DataOffset;
    if (!deriveSecrets(key_, config_.keyLength, session.context, secrets) ||
        !Auth::constantTimeEqual(secrets.proof, proof, AuthSize))
    {
        LOG(TAG, "client auth failed: %s from %s (wrong network key?)", clientIdText(session.clientId).c_str(),
            session.ip.c_str());
        sendError(session, messageId, ErrorCode::AUTH_FAILED);
        return;
    }

    size_t others = 0;
    bool replacing = false;
    for (std::unique_ptr<Session> &other : sessions_)
        if (other.get() != &session && other->authenticated && !other->dead)
        {
            if (memcmp(other->clientId, session.clientId, ClientIdSize) != 0)
                others++;
            else
                replacing = true;
        }
    // A node replacing its own session never needs room.
    const bool room = others < MaxSessions && (replacing || hooks_.room == nullptr || hooks_.room());
    uint8_t *buffer = room ? static_cast<uint8_t *>(hooks_.allocate(SessionBufferSize)) : nullptr;
    if (buffer == nullptr || !session.up.init(secrets.keyUp) || !session.down.init(secrets.keyDown))
    {
        if (buffer != nullptr)
            hooks_.release(buffer);
        LOG_WARNING(TAG, "%s refused: %s", clientIdText(session.clientId).c_str(),
                    room ? "out of memory" : "session table full");
        if (room)
            refuse(session, messageId, LinkReason::UNSPECIFIED, 5);
        else
            refuse(session, messageId, LinkReason::SESSIONS_FULL, FullRetryAfterS);
        end(session, "refused", false);
        return;
    }
    session.sessionBuffer = buffer;

    // The same node again: the old session goes, without its will. One that
    // had already ended by itself publishes its will first, so it cannot
    // arrive after the new session's "online".
    for (size_t i = 0; i < sessions_.size(); ++i)
    {
        Session &other = *sessions_[i];
        if (&other == &session || !other.authenticated ||
            memcmp(other.clientId, session.clientId, ClientIdSize) != 0)
            continue;
        if (!other.dead)
            end(other, "replaced by a new connection", false);
        else if (other.publishWill)
        {
            other.publishWill = false;
            hooks_.publish(&other, other.will);
        }
    }

    session.authenticated = true;
    session.cid = nextCid_++;
    if (nextCid_ == 0)
        nextCid_ = 1;
    session.sessionStartMs = session.lastSeenMs = hooks_.nowMs();
    Auth::wipe(&session.context, sizeof(session.context));

    uint8_t ack[ConnAckSize];
    encodeConnAck(CAPABILITY_SEALED, config_.heartbeatMs, ack);
    sendFrame(session, FrameType::CONNACK, messageId, ack, sizeof(ack));
    session.reader.attach(session.sessionBuffer, SessionBufferSize);
    LOG(TAG, "client connected: %s from %s cid=%u", clientIdText(session.clientId).c_str(), session.ip.c_str(),
        (unsigned)session.cid);
}

void Server::handleSession(Session &session)
{
    Header header;
    const Check check = session.up.open(session.reader.frame(), session.reader.size(), version(), header);
    if (check != Check::Ok)
    {
        // No reply: whoever sent it has not shown it holds the key.
        end(session, checkName(check), true);
        return;
    }
    session.lastSeenMs = hooks_.nowMs();
    session.rxFrames++;
    if (header.cid != session.cid)
    {
        sendError(session, header.messageId, ErrorCode::INVALID_SESSION);
        return;
    }

    const uint8_t *data = session.reader.frame() + SealedDataOffset;
    switch (header.type)
    {
    case FrameType::PING:
        sendFrame(session, FrameType::PONG, header.messageId, nullptr, 0);
        break;
    case FrameType::DISCONNECT:
        end(session, "said goodbye", false);
        break;
    case FrameType::SUBSCRIBE:
        handleSubscribe(session, header, data);
        break;
    case FrameType::UNSUBSCRIBE:
    {
        const std::string filter(reinterpret_cast<const char *>(data), header.dataLength);
        session.subscriptions.erase(std::remove(session.subscriptions.begin(), session.subscriptions.end(), filter),
                                    session.subscriptions.end());
        // Removing a filter that is not there is success.
        sendFrame(session, FrameType::ACK, header.messageId, nullptr, 0);
        break;
    }
    case FrameType::MESSAGE:
        handlePublish(session, header, data);
        break;
    case FrameType::LAST_WILL:
        handleLastWill(session, header, data);
        break;
    case FrameType::PONG:
    case FrameType::ACK:
    case FrameType::ERROR:
        break; // nothing on the gateway waits for these
    default:
        sendError(session, header.messageId, ErrorCode::INVALID_FRAME);
        break;
    }
}

void Server::handleSubscribe(Session &session, const Header &header, const uint8_t *data)
{
    const std::string filter(reinterpret_cast<const char *>(data), header.dataLength);
    const bool valid = filter.find('\0') == std::string::npos && NightMare::ValidTopicFilter(filter.c_str());
    const bool known = valid && std::find(session.subscriptions.begin(), session.subscriptions.end(), filter) !=
                                    session.subscriptions.end();
    if (!valid || (!known && session.subscriptions.size() >= MaxSubscriptions))
    {
        LOG_WARNING(TAG, "%s: SUBSCRIBE refused, %s", session.label().c_str(),
                    valid ? "subscription table full" : "invalid filter");
        sendError(session, header.messageId, ErrorCode::REJECTED);
        return;
    }
    if (!known)
        session.subscriptions.push_back(filter);
    sendFrame(session, FrameType::ACK, header.messageId, nullptr, 0);

    std::vector<Message> retained;
    hooks_.retained(filter, retained);
    for (const Message &message : retained)
    {
        if (session.dead)
            break;
        sendMessage(session, message, true);
    }
}

void Server::handlePublish(Session &session, const Header &header, const uint8_t *data)
{
    MessageView view;
    if (!decodeMessage(data, header.dataLength, view))
    {
        sendError(session, header.messageId, ErrorCode::INVALID_FRAME);
        return;
    }
    if (view.topicLength > config_.maxTopicLength)
    {
        LOG_WARNING(TAG, "%s: publish dropped, a %u byte topic does not fit (at most %u)", session.label().c_str(),
                    (unsigned)view.topicLength, (unsigned)config_.maxTopicLength);
        return;
    }
    if (!validPublishTopic(view.topic, view.topicLength))
    {
        sendError(session, header.messageId, ErrorCode::INVALID_FRAME);
        return;
    }
    Message message;
    message.topic.assign(view.topic, view.topicLength);
    message.payload.assign(view.payload, view.payload + view.payloadLength);
    message.persistent = view.retained;

    std::string node;
    if (statusNode(message.topic, node))
    {
        session.addNode(node);
        // The will names the node itself; a host also publishes the status of
        // the nodes it hosts.
        if (!session.namedByWill && session.name.empty())
            session.name = node;
    }
    hooks_.publish(&session, std::move(message));
}

void Server::handleLastWill(Session &session, const Header &header, const uint8_t *data)
{
    MessageView view;
    if (!decodeMessage(data, header.dataLength, view))
    {
        sendError(session, header.messageId, ErrorCode::INVALID_FRAME);
        return;
    }
    if (view.topicLength == 0)
    {
        session.hasWill = false;
        session.will = Message();
        sendFrame(session, FrameType::ACK, header.messageId, nullptr, 0);
        return;
    }
    if (view.topicLength > config_.maxTopicLength || !validPublishTopic(view.topic, view.topicLength))
    {
        LOG_WARNING(TAG, "%s: Last Will refused, invalid topic", session.label().c_str());
        sendError(session, header.messageId, ErrorCode::REJECTED);
        return;
    }
    session.will = Message();
    session.will.topic.assign(view.topic, view.topicLength);
    session.will.payload.assign(view.payload, view.payload + view.payloadLength);
    session.will.persistent = view.retained;
    session.hasWill = true;
    std::string node;
    if (statusNode(session.will.topic, node))
    {
        session.name = node;
        session.namedByWill = true;
        session.addNode(node);
    }
    sendFrame(session, FrameType::ACK, header.messageId, nullptr, 0);
}

// --- Views -----------------------------------------------------------------------

size_t Server::sessionCount() const
{
    size_t count = 0;
    for (const std::unique_ptr<Session> &session : sessions_)
        count += session->authenticated && !session->dead;
    return count;
}

size_t Server::subscriberCount() const
{
    size_t count = 0;
    for (const std::unique_ptr<Session> &session : sessions_)
        count += session->authenticated && !session->dead && !session->subscriptions.empty();
    return count;
}

bool Server::hasNode(const std::string &name) const
{
    for (const std::unique_ptr<Session> &session : sessions_)
        if (session->authenticated && !session->dead &&
            std::find(session->nodes.begin(), session->nodes.end(), name) != session->nodes.end())
            return true;
    return false;
}

void Server::filters(std::vector<std::string> &out) const
{
    for (const std::unique_ptr<Session> &session : sessions_)
        if (session->authenticated && !session->dead)
            out.insert(out.end(), session->subscriptions.begin(), session->subscriptions.end());
}

void Server::snapshot(std::vector<SessionInfo> &out) const
{
    for (const std::unique_ptr<Session> &session : sessions_)
    {
        if (!session->authenticated || session->dead)
            continue;
        SessionInfo info;
        memcpy(info.clientId, session->clientId, ClientIdSize);
        info.cid = session->cid;
        info.name = session->name;
        info.ip = session->ip;
        info.subscriptions = session->subscriptions.size();
        info.hasLastWill = session->hasWill;
        info.lastWill = session->will;
        info.sessionStartMs = session->sessionStartMs;
        info.lastSeenMs = session->lastSeenMs;
        info.rxFrames = session->rxFrames;
        info.queuedBytes = session->queuedBytes;
        out.push_back(std::move(info));
    }
}
}

#endif // NM_GATEWAY_TCP
