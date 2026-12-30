#include "video_encoder.hpp"
#include "audio_encoder.hpp"
#include "capture_check.hpp"
#include "common.hpp"
#include "capture_format_utils.hpp"
#include "encoder_support.hpp"
#include "kept_frames.hpp"
#include "left_behind.hpp"
#include "../log.hpp"
#include "mkv.hpp"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmreg.h>
#include <roapi.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);

namespace recording {
using Microsoft::WRL::ComPtr;

namespace {
using PyrowaveResult = int;
using PyrowaveDevice = void*;
using PyrowaveEncoderHandle = void*;
using PyrowaveDecoderHandle = void*;
constexpr PyrowaveResult kPyrowaveSuccess = 0;
constexpr int kPyrowave420 = 0, kPyrowaveNv12 = 0;

struct PyrowaveEncoderCreateInfo {
    PyrowaveDevice device;
    int width, height, chroma;
};
struct PyrowaveDecoderCreateInfo {
    PyrowaveDevice device;
    int width, height, chroma;
    bool fragmentPath;
};
struct PyrowaveCpuBuffer {
    void* data[3];
    size_t rowStride[3], planeSize[3];
    int width, height, format;
};
struct PyrowaveRateControl { size_t maximumBitstreamSize; };
struct PyrowavePacket { size_t offset, size; };

// Only the C API subset used here is declared: loading stays optional and does not add Vulkan headers or link-time
// dependencies to the host. The stable API-version entry point is checked before any other symbol is called.
struct PyrowaveApi {
    using GetVersion = void (*)(uint32_t*, uint32_t*, uint32_t*);
    using CreateDevice = PyrowaveResult (*)(PyrowaveDevice*);
    using DestroyDevice = void (*)(PyrowaveDevice);
    using CreateEncoder = PyrowaveResult (*)(const PyrowaveEncoderCreateInfo*, PyrowaveEncoderHandle*);
    using DestroyEncoder = void (*)(PyrowaveEncoderHandle);
    using EncodeCpu = PyrowaveResult (*)(PyrowaveEncoderHandle, const PyrowaveCpuBuffer*, const PyrowaveRateControl*);
    using ComputePackets = PyrowaveResult (*)(PyrowaveEncoderHandle, size_t, size_t*);
    using Packetize = PyrowaveResult (*)(PyrowaveEncoderHandle, PyrowavePacket*, size_t, size_t*, void*, size_t);
    using CreateDecoder = PyrowaveResult (*)(const PyrowaveDecoderCreateInfo*, PyrowaveDecoderHandle*);
    using DestroyDecoder = void (*)(PyrowaveDecoderHandle);
    using ClearDecoder = void (*)(PyrowaveDecoderHandle);
    using PushPacket = PyrowaveResult (*)(PyrowaveDecoderHandle, const void*, size_t);
    using DecodeIsReady = bool (*)(PyrowaveDecoderHandle, bool);
    using DecodeCpu = PyrowaveResult (*)(PyrowaveDecoderHandle, const PyrowaveCpuBuffer*);

    HMODULE library = nullptr, vulkan = nullptr;
    PyrowaveDevice device = nullptr;
    PyrowaveEncoderHandle encoder = nullptr;
    PyrowaveDecoderHandle decoder = nullptr;
    GetVersion getVersion = nullptr;
    CreateDevice createDevice = nullptr;
    DestroyDevice destroyDevice = nullptr;
    CreateEncoder createEncoder = nullptr;
    DestroyEncoder destroyEncoder = nullptr;
    EncodeCpu encodeCpu = nullptr;
    ComputePackets computePackets = nullptr;
    Packetize packetize = nullptr;
    CreateDecoder createDecoder = nullptr;
    DestroyDecoder destroyDecoder = nullptr;
    ClearDecoder clearDecoder = nullptr;
    PushPacket pushPacket = nullptr;
    DecodeIsReady decodeIsReady = nullptr;
    DecodeCpu decodeCpu = nullptr;

    ~PyrowaveApi() {
        if (decoder && destroyDecoder) destroyDecoder(decoder);
        if (encoder && destroyEncoder) destroyEncoder(encoder);
        if (device && destroyDevice) destroyDevice(device);
        if (library) FreeLibrary(library);
        if (vulkan) FreeLibrary(vulkan);
    }

    template <class T> bool Symbol(T& target, const char* name) {
        target = reinterpret_cast<T>(GetProcAddress(library, name));
        return target != nullptr;
    }

    void Load() {
        // Vulkan itself comes with the graphics driver. Looked for first, so a PC without it gets a message that says so.
        vulkan = LoadLibraryW(L"vulkan-1.dll");
        Require(vulkan != nullptr, "Vulkan is not installed (vulkan-1.dll); installing the graphics card's current driver adds it");
        wchar_t hostPath[MAX_PATH]{};
        const HMODULE host = GetModuleHandleW(L"version.dll");
        if (host && GetModuleFileNameW(host, hostPath, MAX_PATH)) {
            std::wstring path(hostPath);
            const size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                path.resize(slash + 1);
                path += L"libpyrowave-shared-1.dll";
                library = LoadLibraryW(path.c_str());
                path.resize(slash + 1);
                path += L"pyrowave-shared.dll";
                if (!library) library = LoadLibraryW(path.c_str());
            }
        }
        if (!library) library = LoadLibraryW(L"libpyrowave-shared-1.dll");
        if (!library) library = LoadLibraryW(L"pyrowave-shared.dll");
        if (!library) library = LoadLibraryW(L"pyrowave.dll");
        Require(library != nullptr,
                "PyroWave library could not be loaded; install libpyrowave-shared-1.dll beside version.dll");
        Require(Symbol(getVersion, "pyrowave_get_api_version"), "PyroWave library has no API-version entry point");
        uint32_t major = 0, minor = 0, patch = 0;
        getVersion(&major, &minor, &patch);
        Require(PyrowaveApiVersionSupported(major, minor, patch), "PyroWave API/ABI version is unsupported (need 1.0.0)");
        const bool symbols =
            Symbol(createDevice, "pyrowave_create_default_device") &&
            Symbol(destroyDevice, "pyrowave_device_destroy") &&
            Symbol(createEncoder, "pyrowave_encoder_create") &&
            Symbol(destroyEncoder, "pyrowave_encoder_destroy") &&
            Symbol(encodeCpu, "pyrowave_encoder_encode_cpu") &&
            Symbol(computePackets, "pyrowave_encoder_compute_num_packets") &&
            Symbol(packetize, "pyrowave_encoder_packetize");
        Require(symbols, "PyroWave library is missing required C API functions");
    }

    void LoadDecoder() {
        const bool symbols =
            Symbol(createDecoder, "pyrowave_decoder_create") &&
            Symbol(destroyDecoder, "pyrowave_decoder_destroy") &&
            Symbol(clearDecoder, "pyrowave_decoder_clear") &&
            Symbol(pushPacket, "pyrowave_decoder_push_packet") &&
            Symbol(decodeIsReady, "pyrowave_decoder_decode_is_ready") &&
            Symbol(decodeCpu, "pyrowave_decoder_decode_cpu_buffer_synchronous");
        Require(symbols, "PyroWave library is missing required decoder C API functions");
    }

    static void Check(PyrowaveResult result, const char* operation) {
        if (result != kPyrowaveSuccess)
            throw Failure{std::string("PyroWave could not ") + operation + " (C API result " + std::to_string(result) + ")"};
    }
};

void AppendLe32(Bytes& output, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) output.push_back(static_cast<uint8_t>(value >> shift));
}
}  // namespace

AacChoice ChooseAac(unsigned bitsPerSecond) {
    AacChoice choice;
    Check(CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&choice.encoder)),
          "create AAC encoder");
    int64_t best = -1;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(choice.encoder->GetOutputAvailableType(0, i, &type))) break;
        UINT32 channels = 0, rate = 0, bytes = 0, payload = 0;
        type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
        type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        type->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bytes);
        type->GetUINT32(MF_MT_AAC_PAYLOAD_TYPE, &payload);
        if (channels != 2 || rate != 48000 || payload != 0 || !bytes) continue;
        const int64_t difference = static_cast<int64_t>(bytes) * 8 - bitsPerSecond;
        const int64_t distance = difference < 0 ? -difference : difference;
        if (best < 0 || distance < best) {
            best = distance;
            choice.type = type;
            choice.bitsPerSecond = bytes * 8;
        }
    }
    Require(choice.type != nullptr, "no AAC encoder supports stereo 48 kHz audio");
    return choice;
}

unsigned AudioBitsPerSecond(AudioCodec codec, unsigned requested) {
    return ResolveAudio(codec) == AudioCodec::Aac ? ChooseAac(requested).bitsPerSecond : requested;
}

Runtime::Runtime() {
    Check(RoInitialize(RO_INIT_MULTITHREADED), "initialize capture COM apartment");
    const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) { RoUninitialize(); Check(hr, "initialize Media Foundation"); }
}
Runtime::~Runtime() { MFShutdown(); RoUninitialize(); }

namespace {

// A graphics card's AV1 encoder can refuse to even start (MFT_MESSAGE_NOTIFY_START_OF_STREAM fails with a generic
// E_FAIL) at a frame width or height that isn't a multiple of 16, even though SetInputType/SetOutputType already
// accepted it. Asking it for a ("coded") size padded up to the next multiple of 16 instead lets it start at any
// requested resolution; options.width/height stay the real recording/display size everywhere else (file naming, the
// re-encode planner, bitrate model...). CropAv1Mp4/FixMp4Headers (reencode.cpp) already crop an AV1 MP4 output back
// to the real size whenever the encoder's coded size comes out larger, generically, so no change is needed there. A
// raw kept .mkv has no equivalent crop step today, so it may show a sliver of padding at the edges in that case.
bool NeedsAv1Alignment(const Options& options) { return options.codec == Codec::AV1 && options.hardware; }
unsigned AlignUp16(unsigned value) { return (value + 15u) & ~15u; }
void CodedSize(const Options& options, unsigned& width, unsigned& height) {
    width = NeedsAv1Alignment(options) ? AlignUp16(options.width) : options.width;
    height = NeedsAv1Alignment(options) ? AlignUp16(options.height) : options.height;
}
// Pads tightly-packed NV12/P010 pixels (4:2:0, one or two bytes per sample) from width x height up to codedWidth x
// codedHeight with black, for an AV1 hardware encoder that was asked for the larger aligned size above. A no-op
// (returns `pixels` itself) when no padding is needed.
const Bytes& PadToCodedSize(const Bytes& pixels, unsigned width, unsigned height, unsigned codedWidth,
                            unsigned codedHeight, bool tenBit, Bytes& padded) {
    if (width == codedWidth && height == codedHeight) return pixels;
    const size_t bytesPerSample = tenBit ? 2 : 1;
    const size_t lumaBytes = size_t(codedWidth) * codedHeight * bytesPerSample;
    padded.assign(lumaBytes + lumaBytes / 2, 0);
    const size_t srcRow = size_t(width) * bytesPerSample, dstRow = size_t(codedWidth) * bytesPerSample;
    for (unsigned y = 0; y < height; ++y)
        std::memcpy(padded.data() + size_t(y) * dstRow, pixels.data() + size_t(y) * srcRow, srcRow);
    const uint8_t* srcChroma = pixels.data() + size_t(width) * height * bytesPerSample;
    uint8_t* dstChroma = padded.data() + lumaBytes;
    for (unsigned y = 0; y < height / 2; ++y)
        std::memcpy(dstChroma + size_t(y) * dstRow, srcChroma + size_t(y) * srcRow, srcRow);
    return padded;
}

ComPtr<IMFMediaType> VideoType(const Options& options, REFGUID subtype, Colour colour = Colour::Unspecified) {
    ComPtr<IMFMediaType> type;
    Check(MFCreateMediaType(&type), "create recording media type");
    Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "set video media type");
    Check(type->SetGUID(MF_MT_SUBTYPE, subtype), "set recording video codec");
    unsigned codedWidth, codedHeight;
    CodedSize(options, codedWidth, codedHeight);
    Check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, codedWidth, codedHeight), "set recording size");
    Check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, options.fps, 1), "set recording frame rate");
    Check(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "set video pixel aspect");
    Check(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "set progressive video");
    if (colour != Colour::Unspecified) {
        Check(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, colour == Colour::Full ? MFNominalRange_0_255 : MFNominalRange_16_235),
              "set video range");
        Check(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709), "set video primaries");
        Check(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709), "set video transfer");
        Check(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709), "set video matrix");
    }
    return type;
}

