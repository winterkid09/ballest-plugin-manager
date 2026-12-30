#pragma once

#include "capture_format_utils.hpp"
#include "game_audio.hpp"
#include "native_capture.hpp"
#include "svt_av1.hpp"

#include <mfobjects.h>
#include <mftransform.h>
#include <objidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace recording {

// One way of writing a recording: raw NV12 or SVT-AV1 or a Media Foundation encoder into MKV, SVT-AV1 or a Media
// Foundation encoder into MP4. Every implementation takes frames on the constant frame grid and game audio, and writes
// the container to the IStream it was made with. Methods throw Failure.
struct IVideoEncoder {
    virtual ~IVideoEncoder() = default;
    // Sets the capture-clock time of the recording's first frame; game audio before it is dropped.
    virtual void Start(int64_t start) = 0;
    // A frame shown from `time` for `duration` (100 ns). NV12 or P010 pixels; they are converted if the encoder took
    // the other.
    virtual void Frame(const Bytes& pixels, int64_t time, int64_t duration) = 0;
    // The frame for `time` was encoded before (Options::kept): Frame puts that one in the file, whatever pixels it is given.
    virtual bool Has(int64_t) { return false; }
    // True while the encoder holds as many frames as it should (a graphics card's encoder behind a slow queue): a frame
    // given now would only wait in memory, so the caller drops it. Encoders whose Frame blocks never are.
    virtual bool Busy() { return false; }
    // A race is on (true) or over: a software encoder that was given a thread limit moves out of the game's way or comes
    // back, and this says so (true). The others do nothing and return false: their caller must slow them down itself.
    virtual bool Background(bool) { return false; }
    virtual void Audio(AudioChunk chunk) = 0;
    virtual void Finish() = 0;
    // The picture format the encoder took (see PictureFormats).
    virtual bool FullRange() const = 0;
    virtual bool TenBit() const = 0;
};

// Each factory opens the encoder and throws Failure when it cannot.
std::unique_ptr<IVideoEncoder> MakeRawNv12Encoder(const Options& options, IStream* stream, int64_t start);
// PyroWave open on the graphics card. Closing and opening it destroys and makes a Vulkan device (70 ms measured on an
// RX 7900 XTX, about 100 ms with the game running), so a recorder that makes one recording after another keeps it.
class PyrowaveSession;
std::unique_ptr<IVideoEncoder> MakePyrowaveEncoder(const Options& options, IStream* stream, int64_t start,
                                                   std::shared_ptr<PyrowaveSession>* kept = nullptr);
class PyrowaveDecoder {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    PyrowaveDecoder(unsigned width, unsigned height);
    ~PyrowaveDecoder();
    PyrowaveDecoder(const PyrowaveDecoder&) = delete;
    PyrowaveDecoder& operator=(const PyrowaveDecoder&) = delete;
    Bytes Decode(const std::vector<Bytes>& packets);
};
// SVT-AV1 (options.codec must be AV1) at 10-bit full range, into the MKV or (passed through as is) the MP4 writer.
// Returns null, with `error` saying why, if SVT-AV1 refused the settings or its sequence header.
std::unique_ptr<IVideoEncoder> MakeSvtAv1Encoder(const Options& options, IStream* stream, int64_t start,
                                                 SvtAv1Mode mode, unsigned crf, std::string& error);
// A Media Foundation encoder driven directly (hardware, or Windows' H.264) into the MKV.
// Graphics card encoders that hang while closing and were left behind. Each keeps its memory on the card.
unsigned EncodersLeftBehind();
std::unique_ptr<IVideoEncoder> MakeMfMkvEncoder(const Options& options, IStream* stream, int64_t start);
// A Media Foundation encoder inside the MP4 sink writer.
std::unique_ptr<IVideoEncoder> MakeMfMp4Encoder(const Options& options, IStream* stream, int64_t start,
                                                bool offlineReencode);
