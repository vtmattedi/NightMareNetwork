#pragma once
// The session (spec/links/session.md) over a byte stream: each frame, exactly as
// ESP-NOW sends it, with its length in front (spec/links/tcp.md). No sockets, no RTOS and
// nothing ESP-only beyond mbedTLS, so both ends can use it and a PC can test it
// (tests/host/tcp).
//
//   handshake:  [ length u16 ][ header 10 ][ data ]
//   session:    [ length u16 ][ header 10 ][ counter u32 ][ encrypted data ][ tag 16 ]
//
// All integers are little-endian. "A frame" below includes the 2 length bytes.

#include <NightMare/Features.h>
#if NM_GATEWAY_TCP || NM_NETWORK_TCP
#include <Network/EspNow/NightMareEspNow/Auth.h>
#include <Network/EspNow/NightMareEspNow/Frame.h> // FrameType, ErrorCode
#include <stddef.h>
#include <stdint.h>

namespace NightMare::TcpLink
{
constexpr uint16_t DefaultPort = 7411;
constexpr size_t LengthSize = 2;
constexpr size_t HeaderSize = 10;
constexpr size_t CounterSize = 4;
constexpr size_t TagSize = 16;
constexpr size_t SealSize = CounterSize + TagSize;
constexpr size_t KeySize = 32;
constexpr size_t ClientIdSize = 6;
constexpr size_t MaxData = 8192;
constexpr size_t MaxTopicLength = 192;
// Largest `length` accepted before authentication, and in a session.
constexpr size_t MaxHandshakeLength = 64;
constexpr size_t MaxSessionLength = HeaderSize + MaxData + SealSize;
// Buffer sizes that hold any one frame of each phase.
constexpr size_t HandshakeBufferSize = LengthSize + MaxHandshakeLength;
constexpr size_t SessionBufferSize = LengthSize + MaxSessionLength;
// A direction may use counters below this; the connection closes first.
constexpr uint64_t SequenceLimit = 1ull << 32;

constexpr size_t plainFrameSize(size_t dataLength) { return LengthSize + HeaderSize + dataLength; }
constexpr size_t sealedFrameSize(size_t dataLength) { return plainFrameSize(dataLength) + SealSize; }
// Where a frame's data starts, from the first length byte.
constexpr size_t DataOffset = LengthSize + HeaderSize;
constexpr size_t SealedDataOffset = DataOffset + CounterSize;

// The NM protocol: 1 with a namespace, else 0. The low nibble of a frame's version
// byte; the high one says whether the frame is encrypted (Frame.h).
constexpr uint8_t wireVersion(bool namespaced) { return namespaced ? 1 : 0; }

struct Header
{
    uint16_t messageId = 0;
    FrameType type = FrameType::BEACON;
    uint16_t cid = 0;
    uint16_t dataLength = 0; // of the data itself, without counter and tag
};

enum class Check : uint8_t
{
    Ok,
    Incomplete, // FrameReader: more bytes are needed
    BadLength,  // `length` impossible for this phase, or it disagrees with the header's
    BadVersion,
    Fragmented, // frameIndex/totalFrames other than 0/1
    Forged,     // the tag does not verify (altered, reordered, replayed, wrong key)
    Exhausted,  // the sequence number reached its limit
};
const char *checkName(Check check);

// Whether a `length` field may be read at all: call it before reading or
// allocating the rest of the frame. `sealed` selects the session rules.
Check checkLength(size_t length, bool sealed);

// Checks a complete frame's length and header. `version` is the only NM protocol
// accepted. Does not decrypt.
Check parseHeader(const uint8_t *frame, size_t size, bool sealed, uint8_t version, Header &out);

// Builds a handshake (unencrypted) frame. header.dataLength says how much of
// `data` to take. False if it does not fit in `outSize` or exceeds MaxData.
bool encodePlain(const Header &header, uint8_t version, const uint8_t *data, uint8_t *out, size_t outSize);

// One direction of a session: AES-256-GCM with its own counter, from 1.
class Cipher
{
public:
    Cipher();
    ~Cipher(); // wipes the key
    Cipher(const Cipher &) = delete;
    Cipher &operator=(const Cipher &) = delete;

    bool init(const uint8_t key[KeySize]);
    void clear();

    // Writes sealedFrameSize(header.dataLength) bytes to `out`. `data` may be
    // out + SealedDataOffset, to encrypt in place.
    bool seal(const Header &header, uint8_t version, const uint8_t *data, uint8_t *out, size_t outSize);
    // Verifies and decrypts a complete frame in place; the data is then at
    // frame + SealedDataOffset. TCP keeps order, so the counter must be exactly
    // the next one. Anything but Ok means the connection must close.
    Check open(uint8_t *frame, size_t size, uint8_t version, Header &header);

