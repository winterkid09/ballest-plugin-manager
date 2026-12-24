#undef NDEBUG
// reencode_search.hpp: the step that corrects a re-encode's bit rate or CRF between tries, on mock encoders (smooth,
// nonlinear and noisy) that make a file of a size from the setting.
#include "../../src/host/recorder/reencode_search.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>

using namespace recording;

namespace {
constexpr uint64_t kCap = 20 * 1048576;
constexpr unsigned kAttempts = 5;   // ReencodeSearch::kReencodeAttempts

// A deterministic noise source: uniform in [-1, 1].
struct Noise {
    uint64_t state;
    double Next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<double>(state >> 11) / static_cast<double>(1ull << 52) - 1.0;
    }
};

struct Outcome {
    unsigned tries = 0;
    bool inWindow = false;     // the last try was in the window
    bool done = false;         // the search ended on a try that Done accepted
    bool ended = false;        // Next said there was nothing new to try
    double bestFit = 0;        // the largest size under the cap, 0 if none
    double kept = 0;           // what BestFit keeps
    bool keptFits = false;
    double lastX = 0;
    bool bracketed = true;     // every proposed x was inside the bracket, the bracket never widened, no x repeated
    std::vector<double> xs;    // every setting tried, in order
};

// The loop of ReencodeToMp4Range, on a mock `encode(x)` -> bytes. `slope` is what the caller passes (its assumed one);
// the end of [lowest, highest] the slope points to is the best quality.
Outcome Run(const std::function<double(double)>& encode, double slope, double resolution, double lowest, double highest,
            double x) {
    SizeSearch search(kCap, slope, resolution, lowest, highest);
    BestFit best;
    Outcome outcome;
    std::vector<double> tried;
    double width = 0;
    const auto finish = [&] {
        outcome.kept = best.Size();
        outcome.keptFits = best.Fits();
        return outcome;
    };
    for (unsigned attempt = 0; attempt < kAttempts; ++attempt) {
        const double size = encode(x);
        ++outcome.tries;
        outcome.lastX = x;
        outcome.xs.push_back(x);
        tried.push_back(x);
        const bool fits = size < static_cast<double>(kCap);
        if (fits && size > outcome.bestFit) outcome.bestFit = size;
        best.Consider(size, fits);
        outcome.inWindow = search.Accepts(size);
        if (search.Done(x, size)) {
            outcome.done = true;
            return finish();
        }
        search.Observe(x, size);
        double under = 0, over = 0;
        if (search.Bracket(under, over)) {
            const double now = std::fabs(over - under);
            if (width > 0 && now > width * (1 + 1e-9)) outcome.bracketed = false;
            width = now;
        }
        double next = 0;
        if (!search.Next(next)) {
            outcome.ended = true;
            return finish();
        }
        if (search.Bracket(under, over) && !(next > std::min(under, over) && next < std::max(under, over)))
            outcome.bracketed = false;
        for (double earlier : tried)
            if (std::fabs(earlier - next) < 1e-9) outcome.bracketed = false;
        x = next;
    }
    return finish();
}

// Sizes (bytes) of a bit rate x = ln(rate): audio is a fixed part, video follows the rate to a power.
std::function<double(double)> Bitrate(double power, double audioBytes, double scale, Noise* noise = nullptr,
                                      double noiseShare = 0) {
    return [=](double x) mutable {
        const double video = scale * std::pow(std::exp(x) / 1e7, power);
        const double jitter = noise ? 1 + noiseShare * noise->Next() : 1;
        return (audioBytes + video) * jitter;
    };
}

const double kLowestX = std::log(double{kMinVideoBitsPerSecond}), kHighestX = std::log(double{kMaxVideoBitsPerSecond});
// A first try this many times too big or too small.
const double kStarts[] = {0.3, 0.6, 0.9, 1.5, 2.0, 3.0};

void Smooth() {
    // Linear and nonlinear, steeper and shallower than the slope assumed: in the window within a few tries, never more.
    for (double power : {0.8, 0.9, 1.0, 1.1, 1.25})
        for (double start : kStarts)
            for (double audioShare : {0.0, 0.05, 0.2}) {
                const double target = static_cast<double>(kCap) * 0.965;
                const double audio = target * audioShare;
                const double scale = target - audio;   // size at 1e7 b/s equals the aim
                const auto encode = Bitrate(power, audio, scale);
                const Outcome outcome = Run(encode, 1 - audioShare, 0.005, kLowestX, kHighestX, std::log(1e7 * start));
                assert(outcome.inWindow && outcome.tries <= 4 && outcome.bracketed);
            }
}