// Thrown by Encoder's constructor (offlineReencode only) when the chosen re-encoder could not actually be started
// after all, despite having passed ResolveReencoder's own probe: distinguished from Failure so a caller can fall back
// to the next rung of the fixed re-encoder ladder below instead of giving up outright (see reencode.cpp). Any other
// Failure (bad input, disk, memory...) is never retried this way.
struct ReencoderNotStarted { std::string message; Codec codec; bool hardware; };
// Every re-encoder choice exposed in the UI, in the fixed priority order one that stops working falls back through.
struct ReencoderChoice { Codec codec; bool hardware; const char* key; };
extern const ReencoderChoice kReencoderLadder[5];
// Resolves the re-encoder to actually use for an offline re-encode at `options.width`x`options.height`/`options.fps`:
// `options.codec`/`options.hardware` themselves if not in `excluded` and able to start, else the first choice of
// kReencoderLadder, in that fixed order, that is neither excluded nor known to fail its own probe (`excluded` is
// grown here, and by a caller retrying after a ReencoderNotStarted, so nothing already tried is tried again). Throws
// Failure, naming every choice tried and why, if nothing is left to try. Carries over nothing from the requested
// choice except the picture, frame rate and other settings already in `options` - the resolved codec/hardware are
// the only things this changes, so everything computed from them afterwards is exactly as if the resolved choice had
// been requested directly.
Options ResolveReencoder(const Options& options, std::vector<std::pair<Codec, bool>>& excluded);
// A pre-flight probe (see EncoderStarts in video_encoder.cpp) for whether the graphics card has a hardware encoder
// that can actually start for `options.codec` at `options.width`x`options.height`/`options.fps` - not merely
// enumerated, but one that accepts the real input/output types and begins streaming. Used by the recorder's Auto
// encoder choice before any recording begins; never falls back to software itself. Never waits: the probe runs on
// another thread, and until it is done the answer is provisional (see EncoderSupport), so ask again.
bool HardwareEncoderSupported(const Options& options);
// The int/string-parameter form (see recording.hpp's Recording::HardwareEncoderSupported); validates its own
// arguments and returns false for anything out of range instead of asserting.
bool HardwareEncoderSupported(int width, int height, int fps, const std::string& codec);

// The raw AAC output type of the AAC encoder nearest to `bitsPerSecond` (stereo, 48 kHz), and the rate it is at.
struct AacChoice {
    Microsoft::WRL::ComPtr<IMFTransform> encoder;
    Microsoft::WRL::ComPtr<IMFMediaType> type;
    unsigned bitsPerSecond = 0;
};
AacChoice ChooseAac(unsigned bitsPerSecond);
// The rate the audio is really written at for a requested one: AAC only comes in a few (see PlannedAudioBits).
unsigned AudioBitsPerSecond(AudioCodec codec, unsigned requested);

// Starts the COM apartment and Media Foundation for the thread that records or re-encodes; throws Failure.
struct Runtime {
    Runtime();
    ~Runtime();
};

// Writes a recording through the encoder implementation that suits the settings. AV1 in software is SVT-AV1, and the
// fallback for the graphics card's AV1 and the other way round.
class Encoder {
    std::unique_ptr<IVideoEncoder> impl_;
public:
    // `kept`: where PyroWave stays open for the next recording (used again if the picture size is still the same).
    Encoder(const Options& options, IStream* stream, int64_t start, SvtAv1Mode svtMode = SvtAv1Mode::Realtime,
            unsigned crf = 44, bool offlineReencode = false, std::shared_ptr<PyrowaveSession>* kept = nullptr);
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    bool FullRange() const { return impl_->FullRange(); }
    bool TenBit() const { return impl_->TenBit(); }
    void Start(int64_t start) { impl_->Start(start); }
    void Audio(AudioChunk chunk) { impl_->Audio(std::move(chunk)); }
    void Frame(const Bytes& pixels, int64_t time, int64_t duration) { impl_->Frame(pixels, time, duration); }
    bool Has(int64_t time) { return impl_->Has(time); }
    bool Busy() { return impl_->Busy(); }
    bool Background(bool on) { return impl_->Background(on); }
    void Finish() { impl_->Finish(); }
};

}
