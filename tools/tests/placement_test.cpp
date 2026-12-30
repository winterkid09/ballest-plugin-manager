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
    assert(!OpensUpward(400, 36, 900, 1080));       // in the upper half: down, moved up as far as it takes
    assert(OpensUpward(1044, 36, 900, 1080));
    assert(!OpensUpward(700, 36, 300, 1080));
    assert(OpensUpward(1044, 36, 0, 1080) && !OpensUpward(2, 36, 0, 1080));     // (its height isn't known before it was open)
    std::puts("menus stay on the screen, and the recorder's bar above the timer");
}
