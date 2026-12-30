#include "status_window.hpp"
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
constexpr double kLines = 0.6;                      // the opacity of the lines, as in the menu's header

struct Image {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;           // premultiplied BGRA
};
// What the image on screen was made from.
struct Source {
    const unsigned char* png = nullptr;
    std::shared_ptr<const recording::intro::Line> text;
    int heightPx = 0, iconPx = 0, padPx = 0, gapPx = 0, capPx = 0, chevronPx = 0, cornerPx = 0;
    int linesPx = 0, linePx = 0, lineGapPx = 0;     // the lines' length, how thick each is and what is between them
    bool operator==(const Source&) const = default;
};

HWND gWindow = nullptr;
bool gShown = false, gHaveImage = false;
Source gSource;
Image gImage;
POINT gAt{};
bool gTakesClicks = false, gPressed = false, gDragging = false;
POINT gPressedAt{}, gGrabbedAt{};           // the pointer when it was pressed: on the screen, and on the bar
std::vector<uint32_t> gIcon, gChevron;      // the decoded pictures, at gIconPx x gIconPx and so on
const unsigned char *gIconPng = nullptr, *gChevronPng = nullptr;
int gIconPx = 0, gChevronPx = 0;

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
    cls.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_HAND));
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

// The same, kept until another picture or size is asked for.
bool Decoded(const unsigned char* png, std::size_t size, int px, const unsigned char*& ofPng, int& ofPx, std::vector<uint32_t>& out) {
    if (ofPng == png && ofPx == px && !out.empty()) return true;
    ofPng = nullptr;
    if (!DecodeIcon(png, size, px, out)) return false;
    ofPng = png;
    ofPx = px;
    return true;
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

// `over` on top of what is there; both premultiplied BGRA.
void Blend(uint32_t& pixel, uint32_t over) {
    const uint32_t rest = 255 - (over >> 24);
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8)
        out |= std::min<uint32_t>(255, ((over >> shift) & 0xff) + (((pixel >> shift) & 0xff) * rest + 127) / 255) << shift;
    pixel = out;
}
uint32_t Grey(double colour, double alpha) {
    const auto a = static_cast<uint32_t>(std::lround(alpha * 255)), c = static_cast<uint32_t>(std::lround(colour * alpha * 255));
    return (a << 24) | (c << 16) | (c << 8) | c;
}

// How much of the pixel at x, y a box of width x height with round corners covers.
double Rounded(int x, int y, int width, int height, double radius) {
    const double dx = std::max({radius - (x + 0.5), x + 0.5 - (width - radius), 0.0});
    const double dy = std::max({radius - (y + 0.5), y + 0.5 - (height - radius), 0.0});
    return std::clamp(radius - std::hypot(dx, dy) + 0.5, 0.0, 1.0);
}

// The line's coverage around a point of it, averaged over a square `size` wide.
double Coverage(const recording::intro::Line& line, double x, double y, double size) {
    constexpr int kSteps = 4;
    double sum = 0;
    for (int j = 0; j < kSteps; ++j)
        for (int i = 0; i < kSteps; ++i) {
            const int sx = static_cast<int>(std::floor(x + size * (i + 0.5) / kSteps)), sy = static_cast<int>(std::floor(y + size * (j + 0.5) / kSteps));
            if (sx >= 0 && sy >= 0 && sx < static_cast<int>(line.width) && sy < static_cast<int>(line.height))
                sum += line.cover[static_cast<std::size_t>(sy) * line.width + static_cast<std::size_t>(sx)];
        }
    return sum / (255.0 * kSteps * kSteps);
}

void Paste(Image& image, const std::vector<uint32_t>& picture, int size, int left) {
    const int top = (image.height - size) / 2;
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
            if (top + y >= 0 && top + y < image.height && left + x < image.width)
                Blend(image.pixels[static_cast<std::size_t>(top + y) * image.width + left + x], picture[static_cast<std::size_t>(y) * size + x]);
}

