#include "playback.hpp"

#include "../files.hpp"
#include "../game.hpp"
#include "../input.hpp"
#include "../json.hpp"
#include "../log.hpp"
#include "../race.hpp"
#include "capture_check.hpp"
#include "common.hpp"
#include "history.hpp"
#include "intro.hpp"
#include "playback_inlay.hpp"
#include "playback_window.hpp"
#include "recording.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
#include <utility>

namespace playback {
namespace history = recording::history;
namespace {

// How long a recording goes on after the finish at least (kResultsHoldSeconds in recording.cpp).
constexpr double kAfterFinish = 4;

int gOwner = -1;                        // the plugin whose window it is
uint64_t gFile = 0, gSource = 0;        // what is in it, and the recording that belongs to
bool gBest = false;                     // the fastest of its map when it was opened: a faster one takes its place
bool gSound = false;                    // also while a race is on
bool gGone = false;                     // the host stopped, or the game closes
std::map<uint64_t, std::string> gProblems;      // by source
double gNextLook = 0;

// Where the window was left, and whether it was muted.
struct Kept {
    bool read = false, muted = false;
    Box box;
} gKept;
std::wstring KeptFile() { return hostlog::DataDir() + L"\\playback.json"; }
void ReadKept() {
    if (std::exchange(gKept.read, true)) return;
    std::ifstream file(std::filesystem::path(KeptFile()), std::ios::binary);
    json::Value all;
    std::string error;
    if (!file || !json::Parse({std::istreambuf_iterator<char>(file), {}}, all, error)) return;
    const auto number = [&](const char* key) {
        const json::Value* v = all.Get(key);
        return v && v->type == json::Value::Number ? static_cast<int>(std::clamp(v->number, -100000.0, 100000.0)) : 0;
    };
    gKept.box = {number("x"), number("y"), number("width"), number("height")};
    if (gKept.box.width <= 0 || gKept.box.height <= 0) gKept.box = {};
    const json::Value* muted = all.Get("muted");
    gKept.muted = muted && muted->boolean;
}
void Keep(const News& news) {
    if (!news.placed && news.muted == gKept.muted) return;
    if (news.placed) gKept.box = news.box;
    gKept.muted = news.muted;
    const Box& b = gKept.box;
    files::WriteWhole(KeptFile(), "{\"x\":" + std::to_string(b.x) + ",\"y\":" + std::to_string(b.y) + ",\"width\":" + std::to_string(b.width) +
                                      ",\"height\":" + std::to_string(b.height) + ",\"muted\":" + (gKept.muted ? "true" : "false") + "}\n");
}

// The files of a source or a re-encode, open. Throws recording::Failure.
Show ShowOf(const history::Source& source, const history::Job* job) {
    Show show;
    show.id = job ? job->id : source.id;
    if (job) {
        for (const std::wstring& path : job->outputs) {
            show.pieces.push_back(OpenFile(path));
            show.pieces.back().h264 = job->options.reencodeCodec == recording::Codec::H264;
        }
        recording::Require(!show.pieces.empty(), "it has no file");
    } else {
        Piece piece;
        piece.memory = history::Held(source.id);
        if (piece.memory) piece.name = source.path;
        else piece = OpenFile(source.path);
        piece.pyrowave = source.options.pyrowave;
        piece.raw = source.options.rawOutput;
        piece.h264 = source.options.codec == recording::Codec::H264;
        show.pieces.push_back(std::move(piece));
    }
    // The race clock starts after the countdown; an intro may put its card before that (intro.hpp).
    show.zero = source.countdown < 0 ? -1 : job && job->options.intro ? recording::intro::TimingFor(source.countdown).fade : source.countdown;
    // Recorded before the countdown was kept: counted back from the end.
    if (show.zero < 0) show.fromEnd = std::llround((source.time + kAfterFinish) * 1e7);
    return show;
}

bool Playable(const history::Source& source) { return source.state == history::SourceState::Memory || source.state == history::SourceState::Disk; }
bool Playable(const history::Job& job) {
    return job.state == history::JobState::Finished && !job.outputs.empty() &&
           std::all_of(job.outputs.begin(), job.outputs.end(), [](const std::wstring& file) { return recording::FileExists(file); });
}
std::optional<history::Job> LastReencode(uint64_t source) {
    std::vector<history::Job> jobs = history::Jobs(source);
    for (auto job = jobs.rbegin(); job != jobs.rend(); ++job)
        if (Playable(*job)) return *job;
    return std::nullopt;
}

// By name for a run whose map was not kept with it.
bool SameMap(const std::string& map, const std::string& name, const history::Source& of) {
    return map.empty() || of.map.empty() ? !name.empty() && name == of.track : history::MapId(map) == history::MapId(of.map);
}
bool OnMapOf(const history::Source& source) {
    return race::OnTrack() && SameMap(race::CurrentTrack().key, race::CurrentTrack().name, source);
}
// Whether a run had a time that was a personal best: not a clip of a slower one, or of one that never finished.
bool Counts(const history::Source& source) { return source.time > 0 && source.achievement != recording::Achievement::None; }
// The fastest run on that map in the history, or in that Daily challenge. `reencoded`: of those with a finished re-encode, which
// plays easily.
std::optional<history::Source> Fastest(const history::Source& of, bool reencoded) {
    std::optional<history::Source> best;
    for (const history::Source& one : history::Sources(of.plugin))
        if (Counts(one) && one.daily == of.daily && SameMap(one.map, one.track, of) && (!best || one.time < best->time) &&
            (!reencoded || LastReencode(one.id)))
            best = one;
    return best;
}

void Start(const history::Source& source, const history::Job* job, std::optional<int64_t> from = std::nullopt, bool playing = true) {
    Show show = ShowOf(source, job);
    show.from = from.value_or(0);
    show.playing = playing;
    gFile = show.id;
    gSource = source.id;
    const auto fastest = Fastest(source, false);
    gBest = Counts(source) && (!fastest || source.time <= fastest->time);
    ReadKept();
    Open(std::move(show), gKept.box, gKept.muted);
}

// Between runs: a faster run that has its re-encode by now takes the place of the one it beat, and a recording that is let go of from
// memory is played from its file, or its re-encode.
void KeepCurrent(const News& news) {
    history::Source source;
    if (!history::Find(gSource, source)) return;
    try {
        if (gBest && news.following && OnMapOf(source))
            if (const auto faster = Fastest(source, true); faster && faster->time < source.time) {
                const auto job = LastReencode(faster->id);
                hostlog::Write("info", "playback", "Now playing the faster run on " + source.track);
                Start(*faster, &*job, std::nullopt, false);
                return;
            }
        static uint64_t fromMemory = 0;         // the source that was last seen playing from memory
        if (gFile != gSource) return;
        if (source.state == history::SourceState::Memory) {
            fromMemory = gSource;
        } else if (fromMemory == gSource && source.state != history::SourceState::Saving) {
            fromMemory = 0;
            const auto job = LastReencode(gSource);
            if (job) Start(source, &*job, news.at, false);
            else if (Playable(source)) Start(source, nullptr, news.at, false);
        }
    } catch (const recording::Failure& failure) {
        hostlog::Write("info", "playback", "Kept playing the same file: " + failure.message);
    }
}

// --- whether it slows the game down ---------------------------------------------------------------------------------------
// The game's time per frame in races on this map: without the window, and the run under way with it. Recording a run and a re-encode in
// the background take time of their own, so only runs with the same of them are compared.
struct Usual {
    std::string map;
    FrameTimes without[4];
} gUsual;
FrameTimes gWith;
int gWithLoad = 0;
double gLastFrame = 0;

int Load() {
    recording::Status status;
    return (recording::CurrentStatus(status) && status.active ? 1 : 0) + (history::Busy() ? 2 : 0);
}
void Measure(bool open, bool racing) {
    const double now = game::Seconds(), took = now - std::exchange(gLastFrame, now);
    if (!racing || race::Paused() || !game::InFront() || took <= 0 || took > 0.25) return;       // (a hang says nothing of the usual)
    const std::string& map = race::CurrentTrack().key;
    if (gUsual.map != map) gUsual = {map, {}};
    const int load = Load();
    if (!open) {
        gUsual.without[load].Add(took);
        return;
    }
    if (load != gWithLoad) gWith = {};
    gWithLoad = load;
    gWith.Add(took);
}
void Judge(const News& news) {
    if (!news.paceId) return;
    const FrameTimes with = std::exchange(gWith, {});
    if (news.paceId != gFile || news.pace.due < 180) return;
    const bool stutters = Stutters(news.pace), slows = SlowsGame(with, gUsual.without[gWithLoad]);
    const std::string now = slows ? "slow" : stutters ? "stutter" : "";
    if (gProblems[gSource] == now) return;
    gProblems[gSource] = now;
    if (!now.empty())
        hostlog::Write("info", "playback",
                       stutters ? "The video showed " + std::to_string(news.pace.shown) + " of " + std::to_string(news.pace.due) + " pictures during the run"
                                : "The game took " + std::to_string(with.Each() * 1000) + " ms a frame with the playback window, " +
                                      std::to_string(gUsual.without[gWithLoad].Each() * 1000) + " ms without");
    history::Changed();                 // (the list says it)
}

// The pointer is over the window, or holds it: the click is not the game's.
bool Covers(HWND window) {
    POINT at{};
    if (!window || !GetCursorPos(&at)) return false;
    return WindowFromPoint(at) == window;
}

}

bool Play(int owner, const std::string& plugin, uint64_t id, std::string& error) {
    error.clear();
    if (gGone) return false;
    history::Source source;
    history::Job job;
    const bool reencode = !history::Find(id, source);
    if (reencode && (!history::FindJob(id, job) || !history::Find(job.source, source))) error = "It is not in the history any more";
    else if (source.plugin != plugin) error = "It is not in the history any more";
    else if (reencode ? !Playable(job) : !Playable(source)) error = "Its file is not there any more";
    if (!error.empty()) return false;
    try {
        Start(source, reencode ? &job : nullptr);
        gOwner = owner;
        return true;
    } catch (const recording::Failure& failure) {
        error = "It can't be played: " + failure.message;
        return false;
    }
}

void Stop(int owner) {
    if (owner != gOwner) return;
    Close();
    gOwner = -1;
    gFile = gSource = 0;
    input::Cover(input::kPlayback, false);
}
uint64_t Playing(int owner) { return owner == gOwner ? gFile : 0; }
std::string Problem(uint64_t source) {
    const auto it = gProblems.find(source);
    return it != gProblems.end() ? it->second : "";
}
void SetSound(bool duringRuns) { gSound = duringRuns; }
void SetInRecordings(bool on) { TheInlay().Enable(on); }

void Frame() {
    if (gGone) return;
    const bool racing = race::Active() && !race::Complete() && race::OnTrack();
    if (gOwner < 0) {
        Measure(false, racing);
        return;
    }
    const News news = Ask();
    Keep(news);
    if (!news.open) {                   // the player closed it
        Stop(gOwner);
        return;
    }
    Measure(true, racing);
    Judge(news);
    Game now;
    now.window = static_cast<HWND>(game::WindowHandle());
    now.inFront = game::InFront();
    now.cursor = game::CursorShown();
    const bool run = race::Active() || race::Countdown() || history::RunActive();
    now.quiet = run && !gSound;
    now.unrecorded = true;
    history::Source source;
    if (history::Find(gSource, source) && OnMapOf(source) && !race::EditorTesting() && !race::Practice()) {
        now.run = race::RunId();
        now.phase = race::Complete() ? Phase::Finished : race::Active() ? Phase::Racing : race::Countdown() ? Phase::Countdown : Phase::None;
        // A respawn may take the ball away for a moment: that is not the end of the run.
        // Nor is pausing the game in the countdown.
        static int lastRun = -1;
        static Phase lastPhase = Phase::None;
        static double gone = 0;
        now.paused = (race::Countdown() || lastPhase == Phase::Countdown) && race::PauseMenuOpen();
        if (now.run >= 0 && now.phase != Phase::None) lastRun = now.run, lastPhase = now.phase, gone = game::Seconds();
        else if (lastRun >= 0 && (game::Seconds() - gone < 0.5 || (now.paused && lastPhase == Phase::Countdown)))
            now.run = lastRun, now.phase = lastPhase;
        else lastRun = -1;
        now.elapsed = std::llround(std::max(0.0, race::RaceElapsed()) * 1e7);
        now.at = Clock();
    }
    Tell(now);
    input::Cover(input::kPlayback, now.cursor && Covers(news.window));
    if (!run && game::Seconds() >= gNextLook) {
        gNextLook = game::Seconds() + 1;
        KeepCurrent(news);
    }
}

void RemoveOwner(int owner) {
    if (owner == gOwner && owner >= 0) Stop(owner);
}
void Shutdown() {
    if (gOwner >= 0) Stop(gOwner);
    gGone = true;
}

}
