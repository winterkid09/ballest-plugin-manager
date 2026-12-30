#include "recording.hpp"
#include "hitch_watch.hpp"
#include "native_capture.hpp"
#include "run_time.hpp"
#include "reencode_plan.hpp"
#include "stall_watch.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <map>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#include <shlobj.h>
#include <system_error>

#include "../draw.hpp"
#include "../engine.hpp"
#include "../game.hpp"
#include "../ghosts.hpp"
#include "history.hpp"
#include "input_overlay.hpp"
#include "common.hpp"
#include "intro_parts.hpp"
#include "map_spot.hpp"
#include "record_check.hpp"
#include "reencode.hpp"
#include "../localrecords.hpp"
#include "../log.hpp"
#include "../race.hpp"
#include "../steam.hpp"
#include "../workshop.hpp"

namespace recording {
namespace {
std::shared_ptr<CaptureState> gCapture;
std::vector<std::shared_ptr<CaptureState>> gRetiring;
StallWatch gStallWatch;
// Workers replaced because they hung. Each one's thread stays, with its encoder and the video it holds in memory, so after
// this many the recorder stops instead.
int gReplaced = 0;
constexpr int kMostReplaced = 3;
// How often each video encoder hung since the game started; from this many on, the plugin is told to use another.
std::map<std::string, int> gHangs;
constexpr int kHangsBeforeAnother = 2;
int gOwner = -1, gRun = -1, gGeneration = -1;
// Each plugin's last recording and re-encode: they outlast its captures (see SavedPaths).
std::map<int, std::shared_ptr<SavedPaths>> gPaths;
uint64_t gSerial = 0;
Clip gActive;
// The settings the attempt in progress began with (the capture's own may change under it only between attempts).
Options gAttempt;
std::string gPlugin, gLoggedError;
int gFinishSeen = -1;                   // the run whose finish was dealt with, or said to be missed (NoteMissedFinish)
std::string gSkipped;                   // why the run under way is not recorded, when nothing went wrong with the recorder
std::string gEnableError;
int gEnableErrorOwner = -1;
bool gStoppedByRule = false;            // the attempt was dropped by a stop rule: nothing went wrong
double gFinishAt = -1;
// Set (to a deadline) once a finished attempt's PB verdict is Keep: recording goes on until then, so the clip reaches
// past the finish line into the results screen's reveal (the medal, standing and time panel) instead of cutting the
// instant the game accepts the result. gHoldElapsed is the elapsed time to save with once the hold ends.
double gHoldUntil = -1, gHoldElapsed = 0;
// How long a finished run waits for the game's PB verdict and the leaderboard's times.
constexpr double kResultSeconds = 5;
// How long that hold lasts: about as long as the results screen's own reveal animation takes to settle.
constexpr double kResultsHoldSeconds = 4.0;
// The player's medal for the current attempt's level (Enum_MedalGranted, -1 none) as it stood before the attempt
// began: captured so a finish that earns a better one can be told apart from a PB that only beats its own old time.
int gPriorMedal = -1;
// Extra hold on top of kResultsHoldSeconds when a finish earns a better medal than gPriorMedal, so the clip also
// reaches the medal reveal itself: longer for bronze (its reveal runs longest), a flat extra on top of either when
// any medal is newly earned at all (beyond the per-tier amount) for the rest of the medal animation.
constexpr double kBronzeMedalHoldSeconds = 1.45, kOtherMedalHoldSeconds = 0.9, kAnyMedalHoldSeconds = 0.45;
// Extra hold (seconds) earning `medal` (Enum_MedalGranted: 0 none, 1 bronze, 2 silver, 3 gold, 4 author) instead of
// `priorMedal` deserves; 0 if `medal` is no better (a worse or equal medal, including none newly earned).
double MedalHoldBonus(int priorMedal, int medal) {
    const int oldTier = priorMedal > 0 ? priorMedal : 0, newTier = medal > 0 ? medal : 0;
    if (newTier <= oldTier) return 0;
    return (newTier == 1 ? kBronzeMedalHoldSeconds : kOtherMedalHoldSeconds) + kAnyMedalHoldSeconds;
}

enum class Save { WorldRecord, Top10, Author, Gold, Silver, Bronze, PersonalBest };
bool ParseSave(const std::string& text, Save& save) {
    static const std::pair<const char*, Save> names[] = {
        {"wr", Save::WorldRecord}, {"top10", Save::Top10}, {"author", Save::Author}, {"gold", Save::Gold},
        {"silver", Save::Silver}, {"bronze", Save::Bronze}, {"pb", Save::PersonalBest}};
    for (const auto& [name, value] : names)
        if (text == name) {
            save = value;
            return true;
        }
    return false;
}
constexpr const char* kAudioCodecProblem = "Choose auto, aac, mp3 or opus as the audio encoder";
// The audio bit rates the recorder offers (kb/s).
bool AudioKbpsAllowed(int kbps) {
    static constexpr int allowed[] = {32, 64, 96, 128, 160, 192, 256, 320};
    for (const int value : allowed)
        if (kbps == value) return true;
    return false;
}
// What is wrong with a re-encode's own picture, frame rate, audio and quality floor beside the recording's (0 sizes,
// frame rate and audio: the recording's), or null when it is fine.
const char* ReencodeProfileProblem(int width, int height, int fps, int audioKbps, int reencodeWidth, int reencodeHeight,
                                   int reencodeFps, int reencodeAudioKbps, int minVmaf) {
    if (reencodeWidth < 0 || reencodeHeight < 0 || (reencodeWidth == 0) != (reencodeHeight == 0))
        return "Give the re-encode both a width and a height, or neither";
    if (reencodeWidth && (reencodeWidth < 256 || reencodeHeight < 144 || reencodeWidth % 2 || reencodeHeight % 2 ||
                          reencodeWidth > width || reencodeHeight > height))
        return "Use an even re-encode size of at least 256x144 and no larger than the recording's";
    if (reencodeFps && (fps < 1 || !ReencodeFpsAllowed(static_cast<unsigned>(fps), static_cast<unsigned>(reencodeFps))))
        return "Choose a re-encode frame rate of the recording's divided by a whole number, at least 24";
    if (reencodeAudioKbps && !AudioKbpsAllowed(reencodeAudioKbps))
        return "Choose a re-encode audio bitrate of 32, 64, 96, 128, 160, 192, 256 or 320 kb/s";
    if (reencodeAudioKbps > audioKbps)
        return "Use a re-encode audio bitrate no higher than the recording's";
    if (minVmaf < static_cast<int>(kMinSelectableVmaf) || minVmaf > static_cast<int>(kMaxVmaf))
        return "Choose a minimum VMAF of 60 to 95";
    return nullptr;
}
// What a run has to beat. Medal times are in seconds (0: this map has none); the leaderboard's cutoffs are in the
// leaderboard's own units, hundred-thousandths of a second (27.184 s is 2718409), kNoCutoff when nobody is ahead (an
// empty board, or fewer than ten entries).
constexpr double kScoreUnitsPerSecond = 100000;
constexpr int64_t kNoCutoff = std::numeric_limits<int64_t>::max();
struct Cutoffs {
    double author = 0, gold = 0, silver = 0, bronze = 0;
    int64_t worldRecord = -1, top10 = -1;
    std::vector<int64_t> board;     // the top ten's scores
};
// Only personal bests are ever asked about. A better medal always counts for a worse one, and a world record for Top 10.
bool Qualifies(Save save, double seconds, const Cutoffs& cutoffs) {
    const auto beats = [&](double medal) { return medal > 0 && seconds < medal; };
    const int64_t score = static_cast<int64_t>(std::llround(seconds * kScoreUnitsPerSecond));
    switch (save) {
        case Save::WorldRecord: return score <= cutoffs.worldRecord;
        case Save::Top10: return score <= cutoffs.top10 || score <= cutoffs.worldRecord;
        case Save::Author: return beats(cutoffs.author);
        case Save::Gold: return beats(cutoffs.gold) || beats(cutoffs.author);
        case Save::Silver: return beats(cutoffs.silver) || beats(cutoffs.gold) || beats(cutoffs.author);
        case Save::Bronze:
            return beats(cutoffs.bronze) || beats(cutoffs.silver) || beats(cutoffs.gold) || beats(cutoffs.author);
        case Save::PersonalBest: return true;
    }
    return false;
}
Save gSave = Save::PersonalBest;
enum class Fetch { None, Loading, Ready, Failed };
Fetch gFetch = Fetch::None;
Cutoffs gCutoffs;
// When an attempt is dropped before it ends (see SetStopRules).
enum class TimeLimit { Never, WorldRecord, Top10, Author, Gold, Silver, Bronze, PersonalBest, Criterion, Custom };
bool ParseTimeLimit(const std::string& text, TimeLimit& limit) {
    static const std::pair<const char*, TimeLimit> names[] = {
        {"never", TimeLimit::Never}, {"wr", TimeLimit::WorldRecord}, {"top10", TimeLimit::Top10}, {"author", TimeLimit::Author},
        {"gold", TimeLimit::Gold}, {"silver", TimeLimit::Silver}, {"bronze", TimeLimit::Bronze},
        {"pb", TimeLimit::PersonalBest}, {"save", TimeLimit::Criterion}, {"custom", TimeLimit::Custom}};
    for (const auto& [name, value] : names)
        if (text == name) {
            limit = value;
            return true;
        }
    return false;
}
struct StopRules {
    int owner = -1;
    int pausedSeconds = -1, freeCamSeconds = -1;    // -1: never
    TimeLimit limit = TimeLimit::Never;
    double customSeconds = 0;
    bool atDeath = false;
    int unfocusedSeconds = -1;                      // as pausedSeconds
};
StopRules gStopRules;
constexpr int kLongestStopSeconds = 86400;
// How far past its limit the race clock has to be: the finish is seen a moment after the ball crossed the line, and a
// run that beat the time by a hair must not be dropped in between.
constexpr double kTimeLimitGrace = 1;
// Where the attempt in progress stands with those rules.
struct StopWatch {
    int falls = 0;                                  // race::Falls() when the attempt began
    double personalBest = 0;                        // the player's best on this map before it, 0: none
    double pausedSince = -1, freeCamSince = -1, unfocusedSince = -1;    // game::Seconds(), -1 while it isn't
};
StopWatch gStopWatch;
double DailyBest(const std::string& board);
}
// The best time the game's profile holds for the track, in seconds; 0 when there is none. Workshop maps are kept by their
// id, the player's own by name. The game's own tracks may be kept by their map's name instead of the one on screen
// ("01"), which a custom map can have too: that name goes first.
double PersonalBest(const race::Track& track) {
    if (track.daily) return DailyBest(track.dailyBoard);
    static const std::string kCustom = "custom:", kOfficial = "map:";
    if (track.key.rfind(kCustom, 0) == 0)
        if (const uint64_t id = std::strtoull(track.key.c_str() + kCustom.size(), nullptr, 10)) return workshop::MyBest(id);
    double best = 0;
    int splits = 0, samples = 0;
    if (track.key.rfind(kOfficial, 0) == 0 &&
        localrecords::Read(track.key.substr(kOfficial.size()), &best, &splits, &samples) && best > 0) return best;
    return localrecords::Read(track.name, &best, &splits, &samples) && best > 0 ? best : 0;
}
namespace {
uint64_t gFetchId = 0, gFetchedBoard = 0;
double gFetchedAt = 0;
// What a finished PB is judged against, taken when it is seen: by the time its clip ends the track may be another.
Cutoffs gKeptMedals;
// The time of a finished PB still waiting for the leaderboard's answer, 0: none.
double gUndecided = 0;
// The race clock of the attempt in progress as last seen: how far a clip that never finishes got.
double gClock = 0;
std::shared_ptr<const intro::Parts> gKeptIntro;
std::string gKeptBoard;
std::map<std::string, std::pair<bool, bool>> gFits;    // by plugin: whether a re-encode's size and rate may go down (SetReencodeFit)
// A first run on a map takes longer than its slowest medal, by nobody knows how much.
constexpr double kFirstRunFactor = 1.5;
// What a recording has besides the run: the countdown and the results.
constexpr double kAroundRunSeconds = 5;
std::set<std::string> gIntros;                  // the plugins whose re-encodes open with an intro
bool gLeaving = false;                          // the game closes, or the host stopped working: nothing of the game is touched
struct Overlays { bool duringGameplay = false, inRecordings = false; };
std::map<int, Overlays> gInputOverlays;         // where the plugins (their indices) show the input overlay
Cutoffs MedalCutoffs() {
    const auto& track = race::CurrentTrack();
    Cutoffs cutoffs;
    cutoffs.author = track.authorTime;
    cutoffs.gold = track.goldTime;
    cutoffs.silver = track.silverTime;
    cutoffs.bronze = track.bronzeTime;
    return cutoffs;
}
// The best a time achieved, going by the cutoffs that are known.
Achievement BestOf(double seconds, const Cutoffs& cutoffs) {
    static constexpr std::pair<Save, Achievement> best[] = {
        {Save::WorldRecord, Achievement::WorldRecord}, {Save::Top10, Achievement::Top10}, {Save::Author, Achievement::Author},
        {Save::Gold, Achievement::Gold}, {Save::Silver, Achievement::Silver}, {Save::Bronze, Achievement::Bronze}};
    for (const auto& [save, achievement] : best)
        if (Qualifies(save, seconds, cutoffs)) return achievement;
    return Achievement::PersonalBest;
}
// The best a kept PB achieved; Unknown without the leaderboard's times, since it may be a world record.
Achievement Achieved(double seconds, Cutoffs cutoffs) {
    if (gFetch != Fetch::Ready) return Achievement::Unknown;
    cutoffs.worldRecord = gCutoffs.worldRecord;
    cutoffs.top10 = gCutoffs.top10;
    return BestOf(seconds, cutoffs);
}
// The place a time takes in the top ten as last read, sharing one with an equal time (as Qualifies does). The player's own
// entry there never counts against a personal best: it is slower.
int RankOf(double seconds, const Cutoffs& cutoffs) {
    const int64_t score = static_cast<int64_t>(std::llround(seconds * kScoreUnitsPerSecond));
    return 1 + static_cast<int>(std::count_if(cutoffs.board.begin(), cutoffs.board.end(), [&](int64_t s) { return s < score; }));
}
// The last top ten read, for ExpectedSeconds: it stays while an attempt's own fetch is under way.
struct KnownBoard {
    uint64_t handle = 0;
    Cutoffs cutoffs;
};
KnownBoard gKnownBoard;
uint64_t gAskedBoard = 0;
double gAskedBoardAt = 0;
Cutoffs TopTen(std::vector<steam::Entry> entries) {
    std::sort(entries.begin(), entries.end(), [](const steam::Entry& a, const steam::Entry& b) { return a.rank < b.rank; });
    Cutoffs cutoffs;
    cutoffs.worldRecord = entries.empty() ? kNoCutoff : entries.front().score;
    cutoffs.top10 = entries.size() < 10 ? kNoCutoff : entries[9].score;
    for (const auto& entry : entries) cutoffs.board.push_back(entry.score);
    return cutoffs;
}
// The Daily challenge has a leaderboard of its own, on a map that also has its usual one. In a daily everything about places
// and personal bests goes by the Daily's: the game's own record of the map would discard a run that wins the day.
struct Daily {
    bool on = false;
    std::string board, date;            // race::Track's
};
Daily gDaily;                           // the attempt's, as it was when it began
// The Steam handle of the leaderboard the current track is raced on: the Daily's, found by its name, or the map's. 0 while
// it isn't known; the map's never stands in for the Daily's.
constexpr double kFindBoardSeconds = 2, kAskBoardSeconds = 10;
struct FoundBoard {
    std::string name;
    uint64_t handle = 0;
    double askedAt = 0;
};
FoundBoard gDailyBoard;
uint64_t BoardHandle() {
    const auto& track = race::CurrentTrack();
    if (!track.daily) return ghosts::ActiveLeaderboardReady() ? ghosts::ActiveLeaderboardHandle() : 0;
    if (track.dailyBoard.empty()) return 0;
    const double now = game::Seconds();
    if (gDailyBoard.name == track.dailyBoard &&
        (gDailyBoard.handle || (now >= gDailyBoard.askedAt && now - gDailyBoard.askedAt < kFindBoardSeconds))) return gDailyBoard.handle;
    gDailyBoard = {track.dailyBoard, 0, now};
    steam::FindLeaderboard(track.dailyBoard, [name = track.dailyBoard](uint64_t handle) {
        if (handle && gDailyBoard.name == name) gDailyBoard.handle = handle;
    });
    return gDailyBoard.handle;
}
// The player's own time on a Daily's leaderboard, in its units; 0: none there yet.
struct OwnTime {
    std::string board;
    int64_t score = 0;
};
OwnTime gOwnTime;
std::string gAskedOwn;
double gAskedOwnAt = 0;
Fetch gOwnFetch = Fetch::None;                  // the attempt's: only a Daily's attempt asks
std::map<std::string, int64_t> gDailyTimes;     // the best finish on each Daily seen here: Steam may not have it yet
// The finish of the attempt in progress, once it is in gDailyTimes: what stood there before it.
bool gFinishNoted = false, gUnreadTold = false;
int64_t gDailyBefore = 0;
bool gNoPB = false;                             // Judge discarded a Daily's finish because it is no PB there
void AskOwnTime(uint64_t handle, const std::string& board, std::function<void(bool)> done) {
    gAskedOwn = board;
    gAskedOwnAt = game::Seconds();
    steam::DownloadOwnEntry(handle, [board, done = std::move(done)](bool ok, std::vector<steam::Entry> entries) {
        if (ok) gOwnTime = {board, entries.empty() ? 0 : entries.front().score};
        done(ok);
    });
}
int64_t Faster(int64_t a, int64_t b) { return a > 0 && b > 0 ? std::min(a, b) : std::max(a, b); }     // (0: none)
// The player's best time in a Daily, in seconds; 0 when there is none or it isn't known (yet).
double DailyBest(const std::string& board) {
    const double now = game::Seconds();
    if (gOwnTime.board != board && !(gAskedOwn == board && now >= gAskedOwnAt && now - gAskedOwnAt < kAskBoardSeconds))
        if (const uint64_t handle = race::CurrentTrack().dailyBoard == board ? BoardHandle() : 0) AskOwnTime(handle, board, [](bool) {});
    const auto seen = gDailyTimes.find(board);
    return static_cast<double>(Faster(gOwnTime.board == board ? gOwnTime.score : 0, seen == gDailyTimes.end() ? 0 : seen->second)) /
           kScoreUnitsPerSecond;
}
// Whether gKnownBoard is the current map's; asks for it when it isn't, at most every kAskBoardSeconds.
bool BoardKnown() {
    const uint64_t handle = BoardHandle();
    if (!handle) return false;
    if (gKnownBoard.handle == handle) return true;
    const double now = game::Seconds();
    if (gAskedBoard == handle && now >= gAskedBoardAt && now - gAskedBoardAt < kAskBoardSeconds) return false;
    gAskedBoard = handle;
    gAskedBoardAt = now;
    steam::DownloadEntries(handle, 1, 10, [handle](bool ok, std::vector<steam::Entry> entries) {
        if (ok) gKnownBoard = {handle, TopTen(std::move(entries))};
    });
    return gKnownBoard.handle == handle;
}
// The leaderboard's top ten as it stands when the attempt starts, which is what a WR or Top 10 run has to beat.
// Other save criteria only need it to tell how good a run was (Achieved), so quick restarts share one answer.
constexpr double kReuseFetchSeconds = 60;
// How often a leaderboard that could not be read is asked again while the attempt goes on.
constexpr double kRetryFetchSeconds = 2;
void StartFetch() {
    const uint64_t handle = BoardHandle();
    const auto underWay = [](Fetch fetch) { return fetch == Fetch::Ready || fetch == Fetch::Loading; };
    if (gSave != Save::WorldRecord && gSave != Save::Top10) {
        const double age = game::Seconds() - gFetchedAt;
        if (handle && handle == gFetchedBoard && age >= 0 && age < kReuseFetchSeconds &&
            underWay(gFetch) && (!gDaily.on || underWay(gOwnFetch)))
            return;
    }
    ++gFetchId;
    gFetch = gOwnFetch = Fetch::None;
    gCutoffs = {};
    const bool limited = gStopRules.owner == gOwner &&
                         (gStopRules.limit == TimeLimit::WorldRecord || gStopRules.limit == TimeLimit::Top10);
    if (gSave != Save::WorldRecord && gSave != Save::Top10 && !limited && !history::HasKeepSizes(gPlugin) &&
        !gIntros.count(gPlugin) && !gDaily.on)
        return;
    gFetchedBoard = handle;
    gFetchedAt = game::Seconds();
    if (!handle) {
        gFetch = Fetch::Failed;
        if (gDaily.on) gOwnFetch = Fetch::Failed;
        return;
    }
    gFetch = Fetch::Loading;
    const uint64_t id = gFetchId;
    if (gDaily.on) {
        gOwnFetch = Fetch::Loading;
        AskOwnTime(handle, gDaily.board, [id](bool ok) {
            if (id == gFetchId) gOwnFetch = ok ? Fetch::Ready : Fetch::Failed;
        });
    }
    steam::DownloadEntries(handle, 1, 10, [id, handle](bool ok, std::vector<steam::Entry> entries) {
        if (id != gFetchId) return;
        if (!ok) {
            gFetch = Fetch::Failed;
            return;
        }
        gCutoffs = TopTen(std::move(entries));
        gKnownBoard = {handle, gCutoffs};
        gFetch = Fetch::Ready;
    });
}

bool Fail(const std::string& message, const char* level = "error") {
    if (gCapture) {
        std::lock_guard lock(gCapture->mutex);
        gCapture->error = message;
    }
    hostlog::Write(level, gPlugin.empty() ? "recording" : gPlugin, message);
    return false;
}
std::wstring Target(const Clip& clip, double time) {
    const std::wstring track = history::CleanName(clip.track);
    const std::wstring player = history::CleanName(steam::PersonaName(steam::OwnSteamId()));
    if (track.empty() || player.empty()) return {};
    const ExactParts exact = Exact(time);
    wchar_t duration[80];
    std::swprintf(duration, 80, L"%lld-%02lld-%hs", exact.hours, exact.minutes, exact.seconds);
    const std::wstring run = history::FolderFor(gPlugin, gAttempt.directory, clip.track) + L"\\Ballest_" + track + L"_" +
                             duration + L"_" + player + (clip.clip ? L"_Clip" : L"");
    return history::SourceName(history::FreeRunName(run), gAttempt) + (gAttempt.mp4 ? L".mp4" : L".mkv");
}
bool RefuseOwner() {
    hostlog::Warn("recording: no recorder is enabled for the calling plugin");
    return false;
}
bool Owns(int owner) { return owner >= 0 && owner == gOwner && gCapture; }
// A copy of one of `owner`'s saved paths, empty when it has none.
std::string SavedPath(int owner, std::string SavedPaths::* path) {
    const auto it = gPaths.find(owner);
    if (it == gPaths.end()) return "";
    std::lock_guard lock(it->second->mutex);
    return (*it->second).*path;
}
void End(bool pb, double time = 0, const std::string& why = "") {     // why: the log's line for a discarded one
    if (!gActive.id) return;
    if (race::Complete()) gFinishSeen = gRun;
    const int64_t at = CaptureClock();
    gHitchWatch.RecordingEnds(game::Seconds());
    gActive.time = time;
    hostlog::Write("info", gPlugin.empty() ? "recording" : gPlugin,
                   pb ? (gActive.clip ? "Clip kept for saving" : "PB attempt kept for saving") : why.empty() ? "Attempt discarded: it ended without a finish" : why);
    if (pb) {
        const bool best = gUndecided > 0 && !gNoPB;     // (only a clip is kept without being a personal best)
        if (best) mapspot::Raced(gActive.map, gActive.daily);
        gActive.target = Target(gActive, time > 0 ? time : gClock);
        gActive.achievement = best ? Achieved(time, gKeptMedals) : Achievement::None;
        const bool placed = gActive.achievement == Achievement::Top10 || gActive.achievement == Achievement::WorldRecord;
        gActive.rank = placed ? RankOf(time, gCutoffs) : 0;
        gActive.board = gKeptBoard;
        // The clip has ended (`at`), so the game's moment of drawing the texts is not in it. Without the leaderboard the
        // card has only the time: a medal on it could be wrong, as the run may be a world record.
        if (gKeptIntro)
            gActive.intro = introparts::WithRun(*gKeptIntro, gActive.achievement, gActive.rank, time, std::time(nullptr), gActive.clip);
        gActive.introWanted = gIntros.count(gPlugin) != 0;
        gKeptIntro.reset();
        if (gActive.target.empty())
            Fail("Could not determine the map or player name; the recording will be retained as a temporary file", "warn");
    }
    {
        std::lock_guard lock(gCapture->mutex);
        gCapture->commands.push_back({Command::Finish, gActive, pb, at});
        if (pb) ++gCapture->finishing;
    }
    gActive = {};
    gFinishAt = -1;
    gHoldUntil = -1;
    gUndecided = 0;
    gKeptIntro.reset();
}

// A leaderboard cutoff in seconds; 0 when there is none.
double CutoffSeconds(int64_t score) {
    return score > 0 && score != kNoCutoff ? static_cast<double>(score) / kScoreUnitsPerSecond : 0;
}
// The author medal's time, never more than the next medal's: for about a second after a map opens the game shows a
// placeholder (20.000) for it, while the other medals are right from the start.
double AuthorSeconds(const race::Track& track) {
    for (const double next : {track.goldTime, track.silverTime, track.bronzeTime})
        if (next > 0) return std::min(track.authorTime, next);
    return track.authorTime;
}
// The slowest time a save criterion still keeps, as Qualifies and Judge have it: a better medal counts for a worse one, and
// only a personal best (`best`, 0: none yet) is ever kept. 0 when any time may still be kept. A record or tenth place that
// isn't known is no limit, not the author time Judge falls back to: it may be slower than that, and be read before the finish.
double CriterionSeconds(Save save, const Cutoffs& board, bool boardKnown, double best) {
    const auto& track = race::CurrentTrack();
    const auto place = [&](int64_t score) { return boardKnown ? CutoffSeconds(score) : 0; };
    double limit = 0;
    switch (save) {
        case Save::WorldRecord: limit = place(board.worldRecord); break;
        case Save::Top10: limit = place(board.top10); break;
        case Save::Bronze: limit = std::max(limit, track.bronzeTime); [[fallthrough]];
        case Save::Silver: limit = std::max(limit, track.silverTime); [[fallthrough]];
        case Save::Gold: limit = std::max(limit, track.goldTime); [[fallthrough]];
        case Save::Author: limit = std::max(limit, AuthorSeconds(track)); break;
        case Save::PersonalBest: break;
    }
    return limit > 0 && best > 0 ? std::min(limit, best) : std::max(limit, best);
}
// The race clock a limit stands for on this map, in seconds; 0 when it is none or isn't known. `board` holds the leaderboard's
// times if `boardKnown`, `best` is the player's best (0: none yet), `save` what is kept.
double TimeLimitSeconds(TimeLimit limit, const Cutoffs& board, bool boardKnown, double best, Save save) {
    const auto& track = race::CurrentTrack();
    switch (limit) {
        case TimeLimit::Never: return 0;
        case TimeLimit::WorldRecord: return boardKnown ? CutoffSeconds(board.worldRecord) : 0;
        case TimeLimit::Top10: return boardKnown ? CutoffSeconds(board.top10) : 0;
        case TimeLimit::Author: return AuthorSeconds(track);
        case TimeLimit::Gold: return track.goldTime;
        case TimeLimit::Silver: return track.silverTime;
        case TimeLimit::Bronze: return track.bronzeTime;
        case TimeLimit::PersonalBest: return best;
        case TimeLimit::Criterion: return CriterionSeconds(save, board, boardKnown, best);
        case TimeLimit::Custom: return gStopRules.customSeconds;
    }
    return 0;
}
// Whether something has been going on for `limit` seconds in one go (-1: never); `since` is when it began.
bool Lasted(bool on, int limit, double& since) {
    if (!on) {
        since = -1;
        return false;
    }
    if (since < 0) since = game::Seconds();
    return game::Seconds() - since >= limit;
}
// For the log: " for 45 s", " for 10 min", " for 2 h", nothing for no delay; a race time as "1:05.007".
std::string DelayText(int seconds) {
    if (seconds == 0) return "";
    if (seconds >= 3600 && seconds % 3600 == 0) return " for " + std::to_string(seconds / 3600) + " h";
    if (seconds >= 60 && seconds % 60 == 0) return " for " + std::to_string(seconds / 60) + " min";
    return " for " + std::to_string(seconds) + " s";
}
std::string ClockText(double seconds) {
    const long long ms = std::llround(std::max(seconds, 0.0) * 1000);
    char text[32];
    std::snprintf(text, sizeof text, "%lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
    return text;
}
const char* LimitName(TimeLimit limit) {
    switch (limit) {
        case TimeLimit::Never: break;
        case TimeLimit::WorldRecord: return "WR";
        case TimeLimit::Top10: return "Top 10";
        case TimeLimit::Author: return "Author";
        case TimeLimit::Gold: return "Gold";
        case TimeLimit::Silver: return "Silver";
        case TimeLimit::Bronze: return "Bronze";
        case TimeLimit::PersonalBest: return "PB";
        case TimeLimit::Criterion: return "Auto, from the output criteria";
        case TimeLimit::Custom: return "Custom";
    }
    return "";
}
const char* SaveName(Save save) {
    switch (save) {
        case Save::WorldRecord: return "WR";
        case Save::Top10: return "Top 10";
        case Save::Author: return "Author";
        case Save::Gold: return "Gold";
        case Save::Silver: return "Silver";
        case Save::Bronze: return "Bronze";
        case Save::PersonalBest: return "PB";
    }
    return "";
}
// For the log: the output criteria with the time it asks for, where that is known: "Gold, under 0:45.000".
std::string CriterionText() {
    const double limit = CriterionSeconds(gSave, gCutoffs, gFetch == Fetch::Ready, 0);
    return SaveName(gSave) + (limit > 0 ? ", under " + ClockText(limit) : std::string());
}
// The player's best before this attempt, 0: none known. A Daily's is only asked for when the attempt begins.
double BestBefore() { return gDaily.on ? DailyBest(gDaily.board) : gStopWatch.personalBest; }
// ... and when the attempt that begins is discarded early: "; discarded early when the timer passes 0:57.000 (PB), ...".
std::string StopRulesText() {
    const StopRules& rules = gStopRules;
    if (rules.owner != gOwner) return "";
    std::string text;
    const auto add = [&](const std::string& rule) { text += (text.empty() ? "; discarded early when " : ", ") + rule; };
    if (rules.limit != TimeLimit::Never) {
        const double limit = TimeLimitSeconds(rules.limit, gCutoffs, gFetch == Fetch::Ready, BestBefore(), gSave);
        add("the timer passes " + (limit > 0 ? ClockText(limit) : std::string("a time not known yet")) + " (" + LimitName(rules.limit) + ")");
    }
    if (rules.pausedSeconds >= 0) add("paused" + DelayText(rules.pausedSeconds));
    if (rules.freeCamSeconds >= 0) add("in free-cam" + DelayText(rules.freeCamSeconds));
    if (rules.unfocusedSeconds >= 0) add("not focused" + DelayText(rules.unfocusedSeconds));
    if (rules.atDeath) add("the ball dies");
    return text;
}
// Whether what gCapture->error says cost a run or stopped the recorder, rather than being a warning. Under its lock.
bool RunLostLocked() {
    return gCapture->finished || gCapture->recordingBlocked || (gCapture->attemptLost && !gStoppedByRule);
}
// A run that finishes while it isn't being recorded: the log says so and why, once, as its video will be missed.
void NoteMissedFinish() {
    if (!race::Complete()) gFinishSeen = -1;
    if (gActive.id || !race::OnTrack() || race::EditorTesting() || race::Practice() || !race::Complete()) return;
    const int run = race::RunId();
    if (run < 0 || run == gFinishSeen) return;
    gFinishSeen = run;
    std::string why = gSkipped;
    const char* level = "warn";
    gFetchedBoard = 0;          // its time may be on the leaderboard now: the next attempt asks again
    {
        std::lock_guard lock(gCapture->mutex);
        if (gStoppedByRule) {
            level = "info";
            why = "it was discarded early";
        } else if (RunLostLocked()) {
            level = "error";
            why = gCapture->error;
        }
    }
    const double elapsed = race::RaceElapsed();
    hostlog::Write(level, "recorder", "A run on " + race::CurrentTrack().name + " finished" +
                                          (elapsed > 0 ? " at about " + LengthText(std::llround(elapsed * 10000000)) : std::string()) +
                                          " but was not recorded" + (why.empty() ? "" : ": " + why));
}
// Why the attempt in progress is to be dropped now, or "" to go on. Only for one that isn't finished.
std::string StopReason() {
    const StopRules& rules = gStopRules;
    if (rules.owner != gOwner) return "";
    if (rules.atDeath && race::Falls() > gStopWatch.falls) return "the ball died";
    if (rules.pausedSeconds >= 0 && Lasted(race::PauseMenuOpen() && !draw::Inspecting(), rules.pausedSeconds, gStopWatch.pausedSince))
        return "paused" + DelayText(rules.pausedSeconds);
    if (rules.freeCamSeconds >= 0 && Lasted(draw::Inspecting(), rules.freeCamSeconds, gStopWatch.freeCamSince))
        return "in free-cam" + DelayText(rules.freeCamSeconds);
    if (rules.unfocusedSeconds >= 0 && Lasted(!game::InFront(), rules.unfocusedSeconds, gStopWatch.unfocusedSince))
        return "not focused" + DelayText(rules.unfocusedSeconds);
    const double limit = TimeLimitSeconds(rules.limit, gCutoffs, gFetch == Fetch::Ready, BestBefore(), gSave);
    if (limit > 0 && race::Active() && race::RaceElapsed() > limit + kTimeLimitGrace)
        return "the timer passed " + ClockText(limit) + " (" + LimitName(rules.limit) + ")";
    return "";
}

enum class Result { Waiting, NotPB, PB, Error };
Result Finished(double& elapsed) {
    eng::Obj controller = game::PlayerController(), ui = race::RaceUi();
    if (!controller || !ui) return Result::Waiting;
    eng::Obj library = eng::FindCdo("BallestCourseModeLibrary");
    eng::Obj result = library ? eng::Call(library, "GetAcceptedCourseResult", controller).ReturnObj() : nullptr;
    if (!result) return Result::Waiting;
    // The game's PB flag is valid only after it has prepared THIS accepted result, not the previous finish.
    if (eng::ReadObj(ui, "NativeAcceptedResult") != result) return Result::Waiting;
    const auto snapshot = eng::Call(result, "GetFinishSnapshot");
    size_t size = 0;
    const uint8_t* data = snapshot.Return(&size);
    const eng::Obj structure = snapshot.Fn() ? eng::StructOf(eng::FindProp(snapshot.Fn(), "ReturnValue")) : nullptr;
    const eng::Prop serial = structure ? eng::FindProp(structure, "AttemptSerial") : eng::Prop{};
    const eng::Prop time = structure ? eng::FindProp(structure, "ElapsedSeconds") : eng::Prop{};
    if (!data || !serial || !time || serial.size != 8 || time.size != 8 ||
        static_cast<size_t>(serial.offset + serial.size) > size || static_cast<size_t>(time.offset + time.size) > size)
        return Result::Error;
    int64_t attempt = 0;
    std::memcpy(&attempt, data + serial.offset, sizeof attempt);
    std::memcpy(&elapsed, data + time.offset, sizeof elapsed);
    if (static_cast<int>(attempt & 0x7fffffff) != gRun) return Result::Waiting;
    const eng::Prop flag = eng::FindProp(eng::ClassOf(ui), "NativeIsPersonalBest");
    if (!flag || eng::KindOf(flag) != "BoolProperty") return Result::Error;
    const auto valid = eng::Call(result, "IsValidResult");
    const auto eligible = eng::Call(result, "CanApplyPersonalBest");
    if (!valid.Invoked() || !eligible.Invoked()) return Result::Error;
    std::string why;
    if (!valid.ReturnBool() || !eligible.ReturnBool() || race::RunTainted(&why) ||
        !std::isfinite(elapsed) || elapsed <= 0) {
        hostlog::Write("info", gPlugin.empty() ? "recording" : gPlugin,
                       "attempt not a PB: valid " + std::string(valid.ReturnBool() ? "yes" : "no") + ", eligible " +
                       (eligible.ReturnBool() ? "yes" : "no") + (why.empty() ? "" : ", " + why));
        return Result::NotPB;
    }
    // In a daily the game's word may be about the map: every finish is judged by the Daily's own leaderboard (Judge).
    if (gDaily.on) return Result::PB;
    bool pb = false;
    if (!eng::ReadBool(ui, "NativeIsPersonalBest", &pb)) return Result::Error;
    return pb ? Result::PB : Result::NotPB;
}

enum class Verdict { Keep, Discard, Wait };
// Whether a finish in a daily is the player's best there (Keep), by their own time on its leaderboard and the ones made since.
// Without an answer it counts as one, unless a faster one was seen here: nothing is discarded because the call failed.
Verdict JudgeDaily(double seconds, bool last) {
    const int64_t score = std::max<int64_t>(1, std::llround(seconds * kScoreUnitsPerSecond));
    if (!gFinishNoted) {
        gFinishNoted = true;
        gDailyBefore = 0;
        if (!gDaily.board.empty()) {            // (one without a name can't be told from another day's)
            int64_t& best = gDailyTimes[gDaily.board];
            gDailyBefore = best;
            best = Faster(best, score);
        }
    }
    if (gDailyBefore > 0 && score > gDailyBefore) return Verdict::Discard;
    if (gOwnFetch == Fetch::Loading && !last) return Verdict::Wait;
    if (gOwnFetch != Fetch::Ready) {
        if (!std::exchange(gUnreadTold, true))
            hostlog::Write("warn", gPlugin.empty() ? "recording" : gPlugin,
                           "your time on the Daily's leaderboard could not be read; this run counts as a PB there");
        return Verdict::Keep;
    }
    // (An equal time is this very finish, should Steam have had it before it answered.)
    return gOwnTime.board == gDaily.board && gOwnTime.score > 0 && score > gOwnTime.score ? Verdict::Discard : Verdict::Keep;
}
// Whether a finished PB (its map's medals in gKeptMedals) is one the chosen save criterion keeps; Wait while the
// leaderboard's cutoffs are still coming, unless this is the `last` chance to tell. WR and Top 10 without the leaderboard
// go by the author medal's time instead, and on a map that has none every PB is kept.
Verdict Judge(double seconds, bool last) {
    gNoPB = false;
    if (gDaily.on) {
        const Verdict best = JudgeDaily(seconds, last);
        gNoPB = best == Verdict::Discard;
        if (best != Verdict::Keep) return best;
    }
    if (gSave == Save::WorldRecord || gSave == Save::Top10) {
        if (gFetch == Fetch::Loading && !last) return Verdict::Wait;
        if (gFetch != Fetch::Ready) {
            const bool keep = gKeptMedals.author <= 0 || Qualifies(Save::Author, seconds, gKeptMedals);
            hostlog::Write("warn", gPlugin.empty() ? "recording" : gPlugin,
                           "the leaderboard could not be read; this PB is judged by the author time instead (" +
                           (gKeptMedals.author > 0 ? std::to_string(gKeptMedals.author) + " s" : "none on this map, so it is kept") + ")");
            return keep ? Verdict::Keep : Verdict::Discard;
        }
    }
    Cutoffs cutoffs = gKeptMedals;
    cutoffs.worldRecord = gCutoffs.worldRecord;
    cutoffs.top10 = gCutoffs.top10;
    const bool known = gSave == Save::Author ? cutoffs.author > 0
                     : gSave == Save::Gold ? cutoffs.gold > 0 || cutoffs.author > 0
                     : gSave == Save::Silver ? cutoffs.silver > 0 || cutoffs.gold > 0 || cutoffs.author > 0
                     : gSave == Save::Bronze ? cutoffs.bronze > 0 || cutoffs.silver > 0 || cutoffs.gold > 0 || cutoffs.author > 0
                     : true;
    if (!known) {
        Fail("This map's medal times are unknown; the PB recording was discarded");
        return Verdict::Discard;
    }
    return Qualifies(gSave, seconds, cutoffs) ? Verdict::Keep : Verdict::Discard;
}
// The log's line for a PB that the output criteria doesn't keep.
std::string NotKeptText(double seconds) {
    if (gNoPB) return "Attempt discarded: finished in " + ExactTime(seconds) + ", which is no PB in the Daily challenge";
    return "Attempt discarded: finished in " + ExactTime(seconds) + ", a PB, but not one the output criteria keeps (" + CriterionText() + ")";
}
// Ends the attempt in progress when something else is taking it away (the track changed, a new attempt began, the
// recorder is being removed...): a verdict already judged Keep is still saved (its clip just won't reach as far into
// the results screen's reveal as it would have), a finished PB still waiting for the leaderboard is judged now, a clip is
// saved as far as it got, and anything else is discarded.
void EndPending() {
    if (gHoldUntil >= 0) End(true, gHoldElapsed);
    else if (gActive.clip) {
        if (gUndecided > 0) Judge(gUndecided, true);    // (kept anyway: only whether it is a Daily's PB)
        End(true, gUndecided);
    }
    else if (gUndecided > 0) End(Judge(gUndecided, true) == Verdict::Keep, gUndecided, NotKeptText(gUndecided));
    else End(false);
}
}

namespace {
std::wstring DefaultFolderW() {
    wchar_t videos[MAX_PATH]{};
    std::wstring base;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, SHGFP_TYPE_CURRENT, videos))) base = videos;
    else if (const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", videos, MAX_PATH); n && n < MAX_PATH)
        base = std::wstring(videos) + L"\\Videos";
    else base = L"C:\\Users\\Public\\Videos";
    return base + L"\\Ballest";
}
// A recorder that has not begun: its worker is started by the caller.
void NewCapture(int owner, const std::string& plugin, const Options& options) {
    gCapture = std::make_shared<CaptureState>();
    gCapture->plugin = plugin;
    gCapture->options = options;
    gCapture->paths = gPaths.try_emplace(owner, gCapture->paths).first->second;
    gCapture->inputOverlay = inputoverlay::GameTimeline();
    gOwner = owner;
    gStallWatch.Reset();
}
// The folder as one canonical absolute path: environment variables expanded, an empty one the default recordings folder,
// a relative one under it, and "..", "." and doubled or forward slashes resolved.
bool ResolveFolderW(const std::string& directory, std::wstring& out) {
    std::wstring input = eng::Widen(directory);
    const auto blank = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!input.empty() && blank(input.back())) input.pop_back();
    while (!input.empty() && blank(input.front())) input.erase(input.begin());
    if (input.size() >= 2 && input.front() == L'"' && input.back() == L'"') input = input.substr(1, input.size() - 2);
    std::wstring full;
    if (input.empty()) full = DefaultFolderW();
    else {
        const DWORD size = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
        if (!size || size > 32767) return false;
        std::wstring expanded(size, L'\0');
        if (!ExpandEnvironmentStringsW(input.c_str(), expanded.data(), size)) return false;
        expanded.resize(std::wcslen(expanded.c_str()));
        const auto separator = [](wchar_t c) { return c == L'\\' || c == L'/'; };
        // A drive ("C:\x", "C:x") or the root ("\x") and UNC paths say which disk they mean; anything else is relative.
        const bool placed = (expanded.size() >= 2 && expanded[1] == L':') || (!expanded.empty() && separator(expanded[0]));
        full = placed ? expanded : DefaultFolderW() + L"\\" + expanded;
    }
    const DWORD length = GetFullPathNameW(full.c_str(), 0, nullptr, nullptr);
    if (!length) return false;
    std::wstring path(length, L'\0');
    const DWORD written = GetFullPathNameW(full.c_str(), length, path.data(), nullptr);
    if (!written || written >= length) return false;
    path.resize(written);
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    out = path;
    return true;
}
}

