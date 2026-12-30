#pragma once

#include "buffered_stream.hpp"
#include "capture_check.hpp"
#include "capture_format_utils.hpp"
#include "native_capture.hpp"
#include "video_encoder.hpp"
#include "window_capture.hpp"

#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>

namespace recording {

// The recording thread's loop: takes commands from the game thread, polls the window capture and game audio, writes the
// constant-frame-rate slots to the encoder and saves or discards each attempt. Run() ends when `state->stop` is set (once
// the commands queued before it are done) or a step fails, and always cleans up before it returns.
class CaptureLoop {
public:
    explicit CaptureLoop(const std::shared_ptr<CaptureState>& state);
    CaptureLoop(const CaptureLoop&) = delete;
    CaptureLoop& operator=(const CaptureLoop&) = delete;

    void Run();

private:
    void setReady(bool ready);
    void prepare();
    void dropRecording();
    // Ends the attempt now (its temporary recording is deleted) and keeps the recorder running for the next one.
    void abandonAttempt(const std::string& error);
    bool isClip() const;                    // the player asked to keep the attempt under way (recording::RequestClip)
    bool holdClip(const std::string& why);
    // True, with the error to show, when the failure that was just thrown came from the buffer hitting its memory limit
    // (the disk could not keep up): that attempt ends and the recorder goes on.
    bool memoryLimitFailure(std::string& error);
    // False when the encoder is busy: the frame is dropped, never queued. `wait` gives a busy encoder a moment first.
    bool writeFrame(const Bytes& pixels, int64_t time, int64_t duration, bool wait = false);
    void noteDrop();
    void noteWritten();
    void checkKeepingUp(int64_t now);
    // Ends a step of the loop that began when the last one ended: the longest of a window tells what held it up.
    void endStep(const char* name);
    void checkDisk(int64_t now);
    void clearDrops();
    void readBack();
    bool applyPending();
    void rebuildWindow();
    // Recovery: any failure of the window capture ends here, and the capture is made again from nothing. A recording that
    // cannot keep up (`encoderBehind`) lowers the frame rate (or, once that is at its floor, the resolution) at once;
    // other failures do after several in a row.
    void captureFailed(const std::string& why, bool encoderBehind = false);
    void noteFailure();
    // Lowers the selected resolution to the next standard one (the recording is blocked until the next capture delivers
    // a frame at it), or, at the lowest, blocks with a status that says so.
    void lowerResolution();
    // Closes the encoder; the plugin is told to use another one when too many of them hang there.
    void closeEncoder();
    // Says that the loop is alive and what it does next, a call that may hang (`what` goes into the log if it does).
    void doing(const char* what);
    // Lowers the selected frame rate to the next standard one, or further down to the first at or under `most` (0: no such
    // limit; same blocking behavior as lowerResolution()); false, changing nothing, once the rate is already at its floor.
    bool lowerFramerate(unsigned attemptManaged);
    // Tries lowerFramerate() first; falls back to lowerResolution() once the rate can't go any lower.
    void lowerFramerateOrResolution(unsigned attemptManaged = 0);
    // Between attempts: carries out the step down an attempt that kept falling behind asked for (CaptureState::lowerNext).
    // True when it did, and the capture has to be rebuilt.
    bool lowerIfDue();
    void block(const std::string& status);
    void onFrame();
    void publish();

    const std::shared_ptr<CaptureState>& state;
    Clip active;
    std::unique_ptr<Runtime> runtime;
    std::shared_ptr<PyrowaveSession> pyrowave;      // open for as long as PyroWave is what records
    std::unique_ptr<Encoder> encoder;
    std::unique_ptr<WindowCapture> window;
    Microsoft::WRL::ComPtr<BufferedStream> buffer;
    Bytes held;
    bool spilling = false, haveHeld = false, newFrame = false;
    // Whether prepare()'s dummy encode (priming the codec/driver's caches) has already run for the current window
    // capture: only the first attempt needs it, so later ones in the same session begin close to instantly.
    bool warmed = false;
    bool accelerated = false;               // the buffer has been told to write its backlog out at full speed
    // Whether the attempt is keeping up, judged over windows of a few seconds: slots written, and slots that were dropped
    // or written late (a frame that arrived after its time, because the encoder held the loop up).
    int64_t windowStart = 0;
    uint64_t windowSlots = 0, windowBad = 0;
    int behindWindows = 0;                  // of those, how many in a row were behind
    unsigned managed = 0;                   // the frame rate the last of those came to
    int64_t stepAt = 0, longestStep = 0;
    const char* longestStepName = "";
    bool diskShort = false;                 // the drive may fill up: said once for the attempt
    bool degraded = false;                  // this attempt's video has dropped or repeated frames, and its audio glitches
    int64_t start = 0, retryAt = 0;
    int64_t cutAt = 0;                      // where a clip that can't be recorded any further ends (holdClip), 0: it goes on
    FrameGrid grid;
    HANDLE timer = nullptr;
    bool blocked = false;                   // no attempt can be recorded; `blockedStatus` says why
    std::string blockedStatus;
    int failures = 0, goodFrames = 0;       // in a row: failed captures, and frames since the last failure
    int64_t lastFrameAt = 0, lastBuildAt = 0, nextMemoryLogAt = 0, nextMemoryCheckAt = 0, nextDropLogAt = 0, nextDiskCheckAt = 0;
    uint64_t dropped = 0, droppedSinceLog = 0, writtenSinceLog = 0;  // frames not given to a busy encoder: this attempt, and since the last warning (with the frames given)
    bool behindFailure = false;             // the drops since the last warning were sustained: end the attempt as a failure
    bool gotFrame = false;                  // this window capture has delivered a frame
};

}
