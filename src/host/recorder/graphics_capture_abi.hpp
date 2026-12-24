#pragma once
// Hand-written declarations of the Windows.Graphics.Capture WinRT ABI, used because llvm-mingw does not ship the
// projection headers. New interfaces must be opt-in via QueryInterface. The core Session and FramePool vtable
// layouts are stable across Windows versions.

#include <windows.h>
#include <hstring.h>
#include <inspectable.h>

#include <cstdint>

namespace recording::winrt_abi {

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
// Windows 11 24H2's IGraphicsCaptureSession5: the shortest time between frames, in 100 ns (a TimeSpan).
struct CaptureSessionInterval : IInspectable {
    static constexpr GUID iid{0x67c0ea62, 0x1f85, 0x5061, {0x92, 0x5a, 0x23, 0x9b, 0xe0, 0xac, 0x09, 0xcb}};
    virtual HRESULT STDMETHODCALLTYPE GetMinUpdateInterval(int64_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMinUpdateInterval(int64_t) = 0;
};
// Windows 11's IGraphicsCaptureSession3: whether Windows draws its coloured border around the captured window.
struct CaptureSessionBorder : IInspectable {
    static constexpr GUID iid{0xf2cdd966, 0x22ae, 0x5ea1, {0x95, 0x96, 0x3a, 0x28, 0x93, 0x44, 0xc3, 0xbe}};
    virtual HRESULT STDMETHODCALLTYPE GetIsBorderRequired(boolean*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsBorderRequired(boolean) = 0;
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
struct SurfaceAccess : IUnknown {
    static constexpr GUID iid{0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
    virtual HRESULT STDMETHODCALLTYPE Interface(REFIID, void**) = 0;
};
struct Closable : IInspectable {
    static constexpr GUID iid{0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

}  // namespace recording::winrt_abi
