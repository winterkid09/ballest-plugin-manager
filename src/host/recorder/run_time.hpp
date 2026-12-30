// How a run's time is written. The game shows whole milliseconds and leaves the rest out, while the time it submits has all
// of its digits: what is shown beside the game's own is cut off the same way, and file names and the log have them all. Plain
// numbers, so tests/run_time_test.cpp covers it.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace recording {

// In whole milliseconds, the rest left out. (Times kept by earlier versions have three decimals, which a number can fall just
// short of: 27.184 is 27.18399999...)
inline long long ShownMilliseconds(double seconds) { return static_cast<long long>(std::floor(std::max(seconds, 0.0) * 1000 + 1e-4)); }

// "00:52.612", from an hour up "1:02:03.004".
inline std::string ShownTime(double seconds) {
    const long long ms = ShownMilliseconds(seconds);
    char text[64];
    if (ms >= 3600000) std::snprintf(text, sizeof text, "%lld:%02lld:%02lld.%03lld", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
    else std::snprintf(text, sizeof text, "%02lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
    return text;
}

// Hours, minutes and seconds, the seconds with 15 decimals (the parts are exact, nothing is rounded up into the next one).
struct ExactParts {
    long long hours = 0, minutes = 0;
    char seconds[32] = "";              // "52.612345678901234", always two digits before the point
};
inline ExactParts Exact(double seconds) {
    seconds = std::max(seconds, 0.0);
    ExactParts parts;
    const double rest = std::fmod(seconds, 60.0);
    const long long minutes = std::llround((seconds - rest) / 60);
    parts.hours = minutes / 60;
    parts.minutes = minutes % 60;
    std::snprintf(parts.seconds, sizeof parts.seconds, "%018.15f", rest);
    return parts;
}
// "00:52.612345678901234", from an hour up "1:02:03.004000000000000".
inline std::string ExactTime(double seconds) {
    const ExactParts parts = Exact(seconds);
    char text[80];
    if (parts.hours) std::snprintf(text, sizeof text, "%lld:%02lld:%s", parts.hours, parts.minutes, parts.seconds);
    else std::snprintf(text, sizeof text, "%02lld:%s", parts.minutes, parts.seconds);
    return text;
}
// Whether the time has more to it than its milliseconds: false for one an earlier version kept.
inline bool HasMoreDigits(double seconds) { return std::fabs(seconds * 1000 - std::round(seconds * 1000)) > 1e-6; }

}
