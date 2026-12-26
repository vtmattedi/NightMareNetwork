#pragma once
#include <stdint.h>
#include <stddef.h>

// The session every link to a gateway carries (spec/links/session.md): header,
// frame types, login payloads. ESP-NOW sends one frame per packet; TCP puts a
// length in front of each. This file is shared by the gateway and its clients.
//
// Every multi-byte field is little-endian (both ends are ESP32s and the structs
// are packed, so the wire is simply the in-memory layout).

namespace NightMare
{
    // Low nibble of FrameHeader::version.
    // 0: the legacy contract, spoken by a node with an EMPTY namespace.
    // 1: the namespaced handshake (CONNECT carries nsTag + clientMac, and every
    //    derivation binds the namespace ID), spoken by a node with a namespace.
    // A node speaks exactly one of them, chosen at init from its namespace with
    // setActiveProtocolVersion(); frames of the other version are invalid.
    constexpr uint8_t NM_PROTOCOL_VERSION = 0;
    constexpr uint8_t NM_PROTOCOL_VERSION_NS = 1;

    // High nibble of FrameHeader::version. V1 is a readable frame: the login,
    // beacons and, over the radio only, a session with older firmware.
    enum class EspNowFrameVersion : uint8_t
    {
        V1 = 0, // 250-byte ESP-NOW payload
        V2 = 1, // 1470-byte ESP-NOW payload -- capability only, not sent or accepted yet
        // 2 was the TCP link's own framing. Not used again.
        SEALED = 3, // a session frame, encrypted by us: see Seal.h
    };

    constexpr uint8_t makeVersion(uint8_t espNowVersion, uint8_t nmVersion)
    {
        return static_cast<uint8_t>(((espNowVersion & 0x0F) << 4) | (nmVersion & 0x0F));
    }

    constexpr uint8_t espNowVersion(uint8_t version)
    {
        return static_cast<uint8_t>((version >> 4) & 0x0F);
    }

    constexpr uint8_t nmProtocolVersion(uint8_t version)
    {
        return static_cast<uint8_t>(version & 0x0F);
    }

    // The NM protocol this node speaks (default NM_PROTOCOL_VERSION, legacy). Set
    // once, before any frame is built or validated: a plain byte, not a lock.
    // Anything but 0 or 1 is refused (false, unchanged).
    bool setActiveProtocolVersion(uint8_t nmVersion);
    uint8_t activeProtocolVersion();

    // What this node puts on the wire.
    uint8_t currentFrameVersion();

    enum class FrameType : uint8_t
    {
        BEACON = 0,

        CONNECT = 1,
        CHALLENGE = 2,
        AUTH = 3,
        CONNACK = 4,
        DISCONNECT = 5,

        PING = 6,
        PONG = 7,

        SUBSCRIBE = 8,
        UNSUBSCRIBE = 9,
        MESSAGE = 10,
        LAST_WILL = 11,

        ACK = 12,
        ERROR = 13,

        // Reserved for trusted relays (R1), not implemented. Envelope: data =
        // [clientMac:6][one inner frame: header + data], so it carries at most
        // MaxFrameDataSize - 6 bytes of inner frame. A node that does not
        // support it answers a live session with ERROR UNSUPPORTED_VERSION and
        // everyone else with silence; validateFrame() reports it as
        // UNSUPPORTED_TYPE and never lets it reach payload handling.
        FORWARD = 14,

        // Gateway to node: "I hear you but cannot serve you now". Answers a
        // CONNECT (or the AUTH that followed it) in plaintext with cid 0, data
        // BusyPayload. Never ends a session.
        BUSY = 15,
    };

    struct FrameHeader // 10 bytes
    {
        uint16_t messageId;  // request/response correlation; fragments of one MESSAGE share it
        uint8_t version;     // high nibble EspNowFrameVersion, low nibble NM protocol version
        uint8_t type;        // FrameType
        uint16_t cid;        // 0 = no session (handshake); otherwise the gateway-assigned session
        uint8_t frameIndex;  // 0..totalFrames-1
        uint8_t totalFrames; // 1 for everything but a fragmented MESSAGE
        uint16_t length;     // bytes of data after the header
    } __attribute__((packed));
    static_assert(sizeof(FrameHeader) == 10, "FrameHeader must stay 10 bytes");

