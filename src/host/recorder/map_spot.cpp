#include "map_spot.hpp"

#include "history.hpp"
#include "map_choice.hpp"
#include "recording.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <map>
#include <set>
#include <vector>

#include "../game.hpp"
#include "../ghosts.hpp"
#include "../localrecords.hpp"
#include "../log.hpp"
#include "../race.hpp"
#include "../steam.hpp"
#include "../tracks.hpp"
#include "../workshop.hpp"

namespace recording::mapspot {
namespace {
const std::string kOfficial = "map:", kCustom = "custom:", kLocal = "custom:local:";

struct Place {
    int rank = -1, players = 0;
    double askAt = 0;                       // game::Seconds()
    bool asking = false;
};
std::map<std::string, Place> gPlaces;       // by PlaceId
int gAsking = 0;
constexpr int kAtOnce = 2;
constexpr double kAskAgain = 300, kAskAfterFailure = 60, kAskAfterRun = 15;     // (the game needs a moment to send a new time)

std::string PlaceId(const std::string& key, const std::string& daily) {
    return history::MapId(key) + (daily.empty() ? "" : "|daily:" + daily);
}
std::string DailyOf(uint64_t source) {
    history::Source found;
    return history::Find(source, found) ? found.daily : "";
}
// Whether the Daily challenge of a day (UTC, "2026-12-30") is still going on: as the game says, or, when it hasn't said yet,
// until 02:00 UTC on the next day (measured: the one of 2026-12-30 ran from 02:00 to 02:00).
bool Running(const std::string& daily) {
    if (daily.empty()) return false;
    const std::time_t now = std::time(nullptr);
    const race::Daily latest = race::LatestDaily();
    if (latest.day > daily) return false;
    if (latest.day == daily && latest.ends) return now < latest.ends;
    std::tm utc{};
    char today[16] = "";
    const std::time_t started = now - 2 * 3600;
    if (!gmtime_s(&utc, &started)) std::strftime(today, sizeof today, "%Y-%m-%d", &utc);
    return daily >= today;
}

using history::WorkshopId;

void Answer(const std::string& map, bool ok, int rank, int players) {
    Place& place = gPlaces[map];
    place.asking = false;
    --gAsking;
    place.askAt = game::Seconds() + (ok ? kAskAgain : kAskAfterFailure);
    if (ok) {
        place.rank = rank;
        place.players = players;
    } else if (place.rank < 0) place.rank = 0;
}
void Ask(const std::string& map, const std::string& board) {
    gPlaces[map].asking = true;
    ++gAsking;
    steam::FindLeaderboard(board, [map](uint64_t handle) {
        if (!handle) return Answer(map, false, 0, 0);
        steam::DownloadOwnEntry(handle, [map, handle](bool ok, std::vector<steam::Entry> entries) {
            Answer(map, ok, entries.empty() ? 0 : entries.front().rank, steam::EntryCount(handle));
        });
    });
}

// The map being raced, for its runs in the history that don't know theirs, and its leaderboard for those of the game's own maps.
// (A workshop map's is worked out from its id: what the game calls its leaderboard may be that of a daily challenge.) Not in a
// daily challenge: its best times and leaderboard are its own.
std::string gNoted;
double gNoteAt = 0;
void Note() {
    const double now = game::Seconds();
    if (now >= gNoteAt - 5 && now < gNoteAt) return;
    gNoteAt = now + 2;
    if (!race::OnTrack() || !race::Active() || race::EditorTesting()) return;
    const race::Track& track = race::CurrentTrack();
    if (track.key.empty() || track.name.empty() || track.key == gNoted || track.daily) return;
    const bool official = track.key.rfind(kOfficial, 0) == 0;
    const std::string board = official ? ghosts::ActiveLeaderboardName() : "";
    history::NoteMap(track.key, track.name, PersonalBest(track), board);
    if (!official || !board.empty()) gNoted = track.key;
}

// Runs whose map may be a workshop one with the same best time, until Steam has told that map's name.
struct Candidate {
    history::Unknown run;
    std::vector<uint64_t> ids;
};
std::vector<Candidate> gCandidates;
int gQuery = -1;
std::set<std::string> gIdentified;          // plugins

bool SameTime(double a, double b) { return std::fabs(a - b) < 0.00101; }     // (earlier versions kept three decimals)
void TakeNames() {
    if (gQuery < 0 || workshop::State(gQuery) == "searching") return;
    for (const Candidate& c : gCandidates) {
        std::vector<uint64_t> named;
        for (const uint64_t id : c.ids)
            if (const steam::Details* item = workshop::Item(id); item && mapchoice::Plain(item->title) == mapchoice::Plain(c.run.track)) named.push_back(id);
        // (one with that very time and another name: the workshop's can differ from what the game shows)
        if (named.empty() && c.ids.size() == 1) named = c.ids;
        if (named.size() != 1) continue;
        history::SetMap(c.run.source, kCustom + std::to_string(named.front()) + ":");
        hostlog::Write("info", "recorder", "Earlier recordings on " + c.run.track + " are of workshop map " + std::to_string(named.front()));
    }
    workshop::Forget(gQuery);
    gQuery = -1;
    gCandidates.clear();
}

// The search for the map of the runs that are on one of this name: every map on the workshop and of the game's own with exactly
// that name, and the player's best time on each, from the game's save or else the map's leaderboard (mapchoice::Choose).
struct Search {
    history::Unknown run;
    std::string state = "searching";
    int query = -1, asking = 0, serial = 0;
    double startedAt = 0;
    std::vector<mapchoice::Named> maps;
};
std::map<std::string, Search> gSearches;    // by the run's plugin and the map's name
std::deque<std::string> gToSearch;
std::string gSearching;                     // the one going on
int gSearchSerial = 0;
constexpr double kSearchPatience = 30, kScoreUnitsPerSecond = 100000;
constexpr size_t kMostNamed = 12;           // maps of one name whose leaderboards are asked

std::string SearchId(const std::string& plugin, const std::string& track) { return plugin + "\n" + track; }
void EndSearch(Search& search, const std::string& state) {
    if (search.query >= 0) workshop::Forget(search.query);
    search.query = -1;
    search.serial = 0;                      // (an answer still to come is for nobody)
    search.state = state;
    gSearching.clear();
    hostlog::Write("info", "recorder", "Search for the map of earlier recordings on " + search.run.track + ": " +
                                           (state.empty() ? "found" : state + ", " + std::to_string(search.maps.size()) + " with that name"));
    history::Changed();
}
void StartSearch(Search& search) {
    std::string error;
    search.query = workshop::Find(search.run.track, "relevance", 1, 7, {}, {}, false, &error);
    search.startedAt = game::Seconds();
    search.serial = ++gSearchSerial;
    search.asking = 0;
    search.maps.clear();
    if (search.query < 0) EndSearch(search, "failed");
}
// The maps of that name, once Steam has answered.
void TakeMaps(const std::string& id, Search& search) {
    const std::string state = workshop::State(search.query), name = mapchoice::Plain(search.run.track);
    if (state == "searching") return;
    if (state != "done") return EndSearch(search, "failed");
    std::vector<uint64_t> found;
    for (int i = 0; i < workshop::Count(search.query); ++i) {
        const uint64_t map = workshop::IdAt(search.query, i);
        const steam::Details* item = workshop::Item(map);
        if (item && mapchoice::Plain(item->title) == name) found.push_back(map);
    }
    workshop::Forget(search.query);
    search.query = -1;
    for (const auto& track : tracks::OfficialTracks()) {
        if (mapchoice::Plain(tracks::Title(track.level)) != name) continue;
        double best = 0;
        int splits = 0, samples = 0;
        search.maps.push_back({kOfficial + track.level, localrecords::Read(track.level, &best, &splits, &samples) ? best : 0});
    }
    for (const uint64_t map : found) {
        search.maps.push_back({kCustom + std::to_string(map) + ":", workshop::MyBest(map) > 0 ? workshop::MyBest(map) : -1});
        const std::string board = search.maps.back().best > 0 || found.size() > kMostNamed ? "" : workshop::BoardName(map);
        if (board.empty()) continue;
        ++search.asking;
        const auto answer = [id, serial = search.serial, at = search.maps.size() - 1](double best) {
            const auto it = gSearches.find(id);
            if (it == gSearches.end() || it->second.serial != serial) return;
            it->second.maps[at].best = best;
            --it->second.asking;
        };
        steam::FindLeaderboard(board, [answer](uint64_t handle) {
            if (!handle) return answer(-1);
            steam::DownloadOwnEntry(handle, [answer](bool ok, std::vector<steam::Entry> entries) {
                answer(!ok ? -1 : entries.empty() ? 0 : entries.front().score / kScoreUnitsPerSecond);
            });
        });
    }
}
void SearchFrame() {
    if (gSearching.empty()) {
        if (gToSearch.empty() || gQuery >= 0) return;
        gSearching = gToSearch.front();
        gToSearch.pop_front();
        return StartSearch(gSearches[gSearching]);
    }
    const std::string id = gSearching;
    Search& search = gSearches[id];
    const bool late = game::Seconds() - search.startedAt > kSearchPatience;
    if (search.query >= 0) {
        if (late) EndSearch(search, "failed");
        else TakeMaps(id, search);
        return;
    }
    if (search.asking > 0 && !late) return;
    const int one = mapchoice::Choose(search.maps, search.run.best);
    if (one < 0) return EndSearch(search, one == mapchoice::kSeveral ? "several" : "none");
    const mapchoice::Named& map = search.maps[static_cast<size_t>(one)];
    history::SetMap(search.run.source, map.key);
    hostlog::Write("info", "recorder", "Earlier recordings on " + search.run.track + " are of " + map.key +
                                           (map.best > 0 ? ", where the player has a time" : ", the only map of that name"));
    EndSearch(search, "");
}
// Has the maps looked for by name that are still unknown; only those named `track` unless it is empty.
void SearchFor(const std::string& plugin, const std::string& track) {
    for (const history::Unknown& run : history::UnknownMaps(plugin)) {
        const std::string id = SearchId(plugin, run.track);
        if ((!track.empty() && run.track != track) || id == gSearching || std::find(gToSearch.begin(), gToSearch.end(), id) != gToSearch.end()) continue;
        Search search;
        search.run = run;
        gSearches[id] = std::move(search);
        gToSearch.push_back(id);
    }
}
std::set<std::string> gToName;              // plugins whose unknown maps are looked for by name once their best times have been
}

void Frame() {
    if (!history::Used()) return;
    Note();
    TakeNames();
    if (gQuery < 0) {
        for (const std::string& plugin : gToName) SearchFor(plugin, "");
        gToName.clear();
    }
    SearchFrame();
}

std::string FindMap(uint64_t source, bool again) {
    history::Source run;
    if (!history::Find(source, run) || !history::MapKey(source).empty()) return "";
    if (again) SearchFor(run.plugin, run.track);
    const auto search = gSearches.find(SearchId(run.plugin, run.track));
    if (search != gSearches.end()) return search->second.state;
    return again ? "none" : "";             // (without a personal best there is nothing to tell a map by)
}

void Raced(const std::string& key, const std::string& daily) {
    const auto place = gPlaces.find(PlaceId(key, daily));
    if (place != gPlaces.end()) place->second.askAt = game::Seconds() + kAskAfterRun;
}

int Rank(uint64_t source, int& players) {
    players = 0;
    const std::string key = history::MapKey(source);
    if (key.empty() || key.rfind(kLocal, 0) == 0) return 0;
    const std::string daily = DailyOf(source), map = PlaceId(key, daily);
    Place& place = gPlaces[map];
    if (!place.asking && gAsking < kAtOnce && game::Seconds() >= place.askAt) {
        const uint64_t id = daily.empty() ? WorkshopId(key) : 0;
        const std::string board = id ? workshop::BoardName(id) : history::MapBoard(source);
        if (!board.empty()) Ask(map, board);
        else if (!id) return 0;                         // a Daily the game didn't name, or one of its own maps, not entered since boards are kept
    }
    players = place.players;
    return place.rank;
}

bool CanPlay(uint64_t source) { return !history::MapKey(source).empty(); }
bool DailyOn(uint64_t source) { return Running(DailyOf(source)); }

namespace {
bool OpenMap(const std::string& key, std::string& error) {
    const std::string problem = "error: ";
    bool opened = false;
    if (key.rfind(kOfficial, 0) == 0) opened = tracks::Open(key.substr(kOfficial.size()));
    else {
        const uint64_t id = WorkshopId(key);
        opened = id ? tracks::OpenWorkshop(id) : key.rfind(kLocal, 0) == 0 && tracks::OpenLocal(key.substr(kLocal.size()));
        const std::string state = tracks::OpenState();
        if (!opened && state.rfind(problem, 0) == 0) error = "The map could not be opened: " + state.substr(problem.size());
    }
    if (!opened && error.empty()) error = "The game could not open this map";
    return opened;
}
}

bool Play(uint64_t source, std::string& error) {
    error.clear();
    const std::string key = history::MapKey(source);
    if (key.empty()) {
        error = "It isn't known which map this is. Enter it once, and it is from then on.";
        return false;
    }
    const std::string daily = DailyOf(source), problem = "error: ";
    const bool running = Running(daily);
    const bool inDaily = race::OnTrack() && race::CurrentTrack().daily;
    if (inDaily && running && race::CurrentTrack().dailyDate == daily) return true;
    if (running) {
        if (race::EditorTesting()) error = "Leave the track editor first.";
        else if (!race::OnTrack() && !tracks::OnMainMenu()) error = "Go to the game's main menu first.";
        else if (tracks::OpenDaily(daily)) return true;
        else error = "The Daily could not be started: " + tracks::OpenState().substr(problem.size());
        return false;
    }
    if (inDaily) {
        // Through the main menu: opened straight from it, the game could take a run on the map for one in the Daily.
        if (tracks::FromMainMenu([key] { std::string problem; return OpenMap(key, problem); })) return true;
        error = "The map could not be opened: " + tracks::OpenState().substr(problem.size());
        return false;
    }
    if (race::OnTrack() && !race::EditorTesting() && history::MapId(race::CurrentTrack().key) == history::MapId(key)) return true;
    return OpenMap(key, error);
}

void Identify(const std::string& plugin) {
    if (gQuery >= 0 || gIdentified.count(plugin)) return;
    gIdentified.insert(plugin);
    gToName.insert(plugin);
    const std::vector<history::Unknown> unknown = history::UnknownMaps(plugin);
    if (unknown.empty()) return;
    const std::vector<uint64_t> finished = workshop::Finished();
    std::vector<uint64_t> ids;
    std::vector<tracks::OfficialTrack> official;
    bool listed = false;
    for (const history::Unknown& run : unknown) {
        Candidate c{run, {}};
        for (const uint64_t id : finished)
            if (SameTime(workshop::MyBest(id), run.best)) c.ids.push_back(id);
        if (!c.ids.empty() && ids.size() + c.ids.size() <= static_cast<size_t>(steam::kResultsPerPage)) {
            ids.insert(ids.end(), c.ids.begin(), c.ids.end());
            gCandidates.push_back(std::move(c));
            continue;
        }
        if (!listed) official = tracks::OfficialTracks();
        listed = true;
        for (const auto& track : official) {
            double best = 0;
            int splits = 0, samples = 0;
            if (!localrecords::Read(track.level, &best, &splits, &samples) || !SameTime(best, run.best) ||
                mapchoice::Plain(tracks::Title(track.level)) != mapchoice::Plain(run.track)) continue;
            history::SetMap(run.source, kOfficial + track.level);
            break;
        }
    }
    if (ids.empty()) return;
    std::string error;
    gQuery = workshop::FindIds(ids, &error);
    if (gQuery < 0) gCandidates.clear();
}
}
