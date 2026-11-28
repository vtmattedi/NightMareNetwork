#pragma once
#include <Ota/OtaConfig.h>
#if NM_OTA_BUILD
#include <vector>

namespace NightMare
{
namespace Ota
{
struct Range
{
    uint32_t offset;
    uint32_t length;
};

// Receiver-driven flow control. The receiver writes strictly in order, so the window is a run
// of `window` chunks starting at the next byte it needs. It asks for the whole run once, then
// for one more chunk each time a write frees a slot. A chunk that is lost, duplicated, early or
// corrupt is not acknowledged: retry() asks for the run again after a quiet period.
class Window
{
public:
    void begin(uint32_t size, uint32_t chunk, uint32_t window);

    uint32_t size() const { return size_; }
    uint32_t chunk() const { return chunk_; }
    uint32_t window() const { return window_; }
    uint32_t written() const { return next_; }
    bool complete() const { return next_ >= size_; }

    // The chunk the receiver would accept at `offset`: it must be the next one and exactly as
    // long as it should be (a full chunk, or the remainder for the last one).
    bool accepts(uint32_t offset, uint32_t length) const;
    // Records an accepted chunk and returns the newly freed ranges to request.
    void advance(uint32_t length, std::vector<Range> &newlyRequested);
    // The ranges to request first, after `ready`.
    void initial(std::vector<Range> &out);
    // The whole run again, from the first byte still missing.
    void retry(std::vector<Range> &out);

private:
    uint32_t expectedLength(uint32_t offset) const;
    void fill(uint32_t from, std::vector<Range> &out);

    uint32_t size_ = 0, chunk_ = 0, window_ = 0;
    uint32_t next_ = 0;      // bytes written
    uint32_t requested_ = 0; // end of the last requested chunk
};
}
}
#endif
