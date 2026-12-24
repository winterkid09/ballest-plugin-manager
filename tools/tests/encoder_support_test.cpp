// EncoderSupport: the answer while a probe is pending, the real one afterwards, and one probe for each question.
#include "../../src/host/recorder/encoder_support.hpp"

#include <cstdio>
#include <vector>

using recording::EncoderSupport;

static int gFailures = 0;
static void Expect(bool ok, const char* what) {
    if (ok) return;
    ++gFailures;
    std::printf("FAIL: %s\n", what);
}

int main() {
    constexpr int kH264 = 0, kAv1 = 2, kMissing = 1, kPyrowave = 3;
    int existsCalls = 0, probes = 0;
    bool canSpawn = true;
    std::vector<std::function<void()>> threads;     // run by hand, so every "meanwhile" is certain
    const auto runThreads = [&] {
        auto work = std::move(threads);
        threads.clear();
        for (auto& each : work) each();
    };
    EncoderSupport support(
        [&](int codec) {
            ++existsCalls;
            return codec == kMissing ? EncoderSupport::Exists::No
                                     : codec == kPyrowave ? EncoderSupport::Exists::Unknown : EncoderSupport::Exists::Yes;
        },
        [&](const EncoderSupport::Key& key) {
            ++probes;
            return std::get<3>(key) != kAv1 || std::get<2>(key) <= 240;    // this "AV1 encoder" takes up to 240 fps
        },
        [&](std::function<void()> work) {
            if (canSpawn) threads.push_back(std::move(work));
            return canSpawn;
        });

    Expect(!support.Supported({1920, 1080, 60, kMissing}), "a codec with no encoder is refused");
    Expect(threads.empty(), "and is not probed");

    Expect(support.Supported({1920, 1080, 360, kAv1}), "before any probe, an encoder that exists counts");
    Expect(support.Supported({1920, 1080, 360, kAv1}), "asking again while it is pending");
    Expect(threads.size() == 1, "one thread for a pending question");
    runThreads();
    Expect(!support.Supported({1920, 1080, 360, kAv1}), "the frame rate the encoder does not take is refused");
    Expect(probes == 1, "asked twice, probed once");

    Expect(!support.Supported({1920, 1080, 240, kAv1}), "while pending, the codec's last result stands");
    Expect(support.Supported({1920, 1080, 240, kH264}), "one codec's result does not affect another");
    Expect(threads.size() == 1, "questions share the running thread");
    runThreads();
    Expect(support.Supported({1920, 1080, 240, kAv1}), "a rate it does take is accepted");
    Expect(!support.Supported({1920, 1080, 360, kAv1}), "earlier results are kept");
    Expect(probes == 3 && threads.empty(), "known answers are not probed again");
    Expect(existsCalls == 3, "each codec is looked up once");

    canSpawn = false;
    support.Supported({1280, 720, 300, kAv1});
    canSpawn = true;
    support.Supported({1280, 720, 300, kAv1});
    Expect(threads.size() == 1, "a thread that could not start is tried again");
    runThreads();
    Expect(!support.Supported({1280, 720, 300, kAv1}), "and still answers");

    Expect(!support.Supported({1920, 1080, 60, kPyrowave}), "an encoder not known to exist is refused until probed");
    runThreads();
    Expect(support.Supported({1920, 1080, 60, kPyrowave}), "and accepted once it worked");
    Expect(support.Supported({1280, 720, 60, kPyrowave}), "also while another size is pending");

    if (!gFailures) std::printf("encoder_support_test: ok\n");
    return gFailures ? 1 : 0;
}