// MFAudioFormat_Opus, which this toolchain's headers lack (WAVE_FORMAT_OPUS in the audio subtype base).
constexpr GUID kOpusSubtype = {0x0000704f, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// FLAME's MP3 or Opus as Media Foundation describes them: stereo, 48 kHz, one frame a sample.
ComPtr<IMFMediaType> EncodedAudioType(AudioCodec codec, unsigned bitsPerSecond, unsigned frameSamples) {
    ComPtr<IMFMediaType> type;
    Check(MFCreateMediaType(&type), "create encoded audio type");
    if (codec == AudioCodec::Mp3) {
        MPEGLAYER3WAVEFORMAT format{};
        format.wfx.wFormatTag = WAVE_FORMAT_MPEGLAYER3;
        format.wfx.nChannels = 2;
        format.wfx.nSamplesPerSec = 48000;
        format.wfx.nAvgBytesPerSec = bitsPerSecond / 8;
        format.wfx.nBlockAlign = 1;
        format.wfx.cbSize = MPEGLAYER3_WFX_EXTRA_BYTES;
        format.wID = MPEGLAYER3_ID_MPEG;
        format.fdwFlags = MPEGLAYER3_FLAG_PADDING_OFF;
        format.nBlockSize = static_cast<WORD>(bitsPerSecond / 8 * frameSamples / 48000);
        format.nFramesPerBlock = 1;
        Check(MFInitMediaTypeFromWaveFormatEx(type.Get(), &format.wfx, sizeof format), "describe MP3 audio");
        return type;
    }
    // The MP4 writer knows no Opus of its own: it takes the sample description as given.
    const Bytes description = OpusSampleDescription();
    Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "set Opus audio type");
    Check(type->SetGUID(MF_MT_SUBTYPE, kOpusSubtype), "set Opus audio format");
    Check(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "set Opus audio channels");
    Check(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), "set Opus audio rate");
    Check(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitsPerSecond / 8), "set Opus audio bitrate");
    Check(type->SetBlob(MF_MT_MPEG4_SAMPLE_DESCRIPTION, description.data(), static_cast<UINT32>(description.size())),
          "describe Opus audio");
    Check(type->SetUINT32(MF_MT_MPEG4_CURRENT_SAMPLE_ENTRY, 0), "select the Opus description");
    return type;
}

// Stereo 48 kHz 16-bit PCM, the input of the AAC encoder and of the MP4's AAC stream.
ComPtr<IMFMediaType> PcmType() {
    ComPtr<IMFMediaType> pcm;
    Check(MFCreateMediaType(&pcm), "create PCM audio type");
    Check(pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "set PCM audio type");
    Check(pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM), "set PCM audio format");
    Check(pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "set PCM audio channels");
    Check(pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), "set PCM audio rate");
    Check(pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "set PCM audio precision");
    Check(pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4), "set PCM audio alignment");
    Check(pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000), "set PCM audio byte rate");
    return pcm;
}

// ICodecAPI's IID; the SDK import library for it is not linked, so it is spelled out here.
constexpr GUID kCodecApiIid{0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
constexpr GUID kAv1Subtype{0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID& CodecSubtype(Codec codec) {
    return codec == Codec::H265 ? MFVideoFormat_HEVC : codec == Codec::AV1 ? kAv1Subtype : MFVideoFormat_H264;
}
const char* CodecName(Codec codec) { return codec == Codec::H265 ? "H.265" : codec == Codec::AV1 ? "AV1" : "H.264"; }
// How the graphics card's AV1 encoder weighs quality (100) against speed (0). A recording takes the fast end, a re-encode the
// best: docs/host.md, "The graphics card's AV1 settings", has the measurements.
constexpr UINT32 kAv1RecordingQuality = 0, kAv1ReencodeQuality = 100;
// Constant bit rate and a two-second keyframe interval (five seconds for offline hardware re-encodes), plus H.264 CABAC and four reference frames.
ComPtr<IMFAttributes> EncodingParameters(const Options& options, bool hardware, bool offlineReencode, bool tuned) {
    ComPtr<IMFAttributes> parameters;
    Check(MFCreateAttributes(&parameters, 4), "create video encoder settings");
    Check(parameters->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR), "set constant bit rate");
    Check(parameters->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, options.bitrate), "set video bit rate");
    const unsigned gopSeconds = hardware && offlineReencode ? 5u : 2u;
    Check(parameters->SetUINT32(CODECAPI_AVEncMPVGOPSize, options.fps * gopSeconds), "set keyframe interval");
    if (options.codec == Codec::H264) {
        Check(parameters->SetUINT32(CODECAPI_AVEncH264CABACEnable, TRUE), "enable CABAC");
        Check(parameters->SetUINT32(CODECAPI_AVEncVideoMaxNumRefFrame, 4), "set reference frames");
    }
    if (options.codec == Codec::H265) Check(parameters->SetUINT32(CODECAPI_AVEncMPVLevel, HevcLevel(options)), "set H.265 level");
    if (options.codec == Codec::AV1 && tuned)
        Check(parameters->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, offlineReencode ? kAv1ReencodeQuality : kAv1RecordingQuality),
              "set AV1 quality");
    return parameters;
}
// The same settings on an encoder used directly, plus no reordered frames (the MKV writer takes frames in order).
// Encoders only take them before their media types are set. Windows' H.264 encoder must accept them all; other
// encoders keep their defaults for any they do not offer (required: fail on any refused).
void ConfigureEncoder(ICodecAPI* codec, const Options& options, bool required) {
    auto set = [&](const GUID& property, VARTYPE type, ULONG number, const char* operation) {
        VARIANT value{};
        value.vt = type;
        if (type == VT_BOOL) value.boolVal = number ? VARIANT_TRUE : VARIANT_FALSE;
        else value.ulVal = number;
        const HRESULT result = codec->SetValue(&property, &value);
        if (required) Check(result, operation);
    };
    set(CODECAPI_AVEncCommonRateControlMode, VT_UI4, eAVEncCommonRateControlMode_CBR, "set constant bit rate");
    set(CODECAPI_AVEncCommonMeanBitRate, VT_UI4, options.bitrate, "set video bit rate");
    set(CODECAPI_AVEncMPVGOPSize, VT_UI4, options.fps * 2, "set keyframe interval");
    set(CODECAPI_AVEncMPVDefaultBPictureCount, VT_UI4, 0, "disable reordered video frames");
    if (options.codec == Codec::H264) {
        set(CODECAPI_AVLowLatencyMode, VT_BOOL, 1, "enable low-latency recording");
        set(CODECAPI_AVEncH264CABACEnable, VT_BOOL, 1, "enable CABAC");
        set(CODECAPI_AVEncVideoMaxNumRefFrame, VT_UI4, 4, "set reference frames");
    }
    if (options.codec == Codec::H265) set(CODECAPI_AVEncMPVLevel, VT_UI4, HevcLevel(options), "set H.265 level");
    if (options.codec == Codec::AV1) set(CODECAPI_AVEncCommonQualityVsSpeed, VT_UI4, kAv1RecordingQuality, "set AV1 quality");
}
// The first encoder Windows offers for the codec: the graphics card's or software (synchronous) ones as preferred.
// Only H.264 falls back to the other kind: Windows' software H.265 encoder is not good enough to record with, and AV1
// software is SVT-AV1. `quiet` leaves out the fallback warning (for the pre-flight probe, which the real search repeats).
// `allowFallback` lets a caller that needs genuinely-the-requested-kind-or-nothing (the real-time recorder's mandatory
// hardware, and the hardware-capability query) suppress H.264's own fallback too.
ComPtr<IMFActivate> FindEncoder(const GUID& subtype, bool hardware, std::string& name, bool quiet = false,
                                bool allowFallback = true) {
    const MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, subtype};
    const UINT32 first = hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT;
    const bool fallback = subtype == MFVideoFormat_H264 && allowFallback;
    for (const UINT32 flags : {first, first ^ (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT)}) {
        if (flags != first && !fallback) break;
        IMFActivate** found = nullptr;
        UINT32 count = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &output, &found,
                             &count)))
            continue;
        ComPtr<IMFActivate> chosen;
        for (UINT32 i = 0; i < count; ++i) {
            if (!chosen) chosen = found[i];
            found[i]->Release();
        }
        CoTaskMemFree(found);
        if (!chosen) continue;
        if (flags != first && !quiet)
            hostlog::Write("warn", LogSource(), hardware ? "No graphics card encoder for this codec; using a software one"
                                                          : "No software encoder for this codec; using the graphics card's");
        wchar_t friendly[128]{};
        if (SUCCEEDED(chosen->GetString(MFT_FRIENDLY_NAME_Attribute, friendly, 128, nullptr))) {
            char narrow[128]{};
            WideCharToMultiByte(CP_UTF8, 0, friendly, -1, narrow, sizeof narrow, nullptr, nullptr);
            name = narrow;
        }
        return chosen;
    }
    return nullptr;
}
// Whether the MP4 writer's video encoder is a graphics card's (those carry MFT_ENUM_HARDWARE_URL_Attribute).
bool HardwareEncoder(IMFSinkWriter* writer, DWORD stream) {
    ComPtr<IMFSinkWriterEx> ex;
    if (FAILED(writer->QueryInterface(__uuidof(IMFSinkWriterEx), reinterpret_cast<void**>(ex.GetAddressOf())))) return false;
    for (DWORD i = 0;; ++i) {
        GUID category{};
        ComPtr<IMFTransform> transform;
        if (FAILED(ex->GetTransformForStream(stream, i, &category, &transform))) return false;
        if (category != MFT_CATEGORY_VIDEO_ENCODER) continue;
        ComPtr<IMFAttributes> attributes;
        UINT32 length = 0;
        return SUCCEEDED(transform->GetAttributes(&attributes)) && attributes &&
               SUCCEEDED(attributes->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &length));
    }
}

