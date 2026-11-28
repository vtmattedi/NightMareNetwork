#include <Ota/OtaManifest.h>
#if NM_OTA_BUILD
#include <Ota/OtaCodec.h>
#include <string.h>

extern "C"
{
#include "vendor/monocypher-ed25519.h"
}

namespace NightMare
{
namespace Ota
{
namespace
{
// Includes the terminating NUL on purpose: a fixed, unambiguous prefix.
const char SignDomain[] = "NM-OTA-MANIFEST-V1";

void putString(std::vector<uint8_t> &out, const std::string &s)
{
    out.push_back(static_cast<uint8_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

bool getString(const uint8_t *&p, const uint8_t *end, size_t maxLength, bool allowEmpty,
               std::string &out)
{
    if (p >= end)
        return false;
    const size_t n = *p++;
    if (n > maxLength || static_cast<size_t>(end - p) < n || (n == 0 && !allowEmpty))
        return false;
    for (size_t i = 0; i < n; ++i)
        if (p[i] < 0x20 || p[i] > 0x7E)
            return false;
    out.assign(reinterpret_cast<const char *>(p), n);
    p += n;
    return true;
}
}

std::vector<uint8_t> encodeManifestBody(const Manifest &m)
{
    std::vector<uint8_t> out;
    out.reserve(MaxManifestSize);
    out.push_back(m.format);
    out.push_back(m.target);
    out.push_back(m.dirty ? 1 : 0);
    uint8_t n[4];
    putU32(n, m.size);
    out.insert(out.end(), n, n + 4);
    out.insert(out.end(), m.sha256, m.sha256 + 32);
    uint8_t v[2];
    putU16(v, m.major);
    out.insert(out.end(), v, v + 2);
    putU16(v, m.minor);
    out.insert(out.end(), v, v + 2);
    putU16(v, m.patch);
    out.insert(out.end(), v, v + 2);
    putU32(n, m.commits);
    out.insert(out.end(), n, n + 4);
    putString(out, m.chip);
    putString(out, m.board);
    putString(out, m.version);
    putString(out, m.lib);
    putString(out, m.keyId);
    return out;
}

std::vector<uint8_t> encodeManifest(const Manifest &m)
{
    std::vector<uint8_t> out = encodeManifestBody(m);
    out.insert(out.end(), m.sig, m.sig + ManifestSigSize);
    return out;
}

std::vector<uint8_t> manifestSignedMessage(const std::vector<uint8_t> &body)
{
    std::vector<uint8_t> out(SignDomain, SignDomain + sizeof(SignDomain)); // with the NUL
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

bool parseManifest(const uint8_t *data, size_t length, Manifest &out, std::vector<uint8_t> *body)
{
    if (data == nullptr || length <= ManifestSigSize || length > MaxManifestSize)
        return false;
    const uint8_t *p = data;
    const uint8_t *end = data + length - ManifestSigSize;
    if (end - p < 3 + 4 + 32 + 10)
        return false;
    Manifest m;
    m.format = *p++;
    m.target = *p++;
    const uint8_t flags = *p++;
    if (m.format != ManifestFormat || (flags & ~1u) != 0)
        return false;
    m.dirty = (flags & 1u) != 0;
    m.size = getU32(p);
    p += 4;
    memcpy(m.sha256, p, 32);
    p += 32;
    m.major = getU16(p);
    m.minor = getU16(p + 2);
    m.patch = getU16(p + 4);
    m.commits = getU32(p + 6);
    p += 10;
    if (!getString(p, end, MaxChip, false, m.chip) || !getString(p, end, MaxBoard, false, m.board) ||
        !getString(p, end, MaxVersion, false, m.version) || !getString(p, end, MaxLib, true, m.lib) ||
        !getString(p, end, MaxKeyId, false, m.keyId))
        return false;
    if (p != end) // trailing bytes would be signed but unexplained
        return false;
    memcpy(m.sig, end, ManifestSigSize);
    if (body != nullptr)
        body->assign(data, end);
    out = m;
    return true;
}

bool makeTrustedKey(const char *id, const char *hex, TrustedKey &out)
{
    if (id == nullptr)
        return false;
    const size_t n = strlen(id);
    if (n == 0 || n > MaxKeyId)
        return false;
    for (size_t i = 0; i < n; ++i)
        if (id[i] < 0x21 || id[i] > 0x7E)
            return false;
    TrustedKey key;
    if (!hexDecode(hex, key.pub, 32))
        return false;
    key.id = id;
    out = key;
    return true;
}

bool ed25519Verify(const uint8_t sig[64], const uint8_t pub[32], const uint8_t *msg, size_t length)
{
    return crypto_ed25519_check(sig, pub, msg, length) == 0;
}

SignatureResult verifyManifestSignature(const Manifest &m, const std::vector<uint8_t> &body,
                                        const std::vector<TrustedKey> &keys)
{
    const TrustedKey *key = nullptr;
    for (const TrustedKey &k : keys)
        if (k.id == m.keyId)
        {
            key = &k;
            break;
        }
    if (key == nullptr)
        return SignatureResult::UnknownKey;
    const std::vector<uint8_t> message = manifestSignedMessage(body);
    return ed25519Verify(m.sig, key->pub, message.data(), message.size()) ? SignatureResult::Ok
                                                                           : SignatureResult::BadSignature;
}

static bool readNumber(const char *&p, uint32_t maxValue, uint32_t &out)
{
    if (*p < '0' || *p > '9')
        return false;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9')
    {
        v = v * 10 + static_cast<uint32_t>(*p - '0');
        if (v > maxValue)
            return false;
        ++p;
    }
    out = static_cast<uint32_t>(v);
    return true;
}

bool parseVersionOrder(const char *version, uint16_t &major, uint16_t &minor, uint16_t &patch,
                       uint32_t &commits)
{
    if (version == nullptr)
        return false;
    const char *p = version;
    uint32_t a = 0, b = 0, c = 0, n = 0;
    if (!readNumber(p, 65535, a) || *p++ != '.' || !readNumber(p, 65535, b) || *p++ != '.' ||
        !readNumber(p, 65535, c))
        return false;
    if (*p == '+')
    {
        ++p;
        if (!readNumber(p, 0xFFFFFFFFu, n))
            return false;
    }
    major = static_cast<uint16_t>(a);
    minor = static_cast<uint16_t>(b);
    patch = static_cast<uint16_t>(c);
    commits = n;
    return true;
}

int compareOrder(uint16_t aMajor, uint16_t aMinor, uint16_t aPatch, uint32_t aCommits,
                 uint16_t bMajor, uint16_t bMinor, uint16_t bPatch, uint32_t bCommits)
{
    const uint64_t a[4] = {aMajor, aMinor, aPatch, aCommits};
    const uint64_t b[4] = {bMajor, bMinor, bPatch, bCommits};
    for (int i = 0; i < 4; ++i)
    {
        if (a[i] < b[i])
            return -1;
        if (a[i] > b[i])
            return 1;
    }
    return 0;
}
}
}
#endif // NM_OTA_BUILD
