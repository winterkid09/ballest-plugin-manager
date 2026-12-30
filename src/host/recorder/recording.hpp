#pragma once
#include <string>
#include <vector>

namespace race {
struct Track;
}

namespace recording {
// save: which PBs are kept ("wr", "top10", "author", "gold", "silver", "bronze" or "pb"). audioKbps: one of 32, 64, 96,
// 128, 160, 192, 256 or 320. reencode: after a kept run,
// encode an MP4 (whatever the recording's format) of at most maxFileMb megabytes, and with deleteOriginal remove the
// recording it was made from. codec: "h264", "h265", "av1" or input-only "pyrowave" (Matroska, GPU/Vulkan runtime
// library required; bitrate becomes a per-frame byte cap; PyroWave video is decoded before standard re-encoding).
// hardware: required for the recording's own codec (h264/h265/av1); recording has no software fallback, so this must
// be true unless codec is "pyrowave". autoBitrate: megabits is the plugin's Auto
// value for 10-bit H.265/AV1, so an encoder that only takes 8-bit gets it divided by 1.25. reencodeCodec and
// reencodeHardware choose the re-encode's own encoder ("" uses codec and hardware; the re-encoder, unlike the
// recorder, still supports software). reencodeWidth, reencodeHeight,
// reencodeFps and reencodeAudioKbps give the re-encode its own picture, frame rate and audio (0 each: the recording's):
// the size is even, at least 256x144 and no larger than the recording's, the frame rate the recording's divided by a
// whole number and at least 24, the audio one of the kb/s above. minVmaf (60-95) is the lowest quality a re-encode
// accepts before it is cut into more files of at most maxFileMb. PyroWave is decoded and uses the same planner and
// segmenter as other inputs, but is not an output codec. bufferMiB sets a byte-based memory limit (0: spillMinutes).
// reencodeMemory prefers the source in RAM without disk spill, re-encoding it there; low memory falls back to
// spilling (like any attempt) rather than stopping the attempt, so it is only stopped if the disk cannot keep up either.
// reencodeDuringRun: what a re-encode does while a race is on:
// "pause" (it waits for the run to end) or "throttle" (it goes on at a lower priority, slowed down). Called again while
// the recorder is on, it changes the settings from the next attempt.
bool Enable(int owner, const std::string& plugin, int width, int height, int fps, int megabits, int audioKbps,
            const std::string& directory, int spillMinutes, const std::string& save,
            int maxFileMb, bool reencode, bool deleteOriginal, const std::string& codec,
            bool hardware, bool autoBitrate, const std::string& reencodeCodec = "",
            bool reencodeHardware = false, int reencodeWidth = 0, int reencodeHeight = 0, int reencodeFps = 0,
            int reencodeAudioKbps = 0, int minVmaf = 90, const std::string& reencodeDuringRun = "pause",
            int bufferMiB = 0, bool reencodeMemory = false, const std::string& audioCodec = "auto",
            const std::string& reencodeAudioCodec = "auto");
// audioCodec and reencodeAudioCodec above: "auto" (MP3 by FLAME), "aac", "mp3" or "opus".

// What a re-encode of `seconds` of footage would do, without encoding: the VMAF it aims at, the number of files and the
// size of each (megabytes). The picture, frame rate and audio are those
// of the re-encode (as for Enable, from the
// recording at width x height and fps; 0 for the recording's), maxFileMb the file size limit (0: none). `hardware`
// is whether the re-encode uses the graphics card's encoder (it matters for av1: software AV1 is the leanest). False
// for settings Enable would refuse.
bool PlanReencode(int width, int height, int fps, int audioKbps, int reencodeWidth, int reencodeHeight, int reencodeFps,
                  int reencodeAudioKbps, const std::string& codec, bool hardware, int maxFileMb, int minVmaf,
                  double seconds, int& vmaf, int& files, double& megabytesPerFile,
                  const std::string& reencodeAudioCodec = "auto");
std::string DefaultFolder();                            // %USERPROFILE%\Videos\Ballest, as a full path
std::string ResolveFolder(const std::string& directory); // as Enable reads it: a full path, "" if invalid
bool GameSize(int& width, int& height);                  // the game window's client size
// The current refresh rate (Hz) of the monitor the game window is on, rounded to the nearest whole number; false if
// it can't be determined.
bool DisplayRefreshRate(int& hertz);
// Whether the graphics card has a hardware encoder that can actually start for `codec` ("h264", "h265" or "av1") at
// width x height / fps (a pre-flight probe, not a real recording); false for an invalid size/rate/codec too. Used by
// the recorder's Auto encoder choice, which never falls back to software itself. Never waits: the first answer for a
// size, rate and codec is provisional while the graphics card is tried on another thread, so ask again. "pyrowave"
// asks whether Vulkan, the PyroWave library and the card can run it (no, until it has been tried).
bool HardwareEncoderSupported(int width, int height, int fps, const std::string& codec);
// When the attempt being recorded is dropped before it ends; recording goes on with the next one. pausedSeconds and
// freeCamSeconds: once the game has been paused, or the player in the free camera, that long in one go (0: at once, -1:
// never). timeLimit: once the race clock is past "wr", "top10", "author", "gold", "silver", "bronze", "pb" or "custom"
// (customSeconds), or once the attempt can't be kept by Enable's save criterion any more ("save"); "never" for no limit. A
// time this map doesn't have (or that isn't known) is no limit. atDeath: at a fall into a kill zone. unfocusedSeconds: as
// pausedSeconds, for the player being in another program. A finished run is never dropped. Applies at once, also to the attempt in progress, and is kept
// while the recorder is turned off and on. False (and nothing changes) for values it doesn't know.
bool SetStopRules(int owner, int pausedSeconds, int freeCamSeconds, const std::string& timeLimit, double customSeconds,
                  bool atDeath, int unfocusedSeconds = -1);
// Makes the attempt being recorded a clip: from now on no stop rule drops it, and its recording is kept when the run ends,
// by crossing the goal, a reset or leaving the map, whatever Enable's save criterion and the sizes of KeepSources say. If it
// can't be recorded any further (the game's resolution changes, say) what there is of it is kept. False when no attempt is being
// recorded.
bool RequestClip(int owner);
// The time a `timeLimit` of SetStopRules stands for on the current map, in seconds; 0 when it is no limit, or isn't known
// (yet), or no map is on, and for "custom". `save` is Enable's criterion, for "save".
double StopTimeLimit(const std::string& timeLimit, const std::string& save);
// Whether the re-encodes `plugin` asks for from now on open with an intro: a card with the map's preview picture, its name
// and maker, the player and what the run achieved, that fades into the recording during the countdown (intro.hpp). Its
// parts are gathered while the map loads, so runs kept while this was off have none, also when re-encoded again later.
void SetIntro(const std::string& plugin, bool on);
// Where the plugin with this index wants the game's input overlay (input_overlay.hpp): in a window over the game that
// recordings don't have (with its recorder off too), in its recordings, or both. With one of the two the game's own is hidden
// while the player has it on; with neither it is left as it is. Applies at once.
void ShowInputOverlay(int owner, bool duringGameplay, bool inRecordings);
// Whether the recordings `plugin` makes from now on are re-encoded with a lower frame rate or picture when that is what it
// takes to fit one file (FitProfile in reencode_plan.hpp). Not a re-encode asked for again from the history.
void SetReencodeFit(const std::string& plugin, bool size, bool rate);
// What that comes to for `seconds` of footage: the picture and frame rate, from those of the re-encode. The rest is as in
// PlanReencode. False for settings Enable would refuse.
bool FitReencode(int width, int height, int fps, int audioKbps, const std::string& codec, bool hardware, int maxFileMb,
                 int minVmaf, double seconds, bool size, bool rate, int& fitWidth, int& fitHeight, int& fitFps,
                 const std::string& audioCodec = "auto");
// The longest a run on the current map that `save` (as for Enable) keeps is expected to take, in seconds; 0 when nothing
// tells. The slowest time that is still kept: the criterion's, or the personal best if that is faster. Without either, one
// and a half times the map's slowest medal. Asks for the leaderboard when the criterion needs it, so ask again.
double ExpectedSeconds(const std::string& save);
void RemoveOwner(int owner);
void Shutdown();
void Frame();
std::string State(int owner);
std::string Error(int owner);
// How bad things are now: "error" (it can't record, or lost the run under way), "warning" (it records, but not cleanly, or
// something else went wrong since the last run began) or "". A run dropped by a stop rule is neither.
std::string Problem(int owner);
std::string LastSaved(int owner);
std::string LastReencoded(int owner);                   // the last re-encode's full path (the first part when it was cut)
// Shows the last saved recording (or the last re-encode) in File Explorer, selected; its folder when the file is gone.
void ShowInFolder(int owner, bool reencoded);
void ShowFile(const std::wstring& path);                // the same for any file
// Opens the folder of the first of `files` that is there, else the first of their folders that is.
void ShowFolder(const std::vector<std::wstring>& files);
// Queues a re-encode of a recording in the plugin's history (history.hpp) with settings of its own, as for Enable (0: the
// recording's). The source is kept, except in memory, where it is only held until its last re-encode is done, unless an
// earlier one was already going to delete it. The new re-encode's id, or 0 with the reason in `error`.
uint64_t ReencodeAgain(const std::string& plugin, uint64_t source, const std::string& codec, bool hardware, int width,
                       int height, int fps, int audioKbps, int maxFileMb, int minVmaf, const std::string& duringRun,
                       std::string& error, const std::string& audioCodec = "auto");
// Queues a failed re-encode again with the settings it had.
uint64_t RetryReencode(const std::string& plugin, uint64_t job, std::string& error);
// Starts the re-encodes an earlier session of the game left waiting or unfinished; how many.
int ResumeReencodes(const std::string& plugin, const std::string& duringRun);
// Where `plugin`'s files go in its output folder: straight into it, or into a folder for each map (history.hpp).
void SetSingleFolder(const std::string& plugin, bool single);
int FilesToMove(const std::string& plugin, const std::string& directory, bool single);
bool MoveFiles(const std::string& plugin, const std::string& directory, bool single);       // in the background
// Writes a source that is only in memory to disk, in the background. False when it is not in memory.
bool SaveSource(const std::string& plugin, uint64_t source);
// Deletes a source's file for good, in the background. False with the reason when it is not on disk or a re-encode needs it.
bool DeleteSource(const std::string& plugin, uint64_t source, std::string& error);
// The same for all the files of a re-encode that has ended.
bool DeleteReencode(const std::string& plugin, uint64_t job, std::string& error);
// Takes a re-encode that is still queued out of the queue and the history (history::Cancel).
bool CancelReencode(const std::string& plugin, uint64_t job, std::string& error);
// Starts a queued or paused re-encode now; the one under way waits right behind it, and goes on after it (history::SwitchTo).
bool SwitchToReencode(const std::string& plugin, uint64_t job, std::string& error);
// The re-encode under way stands still, and the queue with it, until one is started with SwitchToReencode (history::Pause).
bool PauseReencode(const std::string& plugin, uint64_t job, std::string& error);
// Before the game closes, on the game thread: whether a finished run, or one the player asked to keep (RequestClip), is not
// saved yet because it is still being recorded or handed over, and ending such a one now, so that history::SaveEverything can wait for it.
bool ClipUnfinished();
bool ClipHandover();                                    // the second of those alone; any thread, while the game's waits
void EndClip();
// Set once each time the recorder lowered the selected resolution because it could not keep up: the new size, for the
// plugin to show and store as its setting. False when it has not (and after it has been taken).
bool LoweredSize(int owner, int& width, int& height);
// Same, but for the frame rate (tried before LoweredSize when the recorder cannot keep up). False when it has not
// (and after it has been taken).
bool LoweredFps(int owner, int& fps);
// Once each time the recorder was replaced because the same video encoder hung for the second time or more since the game
// started, or when four or more of them hang while closing (those don't stop the recorder): which one ("h264", "h265", "av1" or "pyrowave").
bool FrozenEncoder(int owner, std::string& codec);
// The player's best time on a track in the game's own save, in seconds; 0 when there is none. Game thread only.
double PersonalBest(const race::Track& track);
// What the recorder's status icon shows, whichever plugin turned it on; false when none is enabled. `text` is the status
// line (empty when all is well). A recorder that stopped for good, or that is not recording the attempt in progress,
// counts as blocked; one recording an attempt that will not be clean (frames repeated, audio glitching) is degraded.
struct Status {
    bool ready = false, active = false, blocked = false, degraded = false;
    bool clip = false;                  // the attempt being recorded is a clip (RequestClip)
    std::string text;
};
bool CurrentStatus(Status& status);
}
