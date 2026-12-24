#include "status_window.hpp"
#include "history.hpp"
#include "../input.hpp"
#include "../placement.hpp"

#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace statuswindow {
namespace {

constexpr wchar_t kClass[] = L"BallestPluginManagerRecorderStatus";
constexpr double kShadowAlpha = 0.85;
constexpr uint32_t kBarelyThere = 0x01000000;       // Windows lets clicks through where a layered window is fully clear

struct Image {
    int width = 0, height = 0;
    int iconLeft = 0;                       // where the icon starts in it
    std::vector<uint32_t> pixels;           // premultiplied BGRA
};
struct Mask {
    int width = 0, height = 0;
    std::vector<uint8_t> coverage;
};
// What the image on screen was made from.
struct Source {
    const unsigned char* png = nullptr;
    std::size_t pngSize = 0;
    std::string text;
    int iconPx = 0, fontPx = 0, gapPx = 0, maxTextPx = 0;
    bool textLeft = false;
    bool operator==(const Source& o) const {
        return png == o.png && pngSize == o.pngSize && text == o.text && iconPx == o.iconPx && fontPx == o.fontPx &&
               gapPx == o.gapPx && maxTextPx == o.maxTextPx && textLeft == o.textLeft;
    }
};

HWND gWindow = nullptr;
bool gShown = false, gHaveImage = false;
Source gSource;
Image gImage;
POINT gAt{};
bool gTakesClicks = false, gDragging = false;
POINT gGrabbedAt{};                         // the pointer on the icon's middle, when it was picked up
std::vector<uint32_t> gIcon;                // the decoded picture, at gIconPx x gIconPx
const unsigned char* gIconPng = nullptr;
int gIconPx = 0;

template <class T>
void Release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCHITTEST) return gTakesClicks ? HTCLIENT : HTTRANSPARENT;
    if (message == WM_LBUTTONDOWN) SetCapture(window);      // a fast drag leaves the window behind for a frame
    if (message == WM_LBUTTONUP) ReleaseCapture();
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(window, message, w, l);
}

bool EnsureWindow() {
    if (gWindow) return true;
    HINSTANCE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Proc), &self);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = Proc;
    cls.hInstance = self;
    cls.lpszClassName = kClass;
    cls.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_SIZEALL));
    if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    // Not owned by or a child of the game window: only that window's own surface is captured.
    gWindow = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                              kClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, self, nullptr);
    if (!gWindow) return false;
    SetWindowDisplayAffinity(gWindow, WDA_EXCLUDEFROMCAPTURE);   // best effort: Windows 10 2004 and later
    return true;
}

// Clicks land on it, or go through to the game.
void TakeClicks(bool on) {
    if (gTakesClicks == on || !gWindow) return;
    gTakesClicks = on;
    const LONG_PTR style = GetWindowLongPtrW(gWindow, GWL_EXSTYLE);
    SetWindowLongPtrW(gWindow, GWL_EXSTYLE, on ? style & ~WS_EX_TRANSPARENT : style | WS_EX_TRANSPARENT);
}

void Hide() {
    if (gWindow && gShown) ShowWindow(gWindow, SW_HIDE);
    gShown = false;
}

// A PNG scaled to px x px, as premultiplied BGRA.
bool DecodeIcon(const unsigned char* png, std::size_t size, int px, std::vector<uint32_t>& out) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    bool ok = false;
    out.assign(static_cast<std::size_t>(px) * px, 0);
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(png), static_cast<DWORD>(size))) &&
        SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                        WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
        SUCCEEDED(scaler->Initialize(converter, static_cast<UINT>(px), static_cast<UINT>(px),
                                     WICBitmapInterpolationModeFant)))
        ok = SUCCEEDED(scaler->CopyPixels(nullptr, static_cast<UINT>(px) * 4, static_cast<UINT>(out.size() * 4),
                                          reinterpret_cast<BYTE*>(out.data())));
    Release(scaler);
    Release(converter);
    Release(frame);
    Release(decoder);
    Release(stream);
    Release(factory);
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}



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

