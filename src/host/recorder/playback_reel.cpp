#include "playback_reel.hpp"

#include "../log.hpp"
#include "capture_check.hpp"
#include "capture_format_utils.hpp"
#include "pyrowave_mkv_reader.hpp"
#include "video_encoder.hpp"

#include <audioclient.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <system_error>
#include <thread>

extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);

namespace playback {
using Microsoft::WRL::ComPtr;
using recording::Check;
using recording::Failure;
using recording::Require;

int64_t Clock() {
    static const int64_t rate = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart / rate * 10000000 + t.QuadPart % rate * 10000000 / rate;
}

namespace {

// Reads an open file from a place of its own, so several of them share one handle.
class FileView final : public IStream {
    std::atomic<ULONG> references_{1};
    std::shared_ptr<void> file_;
    uint64_t at_ = 0, size_ = 0;
public:
    FileView(std::shared_ptr<void> file, uint64_t at) : file_(std::move(file)), at_(at) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(file_.get(), &size)) size_ = static_cast<uint64_t>(size.QuadPart);
    }
    ~FileView() = default;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --references_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ISequentialStream) && iid != __uuidof(IStream)) return E_NOINTERFACE;
        *out = static_cast<IStream*>(this);
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Read(void* to, ULONG count, ULONG* read) override {
        ULONG done = 0;
        while (done < count && at_ < size_) {
            OVERLAPPED place{};
            place.Offset = static_cast<DWORD>(at_);
            place.OffsetHigh = static_cast<DWORD>(at_ >> 32);
            DWORD got = 0;
            if (!ReadFile(file_.get(), static_cast<BYTE*>(to) + done, count - done, &got, &place)) {
                if (GetLastError() == ERROR_HANDLE_EOF) break;
                return HRESULT_FROM_WIN32(GetLastError());
            }
            if (!got) break;
            done += got;
            at_ += got;
        }
        if (read) *read = done;
        return done == count ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* now) override {
        const int64_t from = origin == STREAM_SEEK_SET ? 0 : static_cast<int64_t>(origin == STREAM_SEEK_CUR ? at_ : size_);
        if (origin > STREAM_SEEK_END || from + move.QuadPart < 0) return STG_E_INVALIDFUNCTION;
        at_ = static_cast<uint64_t>(from + move.QuadPart);
        if (now) now->QuadPart = at_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* out, DWORD) override {
        if (!out) return STG_E_INVALIDPOINTER;
        *out = {};
        out->type = STGTY_STREAM;
        out->cbSize.QuadPart = size_;
        out->grfMode = STGM_READ;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream** out) override {
        if (!out) return STG_E_INVALIDPOINTER;
        *out = new (std::nothrow) FileView(file_, at_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
};

// One file's stream of one kind, through Media Foundation. `manager` null: the sound.
ComPtr<IMFSourceReader> OpenReader(const Piece& piece, IMFDXGIDeviceManager* manager, bool video, DWORD& index, int64_t& length) {
    const ComPtr<IStream> data = OpenStream(piece);
    ComPtr<IMFByteStream> bytes;
    Check(MFCreateMFByteStreamOnStream(data.Get(), &bytes), "open the video");
    ComPtr<IMFAttributes> named, attributes;
    Check(bytes.As(&named), "identify the video");
    Check(named->SetString(MF_BYTESTREAM_ORIGIN_NAME, piece.name.c_str()), "identify the video");
    Check(MFCreateAttributes(&attributes, 2), "prepare reading the video");
    if (manager) {
        attributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager);
        attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    }
    ComPtr<IMFSourceReader> reader;
    Check(MFCreateSourceReaderFromByteStream(bytes.Get(), attributes.Get(), &reader), "read the video");
    index = MAXDWORD;
    for (DWORD i = 0; index == MAXDWORD; ++i) {
        ComPtr<IMFMediaType> type;
        const HRESULT hr = reader->GetNativeMediaType(i, 0, &type);
        if (hr == MF_E_INVALIDSTREAMNUMBER) break;
        Check(hr, "inspect the video's streams");
        GUID major{};
        Check(type->GetMajorType(&major), "inspect the video's streams");
        if (major == (video ? MFMediaType_Video : MFMediaType_Audio)) index = i;
    }
    Check(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE), "select the video's streams");
    if (index != MAXDWORD) Check(reader->SetStreamSelection(index, TRUE), "select the video's streams");
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &value)) && value.vt == VT_UI8)
        length = static_cast<int64_t>(value.uhVal.QuadPart);
    PropVariantClear(&value);
    return reader;
}
HRESULT GoTo(IMFSourceReader* reader, int64_t at) {
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_I8;
    value.hVal.QuadPart = at;
    return reader->SetCurrentPosition(GUID_NULL, value);
}