std::string DefaultFolder() {
    std::wstring path;
    return ResolveFolderW("", path) ? eng::Narrow(path.c_str(), static_cast<int>(path.size())) : std::string();
}
std::string ResolveFolder(const std::string& directory) {
    std::wstring path;
    return ResolveFolderW(directory, path) ? eng::Narrow(path.c_str(), static_cast<int>(path.size())) : std::string();
}
bool GameSize(int& width, int& height) {
    width = height = 0;
    const auto window = static_cast<HWND>(game::WindowHandle());
    RECT area{};
    if (!window || !GetClientRect(window, &area) || area.right <= 0 || area.bottom <= 0) return false;
    width = area.right;
    height = area.bottom;
    return true;
}

// The current refresh rate of the monitor the game window is on, rounded to the nearest whole Hz; false if the
// window handle or the monitor's display settings aren't available.
bool DisplayRefreshRate(int& hertz) {
    hertz = 0;
    const auto window = static_cast<HWND>(game::WindowHandle());
    if (!window) return false;
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (!monitor) return false;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return false;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) || mode.dmDisplayFrequency <= 1) return false;
    hertz = static_cast<int>(mode.dmDisplayFrequency);
    return true;
}

bool Enable(int owner, const std::string& plugin, int width, int height, int fps, int megabits, int audioKbps,
            const std::string& directory, int spillMinutes, const std::string& save,
            int maxFileMb, bool reencode, bool deleteOriginal, const std::string& codec,
            bool hardware, bool autoBitrate, const std::string& reencodeCodec,
            bool reencodeHardware, int reencodeWidth, int reencodeHeight, int reencodeFps, int reencodeAudioKbps,
            int minVmaf, const std::string& reencodeDuringRun, int bufferMiB, bool reencodeMemory,
            const std::string& audioCodec, const std::string& reencodeAudioCodec) {
    if (owner < 0) return RefuseOwner();
    if (gCapture && !Owns(owner)) {
        hostlog::Write("warn", plugin, "Another plugin's recorder is already enabled");
        return false;
    }
    gPlugin = plugin;
    gEnableErrorOwner = owner;
    gEnableError.clear();
    if (width < 256 || width > 7680 || height < 144 || height > 4320 || width % 2 || height % 2 ||
        fps < 1 || fps > 600 || spillMinutes < 1 || spillMinutes > 1440 ||
        maxFileMb < 0 || maxFileMb > 100000)
        return Fail(gEnableError = "Use even dimensions of at least 256x144, 1-600 FPS, a 1-1440 minute memory threshold and a file size limit of 0-100000 MB");
    if (bufferMiB < 0)
        return Fail(gEnableError = "The memory buffer cannot be negative");
    if (reencodeMemory && !reencode)
        return Fail(gEnableError = "Re-encoding from memory requires re-encoding to be enabled");
    if (!AudioKbpsAllowed(audioKbps))
        return Fail(gEnableError = "Choose an audio bitrate of 32, 64, 96, 128, 160, 192, 256 or 320 kb/s");
    AudioCodec audio, reencodeAudio;
    if (!ParseAudioCodec(audioCodec, audio) || !ParseAudioCodec(reencodeAudioCodec, reencodeAudio))
        return Fail(gEnableError = kAudioCodecProblem);
    if (const char* problem = ReencodeProfileProblem(width, height, fps, audioKbps, reencodeWidth, reencodeHeight,
                                                     reencodeFps, reencodeAudioKbps, minVmaf))
        return Fail(gEnableError = problem);
    if (reencodeDuringRun != "pause" && reencodeDuringRun != "throttle")
        return Fail(gEnableError = "Choose pause or throttle for re-encoding while a run is active");
    const bool pyrowave = codec == "pyrowave";
    Codec video = Codec::H264, reencodeVideo = Codec::H264;
    if (!pyrowave && !ParseCodec(codec, video))
        return Fail(gEnableError = "Choose h264, h265, av1 or pyrowave");
    if (!pyrowave && !hardware)
        return Fail(gEnableError = "Recording has no software encoders; choose a codec with a graphics-card encoder");
    const unsigned maxMegabits = (pyrowave ? kMaxPyrowaveBitsPerSecond : kMaxVideoBitsPerSecond) / 1000000;
    if (megabits < 1 || static_cast<unsigned>(megabits) > maxMegabits)
        return Fail(gEnableError = "Choose a video bitrate of 1-" + std::to_string(maxMegabits) + " Mbps");
    if (reencodeCodec.empty()) reencodeVideo = video;
    else if (!ParseCodec(reencodeCodec, reencodeVideo))
        return Fail(gEnableError = "Choose h264, h265 or av1 to re-encode with");
    Save criterion = Save::PersonalBest;
    if (!ParseSave(save, criterion))
        return Fail(gEnableError = "Choose wr, top10, author, gold, silver, bronze or pb to decide which runs are saved");
    const auto window = static_cast<HWND>(game::WindowHandle());
    if (!window) return Fail(gEnableError = "Recording requires a visible game window");
    std::wstring folder;
    if (!ResolveFolderW(directory, folder)) return Fail(gEnableError = "Invalid recordings folder");
    const int created = SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS)
        return Fail(gEnableError = "Could not create recordings folder (error " + std::to_string(created) + ")");
    Options options;
    options.window = window;
    options.width = static_cast<unsigned>(width);
    options.height = static_cast<unsigned>(height);
    options.fps = static_cast<unsigned>(fps);
    options.bitrate = static_cast<unsigned>(megabits) * 1000000;
    options.autoBitrate = autoBitrate;
    options.audioBitrate = static_cast<unsigned>(audioKbps) * 1000;
    options.audioCodec = audio;
    options.reencodeAudioCodec = reencodeAudio;
    options.directory = folder;
    options.mp4 = false;          // real-time recording is always MKV; re-encoding is always MP4 (its own Options)
    options.rawOutput = false;    // raw NV12 output can no longer be chosen for new recordings
    options.pyrowave = pyrowave;
    options.codec = video;
    options.reencodeCodec = reencodeVideo;
    options.reencodeHardware = reencodeCodec.empty() ? hardware : reencodeHardware;
    options.reencodeWidth = static_cast<unsigned>(reencodeWidth);
    options.reencodeHeight = static_cast<unsigned>(reencodeHeight);
    options.reencodeFps = static_cast<unsigned>(reencodeFps);
    options.reencodeAudioBitrate = static_cast<unsigned>(reencodeAudioKbps) * 1000;
    options.minVmaf = static_cast<unsigned>(minVmaf);
    options.reencodeDuringRun = reencodeDuringRun == "throttle" ? RunPolicy::Throttle : RunPolicy::Pause;
    options.hardware = hardware;
    options.spillSeconds = static_cast<unsigned>(spillMinutes) * 60;
    options.bufferBytes = static_cast<uint64_t>(bufferMiB) * 1048576;
    options.maxBytes = MegabytesToBytes(static_cast<unsigned>(maxFileMb));
    options.save = save;
    if (const auto fit = gFits.find(plugin); fit != gFits.end()) std::tie(options.fitSize, options.fitRate) = fit->second;
    options.reencode = reencode;
    options.deleteOriginal = reencode && deleteOriginal;
    options.reencodeMemory = reencodeMemory;
    // Re-encodes already queued or running follow at once; only what is recorded waits for the next attempt.
    history::SetRunPolicy(plugin, options.reencodeDuringRun);
    if (gCapture && !gCapture->finished) {
        // The plugin changed a setting while recording is on: it applies from the next attempt, never to one under way.
        std::lock_guard lock(gCapture->mutex);
        // The recorder lowered the resolution/frame rate and the plugin has not picked that up yet: its old values
        // must not undo them.
        const auto& lowered = gCapture->lowered;
        if (lowered && options.width == lowered->fromWidth && options.height == lowered->fromHeight) {
            options.width = lowered->width;
            options.height = lowered->height;
        }
        const auto& loweredFps = gCapture->loweredFps;
        if (loweredFps && options.fps == loweredFps->fromFps) options.fps = loweredFps->fps;
        gCapture->pending = options;
        gCapture->error.clear();
        return true;
    }
    if (gCapture) RemoveOwner(owner);
    NewCapture(owner, plugin, options);
    gRun = race::RunId();
    gGeneration = game::Generation();
    gLoggedError.clear();
    gActive = {};
    std::thread(CaptureWorker, gCapture).detach();
    gFinishSeen = race::Complete() ? gRun : -1;
    gSkipped = "the recorder was turned on during it";
    hostlog::Write("info", "recorder", "Recorder on: " + DescribeRecording(options) + "; it starts with the next attempt. Kept runs are " +
                                           (options.reencode ? "re-encoded: " + DescribeReencode(options) : std::string("not re-encoded")));
    return true;
}

