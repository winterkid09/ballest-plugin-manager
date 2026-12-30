// The input overlay in the recording (src/host/recorder/input_overlay.*): where and how it is drawn over NV12 and P010
// frames in both ranges, and which state a frame gets.
#include "../../src/host/recorder/input_overlay.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace recording;
using namespace recording::inputoverlay;

namespace {
int gFailed = 0;
void Expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("failed: %s\n", what);
    ++gFailed;
}
constexpr unsigned kWidth = 16, kHeight = 8;
Bytes Grey(bool ten, unsigned luma) {
    Bytes nv12(kWidth * kHeight * 3 / 2, 128);
    std::memset(nv12.data(), static_cast<int>(luma), kWidth * kHeight);
    return ten ? WidenTo10Bit(nv12, false) : nv12;
}
State Filled(int x, int y, unsigned w, unsigned h, uint8_t b, uint8_t g, uint8_t r, uint8_t a, float opacity = 1) {
    auto p = std::make_shared<Picture>(Picture{w, h, {}});
    for (unsigned i = 0; i < w * h; ++i) p->bgra.insert(p->bgra.end(), {b, g, r, a});
    return {kWidth, kHeight, {{p, x, y, opacity}}};
}
unsigned Sample(const Bytes& frame, size_t at) {
    if (frame.size() == kWidth * kHeight * 3 / 2) return frame[at];
    uint16_t v;
    std::memcpy(&v, &frame[at * 2], 2);
    return v >> 6;
}
size_t Luma(unsigned x, unsigned y) { return y * kWidth + x; }
size_t Chroma(unsigned x, unsigned y) { return (kHeight + y / 2) * kWidth + x / 2 * 2; }
bool Near(unsigned a, unsigned b, unsigned by = 1) { return a <= b + by && b <= a + by; }
}

