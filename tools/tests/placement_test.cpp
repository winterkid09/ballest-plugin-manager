#undef NDEBUG
// placement.hpp: menus stay on the screen, and the recorder's bar is above the game's timer.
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

    assert(kBar.top + kBar.height < 47);            // the recorder's bar ends above the game's timer
    // A menu opens down from its bar where it fits, and up in the lower half of the screen where it doesn't.
    assert(!OpensUpward(2, 36, 900, 1080));
    assert(!OpensUpward(400, 36, 900, 1080));       // in the upper half: down, against the top
    assert(OpensUpward(1044, 36, 900, 1080));
    assert(!OpensUpward(700, 36, 300, 1080));
    assert(OpensUpward(1044, 36, 0, 1080) && !OpensUpward(2, 36, 0, 1080));     // (its height isn't known before it was open)
    assert(OpenTop(2, 36, 900, 1080, false) == 2 && OpenTop(100, 36, 900, 1080, false) == 100);
    assert(OpenTop(400, 36, 900, 1080, false) == 0);        // its bar at the edge it lies against, not at the other end
    assert(OpenTop(600, 36, 900, 1080, true) == 180 && OpenTop(1000, 36, 900, 1080, true) == 136 && OpenTop(1044, 36, 900, 1080, true) == 180);
    assert(OpenTop(180.4, 36, 900, 1080, false) == 180 && OpenTop(-5, 36, 900, 1080, false) == 0 && OpenTop(1060, 36, 900, 1080, true) == 180);
    assert(OpenTop(500, 36, 1200, 1080, false) == 0 && OpenTop(700, 36, 1200, 1080, true) == 0);
    std::puts("menus stay on the screen, and the recorder's bar above the timer");
}
