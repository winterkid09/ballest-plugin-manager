#include "history.hpp"

#include "buffered_stream.hpp"

#include "capture_check.hpp"
#include "common.hpp"
#include "../json.hpp"
#include "kept_frames.hpp"
#include "../log.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <cstdio>
#include <ctime>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace recording::history {
namespace {
constexpr size_t kMostSources = 200;            // the oldest are forgotten (the files are left alone)
constexpr ULONGLONG kAvailabilityCheckMs = 2000;

std::mutex gLock;                               // everything below but the queue's own state
std::condition_variable gSaved;                 // a source's save to disk ended
bool gLoaded = false, gClosedNormally = false;
uint64_t gLastId = 0;
std::vector<Source> gSources;                   // oldest first
std::vector<Job> gJobs;                         // oldest first
std::set<uint64_t> gLeftOver;                   // queued jobs of an earlier session, not given out yet
std::map<uint64_t, ComPtr<IStream>> gHeld;      // by source
std::map<uint64_t, HeldTry> gHeldTries;         // by job
std::set<uint64_t> gBeingSaved;                 // sources SaveHeld is writing
std::set<uint64_t> gBeingDeleted;               // sources and jobs marked as deleted, until their files are gone
std::map<std::string, KeepSizes> gKeepSizes;    // by plugin
std::map<std::string, CancelRules> gCancelRules;
std::map<std::string, RunPolicy> gRunPolicies;  // by plugin, once it has said (SetRunPolicy)
std::set<std::string> gSingleFolder;            // the plugins whose recordings go straight into the output folder
// Where a plugin's files in `folder` were last asked to be (MoveFiles). Kept in the history's file: what could not be moved
// then is once its re-encodes are done, or at the next start.
struct Layout {
    std::wstring folder;                        // "": wherever they are (from before every map had a folder)
    bool single = false;
    bool operator==(const Layout&) const = default;
};
std::map<std::string, Layout> gLayouts;         // by plugin
void PlaceAllLocked();
std::atomic<unsigned> gVersion{1};
std::atomic<bool> gChecking{false};
ULONGLONG gNextCheck = 0;

std::mutex gQueueLock;
std::condition_variable gQueueMoved;
std::map<uint64_t, uint64_t> gWaiting;          // the queued jobs that something runs or will run, and their Job::sooner
bool gBusy = false;
std::set<uint64_t> gPaused;                     // those the player paused: Job::paused
std::set<uint64_t> gHeldBack;                   // Job::held: they don't start as long as there is a paused one
bool gClosing = false;                          // StopForClosing: nothing starts
std::set<uint64_t> gToCancel, gDropped;         // jobs under way that CancelSlower stops for good, and sources to delete with their cancelled re-encode
std::set<uint64_t> gStanding, gGiveUp;          // the jobs in Turn::GiveWay, and those of them that are to give up their try

std::wstring FilePath() { return hostlog::DataDir() + L"\\recordings.json"; }
void DropIntro(uint64_t source) {
    DeleteFileW(IntroFile(source).c_str());
    DeleteFileW(FormerIntroFile(source).c_str());
}
void DropPreviews(uint64_t source) {
    DeleteFileW(PreviewFile(source).c_str());
    DeleteFileW(OldPreviewFile(source).c_str());
    std::error_code ignored;
    std::filesystem::remove_all(FramesFolder(source), ignored);
}

// --- the file ----------------------------------------------------------------------------------------------------------
const char* Name(SourceState s) {
    switch (s) {
        case SourceState::Saving: return "saving";
        case SourceState::Memory: return "memory";
        case SourceState::Disk: return "disk";
        case SourceState::Removed: return "removed";
        case SourceState::Lost: break;
    }
    return "lost";
}
const char* Name(JobState s) {
    switch (s) {
        case JobState::Queued: return "queued";
        case JobState::Running: return "running";
        case JobState::Finished: return "finished";
        case JobState::Failed: break;
    }
    return "failed";
}
constexpr const char* kAchievements[] = {"none", "pb", "bronze", "silver", "gold", "author", "top10", "wr", ""};
const char* Name(Achievement a) { return kAchievements[static_cast<size_t>(a)]; }
Achievement AchievementFrom(const std::string& name) {
    for (size_t i = 0; i < std::size(kAchievements); ++i)
        if (name == kAchievements[i]) return static_cast<Achievement>(i);
    return Achievement::Unknown;
}
std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 32) {
            char code[8];
            std::snprintf(code, sizeof code, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += code;
        } else out += c;
    }
    return out + "\"";
}
std::string List(const std::vector<std::wstring>& files) {
    std::string out = "[";
    for (const auto& file : files) out += (out.size() > 1 ? "," : "") + Quote(Utf8(file));
    return out + "]";
}
std::string Write(const Options& o) {
    const auto n = [](const char* key, uint64_t value) { return std::string(",\"") + key + "\":" + std::to_string(value); };
    return "{\"width\":" + std::to_string(o.width) + n("height", o.height) + n("fps", o.fps) + n("bitrate", o.bitrate) +
           n("audio", o.audioBitrate) + n("codec", static_cast<unsigned>(o.codec)) + n("mp4", o.mp4) +
           n("raw", o.rawOutput) + n("pyrowave", o.pyrowave) + n("maxBytes", o.maxBytes) + n("minVmaf", o.minVmaf) +
           n("deleteOriginal", o.deleteOriginal) + n("reCodec", static_cast<unsigned>(o.reencodeCodec)) +
           n("reHardware", o.reencodeHardware) + n("reWidth", o.reencodeWidth) + n("reHeight", o.reencodeHeight) +
           n("reFps", o.reencodeFps) + n("reAudio", o.reencodeAudioBitrate) +
           n("intro", o.intro) + n("fitSize", o.fitSize) + n("fitRate", o.fitRate) +
           n("audioCodec", static_cast<unsigned>(o.audioCodec)) + n("reAudioCodec", static_cast<unsigned>(o.reencodeAudioCodec)) +
           n("throttle", o.reencodeDuringRun == RunPolicy::Throttle) + "}";
}
uint64_t Number(const json::Value& v, const char* key, uint64_t fallback = 0) {
    const json::Value* n = v.Get(key);
    return n && n->type == json::Value::Number && n->number >= 0 && n->number < 9e15 ? static_cast<uint64_t>(n->number)
                                                                                     : fallback;
}
Codec CodecFrom(uint64_t n) { return n == 1 ? Codec::H265 : n == 2 ? Codec::AV1 : Codec::H264; }
AudioCodec AudioCodecFrom(uint64_t n) { return n <= 3 ? static_cast<AudioCodec>(n) : AudioCodec::Auto; }
Options ReadOptions(const json::Value* v) {
    Options o;
    if (!v) return o;
    const auto n = [&](const char* key) { return static_cast<unsigned>(std::min<uint64_t>(Number(*v, key), UINT32_MAX)); };
    o.width = n("width");
    o.height = n("height");
    o.fps = n("fps");
    o.bitrate = n("bitrate");
    o.audioBitrate = n("audio");
    o.codec = CodecFrom(n("codec"));
    o.mp4 = n("mp4") != 0;
    o.rawOutput = n("raw") != 0;
    o.pyrowave = n("pyrowave") != 0;
    o.maxBytes = Number(*v, "maxBytes");
    o.minVmaf = std::clamp(n("minVmaf"), kMinSelectableVmaf, kMaxVmaf);
    o.reencode = true;
    o.deleteOriginal = n("deleteOriginal") != 0;
    o.reencodeCodec = CodecFrom(n("reCodec"));
    o.reencodeHardware = n("reHardware") != 0;
    o.reencodeWidth = n("reWidth");
    o.reencodeHeight = n("reHeight");
    o.reencodeFps = n("reFps");
    o.reencodeAudioBitrate = n("reAudio");
    o.intro = n("intro") != 0;
    o.fitSize = n("fitSize") != 0;
    o.fitRate = n("fitRate") != 0;
    o.audioCodec = AudioCodecFrom(n("audioCodec"));
    o.reencodeAudioCodec = AudioCodecFrom(n("reAudioCodec"));
    o.reencodeDuringRun = n("throttle") ? RunPolicy::Throttle : RunPolicy::Pause;
    return o;
}
std::vector<std::wstring> ReadList(const json::Value* v) {
    std::vector<std::wstring> files;
    if (v)
        for (const auto& item : v->items) files.push_back(Wide(item.string));
    return files;
}

std::string Write(const std::vector<Try>& tries) {
    std::string text = "[";
    char number[40];
    for (const Try& t : tries) {
        std::snprintf(number, sizeof number, "%.12g", t.setting);
        text += std::string(text.size() > 1 ? "," : "") + "{\"start\":" + std::to_string(t.start) + ",\"codec\":" +
                std::to_string(static_cast<unsigned>(t.codec)) + ",\"hardware\":" + (t.hardware ? "1" : "0") + ",\"setting\":" +
                number + ",\"size\":" + std::to_string(t.size) + ",\"bytes\":" + std::to_string(t.bytes) + "}";
    }
    return text + "]";
}
std::vector<Try> ReadTries(const json::Value* v) {
    std::vector<Try> tries;
    if (v)
        for (const auto& item : v->items) {
            Try t;
            t.start = static_cast<int64_t>(Number(item, "start"));
            t.codec = CodecFrom(Number(item, "codec"));
            t.hardware = Number(item, "hardware") != 0;
            if (const json::Value* setting = item.Get("setting"); setting && setting->type == json::Value::Number) t.setting = setting->number;
            t.size = Number(item, "size");
            t.bytes = Number(item, "bytes");
            tries.push_back(t);
        }
    return tries;
}

