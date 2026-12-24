// The recorder's own audio encoders (FLAME's MP3 and Opus): whole frames of the right size and count at every bit rate,
// Opus's sound in step with what went in, and well-formed stream descriptions.
//   audio_encoder_test <in.pcm> <out folder> <auto|aac|mp3|opus> <kbps>
// puts stereo 48 kHz 16-bit PCM through the recorder itself: a raw-video MKV as captured, then its re-encode to MP4
// (Windows' H.264 encoder), and says how the two came out. It needs a real Windows.
#include "../../src/host/recorder/audio_encoder.hpp"
#include "../../src/host/recorder/buffered_stream.hpp"
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/reencode.hpp"
#include "../../src/host/recorder/video_encoder.hpp"

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <opus.h>

using namespace recording;

namespace {
Bytes Tone(size_t samples) {
    Bytes pcm(samples * 4);
    auto* out = reinterpret_cast<int16_t*>(pcm.data());
    for (size_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / 48000;
        // Two tones that swell and fade, so a shift in time shows.
        const double level = 8000 * (0.5 + 0.5 * std::sin(6.283 * 3.1 * t));
        out[i * 2] = static_cast<int16_t>(level * std::sin(6.283 * 440 * t));
        out[i * 2 + 1] = static_cast<int16_t>(level * std::sin(6.283 * 660 * t));
    }
    return pcm;
}
AudioEncoder::Frames EncodeAll(AudioEncoder& encoder, const Bytes& pcm) {
    AudioEncoder::Frames frames;
    for (size_t at = 0; at < pcm.size(); at += 1920) {     // 10 ms at a time, as the game's audio comes
        const size_t size = std::min<size_t>(1920, pcm.size() - at);
        assert(encoder.Encode(pcm.data() + at, size, frames));
    }
    assert(encoder.Finish(frames));
    return frames;
}
void Offline() {
    const size_t samples = 48000 * 3 + 123;
    const Bytes pcm = Tone(samples);
    for (const unsigned kbps : {32u, 64u, 96u, 128u, 160u, 192u, 256u, 320u}) {
        const auto mp3 = MakeAudioEncoder(AudioCodec::Mp3, kbps * 1000);
        assert(mp3 && mp3->FrameSamples() == 1152 && mp3->FrameTime(1) == 240000);
        const auto frames = EncodeAll(*mp3, pcm);
        assert(frames.size() * 1152 >= samples && frames.size() * 1152 < samples + 3 * 1152);
        for (const auto& frame : frames) assert(frame.size() == kbps * 3);     // 24 ms of a constant rate

        const auto opus = MakeAudioEncoder(AudioCodec::Opus, kbps * 1000);
        assert(opus && opus->FrameSamples() == 960 && opus->FrameTime(1) == 200000);
        const auto packets = EncodeAll(*opus, pcm);
        assert(packets.size() * 960 >= samples && packets.size() * 960 < samples + 2 * 960);
        int error = 0;
        OpusDecoder* decoder = opus_decoder_create(48000, 2, &error);
        assert(decoder);
        std::vector<int16_t> sound;
        for (const auto& packet : packets) {
            int16_t out[960 * 2];
            assert(opus_decode(decoder, packet.data(), static_cast<opus_int32>(packet.size()), out, 960, 0) == 960);
            sound.insert(sound.end(), out, out + 960 * 2);
        }
        opus_decoder_destroy(decoder);
        const auto* in = reinterpret_cast<const int16_t*>(pcm.data());
        double noise = 0, signal = 0;
        for (size_t i = 4800; i < samples * 2; ++i) {
            noise += std::pow(double(sound[i]) - in[i], 2);
            signal += std::pow(double(in[i]), 2);
        }
        assert(signal > noise * 100);      // 20 dB: out of step it would not come near
    }
    assert(!MakeAudioEncoder(AudioCodec::Aac, 128000));
    // Every box of the MP4 description is as long as it says, and both name stereo without a pre-skip.
    const auto stsd = OpusSampleDescription();
    const auto size = [&](size_t at) { return size_t(stsd[at] << 24 | stsd[at + 1] << 16 | stsd[at + 2] << 8 | stsd[at + 3]); };
    assert(size(0) == stsd.size() && size(16) == stsd.size() - 16 && size(52) == stsd.size() - 52);
    assert(std::string(stsd.begin() + 56, stsd.begin() + 60) == "dOps" && stsd[61] == 2);
    assert(OpusHead().size() == 19 && OpusHead()[9] == 2);
    AudioCodec codec;
    assert(ParseAudioCodec("mp3", codec) && codec == AudioCodec::Mp3 && !ParseAudioCodec("flac", codec));
    std::puts("audio_encoder_test: FLAME and Opus at every bit rate: ok");
}
}

int main(int argc, char** argv) {
    if (argc == 1) {
        Offline();
        return 0;
    }
    if (argc != 5) return 2;
    try {
        std::ifstream file(argv[1], std::ios::binary);
        const Bytes pcm((std::istreambuf_iterator<char>(file)), {});
        const std::wstring name = std::filesystem::path(std::string(argv[2]) + "/" + argv[3] + "-" + argv[4]).wstring();
        Runtime runtime;
        Options options;
        options.width = 320;
        options.height = 180;
        options.fps = 30;
        options.audioBitrate = static_cast<unsigned>(std::atoi(argv[4])) * 1000;
        if (!ParseAudioCodec(argv[3], options.audioCodec)) return 2;
        options.reencodeAudioCodec = options.audioCodec;
        options.rawOutput = true;
        options.mp4 = false;
        {
            Microsoft::WRL::ComPtr<BufferedStream> out;
            out.Attach(new BufferedStream(1 << 20, 0, 0, false));
            Check(out->Spill(name + L".mkv"), "create the MKV");
            Encoder encoder(options, out.Get(), 0);
            const int64_t seconds100ns = static_cast<int64_t>(pcm.size() / 4) * 10000000 / 48000;
            size_t fed = 0;
            for (int64_t i = 0; i * 10000000 / 30 < seconds100ns; ++i) {
                encoder.Frame(Bytes(320 * 180 * 3 / 2, static_cast<uint8_t>(i)), i * 10000000 / 30, 10000000 / 30);
                const size_t upTo = std::min(pcm.size(), static_cast<size_t>(i + 1) * 1600 * 4);
                if (upTo > fed)
                    encoder.Audio({static_cast<int64_t>(fed / 4) * 10000000 / 48000,
                                   Bytes(pcm.begin() + static_cast<std::ptrdiff_t>(fed), pcm.begin() + static_cast<std::ptrdiff_t>(upTo))});
                fed = upTo;
            }
            encoder.Finish();
            Check(out->Finish(), "write the MKV");
        }
        std::printf("%ls.mkv: written\n", name.c_str());
        options.rawOutput = false;
        options.rawInput = true;
        options.mp4 = true;
        options.codec = Codec::H264;
        options.hardware = false;
        Reencode(name + L".mkv", name + L".mp4", options, 500000);
        std::printf("%ls.mp4: written\n", name.c_str());
    } catch (const Failure& failure) {
        std::printf("failed: %s\n", failure.message.c_str());
        return 1;
    } catch (const ReencoderNotStarted& failure) {
        std::printf("failed: %s\n", failure.message.c_str());
        return 1;
    }
    return 0;
}