// The time arithmetic every encoder shares. Times are 100 ns units; PCM is 48 kHz stereo 16-bit (4 bytes a sample
// frame); Matroska takes microseconds.
constexpr size_t kPcmFrameBytes = 4;
int64_t PcmSamples(int64_t ticks) { return ticks * 48000 / 10000000; }
int64_t PcmTicks(int64_t samples) { return samples * 10000000 / 48000; }
int64_t Microseconds(int64_t ticks) { return ticks / 10; }

struct AudioPacket { int64_t at; Bytes data; };

// What a failure while building a sample says it was doing.
struct SampleNames { const char *create, *buffer, *lock, *unlock, *length, *attach; };
constexpr SampleNames kAv1Sample{"create AV1 sample", "create AV1 sample buffer", "lock AV1 sample", "unlock AV1 sample",
                                 "set AV1 sample length", "attach AV1 sample"};
constexpr SampleNames kAudioSample{"create audio sample", "create audio sample buffer", "lock audio sample",
                                   "unlock audio sample", "set audio sample length", "attach audio sample"};
constexpr SampleNames kVideoSample{"create video sample", "create video sample buffer", "lock video input",
                                   "unlock video input", "set video input length", "attach video input"};
// A Media Foundation sample holding a copy of `data`; the caller stamps it.
ComPtr<IMFSample> MakeSample(const uint8_t* data, size_t size, const SampleNames& names) {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    Check(MFCreateSample(&sample), names.create);
    Check(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer), names.buffer);
    BYTE* bytes = nullptr;
    Check(buffer->Lock(&bytes, nullptr, nullptr), names.lock);
    std::memcpy(bytes, data, size);
    Check(buffer->Unlock(), names.unlock);
    Check(buffer->SetCurrentLength(static_cast<DWORD>(size)), names.length);
    Check(sample->AddBuffer(buffer.Get()), names.attach);
    return sample;
}

// What every implementation shares: the picture format the encoder took and its logging, game audio (trimmed to the
// start, encoded to MP3, Opus or AAC, or handed to the MP4 writer to encode), packetizing and the stream headers, the MKV, and the
// MP4 writer.
class VideoEncoderBase : public IVideoEncoder {
public:
    VideoEncoderBase(const VideoEncoderBase&) = delete;
    VideoEncoderBase& operator=(const VideoEncoderBase&) = delete;
    void Start(int64_t start) override { start_ = start; }
    void Audio(AudioChunk chunk) override {
        if (chunk.at < start_) {
            const size_t skip = static_cast<size_t>(PcmSamples(start_ - chunk.at)) * kPcmFrameBytes;
            if (skip >= chunk.data.size()) return;
            chunk.data.erase(chunk.data.begin(), chunk.data.begin() + static_cast<std::ptrdiff_t>(skip));
            chunk.at = start_;
        }
        if (!writer_ || audioEncoder_) {
            EncodeAudio(std::move(chunk));
            return;
        }
        WriteMp4Audio(chunk);
    }
    bool FullRange() const override { return colour_ == Colour::Full; }
    bool TenBit() const override { return tenBit_; }

protected:
    VideoEncoderBase(const Options& options, IStream* stream, int64_t start)
        : options_(options), stream_(stream), start_(start) {}

    Options options_;
    IStream* stream_;
    int64_t start_ = 0;
    // The picture format the encoder took (see PictureFormats); a fallback from the first choice is logged.
    bool tenBit_ = false;
    Colour colour_ = Colour::Unspecified;
    Bytes config_;
    Mkv mkv_;
    bool opened_ = false;
    ComPtr<IMFSinkWriter> writer_;
    DWORD videoStream_ = 0, audioStream_ = 0;

    void Accepted(const PictureFormat& format) {
        tenBit_ = format.tenBit;
        colour_ = format.colour;
        const unsigned asked = options_.bitrate;
        options_ = ForFormat(options_, format);
        if (options_.codec == Codec::H264) return;
        if (!format.tenBit) hostlog::Write("warn", LogSource(), std::string("The ") + CodecName(options_.codec) +
                                                                  " encoder refused 10-bit video; recording 8-bit");
        if (options_.bitrate != asked)
            hostlog::Write("info", LogSource(), "Auto video bitrate for 8-bit: " + std::to_string(options_.bitrate / 1000000) +
                                                   " Mbps (" + std::to_string(asked / 1000000) + " for 10-bit)");
        if (format.colour != Colour::Full)
            hostlog::Write("warn", LogSource(), std::string("The ") + CodecName(options_.codec) +
                                                   " encoder refused full range; recording limited range");
    }

    size_t Nv12Bytes() const { return static_cast<size_t>(options_.width) * options_.height * 3 / 2; }
    // `pixels` (from Pixels() below), padded up to the coded size the encoder was actually asked for (see
    // CodedSize/NeedsAv1Alignment): a no-op for every codec except AV1 hardware at a misaligned resolution.
    const Bytes& Sized(const Bytes& pixels, Bytes& padded) const {
        unsigned codedWidth, codedHeight;
        CodedSize(options_, codedWidth, codedHeight);
        return PadToCodedSize(pixels, options_.width, options_.height, codedWidth, codedHeight, tenBit_, padded);
    }
    // `given` as the picture format the encoder took: converted into `converted` where it is the other one.
    const Bytes& Pixels(const Bytes& given, Bytes& converted) const {
        const size_t nv12 = Nv12Bytes();
        if (tenBit_ && given.size() == nv12) converted = WidenTo10Bit(given, FullRange());
        else if (!tenBit_ && given.size() == nv12 * 2) converted = NarrowTo8Bit(given);
        const Bytes& pixels = converted.empty() ? given : converted;
        Require(pixels.size() == nv12 * (tenBit_ ? 2 : 1), "video frame has the wrong size for the encoder");
        return pixels;
    }

    // The MKV, with the codec configuration in config_ (empty for none).
    void OpenMkv(const std::string& codecId, VideoColour colour, const char* failure, const std::string& fourCC = {}) {
        Require(mkv_.Open(stream_, options_.width, options_.height, options_.fps, codecId, config_, colour, fourCC,
                          AudioKind()), failure);
        opened_ = true;
    }
    // The MKV of a Media Foundation encoder, once its first frame is out: the stream headers from the encoder if the
    // frame did not carry them.
    void OpenMkvFromEncoder(IMFTransform* transform) {
        if (config_.empty()) ReadHeader(transform);
        const char* id = options_.codec == Codec::H265 ? "V_MPEGH/ISO/HEVC"
                         : options_.codec == Codec::AV1 ? "V_AV1" : "V_MPEG4/ISO/AVC";
        VideoColour colour;
        if (colour_ != Colour::Unspecified) colour = {tenBit_ ? 10u : 8u, colour_ == Colour::Full};
        unsigned codedWidth = 0, codedHeight = 0;
        if (options_.codec == Codec::AV1 && config_.size() > 4 &&
            Av1CodedSize(config_.data() + 4, config_.size() - 4, codedWidth, codedHeight)) {
            char sizes[120];
            std::snprintf(sizes, sizeof sizes, "Encoder output %ux%u (recording %ux%u)", codedWidth, codedHeight,
                          options_.width, options_.height);
            // Larger is normal: some graphics cards only encode whole blocks (1088 lines for 1080). An MP4 leaves the extra ones out.
            const bool whole = codedWidth >= options_.width && codedHeight >= options_.height;
            hostlog::Write(whole ? "info" : "warn", LogSource(), std::string(sizes) +
                           (whole && (codedWidth != options_.width || codedHeight != options_.height) ? ": whole blocks, as this encoder needs" : ""));
        }
        OpenMkv(id, colour, "create buffered MKV");
    }

