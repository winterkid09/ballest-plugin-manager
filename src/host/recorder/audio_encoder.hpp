#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace recording {

// What makes the sound of a recording or a re-encode. Auto is MP3 at every bit rate. Aac is Windows' own
// encoder; Mp3 is FLAME (third_party/flame), a LAME made for low bit rates; Opus is libopus.
enum class AudioCodec { Auto, Aac, Mp3, Opus };

constexpr AudioCodec ResolveAudio(AudioCodec codec) { return codec == AudioCodec::Auto ? AudioCodec::Mp3 : codec; }

// The names plugins use: "auto", "aac", "mp3" and "opus". False for any other.
bool ParseAudioCodec(const std::string& name, AudioCodec& codec);
const char* AudioCodecName(AudioCodec codec);  // for the log

// The audio bit rate written for a requested one. MP3 and Opus make the rate asked for. Windows' AAC encoder only makes
// 96, 128, 160 and 192 kb/s (stereo, 48 kHz), so 32 and 64 become 96 and 256 and 320 become 192; a tie goes to the lower.
inline unsigned PlannedAudioBits(AudioCodec codec, unsigned requested) {
    if (ResolveAudio(codec) != AudioCodec::Aac) return requested;
    unsigned best = 96000;
    for (unsigned rate : {128000u, 160000u, 192000u}) {
        const unsigned now = best > requested ? best - requested : requested - best;
        const unsigned then = rate > requested ? rate - requested : requested - rate;
        if (then < now) best = rate;
    }
    return best;
}

// FLAME or libopus: stereo 48 kHz 16-bit PCM in, whole encoded frames of FrameSamples() out. Encoders and decoders delay
// the sound a little; that many samples are left out at the start, so the decoded sound lines up with the PCM although
// containers and players do not all make up for the delay.
class AudioEncoder {
public:
    using Frames = std::vector<std::vector<uint8_t>>;
    virtual ~AudioEncoder() = default;
    // Both append frames, in order; false on an encoder error. Frames can come out a few frames after their samples
    // went in; Finish gives the rest.
    bool Encode(const uint8_t* pcm, size_t bytes, Frames& frames);
    virtual bool Finish(Frames& frames) = 0;
    virtual unsigned FrameSamples() const = 0;
    // The time of a frame from the first sample fed, in 100 ns units.
    int64_t FrameTime(uint64_t frames) const { return static_cast<int64_t>(frames * FrameSamples()) * 10000000 / 48000; }

protected:
    virtual bool Take(const int16_t* pcm, size_t samples, Frames& frames) = 0;
    size_t skip_ = 0;  // samples still to leave out
};
// Null if the encoder refused the bit rate. `codec` is Mp3 or Opus.
std::unique_ptr<AudioEncoder> MakeAudioEncoder(AudioCodec codec, unsigned bitsPerSecond);

// Opus's description of the stream: Matroska's CodecPrivate ("OpusHead", RFC 7845), and the MP4 sample description box
// (stsd, with the Opus sample entry and its dOps).
std::vector<uint8_t> OpusHead();
std::vector<uint8_t> OpusSampleDescription();

}
