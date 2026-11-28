#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD
#include <string>
#include <vector>

// Wire pieces of the OTA stream: CRC-32, base64 and the ota/data frame.
// See docs/architecture/ota.md and docs/protocols/topics.md.
namespace NightMare
{
namespace Ota
{
// CRC-32/ISO-HDLC (zlib, Ethernet). Pass the previous result as `crc` to continue.
uint32_t crc32(const uint8_t *data, size_t length, uint32_t crc = 0);

// Standard alphabet with '=' padding. Decoding accepts only the canonical encoding.
std::string base64Encode(const uint8_t *data, size_t length);
bool base64Decode(const std::string &text, std::vector<uint8_t> &out);

bool hexDecode(const char *text, uint8_t *out, size_t outLength);

constexpr uint8_t FrameMagic0 = 'N';
constexpr uint8_t FrameMagic1 = 'O';
constexpr uint8_t FrameVersion = 1;
// "NO" | ver u8 | sid u32 | offset u32 | crc32 u32 | bytes   (little-endian)
constexpr size_t FrameHeaderSize = 15;

struct DataFrame
{
    uint32_t sid = 0;
    uint32_t offset = 0;
    uint32_t crc = 0;
    const uint8_t *data = nullptr; // points into the buffer given to parseDataFrame
    size_t length = 0;
};

enum class FrameResult : uint8_t
{
    Ok,
    TooShort,
    BadMagic,
    BadVersion,
    Empty,
    BadCrc
};

// Checks magic, version, a non-empty body and the CRC of the body.
FrameResult parseDataFrame(const uint8_t *frame, size_t length, DataFrame &out);
// Returns the frame length, or 0 when `capacity` is too small.
size_t encodeDataFrame(uint32_t sid, uint32_t offset, const uint8_t *data, size_t length,
                       uint8_t *out, size_t capacity);

// ---- Serial form of the data plane: one console line per chunk -------------------------
//   OTA DATA <sid> <offset> <crc32-hex> <base64 bytes>
// sid and offset are decimal, the CRC is exactly 8 hex digits (either case) over the decoded
// bytes, the base64 is canonical with padding. Fields are separated by spaces or tabs.
// 9 + 10 + 1 + 10 + 1 + 8 + 1 + 684 (512 bytes) = 724 characters at the longest; the line
// limit leaves room for chunks up to 546 bytes.
constexpr size_t MaxDataLine = 768;

enum class LineResult : uint8_t
{
    Ok,
    NotData,     // not an `OTA DATA` line at all
    TooLong,
    BadArgs,     // wrong number of fields
    BadSid,
    BadOffset,
    BadCrcField, // not 8 hex digits
    BadBase64,
    BadCrc       // the CRC does not match the decoded bytes
};
const char *lineResultName(LineResult result);

struct DataLine
{
    uint32_t sid = 0;
    uint32_t offset = 0;
    std::vector<uint8_t> bytes;
};
// True when `line` starts with the words OTA DATA (any case, leading blanks allowed).
bool isDataLine(const std::string &line);
LineResult parseDataLine(const std::string &line, DataLine &out);
// What a sender types; the same text parseDataLine takes (no line ending).
std::string formatDataLine(uint32_t sid, uint32_t offset, const uint8_t *data, size_t length);

// "@ota <kind> <json>\n" as one string, ready for a single write. Control characters in the
// JSON are dropped so a document can never split into two lines.
std::string machineLine(const char *kind, const std::string &json);

inline void putU32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline uint32_t getU32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t getU16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline void putU16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
}
}
#endif // NM_OTA_BUILD
