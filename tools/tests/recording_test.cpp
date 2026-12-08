// Exercise the host's frame policy with a deterministic game-reflection fixture, without a running game.
#include "../../src/host/recording.cpp"

#include <cassert>
#include <cstdio>
#include <limits>

namespace fixture {
uint8_t controller, ui, library, accepted, oldAccepted, structure, property;
uint8_t getAccepted, getSnapshot, isValid, canApply;
int run = 1;
int generation = 1;
int64_t acceptedAttempt = 1;
bool active = true, complete = false, prepared = true, pb = true, tainted = false, eligible = true, valid = true;
bool leaderboard = true, boardOk = true;
std::vector<int64_t> board;
double author = 0, gold = 0, silver = 0, bronze = 0;
double elapsed = 12.345;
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
double Seconds() { return 1; }
void* WindowHandle() { return nullptr; }
}
namespace steam {
uint64_t OwnSteamId() { return 1; }
std::string PersonaName(uint64_t) { return "Player"; }
void DownloadEntries(uint64_t, int, int, std::function<void(bool, std::vector<Entry>)> done) {
    std::vector<Entry> entries;
    for (const int64_t score : fixture::board) {
        Entry entry;
        entry.rank = static_cast<int>(entries.size()) + 1;
        entry.score = static_cast<int>(score);
        entries.push_back(entry);
    }
    done(fixture::boardOk, std::move(entries));
}
}
namespace ghosts {
bool ActiveLeaderboardReady() { return fixture::leaderboard; }
uint64_t ActiveLeaderboardHandle() { return 7; }
}
namespace race {
eng::Obj RaceUi() { return &fixture::ui; }
bool OnTrack() { return true; }
bool EditorTesting() { return false; }
bool Practice() { return false; }
bool Active() { return fixture::active; }
bool Complete() { return fixture::complete; }
int RunId() { return fixture::run; }
bool RunTainted(std::string*) { return fixture::tainted; }
const Track& CurrentTrack() {
    static Track track;
    track.key = "map:test";
    track.name = "test";
    track.authorTime = fixture::author;
    track.goldTime = fixture::gold;
    track.silverTime = fixture::silver;
    track.bronzeTime = fixture::bronze;
    return track;
}
}
namespace hostlog {
std::wstring DataDir() { return L"build"; }
void Write(const char*, const std::string&, const std::string&) {}
}
namespace recording {
int64_t CaptureClock() { return 1000000; }
void CaptureWorker(const std::shared_ptr<CaptureState>&) {}
}

namespace {
void Start() {
    fixture::run = 1;
    fixture::generation = 1;
    fixture::acceptedAttempt = 1;
    fixture::active = fixture::prepared = fixture::pb = fixture::eligible = fixture::valid = true;
    fixture::complete = fixture::tainted = false;
    fixture::leaderboard = fixture::boardOk = true;
    fixture::board.clear();
    fixture::author = fixture::gold = fixture::silver = fixture::bronze = 0;
    fixture::elapsed = 12.345;
    recording::gCapture = std::make_shared<recording::CaptureState>();
    recording::gCapture->ready = true;
    recording::gOwner = 1;
    recording::gRun = -1;
    recording::gGeneration = 1;
    recording::gActive = {};
    recording::gFinishAt = -1;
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
void ExpectFinish(bool pb) {
    recording::Frame();
    const auto& commands = recording::gCapture->commands;
    assert(commands.size() == 1);
    assert(commands.front().kind == recording::Command::Finish);
    assert(commands.front().pb == pb);
    assert(!pb || commands.front().clip.time == fixture::elapsed);
}
}
int main() {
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
    fixture::leaderboard = false;
    recording::Frame();
    assert(recording::gCapture->commands.size() == 1);
    assert(recording::gCapture->commands.front().kind == recording::Command::Finish);
    assert(!recording::gCapture->error.empty());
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
    assert(recording::CleanName("map:<test>... ") == L"map__test_");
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
    board.worldRecord = 5000;
    board.top10 = 9000;
    assert(recording::Qualifies(Save::WorldRecord, 5.0, board) && !recording::Qualifies(Save::WorldRecord, 5.001, board));
    assert(recording::Qualifies(Save::Top10, 9.0, board) && !recording::Qualifies(Save::Top10, 9.001, board));
    assert(recording::Qualifies(Save::Top10, 4.0, board));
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
        fixture::board = {wins ? 13000 : 12000, 14000};
        Restart();
        ExpectFinish(wins);
    }
    Start();
    recording::gCapture->options.save = "top10"; // fewer than ten entries: a place is free
    fixture::board = {1000, 2000, 3000};
    Restart();
    ExpectFinish(true);
    Start();
    recording::gCapture->options.save = "wr";
    fixture::boardOk = false; // an unreadable leaderboard never keeps a recording
    Restart();
    ExpectFinish(false);
    std::puts("recording_test: save criteria (WR, Top 10, medals, PB): ok");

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
}
