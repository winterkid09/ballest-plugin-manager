// What a re-encode will do for a given length of footage: the quality (VMAF) it can afford, how many files it needs and
// how big each is, from a small model that is cheap enough to run on every frame of a settings slider. No encoding and
// no I/O; shared by the re-encoder (reencode.cpp) and the plugin's preview (Recording::PlanReencode).
//
// Model
//   Video bit rate at VMAF 95 (the "transparent" quality kConversionBitsPerPixel was calibrated for):
//       R95 = bpp95[codec] * kReferencePixelRate^(1 - g) * pixelRate^g,   pixelRate = width * height * fps,  g < 1.
//     At the calibration point (1080p120) this is exactly the bits-per-pixel rate; bigger or faster pictures cost
//     slightly less per pixel (more of the picture is predictable), smaller or slower ones slightly more.
//   Video bit rate at VMAF Q: VMAF saturates like a logistic curve in log bit rate, so with odds(Q) = Q / (100 - Q)
//       R(Q) = R95 * (odds(Q) / odds(95))^s.
//     It is steep near 95 (a little quality costs many bits), flat far below, monotonic, and R(95) = R95.
//   Size of `seconds` of footage: ((R(Q) + audio) * seconds / 8) * (1 + container overhead). Cut into N equal parts,
//     every part is 1/N of that.
//   g and s are assumptions fitted to the shape of VMAF ladders measured with tools/tests/reencode_lab.cpp; refine them
//     (RateModel::Calibrated) from any measured (video rate, VMAF) pair without touching the solver.
//   Software AV1 (SVT-AV1-HDR) has an s of its own, measured on three game recordings at VMAF 67 to 99: its rate falls much
//     faster with quality. It is never planned below kSoftwareAv1MinRate of R95 (about VMAF 82): the encoder's last CRF is
//     at about 0.11, and a map that needs more bits than those three must still have room to come under the cap.
//   The codec sets bpp95: H.264 > H.265 > AV1 (the table is in native_capture.hpp). RateCalibration learns a scale for each of them from the re-encodes actually made
//     (an exponential average in log space, bounded), so the slider's numbers follow what this machine's encoders do.
//     It is read lock-free, so the slider never waits on an encode.
//   Audio is what the encoders really make (PlannedAudioBits), not the nominal setting, plus the container.
//
// Solver (SolvePlan), for a cap of S bytes per file with headroom h (the encoder aims below the cap, kReencodeFraction):
//   1. Qmin is the lowest quality the user accepts (Qmax = 95 is the best). N = ceil(size(Qmin) / (S * h)): lowering
//      quality to the floor comes before splitting, and a split happens only when even the floor does not fit.
//   2. With N fixed, Q is raised to the highest whole VMAF in [Qmin, 95] whose size still fits N files, so the room N
//      files give is never left unused ("free quality"). size() is monotonic in Q, so this is a binary search.
//   Edges: no cap, or no footage: one file at 95. A floor above 95 is 95. A cap too small for kMaxParts files is
//   reported as not feasible (at the floor), never as an endless split. One file that already holds 95 stays at 95.
#pragma once

#include "native_capture.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace recording {

constexpr uint64_t kMaxParts = 1000;
// The picture kConversionBitsPerPixel was calibrated on (1080p120) and the assumed exponents of the model above.
constexpr double kReferencePixelRate = 1920.0 * 1080.0 * 120.0;
constexpr double kPixelRateExponent = 0.9;
constexpr double kVmafRateExponent = 0.2;
constexpr double kSoftwareAv1VmafRateExponent = 1.1, kSoftwareAv1MinRate = 0.2;

// odds(Q) = Q / (100 - Q), for Q kept inside [1, kMaxVmaf].
inline double VmafOdds(double vmaf) {
    const double q = std::clamp(vmaf, 1.0, static_cast<double>(kMaxVmaf));
    return q / (100.0 - q);
}

// Which encoder's bits-per-pixel row applies. Hardware only matters for AV1 (software AV1 is SVT-AV1; H.264 and H.265
// have one row each).
inline unsigned RateSlot(Codec codec, bool hardware) {
    return codec == Codec::AV1 && !hardware ? 3u : static_cast<unsigned>(codec);
}
inline double TableBitsPerPixel(unsigned slot) { return slot == 3 ? kSoftwareAv1BitsPerPixel : kConversionBitsPerPixel[slot]; }

