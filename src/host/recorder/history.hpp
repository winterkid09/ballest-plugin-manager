// The recorder's history: every source recording it kept and every re-encode made (or to be made) from one, with what
// became of each. It is written to %LOCALAPPDATA%\Ballest\Saved\PluginManager\recordings.json on every change, so a
// re-encode that was waiting or under way when the game closed is still known at the next start. Also the re-encode
// queue (one at a time, in the order they were asked for unless the player switches to another) and the sources that exist only in memory.
//
// Records and files only: the encoding is in reencode.cpp. Every function may be called from any thread.
#pragma once

#include "native_capture.hpp"

#include <wrl/client.h>
#include <objidl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace recording::history {

// Saving: being written to its file. Memory: only in memory, lost if the game closes. Disk: its file is there.
// Removed: its file was deleted (by the recorder after a re-encode, or by the player). Lost: it never reached a file.
enum class SourceState { Saving, Memory, Disk, Removed, Lost };
enum class JobState { Queued, Running, Finished, Failed };

struct Source {
    uint64_t id = 0;
    std::string plugin, track, error;
    std::string map;                    // race::Track::key of its map; "" for one recorded before it was kept, until SetMap
    double time = 0;                    // the run's, in seconds
    int64_t recordedAt = 0;             // seconds since 1970
    std::wstring path;                  // its file; for one in memory, the file it would be saved as
    SourceState state = SourceState::Saving;
    uint64_t bytes = 0;
    Options options;                    // what it was recorded with
    Achievement achievement = Achievement::Unknown;
    int rank = 0;                       // Clip::rank; also 0 for one recorded before it was kept
    std::string board;                  // Clip::board; also "" for one recorded before it was kept
    std::string daily;                  // Clip::daily; also "" for one recorded before it was kept
    int64_t countdown = -1;             // Clip::countdown
    bool keep = false;                  // the player asked for its file (Keep)
    bool clip = false;                  // Clip::clip: `keep` is set too, and `time` is 0 for a run that never finished
    std::string name;                   // the player's for a clip (RenameClip), "" without one
    bool locked = false;                // by the player (SetLocked): its file is never deleted
    uint64_t frames = 0, dropped = 0;   // Clip::frames; 0 for one recorded before they were kept
};
// A finished try at a file that has to get under the cap: `size` is what the search goes by, `bytes` the size of its file
// (`<source's name>.job<id>.fit<n>.mp4`, n from 1). With it, a re-encode the closing game interrupted goes on with the next try.
// `bytes` is 0 for one that has no file: of the tries of a source in memory only the best is kept, in memory too, and it
// is written when the game closes.
struct Try {
    int64_t start = 0;                  // of the part of the recording it is of (100 ns units)
    Codec codec = Codec::H264;
    bool hardware = false;
    double setting = 0;                 // the CRF, or the bit rate
    uint64_t size = 0, bytes = 0;
};
struct Job {
    uint64_t id = 0, source = 0;
    JobState state = JobState::Queued;
    Options options;                    // the source's, with this re-encode's own settings
    std::vector<std::wstring> outputs;  // the files made
    std::wstring there;                 // the first of them that is still there, "" when none is (not saved)
    uint64_t outputBytes = 0;           // all of them together
    std::string error;
    // A re-encode cut into parts: how many, and the finished ones (still under temporary names) that a re-encode
    // interrupted by the game closing takes up again instead of making them anew.
    uint64_t parts = 0;
    std::vector<std::wstring> partsDone;
    uint64_t sooner = 0;                // the one with the highest goes first; among equals the one asked for first
    std::vector<Try> tries;             // of the file being made, in order
    unsigned crashes = 0;               // times the game ended without closing normally while it ran
    bool paused = false;                // by the player (Pause): it waits until they start it again, also in a later session
    bool held = false;                  // it was waiting when another was paused, and waits until the player starts one of them
    bool asked = false;                 // by hand, not made by itself after the run: a new personal best leaves it alone
    bool locked = false;                // by the player (SetLocked): neither cancelled nor deleted
    int reached = -1;                   // how far its try was, in thousandths, while it stands still (Turn::GiveWay); else -1
};
// A re-encode stopped this many times by the game crashing is not started by itself again: it may be the cause.
constexpr unsigned kMostCrashes = 3;

