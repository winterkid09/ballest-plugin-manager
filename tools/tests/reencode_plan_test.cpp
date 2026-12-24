#undef NDEBUG
// reencode_plan.hpp: the size model, the quality/file-count solver, the fps choices and the picture size rules.
#include "../../src/host/recorder/reencode_plan.hpp"

#include <cassert>
#include <cstdio>

using namespace recording;

namespace {
constexpr double kMb = 1048576.0;

// A size-by-VMAF table (megabytes), straight between its points; steeper than the model past its ends.
double Table(unsigned vmaf) {
    static const double points[][2] = {{0, 0}, {65, 36}, {70, 39}, {71, 41}, {94, 59}, {95, 61}};
    for (size_t i = 1; i < sizeof points / sizeof *points; ++i)
        if (vmaf <= points[i][0])
            return (points[i - 1][1] + (points[i][1] - points[i - 1][1]) * (vmaf - points[i - 1][0]) /
                                           (points[i][0] - points[i - 1][0])) * kMb;
    return points[5][1] * kMb;
}
bool Near(double a, double b, double tolerance = 1e-6) { return std::fabs(a - b) <= tolerance * std::max(1.0, std::fabs(b)); }

void Examples() {
    const uint64_t cap = 20 * 1048576;
    // Headroom 1: the sizes are compared with the cap itself.
    Plan plan = SolvePlan(Table, cap, 95, 1.0);
    assert(plan.vmaf == 95 && plan.files == 4 && Near(plan.bytesPerFile, 61.0 / 4 * kMb) && !plan.capped);
    plan = SolvePlan(Table, cap, 94, 1.0);
    assert(plan.vmaf == 94 && plan.files == 3 && Near(plan.bytesPerFile, 59.0 / 3 * kMb) && plan.capped);
    plan = SolvePlan(Table, cap, 71, 1.0);   // 41 MB: three files; the room of three raises it back to 94
    assert(plan.files == 3 && plan.vmaf == 94 && Near(plan.bytesPerFile, 59.0 / 3 * kMb));
    plan = SolvePlan(Table, cap, 70, 1.0);
    assert(plan.vmaf == 70 && plan.files == 2 && Near(plan.bytesPerFile, 39.0 / 2 * kMb));
    plan = SolvePlan(Table, cap, 65, 1.0);   // 36 MB is over one file; two files hold 70
    assert(plan.vmaf == 70 && plan.files == 2);
    // The existing 2% headroom turns 59 MB over a 20 MB cap into four files.
    plan = SolvePlan(Table, cap, 94);
    assert(plan.files == 4);
}

void SolverProperties() {
    const uint64_t cap = 20 * 1048576;
    for (unsigned floor = kMinSelectableVmaf; floor <= 95; ++floor) {
        const Plan plan = SolvePlan(Table, cap, floor, 1.0);
        assert(plan.feasible && plan.vmaf >= floor && plan.vmaf <= kMaxVmaf);
        assert(plan.bytesPerFile <= static_cast<double>(cap) * (1 + 1e-9));
        // The fewest files that hold the floor, and no spare room that a higher quality could use.
        assert(plan.files == std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(Table(floor) / cap - 1e-12))));
        if (plan.vmaf < kMaxVmaf) assert(Table(plan.vmaf + 1) > static_cast<double>(plan.files) * cap);
    }
    // A floor above the best is the best; no cap is one file at the best.
    assert(SolvePlan(Table, cap, 200, 1.0).vmaf == 95);
    Plan plan = SolvePlan(Table, 0, 60);
    assert(plan.files == 1 && plan.vmaf == 95 && !plan.capped);
    // Short footage fits one file at 95; none at all too.
    plan = SolvePlan([](unsigned) { return 1.0 * kMb; }, 20 * 1048576, 70);
    assert(plan.files == 1 && plan.vmaf == 95);
    plan = SolvePlan([](unsigned) { return 0.0; }, 20 * 1048576, 70);
    assert(plan.files == 1 && plan.vmaf == 95);
    // One file already holding the best keeps the best even with a low floor.
    plan = SolvePlan(Table, 100 * 1048576, 60);
    assert(plan.files == 1 && plan.vmaf == 95);
    // A cap that would need over kMaxParts files is not feasible, and is bounded.
    plan = SolvePlan(Table, 1024, 90);
    assert(!plan.feasible && plan.files == kMaxParts && plan.vmaf == 90);
}

