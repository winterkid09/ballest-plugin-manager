// Where movable things go on the game's screen: kept inside it. Plain numbers, no
// engine or Windows, so tests/placement_test.cpp covers it.
#pragma once
#include <algorithm>

namespace placement {

// Where something `size` long starts, moved as little as it takes to lie inside 0..room; too long for it, it starts at 0.
inline double Inside(double at, double size, double room) { return std::max(0.0, std::min(at, room - size)); }

// The recorder's status, as the header of its plugin's menu and as the bar the collapsed menu is. In widget units; `top` is
// how far from the top of the screen it hangs until the player moves it, which ends above the game's timer (measured: the
// timer's digits begin 47 units down).
struct Bar {
    double height, iconSize, padding, gap, textSize, chevron, corner, opacity, top;
};
inline constexpr Bar kBar{36, 30, 12, 6, 14, 20, 10, 0.65, 2};

}  // namespace placement