// A scale for each encoder's bits per pixel, learned from re-encodes that were made. Updated from the re-encode
// thread, read by the slider: lock-free.
class RateCalibration {
public:
    static constexpr double kAlpha = 0.3, kMinScale = 0.5, kMaxScale = 2.0;
    static double Scale(Codec codec, bool hardware) { return Slot(codec, hardware).load(std::memory_order_relaxed); }
    // `ratio` is what an encode really cost over what the model said it would: the scale moves a share (kAlpha) of the
    // way there, in log space, and stays within [kMinScale, kMaxScale]. Nonsense (not finite, not positive) is ignored.
    static void Observe(Codec codec, bool hardware, double ratio) {
        if (!(ratio > 0) || !std::isfinite(ratio)) return;
        std::atomic<double>& scale = Slot(codec, hardware);
        double now = scale.load(std::memory_order_relaxed);
        double next;
        do next = std::clamp(now * std::pow(ratio, kAlpha), kMinScale, kMaxScale);
        while (!scale.compare_exchange_weak(now, next, std::memory_order_relaxed));
    }
    static void Reset() {
        for (unsigned slot = 0; slot < 4; ++slot) Slots()[slot].store(1.0, std::memory_order_relaxed);
    }

private:
    static std::atomic<double>* Slots() {
        static std::atomic<double> scales[4] = {{1.0}, {1.0}, {1.0}, {1.0}};
        return scales;
    }
    static std::atomic<double>& Slot(Codec codec, bool hardware) { return Slots()[RateSlot(codec, hardware)]; }
};

struct RateModel {
    double bitsPerPixel95 = kConversionBitsPerPixel[0];
    double referencePixelRate = kReferencePixelRate, pixelRateExponent = kPixelRateExponent,
           vmafRateExponent = kVmafRateExponent;
    double minRate = 0;         // the lowest share of R95 a quality is planned at
    double calibration = 1.0;   // the learned scale bitsPerPixel95 already includes (for the diagnostics)

    static RateModel For(Codec codec, bool hardware) {
        RateModel model;
        model.calibration = RateCalibration::Scale(codec, hardware);
        const unsigned slot = RateSlot(codec, hardware);
        model.bitsPerPixel95 = TableBitsPerPixel(slot) * model.calibration;
        if (slot == 3) {
            model.vmafRateExponent = kSoftwareAv1VmafRateExponent;
            model.minRate = kSoftwareAv1MinRate;
        }
        return model;
    }
    // The model moved so that `vmaf` takes `videoBitsPerSecond` at this picture, as a measurement of it would say.
    RateModel Calibrated(unsigned width, unsigned height, unsigned fps, double videoBitsPerSecond, double vmaf) const {
        RateModel model = *this;
        const double now = Rate(width, height, fps, vmaf, 0);
        if (now > 0 && videoBitsPerSecond > 0) model.bitsPerPixel95 *= videoBitsPerSecond / now;
        return model;
    }
    // Video bits per second at VMAF 95, unclamped.
    double Rate95(unsigned width, unsigned height, unsigned fps) const {
        const double pixelRate = static_cast<double>(width) * height * fps;
        if (!(pixelRate > 0)) return kMinVideoBitsPerSecond;
        return bitsPerPixel95 * std::pow(referencePixelRate, 1 - pixelRateExponent) * std::pow(pixelRate, pixelRateExponent);
    }
    // Video bits per second for VMAF `vmaf`, unclamped.
    double RateAt(unsigned width, unsigned height, unsigned fps, double vmaf) const {
        return Rate95(width, height, fps) *
               std::max(minRate, std::pow(VmafOdds(vmaf) / VmafOdds(kMaxVmaf), vmafRateExponent));
    }
    // Video bits per second for VMAF `vmaf`, within the encoders' range and under `ceiling` when there is one (a
    // compressed original's own video rate: its quality cannot be exceeded). 0: no ceiling.
    double Rate(unsigned width, unsigned height, unsigned fps, double vmaf, double ceiling) const {
        double rate = RateAt(width, height, fps, vmaf);
        if (ceiling > 0) rate = std::min(rate, ceiling);
        return std::clamp(rate, double{kMinVideoBitsPerSecond}, double{kMaxVideoBitsPerSecond});
    }
};

