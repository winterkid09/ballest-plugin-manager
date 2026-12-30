#include "input_overlay.hpp"
#include "playback_inlay.hpp"
#include "capture_loop.hpp"
#include "capture_check.hpp"
#include "common.hpp"
#include "capture_format_utils.hpp"
#include "game_audio.hpp"
#include "history.hpp"
#include "../log.hpp"
#include "reencode.hpp"

#include <windows.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace recording {
namespace {
// Times are in 100 ns units. A failed or silent capture is made again every 10 seconds.
constexpr int64_t kRetryInterval = 100000000, kStallTime = 100000000, kMemoryLogInterval = 600000000, kMemoryCheckInterval = 500000,
                  kDropLogInterval = 20000000;
// How long a Begin command may wait to be processed before the attempt it starts is given up on: generous, since the
// worker may still be busy finishing the previous attempt (see EndPending in recording.cpp, which can queue a Finish
// and a Begin together), and losing the whole attempt is worse than widening the run of duplicate frames at its start.
constexpr int64_t kBeginBudget = 10000000;
constexpr int64_t kDiskCheckInterval = 50000000;
constexpr int kFailuresBeforeFallback = 3, kStableFrames = 20;
// Dropping this many frames over a warning interval, and a quarter of all frames, is a recording that cannot keep up.
constexpr unsigned kSustainedDrops = 30;
// This many windows of checkKeepingUp in a row behind is no hiccup either: the next attempt is recorded at less.
constexpr int kBehindWindows = 2;
// With memory critically short, an attempt is only given up when the recorder itself still holds this much unwritten video.
constexpr uint64_t kHeldMemoryLimit = uint64_t{256} * 1048576;
// One that hangs while closing costs no run, only its memory on the graphics card: at this many, another encoder is better.
constexpr unsigned kMostLeftBehind = 4;
constexpr const char* kLowestStatus = "recording failed at lowest supported resolution";

// The graphics card or Windows failed to hand over a frame: the window capture has to be made again.
struct WindowLost { std::string message; };
// More missing frames than anyone would call a hiccup.
bool ManyDropped(uint64_t dropped, uint64_t frames) { return dropped * 50 > frames; }
std::string DroppedShare(uint64_t dropped, uint64_t frames) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f%%", frames ? 100.0 * static_cast<double>(dropped) / static_cast<double>(frames) : 0);
    return text;
}
}  // namespace

CaptureLoop::CaptureLoop(const std::shared_ptr<CaptureState>& state) : state(state) {
    // Wakes the loop for the next slot; high resolution (Windows 10 1803+) so a slot is not up to a millisecond late.
    timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
}

void CaptureLoop::doing(const char* what) {
    state->doing = what;
    ++state->beats;
}

void CaptureLoop::setReady(bool ready) {
    std::lock_guard lock(state->mutex);
    state->ready = ready;
}

void CaptureLoop::prepare() {
    setReady(false);
    if (!window->latest) return;
    state->slowStep = true;
    const auto create = [&] {
        // Encoded data in memory is capped (it spills to disk first); raw output is capped by its own queue limit.
        // reencodeMemory only prefers staying in memory: the stream itself can still spill (SetSpillPath below), so a
        // tight system falls back to disk instead of the attempt being given up on.
        const bool memoryOnly = false;
        const bool legacyRaw = state->options.rawOutput && !state->options.bufferBytes && !state->options.reencodeMemory;
        buffer.Attach(new BufferedStream(state->options.rawOutput ? 0 : state->options.bitrate / 4,
                                         legacyRaw ? uint64_t{64} * 1024 * 1024 : 0,
                                         state->options.bufferBytes ? state->options.bufferBytes
                                             : legacyRaw ? 0 : MemoryBufferLimit(state->options.bitrate, state->options.spillSeconds),
                                         memoryOnly));
        if (state->options.rawOutput) buffer->Accelerate();
        doing("opening the video encoder");
        if (!state->options.pyrowave) pyrowave.reset();
        encoder = std::make_unique<Encoder>(state->options, buffer.Get(), 0, SvtAv1Mode::Realtime, 44, false, &pyrowave);
    };
    create();
    if (!warmed) {
        // Prime readback and the selected codec's driver/worker caches in a disposable recording, once per window
        // capture (the same driver/codec state serves every attempt after the first: redoing this dummy encode for
        // each one would make a quick restart's new attempt begin too late, past the budget Run() gives a Begin
        // command). Never put pre-roll pictures or their timestamps in a real attempt; inter-frame codecs need a
        // fresh stream afterward.
        const int64_t before = CaptureClock();
        doing("copying a frame from the graphics card");
        window->Pixels(encoder->FullRange(), encoder->TenBit(), held);
        if (encoder->TenBit() && held.size() == static_cast<size_t>(state->options.width) * state->options.height * 3 / 2)
            held = WidenTo10Bit(held, encoder->FullRange());
        const unsigned warmFrames = state->options.rawOutput ? 1 : 3;
        for (unsigned i = 0; i < warmFrames; ++i)
            Require(writeFrame(held, static_cast<int64_t>(i) * 10000000 / state->options.fps,
                               10000000 / state->options.fps, true), "warm up the capture encoder");
        doing("finishing a video in the video encoder");
        encoder->Finish();
        dropRecording();
        create();
        warmed = true;
        hostlog::Write("info", "recorder", "Encoder ready for the next attempt (warmed up in " +
                                               std::to_string((CaptureClock() - before) / 10000) + " ms)");
    }
    setReady(true);
}