// Written whole to a second file that then takes the first one's place, so a crash never leaves half of one.
void WriteFileLocked() {
    std::string text = "{\"version\":1,\"closedNormally\":" + std::string(gClosedNormally ? "true" : "false") +
                       ",\"lastId\":" + std::to_string(gLastId) + ",\"sources\":[";
    char number[40];
    for (const auto& s : gSources) {
        std::snprintf(number, sizeof number, "%.15f", s.time);
        text += std::string(&s == &gSources.front() ? "\n" : ",\n") + "{\"id\":" + std::to_string(s.id) + ",\"plugin\":" +
                Quote(s.plugin) + ",\"track\":" + Quote(s.track) + ",\"time\":" + number + ",\"at\":" +
                std::to_string(s.recordedAt) + ",\"path\":" + Quote(Utf8(s.path)) + ",\"state\":\"" + Name(s.state) +
                "\",\"bytes\":" + std::to_string(s.bytes) + ",\"error\":" + Quote(s.error) + ",\"achievement\":\"" +
                Name(s.achievement) + "\",\"rank\":" + std::to_string(s.rank) +
                (s.board.empty() ? "" : ",\"board\":" + Quote(s.board)) +
                (s.frames ? ",\"frames\":" + std::to_string(s.frames) + ",\"dropped\":" + std::to_string(s.dropped) : "") +
                (s.map.empty() ? "" : ",\"map\":" + Quote(s.map)) + (s.daily.empty() ? "" : ",\"daily\":" + Quote(s.daily)) +
                (s.locked ? ",\"locked\":1" : "") + (s.keep ? ",\"keep\":1" : "") + (s.clip ? ",\"clip\":1" : "") +
                (s.name.empty() ? "" : ",\"name\":" + Quote(s.name)) + (s.countdown < 0 ? "" : ",\"countdown\":" + std::to_string(s.countdown)) +
                ",\"options\":" + Write(s.options) + "}";
    }
    text += "],\"reencodes\":[";
    for (const auto& j : gJobs)
        text += std::string(&j == &gJobs.front() ? "\n" : ",\n") + "{\"id\":" + std::to_string(j.id) + ",\"source\":" +
                std::to_string(j.source) + ",\"state\":\"" + Name(j.state) + "\",\"outputs\":" + List(j.outputs) +
                ",\"bytes\":" + std::to_string(j.outputBytes) + ",\"error\":" + Quote(j.error) + ",\"parts\":" +
                std::to_string(j.parts) + ",\"partsDone\":" + List(j.partsDone) + ",\"tries\":" + Write(j.tries) +
                ",\"sooner\":" + std::to_string(j.sooner) + (j.paused ? ",\"paused\":1" : "") + (j.held ? ",\"held\":1" : "") +
                (j.asked ? ",\"asked\":1" : "") + (j.locked ? ",\"locked\":1" : "") + ",\"crashes\":" +
                std::to_string(j.crashes) + ",\"options\":" + Write(j.options) + "}";
    text += "],\"layouts\":[";
    for (const auto& [plugin, layout] : gLayouts)
        text += std::string(text.back() == '[' ? "" : ",") + "{\"plugin\":" + Quote(plugin) + ",\"folder\":" + Quote(Utf8(layout.folder)) +
                ",\"single\":" + (layout.single ? "true" : "false") + "}";
    text += "]}\n";
    const std::wstring path = FilePath(), next = path + L".new";
    const HANDLE file = CreateFileW(next.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool ok = file != INVALID_HANDLE_VALUE &&
              WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
    if (file != INVALID_HANDLE_VALUE) ok = CloseHandle(file) && ok;
    ok = ok && MoveFileExW(next.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    static bool warned = false;
    if (!ok && !warned) hostlog::Write("warn", "recorder", "Could not write the recording history (error " + std::to_string(GetLastError()) + ")");
    warned = !ok;
}
void ChangedLocked() {
    ++gVersion;
    WriteFileLocked();
}

bool ReadWhole(const std::wstring& path, std::string& text) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart < (16 << 20);
    if (ok) {
        text.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr) && read == text.size();
    }
    CloseHandle(file);
    return ok;
}

// The history of earlier sessions. What was only in memory then is lost; what was waiting or under way waits again.
unsigned ReencodeNumber(const std::wstring& file);
// Puts the re-encodes of each recording that are done in the order their files are numbered, which is the order they were done in:
// a history from before that was kept has them in the order they were asked for.
void SortDoneLocked() {
    std::map<uint64_t, std::vector<std::pair<unsigned, size_t>>> done;     // by source: number and place in gJobs
    for (size_t i = 0; i < gJobs.size(); ++i)
        if (const unsigned number = gJobs[i].state == JobState::Finished && !gJobs[i].outputs.empty() ? ReencodeNumber(gJobs[i].outputs.front()) : 0)
            done[gJobs[i].source].emplace_back(number, i);
    for (auto& [source, list] : done) {
        std::vector<size_t> places;
        for (const auto& [number, place] : list) places.push_back(place);
        std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<Job> sorted;
        for (const auto& [number, place] : list) sorted.push_back(gJobs[place]);
        for (size_t i = 0; i < places.size(); ++i) gJobs[places[i]] = std::move(sorted[i]);
    }
}

void LoadLocked() {
    if (gLoaded) return;
    gLoaded = true;
    std::string text, problem;
    if (!ReadWhole(FilePath(), text)) return;
    json::Value root;
    if (!json::Parse(text, root, problem) || root.type != json::Value::Object) {
        hostlog::Write("warn", "recorder", "The recording history could not be read (" + problem +
                                               "); it was set aside as recordings.bad.json and a new one is started");
        MoveFileExW(FilePath().c_str(), (hostlog::DataDir() + L"\\recordings.bad.json").c_str(), MOVEFILE_REPLACE_EXISTING);
        return;
    }
    const json::Value* closed = root.Get("closedNormally");
    const bool crashed = !(closed && closed->type == json::Value::Bool && closed->boolean);
    gLastId = Number(root, "lastId");
    if (const json::Value* list = root.Get("sources"))
        for (const auto& v : list->items) {
            Source s;
            s.id = Number(v, "id");
            s.plugin = v.Str("plugin");
            s.track = v.Str("track");
            s.error = v.Str("error");
            if (const json::Value* time = v.Get("time")) s.time = time->number;
            s.recordedAt = static_cast<int64_t>(Number(v, "at"));
            s.path = Wide(v.Str("path"));
            s.bytes = Number(v, "bytes");
            s.options = ReadOptions(v.Get("options"));
            s.achievement = AchievementFrom(v.Str("achievement"));
            s.rank = static_cast<int>(std::min<uint64_t>(Number(v, "rank"), 10));
            s.board = v.Str("board");
            s.countdown = static_cast<int64_t>(Number(v, "countdown", UINT64_MAX));     // (-1 without one)
            s.keep = Number(v, "keep") != 0;
            s.daily = v.Str("daily");
            s.clip = Number(v, "clip") != 0;
            s.name = v.Str("name");
            s.locked = Number(v, "locked") != 0;
            s.map = v.Str("map");
            s.frames = Number(v, "frames");
            s.dropped = Number(v, "dropped");
            const std::string state = v.Str("state");
            s.state = state == "disk" ? SourceState::Disk : state == "removed" ? SourceState::Removed : SourceState::Lost;
            if (state == "saving" || state == "memory") s.error = "The game closed before this recording was saved to disk";
            gLastId = std::max(gLastId, s.id);
            if (s.id) gSources.push_back(std::move(s));
        }
    if (const json::Value* list = root.Get("reencodes"))
        for (const auto& v : list->items) {
            Job j;
            j.id = Number(v, "id");
            j.source = Number(v, "source");
            j.outputs = ReadList(v.Get("outputs"));
            if (!j.outputs.empty()) j.there = j.outputs.front();        // until it has been looked for
            j.outputBytes = Number(v, "bytes");
            j.error = v.Str("error");
            j.parts = Number(v, "parts");
            j.partsDone = ReadList(v.Get("partsDone"));
            j.sooner = Number(v, "sooner");
            j.tries = ReadTries(v.Get("tries"));
            j.crashes = static_cast<unsigned>(Number(v, "crashes"));
            j.paused = Number(v, "paused") != 0;
            j.held = Number(v, "held") != 0;
            j.asked = Number(v, "asked") != 0;
            j.locked = Number(v, "locked") != 0;
            j.options = ReadOptions(v.Get("options"));
            const std::string state = v.Str("state");
            j.state = state == "finished" ? JobState::Finished : state == "failed" ? JobState::Failed : JobState::Queued;
            if (state == "running" && crashed) ++j.crashes;
            gLastId = std::max(gLastId, j.id);
            const auto source = std::find_if(gSources.begin(), gSources.end(), [&](const Source& s) { return s.id == j.source; });
            if (!j.id || source == gSources.end()) continue;
            if (j.state == JobState::Queued) {
                if (source->state == SourceState::Lost) {
                    j.state = JobState::Failed;
                    j.error = source->error;
                } else if (j.crashes >= kMostCrashes) {
                    j.state = JobState::Failed;
                    j.error = "The game stopped unexpectedly " + std::to_string(j.crashes) +
                              " times during this re-encode, so it is not started again by itself";
                } else gLeftOver.insert(j.id);
            }
            gJobs.push_back(std::move(j));
        }
    SortDoneLocked();
    if (const json::Value* list = root.Get("layouts")) {
        for (const auto& v : list->items) {
            const json::Value* single = v.Get("single");
            gLayouts[v.Str("plugin")] = {Wide(v.Str("folder")), single && single->type == json::Value::Bool && single->boolean};
        }
    } else {
        for (const Source& s : gSources) gLayouts[s.plugin] = {};       // written before every map had a folder, or soon after
    }
    PlaceAllLocked();
    ChangedLocked();
}

Source* SourceAt(uint64_t id) {
    for (auto& s : gSources)
        if (s.id == id) return &s;
    return nullptr;
}
Job* JobAt(uint64_t id) {
    for (auto& j : gJobs)
        if (j.id == id) return &j;
    return nullptr;
}
bool Unended(const Job& j) { return j.state == JobState::Queued || j.state == JobState::Running; }

void ForgetOldestLocked() {
    for (auto it = gSources.begin(); gSources.size() > kMostSources && it != gSources.end();) {
        const uint64_t id = it->id;
        const bool busy = it->state == SourceState::Saving || it->state == SourceState::Memory || it->locked ||
                          std::any_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == id && (Unended(j) || j.locked); });
        if (busy) {
            ++it;
            continue;
        }
        DropPreviews(id);
        gJobs.erase(std::remove_if(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == id; }), gJobs.end());
        DropIntro(id);
        it = gSources.erase(it);
    }
}

uint64_t FileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

