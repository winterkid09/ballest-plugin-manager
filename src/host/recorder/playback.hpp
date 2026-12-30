// Watching a run from the recorder's history: finds its files and tells the playback window (playback_window.hpp) what the game is
// doing, so the video starts over with every run on the same map and keeps to the race clock. Game thread only.
#pragma once

#include <cstdint>
#include <string>

namespace playback {

// Shows a source or re-encode of `plugin`'s history. False with the reason when there is nothing to play.
bool Play(int owner, const std::string& plugin, uint64_t sourceOrReencode, std::string& error);
void Stop(int owner);
uint64_t Playing(int owner);            // the source or re-encode in the window, 0 without one
// How a source, or a re-encode of it, went when it last followed a whole run: "stutter" (the video could not keep up), "slow" (the game
// drew fewer frames than on this map without it), or "".
std::string Problem(uint64_t source);
void SetSound(bool duringRuns);         // else it is silent while a race is on
void SetInRecordings(bool on);          // recordings show the window where the player has it
void Frame();                           // every frame, after recording::Frame
void RemoveOwner(int owner);
void Shutdown();

}
