#include "capture_format_utils.hpp"

#include <cmath>

namespace recording {

std::vector<PictureFormat> PictureFormats(Codec codec) {
    if (codec == Codec::H264) return {{false, Colour::Limited}, {false, Colour::Unspecified}};
    return {{true, Colour::Full}, {true, Colour::Limited}, {false, Colour::Full}, {false, Colour::Limited}};
}
Options ForFormat(Options options, const PictureFormat& format) {
    if (options.autoBitrate && options.codec != Codec::H264 && !format.tenBit)
        options.bitrate = static_cast<unsigned>(std::ceil(options.bitrate / 1.25 / 1e6)) * 1000000u;
    return options;
}
Bytes WidenTo10Bit(const Bytes& nv12, bool full) {
    Bytes p010(nv12.size() * 2);
    for (size_t i = 0; i < nv12.size(); ++i) {
        p010[i * 2] = full ? nv12[i] : 0;
        p010[i * 2 + 1] = nv12[i];
    }
    return p010;
}
Bytes NarrowTo8Bit(const Bytes& p010) {
    Bytes nv12(p010.size() / 2);
    for (size_t i = 0; i < nv12.size(); ++i) nv12[i] = p010[i * 2 + 1];
    return nv12;
}

constexpr int64_t kAacFrameSamples = 1024;
int64_t AacFrameTime(uint64_t frames) {
    return static_cast<int64_t>(frames) * kAacFrameSamples * 10000000 / 48000;
}

bool NextLowerResolution(unsigned width, unsigned height, unsigned& outWidth, unsigned& outHeight) {
    static constexpr unsigned kSizes[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080},
                                              {1600, 900},  {1280, 720},  {960, 540}};
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    for (const auto& size : kSizes) {
        if (static_cast<uint64_t>(size[0]) * size[1] >= pixels) continue;
        outWidth = size[0];
        outHeight = size[1];
        return true;
    }
    return false;
}

bool NextLowerFramerate(unsigned fps, unsigned& outFps) {
    static constexpr unsigned kRates[] = {600, 480, 360, 300, 240, 200, 120, 90, 60};
    for (unsigned rate : kRates) {
        if (rate >= fps) continue;
        outFps = rate;
        return true;
    }
    return false;
}
bool LowerFramerateAfter(unsigned fps, unsigned managed, unsigned& outFps) {
    unsigned next = 0;
    if (!NextLowerFramerate(fps, next)) return false;
    for (unsigned lower = 0; managed && next > 120 && next * 10 > managed * 11 && NextLowerFramerate(next, lower);) next = lower;
    outFps = next;
    return true;
}

UINT32 HevcLevel(const Options& options) {
    struct Level { UINT32 idc; uint64_t pictureSize, sampleRate, bitrate; };
    static constexpr Level kLevels[] = {
        {30, 36864, 552960, 128000},               {60, 122880, 3686400, 1500000},
        {63, 245760, 7372800, 3000000},            {90, 552960, 16588800, 6000000},
        {93, 983040, 33177600, 10000000},
        {120, 2228224, 66846720, 12000000},        {123, 2228224, 133693440, 20000000},
        {150, 8912896, 267386880, 25000000},       {153, 8912896, 534773760, 40000000},
        {156, 8912896, 1069547520, 60000000},      {180, 35651584, 1069547520, 60000000},
        {183, 35651584, 2139095040, 120000000},    {186, 35651584, 4278190080, 240000000},
    };
    const uint64_t picture = uint64_t(options.width) * options.height;
    const uint64_t samples = picture * options.fps;
    for (const Level& level : kLevels)
        if (picture <= level.pictureSize && samples <= level.sampleRate && options.bitrate <= level.bitrate) return level.idc;
    return 186;
}
UINT32 Av1Level(const Options& options) {
    struct Level { UINT32 idx; uint64_t pictureSize, width, height, displayRate, decodeRate, bitrate; };
    static constexpr Level kLevels[] = {
        {0, 147456, 2048, 1152, 4423680, 5529600, 1500000},
        {1, 278784, 2816, 1584, 8363520, 10454400, 3000000},
        {4, 665856, 4352, 2448, 19975680, 24969600, 6000000},
        {5, 1065024, 5504, 3096, 31950720, 39938400, 10000000},
        {8, 2359296, 6144, 3456, 70778880, 77856768, 12000000},
        {9, 2359296, 6144, 3456, 141557760, 155713536, 20000000},
        {12, 8912896, 8192, 4352, 267386880, 273715200, 30000000},
        {13, 8912896, 8192, 4352, 534773760, 547430400, 40000000},
        {14, 8912896, 8192, 4352, 1069547520, 1094860800, 60000000},
        {15, 8912896, 8192, 4352, 1069547520, 1176502272, 60000000},
        {16, 35651584, 16384, 8704, 1069547520, 1176502272, 60000000},
        {17, 35651584, 16384, 8704, 2139095040, 2189721600, 100000000},
        {18, 35651584, 16384, 8704, 4278190080, 4379443200, 160000000},
        {19, 35651584, 16384, 8704, 4278190080, 4706009088, 160000000},
    };
    const uint64_t picture = uint64_t(options.width) * options.height;
    const uint64_t samples = picture * options.fps;
    for (const Level& level : kLevels)
        if (picture <= level.pictureSize && options.width <= level.width && options.height <= level.height &&
            samples <= level.displayRate && samples <= level.decodeRate && options.bitrate <= level.bitrate)
            return level.idx;
    return 19;
}

}
