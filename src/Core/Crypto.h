#pragma once
// HMAC-SHA256 and SHA-256 over whichever mbedTLS the framework ships. mbedTLS 4
// (ESP-IDF 6) removed the mbedtls_md_hmac() family from its public headers in
// favour of PSA Crypto; mbedTLS 2 and 3 (ESP-IDF 4 and 5) keep using it.
#include <mbedtls/version.h>
#include <stddef.h>
#include <stdint.h>

#if MBEDTLS_VERSION_MAJOR >= 4
#define NM_CRYPTO_PSA 1
#include <psa/crypto.h>
#else
#define NM_CRYPTO_PSA 0
#include <mbedtls/md.h>
#endif

namespace NightMare::Crypto
{
constexpr size_t Sha256Size = 32;

inline bool hmacSha256(const uint8_t *key, size_t keyLength, const uint8_t *message, size_t messageLength,
                       uint8_t out[Sha256Size])
{
#if NM_CRYPTO_PSA
    if (psa_crypto_init() != PSA_SUCCESS) // does nothing after the first call
        return false;
    const psa_algorithm_t algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_import_key(&attributes, key, keyLength, &id) != PSA_SUCCESS)
        return false;
    size_t written = 0;
    const psa_status_t status = psa_mac_compute(id, algorithm, message, messageLength, out, Sha256Size, &written);
    psa_destroy_key(id);
    return status == PSA_SUCCESS && written == Sha256Size;
#else
    const mbedtls_md_info_t *sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return sha256 != nullptr && mbedtls_md_hmac(sha256, key, keyLength, message, messageLength, out) == 0;
#endif
}

inline bool sha256(const uint8_t *message, size_t messageLength, uint8_t out[Sha256Size])
{
#if NM_CRYPTO_PSA
    size_t written = 0;
    return psa_crypto_init() == PSA_SUCCESS &&
           psa_hash_compute(PSA_ALG_SHA_256, message, messageLength, out, Sha256Size, &written) == PSA_SUCCESS &&
           written == Sha256Size;
#else
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return info != nullptr && mbedtls_md(info, message, messageLength, out) == 0;
#endif
}
}