bool PlanReencode(int width, int height, int fps, int audioKbps, int reencodeWidth, int reencodeHeight, int reencodeFps,
                  int reencodeAudioKbps, const std::string& codec, bool hardware, int maxFileMb, int minVmaf, double seconds,
                  int& vmaf, int& files, double& megabytesPerFile, const std::string& reencodeAudioCodec) {
    vmaf = 0;
    files = 0;
    megabytesPerFile = 0;
    AudioCodec audio = AudioCodec::Auto;
    Codec video = Codec::H264;
    if (width < 256 || width > 7680 || height < 144 || height > 4320 || width % 2 || height % 2 || fps < 1 || fps > 600 ||
        maxFileMb < 0 || maxFileMb > 100000 || !AudioKbpsAllowed(audioKbps) || !(seconds >= 0) ||
        !ParseAudioCodec(reencodeAudioCodec, audio) ||
        !ParseCodec(codec, video) ||
        ReencodeProfileProblem(width, height, fps, audioKbps, reencodeWidth, reencodeHeight, reencodeFps,
                               reencodeAudioKbps, minVmaf))
        return false;
    const PictureSize size = ReencodeTargetSize(static_cast<unsigned>(width), static_cast<unsigned>(height),
                                                static_cast<unsigned>(reencodeWidth), static_cast<unsigned>(reencodeHeight));
    const unsigned rate = static_cast<unsigned>(reencodeFps ? reencodeFps : fps);
    // The audio rate really written, as the re-encode itself does.
    const unsigned audioBits = PlannedAudioBits(audio, static_cast<unsigned>(reencodeAudioKbps ? reencodeAudioKbps : audioKbps) * 1000);
    const RateModel model = RateModel::For(video, hardware);
    const Plan plan = PlanFor(model, size.width, size.height, rate, audioBits, seconds,
                              MegabytesToBytes(static_cast<unsigned>(maxFileMb)), static_cast<unsigned>(minVmaf));
    vmaf = static_cast<int>(plan.vmaf);
    files = static_cast<int>(plan.files);
    megabytesPerFile = plan.bytesPerFile / 1048576.0;
    return true;
}

