#undef NDEBUG
// placement.hpp: menus stay on the screen, and the recorder's status has its text on the side with more room.
#include "../../src/host/placement.hpp"

#include <cassert>
#include <cstdio>

using namespace placement;

int main() {
    assert(Inside(100, 500, 1920) == 100);          // inside already: not moved
    assert(Inside(-40, 500, 1920) == 0);
    assert(Inside(1800, 500, 1920) == 1420);
    assert(Inside(300, 1200, 1080) == 0);           // taller than the screen: its top, with the handle, stays on it
    assert(Inside(-300, 1200, 1080) == 0);

    StatusSpot s = PlaceStatus(52, 996, 1920, 1080, 40, 10);        // where it is until it is dragged
    assert(s.iconX == 32 && s.iconY == 976 && !s.textLeft && s.textRoom == 1838);
    s = PlaceStatus(960, 540, 1920, 1080, 40, 10);                  // the very middle still counts as left
    assert(!s.textLeft);
    s = PlaceStatus(961, 540, 1920, 1080, 40, 10);
    assert(s.textLeft && s.iconX == 941 && s.textRoom == 931);
    s = PlaceStatus(5000, 5000, 1920, 1080, 40, 10);                // dragged past the corner
    assert(s.textLeft && s.iconX == 1880 && s.iconY == 1040 && s.textRoom == 1870);
    s = PlaceStatus(-50, -50, 1920, 1080, 40, 10);
    assert(!s.textLeft && s.iconX == 0 && s.iconY == 0);
    std::puts("menus and the recorder's status stay on the screen");
}
