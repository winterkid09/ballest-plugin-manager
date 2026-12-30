#include "reencode.hpp"
#include "capture_check.hpp"
#include "common.hpp"
#include "capture_format_utils.hpp"
#include "frame_scaler.hpp"
#include "history.hpp"
#include "intro.hpp"
#include "../log.hpp"
#include "kept_frames.hpp"
#include "mkv.hpp"
#include "pyrowave_mkv_reader.hpp"
#include "record_check.hpp"
#include "reencode_plan.hpp"
#include "reencode_search.hpp"
#include "video_encoder.hpp"
#include "history_preview.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);

namespace recording {
using Microsoft::WRL::ComPtr;

namespace {
// A graphics card may code AV1 taller than the recording (AMD's RX 7000 codes 1080 lines as 1082). The MP4's av01
// sample entry must give the coded size, so a clean aperture box (clap, with the pasp it needs) crops the picture back
// to the recording's size. Adds both at the end of the av01 entry and grows every box around it; `moov` must be the
// file's last box, so no frame data moves.
void CropAv1Mp4(Bytes& moov, unsigned width, unsigned height) {
    const auto u32 = [&](size_t at) {
        return (uint32_t{moov[at]} << 24) | (uint32_t{moov[at + 1]} << 16) | (uint32_t{moov[at + 2]} << 8) | moov[at + 3];
    };
    const auto put32 = [](uint8_t* to, uint32_t value) {
        for (int i = 0; i < 4; ++i) to[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
    };
    // The path to the av01 entry, with where each box's children start.
    struct Kind { const char* type; size_t children; };
    static constexpr Kind kPath[] = {{"trak", 8}, {"mdia", 8}, {"minf", 8}, {"stbl", 8}, {"stsd", 16}, {"av01", 86}};
    std::vector<size_t> boxes{0};
    size_t box = 0, children = 8;
    for (const Kind& kind : kPath) {
        size_t found = 0;
        for (size_t child = box + children; child + 8 <= box + u32(box);) {
            const size_t length = u32(child);
            if (length < 8 || child + length > box + u32(box)) return;
            if (std::memcmp(moov.data() + child + 4, kind.type, 4) == 0) {
                if (std::strcmp(kind.type, "trak") != 0 || [&] {
                        for (size_t i = child; i + 4 <= child + length; ++i)
                            if (std::memcmp(moov.data() + i, "av01", 4) == 0) return true;
                        return false;
                    }()) {
                    found = child;
                    break;
                }
            }
            child += length;
        }
        if (!found) return;
        boxes.push_back(found);
        box = found;
        children = kind.children;
    }
    const size_t entry = boxes.back(), end = entry + u32(entry);
    if (end > moov.size() || entry + 86 > end) return;
    const unsigned codedWidth = (unsigned{moov[entry + 32]} << 8) | moov[entry + 33];
    const unsigned codedHeight = (unsigned{moov[entry + 34]} << 8) | moov[entry + 35];
    if (codedWidth < width || codedHeight < height || (codedWidth == width && codedHeight == height)) return;
    for (size_t child = entry + 86; child + 8 <= end; child += std::max<size_t>(8, u32(child)))
        if (std::memcmp(moov.data() + child + 4, "clap", 4) == 0) return;
    // clap: clean width and height, then the centre's offset from the coded picture's centre ((clean - coded) / 2).
    Bytes extra(40 + 16, 0);
    put32(&extra[0], 40);
    std::memcpy(&extra[4], "clap", 4);
    const uint32_t values[8] = {width, 1, height, 1, static_cast<uint32_t>(static_cast<int32_t>(width - codedWidth)), 2,
                                static_cast<uint32_t>(static_cast<int32_t>(height - codedHeight)), 2};
    for (int i = 0; i < 8; ++i) put32(&extra[8 + 4 * i], values[i]);
    put32(&extra[40], 16);
    std::memcpy(&extra[44], "pasp", 4);
    put32(&extra[48], 1);
    put32(&extra[52], 1);
    for (const size_t outer : boxes) put32(&moov[outer], u32(outer) + static_cast<uint32_t>(extra.size()));
    moov.insert(moov.begin() + static_cast<std::ptrdiff_t>(end), extra.begin(), extra.end());
}
}

// Raises the H.265 or AV1 level in a finished MP4 file's hvcC or av1C (in its moov box) and for AV1 in the frames'
// sequence headers, in place, and for AV1 with fullRange marks full range. For AV1 coded taller or wider than the
// recording it also adds a crop to the recording's size (CropAv1Mp4), the only change that grows the file.
// Windows' software H.265 encoder writes an invalid level and AMD's AV1 one a level too low for high frame rates.
void FixMp4Headers(const std::wstring& path, const Options& options, bool fullRange) {
    if (options.codec == Codec::H264) return;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const auto at = [&](uint64_t position) {
        LARGE_INTEGER to{};
        to.QuadPart = static_cast<LONGLONG>(position);
        return SetFilePointerEx(file, to, nullptr, FILE_BEGIN) != FALSE;
    };
    const auto read = [&](uint64_t position, void* to, DWORD size) {
        DWORD got = 0;
        return at(position) && ReadFile(file, to, size, &got, nullptr) && got == size;
    };
    uint64_t position = 0;
    uint8_t header[16];
    while (read(position, header, 8)) {
        uint64_t size = (uint64_t{header[0]} << 24) | (header[1] << 16) | (header[2] << 8) | header[3];
        if (size == 1) {
            if (!read(position + 8, header + 8, 8)) break;
            size = 0;
            for (int i = 8; i < 16; ++i) size = (size << 8) | header[i];
        }
        if (size < 8) break;
        if (options.codec == Codec::AV1 && std::memcmp(header + 4, "mdat", 4) == 0) {
            // The frames repeat the sequence header on keyframes: OBU header 0x0a (sequence header with a size field),
            // a LEB128 size (AMD pads it to two bytes), and a header for this recording's size (the coded height may be
            // padded up to 16 rows).
            const uint8_t level = static_cast<uint8_t>(Av1Level(options));
            constexpr size_t kChunk = 4 << 20, kOverlap = 256;
            Bytes chunk;
            const uint64_t end = position + size;
            for (uint64_t from = position + 8; from < end;) {
                const size_t length = static_cast<size_t>(std::min<uint64_t>(kChunk, end - from));
                chunk.resize(length);
                if (!read(from, chunk.data(), static_cast<DWORD>(length))) break;
                bool changed = false;
                for (size_t i = 0; i + 2 < length; ++i) {
                    if (chunk[i] != 0x0a) continue;
                    size_t payload = i + 1, bytes = 0;
                    uint64_t obuSize = 0;
                    while (payload < length && bytes < 4) {
                        const uint8_t byte = chunk[payload++];
                        obuSize |= uint64_t{byte & 0x7fu} << (7 * bytes++);
                        if (!(byte & 0x80)) break;
                    }
                    if (obuSize < 4 || obuSize > 64 || payload + obuSize > length) continue;
                    unsigned width = 0, height = 0;
                    const size_t obu = payload - i + static_cast<size_t>(obuSize);
                    if (!Av1CodedSize(chunk.data() + i, obu, width, height) || width != options.width ||
                        height < options.height || height > options.height + 16)
                        continue;
                    const Bytes before(chunk.begin() + static_cast<std::ptrdiff_t>(i),
                                       chunk.begin() + static_cast<std::ptrdiff_t>(i + obu));
                    FixAv1Sequence(chunk.data() + i, obu, level, fullRange);
                    changed = changed || !std::equal(before.begin(), before.end(), chunk.begin() + static_cast<std::ptrdiff_t>(i));
                    i += obu - 1;
                }
                DWORD wrote = 0;
                if (changed && at(from)) WriteFile(file, chunk.data(), static_cast<DWORD>(length), &wrote, nullptr);
                if (from + length >= end) break;
                from += length - kOverlap;
            }
        }
        if (std::memcmp(header + 4, "moov", 4) == 0) {
            if (size > 64 * 1024 * 1024) break;
            Bytes moov(static_cast<size_t>(size));
            if (!read(position, moov.data(), static_cast<DWORD>(size))) break;
            for (size_t i = 8; i + 4 <= moov.size(); ++i) {
                const bool hevc = std::memcmp(moov.data() + i, "hvcC", 4) == 0, av1 = std::memcmp(moov.data() + i, "av1C", 4) == 0;
                if (!hevc && !av1) continue;
                const size_t box = (size_t{moov[i - 4]} << 24) | (moov[i - 3] << 16) | (moov[i - 2] << 8) | moov[i - 1];
                if (box < 8 || i - 4 + box > moov.size()) continue;
                if (hevc && options.codec == Codec::H265)
                    RaiseHevcLevel(moov.data() + i + 4, box - 8, static_cast<uint8_t>(HevcLevel(options)), true);
                if (av1 && options.codec == Codec::AV1 && box >= 12) {
                    // av1C: 4 bytes (profile and level in the second) then the sequence header OBU, kept in step.
                    uint8_t* record = moov.data() + i + 4;
                    const uint8_t level = static_cast<uint8_t>(Av1Level(options));
                    const unsigned before = record[1] & 31;
                    FixAv1Sequence(record + 4, box - 12, level, fullRange);
                    if (before > 7 && before < level) record[1] = static_cast<uint8_t>((record[1] & 0xe0) | level);
                }
            }
            LARGE_INTEGER fileSize{};
            if (options.codec == Codec::AV1 && GetFileSizeEx(file, &fileSize) &&
                position + size == static_cast<uint64_t>(fileSize.QuadPart))
                CropAv1Mp4(moov, options.width, options.height);
            DWORD wrote = 0;
            if (at(position)) WriteFile(file, moov.data(), static_cast<DWORD>(moov.size()), &wrote, nullptr);
            break;
        }
        position += size;
    }
    CloseHandle(file);
}

using history::MoveUnique, history::Utf8;

uint64_t FileBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) throw Failure{"could not measure the recording"};
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

namespace {
ComPtr<IStream> CloneMemory(IStream* source) {
    ComPtr<IStream> copy;
    Check(source->Clone(&copy), "clone the memory recording");
    LARGE_INTEGER start{};
    Check(copy->Seek(start, STREAM_SEEK_SET, nullptr), "rewind the memory recording");
    return copy;
}

uint64_t InputBytes(const std::wstring& path, IStream* memory) {
    if (!memory) return FileBytes(path);
    STATSTG stat{};
    Check(memory->Stat(&stat, STATFLAG_NONAME), "measure the memory recording");
    return stat.cbSize.QuadPart;
}

void LogRange(int64_t start, int64_t end, int64_t duration) {
    if (!start && (!end || end >= duration)) return;        // the whole recording
    hostlog::Write("info", "re-encoder", "Re-encoding " + LengthText(start) + " to " + LengthText(end ? end : duration) + " of the " +
                                           LengthText(duration) + " long recording");
}

class InputSource {
public:
    struct Item { bool video; int64_t at, length; Bytes data; };
    unsigned width = 0, height = 0;
    int64_t duration = 0;
    virtual ~InputSource() = default;
    virtual void Seek(int64_t start, int64_t end) = 0;
    virtual int64_t Span() const = 0;
    // Whether the frames use the full range of values (else 16 to 235, as video usually does).
    virtual bool FullRange() const = 0;
    virtual bool Next(Item& item) = 0;
};

// Decodes a saved recording (MP4 or MKV, in whichever stream order) to raw NV12 video and 48 kHz stereo PCM.
class Source final : public InputSource {
    ComPtr<IMFSourceReader> reader_;
    DWORD video_ = MAXDWORD, audio_ = MAXDWORD;
    unsigned frameWidth_ = 0, frameHeight_ = 0;
    size_t sampleBytes_ = 1;  // 2 for P010
    bool videoEnded_ = false, audioEnded_ = false;
    int64_t start_ = 0, end_ = INT64_MAX;  // the part of the recording to give (Seek)
    int64_t span_ = 0;
    bool fullRange_ = false;
    static constexpr int64_t kAudioPreroll = 2500000;
public:
    using Item = InputSource::Item;
    explicit Source(const std::wstring& path, bool preferTenBit = false, bool audioOnly = false, IStream* memory = nullptr) {
        // An explicitly read-only stream: resolving the path as a URL goes through installed media handlers, which
        // may open the recording with write access and disturb its timestamps.
        ComPtr<IMFByteStream> stream;
        if (memory) {
            const ComPtr<IStream> copy = CloneMemory(memory);
            Check(MFCreateMFByteStreamOnStream(copy.Get(), &stream), "open the memory recording to shrink it");
            ComPtr<IMFAttributes> attributes;
            Check(stream.As(&attributes), "identify the memory recording");
            Check(attributes->SetString(MF_BYTESTREAM_ORIGIN_NAME, path.c_str()), "identify the memory recording format");
        } else {
            Check(MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, path.c_str(), &stream),
                  "open the recording to shrink it");
        }
        Check(MFCreateSourceReaderFromByteStream(stream.Get(), nullptr, &reader_), "read the recording to shrink it");
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            const HRESULT hr = reader_->GetNativeMediaType(i, 0, &type);
            if (hr == MF_E_INVALIDSTREAMNUMBER) break;
            Check(hr, "inspect the recording streams");
            GUID major{};
            Check(type->GetMajorType(&major), "inspect the recording stream type");
            if (major == MFMediaType_Video && video_ == MAXDWORD) video_ = i;
            else if (major == MFMediaType_Audio && audio_ == MAXDWORD) audio_ = i;
        }
        Require(audioOnly ? audio_ != MAXDWORD : video_ != MAXDWORD,
                audioOnly ? "PyroWave recording has no decodable audio track" : "the recording has no video");
        Check(reader_->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE), "deselect recording streams");
        if (!audioOnly) {
            Check(reader_->SetStreamSelection(video_, TRUE), "select recording video");
            // What the file says, else what the recorder writes: full range in everything but H.264.
            ComPtr<IMFMediaType> native;
            UINT32 range = 0;
            fullRange_ = SUCCEEDED(reader_->GetNativeMediaType(video_, 0, &native)) &&
                                 SUCCEEDED(native->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) && range != MFNominalRange_Unknown
                             ? range == MFNominalRange_0_255 : preferTenBit;
            ComPtr<IMFMediaType> type;
            HRESULT decoded = E_FAIL;
            for (const GUID* format : {preferTenBit ? &MFVideoFormat_P010 : &MFVideoFormat_NV12, &MFVideoFormat_NV12}) {
                type.Reset();
                Check(MFCreateMediaType(&type), "create decoded video type");
                Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "set decoded video type");
                Check(type->SetGUID(MF_MT_SUBTYPE, *format), "set decoded video format");
                decoded = reader_->SetCurrentMediaType(video_, nullptr, type.Get());
                if (SUCCEEDED(decoded)) {
                    sampleBytes_ = format == &MFVideoFormat_P010 ? 2 : 1;
                    break;
                }
            }
            Check(decoded, "decode the recording video");
            ComPtr<IMFMediaType> current;
            Check(reader_->GetCurrentMediaType(video_, &current), "read decoded video type");
            UINT32 w = 0, h = 0;
            Check(MFGetAttributeSize(current.Get(), MF_MT_FRAME_SIZE, &w, &h), "read recording size");
            frameWidth_ = width = w;
            frameHeight_ = height = h;
            // Decoders pad the frame to their block size (1088 rows for 1080); the picture is the display aperture.
            MFVideoArea area{};
            if (SUCCEEDED(current->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) &&
                area.Area.cx > 0 && area.Area.cy > 0 && static_cast<UINT32>(area.Area.cx) <= w &&
                static_cast<UINT32>(area.Area.cy) <= h) {
                width = static_cast<unsigned>(area.Area.cx);
                height = static_cast<unsigned>(area.Area.cy);
            }
        } else {
            videoEnded_ = true;
        }
        if (audio_ != MAXDWORD) {
            Check(reader_->SetStreamSelection(audio_, TRUE), "select recording audio");
            ComPtr<IMFMediaType> pcm;
            Check(MFCreateMediaType(&pcm), "create decoded audio type");
            Check(pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "set decoded audio type");
            Check(pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM), "set decoded audio format");
            Check(pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "set decoded audio channels");
            Check(pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), "set decoded audio rate");
            Check(pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "set decoded audio precision");
            // Alignment and byte rate are left to Media Foundation: its Matroska reader reports a byte rate that
            // disagrees with the file's own, and a type that insists on its own is refused.
            Check(reader_->SetCurrentMediaType(audio_, nullptr, pcm.Get()), "decode the recording audio");
        } else audioEnded_ = true;
        PROPVARIANT length;
        PropVariantInit(&length);
        if (SUCCEEDED(reader_->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &length)) &&
            length.vt == VT_UI8) duration = static_cast<int64_t>(length.uhVal.QuadPart);
        PropVariantClear(&length);
        Require(duration > 0, "could not read the recording length");
        span_ = duration;
    }
    // Limits what Next gives to [start, end) (100 ns units; end 0 is the end of the recording) and moves the reader
    // there. The media source may land on the keyframe before `start`; what it decodes from there is dropped by Next.
    // Times Next gives are from `start`.
    void Seek(int64_t start, int64_t end) override {
        LogRange(start, end, duration);
        Require(start >= 0 && start < duration && (!end || end > start), "the part of the recording to shrink is empty");
        start_ = start;
        const bool bounded = end && end < duration;
        end_ = bounded ? end : INT64_MAX;
        span_ = (bounded ? end : duration) - start;
        if (start > 0) {
            // MP3 and Opus frames lean on the few before them, so the decoder starts a little early; Next drops the extra.
            const HRESULT result = SetPosition(std::max<int64_t>(0, start - kAudioPreroll));
            // The reader is new, so it still stands at the beginning: Next drops everything before `start`, slower but
            // the same frames.
            if (FAILED(result))
                hostlog::Write("warn", "re-encoder", "Could not jump to " + LengthText(start) + " in the recording (" + Hex(result) +
                                                       "); reading from the beginning instead, which takes longer");
        }
    }
    // Without the sound, the first picture at or after `at`, counted from there; `at` never goes back. False at the end.
    bool PictureAt(int64_t at, Item& item) {
        if (!audioEnded_ && audio_ != MAXDWORD) reader_->SetStreamSelection(audio_, FALSE);
        audioEnded_ = true;
        start_ = at;
        // When it can't jump it reads on from where it is, slower but to the same picture.
        if (at > 0 && SUCCEEDED(SetPosition(at))) videoEnded_ = false;
        while (Next(item))
            if (item.video) return true;
        return false;
    }
    // The length of the part Next gives.
    int64_t Span() const override { return span_; }
    bool FullRange() const override { return fullRange_; }
    // The next decoded frame or audio block, in the order the file gives them; false at the end.
    bool Next(Item& item) override {
        while (!videoEnded_ || !audioEnded_) {
            DWORD index = 0, flags = 0;
            LONGLONG at = 0;
            ComPtr<IMFSample> sample;
            Check(reader_->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &index, &flags, &at, &sample),
                  "read the recording to shrink it");
            Require(!(flags & MF_SOURCE_READERF_ERROR), "the recording could not be read to shrink it");
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                (index == video_ ? videoEnded_ : audioEnded_) = true;
                continue;
            }
            if (!sample) continue;
            if (at >= end_) {
                // This stream is done; deselected, the reader stops decoding it while the other one finishes.
                (index == video_ ? videoEnded_ : audioEnded_) = true;
                reader_->SetStreamSelection(index, FALSE);
                continue;
            }
            if (start_ && at < start_) continue;
            ComPtr<IMFMediaBuffer> buffer;
            Check(sample->ConvertToContiguousBuffer(&buffer), "read decoded media");
            LONGLONG length = 0;
            sample->GetSampleDuration(&length);
            item.video = index == video_;
            item.at = std::max<int64_t>(0, at - start_);
            item.length = length;
            if (item.video) item.data = Pixels(buffer.Get());
            else {
                BYTE* bytes = nullptr;
                DWORD size = 0;
                Check(buffer->Lock(&bytes, nullptr, &size), "lock decoded audio");
                item.data.assign(bytes, bytes + size / 4 * 4);
                buffer->Unlock();
            }
            return true;
        }
        return false;
    }