// Looks for the files of the sources and re-encodes (never on the game's thread: a sleeping disk takes seconds to answer).
void CheckAvailability() {
    std::map<uint64_t, std::wstring> looked;        // (a file can be moved meanwhile)
    std::vector<std::pair<uint64_t, std::vector<std::wstring>>> outputs;
    {
        std::lock_guard lock(gLock);
        for (const auto& s : gSources)
            if (s.state == SourceState::Disk || s.state == SourceState::Removed) looked.emplace(s.id, s.path);
        for (const auto& j : gJobs)
            if (!j.outputs.empty()) outputs.emplace_back(j.id, j.outputs);
    }
    std::vector<uint64_t> gone, there;
    for (const auto& [id, path] : looked) (FileExists(path) ? there : gone).push_back(id);
    std::vector<std::wstring> firsts;
    for (const auto& [id, made] : outputs) {
        const auto first = std::find_if(made.begin(), made.end(), FileExists);
        firsts.push_back(first == made.end() ? std::wstring() : *first);
    }
    std::lock_guard lock(gLock);
    bool changed = false;
    const auto set = [&](const std::vector<uint64_t>& ids, SourceState from, SourceState to) {
        for (const uint64_t id : ids)
            if (Source* s = SourceAt(id); s && s->state == from && s->path == looked.at(id) && !gBeingDeleted.count(id)) {
                s->state = to;
                changed = true;
            }
    };
    set(gone, SourceState::Disk, SourceState::Removed);
    set(there, SourceState::Removed, SourceState::Disk);
    if (changed) ChangedLocked();
    for (size_t i = 0; i < outputs.size(); ++i)
        if (Job* j = JobAt(outputs[i].first); j && j->outputs == outputs[i].second && j->there != firsts[i] && !gBeingDeleted.count(j->id)) {
            j->there = firsts[i];
            ++gVersion;
        }
}

}

