#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD
#include <string>
#include <vector>

// The signed description of an image. Canonical encoding and rules: docs/architecture/ota.md,
// section "Manifest". The encoding is binary and fixed-layout, so the bytes that are signed are
// exactly the bytes that are sent and there is nothing to canonicalise.
namespace NightMare
{
namespace Ota
{
constexpr uint8_t ManifestFormat = 1;
constexpr uint8_t TargetApp = 0;
constexpr size_t ManifestSigSize = 64;
constexpr size_t MaxChip = 16;
constexpr size_t MaxBoard = 40;
constexpr size_t MaxVersion = 40;
constexpr size_t MaxLib = 40;
constexpr size_t MaxKeyId = 16;
// Largest possible encoding, signature included.
constexpr size_t MaxManifestSize = 3 + 4 + 32 + 10 + 5 + MaxChip + MaxBoard + MaxVersion + MaxLib +
                                   MaxKeyId + ManifestSigSize;

struct Manifest
{
    uint8_t format = ManifestFormat;
    uint8_t target = TargetApp;
    bool dirty = false;
    uint32_t size = 0;
    uint8_t sha256[32] = {};
    uint16_t major = 0, minor = 0, patch = 0;
    uint32_t commits = 0;
    std::string chip, board, version, lib, keyId;
    uint8_t sig[ManifestSigSize] = {};
};

// The bytes that are signed (after the domain prefix): everything but the signature.
std::vector<uint8_t> encodeManifestBody(const Manifest &m);
// body || sig, the form carried by OTA START (base64).
std::vector<uint8_t> encodeManifest(const Manifest &m);
// What is actually fed to Ed25519: a fixed domain prefix, then the body.
std::vector<uint8_t> manifestSignedMessage(const std::vector<uint8_t> &body);
// Strict: rejects an unknown format or flag, a bad string, trailing bytes. `body`, when given,
// receives the exact signed bytes.
bool parseManifest(const uint8_t *data, size_t length, Manifest &out,
                   std::vector<uint8_t> *body = nullptr);

struct TrustedKey
{
    std::string id;
    uint8_t pub[32] = {};
};
// id: 1..MaxKeyId printable characters; hex: 64 hex digits.
bool makeTrustedKey(const char *id, const char *hex, TrustedKey &out);

enum class SignatureResult : uint8_t
{
    Ok,
    UnknownKey,
    BadSignature
};
SignatureResult verifyManifestSignature(const Manifest &m, const std::vector<uint8_t> &body,
                                        const std::vector<TrustedKey> &keys);

// Raw Ed25519 (RFC 8032, pure) verification, from the vendored Monocypher.
bool ed25519Verify(const uint8_t sig[64], const uint8_t pub[32], const uint8_t *msg, size_t length);

// "1.2.0+14.gabc1234[.dirty]" -> major, minor, patch, commits. A version without "+<n>" has 0
// commits. False when it does not start with major.minor.patch.
bool parseVersionOrder(const char *version, uint16_t &major, uint16_t &minor, uint16_t &patch,
                       uint32_t &commits);
// <0 when a is older than b, 0 when equal, >0 when newer.
int compareOrder(uint16_t aMajor, uint16_t aMinor, uint16_t aPatch, uint32_t aCommits,
                 uint16_t bMajor, uint16_t bMinor, uint16_t bPatch, uint32_t bCommits);
}
}
#endif // NM_OTA_BUILD
