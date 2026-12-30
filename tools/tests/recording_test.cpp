// Exercise the host's frame policy with a deterministic game-reflection fixture, without a running game.
#include "../../src/host/recorder/recording.cpp"

#include <cassert>
#include <cstdio>
#include <limits>

namespace fixture {
uint8_t controller, ui, library, accepted, oldAccepted, structure, property;
uint8_t getAccepted, getSnapshot, isValid, canApply;
int run = 1;
int generation = 1;
int64_t acceptedAttempt = 1;
bool active = true, countdown = false, complete = false, prepared = true, pb = true, tainted = false, eligible = true, valid = true;
bool leaderboard = true, boardOk = true, boardSilent = false;   // silent: it never answers
std::vector<int64_t> board;
double author = 0, gold = 0, silver = 0, bronze = 0;
double elapsed = 12.345;
double seconds = 1;
bool paused = false, freeCam = false, inFront = true;
int falls = 0;
std::vector<std::string> logged;                        // the lines written to the log: "[level] message"
// Whether that was written once since the last time this was asked.
bool Logged(const std::string& line) {
    const bool once = std::count(logged.begin(), logged.end(), line) == 1;
    logged.clear();
    return once;
}
std::string key = "map:test";
bool daily = false, ownOk = true, ownSilent = false;    // a Daily challenge, on leaderboard 8, and the player's time there
std::string dailyBoard = "ballest_v1_42_Daily_x";
int64_t own = 0;                                        // 0: no entry
uint64_t askedBoard = 0;                                // the leaderboard whose top ten was asked for last
std::function<void()> answerOwn;                        // the silent request's answer
double workshopBest = 0;                                // the profile's best for workshop item 42
double clock = 0;                                       // the race clock
std::vector<std::pair<std::string, double>> records;    // the profile's best times, by level name
int medal = -1;    // localrecords::Medal's fixture value (Enum_MedalGranted, -1 none)
}

namespace eng {
Obj ClassOf(Obj object) { return object; }
Obj FindCdo(const std::string& name) { return name == "BallestCourseModeLibrary" ? &fixture::library : nullptr; }
Obj FunctionOn(Obj object, const char* name) {
    const std::string text(name);
    if (object == &fixture::library && text == "GetAcceptedCourseResult") return &fixture::getAccepted;
    if (object == &fixture::accepted && text == "GetFinishSnapshot") return &fixture::getSnapshot;
    if (object == &fixture::accepted && text == "IsValidResult") return &fixture::isValid;
    if (object == &fixture::accepted && text == "CanApplyPersonalBest") return &fixture::canApply;
    return nullptr;
}
Prop FindProp(Obj object, const std::string& name) {
    if (object == &fixture::getSnapshot && name == "ReturnValue") return {&fixture::property, 0, 96};
    if (object == &fixture::structure && name == "AttemptSerial") return {&fixture::property, 0, 8};
    if (object == &fixture::structure && name == "ElapsedSeconds") return {&fixture::property, 40, 8};
    if (object == &fixture::ui && name == "NativeIsPersonalBest") return {&fixture::property, 0, 1};
    return {};
}
Obj StructOf(const Prop& property) { return property.size == 96 ? &fixture::structure : nullptr; }
std::string KindOf(const Prop& property) { return property.size == 1 ? "BoolProperty" : ""; }
Obj ReadObj(Obj object, const std::string& name) {
    if (object != &fixture::ui || name != "NativeAcceptedResult") return nullptr;
    return fixture::prepared ? &fixture::accepted : &fixture::oldAccepted;
}
bool ReadBool(Obj object, const std::string& name, bool* out) {
    if (object != &fixture::ui || name != "NativeIsPersonalBest") return false;
    *out = fixture::pb;
    return true;
}
Params::Params(Obj fn) : fn_(fn), buf_(fn == &fixture::getSnapshot ? 96 : 8, 0) {}
bool Params::SetArg(int, const void*, size_t) { return true; }
const uint8_t* Params::Return(size_t* size) const {
    if (size) *size = buf_.size();
    return buf_.data();
}
Obj Params::ReturnObj() const { return ReturnAs<Obj>(); }
bool Params::ReturnBool() const { return buf_[0] != 0; }
bool Invoke(Obj, Params& params) {
    if (!params.fn_) return false;
    params.invoked_ = true;
    if (params.fn_ == &fixture::getAccepted) {
        const Obj accepted = &fixture::accepted;
        std::memcpy(params.buf_.data(), &accepted, sizeof accepted);
    } else if (params.fn_ == &fixture::getSnapshot) {
        std::memcpy(params.buf_.data(), &fixture::acceptedAttempt, 8);
        std::memcpy(params.buf_.data() + 40, &fixture::elapsed, 8);
    } else params.buf_[0] = params.fn_ == &fixture::isValid ? fixture::valid : fixture::eligible;
    return true;
}
std::wstring Widen(const std::string& text) { return {text.begin(), text.end()}; }
std::string Narrow(const wchar_t* text, int length) { return {text, text + length}; }
}
namespace game {
eng::Obj PlayerController() { return &fixture::controller; }
int Generation() { return fixture::generation; }
double Seconds() { return fixture::seconds; }
void* WindowHandle() { return nullptr; }
bool InFront() { return fixture::inFront; }
}
namespace steam {
uint64_t OwnSteamId() { return 1; }
std::string PersonaName(uint64_t) { return "Player"; }
void FindLeaderboard(const std::string& name, std::function<void(uint64_t)> done) {
    done(name == fixture::dailyBoard && !name.empty() && fixture::leaderboard ? 8 : 0);
}
void DownloadOwnEntry(uint64_t handle, std::function<void(bool, std::vector<Entry>)> done) {
    assert(handle == 8);
    std::vector<Entry> entries(fixture::own > 0 ? 1 : 0);
    if (fixture::own > 0) entries[0].score = static_cast<int>(fixture::own);
    fixture::answerOwn = [done, entries] { done(fixture::ownOk, entries); };
    if (!fixture::ownSilent) fixture::answerOwn();
}
void DownloadEntries(uint64_t handle, int, int, std::function<void(bool, std::vector<Entry>)> done) {
    fixture::askedBoard = handle;
    std::vector<Entry> entries;
    for (const int64_t score : fixture::board) {
        Entry entry;
        entry.rank = static_cast<int>(entries.size()) + 1;
        entry.score = static_cast<int>(score);
        entries.push_back(entry);
    }
    if (!fixture::boardSilent) done(fixture::boardOk, std::move(entries));
}
}
namespace ghosts {
bool ActiveLeaderboardReady() { return fixture::leaderboard; }
uint64_t ActiveLeaderboardHandle() { return fixture::leaderboard ? 7 : 0; }
std::string ActiveLeaderboardName() { return fixture::leaderboard ? "Map_Test" : ""; }
}
namespace recording::mapspot {
void Frame() {}
void Raced(const std::string&, const std::string&) {}
}
namespace race {
eng::Obj RaceUi() { return &fixture::ui; }
bool OnTrack() { return true; }
bool EditorTesting() { return false; }
bool Practice() { return false; }
bool Active() { return fixture::active; }
bool Countdown() { return fixture::countdown; }
bool Complete() { return fixture::complete; }
int RunId() { return fixture::run; }
bool PauseMenuOpen() { return fixture::paused; }
int Falls() { return fixture::falls; }
double RaceElapsed() { return fixture::clock; }
bool RunTainted(std::string*) { return fixture::tainted; }
const Track& CurrentTrack() {
    static Track track;
    track.key = fixture::key;
    track.daily = fixture::daily;
    track.dailyBoard = fixture::daily ? fixture::dailyBoard : "";
    track.dailyDate = fixture::daily ? "2026-12-30" : "";
    track.name = "test";
    track.authorTime = fixture::author;
    track.goldTime = fixture::gold;
    track.silverTime = fixture::silver;
    track.bronzeTime = fixture::bronze;
    return track;
}
}
namespace recording::inputoverlay {
bool gOn = false, gOnScreen = false, gHides = false, gShows = false;
unsigned gWidth = 0;
void Frame(bool on, unsigned videoWidth, unsigned, bool screen, Own games) {
    gOn = on, gWidth = videoWidth, gOnScreen = screen, gHides = games == Own::Hidden, gShows = games == Own::Shown;
}
std::shared_ptr<const Timeline> GameTimeline() { return nullptr; }
}
namespace localrecords {
int Medal(const std::string&) { return fixture::medal; }
bool Read(const std::string& level, double* best, int*, int*) {
    for (const auto& [name, time] : fixture::records)
        if (name == level) {
            *best = time;
            return true;
        }
    return false;
}
}
namespace workshop {
double MyBest(uint64_t id) { return id == 42 ? fixture::workshopBest : 0; }
}
namespace introparts {
std::shared_ptr<const recording::intro::Parts> parts = std::make_shared<recording::intro::Parts>();
void Frame() {}
void OlderFrame() {}
std::shared_ptr<const recording::intro::Parts> Now() { return parts; }
recording::Achievement shown = recording::Achievement::None;
int shownRank = -1;
double shownTime = 0;
bool shownClip = false;
std::shared_ptr<const recording::intro::Parts> WithRun(const recording::intro::Parts& of, recording::Achievement achievement, int rank, double seconds, int64_t at, bool clip) {
    assert(&of == parts.get() && at > 1700000000);
    shown = achievement;
    shownRank = rank;
    shownTime = seconds;
    shownClip = clip;
    return parts;
}
}
namespace draw {
bool Inspecting() { return fixture::freeCam; }
}
namespace hostlog {
std::wstring DataDir() { return L"build"; }
void Write(const char* level, const std::string&, const std::string& text) { fixture::logged.push_back("[" + std::string(level) + "] " + text); }
}
namespace recording::recordcheck {
void Frame() {}
void Stop() {}
}
namespace recording {
int64_t CaptureClock() { return 1000000; }
void CaptureWorker(const std::shared_ptr<CaptureState>&) {}
void RunJob(uint64_t) {}
void DeleteTries(const std::wstring&, uint64_t) {}
void Check(HRESULT, const char*) {}
void Require(bool, const char*) {}
}