std::wstring CleanName(const std::string& text) {
    std::wstring name = Wide(text);
    for (wchar_t& c : name)
        if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*') c = L'_';
    if (name.size() > 64) {
        name.resize(64);
        if (name.back() >= 0xd800 && name.back() <= 0xdbff) name.pop_back();
    }
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    return name;
}
std::wstring FolderName(const std::string& track) {
    std::wstring name = CleanName(track);
    while (!name.empty() && name.front() == L' ') name.erase(name.begin());
    // Names Windows keeps for devices, also with an extension ("con.1").
    const std::wstring first = name.substr(0, name.find(L'.'));
    const auto is = [&](const wchar_t* device) { return _wcsicmp(first.c_str(), device) == 0; };
    const bool numbered = first.size() == 4 && first[3] >= L'0' && first[3] <= L'9' &&
                          (_wcsnicmp(first.c_str(), L"com", 3) == 0 || _wcsnicmp(first.c_str(), L"lpt", 3) == 0);
    if (is(L"con") || is(L"prn") || is(L"aux") || is(L"nul") || numbered) name = L"_" + name;
    return name;
}
namespace {
// What File Explorer itself writes into a folder optimized for "General items", shown as Details. In a folder of videos
// it would choose large icons.
constexpr char kDetailsView[] = "[ViewState]\r\nMode=4\r\nVid={137E7700-3573-11CF-AE69-08002B2E1262}\r\nFolderType=Generic\r\n";
std::wstring ViewFile(const std::wstring& folder) { return folder + L"\\desktop.ini"; }
void ShowDetailsIn(const std::wstring& folder) {
    const HANDLE file = CreateFileW(ViewFile(folder).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, kDetailsView, sizeof kDetailsView - 1, &written, nullptr);
    CloseHandle(file);
    SetFileAttributesW(folder.c_str(), FILE_ATTRIBUTE_READONLY);     // (on a folder: that Explorer is to read its desktop.ini)
}
bool IsOurView(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char text[sizeof kDetailsView] = {};
    DWORD read = 0;
    const bool ours = ReadFile(file, text, sizeof text, &read, nullptr) && std::string_view(text, read) == kDetailsView;
    CloseHandle(file);
    return ours;
}
// Removes a map's folder when nothing is in it but the view it was made with.
void RemoveIfEmpty(const std::wstring& folder) {
    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return;
    bool view = false, other = false;
    do {
        const std::wstring name = found.cFileName;
        if (name == L"." || name == L"..") continue;
        (_wcsicmp(name.c_str(), L"desktop.ini") == 0 ? view : other) = true;
    } while (FindNextFileW(find, &found));
    FindClose(find);
    if (other || (view && !IsOurView(ViewFile(folder)))) return;
    if (view) {
        SetFileAttributesW(ViewFile(folder).c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(ViewFile(folder).c_str());
        SetFileAttributesW(folder.c_str(), FILE_ATTRIBUTE_NORMAL);   // (a read-only folder can't be removed)
    }
    RemoveDirectoryW(folder.c_str());
}
}
void MakeFolderOf(const std::wstring& file) {
    const size_t slash = file.find_last_of(L'\\');
    if (slash == std::wstring::npos) return;
    const std::wstring folder = file.substr(0, slash);
    if (CreateDirectoryW(folder.c_str(), nullptr)) ShowDetailsIn(folder);
}

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(std::max(size, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}
std::wstring Wide(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(size, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}
std::wstring MoveUnique(const std::wstring& from, const std::wstring& stem, const std::wstring& ext) {
    for (unsigned suffix = 0; suffix < 10000; ++suffix) {
        const std::wstring candidate = stem + (suffix ? L" (" + std::to_wstring(suffix) + L")" : L"") + ext;
        if (MoveFileW(from.c_str(), candidate.c_str())) return candidate;
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS && code != ERROR_FILE_EXISTS) break;
    }
    return {};
}

namespace {
constexpr wchar_t kSourceMark[] = L"_Src00_", kReencodeMark[] = L"_Enc";
bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }
// The names of the files, or of the folders, that match `pattern`, a path with wildcards.
std::vector<std::wstring> FilesLike(const std::wstring& pattern, bool folders = false) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW(pattern.c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return names;
    do {
        const std::wstring name = found.cFileName;
        if (((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == folders && name != L"." && name != L"..") names.push_back(name);
    } while (FindNextFileW(find, &found));
    FindClose(find);
    return names;
}
// The number in `<...>_Enc<number>_<...>`; 0 when there is none.
unsigned ReencodeNumber(const std::wstring& file) {
    const size_t mark = file.rfind(kReencodeMark);
    if (mark == std::wstring::npos) return 0;
    const wchar_t* digits = file.c_str() + mark + std::size(kReencodeMark) - 1;
    if (*digits < L'0' || *digits > L'9') return 0;
    wchar_t* end = nullptr;
    const unsigned long number = std::wcstoul(digits, &end, 10);
    return *end == L'_' && number < 1000000 ? static_cast<unsigned>(number) : 0;
}
}
std::wstring EncoderTag(Codec codec, bool hardware) {
    return std::wstring(hardware ? L"HW_" : L"SW_") + (codec == Codec::AV1 ? L"AV1" : codec == Codec::H265 ? L"H265" : L"H264");
}
std::wstring SourceTag(const Options& options) {
    return options.pyrowave ? L"SW_PYW" : options.rawOutput ? L"SW_RAW" : EncoderTag(options.codec, options.hardware);
}
std::wstring RunName(const std::wstring& recording) {
    const size_t slash = recording.find_last_of(L'\\'), dot = recording.find_last_of(L'.');
    const size_t name = slash == std::wstring::npos ? 0 : slash + 1;
    const std::wstring stem = recording.substr(0, dot == std::wstring::npos || dot < name ? recording.size() : dot);
    const size_t mark = stem.rfind(kSourceMark);
    return mark == std::wstring::npos || mark < name ? stem : stem.substr(0, mark);
}
std::wstring SourceName(const std::wstring& run, const Options& options) { return run + kSourceMark + SourceTag(options); }
namespace {
std::wstring FolderIn(const std::wstring& file) {
    const size_t slash = file.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring() : file.substr(0, slash);
}
std::wstring NameIn(const std::wstring& file) { return file.substr(file.find_last_of(L'\\') + 1); }
bool StartsWith(const std::wstring& text, const std::wstring& start) { return text.compare(0, start.size(), start) == 0; }
// What follows a run's name in its files' names. (" (re-enc" is how re-encodes were named before they had numbers.)
constexpr const wchar_t* kAfterRun[] = {L".", L"_Src", L"_Enc", L" (re-enc"};
bool IsOfRun(const std::wstring& name, const std::wstring& run) {
    return StartsWith(name, run) && std::any_of(std::begin(kAfterRun), std::end(kAfterRun), [&](const wchar_t* rest) { return StartsWith(name.substr(run.size()), rest); });
}

// Whether a run other than `mine` is called `name` (a path without what follows the player): in the history also when its
// files are gone, or its recording is only in memory; on disk also when the history has forgotten it.
bool RunTakenLocked(const std::wstring& name, const Source* mine = nullptr) {
    std::vector<std::wstring> own;
    for (const Source& s : gSources) {
        if (&s == mine) own.push_back(s.path);
        else if (SamePath(RunName(s.path), name)) return true;
    }
    if (mine)
        for (const Job& j : gJobs)
            if (j.source == mine->id) own.insert(own.end(), j.outputs.begin(), j.outputs.end());
    for (const wchar_t* rest : kAfterRun)
        for (const std::wstring& file : FilesLike(name + rest + L"*"))
            if (std::none_of(own.begin(), own.end(), [&](const std::wstring& path) { return SamePath(path, FolderIn(name) + L"\\" + file); }))
                return true;
    return false;
}

// The folder `file`, of a run on `track`, belongs in: another than its own only when it is in the layout's folder, or
// in its map's folder there.
std::wstring PlaceOf(const std::wstring& file, const std::string& track, const Layout& layout) {
    const std::wstring now = FolderIn(file), above = FolderIn(now), map = FolderName(track);
    if (map.empty() || now.empty()) return now;
    const auto in = [&](const std::wstring& folder) { return layout.folder.empty() || SamePath(folder, layout.folder); };
    const bool own = !above.empty() && _wcsicmp(NameIn(now).c_str(), map.c_str()) == 0 && in(above) &&
                     (layout.folder.empty() || !SamePath(now, layout.folder));
    if (layout.single) return own ? above : now;
    return own || !in(now) ? now : now + L"\\" + map;
}
bool Misplaced(const std::wstring& file, const std::string& track, const Layout& layout) {
    return !SamePath(PlaceOf(file, track, layout), FolderIn(file));
}

struct Moves {
    unsigned moved = 0, left = 0;       // files; `left`: in use, or not to be moved yet
};
// Moves the files of a source and of its re-encodes to where `layout` has them, all under one name. Not while a re-encode
// of it is queued or running: its tries and parts go by the source's place. A file that isn't there (its drive may be
// away) or can't be moved keeps its place.
void PlaceLocked(Source& s, const Layout& layout, Moves& moves) {
    std::vector<std::wstring*> files;
    bool busy = s.state == SourceState::Saving || s.state == SourceState::Memory || gBeingSaved.count(s.id) || gBeingDeleted.count(s.id);
    const auto look = [&](std::wstring& file) {
        if (Misplaced(file, s.track, layout) && FileExists(file)) files.push_back(&file);
    };
    if (s.state == SourceState::Disk) look(s.path);
    for (Job& j : gJobs) {
        if (j.source != s.id) continue;
        busy = busy || Unended(j) || gBeingDeleted.count(j.id);
        for (std::wstring& file : j.outputs) look(file);
    }
    if (files.empty()) return;
    if (busy) {
        moves.left += static_cast<unsigned>(files.size());
        return;
    }
    // Another run may have its name there: the same time twice, in both places.
    const std::wstring run = NameIn(RunName(s.path)), folder = PlaceOf(*files.front(), s.track, layout);
    std::wstring name = run;
    for (unsigned number = 2; number < 10000 && RunTakenLocked(folder + L"\\" + name, &s); ++number) name = run + L" (" + std::to_wstring(number) + L")";
    for (std::wstring* file : files) {
        const std::wstring was = *file, old = NameIn(was);
        const std::wstring to = PlaceOf(was, s.track, layout) + L"\\" + (StartsWith(old, run) ? name + old.substr(run.size()) : old);
        const size_t dot = to.find_last_of(L'.');
        MakeFolderOf(to);
        const std::wstring now = MoveUnique(was, to.substr(0, dot), to.substr(dot));
        if (now.empty()) {
            ++moves.left;
            continue;
        }
        ++moves.moved;
        *file = now;
        for (Job& j : gJobs)
            if (j.source == s.id && j.there == was) j.there = now;
        if (layout.single) RemoveIfEmpty(FolderIn(was));
    }
}
void PlaceAllLocked() {
    Moves moves;
    for (Source& s : gSources)
        if (const auto layout = gLayouts.find(s.plugin); layout != gLayouts.end()) PlaceLocked(s, layout->second, moves);
    if (moves.moved) hostlog::Write("info", "recorder", "Moved " + std::to_string(moves.moved) + " file(s) of earlier recordings to their folders");
}

// The map in the name `Ballest_<map>_<h>-<mm>-<ss.mmm>_<player>...`, with three digits or more after the point; "" for a file that isn't named so.
std::wstring MapIn(const std::wstring& name) {
    const std::wstring start = L"Ballest_", time = L"-00-00.000";
    if (!StartsWith(name, start)) return {};
    const auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    for (size_t mark = name.find(L'_', start.size()); mark != std::wstring::npos; mark = name.find(L'_', mark + 1)) {
        size_t at = mark + 1;
        while (at < name.size() && digit(name[at])) ++at;
        if (at == mark + 1 || name.size() - at < time.size()) continue;
        bool matches = true;
        for (size_t i = 0; i < time.size(); ++i) matches = matches && (time[i] == L'0' ? digit(name[at + i]) : name[at + i] == time[i]);
        size_t end = at + time.size();
        while (matches && end < name.size() && digit(name[end])) ++end;
        if (matches && end < name.size() && name[end] == L'_') return name.substr(start.size(), mark - start.size());
    }
    return {};
}
// The same for videos in the layout's folder that the history has forgotten. Those of a run it knows are PlaceLocked's.
void PlaceForgotten(const Layout& layout, Moves& moves) {
    std::vector<std::wstring> known;
    {
        std::lock_guard lock(gLock);
        for (const Source& s : gSources) known.push_back(NameIn(RunName(s.path)));
    }
    const auto place = [&](const std::wstring& folder, const std::wstring& wanted) {
        for (const std::wstring& name : FilesLike(folder + L"\\Ballest_*")) {
            const size_t dot = name.find_last_of(L'.');
            const std::wstring ext = dot == std::wstring::npos ? std::wstring() : name.substr(dot), stem = name.substr(0, dot);
            const std::wstring map = FolderName(Utf8(MapIn(name)));
            if ((ext != L".mkv" && ext != L".mp4") || map.empty() || (!wanted.empty() && _wcsicmp(map.c_str(), wanted.c_str()) != 0)) continue;
            if (stem.rfind(L".fit") != std::wstring::npos) continue;        // a re-encode's unfinished work
            if (std::any_of(known.begin(), known.end(), [&](const std::wstring& run) { return IsOfRun(name, run); })) continue;
            const std::wstring to = (layout.single ? layout.folder : folder + L"\\" + map) + L"\\" + stem;
            MakeFolderOf(to);
            if (MoveUnique(folder + L"\\" + name, to, ext).empty()) ++moves.left;
            else ++moves.moved;
        }
    };
    if (!layout.single) {
        place(layout.folder, L"");
        return;
    }
    for (const std::wstring& map : FilesLike(layout.folder + L"\\*", true)) {
        const unsigned before = moves.moved;
        place(layout.folder + L"\\" + map, map);
        if (moves.moved != before) RemoveIfEmpty(layout.folder + L"\\" + map);
    }
}
}
std::wstring FreeRunName(const std::wstring& run) {
    std::lock_guard lock(gLock);
    LoadLocked();
    std::wstring name = run;
    for (unsigned number = 2; number < 10000 && RunTakenLocked(name); ++number) name = run + L" (" + std::to_wstring(number) + L")";
    return name;
}
unsigned NextReencode(const std::wstring& recording) {
    const std::wstring run = RunName(recording);
    unsigned highest = 0;
    {
        std::lock_guard lock(gLock);
        LoadLocked();
        for (const Job& j : gJobs) {
            const Source* s = j.outputs.empty() ? nullptr : SourceAt(j.source);
            if (!s || !SamePath(RunName(s->path), run)) continue;
            // One from before the numbers counts as the next.
            const unsigned number = ReencodeNumber(j.outputs.front());
            highest = number ? std::max(highest, number) : highest + 1;
        }
    }
    for (const auto& file : FilesLike(run + kReencodeMark + L"*")) highest = std::max(highest, ReencodeNumber(file));
    return highest + 1;
}
void WriteStream(IStream* memory, const std::wstring& path, bool temporary) {
    ComPtr<IStream> input;
    Check(memory->Clone(&input), "clone the memory recording");
    Check(input->Seek({}, STREAM_SEEK_SET, nullptr), "rewind the memory recording");
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(file != INVALID_HANDLE_VALUE, temporary ? "could not create the file" : "could not create the original recording");
    try {
        std::vector<uint8_t> bytes(1 << 20);
        for (;;) {
            ULONG read = 0;
            Check(input->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read), "read the memory recording");
            if (!read) break;
            DWORD written = 0;
            Require(WriteFile(file, bytes.data(), read, &written, nullptr) && written == read, "write the recording");
            gBytesToDisk += written;
        }
        Require(FlushFileBuffers(file) != FALSE, "flush the recording");
    } catch (const Failure& failure) {
        CloseHandle(file);
        if (temporary && DeleteFileW(path.c_str())) throw;
        throw Failure{failure.message + "; partial file retained at " + Utf8(path)};
    } catch (...) {
        CloseHandle(file);
        if (temporary) DeleteFileW(path.c_str());
        throw;
    }
    Require(CloseHandle(file) != FALSE, "close the recording");
}

// --- records -----------------------------------------------------------------------------------------------------------
std::wstring IntroFile(uint64_t source) { return hostlog::DataDir() + L"\\intros\\" + std::to_wstring(source) + L".png"; }
std::wstring FormerIntroFile(uint64_t source) { return hostlog::DataDir() + L"\\intros\\" + std::to_wstring(source) + L"-former.png"; }

uint64_t AddSource(const std::string& plugin, const Clip& clip, const Options& options) {
    std::lock_guard lock(gLock);
    LoadLocked();
    Source s;
    s.id = ++gLastId;
    DropIntro(s.id);            // (one left from a history that was started anew)
    s.plugin = plugin;
    s.track = clip.track;
    s.map = clip.map;
    DropPreviews(s.id);         // (ones left from a history that was started anew)
    s.time = clip.time;
    s.recordedAt = static_cast<int64_t>(std::time(nullptr));
    s.path = clip.target.empty() ? clip.path : clip.target;
    s.options = options;
    s.achievement = clip.achievement;
    s.rank = clip.rank;
    s.board = clip.board;
    s.daily = clip.daily;
    s.frames = clip.frames;
    s.dropped = clip.dropped;
    s.countdown = clip.countdown;
    s.keep = s.clip = clip.clip;
    gSources.push_back(std::move(s));
    ForgetOldestLocked();
    ChangedLocked();
    return gLastId;
}
void SourceOnDisk(uint64_t source, const std::wstring& path, uint64_t bytes) {
    std::lock_guard lock(gLock);
    Source* s = SourceAt(source);
    if (!s) return;
    s->state = SourceState::Disk;
    s->path = path;
    s->bytes = bytes;
    s->error.clear();
    ChangedLocked();
}
void SourceLost(uint64_t source, const std::string& error) {
    std::lock_guard lock(gLock);
    Source* s = SourceAt(source);
    if (!s) return;
    s->state = SourceState::Lost;
    s->error = error;
    DropIntro(source);
    ChangedLocked();
}
void SourceRemoved(uint64_t source) {
    std::lock_guard lock(gLock);
    Source* s = SourceAt(source);
    if (!s) return;
    s->state = SourceState::Removed;
    DropIntro(source);
    ChangedLocked();
}
uint64_t AddJob(uint64_t source, const Options& options, bool asked) {
    uint64_t id = 0;
    {
        std::lock_guard lock(gLock);
        LoadLocked();
        Job j;
        j.id = id = ++gLastId;
        j.source = source;
        j.options = options;
        j.asked = asked;
        // The options are as old as the recording (or, for a retry, the failed re-encode): what was said since counts.
        if (const Source* s = SourceAt(source))
            if (const auto said = gRunPolicies.find(s->plugin); said != gRunPolicies.end())
                j.options.reencodeDuringRun = said->second;
        gJobs.push_back(std::move(j));
        ChangedLocked();
    }
    std::lock_guard lock(gQueueLock);
    gWaiting.emplace(id, 0);    // its place is taken now, before the thread that runs it starts
    return id;
}
bool JobStarted(uint64_t job) {
    std::lock_guard lock(gLock);
    Job* j = JobAt(job);
    if (!j) return false;
    j->state = JobState::Running;
    ChangedLocked();
    return true;
}
void JobStopped(uint64_t job) {
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->state = JobState::Queued;
        j->reached = -1;
        ChangedLocked();
    }
}
void JobParts(uint64_t job, uint64_t parts) {
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->parts = parts;
        ChangedLocked();
    }
}
void JobFitted(uint64_t job, unsigned width, unsigned height, unsigned fps) {
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->options.reencodeWidth = width;
        j->options.reencodeHeight = height;
        j->options.reencodeFps = fps;
        j->options.fitSize = j->options.fitRate = false;
        ChangedLocked();
    }
}
void JobPartDone(uint64_t job, const std::wstring& file) {
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->partsDone.push_back(file);
        j->tries.clear();
        gHeldTries.erase(job);
        ChangedLocked();
    }
}
void JobTries(uint64_t job, const std::vector<Try>& tries) {
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->tries = tries;
        const auto held = gHeldTries.find(job);
        if (held != gHeldTries.end() && held->second.index >= tries.size()) gHeldTries.erase(held);
        ChangedLocked();
    }
}
void HoldTry(uint64_t job, HeldTry held) {
    std::lock_guard lock(gLock);
    const Job* j = JobAt(job);
    if (j && held.index < j->tries.size()) gHeldTries[job] = std::move(held);
}
bool FindHeldTry(uint64_t job, HeldTry& out) {
    std::lock_guard lock(gLock);
    const auto held = gHeldTries.find(job);
    if (held == gHeldTries.end()) return false;
    out = held->second;
    return true;
}
void SaveHeldTries(uint64_t job) {
    std::map<uint64_t, HeldTry> tries;
    {
        std::lock_guard lock(gLock);
        for (const auto& [id, held] : gHeldTries)
            if (!job || id == job) tries.emplace(id, held);
    }
    for (const auto& [id, held] : tries) {
        try {
            const uint64_t bytes = held.write(held.file.Get());
            std::lock_guard lock(gLock);
            Job* j = JobAt(id);
            const auto now = gHeldTries.find(id);
            if (!j || now == gHeldTries.end() || now->second.file != held.file || held.index >= j->tries.size()) continue;
            j->tries[held.index].bytes = bytes;
            ChangedLocked();
        } catch (const Failure& failure) {
            hostlog::Write("warn", "recorder", "A re-encode's tries could not be kept: " + failure.message);
        }
    }
}
void JobEnded(uint64_t job, bool ok, const std::vector<std::wstring>& outputs, const std::string& error) {
    uint64_t bytes = 0;
    for (const auto& file : outputs) bytes += FileSize(file);
    std::lock_guard lock(gLock);
    if (Job* j = JobAt(job)) {
        j->state = ok ? JobState::Finished : JobState::Failed;
        j->paused = j->held = false;        // (it was too late for that)
        j->reached = -1;
        j->outputs = outputs;
        j->there = outputs.empty() ? std::wstring() : outputs.front();
        j->outputBytes = bytes;
        j->error = error;
        j->partsDone.clear();
        j->tries.clear();
        gHeldTries.erase(job);
        // Asked to move while this one still needed the source.
        if (Source* s = SourceAt(j->source))
            if (const auto layout = gLayouts.find(s->plugin); layout != gLayouts.end()) {
                Moves moves;
                PlaceLocked(*s, layout->second, moves);
            }
        // Behind the others of its recording that ended, which may have been asked for after it.
        auto to = gJobs.begin() + (j - gJobs.data());
        const uint64_t source = j->source;
        for (auto it = to + 1; it != gJobs.end(); ++it)
            if (it->source == source && !Unended(*it)) {
                std::rotate(to, to + 1, it + 1);
                to = it;
            }
        ChangedLocked();
    }
}
void Drop(uint64_t job, const std::string& error) {
    SkipQueue(job);
    JobEnded(job, false, {}, error);
}
bool Find(uint64_t source, Source& out) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Source* s = SourceAt(source);
    if (s) out = *s;
    return s != nullptr;
}
bool FindJob(uint64_t job, Job& out) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Job* j = JobAt(job);
    if (j) out = *j;
    return j != nullptr;
}
std::vector<Source> Sources(const std::string& plugin) {
    std::lock_guard lock(gLock);
    LoadLocked();
    std::vector<Source> list;
    for (auto it = gSources.rbegin(); it != gSources.rend(); ++it)
        if (it->plugin == plugin) list.push_back(*it);
    return list;
}
namespace {
bool ShownLocked(const Source& s) {
    return (s.state != SourceState::Removed && s.state != SourceState::Lost) ||
           std::any_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == s.id && (Unended(j) || !j.there.empty()); });
}
}
std::vector<uint64_t> WithFiles(const std::string& plugin) {
    std::lock_guard lock(gLock);
    LoadLocked();
    std::vector<uint64_t> list;
    for (auto it = gSources.rbegin(); it != gSources.rend(); ++it) {
        if (it->plugin != plugin) continue;
        if (ShownLocked(*it)) list.push_back(it->id);
    }
    return list;
}
std::vector<Job> Jobs(uint64_t source) {
    std::lock_guard lock(gLock);
    LoadLocked();
    std::vector<Job> list;
    for (const auto& j : gJobs)
        if (j.source == source) list.push_back(j);
    std::stable_sort(list.begin(), list.end(), [](const Job& a, const Job& b) {
        const auto place = [](const Job& j) { return j.state == JobState::Running ? 1 : j.state == JobState::Queued ? 2 : 0; };
        if (place(a) != place(b)) return place(a) < place(b);
        return place(a) == 2 && a.sooner != b.sooner ? a.sooner > b.sooner : place(a) == 2 && a.id < b.id;
    });
    return list;
}
void Changed() { ++gVersion; }
std::wstring FramesFolder(uint64_t source) { return hostlog::DataDir() + L"\\previews\\" + std::to_wstring(source); }
std::wstring PreviewFile(uint64_t source) { return FramesFolder(source) + L"-title.png"; }
std::wstring OldPreviewFile(uint64_t source) { return FramesFolder(source) + L".png"; }
unsigned Version() {
    bool check = false;
    {
        std::lock_guard lock(gLock);
        LoadLocked();
        const ULONGLONG now = GetTickCount64();
        if (now >= gNextCheck && !gSources.empty()) {
            gNextCheck = now + kAvailabilityCheckMs;
            check = true;
        }
    }
    if (check && !gChecking.exchange(true)) {
        try {
            std::thread([] {
                CheckAvailability();
                gChecking = false;
            }).detach();
        } catch (const std::system_error&) {
            gChecking = false;
        }
    }
    return gVersion;
}

