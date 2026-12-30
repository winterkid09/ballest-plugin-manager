// The playback window's rules (playback_window.hpp): where it goes when it is dragged or resized, how its video follows the race
// clock, and when it is said to stutter or to slow the game down. Plain numbers, no Windows, so
// tools/tests/playback_rules_test.cpp covers it.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace playback {

struct Box {
    int x = 0, y = 0, width = 0, height = 0;
    int Right() const { return x + width; }
    int Bottom() const { return y + height; }
    bool operator==(const Box&) const = default;
};
enum Side : unsigned { kLeft = 1, kRight = 2, kTop = 4, kBottom = 8 };

inline int HeightFor(int width, double aspect) { return std::max(1, static_cast<int>(std::lround(width / aspect))); }

// How far to move something whose ends are at `low` and `high` so that one of them lies on an end of one of the ranges, inside
// or beside it, when it is no further than `reach` from it; else 0.
inline int Snap(int low, int high, const std::vector<std::pair<int, int>>& ranges, int reach) {
    int best = 0, distance = reach + 1;
    for (const auto& [from, to] : ranges)
        for (const int move : {from - low, to - high, to - low, from - high})
            if (std::abs(move) < distance) distance = std::abs(move), best = move;
    return best;
}

// `start` moved by dx, dy, drawn to the edges and corners of `areas` (the screen, the game's window).
inline Box Moved(const Box& start, int dx, int dy, const std::vector<Box>& areas, int reach) {
    Box box{start.x + dx, start.y + dy, start.width, start.height};
    std::vector<std::pair<int, int>> across, down;
    for (const Box& a : areas) {
        // (only an area it is over, or beside within reach: not a screen somewhere else at the same height)
        if (box.x > a.Right() + reach || box.Right() < a.x - reach || box.y > a.Bottom() + reach || box.Bottom() < a.y - reach) continue;
        across.emplace_back(a.x, a.Right());
        down.emplace_back(a.y, a.Bottom());
    }
    box.x += Snap(box.x, box.Right(), across, reach);
    box.y += Snap(box.y, box.Bottom(), down, reach);
    return box;
}

// `start` with the sides `sides` (one, or two that meet) dragged by dx, dy. It keeps its shape (`aspect`: width by height)
// exactly, is never narrower than `least` nor larger than `room`, and the dragged side is drawn to the areas' edges. The
// opposite side stays; a single side leaves the top or left end of the others in place, or the bottom or right end when that
// one lies on an area's edge, so that a window in a corner stays in it.
inline Box Resized(const Box& start, unsigned sides, int dx, int dy, double aspect, int least, const Box& room, const std::vector<Box>& areas,
                   int reach) {
    const bool across = sides & (kLeft | kRight), down = sides & (kTop | kBottom);
    bool fromRight = sides & kLeft, fromBottom = sides & kTop;
    if (!across)
        for (const Box& a : areas) fromRight = fromRight || (start.Right() == a.Right() && start.x != a.x);
    if (!down)
        for (const Box& a : areas) fromBottom = fromBottom || (start.Bottom() == a.Bottom() && start.y != a.y);
    const double wide = start.width + ((sides & kLeft) ? -dx : dx), high = (start.height + ((sides & kTop) ? -dy : dy)) * aspect;
    // At a corner the pointer's place on the diagonal counts, so the window follows it whichever way it goes.
    double width = across && down ? (wide * aspect * aspect + high) / (aspect * aspect + 1) : across ? wide : high;
    const auto at = [&](double w) {
        Box box;
        box.width = static_cast<int>(std::lround(w));
        box.height = HeightFor(box.width, aspect);
        box.x = fromRight ? start.Right() - box.width : start.x;
        box.y = fromBottom ? start.Bottom() - box.height : start.y;
        return box;
    };
    const double most = std::max<double>(least, std::min<double>(room.width, room.height * aspect));
    width = std::clamp(width, static_cast<double>(least), most);
    double best = width, distance = reach + 1;
    const Box free = at(width);
    const auto draw = [&](double w, int away) {
        if (w >= least && w <= most && std::abs(away) < distance) distance = std::abs(away), best = w;
    };
    for (const Box& a : areas)
        for (const int edge : {a.x, a.Right()})
            if (across) {
                const int moving = fromRight ? free.x : free.Right();
                draw(fromRight ? start.Right() - edge : edge - start.x, edge - moving);
            }
    for (const Box& a : areas)
        for (const int edge : {a.y, a.Bottom()})
            if (down) {
                const int moving = fromBottom ? free.y : free.Bottom();
                draw((fromBottom ? start.Bottom() - edge : edge - start.y) * aspect, edge - moving);
            }
    return at(best);
}

