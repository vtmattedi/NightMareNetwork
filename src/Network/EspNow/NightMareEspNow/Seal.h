#pragma once
// Session frames encrypted and authenticated by our own code (AES-256-GCM)
// instead of by the radio, so a session needs no encrypted ESP-NOW peer.
//
//   sealed data = [ counter u32 ][ encrypted data ][ tag 16 ]
//
// The TCP link sends the same bytes (Network/Tcp/NmTcpCodec.h), with its own
// code because its frames are larger; tests/host/tcp checks that they agree.
//
// The header stays readable and is authenticated. Its framing nibble says SEALED
// and its length covers all of the above. No radio and no RTOS here.
#include "Auth.h"
#include "Frame.h"

namespace NightMare::EspNowSeal
{
constexpr size_t KeySize = 32;
constexpr size_t Overhead = 4 + 16;
constexpr size_t MaxData = MaxFrameDataSize - Overhead; // 220

// Separate keys for each direction, new in every session.
bool deriveKeys(const uint8_t *psk, size_t pskLength, const EspNowAuth::HandshakeContext &context,
                uint8_t up[KeySize], uint8_t down[KeySize]);

class Sealer
{
public:
    void init(const uint8_t key[KeySize]);
    void clear();
    bool ready() const { return ready_; }
    // Encrypts in place. False when it does not fit or the counter has run out,
    // which ends the session.
    bool seal(Frame &frame);

private:
    uint8_t key_[KeySize] = {};
    uint32_t next_ = 1;
    bool ready_ = false;
};

// Accepts each counter once, and up to 63 frames late: the radio may repeat or
// reorder a little.
class Opener
{
public:
    void init(const uint8_t key[KeySize]);
    void clear();
    bool ready() const { return ready_; }
    // Verifies and decrypts in place. The result is an ordinary frame that still
    // has to pass validateFrame(). False: leave no trace of it.
    bool open(Frame &frame);

private:
    uint8_t key_[KeySize] = {};
    uint32_t highest_ = 0;
    uint64_t seen_ = 0; // bit n: highest_ - n has arrived
    bool ready_ = false;
};
}