    // Some encoders write an invalid H.265 level or a low AV1 one; raised in place in a frame or the stream headers.
    void FixLevels(uint8_t* data, size_t size) {
        if (options_.codec == Codec::H265) RaiseHevcLevel(data, size, static_cast<uint8_t>(HevcLevel(options_)));
        if (options_.codec == Codec::AV1)
            FixAv1Sequence(data, size, static_cast<uint8_t>(Av1Level(options_)), colour_ == Colour::Full);
    }
    // An encoded frame as a Matroska block; `config` takes the codec configuration the frame carries.
    bool Packetize(const uint8_t* data, size_t size, Bytes& packet, Bytes& config, bool& key) {
        if (options_.codec == Codec::H265) return HevcPacket(data, size, packet, config, key);
        if (options_.codec == Codec::AV1) return Av1Packet(data, size, packet, config, key);
        return AvcPacket(data, size, packet, config, key);
    }
    bool Packetize(const uint8_t* data, size_t size, Bytes& packet, bool& key) {
        return Packetize(data, size, packet, config_, key);
    }
    // The configuration record from the encoder's own output type, for an encoder whose frames did not carry it.
    void ReadHeader(IMFTransform* transform) {
        ComPtr<IMFMediaType> type;
        UINT32 size = 0;
        Check(transform->GetOutputCurrentType(0, &type), "read video encoder configuration");
        if (SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size) {
            Bytes header(size), ignored;
            Check(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), size, nullptr), "read video stream headers");
            bool headerKey = false;
            FixLevels(header.data(), header.size());
            if (options_.codec == Codec::H264 && header[0] == 1) config_ = std::move(header);
            else Packetize(header.data(), header.size(), ignored, headerKey);
        }
        Require(!config_.empty(), "video encoder did not provide its stream headers");
    }

    // The MP4 writer, over the buffered stream emptied and rewound (a try that failed may have written to it).
    void CreateMp4Writer(bool hardware) {
        writer_.Reset();
        LARGE_INTEGER beginning{};
        ULARGE_INTEGER empty{};
        Check(stream_->SetSize(empty), "reset MP4 buffer");
        Check(stream_->Seek(beginning, STREAM_SEEK_SET, nullptr), "rewind MP4 buffer");
        ComPtr<IMFByteStream> bytes;
        ComPtr<IMFAttributes> attributes;
        Check(MFCreateMFByteStreamOnStream(stream_, &bytes), "create buffered MP4 stream");
        Check(MFCreateAttributes(&attributes, 2), "create MP4 writer attributes");
        Check(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4), "set MP4 container");
        if (hardware)
            Check(attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE), "enable hardware video encoding");
        Check(MFCreateSinkWriterFromURL(nullptr, bytes.Get(), attributes.Get(), &writer_), "create MP4 writer");
    }
    // What the sound is made with.
    AudioCodec AudioKind() const { return ResolveAudio(options_.audioCodec); }
    // The MP4's audio stream: FLAME's or Opus's frames written as they are, or AAC, written from PCM. A Windows that
    // will not take the first two into an MP4 gets AAC.
    void AddMp4Audio() {
        if (AudioKind() != AudioCodec::Aac) {
            StartAudioEncoder();
            const ComPtr<IMFMediaType> encoded = EncodedAudioType(AudioKind(), options_.audioBitrate, audioEncoder_->FrameSamples());
            const HRESULT added = writer_->AddStream(encoded.Get(), &audioStream_);
            if (SUCCEEDED(added)) {
                Check(writer_->SetInputMediaType(audioStream_, encoded.Get(), nullptr), "set MP4 audio input");
                return;
            }
            char message[120];
            std::snprintf(message, sizeof message, "Windows does not write %s into MP4 (0x%08lx); using AAC",
                          AudioCodecName(AudioKind()), static_cast<unsigned long>(added));
            hostlog::Write("warn", LogSource(), message);
            audioEncoder_.reset();
            options_.audioCodec = AudioCodec::Aac;
        }
        const ComPtr<IMFMediaType> audioOut = ChooseAac(options_.audioBitrate).type;
        Check(writer_->AddStream(audioOut.Get(), &audioStream_), "add MP4 audio stream");
        const ComPtr<IMFMediaType> audioIn = PcmType();
        Check(writer_->SetInputMediaType(audioStream_, audioIn.Get(), nullptr), "set MP4 audio input");
    }
    void WriteMp4Audio(const AudioChunk& chunk) {
        const ComPtr<IMFSample> sample = MakeSample(chunk.data.data(), chunk.data.size(), kAudioSample);
        Check(sample->SetSampleTime(chunk.at - start_), "set audio timestamp");
        Check(sample->SetSampleDuration(PcmTicks(static_cast<int64_t>(chunk.data.size() / kPcmFrameBytes))),
              "set audio duration");
        Check(writer_->WriteSample(audioStream_, sample.Get()), "encode MP4 audio");
    }
    void FinalizeMp4() {
        if (audioEncoder_) FinishAudioEncoder();
        Check(writer_->Finalize(), "finalize MP4 recording");
        writer_.Reset();
    }

    // The MKV's audio encoder.
    void StartAudio() {
        if (AudioKind() != AudioCodec::Aac) {
            StartAudioEncoder();
            return;
        }
        const AacChoice aac = ChooseAac(options_.audioBitrate);
        aac_ = aac.encoder;
        Check(aac_->SetInputType(0, PcmType().Get(), 0), "set AAC encoder input");
        Check(aac_->SetOutputType(0, aac.type.Get(), 0), "set AAC encoder output");
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "initialize audio encoding");
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start audio encoding");
    }
    // The end of the MKV's audio: everything the encoder still holds.
    void FlushAudio() {
        if (audioEncoder_) {
            FinishAudioEncoder();
            return;
        }
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording audio");
        Check(aac_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush audio encoder");
        DrainAac();
    }
    // Packets that came out before the video encoder gave its header go in once the MKV is open.
    void WritePendingAudio() {
        for (const auto& audio : audio_) WriteAudio(audio);
        audio_.clear();
    }

private:
    // One of the two makes the audio; an MP4's AAC is the writer's to make.
    ComPtr<IMFTransform> aac_;
    std::unique_ptr<AudioEncoder> audioEncoder_;
    std::vector<AudioPacket> audio_;
    // The time of the first PCM sample fed, the samples fed, and the encoded frames out.
    int64_t audioStart_ = -1;
    uint64_t samples_ = 0, frames_ = 0, fed_ = 0;

    void StartAudioEncoder() {
        audioEncoder_ = MakeAudioEncoder(AudioKind(), options_.audioBitrate);
        Require(audioEncoder_ != nullptr, "start the audio encoder");
        hostlog::Write("info", LogSource(), std::string("Audio: ") + AudioCodecName(AudioKind()) + ", " +
                                               std::to_string(options_.audioBitrate / 1000) + " kb/s");
    }
    void FinishAudioEncoder() {
        if (audioStart_ < 0) return;  // no sound was ever fed
        AudioEncoder::Frames frames;
        Require(audioEncoder_->Finish(frames), "finish the game audio");
        PutFrames(frames);
    }
    void PutFrames(AudioEncoder::Frames& frames) {
        for (Bytes& frame : frames) Put({audioStart_ - start_ + audioEncoder_->FrameTime(frames_++), std::move(frame)});
    }
    // Game audio for the MKV, or for an MP4's MP3 or Opus. Silence fills any gap so the stream stays on the game's sample clock.
    void EncodeAudio(AudioChunk chunk) {
        if (audioStart_ < 0) audioStart_ = chunk.at;
        const int64_t due = PcmSamples(chunk.at - audioStart_);
        if (due > static_cast<int64_t>(samples_)) {
            Feed(Bytes((static_cast<size_t>(due) - samples_) * kPcmFrameBytes, 0));
            samples_ = static_cast<uint64_t>(due);
        }
        samples_ += chunk.data.size() / kPcmFrameBytes;
        Feed(std::move(chunk.data));
    }
    void Feed(Bytes pcm) {
        if (!audioEncoder_) {
            FeedAac(std::move(pcm));
            return;
        }
        AudioEncoder::Frames frames;
        Require(audioEncoder_->Encode(pcm.data(), pcm.size(), frames), "encode game audio");
        PutFrames(frames);
    }
    void FeedAac(Bytes pcm) {
        const ComPtr<IMFSample> sample = MakeSample(pcm.data(), pcm.size(), kAudioSample);
        // The AAC encoder rejects samples without a timestamp (MF_E_NO_SAMPLE_TIMESTAMP).
        const int64_t frames = static_cast<int64_t>(pcm.size() / kPcmFrameBytes);
        Check(sample->SetSampleTime(PcmTicks(static_cast<int64_t>(fed_))), "set AAC input timestamp");
        Check(sample->SetSampleDuration(PcmTicks(frames)), "set AAC input duration");
        fed_ += static_cast<uint64_t>(frames);
        HRESULT hr = aac_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            DrainAac();
            hr = aac_->ProcessInput(0, sample.Get(), 0);
        }
        Check(hr, "submit game audio to the AAC encoder");
        DrainAac();
    }
    // Takes the AAC frames the encoder has ready; each is stamped by its frame count from the first sample fed.
    void DrainAac() {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO info{};
            Check(aac_->GetOutputStreamInfo(0, &info), "get AAC buffer size");
            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buffer;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                Check(MFCreateSample(&sample), "create AAC sample");
                Check(MFCreateMemoryBuffer(info.cbSize, &buffer), "create AAC buffer");
                Check(sample->AddBuffer(buffer.Get()), "attach AAC buffer");
            }
            MFT_OUTPUT_DATA_BUFFER output{};
            output.pSample = sample.Get();
            DWORD status = 0;
            const HRESULT hr = aac_->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) output.pEvents->Release();
            if (output.pSample && output.pSample != sample.Get()) sample.Attach(output.pSample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
            Check(hr, "encode game audio");
            Require(sample != nullptr, "AAC encoder returned no sample");
            Check(sample->ConvertToContiguousBuffer(&buffer), "read encoded AAC sample");
            BYTE* bytes = nullptr;
            DWORD length = 0;
            Check(buffer->Lock(&bytes, nullptr, &length), "lock encoded AAC sample");
            AudioPacket packet{audioStart_ - start_ + AacFrameTime(frames_++), Bytes(bytes, bytes + length)};
            Check(buffer->Unlock(), "unlock encoded AAC sample");
            Put(std::move(packet));
        }
    }
    void Put(AudioPacket packet) {
        if (opened_ || writer_) WriteAudio(packet);
        else {
            Require(audio_.size() < 1000, "video encoder did not produce a header; audio buffer is full");
            audio_.push_back(std::move(packet));
        }
    }
    void WriteAudio(const AudioPacket& packet) {
        if (writer_) {
            const ComPtr<IMFSample> sample = MakeSample(packet.data.data(), packet.data.size(), kAudioSample);
            Check(sample->SetSampleTime(packet.at), "set audio timestamp");
            Check(sample->SetSampleDuration(audioEncoder_->FrameTime(1)), "set audio duration");
            Check(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE), "mark audio frame");
            Check(writer_->WriteSample(audioStream_, sample.Get()), "write MP4 audio");
            return;
        }
        Require(mkv_.Packet(2, Microseconds(packet.at), true, packet.data.data(), packet.data.size()),
                "write game audio to MKV");
    }
};

// Uncompressed NV12 in MKV.
class RawNv12Encoder final : public VideoEncoderBase {
public:
    RawNv12Encoder(const Options& options, IStream* stream, int64_t start) : VideoEncoderBase(options, stream, start) {}
    void Open() {
        Require(!options_.mp4, "raw video output requires Matroska");
        tenBit_ = false;
        colour_ = Colour::Limited;
        OpenMkv("V_UNCOMPRESSED", VideoColour{8u, false}, "create raw NV12 MKV", "NV12");
        StartAudio();
        hostlog::Write("info", LogSource(), "Recording uncompressed NV12 video in MKV");
    }
    void Frame(const Bytes& given, int64_t time, int64_t) override {
        Require(given.size() == Nv12Bytes(), "raw video frame is not NV12");
        Require(mkv_.Packet(1, Microseconds(time), true, given.data(), given.size()),
                "write uncompressed video to MKV; check disk space and drive speed");
    }
    void Finish() override {
        FlushAudio();
        Require(opened_ && mkv_.Close(), "finalize raw MKV recording");
    }
};

}

// PyroWave open on the graphics card for one picture size: the library, its Vulkan device and the encoder. Each frame is
// coded by itself, with its own byte budget, so nothing of one recording is left for the next.
class PyrowaveSession {
public:
    PyrowaveSession(unsigned width, unsigned height) : width_(width), height_(height) {
        api_.Load();
        PyrowaveApi::Check(api_.createDevice(&api_.device), "create a Vulkan device (check the GPU and Vulkan runtime)");
        const PyrowaveEncoderCreateInfo create{api_.device, static_cast<int>(width), static_cast<int>(height), kPyrowave420};
        PyrowaveApi::Check(api_.createEncoder(&create, &api_.encoder), "create the GPU encoder");
    }
    bool Fits(unsigned width, unsigned height) const { return width == width_ && height == height_; }
    const PyrowaveApi& Api() const { return api_; }

private:
    PyrowaveApi api_;
    unsigned width_, height_;
};

namespace {

// PyroWave's current C API accepts CPU NV12 input and submits the actual encode to Vulkan. Its packets use a
// private per-frame length table inside a Matroska V_PYROWAVE track; the game audio is an ordinary track.
class PyrowaveEncoder final : public VideoEncoderBase {
public:
    PyrowaveEncoder(const Options& options, IStream* stream, int64_t start) : VideoEncoderBase(options, stream, start) {}