namespace {
void Start() {
    fixture::run = 1;
    fixture::generation = 1;
    fixture::acceptedAttempt = 1;
    fixture::active = fixture::prepared = fixture::pb = fixture::eligible = fixture::valid = true;
    fixture::countdown = fixture::complete = fixture::tainted = false;
    fixture::leaderboard = fixture::boardOk = true;
    fixture::boardSilent = false;
    fixture::board.clear();
    fixture::author = fixture::gold = fixture::silver = fixture::bronze = 0;
    fixture::elapsed = 12.345;
    fixture::seconds = 1;
    fixture::medal = -1;
    fixture::paused = fixture::freeCam = false;
    fixture::falls = 4;                 // earlier runs' own
    fixture::clock = 0;
    recording::gCapture = std::make_shared<recording::CaptureState>();
    recording::gCapture->ready = true;
    recording::gOwner = 1;
    recording::gRun = -1;
    recording::gGeneration = 1;
    recording::gActive = {};
    recording::gFinishAt = -1;
    recording::gHoldUntil = -1;
    recording::gUndecided = 0;
    recording::gPriorMedal = -1;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Begin);
    recording::gCapture->commands.clear();
    fixture::active = false;
    fixture::complete = true;
}
// A restart begins a new attempt with the options just set, which then finishes with the game's accepted result.
void Restart() {
    fixture::complete = false;
    fixture::active = true;
    fixture::run = 2;
    fixture::acceptedAttempt = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 2);
    assert(recording::gCapture->commands.back().kind == recording::Command::Begin);
    recording::gCapture->commands.clear();
    fixture::active = false;
    fixture::complete = true;
}
// A kept PB holds the clip open (to reach the results screen's reveal) before it is actually ended; ExpectFinish(true)
// advances past that hold so callers see the same one Finish command as before.
void ExpectFinish(bool pb) {
    recording::Frame();
    if (pb) {
        assert(recording::gCapture->commands.empty());  // held open for the results screen, not ended yet
        fixture::seconds += recording::kResultsHoldSeconds;
        recording::Frame();
    }
    const auto& commands = recording::gCapture->commands;
    assert(commands.size() == 1);
    assert(commands.front().kind == recording::Command::Finish);
    assert(commands.front().pb == pb);
    assert(!pb || commands.front().clip.time == fixture::elapsed);
}
// An attempt under way with these rules, its Begin already taken.
void StartWithRules(int paused, int freeCam, const char* limit, double custom, bool atDeath, int unfocused = -1) {
    recording::gOwner = 1;
    recording::gCapture.reset();
    assert(recording::SetStopRules(1, paused, freeCam, limit, custom, atDeath, unfocused));
    Start();
    fixture::active = true;
    fixture::complete = false;
}
bool Goes() {
    recording::Frame();
    return recording::gCapture->commands.empty() && recording::gActive.id && !recording::gCapture->attemptLost;
}
// The attempt was dropped: discarded once, not begun again in the same run, and the next run is recorded.
bool Dropped() {
    recording::Frame();
    auto& commands = recording::gCapture->commands;
    if (commands.size() != 1 || commands.front().kind != recording::Command::Finish || commands.front().pb) return false;
    if (recording::gActive.id || !recording::gCapture->attemptLost) return false;
    recording::Frame();
    if (commands.size() != 1) return false;
    fixture::paused = fixture::freeCam = false;
    fixture::inFront = true;
    fixture::clock = 0;
    fixture::run = 2;
    recording::Frame();
    return commands.size() == 2 && commands.back().kind == recording::Command::Begin && !recording::gCapture->attemptLost;
}
void TestProblem() {
    recording::gOwner = 1;
    Start();
    fixture::active = true;
    fixture::complete = false;
    auto& capture = *recording::gCapture;
    assert(recording::Problem(1).empty());
    capture.recordingDegraded = true;
    assert(recording::Problem(1) == "warning");
    capture.recordingDegraded = false;
    capture.error = "could not save";
    assert(recording::Problem(1) == "warning");
    capture.recordingBlocked = true;
    assert(recording::Problem(1) == "error");
    capture.recordingBlocked = false;
    capture.attemptLost = true;
    assert(recording::Problem(1) == "error");
    // A run dropped by a stop rule is no problem.
    StartWithRules(0, -1, "never", 0, false);
    assert(Goes());
    fixture::paused = true;
    recording::Frame();
    assert(recording::gCapture->attemptLost && recording::Problem(1).empty());
    // Off: only why it could not be turned on.
    recording::gEnableErrorOwner = 2;
    recording::gEnableError = "no folder";
    assert(recording::Problem(2) == "error" && recording::Problem(3).empty());
    recording::gEnableErrorOwner = -1;
    recording::gEnableError.clear();
    fixture::paused = false;
}
void TestStopRules() {
    // Paused: in one go, and unpausing starts over.
    StartWithRules(10, -1, "never", 0, false);
    fixture::paused = true;
    assert(Goes());
    fixture::seconds += 9.9;
    assert(Goes());
    fixture::paused = false;
    assert(Goes());
    fixture::paused = true;
    assert(Goes());
    fixture::seconds += 9.9;
    assert(Goes());
    fixture::seconds += 0.1;
    assert(Dropped());
    StartWithRules(0, -1, "never", 0, false);
    assert(Goes());
    fixture::paused = true;
    assert(Dropped());                  // at once
    StartWithRules(-1, -1, "never", 0, false);
    fixture::paused = fixture::freeCam = true;
    fixture::falls = 9;
    fixture::clock = 1e6;
    assert(Goes());
    fixture::seconds += 1e6;
    assert(Goes());                     // never
    // The free camera, which has no ball of its own (no run id).
    StartWithRules(-1, 600, "never", 0, false);
    fixture::freeCam = true;
    fixture::run = -1;
    assert(Goes());
    fixture::seconds += 599;
    assert(Goes());
    fixture::seconds += 1;
    assert(Dropped());
    // The menu's cursor is the free camera's too: that has a rule of its own.
    StartWithRules(1, -1, "never", 0, false);
    fixture::paused = fixture::freeCam = true;
    fixture::seconds += 5;
    assert(Goes());
    fixture::seconds += 5;
    assert(Goes());
    fixture::paused = fixture::freeCam = false;
    // Another program in front, in one go.
    StartWithRules(-1, -1, "never", 0, false, 60);
    fixture::inFront = false;
    assert(Goes());
    fixture::seconds += 59;
    assert(Goes());
    fixture::inFront = true;
    assert(Goes());
    fixture::inFront = false;
    assert(Goes());
    fixture::seconds += 60;
    assert(Dropped());
    StartWithRules(-1, -1, "never", 0, false);
    fixture::inFront = false;
    assert(Goes());
    fixture::seconds += 1e6;
    assert(Goes());                     // never
    fixture::inFront = true;
    // Death: only falls of this attempt count.
    StartWithRules(-1, -1, "never", 0, true);
    assert(Goes());
    fixture::falls = 5;
    assert(Dropped());
    // The timer, a second past the limit.
    StartWithRules(-1, -1, "custom", 30, false);
    fixture::clock = 31;
    assert(Goes());
    fixture::clock = 31.01;
    assert(Dropped());
    fixture::records = {{"test", 20}};  // the map is "map:test", so this is also its map name
    StartWithRules(-1, -1, "pb", 0, false);
    fixture::clock = 20.9;
    assert(Goes());
    fixture::clock = 21.1;
    assert(Dropped());
    for (const auto& records : {std::vector<std::pair<std::string, double>>{}, {{"test", 0.0}}, {{"other", 5.0}}}) {
        fixture::records = records;     // no best yet: no limit
        StartWithRules(-1, -1, "pb", 0, false);
        fixture::clock = 5000;
        assert(Goes());
    }
    // A workshop map's best is kept by its id: another map's of the same name is not its own. A local map's by name.
    fixture::records = {{"test", 20}};
    fixture::workshopBest = 50;
    fixture::key = "custom:42:test_someone";
    StartWithRules(-1, -1, "pb", 0, false);
    fixture::clock = 50.5;
    assert(Goes());
    fixture::clock = 51.5;
    assert(Dropped());
    fixture::key = "custom:43:test_someone";
    StartWithRules(-1, -1, "pb", 0, false);
    fixture::clock = 5000;
    assert(Goes());
    fixture::key = "custom:local:test_someone";
    StartWithRules(-1, -1, "pb", 0, false);
    fixture::clock = 21.5;
    assert(Dropped());
    fixture::key = "map:test";
    fixture::records.clear();
    const std::pair<const char*, double*> medals[] = {{"author", &fixture::author}, {"gold", &fixture::gold},
                                                      {"silver", &fixture::silver}, {"bronze", &fixture::bronze}};
    for (const auto& [name, time] : medals) {
        StartWithRules(-1, -1, name, 0, false);
        fixture::clock = 5000;
        assert(Goes());                 // the map has no such time
        *time = 40;
        fixture::clock = 40.5;
        assert(Goes());
        fixture::clock = 41.5;
        assert(Dropped());
    }
    // The world record is asked for although every PB is kept; an empty or unreadable board is no limit.
    StartWithRules(-1, -1, "wr", 0, false);
    fixture::clock = 5000;
    assert(Goes());                     // Start() begins on an empty board
    fixture::board = {1200000, 1400000};
    fixture::seconds += 100;            // past the time quick restarts share one answer
    fixture::clock = 0;
    fixture::run = 2;
    recording::Frame();
    recording::gCapture->commands.clear();
    fixture::clock = 12.9;
    assert(Goes());
    fixture::clock = 13.1;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1 && !recording::gCapture->commands.front().pb);
    StartWithRules(-1, -1, "wr", 0, false);
    fixture::seconds += 100;
    fixture::boardOk = false;
    fixture::run = 2;
    recording::Frame();
    recording::gCapture->commands.clear();
    fixture::clock = 5000;
    assert(Goes());
    // Following the save criterion: the slowest time it still keeps, never slower than the personal best.
    const auto criterion = [](const char* save, double best) {
        fixture::records.clear();
        if (best > 0) fixture::records = {{"test", best}};
        StartWithRules(-1, -1, "save", 0, false);
        recording::gCapture->options.save = save;
        fixture::board = {1200000, 1250000, 1300000, 1350000, 1400000, 1450000, 1500000, 1550000, 1600000, 1700000};
        fixture::author = 20;
        fixture::gold = 30;
        fixture::silver = 40;
        fixture::bronze = 50;
        fixture::seconds += 100;
        fixture::run = 3;
        recording::Frame();
        recording::gCapture->commands.clear();
    };
    const auto limitedTo = [](double seconds) {
        fixture::clock = seconds + 0.9;
        const bool goes = Goes();
        fixture::clock = seconds + 1.1;
        return goes && Dropped();
    };
    for (const auto& [save, seconds] : {std::pair<const char*, double>{"wr", 12}, {"top10", 17}, {"author", 20}, {"gold", 30},
                                        {"silver", 40}, {"bronze", 50}}) {
        criterion(save, 0);             // no best yet
        assert(limitedTo(seconds));
        criterion(save, 100);           // slower than the criterion
        assert(limitedTo(seconds));
        criterion(save, 10);            // faster than all of them: a slower run is no personal best
        assert(limitedTo(10));
    }
    criterion("pb", 25);
    assert(limitedTo(25));
    criterion("pb", 0);
    fixture::clock = 5000;
    assert(Goes());
    criterion("bronze", 0);             // a better medal's time counts where the medal's own isn't known
    fixture::bronze = fixture::silver = 0;
    assert(limitedTo(30));
    criterion("bronze", 0);
    fixture::bronze = fixture::silver = fixture::gold = fixture::author = 0;
    fixture::clock = 5000;
    assert(Goes());
    for (const bool readable : {true, false}) {
        criterion("top10", 0);          // under ten entries every place is free; an unreadable board is no limit
        fixture::board = {1200000, 1400000};
        fixture::boardOk = readable;
        fixture::seconds += 100;
        fixture::clock = 0;
        fixture::run = 4;
        recording::Frame();
        recording::gCapture->commands.clear();
        fixture::clock = 5000;
        assert(Goes());
    }
    // The timer never takes the author time for a record or tenth place it doesn't know (either may be slower): nothing
    // but the personal best, which a kept run has to beat anyway, ends such a run.
    for (const char* save : {"wr", "top10"})
        for (const bool silent : {false, true})
            for (const char* limit : {"wr", "top10", "save"}) {
                criterion(save, 0);
                assert(recording::SetStopRules(1, -1, -1, limit, 0, false));
                fixture::boardOk = false;
                fixture::boardSilent = silent;
                fixture::seconds += 100;
                fixture::clock = 0;
                fixture::run = 4;
                recording::Frame();
                recording::gCapture->commands.clear();
                fixture::clock = fixture::author + 5000;
                assert(Goes());
                fixture::seconds += recording::kRetryFetchSeconds;
                assert(Goes());
            }
    fixture::records.clear();
    // A finished PB is kept, whatever happens on the results screen.
    StartWithRules(0, 0, "custom", 1, true);
    fixture::active = false;
    fixture::complete = true;
    fixture::paused = fixture::freeCam = true;
    fixture::falls = 9;
    fixture::clock = 5000;
    ExpectFinish(true);
    // Another plugin's rules don't touch this recorder, and values it doesn't know change nothing.
    StartWithRules(0, -1, "never", 0, false);
    recording::gStopRules.owner = 2;
    fixture::paused = true;
    assert(Goes());
    assert(!recording::SetStopRules(2, 5, 5, "never", 0, false));
    recording::gStopRules.owner = 1;
    assert(!recording::SetStopRules(1, -2, -1, "never", 0, false) && !recording::SetStopRules(1, -1, 86401, "never", 0, false));
    assert(!recording::SetStopRules(1, -1, -1, "platinum", 0, false) && !recording::SetStopRules(1, -1, -1, "custom", 0, false));
    assert(!recording::SetStopRules(1, -1, -1, "never", 0, false, -2) && !recording::SetStopRules(1, -1, -1, "never", 0, false, 86401));
    assert(!recording::SetStopRules(-1, -1, -1, "never", 0, false));
    assert(recording::gStopRules.pausedSeconds == 0);
    // They apply to the attempt in progress too.
    fixture::paused = false;
    assert(Goes());
    assert(recording::SetStopRules(1, -1, -1, "custom", 2, false));
    fixture::clock = 4;
    assert(Dropped());
    assert(recording::SetStopRules(1, -1, -1, "never", 0, false));
    // The log says which rule it was, and where in the run.
    const auto logs = [](const std::string& why) { 
        fixture::logged.clear();
        return Dropped() && fixture::Logged("[info] Stopped recording the current run on test at " + why);
    };
    StartWithRules(0, -1, "never", 0, false);
    fixture::clock = 65.007;
    fixture::paused = true;
    assert(logs("1:05.007: paused"));
    StartWithRules(-1, 0, "never", 0, false);
    fixture::freeCam = true;
    fixture::clock = 0;
    assert(logs("0:00.000: in free-cam"));
    StartWithRules(-1, -1, "never", 0, false, 60);
    fixture::inFront = false;
    assert(Goes());
    fixture::seconds += 60;
    assert(logs("0:00.000: not focused for 1 min"));
    StartWithRules(-1, -1, "custom", 8.9, false);
    fixture::clock = 9.95;
    assert(logs("0:09.950: the timer passed 0:08.900 (Custom)"));
    StartWithRules(-1, -1, "never", 0, true);
    fixture::falls += 1;
    assert(logs("0:00.000: the ball died"));
    assert(recording::SetStopRules(1, -1, -1, "never", 0, false));
    // A run that finishes without being recorded is in the log once, with why, unless a rule dropped it an error.
    const auto finishes = [](const std::string& line) {
        fixture::active = false;
        fixture::complete = true;
        fixture::clock = 45.709;
        fixture::logged.clear();
        for (int i = 0; i < 3; ++i) recording::Frame();
        return fixture::Logged(line);
    };
    StartWithRules(-1, -1, "never", 0, true);
    recording::Frame();
    fixture::falls += 1;
    recording::Frame();
    assert(!recording::gActive.id);
    assert(finishes("[info] A run on test finished at about 0:45.7 but was not recorded: it was discarded early"));
    StartWithRules(-1, -1, "never", 0, false);
    recording::gActive = {};
    recording::gCapture->ready = false;
    fixture::run = 2;
    recording::Frame();                             // the recorder isn't ready while the timer runs
    assert(recording::gCapture->attemptLost);
    const std::string preparing = "Recorder is still preparing; the current run is not being recorded";
    assert(finishes("[error] A run on test finished at about 0:45.7 but was not recorded: " + preparing));
    // The next one lost the same way is said again, and one that is recorded has no such line.
    fixture::run = 3;
    fixture::active = true;
    fixture::complete = false;
    recording::Frame();
    recording::Frame();
    assert(fixture::Logged("[error] " + preparing));
    StartWithRules(-1, -1, "never", 0, false);
    recording::Frame();
    fixture::pb = false;
    assert(finishes("[info] Attempt discarded: finished in 00:12.345000000000001, which is no PB"));
    recording::Frame();
    assert(fixture::logged.empty());
    std::puts("recording_test: runs dropped on pause, free camera, timer and death: ok");
}
}
// A clip: the attempt under way, asked for by the player, that nothing discards any more.
const recording::Clip& Kept() {
    const auto& commands = recording::gCapture->commands;
    assert(!commands.empty() && commands.front().kind == recording::Command::Finish && commands.front().pb);
    assert(commands.front().clip.clip && introparts::shownClip);
    return commands.front().clip;
}
void TestClips() {
    using recording::Achievement;
    const auto clip = [] {
        assert(recording::RequestClip(1) && recording::RequestClip(1) && recording::ClipUnfinished());
        recording::Status status;
        assert(recording::CurrentStatus(status) && status.clip && !status.blocked);
    };
    // Every stop rule at once.
    StartWithRules(0, 0, "custom", 5, true, 0);
    assert(!recording::RequestClip(2) && !recording::ClipUnfinished());
    clip();
    fixture::paused = true;
    fixture::inFront = false;
    fixture::falls += 3;
    fixture::clock = 500;
    assert(Goes());
    fixture::seconds += 1e6;
    fixture::freeCam = true;
    assert(Goes());
    fixture::paused = fixture::freeCam = false;
    fixture::inFront = true;
    // Reset: saved as far as it got, with no time, and the next run is an ordinary one.
    fixture::clock = 0;
    fixture::run = 2;
    recording::Frame();
    {
        const recording::Clip& kept = Kept();
        assert(kept.time == 0 && kept.achievement == Achievement::None && kept.rank == 0 && introparts::shownTime == 0);
        assert(kept.target.find(L"_0-08-20.") != std::wstring::npos && kept.target.find(L"_Player_Clip_Src00_") != std::wstring::npos);
    }
    assert(recording::gCapture->commands.size() == 2 && !recording::gActive.clip && recording::gActive.id);
    assert(recording::SetStopRules(1, -1, -1, "never", 0, false));
    const auto finish = [&](auto change) {
        StartWithRules(-1, -1, "never", 0, false);
        fixture::clock = 12;
        recording::Frame();
        clip();
        fixture::active = false;
        fixture::complete = true;
        change();
    };
    // Finished, but no PB: the results are recorded as after a PB.
    finish([] { fixture::pb = false; });
    ExpectFinish(true);
    assert(Kept().achievement == Achievement::None && introparts::shownTime == fixture::elapsed);
    // One that doesn't count (the game says so, or a plugin helped).
    finish([] { fixture::valid = false; });
    ExpectFinish(true);
    Kept();
    // A PB the output criteria doesn't keep is still one.
    finish([] {
        recording::gSave = recording::Save::Gold;
        fixture::gold = 5;
        fixture::silver = 20;
        recording::gFetch = recording::Fetch::Ready;
    });
    ExpectFinish(true);
    assert(Kept().achievement == Achievement::Silver);
    recording::gSave = recording::Save::PersonalBest;
    // The game never says how it ended.
    finish([] { fixture::prepared = false; });
    assert(Goes());
    fixture::seconds += recording::kResultSeconds + 1;
    recording::Frame();
    assert(Kept().time == 12);
    // Asked for while the results are recorded; the game closes.
    Start();
    recording::Frame();
    assert(recording::gHoldUntil >= 0 && recording::RequestClip(1));
    recording::EndClip();
    assert(Kept().time == fixture::elapsed && recording::ClipHandover());
    // The recorder is turned off, or hangs.
    StartWithRules(-1, -1, "never", 0, false);
    clip();
    auto capture = recording::gCapture;
    recording::RemoveOwner(1);
    assert(capture->commands.size() == 1 && capture->commands.front().pb && capture->stop);
    recording::gRetiring.clear();
    StartWithRules(-1, -1, "never", 0, false);
    clip();
    capture = recording::gCapture;
    recording::ReplaceHungWorker();
    assert(capture->commands.size() == 1 && capture->commands.front().pb);
    recording::gRetiring.clear();
    recording::gReplaced = 0;
    // It can't be recorded any further: saved up to there, and the rest of the run isn't begun again.
    StartWithRules(-1, -1, "never", 0, false);
    clip();
    recording::gCapture->cutShort = "The game resolution changed";
    recording::Frame();
    recording::Frame();
    Kept();
    assert(recording::gCapture->commands.size() == 1 && recording::gCapture->attemptLost && recording::Problem(1) == "error");
    // Nothing is being recorded: no clip.
    assert(!recording::RequestClip(1));
    StartWithRules(-1, -1, "never", 0, false);
    recording::gCapture->attemptLost = true;
    assert(!recording::RequestClip(1));
    std::puts("recording_test: clips are kept however their run ends: ok");
}
// A worker that hangs is replaced, with the settings chosen last; after a few of them the recorder stops.
void TestHungWorker() {
    recording::StallWatch watch;
    int64_t now = 1;
    const auto still = [&](int64_t step, int frames) {
        bool stalled = false;
        for (int i = 0; i < frames; ++i) stalled = watch.Stalled(7, now += step);
        return stalled;
    };
    assert(!still(100000, 1400));                   // 14 s without a sign of life
    assert(!watch.Stalled(8, now += 100000));       // one: starts over
    assert(!still(100000, 1400) && still(100000, 200));
    watch.Reset();
    assert(!still(100000, 400) && watch.Stalled(7, now += 100000, true));   // 4 s, and then something waits for it
    watch.Reset();
    assert(!still(36000000000, 10));                // the computer slept: a frame counts for a quarter second at most

    const auto playing = [] {
        Start();
        fixture::active = true;
        fixture::complete = false;
        recording::gRetiring.clear();
    };
    playing();
    auto hung = recording::gCapture;
    hung->plugin = "test";
    hung->doing = "handing a frame to the video encoder";
    hung->pending = hung->options;
    hung->pending->fps = 77;
    recording::ReplaceHungWorker();
    assert(recording::gCapture != hung && hung->stop && hung->abandoned && recording::gRetiring.size() == 1);
    assert(recording::gCapture->options.fps == 77 && recording::gCapture->attemptLost && !recording::gCapture->finished);
    assert(recording::gCapture->error.find("handing a frame") != std::string::npos && recording::Problem(1) == "error");
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.empty());  // the run under way is not begun halfway
    fixture::run = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1 && !recording::gCapture->attemptLost);

    // A finished run already judged a keeper is still handed to the old worker, which nothing waits for.
    Start();
    recording::Frame();
    hung = recording::gCapture;
    recording::ReplaceHungWorker();
    assert(hung->commands.size() == 1 && hung->commands.front().pb && hung->finishing == 1 && !recording::ClipHandover());

    // Reset four seconds after it hung: replaced at once, and the new run is recorded.
    playing();
    hung = recording::gCapture;
    hung->slowStep = false;
    recording::gStallWatch.Reset();
    const int64_t past = recording::CaptureClock() - 40000000;
    for (int i = 0; i <= 40; ++i) recording::gStallWatch.Stalled(hung->beats, past + i * 1000000);
    recording::Frame();
    assert(recording::gCapture == hung);            // nothing waits for it yet
    fixture::active = false;
    fixture::countdown = true;
    fixture::run = 2;
    recording::Frame();
    recording::Frame();
    assert(recording::gCapture != hung && !recording::gCapture->attemptLost);
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1 && recording::gCapture->commands.front().kind == recording::Command::Begin);
    fixture::countdown = false;
    fixture::active = true;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1 && recording::Error(1).empty());
    recording::gReplaced = 2;

    // Counting down: begun once the new worker is ready.
    playing();
    fixture::active = false;
    fixture::countdown = true;
    recording::ReplaceHungWorker();
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    fixture::countdown = false;

    // The same encoder hanging twice is told to the plugin, once; hanging elsewhere doesn't count against it.
    std::string codec;
    recording::gHangs.clear();
    recording::gReplaced = 0;
    for (const char* doing : {"taking the game's sound", "closing the video encoder", "handing a frame to the video encoder"}) {
        assert(!recording::FrozenEncoder(1, codec) && codec.empty());
        playing();
        recording::gCapture->options.codec = recording::Codec::H265;
        recording::gCapture->doing = doing;
        recording::ReplaceHungWorker();
    }
    assert(recording::FrozenEncoder(1, codec) && codec == "h265" && !recording::FrozenEncoder(1, codec));

    playing();
    recording::ReplaceHungWorker();
    const std::string error = recording::Error(1);
    assert(recording::State(1) == "error" && error.find("restart the game") != std::string::npos);
    fixture::run = 2;
    recording::Frame();
    assert(recording::Error(1) == error);           // not hidden behind "still preparing"
    recording::gRetiring.clear();
    recording::gReplaced = 0;
}