// White text on black, gray-scale anti-aliased, read back as how much of each pixel the glyphs cover.
Mask RenderText(const std::wstring& text, int fontPx, int maxWidth) {
    Mask mask;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return mask;
    HFONT font = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SIZE extent{};
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &extent);
    const int width = std::clamp(static_cast<int>(extent.cx), 1, std::max(maxWidth, 1));
    const int height = std::max(static_cast<int>(extent.cy), 1);
    BITMAPINFO info = Info(width, height);
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap && bits) {
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        std::memset(bits, 0, static_cast<std::size_t>(width) * height * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT area{0, 0, width, height};
        DrawTextW(dc, text.c_str(), -1, &area, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        GdiFlush();
        mask.width = width;
        mask.height = height;
        mask.coverage.resize(static_cast<std::size_t>(width) * height);
        const auto* pixels = static_cast<const uint32_t*>(bits);
        for (std::size_t i = 0; i < mask.coverage.size(); ++i) {
            const uint32_t p = pixels[i];
            mask.coverage[i] = static_cast<uint8_t>(std::max({p & 0xff, (p >> 8) & 0xff, (p >> 16) & 0xff}));
        }
        SelectObject(dc, oldBitmap);
    }
    if (bitmap) DeleteObject(bitmap);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    return mask;
}

// The icon and, right or left of it, the text, white with a soft black shadow, centred on the icon's height.
Image Compose(const std::vector<uint32_t>& icon, int iconPx, int gapPx, const Mask& text, int shadowPx, bool textLeft) {
    Image image;
    const bool hasText = text.width > 0;
    image.width = iconPx + (hasText ? gapPx + text.width + shadowPx : 0);
    image.height = std::max(iconPx, hasText ? text.height + shadowPx : 0);
    image.pixels.assign(static_cast<std::size_t>(image.width) * image.height, kBarelyThere);
    image.iconLeft = hasText && textLeft ? text.width + shadowPx + gapPx : 0;
    const int iconTop = (image.height - iconPx) / 2;
    for (int y = 0; y < iconPx; ++y)
        for (int x = 0; x < iconPx; ++x)
            if (const uint32_t pixel = icon[static_cast<std::size_t>(y) * iconPx + x]; pixel >> 24)
                image.pixels[static_cast<std::size_t>(iconTop + y) * image.width + image.iconLeft + x] = pixel;
    if (!hasText) return image;
    const int left = textLeft ? 0 : iconPx + gapPx, top = std::max(0, (image.height - shadowPx - text.height) / 2);
    const auto at = [&](int x, int y) -> double {
        return x < 0 || y < 0 || x >= text.width || y >= text.height
                   ? 0.0
                   : text.coverage[static_cast<std::size_t>(y) * text.width + x] / 255.0;
    };
    for (int y = 0; y < text.height + shadowPx; ++y)
        for (int x = 0; x < text.width + shadowPx; ++x) {
            const double glyph = at(x, y), shadow = at(x - shadowPx, y - shadowPx) * kShadowAlpha;
            const double alpha = glyph + shadow * (1 - glyph);       // white over black, premultiplied: colour = glyph
            const auto a = static_cast<uint32_t>(std::lround(alpha * 255)), c = static_cast<uint32_t>(std::lround(glyph * 255));
            image.pixels[static_cast<std::size_t>(top + y) * image.width + left + x] =
                std::max((a << 24) | (c << 16) | (c << 8) | c, kBarelyThere);
        }
    return image;
}

void Present(int x, int y) {
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info = Info(gImage.width, gImage.height);
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (memory && bitmap && bits) {
        std::memcpy(bits, gImage.pixels.data(), gImage.pixels.size() * 4);
        HGDIOBJ old = SelectObject(memory, bitmap);
        POINT to{x, y}, from{0, 0};
        SIZE size{gImage.width, gImage.height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(gWindow, screen, &to, &size, memory, &from, 0, &blend, ULW_ALPHA);
        SelectObject(memory, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    gAt = {x, y};
}

int Pixels(double units, double scale, int least) { return std::max(least, static_cast<int>(std::lround(units * scale))); }

}  // namespace

void Update(const View& view, const Layout& layout) {
    RECT client{};
    POINT origin{0, 0};
    const bool usable = view.visible && view.png && view.scale > 0 && view.game && IsWindow(view.game) &&
                        IsWindowVisible(view.game) && !IsIconic(view.game) && GetClientRect(view.game, &client) &&
                        client.right > 0 && client.bottom > 0 && ClientToScreen(view.game, &origin);
    if (!usable) {
        Hide();
        return;
    }
    if (!EnsureWindow()) return;
    Source source;
    source.png = view.png;
    source.pngSize = view.pngSize;
    source.text = view.text;
    source.iconPx = Pixels(layout.iconSize, view.scale, 8);
    source.fontPx = Pixels(layout.textSize, view.scale, 6);
    source.gapPx = Pixels(layout.gap, view.scale, 0);
    // Until it is dragged: the icon's bottom edge bottomOffset above the bottom of the game's client area.
    const double half = source.iconPx / 2.0;
    const double centerX = view.place.set ? view.place.x * client.right : Pixels(layout.marginLeft, view.scale, 0) + half;
    const double centerY = view.place.set ? view.place.y * client.bottom : client.bottom - Pixels(layout.bottomOffset, view.scale, 0) - half;
    const placement::StatusSpot spot = placement::PlaceStatus(centerX, centerY, client.right, client.bottom, source.iconPx, source.gapPx);
    source.textLeft = spot.textLeft;
    // In steps, or dragging it would draw the text anew for every pixel: it only matters to a text that doesn't fit.
    source.maxTextPx = std::max(16, static_cast<int>(spot.textRoom) / 64 * 64 - std::max(1, source.fontPx / 14));
    bool changed = !gHaveImage || !(source == gSource);
    if (changed) {
        if (gIconPng != view.png || gIconPx != source.iconPx || gIcon.empty()) {
            gIconPng = nullptr;
            if (!DecodeIcon(view.png, view.pngSize, source.iconPx, gIcon)) {
                Hide();
                return;
            }
            gIconPng = view.png;
            gIconPx = source.iconPx;
        }
        const std::wstring text = recording::history::Wide(view.text);
        const Mask mask = text.empty() ? Mask{} : RenderText(text, source.fontPx, source.maxTextPx);
        gImage = Compose(gIcon, source.iconPx, source.gapPx, mask, std::max(1, source.fontPx / 14), source.textLeft);
        gSource = source;
        gHaveImage = true;
    }
    // The icon stays where it is; the text grows to its side, and a taller one around it.
    const int x = origin.x + static_cast<int>(std::lround(spot.iconX)) - gImage.iconLeft;
    const int y = origin.y + static_cast<int>(std::lround(spot.iconY)) - (gImage.height - source.iconPx) / 2;
    if (!gShown) {
        ShowWindow(gWindow, SW_SHOWNOACTIVATE);
        gShown = true;
        changed = true;
    }
    if (changed || x != gAt.x || y != gAt.y) Present(x, y);
    SetWindowPos(gWindow, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

Grab Drag(bool allowed, HWND game, Place& place) {
    POINT mouse{}, origin{0, 0};
    RECT client{};
    allowed = allowed && gWindow && gShown && gHaveImage && GetCursorPos(&mouse) && GetClientRect(game, &client) &&
              client.right > 0 && client.bottom > 0 && ClientToScreen(game, &origin);
    const RECT on{gAt.x, gAt.y, gAt.x + gImage.width, gAt.y + gImage.height};
    const bool over = allowed && PtInRect(&on, mouse);
    input::Cover(over);
    const bool held = allowed && input::CoverHeld() && (over || gDragging);
    TakeClicks(over || held);
    if (!held) {
        const bool dropped = gDragging;
        gDragging = false;
        return dropped ? Grab::Dropped : Grab::None;
    }
    const double half = gSource.iconPx / 2.0;
    if (!gDragging) {
        gDragging = true;
        gGrabbedAt = {mouse.x - gAt.x - gImage.iconLeft - static_cast<LONG>(half), mouse.y - gAt.y - gImage.height / 2};
    }
    const placement::StatusSpot spot = placement::PlaceStatus(mouse.x - gGrabbedAt.x - origin.x, mouse.y - gGrabbedAt.y - origin.y,
                                                              client.right, client.bottom, gSource.iconPx, 0);
    place = {true, (spot.iconX + half) / client.right, (spot.iconY + half) / client.bottom};
    return Grab::Held;
}

void Shutdown() {
    input::Cover(false);
    if (!gWindow) return;
    if (GetWindowThreadProcessId(gWindow, nullptr) == GetCurrentThreadId()) DestroyWindow(gWindow);
    else ShowWindow(gWindow, SW_HIDE);          // another thread cannot destroy it
    gWindow = nullptr;
    gShown = gHaveImage = gTakesClicks = gDragging = false;
}


}
