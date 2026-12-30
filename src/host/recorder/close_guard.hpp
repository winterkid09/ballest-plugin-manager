// Keeps the recorder's unfinished work safe when the game closes, without asking. A source recording that is only in memory,
// or still being written, is on disk before the game goes, with a window that says so when it takes a while. A re-encode
// under way stands still first, and goes on by itself at the next start after the last finished try (one the player paused
// stays paused). Only when a recording can't be saved is the player asked whether to lose it. Game thread only.
//
// Closing the window (its x, Alt+F4, the taskbar) and the main menu's quit entry can be called off. Any other way the
// game quits can't: by the time Windows is told (PostQuitMessage), the engine has already set its exit flag (read in the
// 5.8 exe). There the game can only be held, with its window still, until everything is on disk.
#pragma once
#include <windows.h>

#include <string>

namespace closeguard {
void Frame();                   // watches for the game's quits from the first recording on
bool KeepOpen(HWND window);     // on the window's WM_CLOSE: true when the game is not to close (now)

void SessionAsked(HWND window); // Windows asks if it may shut down: holds it up while a recording is saved
void SessionEnding();           // Windows is shutting down or the user signs out: saves without asking

enum class Choice { Cancel, Close };
struct Question {
    std::string title, text;
};
// Tests: answers in the player's place.
void AnswerForTest(Choice (*answer)(const Question&));
void ResetForTest();            // the game did not close after all
}