    // `kept`, if given: a session to use when it has this picture size, and where a new one is left for the next recording.
    void Open(std::shared_ptr<PyrowaveSession>* kept = nullptr) {
        Require(!options_.mp4 && options_.pyrowave && !options_.rawOutput,
                "PyroWave requires its capture-only Matroska output");
        budget_ = PyrowaveFrameBudget(options_.bitrate, options_.fps);
        Require(budget_ > 0, "PyroWave frame byte budget is zero");
        tenBit_ = false;
        colour_ = Colour::Full;
        if (kept && *kept && (*kept)->Fits(options_.width, options_.height)) {
            session_ = *kept;
        } else {
            if (kept) kept->reset();        // one at a time on the graphics card
            session_ = std::make_shared<PyrowaveSession>(options_.width, options_.height);
            // Upload images and Vulkan pipelines are allocated lazily on the first encode.
            Bytes black(Nv12Bytes(), 128);
            std::fill_n(black.begin(), Nv12Bytes() * 2 / 3, uint8_t{0});
            Encode(black);
            if (kept) *kept = session_;
        }
        config_ = {'P', 'W', 'V', '1'};
        AppendLe32(config_, options_.width);
        AppendLe32(config_, options_.height);
        AppendLe32(config_, options_.fps);
        AppendLe32(config_, static_cast<uint32_t>(budget_));
        config_.push_back(static_cast<uint8_t>(kPyrowaveNv12));
        Require(mkv_.Open(stream_, options_.width, options_.height, options_.fps, "V_PYROWAVE", config_,
                          VideoColour{8u, true}, {}, AudioKind()), "create PyroWave Matroska recording");
        opened_ = true;
        StartAudio();
    }
    size_t FrameBytes() const { return budget_; }

    void Frame(const Bytes& pixels, int64_t time, int64_t) override {
        const Bytes& frame = Encode(pixels);
        Require(mkv_.Packet(1, Microseconds(time), true, frame.data(), frame.size()), "write PyroWave frame to Matroska");
    }

    void Finish() override {
        FlushAudio();
        Require(opened_ && mkv_.Close(), "finalize PyroWave Matroska recording");
        session_.reset();
    }

private:
    const Bytes& Encode(const Bytes& pixels) {
        Require(pixels.size() == Nv12Bytes(), "PyroWave input frame is not NV12");
        PyrowaveCpuBuffer input{};
        // The C API's input pointers are not const, but encode_cpu only reads them.
        input.data[0] = const_cast<uint8_t*>(pixels.data());
        input.data[1] = const_cast<uint8_t*>(pixels.data() + Nv12Bytes() * 2 / 3);
        input.rowStride[0] = options_.width;
        input.rowStride[1] = options_.width;
        input.planeSize[0] = Nv12Bytes() * 2 / 3;
        input.planeSize[1] = Nv12Bytes() / 3;
        input.width = static_cast<int>(options_.width);
        input.height = static_cast<int>(options_.height);
        input.format = kPyrowaveNv12;
        const PyrowaveRateControl rate{budget_};
        const PyrowaveApi& api = session_->Api();
        PyrowaveApi::Check(api.encodeCpu(api.encoder, &input, &rate), "encode a frame");

        size_t packetCount = 0;
        PyrowaveApi::Check(api.computePackets(api.encoder, budget_, &packetCount), "size frame packets");
        Require(packetCount > 0 && packetCount <= 4096, "PyroWave returned an invalid packet count");
        packets_.resize(packetCount);
        const size_t capacity = budget_ + packetCount * 64;
        encoded_.resize(capacity);
        size_t writtenPackets = packetCount;
        PyrowaveApi::Check(api.packetize(api.encoder, packets_.data(), budget_, &writtenPackets, encoded_.data(),
                                         encoded_.size()), "packetize a frame");
        Require(writtenPackets > 0 && writtenPackets <= packetCount, "PyroWave returned an invalid packet count");
        frame_.clear();
        frame_.reserve(capacity + 4 + packetCount * 4);
        AppendLe32(frame_, static_cast<uint32_t>(writtenPackets));
        for (size_t i = 0; i < writtenPackets; ++i) {
            const PyrowavePacket& packet = packets_[i];
            Require(packet.offset <= encoded_.size() && packet.size <= encoded_.size() - packet.offset &&
                        packet.size <= std::numeric_limits<uint32_t>::max(),
                    "PyroWave returned an invalid packet range");
            AppendLe32(frame_, static_cast<uint32_t>(packet.size));
            frame_.insert(frame_.end(), encoded_.begin() + static_cast<std::ptrdiff_t>(packet.offset),
                          encoded_.begin() + static_cast<std::ptrdiff_t>(packet.offset + packet.size));
        }
        return frame_;
    }

    std::shared_ptr<PyrowaveSession> session_;
    size_t budget_ = 0;
    std::vector<PyrowavePacket> packets_;
    Bytes encoded_, frame_;
};

// SVT-AV1 at 10-bit full range, into the MKV or (passed through as is) the MP4 writer.
class SvtAv1Encoder final : public VideoEncoderBase {
public:
    SvtAv1Encoder(const Options& options, IStream* stream, int64_t start, SvtAv1Mode mode, unsigned crf)
        : VideoEncoderBase(options, stream, start), mode_(mode), crf_(crf) {}
    // False, with Error() saying why, if SVT-AV1 refused the settings.
    bool Open() {
        auto svt = std::make_unique<SvtAv1>();
        if (!svt->Open(options_.width, options_.height, options_.fps, options_.bitrate, true, mode_, crf_,
                       mode_ == SvtAv1Mode::Offline ? options_.encoderThreads : 0)) {
            error_ = svt->Error();
            return false;
        }
        tenBit_ = true;
        colour_ = Colour::Full;
        Bytes ignored;
        bool key = false;
        if (!Packetize(svt->Header().data(), svt->Header().size(), ignored, config_, key) || config_.empty()) {
            error_ = "unreadable sequence header";
            config_.clear();
            return false;
        }
        if (options_.mp4) {
            CreateMp4Writer(false);
            auto video = VideoType(options_, kAv1Subtype, colour_);
            Check(video->SetUINT32(MF_MT_AVG_BITRATE, options_.bitrate), "set MP4 video bitrate");
            Check(video->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, svt->Header().data(), static_cast<UINT32>(svt->Header().size())),
                  "set AV1 sequence header");
            Check(writer_->AddStream(video.Get(), &videoStream_), "add MP4 AV1 stream");
            Check(writer_->SetInputMediaType(videoStream_, video.Get(), nullptr), "set MP4 AV1 input");
            AddMp4Audio();
            Check(writer_->BeginWriting(), "start MP4 writer");
        } else {
            OpenMkv("V_AV1", VideoColour{10u, true}, "create buffered MKV");
            StartAudio();
        }
        if (options_.kept) options_.kept->Begin(svt->Header());
        svt_ = std::move(svt);
        hostlog::Write("info", LogSource(), "Encoding AV1 with SVT-AV1 (preset " + std::to_string(svt_->Preset()) + ", " +
                                               std::to_string(options_.width) + "x" + std::to_string(options_.height) +
                                               " 10-bit full range)");
        return true;
    }
    const std::string& Error() const { return error_; }
    bool Background(bool on) override { return svt_->SetBackground(on); }
    bool Has(int64_t time) override { return options_.kept && options_.kept->Has(time); }
    void Frame(const Bytes& given, int64_t time, int64_t) override {
        if (Has(time))
            if (Bytes frame; options_.kept->Next(frame)) {
                Put(time, frame);
                return;
            }
        Bytes converted;
        const Bytes& pixels = Pixels(given, converted);
        if (!svt_->Send(pixels.data(), time)) throw Failure{svt_->Error()};
        Write(svt_->Take());
        const std::string error = svt_->Error();
        if (!error.empty()) throw Failure{error};
    }
    void Finish() override {
        const bool finished = svt_->Finish();
        Write(svt_->Take());
        if (!finished) throw Failure{svt_->Error()};
        if (writer_) {
            FinalizeMp4();
            return;
        }
        FlushAudio();
        Require(mkv_.Close(), "finalize MKV recording");
    }

private:
    SvtAv1Mode mode_;
    unsigned crf_;
    std::unique_ptr<SvtAv1> svt_;
    std::string error_;
    // Hands SVT-AV1's finished frames to the MKV or MP4.
    void Write(const std::vector<SvtAv1::Packet>& packets) {
        for (const SvtAv1::Packet& encoded : packets) {
            Put(encoded.time, encoded.data);
            if (options_.kept) options_.kept->Add(encoded.time, encoded.data);
        }
    }
    void Put(int64_t time, const Bytes& encoded) {
        Bytes packet, ignored;
        bool key = false;
        Require(Packetize(encoded.data(), encoded.size(), packet, ignored, key), "SVT-AV1 produced invalid data");
        if (!writer_) {
            Require(mkv_.Packet(1, Microseconds(time), key, packet.data(), packet.size()), "write video to MKV");
            return;
        }
        const ComPtr<IMFSample> sample = MakeSample(packet.data(), packet.size(), kAv1Sample);
        Check(sample->SetSampleTime(time), "set AV1 timestamp");
        Check(sample->SetSampleDuration(10000000 / options_.fps), "set AV1 duration");
        if (key) Check(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE), "mark AV1 keyframe");
        Check(writer_->WriteSample(videoStream_, sample.Get()), "write MP4 AV1 frame");
    }
};

// Never destroyed: a call left behind may still be going on when the game exits.
LeftBehind& Closings() {
    static LeftBehind& closings = *new LeftBehind();
    return closings;
}
// How long the recorder waits for an encoder to close before it goes on without it.
constexpr std::chrono::milliseconds kCloseWait{300};

