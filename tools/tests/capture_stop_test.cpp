// Runs the real capture loop on its own thread with a stand-in window, encoder and audio, without a game or a graphics
// card: what happens to an attempt when the recorder is turned off. Leaving a map queues the Finish of a PB being kept
// and stops the recorder in the same frame, before the loop has looked at its commands.
#include "../../src/host/recorder/capture_loop.hpp"
#include "../../src/host/recorder/history.hpp"
#include "../../src/host/log.hpp"
#include "../../src/host/recorder/reencode.hpp"

#include <atomic>
#include <cstdio>
#include <thread>

namespace {
std::atomic<int> gSaved{0};
std::atomic<uint64_t> gSavedClip{0};
int64_t gBegun = 0, gSavedCountdown = 0;     // when the attempt was begun, and the saved clip's countdown
int gFailed = 0;
void Expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("capture_stop_test: FAILED: %s\n", what);
    ++gFailed;
}
struct FakeEncoder final : recording::IVideoEncoder {
    void Start(int64_t) override {}
    void Frame(const recording::Bytes&, int64_t, int64_t) override {}
    void Audio(recording::AudioChunk) override {}
    void Finish() override {}
    bool FullRange() const override { return false; }
    bool TenBit() const override { return false; }
};
}

namespace hostlog {
std::wstring DataDir() { return L"build\\capture-stop-test"; }
void Write(const char*, const std::string&, const std::string&) {}
}
namespace recording {
void Check(HRESULT result, const char* operation) { Require(SUCCEEDED(result), operation); }
void Require(bool ok, const char* operation) { if (!ok) throw Failure{operation}; }
int64_t CaptureClock() {
    LARGE_INTEGER counter{}, frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return static_cast<int64_t>(static_cast<double>(counter.QuadPart) * 1e7 / static_cast<double>(frequency.QuadPart));
}
Runtime::Runtime() {}
Runtime::~Runtime() {}
GameAudio::GameAudio() {}
GameAudio::~GameAudio() {}
std::vector<AudioChunk> GameAudio::Poll() { return {}; }
Encoder::Encoder(const Options&, IStream*, int64_t, SvtAv1Mode, unsigned, bool) : impl_(new FakeEncoder) {}
WindowCapture::WindowCapture(const Options& settings) : options(settings) {
    arrived.Attach(new detail::FrameSignal);
    // The loop only asks whether there is a frame; any COM object stands in for the texture.
    latest.Attach(reinterpret_cast<ID3D11Texture2D*>(static_cast<winrt_abi::FramePoolHandler*>(new detail::FrameSignal)));
}
WindowCapture::~WindowCapture() {}
bool WindowCapture::Poll() { return true; }
void WindowCapture::Pixels(bool, bool, Bytes& pixels) { pixels.assign(options.width * options.height * 3 / 2, 0); }
void SavePb(const std::shared_ptr<CaptureState>& state, Microsoft::WRL::ComPtr<BufferedStream>, Clip clip, Options, bool) {
    gSavedClip = clip.id;
    gSavedCountdown = clip.countdown;
    ++gSaved;
    history::Source source;
    Expect(history::Find(clip.source, source) && source.track == "map" && source.time == 12.345 && source.plugin == "test" &&
               source.state == history::SourceState::Saving, "a kept PB is in the history before its save starts");
    history::SourceOnDisk(clip.source, L"unused.mkv", 0);
    --state->saves;
}
}

namespace {
template<class T> bool WaitFor(T done) {
    for (int i = 0; i < 1000; ++i) {
        if (done()) return true;
        Sleep(5);
    }
    return false;
}
// Records an attempt for a moment, then queues `last` and stops the recorder at once; returns how many were saved.
int StopWith(std::initializer_list<recording::Command> last) {
    using namespace recording;
    gSaved = 0;
    gSavedClip = 0;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = 256;
    state->options.height = 144;
    state->options.reencodeMemory = true;       // the recording stays in memory: no files
    std::thread worker([state] { CaptureLoop(state).Run(); });
    const auto locked = [&](auto read) {
        return WaitFor([&] { std::lock_guard lock(state->mutex); return read(); });
    };
    Expect(locked([&] { return state->ready; }), "the recorder gets ready");
    {
        std::lock_guard lock(state->mutex);
        gBegun = CaptureClock();
        state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, gBegun});
    }
    Expect(locked([&] { return state->recording; }), "the attempt is recorded");
    Sleep(100);
    {
        std::lock_guard lock(state->mutex);
        for (const auto& command : last) {
            state->commands.push_back(command);
            if (command.kind == Command::Finish && command.pb) ++state->finishing;
        }
        state->stop = true;
    }
    worker.join();
    Expect(state->finished && !state->recording, "the recorder ends");
    Expect(state->finishing == 0, "every kept PB was handed over");
    Expect(state->error.empty(), "the recorder ends without an error");
    Expect(WaitFor([&] { return state->saves == 0; }), "every save ends");
    return gSaved;
}
}

int main() {
    CreateDirectoryW(L"build\\capture-stop-test", nullptr);
    DeleteFileW(L"build\\capture-stop-test\\recordings.json");
    using recording::Clip;
    using recording::Command;
    const Command keep{Command::Finish, Clip{1, L"unused.mkv", "map", 12.345, L"kept.mkv"}, true, recording::CaptureClock()};
    const Command discard{Command::Finish, Clip{1, L"unused.mkv", "map", 0, {}}, false, recording::CaptureClock()};
    const Command next{Command::Begin, Clip{2, L"unused.mkv", "map", 0, {}}, false, recording::CaptureClock()};
    // Several times: which of the two the loop sees first is a race.
    for (int i = 0; i < 10; ++i) Expect(StopWith({keep}) == 1 && gSavedClip == 1, "a kept PB queued before the stop is saved");
    Expect(gSavedCountdown == -1, "without the race clock's start the countdown is not known");
    Command timed = keep;
    const int64_t before = recording::CaptureClock();
    timed.clip.clockAt = before + 600000000;
    Expect(StopWith({timed}) == 1 && gSavedCountdown > 0 && gSavedCountdown <= 600000000 - (gBegun - before),
           "the countdown is counted from the clip's beginning");
    timed.clip.clockAt = before;
    Expect(StopWith({timed}) == 1 && gSavedCountdown == 0, "a race clock that started before the clip leaves no countdown");
    Expect(StopWith({keep, next}) == 1 && gSavedClip == 1, "a kept PB is saved and no new attempt begins after the stop");
    Expect(StopWith({discard}) == 0, "a discarded attempt is not saved");
    Expect(StopWith({}) == 0, "an unfinished attempt is not saved");
    if (gFailed) return 1;
    std::puts("capture_stop_test: turning the recorder off saves a kept PB and discards the rest: ok");
}