// The dark box with the icon, the text and the chevron next to each other in it.
Image Compose(const Source& s) {
    Image image;
    const double shrink = s.text && s.text->cap > 0 ? s.text->cap / s.capPx : 0;        // the line's pixels per one here
    const int textWidth = shrink > 0 ? static_cast<int>(std::ceil(s.text->width / shrink)) : 0;
    // Each part, with the gap before it where something stands before it.
    const int left = s.padPx + s.iconPx + (s.iconPx && textWidth ? s.gapPx : 0), right = left + textWidth + s.linesPx;
    image.height = s.heightPx;
    image.width = right + (s.chevronPx ? s.gapPx + s.chevronPx : 0) + s.padPx;
    image.pixels.resize(static_cast<std::size_t>(image.width) * image.height);
    for (int y = 0; y < image.height; ++y)
        for (int x = 0; x < image.width; ++x)
            image.pixels[static_cast<std::size_t>(y) * image.width + x] =
                Grey(0, placement::kBar.opacity * Rounded(x, y, image.width, image.height, s.cornerPx));
    if (s.iconPx) Paste(image, gIcon, s.iconPx, s.padPx);
    const int first = (image.height - 2 * s.linePx - s.lineGapPx) / 2;
    for (int y = 0; s.linesPx && y < s.linePx; ++y)
        for (int x = left; x < right; ++x)
            for (const int line : {first + y, first + s.linePx + s.lineGapPx + y})
                Blend(image.pixels[static_cast<std::size_t>(line) * image.width + x], Grey(1, kLines));
    // The capitals in the middle of its height.
    const double baseline = (image.height + s.capPx) / 2.0;
    for (int y = 0; textWidth && y < image.height; ++y)
        for (int x = 0; x < textWidth; ++x)
            if (const double c = Coverage(*s.text, x * shrink, s.text->baseline + (y - baseline) * shrink, shrink); c > 0)
                Blend(image.pixels[static_cast<std::size_t>(y) * image.width + left + x], Grey(1, c));
    if (s.chevronPx) Paste(image, gChevron, s.chevronPx, image.width - s.padPx - s.chevronPx);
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

// What `view` comes to in pixels.
Source Sizes(const View& view) {
    const placement::Bar& bar = placement::kBar;
    Source source;
    source.png = view.png;
    source.text = view.text;
    source.heightPx = Pixels(bar.height, view.scale, 12);
    source.iconPx = view.png ? Pixels(bar.iconSize, view.scale, 8) : 0;
    source.padPx = Pixels(bar.padding, view.scale, 2);
    source.gapPx = Pixels(bar.gap, view.scale, 1);
    source.capPx = Pixels(bar.textSize, view.scale, 6);     // (the game's font: its capitals are as tall as its size says)
    source.chevronPx = view.chevron ? Pixels(bar.chevron, view.scale, 6) : 0;
    source.cornerPx = Pixels(bar.corner, view.scale, 0);
    if (view.lines) {
        source.linesPx = Pixels(placement::kLinesWidth, view.scale, 20);
        source.linePx = Pixels(1, view.scale, 1);
        source.lineGapPx = Pixels(placement::kLinesGap, view.scale, 1);
    }
    return source;
}
// How wide that is. `textWidth`: of it, the text.
int Width(const Source& s, int* textWidth = nullptr) {
    const double shrink = s.text && s.text->cap > 0 ? s.text->cap / s.capPx : 0;
    const int text = shrink > 0 ? static_cast<int>(std::ceil(s.text->width / shrink)) : 0;
    if (textWidth) *textWidth = text;
    return s.padPx + s.iconPx + (s.iconPx && text ? s.gapPx : 0) + text + s.linesPx + (s.chevronPx ? s.gapPx + s.chevronPx : 0) + s.padPx;
}
// Where it goes in the game's window.
POINT TopLeft(const View& view, int width, int height, const RECT& client) {
    return {std::lround(placement::Inside(view.x * view.scale - width / 2.0, width, client.right)), std::lround(placement::Inside(view.y * view.scale, height, client.bottom))};
}

}  // namespace

