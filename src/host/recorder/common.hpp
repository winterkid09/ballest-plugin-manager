// Small things several parts of the recorder need: codec names, whether a file is there, and sizes and times as the log
// and the player read them. Header-only, so the offline tests can use any part of the recorder without the rest.
#pragma once

#include "native_capture.hpp"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>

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

inline bool FileExists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// "850 MB", "12.3 MB" or "1.4 GB".
inline std::string SizeText(double bytes) {
    char text[32];
    const double megabytes = bytes / 1048576;
    if (megabytes >= 1024) std::snprintf(text, sizeof text, "%.1f GB", megabytes / 1024);
    else std::snprintf(text, sizeof text, megabytes < 100 ? "%.1f MB" : "%.0f MB", megabytes);
    return text;
}
inline std::string SizeText(uint64_t bytes) { return SizeText(static_cast<double>(bytes)); }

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