int main() {
    for (const bool ten : {false, true})
        for (const bool full : {false, true}) {
            const unsigned unit = ten ? 4 : 1, white = full ? (ten ? 1023 : 255) : 235 * unit, black = full ? 0 : 16 * unit;
            const Bytes before = Grey(ten, 100);
            Bytes frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 255, 255, 255, 255));
            Expect(Near(Sample(frame, Luma(4, 2)), white) && Near(Sample(frame, Luma(7, 3)), white), "opaque white is white");
            Expect(Near(Sample(frame, Chroma(4, 2)), 128 * unit), "white has no colour");
            Expect(Sample(frame, Luma(3, 2)) == Sample(before, Luma(3, 2)) && Sample(frame, Luma(8, 2)) == Sample(before, Luma(8, 2)) &&
                   Sample(frame, Luma(4, 4)) == Sample(before, Luma(4, 4)), "pixels beside it stay");

            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 0, 0, 0, 255));
            Expect(Near(Sample(frame, Luma(5, 3)), black), "opaque black is black");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 0, 0, 0, 0));
            Expect(frame == before, "a clear picture changes nothing");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 128, 128, 128, 128));
            Expect(Near(Sample(frame, Luma(5, 3)), (white + Sample(before, Luma(5, 3))) / 2, unit), "half white is half way to white");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 255, 255, 255, 255, 0.5f));
            Expect(Near(Sample(frame, Luma(5, 3)), (white + Sample(before, Luma(5, 3))) / 2, unit), "white at half opacity too");
            Expect(Near(Sample(frame, Chroma(4, 2)), 128 * unit), "and it has no colour either");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 255, 255, 255, 255, 0));
            Expect(frame == before, "nor does one at no opacity change anything");
            State two = Filled(4, 2, 4, 2, 255, 255, 255, 255);
            two.parts.push_back(Filled(6, 2, 2, 2, 0, 0, 0, 255).parts[0]);
            two.parts.push_back({});
            Draw(frame, kWidth, kHeight, full, two);
            Expect(Near(Sample(frame, Luma(5, 3)), white) && Near(Sample(frame, Luma(6, 3)), black), "a later part is in front");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(4, 2, 4, 2, 0, 0, 255, 255));
            Expect(Sample(frame, Chroma(4, 2) + 1) > 200 * unit && Sample(frame, Chroma(4, 2)) < 128 * unit, "red is red");

            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(-2, -2, 40, 40, 255, 255, 255, 255));
            Expect(Near(Sample(frame, Luma(0, 0)), white) && Near(Sample(frame, Luma(15, 7)), white), "one that sticks out is cut");
            frame = before;
            Draw(frame, kWidth, kHeight, full, Filled(20, 2, 4, 2, 255, 255, 255, 255));
            Draw(frame, kWidth, kHeight, full, Filled(-9, 2, 4, 2, 255, 255, 255, 255));
            Expect(frame == before, "one outside is not drawn");
            State other = Filled(4, 2, 4, 2, 255, 255, 255, 255);
            other.videoWidth = 32;
            Draw(frame, kWidth, kHeight, full, other);
            Expect(frame == before, "one for another video size is not drawn");
        }

    Timeline timeline;
    Expect(!timeline.At(100), "nothing known, nothing drawn");
    const auto a = std::make_shared<State>(), b = std::make_shared<State>();
    for (int i = 0; i < 10; ++i) timeline.Set(100 + i * 10, i < 5 ? a : b);        // b from 150 on
    Expect(timeline.At(150) == a && timeline.At(159) == a, "a new state isn't on screen at once");
    Expect(timeline.At(160) == b && timeline.At(1000) == b, "it is after the frames it takes to get there");
    Expect(!timeline.At(105), "too early to know");
    timeline.Set(200, nullptr);
    timeline.Set(210, nullptr);
    timeline.Set(220, nullptr);
    Expect(!timeline.At(225), "hidden again");
    for (int i = 0; i < 5000; ++i) timeline.Set(1000 + i, a);
    Expect(timeline.At(6000) == a && !timeline.At(1100), "old states are let go");
    timeline.Clear();
    Expect(!timeline.At(6000), "cleared");

    Placed placed = PlaceOnVideo(3840, 2160, 1920, 1080);
    Expect(placed.x == 0 && placed.y == 0 && placed.scale == 0.5, "4K on 1080p");
    placed = PlaceOnVideo(2560, 1080, 1920, 1080);
    Expect(placed.x == 0 && placed.y == 135 && placed.scale == 0.75, "an ultrawide window has bars above and below");
    Expect(PlaceOnVideo(0, 1080, 1920, 1080).scale == 0, "no window, no place");
    Bytes strip(3 * 2 * 2 * 4);
    strip[(1 * 6 + 2) * 4 + 3] = 9;             // the second row, the second picture's first pixel
    const auto apart = Apart(strip.data(), 3, 2, 2);
    Expect(apart.size() == 3 && !apart[0] && !apart[2], "empty pictures are none");
    Expect(apart[1] && apart[1]->width == 2 && apart[1]->bgra[2 * 4 + 3] == 9, "the right part of the strip");

    // White at 40 % comes out of the render target as the curve makes it of 0.4 (170), but 102 is what goes over a picture.
    uint8_t half[] = {170, 170, 0, 102, 200, 90, 3, 255, 255, 255, 255, 230};
    const auto white = Apart(half, 1, 3, 1)[0];
    Expect(white && Near(white->bgra[0], 102) && white->bgra[2] == 0 && white->bgra[3] == 102, "see-through white is no brighter than it is");
    Expect(white && white->bgra[4] == 200 && white->bgra[5] == 90 && white->bgra[6] == 3, "opaque colours stay");
    Expect(white && white->bgra[8] == 230, "never more colour than there is of it");

    State flat = Filled(1, 1, 2, 2, 100, 100, 100, 128);
    Picture one = Flatten(flat, 0, 0, 4, 3);
    const auto pixel = [&](unsigned x, unsigned y) { return &one.bgra[(y * 4 + x) * 4]; };
    Expect(one.bgra.size() == 48 && pixel(1, 1)[0] == 100 && pixel(2, 2)[3] == 128 && pixel(0, 0)[3] == 0 && pixel(3, 1)[3] == 0, "one part, in its place");
    flat.parts.push_back(Filled(2, 1, 4, 1, 255, 0, 0, 255).parts[0]);
    one = Flatten(flat, 0, 0, 4, 3);
    Expect(pixel(2, 1)[0] == 255 && pixel(2, 1)[1] == 0 && pixel(2, 1)[3] == 255 && pixel(1, 1)[0] == 100, "the later part covers the first");
    flat.parts[1].opacity = 0.5f;
    one = Flatten(flat, 0, 0, 4, 3);
    Expect(Near(pixel(2, 1)[1], 50) && Near(pixel(2, 1)[3], 192), "half of it lets half of the first through");
    one = Flatten(flat, 2, 1, 4, 3);
    Expect(pixel(0, 0)[3] == Flatten(flat, 0, 0, 4, 3).bgra[(4 + 2) * 4 + 3], "another corner moves the picture");

    if (gFailed) return 1;
    std::printf("input_overlay_test: all checks passed\n");
    return 0;
}