private:
    static std::string Hex(HRESULT result) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08lx", static_cast<unsigned long>(result));
        return code;
    }
    HRESULT SetPosition(int64_t position) {
        PROPVARIANT value;
        PropVariantInit(&value);
        value.vt = VT_I8;
        value.hVal.QuadPart = position;
        const HRESULT result = reader_->SetCurrentPosition(GUID_NULL, value);
        PropVariantClear(&value);
        return result;
    }
    // The decoder may pad each row and the picture's height; the padded height follows from the buffer length.
    Bytes Pixels(IMFMediaBuffer* buffer) {
        ComPtr<IMF2DBuffer> flat;
        BYTE* base = nullptr;
        LONG pitch = 0;
        DWORD length = 0;
        const bool planar = SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(&flat)));
        // Surface-backed decoders can report zero current length; contiguous length includes their padded rows.
        if (planar) {
            const HRESULT contiguous = flat->GetContiguousLength(&length);
            if (FAILED(contiguous) || !length) Check(buffer->GetCurrentLength(&length), "measure decoded video");
        } else {
            Check(buffer->GetCurrentLength(&length), "measure decoded video");
        }
        if (planar) Check(flat->Lock2D(&base, &pitch), "lock decoded video");
        else {
            Check(buffer->Lock(&base, nullptr, nullptr), "lock decoded video");
            pitch = static_cast<LONG>(frameWidth_ * sampleBytes_);
        }
        Bytes pixels;
        try {
            const size_t row = width * sampleBytes_;
            Require(pitch >= static_cast<LONG>(row), "decoded video has an unexpected row size");
            const size_t rows = std::max<size_t>(frameHeight_, static_cast<size_t>(length) * 2 / 3 / static_cast<size_t>(pitch));
            pixels.resize(row * height * 3 / 2);
            for (unsigned y = 0; y < height; ++y)
                std::memcpy(pixels.data() + y * row, base + static_cast<size_t>(y) * pitch, row);
            for (unsigned y = 0; y < height / 2; ++y)
                std::memcpy(pixels.data() + (height + y) * row, base + (rows + y) * static_cast<size_t>(pitch), row);
        } catch (...) {
            if (planar) flat->Unlock2D(); else buffer->Unlock();
            throw;
        }
        if (planar) flat->Unlock2D(); else buffer->Unlock();
        return pixels;
    }
};