int main() {
    TestProblem();
    TestStopRules();
    TestClips();
    TestHungWorker();
    assert(recording::PyrowaveApiVersionSupported(1, 0, 0));
    assert(!recording::PyrowaveApiVersionSupported(1, 0, 1) &&
           !recording::PyrowaveApiVersionSupported(1, 1, 0) &&
           !recording::PyrowaveApiVersionSupported(2, 0, 0));
    assert(recording::PyrowaveFrameBudget(20000000, 60) == 41666);
    assert(recording::PyrowaveFrameBudget(150000000, 30) == 625000);
    assert(recording::PyrowaveFrameBudget(20000000, 0) == 0);

    Start();
    ExpectFinish(true);
    Start();
    fixture::pb = false;
    ExpectFinish(false);
    Start();
    fixture::prepared = false;
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::prepared = true;
    fixture::acceptedAttempt = 0;
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::acceptedAttempt = 1;
    ExpectFinish(true);
    Start();
    fixture::tainted = true;
    ExpectFinish(false);
    Start();
    fixture::eligible = false;
    ExpectFinish(false);
    Start();
    fixture::valid = false;
    ExpectFinish(false);
    Start();
    fixture::complete = false;
    fixture::active = true;
    fixture::run = 2;
    fixture::leaderboard = false;                       // no leaderboard yet: the run is recorded all the same
    recording::Frame();
    assert(recording::gCapture->commands.size() == 2);
    assert(recording::gCapture->commands.back().kind == recording::Command::Begin);
    assert(recording::gCapture->error.empty() && !recording::gCapture->attemptLost);
    Start();
    fixture::elapsed = std::numeric_limits<double>::quiet_NaN();
    ExpectFinish(false);
    Start();
    fixture::complete = false;
    fixture::active = true;
    fixture::run = -1;
    recording::Frame();
    assert(recording::gCapture->commands.empty()); // Pawn loss at a respawn is not an aborted run.
    fixture::run = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 2);
    assert(!recording::gCapture->commands.front().pb); // A restart discards the incomplete run.
    assert(recording::gCapture->commands.back().kind == recording::Command::Begin);
    Start();
    fixture::complete = false;
    fixture::active = false;
    fixture::generation = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Finish);
    recording::gCapture->commands.clear();
    fixture::active = true;
    fixture::run = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Begin);
    assert(recording::history::CleanName("map:<test>... ") == L"map__test_");
    Start();
    fixture::complete = false;
    fixture::active = true;
    fixture::run = 2;
    recording::gCapture->ready = false;
    recording::Frame();
    assert(!recording::gCapture->error.empty());
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    std::puts("recording_test: PB flag, accepted attempt identity, eligibility, taint, respawn and restart: ok");

    // A new attempt first seen counting down (the on-screen 3-2-1, not yet Active) is recorded too, and becoming
    // Active afterward (the same run) begins nothing new.
    Start();
    fixture::complete = false;
    fixture::active = false;
    fixture::countdown = true;
    fixture::run = 2;
    fixture::acceptedAttempt = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 2);
    assert(!recording::gCapture->commands.front().pb); // the previous (unfinished) attempt is discarded
    assert(recording::gCapture->commands.back().kind == recording::Command::Begin);
    recording::gCapture->commands.clear();
    recording::Frame();
    assert(!recording::gActive.clockAt);
    fixture::countdown = false;
    fixture::active = true;
    fixture::clock = 0.25;      // first seen a little late: when it started is what counts, and stays
    const int64_t earliest = recording::CaptureClock() - 2500000;
    recording::Frame();
    const int64_t clockAt = recording::gActive.clockAt;
    assert(recording::gCapture->commands.empty() && clockAt >= earliest && clockAt <= recording::CaptureClock() - 2500000);
    fixture::clock = 3;
    recording::Frame();
    assert(recording::gActive.clockAt == clockAt);
    fixture::active = false;
    fixture::complete = true;
    ExpectFinish(true);
    assert(recording::gCapture->commands.front().clip.clockAt == clockAt);
    // A recorder still preparing when the countdown is first seen (a restart right after an attempt was dropped) begins
    // the attempt as soon as it is ready, once.
    const auto restartUnready = [] {
        Start();
        fixture::complete = false;
        fixture::active = false;
        fixture::countdown = true;
        fixture::run = 2;
        recording::gActive = {};        // the dropped attempt
        recording::gCapture->ready = false;
        recording::Frame();
        assert(recording::gCapture->error.empty() && !recording::gCapture->attemptLost);
        assert(recording::gCapture->commands.empty());
    };
    restartUnready();
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Begin);
    fixture::countdown = false;
    fixture::active = true;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1 && !recording::gCapture->attemptLost);
    // Still preparing when the timer starts: lost, and not begun halfway through.
    restartUnready();
    fixture::countdown = false;
    fixture::active = true;
    recording::Frame();
    assert(!recording::gCapture->error.empty() && recording::gCapture->attemptLost);
    recording::gCapture->ready = true;
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    // New settings, or a step down, are taken between two attempts: a restart that still counts down waits for that, one
    // whose timer runs already does not.
    for (const bool lower : {false, true}) {
        const auto restart = [&](bool counting) {
            Start();
            fixture::complete = false;
            fixture::active = !counting;
            fixture::countdown = counting;
            fixture::run = 2;
            if (lower) recording::gCapture->lowerNext = true;
            else recording::gCapture->pending = recording::gCapture->options;
            recording::Frame();
        };
        auto& capture = recording::gCapture;
        restart(true);
        assert(capture->commands.size() == 1 && capture->commands.front().kind == recording::Command::Finish && !capture->ready);
        recording::Frame();
        assert(capture->commands.size() == 1 && !capture->attemptLost);
        capture->commands.clear();      // the recorder took the Finish and the settings
        capture->pending.reset();
        capture->lowerNext = false;
        capture->ready = true;
        recording::Frame();
        assert(capture->commands.size() == 1 && capture->commands.front().kind == recording::Command::Begin);
        restart(false);
        assert(capture->commands.size() == 2 && capture->commands.back().kind == recording::Command::Begin && capture->ready);
    }
    fixture::countdown = false;
    std::puts("recording_test: the 3-2-1 countdown begins the attempt: ok");

    // A PB verdict already judged Keep holds the clip open so it reaches the results screen's reveal; it is not ended
    // until the hold elapses.
    Start();
    recording::Frame();
    assert(recording::gCapture->commands.empty()); // judged Keep: held open, not ended yet
    recording::Frame();
    assert(recording::gCapture->commands.empty()); // still within the hold
    fixture::seconds += recording::kResultsHoldSeconds;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Finish);
    assert(recording::gCapture->commands.front().pb);
    assert(recording::gCapture->commands.front().clip.time == fixture::elapsed);
    // A Keep verdict is still saved even if the next attempt begins before the hold elapses (the clip just won't
    // reach as far into the results screen).
    Start();
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::complete = false;
    fixture::active = true;
    fixture::run = 2;
    fixture::acceptedAttempt = 2;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 2);
    assert(recording::gCapture->commands.front().kind == recording::Command::Finish && recording::gCapture->commands.front().pb);
    assert(recording::gCapture->commands.front().clip.time == fixture::elapsed);
    assert(recording::gCapture->commands.back().kind == recording::Command::Begin);
    std::puts("recording_test: a kept PB holds the clip open for the results screen: ok");

    // Turning the recorder off during the hold (what leaving the map does) still keeps the clip: its Finish is queued
    // before the stop. An attempt that has not finished is discarded.
    for (const bool finished : {true, false}) {
        Start();
        if (!finished) {
            fixture::complete = false;
            fixture::active = true;
        }
        recording::Frame();
        const auto capture = recording::gCapture;
        assert(capture->commands.empty() && !capture->stop);
        recording::RemoveOwner(1);
        assert(capture->stop && capture->commands.size() == 1);
        assert(capture->commands.front().kind == recording::Command::Finish && capture->commands.front().pb == finished);
        assert(!finished || capture->commands.front().clip.time == fixture::elapsed);
        assert(recording::State(1) == "off");
        // A race started while it is still being saved pauses its re-encode, and a host shutdown lets it go on.
        fixture::complete = false;
        fixture::active = true;
        recording::Frame();
        assert(recording::history::RunActive());
        recording::Shutdown();
        assert(!recording::history::RunActive());
        capture->finished = true;
        recording::Frame();
        assert(recording::gRetiring.empty());
    }
    // The last recording and re-encode are still shown with the recorder off, to the plugin that made them only.
    Start();
    recording::gPaths[1] = recording::gCapture->paths;
    const auto paths = recording::gCapture->paths;
    recording::RemoveOwner(1);
    paths->saved = "late.mkv";       // the save ends after the recorder is off
    paths->reencoded = "late.mp4";
    assert(recording::LastSaved(1) == "late.mkv" && recording::LastReencoded(1) == "late.mp4");
    assert(recording::LastSaved(2).empty() && recording::LastReencoded(-1).empty());
    recording::gPaths.clear();
    recording::gRetiring.clear();
    std::puts("recording_test: turning the recorder off keeps a finished PB and the last saved paths: ok");

    // A finish that earns a better medal than the attempt began with holds the clip open longer still: longer for a
    // newly earned bronze than for silver/gold/author, plus a flat extra either way; no longer at all for a medal no
    // better than the one already held (a worse tier, or the same tier again).
    Start();
    recording::gPriorMedal = -1;     // no medal held before this attempt
    fixture::medal = 1;              // bronze newly earned
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::seconds += recording::kResultsHoldSeconds + recording::kBronzeMedalHoldSeconds + recording::kAnyMedalHoldSeconds;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Finish);

    Start();
    recording::gPriorMedal = -1;
    fixture::medal = 3;              // gold newly earned
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::seconds += recording::kResultsHoldSeconds + recording::kOtherMedalHoldSeconds + recording::kAnyMedalHoldSeconds;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);

    Start();
    recording::gPriorMedal = 3;      // already gold
    fixture::medal = 2;              // a silver-tier finish, worse than the gold already held: nothing extra
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::seconds += recording::kResultsHoldSeconds;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);

    Start();
    recording::gPriorMedal = 1;      // already bronze
    fixture::medal = 1;              // the same tier again (a faster bronze, say): nothing extra
    recording::Frame();
    assert(recording::gCapture->commands.empty());
    fixture::seconds += recording::kResultsHoldSeconds;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    std::puts("recording_test: a newly earned medal holds the clip open longer: ok");

    // Which personal bests each Save choice keeps.
    using recording::Save;
    Save save = Save::PersonalBest;
    assert(recording::ParseSave("wr", save) && save == Save::WorldRecord);
    assert(recording::ParseSave("top10", save) && save == Save::Top10);
    assert(recording::ParseSave("bronze", save) && save == Save::Bronze);
    assert(!recording::ParseSave("gold medal", save) && !recording::ParseSave("", save));
    recording::Cutoffs medals;
    medals.author = 5.0;
    medals.gold = 6.0;
    medals.silver = 7.0;
    medals.bronze = 9.0;
    assert(recording::Qualifies(Save::PersonalBest, 99, medals));
    assert(recording::Qualifies(Save::Bronze, 8.5, medals) && !recording::Qualifies(Save::Bronze, 9.5, medals));
    assert(recording::Qualifies(Save::Bronze, 4.0, medals)); // A better tier always counts for a worse one.
    assert(recording::Qualifies(Save::Silver, 6.5, medals) && !recording::Qualifies(Save::Silver, 8.0, medals));
    assert(recording::Qualifies(Save::Gold, 5.5, medals) && !recording::Qualifies(Save::Gold, 6.5, medals));
    assert(recording::Qualifies(Save::Author, 4.999, medals) && !recording::Qualifies(Save::Author, 5.0, medals));
    medals.author = 0; // A medal the map doesn't have is never beaten.
    assert(!recording::Qualifies(Save::Author, 1.0, medals));
    recording::Cutoffs board;
    board.worldRecord = 500000;       // the leaderboard keeps hundred-thousandths of a second
    board.top10 = 900000;
    assert(recording::Qualifies(Save::WorldRecord, 5.0, board) && !recording::Qualifies(Save::WorldRecord, 5.001, board));
    assert(recording::Qualifies(Save::Top10, 9.0, board) && !recording::Qualifies(Save::Top10, 9.001, board));
    assert(recording::Qualifies(Save::Top10, 4.0, board));
    // Real data: 27.184 s is 2718409 on the board. A run far slower than the record must not pass for it (the scores
    // were once compared as milliseconds, which made every run a world record).
    board.worldRecord = board.top10 = 2718409;
    assert(recording::Qualifies(Save::WorldRecord, 27.184, board) && !recording::Qualifies(Save::WorldRecord, 27.1842, board));
    assert(!recording::Qualifies(Save::WorldRecord, 100, board) && !recording::Qualifies(Save::Top10, 100, board));
    assert(!recording::Qualifies(Save::WorldRecord, 28, board) && recording::Qualifies(Save::WorldRecord, 26, board));
    board.worldRecord = board.top10 = recording::kNoCutoff; // An empty board: any PB is the record.
    assert(recording::Qualifies(Save::WorldRecord, 99, board) && recording::Qualifies(Save::Top10, 99, board));

    // The recorder applies the criterion when the run ends, and keeps or discards the recording.
    Start();
    recording::gCapture->options.save = "gold";
    fixture::gold = 13;
    Restart();
    assert(recording::gSave == Save::Gold);
    ExpectFinish(true); // 12.345 s beats the 13 s gold medal
    Start();
    recording::gCapture->options.save = "gold";
    fixture::gold = 12;
    Restart();
    ExpectFinish(false);
    Start();
    recording::gCapture->options.save = "silver"; // A map with no medal times can't judge a medal
    Restart();
    ExpectFinish(false);
    assert(!recording::gCapture->error.empty());
    for (const bool wins : {true, false}) {
        Start();
        recording::gCapture->options.save = "wr";
        fixture::board = {wins ? 1300000 : 1200000, 1400000};   // 12.345 s against a 13 s or a 12 s record
        Restart();
        ExpectFinish(wins);
    }
    Start();
    recording::gCapture->options.save = "top10"; // fewer than ten entries: a place is free
    fixture::board = {100000, 200000, 300000};
    Restart();
    ExpectFinish(true);
    // A WR or Top 10 run whose leaderboard can't be read goes by the author time (12.345 s against 13 s or 12 s), and is
    // kept on a map without one. The same when there is no leaderboard, or when it never answers.
    enum class Broken { Refuses, Missing, Silent };
    for (const char* save : {"wr", "top10"})
        for (const Broken broken : {Broken::Refuses, Broken::Missing, Broken::Silent})
            for (const auto& [author, kept] : {std::pair<double, bool>{13, true}, {12, false}, {0, true}}) {
                const auto begin = [&, author = author] {
                    Start();
                    recording::gCapture->options.save = save;
                    fixture::author = author;
                    fixture::boardOk = broken != Broken::Refuses;
                    fixture::leaderboard = broken != Broken::Missing;
                    fixture::boardSilent = broken == Broken::Silent;
                    Restart();
                };
                begin();
                if (broken == Broken::Silent) {         // it has a few seconds to answer, during which nothing is decided
                    recording::Frame();
                    fixture::seconds += recording::kResultSeconds - 0.1;
                    recording::Frame();
                    assert(recording::gCapture->commands.empty() && recording::gHoldUntil < 0);
                    fixture::seconds += 0.2;
                }
                ExpectFinish(kept);
                assert(recording::gCapture->error.empty());
                // Left (or restarted) before the leaderboard answered: judged there and then, by the finished map's times.
                begin();
                recording::Frame();
                fixture::author = author == 13 ? 1 : 100;
                const auto capture = recording::gCapture;
                recording::RemoveOwner(1);
                assert(capture->commands.size() == 1 && capture->commands.front().pb == kept);
                assert(!kept || (capture->commands.front().clip.time == fixture::elapsed &&
                                 capture->commands.front().clip.achievement == recording::Achievement::Unknown));
                assert(recording::gUndecided == 0);
                capture->finished = true;
            }
    recording::gRetiring.clear();
    // A leaderboard that can be read again while the run goes on counts as if nothing had happened.
    for (const bool wins : {true, false}) {
        Start();
        recording::gCapture->options.save = "wr";
        fixture::author = wins ? 12 : 13;               // the author time alone would say the opposite
        fixture::board = {wins ? 1300000 : 1200000};
        fixture::leaderboard = false;
        fixture::complete = false;
        fixture::active = true;
        fixture::run = fixture::acceptedAttempt = 2;
        recording::Frame();
        recording::gCapture->commands.clear();
        fixture::leaderboard = true;
        recording::Frame();
        assert(recording::gFetch == recording::Fetch::Failed);      // not every frame
        fixture::seconds += recording::kRetryFetchSeconds;
        recording::Frame();
        assert(recording::gFetch == recording::Fetch::Ready && recording::gCapture->commands.empty());
        fixture::active = false;
        fixture::complete = true;
        ExpectFinish(wins);
    }
    std::puts("recording_test: an unreadable leaderboard falls back to the author time: ok");
    std::puts("recording_test: save criteria (WR, Top 10, medals, PB): ok");

    // The best a kept run achieved goes with its clip, whatever the save criterion asked for: what it is kept or deleted by.
    using recording::Achievement;
    recording::history::SetKeepSizes("", {});
    const auto achieves = [](Achievement expected, std::vector<int64_t> board, double author, double gold, double silver,
                             double bronze, bool boardOk = true, int rank = 0) {
        recording::gFetch = recording::Fetch::None;     // not the last case's answer
        Start();
        fixture::board = std::move(board);
        fixture::boardOk = boardOk;
        fixture::author = author;
        fixture::gold = gold;
        fixture::silver = silver;
        fixture::bronze = bronze;
        recording::gFetch = recording::Fetch::None;
        Restart();
        recording::Frame();                             // the verdict: from here on the track may be another
        fixture::author = fixture::gold = fixture::silver = fixture::bronze = 0;
        fixture::seconds += recording::kResultsHoldSeconds;
        recording::Frame();
        const auto& commands = recording::gCapture->commands;
        assert(commands.size() == 1 && commands.front().pb && commands.front().clip.achievement == expected);
        // The intro says the same; Unknown (no leaderboard) leaves the achievement off the card.
        assert(introparts::shown == expected);
        assert(introparts::shownRank == rank && commands.front().clip.rank == rank);
        assert(commands.front().clip.board == (fixture::leaderboard ? "Map_Test" : ""));
        assert(introparts::shownTime == commands.front().clip.time && introparts::shownTime > 12);
    };
    recording::SetIntro(recording::gPlugin, true);
    // 12.345 s, against ten places taken from 10 s on (the tenth at 11.8 s) unless it says otherwise.
    std::vector<int64_t> full;
    for (int i = 0; i < 10; ++i) full.push_back(1000000 + i * 20000);
    achieves(Achievement::PersonalBest, full, 9, 10, 11, 12);
    achieves(Achievement::PersonalBest, full, 0, 0, 0, 0);
    achieves(Achievement::Bronze, full, 9, 10, 11, 13);
    achieves(Achievement::Silver, full, 9, 10, 13, 14);
    achieves(Achievement::Gold, full, 9, 13, 14, 15);
    achieves(Achievement::Author, full, 13, 14, 15, 16);
    achieves(Achievement::Top10, {1000000}, 9, 10, 11, 12, true, 2);
    achieves(Achievement::WorldRecord, {1300000}, 9, 10, 11, 12, true, 1);
    // Its place among the ten: behind every faster time, sharing one with an equal time.
    for (int faster = 1; faster < 10; ++faster) {
        std::vector<int64_t> board;
        for (int i = 0; i < 10; ++i) board.push_back(i < faster ? 1000000 + i * 20000 : 1300000 + i * 20000);
        achieves(Achievement::Top10, board, 9, 10, 11, 12, true, faster + 1);
    }
    const recording::Cutoffs equal{0, 0, 0, 0, 1000000, 1300000, {1000000, 1100000, 1100000, 1300000}};
    assert(recording::RankOf(10, equal) == 1 && recording::RankOf(11, equal) == 2 && recording::RankOf(12, equal) == 4);
    achieves(Achievement::Unknown, full, 9, 10, 11, 13, false);
    // Quick restarts share the leaderboard's answer; a later attempt asks again, and so does a WR or Top 10 criterion.
    recording::gFetch = recording::Fetch::None;
    Start();
    // The input overlay goes with the plugin that asked for it, at the size its recordings have.
    recording::Frame();
    assert(!recording::inputoverlay::gOn);
    recording::gLeaving = false;             // (Shutdown was tried above)
    // With the recorder off nothing is recorded: during gameplay it is the game's own.
    {
        namespace o = recording::inputoverlay;
        const auto capture = std::exchange(recording::gCapture, nullptr);
        recording::ShowInputOverlay(recording::gOwner, true, false);
        recording::Frame();
        assert(o::gShows && !o::gOn && !o::gOnScreen && !o::gHides);
        recording::ShowInputOverlay(recording::gOwner, false, true);
        recording::Frame();
        assert(!o::gShows && !o::gOn && o::gHides);
        recording::ShowInputOverlay(recording::gOwner, false, false);
        recording::gCapture = capture;
    }
    const auto shows = [&](int owner, bool duringGameplay, bool inRecordings) {
        namespace o = recording::inputoverlay;
        recording::ShowInputOverlay(owner, duringGameplay, inRecordings);
        recording::Frame();
        return std::string(o::gOn ? "video " : "") + (o::gOnScreen ? "screen " : "") + (o::gHides ? "hides" : "");
    };
    const int own = recording::gOwner, other = own + 1;
    assert(shows(other, false, true) == "hides" && shows(other, false, false).empty());     // (not that plugin's recording)
    // The four combinations. The game's own is both on screen and recorded, so it is hidden when only one is wanted.
    assert(shows(own, false, true) == "video hides" && recording::inputoverlay::gWidth == recording::gCapture->options.width);
    assert(shows(own, true, true) == "video screen ");
    assert(shows(own, true, false) == "screen hides");
    assert(shows(own, false, false).empty());
    const uint64_t asked = recording::gFetchId;
    Restart();
    assert(recording::gFetchId == asked);
    recording::gCapture->options.save = "top10";
    fixture::run = 1;
    fixture::complete = false;
    fixture::active = true;
    recording::Frame();
    assert(recording::gFetchId == asked + 1);
    recording::gCapture->options.save = "pb";
    fixture::seconds += recording::kReuseFetchSeconds;
    fixture::run = 2;
    recording::Frame();
    assert(recording::gFetchId == asked + 2);
    std::puts("recording_test: what a kept run achieved: ok");

    // A Daily challenge goes by its own leaderboard, for places and for personal bests, whatever the game says about the map.
    {
        const auto fresh = [] {
            recording::gDailyTimes.clear();
            recording::gOwnTime = {};
            recording::gAskedOwn.clear();
            recording::gDailyBoard = {};
            recording::gKnownBoard = {};
            recording::gFetch = recording::Fetch::None;
            fixture::ownOk = true;
            fixture::ownSilent = false;
            fixture::own = 0;
            fixture::daily = true;
        };
        const auto daily = [&](const char* save, std::vector<int64_t> board, int64_t own, bool mapPb, bool kept, Achievement achieved) {
            fresh();
            Start();
            recording::gFetch = recording::Fetch::None;     // not Start's answer
            recording::gCapture->options.save = save;
            fixture::board = std::move(board);
            fixture::own = own;
            fixture::pb = mapPb;
            Restart();
            assert(fixture::askedBoard == 8);
            recording::Frame();
            fixture::seconds += recording::kResultsHoldSeconds;
            recording::Frame();
            const auto& commands = recording::gCapture->commands;
            assert(commands.size() == 1 && commands.front().pb == kept);
            assert(commands.front().clip.daily == "2026-12-30");
            assert(!kept || commands.front().clip.board == fixture::dailyBoard);
            assert(!kept || commands.front().clip.achievement == achieved);
        };
        // 12.345 s. The map's own best is faster (the game says no PB), but in the Daily it is one, and may win the day.
        daily("pb", full, 1300000, false, true, Achievement::PersonalBest);
        daily("pb", full, 0, false, true, Achievement::PersonalBest);
        daily("wr", {1300000, 1400000}, 1400000, false, true, Achievement::WorldRecord);
        daily("top10", {1000000, 1300000}, 1300000, false, true, Achievement::Top10);
        daily("top10", full, 0, true, false, Achievement::None);
        daily("wr", {1200000}, 0, true, false, Achievement::None);
        // Slower than the player's time in the Daily: no PB there, whatever the game says.
        daily("pb", full, 1200000, true, false, Achievement::None);
        daily("wr", {1300000}, 1200000, true, false, Achievement::None);
        // Steam already has this finish.
        daily("pb", full, 1234500, true, true, Achievement::PersonalBest);
        // Without the player's time there the run counts as a PB; one slower than a finish seen here doesn't.
        const auto unread = [&](int64_t seen, bool silent, bool kept) {
            fresh();
            Start();
            recording::gFetch = recording::Fetch::None;     // not Start's answer
            recording::gCapture->options.save = "pb";
            fixture::pb = false;
            fixture::ownOk = false;
            fixture::ownSilent = silent;
            if (seen) recording::gDailyTimes[fixture::dailyBoard] = seen;
            Restart();
            recording::Frame();
            if (silent && kept) {
                assert(recording::gCapture->commands.empty() && recording::gHoldUntil < 0);     // it has some time to answer
                fixture::seconds += recording::kResultSeconds + 0.1;
            }
            ExpectFinish(kept);
        };
        for (const bool silent : {false, true}) {
            unread(0, silent, true);
            unread(1300000, silent, true);
            unread(1200000, silent, false);
        }
        // Restarted before the answer: judged there and then, and kept.
        fresh();
        Start();
        recording::gFetch = recording::Fetch::None;     // not Start's answer
        recording::gCapture->options.save = "pb";
        fixture::pb = false;
        fixture::ownSilent = true;
        Restart();
        recording::Frame();
        const auto capture = recording::gCapture;
        recording::RemoveOwner(1);
        assert(capture->commands.size() == 1 && capture->commands.front().pb);
        capture->finished = true;
        recording::gRetiring.clear();
        // A clip there is kept either way, but only one that beats the player's time in the Daily is a personal best, also when
        // it is judged as the next run begins.
        for (const bool best : {true, false})
            for (const bool early : {true, false}) {
                fresh();
                Start();
                recording::gFetch = recording::Fetch::None;     // not Start's answer
                recording::gCapture->options.save = "pb";
                fixture::board = full;
                fixture::own = best ? 1300000 : 1200000;
                fixture::complete = false;
                fixture::active = true;
                fixture::run = 2;
                recording::gCapture->commands.clear();
                recording::Frame();
                assert(recording::gActive.id && recording::RequestClip(1));
                recording::gCapture->commands.clear();
                recording::gOwnFetch = early ? recording::Fetch::Loading : recording::gOwnFetch;
                fixture::acceptedAttempt = 2;
                fixture::active = false;
                fixture::complete = true;
                recording::Frame();
                if (early) {
                    assert(recording::gCapture->commands.empty() && recording::gUndecided > 0 && recording::gHoldUntil < 0);
                    recording::gOwnFetch = recording::Fetch::Ready;
                    recording::EndPending();
                } else {
                    fixture::seconds += recording::kResultsHoldSeconds;
                    recording::Frame();
                }
                assert(Kept().achievement == (best ? Achievement::PersonalBest : Achievement::None) && Kept().time == fixture::elapsed);
            }
        // The leaderboard has no name or can't be found: never the map's instead. WR falls back to the author time.
        for (const bool named : {true, false}) {
            fresh();
            Start();
            recording::gFetch = recording::Fetch::None;     // not Start's answer
            const std::string name = fixture::dailyBoard;
            if (!named) fixture::dailyBoard.clear();
            fixture::leaderboard = !named;
            recording::gDailyBoard = {};            // (Start found it)
            fixture::askedBoard = 0;
            recording::gCapture->options.save = "wr";
            fixture::author = 13;
            fixture::board = {100000};
            Restart();
            ExpectFinish(true);
            assert(fixture::askedBoard == 0);
            fixture::dailyBoard = name;
        }
        // The second finish of a day is held against the first one, although Steam's answer is from before it.
        fresh();
        Start();
        recording::gFetch = recording::Fetch::None;     // not Start's answer
        recording::gCapture->options.save = "pb";
        Restart();
        ExpectFinish(true);
        const double first = fixture::elapsed;
        fixture::elapsed = first + 1;
        fixture::complete = false;
        fixture::active = true;
        fixture::acceptedAttempt = 1;
        fixture::run = 1;
        recording::gCapture->commands.clear();
        recording::Frame();
        recording::gCapture->commands.clear();
        fixture::active = false;
        fixture::complete = true;
        recording::Frame();
        assert(recording::gCapture->commands.size() == 1 && !recording::gCapture->commands.front().pb);
        fixture::elapsed = first;
        // The expected length and the time an attempt is discarded at are the Daily's too.
        fresh();
        Start();
        recording::gFetch = recording::Fetch::None;     // not Start's answer
        fixture::board = full;
        fixture::own = 1500000;
        recording::gOwnTime = {};                   // (Start asked before there was one)
        recording::gAskedOwn.clear();
        recording::gKnownBoard = {};
        recording::gAskedBoard = 0;
        fixture::records = {{"test", 11}};
        assert(std::abs(recording::ExpectedSeconds("pb") - 15) < 1e-6 && std::abs(recording::StopTimeLimit("pb", "pb") - 15) < 1e-6);
        assert(std::abs(recording::StopTimeLimit("wr", "pb") - 10) < 1e-6 && std::abs(recording::StopTimeLimit("save", "pb") - 15) < 1e-6);
        fixture::daily = false;
        assert(std::abs(recording::ExpectedSeconds("pb") - 11) < 1e-6);
        // The game says it is the Daily only after the attempt began.
        Start();
        recording::gFetch = recording::Fetch::None;     // not Start's answer
        fixture::run = 2;
        fixture::complete = false;
        fixture::active = true;
        recording::Frame();
        assert(recording::gActive.daily.empty());
        fixture::daily = true;
        recording::Frame();
        assert(recording::gActive.daily == "2026-12-30" && fixture::askedBoard == 8);
        fixture::daily = false;
        fixture::records.clear();
        recording::gFetch = recording::Fetch::None;
        recording::gKnownBoard = {};
    }
    std::puts("recording_test: a Daily challenge goes by its own leaderboard: ok");

    // How long a kept run may get: the criterion's time, or the best one if that is faster; without either, a guess from
    // the slowest medal.
    {
        using recording::ExpectedSeconds;
        Start();
        const auto close = [](double a, double b) { return std::abs(a - b) < 1e-6; };
        const auto best = [](double seconds) { fixture::records = {{"test", seconds}}; };
        fixture::records.clear();
        assert(ExpectedSeconds("pb") == 0 && ExpectedSeconds("nonsense") == 0);
        fixture::author = 10, fixture::gold = 12, fixture::silver = 15, fixture::bronze = 20;
        assert(close(ExpectedSeconds("pb"), 30) && close(ExpectedSeconds("silver"), 15) && close(ExpectedSeconds("author"), 10));
        fixture::author = 50;                       // the game's placeholder, slower than the other medals
        assert(close(ExpectedSeconds("pb"), 30) && close(ExpectedSeconds("gold"), 12) && close(ExpectedSeconds("author"), 12));
        fixture::author = 10;
        best(17);
        assert(close(ExpectedSeconds("pb"), 17) && close(ExpectedSeconds("bronze"), 17) && close(ExpectedSeconds("gold"), 12));
        const auto board = [&](std::vector<int64_t> scores, bool ok = true) {
            fixture::board = std::move(scores);
            fixture::boardOk = ok;
            recording::gKnownBoard = {};
            recording::gAskedBoard = 0;
        };
        board(full);
        assert(close(ExpectedSeconds("top10"), 11.8) && close(ExpectedSeconds("wr"), 10));
        fixture::boardOk = false;                   // known already: not asked again
        assert(close(ExpectedSeconds("top10"), 11.8));
        best(11);
        assert(close(ExpectedSeconds("top10"), 11));
        best(17);
        board({1000000});                           // fewer than ten: any best is a Top 10
        assert(close(ExpectedSeconds("top10"), 17));
        board(full, false);                         // no answer: the best time, and asked again only after a while
        assert(close(ExpectedSeconds("top10"), 17));
        fixture::boardOk = true;
        assert(close(ExpectedSeconds("top10"), 17));
        fixture::seconds += recording::kAskBoardSeconds;
        assert(close(ExpectedSeconds("top10"), 11.8));
        // What a limit comes to on this map: the same times, but nothing where they are no limit.
        using recording::StopTimeLimit;
        assert(close(StopTimeLimit("top10", "pb"), 11.8) && close(StopTimeLimit("wr", "pb"), 10));
        assert(close(StopTimeLimit("author", "pb"), 10) && close(StopTimeLimit("gold", "pb"), 12) && close(StopTimeLimit("silver", "pb"), 15) &&
               close(StopTimeLimit("bronze", "pb"), 20) && close(StopTimeLimit("pb", "wr"), 17));
        assert(close(StopTimeLimit("save", "top10"), 11.8) && close(StopTimeLimit("save", "bronze"), 17));
        assert(StopTimeLimit("never", "pb") == 0 && StopTimeLimit("custom", "pb") == 0 && StopTimeLimit("platinum", "pb") == 0 &&
               StopTimeLimit("pb", "platinum") == 0);
        fixture::leaderboard = false;
        assert(close(ExpectedSeconds("top10"), 17));
        assert(StopTimeLimit("wr", "pb") == 0 && StopTimeLimit("top10", "pb") == 0 && close(StopTimeLimit("save", "wr"), 17));
        best(0);
        assert(StopTimeLimit("pb", "pb") == 0 && StopTimeLimit("save", "wr") == 0);
        best(17);
        fixture::records.clear();
        // An attempt takes it along, with the countdown and results.
        recording::gCapture->options.save = "gold";
        fixture::author = 10;
        fixture::gold = 12;
        fixture::leaderboard = true;
        fixture::complete = false;
        fixture::active = true;
        fixture::run = 2;
        recording::gCapture->commands.clear();
        recording::Frame();
        assert(close(recording::gCapture->commands.back().clip.expected, 17));
        // Twice the recording has to fit the drive, with what it took already counted as free; its length is the expected
        // one until it is longer.
        const double rate = 8e6;                    // 1 MB (10^6) a second
        assert(!recording::DiskShort(200000001, 0, rate, 100, 1) && recording::DiskShort(200000000, 0, rate, 100, 1));
        assert(!recording::DiskShort(150000001, 50000000, rate, 100, 50) && recording::DiskShort(200000000, 0, rate, 0, 100));
        assert(!recording::DiskShort(200000001, 0, rate, 0, 99));
    }
    std::puts("recording_test: expected length and drive space: ok");

    // The recordings folder is always a full path.
    const std::string home = recording::DefaultFolder();
    assert(home.size() > 3 && home[1] == ':' && home.size() > 7 && home.substr(home.size() - 7) == "Ballest");
    assert(recording::ResolveFolder("") == home && recording::ResolveFolder("   ") == home);
    assert(recording::ResolveFolder("Clips") == home + "\\Clips");
    assert(recording::ResolveFolder(".\\a\\..\\b/c") == home + "\\b\\c");
    assert(recording::ResolveFolder("C:\\Temp\\\\Runs\\") == "C:\\Temp\\Runs");
    assert(recording::ResolveFolder("D:/Videos/Ballest") == "D:\\Videos\\Ballest");
    std::puts("recording_test: output folder resolution: ok");

    // Max file size: MiB; 98% keeps, 98% less 2% overhead and audio is the target, 90% for the retry.
    const uint64_t cap = recording::MegabytesToBytes(50);
    assert(cap == 52428800);
    assert(recording::FitsAsIs(51380224, cap) && !recording::FitsAsIs(51380225, cap) && recording::FitsAsIs(1ull << 40, 0));
    assert(recording::UnderCap(cap - 1, cap) && !recording::UnderCap(cap, cap));
    const unsigned video = recording::ReencodeVideoBitrate(cap, 60, 192000);
    const double bits = (video + 192000.0) * 60;
    assert(bits <= cap * 8 * 0.98 * 0.98 + 1 && bits >= cap * 8 * 0.98 * 0.98 - 600);
    assert(recording::ReencodeVideoBitrate(cap, 0, 192000) == recording::kMinVideoBitsPerSecond);
    assert(recording::ReencodeVideoBitrate(1000, 3600, 192000) == recording::kMinVideoBitsPerSecond);
    std::puts("recording_test: max file size math: ok");

    // The re-encode's own profile: never larger or faster than the recording, the frame rate its whole divisions down to 24.
    assert(!recording::ReencodeProfileProblem(1920, 1080, 120, 192, 0, 0, 0, 0, 90));
    assert(!recording::ReencodeProfileProblem(1920, 1080, 120, 192, 1280, 720, 40, 96, 60));
    assert(recording::ReencodeProfileProblem(1920, 1080, 120, 192, 2560, 1440, 0, 0, 90));  // larger than the recording's
    assert(recording::ReencodeProfileProblem(1920, 1080, 120, 192, 1280, 0, 0, 0, 90));
    assert(recording::ReencodeProfileProblem(1920, 1080, 120, 192, 0, 0, 90, 0, 90));       // 120 / 90 is not whole
    assert(!recording::ReencodeProfileProblem(1920, 1080, 120, 192, 0, 0, 24, 0, 90));
    assert(recording::ReencodeProfileProblem(1920, 1080, 120, 192, 0, 0, 20, 0, 90));       // under 24
    assert(recording::ReencodeProfileProblem(1920, 1080, 60, 192, 0, 0, 120, 0, 90));       // faster than the recording
    assert(recording::ReencodeProfileProblem(1920, 1080, 60, 192, 0, 0, 0, 100, 90));
    assert(recording::ReencodeProfileProblem(1920, 1080, 60, 128, 0, 0, 0, 160, 90));   // more audio than the recording
    assert(!recording::ReencodeProfileProblem(1920, 1080, 60, 128, 0, 0, 0, 128, 90));
    assert(recording::ReencodeProfileProblem(1920, 1080, 60, 192, 0, 0, 0, 0, 59) &&
           recording::ReencodeProfileProblem(1920, 1080, 60, 192, 0, 0, 0, 0, 96));
    {
        int vmaf = 0, files = 0;
        double megabytes = 0;
        // The plan for a short clip is one file at the best quality; a long one is cut, each part within the cap.
        assert(recording::PlanReencode(1920, 1080, 60, 128, 0, 0, 0, 0, "h264", false, 20, 90, 30, vmaf, files, megabytes));
        assert(vmaf == 95 && files == 1 && megabytes > 0 && megabytes <= 20);
        assert(recording::PlanReencode(1920, 1080, 60, 128, 0, 0, 0, 0, "h264", false, 20, 90, 3600, vmaf, files, megabytes));
        assert(files > 1 && vmaf >= 90 && megabytes <= 20);
        assert(!recording::PlanReencode(1920, 1080, 60, 128, 0, 0, 90, 0, "h264", false, 20, 90, 30, vmaf, files, megabytes));
    }
    std::puts("recording_test: re-encode profile and plan: ok");

    const double usable = recording::ReencodeUsableBits(cap);
    // The fewest equal parts of 3600 s that each hold 4000000 + 192000 bits/s within the usable bits: 37 would each be
    // over the cap, 38 each under it.
    assert((4000000 + 192000) * 3600.0 / 37 > usable && (4000000 + 192000) * 3600.0 / 38 <= usable);
    // Boundaries are contiguous, rounded to 100 ns, and end at the duration.
    assert(recording::ReencodeSegmentBound(100, 3, 0) == 0 && recording::ReencodeSegmentBound(100, 3, 1) == 33);
    assert(recording::ReencodeSegmentBound(100, 3, 2) == 67 && recording::ReencodeSegmentBound(100, 3, 3) == 100);
    assert(recording::ReencodeSegmentBound(36000000000ll, 38, 38) == 36000000000ll);
    std::puts("recording_test: re-encode segment count: ok");

    // A kept run takes its map's intro with it, and whether its plugin wants re-encodes to open with it.
    for (const bool wanted : {false, true, false}) {
        recording::SetIntro("other", true);
        recording::SetIntro(recording::gPlugin, wanted);
        Start();
        ExpectFinish(true);
        const recording::Clip& kept = recording::gCapture->commands.front().clip;
        assert(kept.intro == introparts::parts && kept.introWanted == wanted && !recording::gKeptIntro);
    }
    // Intros alone are reason enough to ask for the leaderboard: they show a world record or a Top 10.
    for (const bool wanted : {false, true}) {
        recording::gPlugin = "no sizes";
        recording::SetIntro(recording::gPlugin, wanted);
        recording::gFetch = recording::Fetch::None;
        Start();
        assert(recording::gFetch == (wanted ? recording::Fetch::Ready : recording::Fetch::None));
        assert(recording::gPlugin == "no sizes");
        recording::gPlugin.clear();
    }
    std::puts("recording_test: the map's intro goes with a kept run: ok");

    recording::gCapture.reset();
    recording::gOwner = -1;
    for (const int rate : {151, 2000}) {
        assert(!recording::Enable(6, "test", 1920, 1080, 240, rate, 192, "build", 2, "pb", 0, false, false,
                                  "pyrowave", false, false));
        assert(recording::Error(6).find("visible game window") != std::string::npos);
    }
    for (const int rate : {0, 2001}) {
        assert(!recording::Enable(6, "test", 1920, 1080, 240, rate, 192, "build", 2, "pb", 0, false, false,
                                  "pyrowave", false, false));
        assert(recording::Error(6).find("1-2000 Mbps") != std::string::npos);
    }
    assert(!recording::Enable(6, "test", 1920, 1080, 60, 151, 192, "build", 2, "pb", 0, false, false,
                              "h264", true, false));
    assert(recording::Error(6).find("1-150 Mbps") != std::string::npos);
    assert(!recording::Enable(6, "test", 1920, 1080, 60, 20, 192, "build", 2, "pb", 0, false, false,
                              "pyrowave", false, false));
    assert(recording::Error(6).find("visible game window") != std::string::npos);
    assert(!recording::Enable(7, "test", 1920, 1080, 60, 20, 192, "build", 2, "pb", 0, true, false,
                              "pyrowave", false, false));
    assert(recording::Error(7).find("visible game window") != std::string::npos);
    assert(!recording::Enable(8, "test", 1920, 1080, 60, 20, 192, "build", 2, "pb", 0, false, false,
                              "h264", false, false));
    assert(recording::Error(8).find("no software encoders") != std::string::npos);
    assert(!recording::Enable(9, "test", 1920, 1080, 60, 20, 192, "build", 2, "pb", 0, false, false,
                              "h264", false, false, "", false, 0, 0, 0, 0, 90, "pause", -1));
    assert(recording::Error(9).find("memory buffer") != std::string::npos);
    assert(!recording::Enable(9, "test", 1920, 1080, 60, 20, 192, "build", 2, "pb", 0, false, false,
                              "h264", false, false, "", false, 0, 0, 0, 0, 90, "pause", 1024, true));
    assert(recording::Error(9).find("requires re-encoding") != std::string::npos);
    const uint64_t gib = uint64_t{1} << 30;
    assert(recording::ReencodeMemoryFit(20 * gib, 3 * gib, 2 * gib) == recording::MemoryFit::Ready);
    assert(recording::ReencodeMemoryFit(20 * gib, 3 * gib - 1, 2 * gib) == recording::MemoryFit::Wait);
    assert(recording::ReencodeMemoryFit(20 * gib, 20 * gib, 19 * gib + 1) == recording::MemoryFit::Impossible);
    assert(recording::ReencodeMemoryFit(20 * gib, 3 * gib, 2 * gib, 18 * gib) == recording::MemoryFit::Impossible);
    int vmaf = -1, files = -1;
    double megabytes = -1;
    assert(!recording::PlanReencode(1920, 1080, 60, 192, 0, 0, 0, 0, "pyrowave", false, 20, 90, 60,
                                    vmaf, files, megabytes));
    assert(vmaf == 0 && files == 0 && megabytes == 0);
    std::puts("recording_test: PyroWave budget, re-encode enablement and output refusal: ok");
}