// --- maps ------------------------------------------------------------------------------------------------------------------
std::string MapId(const std::string& key) {
    constexpr size_t kPrefix = 7;       // "custom:"
    if (key.rfind("custom:", 0) != 0) return key;
    const size_t end = key.find(':', kPrefix);
    const bool workshop = end != std::string::npos && end > kPrefix && key.find_first_not_of("0123456789", kPrefix) == end;
    return workshop ? key.substr(0, end) : key;
}
uint64_t WorkshopId(const std::string& key) {
    constexpr size_t kPrefix = 7;       // "custom:"
    return key.rfind("custom:", 0) == 0 ? std::strtoull(key.c_str() + kPrefix, nullptr, 10) : 0;
}
namespace {
// Whether a run has a time that was a personal best, so that it can be its map's best.
bool Counts(const Source& s) { return s.time > 0 && s.achievement != Achievement::None; }
bool Faster(const Source& a, const Source& b) {
    if (Counts(a) != Counts(b)) return Counts(a);
    return Counts(a) && a.time != b.time ? a.time < b.time : a.id > b.id;
}
// Which map every run of `plugin` is on: MapId, or for a run without a map that of the only one known by its name, else the name.
// A Daily challenge counts as a map of its own: its bests and leaderboard are not the map's.
std::map<uint64_t, std::string> MapsLocked(const std::string& plugin) {
    std::map<std::string, std::set<std::string>> named;
    for (const Source& s : gSources)
        if (s.plugin == plugin && !s.map.empty()) named[s.track].insert(MapId(s.map));
    std::map<uint64_t, std::string> maps;
    for (const Source& s : gSources) {
        if (s.plugin != plugin) continue;
        const auto known = named.find(s.track);
        maps[s.id] = !s.map.empty() ? MapId(s.map) : known != named.end() && known->second.size() == 1 ? *known->second.begin() : "name:" + s.track;
        if (!s.daily.empty()) maps[s.id] += "|daily:" + s.daily;
    }
    return maps;
}
std::wstring Lower(const std::string& text) {
    std::wstring wide = Wide(text);
    CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
    return wide;
}
}
std::vector<uint64_t> Maps(const std::string& plugin, const std::string& search) {
    const std::wstring wanted = Lower(search);
    std::lock_guard lock(gLock);
    LoadLocked();
    const auto maps = MapsLocked(plugin);
    std::map<std::string, size_t> at;
    std::vector<const Source*> best;
    for (auto it = gSources.rbegin(); it != gSources.rend(); ++it) {
        if (it->plugin != plugin || !ShownLocked(*it) || Lower(it->track).find(wanted) == std::wstring::npos) continue;
        const auto [entry, first] = at.emplace(maps.at(it->id), best.size());
        if (first) best.push_back(&*it);
        else if (Faster(*it, *best[entry->second])) best[entry->second] = &*it;
    }
    std::vector<uint64_t> list;
    for (const Source* s : best) list.push_back(s->id);
    return list;
}
std::vector<uint64_t> RunsOfMap(uint64_t source) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Source* one = SourceAt(source);
    if (!one) return {};
    const auto maps = MapsLocked(one->plugin);
    std::vector<const Source*> runs;
    for (auto it = gSources.rbegin(); it != gSources.rend(); ++it)
        if (it->plugin == one->plugin && maps.at(it->id) == maps.at(source) && ShownLocked(*it)) runs.push_back(&*it);
    const auto best = std::min_element(runs.begin(), runs.end(), [](const Source* a, const Source* b) { return Faster(*a, *b); });
    if (best != runs.end()) std::rotate(runs.begin(), best, best + 1);
    std::vector<uint64_t> list;
    for (const Source* s : runs) list.push_back(s->id);
    return list;
}
namespace {
// The first of the runs on the map of `source`, newest first, for which `of` gives anything.
template <typename Of>
std::string OnMap(uint64_t source, Of of) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Source* one = SourceAt(source);
    if (!one) return {};
    if (const std::string own = of(*one); !own.empty()) return own;
    const auto maps = MapsLocked(one->plugin);
    for (auto it = gSources.rbegin(); it != gSources.rend(); ++it)
        if (it->plugin == one->plugin && maps.at(it->id) == maps.at(source))
            if (const std::string found = of(*it); !found.empty()) return found;
    return {};
}
}
std::string MapKey(uint64_t source) { return OnMap(source, [](const Source& s) { return s.map; }); }
std::string MapBoard(uint64_t source) { return OnMap(source, [](const Source& s) { return s.board; }); }
std::vector<Unknown> UnknownMaps(const std::string& plugin) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const auto maps = MapsLocked(plugin);
    std::map<std::string, Unknown> found;
    for (const Source& s : gSources) {
        if (s.plugin != plugin || !s.daily.empty() || maps.at(s.id).rfind("name:", 0) != 0 || !ShownLocked(s) || !Counts(s)) continue;
        Unknown& u = found[s.track];
        if (!u.source || s.time < u.best) u = {s.track, s.time, s.id};
    }
    std::vector<Unknown> list;
    for (auto& [track, u] : found) list.push_back(std::move(u));
    return list;
}
void SetMap(uint64_t source, const std::string& key) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Source* one = SourceAt(source);
    if (!one || key.empty()) return;
    const std::string plugin = one->plugin, track = one->track;
    bool changed = false;
    for (Source& s : gSources)
        if (s.plugin == plugin && s.track == track && s.map.empty()) {
            s.map = key;
            changed = true;
        }
    if (changed) ChangedLocked();
}
void NoteMap(const std::string& key, const std::string& track, double best, const std::string& board) {
    if (key.empty() || track.empty()) return;
    std::lock_guard lock(gLock);
    LoadLocked();
    // (written with three decimals by earlier versions, which can be a little less than the time was)
    constexpr double kRounding = 0.001;
    const bool other = std::any_of(gSources.begin(), gSources.end(), [&](const Source& s) {
        return s.map.empty() && s.track == track && Counts(s) && (best <= 0 || s.time < best - kRounding);
    });
    bool changed = false;
    for (Source& s : gSources) {
        if (s.map.empty() && s.track == track && !other) {
            s.map = key;
            changed = true;
        }
        if (!board.empty() && s.board.empty() && s.daily.empty() && !s.map.empty() && MapId(s.map) == MapId(key)) {
            s.board = board;
            changed = true;
        }
    }
    if (changed) ChangedLocked();
}

