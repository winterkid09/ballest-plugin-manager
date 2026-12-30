// The playback window: a run's video in a window of its own over the game, which the player drags, resizes and scrubs, and which
// follows the race clock while they race the same map. Like the recorder's status bar (status_window.hpp) it is not part of the
// game's window, so the game-window capture never holds it, and it is marked as excluded from any capture. Recordings can still have it (playback_inlay.hpp).
//
// It draws and decodes on threads of its own, below the game's priority. A picture is only drawn when the video has a new one, and never
// more often than its screen shows them; the graphics card's video unit scales it, with every enhancement of the driver off.
#pragma once

#include "playback_reel.hpp"
#include "playback_rules.hpp"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace playback {

struct Show {
    uint64_t id = 0;                    // the caller's, given back in News
    std::vector<Piece> pieces;
    int64_t zero = 0;                   // where the race clock starts in them
    int64_t fromEnd = 0;                // for a zero that isn't known: how long before their end it is
    int64_t from = 0;                   // where to begin
    bool playing = true;                // else it stands still there
};
// What the game is doing, told every frame.
enum class Phase { None, Countdown, Racing, Finished };
struct Game {
    HWND window = nullptr;
    bool inFront = false, cursor = false;       // the player is in the game; with the mouse
    bool quiet = false;                         // no sound now
    bool paused = false;                        // the game's pause menu is up
    bool unrecorded = false;                    // the sound may not get into a recording
    Phase phase = Phase::None;                  // of a run on the map the video is of; None on any other
    int run = -1;                               // which run
    int64_t elapsed = 0, at = 0;                // the race clock, and when that was read (Clock())
};
struct News {
    bool open = false;                  // false once the player closed it
    HWND window = nullptr;
    uint64_t id = 0;                    // of the Show on screen
    std::string error;                  // it can't be played
    Box box;                            // where the window is; `placed` once after the player moved it there
    bool placed = false;
    bool muted = false;
    bool following = false;             // it goes by the race clock, or did until the player paused or scrubbed it
    int64_t at = 0, clock = 0;          // where it is, and when that was so (Clock())
    Pace pace;                          // of the last run it followed; taken by asking
    uint64_t paceId = 0;                // which Show that was, 0: none since the last time
};

// Shows it, in the window that is there already or a new one: at `box`, or without one (no width) in a corner of the game's.
void Open(Show show, const Box& box, bool muted);
void Close();
void Tell(const Game& game);
News Ask();

}