void Model() {
    const RateModel model = RateModel::For(Codec::H264, true);
    // At the calibration picture the model is the conversion rate; fewer pixels cost more per pixel.
    assert(Near(model.Rate95(1920, 1080, 120), kConversionBitsPerPixel[0] * kReferencePixelRate));
    assert(model.Rate95(1280, 720, 60) / (1280.0 * 720 * 60) > model.Rate95(1920, 1080, 120) / kReferencePixelRate);
    // Monotonic in quality and picture; steeper close to 95 than far below.
    double last = 0;
    for (unsigned q = 1; q <= 95; ++q) {
        const double rate = model.Rate(1920, 1080, 60, q, 0);
        assert(rate >= last);
        last = rate;
    }
    const double r95 = model.Rate(1920, 1080, 60, 95, 0), r94 = model.Rate(1920, 1080, 60, 94, 0);
    const double r71 = model.Rate(1920, 1080, 60, 71, 0), r70 = model.Rate(1920, 1080, 60, 70, 0);
    assert(r95 - r94 > r71 - r70 && Near(r95, model.Rate95(1920, 1080, 60)));
    assert(model.Rate(1920, 1080, 60, 95, 1e6) == 1e6);
    assert(model.Rate(1920, 1080, 60, 95, 1e3) == kMinVideoBitsPerSecond);
    // Calibrated: the measured rate is what that quality now costs, the curve keeps its shape.
    const RateModel measured = model.Calibrated(1920, 1080, 60, 2.0e7, 90);
    assert(Near(measured.Rate(1920, 1080, 60, 90, 0), 2.0e7));
    assert(measured.Rate(1920, 1080, 60, 95, 0) > 2.0e7);
    // Size follows the rate, the audio and the length; zero footage is empty.
    const double a = PredictBytes(model, 1920, 1080, 60, 192000, 100, 95);
    assert(Near(PredictBytes(model, 1920, 1080, 60, 192000, 200, 95), 2 * a));
    assert(PredictBytes(model, 1920, 1080, 60, 192000, 100, 80) < a);
    assert(PredictBytes(model, 1920, 1080, 60, 192000, 0, 95) == 0);
}

void Codecs() {
    // The newer the codec, the fewer bits: AV1 < H.265 < H.264, for the same picture and quality, so the same footage
    // predicts to never more files, and no lower a quality. Software AV1 is the leanest below the best quality only.
    RateCalibration::Reset();
    const RateModel h264 = RateModel::For(Codec::H264, true), h265 = RateModel::For(Codec::H265, true),
                    av1Hardware = RateModel::For(Codec::AV1, true), av1Software = RateModel::For(Codec::AV1, false);
    assert(av1Software.Rate(1920, 1080, 60, 90, 0) < av1Hardware.Rate(1920, 1080, 60, 90, 0));
    // Software AV1 as measured (1080p120): VMAF 90 takes about 0.011 bits a pixel, and it is never planned under the rate
    // it can surely come down to.
    const double per = av1Software.Rate(1920, 1080, 120, 90, 0) / kReferencePixelRate;
    assert(per > 0.009 && per < 0.013);
    assert(Near(av1Software.Rate(1920, 1080, 120, 60, 0), kSoftwareAv1MinRate * av1Software.Rate95(1920, 1080, 120)));
    assert(av1Software.Rate(1920, 1080, 120, 85, 0) > av1Software.Rate(1920, 1080, 120, 60, 0));
    assert(av1Hardware.Rate95(1920, 1080, 60) < h265.Rate95(1920, 1080, 60));
    assert(h265.Rate95(1920, 1080, 60) < h264.Rate95(1920, 1080, 60));
    // H.264 and H.265 have one row whatever the flag says.
    assert(RateModel::For(Codec::H264, false).bitsPerPixel95 == h264.bitsPerPixel95);
    assert(RateModel::For(Codec::H265, false).bitsPerPixel95 == h265.bitsPerPixel95);
    const uint64_t cap = 20 * 1048576;
    const RateModel* ordered[] = {&h264, &h265, &av1Hardware, &av1Software};
    for (double seconds : {60.0, 170.0, 600.0, 3600.0}) {
        Plan previous = PlanFor(*ordered[0], 1920, 1080, 60, 160000, seconds, cap, 80);
        for (int i = 1; i < 4; ++i) {
            const Plan plan = PlanFor(*ordered[i], 1920, 1080, 60, 160000, seconds, cap, 80);
            assert(plan.files <= previous.files);
            if (plan.files == previous.files) assert(plan.vmaf >= previous.vmaf);
            if (i < 3) assert(plan.rates.video95 < previous.rates.video95);
            previous = plan;
        }
    }
}

