#pragma once
#include <string>

// The recorder's status: a small picture and a one-word line ("ready", "recording", "saving clip", "warning" or "not recording") while a
// recorder is enabled. Red: it cannot record. Yellow: it records at a lower resolution than asked, or its encoder cannot
// keep up. Active: an attempt is being captured. Ready: enabled, healthy and idle. The actual reason behind
// "warning"/"not recording" is never shown here (it goes to the debug log instead).
// It is in the header of the recorder plugin's menu (UI::Window.ShowRecorderStatus). While that menu is collapsed, or there
// is none, it is a bar above the game's timer, or where the player dragged it. A menu whose header doesn't show the status has
// a bar without it too: the lines that drag it, or its text where it can't be dragged. The bar is drawn by a window of its own (see
// status_window.hpp), never into the game's own surface, so it is not in the recorded video.
namespace ui {
struct Window;
}
namespace recstatus {
struct Shown {
    std::string picture, line;      // one of the host's pictures; an empty line while no recorder is on
};
Shown Now();        // as of this frame, for the menu's header
void Frame();       // every frame, after recording::Frame; a change of status shows at once, the rest refreshes each second
void ShowDuringGameplay(bool on);                // the bar; false: only while the cursor is shown and its menu collapsed
// How the menu's header has to draw a word so that it looks as it does in the bar: at which font size, how wide (0: not
// known, the word was never drawn), how far left of its place (a font leaves room before a word), and how much lower than the
// middle of a line `lineHeight` tall.
double TextSize();
double TextWidth(const std::string& word);
double TextIndent(const std::string& word);
double TextShift(double lineHeight);
// Where the bar of `menu` has its picture (its top left, in widget units) with this word in it. False without one.
bool BarPicture(const ui::Window& menu, const std::string& word, double* x, double* y);
void Shutdown();    // takes the window down (the host stopped)
}