bool SetStopRules(int owner, int pausedSeconds, int freeCamSeconds, const std::string& timeLimit, double customSeconds,
                  bool atDeath, int unfocusedSeconds) {
    if (owner < 0) return RefuseOwner();
    StopRules rules{owner, pausedSeconds, freeCamSeconds, TimeLimit::Never, customSeconds, atDeath, unfocusedSeconds};
    const auto valid = [](int seconds) { return seconds >= -1 && seconds <= kLongestStopSeconds; };
    if (!valid(pausedSeconds) || !valid(freeCamSeconds) || !valid(unfocusedSeconds) || !ParseTimeLimit(timeLimit, rules.limit) ||
        (rules.limit == TimeLimit::Custom && !(customSeconds > 0 && std::isfinite(customSeconds)))) {
        hostlog::Warn("recording: SetStopRules takes -1 to 86400 seconds, a known time limit and a custom one above 0");
        return false;
    }
    if (gCapture && !Owns(owner)) return false;     // another plugin's recorder
    gStopRules = rules;
    return true;
}

bool RequestClip(int owner) {
    if (!Owns(owner) || !gActive.id) return false;
    if (gActive.clip) return true;
    {
        // The worker may have lost the attempt a moment ago, before the game thread's next look at it.
        std::lock_guard lock(gCapture->mutex);
        if (gCapture->attemptLost || gCapture->finished) return false;
        gCapture->clipId = gActive.id;
    }
    gActive.clip = true;
    if (!gKeptIntro) gKeptIntro = introparts::Now();        // (once the run has ended the map may be another)
    gKeptBoard = gDaily.on ? gDaily.board : ghosts::ActiveLeaderboardName();
    hostlog::Write("info", "recorder", "Clip requested at " + ClockText(race::RaceElapsed()) + " on " + gActive.track +
                                           ": this run is kept however it ends");
    return true;
}