constexpr size_t kAhead = 6;            // pictures decoded before their time

// One file's pictures. `Next` gives them in order; those that end before `wanted` may be left out.
struct Decoder {
    std::function<bool()> dropped;      // the place asked for no longer counts: Next may give up on its way there
    unsigned width = 0, height = 0;
    double fps = 0;
    int64_t length = 0;
    virtual ~Decoder() = default;
    // `rough`: whatever picture is quickly there, near the place.
    virtual void Seek(int64_t at, bool rough) = 0;
    virtual bool Next(int64_t wanted, Picture& out) = 0;
};

// Textures the processor fills, used in turn once nobody holds them.
class Uploads {
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> staging_;
    std::vector<ComPtr<ID3D11Texture2D>> all_;
    static bool Fits(ID3D11Texture2D* texture, unsigned width, unsigned height, DXGI_FORMAT format) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        return desc.Width == width && desc.Height == height && desc.Format == format;
    }
    ComPtr<ID3D11Texture2D> Make(D3D11_TEXTURE2D_DESC desc, D3D11_USAGE usage, UINT bind, UINT access) {
        ComPtr<ID3D11Texture2D> texture;
        desc.Usage = usage, desc.BindFlags = bind, desc.CPUAccessFlags = access;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture))) texture.Reset();
        return texture;
    }
    // One that nobody holds.
    ComPtr<ID3D11Texture2D> Free(const D3D11_TEXTURE2D_DESC& desc) {
        std::erase_if(all_, [&](const auto& one) { return !Fits(one.Get(), desc.Width, desc.Height, desc.Format); });
        ComPtr<ID3D11Texture2D> texture;
        for (const auto& one : all_) {
            one->AddRef();
            if (one->Release() == 1) {
                texture = one;
                break;
            }
        }
        if (!texture) {
            // (what the video processor takes; a driver without a decoder for the format wants the other)
            texture = Make(desc, D3D11_USAGE_DEFAULT, D3D11_BIND_DECODER, 0);
            if (!texture) texture = Make(desc, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0);
            Require(texture != nullptr, "make room for a picture of the video");
            all_.push_back(texture);
        }
        return texture;
    }
public:
    explicit Uploads(ComPtr<ID3D11Device> device) : device_(std::move(device)) { device_->GetImmediateContext(&context_); }
    // One picture of a decoder's.
    ComPtr<ID3D11Texture2D> Copy(ID3D11Texture2D* from, UINT slice) {
        D3D11_TEXTURE2D_DESC desc{};
        from->GetDesc(&desc);
        desc.MipLevels = desc.ArraySize = 1;
        desc.MiscFlags = 0;
        const ComPtr<ID3D11Texture2D> texture = Free(desc);
        context_->CopySubresourceRegion(texture.Get(), 0, 0, 0, 0, from, slice, nullptr);
        return texture;
    }
    // `rows` above the colours: where these begin in `data`.
    ComPtr<ID3D11Texture2D> Fill(const BYTE* data, unsigned pitch, unsigned rows, unsigned width, unsigned height, bool ten) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width, desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = ten ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        const ComPtr<ID3D11Texture2D> texture = Free(desc);
        if (!staging_ || !Fits(staging_.Get(), width, height, desc.Format)) staging_ = Make(desc, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE);
        Require(staging_ != nullptr, "make room for a picture of the video");
        D3D11_MAPPED_SUBRESOURCE to{};
        Check(context_->Map(staging_.Get(), 0, D3D11_MAP_WRITE, 0, &to), "copy a picture of the video");
        const size_t line = static_cast<size_t>(width) * (ten ? 2 : 1);
        auto* out = static_cast<BYTE*>(to.pData);
        for (unsigned y = 0; y < height; ++y) std::memcpy(out + static_cast<size_t>(y) * to.RowPitch, data + static_cast<size_t>(y) * pitch, line);
        for (unsigned y = 0; y < height / 2; ++y)
            std::memcpy(out + static_cast<size_t>(height + y) * to.RowPitch, data + static_cast<size_t>(rows + y) * pitch, line);
        context_->Unmap(staging_.Get(), 0);
        context_->CopyResource(texture.Get(), staging_.Get());
        return texture;
    }
};