// --- where the files are ---------------------------------------------------------------------------------------------------
void SetSingleFolder(const std::string& plugin, bool single) {
    std::lock_guard lock(gLock);
    LoadLocked();
    if (single) gSingleFolder.insert(plugin);
    else gSingleFolder.erase(plugin);
    const auto layout = gLayouts.find(plugin);
    if (layout == gLayouts.end() || layout->second.single == single) return;
    gLayouts.erase(layout);
    ChangedLocked();
}
std::wstring FolderFor(const std::string& plugin, const std::wstring& folder, const std::string& track) {
    std::lock_guard lock(gLock);
    return gSingleFolder.count(plugin) ? folder : folder + L"\\" + FolderName(track);
}
unsigned FilesToMove(const std::string& plugin, const std::wstring& folder, bool single) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Layout layout{folder, single};
    unsigned files = 0;
    for (const Source& s : gSources) {
        if (s.plugin != plugin) continue;
        if (s.state == SourceState::Disk && Misplaced(s.path, s.track, layout)) ++files;
        for (const Job& j : gJobs)
            if (j.source == s.id && !j.there.empty())
                for (const std::wstring& file : j.outputs) files += Misplaced(file, s.track, layout);
    }
    return files;
}
void MoveFiles(const std::string& plugin, const std::wstring& folder, bool single) {
    static std::mutex one;                  // a second one waits, and the first stops for it
    const Layout layout{folder, single};
    {
        std::lock_guard lock(gLock);
        LoadLocked();
        gLayouts[plugin] = layout;
        ChangedLocked();
    }
    std::lock_guard turn(one);
    Moves all;
    // A file can be in use for a moment, by the history's pictures or an antivirus program.
    for (int round = 0; round < 4; ++round) {
        if (round) Sleep(1500);
        all.left = 0;
        std::vector<uint64_t> ids;
        {
            std::lock_guard lock(gLock);
            for (const Source& s : gSources)
                if (s.plugin == plugin) ids.push_back(s.id);
        }
        for (const uint64_t id : ids) {     // one at a time, so that nothing else waits long for the history
            std::lock_guard lock(gLock);
            const auto now = gLayouts.find(plugin);
            if (now == gLayouts.end() || !(now->second == layout)) return;      // asked otherwise meanwhile
            const unsigned before = all.moved;
            if (Source* s = SourceAt(id)) PlaceLocked(*s, layout, all);
            if (all.moved != before) ChangedLocked();
        }
        PlaceForgotten(layout, all);
        if (!all.left) break;
    }
    hostlog::Write("info", "recorder", "Moved " + std::to_string(all.moved) + " file(s) " + (single ? "into the output folder" : "into their maps' folders") +
                                           (all.left ? "; " + std::to_string(all.left) + " still needed or in use are moved later" : ""));
}

// --- which sources may be deleted ------------------------------------------------------------------------------------------
void SetKeepSizes(const std::string& plugin, KeepSizes sizes) {
    for (size_t i = 1; i < sizes.size(); ++i) sizes[i] = std::max(sizes[i], sizes[i - 1]);
    std::lock_guard lock(gLock);
    gKeepSizes[plugin] = sizes;
}
bool HasKeepSizes(const std::string& plugin) {
    std::lock_guard lock(gLock);
    return gKeepSizes.count(plugin) != 0;
}
bool MayDelete(uint64_t source) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Source* s = SourceAt(source);
    if (!s || s->keep || s->locked) return false;
    const auto sizes = gKeepSizes.find(s->plugin);
    if (sizes == gKeepSizes.end()) return true;
    const KeepSizes& largest = sizes->second;
    return s->bytes > largest[std::min(static_cast<size_t>(s->achievement), largest.size() - 1)];
}

CancelRules CancelRulesLocked(const std::string& plugin) {
    const auto set = gCancelRules.find(plugin);
    return set == gCancelRules.end() ? CancelRules{} : set->second;
}
void SetCancelRules(const std::string& plugin, CancelRules rules) {
    std::lock_guard lock(gLock);
    gCancelRules[plugin] = rules;
}
bool MayDropLocked(uint64_t source) {
    const Source* s = SourceAt(source);
    return s && !s->keep && !s->locked && CancelRulesLocked(s->plugin).dropSource;
}
bool MayDrop(uint64_t source) {
    std::lock_guard lock(gLock);
    LoadLocked();
    return MayDropLocked(source);
}
bool Drops(uint64_t job) {
    std::lock_guard lock(gLock);
    LoadLocked();
    const Job* cancelled = JobAt(job);
    if (!cancelled || !MayDropLocked(cancelled->source)) return false;
    const Source* s = SourceAt(cancelled->source);
    if (s->state == SourceState::Removed || s->state == SourceState::Lost) return false;
    return std::none_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.id != job && j.source == s->id && Unended(j); });
}

bool SetLocked(uint64_t id, bool locked) {
    std::lock_guard lock(gLock);
    LoadLocked();
    Source* s = SourceAt(id);
    Job* j = s ? nullptr : JobAt(id);
    if (!s && !j) return false;
    bool& now = s ? s->locked : j->locked;
    if (now == locked) return true;
    now = locked;
    if (j && locked) {
        std::lock_guard queue(gQueueLock);
        if (gToCancel.erase(id) && Current().stop == id && !j->paused) Current().stop = 0;      // just in time
    }
    ChangedLocked();
    return true;
}
bool RenameClip(uint64_t source, const std::string& name) {
    constexpr size_t kMost = 100;
    std::string text;
    size_t characters = 0;
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < ' ' || byte == 0x7F || (c == ' ' && text.empty())) continue;
        if ((byte & 0xC0) != 0x80 && ++characters > kMost) break;       // (not inside a character)
        text += c;
    }
    while (!text.empty() && text.back() == ' ') text.pop_back();
    std::lock_guard lock(gLock);
    LoadLocked();
    Source* s = SourceAt(source);
    if (!s || !s->clip) return false;
    if (s->name == text) return true;
    s->name = text;
    ChangedLocked();
    return true;
}
void Keep(uint64_t source) {
    std::lock_guard lock(gLock);
    LoadLocked();
    Source* s = SourceAt(source);
    if (!s || s->keep) return;
    s->keep = true;
    ChangedLocked();
}