void CaptureLoop::closeEncoder() {
    doing("closing the video encoder");
    const unsigned before = EncodersLeftBehind();
    encoder.reset();
    const unsigned after = EncodersLeftBehind();
    if (after <= before || after < kMostLeftBehind) return;
    std::lock_guard lock(state->mutex);
    state->frozenEncoder = EncoderKey(state->options);
}

void CaptureLoop::dropRecording() {
    closeEncoder();
    if (buffer) {
        doing("deleting a discarded video");
        Check(buffer->Discard(), "discard temporary recording");
        buffer.Reset();
    }
    haveHeld = false;
    held.clear();
    clearDrops();
}

void CaptureLoop::clearDrops() {
    behindFailure = false;
    droppedSinceLog = writtenSinceLog = 0;
    windowStart = 0;
    windowSlots = windowBad = 0;
    behindWindows = 0;
    longestStep = 0;
    stepAt = CaptureClock();
    degraded = false;
}

void CaptureLoop::noteWritten() {
    ++writtenSinceLog;
    ++windowSlots;
}

void CaptureLoop::endStep(const char* name) {
    const int64_t now = CaptureClock();
    if (now - stepAt > longestStep) {
        longestStep = now - stepAt;
        longestStepName = name;
    }
    stepAt = now;
}

// A quarter or more of the slots dropped or written late over a few seconds means the video has repeated frames and the
// audio, polled once per loop, glitches: the attempt is recorded, but not cleanly. Once seen, it stays so for the attempt.
// When it goes on, the attempt is still kept but the next one gets a lower frame rate or resolution. This is the only step
// down for recordings to MKV: their encoders work inside writeFrame, so they are never Busy() and only miss slots.
void CaptureLoop::checkKeepingUp(int64_t now) {
    constexpr int64_t kWindow = 20000000;
    constexpr uint64_t kMinimumBad = 3;
    if (windowStart == 0) windowStart = now;
    if (now - windowStart < kWindow) return;
    const bool behind = windowBad >= kMinimumBad && windowBad * 4 >= windowSlots;
    const uint64_t bad = windowBad, slots = windowSlots;
    const double seconds = static_cast<double>(now - windowStart) / 10000000;
    const std::string cause = "The longest hold-up was " + std::to_string(longestStep / 10000) + " ms, " + longestStepName;
    windowStart = now;
    windowSlots = windowBad = 0;
    longestStep = 0;
    behindWindows = behind ? behindWindows + 1 : 0;
    if (behindWindows == kBehindWindows) {
        managed = static_cast<unsigned>(static_cast<double>(slots - bad) / seconds);
        std::lock_guard lock(state->mutex);
        unsigned width = 0, height = 0, fps = 0;
        state->lowerNext = NextLowerFramerate(state->options.fps, fps) ||
                           NextLowerResolution(state->options.width, state->options.height, width, height);
    }
    if (!behind || degraded) return;
    degraded = true;
    const std::string note = "The recorder cannot keep up (" + std::to_string(bad) + " of " + std::to_string(slots) +
                             " frames dropped or late); this video will be less smooth and its sound may glitch. "
                             "Lower the recording resolution, frame rate or video bitrate";
    hostlog::Write("warn", "recorder", note + ". " + cause);
    std::lock_guard lock(state->mutex);
    state->error = state->loggedError = note;
    state->recordingNote = note;
}

// Warns, once for the attempt, when the drive the recordings go to would be full with twice this recording's size.
void CaptureLoop::checkDisk(int64_t now) {
    if (diskShort || now < nextDiskCheckAt) return;
    nextDiskCheckAt = now + kDiskCheckInterval;
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(state->options.directory.c_str(), &available, nullptr, nullptr)) return;
    const double rate = static_cast<double>(state->options.bitrate) + state->options.audioBitrate;
    const double elapsed = static_cast<double>(now - start) / 10000000;
    if (!DiskShort(available.QuadPart, buffer->FlushedBytes(), rate, active.expected, elapsed)) return;
    diskShort = true;
    const double length = std::max(active.expected, elapsed);
    const std::string note = "The drive for recordings is low on space: " + SizeText(uint64_t{available.QuadPart}) +
                             " free, and this recording may take " +
                             SizeText(rate / 8 * length) + " (" +
                             std::to_string(static_cast<unsigned>(length)) + " s)";
    hostlog::Write("warn", "recorder", note);
    std::lock_guard lock(state->mutex);
    state->error = state->loggedError = note;
    state->recordingNote = note;
}