bool PictureAt(const View& view, double* x, double* y) {
    RECT client{};
    if (view.scale <= 0 || !view.game || !GetClientRect(view.game, &client) || client.bottom <= 0) return false;
    View whole = view;
    static const unsigned char any = 0;
    whole.png = whole.chevron = &any;
    const Source s = Sizes(whole);
    const POINT at = TopLeft(view, Width(s), s.heightPx, client);
    *x = (at.x + s.padPx) / view.scale;
    *y = (at.y + (s.heightPx - s.iconPx) / 2) / view.scale;
    return true;
}

void Update(const View& view) {
    RECT client{};
    POINT origin{0, 0};
    const bool usable = view.visible && (view.png || view.text || view.lines) && view.scale > 0 && view.game && IsWindow(view.game) &&
                        IsWindowVisible(view.game) && !IsIconic(view.game) && GetClientRect(view.game, &client) &&
                        client.right > 0 && client.bottom > 0 && ClientToScreen(view.game, &origin);
    if (!usable) {
        Hide();
        return;
    }
    if (!EnsureWindow()) return;
    const Source source = Sizes(view);
    bool changed = !gHaveImage || !(source == gSource);
    if (changed) {
        if ((view.png && !Decoded(view.png, view.pngSize, source.iconPx, gIconPng, gIconPx, gIcon)) ||
            (view.chevron && !Decoded(view.chevron, view.chevronSize, source.chevronPx, gChevronPng, gChevronPx, gChevron))) {
            Hide();
            return;
        }
        gImage = Compose(source);
        gSource = source;
        gHaveImage = true;
    }
    const POINT at = TopLeft(view, gImage.width, gImage.height, client);
    const int x = origin.x + at.x, y = origin.y + at.y;
    if (!gShown) {
        ShowWindow(gWindow, SW_SHOWNOACTIVATE);
        gShown = true;
        changed = true;
    }
    if (changed || x != gAt.x || y != gAt.y) Present(x, y);
    SetWindowPos(gWindow, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

Grab Drag(bool allowed, HWND game, double scale, double* x, double* y) {
    POINT mouse{}, origin{0, 0};
    RECT client{};
    allowed = allowed && scale > 0 && gWindow && gShown && gHaveImage && GetCursorPos(&mouse) && GetClientRect(game, &client) &&
              client.right > 0 && client.bottom > 0 && ClientToScreen(game, &origin);
    const RECT on{gAt.x, gAt.y, gAt.x + gImage.width, gAt.y + gImage.height};
    const bool over = allowed && PtInRect(&on, mouse);
    input::Cover(input::kRecorderStatus, over);
    const bool held = allowed && input::CoverHeld(input::kRecorderStatus) && (over || gPressed);
    TakeClicks(over || held);
    if (!held) {
        const bool pressed = gPressed, dragged = gDragging;
        gPressed = gDragging = false;
        // (let go without having moved: the bar is opened)
        return dragged ? Grab::Dropped : pressed && allowed && over ? Grab::Clicked : Grab::None;
    }
    if (!gPressed) {
        gPressed = true;
        gPressedAt = mouse;
        gGrabbedAt = {mouse.x - gAt.x, mouse.y - gAt.y};
    }
    const int most = Pixels(placement::kClickSlack, scale, 2);
    gDragging = gDragging || std::abs(mouse.x - gPressedAt.x) > most || std::abs(mouse.y - gPressedAt.y) > most;
    if (!gDragging) return Grab::None;
    *x = (placement::Inside(mouse.x - gGrabbedAt.x - origin.x, gImage.width, client.right) + gImage.width / 2.0) / scale;
    *y = placement::Inside(mouse.y - gGrabbedAt.y - origin.y, gImage.height, client.bottom) / scale;
    return Grab::Held;
}

void Shutdown() {
    input::Cover(input::kRecorderStatus, false);
    if (!gWindow) return;
    if (GetWindowThreadProcessId(gWindow, nullptr) == GetCurrentThreadId()) DestroyWindow(gWindow);
    else ShowWindow(gWindow, SW_HIDE);          // another thread cannot destroy it
    gWindow = nullptr;
    gShown = gHaveImage = gTakesClicks = gPressed = gDragging = false;
}


}