    constexpr size_t FrameHeaderSize = sizeof(FrameHeader);
    constexpr size_t MaxPacketSizeV1 = 250;
    constexpr size_t MaxPacketSizeV2 = 1470;
    constexpr size_t MaxFrameDataSize = MaxPacketSizeV1 - FrameHeaderSize;   // 240
    constexpr size_t MaxFrameDataSizeV2 = MaxPacketSizeV2 - FrameHeaderSize; // 1460
    // A MESSAGE may use every fragment the uint8_t header fields allow: up to
    // 255 frames, 255 * 240 bytes at V1.

    struct Frame
    {
        FrameHeader header;
        uint8_t data[MaxFrameDataSize];
    } __attribute__((packed));

    // --- Handshake payloads -------------------------------------------------

    // Capability bits, CONNECT and CONNACK. None is defined for use yet: V2
    // framing and relaying are reserved here and never advertised until they
    // have a runtime.
    enum Capability : uint16_t
    {
        CAPABILITY_FRAME_V2 = 1u << 0,
        CAPABILITY_RELAY = 1u << 1, // reserved: the peer can carry FORWARD frames for others
        // CONNECT: this client seals its session (Seal.h). CONNACK: so do we.
        CAPABILITY_SEALED = 1u << 2,
    };

    struct ConnectPayload // NM protocol 0, client -> gateway, cid 0
    {
        uint64_t clientNonce;
        uint16_t capabilities;
    } __attribute__((packed));
    static_assert(sizeof(ConnectPayload) == 10, "protocol 0 CONNECT must stay 10 bytes");
    // What a client that seals sends without a namespace: its id as well, so
    // that a CONNECT reads the same on every link.
    struct ConnectPayloadV0Id
    {
        uint64_t clientNonce;
        uint16_t capabilities;
        uint8_t clientMac[6];
    } __attribute__((packed));
    static_assert(sizeof(ConnectPayloadV0Id) == 16, "protocol 0 CONNECT with an id must stay 16 bytes");

    // NM protocol 1: the v0 fields, then the namespace hint and the client MAC.
    // nsTag is first4(SHA-256(nsId)); its wire bytes are the digest bytes (the
    // little-endian encoding of the uint32). clientMac is the MAC the proof and
    // LMK are bound to. Until relays exist the gateway requires it to equal the
    // radio sender address and ignores the CONNECT otherwise.
    struct ConnectPayloadV1
    {
        uint64_t clientNonce;
        uint16_t capabilities;
        uint32_t nsTag;
        uint8_t clientMac[6];
    } __attribute__((packed));
    static_assert(sizeof(ConnectPayloadV1) == 20, "protocol 1 CONNECT must be 20 bytes");
    static_assert(offsetof(ConnectPayloadV1, nsTag) == 10 && offsetof(ConnectPayloadV1, clientMac) == 14,
                  "protocol 1 CONNECT layout: nonce 0, caps 8, nsTag 10, clientMac 14");

    // gateway -> client, cid 0, messageId echoes the CONNECT. Older firmware
    // gets, and sends, the nonce alone.
    struct ChallengePayload
    {
        uint64_t gatewayNonce;
        uint8_t gatewayMac[6];
    } __attribute__((packed));
    static_assert(sizeof(ChallengePayload) == 14, "CHALLENGE must stay 14 bytes");
    constexpr size_t OldChallengeSize = 8;

    constexpr size_t AuthProofSize = 16;
    struct AuthPayload // client -> gateway, cid 0
    {
        uint8_t proof[AuthProofSize];
    } __attribute__((packed));

    struct ConnAckPayload // gateway -> client, header.cid = the new session's cid
    {
        uint16_t capabilities;
        uint32_t heartbeatMs;
    } __attribute__((packed));

    // --- Goodbye and busy -----------------------------------------------------

    // Why a gateway ends a session (DISCONNECT) or will not start one (BUSY).
    // A receiver treats a value it does not know like UNSPECIFIED.
    enum class LinkReason : uint8_t
    {
        UNSPECIFIED = 0,
        DOWNLINK_OFF = 1, // the gateway is turning this link off
        RESTARTING = 2,   // reboot, firmware update
        STOPPING = 3,     // the whole gateway service is stopping
        SESSIONS_FULL = 4,
    };
    const char *linkReasonName(uint8_t reason);

