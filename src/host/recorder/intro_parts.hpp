// The game's part of a re-encode's intro (intro.hpp): the current map's preview picture and the names in the game's own
// font, gathered once per map while it loads. The game draws the names (its font's files can't be used outside it):
// into a texture of its own, read back as coverage. Game thread only.
#pragma once
#include <memory>

#include "intro.hpp"
#include "native_capture.hpp"

namespace introparts {

// Each frame while a recorder is on (its history shows the card, also when no re-encode opens with it). Gathers the map's parts a moment after it opened, never
// during a race or its countdown (reading a texture back waits for the graphics card, a few milliseconds).
void Frame();
// The current map's parts, gathered now if they weren't yet; null when there is no map.
std::shared_ptr<const recording::intro::Parts> Now();
// Each frame: gathers the parts of an older recording's card for a re-encode that waits for them (recordcheck::CardParts), between runs
// if it can.
void OlderFrame();
// `parts` with what the run achieved, its icon, its time and its day (`at`, seconds since 1970). An Unknown achievement leaves
// only the time and day. A Top 10 with a known `rank` (2 to 10) has that place's icon and says it: "TOP 4". A `clip`
// (recording::RequestClip) has the scissors, whatever it achieved, and no time when it never finished (`seconds` 0).
std::shared_ptr<const recording::intro::Parts> WithRun(const recording::intro::Parts& parts, recording::Achievement achievement,
                                                       int rank, double seconds, int64_t at, bool clip = false);

// Texts in the game's own semilight font, each as one line; an empty one where the game didn't draw it. Waits for the
// graphics card: never during a race.
// They are drawn at this font size (a word too long for that at a half or a quarter of it).
constexpr int kTextPoints = 144;
std::vector<recording::intro::Line> Lines(const std::vector<std::wstring>& texts);

}  // namespace introparts