class MfDecoder final : public Decoder {
    ComPtr<IMFSourceReader> reader_;
    DWORD stream_ = MAXDWORD;
    Uploads uploads_;
    unsigned codedWidth_ = 0, codedHeight_ = 0;
    bool ten_ = false, fullRange_ = false;
    int64_t from_ = 0, back_ = 0;       // the place asked for; how far before it the reader was sent instead
    bool landing_ = false;              // nothing read since
    bool rough_ = false;
    const Piece piece_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    // Windows' AV1 decoder breaks down (0xc00d7170) when it goes on after a second in which more than one of its pictures was held,
    // as they are during a countdown or a pause: its pictures are copied and given back at once.
    bool copies_ = false;
    int failures_ = 0, good_ = 0;       // since the last long stretch without one; pictures since the last one

    // A decoder that breaks down is started again, and the second time without the graphics card.
    void Recover(const Failure& failure) {
        if (good_ > 600) failures_ = 0;
        good_ = 0;
        for (Failure last = failure;;) {
            if (++failures_ > 2) throw last;
            if (failures_ == 2) manager_.Reset();
            hostlog::Write("warn", "playback", "The video's decoder is started again" + std::string(manager_ ? "" : ", without the graphics card") + ": " + last.message);
            try {
                Open();
                return;
            } catch (const Failure& again) {
                last = again;
            }
        }
    }

    void ReadType() {
        ComPtr<IMFMediaType> type;
        Check(reader_->GetCurrentMediaType(stream_, &type), "read the video's format");
        GUID format{};
        type->GetGUID(MF_MT_SUBTYPE, &format);
        ten_ = format == MFVideoFormat_P010;
        UINT32 w = 0, h = 0;
        Check(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h), "read the video's size");
        codedWidth_ = width = w;
        codedHeight_ = height = h;
        MFVideoArea area{};
        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) && area.Area.cx > 0 &&
            area.Area.cy > 0 && static_cast<UINT32>(area.Area.cx) <= w && static_cast<UINT32>(area.Area.cy) <= h) {
            width = static_cast<unsigned>(area.Area.cx);
            height = static_cast<unsigned>(area.Area.cy);
        }
    }
    void Software(IMFMediaBuffer* buffer, Picture& out) {
        ComPtr<IMF2DBuffer> flat;
        BYTE* base = nullptr;
        LONG pitch = 0;
        DWORD size = 0;
        if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(&flat))) && SUCCEEDED(flat->Lock2D(&base, &pitch))) {
            if (FAILED(flat->GetContiguousLength(&size)) || !size) buffer->GetCurrentLength(&size);
        } else {
            flat.Reset();
            Check(buffer->Lock(&base, nullptr, &size), "read a picture of the video");
            pitch = static_cast<LONG>(codedWidth_ * (ten_ ? 2 : 1));
        }
        struct Unlock {
            IMFMediaBuffer* buffer;
            IMF2DBuffer* flat;
            ~Unlock() { if (flat) flat->Unlock2D(); else buffer->Unlock(); }
        } const unlock{buffer, flat.Get()};
        Require(pitch > 0, "a picture of the video has an unexpected layout");
        const unsigned rows = std::max(codedHeight_, static_cast<unsigned>(size * uint64_t{2} / 3 / static_cast<unsigned>(pitch)));
        const unsigned w = std::min(codedWidth_, (width + 1) & ~1u), h = std::min(codedHeight_, (height + 1) & ~1u);
        out.texture = uploads_.Fill(base, static_cast<unsigned>(pitch), rows, w, h, ten_);
        out.slice = 0;
    }

