#include "input_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace recording::inputoverlay {
namespace {
constexpr double kRed = 0.2126, kBlue = 0.0722, kGreen = 1 - kRed - kBlue;     // BT.709

// One sample of a frame, 8 bits or 10 in the top of 16.
struct Samples {
    uint8_t* data;
    bool ten;
    double Get(size_t at) const {
        if (!ten) return data[at];
        uint16_t v;
        std::memcpy(&v, data + at * 2, 2);
        return v >> 6;
    }
    void Put(size_t at, double value) const {
        const auto v = static_cast<unsigned>(std::lround(std::clamp(value, 0.0, ten ? 1023.0 : 255.0)));
        if (!ten) {
            data[at] = static_cast<uint8_t>(v);
            return;
        }
        const auto wide = static_cast<uint16_t>(v << 6);
        std::memcpy(data + at * 2, &wide, 2);
    }
};
}

static void DrawPart(Bytes& frame, unsigned width, unsigned height, bool fullRange, const Part& part) {
    if (!part.picture || !(part.opacity > 0)) return;
    const Picture& picture = *part.picture;
    if (picture.bgra.size() < static_cast<size_t>(picture.width) * picture.height * 4) return;
    const double opacity = std::min(part.opacity, 1.0f);
    const bool ten = frame.size() != static_cast<size_t>(width) * height * 3 / 2;
    const Samples out{frame.data(), ten};
    const double most = ten ? 1023 : 255, unit = ten ? 4 : 1;       // as in intro.cpp
    const double lumaBase = fullRange ? 0 : 16 * unit, lumaSpan = fullRange ? most : 219 * unit;
    const double middle = 128 * unit, chromaSpan = fullRange ? most : 224 * unit;
    const int left = std::max(part.x, 0), top = std::max(part.y, 0);
    const int right = static_cast<int>(std::min<int64_t>(int64_t{part.x} + picture.width, width));
    const int bottom = static_cast<int>(std::min<int64_t>(int64_t{part.y} + picture.height, height));
    if (left >= right || top >= bottom) return;
    const auto at = [&](int x, int y) {
        return &picture.bgra[(static_cast<size_t>(y - part.y) * picture.width + static_cast<size_t>(x - part.x)) * 4];
    };
    for (int y = top; y < bottom; ++y)
        for (int x = left; x < right; ++x) {
            const uint8_t* p = at(x, y);
            if (!p[3]) continue;
            const double alpha = p[3] / 255.0 * opacity, luma = (kRed * p[2] + kGreen * p[1] + kBlue * p[0]) / 255 * opacity;
            const size_t to = static_cast<size_t>(y) * width + static_cast<size_t>(x);
            out.Put(to, lumaBase * alpha + lumaSpan * luma + out.Get(to) * (1 - alpha));
        }
    // A colour sample covers two by two pixels, some of which may lie outside the picture.
    for (int cy = top / 2; cy <= (bottom - 1) / 2; ++cy)
        for (int cx = left / 2; cx <= (right - 1) / 2; ++cx) {
            double b = 0, g = 0, r = 0, a = 0;
            for (int k = 0; k < 4; ++k) {
                const int x = cx * 2 + k % 2, y = cy * 2 + k / 2;
                if (x < left || x >= right || y < top || y >= bottom) continue;
                const uint8_t* p = at(x, y);
                b += p[0], g += p[1], r += p[2], a += p[3];
            }
            if (a == 0) continue;
            const double share = opacity / 1020;
            b *= share, g *= share, r *= share, a *= share;
            const double luma = kRed * r + kGreen * g + kBlue * b;
            const size_t to = static_cast<size_t>(height + static_cast<unsigned>(cy)) * width + static_cast<size_t>(cx) * 2;
            out.Put(to, middle * a + chromaSpan * (b - luma) / (2 * (1 - kBlue)) + out.Get(to) * (1 - a));
            out.Put(to + 1, middle * a + chromaSpan * (r - luma) / (2 * (1 - kRed)) + out.Get(to + 1) * (1 - a));
        }
}

