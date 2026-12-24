#undef NDEBUG
// What closing the game does while a re-encode is under way: the question's choices, waiting for the re-encodes and then
// closing by itself, and what calls that off. The game's own quit button and the dialog itself need the game.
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
int gQuestions = 0, gCloses = 0;
Choice Answer(const closeguard::Question& q) {
    gAsked = q;
    ++gQuestions;
    return gAnswer;
}
LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message != WM_CLOSE) return DefWindowProcW(window, message, w, l);
    if (!closeguard::KeepOpen(window)) ++gCloses;
    return 0;
}
void Messages() {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
}
bool Keep(HWND window, Choice answer) {
    gAnswer = answer;
    return closeguard::KeepOpen(window);
}
void Tick() {
    closeguard::Frame();
    Messages();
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
    history::JobStarted(first);
    history::Progress& now = history::Current();
    now.job = first;
    now.part = 2;
    now.parts = 3;
    now.permille = 437;

    // Back to the game: nothing changes.
    assert(Keep(window, Choice::Cancel));
    assert(gAsked.finish && gAsked.cancel && gAsked.title.find("43% of part 2/3") != std::string::npos);
    assert(gAsked.title.find("1 is waiting") != std::string::npos);
    assert(closeguard::Closing().empty() && !history::FinishingUp());

    // Finish first, in the middle of a race: the re-encode goes on through it.
    history::RunActive() = true;
    assert(history::MakeWay());
    assert(Keep(window, Choice::Finish) && !history::MakeWay());
    assert(closeguard::Closing().find("43%") != std::string::npos);
    Tick();
    assert(!closeguard::Closing().empty() && !gCloses);
    // That race ending changes nothing; one started after it calls the closing off.
    history::RunActive() = false;
    Tick();
    assert(!closeguard::Closing().empty());
    history::RunActive() = true;
    Tick();
    assert(closeguard::Closing().empty() && history::MakeWay());
    history::RunActive() = false;

    // Asked for again and then taken back.
    assert(Keep(window, Choice::Finish) && Keep(window, Choice::Finish) && !closeguard::Closing().empty());
    assert(Keep(window, Choice::Cancel) && closeguard::Closing().empty() && !history::FinishingUp());

    // A recording that is still being saved: the question says that it is safe.
    const uint64_t unsaved = history::AddSource("test", clip, Options{});
    assert(Keep(window, Choice::Cancel));
    assert(gAsked.finish && gAsked.text.find("saved to disk first") != std::string::npos);
    history::SourceOnDisk(unsaved, clip.target, 1);

    // Waits for every re-encode, then closes once, without another question.
    assert(Keep(window, Choice::Finish));
    history::JobEnded(first, true, {}, "");
    now.job = 0;
    Tick();
    assert(!gCloses && closeguard::Closing() == "closing after the re-encode");
    history::JobEnded(second, false, {}, "failed");
    const int questions = gQuestions;
    Tick();
    Tick();
    assert(gCloses == 1 && gQuestions == questions && closeguard::Closing().empty());

    // With no re-encode at all, a recording being written holds the closing up until it is there, without a question.
    closeguard::ResetForTest();
    const uint64_t slow = history::AddSource("test", clip, Options{});
    assert(history::Pending().writing == 1);
    std::thread disk([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        history::SourceOnDisk(slow, clip.target, 1);
    });
    assert(!Keep(window, Choice::Cancel) && gQuestions == questions && !history::Pending().unsaved);
    disk.join();
    // Closing in the middle of a re-encode, its source only in memory: both the question and the disk know.
    closeguard::ResetForTest();
    DeleteFileW((kDir + L"\\held.mkv").c_str());
    clip.target = kDir + L"\\held.mkv";
    const uint64_t held = history::AddSource("test", clip, Options{});
    Microsoft::WRL::ComPtr<IStream> memory;
    assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)) && SUCCEEDED(memory->Write("the source", 10, nullptr)));
    history::Hold(held, memory.Get());
    history::JobStarted(history::AddJob(held, Options{}));
    assert(Keep(window, Choice::Cancel) && gAsked.text.find("only in memory (1 MB)") != std::string::npos);
    assert(GetFileAttributesW(clip.target.c_str()) == INVALID_FILE_ATTRIBUTES);     // staying writes nothing
    assert(!Keep(window, Choice::Close) && GetFileAttributesW(clip.target.c_str()) != INVALID_FILE_ATTRIBUTES);
    std::puts("close_guard_test: choices, waiting for re-encodes, a race calling it off, closing once, sources in memory or being written: ok");
    return 0;
}
