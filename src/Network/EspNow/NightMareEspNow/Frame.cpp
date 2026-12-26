#include "Frame.h"
#include <esp_random.h>
#include <string.h>

// Shared byte for byte by the gateway and the NightMareNetwork client: no
// logging or framework dependency in here.

namespace NightMare
{
    namespace
    {
        uint8_t s_protocolVersion = NM_PROTOCOL_VERSION;

        uint64_t bootGeneration()
        {
            // Stable for every beacon in this boot; gateway application code
            // does not own or persist protocol generation state.
            static const uint64_t generation = [] {
                uint64_t value = 0;
                esp_fill_random(&value, sizeof(value));
                return value;
            }();
            return generation;
        }

        bool beaconVariableOffsets(const Frame &beacon, size_t &idOffset, size_t &idLength,
                                   size_t &generationOffset)
        {
            if (beacon.header.length < 2)
                return false;
            const size_t count = beacon.data[0];
            const size_t lengthOffset = 1 + count;
            if (lengthOffset >= beacon.header.length)
                return false;
            idLength = beacon.data[lengthOffset];
            idOffset = lengthOffset + 1;
            if (idOffset + idLength > beacon.header.length)
                return false;
            generationOffset = idOffset + idLength;
            return true;
        }

        bool knownType(uint8_t type)
        {
            return type <= static_cast<uint8_t>(FrameType::BUSY);
        }

        // Handshake frames run before a session exists and must carry cid 0;
        // CONNACK is the one that hands the new cid out.
        enum class CidRule : uint8_t
        {
            ZERO,
            NONZERO,
            ANY,
        };

        CidRule cidRule(FrameType type)
        {
            switch (type)
            {
            case FrameType::BEACON:
            case FrameType::CONNECT:
            case FrameType::CHALLENGE:
            case FrameType::AUTH:
            case FrameType::BUSY:
                return CidRule::ZERO;
            case FrameType::ERROR:
                return CidRule::ANY; // an INVALID_SESSION reply has no valid cid to carry
            default:
                return CidRule::NONZERO;
            }
        }

        // -1: variable length.
        // CONNECT, CHALLENGE and DISCONNECT are checked by the caller.
        int fixedPayloadSize(FrameType type)
        {
            switch (type)
            {
            case FrameType::AUTH: return sizeof(AuthPayload);
            case FrameType::CONNACK: return sizeof(ConnAckPayload);
            case FrameType::BUSY: return sizeof(BusyPayload);
            case FrameType::PING:
            case FrameType::PONG:
            case FrameType::ACK:
                return 0;
            case FrameType::ERROR: return 1;
            default: return -1;
            }
        }
    }

    bool setActiveProtocolVersion(uint8_t nmVersion)
    {
        if (nmVersion != NM_PROTOCOL_VERSION && nmVersion != NM_PROTOCOL_VERSION_NS)
            return false;
        s_protocolVersion = nmVersion;
        return true;
    }

    uint8_t activeProtocolVersion() { return s_protocolVersion; }

    uint8_t currentFrameVersion()
    {
        return makeVersion(static_cast<uint8_t>(EspNowFrameVersion::V1), s_protocolVersion);
    }

    const char *frameTypeName(uint8_t type)
    {
        switch (static_cast<FrameType>(type))
        {
        case FrameType::BEACON: return "BEACON";
        case FrameType::CONNECT: return "CONNECT";
        case FrameType::CHALLENGE: return "CHALLENGE";
        case FrameType::AUTH: return "AUTH";
        case FrameType::CONNACK: return "CONNACK";
        case FrameType::DISCONNECT: return "DISCONNECT";
        case FrameType::PING: return "PING";
        case FrameType::PONG: return "PONG";
        case FrameType::SUBSCRIBE: return "SUBSCRIBE";
        case FrameType::UNSUBSCRIBE: return "UNSUBSCRIBE";
        case FrameType::MESSAGE: return "MESSAGE";
        case FrameType::LAST_WILL: return "LAST_WILL";
        case FrameType::ACK: return "ACK";
        case FrameType::ERROR: return "ERROR";
        case FrameType::FORWARD: return "FORWARD";
        case FrameType::BUSY: return "BUSY";
        }
        return "?";
    }

