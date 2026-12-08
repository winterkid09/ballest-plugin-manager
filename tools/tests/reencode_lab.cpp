// Calibration lab: re-encodes an existing recording once through the production Reencode() path, so VMAF ladders
// measure exactly what ships (the kConversionBitsPerPixel and kConversionCrf constants in native_capture.hpp).
//   reencode_lab <input> <output.mp4> h264|h265|av1 hw|sw <bitrate bits/s | crf N> [audioKbps]
// Build (after ./build.sh):
//   tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++ -std=c++20 -O2 -municode -isystem build/svtav1/src/Source/API \
//     -static -o build/reencode_lab.exe tools/tests/reencode_lab.cpp build/host/buffered_stream.o build/host/mkv.o \
//     build/host/svt_av1.o build/svtav1/libSvtAv1Enc.a -lkernel32 -luser32 -lws2_32 -lshell32 -lole32 -luuid \
//     -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject
// Score each rung against its original with ffmpeg's libvmaf (the distorted file is the FIRST input; crop a source
// an encoder padded, AV1 on AMD cards is 1082 rows; compare only originals and rungs with the same colour range):
//   ffmpeg -i <rung.mp4> -i <original> -lavfi "[0:v]setpts=PTS-STARTPTS[d];[1:v]crop=1920:1080:0:0,setpts=PTS-STARTPTS[r];[d][r]libvmaf=n_threads=16:log_fmt=json:log_path=out.json" -f null -
#include "../../src/host/native_capture.cpp"

namespace hostlog {
void Write(const char* level, const std::string& source, const std::string& message) {
    std::printf("[%s] [%s] %s\n", level, source.c_str(), message.c_str());
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: reencode_lab <input> <output.mp4> h264|h265|av1 hw|sw <bits/s|crf N> [audioKbps]\n");
        return 2;
    }
    recording::Runtime runtime;
    recording::Options options;
    options.width = 1920;
    options.height = 1080;
    options.fps = 120;
    options.audioBitrate = argc > 6 ? static_cast<unsigned>(_wtoi(argv[6])) * 1000 : 192000;
    options.mp4 = true;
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