bool CaptureLoop::isClip() const { return active.id && state->clipId == active.id; }

// The attempt can't be recorded any further. A clip (recording::RequestClip) is never thrown away: nothing is added to it from
// here on, and the game thread is told to end it, which saves what there is. False for any other attempt.
bool CaptureLoop::holdClip(const std::string& why) {
    if (!isClip()) return false;
    if (cutAt) return true;
    cutAt = CaptureClock();
    std::lock_guard lock(state->mutex);
    state->cutShort = why;
    return true;
}

void CaptureLoop::abandonAttempt(const std::string& error) {
    dropRecording();
    active = {};
    std::lock_guard lock(state->mutex);
    state->recording = false;
    state->error = error;
    state->attemptLost = true;
}

bool CaptureLoop::memoryLimitFailure(std::string& error) {
    if (!buffer || !buffer->MemoryLimitExceeded()) return false;
    const uint64_t limit = state->options.bufferBytes ? state->options.bufferBytes
        : MemoryBufferLimit(state->options.bitrate, state->options.spillSeconds);
    // Reached whether or not reencodeMemory prefers staying in memory: by this point the attempt was already
    // spilling (its own fallback, or this very call's), and the disk still could not keep up.
    error = "recording stopped because the disk could not keep up with the video (the " +
            std::to_string(limit >> 20) + " MB memory buffer filled up)";
    return true;
}

void CaptureLoop::noteDrop() {
    ++dropped;
    ++droppedSinceLog;
    ++windowSlots;
    ++windowBad;
    const int64_t now = CaptureClock();
    if (now < nextDropLogAt) return;
    nextDropLogAt = now + kDropLogInterval;
    hostlog::Write("warn", "recorder", "The recorder cannot keep up: " + std::to_string(droppedSinceLog) +
                                           " frame(s) dropped since the last warning, " + std::to_string(dropped) +
                                           " in this attempt. Lower the recording resolution, frame rate or video bitrate");
    // Dropping a quarter or more of the frames over a whole warning interval is the recording failing, not a hiccup:
    // where there is a lower resolution to go to, the loop ends this attempt as a failure that lowers the selected one.
    // At the lowest the attempt goes on.
    unsigned lowerWidth = 0, lowerHeight = 0;
    if (droppedSinceLog >= kSustainedDrops && droppedSinceLog * 4 >= droppedSinceLog + writtenSinceLog &&
        NextLowerResolution(state->options.width, state->options.height, lowerWidth, lowerHeight))
        behindFailure = true;
    droppedSinceLog = writtenSinceLog = 0;
}

bool CaptureLoop::writeFrame(const Bytes& pixels, int64_t time, int64_t duration, bool wait) {
    // At most the frame in hand waits for the encoder; a busy encoder never gets a second one queued behind it.
    for (int tries = 0; wait && tries < 2000 && encoder->Busy(); ++tries) Sleep(1);
    if (encoder->Busy()) {
        noteDrop();
        return false;
    }
    doing("handing a frame to the video encoder");
    if (active.id && state->rawFrameSink)
        Require(state->rawFrameSink(pixels.data(), pixels.size()), "write raw reference video frame");
    encoder->Frame(pixels, time, duration);
    endStep("handing a frame to the encoder");
    noteWritten();
    return true;
}

// The GPU-to-CPU readback, done once per slot that has a new frame rather than for every frame Windows sends.
void CaptureLoop::readBack() {
    doing("copying a frame from the graphics card");
    try {
        window->Pixels(encoder->FullRange(), encoder->TenBit(), held);
    } catch (const Failure& failure) {
        throw WindowLost{failure.message};
    }
    endStep("copying a frame from the graphics card");
    // Only if the graphics card could not output P010: widen once per new frame, not for every repeated slot.
    if (encoder->TenBit() && held.size() == static_cast<size_t>(state->options.width) * state->options.height * 3 / 2)
        held = WidenTo10Bit(held, encoder->FullRange());
    const int64_t shownAt = window->latestAt ? window->latestAt : CaptureClock();
    if (const auto overlay = state->inputOverlay ? state->inputOverlay->At(shownAt) : nullptr)
        inputoverlay::Draw(held, state->options.width, state->options.height, encoder->FullRange(), *overlay);
    playback::TheInlay().Draw(held, state->options.width, state->options.height, encoder->FullRange(), shownAt);
    haveHeld = true;
    newFrame = false;
}

