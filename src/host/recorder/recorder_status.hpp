#pragma once
#include <string>

// The recorder's status icon: a small picture and a one-word line ("ready", "recording", "warning" or "not recording")
// in a corner of the game screen, or where the player dragged it, while a recorder is enabled. Red: it cannot record.
// Yellow: it records at a lower resolution than asked, or its encoder cannot keep up. Active: an attempt is being captured.
// Ready: enabled, healthy and idle. The actual reason behind "warning"/"not recording" is never shown here (it goes to the debug log instead);
// it is drawn by a window of its own (see status_window.hpp), never into the game's own surface, so it is not in the
// recorded video.
namespace recstatus {
void Frame();       // every frame, after recording::Frame; a change of status shows at once, the rest refreshes each second
void ShowDuringGameplay(bool on);                // false: only while the cursor is shown (on until called)
void ResetPlace(const std::string& pluginId);   // back to its corner, if it is this plugin's (ui::ResetPositions)
void Shutdown();    // takes the window down (the host stopped)
}
