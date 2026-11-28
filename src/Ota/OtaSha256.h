#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD
// Plain FIPS 180-4 SHA-256: the same code on the device and in the host tests.
namespace NightMare
{
namespace Ota
{
class Sha256
{
public:
    Sha256() { reset(); }
    void reset();
    void update(const uint8_t *data, size_t length);
    // Writes the digest and resets the object.
    void final(uint8_t out[32]);

private:
    void block(const uint8_t *p);
    uint32_t h_[8];
    uint8_t buf_[64];
    uint64_t total_;
    size_t fill_;
};
}
}
#endif