// Closes a graphics card's encoder on a thread of its own. AMD's H.264 encoder now and then never returned from this, with
// frames still in it, about once in 40 to 50 recordings, and took the recorder with it. A new encoder opens and works
// while an old one hangs there. The frames still in it are thrown away first, so that there is less to wait for.
void CloseEncoder(ComPtr<IMFTransform>& transform, ComPtr<IMFActivate>& activate, ComPtr<IMFMediaEventGenerator>& events) {
    struct Parts {
        ComPtr<IMFTransform> transform;
        ComPtr<IMFActivate> activate;
        ComPtr<IMFMediaEventGenerator> events;
        std::atomic<const char*> step{"throwing its frames away"};
    };
    const auto parts = std::make_shared<Parts>();
    parts->transform.Swap(transform);
    parts->activate.Swap(activate);
    parts->events.Swap(events);
    const auto close = [parts] {
        std::unique_ptr<Runtime> runtime;       // Media Foundation stays up for as long as this takes
        try { runtime = std::make_unique<Runtime>(); } catch (const Failure&) {}
        if (parts->transform) {
            parts->transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            parts->step = "ending its stream";
            parts->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        parts->step = "shutting down";
        if (parts->activate) parts->activate->ShutdownObject();
        parts->step = "being released";
        parts->events.Reset();
        parts->transform.Reset();
        parts->activate.Reset();
    };
    const std::string source = LogSource();
    if (Closings().Run(close, kCloseWait, [source](std::chrono::milliseconds took) {
            hostlog::Write("info", source, "The video encoder that was left behind closed after " + std::to_string(took.count()) + " ms");
        }))
        return;
    hostlog::Write("warn", source, "The video encoder hangs while closing (" + std::string(parts->step.load()) +
                                       "); it is left behind and nothing is lost (" + std::to_string(Closings().Running()) +
                                       " left behind now)");
}

// A Media Foundation encoder driven directly, into the MKV: a graphics card's (asynchronous: events say when it takes
// a frame and has one) or a synchronous one such as Windows' H.264.
class MfMkvEncoder final : public VideoEncoderBase {
public:
    MfMkvEncoder(const Options& options, IStream* stream, int64_t start) : VideoEncoderBase(options, stream, start) {}
    ~MfMkvEncoder() override {
        CloseEncoder(transform_, activate_, events_);
    }
    void Open() {
        const Options options = options_;
        const GUID& subtype = CodecSubtype(options.codec);
        std::string name = "Windows H.264 encoder";
        if (options.codec != Codec::H264 || options.hardware)
            activate_ = FindEncoder(subtype, options.hardware || options.codec != Codec::H264, name, /*quiet=*/false,
                                    /*allowFallback=*/false);
        if (options.codec == Codec::H264 && !options.hardware) {
            if (!activate_)
                Check(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                       __uuidof(IMFTransform), reinterpret_cast<void**>(transform_.GetAddressOf())),
                      "create native H.264 encoder");
            else
                Check(activate_->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(transform_.GetAddressOf())),
                      "start the video encoder");
        } else {
            Require(activate_ != nullptr, options.codec == Codec::AV1
                                              ? "no graphics card AV1 encoder found"
                                              : options.codec == Codec::H265
                                                    ? "no graphics card H.265 encoder found (pick H.264 or AV1)"
                                                    : "no graphics card H.264 encoder found");
            Check(activate_->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(transform_.GetAddressOf())),
                  "start the video encoder");
        }
        ComPtr<IMFAttributes> attributes;
        UINT32 async = FALSE;
        if (SUCCEEDED(transform_->GetAttributes(&attributes)) && SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async)) &&
            async) {
            Check(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "unlock the video encoder");
            Check(transform_.As(&events_), "get video encoder events");
        }
        ComPtr<ICodecAPI> codec;
        const HRESULT reached = transform_->QueryInterface(kCodecApiIid, reinterpret_cast<void**>(codec.GetAddressOf()));
        // Windows' own H.264 encoder must take every setting; others keep their defaults for any they lack.
        const bool windowsH264 = options.codec == Codec::H264 && !activate_;
        if (windowsH264) Check(reached, "get encoder configuration");
        if (codec) ConfigureEncoder(codec.Get(), options, windowsH264);
        unsigned configured = options.bitrate;
        auto output = VideoType(options, subtype);
        HRESULT typed = E_FAIL;
        for (const PictureFormat& format : PictureFormats(options.codec)) {
            const Options use = ForFormat(options, format);
            if (codec && use.bitrate != configured) {
                ConfigureEncoder(codec.Get(), use, false);
                configured = use.bitrate;
            }
            output = VideoType(options, subtype, format.colour);
            Check(output->SetUINT32(MF_MT_AVG_BITRATE, use.bitrate), "set recording bitrate");
            if (options.codec == Codec::H264)
                Check(output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High), "set AVC profile");
            if (options.codec == Codec::H265) {
                Check(output->SetUINT32(MF_MT_MPEG2_PROFILE, format.tenBit ? eAVEncH265VProfile_Main_420_10
                                                                          : eAVEncH265VProfile_Main_420_8),
                      "set H.265 profile");
                Check(output->SetUINT32(MF_MT_MPEG2_LEVEL, HevcLevel(use)), "set H.265 level");
            }
            typed = transform_->SetOutputType(0, output.Get(), 0);
            if (FAILED(typed)) continue;
            auto input = VideoType(options, format.tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12, format.colour);
            typed = transform_->SetInputType(0, input.Get(), 0);
            if (SUCCEEDED(typed)) {
                Accepted(format);
                break;
            }
        }
        Check(typed, "set video encoder formats");
        char sizes[160];
        std::snprintf(sizes, sizeof sizes, "Encoder input %ux%u %s %s range", options.width, options.height,
                      tenBit_ ? "P010 (10-bit)" : "NV12 (8-bit)",
                      colour_ == Colour::Full ? "full" : colour_ == Colour::Limited ? "limited" : "default");
        hostlog::Write("info", LogSource(), sizes);
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "initialize video encoding");
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start video encoding");
        hostlog::Write("info", LogSource(), std::string("Encoding ") + CodecName(options.codec) + " with " + name);
        StartAudio();
    }
    void Frame(const Bytes& given, int64_t time, int64_t duration) override {
        Bytes converted, padded;
        const Bytes& pixels = Sized(Pixels(given, converted), padded);
        const ComPtr<IMFSample> sample = MakeSample(pixels.data(), pixels.size(), kVideoSample);
        Check(sample->SetSampleTime(time), "set video timestamp");
        Check(sample->SetSampleDuration(duration), "set video frame duration");
        if (events_) {
            WaitFor([&] { return wanted_ > 0; }, "the video encoder stopped taking frames");
            Check(transform_->ProcessInput(0, sample.Get(), 0), "submit game video frame");
            --wanted_;
            Pump();
            return;
        }
        HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            Output();
            hr = transform_->ProcessInput(0, sample.Get(), 0);
        }
        Check(hr, "submit game video frame");
        Output();
    }
    void Finish() override {
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording stream");
        Check(transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush video encoder");
        if (events_) WaitFor([&] { return drained_; }, "the video encoder did not finish");
        else Output();
        FlushAudio();
        Require(opened_ && mkv_.Close(), "finalize MKV recording");
    }

private:
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFActivate> activate_;
    // An asynchronous (hardware) encoder: its events, the inputs it has asked for, and whether it has drained.
    ComPtr<IMFMediaEventGenerator> events_;
    unsigned wanted_ = 0;
    bool drained_ = false;

    enum class Got { Nothing, Frame, NewFormat };
    // Takes one encoded frame from the video encoder into the MKV.
    Got OutputOne() {
        MFT_OUTPUT_STREAM_INFO info{};
        Check(transform_->GetOutputStreamInfo(0, &info), "get encoded video buffer size");
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            Check(MFCreateSample(&sample), "create encoded video sample");
            const DWORD size = info.cbSize ? info.cbSize : options_.width * options_.height * 3 / 2;
            Check(MFCreateMemoryBuffer(size, &buffer), "create encoded video buffer");
            Check(sample->AddBuffer(buffer.Get()), "attach encoded video buffer");
        }
        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = sample.Get();
        DWORD status = 0;
        const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (output.pSample && output.pSample != sample.Get()) sample.Attach(output.pSample);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return Got::Nothing;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> type;
            Check(transform_->GetOutputAvailableType(0, 0, &type), "read the video encoder's new format");
            Check(transform_->SetOutputType(0, type.Get(), 0), "accept the video encoder's new format");
            return Got::NewFormat;
        }
        Check(hr, "encode recording video");
        Require(sample != nullptr, "video encoder returned no sample");
        Check(sample->ConvertToContiguousBuffer(&buffer), "read encoded video sample");
        BYTE* bytes = nullptr;
        DWORD length = 0;
        Check(buffer->Lock(&bytes, nullptr, &length), "lock encoded video sample");
        Bytes packet;
        bool key = false;
        FixLevels(bytes, length);
        const bool valid = Packetize(bytes, length, packet, key);
        Check(buffer->Unlock(), "unlock encoded video sample");
        Require(valid, "video encoder produced invalid data");
        if (!opened_) OpenMkvFromEncoder(transform_.Get());
        LONGLONG time = 0;
        Check(sample->GetSampleTime(&time), "read encoded video timestamp");
        Require(mkv_.Packet(1, Microseconds(time), key, packet.data(), packet.size()), "write video to MKV");
        WritePendingAudio();
        return Got::Frame;
    }
    // A synchronous encoder: everything it has ready.
    void Output() {
        while (OutputOne() != Got::Nothing) {}
    }
    // An asynchronous encoder: handles the events it has queued (requests for frames, frames ready, drained).
    void Pump() {
        for (;;) {
            ComPtr<IMFMediaEvent> event;
            const HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) return;
            Check(hr, "read video encoder events");
            MediaEventType type = MEUnknown;
            HRESULT status = S_OK;
            Check(event->GetType(&type), "read video encoder event");
            Check(event->GetStatus(&status), "read video encoder event status");
            Check(status, "video encoder failed");
            if (type == METransformNeedInput) ++wanted_;
            else if (type == METransformHaveOutput) while (OutputOne() == Got::NewFormat) {}
            else if (type == METransformDrainComplete) drained_ = true;
        }
    }
    template <class F> void WaitFor(F ready, const char* failure) {
        const auto begin = std::chrono::steady_clock::now();
        for (;;) {
            Pump();
            if (ready()) return;
            const auto waited = std::chrono::steady_clock::now() - begin;
            Require(waited < std::chrono::seconds(10), failure);
            if (waited < std::chrono::milliseconds(2)) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

// A Media Foundation encoder inside the MP4 sink writer, which also muxes the audio.
class MfMp4Encoder final : public VideoEncoderBase {
public:
    MfMp4Encoder(const Options& options, IStream* stream, int64_t start, bool offlineReencode)
        : VideoEncoderBase(options, stream, start), offlineReencode_(offlineReencode) {}
    // An attempt that ends without Finish drops the frames still queued in the writer rather than encoding them.
    ~MfMp4Encoder() override {
        if (writer_) writer_->Flush(MF_SINK_WRITER_ALL_STREAMS);
    }
    void Open() {
        const Options options = options_;
        const GUID& subtype = CodecSubtype(options.codec);
        auto configureVideo = [&](bool hardware, const PictureFormat& format, bool tuned) {
            const Options use = ForFormat(options, format);
            CreateMp4Writer(hardware);
            auto videoOut = VideoType(options, subtype, format.colour);
            if (options.codec == Codec::H264)
                Check(videoOut->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High), "set H.264 profile");
            if (options.codec == Codec::H265) {
                Check(videoOut->SetUINT32(MF_MT_MPEG2_PROFILE, format.tenBit ? eAVEncH265VProfile_Main_420_10
                                                                             : eAVEncH265VProfile_Main_420_8),
                      "set H.265 profile");
                Check(videoOut->SetUINT32(MF_MT_MPEG2_LEVEL, HevcLevel(use)), "set H.265 level");
            }
            Check(videoOut->SetUINT32(MF_MT_AVG_BITRATE, use.bitrate), "set MP4 video bitrate");
            const HRESULT added = writer_->AddStream(videoOut.Get(), &videoStream_);
            if (FAILED(added)) return added;
            auto videoIn = VideoType(options, format.tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12, format.colour);
            const HRESULT set = writer_->SetInputMediaType(videoStream_, videoIn.Get(),
                                                            EncodingParameters(use, hardware, offlineReencode_, tuned).Get());
            if (SUCCEEDED(set) && options.codec != Codec::H264 && !HardwareEncoder(writer_.Get(), videoStream_))
                return MF_E_TOPO_CODEC_NOT_FOUND;
            return set;
        };
        auto configureAny = [&](bool hardware) {
            HRESULT result = E_FAIL;
            for (const PictureFormat& format : PictureFormats(options.codec)) {
                result = configureVideo(hardware, format, true);
                // An AV1 encoder that has no quality setting may refuse the whole set: it gets the others alone.
                if (FAILED(result) && options.codec == Codec::AV1) result = configureVideo(hardware, format, false);
                if (SUCCEEDED(result)) {
                    Accepted(format);
                    break;
                }
            }
            return result;
        };
        // The graphics card's encoder; H.264 may fall back to Windows' software one and back - except during an
        // offline re-encode, where the fixed re-encoder ladder (ResolveReencoder, reencode.cpp) already decided
        // which one to use and in what order to fall back through; switching silently here would skip past rungs
        // the ladder means to try first (h265-hw sits between h264-sw and h264-hw in it).
        const bool hardware = options.hardware || options.codec != Codec::H264;
        HRESULT video = configureAny(hardware);
        if (FAILED(video) && options.codec == Codec::H264 && !offlineReencode_) {
            video = configureAny(!hardware);
            if (SUCCEEDED(video))
                hostlog::Write("warn", LogSource(), hardware ? "The graphics card could not encode this; using software"
                                                              : "Software could not encode this; using the graphics card");
        }
        char message[160];
        std::snprintf(message, sizeof message, options.codec == Codec::H264
                          ? "set MP4 %s video input (no encoder for this resolution, frame rate or bitrate)"
                          : "set MP4 %s video input (no graphics card encoder for this resolution, frame rate or bitrate)",
                      CodecName(options.codec));
        Check(video, message);
        AddMp4Audio();
        Check(writer_->BeginWriting(), "start MP4 encoder");
    }
    void Frame(const Bytes& given, int64_t time, int64_t duration) override {
        Bytes converted, padded;
        const Bytes& pixels = Sized(Pixels(given, converted), padded);
        const ComPtr<IMFSample> sample = MakeSample(pixels.data(), pixels.size(), kVideoSample);
        Check(sample->SetSampleTime(time), "set video timestamp");
        Check(sample->SetSampleDuration(duration), "set video frame duration");
        HRESULT result = writer_->WriteSample(videoStream_, sample.Get());
        if (FAILED(result)) {
            char message[100];
            std::snprintf(message, sizeof message, "encode MP4 video frame at %lld ms", static_cast<long long>(time / 10000));
            Check(result, message);
        }
    }
    // The sink writer queues every sample it is given without a limit, so an encoder that cannot keep up fills memory with
    // raw frames. The frames it has taken but not encoded are capped near 64 MB (4 to 16 frames). A writer that makes no
    // progress for 2 seconds, or reports nothing, lets a frame through now and then so it cannot stall for good.
    bool Busy() override {
        MF_SINK_WRITER_STATISTICS stats{};
        stats.cb = sizeof stats;
        if (!writer_ || FAILED(writer_->GetStatistics(videoStream_, &stats))) return false;
        const uint64_t frameBytes = Nv12Bytes() * (tenBit_ ? 2 : 1);
        const uint64_t limit = std::clamp<uint64_t>((uint64_t{64} << 20) / frameBytes, 4, 16);
        const auto now = std::chrono::steady_clock::now();
        const uint64_t encoded = stats.qwNumSamplesEncoded;
        const uint64_t pending = stats.qwNumSamplesReceived > encoded ? stats.qwNumSamplesReceived - encoded : 0;
        if (encoded != encoded_ || pending <= limit) {
            encoded_ = encoded;
            progressAt_ = now;
            return false;
        }
        if (now - progressAt_ < std::chrono::seconds(2)) return true;
        progressAt_ = now;
        return false;
    }
    void Finish() override { FinalizeMp4(); }

private:
    bool offlineReencode_;
    uint64_t encoded_ = 0;
    std::chrono::steady_clock::time_point progressAt_ = std::chrono::steady_clock::now();
};

// MFTEnumEx can return an encoder that accepts types but fails on ProcessMessage(BEGIN_STREAMING) or on the first
// frame. For MP4 that failure only surfaces at frame one, too late to switch. The probe makes that failure happen
// before the recorder chooses the encoder. (Below about 640x360 AMD's AV1 encoder takes the formats but fails to start.)
// `allowFallback` false means a pure hardware-or-nothing probe (the Auto encoder's capability query): FindEncoder's
// own H.264 hardware<->software fallback must not mask "no hardware encoder" as a success.
bool EncoderStarts(const Options& options, const GUID& subtype, bool hardware, bool allowFallback = true) {
    std::string name;
    const ComPtr<IMFActivate> activate = FindEncoder(subtype, hardware, name, true, allowFallback);
    if (!activate) return false;
    bool started = false;
    ComPtr<IMFTransform> transform;
    if (SUCCEEDED(activate->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(transform.GetAddressOf())))) {
        ComPtr<IMFAttributes> attributes;
        UINT32 async = FALSE;
        if (SUCCEEDED(transform->GetAttributes(&attributes)) && SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async)) &&
            async)
            attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        ComPtr<ICodecAPI> codec;
        if (SUCCEEDED(transform->QueryInterface(kCodecApiIid, reinterpret_cast<void**>(codec.GetAddressOf()))))
            ConfigureEncoder(codec.Get(), options, false);
        for (const PictureFormat& format : PictureFormats(options.codec)) {
            const Options use = ForFormat(options, format);
            auto output = VideoType(options, subtype, format.colour);
            if (options.codec == Codec::H264) output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
            if (options.codec == Codec::H265) {
                output->SetUINT32(MF_MT_MPEG2_PROFILE, format.tenBit ? eAVEncH265VProfile_Main_420_10
                                                                      : eAVEncH265VProfile_Main_420_8);
                output->SetUINT32(MF_MT_MPEG2_LEVEL, HevcLevel(use));
            }
            output->SetUINT32(MF_MT_AVG_BITRATE, use.bitrate);
            if (FAILED(transform->SetOutputType(0, output.Get(), 0))) continue;
            auto input = VideoType(options, format.tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12, format.colour);
            if (FAILED(transform->SetInputType(0, input.Get(), 0))) continue;
            started = SUCCEEDED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) &&
                      SUCCEEDED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
            break;
        }
    }
    transform.Reset();
    activate->ShutdownObject();
    return started;
}

}

