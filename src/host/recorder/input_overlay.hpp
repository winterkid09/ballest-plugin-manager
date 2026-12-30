// The game's input overlay put into the recording only, for a player who has it turned off on screen: pictures of its parts
// (the field, the dot that shows the direction, the one for jumping), drawn over the frames after they were scaled and
// before they are encoded, each where the game had it at that frame.
// The same can be shown to the player instead, in a window of its own that no recording holds (overlay_window.hpp).
// Pictures and times only: the game's part (drawing the game's own widget off screen) is in input_overlay_game.cpp.
#pragma once

#include "capture_format_utils.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace recording::inputoverlay {

struct Picture {
    unsigned width = 0, height = 0;
    Bytes bgra;                         // rows top down, colours already multiplied by their alpha
};
struct Part {
    std::shared_ptr<const Picture> picture;
    int x = 0, y = 0;                   // its top left on the video (it may stick out)
    float opacity = 1;
    bool operator==(const Part&) const = default;
};
// The overlay as it goes onto a recording of videoWidth x videoHeight, the parts in the order they are drawn.
struct State {
    unsigned videoWidth = 0, videoHeight = 0;
    std::vector<Part> parts;
    bool operator==(const State&) const = default;
};
using Shown = std::shared_ptr<const State>;         // null: nothing to draw

// `state` over a frame of `bytes` bytes: NV12 or P010 (the size says which), BT.709 in the given range. One made for
// another size of video, or a frame of an unexpected one, is left alone.
void Draw(Bytes& frame, unsigned width, unsigned height, bool fullRange, const State& state);

// Where a captured window of sourceWidth x sourceHeight goes on the video, as WindowCapture scales it: its top left, and the
// video's pixels per pixel of the window. scale 0: nowhere.
struct Placed { double x = 0, y = 0, scale = 0; };
Placed PlaceOnVideo(int sourceWidth, int sourceHeight, unsigned videoWidth, unsigned videoHeight);

// `count` pictures side by side in one of count * width x height, taken apart. One with nothing in it is null.
// They come as the game's render target has them, whose colours are written with the sRGB curve after they were multiplied by
// how opaque they are. The game's own overlay is mixed into a picture that already has the curve: the pictures returned are
// made for that (the curve first, then the multiplying). Without it everything see-through is too bright, and with it the soft
// edges, so round things look jagged and larger.
std::vector<std::shared_ptr<const Picture>> Apart(const uint8_t* bgra, unsigned count, unsigned width, unsigned height);

// The parts one over the other, as a picture of the part of the video (or screen) from x, y on, width x height.
Picture Flatten(const State& state, int x, int y, unsigned width, unsigned height);

// What was shown when: the game thread says so for each frame it draws, the recorder's thread asks for the time of the
// frame it encodes. Times are CaptureClock's.
class Timeline {
public:
    void Set(int64_t at, Shown shown);
    // What a frame that reached the screen at `at` shows. The game thread reads what the game drew in the frame before, so
    // that is on screen about kFramesToScreen game frames after it was read.
    Shown At(int64_t at) const;
    void Clear();

    static constexpr int kFramesToScreen = 1;

private:
    struct Entry {
        int64_t at;
        Shown shown;
    };
    static constexpr size_t kKept = 512;        // half a second at 1000 fps; a frame is encoded long before that
    mutable std::mutex mutex_;
    std::deque<Entry> entries_;
};

// --- the game's part (game thread only) -------------------------------------------------------------------------------
// Every frame: `video` while a recorder that should have the overlay is there, `screen` while the player should see it. Keeps
// a copy of the game's overlay that nobody sees. Whenever the game would show its own but it is off or hidden, what the copy
// shows goes on the timeline, and into a window over the game.
// The game's own shows as the player's setting says, or is kept off the screen (and so out of the recordings) while that is on,
// or shows while it is off. The setting itself is never touched.
enum class Own { AsSet, Hidden, Shown };
void Frame(bool video, unsigned videoWidth, unsigned videoHeight, bool screen, Own games);
std::shared_ptr<const Timeline> GameTimeline();

}
