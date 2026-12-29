#include "window_capture.hpp"
#include "capture_check.hpp"
#include "../log.hpp"

#include <roapi.h>
#include <winstring.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace recording {
namespace {
using Microsoft::WRL::ComPtr;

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
    ComPtr<recording::winrt_abi::Closable> close;
    if (object && SUCCEEDED(object->QueryInterface(recording::winrt_abi::Closable::iid,
                                                   reinterpret_cast<void**>(close.GetAddressOf()))))
        close->Close();
}
}  // namespace

WindowCapture::WindowCapture(const Options& settings) : options(settings) {
    CreateDevice();
    CreateWinRtDevice();
    auto item = CreateCaptureItem();
    CreateFramePool(item.Get());
    CreateVideoProcessor();
    MakeTargets();
    ConfigureVideoProcessor();
    ConfigureSession();
}

WindowCapture::~WindowCapture() {
    if (arrivedToken) pool->RemoveArrived(arrivedToken);
    Close(session);
    Close(pool);
}

void WindowCapture::SetYuvRange() {
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{};
    yuv.YCbCr_Matrix = 1;
    yuv.Nominal_Range = fullRange_ ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext->VideoProcessorSetOutputColorSpace(processor.Get(), &yuv);
}

void WindowCapture::MakeTarget(Target& target, DXGI_FORMAT format, size_t bytesPerSample, const char* failure) {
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

void WindowCapture::CreateDevice() {
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                           nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "create recording GPU device");
}

void WindowCapture::CreateWinRtDevice() {
    ComPtr<IDXGIDevice> dxgi;
    Check(device.As(&dxgi), "get capture DXGI device");
    using CreateDevice = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);
    auto create = reinterpret_cast<CreateDevice>(GetProcAddress(GetModuleHandleW(L"d3d11.dll"),
                                                "CreateDirect3D11DeviceFromDXGIDevice"));
    Require(create != nullptr, "Windows window capture is not supported on this Windows version");
    Check(create(dxgi.Get(), &winDevice), "create WinRT GPU device");
}

ComPtr<recording::winrt_abi::CaptureItem> WindowCapture::CreateCaptureItem() {
    ComPtr<recording::winrt_abi::CaptureItem> item;
    auto interop = Factory<recording::winrt_abi::ItemInterop>(L"Windows.Graphics.Capture.GraphicsCaptureItem");
    Check(interop->ForWindow(options.window, recording::winrt_abi::CaptureItem::iid,
                            reinterpret_cast<void**>(item.GetAddressOf())), "capture the game window");
    Check(item->GetSize(&source), "get game capture size");
    Require(source.width > 0 && source.height > 0, "the game window has no capture surface");
    return item;
}

void WindowCapture::CreateFramePool(recording::winrt_abi::CaptureItem* item) {
    auto factory = Factory<recording::winrt_abi::PoolFactory>(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
    Check(factory->Create(winDevice.Get(), 87 /* BGRA8 */, 3, source, &pool), "create window frame pool");
    arrived.Attach(new detail::FrameSignal());
    Require(arrived->event != nullptr, "create game frame event");
    Check(pool->AddArrived(static_cast<recording::winrt_abi::FramePoolHandler*>(arrived.Get()), &arrivedToken),
          "watch for game frames");
    Check(pool->Session(item, &session), "create window capture session");
}

void WindowCapture::CreateVideoProcessor() {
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
}

void WindowCapture::MakeTargets() {
    MakeTarget(nv12, DXGI_FORMAT_NV12, 1, "create scaled video surface");
    UINT p010Support = 0;
    if (SUCCEEDED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_P010, &p010Support)) &&
        (p010Support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
        MakeTarget(p010, DXGI_FORMAT_P010, 2, "create scaled 10-bit video surface");
}

void WindowCapture::ConfigureVideoProcessor() {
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
}

void WindowCapture::ConfigureSession() {
    char sizes[120];
    std::snprintf(sizes, sizeof sizes, "Capturing the %ldx%ld game window, recorded at %ux%u", static_cast<long>(source.width),
                  static_cast<long>(source.height), options.width, options.height);
    hostlog::Write("info", "recorder", sizes);
    {
        // Windows delivers at most 60 frames a second unless asked for more (24H2+; older versions stay at 60).
        // Half a recording interval, so every slot has a frame drawn shortly before it. It is only a ceiling:
        // frames still come only when the game draws, so a game capped at the recording rate costs nothing extra.
        ComPtr<recording::winrt_abi::CaptureSessionInterval> interval;
        if (SUCCEEDED(session->QueryInterface(recording::winrt_abi::CaptureSessionInterval::iid,
                                              reinterpret_cast<void**>(interval.GetAddressOf())))) {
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
    {
        // Windows 11 outlines a captured window in its accent colour unless told not to (older versions draw none).
        ComPtr<recording::winrt_abi::CaptureSessionBorder> border;
        if (SUCCEEDED(session->QueryInterface(recording::winrt_abi::CaptureSessionBorder::iid,
                                              reinterpret_cast<void**>(border.GetAddressOf())))) {
            const HRESULT hr = border->SetIsBorderRequired(FALSE);
            if (FAILED(hr)) {
                char message[100];
                std::snprintf(message, sizeof message, "Windows would not hide the capture border (0x%08lx)", static_cast<unsigned long>(hr));
                hostlog::Write("warn", "recorder", message);
            }
        }
    }
    Check(session->Start(), "start game-window capture");
}

bool WindowCapture::Poll() {
    ComPtr<recording::winrt_abi::CaptureFrame> newest;
    for (;;) {
        ComPtr<recording::winrt_abi::CaptureFrame> frame;
        Check(pool->Next(&frame), "read game capture frame");
        if (!frame) break;
        recording::winrt_abi::Size size{};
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
    ComPtr<recording::winrt_abi::SurfaceAccess> access;
    Check(newest->Surface(&surface), "read captured GPU surface");
    Check(surface->QueryInterface(recording::winrt_abi::SurfaceAccess::iid,
                                  reinterpret_cast<void**>(access.GetAddressOf())),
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
    if (FAILED(newest->Time(&latestAt))) latestAt = 0;
    Close(newest);
    return true;
}

void WindowCapture::Pixels(bool fullRange, bool tenBit, Bytes& pixels) {
    Require(latest != nullptr, "no game-window frame was captured");
    if (fullRange != fullRange_) {
        fullRange_ = fullRange;
        SetYuvRange();
    }
    const Target& target = tenBit && p010.output ? p010 : nv12;
    if (!inputView) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        Check(video->CreateVideoProcessorInputView(latest.Get(), enumerator.Get(), &view, &inputView),
              "create video input view");
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();
    Check(videoContext->VideoProcessorBlt(processor.Get(), target.view.Get(), 0, 1, &stream),
          "scale game frame to recording resolution");
    context->CopyResource(target.staging.Get(), target.output.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Check(context->Map(target.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read scaled video frame");
    const size_t rowBytes = static_cast<size_t>(options.width) * target.bytesPerSample;
    pixels.resize(rowBytes * options.height * 3 / 2);
    for (unsigned y = 0; y < options.height * 3 / 2; ++y)
        std::memcpy(pixels.data() + static_cast<size_t>(y) * rowBytes,
                    static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
    context->Unmap(target.staging.Get(), 0);
}

}