    struct BusyPayload // BUSY, gateway -> client, cid 0, messageId echoes CONNECT or AUTH
    {
        uint8_t reason;        // LinkReason
        uint16_t retryAfterS;  // leave this gateway alone for this long
    } __attribute__((packed));
    static_assert(sizeof(BusyPayload) == 3, "BUSY must stay 3 bytes");

    constexpr size_t GoodbyeTagSize = 8;
    // DISCONNECT from the gateway, header.cid = the session it ends, carries what
    // BUSY does. A DISCONNECT from a client has no data. Older firmware gets this
    // longer one: its radio cannot tell whether a frame arrived encrypted, so the
    // tag (EspNowAuth::goodbyeTag) proves it comes from the gateway of its session.
    struct GoodbyePayload
    {
        uint8_t reason; // LinkReason
        uint16_t retryAfterS;
        uint8_t tag[GoodbyeTagSize];
    } __attribute__((packed));
    static_assert(sizeof(GoodbyePayload) == 11, "gateway DISCONNECT must stay 11 bytes");

    // ERROR payload: one byte.
    enum class ErrorCode : uint8_t
    {
        AUTH_FAILED = 1,
        UNSUPPORTED_VERSION = 2,
        INVALID_SESSION = 3, // cid unknown/stale for this sender: start a new handshake
        INVALID_FRAME = 4,
        NOT_CONNECTED = 5,   // session exists but has not finished securing
        REJECTED = 6,        // a well-formed request refused (e.g. subscription table full)
    };

    // --- Validation ---------------------------------------------------------

    enum class FrameCheck : uint8_t
    {
        OK,
        TOO_SHORT,            // fewer bytes than a header
        BAD_LENGTH,           // header.length disagrees with the bytes received
        UNSUPPORTED_FRAMING,  // ESP-NOW framing version this build does not run
        UNSUPPORTED_PROTOCOL, // NM protocol version other than activeProtocolVersion()
        UNKNOWN_TYPE,
        UNSUPPORTED_TYPE,     // reserved type with no runtime yet (FORWARD)
        BAD_FRAGMENT,         // totalFrames 0, frameIndex out of range, or fragments on a non-MESSAGE
        BAD_CID,              // cid 0 where a session is required, or the reverse
        BAD_PAYLOAD,          // wrong payload size for a fixed-size type
    };

    const char *frameTypeName(uint8_t type);
    const char *frameCheckName(FrameCheck check);

    // A sealed frame that passes validateFrame() has only a plausible header. Its
    // data means nothing until EspNowSeal::Opener has opened it.
    inline bool isSealed(const FrameHeader &header)
    {
        return espNowVersion(header.version) == static_cast<uint8_t>(EspNowFrameVersion::SEALED);
    }

    // Every received packet goes through this before anything reads its payload.
    FrameCheck validateFrame(const uint8_t *data, size_t length);

    // validateFrame(), then copies the header and data out. `out` is untouched
    // unless the result is OK.
    FrameCheck decodeFrame(Frame &out, const uint8_t *data, size_t length);

    // Header for this node's active protocol version. Fails (false) if length does not fit a
    // V1 frame.
    bool makeFrame(Frame &out, FrameType type, uint16_t messageId, uint16_t cid,
                   const void *data = nullptr, size_t length = 0,
                   uint8_t frameIndex = 0, uint8_t totalFrames = 1);

    // Bytes to hand to esp_now_send() for a frame built above.
    inline size_t frameSize(const Frame &frame) { return FrameHeaderSize + frame.header.length; }

    // Broadcast, plaintext, cid 0. Data:
    // [count][EspNowFrameVersion...][idLength][gatewayId][bootGeneration:8].
    // The boot generation is created inside NMNW once per boot. It lets an
    // already-connected client notice that its exact gateway restarted.
    Frame beaconFrame(const char *gatewayId = nullptr);
    // Whether a beacon's data lists `version`.
    bool beaconSupports(const Frame &beacon, EspNowFrameVersion version);
    // Optional stable gateway id appended after the version list. Empty means
    // an older gateway announcement; it is never authentication evidence.
    bool beaconGatewayId(const Frame &beacon, char *out, size_t outSize);
    // Optional boot-unique generation appended by current gateways. False for
    // a legacy or malformed beacon. This is public metadata, not authentication.
    bool beaconGeneration(const Frame &beacon, uint64_t &out);
}
