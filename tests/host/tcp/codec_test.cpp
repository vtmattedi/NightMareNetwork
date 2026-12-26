// Host test of the TCP link codec against spec/links/session-vectors.json (turned
// into TcpVectors.h by run.py). Needs mbedTLS; no device, no framework.
#include <Network/Tcp/NmTcpCodec.h>
#include "TcpVectors.h"
#include <Network/EspNow/NightMareEspNow/Seal.h>
#include <esp_random.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

using namespace NightMare::TcpLink;
using NightMare::FrameType;
namespace Auth = NightMare::EspNowAuth;

extern "C" void esp_fill_random(void *buffer, size_t length)
{
    memset(buffer, 0x5a, length);
}

static int s_checks = 0;
static int s_failures = 0;
#define CHECK(condition)                                            \
    do                                                              \
    {                                                               \
        s_checks++;                                                 \
        if (!(condition))                                           \
        {                                                           \
            s_failures++;                                           \
            printf("FAIL line %d: %s\n", __LINE__, #condition);     \
        }                                                           \
    } while (0)

using Bytes = std::vector<uint8_t>;

static Bytes hex(const char *text)
{
    Bytes out;
    for (size_t i = 0; text[i] != '\0' && text[i + 1] != '\0'; i += 2)
    {
        const char pair[3] = {text[i], text[i + 1], 0};
        out.push_back(static_cast<uint8_t>(strtoul(pair, nullptr, 16)));
    }
    return out;
}

static bool same(const uint8_t *a, const Bytes &b)
{
    return b.empty() || memcmp(a, b.data(), b.size()) == 0;
}

static uint64_t be64(const char *text)
{
    return strtoull(text, nullptr, 16);
}

static const uint8_t Version = wireVersion(true);

static Auth::HandshakeContext vectorContext()
{
    Auth::HandshakeContext context{};
    Auth::setNamespace(context, VectorNamespace, strlen(VectorNamespace));
    const Bytes client = hex(VectorClientId);
    const Bytes gateway = hex(VectorGatewayId);
    memcpy(context.clientMac, client.data(), 6);
    memcpy(context.gatewayMac, gateway.data(), 6);
    context.clientNonce = be64(VectorClientNonce);
    context.gatewayNonce = be64(VectorGatewayNonce);
    return context;
}

static void derive(SessionSecrets &secrets)
{
    const Auth::HandshakeContext context = vectorContext();
    CHECK(deriveSecrets(reinterpret_cast<const uint8_t *>(VectorKey), strlen(VectorKey), context, secrets));
}

static void testDerivation()
{
    SessionSecrets secrets;
    derive(secrets);
    CHECK(same(secrets.proof, hex(VectorProof)));
    CHECK(same(secrets.keyUp, hex(VectorKeyUp)));
    CHECK(same(secrets.keyDown, hex(VectorKeyDown)));

    const uint32_t tag = Auth::namespaceTag(VectorNamespace, strlen(VectorNamespace));
    uint8_t wire[4];
    for (int i = 0; i < 4; ++i)
        wire[i] = static_cast<uint8_t>(tag >> (8 * i));
    CHECK(same(wire, hex(VectorNsTag)));

    // A key outside 16..64 bytes derives nothing.
    const Auth::HandshakeContext context = vectorContext();
    SessionSecrets none;
    CHECK(!deriveSecrets(reinterpret_cast<const uint8_t *>("short"), 5, context, none));
}

// The payloads the gateway and a node build, from their parts.
static void testPayloads()
{
    for (const VectorStep &step : VectorSteps)
    {
        const Bytes data = hex(step.data);
        const std::string name = step.name;
        if (name == "CONNECT")
        {
            Connect connect;
            CHECK(decodeConnect(data.data(), data.size(), true, connect));
            CHECK(connect.clientNonce == be64(VectorClientNonce));
            CHECK(connect.capabilities == NightMare::CAPABILITY_SEALED);
            CHECK(connect.nsTag == Auth::namespaceTag(VectorNamespace, strlen(VectorNamespace)));
            CHECK(same(connect.clientId, hex(VectorClientId)));
            Bytes built(connectSize(true));
            encodeConnect(connect, true, built.data());
            CHECK(built == data);
            CHECK(!decodeConnect(data.data(), data.size(), false, connect));
            CHECK(!decodeConnect(data.data(), data.size() - 1, true, connect));

            Bytes legacy(connectSize(false));
            encodeConnect(connect, false, legacy.data());
            Connect back;
            CHECK(legacy.size() == 16 && decodeConnect(legacy.data(), legacy.size(), false, back));
            CHECK(back.clientNonce == connect.clientNonce && memcmp(back.clientId, connect.clientId, 6) == 0);
        }
        else if (name == "CHALLENGE")
        {
            Bytes built(ChallengeSize);
            encodeChallenge(be64(VectorGatewayNonce), hex(VectorGatewayId).data(), built.data());
            CHECK(built == data);
            uint64_t nonce = 0;
            uint8_t id[6];
            CHECK(decodeChallenge(data.data(), data.size(), nonce, id));
            CHECK(nonce == be64(VectorGatewayNonce) && same(id, hex(VectorGatewayId)));
        }
        else if (name == "CONNACK")
        {
            Bytes built(ConnAckSize);
            encodeConnAck(NightMare::CAPABILITY_SEALED, 15000, built.data());
            CHECK(built == data);
            uint16_t capabilities = 1;
            uint32_t heartbeat = 0;
            CHECK(decodeConnAck(data.data(), data.size(), capabilities, heartbeat));
            CHECK(capabilities == NightMare::CAPABILITY_SEALED && heartbeat == 15000);
        }
        else if (step.type == static_cast<int>(FrameType::MESSAGE) ||
                 step.type == static_cast<int>(FrameType::LAST_WILL))
        {
            MessageView view;
            CHECK(decodeMessage(data.data(), data.size(), view));
            CHECK(validPublishTopic(view.topic, view.topicLength));
            Bytes built(messageSize(view.topicLength, view.payloadLength));
            CHECK(encodeMessage(view.retained, view.topic, view.topicLength, view.payload, view.payloadLength,
                                built.data(), built.size()));
            CHECK(built == data);
        }
    }
}

// Every frame of the vectors, byte for byte, in both directions.
static void testVectors()
{
    SessionSecrets secrets;
    derive(secrets);
    Cipher sealUp, sealDown, openUp, openDown;
    CHECK(sealUp.init(secrets.keyUp) && openUp.init(secrets.keyUp));
    CHECK(sealDown.init(secrets.keyDown) && openDown.init(secrets.keyDown));

    Bytes streamUp, streamDown;
    for (const VectorStep &step : VectorSteps)
    {
        const Bytes data = hex(step.data);
        Bytes wire = hex(step.wire);
        Header header;
        header.messageId = step.messageId;
        header.type = static_cast<FrameType>(step.type);
        header.cid = step.cid;
        header.dataLength = static_cast<uint16_t>(data.size());

        Bytes built(step.encrypted ? sealedFrameSize(data.size()) : plainFrameSize(data.size()));
        Header parsed;
        if (step.encrypted)
        {
            Cipher &sealer = step.up ? sealUp : sealDown;
            Cipher &opener = step.up ? openUp : openDown;
            CHECK(sealer.sequence() == static_cast<uint64_t>(step.sequence));
            CHECK(sealer.seal(header, Version, data.data(), built.data(), built.size()));
            CHECK(built == wire);
            Bytes received = wire;
            CHECK(opener.open(received.data(), received.size(), Version, parsed) == Check::Ok);
            CHECK(same(received.data() + SealedDataOffset, data));
        }
        else
        {
            CHECK(encodePlain(header, Version, data.data(), built.data(), built.size()));
            CHECK(built == wire);
            CHECK(parseHeader(wire.data(), wire.size(), false, Version, parsed) == Check::Ok);
            CHECK(same(wire.data() + DataOffset, data));
        }
        CHECK(parsed.messageId == header.messageId && parsed.type == header.type && parsed.cid == header.cid &&
              parsed.dataLength == header.dataLength);
    }
}

// ESP-NOW's code makes the same frames, bit for bit, and opens TCP's.
static void testSameOnEspNow()
{
    using namespace NightMare;
    SessionSecrets secrets;
    derive(secrets);
    CHECK(setActiveProtocolVersion(NM_PROTOCOL_VERSION_NS));
    EspNowSeal::Sealer sealUp, sealDown;
    EspNowSeal::Opener openUp, openDown;
    sealUp.init(secrets.keyUp);
    openUp.init(secrets.keyUp);
    sealDown.init(secrets.keyDown);
    openDown.init(secrets.keyDown);
    for (const VectorStep &step : VectorSteps)
    {
        const Bytes data = hex(step.data);
        const Bytes expected = hex(step.frame);
        Frame frame;
        CHECK(makeFrame(frame, static_cast<FrameType>(step.type), step.messageId, step.cid, data.data(), data.size()));
        if (step.encrypted)
            CHECK((step.up ? sealUp : sealDown).seal(frame));
        CHECK(frameSize(frame) == expected.size() && memcmp(&frame, expected.data(), expected.size()) == 0);
        CHECK(validateFrame(expected.data(), expected.size()) == FrameCheck::OK);
        CHECK(same(hex(step.wire).data() + LengthSize, expected));
        if (step.encrypted)
        {
            Frame opened;
            CHECK(decodeFrame(opened, expected.data(), expected.size()) == FrameCheck::OK);
            CHECK((step.up ? openUp : openDown).open(opened) && opened.header.length == data.size());
            CHECK(Bytes(opened.data, opened.data + opened.header.length) == data);
            CHECK(validateFrame(reinterpret_cast<const uint8_t *>(&opened), frameSize(opened)) == FrameCheck::OK);
        }
    }
}

// The reader finds the same frames however the stream is cut.
static void testReader()
{
    for (size_t chunk : {size_t(1), size_t(3), size_t(7), size_t(4096)})
    {
        for (const VectorStep &step : VectorSteps)
        {
            const Bytes wire = hex(step.wire);
            static uint8_t buffer[SessionBufferSize];
            FrameReader reader;
            reader.attach(buffer, sizeof(buffer));
            size_t offset = 0;
            Check check = Check::Incomplete;
            while (check == Check::Incomplete && offset < wire.size())
            {
                size_t take = reader.wanted() < chunk ? reader.wanted() : chunk;
                CHECK(offset + take <= wire.size());
                memcpy(reader.writeAt(), wire.data() + offset, take);
                offset += take;
                check = reader.advance(take, step.encrypted);
            }
            CHECK(check == Check::Ok && offset == wire.size() && reader.size() == wire.size());
            CHECK(same(reader.frame(), wire));
        }
    }
}

static Check readLength(size_t length, bool sealed, size_t capacity)
{
    static uint8_t buffer[SessionBufferSize + 64];
    FrameReader reader;
    reader.attach(buffer, capacity);
    reader.writeAt()[0] = static_cast<uint8_t>(length);
    reader.writeAt()[1] = static_cast<uint8_t>(length >> 8);
    return reader.advance(2, sealed);
}

static void testOversized()
{
    // Refused on the two length bytes alone, before anything else is read.
    CHECK(readLength(64, false, HandshakeBufferSize) == Check::Incomplete);
    CHECK(readLength(65, false, HandshakeBufferSize) == Check::BadLength);
    CHECK(readLength(65, false, SessionBufferSize) == Check::BadLength);
    CHECK(readLength(0xFFFF, false, HandshakeBufferSize) == Check::BadLength);
    CHECK(readLength(9, false, HandshakeBufferSize) == Check::BadLength);
    CHECK(readLength(MaxSessionLength, true, SessionBufferSize) == Check::Incomplete);
    CHECK(readLength(MaxSessionLength + 1, true, SessionBufferSize + 64) == Check::BadLength);
    CHECK(readLength(0xFFFF, true, SessionBufferSize) == Check::BadLength);
    CHECK(readLength(25, true, SessionBufferSize) == Check::BadLength);
    // And never more than the buffer holds.
    CHECK(readLength(64, false, 32) == Check::BadLength);

    SessionSecrets secrets;
    derive(secrets);
    Cipher seal, open;
    CHECK(seal.init(secrets.keyUp) && open.init(secrets.keyUp));
    Bytes data(MaxData + 1, 0x42);
    Bytes frame(sealedFrameSize(MaxData + 1));
    Header header;
    header.type = FrameType::MESSAGE;
    header.cid = 1;
    header.dataLength = MaxData + 1;
    CHECK(!seal.seal(header, Version, data.data(), frame.data(), frame.size()));
    CHECK(!encodePlain(header, Version, data.data(), frame.data(), frame.size()));
    header.dataLength = MaxData;
    CHECK(seal.seal(header, Version, data.data(), frame.data(), frame.size()));
    frame.resize(sealedFrameSize(MaxData));
    Header parsed;
    CHECK(open.open(frame.data(), frame.size(), Version, parsed) == Check::Ok);
    CHECK(parsed.dataLength == MaxData && memcmp(frame.data() + SealedDataOffset, data.data(), MaxData) == 0);

    // A message that would not fit.
    Bytes out(MaxData + 16);
    const std::string topic(MaxTopicLength, 't');
    CHECK(encodeMessage(false, topic.data(), topic.size(), data.data(), MaxData - 2 - topic.size(), out.data(), out.size()));
    CHECK(!encodeMessage(false, topic.data(), topic.size(), data.data(), MaxData - 1 - topic.size(), out.data(), out.size()));
    CHECK(!encodeMessage(false, topic.data(), MaxTopicLength + 1, data.data(), 1, out.data(), out.size()));
}

static void testTamperedAndTruncated()
{
    SessionSecrets secrets;
    derive(secrets);
    for (const VectorStep &step : VectorSteps)
    {
        const Bytes wire = hex(step.wire);
        const bool sealed = step.encrypted;
        // Truncated at every length.
        for (size_t size = 0; size < wire.size(); ++size)
        {
            Bytes cut(wire.begin(), wire.begin() + size);
            Header header;
            CHECK(parseHeader(cut.data(), cut.size(), sealed, Version, header) != Check::Ok);
        }
        // Trailing bytes.
        Bytes longer = wire;
        longer.push_back(0);
        Header header;
        CHECK(parseHeader(longer.data(), longer.size(), sealed, Version, header) != Check::Ok);

        if (!sealed)
            continue;
        const uint8_t *key = step.up ? secrets.keyUp : secrets.keyDown;
        // Every single bit of the frame is covered: length, header, data, tag.
        for (size_t byte = 0; byte < wire.size(); ++byte)
        {
            for (int bit = 0; bit < 8; ++bit)
            {
                Bytes altered = wire;
                altered[byte] ^= static_cast<uint8_t>(1 << bit);
                Cipher cipher;
                CHECK(cipher.init(key));
                cipher.setSequence(step.sequence);
                CHECK(cipher.open(altered.data(), altered.size(), Version, header) != Check::Ok);
                CHECK(cipher.sequence() == static_cast<uint64_t>(step.sequence));
            }
        }
    }
}

static void testReplayOrderAndKeys()
{
    SessionSecrets secrets;
    derive(secrets);
    std::vector<Bytes> up;
    for (const VectorStep &step : VectorSteps)
        if (step.encrypted && step.up)
            up.push_back(hex(step.wire));
    CHECK(up.size() >= 3);
    Header header;

    Cipher cipher;
    CHECK(cipher.init(secrets.keyUp));
    Bytes first = up[0];
    CHECK(cipher.open(first.data(), first.size(), Version, header) == Check::Ok);
    Bytes replayed = up[0];
    CHECK(cipher.open(replayed.data(), replayed.size(), Version, header) == Check::Forged);

    // Out of order: the second frame cannot come first.
    Cipher fresh;
    CHECK(fresh.init(secrets.keyUp));
    Bytes second = up[1];
    CHECK(fresh.open(second.data(), second.size(), Version, header) == Check::Forged);

    // The other direction's key.
    Cipher wrong;
    CHECK(wrong.init(secrets.keyDown));
    Bytes frame = up[0];
    CHECK(wrong.open(frame.data(), frame.size(), Version, header) == Check::Forged);

    // A cleared cipher does nothing.
    wrong.clear();
    frame = up[0];
    CHECK(wrong.open(frame.data(), frame.size(), Version, header) != Check::Ok);
    uint8_t out[64];
    Header ping;
    ping.type = FrameType::PING;
    CHECK(!wrong.seal(ping, Version, nullptr, out, sizeof(out)));

    // The sequence stops before 2^32.
    Cipher last;
    CHECK(last.init(secrets.keyUp));
    last.setSequence(SequenceLimit - 1);
    CHECK(last.seal(ping, Version, nullptr, out, sizeof(out)));
    CHECK(!last.seal(ping, Version, nullptr, out, sizeof(out)));
    CHECK(last.open(out, sealedFrameSize(0), Version, header) == Check::Exhausted);
}

static void testHeaderRules()
{
    const Bytes wire = hex(VectorSteps[0].wire); // CONNECT
    Header header;
    CHECK(parseHeader(wire.data(), wire.size(), false, Version, header) == Check::Ok);
    CHECK(parseHeader(wire.data(), wire.size(), false, wireVersion(false), header) == Check::BadVersion);
    Bytes altered = wire;
    altered[4] = 0x31; // says it is encrypted
    CHECK(parseHeader(altered.data(), altered.size(), false, Version, header) == Check::BadVersion);
    altered = wire;
    altered[8] = 1; // frameIndex
    CHECK(parseHeader(altered.data(), altered.size(), false, Version, header) == Check::Fragmented);
    altered = wire;
    altered[9] = 2; // totalFrames
    CHECK(parseHeader(altered.data(), altered.size(), false, Version, header) == Check::Fragmented);
    altered = wire;
    altered[10]++; // dataLength disagrees with length
    CHECK(parseHeader(altered.data(), altered.size(), false, Version, header) == Check::BadLength);
    altered = wire;
    altered[4] = 0x21; // the link's own framing, before the shared session
    CHECK(parseHeader(altered.data(), altered.size(), false, Version, header) == Check::BadVersion);

    CHECK(validPublishTopic("a/b", 3));
    CHECK(!validPublishTopic("", 0));
    CHECK(!validPublishTopic("a/+", 3));
    CHECK(!validPublishTopic("a/#", 3));
    CHECK(!validPublishTopic("a\0b", 3));
    const std::string longest(MaxTopicLength, 'x');
    CHECK(validPublishTopic(longest.data(), longest.size()));
    CHECK(!validPublishTopic((longest + "x").data(), longest.size() + 1));

    MessageView view;
    const uint8_t truncated[] = {0, 10, 'a'};
    CHECK(!decodeMessage(truncated, sizeof(truncated), view));
    CHECK(!decodeMessage(truncated, 1, view));
    const uint8_t clear[] = {0, 0};
    CHECK(decodeMessage(clear, sizeof(clear), view) && view.topicLength == 0);
}

int main()
{
    testDerivation();
    testPayloads();
    testVectors();
    testSameOnEspNow();
    testReader();
    testOversized();
    testTamperedAndTruncated();
    testReplayOrderAndKeys();
    testHeaderRules();
    printf("codec: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures == 0 ? 0 : 1;
}
