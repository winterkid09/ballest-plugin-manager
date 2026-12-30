#undef NDEBUG
// The recorder's status bar as drawn: its box, icon, text and chevron. Writes the picture to the file named, if any
// (then: which picture, which text).
#include "../../src/host/recorder/status_window.cpp"

#include "../../src/host/engine.hpp"
#include "../../src/host/ux.hpp"

#include <cassert>
#include <cstdio>
#include <string>

using namespace statuswindow;

int main(int argc, char** argv) {
    const unsigned char *icon = nullptr, *chevron = nullptr;
    size_t iconSize = 0, chevronSize = 0;
    assert(ux::PictureBytes(argc > 2 ? argv[2] : "recording_active_light_256.png", &icon, &iconSize) && ux::PictureBytes("pm-play.png", &chevron, &chevronSize));
    Source s;
    s.text = std::make_shared<const recording::intro::Line>(recording::intro::WindowsLine(eng::Widen(argc > 3 ? argv[3] : "recording"), false));
    assert(!s.text->Empty());
    s.heightPx = 72, s.iconPx = 60, s.padPx = 24, s.gapPx = 12, s.capPx = 28, s.chevronPx = 40, s.cornerPx = 20;     // at 4K
    assert(Decoded(icon, iconSize, s.iconPx, gIconPng, gIconPx, gIcon) && Decoded(chevron, chevronSize, s.chevronPx, gChevronPng, gChevronPx, gChevron));
    const Image whole = Compose(s);
    const auto at = [&](int x, int y) { return whole.pixels[static_cast<size_t>(y) * whole.width + x]; };
    assert(whole.height == 72 && whole.width > 200 && whole.width < 500);
    assert(at(0, 0) >> 24 == 0 && at(whole.width - 1, 71) >> 24 == 0);          // round corners
    assert(at(whole.width / 2, 1) == 0xa6000000);                               // black, 65 %
    int lit = 0, chevronLit = 0;
    for (int y = 0; y < whole.height; ++y)
        for (int x = 0; x < whole.width; ++x) {
            const uint32_t p = at(x, y), a = p >> 24;
            assert((p & 0xff) <= a && ((p >> 8) & 0xff) <= a && ((p >> 16) & 0xff) <= a);      // premultiplied
            const bool white = p == 0xffffffff;
            if (x >= 96 && x < whole.width - 76) lit += white;
            if (x >= whole.width - 64) chevronLit += white;
        }
    assert(lit > 300 && chevronLit > 50);
    const auto words = s.text;
    s.text = nullptr, s.chevronPx = 0;
    assert(Compose(s).width == 2 * 24 + 60);
    // The text alone, and the two lines, each with the chevron.
    s.iconPx = 0, s.chevronPx = 40, s.text = words;
    assert(Compose(s).width == whole.width - 60 - 12);
    s.text = nullptr, s.linesPx = 320, s.linePx = 2, s.lineGapPx = 6;
    const Image lines = Compose(s);
    assert(lines.width == 24 + 320 + 12 + 40 + 24);
    const auto line = [&](int y) { return lines.pixels[static_cast<size_t>(y) * lines.width + 100] & 0xff; };
    assert(line(30) == 0 && line(31) > 100 && line(32) > 100 && line(33) == 0 && line(38) == 0 && line(39) > 100 && line(40) > 100 && line(41) == 0);
    if (argc > 1) {
        recording::intro::Image out{static_cast<unsigned>(whole.width), static_cast<unsigned>(whole.height), {}};
        for (const uint32_t p : whole.pixels) {         // over the timer's blue
            const uint32_t rest = 255 - (p >> 24);
            const uint8_t behind[3] = {92, 58, 20};
            for (int c = 0; c < 3; ++c) out.bgra.push_back(static_cast<uint8_t>(((p >> (8 * c)) & 0xff) + behind[c] * rest / 255));
            out.bgra.push_back(255);
        }
        const std::string path = argv[1];
        assert(recording::intro::Save(out, std::wstring(path.begin(), path.end())));
    }
    std::puts("the recorder's bar has its box, icon, text and chevron");
}