public:
    MfDecoder(const Piece& piece, ComPtr<ID3D11Device> device, IMFDXGIDeviceManager* manager)
        : uploads_(std::move(device)), piece_(piece), manager_(manager) {
        Open();
    }
    void Open() {
        reader_.Reset();
        reader_ = OpenReader(piece_, manager_.Get(), true, stream_, length);
        Require(stream_ != MAXDWORD, "the file has no video");
        ComPtr<IMFMediaType> native;
        Check(reader_->GetNativeMediaType(stream_, 0, &native), "inspect the video");
        UINT32 range = 0, over = 0, under = 0;
        // What the file says, else what the recorder writes: full range in everything but H.264.
        fullRange_ = SUCCEEDED(native->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) && range != MFNominalRange_Unknown
                         ? range == MFNominalRange_0_255 : !piece_.h264;
        if (SUCCEEDED(MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &over, &under)) && under) fps = static_cast<double>(over) / under;
        GUID codec{};
        native->GetGUID(MF_MT_SUBTYPE, &codec);
        copies_ = codec == MFVideoFormat_AV1;
        HRESULT hr = E_FAIL;
        for (const GUID* format : {piece_.h264 ? &MFVideoFormat_NV12 : &MFVideoFormat_P010, &MFVideoFormat_NV12}) {
            ComPtr<IMFMediaType> type;
            Check(MFCreateMediaType(&type), "choose the video's format");
            Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "choose the video's format");
            Check(type->SetGUID(MF_MT_SUBTYPE, *format), "choose the video's format");
            hr = reader_->SetCurrentMediaType(stream_, nullptr, type.Get());
            if (SUCCEEDED(hr)) break;
        }
        if (hr == MF_E_TOPO_CODEC_NOT_FOUND || hr == MF_E_INVALIDMEDIATYPE)
            throw Failure{"Windows has no decoder for this video (AV1 and HEVC have one in the Microsoft Store)"};
        Check(hr, "decode the video");
        ReadType();
        // More pictures are held here, waiting for their time, than a decoder expects.
        ComPtr<IMFSourceReaderEx> more;
        ComPtr<IMFTransform> transform;
        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(reader_.As(&more)) && SUCCEEDED(more->GetTransformForStream(stream_, 0, nullptr, &transform)) &&
            SUCCEEDED(transform->GetAttributes(&attributes)))
            attributes->SetUINT32(MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 12);
    }
    void Seek(int64_t at, bool rough) override {
        // A file that can't be jumped in is read from its beginning: slower, the same picture.
        if (FAILED(GoTo(reader_.Get(), at))) Open();
        from_ = at;
        landing_ = true;
        rough_ = rough;
        back_ = 0;
    }
    bool Next(int64_t wanted, Picture& out) override {
        for (;;) {
            try {
                const bool have = Read(wanted, out);
                if (have) ++good_, from_ = std::max(from_, out.at + 1);
                return have;
            } catch (const Failure& failure) {
                Recover(failure);
                Seek(from_, rough_);
            }
        }
    }

private:
    bool Read(int64_t wanted, Picture& out) {
        for (;;) {
            if (dropped && dropped()) return false;
            DWORD flags = 0;
            LONGLONG at = 0;
            ComPtr<IMFSample> sample;
            Check(reader_->ReadSample(stream_, 0, nullptr, &flags, &at, &sample), "read the video");
            Require(!(flags & MF_SOURCE_READERF_ERROR), "the video could not be read");
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) ReadType();
            if (!sample) {
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
                continue;
            }
            LONGLONG lasts = 0;
            if (FAILED(sample->GetSampleDuration(&lasts)) || lasts <= 0) lasts = fps > 0 ? static_cast<LONGLONG>(10000000 / fps) : 0;
            // A reader lands on the keyframe nearest to the place asked for. One after it is of no use: again from further back.
            // (Keyframes are 2 or 5 s apart in what the recorder makes: the first step is enough for the one, the second for both.)
            if (!rough_ && landing_ && at > from_ && from_ > 0 && back_ < from_) {
                back_ = !back_ ? 11000000 : back_ < 26000000 ? 26000000 : back_ * 2;
                if (SUCCEEDED(GoTo(reader_.Get(), std::max<int64_t>(0, from_ - back_)))) continue;
            }
            landing_ = false;
            // From there on to the place itself. (The last picture stays, whatever is asked for.)
            if (!rough_ && at + lasts <= std::max(from_, wanted) && at + 2 * lasts < length) continue;
            ComPtr<IMFMediaBuffer> buffer;
            Check(sample->GetBufferByIndex(0, &buffer), "read a picture of the video");
            out = {};
            out.at = at;
            out.width = width, out.height = height;
            out.fullRange = fullRange_;
            ComPtr<IMFDXGIBuffer> onCard;
            UINT slice = 0;
            if (SUCCEEDED(buffer.As(&onCard)) && SUCCEEDED(onCard->GetResource(IID_PPV_ARGS(&out.texture))) && SUCCEEDED(onCard->GetSubresourceIndex(&slice))) {
                if (copies_) {
                    out.texture = uploads_.Copy(out.texture.Get(), slice);
                } else {
                    out.slice = slice;
                    out.held = sample;
                }
            } else {
                Software(buffer.Get(), out);
            }
            return true;
        }
    }
};

