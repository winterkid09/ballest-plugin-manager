#include "native_capture.hpp"
#include "mkv.hpp"
#include "buffered_stream.hpp"
#include "log.hpp"
#include "svt_av1.hpp"

#include <audioclient.h>
#include <codecapi.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <roapi.h>
#include <winstring.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <system_error>
#include <vector>

extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);

namespace recording {
namespace {
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<uint8_t>;
struct Failure { std::string message; };
void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char code[24];
        std::snprintf(code, sizeof code, " (0x%08lx)", static_cast<unsigned long>(result));
        throw Failure{std::string(operation) + code};
    }
}
void Require(bool ok, const char* operation) { if (!ok) throw Failure{operation}; }

// The small WinRT ABI surface we use; llvm-mingw does not ship the capture projection headers.
struct Size { int32_t width, height; };
struct CaptureItem : IInspectable {
    static constexpr GUID iid{0x79c3f95b, 0x31f7, 0x4ec2, {0xa4, 0x64, 0x63, 0x2e, 0xf5, 0xd3, 0x07, 0x60}};
    virtual HRESULT STDMETHODCALLTYPE DisplayName(HSTRING*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSize(Size*) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddClosed(IUnknown*, int64_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveClosed(int64_t) = 0;
};
struct ItemInterop : IUnknown {
    static constexpr GUID iid{0x3628e81b, 0x3cac, 0x4c60, {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}};
    virtual HRESULT STDMETHODCALLTYPE ForWindow(HWND, REFIID, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ForMonitor(HMONITOR, REFIID, void**) = 0;
};
struct CaptureFrame : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Surface(IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Time(int64_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE ContentSize(Size*) = 0;
};
struct CaptureSession : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Start() = 0;
};
// Windows 11's IGraphicsCaptureSession3: whether Windows draws its yellow border around the captured window.
struct CaptureSessionBorder : IInspectable {
    static constexpr GUID iid{0xf2cdd966, 0x22ae, 0x5ea1, {0x95, 0x96, 0x3a, 0x28, 0x93, 0x44, 0xc3, 0xbe}};
    virtual HRESULT STDMETHODCALLTYPE GetBorderRequired(boolean*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBorderRequired(boolean) = 0;
};
// Windows 11 24H2's IGraphicsCaptureSession5: the shortest time between frames, in 100 ns (a TimeSpan).
struct CaptureSessionInterval : IInspectable {
    static constexpr GUID iid{0x67c0ea62, 0x1f85, 0x5061, {0x92, 0x5a, 0x23, 0x9b, 0xe0, 0xac, 0x09, 0xcb}};
    virtual HRESULT STDMETHODCALLTYPE GetMinUpdateInterval(int64_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMinUpdateInterval(int64_t) = 0;
};
struct FramePool : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Recreate(IInspectable*, int32_t, int32_t, Size) = 0;
    virtual HRESULT STDMETHODCALLTYPE Next(CaptureFrame**) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddArrived(IUnknown*, int64_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveArrived(int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE Session(CaptureItem*, CaptureSession**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Dispatcher(IInspectable**) = 0;
};
struct PoolFactory : IInspectable {  // IDirect3D11CaptureFramePoolStatics2: a free-threaded pool, so events need no dispatcher
    static constexpr GUID iid{0x589b103f, 0x6bbc, 0x5df5, {0xa9, 0x91, 0x02, 0xe2, 0x8b, 0x3b, 0x66, 0xd5}};
    virtual HRESULT STDMETHODCALLTYPE Create(IInspectable*, int32_t, int32_t, Size, FramePool**) = 0;
};
// TypedEventHandler<Direct3D11CaptureFramePool, Object>, for FrameArrived.
struct FramePoolHandler : IUnknown {
    static constexpr GUID iid{0x51a947f7, 0x79cf, 0x5a3e, {0xa3, 0xa5, 0x12, 0x89, 0xcf, 0xa6, 0xdf, 0xe8}};
    virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable*) = 0;
};
// Sets an auto-reset event whenever Windows has a new frame, so the recorder sleeps until there is work.
class FrameSignal final : public FramePoolHandler, public IAgileObject {
    std::atomic<ULONG> references_{1};
public:
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~FrameSignal() { if (event) CloseHandle(event); }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --references_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == FramePoolHandler::iid) *out = static_cast<FramePoolHandler*>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable*) override {
        SetEvent(event);
        return S_OK;
    }
};
struct SurfaceAccess : IUnknown {
    static constexpr GUID iid{0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
    virtual HRESULT STDMETHODCALLTYPE Interface(REFIID, void**) = 0;
};
struct Closable : IInspectable {
    static constexpr GUID iid{0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

template<class T> ComPtr<T> Factory(const wchar_t* name) {
    HSTRING text = nullptr;
    Check(WindowsCreateString(name, static_cast<UINT32>(std::wcslen(name)), &text), "create capture class name");
    ComPtr<T> factory;
    const HRESULT hr = RoGetActivationFactory(text, T::iid, reinterpret_cast<void**>(factory.GetAddressOf()));
    WindowsDeleteString(text);
    Check(hr, "Windows Graphics Capture is unavailable");
    return factory;
}
template<class T> void Close(const ComPtr<T>& object) {
    ComPtr<Closable> close;
    if (object && SUCCEEDED(object->QueryInterface(Closable::iid, reinterpret_cast<void**>(close.GetAddressOf()))))
        close->Close();
}

class WindowCapture {
public:
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<FramePool> pool;
    ComPtr<CaptureSession> session;
    ComPtr<ID3D11Texture2D> latest;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    // A scaled picture in one format: the GPU output, its view, and the CPU readback copy.
    struct Target {
        ComPtr<ID3D11Texture2D> output, staging;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        size_t bytesPerSample = 1;
    };
    Target nv12, p010;  // p010.output stays empty when the graphics card cannot output P010
    ComPtr<IInspectable> winDevice;
    ComPtr<FrameSignal> arrived;
    int64_t arrivedToken = 0;
    Size source{};
    Options options;
    bool resized = false;
    bool fullRange_ = false;  // the YUV range frames are converted to (BT.709 either way)
    void SetYuvRange() {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{};
        yuv.YCbCr_Matrix = 1;
        yuv.Nominal_Range = fullRange_ ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetOutputColorSpace(processor.Get(), &yuv);
    }
    ~WindowCapture() {
        if (arrivedToken) pool->RemoveArrived(arrivedToken);
        Close(session);
        Close(pool);
    }
    void MakeTarget(Target& target, DXGI_FORMAT format, size_t bytesPerSample, const char* failure) {
        target.bytesPerSample = bytesPerSample;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = options.width;
        desc.Height = options.height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        Check(device->CreateTexture2D(&desc, nullptr, &target.output), failure);
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        Check(video->CreateVideoProcessorOutputView(target.output.Get(), enumerator.Get(), &view, &target.view),
              "create video output view");
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Check(device->CreateTexture2D(&desc, nullptr, &target.staging), "create video readback surface");
    }

    explicit WindowCapture(const Options& settings) : options(settings) {
        Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "create recording GPU device");
        ComPtr<IDXGIDevice> dxgi;
        Check(device.As(&dxgi), "get capture DXGI device");
        using CreateDevice = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);
        auto create = reinterpret_cast<CreateDevice>(GetProcAddress(GetModuleHandleW(L"d3d11.dll"),
                                                    "CreateDirect3D11DeviceFromDXGIDevice"));
        Require(create != nullptr, "Windows window capture is not supported on this Windows version");
        Check(create(dxgi.Get(), &winDevice), "create WinRT GPU device");
        ComPtr<CaptureItem> item;
        auto interop = Factory<ItemInterop>(L"Windows.Graphics.Capture.GraphicsCaptureItem");
        Check(interop->ForWindow(options.window, CaptureItem::iid,
                                reinterpret_cast<void**>(item.GetAddressOf())), "capture the game window");
        Check(item->GetSize(&source), "get game capture size");
        Require(source.width > 0 && source.height > 0, "the game window has no capture surface");
        auto factory = Factory<PoolFactory>(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
        Check(factory->Create(winDevice.Get(), 87 /* BGRA8 */, 3, source, &pool), "create window frame pool");
        arrived.Attach(new FrameSignal());
        Require(arrived->event != nullptr, "create game frame event");
        Check(pool->AddArrived(static_cast<FramePoolHandler*>(arrived.Get()), &arrivedToken), "watch for game frames");
        Check(pool->Session(item.Get(), &session), "create window capture session");
        Check(device.As(&video), "get GPU video processor");
        Check(context.As(&videoContext), "get GPU video context");
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {options.fps, 1};
        content.OutputFrameRate = {options.fps, 1};
        content.InputWidth = static_cast<UINT>(source.width);
        content.InputHeight = static_cast<UINT>(source.height);
        content.OutputWidth = options.width;
        content.OutputHeight = options.height;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        Check(video->CreateVideoProcessorEnumerator(&content, &enumerator), "create video scaling pipeline");
        Check(video->CreateVideoProcessor(enumerator.Get(), 0, &processor), "create GPU video scaler");
        MakeTarget(nv12, DXGI_FORMAT_NV12, 1, "create scaled video surface");
        UINT p010Support = 0;
        if (SUCCEEDED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_P010, &p010Support)) &&
            (p010Support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
            MakeTarget(p010, DXGI_FORMAT_P010, 2, "create scaled 10-bit video surface");
        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        RECT src{0, 0, source.width, source.height};
        RECT dst{0, 0, static_cast<LONG>(options.width), static_cast<LONG>(options.height)};
        // Preserve aspect ratio, with black letterboxing.
        const double scale = std::min(double(options.width) / source.width, double(options.height) / source.height);
        const LONG w = static_cast<LONG>(source.width * scale), h = static_cast<LONG>(source.height * scale);
        RECT fit{(dst.right - w) / 2, (dst.bottom - h) / 2, (dst.right + w) / 2, (dst.bottom + h) / 2};
        D3D11_VIDEO_COLOR black{};
        black.RGBA.A = 1;
        videoContext->VideoProcessorSetOutputBackgroundColor(processor.Get(), FALSE, &black);
        videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &src);
        videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &fit);
        videoContext->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE, &dst);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
        rgb.RGB_Range = 0;
        videoContext->VideoProcessorSetStreamColorSpace(processor.Get(), 0, &rgb);
        SetYuvRange();
        char sizes[120];
        std::snprintf(sizes, sizeof sizes, "Capture %ldx%ld, scaled to %ux%u before encoding", static_cast<long>(source.width),
                      static_cast<long>(source.height), options.width, options.height);
        hostlog::Write("info", "recorder", sizes);
        if (!options.border) {
            // Best effort: Windows 10 always draws the border.
            ComPtr<CaptureSessionBorder> border;
            HRESULT hr = session->QueryInterface(CaptureSessionBorder::iid, reinterpret_cast<void**>(border.GetAddressOf()));
            if (SUCCEEDED(hr)) hr = border->SetBorderRequired(false);
            if (FAILED(hr)) {
                char message[100];
                std::snprintf(message, sizeof message, "Windows would not hide the capture border (0x%08lx)", static_cast<unsigned long>(hr));
                hostlog::Write("warn", "recorder", message);
            }
        }
        {
            // Windows delivers at most 60 frames a second unless asked for more (24H2+; older versions stay at 60).
            // Half a recording interval, so every slot has a frame drawn shortly before it. It is only a ceiling:
            // frames still come only when the game draws, so a game capped at the recording rate costs nothing extra.
            ComPtr<CaptureSessionInterval> interval;
            if (SUCCEEDED(session->QueryInterface(CaptureSessionInterval::iid, reinterpret_cast<void**>(interval.GetAddressOf())))) {
                const HRESULT hr = interval->SetMinUpdateInterval(10000000 / (2 * static_cast<int64_t>(options.fps)));
                if (FAILED(hr)) {
                    char message[100];
                    std::snprintf(message, sizeof message, "Windows would not raise the capture rate (0x%08lx)", static_cast<unsigned long>(hr));
                    hostlog::Write("warn", "recorder", message);
                }
            } else if (options.fps > 60) {
                hostlog::Write("warn", "recorder", "This Windows version captures at most 60 fps; frames above that repeat");
            }
        }
        Check(session->Start(), "start game-window capture");
    }

    // Takes in the frames the game has drawn since the last call and copies the newest into `latest`; true if there
    // was one. A frame of another size sets `resized` instead: the caller rebuilds the capture.
    bool Poll() {
        ComPtr<CaptureFrame> newest;
        for (;;) {
            ComPtr<CaptureFrame> frame;
            Check(pool->Next(&frame), "read game capture frame");
            if (!frame) break;
            Size size{};
            Check(frame->ContentSize(&size), "read game capture dimensions");
            if (size.width != source.width || size.height != source.height) {
                resized = true;
                Close(frame);
                continue;
            }
            if (newest) Close(newest);
            newest = frame;
        }
        if (!newest) return false;
        ComPtr<IInspectable> surface;
        ComPtr<SurfaceAccess> access;
        Check(newest->Surface(&surface), "read captured GPU surface");
        Check(surface->QueryInterface(SurfaceAccess::iid, reinterpret_cast<void**>(access.GetAddressOf())),
              "get captured surface access");
        ComPtr<ID3D11Texture2D> texture;
        Check(access->Interface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texture.GetAddressOf())),
              "get captured game texture");
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (!latest) {
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.CPUAccessFlags = desc.MiscFlags = 0;
            Check(device->CreateTexture2D(&desc, nullptr, &latest), "create held capture frame");
        }
        context->CopyResource(latest.Get(), texture.Get());
        Close(newest);
        return true;
    }
    // NV12, or P010 when `tenBit` and the graphics card can output it; the caller widens NV12 otherwise.
    Bytes Pixels(bool fullRange, bool tenBit) {
        Require(latest != nullptr, "no game-window frame was captured");
        if (fullRange != fullRange_) {
            fullRange_ = fullRange;
            SetYuvRange();
        }
        const Target& target = tenBit && p010.output ? p010 : nv12;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> input;
        Check(video->CreateVideoProcessorInputView(latest.Get(), enumerator.Get(), &view, &input),
              "create video input view");
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input.Get();
        Check(videoContext->VideoProcessorBlt(processor.Get(), target.view.Get(), 0, 1, &stream),
              "scale game frame to recording resolution");
        context->CopyResource(target.staging.Get(), target.output.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Check(context->Map(target.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read scaled video frame");
        const size_t rowBytes = static_cast<size_t>(options.width) * target.bytesPerSample;
        Bytes pixels(rowBytes * options.height * 3 / 2);
        for (unsigned y = 0; y < options.height * 3 / 2; ++y)
            std::memcpy(pixels.data() + static_cast<size_t>(y) * rowBytes,
                        static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
        context->Unmap(target.staging.Get(), 0);
        return pixels;
    }
};

class AudioActivation final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
    std::atomic<ULONG> references_{1};
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;
    ~AudioActivation() { if (done) CloseHandle(done); }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --references_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        ComPtr<IUnknown> activated;
        HRESULT activation = E_FAIL;
        result = operation->GetActivateResult(&activation, &activated);
        if (SUCCEEDED(result)) result = activation;
        if (SUCCEEDED(result)) result = activated.As(&client);
        SetEvent(done);
        return S_OK;
    }
};
struct AudioChunk { int64_t at; Bytes data; };
class GameAudio {
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioCaptureClient> capture_;
public:
    ~GameAudio() { if (client_) client_->Stop(); }
    GameAudio() {
        // Process loopback (Windows build 20348+), never the user's whole audio endpoint.
        struct Activation { DWORD type, process, mode; } activation{1, GetCurrentProcessId(), 0};
        PROPVARIANT parameters{};
        parameters.vt = VT_BLOB;
        parameters.blob.cbSize = sizeof activation;
        parameters.blob.pBlobData = reinterpret_cast<BYTE*>(&activation);
        ComPtr<AudioActivation> completion;
        completion.Attach(new AudioActivation());
        Require(completion->done != nullptr, "create game-audio activation event");
        ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
        Check(ActivateAudioInterfaceAsync(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &parameters,
                                         completion.Get(), &operation), "activate game-only audio (Windows build 20348+ required)");
        Require(WaitForSingleObject(completion->done, 10000) == WAIT_OBJECT_0, "game-only audio activation timed out");
        Check(completion->result, "activate game-only audio (Windows build 20348+ required)");
        client_ = completion->client;
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 2;
        format.nSamplesPerSec = 48000;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 4;
        format.nAvgBytesPerSec = 192000;
        Check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 200000, 0, &format, nullptr), "initialize game-only PCM audio");
        Check(client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capture_.GetAddressOf())),
              "get game audio capture stream");
        Check(client_->Start(), "start game audio capture");
    }
    std::vector<AudioChunk> Poll() {
        std::vector<AudioChunk> chunks;
        UINT32 available = 0;
        Check(capture_->GetNextPacketSize(&available), "read game audio packet size");
        while (available) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 position = 0, time = 0;
            Check(capture_->GetBuffer(&data, &frames, &flags, &position, &time), "read game audio");
            AudioChunk chunk{static_cast<int64_t>(time), Bytes(static_cast<size_t>(frames) * 4, 0)};
            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) std::memcpy(chunk.data.data(), data, chunk.data.size());
            Check(capture_->ReleaseBuffer(frames), "release game audio packet");
            Require(!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR), "game audio timestamps are unavailable");
            chunks.push_back(std::move(chunk));
            Check(capture_->GetNextPacketSize(&available), "read next game audio packet size");
        }
        return chunks;
    }
};