// --- records ---------------------------------------------------------------------------------------------------------
uint64_t AddSource(const std::string& plugin, const Clip& clip, const Options& options);
void SourceOnDisk(uint64_t source, const std::wstring& path, uint64_t bytes);
void SourceLost(uint64_t source, const std::string& error);
void SourceRemoved(uint64_t source);
// Where a source's intro card (intro.hpp) is, or would be: a picture in the data folder that lasts as long as the source.
std::wstring IntroFile(uint64_t source);
std::wstring FormerIntroFile(uint64_t source);      // a world record's card for once it has been beaten
// Adds a re-encode of `source` with `options` to the end of the queue; its id.
uint64_t AddJob(uint64_t source, const Options& options, bool asked = false);
bool JobStarted(uint64_t job);          // false when it was cancelled: it must not run
void JobStopped(uint64_t job);          // its encoding was given up (see Turn::GiveWay): queued again, what it finished kept
void JobParts(uint64_t job, uint64_t parts);
void JobFitted(uint64_t job, unsigned width, unsigned height, unsigned fps);    // the picture and rate it settled on (Options::fitSize)
void JobPartDone(uint64_t job, const std::wstring& file);     // forgets its tries
void JobTries(uint64_t job, const std::vector<Try>& tries);
// The best try so far of a source in memory: tries[index] of the job, until its tries are forgotten. `write` puts it into
// its file and returns its size there (throws Failure).
struct HeldTry {
    size_t index = 0;
    Microsoft::WRL::ComPtr<IStream> file;
    bool fullRange = false;
    std::function<uint64_t(IStream*)> write;
};
void HoldTry(uint64_t job, HeldTry held);
bool FindHeldTry(uint64_t job, HeldTry& out);
void SaveHeldTries(uint64_t job = 0);   // writes them (0: every job's), so that another run or session can go on after them
void JobEnded(uint64_t job, bool ok, const std::vector<std::wstring>& outputs, const std::string& error);
void Drop(uint64_t job, const std::string& error);          // a queued one that cannot be run: out of the queue, failed
bool Find(uint64_t source, Source& out);
bool FindJob(uint64_t job, Job& out);
std::vector<Source> Sources(const std::string& plugin);     // newest first
// The ids of those that still have something to show, newest first: a file on disk (its own or a re-encode's), one only in
// memory or being saved, or a re-encode to come.
std::vector<uint64_t> WithFiles(const std::string& plugin);
// Those that ended first, in the order they did, as their files are numbered; then those to come, in the queue's order.
std::vector<Job> Jobs(uint64_t source);
// Changes whenever anything above does (and when the file of a source or re-encode is found to be gone, or back: looked
// at in the background, every few seconds at most, while this is being asked).
unsigned Version();
void Changed();                         // something shown with the history did, that is not in its file
// The picture of a source, and the folder of the ones its slideshow is made of (made by history_preview.hpp; deleted when the
// history forgets the source).
std::wstring PreviewFile(uint64_t source);
std::wstring OldPreviewFile(uint64_t source);       // an earlier version's, always the first frame
std::wstring FramesFolder(uint64_t source);

