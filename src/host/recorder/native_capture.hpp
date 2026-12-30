#pragma once

#include "audio_encoder.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <windows.h>

namespace recording {
namespace inputoverlay {
class Timeline;
}
class KeptFrames;
namespace intro {
struct Image;
struct Parts;
}

// The VMAF a re-encode aims at lies in [kMinSelectableVmaf, kMaxVmaf]: kMaxVmaf is visually transparent, and the user
// picks the lowest quality (minVmaf) they accept before a re-encode is cut into more files. The lowest frame rate a
// re-encode may have is kMinReencodeFps.
constexpr unsigned kMaxVmaf = 95, kMinSelectableVmaf = 60, kDefaultMinVmaf = 90, kMinReencodeFps = 24;

// fps is the constant frame rate (a frame the game has not drawn yet repeats the last one) and bitrate the constant
// video bit rate in bits/s; rawOutput stores uncompressed NV12 in MKV and ignores bitrate. PyroWave is a capture input:
// bitrate maps to its maximum bytes per frame and it uses an optional runtime-loaded Vulkan C API. Audio is AAC, MP3 or Opus; with
// reencode, a kept run is decoded as needed and written to an MP4 of at most maxBytes (0: no cap); the original is
// deleted if deleteOriginal.
// codec: H.264 is High profile with CABAC and four reference frames. hardware: prefer the graphics card's encoder over
// a software one (Windows' own for H.264, SVT-AV1 for AV1); either falls back to the other. H.265 is only encoded by
// graphics cards. Re-encodes use reencodeCodec and reencodeHardware.
enum class Codec { H264, H265, AV1 };
inline bool PyrowaveApiVersionSupported(uint32_t major, uint32_t minor, uint32_t patch) {
    return major == 1 && minor == 0 && patch == 0;
}
// What a re-encode does while a race is on: wait until it ends, or carry on at a reduced pace (a lower priority, and a
// pause after each frame it encodes) so the game keeps most of the processor.
enum class RunPolicy { Pause, Throttle };
enum class MemoryFit { Ready, Wait, Impossible };
inline MemoryFit ReencodeMemoryFit(uint64_t total, uint64_t available, uint64_t needed, uint64_t held = 0) {
    const uint64_t reserve = std::max<uint64_t>(total / 20, uint64_t{512} << 20);
    const uint64_t usable = total - std::min(total, reserve);
    if (held > usable || needed > usable - held) return MemoryFit::Impossible;
    return available >= reserve && needed <= available - reserve ? MemoryFit::Ready : MemoryFit::Wait;
}
struct Options {
    HWND window = nullptr;
    unsigned width = 1920, height = 1080, fps = 60, bitrate = 20000000, audioBitrate = 192000;
    AudioCodec audioCodec = AudioCodec::Auto;
    bool autoBitrate = false;  // bitrate is Auto's 10-bit value: an 8-bit fallback divides it by 1.25 (see ForFormat)
    std::wstring directory;
    bool mp4 = true;
    Codec codec = Codec::H264;
    bool hardware = false;
    unsigned spillSeconds = 120;
    uint64_t bufferBytes = 0;  // 0 keeps the legacy duration-based buffering behavior.
    uint64_t maxBytes = 0;
    std::string save = "pb";
    bool reencode = false, deleteOriginal = false, reencodeMemory = false;
    bool rawOutput = false;
    bool pyrowave = false;  // PyroWave is a capture input only, never a re-encode output codec.
    bool pyrowaveInput = false;  // Decode a V_PYROWAVE source before standard MP4 re-encoding.
    bool rawInput = false;       // Read raw NV12 Matroska frames before standard MP4 re-encoding.
    Codec reencodeCodec = Codec::H264;  // the re-encode's own codec and encoder, independent of the recording's
    bool reencodeHardware = false;
    // The re-encode's own picture, frame rate and audio bit rate (bits/s); 0 is the recording's. The size never exceeds
    // the recording's, the frame rate is the recording's divided by a whole number (never under kMinReencodeFps).
    unsigned reencodeWidth = 0, reencodeHeight = 0, reencodeFps = 0, reencodeAudioBitrate = 0;
    // The re-encode's picture and frame rate may go down until the recording fits one file (FitProfile in
    // reencode_plan.hpp). Settled once, when the re-encode is planned: its job then has the profile and these off.
    bool fitSize = false, fitRate = false;
    AudioCodec reencodeAudioCodec = AudioCodec::Auto;
    // The lowest VMAF a re-encode may fall to before it is cut into more files (see reencode_plan.hpp).
    unsigned minVmaf = kDefaultMinVmaf;
    RunPolicy reencodeDuringRun = RunPolicy::Pause;
    // Cores a software AV1 encoder is sized for (0: all the processor's); set by the re-encoder so a re-encode leaves
    // the game the rest.
    unsigned encoderThreads = 0;
    // The re-encode opens with its map's intro (intro.hpp); `introCard` is that card, loaded for the re-encode under way
    // (null: no intro, or a part of a recording other than its first).
    bool intro = false;
    std::shared_ptr<const intro::Image> introCard;
    int64_t introCountdown = -1;        // with it: the recording's Clip::countdown
    std::shared_ptr<KeptFrames> kept;   // a software AV1 re-encode's finished frames (kept_frames.hpp), null: not kept
};
// The best a kept run achieved, least impressive first. Unknown (the leaderboard did not answer in time, or an entry of
// the history written before this was recorded) is treated as the most impressive, so nothing is deleted on a guess.
enum class Achievement { None, PersonalBest, Bronze, Silver, Gold, Author, Top10, WorldRecord, Unknown };
struct Clip {
    uint64_t id = 0;
    std::wstring path;
    std::string track;
    double time = 0;
    std::wstring target;
    std::string daily;      // the day of the Daily challenge it was raced in ("2026-12-30", UTC), "" outside one
    uint64_t source = 0;    // its entry in the recorder's history (history.hpp), once it is kept
    Achievement achievement = Achievement::Unknown;
    int rank = 0;           // its place on the leaderboard, 1 to 10 for a world record or a top 10 place, else 0
    std::shared_ptr<const intro::Parts> intro = nullptr;    // its map's, null when they could not be gathered
    int64_t clockAt = 0;    // when the race clock started, by CaptureClock (0: not yet)
    int64_t countdown = -1; // how far into the recording that was, in 100 ns units (-1: not known)
    bool introWanted = false;                               // re-encodes open with it, not only the history shows it
    uint64_t frames = 0, dropped = 0;                       // how many it should have, and how many of those are missing
    std::string map = {};   // race::Track::key, "": not known
    double expected = 0;    // the longest the recording is expected to get, in seconds (ExpectedSeconds), 0: unknown
    std::string board = {}; // the leaderboard it counts on, by its name on Steam; "" when there was none
    bool clip = false;      // the player asked for this run (RequestClip): always kept. `time` is 0 if it never finished
};
struct Command {
    enum Kind { Begin, Finish } kind;
    Clip clip;
    bool pb = false;
    int64_t at = 0;
};
// Where a plugin's last recording and re-encode are. `saved` is the last recording as the recorder wrote it, `reencoded`
// the last re-encode (the first part when it was cut). Shared by every capture the plugin turns on, so a recording still
// being saved when the recorder is turned off is shown too, with the recorder off or on again.
struct SavedPaths {
    std::mutex mutex;
    std::string saved, reencoded;
};
// `options` are the settings in use: the worker replaces them with `pending` between attempts (never during one), and
// the game thread reads them under the mutex.
struct CaptureState {
    std::string plugin;     // the plugin that turned the recorder on
    Options options;
    std::optional<Options> pending;
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    std::atomic<unsigned> saves{0};
    // Counts up as the worker works, and what it is doing: the game thread replaces a worker that hangs (StallWatch).
    std::atomic<uint64_t> beats{0};
    std::atomic<const char*> doing{"starting"};
    // The attempt the player asked to keep, whatever happens (RequestClip), 0: none. When it can't be recorded any further the
    // worker holds on to what there is and says why in `cutShort` (under the mutex); the game thread then ends and saves it.
    std::atomic<uint64_t> clipId{0};
    std::string cutShort;
    std::atomic<bool> watched{true};    // false while the worker does something that may take any length of time
    std::atomic<bool> slowStep{true};   // it opens an encoder or the capture, or finishes a video: that may take seconds
    bool abandoned = false;             // it hung and was replaced (game thread only)
    std::mutex mutex;
    bool ready = false, recording = false;
    // What the status icon shows: the loop is running (idle or between frames), frames are being captured, or the
    // recording is blocked (red). recordingStatus says why when it is blocked.
    bool recordingReady = false;
    bool recordingActive = false;
    bool recordingBlocked = false;
    std::string recordingStatus;
    // The attempt in progress cannot be (or was not) recorded, so the icon stays blocked until the next attempt begins;
    // `error` says why.
    bool attemptLost = false;
    // The attempt is being recorded but the video will not be clean: frames repeat and audio glitches (degraded, yellow).
    // `recordingNote` says why.
    bool recordingDegraded = false;
    std::string recordingNote;
    // Set when the loop lowered the selected resolution because it could not keep up: `options` (and a setting waiting in
    // `pending` that still had the old size) already hold the new size, and the plugin that owns the recorder takes this
    // to update the setting it shows and stores.
    struct LoweredSize { unsigned fromWidth, fromHeight, width, height; };
    std::optional<LoweredSize> lowered;
    // Same, but for the frame rate ladder tried first (see NextLowerFramerate): set when the loop lowered the selected
    // rate because it could not keep up, before resorting to LoweredSize.
    struct LoweredFps { unsigned fromFps, fps; };
    std::optional<LoweredFps> loweredFps;
    // The video encoder ("h264", "h265", "av1" or "pyrowave") that hung again, or often while closing: the plugin takes this and chooses another.
    std::string frozenEncoder;
    // The attempt under way kept falling behind: once it has ended, the loop lowers the rate or resolution before the next.
    bool lowerNext = false;
    std::string error;
    std::string loggedError;    // an `error` the thread that set it has already written to the log, with more to it
    std::shared_ptr<SavedPaths> paths = std::make_shared<SavedPaths>();
    std::deque<Command> commands;
    unsigned finishing = 0;     // Finish commands of kept runs not carried out yet
    // The game's input overlay as it was at each of the game's frames, to draw over the recorded ones (input_overlay.hpp);
    // null: never.
    std::shared_ptr<const inputoverlay::Timeline> inputOverlay;
    std::function<bool(const uint8_t*, std::size_t)> rawFrameSink;
};

// The video encoder as plugins name it.
inline std::string EncoderKey(const Options& options) {
    if (options.pyrowave) return "pyrowave";
    return options.codec == Codec::H265 ? "h265" : options.codec == Codec::AV1 ? "av1" : "h264";
}

int64_t CaptureClock();

// Max file size of a re-encode, in the megabytes Windows Explorer and MediaInfo show (1 MB = 1,048,576 bytes).
// An MP4 recording at or under 98% of the cap is kept as it is; otherwise it is encoded again aiming at 98% of the cap,
// less 2% for the container, less the audio. The measured size corrects the video bit rate on each try; a try is
// accepted when it is under the cap and at least 95% of it, and one still over the cap is followed by one at 90% of its
// bit rate.
constexpr double kKeepFraction = 0.98, kReencodeFraction = 0.98, kContainerOverhead = 0.02;
constexpr unsigned kMinVideoBitsPerSecond = 50000, kMaxVideoBitsPerSecond = 150000000;
constexpr unsigned kMaxPyrowaveBitsPerSecond = 2000000000;
// A conversion (an original already under the cap, re-encoded only to become an MP4) is one quality-targeted try,
// never grown toward the cap: the smallest settings measured visually transparent (VMAF about 95 or better against
// the original, on 1080p120 game recordings re-encoded through this same path; tools/tests/reencode_lab.cpp rebuilds
// the experiment). Hardware encoders get these bits per pixel per frame (indexed by Codec), capped at the original's
// own video bit rate; software AV1 gets this CRF.
// Newer codecs need fewer bits for the same quality: H.264 > H.265 > AV1 (static_asserted below); the graphics cards'
// AV1 encoders are real-time ones, so they sit just under H.265. Only H.264 and H.265 were measured with reencode_lab;
// the hardware AV1 figure is an estimate, and low (docs/host.md, "The graphics card's AV1 settings").
// The software AV1 figure is what kConversionCrf produced on 5 seconds each of three game recordings at 1080p120 (VMAF 95
// to 97, 0.021 to 0.037 bits). It is above the hardware estimate, but not at an equal quality: below 95 its rate falls much
// faster (reencode_plan.hpp, which also corrects it from the re-encodes actually made).
constexpr double kConversionBitsPerPixel[] = {0.032, 0.024, 0.022};  // H264, H265, AV1 (hardware)
constexpr double kSoftwareAv1BitsPerPixel = 0.026;
static_assert(kConversionBitsPerPixel[2] < kConversionBitsPerPixel[1] &&
              kConversionBitsPerPixel[1] < kConversionBitsPerPixel[0], "newer codecs must need fewer bits: AV1 < H.265 < H.264");
// 45 on SVT-AV1-HDR (tune 0, preset 4) makes files about as big as 38 did on SVT-AV1, which this figure and the model's
// were first chosen for: at the same CRF, SVT-AV1-HDR's files are about twice as big. Its VMAF is 2 to 3 points lower.
constexpr unsigned kConversionCrf = 45;
inline uint64_t MegabytesToBytes(unsigned megabytes) { return static_cast<uint64_t>(megabytes) * 1048576; }
inline bool FitsAsIs(uint64_t bytes, uint64_t maxBytes) { return maxBytes == 0 || static_cast<double>(bytes) <= static_cast<double>(maxBytes) * kKeepFraction; }
inline bool UnderCap(uint64_t bytes, uint64_t maxBytes) { return maxBytes == 0 || bytes < maxBytes; }
// The bits a re-encode may use in total (audio and video together) to aim at 95% of the cap.
inline double ReencodeUsableBits(uint64_t maxBytes) {
    return static_cast<double>(maxBytes) * kReencodeFraction * 8 * (1 - kContainerOverhead);
}
// The video bit rate that puts `seconds` of footage and audio at `audioBits` per second within the usable bits.
inline unsigned ReencodeVideoBitrate(uint64_t maxBytes, double seconds, unsigned audioBits) {
    if (!(seconds > 0)) return kMinVideoBitsPerSecond;
    const double video = (ReencodeUsableBits(maxBytes) - static_cast<double>(audioBits) * seconds) / seconds;
    return video < kMinVideoBitsPerSecond ? kMinVideoBitsPerSecond
           : video > 4e9 ? 4000000000u : static_cast<unsigned>(video);
}
// Where part `index` of `count` equal parts of `duration` (100 ns units) starts; `count` is the end of the last.
inline int64_t ReencodeSegmentBound(int64_t duration, uint64_t count, uint64_t index) {
    if (index >= count) return duration;
    return static_cast<int64_t>(std::llround(static_cast<long double>(duration) * static_cast<long double>(index) /
                                             static_cast<long double>(count)));
}
inline bool ShouldSpill(unsigned memoryPercent, int64_t elapsed, unsigned spillSeconds) {
    return memoryPercent >= 80 || elapsed >= static_cast<int64_t>(spillSeconds) * 10000000;
}
// Stops a recording on physical memory only: Windows' memory load also counts the commit charge, which is high with plenty
// of RAM free. Little RAM left, or a high load with under 1 GB left.
inline bool MemoryExhausted(uint64_t availablePhysical, unsigned memoryLoad) {
    constexpr uint64_t kMegabyte = 1048576;
    return availablePhysical < 512 * kMegabyte || (memoryLoad >= 95 && availablePhysical < 1024 * kMegabyte);
}
// The earlier, softer guard: memory is getting short, so what the recording holds is written to disk now instead of waiting
// for the memory buffer to fill. The attempt itself goes on (MemoryExhausted is the only stop, and only when the disk cannot
// empty what the recording holds).
inline bool MemoryLow(uint64_t availablePhysical, unsigned memoryLoad) {
    constexpr uint64_t kMegabyte = 1048576;
    return memoryLoad >= 85 || availablePhysical < 2048 * kMegabyte;
}
// The most encoded video a recording holds in memory: the memory buffer's worth at the video bit rate (it spills to disk
// after spillSeconds), a quarter more for a rate control that overshoots, and 64 MB for the audio and container.
inline uint64_t MemoryBufferLimit(unsigned bitrate, unsigned spillSeconds) {
    return static_cast<uint64_t>(bitrate) / 8 * spillSeconds / 4 * 5 + uint64_t{64} * 1048576;
}
// Whether the drive runs out within twice the recording's size, a warning in good time: the recording is as long as it is
// expected to get, or as it already is when that is more. `written`: what it already took of the drive.
inline bool DiskShort(uint64_t freeBytes, uint64_t written, double bitsPerSecond, double expected, double elapsed) {
    return bitsPerSecond / 8 * std::max(expected, elapsed) * 2 >= static_cast<double>(freeBytes) + static_cast<double>(written);
}
inline size_t PyrowaveFrameBudget(unsigned bitrate, unsigned fps) {
    return fps ? static_cast<size_t>(bitrate / (static_cast<uint64_t>(fps) * 8)) : 0;
}
void CaptureWorker(const std::shared_ptr<CaptureState>& state);

}
