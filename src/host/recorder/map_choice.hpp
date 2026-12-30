// Which of the maps with the name of an older recording's is the one it is on (map_spot.cpp).
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace recording::mapchoice {

// A map with that name, and what is known of the player's best time on it, in seconds: 0 for none, below 0 when it couldn't be asked.
struct Named {
    std::string key;
    double best = -1;
};
constexpr double kRounding = 0.00101;       // (earlier versions kept three decimals)
constexpr int kNone = -1, kSeveral = -2;

// A personal best of `run` seconds was set on it, so the player's best there is that or a better one. Of several maps the only
// one with such a time; without any, the only map there is, unless the player's best on it is slower.
inline int Choose(const std::vector<Named>& maps, double run) {
    int fits = kNone, open = kNone;
    for (size_t i = 0; i < maps.size(); ++i) {
        const double best = maps[i].best;
        if (best > run + kRounding) continue;
        int& one = best > 0 ? fits : open;
        one = one == kNone ? static_cast<int>(i) : kSeveral;
    }
    return fits != kNone ? fits : open;
}

// A map's name for comparing: without spaces at its ends and capitals.
inline std::string Plain(const std::string& name) {
    const size_t from = name.find_first_not_of(' '), to = name.find_last_not_of(' ');
    std::string plain = from == std::string::npos ? "" : name.substr(from, to - from + 1);
    for (char& c : plain)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return plain;
}

}  // namespace recording::mapchoice
