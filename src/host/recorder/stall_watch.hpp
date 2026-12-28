#pragma once
// Notices that the recorder's thread hangs: it counts up as it works, and this looks at the count once a frame. Calls into
// the graphics driver can hang for good, and nothing in the thread itself can end one.
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace recording {

// Whether what the thread hung in (CaptureState::doing) is the video encoder's: another one may do better.
inline bool InVideoEncoder(std::string_view doing) { return doing.find("video encoder") != std::string_view::npos; }

class StallWatch {
public:
    // Longer than anything the thread itself waits for: up to 10 s for an encoder, a graphics card or the sound.
    static constexpr int64_t kLimit = 150000000;    // 100 ns units, as `now`
    // Once something waits for the thread, such as the next run: a working one takes that within a frame or so.
    static constexpr int64_t kWantedLimit = 30000000;
    // The most one frame counts for. A game that hung itself, or a computer that slept, held up the recorder too.
    static constexpr int64_t kMostPerFrame = 2500000;

    void Reset() { silent_ = 0; seen_ = false; }
    // `beats`: the thread's count. True once it has stood still for kLimit, or for kWantedLimit while it is `wanted`.
    bool Stalled(uint64_t beats, int64_t now, bool wanted = false) {
        if (!seen_ || beats != beats_) silent_ = 0;
        else silent_ += std::clamp<int64_t>(now - at_, 0, kMostPerFrame);
        seen_ = true;
        beats_ = beats;
        at_ = now;
        return silent_ >= (wanted ? kWantedLimit : kLimit);
    }

private:
    bool seen_ = false;
    uint64_t beats_ = 0;
    int64_t at_ = 0, silent_ = 0;
};

}