// Settings that came in during an attempt wait for it to end; true when the capture itself has to be rebuilt.
bool CaptureLoop::applyPending() {
    std::optional<Options> next;
    bool rebuild = false;
    {
        std::lock_guard lock(state->mutex);
        if (!state->pending || !state->commands.empty()) return false;
        next.swap(state->pending);
        const Options& old = state->options;
        rebuild = old.window != next->window || old.width != next->width || old.height != next->height ||
                  old.fps != next->fps;
        state->ready = false;
        state->options = *next;
    }
    hostlog::Write("info", "recorder", "New settings from the next attempt on: " + DescribeRecording(*next));
    dropRecording();
    warmed = false;  // new settings (codec, hardware, bitrate, ...) may need their own driver/codec priming
    return rebuild;
}

// A game resolution change or a failed rebuild leaves no window capture; it is retried every 10 seconds.
void CaptureLoop::rebuildWindow() {
    setReady(false);
    state->slowStep = true;
    doing("closing the capture of the game window");
    window.reset();
    doing("opening the capture of the game window");
    warmed = false;  // a new window capture's readback is not primed yet
    newFrame = gotFrame = false;
    lastBuildAt = lastFrameAt = CaptureClock();
    try {
        window = std::make_unique<WindowCapture>(state->options);
    } catch (const Failure& failure) {
        {
            std::lock_guard lock(state->mutex);
            state->error = failure.message + " (retrying)";
        }
        retryAt = CaptureClock() + kRetryInterval;
        noteFailure();
    }
}

// The window capture is destroyed whole (its frame signal, held frame and size with it) and built again by the same
// path as any rebuild, no sooner than 10 seconds after the last build.
void CaptureLoop::captureFailed(const std::string& why, bool encoderBehind) {
    const bool clip = holdClip(why), lost = active.id != 0 && !clip;
    if (lost) {
        dropRecording();
        active = {};
    }
    {
        std::lock_guard lock(state->mutex);
        if (lost) {
            state->recording = false;
            state->attemptLost = true;
        }
        state->error = why + (lost ? "; the current run is not being recorded" : " (retrying)");
    }
    doing("closing the capture of the game window");
    window.reset();
    newFrame = gotFrame = false;
    retryAt = std::max(CaptureClock(), lastBuildAt + kRetryInterval);
    if (clip) return;                   // (a step down would drop it)
    if (encoderBehind) lowerFramerateOrResolution();
    else noteFailure();
}

void CaptureLoop::block(const std::string& status) {
    if (!blocked) hostlog::Write("warn", "recorder", status + "; trying again every 10 seconds");
    blocked = true;
    blockedStatus = status;
}

// The recording could not be kept at this size: the next standard size down becomes the selected one for good (the
// plugin that owns the recorder is told to show and store it), and the capture is made again at it right away. Nothing
// raises it again by itself.
void CaptureLoop::lowerResolution() {
    unsigned width = 0, height = 0;
    {
        std::lock_guard lock(state->mutex);
        state->lowerNext = false;
        Options& options = state->options;
        if (!NextLowerResolution(options.width, options.height, width, height)) {
            width = 0;
        } else {
            state->lowered = CaptureState::LoweredSize{options.width, options.height, width, height};
            // A setting waiting for the next attempt that still has the old size takes the new one.
            if (state->pending && state->pending->width == options.width && state->pending->height == options.height) {
                state->pending->width = width;
                state->pending->height = height;
            }
            options.width = width;
            options.height = height;
            state->ready = false;
        }
    }
    failures = goodFrames = 0;
    if (!width) {
        block(kLowestStatus);
        return;
    }
    dropRecording();
    blocked = true;
    blockedStatus = "recording failed; lowering selected resolution to " + std::to_string(width) + "x" +
                    std::to_string(height);
    retryAt = CaptureClock();
    hostlog::Write("warn", "recorder", "The recorder could not keep up: the recording resolution is now " +
                                           std::to_string(width) + "x" + std::to_string(height));
}

// The recording could not keep up at this frame rate: the next standard rate down becomes the selected one for good
// (the plugin that owns the recorder is told to show and store it), and the capture is made again at it right away.
// `attemptManaged` is what the last attempt came to (LowerFramerateAfter), 0 when that says nothing.
// Returns false, changing nothing, once the rate is already at its floor (60): the caller falls through to
// lowerResolution() instead. Nothing raises the rate again by itself.
bool CaptureLoop::lowerFramerate(unsigned attemptManaged) {
    unsigned fps = 0;
    {
        std::lock_guard lock(state->mutex);
        Options& options = state->options;
        if (!LowerFramerateAfter(options.fps, attemptManaged, fps)) return false;
        state->lowerNext = false;
        state->loweredFps = CaptureState::LoweredFps{options.fps, fps};
        // A setting waiting for the next attempt that still has the old rate takes the new one.
        if (state->pending && state->pending->fps == options.fps) state->pending->fps = fps;
        options.fps = fps;
        state->ready = false;
    }
    failures = goodFrames = 0;
    dropRecording();
    blocked = true;
    blockedStatus = "recording failed; lowering selected frame rate to " + std::to_string(fps) + " fps";
    retryAt = CaptureClock();
    hostlog::Write("warn", "recorder",
                   "The recorder could not keep up: the recording frame rate is now " + std::to_string(fps) + " fps");
    return true;
}

