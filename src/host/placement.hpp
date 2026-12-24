// Where movable things go on the game's screen: kept inside it, and the recorder's status by its icon. Plain numbers, no
// engine or Windows, so tests/placement_test.cpp covers it.
#pragma once
#include <algorithm>

namespace placement {

// Where something `size` long starts, moved as little as it takes to lie inside 0..room; too long for it, it starts at 0.
inline double Inside(double at, double size, double room) { return std::max(0.0, std::min(at, room - size)); }

// The recorder's status: its icon, and its text on the side with more room. The icon is what stays put.
struct StatusSpot {
    double iconX = 0, iconY = 0;            // the icon's top left
    bool textLeft = false;                  // the text left of the icon: the icon is on the right half
    double textRoom = 0;                    // how wide the text may be
};
// `centerX`, `centerY`: where the icon's middle should be in an area `width` x `height`.
inline StatusSpot PlaceStatus(double centerX, double centerY, double width, double height, double icon, double gap) {
    StatusSpot spot;
    spot.iconX = Inside(centerX - icon / 2, icon, width);
    spot.iconY = Inside(centerY - icon / 2, icon, height);
    spot.textLeft = spot.iconX + icon / 2 > width / 2;
    spot.textRoom = std::max(0.0, (spot.textLeft ? spot.iconX : width - spot.iconX - icon) - gap);
    return spot;
}

}  // namespace placement
