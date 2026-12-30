#undef NDEBUG
#include "../../src/host/recorder/capture_format_utils.hpp"

#include <cassert>
#include <cstdio>

using namespace recording;

namespace {
Options Make(unsigned width, unsigned height, unsigned fps, unsigned bitrate, Codec codec = Codec::H265) {
    Options options;
    options.width = width;
    options.height = height;
    options.fps = fps;
    options.bitrate = bitrate;
    options.codec = codec;
    return options;
}

void TestFrameGrid() {
    FrameGrid grid;
    grid.Reset(60, 0);
    assert(grid.At(0) == 0 && grid.At(1) == 166666 && grid.At(2) == 333333 && grid.Duration() == 166666);
    grid.Reset(120, 0);
    assert(grid.At(0) == 0 && grid.At(1) == 83333 && grid.At(2) == 166666 && grid.Duration() == 83333);
    grid.Reset(144, 0);
    assert(grid.At(0) == 0 && grid.At(1) == 69444 && grid.At(2) == 138888 && grid.Duration() == 69444);

    grid.Reset(60, 1000);
    assert(grid.At(0) == 1000 && grid.Time() == 1000);
    grid.slot = 2;
    assert(grid.Time() == 1000 + 333333 && grid.Duration() == 500000 - 333333);
}

void TestWidenNarrow() {
    const Bytes nv12 = {16, 128, 255};
    assert((WidenTo10Bit(nv12, true) == Bytes{16, 16, 128, 128, 255, 255}));
    assert((WidenTo10Bit(nv12, false) == Bytes{0, 16, 0, 128, 0, 255}));
    assert(NarrowTo8Bit(WidenTo10Bit(nv12, true)) == nv12);
    assert(NarrowTo8Bit(WidenTo10Bit(nv12, false)) == nv12);
}

void TestLevels() {
    assert(HevcLevel(Make(1920, 1080, 60, 20000000)) == 123);
    assert(HevcLevel(Make(2560, 1440, 60, 20000000)) == 150);
    assert(HevcLevel(Make(3840, 2160, 60, 60000000)) == 156);
    assert(Av1Level(Make(1920, 1080, 60, 20000000, Codec::AV1)) == 9);
    assert(Av1Level(Make(2560, 1440, 60, 20000000, Codec::AV1)) == 12);
    assert(Av1Level(Make(3840, 2160, 60, 60000000, Codec::AV1)) == 14);
}

void TestPictureFormats() {
    const std::vector<PictureFormat> h264 = PictureFormats(Codec::H264);
    assert(h264.size() == 2);
    assert(!h264[0].tenBit && h264[0].colour == Colour::Limited);
    assert(!h264[1].tenBit && h264[1].colour == Colour::Unspecified);
    for (Codec codec : {Codec::H265, Codec::AV1}) {
        const std::vector<PictureFormat> formats = PictureFormats(codec);
        assert(formats.size() == 4);
        assert(formats[0].tenBit && formats[0].colour == Colour::Full);
        assert(formats[1].tenBit && formats[1].colour == Colour::Limited);
        assert(!formats[2].tenBit && formats[2].colour == Colour::Full);
        assert(!formats[3].tenBit && formats[3].colour == Colour::Limited);
    }
}

void TestForFormat() {
    const PictureFormat ten{true, Colour::Full}, eight{false, Colour::Full};
    Options options = Make(1920, 1080, 60, 20000000);
    options.autoBitrate = true;
    assert(ForFormat(options, ten).bitrate == 20000000);
    assert(ForFormat(options, eight).bitrate == 16000000);
    options.bitrate = 22000000;
    assert(ForFormat(options, eight).bitrate == 18000000);
    options.codec = Codec::AV1;
    assert(ForFormat(options, eight).bitrate == 18000000);
    options.codec = Codec::H264;
    assert(ForFormat(options, eight).bitrate == 22000000);

    options = Make(1920, 1080, 60, 20000000);
    options.autoBitrate = false;
    assert(ForFormat(options, eight).bitrate == 20000000);
    assert(ForFormat(options, ten).bitrate == 20000000);
}

bool Lower(unsigned width, unsigned height, unsigned& outWidth, unsigned& outHeight) {
    outWidth = outHeight = 0;
    return NextLowerResolution(width, height, outWidth, outHeight);
}

void TestResolutionLadder() {
    unsigned w = 0, h = 0;
    assert(Lower(3840, 2160, w, h) && w == 2560 && h == 1440);
    assert(Lower(2560, 1440, w, h) && w == 1920 && h == 1080);
    assert(Lower(1920, 1080, w, h) && w == 1600 && h == 900);
    assert(Lower(1600, 900, w, h) && w == 1280 && h == 720);
    assert(Lower(1280, 720, w, h) && w == 960 && h == 540);
    assert(!Lower(960, 540, w, h) && w == 0 && h == 0);
    // Sizes between or outside the standard ones land on a standard one, never on an in-between size.
    assert(Lower(7680, 4320, w, h) && w == 3840 && h == 2160);
    assert(Lower(3440, 1440, w, h) && w == 2560 && h == 1440);
    assert(Lower(1024, 576, w, h) && w == 960 && h == 540);
    assert(!Lower(256, 144, w, h));
}

bool LowerFps(unsigned fps, unsigned& outFps) {
    outFps = 0;
    return NextLowerFramerate(fps, outFps);
}

void TestFramerateLadder() {
    unsigned fps = 0;
    const auto after = [&](unsigned at, unsigned managed) { return LowerFramerateAfter(at, managed, fps) ? fps : 0; };
    assert(after(240, 117) == 120 && after(240, 110) == 120 && after(240, 0) == 200 && after(240, 190) == 200);
    // The other refresh rates a screen may have: 120 is the next rate, or never passed.
    for (unsigned rate : {144u, 165u, 180u, 200u, 240u, 360u, 480u, 600u}) assert(after(rate, 70) == 120);
    assert(after(480, 200) == 200 && after(360, 230) == 240);
    // 120 and below are each tried for real, however little the faster rate managed.
    assert(after(240, 92) == 120 && after(240, 40) == 120 && after(600, 40) == 120 && after(120, 85) == 90);
    assert(after(120, 40) == 90 && after(90, 40) == 60 && after(60, 30) == 0);
    assert(LowerFps(600, fps) && fps == 480);
    assert(LowerFps(480, fps) && fps == 360);
    assert(LowerFps(360, fps) && fps == 300);
    assert(LowerFps(300, fps) && fps == 240);
    assert(LowerFps(240, fps) && fps == 200);
    assert(LowerFps(200, fps) && fps == 120);
    assert(LowerFps(120, fps) && fps == 90);
    assert(LowerFps(90, fps) && fps == 60);
    assert(!LowerFps(60, fps));
    assert(!LowerFps(30, fps));
    // A rate between two tiers lands on the largest one below it, never an in-between rate.
    assert(LowerFps(550, fps) && fps == 480);
    assert(LowerFps(75, fps) && fps == 60);
}

void TestAacFrameTime() {
    assert(AacFrameTime(0) == 0);
    assert(AacFrameTime(1) == 213333);
    assert(AacFrameTime(47) == 47LL * 1024 * 10000000 / 48000);
}
}

int main() {
    TestFrameGrid();
    TestWidenNarrow();
    TestLevels();
    TestPictureFormats();
    TestForFormat();
    TestResolutionLadder();
    TestFramerateLadder();
    TestAacFrameTime();
    std::puts("capture_format_utils tests passed");
    return 0;
}