class CaptureMkvSource final : public InputSource {
    std::unique_ptr<PyrowaveMkvReader> video_;
    Source audio_;
    std::unique_ptr<PyrowaveDecoder> decoder_;
    Item videoItem_{}, audioItem_{};
    bool haveVideo_ = false, haveAudio_ = false, videoDone_ = false, audioDone_ = false;
    int64_t start_ = 0, end_ = INT64_MAX, span_ = 0;

    void LoadVideo() {
        while (!videoDone_ && !haveVideo_) {
            PyrowaveFrame frame;
            if (!video_->Next(frame)) {
                videoDone_ = true;
                break;
            }
            if (frame.at < start_) continue;
            if (frame.at >= end_) {
                videoDone_ = true;
                break;
            }
            Bytes pixels = decoder_ ? decoder_->Decode(frame.packets) : std::move(frame.packets.front());
            videoItem_ = {true, frame.at - start_, 10000000 / video_->fps, std::move(pixels)};
            haveVideo_ = true;
        }
    }

    void LoadAudio() {
        while (!audioDone_ && !haveAudio_) {
            if (!audio_.Next(audioItem_)) {
                audioDone_ = true;
                break;
            }
            if (audioItem_.at >= span_) {
                audioDone_ = true;
                break;
            }
            haveAudio_ = true;
        }
    }

public:
    explicit CaptureMkvSource(const std::wstring& path, bool raw, IStream* memory = nullptr)
        : video_(memory ? std::make_unique<PyrowaveMkvReader>(CloneMemory(memory).Get(), raw)
                        : std::make_unique<PyrowaveMkvReader>(path, raw)),
          audio_(path, false, true, memory) {
        if (!raw) decoder_ = std::make_unique<PyrowaveDecoder>(video_->width, video_->height);
        width = video_->width;
        height = video_->height;
        duration = std::max(video_->duration, audio_.duration);
        span_ = duration;
    }

    void Seek(int64_t start, int64_t end) override {
        LogRange(start, end, duration);
        Require(start >= 0 && start < duration && (!end || end > start), "the part of the recording to shrink is empty");
        start_ = start;
        const bool bounded = end && end < duration;
        end_ = bounded ? end : INT64_MAX;
        span_ = (bounded ? end : duration) - start;
        if (start_ < audio_.duration) audio_.Seek(start_, bounded ? std::min(end_, audio_.duration) : 0);
        else audioDone_ = true;
        haveAudio_ = haveVideo_ = false;
        videoDone_ = false;
    }

    int64_t Span() const override { return span_; }
    bool FullRange() const override { return decoder_ != nullptr; }     // (PyroWave is recorded so, raw frames aren't)

    bool Next(Item& item) override {
        LoadVideo();
        LoadAudio();
        if (!haveVideo_ && !haveAudio_) return false;
        if (!haveAudio_ || (haveVideo_ && videoItem_.at <= audioItem_.at)) {
            item = std::move(videoItem_);
            haveVideo_ = false;
        } else {
            item = std::move(audioItem_);
            haveAudio_ = false;
        }
        return true;
    }
};

}

struct FrameReader::State {
    bool fullRange = false;
    std::unique_ptr<PyrowaveMkvReader> capture;         // PyroWave or raw frames, or
    std::unique_ptr<PyrowaveDecoder> decoder;
    std::unique_ptr<Source> video;                      // anything else
};
FrameReader::FrameReader(const std::wstring& path, IStream* memory, const Options& recorded) : state_(std::make_unique<State>()) {
    if (recorded.pyrowave || recorded.rawOutput) {
        state_->capture = memory ? std::make_unique<PyrowaveMkvReader>(CloneMemory(memory).Get(), recorded.rawOutput)
                                 : std::make_unique<PyrowaveMkvReader>(path, recorded.rawOutput);
        if (recorded.pyrowave) state_->decoder = std::make_unique<PyrowaveDecoder>(state_->capture->width, state_->capture->height);
        state_->fullRange = recorded.pyrowave;
    } else {
        state_->video = std::make_unique<Source>(path, recorded.codec != Codec::H264, false, memory);
        state_->fullRange = state_->video->FullRange();
    }
}
FrameReader::~FrameReader() = default;
int64_t FrameReader::Duration() const { return state_->capture ? state_->capture->duration : state_->video->duration; }
bool FrameReader::At(int64_t at, VideoFrame& frame) {
    if (state_->capture) {
        PyrowaveFrame next;
        state_->capture->SkipTo(at);
        do {
            if (!state_->capture->Next(next)) return false;
        } while (next.at < at || next.packets.empty());
        frame = {state_->capture->width, state_->capture->height, state_->fullRange,
                 state_->decoder ? state_->decoder->Decode(next.packets) : std::move(next.packets.front()), next.at};
    } else {
        InputSource::Item item{};
        if (!state_->video->PictureAt(at, item)) return false;
        frame = {state_->video->width, state_->video->height, state_->fullRange, std::move(item.data), at + item.at};
    }
    const size_t eight = static_cast<size_t>(frame.width) * frame.height * 3 / 2;
    if (frame.nv12.size() == eight * 2) frame.nv12 = NarrowTo8Bit(frame.nv12);
    Require(eight && frame.nv12.size() == eight, "a frame of the recording has an unexpected size");
    return true;
}
VideoFrame FirstFrame(const std::wstring& path, IStream* memory, const Options& recorded) {
    VideoFrame frame;
    Require(FrameReader(path, memory, recorded).At(0, frame), "the recording has no video frames");
    return frame;
}

namespace {
// Re-encodes run one at a time (each is a thread of its own; history::Turn is the queue). A background one also yields to a
// race that is on (see YieldToRun), stands still when the player pauses it or switches to another, and stops when they cancel it.
struct RunGate {
    uint64_t job = 0;       // in the history, which keeps its tries
    history::Turn* turn = nullptr;
};
thread_local const RunGate* tRunGate = nullptr;
bool StopWanted() { return tRunGate && tRunGate->job && history::Current().stop == tRunGate->job; }
void ThrowIfStopped() {
    if (StopWanted()) throw Stopped{};
}
// Between two frames, where everything can stay as it is until it is this re-encode's turn again. True when it stood still.
bool StandStillIfAsked() {
    if (!StopWanted()) return false;
    if (!tRunGate->turn || !tRunGate->turn->GiveWay()) throw Stopped{};
    return true;
}

// The one re-encode search, whatever parameter it corrects: `run` encodes the original, `describe` names the parameter
// for the log, `stop` says if a try of `size` bytes is final (SizeSearch::Done: it fits and is at the best quality or in
// the window; a fit below both is not, the quality is raised toward VMAF 95 while the cap allows), `next` corrects the
// parameter from the size and says if it moved. Keeps the largest try under the cap (BestFit), else the smallest.
struct ReencodeSearch {
    // Around the tested range, a 9-point CRF increase roughly halves the file.
    static constexpr double kCrfPerSizeDoubling = 9;
    static constexpr unsigned kReencodeAttempts = 5;
    // Quality re-encodes never go below this CRF; lower is visually the same but larger.
    static constexpr unsigned kMinQualityCrf = 18;
    static double Bitrate(double v) { return std::clamp(v, double{kMinVideoBitsPerSecond}, double{kMaxVideoBitsPerSecond}); }
    static unsigned Crf(double v) { return static_cast<unsigned>(std::clamp(std::lround(v), 0L, long{kMaxCrf})); }
    uint64_t maxBytes;
    template <class Run, class Describe, class Stop, class Next, class Keep>
    bool operator()(const std::wstring& stem, std::wstring& made, Run run, Describe describe, Stop stop, Next next,
                    Keep keepAttempt, bool inMemory) const {
        std::vector<std::wstring> tries;
        std::wstring keep;
        BestFit best;
        const auto cleanup = [&] { if (!inMemory) for (const auto& work : tries) if (work != keep) DeleteFileW(work.c_str()); };
        try {
            for (unsigned attempt = 0; attempt < (maxBytes ? kReencodeAttempts : 1); ++attempt) {
                const std::wstring work = stem + L".fit" + std::to_wstring(attempt + 1) + L".mp4";
                tries.push_back(work);
                const auto log = [&](const char* level, const std::string& result) {
                    hostlog::Write(level, "re-encoder", "Re-encode try " + std::to_string(attempt + 1) + ": " + describe() + result);
                };
                const auto failed = [&](const std::string& why) { log("warn", "failed: " + why); };
                uint64_t size = 0;
                try {
                    size = run(work);
                } catch (const Stopped&) {
                    throw;
                } catch (const Failure& failure) {
                    ThrowIfStopped();
                    failed(failure.message);
                    throw;
                } catch (const std::bad_alloc&) {
                    failed("out of memory");
                    throw;
                } catch (const std::exception& failure) {
                    failed(failure.what());
                    throw Failure{failure.what()};
                } catch (...) {
                    failed("unknown error");
                    throw Failure{"unknown error during re-encode"};
                }
                const bool fits = UnderCap(size, maxBytes);
                log("info", SizeText(size) + (maxBytes ? " (limit " + SizeText(maxBytes) : std::string(" (no limit")) +
                                                       (fits ? ", fits)" : ", too large)"));
                if (best.Consider(static_cast<double>(size), fits)) {
                    keep = work;
                    keepAttempt();
                }
                if (!maxBytes || stop(size) || !next(size, fits)) break;
            }
        } catch (const Stopped&) {
            throw;                      // the finished tries are gone on with later
        } catch (...) {
            keep.clear();
            cleanup();
            throw;
        }
        cleanup();
        made = keep;
        return best.Fits();
    }
};
}

