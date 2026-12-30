// Runs the real capture loop on its own thread with a stand-in window, encoder and audio, without a game or a graphics
// card: what happens to an attempt when the recorder is turned off. Leaving a map queues the Finish of a PB being kept
// and stops the recorder in the same frame, before the loop has looked at its commands. Also what an encoder that is too
// slow, without ever being busy (PyroWave), does to the attempt under way and to the next.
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
std::atomic<int> gEveryFrameMs{0};            // the same, for every one
std::atomic<int> gPictures{0}, gFrames{0}, gRepeated{0};   // read back from the window, encoded, and encoded once more
std::atomic<unsigned> gLeftBehind{0};          // encoders that hang while closing
std::atomic<bool> gHangClosing{false};        // whether the next ones do
std::atomic<bool> gHang{false};               // the stand-in encoder does not return while this is set
std::atomic<bool> gResize{false};             // the game window changes its size while this is set
std::atomic<int> gFrameMs{0};                 // how long the stand-in encoder takes for every fourth frame
int gFailed = 0;
void Expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("capture_stop_test: FAILED: %s\n", what);
    ++gFailed;
}
struct FakeEncoder final : recording::IVideoEncoder {
    ~FakeEncoder() override { if (gHangClosing) ++gLeftBehind; }
    void Start(int64_t) override {}
    unsigned frames = 0;
    int shown = 0;
    void Frame(const recording::Bytes& pixels, int64_t, int64_t) override {
        const int picture = *reinterpret_cast<const int*>(pixels.data());
        ++gFrames;
        if (picture == shown) ++gRepeated;
        shown = picture;
        while (gHang) Sleep(1);
        if (gEveryFrameMs) Sleep(gEveryFrameMs);
        if (gFrameMs && ++frames % 4 == 0) Sleep(gFrameMs);
    }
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
unsigned EncodersLeftBehind() { return gLeftBehind; }
Runtime::Runtime() {}
Runtime::~Runtime() {}
GameAudio::GameAudio() {}
GameAudio::~GameAudio() {}
std::vector<AudioChunk> GameAudio::Poll() { return {}; }
Encoder::Encoder(const Options&, IStream*, int64_t, SvtAv1Mode, unsigned, bool, std::shared_ptr<PyrowaveSession>*) : impl_(new FakeEncoder) {}
WindowCapture::WindowCapture(const Options& settings) : options(settings) {
    arrived.Attach(new detail::FrameSignal);
    // The loop only asks whether there is a frame; any COM object stands in for the texture.
    latest.Attach(reinterpret_cast<ID3D11Texture2D*>(static_cast<winrt_abi::FramePoolHandler*>(new detail::FrameSignal)));
}
WindowCapture::~WindowCapture() {}
bool WindowCapture::Poll() {
    if (gResize) resized = true;
    return true;
}
void WindowCapture::Pixels(bool, bool, Bytes& pixels) {
    pixels.assign(options.width * options.height * 3 / 2, 0);
    *reinterpret_cast<int*>(pixels.data()) = ++gPictures;
}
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

// Records an attempt with an encoder too slow for the frame rate now and then, and then keeps it. `change` is made to the recorder's
// state before the attempt ends. Returns the settings the recorder is ready with afterwards.
template<class Change> recording::Options KeepSlow(unsigned width, unsigned height, unsigned fps, Change change) {
    using namespace recording;
    gSaved = 0;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = width;
    state->options.height = height;
    state->options.fps = fps;
    state->options.reencodeMemory = true;
    std::thread worker([state] { CaptureLoop(state).Run(); });
    const auto locked = [&](auto read) {
        return WaitFor([&] { std::lock_guard lock(state->mutex); return read(); });
    };
    Expect(locked([&] { return state->ready; }), "the recorder gets ready for a slow encoder");
    gFrameMs = 4000 / static_cast<int>(fps);        // four frames' time
    {
        std::lock_guard lock(state->mutex);
        state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, CaptureClock()});
    }
    Sleep(4800);
    {
        std::lock_guard lock(state->mutex);
        Expect(state->recording && state->recordingDegraded && !state->attemptLost && state->options.fps == fps,
               "an attempt that falls behind goes on as it is, with a warning");
        change(*state);
        ++state->finishing;
        state->ready = false;
        state->commands.push_back({Command::Finish, Clip{1, L"unused.mkv", "map", 12.345, L"kept.mkv"}, true, CaptureClock()});
    }
    gFrameMs = 0;
    Expect(locked([&] { return state->ready && !state->recording && !state->pending; }), "the recorder gets ready again");
    Expect(WaitFor([&] { return state->saves == 0; }) && gSaved == 1, "the attempt that fell behind is saved");
    Options after;
    {
        std::lock_guard lock(state->mutex);
        after = state->options;
        Expect(state->loweredFps.has_value() == (after.fps < fps && !after.pyrowave), "the plugin is told of a lower rate");
        Expect(!state->lowerNext, "the step down is taken once");
        state->stop = true;
    }
    worker.join();
    return after;
}

