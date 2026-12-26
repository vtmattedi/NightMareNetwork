// ESP-IDF builds mbedTLS with its own configuration, which replaces GCM with the
// hardware implementation under other symbol names. IDF components are told so
// on the command line; a PlatformIO library is not, so say it here, before any
// mbedTLS header is read.
#if defined(ESP_PLATFORM) && !defined(MBEDTLS_CONFIG_FILE)
#define MBEDTLS_CONFIG_FILE "mbedtls/esp_config.h"
#endif

#include "NmTcpCodec.h"
#if NM_GATEWAY_TCP || NM_NETWORK_TCP
#include <Core/Crypto.h>
#if !NM_CRYPTO_PSA
#include <mbedtls/gcm.h>
#endif
#include <string.h>

namespace NightMare::TcpLink
{
namespace
{
namespace Auth = NightMare::EspNowAuth;

void put16(uint8_t *out, uint16_t value)
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
}

void put32(uint8_t *out, uint32_t value)
{
    for (size_t i = 0; i < 4; ++i)
        out[i] = static_cast<uint8_t>(value >> (8 * i));
}

void put64(uint8_t *out, uint64_t value)
{
    for (size_t i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>(value >> (8 * i));
}

uint16_t get16(const uint8_t *in)
{
    return static_cast<uint16_t>(in[0] | (in[1] << 8));
}

uint32_t get32(const uint8_t *in)
{
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i)
        value |= static_cast<uint32_t>(in[i]) << (8 * i);
    return value;
}

uint64_t get64(const uint8_t *in)
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i)
        value |= static_cast<uint64_t>(in[i]) << (8 * i);
    return value;
}

// The length field and the header; also GCM's additional data.
void putFrameStart(const Header &header, uint8_t version, size_t length, uint8_t *out)
{
    put16(out, static_cast<uint16_t>(length));
    put16(out + 2, header.messageId);
    out[4] = version;
    out[5] = static_cast<uint8_t>(header.type);
    put16(out + 6, header.cid);
    out[8] = 0; // frameIndex
    out[9] = 1; // totalFrames
    put16(out + 10, header.dataLength);
}

constexpr size_t NonceSize = 12;

#if NM_CRYPTO_PSA
constexpr psa_algorithm_t SealAlgorithm = PSA_ALG_GCM; // full 16-byte tag

psa_key_id_t &keyId(uint8_t *storage)
{
    return *reinterpret_cast<psa_key_id_t *>(storage);
}
#else
mbedtls_gcm_context *gcm(uint8_t *storage)
{
    return reinterpret_cast<mbedtls_gcm_context *>(storage);
}
#endif

void makeNonce(uint64_t sequence, uint8_t nonce[NonceSize])
{
    memset(nonce, 0, NonceSize);
    put64(nonce, sequence);
}

// HMAC-SHA256(key, label | [len(ns) ns] | clientId | gatewayId | clientNonce | gatewayNonce)
bool deriveKey(const char *label, const uint8_t *key, size_t keyLength, const Auth::HandshakeContext &context,
               uint8_t out[KeySize])
{
    uint8_t message[16 + 1 + Auth::MaxNamespaceLength + 2 * Auth::MacSize + 2 * 8];
    size_t used = strlen(label);
    if (used > 16 || context.nsIdLength > Auth::MaxNamespaceLength)
        return false;
    memcpy(message, label, used);
    if (context.nsIdLength > 0)
    {
        message[used++] = context.nsIdLength;
        memcpy(message + used, context.nsId, context.nsIdLength);
        used += context.nsIdLength;
    }
    memcpy(message + used, context.clientMac, Auth::MacSize);
    used += Auth::MacSize;
    memcpy(message + used, context.gatewayMac, Auth::MacSize);
    used += Auth::MacSize;
    put64(message + used, context.clientNonce);
    used += 8;
    put64(message + used, context.gatewayNonce);
    used += 8;

    const bool ok = Crypto::hmacSha256(key, keyLength, message, used, out);
    Auth::wipe(message, sizeof(message));
    return ok;
}
}

const char *checkName(Check check)
{
    switch (check)
    {
    case Check::Ok: return "ok";
    case Check::Incomplete: return "incomplete";
    case Check::BadLength: return "bad length";
    case Check::BadVersion: return "wrong version byte";
    case Check::Fragmented: return "fragmented";
    case Check::Forged: return "did not decrypt";
    case Check::Exhausted: return "sequence exhausted";
    }
    return "?";
}

Check checkLength(size_t length, bool sealed)
{
    const size_t minimum = sealed ? HeaderSize + TagSize : HeaderSize;
    const size_t maximum = sealed ? MaxSessionLength : MaxHandshakeLength;
    return length >= minimum && length <= maximum ? Check::Ok : Check::BadLength;
}

