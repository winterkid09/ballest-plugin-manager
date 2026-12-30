#undef NDEBUG
// Closing the game with a re-encode under way, or a source not on disk yet: no question, the re-encode stands still, the source
// is saved, and only one that can't be is asked about. The game's own quit button and the dialog itself need the game.
#include "../../src/host/recorder/close_guard.hpp"
#include "../../src/host/recorder/history.hpp"
#include "../../src/host/log.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

#include <wrl/client.h>

namespace {
using namespace recording;
namespace history = recording::history;
using closeguard::Choice;
const std::wstring kDir = L"build\\close-guard-test";

Choice gAnswer = Choice::Cancel;
closeguard::Question gAsked;
int gQuestions = 0;
Choice Answer(const closeguard::Question& q) {
    gAsked = q;
    ++gQuestions;
    return gAnswer;
}
LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    return DefWindowProcW(window, message, w, l);
}
bool Keep(HWND window, Choice answer) {
    gAnswer = answer;
    return closeguard::KeepOpen(window);
}
}

namespace hostlog {
std::wstring DataDir() { return kDir; }
void Open() {}
void Write(const char*, const std::string&, const std::string&) {}
std::string Hex(unsigned long long) { return {}; }
size_t LineCount() { return 0; }
std::string Line(size_t) { return {}; }
void OpenFile() {}
}

int main() {
    CreateDirectoryW(kDir.c_str(), nullptr);
    DeleteFileW((kDir + L"\\recordings.json").c_str());
    WNDCLASSW cls{};
    cls.lpfnWndProc = &Proc;
    cls.lpszClassName = L"CloseGuardTest";
    assert(RegisterClassW(&cls));
    const HWND window = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 10, 10, HWND_MESSAGE, nullptr, nullptr, nullptr);
    assert(window);
    closeguard::AnswerForTest(&Answer);

    Clip clip;
    clip.track = "Park";
    clip.time = 27.184;
    clip.target = kDir + L"\\a.mkv";
    const uint64_t source = history::AddSource("test", clip, Options{});
    history::SourceOnDisk(source, clip.target, 1);
    const uint64_t first = history::AddJob(source, Options{}), second = history::AddJob(source, Options{});
    using JS = history::JobState;
    const auto job = [](uint64_t id) {
        history::Job found;
        assert(history::FindJob(id, found));
        return found;
    };

    // In the middle of a re-encode, another one waiting: it stands still, neither goes on, and the game closes unasked.
    bool resumed = false;
    std::thread encoding([&] {
        history::Turn turn(first);
        assert(history::JobStarted(first));
        history::Current().permille = 437;
        while (history::Current().stop != first) Sleep(5);
        resumed = turn.GiveWay();
        history::JobEnded(first, true, {}, "");
    });
    while (job(first).state != JS::Running) Sleep(5);
    assert(history::Pending().underWay == 1);
    assert(!Keep(window, Choice::Cancel) && !gQuestions);
    assert(!history::Running() && job(first).state == JS::Queued && job(first).reached == 437 && !job(first).paused);
    assert(job(second).state == JS::Queued && !resumed);
    // (the game did not close after all)
    closeguard::ResetForTest();
    history::Resume();
    encoding.join();
    assert(resumed && job(first).state == JS::Finished);
    assert(history::Cancel(second, gAsked.text));

    // A recording being written holds the closing up until it is there, without a question.
    const uint64_t slow = history::AddSource("test", clip, Options{});
    assert(history::Pending().unsaved == 1);
    std::thread disk([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        history::SourceOnDisk(slow, clip.target, 1);
    });
    assert(!Keep(window, Choice::Cancel) && !gQuestions && !history::Pending().unsaved);
    disk.join();

    // A source only in memory is saved. One that can't be is asked about, and the game can stay open.
    const auto hold = [&](const std::wstring& target) {
        closeguard::ResetForTest();
        history::Resume();
        clip.target = target;
        const uint64_t held = history::AddSource("test", clip, Options{});
        Microsoft::WRL::ComPtr<IStream> memory;
        assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)) && SUCCEEDED(memory->Write("the source", 10, nullptr)));
        history::Hold(held, memory.Get());
    };
    DeleteFileW((kDir + L"\\held.mkv").c_str());
    hold(kDir + L"\\held.mkv");
    assert(!Keep(window, Choice::Cancel) && !gQuestions && GetFileAttributesW(clip.target.c_str()) != INVALID_FILE_ATTRIBUTES);
    hold(kDir + L"\\not there\\nor there\\held.mkv");
    assert(Keep(window, Choice::Cancel) && gQuestions == 1 && gAsked.text.find("loses it") != std::string::npos);
    const uint64_t after = history::AddJob(source, Options{});      // the game stays open: re-encodes run again
    assert(history::Busy());
    history::Drop(after, "");
    assert(!Keep(window, Choice::Close) && gQuestions == 2);
    std::puts("close_guard_test: closes unasked with a re-encode standing still and its sources saved, asks only about one that can't be: ok");
    return 0;
}