void SetReencodeFit(const std::string& plugin, bool size, bool rate) { gFits[plugin] = {size, rate}; }
bool FitReencode(int width, int height, int fps, int audioKbps, const std::string& codec, bool hardware, int maxFileMb,
                 int minVmaf, double seconds, bool size, bool rate, int& fitWidth, int& fitHeight, int& fitFps,
                 const std::string& audioCodec) {
    fitWidth = fitHeight = fitFps = 0;
    int vmaf = 0, files = 0;
    double megabytes = 0;
    if (!PlanReencode(width, height, fps, audioKbps, 0, 0, 0, 0, codec, hardware, maxFileMb, minVmaf, seconds, vmaf, files, megabytes,
                      audioCodec))
        return false;
    AudioCodec audio = AudioCodec::Auto;
    Codec video = Codec::H264;
    ParseAudioCodec(audioCodec, audio);             // (PlanReencode took both)
    ParseCodec(codec, video);
    const RateModel model = RateModel::For(video, hardware);
    const FitChoice fit = FitProfile(model, {static_cast<unsigned>(width), static_cast<unsigned>(height)}, static_cast<unsigned>(fps),
                                     PlannedAudioBits(audio, static_cast<unsigned>(audioKbps) * 1000), seconds,
                                     MegabytesToBytes(static_cast<unsigned>(maxFileMb)), static_cast<unsigned>(minVmaf), size, rate);
    fitWidth = static_cast<int>(fit.size.width);
    fitHeight = static_cast<int>(fit.size.height);
    fitFps = static_cast<int>(fit.fps);
    return true;
}
double ExpectedSeconds(const std::string& save) {
    Save criterion;
    const auto& track = race::CurrentTrack();
    if (!race::OnTrack() || track.key.empty() || !ParseSave(save, criterion)) return 0;
    const bool board = (criterion == Save::WorldRecord || criterion == Save::Top10) && BoardKnown();
    const double kept = CriterionSeconds(criterion, gKnownBoard.cutoffs, board, PersonalBest(track));
    if (kept > 0) return kept;
    return kFirstRunFactor * std::max({track.bronzeTime, track.silverTime, track.goldTime, AuthorSeconds(track)});
}
double StopTimeLimit(const std::string& timeLimit, const std::string& save) {
    TimeLimit limit;
    Save criterion;
    const auto& track = race::CurrentTrack();
    if (!race::OnTrack() || track.key.empty() || !ParseTimeLimit(timeLimit, limit) || !ParseSave(save, criterion)) return 0;
    if (limit == TimeLimit::Never || limit == TimeLimit::Custom) return 0;
    const bool places = limit == TimeLimit::WorldRecord || limit == TimeLimit::Top10 ||
                        (limit == TimeLimit::Criterion && (criterion == Save::WorldRecord || criterion == Save::Top10));
    return TimeLimitSeconds(limit, gKnownBoard.cutoffs, places && BoardKnown(), PersonalBest(track), criterion);
}
void SetIntro(const std::string& plugin, bool on) {
    if (on) gIntros.insert(plugin);
    else gIntros.erase(plugin);
}
void ShowInputOverlay(int owner, bool duringGameplay, bool inRecordings) {
    if (duringGameplay || inRecordings) gInputOverlays[owner] = {duringGameplay, inRecordings};
    else gInputOverlays.erase(owner);
}