// Bytes of `seconds` of footage at VMAF `vmaf` in one file, audio and container included.
inline double PredictBytes(const RateModel& model, unsigned width, unsigned height, unsigned fps, unsigned audioBits,
                           double seconds, double vmaf, double ceiling = 0) {
    if (!(seconds > 0)) return 0;
    const double bits = (model.Rate(width, height, fps, vmaf, ceiling) + audioBits) * seconds;
    return bits / 8 * (1 + kContainerOverhead);
}

// Where a prediction's numbers came from, for the log and for checking a codec's figures: the video bit rate at VMAF 95
// (R95) and at the quality asked for (R(Q)) before and after the limits are applied, the audio rate, the learned scale,
// and which limit moved the rate.
struct RateBreakdown {
    double video95 = 0, unclamped = 0, video = 0, audio = 0, calibration = 1;   // bits per second
    bool atMinimum = false, atMaximum = false, atCeiling = false;
};
inline RateBreakdown Breakdown(const RateModel& model, unsigned width, unsigned height, unsigned fps, unsigned audioBits,
                               double vmaf, double ceiling = 0) {
    RateBreakdown rates;
    rates.video95 = model.Rate95(width, height, fps);
    rates.unclamped = model.RateAt(width, height, fps, vmaf);
    rates.video = model.Rate(width, height, fps, vmaf, ceiling);
    rates.audio = audioBits;
    rates.calibration = model.calibration;
    rates.atCeiling = ceiling > 0 && rates.unclamped > ceiling;
    const double limited = rates.atCeiling ? std::min(rates.unclamped, ceiling) : rates.unclamped;
    rates.atMinimum = limited < kMinVideoBitsPerSecond;
    rates.atMaximum = limited > kMaxVideoBitsPerSecond;
    return rates;
}
inline std::string DescribeBreakdown(const RateBreakdown& rates) {
    char text[200];
    std::snprintf(text, sizeof text, "video %.0f kb/s%s%s%s (best quality needs %.0f), audio %.0f kb/s; earlier re-encodes here needed %.2f times the estimate",
                  rates.video / 1000, rates.atMinimum ? ", the lowest allowed" : "", rates.atMaximum ? ", the highest allowed" : "",
                  rates.atCeiling ? ", as much as the recording has" : "", rates.video95 / 1000, rates.audio / 1000,
                  rates.calibration);
    return text;
}

struct Plan {
    unsigned vmaf = kMaxVmaf;      // the quality aimed at (whole VMAF)
    uint64_t files = 1;
    double bytesPerFile = 0, totalBytes = 0;   // at `vmaf`
    bool capped = false;           // the cap, not the quality ceiling, set the quality (vmaf < kMaxVmaf)
    bool feasible = true;          // false: even kMaxParts files at the floor do not hold it
    RateBreakdown rates;           // the bit rates behind `vmaf` (filled by PlanFor)
};

// Plans a re-encode whose total size at VMAF q is `bytesAt(q)` (monotonic in q), for files of at most `capBytes` (0: no
// cap) of which `headroom` of the cap is used, never below the whole VMAF `minVmaf`.
template <class Bytes>
Plan SolvePlan(const Bytes& bytesAt, uint64_t capBytes, unsigned minVmaf, double headroom = kReencodeFraction,
               uint64_t maxParts = kMaxParts) {
    Plan plan;
    const unsigned floorVmaf = std::min(minVmaf, kMaxVmaf);
    const auto finish = [&](unsigned vmaf, uint64_t files) {
        plan.vmaf = vmaf;
        plan.files = files;
        plan.totalBytes = bytesAt(vmaf);
        plan.bytesPerFile = plan.totalBytes / static_cast<double>(files);
        plan.capped = vmaf < kMaxVmaf;
    };
    const double budget = static_cast<double>(capBytes) * headroom;
    const double atFloor = bytesAt(floorVmaf);
    if (!capBytes || !(budget > 0) || !(atFloor > 0)) {
        finish(kMaxVmaf, 1);
        return plan;
    }
    double count = std::max(1.0, std::ceil(atFloor / budget));
    if (count > static_cast<double>(maxParts)) {
        plan.feasible = false;
        finish(floorVmaf, maxParts);
        return plan;
    }
    uint64_t files = static_cast<uint64_t>(count);
    // A size a hair over files * budget by rounding would otherwise be taken as fitting.
    if (atFloor > static_cast<double>(files) * budget && files < maxParts) ++files;
    const double room = static_cast<double>(files) * budget;
    unsigned low = floorVmaf, high = kMaxVmaf;
    while (low < high) {
        const unsigned mid = low + (high - low + 1) / 2;
        if (bytesAt(mid) <= room) low = mid;
        else high = mid - 1;
    }
    finish(low, files);
    return plan;
}