// An encoder slower than the frame rate all the time still gets new pictures, not the ones it missed over and over.
void NeverStandsStill() {
    using namespace recording;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = 256;
    state->options.height = 144;
    state->options.fps = 240;
    state->options.reencodeMemory = true;
    std::thread worker([state] { CaptureLoop(state).Run(); });
    Expect(WaitFor([&] { std::lock_guard lock(state->mutex); return state->ready; }), "the recorder gets ready");
    gEveryFrameMs = 8;
    {
        std::lock_guard lock(state->mutex);
        state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, CaptureClock()});
    }
    Sleep(200);
    gFrames = gRepeated = 0;
    Sleep(4000);
    const int frames = gFrames, repeated = gRepeated;
    {
        std::lock_guard lock(state->mutex);
        Expect(state->recording && !state->attemptLost, "an attempt with a slow encoder goes on");
        state->stop = true;
    }
    gEveryFrameMs = 0;
    worker.join();
    if (frames < 200 || repeated * 10 > frames) std::printf("%d frames, %d of them repeated\n", frames, repeated);
    Expect(frames >= 200 && repeated * 10 <= frames, "a slow encoder gets new pictures");
}
}

// An encoder that never returns: the loop's count stands still and says where. When the call returns after all, a kept PB
// queued meanwhile is saved.
void Hangs(const recording::Command& keep) {
    using namespace recording;
    gSaved = 0;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = 256;
    state->options.height = 144;
    state->options.reencodeMemory = true;
    std::thread worker([state] { CaptureLoop(state).Run(); });
    const auto locked = [&](auto read) {
        return WaitFor([&] { std::lock_guard lock(state->mutex); return read(); });
    };
    Expect(locked([&] { return state->ready; }), "the recorder gets ready before it hangs");
    const uint64_t idle = state->beats;
    Expect(WaitFor([&] { return state->beats > idle + 10; }), "an idle recorder shows that it is alive");
    {
        std::lock_guard lock(state->mutex);
        state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, CaptureClock()});
    }
    Expect(locked([&] { return state->recording; }), "the attempt is recorded before the hang");
    Sleep(50);
    gHang = true;
    Sleep(200);
    const uint64_t beats = state->beats;
    Sleep(200);
    Expect(state->beats == beats, "a hung recorder shows no sign of life");
    Expect(std::string(state->doing.load()) == "handing a frame to the video encoder", "and says what hangs");
    {
        std::lock_guard lock(state->mutex);
        state->commands.push_back(keep);
        ++state->finishing;
        state->stop = true;
    }
    gHang = false;
    worker.join();
    Expect(WaitFor([&] { return state->saves == 0; }), "every save ends after a hang");
    Expect(gSaved == 1, "a hang that ends after all still saves the kept PB");
}