// The recorder cannot keep up: try the frame rates down the fixed ladder first, and only fall back to
// lowering the resolution once the rate is already at its floor.
void CaptureLoop::lowerFramerateOrResolution(unsigned attemptManaged) {
    if (!lowerFramerate(attemptManaged)) lowerResolution();
}

bool CaptureLoop::lowerIfDue() {
    {
        std::lock_guard lock(state->mutex);
        if (!state->lowerNext || !state->commands.empty()) return false;
        const Options& old = state->options;
        // Settings changed since then may be the cure: they are tried as they are first.
        if (const auto& next = state->pending; next && (next->width != old.width || next->height != old.height ||
                                                        next->fps != old.fps || next->pyrowave != old.pyrowave ||
                                                        next->codec != old.codec)) {
            state->lowerNext = false;
            return false;
        }
    }
    lowerFramerateOrResolution(managed);
    return true;
}

// Several failed captures in a row lower the selected frame rate or resolution too; at the lowest of both the
// recording stays blocked.
void CaptureLoop::noteFailure() {
    ++failures;
    goodFrames = 0;
    if (failures >= kFailuresBeforeFallback) lowerFramerateOrResolution();
}

void CaptureLoop::onFrame() {
    lastFrameAt = CaptureClock();
    gotFrame = true;
    ++goodFrames;
    // A failure is forgotten only once the capture has held for the stable frames, so failures that each follow a few
    // frames still add up.
    if (goodFrames >= kStableFrames) failures = 0;
    if (blocked) {
        blocked = false;
        hostlog::Write("info", "recorder", "The game window can be captured again");
    }
}

void CaptureLoop::publish() {
    const bool capturing = active.id != 0 && window && window->latest && failures == 0 && !blocked;
    std::lock_guard lock(state->mutex);
    state->recordingReady = true;
    state->recordingActive = capturing;
    state->recordingBlocked = blocked;
    state->recordingStatus = blocked ? blockedStatus : "";
    state->recordingDegraded = (degraded || diskShort) && active.id != 0;
    if (!state->recordingDegraded) state->recordingNote.clear();
}

