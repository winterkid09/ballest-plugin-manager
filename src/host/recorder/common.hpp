// Small things several parts of the recorder need: codec names, whether a file is there, and sizes and times as the log
// and the player read them. Header-only, so the offline tests can use any part of the recorder without the rest.
#pragma once

#include "native_capture.hpp"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

namespace recording {

// The names plugins and settings use: "h264", "h265" and "av1". ParseCodec is false for any other.
inline const char* CodecKey(Codec codec) { return codec == Codec::H265 ? "h265" : codec == Codec::AV1 ? "av1" : "h264"; }
inline bool ParseCodec(const std::string& key, Codec& codec) {
    for (const Codec one : {Codec::H264, Codec::H265, Codec::AV1}) {
        if (key != CodecKey(one)) continue;
        codec = one;
        return true;
    }
    return false;
}

// "850 MB", "12.3 MB" or "1.4 GB".
inline std::string SizeText(double bytes) {
    char text[32];
    const double megabytes = bytes / 1048576;
    if (megabytes >= 1024) std::snprintf(text, sizeof text, "%.1f GB", megabytes / 1024);
    else std::snprintf(text, sizeof text, megabytes < 100 ? "%.1f MB" : "%.0f MB", megabytes);
    return text;
}
inline std::string SizeText(uint64_t bytes) { return SizeText(static_cast<double>(bytes)); }

// Whose line it is in the log: the recorder's, or the re-encoder's on a thread that re-encodes (they share the encoders).
// PB Recorder's Debug tab tells the two apart by it.
inline thread_local const char* tLogSource = "recorder";
inline const char* LogSource() { return tLogSource; }
struct ReencoderLogScope {
    const char* const before = std::exchange(tLogSource, "re-encoder");
    ~ReencoderLogScope() { tLogSource = before; }
};

// "PyroWave", "H.264", "H.265" or "AV1", as the player reads them.
inline const char* CodecTitle(Codec codec) { return codec == Codec::H265 ? "H.265" : codec == Codec::AV1 ? "AV1" : "H.264"; }
// A recording's settings: "1920x1080 at 120 fps, PyroWave at up to 400 Mbps, sound at 192 kb/s".
inline std::string DescribeRecording(const Options& o) {
    const std::string mbps = std::to_string((o.bitrate + 500000) / 1000000) + " Mbps";
    return std::to_string(o.width) + "x" + std::to_string(o.height) + " at " + std::to_string(o.fps) + " fps, " +
           (o.rawOutput ? std::string("uncompressed") : o.pyrowave ? "PyroWave at up to " + mbps : std::string(CodecTitle(o.codec)) + " at " + mbps) +
           ", sound at " + std::to_string(o.audioBitrate / 1000) + " kb/s";
}
// A re-encode's: "1920x1080 at 60 fps, (CPU) AV1, sound at 128 kb/s, VMAF 90 or better, at most 10.0 MB a file".
inline std::string DescribeReencode(const Options& o) {
    const unsigned width = o.reencodeWidth ? o.reencodeWidth : o.width, height = o.reencodeHeight ? o.reencodeHeight : o.height;
    return std::to_string(width) + "x" + std::to_string(height) + " at " + std::to_string(o.reencodeFps ? o.reencodeFps : o.fps) + " fps, " +
           (o.reencodeHardware ? "(GPU) " : "(CPU) ") + CodecTitle(o.reencodeCodec) + ", sound at " +
           std::to_string((o.reencodeAudioBitrate ? o.reencodeAudioBitrate : o.audioBitrate) / 1000) + " kb/s, VMAF " +
           std::to_string(o.minVmaf) + " or better, " +
           (o.maxBytes ? "at most " + SizeText(o.maxBytes) + " a file" : std::string("any file size"));
}

inline bool FileExists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// A length in 100 ns units as "0:57.7" or "1:02:03.4".
inline std::string LengthText(int64_t length) {
    const int64_t tenths = (length + 500000) / 1000000, seconds = tenths / 10;
    char text[48];
    if (seconds >= 3600)
        std::snprintf(text, sizeof text, "%lld:%02lld:%02lld.%lld", static_cast<long long>(seconds / 3600),
                      static_cast<long long>(seconds / 60 % 60), static_cast<long long>(seconds % 60), static_cast<long long>(tenths % 10));
    else
        std::snprintf(text, sizeof text, "%lld:%02lld.%lld", static_cast<long long>(seconds / 60),
                      static_cast<long long>(seconds % 60), static_cast<long long>(tenths % 10));
    return text;
}

}