void NoisyBitrate() {
    // 1% noise on each try: the window is wider than that, so the search finishes in the tries it has, nearly always;
    // the largest fit it saw is always close to the cap. 5% noise (far past what an encoder shows): never leaves the
    // bracket, never widens it, never repeats a setting.
    Noise noise{0x9E3779B97F4A7C15ull};
    unsigned runs = 0, done = 0;
    for (unsigned seed = 0; seed < 300; ++seed) {
        for (double power : {0.9, 1.0, 1.1}) {
            const double start = kStarts[seed % (sizeof kStarts / sizeof *kStarts)];
            const double target = static_cast<double>(kCap) * 0.965;
            const Outcome outcome = Run(Bitrate(power, target * 0.05, target * 0.95, &noise, 0.01), 0.95, 0.005, kLowestX,
                                        kHighestX, std::log(1e7 * start));
            ++runs;
            done += outcome.inWindow;
            assert(outcome.bracketed);
            assert(outcome.tries <= kAttempts);
        }
    }
    assert(done * 100 >= runs * 90);
    for (unsigned seed = 0; seed < 300; ++seed) {
        const double target = static_cast<double>(kCap) * 0.965;
        const Outcome outcome = Run(Bitrate(1.0, target * 0.05, target * 0.95, &noise, 0.05), 0.95, 0.005, kLowestX,
                                    kHighestX, std::log(1e7 * kStarts[seed % (sizeof kStarts / sizeof *kStarts)]));
        assert(outcome.bracketed && outcome.tries <= kAttempts);
    }
}

void Crf() {
    // The CRF is a whole number and a point of it is 8% of the size, wider than the window: the search finishes when the
    // window is hit, else when two neighbouring CRFs are tried (one under the window, one over it), never repeating one.
    for (double start : kStarts)
        for (double reach : {0.7, 1.0, 1.3}) {
            const double halving = 9.0 / reach;
            const auto encode = [&](double crf) { return 40e6 * start * std::pow(2.0, -(crf - 38) / halving); };
            const Outcome outcome = Run(encode, -std::log(2.0) / 9, 1, 18, 63, 38);
            assert(outcome.bracketed && outcome.tries <= kAttempts);
            if (!outcome.inWindow) assert(outcome.done || outcome.ended || outcome.tries == kAttempts);
        }
    // A CRF in the window is found: an encoder whose size at crf 41 is in it.
    const auto exact = [](double crf) { return static_cast<double>(kCap) * 0.965 * std::pow(2.0, -(crf - 41) / 9.0); };
    for (double start : {30.0, 38.0, 50.0}) {
        const Outcome outcome = Run(exact, -std::log(2.0) / 9, 1, 18, 63, start);
        assert(outcome.inWindow && outcome.lastX == 41);
    }
    // At the best quality the CRF can have (the low end), a file under the cap is final however small: nothing better.
    const Outcome floor = Run([](double) { return static_cast<double>(kCap) * 0.3; }, -std::log(2.0) / 9, 1, 18, 63, 20);
    assert(!floor.inWindow && floor.done && !floor.ended && floor.lastX == 18 && floor.tries == 2);
    // At the worst, a file still over the cap ends it at 63.
    const Outcome ceiling = Run([](double) { return static_cast<double>(kCap) * 3; }, -std::log(2.0) / 9, 1, 18, 63, 60);
    assert(!ceiling.inWindow && ceiling.ended && ceiling.lastX == 63);
}

void BestQualityStopsAtOnce() {
    // (a) A fit made at the best quality ends the search on the first try, however small the file is (a whole run that
    // fits one file at VMAF 95: the reported 6.55 MB try among 15.4, 20.4 and 18.4 MB ones). CRF 38 is the best quality.
    const double small = static_cast<double>(kCap) * 0.33;
    const auto crfEncoder = [&](double crf) { return small * std::pow(2.0, -(crf - 38) / 9.0); };
    const Outcome crf = Run(crfEncoder, -std::log(2.0) / 9, 1, 38, 63, 38);
    assert(crf.tries == 1 && crf.done && !crf.inWindow && crf.keptFits);
    // The same for a bit rate: x = ln(rate), the highest rate is the best quality.
    const double top = std::log(5e6);
    const Outcome rate = Run(Bitrate(1.0, 0, small), 1, 0.005, kLowestX, top, top);
    assert(rate.tries == 1 && rate.done && rate.keptFits);
    // A first try at the best quality that does not fit is not final.
    const Outcome over = Run([](double) { return static_cast<double>(kCap) * 1.5; }, -std::log(2.0) / 9, 1, 38, 63, 38);
    assert(!over.done && over.tries > 1);
}