void CaptureLoop::Run() {
    try {
        Require(timer != nullptr, "create recording timer");
        runtime = std::make_unique<Runtime>();
        rebuildWindow();
        doing("opening the game's sound");
        GameAudio audio;
        MEMORYSTATUSEX memory{};       // as last read (nextMemoryCheckAt)
        if (window) prepare();
        for (;;) {
            // Read before the commands are taken: whatever was queued before the stop (the Finish of a PB being kept, when
            // the player leaves the map) is still carried out below.
            const bool stopping = state->stop;
            const int64_t loopStart = CaptureClock();
            doing("between two frames");
            state->slowStep = false;
            endStep("waiting for its turn on the processor");   // (it asks for 5 ms at most)
            std::deque<Command> commands;
            {
                std::lock_guard lock(state->mutex);
                commands.swap(state->commands);
            }
            for (const auto& command : commands) {
                if (command.kind == Command::Begin) {
                    if (stopping) continue;
                    if (active.id) dropRecording();
                    // If the previous attempt's Finish and this Begin land in the same command batch (a quick
                    // back-to-back restart), the encoder was just torn down and prepare() has to build a fresh one
                    // here, synchronously, before window->Poll() can run again: creating a video encoder session
                    // (format negotiation, driver/session startup) is a real, roughly fixed stretch of wall-clock
                    // time (measured ~150-200 ms on hardware HEVC and PyroWave alike), not a per-frame cost. Starting
                    // the clip's clock at the stale pre-stall `command.at` would make every slot since then look
                    // "late", and the grid's catch-up logic would fill that gap by repeating the single frame
                    // readBack() grabs once polling resumes - a run of duplicate frames (or, once dropped instead of
                    // repeated, a gap in the recording's own timestamps) followed by a jump to whatever the window
                    // capture's small frame pool coalesced down to while nothing was polling it. Re-stamping `start`
                    // to a fresh clock reading taken right after the encoder is actually ready avoids all of that:
                    // the clip simply starts a bit later than the engine's phase change, same trade-off the budget
                    // below already accepts, instead of starting on time with a corrupted beginning.
                    const bool neededPrepare = !encoder && window;
                    if (neededPrepare) prepare();
                    // A generous budget: the worker may still be finishing the previous attempt (or, the first time,
                    // warming the encoder) when this one begins, and giving up on it is far worse than a slightly
                    // longer run of duplicate frames at the start of the clip.
                    if (!encoder || !window || CaptureClock() - command.at >= kBeginBudget) {
                        std::lock_guard lock(state->mutex);
                        state->error = "Recorder initialized too late; the current run is not being recorded";
                        state->attemptLost = true;
                        active = {};
                        continue;
                    }
                    active = command.clip;
                    cutAt = 0;
                    spilling = haveHeld = false;
                    accelerated = false;
                    dropped = droppedSinceLog = 0;
                    nextDropLogAt = 0;
                    clearDrops();
                    diskShort = false;
                    nextDiskCheckAt = 0;
                    start = neededPrepare ? CaptureClock() : command.at;
                    grid.Reset(state->options.fps, 0);
                    // Always set, even when reencodeMemory prefers to stay in memory: it is where MakeRoom's own
                    // automatic spill (and the memory-pressure fallback below) write to if it comes to that.
                    buffer->SetSpillPath(active.path);
                    encoder->Start(start);
                    hostlog::Write("info", "recorder", "Recording started, " + std::to_string((CaptureClock() - command.at) / 10000) + " ms after the attempt began");
                    if (state->options.rawOutput && !state->options.bufferBytes && !state->options.reencodeMemory) {
                        Check(buffer->Spill(active.path), "create raw recording");
                        spilling = true;
                    }
                    std::lock_guard lock(state->mutex);
                    state->recording = true;
                } else if (command.kind == Command::Finish) {
                    // However this one ends: from then on the history says whether the run is saved.
                    struct Finished {
                        CaptureState& state;
                        bool pb;
                        ~Finished() {
                            if (!pb) return;
                            std::lock_guard lock(state.mutex);
                            --state.finishing;
                        }
                    } const finished{*state, command.pb};
                    if (!encoder || active.id != command.clip.id) continue;
                    const int64_t endedAt = cutAt ? std::min(cutAt, command.at) : command.at;
                    // (every slot of the grid up to now has a frame or was left out)
                    const uint64_t frames = grid.slot, missing = std::min<uint64_t>(frames, dropped);
                    hostlog::Write(ManyDropped(missing, frames) ? "warn" : "info", "recorder", "Recording ended: " + LengthText(std::max<int64_t>(0, endedAt - start)) + ", " +
                                                           std::to_string(frames - missing) + " frames, " + std::to_string(missing) + " dropped" +
                                                           (missing ? " (" + DroppedShare(missing, frames) + "), " : ", ") +
                                                           SizeText(uint64_t{buffer->MemoryBytes() + buffer->FlushedBytes()}) +
                                                           (command.pb ? "; saving it" : "; discarding it"));
                    if (command.pb && !haveHeld) {
                        std::lock_guard lock(state->mutex);
                        state->error = "The game drew no frames during the attempt; the PB was not saved";
                        state->attemptLost = true;
                    } else if (command.pb) {
                        state->slowStep = true;
                        // The last frame is held until the attempt ends, on the same grid as the rest.
                        if (newFrame && window && window->latest && !cutAt) {
                            try {
                                readBack();
                            } catch (const WindowLost& lost) {
                                captureFailed(lost.message);
                                continue;
                            }
                        }
                        const int64_t end = endedAt - start;
                        try {
                            do {
                                writeFrame(held, grid.Time(), grid.Duration(), true);
                                ++grid.slot;
                            } while (grid.Time() < end);
                            buffer->Accelerate();
                            doing("finishing a video in the video encoder");
                            encoder->Finish();
                        } catch (const Failure&) {
                            std::string error;
                            if (!memoryLimitFailure(error)) throw;
                            abandonAttempt(error);
                            std::lock_guard lock(state->mutex);
                            state->ready = false;
                            continue;
                        }
                        closeEncoder();
                        // A memory-pressure fallback mid-attempt already has this one spilling to disk (spilling is
                        // true however that started: MakeRoom's own automatic spill, or the pressure check below);
                        // treat it like any other recording from here on (saved and re-encoded from the file).
                        Options saveOptions = state->options;
                        if (spilling) saveOptions.reencodeMemory = false;
                        if (!saveOptions.reencodeMemory) Check(buffer->Spill(active.path), "create PB recording");
                        Clip kept = command.clip;
                        kept.frames = frames;
                        kept.dropped = missing;
                        if (kept.clockAt) kept.countdown = std::max<int64_t>(0, kept.clockAt - start);
                        kept.source = history::AddSource(state->plugin, kept, saveOptions);
                        ++state->saves;
                        try {
                            std::thread(SavePb, state, buffer, kept, saveOptions, true).detach();
                        } catch (const std::system_error&) {
                            {
                                std::lock_guard lock(state->mutex);
                                state->error = "Could not start background PB save; recording may pause while it saves";
                            }
                            state->watched = false;     // a whole re-encode, on this thread
                            SavePb(state, buffer, kept, saveOptions, false);
                            state->watched = true;
                        }
                        buffer.Reset();
                    }
                    dropRecording();
                    active = {};
                    std::lock_guard lock(state->mutex);
                    state->recording = state->ready = false;
                    state->cutShort.clear();
                    cutAt = 0;
                }
            }
            if (stopping) break;
            if (window && window->resized && active.id && !holdClip("The game resolution changed during the attempt")) {
                dropRecording();
                active = {};
                std::lock_guard lock(state->mutex);
                state->recording = false;
                state->error = "The game resolution changed during the attempt; the current run is not being recorded";
                state->attemptLost = true;
            }
            if (!active.id) {
                const bool lowered = lowerIfDue();
                const bool changed = applyPending() || lowered;
                if (changed || (window && window->resized) || (!window && CaptureClock() >= retryAt)) rebuildWindow();
                if (!encoder && window && !state->stop) prepare();
                else if (encoder && window) setReady(true);
            }
            if (window) {
                try {
                    doing("taking the game's newest frame");
                    if (window->Poll()) {
                        newFrame = true;
                        onFrame();
                    }
                } catch (const Failure& failure) {
                    captureFailed(failure.message);
                }
            }
            if (window) {
                const int64_t now = CaptureClock();
                if (IsIconic(state->options.window)) lastFrameAt = now;   // a minimized game draws nothing
                // Silence is a stall once a frame has come, or while recovering (a capture made again that never
                // delivers); a first capture that has not yet delivered is not one.
                const bool watching = gotFrame || failures > 0 || blocked;
                if (watching && now - lastFrameAt >= kStallTime) captureFailed("Game-window capture produced no frames");
            }
            endStep("taking the game's newest frame");
            doing("taking the game's sound");
            for (auto& chunk : audio.Poll()) if (active.id && !cutAt) encoder->Audio(std::move(chunk));
            endStep("taking the game's sound");
            if (active.id && window && !cutAt) {
                if (!spilling) spilling = buffer->Spilling();
                const int64_t checkedAt = CaptureClock();
                if (checkedAt >= nextMemoryCheckAt) {      // often enough: a recording takes a few MB between two checks
                    nextMemoryCheckAt = checkedAt + kMemoryCheckInterval;
                    memory.dwLength = sizeof memory;
                    Require(GlobalMemoryStatusEx(&memory) != FALSE, "could not inspect system memory");
                }
                const bool exhausted = MemoryExhausted(memory.ullAvailPhys, memory.dwMemoryLoad);
                // Short of memory: the video held in memory is written to disk at once, and the attempt goes on.
                const bool low = !exhausted && MemoryLow(memory.ullAvailPhys, memory.dwMemoryLoad);
                if (checkedAt >= nextMemoryLogAt) {
                    nextMemoryLogAt = checkedAt + kMemoryLogInterval;
                    hostlog::Write(exhausted || low ? "warn" : "info", "recorder",
                                   "Memory: " + SizeText(uint64_t{memory.ullAvailPhys}) + " of " + SizeText(uint64_t{memory.ullTotalPhys}) +
                                       " free (" + std::to_string(memory.dwMemoryLoad) + "% in use); this recording holds " +
                                       SizeText(uint64_t{buffer->MemoryBytes()}) +
                                       (spilling ? ", with " + SizeText(uint64_t{buffer->FlushedBytes()}) + " already on disk" : "") +
                                       (dropped ? "; " + std::to_string(dropped) + " frame(s) dropped" : ""));
                }
                if (exhausted && spilling && buffer->MemoryBytes() >= kHeldMemoryLimit) {
                    // Only reached when the disk cannot empty the memory this recording holds; only this attempt ends.
                    const std::string why = "recording stopped because the computer is low on physical memory (" +
                                            std::to_string(memory.ullAvailPhys >> 20) + " MB free)";
                    if (!holdClip(why)) abandonAttempt(why);
                } else try {
                    const int64_t now = checkedAt;
                    Check(buffer->Status(), "write temporary recording");
                    const bool pressure = exhausted || low;
                    const bool limitReached = state->options.bufferBytes
                        ? buffer->MemoryBytes() >= state->options.bufferBytes
                        : ShouldSpill(memory.dwMemoryLoad, now - start, state->options.spillSeconds);
                    // reencodeMemory prefers to stay in memory, so it skips the softer limitReached trigger (a plain
                    // duration/size heuristic); real system memory pressure still falls back to disk instead of the
                    // attempt being given up on (kHeldMemoryLimit above is the only thing that still ends it).
                    if (!spilling && (state->options.reencodeMemory ? pressure : (pressure || limitReached))) {
                        if (state->options.reencodeMemory)
                            hostlog::Write("warn", "recorder", "Memory is running low: the rest of this attempt goes to disk instead of memory (" +
                                           std::to_string(buffer->MemoryBytes() >> 20) +
                                           " MB held so far)");
                        Check(buffer->Spill(active.path), "create temporary recording");
                        spilling = true;
                    }
                    if (pressure && !accelerated) {
                        buffer->Accelerate();
                        accelerated = true;
                        hostlog::Write("warn", "recorder", "Memory is running low: writing the video held in memory to disk now (" +
                                                               std::to_string(buffer->MemoryBytes() >> 20) + " MB)");
                    }
                    // Constant frame rate: the frame rate is a ceiling, so a slot goes in every interval and shows the
                    // newest frame drawn before it (a frame the game has not redrawn repeats). Slots never run ahead of
                    // the clock. A slot with no new frame yet waits up to half an interval for one: a game drawing at the
                    // recording rate has frames landing right at slot boundaries, and would otherwise alternate repeated
                    // and skipped frames.
                    const int64_t elapsed = now - start;
                    endStep("checking the memory");
                    if (!haveHeld && window->latest && elapsed >= grid.Time()) readBack();
                    if (haveHeld) {
                        while (elapsed >= grid.At(grid.slot + 1)) {
                            // The slot's whole interval has passed: the loop was held up. It is left out, which shows the
                            // picture before it a little longer (a re-encode fills it in). Encoding that picture again
                            // would take as long as a new one: an encoder too slow for the rate then fell further behind
                            // every time around, and the video stood still.
                            ++dropped;
                            ++windowSlots;
                            ++windowBad;
                            ++grid.slot;
                        }
                        const bool fresh = newFrame && window->latest;
                        if (elapsed >= grid.Time() && (fresh || elapsed >= grid.Time() + grid.Duration() / 2)) {
                            // A busy encoder skips the slot: no new readback, so no frame waits behind the old one.
                            if (fresh && !encoder->Busy()) readBack();
                            writeFrame(held, grid.Time(), grid.Duration());
                            ++grid.slot;
                        }
                    }
                    checkKeepingUp(CaptureClock());
                    checkDisk(CaptureClock());
                    endStep("checking the drive");
                    // (a clip goes on however rough it gets; the next attempt is lowered as after any that fell behind)
                    if (isClip()) behindFailure = false;
                    if (behindFailure)
                        captureFailed("recording cannot keep up; lower the resolution, frame rate or video bitrate", true);
                    else if (!window->latest && elapsed >= 20000000)
                        captureFailed("Game-window capture produced no frames");
                    else if (CaptureClock() - loopStart >= 30000000 && !isClip())
                        captureFailed("recording cannot keep up; lower the resolution, frame rate or video bitrate", true);
                } catch (const WindowLost& lost) {
                    captureFailed(lost.message);
                } catch (const Failure&) {
                    // The disk could not empty the memory buffer in time: this attempt ends, the recorder goes on.
                    std::string error;
                    if (!memoryLimitFailure(error)) throw;
                    abandonAttempt(error);
                }
            }
            publish();
            // Sleep until Windows sends a frame or the slot (or its wait for a frame) is due; at most 5 ms, for audio
            // (a 20 ms buffer) and commands.
            int64_t wait = 50000;
            if (active.id && window && haveHeld && !cutAt) {
                const int64_t due = grid.Time() + (CaptureClock() - start >= grid.Time() ? grid.Duration() / 2 : 0);
                wait = std::min(wait, start + due - CaptureClock());
            }
            if (wait > 0) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait;
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                const HANDLE wake[2] = {timer, window ? window->arrived->event : timer};
                WaitForMultipleObjects(window ? 2 : 1, wake, FALSE, 100);
            }
        }
    } catch (const Failure& failure) {
        std::lock_guard lock(state->mutex);
        state->error = failure.message;
    } catch (const std::bad_alloc&) {
        std::lock_guard lock(state->mutex);
        state->error = "Recording ran out of memory";
    }
    encoder.reset();
    pyrowave.reset();
    if (timer) CloseHandle(timer);
    // Cleanup is also run on plugin errors/unload, not just its OnDisabled callback.
    {
        std::lock_guard lock(state->mutex);
        state->ready = state->recording = false;
        state->recordingReady = state->recordingActive = false;
    }
    if (buffer) {
        const HRESULT discarded = buffer->Discard();
        if (FAILED(discarded)) {
            std::lock_guard lock(state->mutex);
            state->error += "; could not delete temporary recording";
        }
    }
    state->finished = true;
}

}
