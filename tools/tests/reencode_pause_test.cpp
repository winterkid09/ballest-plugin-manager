#undef NDEBUG
// Pausing, switching and cancelling in the middle of an encode, with real AV1 encoders: the file of one that stood still is
// the same as that of one that didn't, and who runs meanwhile. (Reading a recording and writing an MP4 need the game's Windows.)
#include "../../src/host/recorder/reencode.cpp"

#include <cassert>
#include <cstdio>
#include <functional>

namespace {
using namespace recording;
namespace history = recording::history;
using JS = history::JobState;
const std::wstring kDir = L"build\\pause-test";
const std::string kPlugin = "test";
constexpr int kFrames = 60;
std::string gLogged;

history::Job JobOf(uint64_t id) {
    history::Job job;
    assert(history::FindJob(id, job));
    return job;
}
void Until(const std::function<bool()>& done) {
    for (int i = 0; i < 2000 && !done(); ++i) Sleep(5);
    assert(done());
}

// Encodes a moving picture as this job, calling `at` before each frame; the file, or nothing when it was given up.
Bytes Encode(uint64_t job, const std::function<void(int)>& at = {}, const std::shared_ptr<KeptFrames>& kept = {},
             int frames = kFrames) {
    const Runtime runtime;
    history::Turn turn(job);
    if (history::Cancelled(job)) return {};
    history::FollowRunPolicy(job);
    const RunGate gate{job, &turn};
    const RunGateScope gated(gate);
    assert(history::JobStarted(job));
    Options options;
    options.width = 320;
    options.height = 180;
    options.fps = 30;
    options.mp4 = false;
    options.codec = Codec::AV1;
    options.audioCodec = AudioCodec::Mp3;
    options.audioBitrate = 128000;
    options.encoderThreads = 2;
    options.kept = kept;
    ComPtr<BufferedStream> out;
    out.Attach(new BufferedStream(1000000, 0, 0, true));
    try {
        {
            Encoder encoder(options, out.Get(), 0, SvtAv1Mode::Offline, 40, true);
            for (int i = 0; i < frames; ++i) {
                history::Current().permille = static_cast<unsigned>(i * 1000 / frames);
                if (at) at(i);
                YieldToRun(encoder);
                assert(history::Current().job == job && JobOf(job).state == JS::Running && JobOf(job).reached == -1);
                assert(history::Current().permille == static_cast<unsigned>(i * 1000 / frames));
                Bytes frame(320 * 180 * 3 / 2, 128);
                for (int y = 0; y < 180; ++y)
                    for (int x = 0; x < 320; ++x) frame[static_cast<size_t>(y * 320 + x)] = static_cast<uint8_t>(16 + (x * 3 + y * 5 + i * 7) % 200);
                encoder.Audio({i * 333333LL, Bytes(1600 * 4, 0)});
                encoder.Frame(frame, i * 333333LL, 333333);
            }
            encoder.Finish();
        }
        ComPtr<IStream> made;
        Check(out->OpenMemory(&made), "open the file");
        STATSTG stat{};
        Check(made->Stat(&stat, STATFLAG_NONAME), "measure the file");
        Bytes file(static_cast<size_t>(stat.cbSize.QuadPart));
        ULONG read = 0;
        Check(made->Read(file.data(), static_cast<ULONG>(file.size()), &read), "read the file");
        assert(read == file.size() && !file.empty());
        history::JobEnded(job, true, {}, "");
        return file;
    } catch (const Stopped&) {
        out->Discard();
        history::JobStopped(job);
        if (!history::Cancelled(job)) turn.StayQueued();
        return {};
    }
}
}

namespace hostlog {
std::wstring DataDir() { return kDir; }
void Open() {}
void Write(const char*, const std::string&, const std::string& text) { gLogged += text + "\n"; }
std::string Hex(unsigned long long) { return {}; }
size_t LineCount() { return 0; }
std::string Line(size_t) { return {}; }
void OpenFile() {}
}

