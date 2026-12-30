// The intro of a re-encode: a card with the map's blurred preview picture, its name and maker, the player and what the run
// achieved, that fades into the recording while the countdown runs and is gone when the race clock starts.
// Pictures and samples only: the game's part (gathering a map's Parts) is in intro_parts.cpp, and reencode.cpp puts the
// card in front of the recording.
#pragma once

#include "capture_format_utils.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace recording::intro {

// How the card goes, in 100 ns units: it begins to fade at the file's start and is gone as the race clock starts.
struct Timing {
    int64_t lead = 0;                   // the recording begins here; its first frame stands still under the fade until then
    int64_t fade = 10000000;            // how long the fade takes
};
// The shortest fade: a recording that begins later than this before the race clock gets the difference as its lead.
constexpr int64_t kShortestFade = 5000000;
// For a recording whose race clock starts `countdown` after its beginning. Not known (below 0, from an earlier version):
// taken to be a second.
Timing TimingFor(int64_t countdown);

struct Image {
    unsigned width = 0, height = 0;
    Bytes bgra;                         // rows top down, alpha unused
    bool Empty() const { return bgra.empty(); }
};
// A word, or a few, as coverage (0 to 255), cut to its letters sideways only. `baseline` is the row the letters stand on
// and `cap` the height of a capital, so lines drawn at different sizes can be set beside each other.
struct Line {
    unsigned width = 0, height = 0;
    double baseline = 0, cap = 0;
    Bytes cover;
    double indent = 0;                  // from where it was drawn to its first ink, which is all `cover` has
    bool Empty() const { return cover.empty(); }
};
using Text = std::vector<Line>;         // a text's words in order; the card breaks lines between them
// What a map's card is made of, words already in their faces. No picture (neither `file` nor `picture`) gives a plain dark
// card; without an avatar the player's name starts further left.
struct Parts {
    std::wstring file;                  // the preview picture's file, or
    Image picture;                      // the picture itself
    Image avatar;
    Text name, ranBy, player, mapBy;    // `mapBy` has the maker's name in it, or is empty
    Text achievement, time;             // what the run achieved, and
    const uint8_t* icon = nullptr;      // its icon, a PNG with a round disc in it (kept by the caller)
    size_t iconSize = 0;
    Text former;                        // a world record's: what stands in place of `achievement` once it has been beaten
    Text date;                          // the day of the run, in the upper right corner
    const uint8_t* nameIcon = nullptr;  // an icon like the run's before the map's name, null for none
    size_t nameIconSize = 0;
};

std::vector<std::wstring> Words(const std::wstring& text);
std::wstring TimeText(double seconds);      // as the game's race clock shows it: 00:53.552
std::wstring DateText(int64_t at);          // the day here at `at` (seconds since 1970), by ISO 8601: 2026-12-28
// Rows `top` to `top + height` of an 8-bit coverage picture `stride` wide, cut sideways to where there is ink; empty if
// there is none. `baseline` is counted from `top`.
Line CutLine(const Bytes& cover, unsigned stride, unsigned top, unsigned height, double baseline, double cap);
// A line in Windows' own interface font, for when the game's could not be drawn. Empty if that fails too.
Line WindowsLine(const std::wstring& text, bool bold);

bool Load(const std::wstring& path, Image& out);            // PNG or JPEG
bool Load(const uint8_t* data, size_t size, Image& out);    // the same from memory; its alpha is kept
bool Save(const Image& image, const std::wstring& path);    // PNG
// `image` filling width x height: scaled with its shape kept, what sticks out cut off evenly.
Image Fill(const Image& image, unsigned width, unsigned height);
// `beaten`: with `former` in place of the achievement.
Image Compose(const Parts& parts, unsigned width, unsigned height, bool beaten = false);

// A card over the start of a recording whose frames are width x height NV12 or P010 in the given range (BT.709).
class Overlay {
public:
    Overlay(const Image& card, unsigned width, unsigned height, bool fullRange);
    // The card as a frame of `bytes` bytes (which says whether it is NV12 or P010); throws Failure for any other size.
    const Bytes& Card(size_t bytes);
    // The recording's own frame at `at` of a fade that takes `length`, with what is left of the card over it.
    void Fade(Bytes& frame, int64_t at, int64_t length);
    // 48 kHz stereo 16-bit sound at `at`, brought up from silence over the same time.
    static void FadeSound(Bytes& pcm, int64_t at, int64_t length);

private:
    unsigned width_, height_;
    bool fullRange_;
    Image card_;
    Bytes nv12_, p010_;
};

}