// Colour: BT.709 primaries, transfer and matrix in full (PC) or limited (TV) range; Unspecified leaves them unset (H.264).
enum class Colour { Unspecified, Limited, Full };
ComPtr<IMFMediaType> VideoType(const Options& options, REFGUID subtype, Colour colour = Colour::Unspecified) {
    ComPtr<IMFMediaType> type;
    Check(MFCreateMediaType(&type), "create recording media type");
    Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "set video media type");
    Check(type->SetGUID(MF_MT_SUBTYPE, subtype), "set recording video codec");
    Check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, options.width, options.height), "set recording size");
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
// The picture formats an encoder is offered, best first. H.265 and AV1: 10-bit full range, then 8-bit and/or limited
// range when the encoder refuses (on the same encoder). H.264 stays 8-bit limited range, tagged BT.709 where the
// encoder takes the tags.
struct PictureFormat { bool tenBit; Colour colour; };
std::vector<PictureFormat> PictureFormats(Codec codec) {
    if (codec == Codec::H264) return {{false, Colour::Limited}, {false, Colour::Unspecified}};
    return {{true, Colour::Full}, {true, Colour::Limited}, {false, Colour::Full}, {false, Colour::Limited}};
}
// The settings for one picture format: an Auto bit rate is the 10-bit one (x1.25) for H.265 and AV1, so 8-bit gets it
// back divided by 1.25, in whole Mbps as the settings show it.
Options ForFormat(Options options, const PictureFormat& format) {
    if (options.autoBitrate && options.codec != Codec::H264 && !format.tenBit)
        options.bitrate = static_cast<unsigned>(std::ceil(options.bitrate / 1.25 / 1e6)) * 1000000u;
    return options;
}
// NV12 (8-bit) to P010 (10 bits in the top of 16) and back; P010 is twice the bytes. Limited range scales by 4 exactly
// (16-235 to 64-940); full range repeats the top bits so 255 becomes 1023.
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