// PyroWave and raw frames. Each stands on its own.
class CaptureDecoder final : public Decoder {
    const Piece piece_;
    Uploads uploads_;
    std::unique_ptr<recording::PyrowaveMkvReader> reader_;
    std::unique_ptr<recording::PyrowaveDecoder> decoder_;
    int64_t last_ = -1;
    void Open() {
        reader_ = std::make_unique<recording::PyrowaveMkvReader>(OpenStream(piece_).Get(), piece_.raw);
        last_ = -1;
    }
public:
    CaptureDecoder(const Piece& piece, ComPtr<ID3D11Device> device) : piece_(piece), uploads_(std::move(device)) {
        Open();
        width = reader_->width, height = reader_->height;
        fps = reader_->fps;
        length = reader_->duration;
        if (piece_.pyrowave) decoder_ = std::make_unique<recording::PyrowaveDecoder>(width, height);
    }
    void Seek(int64_t at, bool) override {
        if (Frame(at) <= last_) Open();
        reader_->SkipTo(Frame(at));
    }
    bool Next(int64_t wanted, Picture& out) override {
        if (wanted > last_) reader_->SkipTo(std::max<int64_t>(last_ + 1, Frame(wanted)));
        recording::PyrowaveFrame frame;
        do {
            if (!reader_->Next(frame)) return false;
        } while (frame.packets.empty());
        last_ = frame.at;
        const recording::Bytes pixels = decoder_ ? decoder_->Decode(frame.packets) : std::move(frame.packets.front());
        out = {};
        out.at = frame.at;
        out.width = width, out.height = height;
        out.fullRange = piece_.pyrowave;
        out.texture = uploads_.Fill(pixels.data(), width, height, width, height, false);
        return true;
    }
private:
    // The time of the frame that is on screen at `at`, or a little before it.
    int64_t Frame(int64_t at) const {
        const int64_t one = static_cast<int64_t>(10000000 / fps);
        return std::max<int64_t>(0, std::min(at, length - one) - one + 100);
    }
};

}

Piece OpenFile(const std::wstring& path) {
    // (FILE_SHARE_DELETE: a re-encode or the player may still delete, move or rename it)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) Check(HRESULT_FROM_WIN32(GetLastError()), "open the video's file");
    Piece piece;
    piece.name = path;
    piece.file = std::shared_ptr<void>(file, CloseHandle);
    return piece;
}

ComPtr<IStream> OpenStream(const Piece& piece) {
    ComPtr<IStream> stream;
    if (piece.memory) {
        Check(piece.memory->Clone(&stream), "read the recording in memory");
        Check(stream->Seek({}, STREAM_SEEK_SET, nullptr), "read the recording in memory");
    } else {
        Require(piece.file != nullptr, "the video's file is not open");
        stream.Attach(new FileView(piece.file, 0));
    }
    return stream;
}

// --- the video ------------------------------------------------------------------------------------------------------------
struct Video::State {
    std::vector<Piece> pieces;
    ComPtr<ID3D11Device> device;
    ComPtr<IMFDXGIDeviceManager> manager;
    std::shared_ptr<Bell> bell;

    mutable std::mutex mutex;
    std::condition_variable wake;
    Facts facts;
    std::deque<Picture> ahead;
    std::optional<int64_t> seek;
    bool rough = false;
    int64_t hurry = -1, sought = 0, taken = -1;
    std::atomic<uint64_t> version{0};   // of the last Seek
    bool ended = false, stop = false;
};
namespace {
void DecodeVideo(const std::shared_ptr<Video::State>& s) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const auto failed = [&](const std::string& why) {
        std::lock_guard lock(s->mutex);
        s->facts.error = why;
        s->bell->Ring();
    };
    try {
        const recording::Runtime runtime;
        std::vector<std::unique_ptr<Decoder>> files;
        std::vector<int64_t> starts;
        int64_t whole = 0;
        for (const Piece& piece : s->pieces) {
            if (piece.pyrowave || piece.raw) files.push_back(std::make_unique<CaptureDecoder>(piece, s->device));
            else files.push_back(std::make_unique<MfDecoder>(piece, s->device, s->manager.Get()));
            Require(files.back()->length > 0, "the video's length is not known");
            starts.push_back(whole);
            whole += files.back()->length;
        }
        Require(!files.empty(), "there is no video");
        {
            std::lock_guard lock(s->mutex);
            s->facts = {true, "", files.front()->width, files.front()->height, files.front()->fps, whole};
            s->bell->Ring();
        }
        size_t file = 0;
        uint64_t version = 0;
        bool rough = false;
        for (const auto& one : files) one->dropped = [&] { return s->version != version; };
        for (;;) {
            std::optional<int64_t> seek;
            int64_t wanted = -1;
            {
                std::unique_lock lock(s->mutex);
                s->wake.wait(lock, [&] { return s->stop || s->seek || (!s->ended && s->ahead.size() < kAhead); });
                if (s->stop) return;
                seek = std::exchange(s->seek, std::nullopt);
                version = s->version;
                if (seek) rough = s->rough;
                wanted = s->hurry;
            }
            if (seek) {
                const int64_t at = std::clamp<int64_t>(*seek, 0, whole - 1);
                file = 0;
                while (file + 1 < files.size() && at >= starts[file + 1]) ++file;
                files[file]->Seek(at - starts[file], rough);
                wanted = -1;
            }
            Picture next;
            bool have = files[file]->Next(wanted < 0 ? -1 : wanted - starts[file], next);
            while (!have && s->version == version && file + 1 < files.size()) {
                files[++file]->Seek(0, false);
                have = files[file]->Next(-1, next);
            }
            if (have) next.at += starts[file];
            {
                std::lock_guard lock(s->mutex);
                if (s->version != version) continue;        // (already wanted somewhere else)
                if (have) s->ahead.push_back(std::move(next));
                if (!have || rough) s->ended = true;    // (what follows a rough one is of no use)
            }
            s->bell->Ring();
        }
    } catch (const Failure& failure) {
        failed(failure.message);
    } catch (const std::bad_alloc&) {
        failed("out of memory");
    }
}
}