void Draw(Bytes& frame, unsigned width, unsigned height, bool fullRange, const State& state) {
    const size_t samples = static_cast<size_t>(width) * height * 3 / 2;
    if (state.videoWidth != width || state.videoHeight != height || (frame.size() != samples && frame.size() != samples * 2)) return;
    for (const Part& part : state.parts) DrawPart(frame, width, height, fullRange, part);
}

Picture Flatten(const State& state, int x, int y, unsigned width, unsigned height) {
    Picture out{width, height, Bytes(static_cast<size_t>(width) * height * 4)};
    for (const Part& part : state.parts) {
        if (!part.picture || !(part.opacity > 0)) continue;
        const Picture& in = *part.picture;
        if (in.bgra.size() < static_cast<size_t>(in.width) * in.height * 4) continue;
        const auto opacity = static_cast<unsigned>(std::lround(std::min(part.opacity, 1.0f) * 255));
        for (unsigned row = 0; row < in.height; ++row) {
            const int64_t toY = int64_t{part.y} + row - y;
            if (toY < 0 || toY >= height) continue;
            for (unsigned column = 0; column < in.width; ++column) {
                const int64_t toX = int64_t{part.x} + column - x;
                if (toX < 0 || toX >= width) continue;
                const uint8_t* from = &in.bgra[(static_cast<size_t>(row) * in.width + column) * 4];
                if (!from[3]) continue;
                uint8_t* to = &out.bgra[(static_cast<size_t>(toY) * width + static_cast<size_t>(toX)) * 4];
                const unsigned rest = 255 - (from[3] * opacity + 127) / 255;
                for (int c = 0; c < 4; ++c)
                    to[c] = static_cast<uint8_t>(std::min(255u, (from[c] * opacity + 127) / 255 + (to[c] * rest + 127) / 255));
            }
        }
    }
    return out;
}

Placed PlaceOnVideo(int sourceWidth, int sourceHeight, unsigned videoWidth, unsigned videoHeight) {
    if (sourceWidth <= 0 || sourceHeight <= 0 || !videoWidth || !videoHeight) return {};
    const double scale = std::min(double(videoWidth) / sourceWidth, double(videoHeight) / sourceHeight);
    const int w = static_cast<int>(sourceWidth * scale), h = static_cast<int>(sourceHeight * scale);     // as ConfigureVideoProcessor
    return {double((static_cast<int>(videoWidth) - w) / 2), double((static_cast<int>(videoHeight) - h) / 2), scale};
}

namespace {
double ToLinear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double ToCurve(double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055; }
void MakeForCurve(uint8_t* bgra) {
    const uint8_t alpha = bgra[3];
    if (alpha == 0 || alpha == 255) return;
    for (int c = 0; c < 3; ++c)
        bgra[c] = static_cast<uint8_t>(std::lround(ToCurve(std::min(1.0, ToLinear(bgra[c] / 255.0) * 255 / alpha)) * alpha));
}
}

std::vector<std::shared_ptr<const Picture>> Apart(const uint8_t* bgra, unsigned count, unsigned width, unsigned height) {
    std::vector<std::shared_ptr<const Picture>> pictures(count);
    const size_t row = static_cast<size_t>(width) * 4;
    for (unsigned i = 0; i < count; ++i) {
        auto picture = std::make_shared<Picture>(Picture{width, height, Bytes(row * height)});
        for (unsigned y = 0; y < height; ++y)
            std::memcpy(&picture->bgra[y * row], bgra + (static_cast<size_t>(y) * count + i) * row, row);
        bool any = false;
        for (size_t p = 3; p < picture->bgra.size() && !any; p += 4) any = picture->bgra[p] != 0;
        if (!any) continue;
        for (size_t p = 0; p < picture->bgra.size(); p += 4) MakeForCurve(&picture->bgra[p]);
        pictures[i] = std::move(picture);
    }
    return pictures;
}

void Timeline::Set(int64_t at, Shown shown) {
    std::lock_guard lock(mutex_);
    entries_.push_back({at, std::move(shown)});
    if (entries_.size() > kKept) entries_.pop_front();
}

Shown Timeline::At(int64_t at) const {
    std::lock_guard lock(mutex_);
    int before = 0;
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
        if (it->at <= at && ++before > kFramesToScreen) return it->shown;
    return nullptr;
}

void Timeline::Clear() {
    std::lock_guard lock(mutex_);
    entries_.clear();
}

}