Check parseHeader(const uint8_t *frame, size_t size, bool sealed, uint8_t version, Header &out)
{
    if (frame == nullptr || size < LengthSize)
        return Check::BadLength;
    const size_t length = get16(frame);
    if (checkLength(length, sealed) != Check::Ok || size != LengthSize + length)
        return Check::BadLength;
    if (frame[4] != version)
        return Check::BadVersion;
    if (frame[8] != 0 || frame[9] != 1)
        return Check::Fragmented;
    const size_t dataLength = get16(frame + 10);
    if (dataLength > MaxData || length != HeaderSize + dataLength + (sealed ? TagSize : 0))
        return Check::BadLength;
    out.messageId = get16(frame + 2);
    out.type = static_cast<FrameType>(frame[5]);
    out.cid = get16(frame + 6);
    out.dataLength = static_cast<uint16_t>(dataLength);
    return Check::Ok;
}

bool encodePlain(const Header &header, uint8_t version, const uint8_t *data, uint8_t *out, size_t outSize)
{
    if (header.dataLength > MaxData || outSize < plainFrameSize(header.dataLength))
        return false;
    putFrameStart(header, version, HeaderSize + header.dataLength, out);
    if (header.dataLength != 0)
        memmove(out + DataOffset, data, header.dataLength);
    return true;
}

Cipher::Cipher()
{
#if NM_CRYPTO_PSA
    keyId(context_) = PSA_KEY_ID_NULL;
#else
    static_assert(sizeof(mbedtls_gcm_context) <= ContextSize, "enlarge Cipher::ContextSize");
    static_assert(alignof(mbedtls_gcm_context) <= 8, "realign Cipher::context_");
    mbedtls_gcm_init(gcm(context_));
#endif
}

Cipher::~Cipher()
{
    clear();
#if !NM_CRYPTO_PSA
    mbedtls_gcm_free(gcm(context_));
#endif
}

bool Cipher::init(const uint8_t key[KeySize])
{
    clear();
#if NM_CRYPTO_PSA
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, KeySize * 8);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, SealAlgorithm);
    ready_ = psa_crypto_init() == PSA_SUCCESS &&
             psa_import_key(&attributes, key, KeySize, &keyId(context_)) == PSA_SUCCESS;
#else
    ready_ = mbedtls_gcm_setkey(gcm(context_), MBEDTLS_CIPHER_ID_AES, key, KeySize * 8) == 0;
#endif
    return ready_;
}

void Cipher::clear()
{
#if NM_CRYPTO_PSA
    psa_destroy_key(keyId(context_)); // wipes it; the null key is fine too
    keyId(context_) = PSA_KEY_ID_NULL;
#else
    mbedtls_gcm_free(gcm(context_)); // zeroizes the context
    mbedtls_gcm_init(gcm(context_));
#endif
    sequence_ = 0;
    ready_ = false;
}

bool Cipher::seal(const Header &header, uint8_t version, const uint8_t *data, uint8_t *out, size_t outSize)
{
    if (!ready_ || sequence_ >= SequenceLimit || header.dataLength > MaxData ||
        outSize < sealedFrameSize(header.dataLength))
        return false;
    putFrameStart(header, version, HeaderSize + header.dataLength + TagSize, out);
    uint8_t nonce[NonceSize];
    makeNonce(sequence_, nonce);
    uint8_t *body = out + DataOffset;
#if NM_CRYPTO_PSA
    size_t written = 0;
    if (psa_aead_encrypt(keyId(context_), SealAlgorithm, nonce, sizeof(nonce), out, DataOffset,
                         header.dataLength != 0 ? data : body, header.dataLength, body,
                         header.dataLength + TagSize, &written) != PSA_SUCCESS ||
        written != header.dataLength + TagSize)
        return false;
#else
    // mbedTLS wants valid pointers even for an empty payload.
    if (mbedtls_gcm_crypt_and_tag(gcm(context_), MBEDTLS_GCM_ENCRYPT, header.dataLength, nonce, sizeof(nonce), out, DataOffset,
                                  header.dataLength != 0 ? data : body, body, TagSize, body + header.dataLength) != 0)
        return false;
#endif
    sequence_++;
    return true;
}

Check Cipher::open(uint8_t *frame, size_t size, uint8_t version, Header &header)
{
    if (!ready_)
        return Check::Forged;
    const Check check = parseHeader(frame, size, true, version, header);
    if (check != Check::Ok)
        return check;
    if (sequence_ >= SequenceLimit)
        return Check::Exhausted;
    uint8_t nonce[NonceSize];
    makeNonce(sequence_, nonce);
    uint8_t *body = frame + DataOffset;
#if NM_CRYPTO_PSA
    size_t written = 0;
    if (psa_aead_decrypt(keyId(context_), SealAlgorithm, nonce, sizeof(nonce), frame, DataOffset, body,
                         header.dataLength + TagSize, body, header.dataLength, &written) != PSA_SUCCESS ||
        written != header.dataLength)
        return Check::Forged;
#else
    if (mbedtls_gcm_auth_decrypt(gcm(context_), header.dataLength, nonce, sizeof(nonce), frame, DataOffset,
                                 body + header.dataLength, TagSize, body, body) != 0)
        return Check::Forged;
#endif
    sequence_++;
    return Check::Ok;
}

