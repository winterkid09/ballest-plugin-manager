#include "audio_encoder.hpp"

#include <cstring>
#include <lame.h>
#include <opus.h>

namespace recording {
namespace {
constexpr size_t kPcmFrameBytes = 4;

class FlameMp3 final : public AudioEncoder {
public:
    bool Open(unsigned bitsPerSecond) {
        lame_.reset(lame_init());
        if (!lame_) return false;
        lame_t lame = lame_.get();
        lame_set_in_samplerate(lame, 48000);
        lame_set_out_samplerate(lame, 48000);
        lame_set_num_channels(lame, 2);
        lame_set_mode(lame, JOINT_STEREO);
        lame_set_VBR(lame, vbr_off);
        lame_set_brate(lame, static_cast<int>(bitsPerSecond / 1000));
        lame_set_bWriteVbrTag(lame, 0);         // the info frame is for .mp3 files
        lame_set_write_id3tag_automatic(lame, 0);
        lame_set_flame_option(lame, "lookahead", kLookahead);
        if (lame_init_params(lame) < 0 || lame_get_out_samplerate(lame) != 48000) return false;
        // At 48 kHz every frame has the same whole number of bytes (no padding).
        frameBytes_ = static_cast<size_t>(lame_get_brate(lame)) * 1000 * (kFrame / 8) / 48000;
        // LAME's bound for one call, and a frame for each one its lookahead can give out at once.
        out_.resize(kChunk * 5 / 4 + 7200 + (kLookahead + 1) * frameBytes_);
        skip_ = kDelay;
        return frameBytes_ > 0;
    }
    bool Finish(Frames& frames) override {
        return Split(lame_encode_flush(lame_.get(), out_.data(), static_cast<int>(out_.size())), frames) && pending_.empty();
    }
    unsigned FrameSamples() const override { return kFrame; }

private:
    // Frames FLAME looks ahead. Its own default (48) holds the sound back 1.2 s, which would leave a recording's audio
    // far behind its video in the file; with 8 it is 0.2 s and game sound measured the same.
    static constexpr int kLookahead = 8;
    static constexpr unsigned kFrame = 1152;
    // What a decoder puts out before the first encoded sample: the encoder's delay (576) and the decoder's own (529).
    static constexpr size_t kDelay = 1105;
    static constexpr size_t kChunk = 4800;
    struct Close { void operator()(lame_global_flags* lame) const { lame_close(lame); } };
    std::unique_ptr<lame_global_flags, Close> lame_;
    size_t frameBytes_ = 0;
    std::vector<uint8_t> out_, pending_;  // LAME's output buffer, and what it wrote short of a whole frame

    bool Take(const int16_t* pcm, size_t samples, Frames& frames) override {
        while (samples) {
            const size_t count = std::min(samples, kChunk);
            // LAME only reads the samples; its parameter is not const.
            if (!Split(lame_encode_buffer_interleaved(lame_.get(), const_cast<int16_t*>(pcm), static_cast<int>(count),
                                                      out_.data(), static_cast<int>(out_.size())), frames))
                return false;
            pcm += count * 2;
            samples -= count;
        }
        return true;
    }
    bool Split(int written, Frames& frames) {
        if (written < 0) return false;
        pending_.insert(pending_.end(), out_.begin(), out_.begin() + written);
        size_t at = 0;
        for (; pending_.size() - at >= frameBytes_; at += frameBytes_) {
            // Every frame starts with the sync word of MPEG-1 Layer III.
            if (pending_[at] != 0xff || (pending_[at + 1] & 0xfe) != 0xfa) return false;
            frames.emplace_back(pending_.begin() + static_cast<std::ptrdiff_t>(at),
                                pending_.begin() + static_cast<std::ptrdiff_t>(at + frameBytes_));
        }
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(at));
        return true;
    }
};

class Opus final : public AudioEncoder {
public:
    bool Open(unsigned bitsPerSecond) {
        int error = 0;
        opus_.reset(opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &error));
        opus_int32 delay = 0;
        if (!opus_ || error != OPUS_OK ||
            opus_encoder_ctl(opus_.get(), OPUS_SET_BITRATE(static_cast<opus_int32>(bitsPerSecond))) != OPUS_OK ||
            opus_encoder_ctl(opus_.get(), OPUS_SET_COMPLEXITY(10)) != OPUS_OK ||
            opus_encoder_ctl(opus_.get(), OPUS_GET_LOOKAHEAD(&delay)) != OPUS_OK || delay < 0)
            return false;
        skip_ = static_cast<size_t>(delay);
        delay_ = static_cast<size_t>(delay);
        return true;
    }
    // The last frame is filled up with silence, enough of it that the decoder gives every sample back.
    bool Finish(Frames& frames) override {
        const size_t samples = pcm_.size() / 2 + delay_;
        pcm_.resize((samples + kFrame - 1) / kFrame * kFrame * 2, 0);
        return Take(nullptr, 0, frames);
    }
    unsigned FrameSamples() const override { return kFrame; }

private:
    static constexpr unsigned kFrame = 960;     // 20 ms
    static constexpr size_t kMaxPacket = 4000;  // what libopus recommends
    struct Close { void operator()(OpusEncoder* opus) const { opus_encoder_destroy(opus); } };
    std::unique_ptr<OpusEncoder, Close> opus_;
    size_t delay_ = 0;
    std::vector<int16_t> pcm_;  // short of a whole frame