// Stereo 48 kHz 16-bit PCM, the input of the AAC encoder and of the MP4 audio stream.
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
// An AAC-LC frame covers 1024 samples; packets are stamped by counting frames, not by the encoder's timestamps.
constexpr int64_t kAacFrameSamples = 1024;
int64_t AacFrameTime(uint64_t frames) {
    return static_cast<int64_t>(frames) * kAacFrameSamples * 10000000 / 48000;
}
// Constant-frame-rate slots: each slot's time comes from its index, so a frame interval that isn't a whole number of
// 100 ns units (120 FPS: 83333.3) doesn't accumulate rounding and every frame lasts the same in the container.
struct FrameGrid {
    unsigned fps = 60;
    int64_t origin = 0;
    uint64_t slot = 0;
    int64_t At(uint64_t n) const { return origin + static_cast<int64_t>(n * 10000000ULL / std::max(1u, fps)); }
    int64_t Time() const { return At(slot); }
    int64_t Duration() const { return At(slot + 1) - At(slot); }
    void Reset(unsigned rate, int64_t start) { fps = rate; origin = start; slot = 0; }
};
// The raw AAC output type of the AAC encoder nearest to `bitsPerSecond` (stereo, 48 kHz), and the rate it is at.
struct AacChoice { ComPtr<IMFTransform> encoder; ComPtr<IMFMediaType> type; unsigned bitsPerSecond = 0; };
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
// ICodecAPI's IID; the SDK import library for it is not linked, so it is spelled out here.
constexpr GUID kCodecApiIid{0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
constexpr GUID kAv1Subtype{0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID& CodecSubtype(Codec codec) {
    return codec == Codec::H265 ? MFVideoFormat_HEVC : codec == Codec::AV1 ? kAv1Subtype : MFVideoFormat_H264;
}
const char* CodecName(Codec codec) { return codec == Codec::H265 ? "H.265" : codec == Codec::AV1 ? "AV1" : "H.264"; }
// The lowest H.265 Main tier level (general_level_idc, 30 x the level) that holds the picture size, luma sample rate
// and bit rate. Windows' software encoder writes an invalid level 0.5 for high frame rates when left to choose.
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
// The lowest AV1 Main tier seq_level_idx that holds the picture size, dimensions, sample rates and bit rate.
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
// Constant bit rate and a one-second keyframe interval (five seconds for offline hardware re-encodes), plus H.264 CABAC and four reference frames.
ComPtr<IMFAttributes> EncodingParameters(const Options& options, bool hardware, bool offlineReencode) {
    ComPtr<IMFAttributes> parameters;
    Check(MFCreateAttributes(&parameters, 4), "create video encoder settings");
    Check(parameters->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR), "set constant bit rate");
    Check(parameters->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, options.bitrate), "set video bit rate");
    const unsigned gopSeconds = hardware && offlineReencode ? 5u : 1u;
    Check(parameters->SetUINT32(CODECAPI_AVEncMPVGOPSize, options.fps * gopSeconds), "set keyframe interval");
    if (options.codec == Codec::H264) {
        Check(parameters->SetUINT32(CODECAPI_AVEncH264CABACEnable, TRUE), "enable CABAC");
        Check(parameters->SetUINT32(CODECAPI_AVEncVideoMaxNumRefFrame, 4), "set reference frames");
    }
    if (options.codec == Codec::H265) Check(parameters->SetUINT32(CODECAPI_AVEncMPVLevel, HevcLevel(options)), "set H.265 level");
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
    set(CODECAPI_AVEncMPVGOPSize, VT_UI4, options.fps, "set keyframe interval");
    set(CODECAPI_AVEncMPVDefaultBPictureCount, VT_UI4, 0, "disable reordered video frames");
    if (options.codec == Codec::H264) {
        set(CODECAPI_AVLowLatencyMode, VT_BOOL, 1, "enable low-latency recording");
        set(CODECAPI_AVEncH264CABACEnable, VT_BOOL, 1, "enable CABAC");
        set(CODECAPI_AVEncVideoMaxNumRefFrame, VT_UI4, 4, "set reference frames");
    }
    if (options.codec == Codec::H265) set(CODECAPI_AVEncMPVLevel, VT_UI4, HevcLevel(options), "set H.265 level");
}
// The first encoder Windows offers for the codec: the graphics card's or software (synchronous) ones as preferred.
// Only H.264 falls back to the other kind: Windows' software H.265 encoder is not good enough to record with, and AV1
// software is SVT-AV1.
ComPtr<IMFActivate> FindEncoder(const GUID& subtype, bool hardware, std::string& name) {
    const MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, subtype};
    const UINT32 first = hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT;
    const bool fallback = subtype == MFVideoFormat_H264;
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
        if (flags != first)
            hostlog::Write("warn", "recorder", hardware ? "No graphics card encoder for this codec; using a software one"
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
struct AudioPacket { int64_t at; Bytes data; };

// Whether the graphics card's AV1 encoder starts for these settings. Below about 640x360 AMD's takes the formats but
// fails to start, which the MP4 writer only reports at the first frame, too late to switch to SVT-AV1.
bool HardwareAv1Starts(const Options& options) {
    std::string name;
    const ComPtr<IMFActivate> activate = FindEncoder(kAv1Subtype, true, name);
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
        for (const PictureFormat& format : PictureFormats(Codec::AV1)) {
            auto output = VideoType(options, kAv1Subtype, format.colour);
            output->SetUINT32(MF_MT_AVG_BITRATE, ForFormat(options, format).bitrate);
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


class Encoder {
    ComPtr<IMFTransform> transform_, aac_;
    ComPtr<IMFActivate> activate_;
    // An asynchronous (hardware) encoder: its events, the inputs it has asked for, and whether it has drained.
    ComPtr<IMFMediaEventGenerator> events_;
    unsigned wanted_ = 0;
    bool drained_ = false;
    ComPtr<IMFSinkWriter> writer_;
    DWORD videoStream_ = 0, audioStream_ = 0;
    Mkv mkv_;
    Options options_;
    bool offlineReencode_ = false;
    IStream* stream_;
    Bytes config_;
    std::vector<AudioPacket> audio_;
    bool opened_ = false;
    SvtAv1Mode svtMode_ = SvtAv1Mode::Realtime;
    unsigned crf_ = 44;
    int64_t start_ = 0;
    // The MKV's AAC: the time of the first PCM sample fed, the samples fed, and the AAC frames out.
    int64_t audioStart_ = -1;
    uint64_t samples_ = 0, frames_ = 0, fed_ = 0;
    // The picture format the encoder took (see PictureFormats); a fallback from the first choice is logged.
    bool tenBit_ = false;
    Colour colour_ = Colour::Unspecified;
    void Accepted(const PictureFormat& format) {
        tenBit_ = format.tenBit;
        colour_ = format.colour;
        const unsigned asked = options_.bitrate;
        options_ = ForFormat(options_, format);
        if (options_.codec == Codec::H264) return;
        if (!format.tenBit) hostlog::Write("warn", "recorder", std::string("The ") + CodecName(options_.codec) +
                                                                  " encoder refused 10-bit video; recording 8-bit");
        if (options_.bitrate != asked)
            hostlog::Write("info", "recorder", "Auto video bitrate for 8-bit: " + std::to_string(options_.bitrate / 1000000) +
                                                   " Mbps (" + std::to_string(asked / 1000000) + " for 10-bit)");
        if (format.colour != Colour::Full)
            hostlog::Write("warn", "recorder", std::string("The ") + CodecName(options_.codec) +
                                                   " encoder refused full range; recording limited range");
    }
public:
    bool FullRange() const { return colour_ == Colour::Full; }
    bool TenBit() const { return tenBit_; }
    // AV1 in software is SVT-AV1, and the fallback for the graphics card's AV1 and the other way round.
    Encoder(const Options& options, IStream* stream, int64_t start, SvtAv1Mode svtMode = SvtAv1Mode::Realtime,
            unsigned crf = 44, bool offlineReencode = false)
        : options_(options), offlineReencode_(offlineReencode), stream_(stream), svtMode_(svtMode), crf_(crf), start_(start) {
        if (options_.rawOutput) {
            Require(!options_.mp4, "raw video output requires Matroska");
            tenBit_ = false;
            colour_ = Colour::Limited;
            Require(mkv_.Open(stream_, options_.width, options_.height, options_.fps, "V_UNCOMPRESSED", {},
                              VideoColour{8u, false}, "NV12"),
                    "create raw NV12 MKV");
            opened_ = true;
            StartAac();
            hostlog::Write("info", "recorder", "Recording uncompressed NV12 video and AAC audio in MKV");
            return;
        }
        const bool av1 = options.codec == Codec::AV1;
        if (av1 && !options.hardware) {
            if (OpenSvt()) return;
            hostlog::Write("warn", "recorder", "SVT-AV1 could not encode this (" + svtError_ + "); using the graphics card");
        }
        try {
            if (av1 && options.mp4 && !HardwareAv1Starts(options))
                throw Failure{"its encoder did not start at this size or frame rate"};
            OpenMf(options, stream);
        } catch (const Failure& failure) {
            if (!av1 || !options.hardware) throw;
            hostlog::Write("warn", "recorder", "The graphics card could not encode AV1 (" + failure.message +
                                                   "); using SVT-AV1 (software)");
            writer_.Reset();
            events_.Reset();
            transform_.Reset();
            if (activate_) activate_->ShutdownObject();
            activate_.Reset();
            options_ = options;
            if (!OpenSvt()) throw Failure{failure.message + "; SVT-AV1: " + svtError_};
        }
    }
private:
    std::unique_ptr<SvtAv1> svt_;
    std::string svtError_;
    // SVT-AV1 at 10-bit full range, into the MKV or (passed through as is) the MP4 writer. False if it refused.
    bool OpenSvt() {
        auto svt = std::make_unique<SvtAv1>();
        if (!svt->Open(options_.width, options_.height, options_.fps, options_.bitrate, true, svtMode_, crf_)) {
            svtError_ = svt->Error();
            return false;
        }
        tenBit_ = true;
        colour_ = Colour::Full;
        Bytes ignored;
        bool key = false;
        if (!Av1Packet(svt->Header().data(), svt->Header().size(), ignored, config_, key) || config_.empty()) {
            svtError_ = "unreadable sequence header";
            config_.clear();
            return false;
        }
        if (options_.mp4) {
            LARGE_INTEGER beginning{};
            ULARGE_INTEGER empty{};
            Check(stream_->SetSize(empty), "reset MP4 buffer");
            Check(stream_->Seek(beginning, STREAM_SEEK_SET, nullptr), "rewind MP4 buffer");
            ComPtr<IMFByteStream> bytes;
            ComPtr<IMFAttributes> attributes;
            Check(MFCreateMFByteStreamOnStream(stream_, &bytes), "create buffered MP4 stream");
            Check(MFCreateAttributes(&attributes, 1), "create MP4 writer attributes");
            Check(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4), "set MP4 container");
            Check(MFCreateSinkWriterFromURL(nullptr, bytes.Get(), attributes.Get(), &writer_), "create MP4 writer");
            auto video = VideoType(options_, kAv1Subtype, colour_);
            Check(video->SetUINT32(MF_MT_AVG_BITRATE, options_.bitrate), "set MP4 video bitrate");
            Check(video->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, svt->Header().data(), static_cast<UINT32>(svt->Header().size())),
                  "set AV1 sequence header");
            Check(writer_->AddStream(video.Get(), &videoStream_), "add MP4 AV1 stream");
            Check(writer_->SetInputMediaType(videoStream_, video.Get(), nullptr), "set MP4 AV1 input");
            const ComPtr<IMFMediaType> audioOut = ChooseAac(options_.audioBitrate).type;
            Check(writer_->AddStream(audioOut.Get(), &audioStream_), "add MP4 audio stream");
            Check(writer_->SetInputMediaType(audioStream_, PcmType().Get(), nullptr), "set MP4 audio input");
            Check(writer_->BeginWriting(), "start MP4 writer");
        } else {
            Require(mkv_.Open(stream_, options_.width, options_.height, options_.fps, "V_AV1", config_, VideoColour{10u, true}),
                    "create buffered MKV");
            opened_ = true;
            StartAac();
        }
        svt_ = std::move(svt);
        hostlog::Write("info", "recorder", "Encoding AV1 with SVT-AV1 (preset " + std::to_string(svt_->Preset()) + ", " +
                                               std::to_string(options_.width) + "x" + std::to_string(options_.height) +
                                               " 10-bit full range)");
        return true;
    }
    // Hands SVT-AV1's finished frames to the MKV or MP4.
    void WriteSvt(const std::vector<SvtAv1::Packet>& packets) {
        const int64_t duration = 10000000 / options_.fps;
        for (const SvtAv1::Packet& encoded : packets) {
            Bytes packet, ignored;
            bool key = false;
            Require(Av1Packet(encoded.data.data(), encoded.data.size(), packet, ignored, key), "SVT-AV1 produced invalid data");
            if (!writer_) {
                Require(mkv_.Packet(1, encoded.time / 10, key, packet.data(), packet.size()), "write video to MKV");
                continue;
            }
            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buffer;
            Check(MFCreateSample(&sample), "create AV1 sample");
            Check(MFCreateMemoryBuffer(static_cast<DWORD>(packet.size()), &buffer), "create AV1 sample buffer");
            BYTE* data = nullptr;
            Check(buffer->Lock(&data, nullptr, nullptr), "lock AV1 sample");
            std::memcpy(data, packet.data(), packet.size());
            Check(buffer->Unlock(), "unlock AV1 sample");
            Check(buffer->SetCurrentLength(static_cast<DWORD>(packet.size())), "set AV1 sample length");
            Check(sample->AddBuffer(buffer.Get()), "attach AV1 sample");
            Check(sample->SetSampleTime(encoded.time), "set AV1 timestamp");
            Check(sample->SetSampleDuration(duration), "set AV1 duration");
            if (key) Check(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE), "mark AV1 keyframe");
            Check(writer_->WriteSample(videoStream_, sample.Get()), "write MP4 AV1 frame");
        }
    }
    void StartAac() {
        const AacChoice aac = ChooseAac(options_.audioBitrate);
        aac_ = aac.encoder;
        Check(aac_->SetInputType(0, PcmType().Get(), 0), "set AAC encoder input");
        Check(aac_->SetOutputType(0, aac.type.Get(), 0), "set AAC encoder output");
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "initialize audio encoding");
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start audio encoding");
    }
    // A Media Foundation encoder: the MP4 writer's own, or for MKV one driven directly.
    void OpenMf(const Options& options, IStream* stream) {
        const GUID& subtype = CodecSubtype(options.codec);
        if (options.mp4) {
            auto configureVideo = [&](bool hardware, const PictureFormat& format) {
                const Options use = ForFormat(options, format);
                writer_.Reset();
                LARGE_INTEGER beginning{};
                ULARGE_INTEGER empty{};
                Check(stream->SetSize(empty), "reset MP4 buffer");
                Check(stream->Seek(beginning, STREAM_SEEK_SET, nullptr), "rewind MP4 buffer");
                ComPtr<IMFByteStream> bytes;
                ComPtr<IMFAttributes> attributes;
                Check(MFCreateMFByteStreamOnStream(stream, &bytes), "create buffered MP4 stream");
                Check(MFCreateAttributes(&attributes, 2), "create MP4 writer attributes");
                Check(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4), "set MP4 container");
                if (hardware)
                    Check(attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE), "enable hardware video encoding");
                Check(MFCreateSinkWriterFromURL(nullptr, bytes.Get(), attributes.Get(), &writer_), "create MP4 writer");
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
                                                                EncodingParameters(use, hardware, offlineReencode_).Get());
                if (SUCCEEDED(set) && options.codec != Codec::H264 && !HardwareEncoder(writer_.Get(), videoStream_))
                    return MF_E_TOPO_CODEC_NOT_FOUND;
                return set;
            };
            auto configureAny = [&](bool hardware) {
                HRESULT result = E_FAIL;
                for (const PictureFormat& format : PictureFormats(options.codec)) {
                    result = configureVideo(hardware, format);
                    if (SUCCEEDED(result)) {
                        Accepted(format);
                        break;
                    }
                }
                return result;
            };
            // The graphics card's encoder; H.264 may fall back to Windows' software one.
            const bool hardware = options.hardware || options.codec != Codec::H264;
            HRESULT video = configureAny(hardware);
            if (FAILED(video) && options.codec == Codec::H264) {
                video = configureAny(!hardware);
                if (SUCCEEDED(video))
                    hostlog::Write("warn", "recorder", hardware ? "The graphics card could not encode this; using software"
                                                                  : "Software could not encode this; using the graphics card");
            }
            char message[160];
            std::snprintf(message, sizeof message, options.codec == Codec::H264
                              ? "set MP4 %s video input (no encoder for this resolution, frame rate or bitrate)"
                              : "set MP4 %s video input (no graphics card encoder for this resolution, frame rate or bitrate)",
                          CodecName(options.codec));
            Check(video, message);
            const ComPtr<IMFMediaType> audioOut = ChooseAac(options.audioBitrate).type;
            Check(writer_->AddStream(audioOut.Get(), &audioStream_), "add MP4 audio stream");
            const ComPtr<IMFMediaType> audioIn = PcmType();
            Check(writer_->SetInputMediaType(audioStream_, audioIn.Get(), nullptr), "set MP4 audio input");
            Check(writer_->BeginWriting(), "start MP4 encoder");
            return;
        }
        std::string name = "Windows H.264 encoder";
        if (options.codec != Codec::H264 || options.hardware)
            activate_ = FindEncoder(subtype, options.hardware || options.codec != Codec::H264, name);
        if (options.codec == Codec::H264 && !activate_) {
            Check(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                   __uuidof(IMFTransform), reinterpret_cast<void**>(transform_.GetAddressOf())),
                  "create native H.264 encoder");
        } else {
            Require(activate_ != nullptr, options.codec == Codec::AV1
                                              ? "no graphics card AV1 encoder found"
                                              : "no graphics card H.265 encoder found (pick H.264 or AV1)");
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
        hostlog::Write("info", "recorder", sizes);
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "initialize video encoding");
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start video encoding");
        hostlog::Write("info", "recorder", std::string("Encoding ") + CodecName(options.codec) + " with " + name);
        StartAac();
    }