size_t FrameReader::wanted() const
{
    if (used_ < LengthSize)
        return LengthSize - used_;
    return LengthSize + length() - used_;
}

Check FrameReader::advance(size_t received, bool sealed)
{
    used_ += received;
    if (used_ < LengthSize)
        return Check::Incomplete;
    if (checkLength(length(), sealed) != Check::Ok || LengthSize + length() > capacity_)
        return Check::BadLength;
    return used_ < LengthSize + length() ? Check::Incomplete : Check::Ok;
}

void encodeConnect(const Connect &connect, bool namespaced, uint8_t *out)
{
    put64(out, connect.clientNonce);
    put16(out + 8, connect.capabilities);
    size_t used = 10;
    if (namespaced)
    {
        put32(out + used, connect.nsTag);
        used += 4;
    }
    memcpy(out + used, connect.clientId, ClientIdSize);
}

bool decodeConnect(const uint8_t *data, size_t length, bool namespaced, Connect &out)
{
    if (length != connectSize(namespaced))
        return false;
    out.clientNonce = get64(data);
    out.capabilities = get16(data + 8);
    size_t used = 10;
    out.nsTag = 0;
    if (namespaced)
    {
        out.nsTag = get32(data + used);
        used += 4;
    }
    memcpy(out.clientId, data + used, ClientIdSize);
    return true;
}

void encodeChallenge(uint64_t gatewayNonce, const uint8_t gatewayId[ClientIdSize], uint8_t *out)
{
    put64(out, gatewayNonce);
    memcpy(out + 8, gatewayId, ClientIdSize);
}

bool decodeChallenge(const uint8_t *data, size_t length, uint64_t &gatewayNonce, uint8_t gatewayId[ClientIdSize])
{
    if (length != ChallengeSize)
        return false;
    gatewayNonce = get64(data);
    memcpy(gatewayId, data + 8, ClientIdSize);
    return true;
}

void encodeConnAck(uint16_t capabilities, uint32_t heartbeatMs, uint8_t *out)
{
    put16(out, capabilities);
    put32(out + 2, heartbeatMs);
}

bool decodeConnAck(const uint8_t *data, size_t length, uint16_t &capabilities, uint32_t &heartbeatMs)
{
    if (length != ConnAckSize)
        return false;
    capabilities = get16(data);
    heartbeatMs = get32(data + 2);
    return true;
}

SessionSecrets::~SessionSecrets()
{
    Auth::wipe(proof, sizeof(proof));
    Auth::wipe(keyUp, sizeof(keyUp));
    Auth::wipe(keyDown, sizeof(keyDown));
}

bool deriveSecrets(const uint8_t *key, size_t keyLength, const Auth::HandshakeContext &context, SessionSecrets &out)
{
    if (key == nullptr || keyLength < Auth::MinPskLength || keyLength > Auth::MaxPskLength)
        return false;
    // The proof is ESP-NOW's, label and all.
    return Auth::authProof(key, keyLength, context, out.proof) &&
           deriveKey("NM-TCP-UP", key, keyLength, context, out.keyUp) &&
           deriveKey("NM-TCP-DOWN", key, keyLength, context, out.keyDown);
}

bool decodeMessage(const uint8_t *data, size_t length, MessageView &out)
{
    if (length < 2)
        return false;
    const size_t topicLength = data[1];
    if (length < 2 + topicLength)
        return false;
    out.retained = (data[0] & 0x01) != 0;
    out.topic = reinterpret_cast<const char *>(data + 2);
    out.topicLength = topicLength;
    out.payload = data + 2 + topicLength;
    out.payloadLength = length - 2 - topicLength;
    return true;
}

bool encodeMessage(bool retained, const char *topic, size_t topicLength, const uint8_t *payload, size_t payloadLength,
                   uint8_t *out, size_t outSize)
{
    if (topicLength > MaxTopicLength || payloadLength > MaxData ||
        messageSize(topicLength, payloadLength) > MaxData || messageSize(topicLength, payloadLength) > outSize)
        return false;
    out[0] = retained ? 1 : 0;
    out[1] = static_cast<uint8_t>(topicLength);
    if (topicLength != 0)
        memcpy(out + 2, topic, topicLength);
    if (payloadLength != 0)
        memcpy(out + 2 + topicLength, payload, payloadLength);
    return true;
}

bool validPublishTopic(const char *topic, size_t length)
{
    if (length == 0 || length > MaxTopicLength)
        return false;
    for (size_t i = 0; i < length; ++i)
        if (topic[i] == '+' || topic[i] == '#' || topic[i] == '\0')
            return false;
    return true;
}
}

#endif // NM_GATEWAY_TCP || NM_NETWORK_TCP
