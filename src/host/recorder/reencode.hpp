#pragma once

#include "buffered_stream.hpp"
#include "native_capture.hpp"
#include "svt_av1.hpp"

#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace recording {

// The size in bytes of the file at `path`; throws Failure if it cannot be measured.
uint64_t FileBytes(const std::wstring& path);

// One frame of a recording: 8-bit NV12, `fullRange` when its values go from 0 to 255 (else 16 to 235).
struct VideoFrame {
    unsigned width = 0, height = 0;
    bool fullRange = false;
    std::vector<uint8_t> nv12;
    int64_t at = 0;             // from the recording's start, in 100 ns units
};
// The first video frame of a file `recorded` with those settings, read from `memory` when it is given. Throws Failure.
// Media Foundation must be running (Runtime) unless it is a PyroWave or raw capture.
VideoFrame FirstFrame(const std::wstring& path, IStream* memory, const Options& recorded);
// The same for frames from all over it. `At` gives the first one at or after `at`, which may never be less than before;
// false when there is none. Only what lies between a keyframe and the frame asked for is decoded.
class FrameReader {
public:
    FrameReader(const std::wstring& path, IStream* memory, const Options& recorded);
    ~FrameReader();
    FrameReader(const FrameReader&) = delete;
    FrameReader& operator=(const FrameReader&) = delete;
    int64_t Duration() const;
    bool At(int64_t at, VideoFrame& frame);
private:
    struct State;
    std::unique_ptr<State> state_;
};

// Raises the H.265 or AV1 level in a finished MP4 file's headers, in place, and for AV1 marks full range and crops to
// the recording's size (see reencode.cpp).
void FixMp4Headers(const std::wstring& path, const Options& options, bool fullRange);

// Encodes `from` again into `to` on the same constant frame grid as capture; audio is carried over. Only [start, end)
// (100 ns units; end 0 is the end) is encoded, as a recording of its own.
void Reencode(const std::wstring& from, const std::wstring& to, Options options, unsigned bitrate,
              SvtAv1Mode svtMode = SvtAv1Mode::Realtime, unsigned crf = 44, int64_t start = 0, int64_t end = 0,
              IStream* memory = nullptr, IStream** memoryOutput = nullptr, bool* fullRangeOutput = nullptr,
              uint64_t retainedBytes = 0);

// Encodes [start, end) of a saved recording (either container; 100 ns units, end 0 is the end) again into an MP4 that fits
// the cap. Each try starts from the original so losses don't stack; measured size corrects the bitrate or software-AV1 CRF
// for the next try. Returns the file made (`made`, next to `path`) and whether it is under the cap; the largest one under
// the cap is kept, or the smallest when none is. `encoder` is what it was made with (history::EncoderTag), which may not
// be the one asked for. It never cuts the recording into parts.
bool ReencodeToMp4Range(const std::wstring& path, const Options& settings, int64_t start, int64_t end, std::wstring& made,
                        std::wstring& encoder, IStream* memory = nullptr);

// Thrown through everything to stop the re-encode on this thread for now, because the player switched to another: its finished tries and parts stay, on disk and in
// the history, and the job goes on after them when it is run again. (Any Failure deletes the tries.)
struct Stopped {};

// For a re-encode in parts that the game closing may interrupt: the cut it was given (0: not cut yet) and the parts that
// were finished then, under their temporary names, which are not made again while their files are there. `planned` is
// told the number of parts, `finished` each part's temporary file.
struct PartLog {
    uint64_t count = 0;
    std::vector<std::wstring> done;
    std::wstring tag;       // in the temporary names, so two unfinished re-encodes of one recording keep theirs apart
    std::wstring encoder;   // for the final names of parts in `done` that an earlier version made: the one asked for
    std::function<void(uint64_t count)> planned;
    // The picture and frame rate were settled (Options::fitSize, fitRate): another run of it must take the same.
    std::function<void(unsigned width, unsigned height, unsigned fps)> fitted;
    std::function<void(const std::wstring& file)> finished;
};

// Encodes `[start, end)` of a recording (end 0: to its end) into `made` and says if it is under the cap. `encoder` is
// what it was made with (history::EncoderTag).
using SegmentEncoder = std::function<bool(int64_t start, int64_t end, std::wstring& made, std::wstring& encoder)>;

// Encodes `count` equal parts of a recording of `duration` (100 ns units) one after another with `encode`, and names
// them `<run>_Enc<number>_<encoder>_PartN.mp4` (history::RunName), all with the same number. A part that
// fails, or does not fit, stops the rest, but the parts before it are kept and named. Appends the named files to
// `madeParts`; true only when every part was made. `error` says which part failed.
bool ReencodeSegments(const std::wstring& path, int64_t duration, uint64_t count, const SegmentEncoder& encode,
                      std::vector<std::wstring>& madeParts, std::string& error, const PartLog* log = nullptr);

// Re-encodes a saved recording for the cap in one file at the transparent rate when the cap holds it (ReencodeToMp4Range,
// the file in `madeParts`, named `<run>_Enc<number>_<encoder>.mp4`), else in the fewest equal parts that each
// do (ReencodeSegments, `*segmented` set). Returns whether everything made fits.
bool ReencodeToMp4Segmented(const std::wstring& path, const Options& settings, std::vector<std::wstring>& madeParts,
                            std::string& error, bool* segmented = nullptr, IStream* memory = nullptr,
                            const PartLog* log = nullptr);

// Runs a queued re-encode of the history (history.hpp) on this thread, once its turn comes, at a lower priority; as its
// options say (reencodeDuringRun) it waits for or slows down to a race that is on. How it goes is in the history.
void RunJob(uint64_t job);
// Deletes what is left of the tries of `job`, a cancelled re-encode of `recording`.
void DeleteTries(const std::wstring& recording, uint64_t job);

// Finishes a PB recording on the thread it runs on: flushes `buffer`, names the file, fixes its headers and re-encodes
// it as `options` ask, then reports into `state` and the history (clip.source) and counts the save done. `background`: it
// runs on a thread of its own (not the capture thread's): then the re-encode runs as RunJob's do.
void SavePb(const std::shared_ptr<CaptureState>& state, Microsoft::WRL::ComPtr<BufferedStream> buffer, Clip clip,
            Options options, bool background = true);

}
