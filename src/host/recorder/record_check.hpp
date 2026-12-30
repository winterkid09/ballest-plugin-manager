// Whether a world record still is one, asked of Steam when a re-encode of it starts: its intro says "Former WR" when not.
// The re-encoder's thread asks and waits; the game thread, the only one that may use Steam, does the asking (Frame).
#pragma once
#include <functional>
#include <string>

namespace recording::recordcheck {

// Whether anyone has a better time than `seconds` on the leaderboard `board` by now, the player's own later runs included.
// False when Steam doesn't say within a few seconds: then nobody is known to have beaten it. Not for the game thread, whose
// frames bring the answer: while the game closes there are none, so `closing` ends the wait.
bool Beaten(const std::string& board, double seconds, const std::function<bool()>& closing);
void Frame();           // each frame, on the game thread
void Stop();            // the game closes: whoever waits stops waiting, and nobody waits from now on

}  // namespace recording::recordcheck
