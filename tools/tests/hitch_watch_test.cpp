// The log line about the game's longest frame around a recording's end: which frames count, and whose time it was.
#include "../../src/host/recorder/hitch_watch.hpp"

#include <cstdio>

int main() {
    recording::HitchWatch watch;
    std::string line;
    int lines = 0;
    double now = 10;
    const auto frame = [&](double length, double worked) {
        if (const std::string said = watch.FrameBegins(now); !said.empty()) {
            line = said;
            ++lines;
        }
        watch.PartEnds("small", now + worked / 4);
        watch.PartEnds("large", now + worked);
        now += length;
    };
    frame(0.300, 0.001);                                    // more than a second before the end
    for (int i = 0; i < 150; ++i) frame(0.010, 0.001);
    frame(0.020, 0.001);
    watch.RecordingEnds(now);
    frame(0.080, 0.012);
    watch.RecordingEnds(now);                               // the next attempt dropped at once: still one line
    for (int i = 0; i < 150; ++i) frame(0.010, 0.001);
    frame(0.500, 0.001);                                    // after the second
    for (int i = 0; i < 150; ++i) frame(0.010, 0.001);
    const std::string expected =
        "Longest frame of the game in the second after the recording ended: 80.0 ms, of which the plugin manager 12.0 ms "
        "(most in large, 9.0 ms); in the second before: 10.0 ms";
    if (lines != 1 || line != expected) {
        std::printf("hitch_watch_test: FAILED: %d lines, the last: %s\n", lines, line.c_str());
        return 1;
    }
    std::puts("hitch_watch_test: ok");
}
