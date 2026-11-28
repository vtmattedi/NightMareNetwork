#pragma once
#include <stddef.h>
#include <string>

// One lock and one write path for everything the firmware prints on the serial console: log
// lines, command replies and machine lines such as `@ota need`. A line is handed to the port in
// a single write while the lock is held, so two tasks can never interleave inside a line.
namespace NightMare
{
namespace ConsoleOut
{
// Appends the platform line ending (CRLF on Arduino, LF on ESP-IDF) and writes the whole line.
// Embedded newlines in `text` are written as they are.
void writeLine(const std::string &text);
// Writes `text` exactly as given (it should already end the line) in one locked write.
void writeRaw(const char *text, size_t length);

// Test hook: replaces the port. The sink receives the bytes of one write; pass nullptr to go
// back to the real console.
using Sink = void (*)(const char *text, size_t length);
void setSink(Sink sink);
// Takes the console lock around code that writes through some other call.
void lock();
void unlock();

struct Guard
{
    Guard() { lock(); }
    ~Guard() { unlock(); }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
};
}
}