void RemoveOwner(int owner) {
    if (!Owns(owner)) return;
    EndPending();               // before the stop: the worker carries out what was queued ahead of it
    gCapture->stop = true;
    gRetiring.push_back(gCapture);
    gCapture.reset();
    gOwner = -1;
}

void Shutdown() {
    RemoveOwner(gOwner);
    gLeaving = true;
    recordcheck::Stop();
    Frame();
    // No more frames to say when a race ends: the re-encodes still going stop waiting for one.
    history::RunActive() = false;
}

namespace {
// The worker hangs, in a call that may never return: it is left behind and a new one takes over, with the settings chosen
// last. Should the call return after all, the old one still saves a run that was to be kept, and ends.
void ReplaceHungWorker() {
    const bool kept = gHoldUntil >= 0 || gUndecided > 0 || gActive.clip, recording = gActive.id != 0;
    // A run whose timer hasn't started (a reset, say) is begun once the new worker is ready; one under way not halfway.
    const bool begun = race::Active() || race::Complete();
    if (kept) EndPending();
    else End(false, 0, begun ? "The attempt in progress is lost: the recorder hangs" : "The recorder froze: a new one is started and records this attempt");
    const auto hung = gCapture;
    std::optional<CaptureState::LoweredSize> lowered;
    std::optional<CaptureState::LoweredFps> loweredFps;
    Options options;
    std::string encoder;
    {
        std::lock_guard lock(hung->mutex);
        encoder = EncoderKey(hung->options);
        options = hung->pending ? *hung->pending : hung->options;
        lowered = hung->lowered;
        loweredFps = hung->loweredFps;
    }
    hung->abandoned = true;
    hung->stop = true;
    gRetiring.push_back(hung);
    const bool again = gReplaced < kMostReplaced;
    const bool another = InVideoEncoder(hung->doing.load()) && ++gHangs[encoder] >= kHangsBeforeAnother;
    std::string error = "The recorder hung (" + std::string(hung->doing.load()) + ") and was ";
    error += again ? "started again" : "stopped; restart the game to record again";
    if (kept) error += ". The run that was to be saved is probably lost";
    else if (recording && begun) error += "; the current run is not being recorded";
    hostlog::Write(!again || kept || (recording && begun) ? "error" : "warn", "recorder", error);

    NewCapture(gOwner, hung->plugin, options);
    gCapture->lowered = lowered;            // the plugin may not have taken these yet
    gCapture->loweredFps = loweredFps;
    if (another && again) gCapture->frozenEncoder = encoder;
    gCapture->error = gLoggedError = error;
    gCapture->attemptLost = recording && begun;
    gStoppedByRule = false;
    gRun = begun ? race::RunId() : -1;
    if (!again) {
        gCapture->finished = true;
        return;
    }
    ++gReplaced;
    std::thread(CaptureWorker, gCapture).detach();
}
}