// --- sources in memory ---------------------------------------------------------------------------------------------------
void Hold(uint64_t source, IStream* memory) {
    STATSTG stat{};
    const bool measured = SUCCEEDED(memory->Stat(&stat, STATFLAG_NONAME));
    std::lock_guard lock(gLock);
    Source* s = SourceAt(source);
    if (!s) return;
    gHeld[source] = memory;
    s->state = SourceState::Memory;
    if (measured) s->bytes = stat.cbSize.QuadPart;
    ChangedLocked();
}
ComPtr<IStream> Held(uint64_t source) {
    std::lock_guard lock(gLock);
    ComPtr<IStream> view;
    const auto it = gHeld.find(source);
    if (it != gHeld.end() && SUCCEEDED(it->second->Clone(&view))) view->Seek({}, STREAM_SEEK_SET, nullptr);
    return view;
}
void Release(uint64_t source) {
    ComPtr<IStream> last;           // freed after the lock: it can be gigabytes
    std::unique_lock lock(gLock);
    gSaved.wait(lock, [&] { return !gBeingSaved.count(source); });
    const auto it = gHeld.find(source);
    if (it == gHeld.end()) return;
    last = std::move(it->second);
    gHeld.erase(it);
}
bool SaveHeld(uint64_t source, std::string& error) {
    ComPtr<IStream> memory;
    std::wstring target;
    {
        std::unique_lock lock(gLock);
        gSaved.wait(lock, [&] { return !gBeingSaved.count(source); });
        const Source* s = SourceAt(source);
        if (s && s->state == SourceState::Disk) return true;
        const auto it = gHeld.find(source);
        if (!s || it == gHeld.end()) {
            error = "The source is no longer in memory";
            return false;
        }
        memory = it->second;
        target = s->path;
        gBeingSaved.insert(source);
        ++gVersion;
    }
    std::wstring saved;
    uint64_t bytes = 0;
    try {
        const size_t slash = target.find_last_of(L'\\'), dot = target.find_last_of(L'.');
        MakeFolderOf(target);
        const std::wstring work = target.substr(0, slash + 1) + L".attempt-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(GetTickCount64()) + L"-source" + std::to_wstring(source) + target.substr(dot);
        WriteStream(memory.Get(), work, true);
        saved = MoveUnique(work, target.substr(0, dot), target.substr(dot));
        if (saved.empty()) error = "could not name the recording; it was saved as " + Utf8(work);
        else bytes = FileSize(saved);
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "out of memory";
    }
    if (saved.empty()) hostlog::Write("warn", "recorder", "Could not save the source recording: " + error);
    else hostlog::Write("info", "recorder", "Source recording saved from memory: " + Utf8(saved));
    if (!saved.empty()) SourceOnDisk(source, saved, bytes);
    {
        std::lock_guard lock(gLock);
        gBeingSaved.erase(source);
        ++gVersion;
    }
    gSaved.notify_all();
    return !saved.empty();
}

// --- the queue -----------------------------------------------------------------------------------------------------------
namespace {
uint64_t FirstWaiting() {       // under gQueueLock; 0 when nothing may start
    uint64_t first = 0, sooner = 0;
    if (gClosing) return 0;
    for (const auto& [job, place] : gWaiting)
        if ((!first || place > sooner) && !gPaused.count(job) && (gPaused.empty() || !gHeldBack.count(job))) {
            first = job;
            sooner = place;
        }
    return first;
}
}
Turn::Turn(uint64_t job) : job_(job) {
    std::unique_lock lock(gQueueLock);
    gQueueMoved.wait(lock, [&] { return !gWaiting.count(job_) || (!gBusy && FirstWaiting() == job_); });
    if (!gWaiting.count(job_)) {            // cancelled
        job_ = 0;
        return;
    }
    has_ = gBusy = true;
    Progress& now = Current();
    now.part = now.parts = now.attempt = now.permille = 0;
    now.paused = false;
    now.stop = 0;
    now.job = job_;
}
Turn::~Turn() {
    if (!job_) return;
    {
        std::lock_guard lock(gQueueLock);
        if (!stay_) {
            gWaiting.erase(job_);
            gPaused.erase(job_);
            gHeldBack.erase(job_);
        }
        gToCancel.erase(job_);
        if (has_) {
            gBusy = false;
            Current().job = 0;
        }
    }
    gQueueMoved.notify_all();
}
bool Turn::GiveWay() {
    Progress& now = Current();
    const auto began = std::chrono::steady_clock::now();
    const unsigned part = now.part, parts = now.parts, attempt = now.attempt, permille = now.permille;
    bool started = false, paused = false, closing = false;
    {
        std::scoped_lock lock(gLock, gQueueLock);
        Job* j = JobAt(job_);
        if (!j || gToCancel.count(job_)) return false;      // cancelled
        if (now.stop != job_) return true;  // the player thought better of it
        started = j->state == JobState::Running;
        paused = j->paused;
        closing = gClosing;
        if (started) {
            j->state = JobState::Queued;
            j->reached = static_cast<int>(permille);
        }
        gStanding.insert(job_);
        has_ = gBusy = false;
        now.paused = false;
        now.stop = 0;
        now.job = 0;
        ChangedLocked();
    }
    gQueueMoved.notify_all();
    const std::string at = std::to_string(permille / 10) + "%";
    if (started) hostlog::Write("info", "re-encoder", "Re-encode paused at " + at + (paused ? "" : closing ? ": the game is closing" : ": another was switched to"));
    {
        std::unique_lock lock(gQueueLock);
        gQueueMoved.wait(lock, [&] { return !gWaiting.count(job_) || gGiveUp.count(job_) || (!gBusy && FirstWaiting() == job_); });
        gStanding.erase(job_);
        if (gGiveUp.erase(job_) || !gWaiting.count(job_)) return false;
        has_ = gBusy = true;
        now.part = part;
        now.parts = parts;
        now.attempt = attempt;
        now.permille = permille;
        now.paused = false;
        now.stop = 0;
        now.job = job_;
    }
    {
        std::lock_guard lock(gLock);
        if (Job* j = JobAt(job_); j && started) {
            j->state = JobState::Running;
            j->reached = -1;
            ChangedLocked();
        }
    }
    FollowRunPolicy(job_);
    stoodStill_ += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
    if (started) hostlog::Write("info", "re-encoder", "Re-encode goes on at " + at);
    return true;
}
bool MarkDeleted(uint64_t source, std::string& error) {
    std::lock_guard lock(gLock);
    LoadLocked();
    Source* s = SourceAt(source);
    if (!s || s->state != SourceState::Disk) error = "The source recording is not on disk";
    else if (s->locked) error = "This source recording is locked";
    else if (std::any_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == source && Unended(j); }))
        error = "A re-encode still needs this source recording";
    if (!error.empty()) return false;
    gBeingDeleted.insert(source);
    s->state = SourceState::Removed;
    s->error.clear();
    ChangedLocked();
    return true;
}
namespace {
// Deletes a file for good; why it is still there, or "".
std::string DeleteForGood(const std::wstring& path, const char* what) {
    const DWORD code = DeleteFileW(path.c_str()) ? ERROR_SUCCESS : GetLastError();
    if (code == ERROR_SUCCESS || !FileExists(path)) {
        hostlog::Write("info", "recorder", std::string(what) + " deleted as asked: " + Utf8(path));
        return {};
    }
    hostlog::Write("warn", "recorder", std::string(what) + " could not be deleted (error " + std::to_string(code) + "): " + Utf8(path));
    return std::string(what) + (code == ERROR_SHARING_VIOLATION ? " could not be deleted: another program is using it"
                                                               : " could not be deleted (error " + std::to_string(code) + ")");
}
}
void DeleteMarked(uint64_t source) {
    std::wstring path;
    {
        std::lock_guard lock(gLock);
        const Source* s = SourceAt(source);
        if (!s || !gBeingDeleted.count(source)) return;
        path = s->path;
    }
    const std::string problem = DeleteForGood(path, "The source");
    std::lock_guard lock(gLock);
    gBeingDeleted.erase(source);
    Source* s = SourceAt(source);
    if (!s || problem.empty()) return;
    s->state = SourceState::Disk;
    s->error = problem;
    ChangedLocked();
}
bool MarkJobDeleted(uint64_t job, std::string& error) {
    std::lock_guard lock(gLock);
    LoadLocked();
    Job* j = JobAt(job);
    if (!j || j->there.empty()) error = "The re-encode is not on disk";
    else if (Unended(*j)) error = "The re-encode is not done yet";
    else if (j->locked) error = "This re-encode is locked";
    if (!error.empty()) return false;
    gBeingDeleted.insert(job);
    j->there.clear();
    if (j->state == JobState::Finished) j->error.clear();       // (of an earlier try to delete it)
    ChangedLocked();
    return true;
}
void DeleteMarkedJob(uint64_t job) {
    std::vector<std::wstring> files;
    {
        std::lock_guard lock(gLock);
        const Job* j = JobAt(job);
        if (!j || !gBeingDeleted.count(job)) return;
        files = j->outputs;
    }
    std::string problem;
    std::wstring left;
    for (const auto& file : files) {
        if (!FileExists(file)) continue;
        const std::string failed = DeleteForGood(file, "The re-encode");
        if (failed.empty() || !problem.empty()) continue;
        problem = failed;
        left = file;
    }
    std::lock_guard lock(gLock);
    gBeingDeleted.erase(job);
    Job* j = JobAt(job);
    if (!j || problem.empty()) return;
    j->there = left;
    j->error = problem;
    ChangedLocked();
}
bool PassDeletionOn(uint64_t source) {
    std::lock_guard lock(gLock);
    for (auto it = gJobs.rbegin(); it != gJobs.rend(); ++it)
        if (it->source == source && it->state == JobState::Queued) {
            it->options.deleteOriginal = true;
            ChangedLocked();
            return true;
        }
    return false;
}
bool Waiting(uint64_t source) {
    std::lock_guard lock(gLock);
    return std::any_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == source && j.state == JobState::Queued; });
}
bool Needed(uint64_t source) {
    std::lock_guard lock(gLock);
    return std::any_of(gJobs.begin(), gJobs.end(), [&](const Job& j) { return j.source == source && Unended(j); });
}
void SkipQueue(uint64_t job) {
    {
        std::lock_guard lock(gQueueLock);
        gWaiting.erase(job);
        gPaused.erase(job);
        gHeldBack.erase(job);
    }
    gQueueMoved.notify_all();
}
namespace {
// Takes a re-encode out of the queue and the history; the parts it had finished are the caller's to delete. Under both locks.
std::vector<std::wstring> EraseLocked(uint64_t job) {
    const Job* j = JobAt(job);
    if (!j) return {};
    std::vector<std::wstring> parts = j->partsDone;
    gJobs.erase(gJobs.begin() + (j - gJobs.data()));
    gLeftOver.erase(job);
    gHeldTries.erase(job);
    gWaiting.erase(job);
    gPaused.erase(job);
    gHeldBack.erase(job);
    gToCancel.erase(job);
    if (Current().job == job) Current().stop = job;     // its turn has come, and it waits for a race to end
    ChangedLocked();
    return parts;
}
void DeleteParts(const std::vector<std::wstring>& parts) {
    for (const auto& file : parts) DeleteFileW(file.c_str());
}
}
bool Cancel(uint64_t job, std::string& error) {
    std::vector<std::wstring> parts;
    {
        std::scoped_lock lock(gLock, gQueueLock);
        LoadLocked();
        const Job* j = JobAt(job);
        if (!j || j->state != JobState::Queued) {
            error = "The re-encode is not waiting in the queue any more";
            return false;
        }
        if (j->locked) {
            error = "This re-encode is locked";
            return false;
        }
        if (MayDropLocked(j->source)) gDropped.insert(j->source);
        parts = EraseLocked(job);
    }
    gQueueMoved.notify_all();
    DeleteParts(parts);
    return true;
}
bool Cancelled(uint64_t job) {
    std::vector<std::wstring> parts;
    {
        std::scoped_lock lock(gLock, gQueueLock);
        if (!gToCancel.count(job)) return !JobAt(job);
        parts = EraseLocked(job);
    }
    gQueueMoved.notify_all();
    DeleteParts(parts);
    return true;
}
void CancelSlower(uint64_t source) {
    std::vector<std::wstring> parts;
    unsigned cancelled = 0;
    std::string track;
    {
        std::scoped_lock lock(gLock, gQueueLock);
        const Source* best = SourceAt(source);
        if (!best || !Counts(*best) || !CancelRulesLocked(best->plugin).slower) return;
        track = best->track;
        const auto maps = MapsLocked(best->plugin);
        std::vector<uint64_t> slower;
        for (const Job& j : gJobs) {
            const Source* s = SourceAt(j.source);
            if (!s || !Unended(j) || j.locked || j.asked || s->clip || s->plugin != best->plugin || maps.at(s->id) != maps.at(source)) continue;
            if (!Counts(*s) || s->time <= best->time || (!s->board.empty() && !best->board.empty() && s->board != best->board)) continue;
            slower.push_back(j.id);
        }
        for (const uint64_t id : slower) {
            const Job* j = JobAt(id);
            if (j->state == JobState::Running && Current().job != id) continue;     // not in the queue (SkipQueue)
            if (MayDropLocked(j->source)) gDropped.insert(j->source);
            ++cancelled;
            if (j->state == JobState::Running) {
                gToCancel.insert(id);
                Current().stop = id;
                continue;
            }
            const auto done = EraseLocked(id);
            parts.insert(parts.end(), done.begin(), done.end());
        }
    }
    if (!cancelled) return;
    gQueueMoved.notify_all();
    DeleteParts(parts);
    hostlog::Write("info", "re-encoder", "A new personal best on " + track + ": " + std::to_string(cancelled) + " re-encode(s) of slower runs cancelled");
}
bool TakeDropped(uint64_t source) {
    std::lock_guard lock(gQueueLock);
    return gDropped.erase(source) != 0;
}
bool SwitchTo(uint64_t job, std::string& error) {
    {
        std::scoped_lock lock(gLock, gQueueLock);
        LoadLocked();
        Job* j = JobAt(job);
        if (!j || !Unended(*j) || !gWaiting.count(job)) {
            error = "The re-encode is not waiting in the queue any more";
            return false;
        }
        const uint64_t running = Current().job;
        j->paused = false;
        gPaused.erase(job);
        gToCancel.erase(job);
        gHeldBack.clear();                                  // the player wants re-encodes to run again
        for (Job& other : gJobs) other.held = false;
        uint64_t top = 0;
        for (const auto& [other, place] : gWaiting) top = std::max(top, place);
        if (Job* r = JobAt(running); r && running != job) {
            r->sooner = ++top;
            gWaiting[running] = top;
            Current().stop = running;
        }
        if (running == job) Current().stop = 0;             // it was about to stop
        j->sooner = gWaiting[job] = top + 1;
        ChangedLocked();
    }
    gQueueMoved.notify_all();
    return true;
}
bool Pause(uint64_t job, std::string& error) {
    std::scoped_lock lock(gLock, gQueueLock);
    LoadLocked();
    Job* j = JobAt(job);
    if (!j || !Unended(*j) || Current().job != job) {
        error = "The re-encode is not under way";
        return false;
    }
    // First again once it may go on, unless another is started meanwhile.
    uint64_t top = 0;
    for (const auto& [other, place] : gWaiting) top = std::max(top, place);
    j->sooner = gWaiting[job] = top + 1;
    j->paused = true;
    gPaused.insert(job);
    for (const auto& [other, place] : gWaiting) {
        Job* o = other == job ? nullptr : JobAt(other);
        if (!o || o->paused) continue;
        o->held = true;
        gHeldBack.insert(other);
    }
    Current().stop = job;
    ChangedLocked();
    return true;
}
bool Busy() {
    std::lock_guard lock(gQueueLock);
    return gBusy || FirstWaiting();
}
void LetGoOfMemory() {
    {
        std::lock_guard lock(gQueueLock);
        gGiveUp.insert(gStanding.begin(), gStanding.end());
    }
    gQueueMoved.notify_all();
}
std::vector<uint64_t> TakeUnfinished(const std::string& plugin) {
    std::vector<uint64_t> ids;
    std::map<uint64_t, uint64_t> places;
    std::set<uint64_t> paused, held;
    {
        std::lock_guard lock(gLock);
        LoadLocked();
        for (auto it = gLeftOver.begin(); it != gLeftOver.end();) {
            Job* j = JobAt(*it);
            const Source* s = j ? SourceAt(j->source) : nullptr;
            if (s && s->plugin != plugin) {
                ++it;
                continue;
            }
            if (s) {
                ids.push_back(j->id);
                places.emplace(j->id, j->sooner);
                if (j->paused) paused.insert(j->id);
                if (j->held) held.insert(j->id);
            }
            it = gLeftOver.erase(it);
        }
        if (!ids.empty()) ChangedLocked();
    }
    std::lock_guard lock(gQueueLock);
    gWaiting.insert(places.begin(), places.end());
    gPaused.insert(paused.begin(), paused.end());
    gHeldBack.insert(held.begin(), held.end());
    return ids;
}
void SetRunPolicy(const std::string& plugin, RunPolicy policy) {
    std::lock_guard lock(gLock);
    LoadLocked();
    gRunPolicies[plugin] = policy;
    bool changed = false;
    for (Job& j : gJobs) {
        if (!Unended(j) || j.options.reencodeDuringRun == policy) continue;
        const Source* s = SourceAt(j.source);
        if (!s || s->plugin != plugin) continue;
        j.options.reencodeDuringRun = policy;
        if (Current().job == j.id) Current().policy = policy;
        changed = true;
    }
    if (changed) ChangedLocked();
}
void FollowRunPolicy(uint64_t job) {
    std::lock_guard lock(gLock);
    if (const Job* j = JobAt(job)) Current().policy = j->options.reencodeDuringRun;
}
Progress& Current() {
    static Progress progress;
    return progress;
}
std::atomic<bool>& RunActive() {
    static std::atomic<bool> active{false};
    return active;
}

