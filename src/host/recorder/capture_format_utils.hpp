#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "native_capture.hpp"

namespace recording {

using Bytes = std::vector<uint8_t>;

// Colour: BT.709 primaries, transfer and matrix in full (PC) or limited (TV) range; Unspecified leaves them unset (H.264).
enum class Colour { Unspecified, Limited, Full };

// The picture formats an encoder is offered, best first. H.265 and AV1: 10-bit full range, then 8-bit and/or limited
// range when the encoder refuses (on the same encoder). H.264 stays 8-bit limited range, tagged BT.709 where the
// encoder takes the tags.
struct PictureFormat { bool tenBit; Colour colour; };
std::vector<PictureFormat> PictureFormats(Codec codec);
// The settings for one picture format: an Auto bit rate is the 10-bit one (x1.25) for H.265 and AV1, so 8-bit gets it
// back divided by 1.25, in whole Mbps as the settings show it.
Options ForFormat(Options options, const PictureFormat& format);
// NV12 (8-bit) to P010 (10 bits in the top of 16) and back; P010 is twice the bytes. Limited range scales by 4 exactly
// (16-235 to 64-940); full range repeats the top bits so 255 becomes 1023.
Bytes WidenTo10Bit(const Bytes& nv12, bool full);
Bytes NarrowTo8Bit(const Bytes& p010);

// The resolutions the recorder lowers its selected size through when it cannot keep up: 3840x2160, 2560x1440,
// 1920x1080, 1600x900, 1280x720 and 960x540, and no others. The next one down is the largest of them with fewer
// pixels than the given size (so a size between two of them also lands on one of them); false, leaving the outputs
// alone, when none is smaller.
bool NextLowerResolution(unsigned width, unsigned height, unsigned& outWidth, unsigned& outHeight);

// The frame rates the recorder lowers its selected rate through when it cannot keep up, tried before
// NextLowerResolution: 600, 480, 360, 300, 240, 200, 120, 90 and 60, and no others. The next one down is the largest
// of them below the given rate; false, leaving the output alone, when none is smaller (the rate is already at or
// under 60, the floor): the caller falls through to NextLowerResolution instead.
bool NextLowerFramerate(unsigned fps, unsigned& outFps);
// The step down after an attempt at `fps` that only managed `managed` frames a second (0: not known). Rates far above that are
// skipped, since each would spoil another attempt. An attempt at a rate far too high manages less than a lower one would have
// (a frame that comes too late costs the next one its place too), so the rate just above is still tried: 240 fps that came to 117
// says little against 120.
bool LowerFramerateAfter(unsigned fps, unsigned managed, unsigned& outFps);

// An AAC-LC frame covers 1024 samples; packets are stamped by counting frames, not by the encoder's timestamps.
int64_t AacFrameTime(uint64_t frames);
// Constant-frame-rate slots: each slot's time comes from its index, so a frame interval that isn't a whole number of
// 100 ns units (120 FPS: 83333.3) doesn't accumulate rounding and every frame lasts the same in the container.
struct FrameGrid {
    unsigned fps = 60;
    int64_t origin = 0;
    uint64_t slot = 0;
    int64_t At(uint64_t n) const { return origin + static_cast<int64_t>(n * 10000000ULL / std::max(1u, fps)); }
    int64_t Time() const { return At(slot); }
    int64_t Duration() const { return At(slot + 1) - At(slot); }
    void Reset(unsigned rate, int64_t start) { fps = rate; origin = start; slot = 0; }
};

// The lowest H.265 Main tier level (general_level_idc, 30 x the level) that holds the picture size, luma sample rate
// and bit rate. Windows' software encoder writes an invalid level 0.5 for high frame rates when left to choose.
UINT32 HevcLevel(const Options& options);
// The lowest AV1 Main tier seq_level_idx that holds the picture size, dimensions, sample rates and bit rate.
UINT32 Av1Level(const Options& options);

}
