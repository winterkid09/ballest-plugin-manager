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

// The lines that say a menu can be dragged, where its status is not shown: this long, that far apart.
inline constexpr double kLinesWidth = 160, kLinesGap = 3;
// How far the pointer may move in a press that is a click and not a drag.
inline constexpr double kClickSlack = 3;

// Whether a menu that opens from its bar, whose top is at `top`, goes up from it: where it doesn't fit under it, in the
// lower half of the screen. `menu` is its height with the bar, 0 while that isn't known.
inline bool OpensUpward(double top, double bar, double menu, double room) {
    return top + bar / 2 > room / 2 && (menu <= 0 || top + menu > room);
}

// Where the top of that menu goes. Its bar stays where it is if the menu fits there. Else the menu lies against the edge of the
// screen that its bar's side has, so that the bar is always at the edge and never the menu's other end.
inline double OpenTop(double top, double bar, double menu, double room, bool upward) {
    constexpr double kSlack = 1;        // (a place is kept in whole units)
    const double at = upward ? top + bar - menu : top;
    if (at >= -kSlack && at + menu <= room + kSlack) return Inside(at, menu, room);
    return upward ? std::max(0.0, room - menu) : 0;
}

}  // namespace placement
