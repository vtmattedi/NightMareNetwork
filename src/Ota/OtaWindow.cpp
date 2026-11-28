#include <Ota/OtaWindow.h>
#if NM_OTA_BUILD

namespace NightMare
{
namespace Ota
{
void Window::begin(uint32_t size, uint32_t chunk, uint32_t window)
{
    size_ = size;
    chunk_ = chunk == 0 ? 1 : chunk;
    window_ = window == 0 ? 1 : window;
    next_ = 0;
    requested_ = 0;
}

uint32_t Window::expectedLength(uint32_t offset) const
{
    if (offset >= size_)
        return 0;
    const uint32_t left = size_ - offset;
    return left < chunk_ ? left : chunk_;
}

bool Window::accepts(uint32_t offset, uint32_t length) const
{
    return offset == next_ && length != 0 && length == expectedLength(offset);
}

// Requests chunks from `from` until the run covers `window` chunks past the written bytes.
void Window::fill(uint32_t from, std::vector<Range> &out)
{
    const uint64_t limit = static_cast<uint64_t>(next_) + static_cast<uint64_t>(window_) * chunk_;
    uint32_t at = from;
    while (at < size_ && at < limit)
    {
        const uint32_t n = expectedLength(at);
        out.push_back({at, n});
        at += n;
    }
    if (at > requested_)
        requested_ = at;
}

void Window::advance(uint32_t length, std::vector<Range> &newlyRequested)
{
    next_ += length;
    if (requested_ < next_)
        requested_ = next_;
    fill(requested_, newlyRequested);
}

void Window::initial(std::vector<Range> &out)
{
    requested_ = next_;
    fill(next_, out);
}

void Window::retry(std::vector<Range> &out)
{
    requested_ = next_;
    fill(next_, out);
}
}
}
#endif