int main() {
    CreateDirectoryW(kDir.c_str(), nullptr);
    DeleteFileW((kDir + L"\\recordings.json").c_str());
    Clip clip;
    clip.target = kDir + L"\\clip.mkv";
    Options options;
    options.reencodeDuringRun = RunPolicy::Pause;
    const uint64_t source = history::AddSource(kPlugin, clip, options);
    history::SourceOnDisk(source, clip.target, 1);
    const auto add = [&] { return history::AddJob(source, options); };
    std::string error;
    const Bytes whole = Encode(add());

    // Paused in the middle: what waited behind it doesn't start by itself, only when asked to, and it goes on where it was.
    {
        const uint64_t first = add(), second = add();
        Bytes made, other;
        std::thread one([&] { made = Encode(first, [&](int i) { if (i == 30) assert(history::Pause(first, error)); }); });
        std::thread two([&] { other = Encode(second); });
        Until([&] { return JobOf(first).reached == 500; });
        Sleep(300);
        assert(JobOf(first).state == JS::Queued && JobOf(first).paused && !history::Busy() && history::Current().job == 0);
        assert(JobOf(second).state == JS::Queued && !history::Pause(second, error) && !error.empty());
        assert(JobOf(second).held && history::Pending().underWay == 1);
        assert(history::SwitchTo(second, error));
        two.join();
        Sleep(200);
        assert(other == whole && !JobOf(second).held && JobOf(first).paused && JobOf(first).reached == 500);
        assert(history::SwitchTo(first, error));
        one.join();
        assert(made == whole && JobOf(first).state == JS::Finished && !JobOf(first).paused && history::Current().job == 0);
        assert(gLogged.find("Re-encode paused at 50%\n") != std::string::npos && gLogged.find("Re-encode goes on at 50%") != std::string::npos);
    }
    // One asked for while another is paused starts at once; what was waiting then still waits after it.
    {
        const uint64_t first = add(), second = add();
        Bytes made, other;
        std::thread one([&] { made = Encode(first, [&](int i) { if (i == 30) assert(history::Pause(first, error)); }); });
        std::thread two([&] { other = Encode(second); });
        Until([&] { return JobOf(first).reached == 500; });
        const uint64_t added = add();
        assert(history::Busy() && !JobOf(added).held);
        assert(Encode(added) == whole);
        Sleep(200);
        assert(JobOf(first).paused && JobOf(second).state == JS::Queued && JobOf(second).held && !history::Busy());
        assert(history::SwitchTo(first, error));
        one.join();
        two.join();                 // (started one: the others follow it again)
        assert(made == whole && other == whole);
    }
    // Switched away from: it goes on by itself after the other. Paused and started again before it noticed: as if nothing was.
    {
        const uint64_t first = add(), second = add();
        Bytes made, other;
        std::thread one([&] {
            made = Encode(first, [&](int i) {
                if (i == 20) assert(history::SwitchTo(second, error));
                if (i == 40) assert(history::Pause(first, error) && history::SwitchTo(first, error));
            });
        });
        std::thread two([&] {
            other = Encode(second, [&](int i) {
                if (i == 5) Until([&] { return JobOf(first).reached == 333 && JobOf(first).state == JS::Queued && !JobOf(first).paused; });
            });
        });
        one.join();
        two.join();
        assert(made == whole && other == whole);
    }
    // Paused while a race holds it. The race over, it stays paused; with nothing paused left the others go on.
    {
        const uint64_t first = add(), second = add();
        Bytes made, other;
        std::thread one([&] { made = Encode(first, [&](int i) { if (i == 10) history::RunActive() = true; }); });
        std::thread two([&] { other = Encode(second); });
        Until([&] { return history::Current().paused.load(); });
        assert(history::Pause(first, error));
        Until([&] { return JobOf(first).reached >= 0; });
        history::RunActive() = false;
        Sleep(300);
        assert(JobOf(first).reached >= 0 && history::Current().job == 0 && !history::Current().paused);
        assert(history::Cancel(first, error));
        one.join();
        two.join();
        assert(made.empty() && other == whole && !history::Busy());
    }
    // A faster run on its map stops the one under way for good, at its next frame. Locked just in time, it goes on; once it is done
    // nothing is left to cancel.
    {
        const auto run = [&](double time) {
            Clip made = clip;
            made.map = "custom:1:Map";
            made.time = time;
            const uint64_t id = history::AddSource(kPlugin, made, options);
            history::SourceOnDisk(id, made.target, 1);
            return id;
        };
        const uint64_t slow = run(20), fast = run(19), first = history::AddJob(slow, options), second = add();
        Bytes other;
        std::thread two([&] { other = Encode(second); });
        assert(Encode(first, [&](int i) {
            if (i == 20) {
                history::CancelSlower(fast);
                assert(history::SetLocked(first, true) && history::SetLocked(first, false));
            }
            if (i == 40) history::CancelSlower(fast);
            assert(i <= 40);
        }).empty());
        two.join();
        assert(other == whole && history::Cancelled(first) && history::Jobs(slow).empty() && history::TakeDropped(slow) == options.deleteOriginal);
        const uint64_t last = history::AddJob(slow, options);
        assert(Encode(last, [&](int i) { if (i == kFrames - 1) return; }) == whole);
        history::CancelSlower(fast);
        assert(JobOf(last).state == JS::Finished && !history::Busy());
    }
    // Memory running short: the try is given up, the job keeps its place and is still paused.
    {
        const uint64_t first = add(), second = add();
        Bytes made;
        std::thread one([&] { made = Encode(first, [&](int i) { if (i == 10) assert(history::Pause(first, error)); }); });
        Until([&] { return JobOf(first).reached >= 0; });
        history::LetGoOfMemory();
        one.join();
        assert(made.empty() && JobOf(first).state == JS::Queued && JobOf(first).paused && JobOf(first).reached == -1);
        assert(!history::Busy() && !history::Pending().underWay);       // nothing to lose by closing the game
        // Paused in the next session too, and what waited behind it still waits.
        history::ReloadForTest();
        assert((history::TakeUnfinished(kPlugin) == std::vector<uint64_t>{first, second}));
        assert(JobOf(first).paused && JobOf(second).held && !history::Busy());
        assert(history::SwitchTo(first, error) && !JobOf(second).held && history::Busy());
        assert(Encode(first) == whole && Encode(second) == whole);
    }
    // The game closes: the one under way stands still, nothing else starts, also what is asked for now. It stays open: on it goes.
    {
        const uint64_t first = add();
        Bytes made;
        std::thread one([&] { made = Encode(first, [&](int i) { if (i == 10) history::StopForClosing(); }); });
        Until([&] { return JobOf(first).reached >= 0; });
        const uint64_t second = add();
        Bytes other;
        std::thread two([&] { other = Encode(second); });
        Sleep(200);
        assert(!history::Running() && JobOf(first).state == JS::Queued && !JobOf(first).paused && JobOf(second).state == JS::Queued);
        history::Resume();
        one.join();
        two.join();
        assert(made == whole && other == whole);
    }
    // The game closes for good: the next session's encoder goes on after the frames that were finished, also after a second time.
    {
        const std::wstring path = kDir + L"\\clip.frames";
        DeleteFileW(path.c_str());
        constexpr int kLong = 260;
        const uint64_t job = add();
        std::vector<int64_t> last;
        for (const int stopAt : {kLong - 60, kLong - 10}) {
            const auto kept = last.empty() ? KeepFrames(job, path, "key") : std::make_shared<KeptFrames>(path, "key");
            assert(kept->Last() == (last.empty() ? -1 : last.back()));
            assert(Encode(job, [&](int i) { if (i == stopAt) { Sleep(3000); throw Stopped{}; } }, kept, kLong).empty());
            last.push_back(kept->Last());
            std::printf("closed before frame %d: %lld ms are kept\n", stopAt, static_cast<long long>(kept->Last() / 10000));
            if (last.size() == 1) assert(history::SaveEverything(error) && KeptFrames(path, "key").Last() == last[0]);
            assert(kept->Save() == static_cast<size_t>(kept->Last() / 333333 + 1));
        }
        assert(last[0] > 0 && last[1] >= last[0] && last[1] < (kLong - 1) * 333333LL);
        assert(KeptFrames(path, "another").Last() == -1);
        // A torn end costs only the frame it is in.
        {
            const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER end{};
            end.QuadPart = -3;
            assert(SetFilePointerEx(file, end, nullptr, FILE_END) && SetEndOfFile(file));
            CloseHandle(file);
            assert(KeptFrames(path, "key").Last() == last[1] - 333333);
        }
        const auto kept = std::make_shared<KeptFrames>(path, "key");
        const Bytes file = Encode(job, {}, kept, kLong);
        assert(!file.empty() && kept->Last() == (kLong - 1) * 333333LL);
        for (const auto& [name, bytes] : {std::pair{L"\\resumed.mkv", &file}}) {
            FILE* out = _wfopen((kDir + name).c_str(), L"wb");
            std::fwrite(bytes->data(), 1, bytes->size(), out);
            std::fclose(out);
        }
        ForgetKeptFrames(job, path);
        assert(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES);
    }
    std::printf("reencode_pause_test: paused, switched away from and cancelled in the middle of an encode (%zu bytes): ok\n", whole.size());
    return 0;
}