// The plan for `seconds` of footage at the picture, audio and cap of a re-encode.
inline Plan PlanFor(const RateModel& model, unsigned width, unsigned height, unsigned fps, unsigned audioBits,
                    double seconds, uint64_t capBytes, unsigned minVmaf, double ceiling = 0) {
    Plan plan = SolvePlan(
        [&](unsigned vmaf) { return PredictBytes(model, width, height, fps, audioBits, seconds, vmaf, ceiling); },
        capBytes, minVmaf);
    plan.rates = Breakdown(model, width, height, fps, audioBits, plan.vmaf, ceiling);
    return plan;
}

// The frame rates a re-encode of a recording at `fps` may use: fps / k for whole k, never below kMinReencodeFps (a
// recording slower than that only has its own rate). Highest first.
inline std::vector<unsigned> ReencodeFpsChoices(unsigned fps) {
    std::vector<unsigned> choices;
    for (unsigned k = 1; k <= fps; ++k)
        if (fps % k == 0 && (fps / k >= kMinReencodeFps || k == 1)) choices.push_back(fps / k);
    return choices;
}
inline bool ReencodeFpsAllowed(unsigned recordingFps, unsigned fps) {
    const auto choices = ReencodeFpsChoices(recordingFps);
    return std::find(choices.begin(), choices.end(), fps) != choices.end();
}

// The picture a re-encode writes from a source picture of srcW x srcH: `wantW` x `wantH` (0: the source's), each side
// kept within the source's and even. A re-encode never enlarges.
struct PictureSize { unsigned width, height; };
inline PictureSize ReencodeTargetSize(unsigned srcW, unsigned srcH, unsigned wantW, unsigned wantH) {
    const unsigned w = wantW ? std::min(wantW, srcW) : srcW, h = wantH ? std::min(wantH, srcH) : srcH;
    return {std::max(2u, w & ~1u), std::max(2u, h & ~1u)};
}
// The picture and frame rate a re-encode ends up with when it may go down to fit one file of `capBytes`: the first of
// these that fits at `minVmaf`, or the last. First the frame rate goes down through its whole divisions to no less than
// kFitFps (with `fitRate`), then the height through kFitHeights, the shape kept (with `fitSize`). A run too long for the
// last one is cut into files at it. No cap: nothing changes.
constexpr unsigned kFitFps = 60;
constexpr unsigned kFitHeights[] = {2160, 1440, 1080, 900, 720};
struct FitChoice {
    PictureSize size;
    unsigned fps;
};
inline FitChoice FitProfile(const RateModel& model, PictureSize size, unsigned fps, unsigned audioBits, double seconds,
                            uint64_t capBytes, unsigned minVmaf, bool fitSize, bool fitRate, double ceiling = 0) {
    FitChoice choice{size, fps};
    const auto fits = [&] {
        return !capBytes || PlanFor(model, choice.size.width, choice.size.height, choice.fps, audioBits, seconds, capBytes,
                                    minVmaf, ceiling).files <= 1;
    };
    if (fits()) return choice;
    if (fitRate)
        for (const unsigned rate : ReencodeFpsChoices(fps)) {
            if (rate >= fps || rate < kFitFps) continue;
            choice.fps = rate;
            if (fits()) return choice;
        }
    if (fitSize && size.height)
        for (const unsigned height : kFitHeights) {
            if (height >= size.height) continue;
            const unsigned width = static_cast<unsigned>(std::lround(static_cast<double>(height) * size.width / size.height));
            choice.size = {std::max(2u, width & ~1u), height};
            if (fits()) return choice;
        }
    return choice;
}
// Scaling is needed exactly when the picture's dimensions differ from the source's (not when it merely has fewer
// pixels or bytes).
inline bool NeedsScale(unsigned srcW, unsigned srcH, PictureSize target) {
    return target.width != srcW || target.height != srcH;
}

}
