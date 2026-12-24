// The step that corrects a re-encode's setting (the video bit rate, or the software AV1 CRF) between tries so the file
// lands in the window below the cap. No encoding and no I/O; used by ReencodeToMp4Range (reencode.cpp), tested on mock
// encoders in tools/tests/reencode_search_test.cpp.
//
// The setting is x, in log space (x = ln bit rate, or the CRF itself), because file size is close to exponential in
// it: ln(size) = a + slope * x, with slope about 1 for ln bit rate (less once audio and the container are counted) and
// -ln 2 / 9 for the CRF (9 CRF points roughly halve a file).
//   * The window is [kReencodeFloorFraction, kReencodeFraction] of the cap. A try inside it is final.
//   * `under` is the try that came closest from below the window, `over` the one closest from above it (a try between
//     the window and the cap is above it too: it fits, but is kept only if nothing better turns up).
//   * With one side known, the next x moves from the latest try by only a share (the damping) of the step the slope says,
//     aimed at the middle of the window (the slope measured between the last two tries once there are two): a bit rate
//     does not follow its slope exactly, and a full step overshoots.
//   * With both sides known, the next x is the secant between them in log size, held inside the bracket (at least a tenth
//     of it from each end), so every try narrows the bracket and the tries cannot oscillate. A try that contradicts the
//     bracket (noise: a bigger setting that gave a smaller file) drops the older end.
//   * x stays within [lowest, highest], is rounded to `resolution` (the CRF: 1), and never repeats a try. When nothing
//     new is left to try, Next says so.
//   * One end of that range is the best quality worth having (VMAF 95: the transparent bit rate, or the CRF that makes
//     it): the highest bit rate, or the lowest CRF (lower CRF = larger file, higher quality; higher CRF = smaller, lower).
//     A try that fits is not final just because it fits: while it is below that quality and below the window, the search
//     goes on raising the quality (Done). It stops at once on a fit made at that quality (nothing better exists, however
//     small the file), or in the window; else when Next has nothing new. BestFit keeps the largest fit seen.
#pragma once

#include "native_capture.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace recording {

// A try that fits is good enough from this much of the cap up to kReencodeFraction of it.
constexpr double kReencodeFloorFraction = 0.95;

// The try to keep: the largest one under the cap, else (none fits) the smallest.
class BestFit {
public:
    // True when this try is now the one to keep.
    bool Consider(double size, bool fits) {
        const bool better = !have_ || (fits && (!fits_ || size > size_)) || (!fits && !fits_ && size < size_);
        if (better) {
            have_ = true;
            fits_ = fits;
            size_ = size;
        }
        return better;
    }
    bool Fits() const { return have_ && fits_; }
    double Size() const { return size_; }

private:
    bool have_ = false, fits_ = false;
    double size_ = 0;
};

class SizeSearch {
public:
    // The end of [lowest, highest] the slope points to (highest for a bit rate, lowest for a CRF) is the best quality.
    SizeSearch(uint64_t maxBytes, double slope, double resolution, double lowest, double highest, double damping = 0.8)
        : cap_(static_cast<double>(maxBytes)),
          floor_(static_cast<double>(maxBytes) * kReencodeFloorFraction),
          ceiling_(static_cast<double>(maxBytes) * kReencodeFraction),
          slope_(slope), resolution_(resolution), lowest_(lowest), highest_(highest), damping_(damping) {}

    bool Accepts(double size) const { return size >= floor_ && size <= ceiling_; }

    // x is at the best quality the range holds.
    bool AtBestQuality(double x) const {
        return Direction() > 0 ? x >= highest_ - kTolerance : x <= lowest_ + kTolerance;
    }

    // A try at x that made `size` bytes ends the search: it is under the cap and either made at the best quality or in
    // the window. A fit below the window and below the best quality does not: there is quality left to raise.
    bool Done(double x, double size) const { return size < cap_ && (AtBestQuality(x) || Accepts(size)); }