    const char *linkReasonName(uint8_t reason)
    {
        switch (static_cast<LinkReason>(reason))
        {
        case LinkReason::DOWNLINK_OFF: return "downlink turned off";
        case LinkReason::RESTARTING: return "restarting";
        case LinkReason::STOPPING: return "stopping";
        case LinkReason::SESSIONS_FULL: return "session table full";
        case LinkReason::UNSPECIFIED: break;
        }
        return "no reason given";
    }

    const char *frameCheckName(FrameCheck check)
    {
        switch (check)
        {
        case FrameCheck::OK: return "ok";
        case FrameCheck::TOO_SHORT: return "shorter than a header";
        case FrameCheck::BAD_LENGTH: return "length disagrees with the packet";
        case FrameCheck::UNSUPPORTED_FRAMING: return "unsupported ESP-NOW framing version";
        case FrameCheck::UNSUPPORTED_PROTOCOL: return "unsupported NM protocol version";
        case FrameCheck::UNKNOWN_TYPE: return "unknown frame type";
        case FrameCheck::UNSUPPORTED_TYPE: return "reserved frame type not supported";
        case FrameCheck::BAD_FRAGMENT: return "bad fragment fields";
        case FrameCheck::BAD_CID: return "cid not valid for this frame type";
        case FrameCheck::BAD_PAYLOAD: return "wrong payload size";
        }
        return "?";
    }

    FrameCheck validateFrame(const uint8_t *data, size_t length)
    {
        if (data == nullptr || length < FrameHeaderSize)
            return FrameCheck::TOO_SHORT;

        FrameHeader header;
        memcpy(&header, data, FrameHeaderSize);

        // Only V1 has a runtime; V2 is advertised as a capability at most.
        const bool sealed = isSealed(header);
        if (!sealed && espNowVersion(header.version) != static_cast<uint8_t>(EspNowFrameVersion::V1))
            return FrameCheck::UNSUPPORTED_FRAMING;
        if (nmProtocolVersion(header.version) != s_protocolVersion)
            return FrameCheck::UNSUPPORTED_PROTOCOL;
        if (length > MaxPacketSizeV1 || header.length != length - FrameHeaderSize)
            return FrameCheck::BAD_LENGTH;
        if (!knownType(header.type))
            return FrameCheck::UNKNOWN_TYPE;

        const FrameType type = static_cast<FrameType>(header.type);
        if (type == FrameType::FORWARD) // reserved: known, but nothing parses it yet
            return FrameCheck::UNSUPPORTED_TYPE;
        if (header.totalFrames == 0 || header.frameIndex >= header.totalFrames)
            return FrameCheck::BAD_FRAGMENT;
        if (type != FrameType::MESSAGE && header.totalFrames != 1)
            return FrameCheck::BAD_FRAGMENT;

        const CidRule rule = cidRule(type);
        if ((rule == CidRule::ZERO && header.cid != 0) ||
            (rule == CidRule::NONZERO && header.cid == 0))
            return FrameCheck::BAD_CID;

        if (sealed)
        {
            // Counter and tag. Sizes are checked again once it is open.
            const bool session = rule != CidRule::ZERO && header.cid != 0;
            return !session ? FrameCheck::BAD_CID
                            : header.length < 20 ? FrameCheck::BAD_PAYLOAD : FrameCheck::OK;
        }

        // A client's DISCONNECT is empty; a gateway's says why.
        if (type == FrameType::DISCONNECT && header.length != 0 && header.length != sizeof(BusyPayload) &&
            header.length != sizeof(GoodbyePayload))
            return FrameCheck::BAD_PAYLOAD;
        if (type == FrameType::CHALLENGE && header.length != sizeof(ChallengePayload) &&
            header.length != OldChallengeSize)
            return FrameCheck::BAD_PAYLOAD;
        if (type == FrameType::CONNECT &&
            !(s_protocolVersion == NM_PROTOCOL_VERSION_NS
                  ? header.length == sizeof(ConnectPayloadV1)
                  : header.length == sizeof(ConnectPayload) || header.length == sizeof(ConnectPayloadV0Id)))
            return FrameCheck::BAD_PAYLOAD;

        const int fixed = fixedPayloadSize(type);
        if (fixed >= 0 && header.length != static_cast<uint16_t>(fixed))
            return FrameCheck::BAD_PAYLOAD;
        return FrameCheck::OK;
    }