// --- closing the game -----------------------------------------------------------------------------------------------------
Unfinished Pending() {
    std::lock_guard lock(gLock);
    Unfinished u;
    for (const auto& s : gSources) u.unsaved += s.state == SourceState::Saving || s.state == SourceState::Memory;
    for (const auto& j : gJobs) u.underWay += j.state == JobState::Running || (j.state == JobState::Queued && j.reached >= 0);
    return u;
}
void StopForClosing() {
    std::lock_guard lock(gQueueLock);
    gClosing = true;
    if (const uint64_t running = Current().job) Current().stop = running;
}
void Resume() {
    {
        std::lock_guard lock(gQueueLock);
        gClosing = false;
        // (one that didn't notice yet goes on as if nothing was, unless the player paused it before)
        if (const uint64_t running = Current().job; running && !gPaused.count(running)) Current().stop = 0;
    }
    gQueueMoved.notify_all();
}
bool Closing() {
    std::lock_guard lock(gQueueLock);
    return gClosing;
}
bool Running() {
    std::lock_guard lock(gQueueLock);
    return gBusy;
}
bool Used() {
    std::lock_guard lock(gLock);
    return !gSources.empty();
}
bool SaveEverything(std::string& error) {
    // A big recording on a slow disk may take minutes. Only a disk that takes nothing more is given up on.
    constexpr ULONGLONG kStalledMs = 180000;
    uint64_t written = gBytesToDisk;
    ULONGLONG deadline = GetTickCount64() + kStalledMs;
    for (;;) {
        uint64_t held = 0;
        bool saving = false;
        {
            std::lock_guard lock(gLock);
            for (const auto& s : gSources) {
                if (s.state == SourceState::Saving) saving = true;
                if (s.state == SourceState::Memory && !held) held = s.id;
            }
        }
        if (held) {
            if (!SaveHeld(held, error)) {
                // Its re-encode may just have finished with it, and then nothing was lost.
                Source now;
                if (Find(held, now) && now.state == SourceState::Memory) return false;
            }
            continue;
        }
        if (!saving) {
            SaveHeldTries();
            SaveKeptFrames();
            return true;
        }
        if (const uint64_t now = gBytesToDisk; now != written) {
            written = now;
            deadline = GetTickCount64() + kStalledMs;
        }
        if (GetTickCount64() > deadline) {
            error = "a recording is still being written to disk";
            return false;
        }
        Sleep(50);
    }
}
void ClosingNormally() {
    std::lock_guard lock(gLock);
    if (!gLoaded || gClosedNormally) return;
    gClosedNormally = true;
    WriteFileLocked();
}

void ReloadForTest() {
    std::scoped_lock lock(gLock, gQueueLock);
    gLoaded = gClosedNormally = false;
    gLastId = 0;
    gSources.clear();
    gJobs.clear();
    gLeftOver.clear();
    gHeld.clear();
    gHeldTries.clear();
    gBeingSaved.clear();
    gKeepSizes.clear();
    gCancelRules.clear();
    gRunPolicies.clear();
    gSingleFolder.clear();
    gLayouts.clear();
    gWaiting.clear();
    gPaused.clear();
    gHeldBack.clear();
    gToCancel.clear();
    gDropped.clear();
    gClosing = gBusy = false;
}
}
