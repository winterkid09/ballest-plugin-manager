#include "overlay_window.hpp"

#include <condition_variable>
#include <cstring>
#include <mutex>
#include <system_error>
#include <thread>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace overlaywindow {
namespace {
constexpr wchar_t kClass[] = L"BallestPluginManagerInputOverlay";

struct Wanted {
    std::shared_ptr<const Image> image;
    int x = 0, y = 0;
    bool operator==(const Wanted&) const = default;
};
// Shared with the thread, which may outlive the rest when the game closes.
struct Shared {
    std::mutex mutex;
    std::condition_variable changed;
    Wanted wanted;
    uint64_t version = 0;
    bool stop = false;
};
std::shared_ptr<Shared> gShared;
bool gDown = false;

BITMAPINFO Info(int width, int height) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;          // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    return info;
}

LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(window, message, w, l);
}

HWND Make() {
    HINSTANCE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Proc), &self);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = Proc;
    cls.hInstance = self;
    cls.lpszClassName = kClass;
    if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    // Not owned by or a child of the game's window: only that window's own surface is captured.
    HWND window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                  kClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, self, nullptr);
    if (window) SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE);       // best effort: Windows 10 2004 and later
    return window;
}

// The picture's own drawing surface, kept while the size stays.
struct Surface {
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ before = nullptr;
    void* bits = nullptr;
    int width = 0, height = 0;
    bool Fit(int w, int h) {
        if (bits && w == width && h == height) return true;
        Drop();
        const BITMAPINFO info = Info(w, h);
        dc = CreateCompatibleDC(nullptr);
        bitmap = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (!bitmap || !bits) {
            Drop();
            return false;
        }
        before = SelectObject(dc, bitmap);
        width = w, height = h;
        return true;
    }
    void Drop() {
        if (before) SelectObject(dc, before);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        *this = {};
    }
};

void Run(std::shared_ptr<Shared> shared) {
    HWND window = nullptr;
    Surface surface;
    bool shown = false;
    uint64_t seen = 0;
    for (;;) {
        Wanted now;
        {
            std::unique_lock lock(shared->mutex);
            // (now and then without a change too: Windows' messages for the window are taken, and it goes back on top)
            shared->changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return shared->stop || shared->version != seen; });
            if (shared->stop) break;
            seen = shared->version;
            now = shared->wanted;
        }
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        if (!now.image) {
            if (window && shown) ShowWindow(window, SW_HIDE);
            shown = false;
            continue;
        }
        if (!window && !(window = Make())) continue;
        const Image& image = *now.image;
        if (!surface.Fit(image.width, image.height)) continue;
        std::memcpy(surface.bits, image.pixels.data(), image.pixels.size() * 4);
        POINT to{now.x, now.y}, from{0, 0};
        SIZE size{image.width, image.height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &to, &size, surface.dc, &from, 0, &blend, ULW_ALPHA);
        if (!shown) ShowWindow(window, SW_SHOWNOACTIVATE);
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        shown = true;
    }
    if (window) DestroyWindow(window);
    surface.Drop();
}
}

void Show(std::shared_ptr<const Image> image, int x, int y) {
    if (gDown || (!gShared && !image)) return;
    if (image && (image->width <= 0 || image->height <= 0 ||
                  image->pixels.size() != static_cast<size_t>(image->width) * static_cast<size_t>(image->height)))
        image = nullptr;
    if (!gShared) {
        auto shared = std::make_shared<Shared>();
        try {
            std::thread(Run, shared).detach();
        } catch (const std::system_error&) {
            gDown = true;
            return;
        }
        gShared = std::move(shared);
    }
    Wanted wanted{std::move(image), x, y};
    if (!wanted.image) wanted.x = wanted.y = 0;
    {
        std::lock_guard lock(gShared->mutex);
        if (gShared->wanted == wanted) return;
        gShared->wanted = std::move(wanted);
        ++gShared->version;
    }
    gShared->changed.notify_one();
}

void Shutdown() {
    gDown = true;
    if (!gShared) return;
    {
        std::lock_guard lock(gShared->mutex);
        gShared->stop = true;
    }
    gShared->changed.notify_one();
    gShared.reset();
}
}