// --- maps ------------------------------------------------------------------------------------------------------------------
// What a map goes by: its key without what can change about it (a workshop map's file name).
std::string MapId(const std::string& key);
uint64_t WorkshopId(const std::string& key);        // the workshop's number of a map, 0 for one that isn't from there
// One run of each map that WithFiles has any of, and of each Daily challenge, which counts as a map of its own everywhere
// here (Source::daily). The map played last first: its fastest, or without a personal best its
// newest. `search`: only the maps whose name contains it, in any case.
std::vector<uint64_t> Maps(const std::string& plugin, const std::string& search = "");
// The runs WithFiles has on the map of `source`: the one Maps gives first, then the others, newest first.
std::vector<uint64_t> RunsOfMap(uint64_t source);
// The key of the map of `source`, also when only another run on it has one; "" when it isn't known.
std::string MapKey(uint64_t source);
std::string MapBoard(uint64_t source);              // the board of a run on it, "" when none is known
// Runs recorded before the map was kept, by the names of their maps.
struct Unknown {
    std::string track;
    double best = 0;
    uint64_t source = 0;                            // one of them
};
std::vector<Unknown> UnknownMaps(const std::string& plugin);
void SetMap(uint64_t source, const std::string& key);           // for every run without a map that has the name of this one's
// The map `key` was entered, on which the player's best is `best` seconds (0: none): runs without a map that have its
// name are its, unless one is faster than that. `board` ("": unknown) goes to its runs that have none.
void NoteMap(const std::string& key, const std::string& track, double best, const std::string& board);

// --- where the files are ---------------------------------------------------------------------------------------------------
// Whether what `plugin` records from now on goes straight into its output folder, instead of a folder for each map there.
void SetSingleFolder(const std::string& plugin, bool single);
std::wstring FolderFor(const std::string& plugin, const std::wstring& folder, const std::string& track);    // for a new recording
// How many files in `folder`, as far as the history knows, MoveFiles would move. Looks at no disk.
unsigned FilesToMove(const std::string& plugin, const std::wstring& folder, bool single);
// Moves `plugin`'s recordings and re-encodes in `folder` out of their maps' folders (`single`) or into them, with videos
// there the history has forgotten, and removes the map folders that are empty then. What a re-encode still needs follows
// when that is done; what can't be moved now, at the next start, unless SetSingleFolder said the opposite. Takes a while.
void MoveFiles(const std::string& plugin, const std::wstring& folder, bool single);

// --- which sources may be deleted ----------------------------------------------------------------------------------------
// The largest source, in bytes, that is kept once a re-encode of it succeeded, for each Achievement up to WorldRecord.
// A larger one is deleted. 0 keeps none.
using KeepSizes = std::array<uint64_t, 8>;
// Sets `plugin`'s sizes. One smaller than a less impressive achievement's is raised to it.
void SetKeepSizes(const std::string& plugin, KeepSizes sizes);
bool HasKeepSizes(const std::string& plugin);
// Whether the sizes, as they are now, let `source` be deleted after a successful re-encode. True for a plugin that never
// set any. It says nothing about whether a re-encode succeeded: that is for the caller to know.
bool MayDelete(uint64_t source);
// The player's choices about cancelling: whether a new personal best cancels the re-encodes of slower runs (CancelSlower; it does
// unless this says otherwise), and whether a source goes when its re-encode is cancelled, by that or by hand (it stays unless this
// says so). It then goes whatever the sizes above say, but never when it is locked, or was kept by the player or for a clip (Keep).
struct CancelRules { bool slower = true, dropSource = false; };
void SetCancelRules(const std::string& plugin, CancelRules rules);
bool MayDrop(uint64_t source);
bool Drops(uint64_t job);               // cancelling this queued re-encode deletes its source: no other one still needs it
// The player locked a source (its file is never deleted) or a re-encode (neither cancelled nor deleted), or unlocked it.
bool SetLocked(uint64_t sourceOrJob, bool locked);
// The player's name for a clip, without spaces round it and cut to 100 characters; "" takes it away. Its files keep theirs. False
// for a recording that is no clip.
bool RenameClip(uint64_t source, const std::string& name);
// The player asked for this source's file: MayDelete says no from now on. They can still delete it themselves.
void Keep(uint64_t source);

// --- sources in memory -------------------------------------------------------------------------------------------------
// Keeps `memory` (a source's whole file) until Release. The source's state becomes Memory.
void Hold(uint64_t source, IStream* memory);
Microsoft::WRL::ComPtr<IStream> Held(uint64_t source);      // a view of its own from the start; null when not held
void Release(uint64_t source);
// Writes a source held in memory to its file (under another name if that is taken) and waits for it; its state becomes
// Disk. True when it is on disk, also when it already was. A second call for the same source waits for the first.
bool SaveHeld(uint64_t source, std::string& error);

