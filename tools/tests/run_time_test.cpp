#undef NDEBUG
// run_time.hpp: a run's time as the game shows it, cut off after the milliseconds, and with all of its digits.
#include "../../src/host/recorder/run_time.hpp"

#include <cassert>
#include <cstdlib>
#include <cstdio>

using namespace recording;

int main() {
    assert(ShownTime(52.6129) == "00:52.612" && ShownTime(52.7199999) == "00:52.719" && ShownTime(0) == "00:00.000" && ShownTime(-1) == "00:00.000");
    assert(ShownTime(3723.0049) == "1:02:03.004" && ShownTime(59.9999) == "00:59.999");
    for (int ms = 0; ms < 200000; ++ms) {           // a time kept with three decimals stays what it was
        char kept[32];
        std::snprintf(kept, sizeof kept, "%d.%03d", ms / 1000, ms % 1000);
        assert(ShownMilliseconds(std::atof(kept)) == ms && !HasMoreDigits(std::atof(kept)));
    }
    assert(ExactTime(52.5) == "00:52.500000000000000" && ExactTime(3723.25) == "1:02:03.250000000000000" && ExactTime(120) == "02:00.000000000000000");
    const double run = 172.612345678901234;
    const ExactParts parts = Exact(run);
    assert(parts.minutes == 2 && !parts.hours && std::string(parts.seconds).size() == 18);
    assert(std::fabs(std::atof(parts.seconds) + 120 - run) < 1e-12 && ExactTime(run).compare(0, 15, "02:52.612345678") == 0);
    assert(ExactTime(std::nextafter(60.0, 0)).compare(0, 9, "00:59.999") == 0 && HasMoreDigits(run) && !HasMoreDigits(12));
    std::puts("a run's time is cut off as the game does it, and complete in names and the log");
}