// Which sides a point of the window drags: within `band` of them, corners reaching further.
inline unsigned SidesAt(int x, int y, int width, int height, int band) {
    const int corner = std::min(band * 3, std::min(width, height) / 3);
    unsigned sides = 0;
    const bool nearX = x < band || x >= width - band, nearY = y < band || y >= height - band;
    if (nearX || (nearY && (x < corner || x >= width - corner))) sides |= x < width / 2 ? kLeft : kRight;
    if (nearY || (nearX && (y < corner || y >= height - corner))) sides |= y < height / 2 ? kTop : kBottom;
    return sides;
}

// The race clock between the game's frames. Each frame says what it reads (`Read`); in between it goes on by itself. All times are
// in 100 ns units, `now` by any steady clock.
class RaceClock {
public:
    void Reset() { *this = {}; }
    void Read(int64_t now, int64_t elapsed) {
        if (known_ && elapsed == elapsed_) {
            // The same reading as a frame ago: the clock stands (the game is paused), else at most a frame rate above the clock's.
            if (now - at_ > kStands) stands_ = true;
            return;
        }
        const int64_t started = now - elapsed;
        // A frame reads the clock a little sooner or later than the one before: that must not shake the video.
        const int64_t off = started - started_;
        started_ = known_ && !stands_ && std::abs(off) < kJump ? started_ + off / 16 : started;
        known_ = true;
        stands_ = false;
        elapsed_ = elapsed;
        at_ = now;
    }
    bool Known() const { return known_; }
    // What the clock says at `now`. It doesn't run on for longer than kSilence without a reading: then the game hangs.
    int64_t At(int64_t now) const {
        if (!known_) return 0;
        if (stands_) return elapsed_;
        return std::max<int64_t>(0, std::min(now, at_ + kSilence) - started_);
    }

private:
    static constexpr int64_t kStands = 500000, kJump = 300000, kSilence = 2500000;
    bool known_ = false, stands_ = false;
    int64_t started_ = 0, elapsed_ = 0, at_ = 0;
};

// How well a video kept up while a race was on: `shown` of the frames that were due.
struct Pace {
    int64_t due = 0, shown = 0;
    void Add(int64_t frames) { due += frames, ++shown; }
};
// Too few in too short a time say nothing.
inline bool Stutters(const Pace& pace) { return pace.due >= 180 && pace.shown * 10 < pace.due * 9; }

// The game's time per frame during races, with the window open and without.
struct FrameTimes {
    double seconds = 0;
    int64_t frames = 0;
    void Add(double one) { seconds += one, ++frames; }
    double Each() const { return frames ? seconds / static_cast<double>(frames) : 0; }
};
inline bool SlowsGame(const FrameTimes& with, const FrameTimes& without) {
    return with.seconds >= 5 && without.seconds >= 10 && with.Each() > without.Each() * 1.15;
}

// "00:12.345", a time before the race clock's start as 00:00.000.
struct ClockText { char text[24]; };
inline ClockText TextOf(int64_t at) {
    const long long ms = std::max<int64_t>(0, at) / 10000;
    ClockText out{};
    std::snprintf(out.text, sizeof out.text, ms >= 3600000 ? "%lld:%02lld:%02lld.%03lld" : "%02lld:%02lld.%03lld",
                  ms >= 3600000 ? ms / 3600000 : ms / 60000, ms >= 3600000 ? ms / 60000 % 60 : ms / 1000 % 60,
                  ms >= 3600000 ? ms / 1000 % 60 : ms % 1000, ms % 1000);
    return out;
}

}