public:
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    ~Encoder() {
        if (activate_) activate_->ShutdownObject();
    }
    void Start(int64_t start) { start_ = start; }
    void Audio(AudioChunk chunk) {
        if (chunk.at < start_) {
            const size_t skip = static_cast<size_t>((start_ - chunk.at) * 48000 / 10000000) * 4;
            if (skip >= chunk.data.size()) return;
            chunk.data.erase(chunk.data.begin(), chunk.data.begin() + static_cast<std::ptrdiff_t>(skip));
            chunk.at = start_;
        }
        if (!writer_) {
            EncodeAudio(std::move(chunk));
            return;
        }
        {
            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buffer;
            Check(MFCreateSample(&sample), "create audio sample");
            Check(MFCreateMemoryBuffer(static_cast<DWORD>(chunk.data.size()), &buffer), "create audio sample buffer");
            BYTE* bytes = nullptr;
            Check(buffer->Lock(&bytes, nullptr, nullptr), "lock audio sample");
            std::memcpy(bytes, chunk.data.data(), chunk.data.size());
            Check(buffer->Unlock(), "unlock audio sample");
            Check(buffer->SetCurrentLength(static_cast<DWORD>(chunk.data.size())), "set audio sample length");
            Check(sample->AddBuffer(buffer.Get()), "attach audio sample");
            Check(sample->SetSampleTime(chunk.at - start_), "set audio timestamp");
            Check(sample->SetSampleDuration(static_cast<LONGLONG>(chunk.data.size() / 4) * 10000000 / 48000),
                  "set audio duration");
            Check(writer_->WriteSample(audioStream_, sample.Get()), "encode MP4 audio");
        }
    }
    // Game audio for the MKV's AAC stream. Silence fills any gap so the AAC stays on the game's sample clock.
    void EncodeAudio(AudioChunk chunk) {
        if (audioStart_ < 0) audioStart_ = chunk.at;
        const int64_t due = (chunk.at - audioStart_) * 48000 / 10000000;
        if (due > static_cast<int64_t>(samples_)) {
            FeedAac(Bytes((static_cast<size_t>(due) - samples_) * 4, 0));
            samples_ = static_cast<uint64_t>(due);
        }
        samples_ += chunk.data.size() / 4;
        FeedAac(std::move(chunk.data));
    }
    void FeedAac(Bytes pcm) {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        Check(MFCreateSample(&sample), "create audio sample");
        Check(MFCreateMemoryBuffer(static_cast<DWORD>(pcm.size()), &buffer), "create audio sample buffer");
        BYTE* bytes = nullptr;
        Check(buffer->Lock(&bytes, nullptr, nullptr), "lock audio sample");
        std::memcpy(bytes, pcm.data(), pcm.size());
        Check(buffer->Unlock(), "unlock audio sample");
        Check(buffer->SetCurrentLength(static_cast<DWORD>(pcm.size())), "set audio sample length");
        Check(sample->AddBuffer(buffer.Get()), "attach audio sample");
        // The AAC encoder rejects samples without a timestamp (MF_E_NO_SAMPLE_TIMESTAMP).
        const LONGLONG frames = static_cast<LONGLONG>(pcm.size() / 4);
        Check(sample->SetSampleTime(static_cast<LONGLONG>(fed_) * 10000000 / 48000), "set AAC input timestamp");
        Check(sample->SetSampleDuration(frames * 10000000 / 48000), "set AAC input duration");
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
            if (opened_) WriteAudio(packet);
            else {
                Require(audio_.size() < 1000, "video encoder did not produce a header; audio buffer is full");
                audio_.push_back(std::move(packet));
            }
        }
    }
    void WriteAudio(const AudioPacket& packet) {
        Require(mkv_.Packet(2, packet.at / 10, true, packet.data.data(), packet.data.size()), "write game audio to MKV");
    }
    enum class Got { Nothing, Frame, NewFormat };
    bool Packetize(const uint8_t* data, size_t size, Bytes& packet, bool& key) {
        if (options_.codec == Codec::H265) return HevcPacket(data, size, packet, config_, key);
        if (options_.codec == Codec::AV1) return Av1Packet(data, size, packet, config_, key);
        return AvcPacket(data, size, packet, config_, key);
    }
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
        if (options_.codec == Codec::H265) RaiseHevcLevel(bytes, length, static_cast<uint8_t>(HevcLevel(options_)));
        if (options_.codec == Codec::AV1)
            FixAv1Sequence(bytes, length, static_cast<uint8_t>(Av1Level(options_)), colour_ == Colour::Full);
        const bool valid = Packetize(bytes, length, packet, key);
        Check(buffer->Unlock(), "unlock encoded video sample");
        Require(valid, "video encoder produced invalid data");
        if (!opened_) {
            if (config_.empty()) {
                ComPtr<IMFMediaType> type;
                UINT32 size = 0;
                Check(transform_->GetOutputCurrentType(0, &type), "read video encoder configuration");
                if (SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size) {
                    Bytes header(size), ignored;
                    Check(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), size, nullptr), "read video stream headers");
                    bool headerKey = false;
                    if (options_.codec == Codec::H265) RaiseHevcLevel(header.data(), header.size(), static_cast<uint8_t>(HevcLevel(options_)));
                    if (options_.codec == Codec::AV1)
                        FixAv1Sequence(header.data(), header.size(), static_cast<uint8_t>(Av1Level(options_)), colour_ == Colour::Full);
                    if (options_.codec == Codec::H264 && header[0] == 1) config_ = std::move(header);
                    else Packetize(header.data(), header.size(), ignored, headerKey);
                }
                Require(!config_.empty(), "video encoder did not provide its stream headers");
            }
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
                hostlog::Write(codedWidth == options_.width && codedHeight == options_.height ? "info" : "warn", "recorder", sizes);
            }
            Require(mkv_.Open(stream_, options_.width, options_.height, options_.fps, id, config_, colour), "create buffered MKV");
            opened_ = true;
        }
        LONGLONG time = 0;
        Check(sample->GetSampleTime(&time), "read encoded video timestamp");
        Require(mkv_.Packet(1, time / 10, key, packet.data(), packet.size()), "write video to MKV");
        for (const auto& audio : audio_) WriteAudio(audio);
        audio_.clear();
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
    // A frame shown from `time` for `duration` (100 ns). Frames sit on a constant grid, so each lasts one frame interval.
    // NV12 or P010 pixels; they are converted if the encoder took the other.
    void Frame(const Bytes& given, int64_t time, int64_t duration) {
        const size_t nv12 = static_cast<size_t>(options_.width) * options_.height * 3 / 2;
        if (options_.rawOutput) {
            Require(given.size() == nv12, "raw video frame is not NV12");
            Require(mkv_.Packet(1, time / 10, true, given.data(), given.size()),
                    "write uncompressed video to MKV; check disk space and drive speed");
            return;
        }
        Bytes converted;
        if (tenBit_ && given.size() == nv12) converted = WidenTo10Bit(given, colour_ == Colour::Full);
        else if (!tenBit_ && given.size() == nv12 * 2) converted = NarrowTo8Bit(given);
        const Bytes& pixels = converted.empty() ? given : converted;
        Require(pixels.size() == nv12 * (tenBit_ ? 2 : 1), "video frame has the wrong size for the encoder");
        if (svt_) {
            if (!svt_->Send(pixels.data(), time)) throw Failure{svt_->Error()};
            WriteSvt(svt_->Take());
            const std::string error = svt_->Error();
            if (!error.empty()) throw Failure{error};
            return;
        }
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        Check(MFCreateSample(&sample), "create video sample");
        Check(MFCreateMemoryBuffer(static_cast<DWORD>(pixels.size()), &buffer), "create video sample buffer");
        BYTE* data = nullptr;
        Check(buffer->Lock(&data, nullptr, nullptr), "lock video input");
        std::memcpy(data, pixels.data(), pixels.size());
        Check(buffer->Unlock(), "unlock video input");
        Check(buffer->SetCurrentLength(static_cast<DWORD>(pixels.size())), "set video input length");
        Check(sample->AddBuffer(buffer.Get()), "attach video input");
        Check(sample->SetSampleTime(time), "set video timestamp");
        Check(sample->SetSampleDuration(duration), "set video frame duration");
        if (writer_) {
            HRESULT result = writer_->WriteSample(videoStream_, sample.Get());
            if (FAILED(result)) {
                char message[100];
                std::snprintf(message, sizeof message, "encode MP4 video frame at %lld ms", static_cast<long long>(time / 10000));
                Check(result, message);
            }
            return;
        }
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
    void Finish() {
        if (options_.rawOutput) {
            Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording audio");
            Check(aac_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush audio encoder");
            DrainAac();
            Require(opened_ && mkv_.Close(), "finalize raw MKV recording");
            return;
        }
        if (svt_) {
            const bool finished = svt_->Finish();
            WriteSvt(svt_->Take());
            if (!finished) throw Failure{svt_->Error()};
        }
        if (writer_) {
            Check(writer_->Finalize(), "finalize MP4 recording");
            writer_.Reset();
            return;
        }
        if (svt_) {
            Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording audio");
            Check(aac_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush audio encoder");
            DrainAac();
            Require(mkv_.Close(), "finalize MKV recording");
            return;
        }
        Check(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording stream");
        Check(transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush video encoder");
        if (events_) WaitFor([&] { return drained_; }, "the video encoder did not finish");
        else Output();
        Check(aac_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end recording audio");
        Check(aac_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "flush audio encoder");
        DrainAac();
        Require(opened_ && mkv_.Close(), "finalize MKV recording");
    }
};

struct Runtime {
    Runtime() {
        Check(RoInitialize(RO_INIT_MULTITHREADED), "initialize capture COM apartment");
        const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) { RoUninitialize(); Check(hr, "initialize Media Foundation"); }
    }
    ~Runtime() { MFShutdown(); RoUninitialize(); }
};
std::string Utf8(const std::wstring& value) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (!size) throw Failure{"could not convert recording path to UTF-8"};
    std::string result(size, '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr))
        throw Failure{"could not convert recording path to UTF-8"};
    return result;
}
uint64_t FileBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) throw Failure{"could not measure the recording"};
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

// Decodes a saved recording (MP4 or MKV, in whichever stream order) to raw NV12 video and 48 kHz stereo PCM.
class Source {
    ComPtr<IMFSourceReader> reader_;
    DWORD video_ = MAXDWORD, audio_ = MAXDWORD;
    unsigned frameWidth_ = 0, frameHeight_ = 0;
    size_t sampleBytes_ = 1;  // 2 for P010
    bool videoEnded_ = false, audioEnded_ = false;
public:
    unsigned width = 0, height = 0;  // the picture; a caller may lower them to crop it
    int64_t duration = 0;
    struct Item { bool video; int64_t at, length; Bytes data; };
    explicit Source(const std::wstring& path, bool preferTenBit = false) {
        // An explicitly read-only stream: resolving the path as a URL goes through installed media handlers, which
        // may open the recording with write access and disturb its timestamps.
        ComPtr<IMFByteStream> stream;
        Check(MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, path.c_str(), &stream),
              "open the recording to shrink it");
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
        Require(video_ != MAXDWORD, "the recording has no video");
        Check(reader_->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE), "deselect recording streams");
        Check(reader_->SetStreamSelection(video_, TRUE), "select recording video");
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
    }
    // The next decoded frame or audio block, in the order the file gives them; false at the end.
    bool Next(Item& item) {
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
            ComPtr<IMFMediaBuffer> buffer;
            Check(sample->ConvertToContiguousBuffer(&buffer), "read decoded media");
            LONGLONG length = 0;
            sample->GetSampleDuration(&length);
            item.video = index == video_;
            item.at = std::max<int64_t>(0, at);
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

// Encodes `from` again into `to` on the same constant frame grid as capture; audio is carried over.
void Reencode(const std::wstring& from, const std::wstring& to, Options options, unsigned bitrate,
              SvtAv1Mode svtMode = SvtAv1Mode::Realtime, unsigned crf = 44) {
    Source source(from, options.codec != Codec::H264);
    // The recording's own size; rows or columns an encoder padded it with (AV1 on AMD cards adds two rows) are cut.
    if (options.width && options.width < source.width) source.width = options.width;
    if (options.height && options.height < source.height) source.height = options.height;
    options.width = source.width & ~1u;
    options.height = source.height & ~1u;
    source.width = options.width;
    source.height = options.height;
    options.bitrate = bitrate;
    ComPtr<BufferedStream> out;
    out.Attach(new BufferedStream(bitrate / 4));
    out->Accelerate();
    Check(out->Spill(to), "create the smaller recording");
    bool fullRange = false;
    try {
        {
            Encoder encoder(options, out.Get(), 0, svtMode, crf, true);
            fullRange = encoder.FullRange();
            FrameGrid grid;
            Bytes held;
            bool have = false;
            Source::Item item;
            while (source.Next(item)) {
                if (!item.video) {
                    encoder.Audio({item.at, std::move(item.data)});
                    continue;
                }
                if (!have) grid.Reset(options.fps, item.at);
                // Each grid slot shows the frame that was current when the slot came up; half a slot of slack so a
                // source timestamp rounded to the container's units still lands in its own slot.
                while (have && grid.Time() + grid.Duration() / 2 < item.at) {
                    encoder.Frame(held, grid.Time(), grid.Duration());
                    ++grid.slot;
                }
                held = std::move(item.data);
                have = true;
            }
            Require(have, "the recording has no video frames");
            while (grid.Time() < source.duration) {
                encoder.Frame(held, grid.Time(), grid.Duration());
                ++grid.slot;
            }
            encoder.Finish();
        }
        Check(out->Finish(), "write the smaller recording");
        FixMp4Headers(to, options, fullRange);
    } catch (...) {
        out->Discard();
        throw;
    }
}

// Encodes a saved recording (either container) again into an MP4 that fits the cap. Each try starts from the original
// so losses don't stack; measured size corrects the bitrate or software-AV1 CRF for the next try. Returns the file made
// (`made`, next to `path`) and whether it is under the cap; the largest one under the cap is kept, or the smallest when
// none is.
bool ReencodeToMp4(const std::wstring& path, const Options& settings, std::wstring& made) {
    Runtime runtime;
    Options options = settings;
    options.mp4 = true;
    options.rawOutput = false;
    options.codec = settings.reencodeCodec;        // the re-encode's own encoder, independent of the recording's
    options.hardware = settings.reencodeHardware;
    options.autoBitrate = false;                   // every rate below is computed, never Auto's 10-bit value
    double seconds = 0;
    {
        Source source(path);
        seconds = static_cast<double>(source.duration) / 10000000;
    }
    const double audioBits = ChooseAac(settings.audioBitrate).bitsPerSecond;
    const std::wstring stem = path.substr(0, path.find_last_of(L'.'));
    const bool qualityMode = options.codec == Codec::AV1 && !options.hardware;
    const SvtAv1Mode svtMode = qualityMode ? SvtAv1Mode::Offline : SvtAv1Mode::Realtime;
    const unsigned attempts = options.maxBytes ? kReencodeAttempts : 1;
    // The target is the smallest visually transparent file and the cap is a ceiling, never aimed at: the transparent
    // rate for the codec at this resolution and frame rate (never above a compressed original's own video bit rate,
    // which its quality cannot exceed), lowered to the cap's rate only when the transparent size would still miss
    // the cap. Quality re-encodes (software AV1) start at the transparent CRF for the same reason.
    const double capRate = options.maxBytes
        ? std::min<double>(kMaxVideoBitsPerSecond,
                           ReencodeVideoBitrate(options.maxBytes, seconds, static_cast<unsigned>(audioBits)))
        : kMaxVideoBitsPerSecond;
    double transparent = kConversionBitsPerPixel[static_cast<int>(options.codec)] *
                         static_cast<double>(options.width) * options.height * options.fps;
    if (!settings.rawOutput)
        transparent = std::min(transparent, static_cast<double>(FileBytes(path)) * 8 / seconds - audioBits);
    transparent = std::clamp(transparent, static_cast<double>(kMinVideoBitsPerSecond), static_cast<double>(kMaxVideoBitsPerSecond));
    const bool transparentFits = !options.maxBytes || transparent <= capRate;
    double bitrate = transparentFits ? transparent : capRate;
    unsigned crf = kConversionCrf;
    // Around the tested range, a 9-point CRF increase roughly halves the file.
    constexpr double kCrfPerSizeDoubling = 9;
    std::vector<std::wstring> tries;
    std::wstring keep;
    uint64_t best = 0;
    bool bestFits = false;
    try {
        for (unsigned attempt = 0; attempt < attempts; ++attempt) {
            const std::wstring work = stem + L".fit" + std::to_wstring(attempt + 1) + L".mp4";
            tries.push_back(work);
            DeleteFileW(work.c_str());
            Reencode(path, work, options, static_cast<unsigned>(bitrate), svtMode, crf);
            const uint64_t size = FileBytes(work);
            const bool fits = UnderCap(size, options.maxBytes);
            hostlog::Write("info", "recorder", "Re-encode try " + std::to_string(attempt + 1) + ": " +
                                                   (qualityMode ? "CRF " + std::to_string(crf) + ", "
                                                                : std::to_string(static_cast<unsigned>(bitrate / 1000)) +
                                                                      " kb/s video, ") +
                                                   std::to_string(size) + " bytes (cap " + std::to_string(options.maxBytes) + ")");
            const bool better = keep.empty() || (fits && (!bestFits || size > best)) || (!fits && !bestFits && size < best);
            if (better) {
                keep = work;
                best = size;
                bestFits = fits;
            }
            if (!options.maxBytes) break;
            const double cap = static_cast<double>(options.maxBytes);
            // A transparent-quality try is done as soon as it fits; only a size-targeted one climbs near the cap.
            if (fits && (qualityMode || transparentFits || static_cast<double>(size) >= cap * kAcceptFraction)) break;
            if (qualityMode) {
                const double targetBytes = std::max(1.0, ReencodeUsableBits(options.maxBytes) / 8);
                const double ratio = size ? static_cast<double>(size) / targetBytes : 2;
                const long corrected = std::lround(static_cast<double>(crf) + kCrfPerSizeDoubling * std::log2(ratio));
                unsigned next = static_cast<unsigned>(std::clamp(corrected, 0L, 63L));
                if (next == crf && ratio != 1)
                    next = ratio > 1 ? std::min(crf + 1, 63u) : (crf ? crf - 1 : 0);
                crf = next;
                continue;
            }
            // Correct the bit rate by how far the video bits measured off this try were from the usable bits.
            const double measured = static_cast<double>(size) * 8 - audioBits * seconds;
            const double target = ReencodeUsableBits(options.maxBytes) - audioBits * seconds;
            double corrected = measured > 0 ? bitrate * target / measured : bitrate * kRetryFraction;
            if (!fits) corrected = std::min(corrected, bitrate * kRetryFraction);
            bitrate = std::clamp(corrected, static_cast<double>(kMinVideoBitsPerSecond), static_cast<double>(kMaxVideoBitsPerSecond));
        }
    } catch (...) {
        for (const auto& work : tries) DeleteFileW(work.c_str());
        throw;
    }
    for (const auto& work : tries) {
        if (work != keep) DeleteFileW(work.c_str());
    }
    made = keep;
    return bestFits;
}

// Moves `from` to `stem` + ext, or `stem (n)` + ext if that exists; the new path, "" if it could not be moved.
std::wstring MoveUnique(const std::wstring& from, const std::wstring& stem, const std::wstring& ext) {
    for (unsigned suffix = 0; suffix < 10000; ++suffix) {
        const std::wstring candidate = stem + (suffix ? L" (" + std::to_wstring(suffix) + L")" : L"") + ext;
        if (MoveFileW(from.c_str(), candidate.c_str())) return candidate;
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS && code != ERROR_FILE_EXISTS) break;
    }
    return {};
}
void SavePb(const std::shared_ptr<CaptureState>& state, ComPtr<BufferedStream> buffer, Clip clip, Options options) {
    std::string error;
    std::string saved;
    try {
        const HRESULT flushed = buffer->Finish();
        if (FAILED(flushed)) {
            error = "could not write PB recording; partial file retained at " + Utf8(clip.path);
        } else if (clip.target.empty()) {
            error = "could not name PB recording; retained at " + Utf8(clip.path);
        } else {
            const size_t dot = clip.target.find_last_of(L'.');
            std::wstring original = MoveUnique(clip.path, clip.target.substr(0, dot), clip.target.substr(dot));
            if (original.empty()) {
                error = "could not save PB; the temporary recording was retained at " + Utf8(clip.path);
            } else {
                saved = Utf8(original);
                if (options.mp4) FixMp4Headers(original, options, false);
                // A recording already an MP4 that is within the cap needs no second file.
                if (options.reencode && (!options.mp4 || !FitsAsIs(FileBytes(original), options.maxBytes))) {
                    WIN32_FILE_ATTRIBUTE_DATA savedTimes{};
                    const bool haveTimes =
                        GetFileAttributesExW(original.c_str(), GetFileExInfoStandard, &savedTimes) != FALSE;
                    try {
                        std::wstring made;
                        const bool fits = ReencodeToMp4(original, options, made);
                        const std::wstring stem = original.substr(0, original.find_last_of(L'.'));
                        // With the original deleted the MP4 takes its name; kept beside it, " (re-encoded)" tells them apart.
                        const bool remove = options.deleteOriginal && fits && DeleteFileW(original.c_str());
                        const std::wstring result = MoveUnique(made, remove ? stem : stem + L" (re-encoded)", L".mp4");
                        if (result.empty()) {
                            DeleteFileW(made.c_str());
                            error = "PB saved, but the re-encoded copy could not be named";
                        } else {
                            saved = Utf8(result);
                            if (!fits) error = "PB saved, but the re-encode could not get under the maximum file size";
                            else if (options.deleteOriginal && !remove)
                                error = "PB re-encoded, but the original could not be deleted: " + Utf8(original);
                        }
                    } catch (const Failure& failure) {
                        error = "PB saved at full size; could not re-encode it: " + failure.message;
                    }
                    // A kept original's dates stay the moment it was saved, whatever read it during the re-encode.
                    if (haveTimes) {
                        const HANDLE touch = CreateFileW(original.c_str(), FILE_WRITE_ATTRIBUTES,
                                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (touch != INVALID_HANDLE_VALUE) {
                            SetFileTime(touch, &savedTimes.ftCreationTime, nullptr, &savedTimes.ftLastWriteTime);
                            CloseHandle(touch);
                        }
                    }
                }
            }
        }
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "PB save ran out of memory";
    }
    {
        std::lock_guard lock(state->mutex);
        if (!error.empty()) state->error = error;
        if (!saved.empty()) state->saved = saved;
    }
    --state->saves;
}
}

int64_t CaptureClock() {
    LARGE_INTEGER counter{}, frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return counter.QuadPart / frequency.QuadPart * 10000000 +
           counter.QuadPart % frequency.QuadPart * 10000000 / frequency.QuadPart;
}

void CaptureWorker(const std::shared_ptr<CaptureState>& state) {
    Clip active;
    std::unique_ptr<Runtime> runtime;
    std::unique_ptr<Encoder> encoder;
    std::unique_ptr<WindowCapture> window;
    ComPtr<BufferedStream> buffer;
    Bytes held;
    bool spilling = false, haveHeld = false, newFrame = false;
    int64_t start = 0, retryAt = 0;
    FrameGrid grid;
    // Wakes the loop for the next slot; high resolution (Windows 10 1803+) so a slot is not up to a millisecond late.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    try {
        Require(timer != nullptr, "create recording timer");
        runtime = std::make_unique<Runtime>();
        window = std::make_unique<WindowCapture>(state->options);
        GameAudio audio;
        auto setReady = [&](bool ready) {
            std::lock_guard lock(state->mutex);
            state->ready = ready;
        };
        auto prepare = [&] {
            setReady(false);
            buffer.Attach(new BufferedStream(state->options.rawOutput ? 0 : state->options.bitrate / 4,
                                             state->options.rawOutput ? uint64_t{64} * 1024 * 1024 : 0));
            if (state->options.rawOutput) buffer->Accelerate();
            encoder = std::make_unique<Encoder>(state->options, buffer.Get(), 0);
            setReady(true);
        };
        auto dropRecording = [&] {
            encoder.reset();
            if (buffer) {
                Check(buffer->Discard(), "discard temporary recording");
                buffer.Reset();
            }
            haveHeld = false;
        };
        auto writeFrame = [&](const Bytes& pixels, int64_t time, int64_t duration) {
            if (state->rawFrameSink)
                Require(state->rawFrameSink(pixels.data(), pixels.size()), "write raw reference video frame");
            encoder->Frame(pixels, time, duration);
        };
        // The GPU-to-CPU readback, done once per slot that has a new frame rather than for every frame Windows sends.
        auto readBack = [&] {
            held = window->Pixels(encoder->FullRange(), encoder->TenBit());
            // Only if the graphics card could not output P010: widen once per new frame, not for every repeated slot.
            if (encoder->TenBit() && held.size() == static_cast<size_t>(state->options.width) * state->options.height * 3 / 2)
                held = WidenTo10Bit(held, encoder->FullRange());
            haveHeld = true;
            newFrame = false;
        };
        // Settings that came in during an attempt wait for it to end; true when the capture itself has to be rebuilt.
        auto applyPending = [&] {
            std::optional<Options> next;
            bool rebuild = false;
            {
                std::lock_guard lock(state->mutex);
                if (!state->pending || !state->commands.empty()) return false;
                next.swap(state->pending);
                const Options& old = state->options;
                rebuild = old.window != next->window || old.width != next->width || old.height != next->height ||
                          old.fps != next->fps || old.border != next->border;
                state->ready = false;
                state->options = *next;
            }
            dropRecording();
            return rebuild;
        };
        // A game resolution change or a failed rebuild leaves no window capture; it is retried every 10 seconds.
        auto rebuildWindow = [&] {
            setReady(false);
            window.reset();
            try {
                window = std::make_unique<WindowCapture>(state->options);
            } catch (const Failure& failure) {
                std::lock_guard lock(state->mutex);
                state->error = failure.message + " (retrying)";
                retryAt = CaptureClock() + 100000000;
            }
        };
        prepare();
        while (!state->stop) {
            const int64_t loopStart = CaptureClock();
            std::deque<Command> commands;
            {
                std::lock_guard lock(state->mutex);
                commands.swap(state->commands);
            }
            for (const auto& command : commands) {
                if (command.kind == Command::Begin) {
                    if (active.id) dropRecording();
                    if (!encoder && window) prepare();
                    if (!encoder || !window || CaptureClock() - command.at >= 2000000) {
                        std::lock_guard lock(state->mutex);
                        state->error = "Recorder initialized too late; this attempt was not recorded";
                        active = {};
                        continue;
                    }
                    active = command.clip;
                    spilling = haveHeld = false;
                    start = command.at;
                    grid.Reset(state->options.fps, 0);
                    encoder->Start(start);
                    if (state->options.rawOutput) {
                        Check(buffer->Spill(active.path), "create raw recording");
                        spilling = true;
                    }
                    std::lock_guard lock(state->mutex);
                    state->recording = true;
                } else if (command.kind == Command::Finish) {
                    if (!encoder || active.id != command.clip.id) continue;
                    if (command.pb && !haveHeld) {
                        std::lock_guard lock(state->mutex);
                        state->error = "The game drew no frames during the attempt; the PB was not saved";
                    } else if (command.pb) {
                        // The last frame is held until the attempt ends, on the same grid as the rest.
                        if (newFrame && window && window->latest) readBack();
                        const int64_t end = command.at - start;
                        do {
                            writeFrame(held, grid.Time(), grid.Duration());
                            ++grid.slot;
                        } while (grid.Time() < end);
                        buffer->Accelerate();
                        encoder->Finish();
                        encoder.reset();
                        Check(buffer->Spill(active.path), "create PB recording");
                        ++state->saves;
                        try {
                            std::thread(SavePb, state, buffer, command.clip, state->options).detach();
                        } catch (const std::system_error&) {
                            {
                                std::lock_guard lock(state->mutex);
                                state->error = "Could not start background PB save; recording may pause while it saves";
                            }
                            SavePb(state, buffer, command.clip, state->options);
                        }
                        buffer.Reset();
                    }
                    dropRecording();
                    active = {};
                    std::lock_guard lock(state->mutex);
                    state->recording = state->ready = false;
                }
            }
            if (window && window->resized && active.id) {
                dropRecording();
                active = {};
                std::lock_guard lock(state->mutex);
                state->recording = false;
                state->error = "The game resolution changed during the attempt; it was not recorded";
            }
            if (!active.id) {
                const bool changed = applyPending();
                if (changed || (window && window->resized) || (!window && CaptureClock() >= retryAt)) rebuildWindow();
                if (!encoder && window && !state->stop) prepare();
                else if (encoder && window) setReady(true);
            }
            if (window && window->Poll()) newFrame = true;
            for (auto& chunk : audio.Poll()) if (active.id) encoder->Audio(std::move(chunk));
            if (active.id && window) {
                const int64_t now = CaptureClock();
                MEMORYSTATUSEX memory{};
                memory.dwLength = sizeof memory;
                Require(GlobalMemoryStatusEx(&memory) != FALSE, "could not inspect system memory");
                Require(!MemoryExhausted(memory.dwMemoryLoad), "recording stopped because system memory reached 95%");
                Check(buffer->Status(), "write temporary recording");
                if (!spilling && ShouldSpill(memory.dwMemoryLoad, now - start, state->options.spillSeconds)) {
                    Check(buffer->Spill(active.path), "create temporary recording");
                    spilling = true;
                }
                // Constant frame rate: the frame rate is a ceiling, so a slot goes in every interval and shows the newest
                // frame drawn before it (a frame the game has not redrawn repeats). Slots never run ahead of the clock.
                // A slot with no new frame yet waits up to half an interval for one: a game drawing at the recording rate
                // has frames landing right at slot boundaries, and would otherwise alternate repeated and skipped frames.
                const int64_t elapsed = now - start;
                if (!haveHeld && window->latest && elapsed >= grid.Time()) readBack();
                if (haveHeld) {
                    while (elapsed >= grid.At(grid.slot + 1)) {
                        writeFrame(held, grid.Time(), grid.Duration());
                        ++grid.slot;
                    }
                    const bool fresh = newFrame && window->latest;
                    if (elapsed >= grid.Time() && (fresh || elapsed >= grid.Time() + grid.Duration() / 2)) {
                        if (fresh) readBack();
                        writeFrame(held, grid.Time(), grid.Duration());
                        ++grid.slot;
                    }
                }
                Require(window->latest || elapsed < 20000000, "game-window capture produced no frames");
                Require(CaptureClock() - loopStart < 30000000,
                        "recording cannot keep up; lower the resolution, frame rate or video bitrate");
            }
            // Sleep until Windows sends a frame or the slot (or its wait for a frame) is due; at most 5 ms, for audio
            // (a 20 ms buffer) and commands.
            int64_t wait = 50000;
            if (active.id && window && haveHeld) {
                const int64_t due = grid.Time() + (CaptureClock() - start >= grid.Time() ? grid.Duration() / 2 : 0);
                wait = std::min(wait, start + due - CaptureClock());
            }
            if (wait > 0) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait;
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                const HANDLE wake[2] = {timer, window ? window->arrived->event : timer};
                WaitForMultipleObjects(window ? 2 : 1, wake, FALSE, 100);
            }
        }
    } catch (const Failure& failure) {
        std::lock_guard lock(state->mutex);
        state->error = failure.message;
    } catch (const std::bad_alloc&) {
        std::lock_guard lock(state->mutex);
        state->error = "Recording ran out of memory";
    }
    encoder.reset();
    if (timer) CloseHandle(timer);
    // Cleanup is also run on plugin errors/unload, not just its OnDisabled callback.
    {
        std::lock_guard lock(state->mutex);
        state->ready = state->recording = false;
    }
    if (buffer) {
        const HRESULT discarded = buffer->Discard();
        if (FAILED(discarded)) {
            std::lock_guard lock(state->mutex);
            state->error += "; could not delete temporary recording";
        }
    }
    state->finished = true;
}
}
