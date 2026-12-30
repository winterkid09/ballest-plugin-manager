// The maps in the recorder's history (history.hpp), as the game and Steam know them: the player's place on a map's leaderboard,
// starting it, and finding out which map a run recorded before the history kept that is on. Game thread only.
#pragma once
#include <cstdint>
#include <string>

namespace recording::mapspot {

void Frame();
// A new personal best was set on this map, or in the Daily challenge of `daily` on it: its place is asked for again soon.
void Raced(const std::string& key, const std::string& daily);
// The player's place on the leaderboard of the map (or the Daily challenge) of a run in the history, and how many players it has. -1 while it is being
// looked up (asking starts that), 0 when they have none, the map has no leaderboard,
// it can't be read or its map isn't known. The last answer
// stays while it is asked for again, every few minutes at most.
int Rank(uint64_t source, int& players);
// Starts the map of a run in the history, downloading it first if needed (tracks::OpenState). Nothing happens when it is
// the one the player is on. CanPlay: whether it is known which map that is. A run in the Daily challenge that is still going on
// starts that Daily (tracks::OpenDaily), one in a Daily that is over its map as usual. Not out of a Daily: the game could still
// take the run on the new map for one in the Daily. DailyOn: whether the run is of the Daily that is still going on.
bool CanPlay(uint64_t source);
bool DailyOn(uint64_t source);
bool Play(uint64_t source, std::string& error);
// Looks for the maps of the runs of `plugin` that have none (see history::UnknownMaps) among those the player has finished,
// by their best times. Once each time the game runs; the rest is found when the player enters such a map (history::NoteMap).
void Identify(const std::string& plugin);
}
