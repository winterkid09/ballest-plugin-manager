#include "close_guard.hpp"

#include <commctrl.h>

#include <atomic>
#include <functional>
#include <iterator>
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
bool gQuitClicked = false;                      // the main menu's quit, kept from the game: seen to in the next frame
ULONGLONG gLastFrame = 0;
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
    constexpr int kClose = 100, kStay = 101;
    const TASKDIALOG_BUTTON shown[] = {{kClose, L"Close and lose it"}, {kStay, L"Back to the game"}};
    const std::wstring title = history::Wide(q.title), text = history::Wide(q.text);
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof config;
    config.hwndParent = window;
    config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION;
    config.pszWindowTitle = kTitle;
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = title.c_str();
    config.pszContent = text.c_str();
    config.cButtons = static_cast<UINT>(std::size(shown));
    config.pButtons = shown;
    config.nDefaultButton = kStay;
    config.pfCallback = &OnDialog;
    const HMODULE controls = LoadLibraryW(L"comctl32.dll");
    const auto dialog = controls ? reinterpret_cast<TaskDialogFn>(GetProcAddress(controls, "TaskDialogIndirect")) : nullptr;
    int pressed = 0;
    if (dialog && SUCCEEDED(dialog(&config, &pressed, nullptr, nullptr))) return pressed == kClose ? Choice::Close : Choice::Cancel;
    return MessageBoxW(window, (title + L"\n\n" + text + L"\n\nClose now?").c_str(), kTitle,
                       MB_OKCANCEL | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST) == IDOK ? Choice::Close : Choice::Cancel;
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

bool Unfinished() {
    const history::Unfinished left = history::Pending();
    return left.unsaved || left.underWay || recording::ClipUnfinished();
}

// The re-encode under way stands still, so that it isn't stopped in the middle of writing something and counts as closed
// normally; then everything goes to disk. One in the middle of something that can't be left takes a moment.
constexpr ULONGLONG kStandStillMs = 5000;
bool Settle(std::string& error) {
    history::StopForClosing();
    const ULONGLONG deadline = GetTickCount64() + kStandStillMs;
    PumpUntil([&] { return !history::Running() || GetTickCount64() > deadline; });
    if (history::Running()) hostlog::Info("recording: the re-encode did not stand still in time; it starts its file again at the next start");
    return SaveAll(error);
}

// Before the engine's exit goes through. It can't be called off here, only held.
void WINAPI OnQuit(int code) {
    if (!gAnswered && !gAsking && GetCurrentThreadId() == gGameThread && !Unattended()) {
        gAsking = gAnswered = true;
        if (Unfinished()) {
            hostlog::Info("recording: the game is quitting with a recording or re-encode unfinished");
            std::string error;
            if (!Settle(error)) Tell(static_cast<HWND>(game::WindowHandle()), "The recording could not be saved: " + error);
        }
        gAsking = false;
    }
    history::ClosingNormally();
    gPostQuitMessage(code);
}

bool OnGameButton(eng::Obj button) {
    // (Without frames, after a fault in the host, nobody would act on a click kept from the game.)
    if (GetTickCount64() - gLastFrame > 1000) return false;
    if (gAsking || gAnswered || Unattended() || !game::WindowHandle() || !Unfinished() || !gamebutton::IsMainMenuQuit(button)) return false;
    gQuitClicked = true;
    return true;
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
            hostlog::Warn("recording: the game's quit can't be watched; quitting other than from the main menu or by closing the window may lose a recording");
    }
    gamebutton::Watch();
    if (gQuitClicked) {
        gQuitClicked = false;
        // The click was kept from the game, so the window is closed in its place.
        if (const auto window = static_cast<HWND>(game::WindowHandle()); window && !KeepOpen(window)) PostMessageW(window, WM_CLOSE, 0, 0);
    }
}

bool KeepOpen(HWND window) {
    if (gAsking) return true;           // a second click meanwhile
    if (gAnswered || Unattended()) return false;
    gAsking = true;
    bool keep = false;
    if (std::string error; Unfinished() && !Settle(error)) {
        keep = Ask(window, {"The recording could not be saved", error + "\n\nClosing now loses it."}) != Choice::Close;
        if (keep) history::Resume();
    }
    gAsking = false;
    if (keep) return true;
    gAnswered = true;
    history::ClosingNormally();
    return false;
}

// (Also while a question is up: Windows doesn't wait for those.)
void SessionAsked(HWND window) {
    if (!history::Used() || !Unfinished()) return;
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
    if (Unfinished() && !SaveAll(error)) hostlog::Warn("recording: a recording could not be saved before Windows closed: " + error);
    history::ClosingNormally();
}

void AnswerForTest(Choice (*answer)(const Question&)) { gTestAnswer = answer; }
void ResetForTest() { gAnswered = false; }
}