void Diagnostics() {
    RateCalibration::Reset();
    const RateModel model = RateModel::For(Codec::H265, true);
    const unsigned audio = PlannedAudioBits(recording::AudioCodec::Auto, 160000);
    Plan plan = PlanFor(model, 1920, 1080, 60, audio, 100, 0, 80);
    assert(Near(plan.rates.video95, model.Rate95(1920, 1080, 60)) && plan.rates.audio == audio);
    assert(Near(plan.rates.video, plan.rates.video95) && !plan.rates.atMinimum && !plan.rates.atMaximum && !plan.rates.atCeiling);
    // The rate of a quality below 95 is lower, and a compressed original's own rate holds it.
    const RateBreakdown low = Breakdown(model, 1920, 1080, 60, audio, 70);
    assert(low.video < low.video95 && Near(low.video, low.unclamped));
    const RateBreakdown held = Breakdown(model, 1920, 1080, 60, audio, 95, 1e6);
    assert(held.atCeiling && held.video == 1e6 && held.unclamped > 1e6);
    assert(Breakdown(model, 160, 90, 1, audio, 60, 0).atMinimum);
    assert(Breakdown(RateModel::For(Codec::H264, true), 7680, 4320, 240, audio, 95, 0).atMaximum);
    assert(DescribeBreakdown(held).find("video ") == 0);
    // The audio is what the Windows AAC encoder makes: 96 to 192 kb/s.
    using recording::AudioCodec;
    for (const unsigned rate : {32000u, 64000u, 96000u, 128000u, 160000u, 192000u, 256000u, 320000u}) {
        assert(PlannedAudioBits(AudioCodec::Auto, rate) == rate);
        assert(PlannedAudioBits(AudioCodec::Opus, rate) == rate);
    }
    assert(ResolveAudio(AudioCodec::Auto) == AudioCodec::Mp3);
    assert(ResolveAudio(AudioCodec::Opus) == AudioCodec::Opus && ResolveAudio(AudioCodec::Aac) == AudioCodec::Aac);
    assert(PlannedAudioBits(AudioCodec::Aac, 32000) == 96000 && PlannedAudioBits(AudioCodec::Aac, 64000) == 96000);
    assert(PlannedAudioBits(AudioCodec::Aac, 128000) == 128000 && PlannedAudioBits(AudioCodec::Aac, 160000) == 160000);
    assert(PlannedAudioBits(AudioCodec::Aac, 192000) == 192000 && PlannedAudioBits(AudioCodec::Aac, 320000) == 192000);
}