// --- deleting files because the player asked -----------------------------------------------------------------------------
// Only one on disk that no re-encode is queued for or reading. MarkDeleted makes it Removed at once, so nothing starts to
// use it (false, with the reason, when it can't be); DeleteMarked then deletes the file, which can take a while. When that
// fails the source is on Disk again and its error says why.
bool MarkDeleted(uint64_t source, std::string& error);
void DeleteMarked(uint64_t source);
// The same for all the files of a re-encode that has ended: its `there` is empty at once, and names what is left on failure.
bool MarkJobDeleted(uint64_t job, std::string& error);
void DeleteMarkedJob(uint64_t job);

// --- the queue ---------------------------------------------------------------------------------------------------------
// Waits, from its construction, until this re-encode is the first in the queue and nothing else runs, or until it is
// cancelled (see Cancelled); the next one's turn comes when it is destroyed. Current() is about this job until then.
class Turn {
public:
    explicit Turn(uint64_t job);
    ~Turn();
    void StayQueued() { stay_ = true; }     // the job keeps its place when this is destroyed: it will take another turn
    // The job was asked to stop (Progress::stop) in the middle of its encoding: lets the others go first and returns when
    // it is this one's turn again, so the encoding goes on with the next frame. False when it has to be given up instead:
    // the job was cancelled, or another one needs the memory (LetGoOfMemory).
    bool GiveWay();
    uint64_t StoodStill() const { return stoodStill_; }     // for how long that was, in milliseconds
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
private:
    uint64_t job_, stoodStill_ = 0;
    bool stay_ = false, has_ = false;       // has: it is this job's turn
};
// The re-encode of `source` waiting last in the queue takes over deleting the source: true when there is one, and then
// the caller must leave the source alone.
bool PassDeletionOn(uint64_t source);
bool Waiting(uint64_t source);          // a re-encode of `source` is in the queue
bool Needed(uint64_t source);           // the same, or one is running
void SkipQueue(uint64_t job);           // it runs without waiting for its turn
// Takes a queued re-encode out of the queue and the history, with the parts it had finished. What waits for its turn finds
// out by Cancelled, and must then see to a source that is only in memory. False, with the reason, when it isn't queued.
bool Cancel(uint64_t job, std::string& error);
bool Cancelled(uint64_t job);           // (one CancelSlower asked to stop is, from here on)
// `source` is a new personal best: takes the re-encodes of slower runs on its map out of the queue, the one under way too
// (it stops at its next frame, unless it is done first). Not those that are locked or were asked for by hand, nor those of runs that count on another
// leaderboard. Nothing with that turned off (CancelRules).
void CancelSlower(uint64_t source);
bool TakeDropped(uint64_t source);      // whether a cancelled re-encode of it leaves it to be deleted; asked once, by what ran that
// Makes a queued or paused re-encode the next one, before all others, and asks the one whose turn it is to stand still and
// wait right behind it (Progress::stop). The queue moves again if it stood still. False, with the reason, when `job` isn't queued.
bool SwitchTo(uint64_t job, std::string& error);
// The player wants quiet: the re-encode whose turn it is stands still where it is, and those waiting behind it don't start
// either, until SwitchTo starts one or no paused one is left. One asked for later doesn't wait for them. False, with the
// reason, when it isn't this one's turn.
bool Pause(uint64_t job, std::string& error);
bool Busy();                            // a new re-encode would have to wait: one runs, or another goes first
// A re-encode has waited long for memory: those that stand still in the middle of a try give that try up.
void LetGoOfMemory();
// Queued re-encodes left by an earlier session that nothing runs yet, oldest first; each is given out once. Those whose
// source is gone are marked as failed instead.
std::vector<uint64_t> TakeUnfinished(const std::string& plugin);
// What the plugin's re-encodes do while a race is on, from now on: the one running, those queued and those added later.
void SetRunPolicy(const std::string& plugin, RunPolicy policy);
void FollowRunPolicy(uint64_t job);     // Progress::policy is this job's from now on (its turn has come)

