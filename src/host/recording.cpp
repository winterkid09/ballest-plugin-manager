#include "recording.hpp"
#include "native_capture.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>
#include <vector>
#include <shlobj.h>

#include "engine.hpp"
#include "game.hpp"
#include "ghosts.hpp"
#include "log.hpp"
#include "race.hpp"
#include "steam.hpp"

namespace recording {
namespace {
std::shared_ptr<CaptureState> gCapture;
std::vector<std::shared_ptr<CaptureState>> gRetiring;
int gOwner = -1, gRun = -1, gGeneration = -1;
uint64_t gSerial = 0;
Clip gActive;
// The settings the attempt in progress began with (the capture's own may change under it only between attempts).
Options gAttempt;
std::string gPlugin, gLoggedError;
std::string gEnableError;
int gEnableErrorOwner = -1;
double gFinishAt = -1;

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
// The audio bit rates the recorder offers (kb/s).
bool AudioKbpsAllowed(int kbps) {
    static constexpr int allowed[] = {32, 64, 96, 128, 160, 192, 256, 320};
    for (const int value : allowed)
        if (kbps == value) return true;
    return false;
}
// What a run has to beat. Medal times are in seconds (0: this map has none); the leaderboard's cutoffs are in
// milliseconds as the leaderboard keeps them, kNoCutoff when nobody is ahead (an empty board, or fewer than ten entries).
constexpr int64_t kNoCutoff = std::numeric_limits<int64_t>::max();
struct Cutoffs {
    double author = 0, gold = 0, silver = 0, bronze = 0;
    int64_t worldRecord = -1, top10 = -1;
};
// Only personal bests are ever asked about. A better medal always counts for a worse one, and a world record for Top 10.
bool Qualifies(Save save, double seconds, const Cutoffs& cutoffs) {
    const auto beats = [&](double medal) { return medal > 0 && seconds < medal; };
    const int64_t ms = static_cast<int64_t>(std::llround(seconds * 1000));
    switch (save) {
        case Save::WorldRecord: return ms <= cutoffs.worldRecord;
        case Save::Top10: return ms <= cutoffs.top10 || ms <= cutoffs.worldRecord;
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
uint64_t gFetchId = 0;
// The leaderboard's top ten as it stands when the attempt starts, which is what a WR or Top 10 run has to beat.
void StartFetch() {
    ++gFetchId;
    gFetch = Fetch::None;
    gCutoffs = {};
    if (gSave != Save::WorldRecord && gSave != Save::Top10) return;
    const uint64_t handle = ghosts::ActiveLeaderboardHandle();
    if (!handle) {
        gFetch = Fetch::Failed;
        return;
    }
    gFetch = Fetch::Loading;
    const uint64_t id = gFetchId;
    steam::DownloadEntries(handle, 1, 10, [id](bool ok, std::vector<steam::Entry> entries) {
        if (id != gFetchId) return;
        if (!ok) {
            gFetch = Fetch::Failed;
            return;
        }
        std::sort(entries.begin(), entries.end(), [](const steam::Entry& a, const steam::Entry& b) { return a.rank < b.rank; });
        gCutoffs.worldRecord = entries.empty() ? kNoCutoff : entries.front().score;
        gCutoffs.top10 = entries.size() < 10 ? kNoCutoff : entries[9].score;
        gFetch = Fetch::Ready;
    });
}

bool Fail(const std::string& message) {
    if (gCapture) {
        std::lock_guard lock(gCapture->mutex);
        gCapture->error = message;
    }
    hostlog::Write("warn", gPlugin.empty() ? "recording" : gPlugin, message);
    return false;
}
std::wstring CleanName(const std::string& text) {
    std::wstring name = eng::Widen(text);
    for (wchar_t& c : name)
        if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*') c = L'_';
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    if (name.size() > 64) {
        name.resize(64);
        if (name.back() >= 0xd800 && name.back() <= 0xdbff) name.pop_back();
    }
    return name;
}
std::wstring Target(const Clip& clip, double time) {
    const std::wstring track = CleanName(clip.track);
    const std::wstring player = CleanName(steam::PersonaName(steam::OwnSteamId()));
    if (track.empty() || player.empty()) return {};
    const long long ms = std::llround(time * 1000);
    wchar_t duration[64];
    std::swprintf(duration, 64, L"%lld-%02lld-%02lld.%03lld",
                  ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
    return gAttempt.directory + L"\\Ballest_" + track + L"_" + duration + L"_" + player +
           (gAttempt.mp4 ? L".mp4" : L".mkv");
}
bool RefuseOwner() {
    hostlog::Warn("recording: no recorder is enabled for the calling plugin");
    return false;
}
bool Owns(int owner) { return owner >= 0 && owner == gOwner && gCapture; }
void End(bool pb, double time = 0) {
    if (!gActive.id) return;
    gActive.time = time;
    hostlog::Write("info", gPlugin.empty() ? "recording" : gPlugin,
                   pb ? "PB attempt kept for saving" : "attempt discarded (not kept by the save criterion)");
    if (pb) {
        gActive.target = Target(gActive, time);
        if (gActive.target.empty())
            Fail("Could not determine the map or player name; the PB recording will be retained as a temporary file");
    }
    {
        std::lock_guard lock(gCapture->mutex);
        gCapture->commands.push_back({Command::Finish, gActive, pb, CaptureClock()});
    }
    gActive = {};
    gFinishAt = -1;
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
    bool pb = false;
    if (!eng::ReadBool(ui, "NativeIsPersonalBest", &pb)) return Result::Error;
    return pb ? Result::PB : Result::NotPB;
}

enum class Verdict { Keep, Discard, Wait };
// Whether a finished PB is one the chosen save criterion keeps; Wait while the leaderboard's cutoffs are still coming.
Verdict Judge(double seconds) {
    if (gSave == Save::WorldRecord || gSave == Save::Top10) {
        if (gFetch == Fetch::Loading) return Verdict::Wait;
        if (gFetch != Fetch::Ready) {
            Fail("Could not read the leaderboard; this recording was discarded");
            return Verdict::Discard;
        }
    }
    Cutoffs cutoffs = gCutoffs;
    const auto& track = race::CurrentTrack();
    cutoffs.author = track.authorTime;
    cutoffs.gold = track.goldTime;
    cutoffs.silver = track.silverTime;
    cutoffs.bronze = track.bronzeTime;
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

bool Enable(int owner, const std::string& plugin, int width, int height, int fps, int megabits, int audioKbps,
            const std::string& directory, const std::string& format, int spillMinutes, const std::string& save,
            int maxFileMb, bool reencode, bool deleteOriginal, const std::string& codec, bool border,
            bool hardware, bool autoBitrate, bool rawOutput, const std::string& reencodeCodec,
            bool reencodeHardware) {
    if (owner < 0) return RefuseOwner();
    if (gCapture && !Owns(owner)) {
        hostlog::Write("warn", plugin, "Another plugin's recorder is already enabled");
        return false;
    }
    gPlugin = plugin;
    gEnableErrorOwner = owner;
    gEnableError.clear();
    if (width < 256 || width > 7680 || height < 144 || height > 4320 || width % 2 || height % 2 ||
        fps < 1 || fps > 240 || megabits < 1 || megabits > 150 || spillMinutes < 1 || spillMinutes > 1440 ||
        maxFileMb < 0 || maxFileMb > 100000)
        return Fail(gEnableError = "Use even dimensions of at least 256x144, 1-240 FPS, 1-150 Mbps, a 1-1440 minute memory threshold and a file size limit of 0-100000 MB");
    if (!AudioKbpsAllowed(audioKbps))
        return Fail(gEnableError = "Choose an audio bitrate of 32, 64, 96, 128, 160, 192, 256 or 320 kb/s");
    if (format != "mp4" && format != "mkv") return Fail(gEnableError = "Choose mp4 or mkv");
    if (codec != "h264" && codec != "h265" && codec != "av1") return Fail(gEnableError = "Choose h264, h265 or av1");
    const std::string recodec = reencodeCodec.empty() ? codec : reencodeCodec;
    if (recodec != "h264" && recodec != "h265" && recodec != "av1")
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
    options.directory = folder;
    options.mp4 = !rawOutput && format == "mp4";
    options.rawOutput = rawOutput;
    options.codec = codec == "h265" ? Codec::H265 : codec == "av1" ? Codec::AV1 : Codec::H264;
    options.reencodeCodec = recodec == "h265" ? Codec::H265 : recodec == "av1" ? Codec::AV1 : Codec::H264;
    options.reencodeHardware = reencodeCodec.empty() ? hardware : reencodeHardware;
    options.border = border;
    options.hardware = hardware;
    options.spillSeconds = static_cast<unsigned>(spillMinutes) * 60;
    options.maxBytes = MegabytesToBytes(static_cast<unsigned>(maxFileMb));
    options.save = save;
    options.reencode = reencode;
    options.deleteOriginal = reencode && deleteOriginal;
    if (gCapture && !gCapture->finished) {
        // The plugin changed a setting while recording is on: it applies from the next attempt, never to one under way.
        std::lock_guard lock(gCapture->mutex);
        gCapture->pending = options;
        gCapture->error.clear();
        return true;
    }
    if (gCapture) RemoveOwner(owner);
    gCapture = std::make_shared<CaptureState>();
    gCapture->options = options;
    gOwner = owner;
    gRun = race::RunId();
    gGeneration = game::Generation();
    gLoggedError.clear();
    gActive = {};
    std::thread(CaptureWorker, gCapture).detach();
    hostlog::Write("info", plugin, "Game-window video and game-only audio enabled; recording starts on the next attempt");
    return true;
}

void RemoveOwner(int owner) {
    if (!Owns(owner)) return;
    gCapture->stop = true;
    gRetiring.push_back(gCapture);
    gCapture.reset();
    gOwner = -1;
    gActive = {};
    gFinishAt = -1;
}

void Shutdown() {
    RemoveOwner(gOwner);
    Frame();
}

void Frame() {
    for (auto it = gRetiring.begin(); it != gRetiring.end();) {
        if (!(*it)->finished || (*it)->saves) { ++it; continue; }
        const auto retired = *it;
        std::lock_guard lock(retired->mutex);
        if (!retired->error.empty()) hostlog::Warn("recording: " + retired->error);
        it = gRetiring.erase(it);
    }
    if (!gCapture) return;
    {
        std::lock_guard lock(gCapture->mutex);
        if (!gCapture->error.empty() && gCapture->error != gLoggedError) {
            gLoggedError = gCapture->error;
            hostlog::Write("warn", gPlugin, gLoggedError);
        }
        if (!gCapture->ready) {
            // Only an attempt that got under way before the recorder was ready is lost; one still counting down is
            // recorded once the recorder is ready, so its run is left for the code below to notice.
            const int run = race::RunId();
            if (run >= 0 && run != gRun && race::Active()) {
                gCapture->error = "Recorder is still preparing; this attempt will not be recorded";
                gRun = run;
            }
            gGeneration = game::Generation();
            return;
        }
    }
    const int generation = game::Generation();
    if (generation != gGeneration) {
        End(false);
        gGeneration = generation;
        gRun = -1;
    }
    if (!race::OnTrack() || race::EditorTesting() || race::Practice()) {
        End(false);
        gRun = race::RunId();
        return;
    }
    if (gActive.id && race::Complete()) {
        if (gFinishAt < 0) gFinishAt = game::Seconds();
        double elapsed = 0;
        const Result result = Finished(elapsed);
        if (result == Result::PB || result == Result::NotPB) {
            const Verdict verdict = result == Result::PB ? Judge(elapsed) : Verdict::Discard;
            if (verdict != Verdict::Wait) {
                End(verdict == Verdict::Keep, elapsed);
                return;
            }
        }
        if (result == Result::Error || game::Seconds() - gFinishAt > 5) {
            Fail(result == Result::Error ? "Could not verify the game's PB result; this recording was discarded"
                                         : "The leaderboard did not answer in time; this recording was discarded");
            End(false);
        }
        return;
    }
    const int run = race::RunId();
    if (run < 0) return; // A checkpoint respawn may briefly remove the pawn; it is not a new attempt.
    if (run == gRun) return;
    End(false);
    if (!race::Active()) return;
    gRun = run;
    std::string why;
    const auto& track = race::CurrentTrack();
    if (race::RunTainted(&why) || track.key.empty() || track.name.empty()) return;
    if (!ghosts::ActiveLeaderboardReady()) {
        Fail("The official leaderboard is not ready; this attempt cannot be recorded from the start");
        return;
    }
    std::lock_guard lock(gCapture->mutex);
    // Settings are read here, under the lock the worker applies new ones with, and stay the attempt's until it ends.
    if (!gCapture->ready) {
        gCapture->error = "Recorder is still preparing; this attempt will not be recorded";
        return;
    }
    gAttempt = gCapture->options;
    if (!ParseSave(gAttempt.save, gSave)) gSave = Save::PersonalBest;
    gActive = {++gSerial, gAttempt.directory + L"\\.attempt-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
               std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(gSerial) +
               (gAttempt.mp4 ? L".mp4" : L".mkv"), track.name, 0, {}};
    StartFetch();
    gCapture->error.clear();
    gLoggedError.clear();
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
std::string LastSaved(int owner) {
    if (!Owns(owner)) return "";
    std::lock_guard lock(gCapture->mutex);
    return gCapture->saved;
}
}
