#include "playback_inlay.hpp"

#include <algorithm>
#include <cstring>

namespace playback {
using recording::Bytes;
namespace {
constexpr int64_t kSecond = 10000000;

// `count` 8-bit samples into a frame, as WidenTo10Bit has them when it is a 10-bit one.
void Copy(uint8_t* to, const uint8_t* from, size_t count, bool ten, bool fullRange) {
    if (!ten) {
        std::memcpy(to, from, count);
        return;
    }
    for (size_t k = 0; k < count; ++k) {
        to[k * 2] = fullRange ? from[k] : 0;
        to[k * 2 + 1] = from[k];
    }
}
}

void Inlay::Enable(bool on) {
    std::lock_guard lock(mutex_);
    on_ = on;
    askedAt_ = 0;
    if (!on) entries_.clear();
}

void Inlay::Draw(Bytes& frame, unsigned width, unsigned height, bool fullRange, int64_t at) {
    const size_t samples = static_cast<size_t>(width) * height * 3 / 2;
    if (frame.size() != samples && frame.size() != samples * 2) return;
    Entry entry{};
    {
        std::lock_guard lock(mutex_);
        if (!on_) return;
        video_ = {width, height, fullRange};
        askedAt_ = at;
        const auto after = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& one) { return one.at > at; });
        if (after == entries_.begin()) return;
        entry = *std::prev(after);
    }
    const Shot* shot = entry.shot.get();
    // (one made for the recording before this one, with other settings)
    if (!shot || shot->fullRange != fullRange || shot->nv12.size() != static_cast<size_t>(shot->width) * shot->height * 3 / 2) return;
    const int left = std::max(entry.x, 0), top = std::max(entry.y, 0);
    const int right = std::min(entry.x + static_cast<int>(shot->width), static_cast<int>(width));
    const int bottom = std::min(entry.y + static_cast<int>(shot->height), static_cast<int>(height));
    if (left >= right || top >= bottom || (entry.x | entry.y) & 1) return;
    const bool ten = frame.size() != samples;
    const size_t bytes = ten ? 2 : 1, count = static_cast<size_t>(right - left);
    const auto row = [&](size_t to, size_t from) {
        Copy(&frame[(to * width + static_cast<size_t>(left)) * bytes], &shot->nv12[from * shot->width + static_cast<size_t>(left - entry.x)], count, ten, fullRange);
    };
    for (int y = top; y < bottom; ++y) row(static_cast<size_t>(y), static_cast<size_t>(y - entry.y));
    for (int y = top / 2; y < bottom / 2; ++y) row(height + static_cast<size_t>(y), shot->height + static_cast<size_t>(y - entry.y / 2));
}

std::optional<Inlay::Video> Inlay::Wanted(int64_t now) const {
    std::lock_guard lock(mutex_);
    if (!on_ || !askedAt_ || now - askedAt_ > kSecond) return std::nullopt;
    return video_;
}

void Inlay::Show(int64_t at, std::shared_ptr<const Shot> shot, int x, int y) {
    std::lock_guard lock(mutex_);
    if (!on_) return;
    entries_.push_back({at, std::move(shot), x, y});
    while (entries_.size() > 1 && entries_[1].at < at - kSecond / 4) entries_.pop_front();
}

Inlay& TheInlay() {
    static Inlay inlay;
    return inlay;
}

}