void Calibration() {
    RateCalibration::Reset();
    assert(RateCalibration::Scale(Codec::AV1, false) == 1.0);
    const double before = RateModel::For(Codec::AV1, false).Rate95(1920, 1080, 60);
    // Encodes that cost more than the model said raise the software AV1 scale, step by step, to a bound; the others stay.
    double last = 1.0;
    for (int i = 0; i < 50; ++i) {
        RateCalibration::Observe(Codec::AV1, false, 1.5);
        const double scale = RateCalibration::Scale(Codec::AV1, false);
        assert(scale >= last && scale <= RateCalibration::kMaxScale);
        last = scale;
    }
    assert(last == RateCalibration::kMaxScale);
    assert(Near(RateModel::For(Codec::AV1, false).Rate95(1920, 1080, 60), before * RateCalibration::kMaxScale));
    assert(RateCalibration::Scale(Codec::AV1, true) == 1.0 && RateCalibration::Scale(Codec::H264, false) == 1.0);
    // A ratio of one holds it; nonsense is ignored; the low bound holds too.
    RateCalibration::Observe(Codec::AV1, false, 1.0);
    RateCalibration::Observe(Codec::AV1, false, -3);
    RateCalibration::Observe(Codec::AV1, false, 0);
    RateCalibration::Observe(Codec::AV1, false, std::nan(""));
    assert(RateCalibration::Scale(Codec::AV1, false) == last);
    for (int i = 0; i < 100; ++i) RateCalibration::Observe(Codec::AV1, false, 0.5);
    assert(RateCalibration::Scale(Codec::AV1, false) == RateCalibration::kMinScale);
    // The calibration feeds the plan: a cheaper encoder means a better quality in the same files.
    const uint64_t cap = 20 * 1048576;
    const Plan cheap = PlanFor(RateModel::For(Codec::AV1, false), 1920, 1080, 60, 160000, 600, cap, 60);
    RateCalibration::Reset();
    const Plan normal = PlanFor(RateModel::For(Codec::AV1, false), 1920, 1080, 60, 160000, 600, cap, 60);
    assert(cheap.files <= normal.files && (cheap.files < normal.files || cheap.vmaf >= normal.vmaf));
}

void Preview() {
    // The slider's end to end: more footage never gets more quality nor fewer files; short footage is one file at 95.
    const RateModel model = RateModel::For(Codec::AV1, false);
    const uint64_t cap = 50 * 1048576;
    Plan before = PlanFor(model, 1920, 1080, 60, 192000, 5, cap, 80);
    assert(before.files == 1 && before.vmaf == 95);
    bool split = false;
    for (double seconds = 10; seconds <= 4 * 3600; seconds *= 1.1) {
        const Plan plan = PlanFor(model, 1920, 1080, 60, 192000, seconds, cap, 80);
        assert(plan.files >= before.files && plan.vmaf >= 80);
        assert(plan.bytesPerFile <= static_cast<double>(cap) * kReencodeFraction * (1 + 1e-9));
        // Same file count: a longer clip is never better quality.
        if (plan.files == before.files) assert(plan.vmaf <= before.vmaf);
        split = split || plan.files > 1;
        before = plan;
    }
    assert(split);
    // A lower floor never needs more files than a higher one.
    for (double seconds : {30.0, 300.0, 3000.0})
        assert(PlanFor(model, 1920, 1080, 60, 192000, seconds, cap, 60).files <=
               PlanFor(model, 1920, 1080, 60, 192000, seconds, cap, 95).files);
}

void Choices() {
    assert((ReencodeFpsChoices(120) == std::vector<unsigned>{120, 60, 40, 30, 24}));
    assert((ReencodeFpsChoices(60) == std::vector<unsigned>{60, 30}));
    assert((ReencodeFpsChoices(144) == std::vector<unsigned>{144, 72, 48, 36, 24}));
    assert((ReencodeFpsChoices(45) == std::vector<unsigned>{45}));
    assert((ReencodeFpsChoices(30) == std::vector<unsigned>{30}));
    assert((ReencodeFpsChoices(24) == std::vector<unsigned>{24}));
    assert(ReencodeFpsAllowed(120, 40) && ReencodeFpsAllowed(120, 24) && !ReencodeFpsAllowed(120, 20) && !ReencodeFpsAllowed(120, 90) &&
           !ReencodeFpsAllowed(60, 120) && !ReencodeFpsAllowed(60, 20));
    for (unsigned fps = 1; fps <= 240; ++fps)
        for (unsigned f : ReencodeFpsChoices(fps)) assert(f <= fps && fps % f == 0 && (f >= kMinReencodeFps || f == fps));
}

