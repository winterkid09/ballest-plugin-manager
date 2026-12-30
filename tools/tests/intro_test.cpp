#undef NDEBUG
// The re-encodes' intro without the game: the card (pictures, lines of text, colours), its conversion to video, the fade,
// and how WriteTimeline puts it in front of a recording. With an argument (a picture, or "-" for none, then the map, its
// maker and the player, a file to write, and if wanted an avatar, the height, what the run achieved,
// its icon and its seconds, its day and an icon for before the map's name) it makes a card to look at instead.
#include "../../src/host/recorder/reencode.cpp"

#include <shellapi.h>
#include <wincodec.h>

#include <cassert>
#include <cstdio>
#include <ctime>

namespace {
using namespace recording;
using intro::Image;
using intro::Line;

Image Plain(unsigned width, unsigned height, uint8_t r, uint8_t g, uint8_t b) {
    Image image{width, height, Bytes(static_cast<size_t>(width) * height * 4, 255)};
    for (size_t i = 0; i < image.bgra.size(); i += 4) {
        image.bgra[i] = b;
        image.bgra[i + 1] = g;
        image.bgra[i + 2] = r;
    }
    return image;
}
// A solid block as wide as asked, 40 high, standing on row 60 of 80.
Line Block(unsigned width) {
    Bytes cover(static_cast<size_t>(width + 20) * 80, 0);
    for (unsigned y = 20; y < 60; ++y)
        for (unsigned x = 0; x < width; ++x) cover[static_cast<size_t>(y) * (width + 20) + 10 + x] = 255;
    return intro::CutLine(cover, width + 20, 0, 80, 60, 40);
}
struct Box { unsigned left = UINT_MAX, top = UINT_MAX, right = 0, bottom = 0; };
// Where one colour is, within the given part of the picture (shares of its sides).
Box Find(const Image& image, uint8_t r, uint8_t g, uint8_t b, double x0 = 0, double y0 = 0, double x1 = 1, double y1 = 1) {
    Box box;
    for (auto y = static_cast<unsigned>(y0 * image.height); y < static_cast<unsigned>(y1 * image.height); ++y)
        for (auto x = static_cast<unsigned>(x0 * image.width); x < static_cast<unsigned>(x1 * image.width); ++x) {
            const uint8_t* p = &image.bgra[(static_cast<size_t>(y) * image.width + x) * 4];
            if (p[0] != b || p[1] != g || p[2] != r) continue;
            box = {std::min(box.left, x), std::min(box.top, y), std::max(box.right, x + 1), std::max(box.bottom, y + 1)};
        }
    return box;
}
bool Near(double a, double b, double by) { return std::abs(a - b) <= by; }

// A picture as a PNG with its alpha (Save writes none).
Bytes Png(const Image& image) {
    using Microsoft::WRL::ComPtr;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    const auto ok = [](HRESULT result) { assert(SUCCEEDED(result)); };
    ok(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ok(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    ok(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    ok(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    ok(encoder->CreateNewFrame(&frame, nullptr));
    ok(frame->Initialize(nullptr));
    ok(frame->SetSize(image.width, image.height));
    ok(frame->SetPixelFormat(&format));
    ok(frame->WritePixels(image.height, image.width * 4, static_cast<UINT>(image.bgra.size()), const_cast<BYTE*>(image.bgra.data())));
    ok(frame->Commit());
    ok(encoder->Commit());
    STATSTG stat{};
    ok(stream->Stat(&stat, STATFLAG_NONAME));
    Bytes bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read = 0;
    ok(stream->Seek({}, STREAM_SEEK_SET, nullptr));
    ok(stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read));
    assert(read == bytes.size());
    return bytes;
}

void TestLines() {
    const Line line = Block(100);
    assert(line.width == 100 && line.height == 80 && line.baseline == 60 && line.cap == 40);
    assert(intro::CutLine(Bytes(80 * 80, 0), 80, 0, 80, 60, 40).Empty());
    const Line text = intro::WindowsLine(L"Ballest", true);
    assert(!text.Empty() && text.width > 100 && text.baseline > 0);
    assert(intro::WindowsLine(L"", true).Empty());
}

// Everything where the drawing has it (3840x2160), at any size: white text, the avatar, shadows and the blurred picture.
void TestCard() {
    const auto words = intro::Words(L"  Bevel\tUp \x3000 now ");
    assert(words.size() == 3 && words[0] == L"Bevel" && words[1] == L"Up" && words[2] == L"now" && intro::Words(L" ").empty());
    for (const auto& [width, height] : {std::pair{3840u, 2160u}, {1920u, 1080u}, {1280u, 720u}, {3440u, 1440u}}) {
        intro::Parts parts;
        parts.picture = Plain(400, 270, 90, 120, 150);
        parts.avatar = Plain(184, 184, 200, 100, 0);
        parts.name = {Block(100), Block(60)};
        parts.ranBy = {Block(60)};
        parts.player = {Block(120)};
        parts.mapBy = {Block(60), Block(40), Block(200)};
        const Image card = intro::Compose(parts, width, height);
        assert(card.width == width && card.height == height);
        const double unit = height / 2160.0, by = 1.5 + 6 * unit;     // (enlarged blocks have soft edges)
        const Box name = Find(card, 255, 255, 255, 0, 0, 1, 0.5), avatar = Find(card, 200, 100, 0);
        const Box ranBy = Find(card, 255, 255, 255, 0, 0.8, 0.5, 0.91), player = Find(card, 255, 255, 255, 0, 0.91, 0.5, 1);
        const Box maker = Find(card, 255, 255, 255, 0.5, 0.8, 1, 1);
        assert(Near(name.left, 55 * unit, by) && Near(name.top, 83 * unit, by) && Near(name.bottom, 225 * unit, by));
        assert(Near(avatar.left, 63 * unit, by) && Near(avatar.right, 247 * unit, by) && Near(avatar.top, 1906 * unit, by) &&
               Near(avatar.bottom, 2090 * unit, by));
        assert(Near(ranBy.left, 270 * unit, by) && Near(ranBy.top, 1909 * unit, by) && Near(ranBy.bottom, 1950 * unit, by));
        assert(Near(player.left, 270 * unit, by) && Near(player.top, 1990 * unit, by) && Near(player.bottom, 2081 * unit, by));
        assert(Near(maker.right, width - 66 * unit, by) && Near(maker.top, 2018 * unit, by) && Near(maker.bottom, 2088 * unit, by));
        // The picture plain where nothing is near, and darker right below the text and the avatar.
        const auto at = [&](double x, double y) { return &card.bgra[(static_cast<size_t>(y) * width + static_cast<size_t>(x)) * 4]; };
        assert(at(width / 2.0, height / 2.0)[0] == 150 && at(width / 2.0, height / 2.0)[2] == 90);
        assert(at(200 * unit, 234 * unit)[0] < 90 && at(150 * unit, 2094 * unit)[0] < 110 && at(maker.right - 50 * unit, 2092 * unit)[0] < 120);
    }
}

// Long names go on in further lines at the same size; the player and the maker never meet.
void TestWrapping() {
    const auto letters = [](unsigned count) {       // one word of blocks 30 wide, 10 apart
        const unsigned width = count * 40 + 20;
        Bytes cover(static_cast<size_t>(width) * 80, 0);
        for (unsigned y = 20; y < 60; ++y)
            for (unsigned x = 0; x < count * 40; ++x) if (x % 40 < 30) cover[static_cast<size_t>(y) * width + 10 + x] = 255;
        return intro::CutLine(cover, width, 0, 80, 60, 40);
    };
    for (const auto& [names, makers] : {std::pair{1u, 40u}, {40u, 1u}, {40u, 40u}, {8u, 8u}, {200u, 200u}})
        for (const bool broken : {false, true}) {   // as words, or as one endless word
            intro::Parts parts;
            parts.avatar = Plain(64, 64, 200, 100, 0);
            parts.ranBy = {Block(60)};
            if (broken) {
                parts.player = {letters(names * 3)};
                parts.mapBy = {letters(makers * 3)};
            } else {
                parts.player.assign(names, letters(3));
                parts.mapBy.assign(makers, letters(3));
            }
            const Image card = intro::Compose(parts, 1920, 1080);
            // Letters by the row they stand in: the player's are 45 or 46 high there, the maker's 35.
            unsigned playerRight = 0, makerLeft = 1920;
            const auto white = [&](unsigned x, unsigned y) {
                const uint8_t* p = &card.bgra[(static_cast<size_t>(y) * 1920 + x) * 4];
                return p[0] == 255 && p[1] == 255 && p[2] == 255;
            };
            for (unsigned x = 0; x < 1920; ++x)
                for (unsigned y = 0; y < 1080; ++y) {
                    if (!white(x, y)) continue;
                    unsigned run = 0;
                    while (y + run < 1080 && white(x, y + run)) ++run;
                    if (run >= 41) playerRight = std::max(playerRight, x);
                    else if (run >= 32) makerLeft = std::min(makerLeft, x);
                    y += run;
                }
            assert(playerRight > 135 && makerLeft < 1888 && playerRight + 60 < makerLeft);
            assert(Near(Find(card, 255, 255, 255, 0.5).right, 1887, 2));
        }
    // The map's name keeps its size, goes on below, and may run into everything else or off the card.
    intro::Parts parts;
    parts.name.assign(12, letters(6));
    const Image card = intro::Compose(parts, 1920, 1080);
    const Box name = Find(card, 255, 255, 255);
    assert(Near(name.top, 41.5, 1.5) && name.right <= 1887 && name.bottom > 112 + 109);
    parts.name.assign(300, letters(6));
    assert(Find(intro::Compose(parts, 1920, 1080), 255, 255, 255).bottom > 1070);
    assert(!intro::Compose({}, 640, 360).Empty());      // nothing at all still gives a card
}

// What the run achieved: beside the player as the drawing has it, above when it would meet the maker, never over either.
void TestRun() {
    assert(intro::TimeText(53.552) == L"00:53.552" && intro::TimeText(12.3966) == L"00:12.396" && intro::TimeText(0) == L"00:00.000");
    assert(intro::TimeText(754.0009) == L"12:34.000" && intro::TimeText(3723.004) == L"1:02:03.004");
    // A green disc as the icons have it, 240 of 256, see-through around it.
    Image disc = Plain(256, 256, 0, 200, 0);
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x)
            disc.bgra[static_cast<size_t>(y * 256 + x) * 4 + 3] = std::hypot(x - 127.5, y - 127.5) < 120 ? 255 : 0;
    const Bytes icon = Png(disc);
    Image back;
    assert(intro::Load(icon.data(), icon.size(), back) && back.width == 256 && back.bgra[3] == 0 && back.bgra[(128 * 256 + 128) * 4 + 3] == 255);
    assert(!intro::Load(nullptr, 0, back) && !intro::Load(icon.data(), 20, back));
    intro::Parts parts;
    parts.picture = Plain(400, 270, 90, 120, 150);
    parts.avatar = Plain(184, 184, 200, 100, 0);
    parts.ranBy = {Block(60)};
    parts.player = {Block(120)};
    parts.mapBy = {Block(60)};
    parts.achievement = {Block(100)};
    parts.time = {Block(200)};
    parts.icon = icon.data();
    parts.iconSize = icon.size();
    for (const auto& [width, height] : {std::pair{3840u, 2160u}, {1920u, 1080u}}) {
        const double unit = height / 2160.0, by = 2 + 6 * unit, from = 270 + 120 * 91 / 40.0 + 61;
        const Image card = intro::Compose(parts, width, height);
        const Box seen = Find(card, 0, 200, 0), avatar = Find(card, 200, 100, 0);
        assert(Near(seen.left, from * unit, by) && Near(seen.right, (from + 184) * unit, by) && Near(seen.top, 1906 * unit, by) &&
               Near(seen.bottom, 2090 * unit, by) && avatar.left < seen.left);
        const double x0 = (from + 195) * unit / width;
        const Box label = Find(card, 255, 255, 255, x0, 0.8, 0.5, 0.91), time = Find(card, 255, 255, 255, x0, 0.91, 0.5, 1);
        assert(Near(label.left, (from + 207) * unit, by) && Near(label.bottom, 1952 * unit, by) && Near(time.left, (from + 207) * unit, by) &&
               Near(time.bottom, 2077 * unit, by) && Near(time.top, 1986 * unit, by));
        // A longer maker's name leaves no room: the run goes above the player, in line with the avatar.
        intro::Parts crowded = parts;
        crowded.mapBy = {Block(1400)};
        const Image stacked = intro::Compose(crowded, width, height);
        const Box above = Find(stacked, 0, 200, 0), below = Find(stacked, 200, 100, 0);
        assert(Near(above.left, 63 * unit, by) && Near(above.bottom, 1861 * unit, by) && above.bottom < below.top &&
               Near(below.top, avatar.top, 1) && Near(above.right - above.left, 184 * unit, by));
        // The same for a player's name of several lines, which it goes above too.
        crowded.player.assign(12, Block(200));
        const Image tall = intro::Compose(crowded, width, height);
        assert(Find(tall, 0, 200, 0).bottom < Find(tall, 200, 100, 0).top && Find(tall, 200, 100, 0).top < below.top);
    }
    parts.icon = nullptr;       // without the icon the texts start where it would
    assert(Find(intro::Compose(parts, 1920, 1080), 0, 200, 0).right == 0);
}

// The day of the run in the upper right corner, in line with the map's name, which leaves it room in its first line only.
void TestDate() {
    std::tm noon{};
    noon.tm_year = 126;
    noon.tm_mon = 11;
    noon.tm_mday = 28;
    noon.tm_hour = 12;
    noon.tm_isdst = -1;
    assert(intro::DateText(std::mktime(&noon)) == L"2026-12-28");
    for (const auto& [width, height] : {std::pair{3840u, 2160u}, {1920u, 1080u}, {1280u, 720u}, {3440u, 1440u}}) {
        const double unit = height / 2160.0, by = 1.5 + 6 * unit;
        intro::Parts parts;
        parts.date = {Block(240)};              // 420 wide on the drawing
        const Box date = Find(intro::Compose(parts, width, height), 255, 255, 255);
        assert(Near(date.right, width - 66 * unit, by) && Near(date.left, width - 486 * unit, by) && Near(date.top, 83 * unit, by) &&
               Near(date.bottom, 153 * unit, by));
        // A name of many words: its first line ends before the date, the others at the margin.
        parts.name.assign(60, Block(20));
        const Image card = intro::Compose(parts, width, height);
        const double second = 260 * unit / height, third = 460 * unit / height;
        const Box beside = Find(card, 255, 255, 255, 0, 160 * unit / height, 1, second), below = Find(card, 255, 255, 255, 0, second, 1, third);
        assert(beside.right <= width - (486 + 130) * unit + by && beside.right > width - (486 + 130 + 170) * unit);
        assert(below.right > width - (66 + 170) * unit && below.right <= width - 66 * unit + by);
        // One endless word is broken there, too.
        parts.name = {Block(3000)};
        assert(Find(intro::Compose(parts, width, height), 255, 255, 255, 0, 160 * unit / height, 1, second).right <= width - (486 + 130) * unit + by);
    }
}

// An icon before the map's name: a disc like the run's, over the avatar, with all of the name's lines to its right.
void TestNameIcon() {
    Image disc = Plain(256, 256, 0, 200, 0);
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x)
            disc.bgra[static_cast<size_t>(y * 256 + x) * 4 + 3] = std::hypot(x - 127.5, y - 127.5) < 120 ? 255 : 0;
    const Bytes icon = Png(disc);
    intro::Parts parts;
    parts.picture = Plain(400, 270, 90, 120, 150);
    parts.name.assign(40, Block(40));
    parts.nameIcon = icon.data();
    parts.nameIconSize = icon.size();
    for (const auto& [width, height] : {std::pair{3840u, 2160u}, {1920u, 1080u}}) {
        const double unit = height / 2160.0, by = 2 + 6 * unit;
        const Image card = intro::Compose(parts, width, height);
        const Box seen = Find(card, 0, 200, 0), name = Find(card, 255, 255, 255);
        assert(Near(seen.left, 63 * unit, by) && Near(seen.right, 247 * unit, by) && Near(seen.top, 62 * unit, by) &&
               Near(seen.bottom, 246 * unit, by));
        assert(Near(name.left, 295 * unit, by) && Near(name.top, 83 * unit, by) && name.bottom > 445 * unit && name.right <= width - 66 * unit + by);
    }
}

// A beaten world record's other words, and a run without a time.
void TestFormer() {
    intro::Parts parts;
    parts.player = {Block(20)};
    parts.achievement = {Block(100)};
    parts.time = {Block(60)};
    const auto label = [&](bool beaten) {
        const Box box = Find(intro::Compose(parts, 3840, 2160), 255, 255, 255, 0.04, 0.85, 1, 0.91);
        const Box former = Find(intro::Compose(parts, 3840, 2160, true), 255, 255, 255, 0.04, 0.85, 1, 0.91);
        const Box& of = beaten ? former : box;
        return static_cast<double>(of.right) - of.left;
    };
    assert(Near(label(false), 102.5, 8) && Near(label(true), 102.5, 8));      // (nothing else to say)
    parts.former = {Block(200)};
    assert(Near(label(false), 102.5, 8) && Near(label(true), 205, 8));
    parts.time.clear();
    assert(Near(label(false), 102.5, 8));
}

// The blur: an edge in the picture becomes that of a Gaussian of 8 pixels on a 2160 high card, 4 on a 1080 one.
void TestBlur() {
    intro::Parts parts;
    parts.picture = Plain(1920, 1080, 0, 0, 0);
    for (unsigned y = 0; y < 1080; ++y)
        for (unsigned x = 960; x < 1920; ++x) std::memset(&parts.picture.bgra[(static_cast<size_t>(y) * 1920 + x) * 4], 255, 3);
    const Image card = intro::Compose(parts, 1920, 1080);
    for (int d = -14; d < 14; ++d)
        assert(Near(card.bgra[(540 * 1920 + 960 + d) * 4], 127.5 * (1 + std::erf((d + 0.5) / 4 / std::sqrt(2.0))), 2));
}

void TestFiles() {
    const std::wstring path = L"build\\intro-test.png";
    Image image = Plain(64, 36, 10, 200, 30), back;
    image.bgra[4 * 65] = 77;
    assert(intro::Save(image, path) && intro::Load(path, back));
    assert(back.width == 64 && back.height == 36);
    for (size_t i = 0; i < image.bgra.size(); ++i)
        if (i % 4 != 3) assert(back.bgra[i] == image.bgra[i]);
    DeleteFileW(path.c_str());
    assert(!intro::Load(path, back) && !intro::Load(L"", back) && !intro::Save({}, path));
    const Image filled = intro::Fill(Plain(100, 100, 1, 2, 3), 160, 90);
    assert(filled.width == 160 && filled.height == 90 && filled.bgra[2] == 1);
}

uint16_t Sample10(const Bytes& p, size_t i) {
    uint16_t v;
    std::memcpy(&v, &p[i * 2], 2);
    return static_cast<uint16_t>(v >> 6);
}

void TestVideo() {
    const size_t nv12 = 16 * 8 * 3 / 2;
    intro::Overlay white(Plain(16, 8, 255, 255, 255), 16, 8, true), tvWhite(Plain(16, 8, 255, 255, 255), 16, 8, false);
    assert(white.Card(nv12)[0] == 255 && white.Card(nv12)[128] == 128 && tvWhite.Card(nv12)[0] == 235);
    assert(Sample10(white.Card(nv12 * 2), 0) == 1023 && Sample10(tvWhite.Card(nv12 * 2), 0) == 940);
    // Ballest Pink in BT.709.
    intro::Overlay pink(Plain(16, 8, 0xf8, 0x28, 0x84), 16, 8, true);
    const Bytes& p = pink.Card(nv12);
    const double y = 0.2126 * 0xf8 + 0.7152 * 0x28 + 0.0722 * 0x84;
    assert(Near(p[0], y, 1) && Near(p[128], 128 + (0x84 - y) / 1.8556, 1) && Near(p[129], 128 + (0xf8 - y) / 1.5748, 1));
    bool refused = false;
    try { pink.Card(nv12 + 1); } catch (const Failure&) { refused = true; }
    assert(refused);
    constexpr int64_t kSecond = 10000000;
    // The fade: the card at first, the recording at the end, in between a mix, in both depths.
    uint8_t before = 255;
    for (int64_t at = 0; at <= kSecond; at += kSecond / 10) {
        Bytes frame(nv12, 50), deep(nv12 * 2, 0);
        white.Fade(frame, at, kSecond);
        white.Fade(deep, at, kSecond);
        assert(frame[0] <= before && Near(Sample10(deep, 0) / 4.0 * 205 / 255 + 50, frame[0], 2));
        before = frame[0];
        if (at == 0) assert(frame[0] == 255);
    }
    assert(before == 50);
    Bytes sound(48000 * 4, 0);
    for (size_t i = 0; i < sound.size(); i += 2) sound[i + 1] = 0x40;
    intro::Overlay::FadeSound(sound, 0, kSecond);
    const auto level = [&](size_t i) { int16_t v; std::memcpy(&v, &sound[i * 4], 2); return v; };
    assert(level(0) == 0 && level(24000) > 7000 && level(24000) < 9500 && level(47999) >= 0x3ffe);
}

// A recording of `frames` frames at 60 fps whose sound comes a little ahead, as recordings have it.
struct FakeSource final : InputSource {
    int frames, sent = 0, sounds = 0;
    int64_t late = 0;               // how long after its slot each picture comes
    explicit FakeSource(int count) : frames(count) { width = 16; height = 8; }
    void Seek(int64_t, int64_t) override {}
    int64_t Span() const override { return frames * 10000000LL / 60; }
    bool FullRange() const override { return true; }
    bool Next(Item& item) override {
        const int64_t video = sent * 10000000LL / 60, audio = sounds * 100000LL;
        const bool more = sent < frames, noise = audio < Span();
        if (!more && !noise) return false;
        if (noise && (!more || audio <= video + 200000)) {
            item = {false, audio, 100000, Bytes(480 * 4, 0x11)};
            ++sounds;
        } else {
            item = {true, video + late, 166666, Bytes(16 * 8 * 3 / 2, 50)};
            ++sent;
        }
        return true;
    }
};
struct FakeEncoder {
    struct Shown { int64_t at; uint8_t luma; };
    std::vector<Shown> frames;
    std::vector<AudioChunk> sound;
    int64_t furthest = 0;           // the most sound and picture were apart
    bool Has(int64_t) { return false; }
    void Frame(const Bytes& pixels, int64_t at, int64_t) {
        assert(pixels.size() == 16 * 8 * 3 / 2);
        frames.push_back({at, pixels[0]});
    }
    void Audio(AudioChunk chunk) {
        if (!sound.empty()) assert(chunk.at == sound.back().at + static_cast<int64_t>(sound.back().data.size()) / 4 * 10000000 / 48000);
        else assert(chunk.at == 0);
        furthest = std::max(furthest, chunk.at - (frames.empty() ? 0 : frames.back().at));
        sound.push_back(std::move(chunk));
    }
};

void TestTiming() {
    // Not known: a second. The fade ends as the race clock starts; only a very short countdown makes the file longer.
    assert(intro::TimingFor(-1).lead == 0 && intro::TimingFor(-1).fade == 10000000);
    for (const int64_t countdown : {5000000LL, 9310000LL, 11004321LL, 31000000LL}) {
        const intro::Timing timing = intro::TimingFor(countdown);
        assert(timing.lead == 0 && timing.fade == countdown / 10000 * 10000);
    }
    for (const int64_t countdown : {0LL, 1234567LL, 4990000LL}) {
        const intro::Timing timing = intro::TimingFor(countdown);
        assert(timing.fade == intro::kShortestFade && timing.lead == timing.fade - countdown / 10000 * 10000);
    }
}

void TestTimeline() {
    intro::Overlay card(Plain(16, 8, 255, 255, 255), 16, 8, true);
    const auto fit = [](Bytes&) {};
    for (const unsigned fps : {60u, 30u, 24u}) {
        FakeSource plain(300);
        FakeEncoder without;
        WriteTimeline(plain, without, fps, nullptr, {}, fit, [](int64_t, int64_t) {});
        assert(without.frames.size() == fps * 5 && without.frames[0].luma == 50);
        // Whenever the race clock starts in the recording, the card begins to fade at once and is gone as the clock starts.
        for (const int64_t countdown : {-1LL, 0LL, 3000000LL, 9331234LL, 11000000LL, 20000000LL, 31000000LL}) {
            const intro::Timing timing = intro::TimingFor(countdown);
            const int64_t slot = 10000000 / fps + 1;
            FakeSource source(300);
            FakeEncoder out;
            int64_t length = 0;
            WriteTimeline(source, out, fps, &card, timing, fit, [&](int64_t, int64_t whole) { length = whole; });
            assert(length == source.Span() + timing.lead);
            if (!timing.lead) assert(out.frames.size() == without.frames.size() && out.sound.size() == without.sound.size());
            for (size_t i = 0; i < out.frames.size(); ++i) {
                const auto& frame = out.frames[i];
                assert(frame.at == static_cast<int64_t>(i * 10000000ULL / fps));
                if (i == 0) assert(frame.luma == 255);
                else if (frame.at >= timing.fade + slot) assert(frame.luma == 50);
                else assert(frame.luma <= out.frames[i - 1].luma);
                if (Near(static_cast<double>(frame.at), static_cast<double>(timing.fade / 2), static_cast<double>(slot) / 2))
                    assert(frame.luma > 115 && frame.luma < 190);
            }
            // Silence, then the recording's sound in step with its pictures, rising from nothing.
            for (const AudioChunk& chunk : out.sound) {     // (that it has no gaps, FakeEncoder checks)
                if (chunk.at < timing.lead)
                    assert(std::all_of(chunk.data.begin(), chunk.data.end(), [](uint8_t b) { return b == 0; }));
                else if (chunk.at >= timing.fade) assert(chunk.data[1] == 0x11);
            }
            assert(std::all_of(out.sound[0].data.begin(), out.sound[0].data.begin() + 4, [](uint8_t b) { return b == 0; }));
            assert(out.furthest <= 2000000);                // never far apart: the MP4 writer waits for both
        }
        // A recording whose first picture comes after its first slot begins with that picture all the same.
        for (const int64_t countdown : {3000000LL, 9331234LL}) {
            FakeSource source(300);
            source.late = 10000000 / fps;
            FakeEncoder out;
            WriteTimeline(source, out, fps, &card, intro::TimingFor(countdown), fit, [](int64_t, int64_t) {});
            assert(out.frames[0].at == 0 && out.frames[0].luma == 255 && out.frames.back().luma == 50);
        }
    }
}

intro::Text WindowsText(const std::wstring& text, bool bold) {
    intro::Text words;
    for (const std::wstring& word : intro::Words(text)) words.push_back(intro::WindowsLine(word, bold));
    return words;
}
bool ReadAll(const wchar_t* path, Bytes& out) {
    FILE* file = _wfopen(path, L"rb");
    if (!file) return false;
    for (int c; (c = std::fgetc(file)) != EOF;) out.push_back(static_cast<uint8_t>(c));
    std::fclose(file);
    return true;
}
int Sample(int argc, wchar_t** argv) {
    if (argc < 6 || argc > 13) return 2;
    intro::Parts parts;
    if (std::wstring(argv[1]) != L"-") parts.file = argv[1];
    parts.name = WindowsText(argv[2], true);
    if (*argv[3]) parts.mapBy = WindowsText(std::wstring(L"Map by ") + argv[3], false);
    parts.ranBy = WindowsText(L"Ran By", false);
    parts.player = WindowsText(argv[4], false);
    if (argc > 6 && !intro::Load(argv[6], parts.avatar)) return 1;
    const unsigned height = argc > 7 ? static_cast<unsigned>(_wtoi(argv[7])) : 1080;
    Bytes icon, nameIcon;
    if (argc > 10) {
        parts.achievement = WindowsText(argv[8], false);
        parts.time = WindowsText(intro::TimeText(_wtof(argv[10])), false);
        if (!ReadAll(argv[9], icon)) return 1;
        parts.icon = icon.data();
        parts.iconSize = icon.size();
    }
    if (argc > 11) parts.date = WindowsText(argv[11], false);
    if (argc > 12) {
        if (!ReadAll(argv[12], nameIcon)) return 1;
        parts.nameIcon = nameIcon.data();
        parts.nameIconSize = nameIcon.size();
    }
    return intro::Save(intro::Compose(parts, height * 16 / 9, height), argv[5]) ? 0 : 1;
}
}

int main() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);     // (as the picture and names may need)
    if (argc > 1) return Sample(argc, argv);
    TestLines();
    TestCard();
    TestWrapping();
    TestRun();
    TestDate();
    TestNameIcon();
    TestFormer();
    TestBlur();
    TestFiles();
    TestVideo();
    TestTiming();
    TestTimeline();
    std::puts("intro_test: ok");
    return 0;
}
