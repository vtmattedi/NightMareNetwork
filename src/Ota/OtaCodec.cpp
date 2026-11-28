#include <Ota/OtaCodec.h>
#if NM_OTA_BUILD
#include <string.h>

namespace NightMare
{
namespace Ota
{
uint32_t crc32(const uint8_t *data, size_t length, uint32_t crc)
{
    // Bitwise: no 1 KB table in flash, and a chunk is at most a few KB.
    crc = ~crc;
    for (size_t i = 0; i < length; ++i)
    {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static const char Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t *data, size_t length)
{
    std::string out;
    out.reserve((length + 2) / 3 * 4);
    for (size_t i = 0; i < length; i += 3)
    {
        const uint32_t b0 = data[i];
        const uint32_t b1 = i + 1 < length ? data[i + 1] : 0;
        const uint32_t b2 = i + 2 < length ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += Alphabet[(v >> 18) & 63];
        out += Alphabet[(v >> 12) & 63];
        out += i + 1 < length ? Alphabet[(v >> 6) & 63] : '=';
        out += i + 2 < length ? Alphabet[v & 63] : '=';
    }
    return out;
}

static int b64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

bool base64Decode(const std::string &text, std::vector<uint8_t> &out)
{
    out.clear();
    if (text.empty() || text.size() % 4 != 0)
        return false;
    for (size_t i = 0; i < text.size(); i += 4)
    {
        const bool last = i + 4 == text.size();
        const int a = b64Value(text[i]);
        const int b = b64Value(text[i + 1]);
        int c = b64Value(text[i + 2]);
        int d = b64Value(text[i + 3]);
        if (a < 0 || b < 0)
            return false;
        int pad = 0;
        if (text[i + 3] == '=')
        {
            if (!last)
                return false;
            pad = 1;
            d = 0;
            if (text[i + 2] == '=')
            {
                pad = 2;
                c = 0;
            }
        }
        if (c < 0 || d < 0)
            return false;
        const uint32_t v = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                           (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        // Canonical only: unused low bits are zero, so one input has one encoding.
        if (pad == 2 && (b & 0x0F) != 0)
            return false;
        if (pad == 1 && (c & 0x03) != 0)
            return false;
        out.push_back(static_cast<uint8_t>(v >> 16));
        if (pad < 2)
            out.push_back(static_cast<uint8_t>(v >> 8));
        if (pad < 1)
            out.push_back(static_cast<uint8_t>(v));
    }
    return true;
}

static int hexValue(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool hexDecode(const char *text, uint8_t *out, size_t outLength)
{
    if (text == nullptr || strlen(text) != outLength * 2)
        return false;
    for (size_t i = 0; i < outLength; ++i)
    {
        const int hi = hexValue(text[2 * i]);
        const int lo = hexValue(text[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

FrameResult parseDataFrame(const uint8_t *frame, size_t length, DataFrame &out)
{
    if (frame == nullptr || length < FrameHeaderSize)
        return FrameResult::TooShort;
    if (frame[0] != FrameMagic0 || frame[1] != FrameMagic1)
        return FrameResult::BadMagic;
    if (frame[2] != FrameVersion)
        return FrameResult::BadVersion;
    if (length == FrameHeaderSize)
        return FrameResult::Empty;
    out.sid = getU32(frame + 3);
    out.offset = getU32(frame + 7);
    out.crc = getU32(frame + 11);
    out.data = frame + FrameHeaderSize;
    out.length = length - FrameHeaderSize;
    if (crc32(out.data, out.length) != out.crc)
        return FrameResult::BadCrc;
    return FrameResult::Ok;
}

size_t encodeDataFrame(uint32_t sid, uint32_t offset, const uint8_t *data, size_t length,
                       uint8_t *out, size_t capacity)
{
    if (capacity < FrameHeaderSize + length)
        return 0;
    out[0] = FrameMagic0;
    out[1] = FrameMagic1;
    out[2] = FrameVersion;
    putU32(out + 3, sid);
    putU32(out + 7, offset);
    putU32(out + 11, crc32(data, length));
    if (length > 0)
        memcpy(out + FrameHeaderSize, data, length);
    return FrameHeaderSize + length;
}
}
}
#endif // NM_OTA_BUILD