void Frame() {
    // Re-encodes (their own threads) pause or slow down while a race is on; this is the one place that knows. Counting
    // down counts too: the recorder starts capturing at the 3-2-1, so a re-encode must not compete with it for frames
    // from there.
    if (!gLeaving) mapspot::Frame();
    history::RunActive() = race::OnTrack() && (race::Active() || race::Countdown()) && !race::Complete();
    for (auto it = gRetiring.begin(); it != gRetiring.end();) {
        if (!(*it)->finished || (*it)->saves) { ++it; continue; }
        const auto retired = *it;
        std::lock_guard lock(retired->mutex);
        if (!retired->error.empty() && retired->error != retired->loggedError) hostlog::Write("warn", "recorder", retired->error);
        it = gRetiring.erase(it);
    }
    if (!gLeaving) {
        recordcheck::Frame();
        introparts::OlderFrame();
        bool onScreen = false, recorded = false;
        for (const auto& [owner, where] : gInputOverlays) {
            onScreen = onScreen || where.duringGameplay;
            recorded = recorded || where.inRecordings;
        }
        const auto own = gInputOverlays.find(gOwner);
        const bool overlay = gCapture && !gCapture->finished && own != gInputOverlays.end() && own->second.inRecordings &&
                             !race::EditorTesting();
        unsigned width = 0, height = 0;
        if (overlay) {
            std::lock_guard lock(gCapture->mutex);
            width = gCapture->options.width;
            height = gCapture->options.height;
        }
        // The game's own is both on screen and in recordings, or neither: with one of the two asked for, it gives way. With the
        // recorder off there is no recording to keep it out of, so the player gets the game's own rather than the copy.
        const bool recorderOn = gCapture && !gCapture->finished;
        inputoverlay::Frame(overlay, width, height, onScreen && recorderOn,
                            onScreen && !recorderOn ? inputoverlay::Own::Shown
                            : onScreen != recorded  ? inputoverlay::Own::Hidden : inputoverlay::Own::AsSet);
    }
    if (!gCapture) return;
    if (gCapture->finished || !gCapture->watched) gStallWatch.Reset();
    else {
        // A working loop takes its commands every few milliseconds. When a reset's are left lying, the run it begins can
        // still be saved by a new worker, so that isn't put off for as long as a silence nobody waits on.
        bool wanted = false;
        if (!gCapture->slowStep) {
            std::lock_guard lock(gCapture->mutex);
            wanted = !gCapture->commands.empty();
        }
        if (gStallWatch.Stalled(gCapture->beats, CaptureClock(), wanted)) ReplaceHungWorker();
    }
    introparts::Frame();
    NoteMissedFinish();
    {
        std::lock_guard lock(gCapture->mutex);
        if (!gCapture->error.empty() && gCapture->error != gLoggedError) {
            gLoggedError = gCapture->error;
            if (gLoggedError != gCapture->loggedError) hostlog::Write(RunLostLocked() ? "error" : "warn", "recorder", gLoggedError);
        }
        if (!gCapture->ready) {
            // Only an attempt whose timer started before the recorder was ready is lost. One still counting down is left
            // for the code below to begin once the recorder is: a quick restart after a dropped attempt gets here while
            // the encoder is being made again (about 0.2 s), and only loses that much of the 3-2-1.
            const int run = race::RunId();
            if (run >= 0 && run != gRun && race::Active() && !gCapture->finished) {     // (that one's error stays)
                gCapture->error = "Recorder is still preparing; the current run is not being recorded";
                gLoggedError.clear();       // said for every run that is lost
                gCapture->attemptLost = true;
                gStoppedByRule = false;
                gRun = run;
            }
            gGeneration = game::Generation();
            return;
        }
    }
    if (gActive.clip) {
        std::string cut;
        {
            std::lock_guard lock(gCapture->mutex);
            cut.swap(gCapture->cutShort);
        }
        if (!cut.empty()) {
            hostlog::Write("warn", "recorder", "The clip ends before its run does: " + cut);
            EndPending();
            std::lock_guard lock(gCapture->mutex);
            gCapture->error = gLoggedError = cut + "; the clip was saved up to there";
            gCapture->attemptLost = true;       // (the rest of the run is)
            gStoppedByRule = false;
        }
    }
    const int generation = game::Generation();
    if (generation != gGeneration) {
        EndPending();
        gGeneration = generation;
        gRun = -1;
    }
    if (!race::OnTrack() || race::EditorTesting() || race::Practice()) {
        EndPending();
        gRun = race::RunId();
        std::lock_guard lock(gCapture->mutex);
        gCapture->attemptLost = false;
        gStoppedByRule = false;
        return;
    }
    if (gActive.id && race::Complete()) {
        if (gFinishAt < 0) gFinishAt = game::Seconds();
        if (gHoldUntil >= 0) {
            // The verdict is already Keep: keep capturing so the clip reaches into the results screen's reveal
            // instead of cutting the instant the game accepted the finish.
            if (game::Seconds() >= gHoldUntil) End(true, gHoldElapsed);
            return;
        }
        double elapsed = 0;
        const Result result = Finished(elapsed);
        if (result == Result::PB || result == Result::NotPB) {
            if (result == Result::PB && gUndecided <= 0) {
                gUndecided = elapsed;
                gKeptMedals = MedalCutoffs();
                gKeptIntro = introparts::Now();
                gKeptBoard = gDaily.on ? gDaily.board : ghosts::ActiveLeaderboardName();
            }
            const bool last = game::Seconds() - gFinishAt > kResultSeconds;
            const Verdict verdict = result == Result::PB ? Judge(elapsed, last) : Verdict::Discard;
            if (verdict == Verdict::Keep || (verdict == Verdict::Discard && gActive.clip)) {
                const int medal = localrecords::Medal(race::CurrentTrack().name);
                gHoldUntil = game::Seconds() + kResultsHoldSeconds + MedalHoldBonus(gPriorMedal, medal);
                gHoldElapsed = elapsed;
                hostlog::Write("info", "recorder", "Run finished in " + ExactTime(elapsed) + ", " +
                                                       (verdict == Verdict::Keep ? "a PB the output criteria keeps (" + CriterionText() + ")"
                                                                                 : std::string("kept as a clip")) +
                                                       "; recording its results too");
                return;
            }
            if (verdict == Verdict::Discard) {
                End(false, 0, result == Result::PB ? NotKeptText(elapsed) : "Attempt discarded: finished in " + ExactTime(elapsed) + ", which is no PB");
                return;
            }
            return;     // Verdict::Wait: the leaderboard's cutoffs are still coming; try again next frame.
        }
        if (result == Result::Error || game::Seconds() - gFinishAt > kResultSeconds) {
            if (gActive.clip) {         // (its time is the clock's: about right)
                hostlog::Write("warn", "recorder", "The game did not say how this run ended; it is kept as a clip");
                End(true, gClock);
                return;
            }
            Fail(result == Result::Error ? "Could not verify the game's PB result; this recording was discarded"
                                         : "The game did not say in time whether this run is a PB; this recording was discarded");
            End(false, 0, "Attempt discarded: finished, but whether it is a PB isn't known");
        }
        return;
    }
    if (gActive.id && !gActive.clockAt && race::Active() && race::RunId() == gRun) {
        // The clock is a little into the run by the first frame that sees it going.
        if (const double elapsed = race::RaceElapsed(); elapsed >= 0)
            gActive.clockAt = CaptureClock() - std::llround(elapsed * 10000000);
    }
    if (gActive.id && race::Active() && race::RunId() == gRun) gClock = std::max(gClock, race::RaceElapsed());
    if (gActive.id) {
        // The game said only now that this is the Daily (or which leaderboard it has).
        if (const auto& track = race::CurrentTrack(); track.daily && (!gDaily.on || gDaily.board != track.dailyBoard)) {
            gDaily = {true, track.dailyBoard, track.dailyDate};
            gActive.daily = gDaily.date;
            StartFetch();
        }
        // Failed for now: the game may not have had the map's leaderboard yet, or the connection was gone for a moment.
        const double asked = game::Seconds() - gFetchedAt;
        if ((gFetch == Fetch::Failed || gOwnFetch == Fetch::Failed) && (asked < 0 || asked >= kRetryFetchSeconds)) StartFetch();
        const std::string why = gActive.clip ? "" : StopReason();
        if (!why.empty()) {
            End(false, 0, "Stopped recording the current run on " + gActive.track + " at " + ClockText(race::RaceElapsed()) + ": " + why);
            std::lock_guard lock(gCapture->mutex);
            gCapture->attemptLost = true;       // the status icon says so until the next attempt
            gStoppedByRule = true;
        }
    }
    const int run = race::RunId();
    if (run < 0) return; // A checkpoint respawn may briefly remove the pawn; it is not a new attempt.
    if (run == gRun) return;
    EndPending();
    if (!race::Active()) {
        // New settings (or a step down) are taken between two attempts, and a restart leaves no time there: the one just
        // ended and the next would reach the recorder together, run after run. While this one still counts down it can
        // wait for that; it begins once the recorder is ready again (see above).
        std::lock_guard lock(gCapture->mutex);
        if (!gCapture->commands.empty() && (gCapture->pending || gCapture->lowerNext)) {
            gCapture->ready = false;
            gRun = -1;
            return;
        }
    }
    if (!race::Active() && !race::Countdown()) return;
    gRun = run;
    {
        std::lock_guard lock(gCapture->mutex);
        gCapture->attemptLost = false;      // a new attempt: what went wrong with the last one is over
        gStoppedByRule = false;
    }
    std::string why;
    const auto& track = race::CurrentTrack();
    const bool tainted = race::RunTainted(&why);
    if (tainted || track.key.empty() || track.name.empty()) {
        gSkipped = !tainted ? "the game did not say which map this is" : why.empty() ? "the run doesn't count" : why;
        hostlog::Write("warn", "recorder", "This attempt is not recorded: " + gSkipped);
        return;
    }
    gSkipped.clear();
    gPriorMedal = localrecords::Medal(track.name);   // before this attempt can change it
    std::lock_guard lock(gCapture->mutex);
    // Settings are read here, under the lock the worker applies new ones with, and stay the attempt's until it ends.
    if (!gCapture->ready) {     // since the check above: the next frame's decides whether the run is lost or can wait
        gRun = -1;
        return;
    }
    gAttempt = gCapture->options;
    if (!ParseSave(gAttempt.save, gSave)) gSave = Save::PersonalBest;
    gActive = {++gSerial, gAttempt.directory + L"\\.attempt-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
               std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(gSerial) +
               (gAttempt.mp4 ? L".mp4" : L".mkv"), track.name, 0, {}, {}};
    gDaily = {track.daily, track.dailyBoard, track.dailyDate};
    gActive.daily = gDaily.date;
    gActive.map = track.key;
    gFinishNoted = gUnreadTold = false;
    if (const double expected = ExpectedSeconds(gAttempt.save); expected > 0) gActive.expected = expected + kAroundRunSeconds;
    StartFetch();
    gStopWatch = {race::Falls(), gDaily.on ? 0 : PersonalBest(track)};
    gClock = 0;
    gCapture->error.clear();
    gLoggedError.clear();
    hostlog::Write("info", "recorder", "Attempt " + std::to_string(gSerial) + " begins on " + track.name +
                                           (gDaily.on ? " (Daily challenge of " + gDaily.date + ")" : std::string()) + ": " + DescribeRecording(gAttempt) +
                                           "; kept if it is a PB (output criteria: " + CriterionText() + ")" + StopRulesText());
    gCapture->commands.push_back({Command::Begin, gActive, false, CaptureClock()});
}