    void Observe(double x, double size) {
        const Point point{x, std::log(std::max(size, 1.0)), size, ++count_};
        tried_.push_back(x);
        previous_ = latest_;
        havePrevious_ = count_ > 1;
        latest_ = point;
        if (Accepts(size)) return;
        if (size < floor_) {
            if (!haveUnder_ || size > under_.size) under_ = point, haveUnder_ = true;
        } else if (!haveOver_ || size < over_.size) {
            over_ = point, haveOver_ = true;
        }
        // The bracket must run the way the slope says: the over end has the bigger file and the setting that makes it.
        if (haveUnder_ && haveOver_ && !(under_.size < over_.size && (over_.x - under_.x) * Direction() > 0)) {
            if (under_.order < over_.order) haveUnder_ = false;
            else haveOver_ = false;
        }
    }

    // The next x to try, false when there is no new one worth trying (the bracket is as narrow as the resolution allows,
    // or the limit of the range has been reached).
    bool Next(double& next) const {
        const double aim = std::log((floor_ + ceiling_) / 2);
        double wanted;
        if (haveUnder_ && haveOver_) {
            const double t = std::clamp((aim - under_.logSize) / (over_.logSize - under_.logSize), 0.1, 0.9);
            wanted = under_.x + t * (over_.x - under_.x);
        } else {
            // The slope between the last two tries, when it is believable, beats the assumed one; either way the step
            // is a share (the damping) of what the slope says, the empirical one trusted more.
            double slope = slope_, damping = damping_;
            if (havePrevious_ && std::fabs(latest_.x - previous_.x) > 1e-9) {
                const double measured = (latest_.logSize - previous_.logSize) / (latest_.x - previous_.x);
                if (measured * slope_ > 0 && std::fabs(measured) >= 0.4 * std::fabs(slope_) &&
                    std::fabs(measured) <= 2.5 * std::fabs(slope_)) {
                    slope = measured;
                    damping = 0.95;
                }
            }
            wanted = latest_.x + damping * std::clamp(aim - latest_.logSize, -std::log(4.0), std::log(4.0)) / slope;
        }
        const double low = haveUnder_ && haveOver_ ? std::min(under_.x, over_.x) : lowest_;
        const double high = haveUnder_ && haveOver_ ? std::max(under_.x, over_.x) : highest_;
        const bool bracketed = haveUnder_ && haveOver_;
        // Which way the step wants to go, for nudging off a repeat.
        const double direction = wanted >= latest_.x ? 1 : -1;
        double candidate = Quantize(std::clamp(wanted, lowest_, highest_));
        for (int nudges = 0; nudges < 3; ++nudges) {
            const bool inside = bracketed ? candidate > low + resolution_ / 2 && candidate < high - resolution_ / 2
                                          : candidate >= lowest_ && candidate <= highest_;
            if (inside && !Tried(candidate)) {
                next = candidate;
                return true;
            }
            if (resolution_ <= 0) break;
            candidate += direction * resolution_;
        }
        return false;
    }

    // The ends of the bracket, for tests.
    bool Bracket(double& underX, double& overX) const {
        if (!haveUnder_ || !haveOver_) return false;
        underX = under_.x;
        overX = over_.x;
        return true;
    }

private:
    static constexpr double kTolerance = 1e-6;
    struct Point { double x = 0, logSize = 0, size = 0; unsigned order = 0; };
    double cap_, floor_, ceiling_, slope_, resolution_, lowest_, highest_, damping_;
    Point under_, over_, latest_, previous_;
    bool haveUnder_ = false, haveOver_ = false, havePrevious_ = false;
    unsigned count_ = 0;
    std::vector<double> tried_;

    double Direction() const { return slope_ >= 0 ? 1 : -1; }
    double Quantize(double x) const { return resolution_ >= 1 ? std::round(x / resolution_) * resolution_ : x; }
    // A repeat: the same x, or for a continuous setting one closer than a third of a percent.
    bool Tried(double x) const {
        const double tolerance = resolution_ >= 1 ? resolution_ / 2 : std::max(resolution_, 0.003);
        for (double earlier : tried_)
            if (std::fabs(earlier - x) < tolerance) return true;
        return false;
    }
};

}