namespace {
thread_local std::chrono::steady_clock::time_point tLastFrame;
thread_local bool tBackground = false;     // the encoder was last told a race is on
thread_local bool tGoverned = false;       // and it took that on itself (see YieldToRun)

// Waits as long as it takes: the recording may exist only in memory, so giving up would lose it. After a while, re-encodes
// that stand still have to let go of theirs, or this one and they could wait for each other.
HRESULT WaitForMemory(uint64_t needed, uint64_t held = 0) {
    constexpr ULONGLONG kPatienceMs = 30000;
    bool waiting = false;
    ULONGLONG patience = 0;
    for (;;) {
        if (StopWanted()) return E_ABORT;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        if (!GlobalMemoryStatusEx(&memory)) {
            const DWORD error = GetLastError();
            hostlog::Write("warn", "re-encoder", "The re-encode could not read how much memory is free");
            return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
        }
        const MemoryFit fit = ReencodeMemoryFit(memory.ullTotalPhys, memory.ullAvailPhys, needed, held);
        if (fit == MemoryFit::Impossible) return E_OUTOFMEMORY;
        if (fit == MemoryFit::Ready) {
            if (waiting) hostlog::Write("info", "re-encoder", "Enough memory is free again: the re-encode goes on");
            return S_OK;
        }
        if (!waiting) {
            hostlog::Write("warn", "re-encoder", "The re-encode is waiting for free memory (it needs " + SizeText(needed) + ")");
            waiting = true;
            patience = GetTickCount64() + kPatienceMs;
        }
        if (GetTickCount64() > patience) {
            history::LetGoOfMemory();
            patience = GetTickCount64() + kPatienceMs;
        }
        Sleep(500);
    }
}

class RunGateScope {
public:
    explicit RunGateScope(const RunGate& gate) { tRunGate = &gate; tLastFrame = {}; tBackground = tGoverned = false; }
    ~RunGateScope() { tRunGate = nullptr; }
    RunGateScope(const RunGateScope&) = delete;
    RunGateScope& operator=(const RunGateScope&) = delete;
};

// Waits while a race is on, under the pause policy, whether or not the recorder is still on (the game thread keeps
// history::RunActive current, and clears it when the host shuts down), unless the player chooses to slow down instead. Said
// once in the log.
void WaitForQuietRun() {
    if (!tRunGate || history::Current().policy != RunPolicy::Pause) return;
    bool said = false;
    while (history::Current().policy == RunPolicy::Pause && history::RunActive()) {
        if (StandStillIfAsked()) continue;
        history::Current().paused = true;
        if (!said) hostlog::Write("info", "re-encoder", "Re-encode paused until the run ends");
        said = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (said) hostlog::Write("info", "re-encoder", "Re-encode resumed");
    history::Current().paused = false;
    tLastFrame = {};
}

// Called for each frame a re-encode writes. Under the pause policy it waits out a race. Under the throttle policy a
// software AV1 encoder is moved out of the game's way while a race is on (its workers go onto a few cores of their own
// at the lowest priority) and given everything back when it is over; any other encoder sleeps about as long as the
// frame took (at most 100 ms) while a race is on, so the re-encode takes about half of what it would. The policy may
// change between two frames, during a race too: an encoder moved out of the way always gets everything back. Nothing for a
// re-encode with no gate (the lab, the tests, a save the capture thread itself runs).
void YieldToRun(Encoder& encoder) {
    if (!tRunGate) return;
    if (StandStillIfAsked()) tLastFrame = {};
    using namespace std::chrono;
    const auto now = steady_clock::now();
    WaitForQuietRun();
    const bool slow = history::Current().policy == RunPolicy::Throttle && history::RunActive();
    if (slow != tBackground) {
        tBackground = slow;
        tGoverned = encoder.Background(slow);
    }
    if (slow && !tGoverned && tLastFrame != steady_clock::time_point{})
        std::this_thread::sleep_for(std::min<steady_clock::duration>(now - tLastFrame, milliseconds(100)));
    tLastFrame = steady_clock::now();
}

// Cores a software AV1 re-encode may take while it is gated: half of them. (A race that is on narrows them further, by
// processor: see SvtAv1::SetBackground.)
unsigned ReencodeThreads() {
    return std::max(1u, std::max(1u, std::thread::hardware_concurrency()) / 2);
}
}

namespace {
// The picture, frame rate and audio a re-encode writes: the re-encode's own settings where given (the recording's
// otherwise), from a source picture of `srcWidth` x `srcHeight` (the recording's size, without an encoder's padding).
struct Profile { PictureSize size; unsigned fps, audioBitrate; };
Profile ProfileOf(const Options& options, unsigned srcWidth, unsigned srcHeight) {
    return {ReencodeTargetSize(srcWidth, srcHeight, options.reencodeWidth, options.reencodeHeight),
            options.reencodeFps ? options.reencodeFps : options.fps,
            options.reencodeAudioBitrate ? options.reencodeAudioBitrate : options.audioBitrate};
}
// Gives `encoder` everything `source` has on a constant grid of `fps` frames a second, its sound with it. With `opening`
// that card fades away over the start, as `timing` says. `fit` scales a frame for the encoder, once
// however often it is shown; `yield(at, whole)` is called before each frame, with its time and the length of it all.
template <class Sink, class Fit, class Yield>
void WriteTimeline(InputSource& source, Sink& encoder, unsigned fps, intro::Overlay* opening, const intro::Timing& timing, Fit fit,
                   Yield yield) {
    const int64_t lead = opening ? timing.lead : 0, whole = source.Span() + lead;
    FrameGrid grid;
    Bytes held;
    bool have = false, ready = false;  // `ready`: held has been scaled
    InputSource::Item item;
    const auto emit = [&] {
        yield(grid.Time(), whole);
        if (!ready && !encoder.Has(grid.Time())) {
            fit(held);
            ready = true;
        }
        encoder.Frame(held, grid.Time(), grid.Duration());
        ++grid.slot;
    };
    // What comes before the recording: its first frame, still, under the card, with silence beside it in step.
    const auto open = [&](const Bytes& first) {
        constexpr int64_t kSilence = 1000000;       // 0.1 s at a time
        grid.Reset(fps, 0);
        for (int64_t at = 0; at < lead; at += kSilence) {
            const int64_t end = std::min(at + kSilence, lead);
            encoder.Audio({at, Bytes(static_cast<size_t>((end - at) * 48000 / 10000000) * 4, 0)});
            while (grid.Time() + grid.Duration() / 2 < end) {
                held = first;
                opening->Fade(held, grid.Time(), timing.fade);
                ready = false;
                emit();
            }
        }
        // With no lead nothing is held yet, and the first frame may come later than the first slot: it stands in for it.
        if (held.empty()) {
            held = first;
            opening->Fade(held, 0, timing.fade);
        }
    };
    std::vector<AudioChunk> early;                  // sound the file has before its first frame
    const auto sound = [&](AudioChunk chunk) {
        chunk.at += lead;
        if (opening) intro::Overlay::FadeSound(chunk.data, chunk.at, timing.fade);
        encoder.Audio(std::move(chunk));
    };
    while (source.Next(item)) {
        if (!item.video) {
            if (opening && !have) early.push_back({item.at, std::move(item.data)});
            else sound({item.at, std::move(item.data)});
            continue;
        }
        if (opening) {
            if (!have) {
                open(item.data);
                for (AudioChunk& chunk : early) sound(std::move(chunk));
                early.clear();
                have = true;
            }
            item.at += lead;
            opening->Fade(item.data, item.at, timing.fade);
        }
        if (!have) grid.Reset(fps, item.at);
        // Each grid slot shows the frame that was current when the slot came up; half a slot of slack so a
        // source timestamp rounded to the container's units still lands in its own slot.
        while (have && grid.Time() + grid.Duration() / 2 < item.at) emit();
        held = std::move(item.data);
        have = true;
        ready = false;
    }
    Require(have, "the recording has no video frames");
    while (grid.Time() < whole) emit();
}
}

// Encodes `from` again into `to` on a constant frame grid; audio is carried over. The picture, frame rate and audio are
// the re-encode's own (see ProfileOf), the picture scaled on the graphics card when its size differs from the
// recording's. Only [start, end) of it (100 ns units; end 0 is the end) is encoded, as a recording of its own that
// starts at 0. With options.introCard that card fades away over its beginning (intro::Timing).
void Reencode(const std::wstring& from, const std::wstring& to, Options options, unsigned bitrate,
              SvtAv1Mode svtMode, unsigned crf, int64_t start, int64_t end, IStream* memory,
              IStream** memoryOutput, bool* fullRangeOutput, uint64_t retainedBytes) {
    if (memoryOutput) *memoryOutput = nullptr;
    Require(!options.pyrowave, "PyroWave is not a re-encode output codec");
    std::unique_ptr<InputSource> source = options.pyrowaveInput || options.rawInput
        ? std::unique_ptr<InputSource>(std::make_unique<CaptureMkvSource>(from, options.rawInput, memory))
        : std::unique_ptr<InputSource>(std::make_unique<Source>(from, options.codec != Codec::H264, false, memory));
    if (start || end) source->Seek(start, end);
    // The recording's own size; rows or columns an encoder padded it with (AV1 on AMD cards adds two rows) are cut.
    if (options.width && options.width < source->width) source->width = options.width;
    if (options.height && options.height < source->height) source->height = options.height;
    source->width &= ~1u;
    source->height &= ~1u;
    std::optional<intro::Overlay> opening;
    if (options.introCard) opening.emplace(*options.introCard, source->width, source->height, source->FullRange());
    const Profile profile = ProfileOf(options, source->width, source->height);
    const bool scaled = NeedsScale(source->width, source->height, profile.size);
    options.width = profile.size.width;
    options.height = profile.size.height;
    options.fps = profile.fps;
    options.audioBitrate = profile.audioBitrate;
    options.audioCodec = options.reencodeAudioCodec;
    options.bitrate = bitrate;
    options.pyrowaveInput = false;
    options.rawInput = false;
    // A gated (background) software AV1 re-encode is sized for fewer cores, so the game keeps the rest.
    if (tRunGate && options.codec == Codec::AV1 && !options.hardware) options.encoderThreads = ReencodeThreads();
    ComPtr<BufferedStream> out;
    out.Attach(new BufferedStream(bitrate / 4, 0, 0, memoryOutput != nullptr));
    out->Accelerate();
    if (memoryOutput) {
        BufferedStream* output = out.Get();
        out->SetMemoryGuard([output, retainedBytes](uint64_t bytes) {
            const uint64_t outputBytes = output->MemoryBytes();
            if (outputBytes > UINT64_MAX - retainedBytes) return E_OUTOFMEMORY;
            return WaitForMemory(bytes, retainedBytes + outputBytes);
        });
    } else Check(out->Spill(to), "create the smaller recording");
    bool fullRange = false;
    try {
        {
            Encoder encoder(options, out.Get(), 0, svtMode, crf, true);
            fullRange = encoder.FullRange();
            tBackground = tGoverned = false;        // a new encoder (each try has one) has not been told yet
            std::unique_ptr<FrameScaler> scaler;
            bool narrow = false;  // the card scales 8-bit pictures only; the encoder widens them again
            const auto fit = [&](Bytes& frame) {
                if (!scaled) return;
                if (!scaler)                 scaler = std::make_unique<FrameScaler>(source->width, source->height, options.width, options.height);
                const size_t eight = static_cast<size_t>(source->width) * source->height * 3 / 2;
                if (narrow && frame.size() == eight * 2) frame = NarrowTo8Bit(frame);
                try {
                    frame = scaler->Scale(frame);
                } catch (const Failure&) {
                    if (narrow || frame.size() != eight * 2) throw;
                    narrow = true;
                    frame = scaler->Scale(NarrowTo8Bit(frame));
                }
            };
            WriteTimeline(*source, encoder, options.fps, opening ? &*opening : nullptr,
                          intro::TimingFor(options.introCountdown), fit, [&](int64_t at, int64_t whole) {
                YieldToRun(encoder);
                if (encoder.Has(at)) at = options.kept->Last();         // (it is there in no time)
                if (tRunGate && whole > 0)
                    history::Current().permille = static_cast<unsigned>(std::clamp<int64_t>(at * 1000 / whole, 0, 1000));
            });
            encoder.Finish();
        }
        if (memoryOutput) Check(out->OpenMemory(memoryOutput), "open the re-encoded memory buffer");
        else {
            Check(out->Finish(), "write the smaller recording");
            FixMp4Headers(to, options, fullRange);
        }
        if (fullRangeOutput) *fullRangeOutput = fullRange;
    } catch (...) {
        out->Discard();
        throw;
    }
}

namespace {
double IntroSeconds(const Options& options) {
    return options.introCard ? static_cast<double>(intro::TimingFor(options.introCountdown).lead) / 10000000 : 0;
}
// The numbers a re-encode of `seconds` of a recording that is `wholeSeconds` long is planned from. The target is the
// smallest visually transparent file and the cap is a ceiling, never aimed at: the transparent rate for the codec at
// this resolution and frame rate (never above a compressed original's own video bit rate, which its quality cannot
// exceed), lowered to the cap's rate only when the transparent size would still miss the cap.
struct ReencodePlan {
    Options options;  // the re-encode's own settings (its width and height are still the recording's)
    Profile profile{};
    double seconds = 0;     // of the file: the recording's, and the intro's in front of it
    double audioBits = 0, capRate = 0, originalVideoRate = 0, transparent = 0;
};
ReencodePlan PlanReencode(const std::wstring& path, const Options& settings, double seconds, double wholeSeconds,
                          IStream* memory, std::vector<std::pair<Codec, bool>>& excluded) {
    ReencodePlan plan;
    plan.options = settings;
    Options& options = plan.options;
    options.mp4 = true;
    options.rawOutput = false;
    options.pyrowave = false;
    options.pyrowaveInput = settings.pyrowave;
    options.rawInput = settings.rawOutput;
    options.codec = settings.reencodeCodec;        // the re-encode's own encoder, independent of the recording's
    options.hardware = settings.reencodeHardware;
    options.autoBitrate = false;                   // every rate below is computed, never Auto's 10-bit value
    // Resolved to whatever actually starts (the fixed fallback ladder, see ResolveReencoder) before anything below
    // is computed from options.codec/options.hardware, so a fallback is planned exactly as if it had been requested
    // directly - nothing of the original (unusable) choice survives into the quality math that follows.
    {
        const Options resolved = ResolveReencoder(options, excluded);
        options.codec = resolved.codec;
        options.hardware = resolved.hardware;
    }
    plan.profile = ProfileOf(settings, settings.width & ~1u, settings.height & ~1u);
    plan.seconds = seconds;
    plan.audioBits = AudioBitsPerSecond(settings.reencodeAudioCodec, plan.profile.audioBitrate);
    plan.capRate = options.maxBytes
        ? std::min<double>(kMaxVideoBitsPerSecond,
                           ReencodeVideoBitrate(options.maxBytes, seconds, static_cast<unsigned>(plan.audioBits)))
        : kMaxVideoBitsPerSecond;
    // A part of a recording is held to the whole one's average rate: its own size is not known.
    plan.originalVideoRate = static_cast<double>(InputBytes(path, memory)) * 8 / wholeSeconds - plan.audioBits;
    // The transparent rate (VMAF 95) of the model in reencode_plan.hpp, at the re-encode's own picture and frame rate.
    plan.transparent = RateModel::For(options.codec, options.hardware)
                           .Rate95(plan.profile.size.width, plan.profile.size.height, plan.profile.fps);
    if (!settings.rawOutput)
        plan.transparent = std::min(plan.transparent, plan.originalVideoRate);
    plan.transparent = ReencodeSearch::Bitrate(plan.transparent);
    return plan;
}
}

namespace {
// The file is there, not empty, and has left Windows' write cache.
bool OnDisk(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    const bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && FlushFileBuffers(file);
    CloseHandle(file);
    return ok;
}
std::wstring TryFile(const std::wstring& stem, size_t number) { return stem + L".fit" + std::to_wstring(number) + L".mp4"; }

// The finished frames of the try under way, kept for when the game is closed in the middle of it.
std::wstring FramesFile(const std::wstring& stem) { return stem + L".frames"; }

// Two unfinished re-encodes of a source may each have tries on disk: their names say whose they are.
std::wstring JobStem(const std::wstring& stem, uint64_t job) { return stem + L".job" + std::to_wstring(job); }

// The tries at one file, kept in the history as they finish. Those an earlier run of the job finished for this same
// file, with the same encoder, come first and are not made again, as long as each one's file is there and whole.
class TryLog {
public:
    TryLog(uint64_t job, const std::wstring& stem, int64_t start, Codec codec, bool hardware, bool memory, uint64_t maxBytes)
        : job_(job), stem_(stem), start_(start), codec_(codec), hardware_(hardware), memory_(memory) {
        history::Job saved;
        if (!job_ || !history::FindJob(job_, saved)) {
            job_ = 0;
            return;
        }
        // Up to the last one after which the best try is still there, as a file or, for a source in memory, held.
        if (memory_ && !history::FindHeldTry(job_, held_)) saved.tries.clear();
        BestFit best;
        size_t good = 0;
        bool there = false;
        for (size_t i = 0; i < saved.tries.size(); ++i) {
            const history::Try& t = saved.tries[i];
            if (t.start != start_ || t.codec != codec_ || t.hardware != hardware_ || !t.size) break;
            if (best.Consider(static_cast<double>(t.size), UnderCap(t.size, maxBytes))) there = memory_ ? i == held_.index : FileOf(i, t.bytes);
            if (there) good = i + 1;
        }
        tries_.assign(saved.tries.begin(), saved.tries.begin() + static_cast<std::ptrdiff_t>(good));
        earlier_ = tries_.size();
        if (tries_.size() != saved.tries.size()) history::JobTries(job_, tries_);
        if (earlier_)
            hostlog::Write("info", "re-encoder", "Going on after " + std::to_string(earlier_) + " finished tries of this re-encode");
    }
    // Of a source in memory, a try only has a file if the game was about to close (see history::SaveHeldTries).
    ~TryLog() {
        if (memory_ && !StopWanted())
            for (size_t i = 1; i <= tries_.size(); ++i) DeleteFileW(TryFile(stem_, i).c_str());
    }
    TryLog(const TryLog&) = delete;
    TryLog& operator=(const TryLog&) = delete;
    // The next try of the earlier run, or null once they are used up.
    const history::Try* Earlier() { return next_ < earlier_ ? &tries_[next_++] : nullptr; }
    // The one Earlier gave last, when it is the one held in memory; else null.
    const history::HeldTry* Held() const { return held_.file && next_ == held_.index + 1 ? &held_ : nullptr; }
    void Done(double setting, uint64_t size, const std::wstring& file) {
        if (!job_) return;
        if (!memory_ && !OnDisk(file)) {
            job_ = 0;
            return;
        }
        tries_.push_back({start_, codec_, hardware_, setting, size, memory_ ? 0 : FileBytes(file)});
        history::JobTries(job_, tries_);
    }
    // The last try is the best so far. (An earlier run's is held already.)
    void Best(IStream* file, bool fullRange, const Options& options) {
        if (!job_ || !memory_ || tries_.size() == earlier_) return;
        history::HeldTry held{tries_.size() - 1, nullptr, fullRange, {}};
        if (FAILED(file->Clone(&held.file))) return;
        held.write = [path = TryFile(stem_, tries_.size()), options, fullRange](IStream* from) {
            DeleteFileW(path.c_str());
            history::WriteStream(from, path, true);
            FixMp4Headers(path, options, fullRange);
            return FileBytes(path);
        };
        history::HoldTry(job_, std::move(held));
    }

private:
    bool FileOf(size_t index, uint64_t bytes) const {
        WIN32_FILE_ATTRIBUTE_DATA file{};
        return bytes && GetFileAttributesExW(TryFile(stem_, index + 1).c_str(), GetFileExInfoStandard, &file) &&
               ((static_cast<uint64_t>(file.nFileSizeHigh) << 32) | file.nFileSizeLow) == bytes;
    }