// Encoders that hang while closing cost no run; the plugin is told to use another only at the fourth.
void HangsClosing(const recording::Command& keep, const recording::Command& discard) {
    using namespace recording;
    gSaved = 0;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = 256;
    state->options.height = 144;
    state->options.reencodeMemory = true;
    state->options.codec = Codec::H265;
    std::thread worker([state] { CaptureLoop(state).Run(); });
    const auto locked = [&](auto read) {
        return WaitFor([&] { std::lock_guard lock(state->mutex); return read(); });
    };
    Expect(locked([&] { return state->ready; }), "the recorder gets ready before encoders hang closing");
    gHangClosing = true;
    for (unsigned i = 1; i <= 4; ++i) {
        {
            std::lock_guard lock(state->mutex);
            state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, CaptureClock()});
        }
        Expect(locked([&] { return state->recording; }), "an attempt is recorded after encoders hung closing");
        Sleep(50);
        {
            std::lock_guard lock(state->mutex);
            state->commands.push_back(i == 2 ? keep : discard);
            if (i == 2) ++state->finishing;
        }
        Expect(locked([&] { return !state->recording && state->ready; }), "and the recorder is ready again");
        std::lock_guard lock(state->mutex);
        Expect(state->frozenEncoder == (i < 4 ? "" : "h265"), "only the fourth is told to the plugin");
    }
    gHangClosing = false;
    state->stop = true;
    worker.join();
    Expect(WaitFor([&] { return state->saves == 0; }) && gSaved == 1, "a kept PB is saved although its encoder hangs closing");
}

// What ends an attempt early ends a clip (recording::RequestClip) with its recording kept: the game thread is told, and what
// there is by then is saved. An ordinary attempt is lost.
void Resized(const recording::Command& keep, bool clip) {
    using namespace recording;
    gSaved = 0;
    auto state = std::make_shared<CaptureState>();
    state->plugin = "test";
    state->options.width = 256;
    state->options.height = 144;
    state->options.reencodeMemory = true;
    std::thread worker([state] { CaptureLoop(state).Run(); });
    const auto locked = [&](auto read) {
        return WaitFor([&] { std::lock_guard lock(state->mutex); return read(); });
    };
    Expect(locked([&] { return state->ready; }), "the recorder gets ready before the window changes");
    {
        std::lock_guard lock(state->mutex);
        state->commands.push_back({Command::Begin, Clip{1, L"unused.mkv", "map", 0, {}}, false, CaptureClock()});
    }
    Expect(locked([&] { return state->recording; }), "the attempt is recorded before the window changes");
    if (clip) state->clipId = 1;
    Sleep(200);
    gResize = true;
    Expect(locked([&] { return clip ? !state->cutShort.empty() : state->attemptLost; }), "a new window size ends the attempt");
    gResize = false;
    Sleep(50);
    const int frames = gFrames;
    Sleep(200);
    Expect(!clip || gFrames == frames, "nothing is added to a clip that was cut short");
    {
        std::lock_guard lock(state->mutex);
        Expect(state->recording == clip, "only a clip is held on to");
        state->commands.push_back(keep);
        ++state->finishing;
    }
    Expect(locked([&] { return state->ready && !state->recording && state->cutShort.empty() && state->finishing == 0; }),
           "the recorder is ready for the next attempt");
    Expect(WaitFor([&] { return state->saves == 0; }) && gSaved == (clip ? 1 : 0), "only a clip is saved");
    state->stop = true;
    worker.join();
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
    const auto nothing = [](recording::CaptureState&) {};
    NeverStandsStill();
    Hangs(keep);
    HangsClosing(keep, discard);
    Resized(keep, false);
    Resized(keep, true);
    Expect(KeepSlow(256, 144, 600, nothing).fps <= 360, "falling behind for long lowers the next attempt's frame rate to one it manages");
    const recording::Options smaller = KeepSlow(1280, 720, 60, nothing);
    Expect(smaller.fps == 60 && smaller.width == 960 && smaller.height == 540, "at the lowest rate it lowers the resolution");
    const recording::Options lowest = KeepSlow(256, 144, 60, nothing);
    Expect(lowest.fps == 60 && lowest.width == 256, "at the lowest of both nothing changes");
    // (pyrowave stands for a setting the player changed during the attempt)
    const recording::Options changed = KeepSlow(256, 144, 120, [](recording::CaptureState& state) {
        state.pending = state.options;
        state.pending->pyrowave = true;
    });
    Expect(changed.fps == 120 && changed.pyrowave, "settings changed meanwhile are tried before a step down");
    if (gFailed) return 1;
    std::puts("capture_stop_test: turning the recorder off saves a kept PB and discards the rest, a slow encoder lowers the next attempt: ok");
}