// What the running re-encode is doing (there is one at a time).
struct Progress {
    std::atomic<uint64_t> job{0};
    std::atomic<uint64_t> stop{0};      // the job that is to stop: cancelled, paused, or another was switched to
    std::atomic<unsigned> part{0}, parts{0}, attempt{0}, permille{0};
    std::atomic<bool> paused{false};    // waiting for a race to end
    std::atomic<RunPolicy> policy{RunPolicy::Pause};    // see SetRunPolicy: it may change while the job runs
};
Progress& Current();
// A race is on (the game thread keeps this current): re-encodes pause or slow down while it is. It belongs to no recorder:
// a re-encode goes on, and still makes way for races, when the recorder that made its source has been turned off.
std::atomic<bool>& RunActive();

// --- closing the game ---------------------------------------------------------------------------------------------------
struct Unfinished {
    unsigned unsaved = 0;               // sources only in memory, or not completely written yet
    unsigned underWay = 0;              // re-encodes in the middle of a file, standing still or not
};
Unfinished Pending();
// The game is closing: the re-encode under way stands still at its next frame, and no other starts. Resume: it stays open.
void StopForClosing();
void Resume();
bool Closing();                         // StopForClosing was called, and not Resume since
bool Running();                         // a re-encode still has its turn
bool Used();                            // there is anything in the history
// Writes every source held in memory to disk, waits for those being written for as long as the disk takes them, and writes
// the held tries of re-encodes. False with the reason if a source failed.
bool SaveEverything(std::string& error);
void ClosingNormally();                 // so an interrupted re-encode is not counted as a crash

// `text` as a file name: what Windows does not allow in one replaced, at most 64 characters. "" when nothing is left.
std::wstring CleanName(const std::string& text);
// The name of the folder in the recordings folder that everything recorded on the map `track` goes into.
std::wstring FolderName(const std::string& track);
// Makes the folder `file` is in, when it is not there yet (not the ones above it). File Explorer opens a new one in its
// Details view, sorted by name; one that is already there keeps the view it has.
void MakeFolderOf(const std::wstring& file);

std::string Utf8(const std::wstring& text);
std::wstring Wide(const std::string& text);
// Moves `from` to `stem` + ext, or `stem (n)` + ext if that exists; the new path, "" if it could not be moved.
std::wstring MoveUnique(const std::wstring& from, const std::wstring& stem, const std::wstring& ext);
// The names of a run's files. Its recording is `<run>_Src00_<encoder>.mkv` and each re-encode of it
// `<run>_Enc01_<encoder>.mp4`, 02 and so on (reencode.cpp), where <run> is `Ballest_<map>_<time>_<player>`.
// The encoder: SW (the processor, and PyroWave) or HW (the graphics card's video encoder), then the codec ("HW_AV1").
std::wstring EncoderTag(Codec codec, bool hardware);
std::wstring SourceTag(const Options& options);         // the one a recording is made with
// A clip's (Clip::clip) has `_Clip` after the player.
// `run`, a path without what follows the player, or that with " (2)", " (3)"... when an earlier run has it: the same time twice.
std::wstring FreeRunName(const std::wstring& run);
std::wstring SourceName(const std::wstring& run, const Options& options);       // no extension
// The path `recording`'s re-encodes start with: <run>, or for one named before there was a Src00 all but its extension.
std::wstring RunName(const std::wstring& recording);
// The number of the next re-encode of `recording`: above all it had, whether their files are still there or not.
unsigned NextReencode(const std::wstring& recording);
// Writes all of `memory` to a new file at `path`; throws Failure. `temporary`: a file that fails is removed.
void WriteStream(IStream* memory, const std::wstring& path, bool temporary);

// Tests: forget everything in memory, so the next call reads the file again as a new session would.
void ReloadForTest();
}