// PyroWave opened as for a recording, into memory: Vulkan, the library, a device, an encoder and one black frame.
// Throws Failure, saying what is missing.
static void OpenPyrowaveOnce(const Options& options) {
    ComPtr<IStream> memory;
    Check(CreateStreamOnHGlobal(nullptr, TRUE, &memory), "create a stream to try PyroWave with");
    PyrowaveEncoder(options, memory.Get(), 0).Open();
}

// Whether the graphics card's encoder (or PyroWave) starts, with a bit rate near what Auto would pick (the codec level
// asked for depends on it). Called on a thread of its own: starting an encoder takes tens of milliseconds, too long for
// the game's.
static bool HardwareEncoderStarts(Options options) {
    options.hardware = true;
    options.autoBitrate = true;
    options.mp4 = !options.pyrowave;
    options.bitrate = static_cast<unsigned>(
        std::clamp(double(options.width) * options.height * options.fps * (options.pyrowave ? 1.2 : 0.1), 1e6,
                   static_cast<double>(options.pyrowave ? kMaxPyrowaveBitsPerSecond : kMaxVideoBitsPerSecond)));
    bool starts = false;
    std::string problem;
    try {
        const Runtime runtime;
        if (options.pyrowave) {
            OpenPyrowaveOnce(options);
            starts = true;
        } else {
            starts = EncoderStarts(options, CodecSubtype(options.codec), /*hardware=*/true, /*allowFallback=*/false);
        }
    } catch (const Failure& failure) {
        problem = " (" + failure.message + ")";
    } catch (const std::exception& error) {
        problem = std::string(" (") + error.what() + ")";
    }
    const std::string name = options.pyrowave ? "PyroWave (Vulkan)"
                                              : std::string("The graphics card's ") + CodecName(options.codec) + " encoder";
    hostlog::Write("info", LogSource(), name + " " + (starts ? "works at " : "does not work at ") + std::to_string(options.width) +
                                           "x" + std::to_string(options.height) + ", " + std::to_string(options.fps) +
                                           " fps" + problem);
    return starts;
}

bool HardwareEncoderSupported(const Options& options) {
    // Never destroyed: its thread may still be running when the game exits.
    static constexpr int kPyrowave = -1;     // among the Codec values; only trying it says whether it is there
    static EncoderSupport& support = *new EncoderSupport(
        [](int codec) {
            if (codec == kPyrowave) return EncoderSupport::Exists::Unknown;
            std::string name;
            return FindEncoder(CodecSubtype(static_cast<Codec>(codec)), /*hardware=*/true, name, /*quiet=*/true,
                               /*allowFallback=*/false) ? EncoderSupport::Exists::Yes : EncoderSupport::Exists::No;
        },
        [](const EncoderSupport::Key& key) {
            Options probe;
            int codec = 0;
            std::tie(probe.width, probe.height, probe.fps, codec) = key;
            probe.pyrowave = codec == kPyrowave;
            if (!probe.pyrowave) probe.codec = static_cast<Codec>(codec);
            return HardwareEncoderStarts(probe);
        },
        [](std::function<void()> work) {
            try {
                std::thread(std::move(work)).detach();
                return true;
            } catch (const std::system_error&) {
                return false;
            }
        });
    // PyroWave's encoder is not told the frame rate, so one rate stands for all of them.
    if (options.pyrowave) return support.Supported({options.width, options.height, 60u, kPyrowave});
    return support.Supported({options.width, options.height, options.fps, static_cast<int>(options.codec)});
}

// The int/string-parameter overload the Recording:: API exposes (see recording.hpp); kept here, not in recording.cpp,
// so recording.cpp (and its standalone fixture test) does not need to link video_encoder.cpp.
bool HardwareEncoderSupported(int width, int height, int fps, const std::string& codec) {
    if (width < 256 || width > 7680 || height < 144 || height > 4320 || width % 2 || height % 2 || fps < 1 ||
        fps > 600)
        return false;
    Options options;
    options.pyrowave = codec == "pyrowave";
    if (!options.pyrowave && !ParseCodec(codec, options.codec)) return false;
    options.width = static_cast<unsigned>(width);
    options.height = static_cast<unsigned>(height);
    options.fps = static_cast<unsigned>(fps);
    return HardwareEncoderSupported(options);
}