    uint64_t sequence() const { return sequence_; }
    // Only for testing the limit.
    void setSequence(uint64_t sequence) { sequence_ = sequence; }

private:
    // An mbedtls_gcm_context, or a PSA key id with mbedTLS 4. It is opaque here because its layout depends on
    // how mbedTLS was configured, which only NmTcpCodec.cpp arranges to see.
    static constexpr size_t ContextSize = 512;
    alignas(8) uint8_t context_[ContextSize];
    uint64_t sequence_ = 1;
    bool ready_ = false;
};

// Reassembles frames from a byte stream into a caller's buffer. Read up to
// wanted() bytes into writeAt(), then report them with advance(). The length
// field is validated the moment it is complete, before anything follows it.
class FrameReader
{
public:
    void attach(uint8_t *buffer, size_t capacity)
    {
        buffer_ = buffer;
        capacity_ = capacity;
        used_ = 0;
    }
    uint8_t *writeAt() { return buffer_ + used_; }
    size_t wanted() const;
    // Ok: frame() holds size() bytes; call next() when done with them.
    Check advance(size_t received, bool sealed);
    uint8_t *frame() { return buffer_; }
    size_t size() const { return used_; }
    void next() { used_ = 0; }

private:
    size_t length() const { return static_cast<size_t>(buffer_[0]) | (static_cast<size_t>(buffer_[1]) << 8); }

    uint8_t *buffer_ = nullptr;
    size_t capacity_ = 0;
    size_t used_ = 0;
};

// --- Handshake payloads --------------------------------------------------------

struct Connect
{
    uint64_t clientNonce = 0;
    uint16_t capabilities = 0;
    uint32_t nsTag = 0; // namespaced only; EspNowAuth::namespaceTag()
    uint8_t clientId[ClientIdSize] = {};
};
constexpr size_t connectSize(bool namespaced) { return namespaced ? 20 : 16; }
constexpr size_t ChallengeSize = 14;
constexpr size_t AuthSize = NightMare::EspNowAuth::ProofSize;
constexpr size_t ConnAckSize = 6;

// Writes connectSize(namespaced) bytes.
void encodeConnect(const Connect &connect, bool namespaced, uint8_t *out);
bool decodeConnect(const uint8_t *data, size_t length, bool namespaced, Connect &out);
void encodeChallenge(uint64_t gatewayNonce, const uint8_t gatewayId[ClientIdSize], uint8_t *out);
bool decodeChallenge(const uint8_t *data, size_t length, uint64_t &gatewayNonce, uint8_t gatewayId[ClientIdSize]);
void encodeConnAck(uint16_t capabilities, uint32_t heartbeatMs, uint8_t *out);
bool decodeConnAck(const uint8_t *data, size_t length, uint16_t &capabilities, uint32_t &heartbeatMs);

// Everything derived for one connection. `context` is the ESP-NOW one, with
// clientId and gatewayId in its two MAC fields.
struct SessionSecrets
{
    uint8_t proof[AuthSize];
    uint8_t keyUp[KeySize];   // node to gateway
    uint8_t keyDown[KeySize]; // gateway to node
    ~SessionSecrets();        // wipes itself
};
bool deriveSecrets(const uint8_t *key, size_t keyLength, const NightMare::EspNowAuth::HandshakeContext &context,
                   SessionSecrets &out);

// --- MESSAGE and LAST_WILL -------------------------------------------------------

// [ flags u8 ][ topicLength u8 ][ topic ][ payload ]. Views into the data.
struct MessageView
{
    bool retained = false;
    const char *topic = nullptr;
    size_t topicLength = 0; // 0 in a LAST_WILL clears the will
    const uint8_t *payload = nullptr;
    size_t payloadLength = 0;
};
constexpr size_t messageSize(size_t topicLength, size_t payloadLength) { return 2 + topicLength + payloadLength; }
// False if truncated. The topic is not judged: see validPublishTopic().
bool decodeMessage(const uint8_t *data, size_t length, MessageView &out);
// Writes messageSize() bytes. False if the topic or the whole does not fit the
// link's limits or `outSize`.
bool encodeMessage(bool retained, const char *topic, size_t topicLength, const uint8_t *payload, size_t payloadLength,
                   uint8_t *out, size_t outSize);
// A topic that may be published: 1..MaxTopicLength bytes, no wildcard, no NUL.
bool validPublishTopic(const char *topic, size_t length);
}

#endif // NM_GATEWAY_TCP || NM_NETWORK_TCP