    uint64_t job_;
    std::wstring stem_;
    int64_t start_;
    Codec codec_;
    bool hardware_, memory_;
    std::vector<history::Try> tries_;
    size_t earlier_ = 0, next_ = 0;
    history::HeldTry held_;
};
}

void DeleteTries(const std::wstring& recording, uint64_t job) {
    const std::wstring stem = JobStem(recording.substr(0, recording.find_last_of(L'.')), job);
    for (size_t number = 1; number <= ReencodeSearch::kReencodeAttempts; ++number) DeleteFileW(TryFile(stem, number).c_str());
    ForgetKeptFrames(job, FramesFile(stem));
}

// The same for only [start, end) of the recording (100 ns units; end 0 is the end), as a recording of its own. It never
// decides to cut the recording into parts: that is ReencodeToMp4Segmented's to do. `excluded` is the re-encoders
// already known not to work (see ResolveReencoder, PlanReencode); ReencodeToMp4Range below grows it and calls this
// again on a late, unexpected failure (ReencoderNotStarted) instead of giving up outright.
namespace {
bool ReencodeToMp4RangeOnce(const std::wstring& path, const Options& settings, int64_t start, int64_t end,
                            std::wstring& made, std::wstring& encoder, IStream* memory,
                            std::vector<std::pair<Codec, bool>>& excluded) {
    Runtime runtime;
    const int64_t whole = settings.pyrowave || settings.rawOutput
        ? (memory ? PyrowaveMkvReader(CloneMemory(memory).Get(), settings.rawOutput).duration
                  : PyrowaveMkvReader(path, settings.rawOutput).duration)
        : Source(path, false, false, memory).duration;
    Require(start >= 0 && start < whole && (!end || end > start), "the part of the recording to shrink is empty");
    const double footage = static_cast<double>((end && end < whole ? end : whole) - start) / 10000000;
    const double seconds = footage + IntroSeconds(settings);
    const ReencodePlan plan = PlanReencode(path, settings, seconds, static_cast<double>(whole) / 10000000, memory, excluded);
    const Options& options = plan.options;
    encoder = history::EncoderTag(options.codec, options.hardware);
    const double audioBits = plan.audioBits, capRate = plan.capRate, originalVideoRate = plan.originalVideoRate;
    const std::wstring stem = path.substr(0, path.find_last_of(L'.'));
    const bool qualityMode = options.codec == Codec::AV1 && !options.hardware;
    const SvtAv1Mode svtMode = qualityMode ? SvtAv1Mode::Offline : SvtAv1Mode::Realtime;
    // Quality re-encodes (software AV1) start at the transparent CRF for the same reason.
    const double transparent = plan.transparent;
    const bool transparentFits = !options.maxBytes || transparent <= capRate;
    // The first try aims at the middle of the window the search accepts, not at its top.
    constexpr double kAimFactor = (kReencodeFloorFraction + kReencodeFraction) / 2 / kReencodeFraction;
    const double aimRate = capRate * kAimFactor;
    double bitrate = ReencodeSearch::Bitrate(transparentFits ? transparent : aimRate);
    // The model's rate is what kConversionCrf is taken to produce; a CRF is moved by the size ratio to the rate wanted.
    const double av1ModelRate = RateModel::For(Codec::AV1, false)
                                    .Rate95(plan.profile.size.width, plan.profile.size.height, plan.profile.fps);
    const auto crfFor = [&](double rate) {
        if (!(rate > 0 && av1ModelRate > rate)) return kConversionCrf;
        const long seeded = std::lround(static_cast<double>(kConversionCrf) +
                                        ReencodeSearch::kCrfPerSizeDoubling * std::log2(av1ModelRate / rate));
        return static_cast<unsigned>(std::clamp(seeded, static_cast<long>(ReencodeSearch::kMinQualityCrf), long{kMaxCrf}));
    };
    // The best quality worth having is the original's own (or the model's, VMAF 95: `transparent`): a lower CRF, or a
    // higher bit rate, only makes a bigger file. The search never goes past it and stops there once the file fits.
    const double wantedRate = std::max(0.0, originalVideoRate);
    const unsigned bestCrf = crfFor(wantedRate);
    unsigned crf = bestCrf;
    if (qualityMode && !transparentFits) crf = std::max(bestCrf, crfFor(std::min(wantedRate, aimRate)));
    unsigned previousCrf = crf;
    // The setting corrected between tries (reencode_search.hpp): the CRF (9 points halve a file), or the log of the bit
    // rate (the file's size follows it, less the audio's share).
    SizeSearch search(options.maxBytes,
                      qualityMode ? -std::log(2.0) / ReencodeSearch::kCrfPerSizeDoubling
                                  : std::clamp(bitrate / (bitrate + audioBits), 0.3, 1.0),
                      qualityMode ? 1.0 : 0.005,
                      qualityMode ? static_cast<double>(std::max(ReencodeSearch::kMinQualityCrf, bestCrf))
                                  : std::log(double{kMinVideoBitsPerSecond}),
                      qualityMode ? static_cast<double>(kMaxCrf) : std::log(transparent));
    const auto setting = [&] { return qualityMode ? static_cast<double>(crf) : std::log(bitrate); };
    ComPtr<IStream> candidate, bestMemory;
    bool candidateFullRange = false, bestFullRange = false;
    const uint64_t job = tRunGate ? tRunGate->job : 0;
    const std::wstring tryStem = job ? JobStem(stem, job) : stem;
    TryLog log(job, tryStem, start, options.codec, options.hardware, memory != nullptr, options.maxBytes);
    const bool memoryFits = ReencodeSearch{options.maxBytes}(
        tryStem, made,
        [&](const std::wstring& work) {
            if (tRunGate) {
                history::Current().permille = 0;
                ++history::Current().attempt;
            }
            if (const history::Try* earlier = log.Earlier()) {
                if (qualityMode) crf = ReencodeSearch::Crf(earlier->setting);
                else bitrate = ReencodeSearch::Bitrate(earlier->setting);
                if (memory) {
                    const history::HeldTry* held = log.Held();
                    candidate = held ? held->file : nullptr;
                    candidateFullRange = held && held->fullRange;
                }
                return earlier->size;
            }
            DeleteFileW(work.c_str());
            const double used = qualityMode ? static_cast<double>(crf) : bitrate;
            Options trying = options;
            if (qualityMode && job) {
                // Everything its frames depend on.
                trying.kept = KeepFrames(job, FramesFile(tryStem),
                                         "CRF " + std::to_string(crf) + ", " + std::to_string(plan.profile.size.width) + "x" +
                                             std::to_string(plan.profile.size.height) + " at " + std::to_string(plan.profile.fps) + " of " +
                                             std::to_string(whole) + " from " + std::to_string(start) + " to " + std::to_string(end) +
                                             (options.introCard ? ", intro " + std::to_string(options.introCountdown) : ""));
                if (const int64_t last = trying.kept->Last(); last > 0)
                    hostlog::Write("info", "re-encoder", "Going on with this file after the first " + LengthText(last) + " of it, which were encoded before");
            }
            const auto finished = [&] {
                if (trying.kept) ForgetKeptFrames(job, FramesFile(tryStem));
            };
            if (memory) {
                candidate.Reset();
                const double predicted = (bitrate + audioBits) * seconds / 8 * (1 + kContainerOverhead);
                const double estimatedBytes = std::max(8.0 * 1048576, predicted * 1.25);
                Require(std::isfinite(estimatedBytes) && estimatedBytes < static_cast<double>(UINT64_MAX),
                        "estimated re-encode memory is too large");
                const uint64_t estimate = static_cast<uint64_t>(estimatedBytes);
                const uint64_t sourceBytes = InputBytes(path, memory);
                const uint64_t bestBytes = bestMemory ? InputBytes(work, bestMemory.Get()) : 0;
                Require(sourceBytes <= UINT64_MAX - bestBytes, "re-encode memory size is too large");
                const uint64_t retainedBytes = sourceBytes + bestBytes;
                Check(WaitForMemory(estimate, retainedBytes), "wait for re-encode memory");
                Reencode(path, work, trying, static_cast<unsigned>(bitrate), svtMode, crf, start, end, memory,
                         &candidate, &candidateFullRange, retainedBytes);
                // AV1's clean-aperture and pixel-aspect boxes can add at most 56 bytes when the MP4 headers are fixed.
                const uint64_t size = InputBytes(work, candidate.Get()) + (options.codec == Codec::AV1 ? 56 : 0);
                log.Done(used, size, work);
                finished();
                return size;
            }
            Reencode(path, work, trying, static_cast<unsigned>(bitrate), svtMode, crf, start, end, nullptr);
            const uint64_t size = FileBytes(work);
            log.Done(used, size, work);
            finished();
            return size;
        },
        [&] {
            return qualityMode ? "CRF " + std::to_string(crf) + (crf < previousCrf ? " (higher quality), " : ", ")
                               : std::to_string(static_cast<unsigned>(bitrate / 1000)) + " kb/s video, ";
        },
        [&](uint64_t size) { return search.Done(setting(), static_cast<double>(size)); },
        [&](uint64_t size, bool) {
            search.Observe(setting(), static_cast<double>(size));
            if (qualityMode && size && !settings.pyrowave) {
                // What the try cost over what the model said, with the CRF taken back to kConversionCrf: teaches the
                // software AV1 rate its machine's real figure (reencode_plan.hpp, RateCalibration).
                // (An intro is a still picture: next to nothing beside its sound.)
                const double video = (static_cast<double>(size) * 8 / (1 + kContainerOverhead) - audioBits * seconds) / footage;
                const double modelRate = RateModel::For(Codec::AV1, false)
                                             .Rate95(plan.profile.size.width, plan.profile.size.height, plan.profile.fps);
                if (video > 0 && modelRate > 0) {
                    const double atConversionCrf =
                        video * std::exp2((static_cast<double>(crf) - kConversionCrf) / ReencodeSearch::kCrfPerSizeDoubling);
                    RateCalibration::Observe(Codec::AV1, false, atConversionCrf / modelRate);
                }
            }
            double next = 0;
            if (!search.Next(next)) return false;
            if (qualityMode) previousCrf = std::exchange(crf, ReencodeSearch::Crf(next));
            else bitrate = ReencodeSearch::Bitrate(std::exp(next));
            return true;
        },
        [&] {
            if (memory) {
                bestMemory = candidate;
                bestFullRange = candidateFullRange;
                if (bestMemory) log.Best(bestMemory.Get(), bestFullRange, options);
            }
        }, memory != nullptr);
    if (!memory) return memoryFits;
    if (!memoryFits || !bestMemory) {
        made.clear();
        return false;
    }
    static std::atomic<uint64_t> nextMemoryOutput{0};
    made = stem + L".memoryfit-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(++nextMemoryOutput) + L".mp4";
    history::WriteStream(bestMemory.Get(), made, true);
    FixMp4Headers(made, options, bestFullRange);
    const uint64_t finalBytes = FileBytes(made);
    if (!UnderCap(finalBytes, options.maxBytes)) {
        hostlog::Write("warn", "re-encoder", "The re-encode is over the maximum file size once finished (" +
                                               SizeText(finalBytes) + ")");
        if (!DeleteFileW(made.c_str()))
            throw Failure{"could not remove oversized re-encode at " + Utf8(made)};
        made.clear();
        return false;
    }
    return true;
}
}

// Walks the fixed re-encoder fallback ladder (see ResolveReencoder, PlanReencode) when the one requested, or any later
// one, cannot actually start: a later rung always replans and resolves completely fresh, carrying over nothing from an
// earlier one's settings.
bool ReencodeToMp4Range(const std::wstring& path, const Options& settings, int64_t start, int64_t end, std::wstring& made,
                        std::wstring& encoder, IStream* memory) {
    std::vector<std::pair<Codec, bool>> excluded;
    for (;;) {
        try {
            return ReencodeToMp4RangeOnce(path, settings, start, end, made, encoder, memory, excluded);
        } catch (const ReencoderNotStarted& failure) {
            ThrowIfStopped();
            hostlog::Write("warn", "re-encoder",
                           "The encoder stopped working after it started (" + failure.message + "); trying another");
            excluded.push_back({failure.codec, failure.hardware});
        }
    }
}

namespace {
// A finished part's temporary name says what made it: one that fell back to another encoder may be named in a later session.
std::wstring PartFile(const std::wstring& stem, size_t number, const std::wstring& encoder) {
    return stem + L".part" + std::to_wstring(number) + L"." + encoder + L".fit.mp4";
}
// What PartFile was given; `otherwise` for a part an earlier version left, whose name doesn't say.
std::wstring PartEncoder(const std::wstring& file, const std::wstring& otherwise) {
    for (const Codec codec : {Codec::H264, Codec::H265, Codec::AV1})
        for (const bool hardware : {false, true}) {
            const std::wstring tag = history::EncoderTag(codec, hardware), end = L"." + tag + L".fit.mp4";
            if (file.size() > end.size() && file.compare(file.size() - end.size(), end.size(), end) == 0) return tag;
        }
    return otherwise;
}
// Gives a finished re-encode of `recording` its name, never one that is taken; "" when it can't. `part` 0: it is in one file.
std::wstring NameReencode(const std::wstring& file, const std::wstring& recording, unsigned number, const std::wstring& encoder, size_t part) {
    const std::wstring name = history::RunName(recording) + (number < 10 ? L"_Enc0" : L"_Enc") + std::to_wstring(number) + L"_" + encoder;
    return MoveUnique(file, part ? name + L"_Part" + std::to_wstring(part) : name, L".mp4");
}
}

bool ReencodeSegments(const std::wstring& path, int64_t duration, uint64_t count, const SegmentEncoder& encode,
                      std::vector<std::wstring>& madeParts, std::string& error, const PartLog* log) {
    error.clear();
    const std::wstring stem = path.substr(0, path.find_last_of(L'.'));
    // Each part is encoded from the original on its own and held under its temporary name until every part is done: a
    // later part failing never costs the earlier ones.
    std::vector<std::wstring> temps;
    size_t failed = 0;
    count = std::clamp<uint64_t>(count, 1, static_cast<uint64_t>(std::max<int64_t>(duration, 1)));
    for (uint64_t i = 0; i < count; ++i) {
        // The last tick of the recording is the furthest a part may start or end (the last part ends at the end).
        const int64_t start = std::min(ReencodeSegmentBound(duration, count, i), duration - 1);
        const bool last = i + 1 == count;
        const int64_t end = last ? 0 : std::min(ReencodeSegmentBound(duration, count, i + 1), duration - 1);
        if (start < 0 || start >= duration || (!last && end <= start)) continue;
        const size_t number = temps.size() + 1;
        if (log && number <= log->done.size() && FileExists(log->done[number - 1])) {
            hostlog::Write("info", "re-encoder", "Re-encode part " + std::to_string(number) + " was already made");
            temps.push_back(log->done[number - 1]);
            continue;
        }
        if (tRunGate) {
            history::Current().part = static_cast<unsigned>(number);
            history::Current().attempt = 0;
        }
        std::wstring made, encoder;
        bool fits = false;
        try {
            fits = encode(start, end, made, encoder);
        } catch (const Failure& failure) {
            ThrowIfStopped();
            hostlog::Write("warn", "re-encoder", "Re-encode part " + std::to_string(number) + " failed: " + failure.message);
        } catch (const std::bad_alloc&) {
            hostlog::Write("warn", "re-encoder", "Re-encode part " + std::to_string(number) + " ran out of memory");
        }
        const std::wstring temp = PartFile(stem + (log ? log->tag : std::wstring()), number, encoder);
        if (!fits || !MoveFileExW(made.c_str(), temp.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (!made.empty()) DeleteFileW(made.c_str());
            failed = number;
            break;
        }
        temps.push_back(temp);
        if (log && log->finished) log->finished(temp);
    }
    size_t unnamed = 0;
    const unsigned number = history::NextReencode(path);
    for (size_t i = 0; i < temps.size(); ++i) {
        const std::wstring result = NameReencode(temps[i], path, number, PartEncoder(temps[i], log ? log->encoder : std::wstring()), i + 1);
        if (result.empty()) {
            DeleteFileW(temps[i].c_str());
            if (!unnamed) unnamed = i + 1;
        } else {
            madeParts.push_back(result);
        }
    }
    if (failed) error = "PB saved, but re-encode segmentation failed at part " + std::to_string(failed);
    else if (unnamed) error = "PB saved, but re-encoded part " + std::to_string(unnamed) + " could not be named";
    return !failed && !unnamed;
}

bool ReencodeToMp4Segmented(const std::wstring& path, const Options& asked, std::vector<std::wstring>& madeParts,
                            std::string& error, bool* segmented, IStream* memory, const PartLog* log) {
    Options settings = asked;
    error.clear();
    if (segmented) *segmented = false;
    Runtime runtime;
    const int64_t duration = settings.pyrowave || settings.rawOutput
        ? (memory ? PyrowaveMkvReader(CloneMemory(memory).Get(), settings.rawOutput).duration
                  : PyrowaveMkvReader(path, settings.rawOutput).duration)
        : Source(path, false, false, memory).duration;
    Require(duration > 0, "could not read the recording length");
    const double seconds = static_cast<double>(duration) / 10000000;
    // The files and quality the cap and the lowest accepted VMAF allow (reencode_plan.hpp): one file when the cap holds
    // the footage at the best quality, else as few equal parts as keep the quality at or above the floor. This is only
    // ever a prediction (the real encode, per part, resolves and retries its own re-encoder - see ReencodeToMp4Range),
    // so it always starts its own resolution fresh rather than sharing one across parts.
    std::vector<std::pair<Codec, bool>> excluded;
    const double withIntro = seconds + IntroSeconds(settings);
    ReencodePlan plan = PlanReencode(path, settings, withIntro, seconds, memory, excluded);
    const double ceiling = settings.rawOutput ? 0 : std::max<double>(plan.originalVideoRate, kMinVideoBitsPerSecond);
    if (settings.fitSize || settings.fitRate) {
        const Profile wanted = plan.profile;
        const FitChoice fit = FitProfile(RateModel::For(plan.options.codec, plan.options.hardware), wanted.size, wanted.fps,
                                         static_cast<unsigned>(plan.audioBits), withIntro, settings.maxBytes, settings.minVmaf,
                                         settings.fitSize, settings.fitRate, ceiling);
        settings.fitSize = settings.fitRate = false;
        settings.reencodeWidth = fit.size.width;
        settings.reencodeHeight = fit.size.height;
        settings.reencodeFps = fit.fps;
        if (log && log->fitted) log->fitted(fit.size.width, fit.size.height, fit.fps);
        if (NeedsScale(wanted.size.width, wanted.size.height, fit.size) || fit.fps != wanted.fps) {
            hostlog::Write("info", "re-encoder", "Re-encode lowered from " + std::to_string(wanted.size.height) + "p" +
                                                   std::to_string(wanted.fps) + " to " + std::to_string(fit.size.height) + "p" +
                                                   std::to_string(fit.fps) + " to fit " + std::to_string(static_cast<unsigned>(seconds)) +
                                                   " s in the maximum file size");
            excluded.clear();
            plan = PlanReencode(path, settings, withIntro, seconds, memory, excluded);
        }
    }
    const Plan chosen = PlanFor(RateModel::For(plan.options.codec, plan.options.hardware), plan.profile.size.width,
                                plan.profile.size.height, plan.profile.fps, static_cast<unsigned>(plan.audioBits), withIntro,
                                settings.maxBytes, settings.minVmaf, ceiling);
    // One taken up again keeps the cut it had, or its finished parts would not match the rest.
    const uint64_t count = log && log->count ? log->count : chosen.files;
    hostlog::Write("info", "re-encoder", "Re-encode plan: " + std::to_string(count) + " file(s), VMAF " +
                                           std::to_string(chosen.vmaf) + " predicted, about " +
                                           SizeText(chosen.bytesPerFile) + " each" +
                                           (chosen.feasible ? "" : " (the maximum file size is too small for the lowest quality allowed)"));
    hostlog::Write("info", "re-encoder", "Re-encode bit rates: " + DescribeBreakdown(chosen.rates));
    if (count <= 1) {
        std::wstring made, encoder;
        const bool fits = ReencodeToMp4Range(path, settings, 0, 0, made, encoder, memory);
        if (made.empty()) return fits;
        const std::wstring named = NameReencode(made, path, history::NextReencode(path), encoder, 0);
        if (named.empty()) error = "The re-encoded file could not be named; it is at " + Utf8(made);
        madeParts.push_back(named.empty() ? made : named);
        return fits;
    }
    if (segmented) *segmented = true;
    if (log && log->planned) log->planned(count);
    if (tRunGate) history::Current().parts = static_cast<unsigned>(count);
    hostlog::Write("info", "re-encoder", "Re-encode in " + std::to_string(count) + " parts: the maximum file size cannot hold " +
                                           std::to_string(static_cast<unsigned>(seconds)) + " s at VMAF " +
                                           std::to_string(settings.minVmaf) + " or better in fewer");
    return ReencodeSegments(path, duration, count,
                            [&](int64_t start, int64_t end, std::wstring& made, std::wstring& encoder) {
                                if (!start) return ReencodeToMp4Range(path, settings, start, end, made, encoder, memory);
                                Options later = settings;
                                later.introCard.reset();        // the first part has it
                                return ReencodeToMp4Range(path, later, start, end, made, encoder, memory);
                            },
                            madeParts, error, log);
}

namespace {
struct JobResult {
    std::vector<std::wstring> outputs;
    std::string error;
};

bool AllOnDisk(const std::vector<std::wstring>& files) {
    for (const std::wstring& path : files) {
        if (OnDisk(path)) continue;
        hostlog::Write("warn", "re-encoder", "The source recording is kept: could not make sure that its re-encode is on disk (" + Utf8(path) + ")");
        return false;
    }
    return !files.empty();
}

// Deletes a source, wherever it is. "" or why it is still there.
std::string RemoveSource(uint64_t id) {
    history::Release(id);                       // (waits for it to be written to disk, if that is going on)
    history::Source now;
    const bool onDisk = history::Find(id, now) && now.state == history::SourceState::Disk;
    if (onDisk && !DeleteFileW(now.path.c_str()) && FileExists(now.path)) return "the original could not be deleted: " + Utf8(now.path);
    history::SourceRemoved(id);
    return {};
}

bool MakeIntro(const intro::Parts& parts, const Options& options, const std::wstring& path, bool beaten = false) {
    bool made = false;
    try {
        CreateDirectoryW(path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
        made = intro::Save(intro::Compose(parts, options.width, options.height, beaten), path);
    } catch (const std::bad_alloc&) {
    }
    if (!made) hostlog::Write("warn", "re-encoder", "The re-encode's intro could not be made");
    return made;
}

// The encoding of a job's source, from memory or its file, into files with their final names. Throws Failure.
void EncodeJob(const history::Job& job, const history::Source& source, IStream* memory, JobResult& result) {
    Options options = job.options;
    if (options.intro) {
        options.introCountdown = source.countdown;
        auto card = std::make_shared<intro::Image>();
        // A world record that somebody has beaten since is a former one. Asked now, as the re-encode may be made much later.
        const std::wstring former = history::FormerIntroFile(source.id);
        // (one from before leaderboards were kept goes by its map's, which isn't a Daily challenge's)
        const std::string board = !source.board.empty() || !source.daily.empty() ? source.board : history::MapBoard(source.id);
        const bool beaten = source.achievement == Achievement::WorldRecord &&
                            recordcheck::Beaten(board, source.daily.empty() ? history::WorkshopId(history::MapKey(source.id)) : 0, source.time, history::Closing);
        if (beaten && !FileExists(former))
            if (const auto parts = recordcheck::CardParts(source.id, history::Closing); parts && !parts->former.empty()) MakeIntro(*parts, source.options, former, true);
        if (beaten)
            hostlog::Write("info", "re-encoder", FileExists(former) ? "This world record has been beaten since: the intro says \"Former WR\""
                                                                    : "This world record has been beaten since, but its new intro could not be made: it keeps the one from then");
        if ((beaten && intro::Load(former, *card)) || intro::Load(history::IntroFile(source.id), *card)) options.introCard = std::move(card);
        else hostlog::Write("info", "re-encoder", "Re-encoding without an intro: none was made for this recording");
    }
    const std::wstring stem = source.path.substr(0, source.path.find_last_of(L'.'));
    history::MakeFolderOf(source.path);         // (nothing may be in it yet, or the player removed it)
    // Tries a re-encode of this source left when the game closed in the middle of it, but for the finished ones it kept.
    for (size_t number = job.tries.size() + 1; number <= ReencodeSearch::kReencodeAttempts; ++number)
        DeleteFileW(TryFile(JobStem(stem, job.id), number).c_str());
    for (size_t number = 1; number <= ReencodeSearch::kReencodeAttempts; ++number)
        DeleteFileW(TryFile(stem, number).c_str());         // (an older version's, which it never went on with)
    PartLog log;
    log.count = job.parts;
    log.done = job.partsDone;
    log.tag = L".job" + std::to_wstring(job.id);
    log.encoder = history::EncoderTag(options.reencodeCodec, options.reencodeHardware);
    log.planned = [&](uint64_t count) { if (count != job.parts) history::JobParts(job.id, count); };
    log.fitted = [&](unsigned width, unsigned height, unsigned fps) { history::JobFitted(job.id, width, height, fps); };
    log.finished = [&](const std::wstring& file) { history::JobPartDone(job.id, file); };
    std::vector<std::wstring>& made = result.outputs;
    const bool fits = ReencodeToMp4Segmented(source.path, options, made, result.error, nullptr, memory, &log);
    if (!fits && result.error.empty()) result.error = "The re-encode could not get under the maximum file size";
    if (fits && made.empty()) result.error = "The re-encode produced no output";
    // The source goes once every file made from it is there and fits, unless another re-encode of it is waiting: that one
    // deletes it then. The sizes to delete from may have changed since the recording: it takes both, those it was saved
    // under (options.deleteOriginal, see SavePb) and those set now.
    // (Asked of the history again: another re-encode may have passed the deletion on while this one stood still.)
    history::Job latest;
    const bool mayGo = options.deleteOriginal || (history::FindJob(job.id, latest) && latest.options.deleteOriginal);
    if (result.error.empty() && mayGo && AllOnDisk(made) && history::MayDelete(source.id) && !history::PassDeletionOn(source.id)) {
        const std::string problem = RemoveSource(source.id);
        if (!problem.empty()) result.error = "Re-encoded, but " + problem;
    }
}

// A source no re-encode needs any more goes to disk when it is only in memory: it may be the only copy of the run. Then the
// memory is let go of. "" or what went wrong; `saved` when it was written.
std::string KeepSource(uint64_t id, bool& saved) {
    history::Source source;
    std::string problem;
    saved = false;
    if (history::Find(id, source) && source.state == history::SourceState::Memory) {
        saved = history::SaveHeld(id, problem);
        if (!saved) {
            problem = "the source recording could not be saved from memory: " + problem;
            history::SourceLost(id, problem);
        }
    }
    history::Release(id);
    return problem;
}

// Runs a job of the history on this thread, `background` when its turn comes, and says in the history how it ended. One that
// has to give way in the middle of a frame's work, or lost its try to a lack of memory, waits for its next turn here. One that is cancelled ends with no result.
JobResult RunJobHere(uint64_t id, bool background) {
    const ReencoderLogScope scope;
    JobResult result;
    history::Job job;
    if (!history::FindJob(id, job)) {
        history::SkipQueue(id);
        result.error = "There is no such re-encode";
        return result;
    }
    bool saved = false;
    const uint64_t sourceId = job.source;
    const auto cancelled = [&] {
        hostlog::Write("info", "re-encoder", "Re-encode cancelled");
        history::Source of;
        if (history::Find(sourceId, of)) DeleteTries(of.path, id);
        // The player wants the source gone too (history::CancelRules): one in memory never reaches the disk.
        const bool dropped = history::TakeDropped(sourceId);
        if (history::Needed(sourceId)) return result;
        if (dropped && history::MayDrop(sourceId)) {
            result.error = RemoveSource(sourceId);
            if (result.error.empty()) hostlog::Write("info", "recorder", "The source of the cancelled re-encode was discarded" + (of.path.empty() ? "" : ": " + Utf8(of.path)));
        } else result.error = KeepSource(sourceId, saved);
        return result;
    };
    history::Source source;
    const std::string of = history::Find(sourceId, source) ? " of " + Utf8(source.path) : std::string();
    hostlog::Write("info", "re-encoder", "Re-encode queued" + of + ": " + DescribeReencode(job.options));
    ULONGLONG began = 0;
    for (;;) {
        std::optional<history::Turn> turn;
        RunGate gate{id};
        std::optional<RunGateScope> gated;
        if (background) {
            turn.emplace(id);
            if (history::Cancelled(id)) return cancelled();
            history::FollowRunPolicy(id);
            gate.turn = &*turn;
            gated.emplace(gate);
        } else history::SkipQueue(id);
        ComPtr<IStream> memory;
        WIN32_FILE_ATTRIBUTE_DATA savedTimes{};
        bool haveTimes = false, stopped = false;
        try {
            WaitForQuietRun();
            // Again, now that it is its turn: the source may have been saved to disk, or its deletion passed on to this one.
            if (!history::JobStarted(id) || !history::FindJob(id, job)) return cancelled();
            began = GetTickCount64();
            hostlog::Write("info", "re-encoder", "Re-encode started" + of);
            // The memory first: if it is let go of between the two, the source's file is there by then.
            memory = history::Held(job.source);
            history::Find(job.source, source);
            // Finished tries are where the source was read from: held in memory, or files.
            if (!job.tries.empty()) {
                history::HeldTry held;
                const bool inMemory = history::FindHeldTry(id, held);
                if (!memory && inMemory) {              // the source was let go of meanwhile
                    history::SaveHeldTries(id);
                    history::FindJob(id, job);
                } else if (!inMemory && source.state == history::SourceState::Disk) memory.Reset();
            }
            haveTimes = GetFileAttributesExW(source.path.c_str(), GetFileExInfoStandard, &savedTimes) != FALSE;
            Require(memory || haveTimes, "the source recording is gone");
            EncodeJob(job, source, memory.Get(), result);
        } catch (const Stopped&) {
            stopped = true;
        } catch (const Failure& failure) {
            stopped = StopWanted();
            result.error = failure.message;
        } catch (const std::bad_alloc&) {
            result.error = "out of memory";
        }
        memory.Reset();
        // A kept original's dates stay the moment it was saved, whatever read it during the re-encode.
        if (haveTimes) {
            const HANDLE touch = CreateFileW(source.path.c_str(), FILE_WRITE_ATTRIBUTES,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr);
            if (touch != INVALID_HANDLE_VALUE) {
                SetFileTime(touch, &savedTimes.ftCreationTime, nullptr, &savedTimes.ftLastWriteTime);
                CloseHandle(touch);
            }
        }
        if (stopped) {
            result = {};
            if (history::Cancelled(id)) return cancelled();
            hostlog::Write("info", "re-encoder", "Re-encode put back in the queue: it goes on after what it finished so far");
            history::JobStopped(id);
            turn->StayQueued();
            continue;
        }
        const std::string problem = history::Waiting(job.source) ? std::string() : KeepSource(job.source, saved);
        if (saved && !result.error.empty()) result.error += "; the source recording was saved to disk";
        if (!problem.empty()) result.error += (result.error.empty() ? "" : "; ") + problem;
        ForgetKeptFrames(id, FramesFile(JobStem(source.path.substr(0, source.path.find_last_of(L'.')), id)));
        history::JobEnded(id, result.error.empty(), result.outputs, result.error);
        history::TakeDropped(job.source);       // (it was done before it could be cancelled)
        for (const std::wstring& file : result.outputs)
            if (result.error.empty())
                hostlog::Write("info", "re-encoder", "Re-encode finished in " + LengthText(static_cast<int64_t>(GetTickCount64() - began - (turn ? turn->StoodStill() : 0)) * 10000) +
                                                         ": " + Utf8(file) + " (" + SizeText(FileBytes(file)) + ")");
        if (!history::Needed(job.source)) KeepSource(job.source, saved);     // (the last one waiting was cancelled meanwhile)
        return result;
    }
}
}

void RunJob(uint64_t job) {
    const ReencoderLogScope scope;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const JobResult result = RunJobHere(job, true);
    if (!result.error.empty()) hostlog::Write("error", "re-encoder", "Re-encode failed: " + result.error);
}

void SavePb(const std::shared_ptr<CaptureState>& state, ComPtr<BufferedStream> buffer, Clip clip, Options options,
            bool background) {
    // A background save is a thread of its own and yields to the game: it runs below normal priority.
    if (background) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::string error;
    // The intro's card, for every re-encode of this recording and the history's picture. The recording doesn't depend on it.
    options.intro = clip.intro && MakeIntro(*clip.intro, options, history::IntroFile(clip.source)) && clip.introWanted;
    if (clip.intro && !clip.intro->former.empty()) MakeIntro(*clip.intro, options, history::FormerIntroFile(clip.source), true);
    // Shown as soon as the recording has its file, well before any re-encode (which may queue or run for a while) ends.
    const auto showSaved = [&](const std::string& path) {
        std::lock_guard lock(state->paths->mutex);
        state->paths->saved = path;
    };
    uint64_t job = 0;
    history::PreviewClaim preview(clip.source);
    try {
        if (!clip.target.empty()) history::MakeFolderOf(clip.target);
        if (options.reencodeMemory) {
            ComPtr<IStream> memory;
            Check(buffer->OpenMemory(&memory), "open the recorded memory buffer");
            buffer.Reset();
            Require(!clip.target.empty(), "could not name the re-encoded recording");
            history::Hold(clip.source, memory.Get());
            hostlog::Write("info", "recorder", "Recording finished; it stays in memory for its re-encode");
            memory.Reset();                     // the history holds it now, so it can be let go of early
            preview.Make();
            // One to be deleted stays in memory only, to spare the disk: a PyroWave source is gigabytes. It is written if its
            // re-encode fails or the game closes before that is done (close_guard.hpp).
            options.deleteOriginal = options.deleteOriginal && history::MayDelete(clip.source);     // (its size is known now)
            if (!options.deleteOriginal) {
                std::string problem;
                history::Source source;
                if (!history::SaveHeld(clip.source, problem)) error = "could not save the original recording: " + problem;
                else if (history::Find(clip.source, source)) showSaved(Utf8(source.path));
            }
            job = history::AddJob(clip.source, options);
            history::CancelSlower(clip.source);
        } else {
            const HRESULT flushed = buffer->Finish();
            if (FAILED(flushed)) throw Failure{"could not write PB recording; partial file retained at " + Utf8(clip.path)};
            const size_t dot = clip.target.find_last_of(L'.');
            const std::wstring original =
                clip.target.empty() ? std::wstring() : MoveUnique(clip.path, clip.target.substr(0, dot), clip.target.substr(dot));
            if (original.empty()) {
                history::SourceOnDisk(clip.source, clip.path, FileBytes(clip.path));
                error = "could not name PB recording; the temporary recording was retained at " + Utf8(clip.path);
            } else {
                showSaved(Utf8(original));
                if (options.mp4) FixMp4Headers(original, options, false);
                history::SourceOnDisk(clip.source, original, FileBytes(original));
                hostlog::Write("info", "recorder", "Recording saved: " + Utf8(original) + " (" + SizeText(FileBytes(original)) + ")");
                preview.Make();
                // A recording already an MP4 that is within the cap needs no second file.
                options.deleteOriginal = options.deleteOriginal && history::MayDelete(clip.source);
                if (options.reencode && (!options.mp4 || !FitsAsIs(FileBytes(original), options.maxBytes))) {
                    job = history::AddJob(clip.source, options);
                    history::CancelSlower(clip.source);
                } else
                    hostlog::Write("info", "re-encoder", options.reencode ? "No re-encode: the recording is already an MP4 within the maximum file size"
                                                                          : "No re-encode: re-encoding after a run is off");
            }
        }
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "PB save ran out of memory";
    }
    history::Source source;
    if (!job && history::Find(clip.source, source) && source.state == history::SourceState::Saving)
        history::SourceLost(clip.source, error.empty() ? "The recording was not saved" : error);
    if (!error.empty()) hostlog::Write("error", "recorder", error);
    if (job) {
        const JobResult result = RunJobHere(job, background);
        if (!result.error.empty()) hostlog::Write("error", "re-encoder", "Re-encode failed: " + result.error);
        if (!result.error.empty()) error += (error.empty() ? "PB re-encode: " : "; PB re-encode: ") + result.error;
        history::Job ended;                     // (its files may have been moved since: history::MoveFiles)
        const std::string reencoded = history::FindJob(job, ended) && !ended.outputs.empty() ? Utf8(ended.outputs.front()) : std::string();
        // With no source file left there is only the re-encode to show, or, for a source that had a file, nothing.
        if (history::Find(clip.source, source)) {
            if (source.state == history::SourceState::Disk) showSaved(Utf8(source.path));
            else if (options.reencodeMemory) { if (!reencoded.empty()) showSaved(reencoded); }
            else showSaved("");
        }
        if (!reencoded.empty()) {
            std::lock_guard lock(state->paths->mutex);
            state->paths->reencoded = reencoded;
        }
    }
    if (!error.empty()) {
        std::lock_guard lock(state->mutex);
        state->error = state->loggedError = error;
    }
    --state->saves;
}

}
