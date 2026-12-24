// Keeps the recorder's unfinished work safe when the game closes. A source recording that is only in memory, or still
// being written, is on disk before the game goes, whether or not a re-encode is running: without asking, and with a window
// that says so when it takes a while. A re-encode under way (it goes on at the next start, after the last finished try) is asked about: the player
// can let the re-encodes finish first: the game stays open and closes by itself when they are done. Game thread only.
//
// Closing the window (its x, Alt+F4, the taskbar) and the main menu's quit entry can be called off. Any other way the
// game quits can't: by the time Windows is told (PostQuitMessage), the engine has already set its exit flag (read in the
// 5.8 exe). There the game can only be held, with its window still, until the re-encodes are done.
#pragma once
#include <windows.h>

#include <string>

namespace closeguard {
void Frame();                   // watches for the game's quits from the first recording on, and closes the game when due
bool KeepOpen(HWND window);     // on the window's WM_CLOSE: true when the game is not to close (now)
std::string Closing();          // "closing after the re-encode (43%)" while the game waits to close by itself, else ""

void SessionAsked(HWND window); // Windows asks if it may shut down: holds it up while a recording is saved
void SessionEnding();           // Windows is shutting down or the user signs out: saves without asking

enum class Choice { Cancel, Finish, Close };
struct Question {
    std::string title, text;
    bool finish = false;        // re-encodes can be waited for
    bool cancel = true;         // the closing can be called off
};
// Tests: answers in the player's place.
void AnswerForTest(Choice (*answer)(const Question&));
void ResetForTest();            // the game did not close after all
}
