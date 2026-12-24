// Calibration lab: re-encodes an existing recording once through the production Reencode() path, so VMAF ladders
// measure exactly what ships (the kConversionBitsPerPixel and kConversionCrf constants in native_capture.hpp).
//   reencode_lab <input> <output.mp4> h264|h265|av1 hw|sw <bitrate bits/s | crf N> [audioKbps] [pyrowave]
// `pyrowave` at the end: the input is a PyroWave .mkv (libpyrowave-shared-1.dll beside the program).
// Build (after ./build.sh; the host objects in build/host are what version.dll is made of):
//   tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++ -std=c++20 -O2 -municode -isystem build/svtav1/src/Source/API \
//     -static -o build/reencode_lab.exe tools/tests/reencode_lab.cpp build/host/native_capture.o build/host/reencode.o \
//     build/host/frame_scaler.o \
//     build/host/video_encoder.o build/host/game_audio.o build/host/capture_check.o build/host/window_capture.o \
//     build/host/capture_format_utils.o build/host/buffered_stream.o build/host/mkv.o build/host/capture_loop.o build/host/history_preview.o build/host/intro.o \
//     build/host/svt_av1.o build/host/history.o build/host/json.o build/host/pyrowave_mkv_reader.o build/host/audio_encoder.o build/svtav1/libSvtAv1Enc.a \
//     build/flame/libflame.a build/opus/libopus.a -lkernel32 -luser32 -lgdi32 -lws2_32 -lshell32 -lole32 -luuid \
//     -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject
// Score each rung against its original with ffmpeg's libvmaf (the distorted file is the FIRST input; crop a source
// an encoder padded, AV1 on AMD cards is 1082 rows; compare only originals and rungs with the same colour range):
// Give both inputs the same colour tags, as below: when only one is tagged, ffmpeg quietly converts it between colour
// matrices before libvmaf sees it, and the score measures that conversion.
//   ffmpeg -i <rung.mp4> -i <original> -lavfi "[0:v]setparams=range=pc:colorspace=bt709:color_primaries=bt709:color_trc=bt709,setpts=PTS-STARTPTS[d];[1:v]crop=1920:1080:0:0,setparams=range=pc:colorspace=bt709:color_primaries=bt709:color_trc=bt709,setpts=PTS-STARTPTS[r];[d][r]libvmaf=n_threads=16:log_fmt=json:log_path=out.json" -f null -
#include "../../src/host/recorder/native_capture.hpp"
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/capture_format_utils.hpp"
#include "../../src/host/recorder/game_audio.hpp"
#include "../../src/host/recorder/window_capture.hpp"
#include "../../src/host/recorder/video_encoder.hpp"
#include "../../src/host/recorder/reencode.hpp"
#include "../../src/host/recorder/buffered_stream.hpp"
#include "../../src/host/recorder/mkv.hpp"
#include "../../src/host/recorder/svt_av1.hpp"
#include "../../src/host/log.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace hostlog {
std::wstring DataDir() { return L"build"; }
void Write(const char* level, const std::string& source, const std::string& message) {
    std::printf("[%s] [%s] %s\n", level, source.c_str(), message.c_str());
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: reencode_lab <input> <output.mp4> h264|h265|av1 hw|sw <bits/s|crf N> [audioKbps] [pyrowave]\n");
        return 2;
    }
    recording::Runtime runtime;
    const bool pyrowave = std::wstring(argv[argc - 1]) == L"pyrowave";
    if (pyrowave) --argc;
    recording::Options options;
    options.width = 1920;
    options.height = 1080;
    options.fps = 120;
    options.audioBitrate = argc > 6 ? static_cast<unsigned>(_wtoi(argv[6])) * 1000 : 192000;
    options.mp4 = true;
    options.pyrowaveInput = pyrowave;
    const std::wstring codec(argv[3]);
    options.codec = codec == L"h265" ? recording::Codec::H265 : codec == L"av1" ? recording::Codec::AV1 : recording::Codec::H264;
    options.hardware = std::wstring(argv[4]) == L"hw";
    const bool quality = options.codec == recording::Codec::AV1 && !options.hardware;
    unsigned bitrate = 20000000, crf = 35;
    if (std::wstring(argv[5]) == L"crf") {
        if (argc < 7) return 2;
        crf = static_cast<unsigned>(_wtoi(argv[6]));
        options.audioBitrate = argc > 7 ? static_cast<unsigned>(_wtoi(argv[7])) * 1000 : 192000;
    } else {
        bitrate = static_cast<unsigned>(_wtoi64(argv[5]));
    }
    try {
        recording::Reencode(argv[1], argv[2], options, bitrate,
                            quality ? recording::SvtAv1Mode::Offline : recording::SvtAv1Mode::Realtime, crf);
    } catch (const recording::Failure& failure) {
        std::fprintf(stderr, "FAIL: %s\n", failure.message.c_str());
        return 1;
    }
    const uint64_t size = recording::FileBytes(argv[2]);
    std::printf("OK %llu bytes\n", static_cast<unsigned long long>(size));
    return 0;
}