// Every re-encoder choice exposed in the UI (ballest-PB-Recorder's kReencoderKeys), in the fixed priority order one that
// stops working falls back through (see ResolveReencoder).
const ReencoderChoice kReencoderLadder[5] = {
    {Codec::AV1, false, "(CPU) AV1"},   {Codec::AV1, true, "(GPU) AV1"},   {Codec::H265, true, "(GPU) H.265"},
    {Codec::H264, false, "(CPU) H.264"}, {Codec::H264, true, "(GPU) H.264"},
};

Options ResolveReencoder(const Options& options, std::vector<std::pair<Codec, bool>>& excluded) {
    const auto isExcluded = [&](Codec codec, bool hardware) {
        for (const auto& pair : excluded)
            if (pair.first == codec && pair.second == hardware) return true;
        return false;
    };
    // SVT-AV1 ("(CPU) AV1") is software with no non-constructing probe of its own, unlike every other choice here
    // (a Media Foundation transform, probed with the same EncoderStarts the real construction will use): it is taken
    // as available here, and a real failure to construct it (ReencoderNotStarted, from Encoder's constructor) is
    // what makes the caller retry with it excluded, landing on the next rung below instead.
    const auto starts = [&](Codec codec, bool hardware) {
        if (codec == Codec::AV1 && !hardware) return true;
        Options probe = options;
        probe.codec = codec;
        probe.hardware = hardware;
        probe.mp4 = true;
        return EncoderStarts(probe, CodecSubtype(codec), hardware, /*allowFallback=*/false);
    };
    const auto labelOf = [](Codec codec, bool hardware) -> const char* {
        for (const ReencoderChoice& choice : kReencoderLadder)
            if (choice.codec == codec && choice.hardware == hardware) return choice.key;
        return "?";
    };
    std::string tried;
    const auto note = [&](const char* key) { tried += (tried.empty() ? "" : ", ") + std::string(key); };
    // The choice actually asked for, first - exactly as if no fallback were needed at all (the common case).
    if (!isExcluded(options.codec, options.hardware)) {
        if (starts(options.codec, options.hardware)) return options;
        note(labelOf(options.codec, options.hardware));
    }
    // Only on failure: the fixed ladder, in order, skipping the one just tried above and anything already excluded.
    for (const ReencoderChoice& choice : kReencoderLadder) {
        if (isExcluded(choice.codec, choice.hardware) ||
            (choice.codec == options.codec && choice.hardware == options.hardware))
            continue;
        if (starts(choice.codec, choice.hardware)) {
            Options resolved = options;
            resolved.codec = choice.codec;
            resolved.hardware = choice.hardware;
            hostlog::Write("warn", LogSource(),
                           "No re-encoder could start at this size or frame rate (tried " + tried + "); using " +
                               choice.key);
            return resolved;
        }
        note(choice.key);
    }
    throw Failure{"every re-encoder failed to start at this size or frame rate (tried " + tried + ")"};
}

std::unique_ptr<IVideoEncoder> MakeRawNv12Encoder(const Options& options, IStream* stream, int64_t start) {
    auto encoder = std::make_unique<RawNv12Encoder>(options, stream, start);
    encoder->Open();
    return encoder;
}

std::unique_ptr<IVideoEncoder> MakePyrowaveEncoder(const Options& options, IStream* stream, int64_t start,
                                                   std::shared_ptr<PyrowaveSession>* kept) {
    auto encoder = std::make_unique<PyrowaveEncoder>(options, stream, start);
    encoder->Open(kept);
    hostlog::Write("info", LogSource(), "Encoding PyroWave on Vulkan (NV12 4:2:0, up to " +
                                             std::to_string(encoder->FrameBytes() / 1024) + " KB per frame)");
    return encoder;
}

struct PyrowaveDecoder::Impl {
    std::unique_ptr<PyrowaveApi> api = std::make_unique<PyrowaveApi>();
    unsigned width, height;

    Impl(unsigned frameWidth, unsigned frameHeight) : width(frameWidth), height(frameHeight) {
        Require(width >= 2 && height >= 2 && width % 2 == 0 && height % 2 == 0,
                "PyroWave decoder requires even frame dimensions");
        api->Load();
        api->LoadDecoder();
        PyrowaveApi::Check(api->createDevice(&api->device), "create a Vulkan decoder device (check the GPU and Vulkan runtime)");
        const PyrowaveDecoderCreateInfo create{api->device, static_cast<int>(width), static_cast<int>(height),
                                               kPyrowave420, false};
        PyrowaveApi::Check(api->createDecoder(&create, &api->decoder), "create the decoder");
    }

    Bytes Decode(const std::vector<Bytes>& packets) {
        Require(!packets.empty(), "PyroWave frame has no packets");
        // Frames are numbered 0 to 7 over and over, and the decoder drops one that looks older than the last or takes one with
        // the same number for more of it. Every frame stands on its own, so start afresh: not all are decoded (FrameReader).
        api->clearDecoder(api->decoder);
        for (const Bytes& packet : packets) {
            Require(!packet.empty(), "PyroWave frame has an empty packet");
            PyrowaveApi::Check(api->pushPacket(api->decoder, packet.data(), packet.size()), "queue a decoder packet");
        }
        Require(api->decodeIsReady(api->decoder, false), "PyroWave frame is missing required packets");
        const size_t ySize = static_cast<size_t>(width) * height;
        const size_t cSize = ySize / 4;
        Bytes y(ySize), u(cSize), v(cSize), nv12(ySize + 2 * cSize);
        PyrowaveCpuBuffer output{};
        output.data[0] = y.data();
        output.data[1] = u.data();
        output.data[2] = v.data();
        output.rowStride[0] = width;
        output.rowStride[1] = output.rowStride[2] = width / 2;
        output.planeSize[0] = ySize;
        output.planeSize[1] = output.planeSize[2] = cSize;
        output.width = static_cast<int>(width);
        output.height = static_cast<int>(height);
        output.format = 1;  // PYROWAVE_CPU_BUFFER_FORMAT_YUV420P
        PyrowaveApi::Check(api->decodeCpu(api->decoder, &output), "decode a frame");
        std::memcpy(nv12.data(), y.data(), ySize);
        for (size_t i = 0; i < cSize; ++i) {
            nv12[ySize + 2 * i] = u[i];
            nv12[ySize + 2 * i + 1] = v[i];
        }
        return nv12;
    }
};

PyrowaveDecoder::PyrowaveDecoder(unsigned width, unsigned height) : impl_(std::make_unique<Impl>(width, height)) {}
PyrowaveDecoder::~PyrowaveDecoder() = default;
Bytes PyrowaveDecoder::Decode(const std::vector<Bytes>& packets) { return impl_->Decode(packets); }

std::unique_ptr<IVideoEncoder> MakeSvtAv1Encoder(const Options& options, IStream* stream, int64_t start,
                                                 SvtAv1Mode mode, unsigned crf, std::string& error) {
    auto encoder = std::make_unique<SvtAv1Encoder>(options, stream, start, mode, crf);
    if (encoder->Open()) return encoder;
    error = encoder->Error();
    return nullptr;
}

unsigned EncodersLeftBehind() { return Closings().Running(); }

std::unique_ptr<IVideoEncoder> MakeMfMkvEncoder(const Options& options, IStream* stream, int64_t start) {
    auto encoder = std::make_unique<MfMkvEncoder>(options, stream, start);
    encoder->Open();
    return encoder;
}

std::unique_ptr<IVideoEncoder> MakeMfMp4Encoder(const Options& options, IStream* stream, int64_t start,
                                                bool offlineReencode) {
    auto encoder = std::make_unique<MfMp4Encoder>(options, stream, start, offlineReencode);
    encoder->Open();
    return encoder;
}

Encoder::Encoder(const Options& options, IStream* stream, int64_t start, SvtAv1Mode svtMode, unsigned crf,
                 bool offlineReencode, std::shared_ptr<PyrowaveSession>* kept) {
    Require(!offlineReencode || !options.pyrowave,
            "PyroWave cannot be used as a re-encode output codec");
    if (options.pyrowave) {
        impl_ = MakePyrowaveEncoder(options, stream, start, kept);
        return;
    }
    if (options.rawOutput) {
        impl_ = MakeRawNv12Encoder(options, stream, start);
        return;
    }
    const bool av1 = options.codec == Codec::AV1;
    if (offlineReencode) {
        // The re-encoder (options.codec/options.hardware) has already been resolved, and probed to actually start,
        // by ResolveReencoder below (called from reencode.cpp's PlanReencode) - so there is nothing to choose here,
        // only to report if it unexpectedly does not start after all: ReencoderNotStarted (not Failure) lets the
        // caller fall back to the next rung of the fixed re-encoder ladder instead, with its whole quality plan
        // recomputed completely fresh for it, never reusing anything from this attempt.
        if (av1 && !options.hardware) {
            std::string svtError;
            impl_ = MakeSvtAv1Encoder(options, stream, start, svtMode, crf, svtError);
            if (!impl_)
                throw ReencoderNotStarted{"SVT-AV1 could not encode this (" + svtError + ")", options.codec, options.hardware};
            return;
        }
        try {
            impl_ = options.mp4 ? MakeMfMp4Encoder(options, stream, start, offlineReencode) : MakeMfMkvEncoder(options, stream, start);
        } catch (const Failure& failure) {
            throw ReencoderNotStarted{failure.message, options.codec, options.hardware};
        }
        return;
    }
    // The real-time recorder: AV1 is hardware only (no software fallback - SVT-AV1 cannot keep up at game speed; see
    // Enable's hardware policy). H.264 falls back between hardware and software either way. H.265 has no fallback at
    // all (no software MFT); it just fails clearly.
    const char* const notStarted = "its encoder did not start at this size or frame rate";
    Options use = options;
    if (av1 && options.mp4 && !EncoderStarts(options, CodecSubtype(Codec::AV1), true))
        throw Failure{notStarted};
    if (options.codec == Codec::H265 && options.mp4 && options.hardware && !EncoderStarts(options, CodecSubtype(Codec::H265), true)) {
        hostlog::Write("warn", LogSource(), std::string("The graphics card could not encode ") + CodecName(options.codec) +
                                               " (" + notStarted + ")");
        throw Failure{"no graphics card H.265 encoder found (pick H.264 or AV1)"};
    }
    if (options.codec == Codec::H264 && options.mp4 && options.hardware && !EncoderStarts(options, CodecSubtype(Codec::H264), true)) {
        hostlog::Write("warn", LogSource(), std::string("The graphics card could not encode ") + CodecName(options.codec) +
                                               " (" + notStarted + "); using software");
        use.hardware = false;
    }
    if (options.codec == Codec::H264 && options.mp4 && !options.hardware && !EncoderStarts(options, CodecSubtype(Codec::H264), false)) {
        hostlog::Write("warn", LogSource(), std::string("Software could not encode ") + CodecName(options.codec) + " (" +
                                               notStarted + "); using the graphics card");
        use.hardware = true;
    }
    impl_ = use.mp4 ? MakeMfMp4Encoder(use, stream, start, offlineReencode) : MakeMfMkvEncoder(use, stream, start);
}

}
