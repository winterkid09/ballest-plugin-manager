// Whether a world record still is one, asked of Steam when a re-encode of it starts: its intro says "Former WR" when not.
// The re-encoder's thread asks and waits; the game thread, the only one that may use Steam, does the asking (Frame).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace recording::intro { struct Parts; }

namespace recording::recordcheck {

// Whether anyone has a better time than `seconds` on the leaderboard `board` by now, the player's own later runs included.
// False when Steam doesn't say within a few seconds: then nobody is known to have beaten it. Not for the game thread, whose
// frames bring the answer: while the game closes there are none, so `closing` ends the wait.
// A recording from before leaderboards were kept has no `board`: that of the workshop map `workshopId` is asked for then (0: none).
bool Beaten(const std::string& board, uint64_t workshopId, double seconds, const std::function<bool()>& closing);
// What the intro of a source is made of, gathered anew by the game thread: for a world record from before its card as a former one
// was kept. Null when the game thread doesn't have it in time. Not for the game thread, and `closing` is as above.
std::shared_ptr<const intro::Parts> CardParts(uint64_t source, const std::function<bool()>& closing);
// The game thread's side of that (introparts::Frame): the source whose parts are waited for (0: none), and the parts it found.
uint64_t CardWanted();
void CardMade(uint64_t source, std::shared_ptr<const intro::Parts> parts);
void Frame();           // each frame, on the game thread
void Stop();            // the game closes: whoever waits stops waiting, and nobody waits from now on

}  // namespace recording::recordcheck
