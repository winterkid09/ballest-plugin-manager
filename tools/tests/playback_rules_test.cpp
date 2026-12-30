// The playback window's rules (src/host/recorder/playback_rules.hpp): dragging, resizing, following the race clock, and when it is
// said to stutter or to slow the game down.
#include "../../src/host/recorder/playback_rules.hpp"

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>

using namespace playback;

int main() {
    const Box screen{0, 0, 2560, 1440}, work{0, 0, 2560, 1392}, second{2560, 0, 1920, 1080};
    const std::vector<Box> areas{screen, work};
    const double wide = 16.0 / 9;

    // Dragging: free in the middle, drawn to edges and corners within reach, both of the screen and above the taskbar.
    const Box start{1000, 500, 640, 360};
    assert((Moved(start, 50, 60, areas, 16) == Box{1050, 560, 640, 360}));
    assert((Moved(start, -990, -495, areas, 16) == Box{0, 0, 640, 360}));                  // top left
    assert((Moved(start, 910, 535, areas, 16) == Box{1920, 1032, 640, 360}));              // bottom right, on the taskbar's edge
    assert((Moved(start, 0, 575, areas, 16) == Box{1000, 1080, 640, 360}));                // the screen's own bottom
    assert((Moved(start, 1000 + 17, 0, {second}, 16).x == 2017));                          // not to a screen that is far away
    // Beside the game's window, too: its right edge against the game's left one.
    assert((Moved({100, 100, 640, 360}, 0, 0, {Box{750, 0, 1280, 720}}, 16).x == 110));

    // Resizing from every side and corner: always the video's shape, the opposite side where it was.
    for (const double aspect : {wide, 21.0 / 9, 4.0 / 3}) {
        const Box from{800, 400, 640, HeightFor(640, aspect)};
        for (const unsigned sides : {1u, 2u, 4u, 8u, 5u, 6u, 9u, 10u})
            for (int dx = -900; dx <= 900; dx += 37)
                for (int dy = -900; dy <= 900; dy += 41) {
                    const Box to = Resized(from, sides, dx, dy, aspect, 200, screen, areas, 12);
                    assert(to.height == HeightFor(to.width, aspect));
                    assert(to.width >= 200 && to.width <= screen.width && to.height <= screen.height);
                    if (sides & kLeft) assert(to.Right() == from.Right());
                    if (sides & kRight) assert(to.x == from.x);
                    if (sides & kTop) assert(to.Bottom() == from.Bottom());
                    if (sides & kBottom) assert(to.y == from.y);
                }
    }
    assert((Resized(start, kRight | kBottom, 0, 0, wide, 200, screen, areas, 12) == start));
    assert(Resized(start, kRight, 915, 0, wide, 200, screen, areas, 12).Right() == 2560);   // drawn to the screen's edge
    // One in the lower right corner stays in it when its left or top side is dragged.
    const Box corner{1920, 1032, 640, 360};
    for (const unsigned side : {kLeft, kTop}) {
        const Box to = Resized(corner, side, -160, -90, wide, 200, screen, areas, 12);
        assert(to.Right() == 2560 && to.Bottom() == 1392 && to.width == 800 && to.height == 450);
    }

    assert(SidesAt(300, 180, 640, 360, 8) == 0);
    assert(SidesAt(2, 180, 640, 360, 8) == kLeft && SidesAt(637, 180, 640, 360, 8) == kRight);
    assert(SidesAt(300, 1, 640, 360, 8) == kTop && SidesAt(300, 358, 640, 360, 8) == kBottom);
    assert(SidesAt(2, 20, 640, 360, 8) == (kLeft | kTop) && SidesAt(620, 358, 640, 360, 8) == (kRight | kBottom));

    // The race clock, read 60 times a second a little unevenly: never off by more than the unevenness, never backwards by much.
    RaceClock clock;
    assert(!clock.Known() && clock.At(5) == 0);
    const int64_t begin = 1000000000, frame = 166667;
    int64_t last = 0;
    for (int k = 0; k < 600; ++k) {
        const int64_t elapsed = k * frame, late = (k * 7919) % 40000;       // up to 4 ms
        clock.Read(begin + elapsed + late, elapsed);
        for (int part = 0; part < 4; ++part) {
            const int64_t now = begin + elapsed + late + part * frame / 4, at = clock.At(now);
            assert(std::abs(at - (now - begin)) <= 40000);
            assert(at >= last - 5000);
            last = at;
        }
    }
    // Paused: it stands. Going on: at the clock again at once.
    const int64_t stood = 599 * frame;
    for (int k = 1; k < 60; ++k) clock.Read(begin + stood + k * frame, stood);
    assert(clock.At(begin + stood + 60 * frame) == stood);
    clock.Read(begin + stood + 61 * frame, stood + frame);
    assert(clock.At(begin + stood + 61 * frame) == stood + frame);
    // The game hangs: it doesn't run away.
    assert(clock.At(begin + stood + 61 * frame + 100000000) < stood + frame + 3000000);
    clock.Reset();
    assert(!clock.Known());

    Pace pace;
    for (int k = 0; k < 100; ++k) pace.Add(1);
    assert(!Stutters(pace) && pace.due == 100);
    for (int k = 0; k < 40; ++k) pace.Add(3);
    assert(Stutters(pace));                                     // 140 of 220
    assert((!Stutters({170, 20}) && !Stutters({1000, 900}) && Stutters({1000, 899})));

    FrameTimes with, without;
    for (int k = 0; k < 2500; ++k) without.Add(1 / 240.0);
    for (int k = 0; k < 600; ++k) with.Add(1 / 200.0);
    assert(!SlowsGame(with, without));                          // 3 s is too little to go by
    for (int k = 0; k < 600; ++k) with.Add(1 / 200.0);
    FrameTimes little;
    for (int k = 0; k < 1200; ++k) little.Add(1 / 215.0);
    assert(!SlowsGame(little, without));                        // a tenth more isn't worth a word
    assert(SlowsGame(with, without) && !SlowsGame(without, without) && !SlowsGame(with, {}));

    assert(std::string(TextOf(-5).text) == "00:00.000" && std::string(TextOf(123459999).text) == "00:12.345");
    assert(std::string(TextOf(37230040000).text) == "1:02:03.004");
    std::puts("playback rules: ok");
}