void Sizes() {
    PictureSize size = ReencodeTargetSize(1920, 1080, 0, 0);
    assert(size.width == 1920 && size.height == 1080 && !NeedsScale(1920, 1080, size));
    // Never larger than the source, each side on its own, always even.
    size = ReencodeTargetSize(1920, 1080, 3840, 2160);
    assert(size.width == 1920 && size.height == 1080 && !NeedsScale(1920, 1080, size));
    size = ReencodeTargetSize(1920, 1080, 2560, 720);
    assert(size.width == 1920 && size.height == 720 && NeedsScale(1920, 1080, size));
    size = ReencodeTargetSize(1920, 1080, 1281, 721);
    assert(size.width == 1280 && size.height == 720);
    // The test is on the dimensions, not the pixel count: 1080x1920 has the pixels of 1920x1080 and is a scale of it.
    size = ReencodeTargetSize(1920, 1080, 1080, 1080);
    assert(size.width == 1080 && size.height == 1080 && NeedsScale(1920, 1080, size));
    assert(NeedsScale(1920, 1080, PictureSize{1080, 1920}) &&
           1080u * 1920u == 1920u * 1080u);
}
}

// A long recording's re-encode goes down one step at a time until one file holds it.
void Fit() {
    const RateModel model = RateModel::For(Codec::H265, true);
    const PictureSize full{1920, 1080};
    const uint64_t cap = 20 * 1048576;
    const auto fit = [&](double seconds, bool size = true, bool rate = true, PictureSize from = {1920, 1080}, unsigned fps = 120) {
        return FitProfile(model, from, fps, 160000, seconds, cap, 88, size, rate);
    };
    const auto is = [](const FitChoice& c, unsigned width, unsigned height, unsigned fps) {
        return c.size.width == width && c.size.height == height && c.fps == fps;
    };
    assert(is(fit(25), 1920, 1080, 120));
    assert(is(fit(50), 1920, 1080, 60));
    assert(is(fit(70), 1600, 900, 60));
    assert(is(fit(100), 1280, 720, 60));
    assert(is(fit(600), 1280, 720, 60));                        // too long for any: cut into files at the last step
    assert(is(fit(600, false, true), 1920, 1080, 60));          // only the frame rate may go down
    assert(is(fit(600, true, false), 1280, 720, 120));          // only the picture
    assert(is(fit(600, false, false), 1920, 1080, 120));
    assert(is(fit(600, true, true, {3440, 1440}, 240), 1720, 720, 60));     // the shape is kept
    assert(is(fit(600, true, true, {960, 540}, 60), 960, 540, 60));         // already under the lowest: left as it is
    assert(is(fit(600, true, true, full, 144), 1280, 720, 72));             // whole divisions only, 60 or more
    assert(is(fit(600, true, true, full, 100), 1280, 720, 100));
    assert(is(FitProfile(model, full, 120, 160000, 600, 0, 88, true, true), 1920, 1080, 120));      // no limit
    for (double seconds = 5, last = 1e18; seconds < 700; seconds += 5) {
        const FitChoice c = fit(seconds);
        const double pixels = static_cast<double>(c.size.width) * c.size.height * c.fps;
        assert(pixels <= last);                                 // longer never gets more
        last = pixels;
        if (!is(c, 1280, 720, 60))
            assert(PlanFor(model, c.size.width, c.size.height, c.fps, 160000, seconds, cap, 88).files == 1);
    }
}

int main() {
    Fit();
    Examples();
    SolverProperties();
    Model();
    Codecs();
    Diagnostics();
    Calibration();
    Preview();
    Choices();
    Sizes();
    std::puts("reencode_plan_test: model, codecs, calibration, solver, fps choices and picture sizes: ok");
    return 0;
}
