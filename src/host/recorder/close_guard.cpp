#include "close_guard.hpp"

#include <commctrl.h>

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffered_stream.hpp"
#include "../game.hpp"
#include "gamebutton.hpp"
#include "history.hpp"
#include "../log.hpp"
#include "recording.hpp"
#include "../sandbox.hpp"

namespace closeguard {
namespace {
namespace history = recording::history;

using PostQuitMessageFn = void(WINAPI*)(int);
PostQuitMessageFn gPostQuitMessage = nullptr;
bool gAsking = false, gAnswered = false;        // answered: the game is closing, with everything settled
bool gQuitClicked = false;                      // the main menu's quit, kept from the game: asked about in the next frame
HWND gClosing = nullptr;                        // the window to close once the re-encodes are done
ULONGLONG gLastFrame = 0;
bool gWasRacing = false;                        // while gClosing: a race was on in the last frame
bool gHolding = false, gStopHolding = false;    // OnQuit is waiting for the re-encodes; the player closed the window again
DWORD gGameThread = 0;
Choice (*gTestAnswer)(const Question&) = nullptr;

// A test copy nobody plays in is closed by its tools, and a question would leave it hanging.
bool Unattended() { return sandbox::On() && !sandbox::Interactive(); }

// The pointer is hidden and held in the window during a race: shown and free while a question is up.
class FreePointer {
public:
    FreePointer() {
        ClipCursor(nullptr);
        ReleaseCapture();
        do ++shown_;
        while (ShowCursor(TRUE) < 0);
    }
    ~FreePointer() {
        while (shown_-- > 0) ShowCursor(FALSE);
    }
    FreePointer(const FreePointer&) = delete;
    FreePointer& operator=(const FreePointer&) = delete;
private:
    int shown_ = 0;
};
constexpr const wchar_t* kTitle = L"Ballest PB recorder";
// Version 6 of the common controls, which the game's manifest asks for; the older one has no such dialog.
using TaskDialogFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);

void Tell(HWND window, const std::string& text) {
    if (gTestAnswer) return;
    const FreePointer pointer;
    MessageBoxW(window, history::Wide(text).c_str(), kTitle, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
}

HRESULT CALLBACK OnDialog(HWND dialog, UINT message, WPARAM, LPARAM, LONG_PTR) {
    if (message == TDN_CREATED) {
        SetWindowPos(dialog, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(dialog);
    }
    return S_OK;
}

Choice Ask(HWND window, const Question& q) {
    if (gTestAnswer) return gTestAnswer(q);
    const FreePointer pointer;
    struct Button {
        Choice choice;
        const wchar_t* label;
    };
    std::vector<Button> buttons;
    if (q.finish) buttons.push_back({Choice::Finish, L"Finish first, then close the game"});
    buttons.push_back({Choice::Close, q.finish ? L"Close now" : L"Close and lose it"});
    if (q.cancel) buttons.push_back({Choice::Cancel, L"Back to the game"});
    constexpr int kFirst = 100;
    std::vector<TASKDIALOG_BUTTON> shown;
    for (size_t i = 0; i < buttons.size(); ++i) shown.push_back({kFirst + static_cast<int>(i), buttons[i].label});
    const std::wstring title = history::Wide(q.title), text = history::Wide(q.text);
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof config;
    config.hwndParent = window;
    config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW | (q.cancel ? TDF_ALLOW_DIALOG_CANCELLATION : 0);
    config.pszWindowTitle = kTitle;
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = title.c_str();
    config.pszContent = text.c_str();
    config.cButtons = static_cast<UINT>(shown.size());
    config.pButtons = shown.data();
    config.nDefaultButton = kFirst + (q.finish ? 0 : static_cast<int>(buttons.size()) - 1);
    config.pfCallback = &OnDialog;
    const HMODULE controls = LoadLibraryW(L"comctl32.dll");
    const auto dialog = controls ? reinterpret_cast<TaskDialogFn>(GetProcAddress(controls, "TaskDialogIndirect")) : nullptr;
    int pressed = 0;
    if (dialog && SUCCEEDED(dialog(&config, &pressed, nullptr, nullptr))) {
        const size_t index = static_cast<size_t>(pressed - kFirst);
        if (pressed >= kFirst && index < buttons.size()) return buttons[index].choice;
        return q.cancel ? Choice::Cancel : buttons.front().choice;
    }
    // The first choice as Yes, the last way of closing as No.
    const Choice yes = buttons.front().choice;
    const std::wstring what = yes == Choice::Finish ? L"Finish first, then close the game?" : L"Close now?";
    const UINT kind = yes == Choice::Close ? (q.cancel ? MB_OKCANCEL : MB_OK) : (q.cancel ? MB_YESNOCANCEL : MB_YESNO);
    switch (MessageBoxW(window, (title + L"\n\n" + text + L"\n\n" + what).c_str(), kTitle,
                        kind | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST)) {
        case IDYES: case IDOK: return yes;
        case IDNO: return Choice::Close;
        default: return q.cancel ? Choice::Cancel : yes;
    }
}

// Handles the thread's window messages until `done`, so its window doesn't seem to hang. A quit among them is kept for
// the game.
void PumpUntil(const std::function<bool()>& done) {
    bool quit = false;
    int code = 0;
    while (!done()) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit = true;
                code = static_cast<int>(message.wParam);
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (quit && gPostQuitMessage) gPostQuitMessage(code);
    else if (quit) PostQuitMessage(code);
}

std::string Size(uint64_t bytes) {
    char text[32];
    if (bytes >= 1000000000) std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(bytes) / 1e9);
    else std::snprintf(text, sizeof text, "%llu MB", static_cast<unsigned long long>((bytes + 999999) / 1000000));
    return text;
}

// The window shown while the game waits for the disk. It has nothing to press and goes away by itself.
struct Saving {
    const std::atomic<bool>& done;
    uint64_t before;
};
constexpr int kSavingButton = 100;
HRESULT CALLBACK OnSaving(HWND dialog, UINT message, WPARAM w, LPARAM l, LONG_PTR data) {
    const Saving& saving = *reinterpret_cast<const Saving*>(data);
    if (message == TDN_CREATED) {
        SendMessageW(dialog, TDM_ENABLE_BUTTON, kSavingButton, FALSE);
        SendMessageW(dialog, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
    }
    if (message == TDN_TIMER) {
        if (saving.done) {
            SendMessageW(dialog, TDM_ENABLE_BUTTON, kSavingButton, TRUE);
            SendMessageW(dialog, TDM_CLICK_BUTTON, kSavingButton, 0);
        } else {
            const std::wstring text = history::Wide("Written so far: " + Size(recording::gBytesToDisk - saving.before));
            SendMessageW(dialog, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text.c_str()));
        }
    }
    if (message == TDN_BUTTON_CLICKED) return saving.done ? S_OK : S_FALSE;
    return OnDialog(dialog, message, w, l, 0);
}
void ShowSaving(const std::atomic<bool>& done, uint64_t before) {
    const HMODULE controls = LoadLibraryW(L"comctl32.dll");
    const auto show = controls ? reinterpret_cast<TaskDialogFn>(GetProcAddress(controls, "TaskDialogIndirect")) : nullptr;
    if (!show) return;
    const FreePointer pointer;
    const Saving saving{done, before};
    const TASKDIALOG_BUTTON button{kSavingButton, L"Saving..."};
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof config;
    config.hwndParent = static_cast<HWND>(game::WindowHandle());
    config.dwFlags = TDF_CALLBACK_TIMER | TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.pszWindowTitle = kTitle;
    config.pszMainInstruction = L"Saving the source recording to disk before the game closes";
    config.pszContent = L" ";
    config.cButtons = 1;
    config.pButtons = &button;
    config.pfCallback = &OnSaving;
    config.lpCallbackData = reinterpret_cast<LONG_PTR>(&saving);
    show(&config, nullptr, nullptr, nullptr);
}

// Puts on disk what is not there yet: sources only in memory or still being written, a run that just ended, and the tries
// of re-encodes. A long recording takes a while: as long as its disk takes it, it is waited for.
bool SaveAll(std::string& error) {
    recording::EndClip();
    std::atomic<bool> done{false};
    bool ok = false;
    const uint64_t before = recording::gBytesToDisk;
    std::thread saving([&] {
        uint64_t written = before;
        ULONGLONG deadline = GetTickCount64() + 60000;
        while (recording::ClipHandover() && GetTickCount64() < deadline) {
            Sleep(20);
            if (const uint64_t now = recording::gBytesToDisk; now != written) {
                written = now;
                deadline = GetTickCount64() + 60000;
            }
        }
        ok = history::SaveEverything(error);
        done = true;
    });
    const ULONGLONG quick = GetTickCount64() + 700;
    PumpUntil([&] { return done || (!gTestAnswer && !Unattended() && GetTickCount64() > quick); });
    if (!done) ShowSaving(done, before);
    PumpUntil([&] { return done.load(); });
    saving.join();
    return ok;
}

std::string Progress() {
    const history::Progress& now = history::Current();
    if (!now.job) return "";
    std::string text = std::to_string(now.permille / 10) + "%";
    if (now.parts > 1) text += " of part " + std::to_string(now.part) + "/" + std::to_string(now.parts);
    if (now.attempt > 1) text += ", try " + std::to_string(now.attempt);
    return text;
}

std::string Count(unsigned n, const char* one, const char* more) { return std::to_string(n) + (n == 1 ? one : more); }

struct State {
    history::Unfinished left;
    bool clip = false;
    bool Unsaved() const { return left.unsaved || clip; }
    bool Encoding() const { return left.running || left.queued; }
    bool Any() const { return Unsaved() || Encoding(); }
};
State Now() { return {history::Pending(), recording::ClipUnfinished()}; }

Question About(const State& s, bool cancel) {
    Question q;
    q.finish = s.Encoding();
    q.cancel = cancel;
    if (s.left.running) {
        q.title = "A re-encode is in progress";
        if (const std::string progress = Progress(); !progress.empty()) q.title += " (" + progress + ")";
        if (s.left.queued) q.title += ", " + Count(s.left.queued, " is", " are") + " waiting";
    } else if (s.left.reached >= 0) {
        q.title = "A re-encode is paused (" + std::to_string(s.left.reached / 10) + "%)";
        if (s.left.queued > 1) q.title += ", " + Count(s.left.queued - 1, " more is", " more are") + " waiting";
    } else if (s.left.queued) q.title = Count(s.left.queued, " re-encode is", " re-encodes are") + " waiting";
    q.text = cancel ? "Finish first: the game stays open and closes by itself when the re-encoding is done."
                     : "Finish first: the game's window stands still until the re-encoding is done. Close it again to stop waiting.";
    q.text += "\nClose now: re-encoding goes on the next time you start the game.";
    if (s.left.running || s.left.reached >= 0)
        q.text += s.left.running && s.left.reached < 0 ? " Only the try it is making now is started over."
                                                       : " Only the tries under way, also of paused ones, are started over.";
    if (s.Unsaved()) {
        // Written, being written, or only in memory: whatever the re-encodes are doing.
        const history::Unfinished& left = s.left;
        q.text += left.unsaved + (s.clip ? 1u : 0u) > 1 ? "\nThe source recordings are" : "\nThe source recording is";
        if (left.unsaved > left.writing && left.bytes) q.text += " only in memory (" + Size(left.bytes) + ") and";
        else if (left.writing) q.text += " still being written and";
        q.text += " saved to disk first; the game closes once that is done.";
    }
    return q;
}

void StopClosing(const char* why) {
    if (!gClosing) return;
    gClosing = nullptr;
    history::FinishingUp() = false;
    hostlog::Info(std::string("recording: the game no longer closes by itself: ") + why);
}

// Before the engine's exit goes through. It can't be called off here, only held.
void WINAPI OnQuit(int code) {
    if (!gAnswered && !gAsking && GetCurrentThreadId() == gGameThread && !Unattended()) {
        gAsking = gAnswered = true;
        const State s = Now();
        if (s.Any()) {
            const auto window = static_cast<HWND>(game::WindowHandle());
            hostlog::Info("recording: the game is quitting with a recording or re-encode unfinished");
            const Choice choice = s.Encoding() ? Ask(window, About(s, false)) : Choice::Close;
            if (choice == Choice::Finish) {
                recording::EndClip();
                history::FinishUp();
                gHolding = true;
                gStopHolding = false;
                std::string title;
                PumpUntil([&] {
                    const std::string next = "Ballest: finishing the re-encode " + Progress();
                    if (next != title && window) SetWindowTextW(window, history::Wide(title = next).c_str());
                    return gStopHolding || (!Now().Encoding() && !recording::ClipHandover());
                });
                gHolding = false;
            }
            std::string error;
            if (!SaveAll(error))
                Tell(window, "The recording could not be saved: " + error);
        }
        gAsking = false;
    }
    history::ClosingNormally();
    gPostQuitMessage(code);
}

bool OnGameButton(eng::Obj button) {
    // (Without frames, after a fault in the host, nobody would act on a click kept from the game.)
    if (GetTickCount64() - gLastFrame > 1000) return false;
    if (gAsking || gAnswered || Unattended() || !game::WindowHandle() || !Now().Any() || !gamebutton::IsMainMenuQuit(button)) return false;
    gQuitClicked = true;
    return true;
}

// The game was told to close when the re-encodes are done.
void CloseWhenDone() {
    if (!IsWindow(gClosing)) return StopClosing("its window is gone");
    const bool racing = history::RunActive();
    if (racing && !gWasRacing) return StopClosing("a race began");
    gWasRacing = racing;
    const State s = Now();
    if (s.Encoding() || s.clip) return;
    const HWND window = gClosing;
    std::string error;
    gAsking = true;
    const bool saved = !s.left.unsaved || SaveAll(error);
    gAsking = false;
    if (!saved) {
        StopClosing("a recording could not be saved");
        return Tell(window, "The game stays open: the recording could not be saved: " + error);
    }
    hostlog::Info("recording: the re-encodes are done; closing the game");
    gClosing = nullptr;
    gAnswered = true;
    history::ClosingNormally();
    PostMessageW(window, WM_CLOSE, 0, 0);
}
}

void Frame() {
    if (!history::Used()) return;
    gLastFrame = GetTickCount64();
    static bool tried = false;
    if (!tried) {
        tried = true;
        gGameThread = GetCurrentThreadId();
        gamebutton::OnClick(&OnGameButton);
        if (!sandbox::ReplaceImport("USER32.dll", "PostQuitMessage", reinterpret_cast<void*>(&OnQuit),
                                    reinterpret_cast<void**>(&gPostQuitMessage)))
            hostlog::Warn("recording: the game's quit can't be watched; quitting other than from the main menu or by closing the window won't ask");
    }
    gamebutton::Watch();
    if (gQuitClicked) {
        gQuitClicked = false;
        // The click was kept from the game, so the window is closed in its place.
        if (const auto window = static_cast<HWND>(game::WindowHandle()); window && !KeepOpen(window)) PostMessageW(window, WM_CLOSE, 0, 0);
    }
    if (gClosing) CloseWhenDone();
}

bool KeepOpen(HWND window) {
    if (gHolding) gStopHolding = true;
    if (gAsking) return true;           // a second click while the question is up
    if (gAnswered || Unattended()) return false;
    const State s = Now();
    gAsking = true;
    bool keep = false;
    if (s.Any()) {
        const Choice choice = s.Encoding() ? Ask(window, About(s, true)) : Choice::Close;
        keep = choice == Choice::Cancel || choice == Choice::Finish;
        std::string error;
        if (choice == Choice::Cancel) StopClosing("the player went back to it");
        if (choice == Choice::Finish && !gClosing) {
            gClosing = window;
            gWasRacing = history::RunActive();
            history::FinishUp();
            hostlog::Info("recording: the game closes by itself once the re-encodes are done");
        }
        if (choice == Choice::Close && !SaveAll(error)) {
            Question lost;
            lost.title = "The recording could not be saved";
            lost.text = error + "\n\nClosing now loses it.";
            keep = Ask(window, lost) != Choice::Close;
        }
    }
    gAsking = false;
    if (keep) return true;
    gAnswered = true;
    gClosing = nullptr;
    history::ClosingNormally();
    return false;
}

// (Also while a question is up or the game is held: Windows doesn't wait for those.)
void SessionAsked(HWND window) {
    if (!history::Used() || !Now().Any()) return;
    const bool asking = std::exchange(gAsking, true);
    // Windows shows the reason and waits; without one it ends a game that takes more than a few seconds.
    ShutdownBlockReasonCreate(window, L"Saving the source recording to disk");
    std::string error;
    if (!SaveAll(error)) hostlog::Warn("recording: a recording could not be saved before Windows closes: " + error);
    ShutdownBlockReasonDestroy(window);
    gAsking = asking;
}

void SessionEnding() {
    if (!history::Used()) return;
    std::string error;
    if (Now().Unsaved() && !SaveAll(error)) hostlog::Warn("recording: a recording could not be saved before Windows closed: " + error);
    history::ClosingNormally();
}

std::string Closing() {
    if (!gClosing) return "";
    const std::string progress = Progress();
    return "closing after the re-encode" + (progress.empty() ? "" : " (" + progress + ")");
}

void AnswerForTest(Choice (*answer)(const Question&)) { gTestAnswer = answer; }
void ResetForTest() { gAnswered = false; }
}
