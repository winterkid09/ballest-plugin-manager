// The playback window in recordings (src/host/recorder/playback_inlay.hpp): which of its pictures goes on a frame, and where.
#undef NDEBUG
#include "../../src/host/recorder/playback_inlay.hpp"

#include <cassert>
#include <cstdio>

using namespace playback;
using recording::Bytes;

namespace {
constexpr unsigned kWidth = 32, kHeight = 16;
std::shared_ptr<const Shot> Filled(unsigned width, unsigned height, uint8_t with, bool fullRange = true) {
    auto shot = std::make_shared<Shot>();
    *shot = {width, height, fullRange, Bytes(width * height * 3 / 2, with)};
    return shot;
}
Bytes Frame(Inlay& inlay, int64_t at, bool ten = false) {
    Bytes frame(kWidth * kHeight * 3 / 2 * (ten ? 2 : 1), 1);
    inlay.Draw(frame, kWidth, kHeight, true, at);
    return frame;
}
size_t Count(const Bytes& frame, uint8_t with) {
    size_t n = 0;
    for (const uint8_t v : frame) n += v == with;
    return n;
}
}

int main() {
    Inlay inlay;
    constexpr int64_t kSecond = 10000000;
    // Off: nothing is asked for, kept or drawn.
    inlay.Show(kSecond, Filled(8, 4, 9));
    assert(Count(Frame(inlay, kSecond), 9) == 0 && !inlay.Wanted(kSecond));

    // On: the first frame asks for it, in the size and range it has itself.
    inlay.Enable(true);
    assert(!inlay.Wanted(kSecond));
    assert(Count(Frame(inlay, kSecond), 9) == 0);
    assert((inlay.Wanted(kSecond + 1) == Inlay::Video{kWidth, kHeight, true}));
    assert(!inlay.Wanted(3 * kSecond));             // the recording is over

    // The one that was on screen at the frame's time.
    inlay.Show(kSecond, Filled(8, 4, 9), 4, 2);
    inlay.Show(kSecond + 100, Filled(8, 4, 7), 6, 2);
    assert(Count(Frame(inlay, kSecond - 1), 9) == 0);
    Bytes frame = Frame(inlay, kSecond + 99);
    assert(Count(frame, 9) == 48 && Count(frame, 7) == 0);
    assert(frame[2 * kWidth + 4] == 9 && frame[2 * kWidth + 3] == 1 && frame[5 * kWidth + 11] == 9 && frame[6 * kWidth + 11] == 1);
    assert(frame[(kHeight + 1) * kWidth + 4] == 9 && frame[(kHeight + 2) * kWidth + 11] == 9 && frame[(kHeight + 3) * kWidth + 4] == 1);
    assert(Count(Frame(inlay, kSecond + 100), 7) == 48);

    // In 10 bits: the same picture.
    frame = Frame(inlay, kSecond + 100, true);
    assert(Count(frame, 7) == 96 && frame[(2 * kWidth + 6) * 2] == 7 && frame[(2 * kWidth + 5) * 2] == 1);

    // Sticking out on every side, and beside the frame.
    inlay.Show(kSecond + 200, Filled(8, 4, 5), -4, -2);
    assert(Count(Frame(inlay, kSecond + 200), 5) == 4 * 2 + 4);
    inlay.Show(kSecond + 300, Filled(8, 4, 5), 28, 14);
    assert(Count(Frame(inlay, kSecond + 300), 5) == 4 * 2 + 4);
    inlay.Show(kSecond + 400, Filled(8, 4, 5), 32, 0);
    assert(Count(Frame(inlay, kSecond + 400), 5) == 0);
    inlay.Show(kSecond + 500, Filled(64, 32, 5), -8, -8);
    assert(Count(Frame(inlay, kSecond + 500), 5) == kWidth * kHeight * 3 / 2);

    // Made for another recording's range, or hidden.
    inlay.Show(kSecond + 600, Filled(8, 4, 5, false), 0, 0);
    assert(Count(Frame(inlay, kSecond + 600), 5) == 0);
    inlay.Show(kSecond + 700, nullptr);
    assert(Count(Frame(inlay, kSecond + 700), 5) == 0);

    // A picture that stands still stays, however long ago it was drawn.
    inlay.Show(2 * kSecond, Filled(8, 4, 3), 0, 0);
    assert(Count(Frame(inlay, 60 * kSecond), 3) == 48);
    inlay.Enable(false);
    assert(Count(Frame(inlay, 60 * kSecond), 3) == 0);
    std::puts("playback inlay: ok");
}