    FrameCheck decodeFrame(Frame &out, const uint8_t *data, size_t length)
    {
        const FrameCheck check = validateFrame(data, length);
        if (check != FrameCheck::OK)
            return check;
        memcpy(&out.header, data, FrameHeaderSize);
        memcpy(out.data, data + FrameHeaderSize, out.header.length);
        return FrameCheck::OK;
    }

    bool makeFrame(Frame &out, FrameType type, uint16_t messageId, uint16_t cid,
                   const void *data, size_t length, uint8_t frameIndex, uint8_t totalFrames)
    {
        if (length > MaxFrameDataSize || (data == nullptr && length != 0))
            return false;
        out.header.messageId = messageId;
        out.header.version = currentFrameVersion();
        out.header.type = static_cast<uint8_t>(type);
        out.header.cid = cid;
        out.header.frameIndex = frameIndex;
        out.header.totalFrames = totalFrames;
        out.header.length = static_cast<uint16_t>(length);
        if (length > 0)
            memcpy(out.data, data, length);
        return true;
    }

    Frame beaconFrame(const char *gatewayId)
    {
        static const uint8_t versions[] = {static_cast<uint8_t>(EspNowFrameVersion::V1)};
        uint8_t data[MaxFrameDataSize] = {};
        data[0] = sizeof(versions);
        memcpy(data + 1, versions, sizeof(versions));
        size_t length = 1 + sizeof(versions);
        const size_t requestedIdLength = gatewayId == nullptr ? 0 : strlen(gatewayId);
        const size_t idLength = requestedIdLength <= 64 ? requestedIdLength : 0;
        if (length + 1 + idLength <= sizeof(data))
        {
            data[length++] = static_cast<uint8_t>(idLength);
            if (idLength != 0)
            {
                memcpy(data + length, gatewayId, idLength);
                length += idLength;
            }
        }
        const uint64_t generation = bootGeneration();
        if (length + sizeof(generation) <= sizeof(data))
        {
            memcpy(data + length, &generation, sizeof(generation));
            length += sizeof(generation);
        }
        Frame frame{};
        makeFrame(frame, FrameType::BEACON, 0, 0, data, length);
        return frame;
    }

    bool beaconSupports(const Frame &beacon, EspNowFrameVersion version)
    {
        if (beacon.header.length < 1)
            return false;
        const size_t count = beacon.data[0];
        for (size_t i = 0; i < count && i + 1 < beacon.header.length; ++i)
            if (beacon.data[1 + i] == static_cast<uint8_t>(version))
                return true;
        return false;
    }

    bool beaconGatewayId(const Frame &beacon, char *out, size_t outSize)
    {
        if (out == nullptr || outSize == 0)
            return false;
        size_t idOffset = 0;
        size_t idLength = 0;
        size_t generationOffset = 0;
        if (!beaconVariableOffsets(beacon, idOffset, idLength, generationOffset))
            return false;
        if (idLength == 0 || idLength >= outSize)
            return false;
        memcpy(out, beacon.data + idOffset, idLength);
        out[idLength] = '\0';
        return true;
    }

    bool beaconGeneration(const Frame &beacon, uint64_t &out)
    {
        size_t idOffset = 0;
        size_t idLength = 0;
        size_t generationOffset = 0;
        if (!beaconVariableOffsets(beacon, idOffset, idLength, generationOffset) ||
            generationOffset + sizeof(out) > beacon.header.length)
            return false;
        memcpy(&out, beacon.data + generationOffset, sizeof(out));
        return true;
    }
}
