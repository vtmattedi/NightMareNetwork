#include "ConsoleOut.h"
#include <mutex>
#include <stdio.h>
#if defined(ARDUINO)
#include <Arduino.h>
#endif

namespace NightMare
{
namespace ConsoleOut
{
namespace
{
std::recursive_mutex &mutexRef()
{
    static std::recursive_mutex m; // constructed on first use, which is before any second task exists
    return m;
}
ConsoleOut::Sink sink = nullptr;

#if defined(ARDUINO)
constexpr const char *LineEnd = "\r\n"; // what Serial.println has always sent
#else
constexpr const char *LineEnd = "\n";
#endif

void put(const char *text, size_t length)
{
    if (sink != nullptr)
    {
        sink(text, length);
        return;
    }
#if defined(ARDUINO)
    Serial.write(reinterpret_cast<const uint8_t *>(text), length);
#else
    fwrite(text, 1, length, stdout);
    fflush(stdout);
#endif
}
}

void lock()
{
    mutexRef().lock();
}

void unlock()
{
    mutexRef().unlock();
}

void writeRaw(const char *text, size_t length)
{
    if (text == nullptr || length == 0)
        return;
    Guard guard;
    put(text, length);
}

void writeLine(const std::string &text)
{
    std::string line;
    line.reserve(text.size() + 2);
    line += text;
    line += LineEnd;
    writeRaw(line.data(), line.size());
}

void setSink(Sink s)
{
    Guard guard;
    sink = s;
}
}
}
