// The playback window put into recordings, for a player who asks for it: the window itself is never captured (playback_window.hpp), so
// it hands over what it shows, already scaled to its place on the recorded video, and the recorder lays that over its frames.
#pragma once

#include "capture_format_utils.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>

namespace playback {

// What the window showed, as NV12 in the range the recording has.
struct Shot {
    unsigned width = 0, height = 0;     // even
    bool fullRange = false;
    recording::Bytes nv12;
};

class Inlay {
public:
    void Enable(bool on);
    // The recorder's side: lays what was on screen at `at` over a frame of width x height, NV12 or P010 (the size says which).
    void Draw(recording::Bytes& frame, unsigned width, unsigned height, bool fullRange, int64_t at);
    // The window's side. The video that is being recorded now, if it should have the window in it.
    struct Video {
        unsigned width = 0, height = 0;
        bool fullRange = false;
        bool operator==(const Video&) const = default;
    };
    std::optional<Video> Wanted(int64_t now) const;
    // From `at` on the window shows `shot`, with its top left at x, y of the video (even; it may stick out). Null: nothing.
    void Show(int64_t at, std::shared_ptr<const Shot> shot, int x = 0, int y = 0);

private:
    struct Entry {
        int64_t at;
        std::shared_ptr<const Shot> shot;
        int x, y;
    };
    mutable std::mutex mutex_;
    bool on_ = false;
    Video video_;
    int64_t askedAt_ = 0;               // when the recorder last wanted a picture
    std::deque<Entry> entries_;         // the last quarter of a second, and what was shown before it
};
Inlay& TheInlay();

}