Video::Video(std::vector<Piece> pieces, ComPtr<ID3D11Device> device, ComPtr<IMFDXGIDeviceManager> manager, std::shared_ptr<Bell> bell)
    : state_(std::make_shared<State>()) {
    state_->pieces = std::move(pieces);
    state_->device = std::move(device);
    state_->manager = std::move(manager);
    state_->bell = std::move(bell);
    try {
        std::thread(DecodeVideo, state_).detach();
    } catch (const std::system_error&) {
        state_->facts.error = "no thread for the video";
    }
}
Video::~Video() {
    std::lock_guard lock(state_->mutex);
    state_->stop = true;
    state_->ahead.clear();
    state_->wake.notify_all();
}
Video::Facts Video::Now() const {
    std::lock_guard lock(state_->mutex);
    return state_->facts;
}
void Video::Seek(int64_t at, bool rough) {
    std::lock_guard lock(state_->mutex);
    state_->rough = rough;
    state_->seek = state_->sought = std::max<int64_t>(0, at);
    state_->hurry = state_->taken = -1;
    state_->ended = false;
    state_->ahead.clear();
    ++state_->version;
    state_->wake.notify_all();
}
bool Video::Take(int64_t at, Picture& out, int64_t* passed) {
    std::lock_guard lock(state_->mutex);
    bool any = false;
    // The first one after a seek is the picture that was asked for, whenever it says it is due.
    while (!state_->ahead.empty() && (state_->ahead.front().at <= at || state_->taken < 0)) {
        out = std::move(state_->ahead.front());
        state_->ahead.pop_front();
        if (passed && state_->facts.fps > 0)
            *passed += state_->taken < 0 ? 1 : std::max<int64_t>(1, std::llround(static_cast<double>(out.at - state_->taken) * state_->facts.fps / 1e7));
        state_->taken = std::max<int64_t>(0, out.at);
        any = true;
    }
    if (any) state_->wake.notify_all();
    return any;
}
int64_t Video::NextAt() const {
    std::lock_guard lock(state_->mutex);
    return state_->ahead.empty() ? -1 : state_->taken < 0 ? 0 : state_->ahead.front().at;
}
bool Video::Ready() const {
    std::lock_guard lock(state_->mutex);
    return state_->taken >= 0 || !state_->ahead.empty();
}
void Video::Hurry(int64_t at) {
    std::lock_guard lock(state_->mutex);
    state_->hurry = at;
}

