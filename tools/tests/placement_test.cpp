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
    std::puts("menus stay on the screen, and the recorder's bar above the timer");
}