    bool Take(const int16_t* pcm, size_t samples, Frames& frames) override {
        if (samples) pcm_.insert(pcm_.end(), pcm, pcm + samples * 2);
        size_t at = 0;
        for (; pcm_.size() - at >= kFrame * 2; at += kFrame * 2) {
            std::vector<uint8_t> packet(kMaxPacket);
            const opus_int32 size = opus_encode(opus_.get(), pcm_.data() + at, kFrame, packet.data(), kMaxPacket);
            if (size <= 0) return false;
            packet.resize(static_cast<size_t>(size));
            frames.push_back(std::move(packet));
        }
        pcm_.erase(pcm_.begin(), pcm_.begin() + static_cast<std::ptrdiff_t>(at));
        return true;
    }
};
}

bool ParseAudioCodec(const std::string& name, AudioCodec& codec) {
    if (name == "auto") codec = AudioCodec::Auto;
    else if (name == "aac") codec = AudioCodec::Aac;
    else if (name == "mp3") codec = AudioCodec::Mp3;
    else if (name == "opus") codec = AudioCodec::Opus;
    else return false;
    return true;
}
const char* AudioCodecName(AudioCodec codec) {
    return codec == AudioCodec::Aac ? "AAC" : codec == AudioCodec::Mp3 ? "MP3 (FLAME)" : codec == AudioCodec::Opus ? "Opus" : "Auto";
}

bool AudioEncoder::Encode(const uint8_t* pcm, size_t bytes, Frames& frames) {
    size_t samples = bytes / kPcmFrameBytes;
    const size_t skipped = std::min(skip_, samples);
    skip_ -= skipped;
    samples -= skipped;
    if (!samples) return true;
    std::vector<int16_t> input(samples * 2);
    std::memcpy(input.data(), pcm + skipped * kPcmFrameBytes, samples * kPcmFrameBytes);
    return Take(input.data(), samples, frames);
}

std::unique_ptr<AudioEncoder> MakeAudioEncoder(AudioCodec codec, unsigned bitsPerSecond) {
    if (codec == AudioCodec::Mp3) {
        auto mp3 = std::make_unique<FlameMp3>();
        if (mp3->Open(bitsPerSecond)) return mp3;
    }
    if (codec == AudioCodec::Opus) {
        auto opus = std::make_unique<Opus>();
        if (opus->Open(bitsPerSecond)) return opus;
    }
    return nullptr;
}

// Both say nothing is to be skipped at the start: AudioEncoder has already left the delay out.
std::vector<uint8_t> OpusHead() {
    return {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0, 0, 0x80, 0xbb, 0, 0, 0, 0, 0};  // 48000 Hz, little-endian
}
std::vector<uint8_t> OpusSampleDescription() {
    return {0, 0, 0, 71, 's', 't', 's', 'd', 0, 0, 0, 0, 0, 0, 0, 1,
            0, 0, 0, 55, 'O', 'p', 'u', 's', 0, 0, 0, 0, 0, 0, 0, 1,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 16, 0, 0, 0, 0, 0xbb, 0x80, 0, 0,  // stereo, 16-bit, 48000 Hz (16.16)
            0, 0, 0, 19, 'd', 'O', 'p', 's', 0, 2, 0, 0, 0, 0, 0xbb, 0x80, 0, 0, 0};
}

}