// --- the sound ------------------------------------------------------------------------------------------------------------
struct Sound::State {
    std::vector<Piece> pieces;
    std::mutex mutex;
    std::condition_variable wake;
    bool playing = false, stop = false;
    bool unrecorded = false;            // only if Windows keeps it out of recordings
    int64_t at = 0, now = 0;            // the sound of `at` is heard at `now`
    uint64_t version = 0;
};
namespace {
constexpr DWORD kPreventCapture = 0x01000000;       // AUDCLNT_STREAMFLAGS_PREVENT_LOOPBACK_CAPTURE (not in this compiler's headers)
constexpr unsigned kRate = 48000;
constexpr int64_t kAstray = 400000;                 // this far off the clock it starts anew (40 ms)

// The files' sound as one 48 kHz stereo stream.
class SoundReader {
    struct File {
        ComPtr<IMFSourceReader> reader;
        DWORD stream = MAXDWORD;
        int64_t start = 0, length = 0;
    };
    std::vector<File> files_;
    size_t file_ = 0;
    std::vector<int16_t> left_;         // read and not given yet, both channels
    int64_t next_ = 0;                  // the frame of the whole that comes next, in samples
    static int64_t Samples(int64_t at) { return at * kRate / 10000000; }
public:
    explicit SoundReader(const std::vector<Piece>& pieces) {
        int64_t whole = 0;
        for (const Piece& piece : pieces) {
            File file;
            file.reader = OpenReader(piece, nullptr, false, file.stream, file.length);
            file.start = whole;
            whole += file.length;
            if (file.stream != MAXDWORD) {
                ComPtr<IMFMediaType> pcm;
                Check(MFCreateMediaType(&pcm), "choose the sound's format");
                Check(pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "choose the sound's format");
                Check(pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM), "choose the sound's format");
                Check(pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "choose the sound's format");
                Check(pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate), "choose the sound's format");
                Check(pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "choose the sound's format");
                Check(file.reader->SetCurrentMediaType(file.stream, nullptr, pcm.Get()), "decode the sound");
            }
            files_.push_back(std::move(file));
        }
    }
    void Seek(int64_t at) {
        at = std::max<int64_t>(0, at);
        file_ = 0;
        while (file_ + 1 < files_.size() && at >= files_[file_ + 1].start) ++file_;
        left_.clear();
        next_ = Samples(at);
        // (a compressed sound leans on what came before it: a little early)
        if (files_[file_].stream != MAXDWORD) GoTo(files_[file_].reader.Get(), std::max<int64_t>(0, at - files_[file_].start - 1000000));
    }
    // `count` frames to `out`; what the files don't have is silence. False once there is nothing more.
    bool Read(int16_t* out, size_t count) {
        while (left_.size() < count * 2 && file_ < files_.size()) {
            File& file = files_[file_];
            DWORD flags = 0;
            LONGLONG at = 0;
            ComPtr<IMFSample> sample;
            if (file.stream == MAXDWORD) flags = MF_SOURCE_READERF_ENDOFSTREAM;
            else Check(file.reader->ReadSample(file.stream, 0, nullptr, &flags, &at, &sample), "read the sound");
            Require(!(flags & MF_SOURCE_READERF_ERROR), "the sound could not be read");
            if (sample) {
                ComPtr<IMFMediaBuffer> buffer;
                BYTE* bytes = nullptr;
                DWORD size = 0;
                Check(sample->ConvertToContiguousBuffer(&buffer), "read the sound");
                Check(buffer->Lock(&bytes, nullptr, &size), "read the sound");
                const auto* pcm = reinterpret_cast<const int16_t*>(bytes);
                const int64_t frames = size / 4, from = Samples(file.start + at), due = next_ + static_cast<int64_t>(left_.size() / 2);
                const int64_t gap = std::min<int64_t>(std::max<int64_t>(0, from - due), kRate);
                if (gap > kRate / 1000) left_.insert(left_.end(), static_cast<size_t>(gap) * 2, 0);
                const int64_t skip = std::clamp<int64_t>(due - from > kRate / 1000 ? due - from : 0, 0, frames);
                left_.insert(left_.end(), pcm + skip * 2, pcm + frames * 2);
                buffer->Unlock();
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                if (++file_ < files_.size() && files_[file_].stream != MAXDWORD) GoTo(files_[file_].reader.Get(), 0);
        }
        const size_t have = std::min(count, left_.size() / 2);
        std::copy_n(left_.begin(), have * 2, out);
        std::fill(out + have * 2, out + count * 2, int16_t{0});
        left_.erase(left_.begin(), left_.begin() + static_cast<std::ptrdiff_t>(have * 2));
        next_ += static_cast<int64_t>(have);
        return have > 0;
    }
};

struct Output {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioClock> clock;
    UINT32 size = 0;
    int64_t latency = 0;
    bool keptOut = false;
    Output() {
        ComPtr<IMMDeviceEnumerator> devices;
        ComPtr<IMMDevice> device;
        Check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)), "find the sound device");
        Check(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device), "find the sound device");
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, kRate, kRate * 4, 4, 16, 0};
        GUID session{};
        Check(CoCreateGuid(&session), "start the sound");       // (its own: not the game's volume)
        HRESULT hr = E_FAIL;
        for (const DWORD out : {kPreventCapture, DWORD{0}}) {   // Windows before 10 1803 doesn't know the first
            client.Reset();
            Check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())), "start the sound");
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | out,
                                    1000000, 0, &format, &session);
            keptOut = SUCCEEDED(hr) && out;
            if (SUCCEEDED(hr)) break;
        }
        Check(hr, "start the sound");
        Check(client->GetBufferSize(&size), "start the sound");
        Check(client->GetService(IID_PPV_ARGS(&render)), "start the sound");
        Check(client->GetService(IID_PPV_ARGS(&clock)), "start the sound");
        REFERENCE_TIME delay = 0;
        if (SUCCEEDED(client->GetStreamLatency(&delay))) latency = delay;
    }
    // How much of what was written has been heard, in 100 ns units, and when that was.
    bool Heard(int64_t& at, int64_t& when) const {
        UINT64 rate = 0, position = 0, time = 0;
        if (FAILED(clock->GetFrequency(&rate)) || !rate || FAILED(clock->GetPosition(&position, &time)) || !position) return false;
        at = static_cast<int64_t>(static_cast<double>(position) / static_cast<double>(rate) * 1e7);
        when = static_cast<int64_t>(time);
        return true;
    }
};

