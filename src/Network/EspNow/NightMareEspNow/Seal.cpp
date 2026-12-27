// ESP-IDF renames GCM to its own functions through its mbedTLS configuration, which a PlatformIO
// library is not given. Say it before Core/Crypto.h reads any mbedTLS header. See Tcp/NmTcpCodec.cpp.
#if defined(ESP_PLATFORM) && !defined(MBEDTLS_CONFIG_FILE)
#define MBEDTLS_CONFIG_FILE "mbedtls/esp_config.h"
#endif

#include "Seal.h"
#include <Core/Crypto.h>
#include <string.h>
#if !NM_CRYPTO_PSA
#include <mbedtls/gcm.h>
#endif

namespace NightMare::EspNowSeal
{
namespace
{
constexpr size_t CounterSize = 4;
constexpr size_t TagSize = 16;
constexpr size_t NonceSize = 12;

void makeNonce(uint32_t counter, uint8_t nonce[NonceSize])
{
    memset(nonce, 0, NonceSize);
    for (size_t i = 0; i < CounterSize; ++i)
        nonce[i] = static_cast<uint8_t>(counter >> (8 * i));
}

// The key is loaded for each frame: a gateway would otherwise hold two key
// contexts for every session, and PSA has a small fixed number of them.
bool crypt(bool encrypt, const uint8_t key[KeySize], uint32_t counter, const FrameHeader &header, uint8_t *data,
           size_t length, uint8_t *tag)
{
    uint8_t nonce[NonceSize];
    makeNonce(counter, nonce);
    const uint8_t *aad = reinterpret_cast<const uint8_t *>(&header);
#if NM_CRYPTO_PSA
    if (psa_crypto_init() != PSA_SUCCESS)
        return false;
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 8 * KeySize);
    psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
    psa_set_key_usage_flags(&attributes, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_import_key(&attributes, key, KeySize, &id) != PSA_SUCCESS)
        return false;
    uint8_t work[MaxData + TagSize];
    size_t written = 0;
    psa_status_t status;
    if (encrypt)
    {
        status = psa_aead_encrypt(id, PSA_ALG_GCM, nonce, NonceSize, aad, FrameHeaderSize, data, length, work,
                                  sizeof(work), &written);
        if (status == PSA_SUCCESS && written == length + TagSize)
        {
            memcpy(data, work, length);
            memcpy(tag, work + length, TagSize);
        }
        else
            status = PSA_ERROR_GENERIC_ERROR;
    }
    else
    {
        uint8_t plain[MaxData];
        memcpy(work, data, length);
        memcpy(work + length, tag, TagSize);
        status = psa_aead_decrypt(id, PSA_ALG_GCM, nonce, NonceSize, aad, FrameHeaderSize, work, length + TagSize,
                                  plain, sizeof(plain), &written);
        if (status == PSA_SUCCESS && written == length)
            memcpy(data, plain, length);
        else
            status = PSA_ERROR_INVALID_SIGNATURE;
        EspNowAuth::wipe(plain, sizeof(plain));
    }
    psa_destroy_key(id);
    return status == PSA_SUCCESS;
#else
    mbedtls_gcm_context context;
    mbedtls_gcm_init(&context);
    uint8_t out[MaxData];
    int result = mbedtls_gcm_setkey(&context, MBEDTLS_CIPHER_ID_AES, key, 8 * KeySize);
    if (result == 0)
        result = encrypt ? mbedtls_gcm_crypt_and_tag(&context, MBEDTLS_GCM_ENCRYPT, length, nonce, NonceSize, aad,
                                                     FrameHeaderSize, data, out, TagSize, tag)
                         : mbedtls_gcm_auth_decrypt(&context, length, nonce, NonceSize, aad, FrameHeaderSize, tag,
                                                    TagSize, data, out);
    if (result == 0)
        memcpy(data, out, length);
    EspNowAuth::wipe(out, sizeof(out));
    mbedtls_gcm_free(&context);
    return result == 0;
#endif
}
}

bool deriveKeys(const uint8_t *psk, size_t pskLength, const EspNowAuth::HandshakeContext &context,
                uint8_t up[KeySize], uint8_t down[KeySize])
{
    return EspNowAuth::sealKey(psk, pskLength, context, true, up) &&
           EspNowAuth::sealKey(psk, pskLength, context, false, down);
}

void Sealer::init(const uint8_t key[KeySize])
{
    memcpy(key_, key, KeySize);
    next_ = 1;
    ready_ = true;
}

void Sealer::clear()
{
    EspNowAuth::wipe(key_, sizeof(key_));
    ready_ = false;
}

bool Sealer::seal(Frame &frame)
{
    const size_t length = frame.header.length;
    if (!ready_ || length > MaxData || next_ == 0) // 0: all 2^32 are used
        return false;
    const uint32_t counter = next_++;
    frame.header.version = makeVersion(static_cast<uint8_t>(EspNowFrameVersion::SEALED),
                                       nmProtocolVersion(frame.header.version));
    frame.header.length = static_cast<uint16_t>(length + Overhead);
    memmove(frame.data + CounterSize, frame.data, length);
    for (size_t i = 0; i < CounterSize; ++i)
        frame.data[i] = static_cast<uint8_t>(counter >> (8 * i));
    return crypt(true, key_, counter, frame.header, frame.data + CounterSize, length,
                 frame.data + CounterSize + length);
}

void Opener::init(const uint8_t key[KeySize])
{
    memcpy(key_, key, KeySize);
    highest_ = 0;
    seen_ = 0;
    ready_ = true;
}

void Opener::clear()
{
    EspNowAuth::wipe(key_, sizeof(key_));
    ready_ = false;
}

bool Opener::open(Frame &frame)
{
    if (!ready_ || !isSealed(frame.header) || frame.header.length < Overhead ||
        frame.header.length > MaxFrameDataSize)
        return false;
    uint32_t counter = 0;
    for (size_t i = 0; i < CounterSize; ++i)
        counter |= static_cast<uint32_t>(frame.data[i]) << (8 * i);
    const bool newer = counter > highest_;
    const uint32_t age = newer ? 0 : highest_ - counter;
    if (counter == 0 || age > 63 || (!newer && (seen_ >> age & 1) != 0))
        return false;

    const size_t length = frame.header.length - Overhead;
    if (!crypt(false, key_, counter, frame.header, frame.data + CounterSize, length,
               frame.data + CounterSize + length))
        return false;
    // Only a genuine frame moves the window.
    if (newer)
    {
        const uint32_t step = counter - highest_;
        seen_ = step > 63 ? 0 : seen_ << step;
        highest_ = counter;
    }
    seen_ |= 1ull << age;
    memmove(frame.data, frame.data + CounterSize, length);
    frame.header.length = static_cast<uint16_t>(length);
    frame.header.version = makeVersion(static_cast<uint8_t>(EspNowFrameVersion::V1),
                                       nmProtocolVersion(frame.header.version));
    return true;
}
}