std::string State(int owner) {
    if (!Owns(owner)) return "off";
    std::lock_guard lock(gCapture->mutex);
    if (gCapture->finished) return "error";
    if (!gCapture->ready) return "starting";
    return gCapture->recording ? "recording" : "armed";
}
std::string Error(int owner) {
    if (!Owns(owner)) return owner == gEnableErrorOwner ? gEnableError : "";
    std::lock_guard lock(gCapture->mutex);
    return gCapture->error;
}
std::string Problem(int owner) {
    const std::string error = Error(owner);
    if (!Owns(owner)) return error.empty() ? "" : "error";         // it could not be turned on
    std::lock_guard lock(gCapture->mutex);
    if (gCapture->finished ? !error.empty() : gCapture->recordingBlocked || (gCapture->attemptLost && !gStoppedByRule)) return "error";
    return !error.empty() || gCapture->recordingDegraded ? "warning" : "";
}
std::string LastSaved(int owner) {
    return SavedPath(owner, &SavedPaths::saved);
}
std::string LastReencoded(int owner) {
    return SavedPath(owner, &SavedPaths::reencoded);
}
void ShowInFolder(int owner, bool reencoded) {
    const std::string path = SavedPath(owner, reencoded ? &SavedPaths::reencoded : &SavedPaths::saved);
    if (!path.empty()) ShowFile(eng::Widen(path));
}
namespace {
std::wstring FolderOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}
void OpenExplorer(const std::wstring& argument) {
    wchar_t windows[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(windows, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(windows, n) + L"\\explorer.exe\" " + argument;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        hostlog::Warn("recording: could not open File Explorer (" + std::to_string(GetLastError()) + ")");
    }
}
}
// Explorer can take longer than a plugin's time budget to start, so it is started from a thread of its own.
void ShowFile(const std::wstring& path) {
    std::thread([path] {
        if (FileExists(path)) OpenExplorer(L"/select,\"" + path + L"\"");
        else if (!FolderOf(path).empty()) OpenExplorer(L"\"" + FolderOf(path) + L"\"");
    }).detach();
}
void ShowFolder(const std::vector<std::wstring>& files) {
    std::thread([files] {
        auto shown = std::find_if(files.begin(), files.end(), FileExists);
        if (shown == files.end())
            shown = std::find_if(files.begin(), files.end(), [](const std::wstring& file) { return FileExists(FolderOf(file)); });
        if (shown != files.end() && !FolderOf(*shown).empty()) OpenExplorer(L"\"" + FolderOf(*shown) + L"\"");
    }).detach();
}
namespace {
// A re-encode asked for by hand or left by an earlier session: on a thread of its own, which waits for its turn.
bool StartJob(uint64_t job) {
    try {
        std::thread(RunJob, job).detach();
        return true;
    } catch (const std::system_error&) {
        history::Drop(job, "Could not start a thread for this re-encode");
        return false;
    }
}
bool SourceUsable(const std::string& plugin, uint64_t id, history::Source& source, std::string& error) {
    if (!history::Find(id, source) || source.plugin != plugin) error = "There is no such recording";
    else if (source.state != history::SourceState::Disk && source.state != history::SourceState::Memory)
        error = "The source recording is not available";
    return error.empty();
}
}
uint64_t ReencodeAgain(const std::string& plugin, uint64_t id, const std::string& codec, bool hardware, int width,
                       int height, int fps, int audioKbps, int maxFileMb, int minVmaf, const std::string& duringRun,
                       std::string& error, const std::string& audioCodec) {
    error.clear();
    history::Source source;
    if (!SourceUsable(plugin, id, source, error)) return 0;
    AudioCodec audio = AudioCodec::Auto;
    Options options = source.options;
    if (!ParseCodec(codec, options.reencodeCodec)) error = "Choose h264, h265 or av1 to re-encode with";
    else if (!ParseAudioCodec(audioCodec, audio)) error = kAudioCodecProblem;
    else if (duringRun != "pause" && duringRun != "throttle") error = "Choose pause or throttle for re-encoding while a run is active";
    else if (maxFileMb < 0 || maxFileMb > 100000) error = "Use a file size limit of 0-100000 MB";
    else if (const char* problem = ReencodeProfileProblem(
                 static_cast<int>(options.width), static_cast<int>(options.height), static_cast<int>(options.fps),
                 static_cast<int>(options.audioBitrate / 1000), width, height, fps, audioKbps, minVmaf))
        error = problem;
    if (!error.empty()) return 0;
    options.reencode = true;
    options.fitSize = options.fitRate = false;     // the player picked the picture and rate
    options.deleteOriginal = false;
    options.intro = gIntros.count(plugin) != 0;
    options.reencodeHardware = hardware;
    options.reencodeWidth = static_cast<unsigned>(width);
    options.reencodeHeight = static_cast<unsigned>(height);
    options.reencodeFps = static_cast<unsigned>(fps);
    options.reencodeAudioBitrate = static_cast<unsigned>(audioKbps) * 1000;
    options.reencodeAudioCodec = audio;
    options.maxBytes = MegabytesToBytes(static_cast<unsigned>(maxFileMb));
    options.minVmaf = static_cast<unsigned>(minVmaf);
    options.reencodeDuringRun = duringRun == "throttle" ? RunPolicy::Throttle : RunPolicy::Pause;
    history::SetRunPolicy(plugin, options.reencodeDuringRun);
    const uint64_t job = history::AddJob(id, options, true);
    if (StartJob(job)) return job;
    error = "Could not start the re-encode";
    return 0;
}
uint64_t RetryReencode(const std::string& plugin, uint64_t id, std::string& error) {
    error.clear();
    history::Job job;
    history::Source source;
    if (!history::FindJob(id, job) || job.state != history::JobState::Failed) error = "There is no such failed re-encode";
    else SourceUsable(plugin, job.source, source, error);
    if (!error.empty()) return 0;
    const uint64_t again = history::AddJob(job.source, job.options, true);
    if (StartJob(again)) return again;
    error = "Could not start the re-encode";
    return 0;
}
int ResumeReencodes(const std::string& plugin, const std::string& duringRun) {
    history::SetRunPolicy(plugin, duringRun == "throttle" ? RunPolicy::Throttle : RunPolicy::Pause);
    int started = 0;
    for (const uint64_t job : history::TakeUnfinished(plugin))
        if (StartJob(job)) ++started;
    if (started) hostlog::Write("info", "re-encoder", "Going on with " + std::to_string(started) + " re-encode(s) from the last session");
    return started;
}
void SetSingleFolder(const std::string& plugin, bool single) { history::SetSingleFolder(plugin, single); }
int FilesToMove(const std::string& plugin, const std::string& directory, bool single) {
    std::wstring folder;
    return ResolveFolderW(directory, folder) ? static_cast<int>(history::FilesToMove(plugin, folder, single)) : 0;
}
bool MoveFiles(const std::string& plugin, const std::string& directory, bool single) {
    std::wstring folder;
    if (!ResolveFolderW(directory, folder)) return false;
    try {
        std::thread(history::MoveFiles, plugin, folder, single).detach();
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}
bool SaveSource(const std::string& plugin, uint64_t id) {
    history::Source source;
    if (!history::Find(id, source) || source.plugin != plugin || source.state != history::SourceState::Memory) return false;
    history::Keep(id);
    try {
        std::thread([id] {
            std::string error;
            // Out of memory now: a re-encode under way has a view of its own, one still waiting reads the file.
            if (history::SaveHeld(id, error)) history::Release(id);
        }).detach();
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}
namespace {
void DeleteInBackground(void (*remove)(uint64_t), uint64_t id) {
    try {
        std::thread(remove, id).detach();
    } catch (const std::system_error&) {
        remove(id);
    }
}
}
bool DeleteSource(const std::string& plugin, uint64_t id, std::string& error) {
    error.clear();
    history::Source source;
    if (!history::Find(id, source) || source.plugin != plugin) error = "There is no such source recording";
    else if (history::MarkDeleted(id, error)) DeleteInBackground(history::DeleteMarked, id);
    return error.empty();
}
namespace {
bool OwnReencode(const std::string& plugin, uint64_t id, history::Source& source, std::string& error) {
    error.clear();
    history::Job job;
    if (!history::FindJob(id, job) || !history::Find(job.source, source) || source.plugin != plugin) error = "There is no such re-encode";
    return error.empty();
}
}
bool DeleteReencode(const std::string& plugin, uint64_t id, std::string& error) {
    history::Source source;
    if (!OwnReencode(plugin, id, source, error) || !history::MarkJobDeleted(id, error)) return false;
    DeleteInBackground(history::DeleteMarkedJob, id);
    return true;
}
bool CancelReencode(const std::string& plugin, uint64_t id, std::string& error) {
    history::Source source;
    if (!OwnReencode(plugin, id, source, error) || !history::Cancel(id, error)) return false;
    DeleteTries(source.path, id);
    return true;
}
bool SwitchToReencode(const std::string& plugin, uint64_t id, std::string& error) {
    history::Source source;
    return OwnReencode(plugin, id, source, error) && history::SwitchTo(id, error);
}
bool PauseReencode(const std::string& plugin, uint64_t id, std::string& error) {
    history::Source source;
    return OwnReencode(plugin, id, source, error) && history::Pause(id, error);
}
bool ClipUnfinished() {
    return gHoldUntil >= 0 || gActive.clip || ClipHandover();
}
bool ClipHandover() {
    // A Finish the capture thread has not carried out yet; its source is in the history once it has.
    const auto pending = [](const std::shared_ptr<CaptureState>& capture) {
        // (a hung worker may never get to it, and is not waited for)
        if (!capture || capture->finished || capture->abandoned) return false;
        std::lock_guard lock(capture->mutex);
        return capture->finishing > 0;
    };
    return pending(gCapture) || std::any_of(gRetiring.begin(), gRetiring.end(), pending);
}
void EndClip() {
    if (gHoldUntil >= 0 || gActive.clip) EndPending();
}
bool LoweredSize(int owner, int& width, int& height) {
    width = height = 0;
    if (!Owns(owner)) return false;
    std::lock_guard lock(gCapture->mutex);
    if (!gCapture->lowered) return false;
    width = static_cast<int>(gCapture->lowered->width);
    height = static_cast<int>(gCapture->lowered->height);
    gCapture->lowered.reset();
    return true;
}
bool LoweredFps(int owner, int& fps) {
    fps = 0;
    if (!Owns(owner)) return false;
    std::lock_guard lock(gCapture->mutex);
    if (!gCapture->loweredFps) return false;
    fps = static_cast<int>(gCapture->loweredFps->fps);
    gCapture->loweredFps.reset();
    return true;
}
bool FrozenEncoder(int owner, std::string& codec) {
    codec.clear();
    if (!Owns(owner)) return false;
    std::lock_guard lock(gCapture->mutex);
    codec.swap(gCapture->frozenEncoder);
    return !codec.empty();
}
bool CurrentStatus(Status& status) {
    status = {};
    if (!gCapture) return false;
    std::lock_guard lock(gCapture->mutex);
    if (gCapture->finished) {
        status.blocked = true;
        status.text = gCapture->error.empty() ? "recorder stopped" : gCapture->error;
        return true;
    }
    status.ready = gCapture->recordingReady;
    status.active = gCapture->recordingActive;
    status.clip = gActive.clip;
    status.blocked = gCapture->recordingBlocked;
    status.text = gCapture->recordingStatus;
    if (!status.blocked && gCapture->attemptLost) {
        status.blocked = true;
        status.text = gCapture->error.empty() ? "the current run is not being recorded" : gCapture->error;
    } else if (!status.blocked && gCapture->recordingDegraded) {
        status.degraded = true;
        status.text = gCapture->recordingNote;
    }
    return true;
}
}