void PlaySound(const std::shared_ptr<Sound::State>& s) {
    try {
        const recording::Runtime runtime;
        std::unique_ptr<SoundReader> reader;
        std::unique_ptr<Output> output;
        uint64_t version = 0;
        int64_t first = 0;              // the place in the video of the first sound written since the last start
        bool started = false;
        int misses = 0;
        const auto halt = [&] {
            if (output && started) output->client->Stop(), output->client->Reset();
            started = false;
        };
        for (;;) {
            int64_t at = 0, now = 0;
            bool unrecorded = false;
            {
                std::unique_lock lock(s->mutex);
                if (!s->playing) {
                    lock.unlock();
                    halt();
                    lock.lock();
                    s->wake.wait(lock, [&] { return s->stop || s->playing; });
                } else {
                    s->wake.wait_for(lock, std::chrono::milliseconds(15), [&] { return s->stop || !s->playing || s->version != version; });
                }
                if (s->stop) break;
                if (!s->playing) continue;
                if (s->version != version) misses = 0;
                version = s->version;
                at = s->at, now = s->now;
                unrecorded = s->unrecorded;
            }
            if (!reader) reader = std::make_unique<SoundReader>(s->pieces);
            if (!output) output = std::make_unique<Output>();
            if (unrecorded && !output->keptOut) {
                halt();
                continue;
            }
            int64_t heard = 0, when = 0;
            if (started && output->Heard(heard, when)) {
                const int64_t off = first + heard - (at + when - now);
                misses = std::abs(off) > kAstray ? misses + 1 : 0;
                if (misses > 3) halt(), misses = 0;
            }
            if (!started) {
                // What is written now is heard once the device's own buffer is through; reading takes a moment too.
                constexpr int64_t kLead = 500000;
                const int64_t begin = Clock() + kLead;
                first = at + begin - now + output->latency;
                if (first < 0) continue;
                reader->Seek(first);
                BYTE* data = nullptr;
                Check(output->render->GetBuffer(output->size, &data), "play the sound");
                reader->Read(reinterpret_cast<int16_t*>(data), output->size);
                Check(output->render->ReleaseBuffer(output->size, 0), "play the sound");
                for (int64_t wait = begin - Clock(); wait > 10000; wait = begin - Clock()) Sleep(static_cast<DWORD>(wait / 10000));
                Check(output->client->Start(), "play the sound");
                started = true;
                continue;
            }
            UINT32 waiting = 0;
            HRESULT hr = output->client->GetCurrentPadding(&waiting);
            BYTE* data = nullptr;
            const UINT32 room = output->size - std::min(waiting, output->size);
            if (SUCCEEDED(hr) && room) hr = output->render->GetBuffer(room, &data);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {       // another output device was chosen: that one from now on
                output.reset();
                started = false;
                continue;
            }
            Check(hr, "play the sound");
            if (!room) continue;
            reader->Read(reinterpret_cast<int16_t*>(data), room);
            Check(output->render->ReleaseBuffer(room, 0), "play the sound");
        }
        halt();
    } catch (const Failure& failure) {
        hostlog::Write("warn", "playback", "No sound: " + failure.message);
    } catch (const std::bad_alloc&) {
        hostlog::Write("warn", "playback", "No sound: out of memory");
    }
}
}

Sound::Sound(std::vector<Piece> pieces) : state_(std::make_shared<State>()) {
    state_->pieces = std::move(pieces);
    try {
        std::thread(PlaySound, state_).detach();
    } catch (const std::system_error&) {
    }
}
Sound::~Sound() {
    std::lock_guard lock(state_->mutex);
    state_->stop = true;
    state_->wake.notify_all();
}
void Sound::Play(int64_t at, int64_t now, bool unrecorded) {
    std::lock_guard lock(state_->mutex);
    state_->playing = true;
    state_->unrecorded = unrecorded;
    state_->at = at, state_->now = now;
    ++state_->version;
    state_->wake.notify_all();
}
void Sound::Stop() {
    std::lock_guard lock(state_->mutex);
    if (!state_->playing) return;
    state_->playing = false;
    state_->wake.notify_all();
}

}
