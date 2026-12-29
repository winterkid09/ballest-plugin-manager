#pragma once

#include "capture_format_utils.hpp"
#include "graphics_capture_abi.hpp"
#include "native_capture.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace recording {
namespace detail {

// Sets an auto-reset event whenever Windows has a new frame, so the recorder sleeps until there is work.
class FrameSignal final : public recording::winrt_abi::FramePoolHandler, public IAgileObject {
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
        if (iid == __uuidof(IUnknown) || iid == recording::winrt_abi::FramePoolHandler::iid)
            *out = static_cast<recording::winrt_abi::FramePoolHandler*>(this);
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

}  // namespace detail

// Captures the game window with Windows.Graphics.Capture and scales the newest frame on the GPU to the recording's
// size, as NV12 or P010. Throws Failure when any step of setting it up fails.
class WindowCapture {
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;

public:
    explicit WindowCapture(const Options& settings);
    ~WindowCapture();

    // Takes in the frames the game has drawn since the last call and copies the newest into `latest`; true if there
    // was one. A frame of another size sets `resized` instead: the caller rebuilds the capture.
    bool Poll();
    // NV12, or P010 when `tenBit` and the graphics card can output it; the caller widens NV12 otherwise.
    // Written into `pixels`, reusing its memory, so a frame is never held twice.
    void Pixels(bool fullRange, bool tenBit, Bytes& pixels);

    ComPtr<ID3D11Texture2D> latest;
    ComPtr<detail::FrameSignal> arrived;  // its `event` is set when a frame arrives; the worker sleeps on it
    recording::winrt_abi::Size source{};
    int64_t latestAt = 0;                 // when `latest` came on screen, by CaptureClock (0: Windows did not say)
    bool resized = false;

private:
    // A scaled picture in one format: the GPU output, its view, and the CPU readback copy.
    struct Target {
        ComPtr<ID3D11Texture2D> output, staging;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        size_t bytesPerSample = 1;
    };

    void SetYuvRange();
    void MakeTarget(Target& target, DXGI_FORMAT format, size_t bytesPerSample, const char* failure);

    // The constructor's steps, in the order it runs them.
    void CreateDevice();
    void CreateWinRtDevice();
    ComPtr<recording::winrt_abi::CaptureItem> CreateCaptureItem();
    void CreateFramePool(recording::winrt_abi::CaptureItem* item);
    void CreateVideoProcessor();
    void MakeTargets();
    void ConfigureVideoProcessor();
    void ConfigureSession();

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<recording::winrt_abi::FramePool> pool;
    ComPtr<recording::winrt_abi::CaptureSession> session;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoProcessorInputView> inputView;
    Target nv12, p010;  // p010.output stays empty when the graphics card cannot output P010
    ComPtr<IInspectable> winDevice;
    int64_t arrivedToken = 0;
    Options options;
    bool fullRange_ = false;  // the YUV range frames are converted to (BT.709 either way)
};

}