void RaisesQualityToTheBest() {
    // (b) A fit below the window and below the best quality is not final: the CRF goes down (lower CRF = larger file,
    // higher quality) until the file is in the window or the CRF is the best one.
    const double slope = -std::log(2.0) / 9;
    const auto encoder = [](double base) {
        return [=](double crf) { return base * std::pow(2.0, -(crf - 42) / 9.0); };   // size at crf 42 is `base`
    };
    // Room to the best quality (CRF 30): 0.3 of the cap at CRF 42 is 0.76 of it at CRF 30, so it ends there, below the
    // window, having stepped down and never up.
    const Outcome toBest = Run(encoder(static_cast<double>(kCap) * 0.3), slope, 1, 30, 63, 42);
    assert(toBest.done && !toBest.inWindow && toBest.lastX == 30 && toBest.tries >= 2 && toBest.keptFits);
    for (size_t i = 1; i < toBest.xs.size(); ++i) assert(toBest.xs[i] < toBest.xs[i - 1]);
    assert(toBest.kept > static_cast<double>(kCap) * 0.7);
    // Room enough to reach the cap first: it ends in the window, above CRF 30.
    const Outcome toCap = Run(encoder(static_cast<double>(kCap) * 0.52), slope, 1, 18, 63, 42);
    assert(toCap.done && toCap.inWindow && toCap.lastX < 42 && toCap.lastX > 18);
    for (size_t i = 1; i < toCap.xs.size(); ++i) assert(toCap.xs[i] < toCap.xs[i - 1]);
    // A fit already in the window ends there on the first try, as before.
    const Outcome inside = Run(encoder(static_cast<double>(kCap) * 0.965), slope, 1, 30, 63, 42);
    assert(inside.tries == 1 && inside.inWindow && inside.done);
}

void OverCapFallsBack() {
    // (c) The keeper is the largest fit, whatever order the tries came in: a fit, then a miss over the cap, then a
    // bigger fit, then a smaller one.
    BestFit best;
    assert(best.Consider(0.6e6, true));
    assert(!best.Consider(1.2e6, false) && best.Fits() && best.Size() == 0.6e6);
    assert(best.Consider(0.9e6, true));
    assert(!best.Consider(0.7e6, true) && best.Size() == 0.9e6);
    // None fits: the smallest miss is kept, and a fit replaces it.
    BestFit none;
    assert(none.Consider(3e6, false) && none.Consider(2e6, false) && !none.Consider(2.5e6, false));
    assert(!none.Fits() && none.Size() == 2e6);
    assert(none.Consider(1e6, true) && none.Fits());
    // On an encoder that steps over the cap one CRF below a fit (a file 0.6 of the cap at CRF 42, 1.2 at every lower CRF),
    // the search tries below, misses, and the 0.6 file is the one kept.
    const auto steep = [](double crf) { return static_cast<double>(kCap) * (crf >= 42 ? 0.6 : 1.2); };
    const Outcome outcome = Run(steep, -std::log(2.0) / 9, 1, 18, 63, 42);
    assert(outcome.tries >= 2 && outcome.keptFits && outcome.kept == static_cast<double>(kCap) * 0.6);
    assert(outcome.bestFit == outcome.kept);
}

void Bracketing() {
    // The reported oscillation (10.4, 23.4, 16.6, 20.8, 18.4 MB from a proportional correction) on an encoder with a
    // steeper-than-linear curve: the first try 10.4 MB, then the steps close in from both sides of the window and the
    // window is found within the attempts.
    const double mb = 1048576.0;
    const auto encode = [&](double x) { return 20 * 0.965 * mb * std::pow(std::exp(x) / 3.2e6, 1.4); };
    const Outcome outcome = Run(encode, 0.95, 0.005, kLowestX, kHighestX, std::log(1.9e6));
    assert(outcome.inWindow && outcome.tries <= 4 && outcome.bracketed);
    // Searching from a point on each side of it, over and under, brackets and then closes.
    for (double start : {1e6, 2e6, 4e6, 8e6}) {
        const Outcome both = Run(encode, 0.95, 0.005, kLowestX, kHighestX, std::log(start));
        assert(both.inWindow && both.bracketed);
    }
}
}

int main() {
    Smooth();
    NoisyBitrate();
    Crf();
    BestQualityStopsAtOnce();
    RaisesQualityToTheBest();
    OverCapFallsBack();
    Bracketing();
    std::puts("reencode_search_test: smooth, noisy and CRF convergence, stop at best quality, bracketing: ok");
    return 0;
}
