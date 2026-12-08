#pragma once

#include <atomic>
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

// fps is the constant frame rate (a frame the game has not drawn yet repeats the last one) and bitrate the constant
// video bit rate in bits/s; rawOutput stores uncompressed NV12 in MKV and ignores bitrate. audioBitrate is the AAC bit rate in bits/s. With reencode, a kept run is encoded again into
// an MP4 of at most maxBytes (0: no cap), and the recording it came from is deleted if deleteOriginal.
// codec: H.264 is High profile with CABAC and four reference frames. hardware: prefer the graphics card's encoder over
// a software one (Windows' own for H.264, SVT-AV1 for AV1); either falls back to the other. H.265 is only encoded by
// graphics cards. Re-encodes use the same codec and encoder.
enum class Codec { H264, H265, AV1 };
struct Options {
    HWND window = nullptr;
    unsigned width = 1920, height = 1080, fps = 60, bitrate = 20000000, audioBitrate = 192000;
    bool autoBitrate = false;  // bitrate is Auto's 10-bit value: an 8-bit fallback divides it by 1.25 (see ForFormat)
    std::wstring directory;
    bool mp4 = true;
    Codec codec = Codec::H264;
    bool hardware = false;
    bool border = true;  // Windows' yellow frame around the game while it is captured (Windows 11 can hide it)
    unsigned spillSeconds = 120;
    uint64_t maxBytes = 0;
    std::string save = "pb";
    bool reencode = false, deleteOriginal = false;
    bool rawOutput = false;
    Codec reencodeCodec = Codec::H264;  // the re-encode's own codec and encoder, independent of the recording's
    bool reencodeHardware = false;
};
struct Clip {
    uint64_t id = 0;
    std::wstring path;
    std::string track;
    double time = 0;
    std::wstring target;
};
struct Command {
    enum Kind { Begin, Finish } kind;
    Clip clip;
    bool pb = false;
    int64_t at = 0;
};
// `options` are the settings in use: the worker replaces them with `pending` between attempts (never during one), and
// the game thread reads them under the mutex.
struct CaptureState {
    Options options;
    std::optional<Options> pending;
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    std::atomic<unsigned> saves{0};
    std::mutex mutex;
    bool ready = false, recording = false;
    std::string error, saved;
    std::deque<Command> commands;
    std::function<bool(const uint8_t*, std::size_t)> rawFrameSink;
};

int64_t CaptureClock();

// Max file size of a re-encode, in the megabytes Windows Explorer and MediaInfo show (1 MB = 1,048,576 bytes).
// An MP4 recording at or under 98% of the cap is kept as it is; otherwise it is encoded again aiming at 98% of the cap,
// less 2% for the container, less the audio. The measured size corrects the video bit rate on each try; a try is
// accepted when it is under the cap and at least 95% of it, and one still over the cap is followed by one at 90% of its
// bit rate.
constexpr double kKeepFraction = 0.98, kReencodeFraction = 0.98, kContainerOverhead = 0.02, kRetryFraction = 0.90,
                 kAcceptFraction = 0.95;
constexpr unsigned kReencodeAttempts = 5, kMinVideoBitsPerSecond = 50000, kMaxVideoBitsPerSecond = 150000000;
// A conversion (an original already under the cap, re-encoded only to become an MP4) is one quality-targeted try,
// never grown toward the cap: the smallest settings measured visually transparent (VMAF about 95 or better against
// the original, on 1080p120 game recordings re-encoded through this same path; tools/tests/reencode_lab.cpp rebuilds
// the experiment). Hardware encoders get these bits per pixel per frame (indexed by Codec), capped at the original's
// own video bit rate; software AV1 gets this VMAF-tuned CRF.
constexpr double kConversionBitsPerPixel[] = {0.032, 0.024, 0.036};  // H264, H265, AV1 (hardware)
constexpr unsigned kConversionCrf = 38;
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
inline bool ShouldSpill(unsigned memoryPercent, int64_t elapsed, unsigned spillSeconds) {
    return memoryPercent >= 80 || elapsed >= static_cast<int64_t>(spillSeconds) * 10000000;
}
inline bool MemoryExhausted(unsigned memoryPercent) { return memoryPercent >= 95; }
void CaptureWorker(const std::shared_ptr<CaptureState>& state);

}
