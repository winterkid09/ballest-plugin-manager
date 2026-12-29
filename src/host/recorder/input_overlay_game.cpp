// The game's part of input_overlay.hpp. The game's overlay is the widget MovementAxisHUD in the race UI: its class
// (BallestMovementAxisWidget) reads what the ball is steered with every frame, moves a dot in a field and lights another at
// a jump. Turned off it is collapsed and does nothing. So the recorder has copies of its own:
//   * one on the screen at no opacity, turned on: it moves its dots like the game's own would, and they are read each frame
//   * for the pictures, one for each part of the widget with the others hidden, drawn once into a render target off screen
//     (reading that back makes the game wait for the graphics card, so it is done between runs and kept)
#include "input_overlay.hpp"
#include "native_capture.hpp"

#include "../engine.hpp"
#include "../game.hpp"
#include "../log.hpp"
#include "../race.hpp"
#include "../widgets.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace recording::inputoverlay {
namespace {
using eng::Obj;
namespace w = ui::widgets;

constexpr uint8_t kHidden = 2;                  // ESlateVisibility: hidden, but it keeps its place
constexpr uint8_t kAlignRight = 3;              // EHorizontalAlignment, and EVerticalAlignment's bottom
constexpr int kFramesToDraw = 12;               // the copies are laid out and drawn a few frames after they are made
constexpr int kMostTries = 5;
constexpr unsigned kMostParts = 12, kLargestTarget = 8192;
constexpr double kAround = 16;                  // room around the widget in a picture, in the widget's units

std::shared_ptr<Timeline> gTimeline = std::make_shared<Timeline>();
int gGeneration = -1;
eng::Weak gOriginal, gLive;
double gNextLook = 0;

// A part of the widget that draws something itself, with the panels it is in up to the copy.
struct Piece {
    eng::Weak widget;
    std::vector<eng::Weak> chain;               // the widget first, the copy itself left out
};
std::vector<Piece> gPieces;                     // the live copy's

// The parts' pictures: kept from map to map while the size stays.
std::vector<std::shared_ptr<const Picture>> gPictures;
double gPicturesScale = 0;
int gPictureMargin = 0, gTries = 0;
double gTriedScale = 0;

struct Studio {                                 // where the pictures are being made
    eng::Weak actor, component;
    std::vector<eng::Weak> copies;
    double scale = 0;
    unsigned cellWidth = 0, cellHeight = 0;
    int margin = 0, frames = 0;
};
Studio gStudio;
Shown gLast;

void Say(const char* level, const std::string& text) { hostlog::Write(level, "recorder", "Input overlay: " + text); }
void WarnOnce(bool& said, const std::string& text) {
    if (!std::exchange(said, true)) Say("warn", text);
}

w::Vec2 Translation(Obj widget) {
    static const int at = eng::NestedOffset(eng::FindClass("Widget"), {"RenderTransform", "Translation"});
    w::Vec2 v{0, 0};
    if (at >= 0) std::memcpy(&v, widget + at, sizeof v);
    return v;
}
double RenderScale(Obj widget) {
    static const int at = eng::NestedOffset(eng::FindClass("Widget"), {"RenderTransform", "Scale"});
    w::Vec2 v{1, 1};
    if (at >= 0) std::memcpy(&v, widget + at, sizeof v);
    return v.x > 0.05 && v.x < 20 ? v.x : 1;
}
float Opacity(Obj widget) {
    float value = 1;
    eng::ReadBytes(widget, "RenderOpacity", &value, sizeof value);
    return value;
}
uint8_t Visibility(Obj widget) {
    uint8_t value = 0;
    eng::ReadBytes(widget, "Visibility", &value, sizeof value);
    return value;
}
bool Visible(Obj widget) {
    const uint8_t v = Visibility(widget);
    return v != w::kCollapsed && v != kHidden;
}
Obj ParentOf(Obj widget) {
    static Obj userClass = eng::FindClass("UserWidget");
    if (Obj parent = eng::Call(widget, "GetParent").ReturnObj()) return parent;
    Obj owner = eng::OuterOf(eng::OuterOf(widget));             // a tree's root: its user widget
    return owner && eng::IsA(owner, userClass) ? owner : nullptr;
}
// Whether what `widget` is in is on screen, itself left out.
bool SurroundingsShown(Obj widget) {
    Obj at = ParentOf(widget);
    for (int i = 0; at && i < 40; ++i, at = ParentOf(at))
        if (!eng::Call(at, "IsVisible").ReturnBool() || Opacity(at) <= 0.01f) return false;
    return true;
}
Obj Original() {
    if (Obj known = eng::Get(gOriginal)) return known;
    if (game::Seconds() < gNextLook) return nullptr;
    gNextLook = game::Seconds() + 0.5;
    Obj raceUi = race::RaceUi(), cls = eng::FindClass("BallestMovementAxisWidget");
    if (!raceUi) return nullptr;
    static bool said = false;
    Obj player = eng::ReadObj(raceUi, "WBP_PlayerUI");
    Obj found = cls && player ? w::FindFirst(player, cls) : nullptr;
    if (player && !found) WarnOnce(said, "this version of the game has none that the recorder knows");
    gOriginal = eng::MakeWeak(found);
    return found;
}
// On screen by the game itself: then the recording has it already.
bool OnScreen(Obj original) {
    return eng::Call(original, "IsInputDisplayEnabled").ReturnBool() && Visible(original) && Opacity(original) > 0.01f;
}

Obj Copy(Obj controller, Obj original) {
    return eng::Call(eng::FindCdo("WidgetBlueprintLibrary"), "Create", controller, eng::ClassOf(original), controller).ReturnObj();
}
void TurnOn(Obj copy, bool on) { eng::Call(copy, "SetInputDisplayEnabled", static_cast<uint8_t>(on)); }

// The copy's parts in the order they are drawn: everything that isn't a panel, and borders, whose background is one.
std::vector<Piece> PiecesOf(Obj copy, std::string* names = nullptr) {
    static Obj panelClass = eng::FindClass("PanelWidget"), borderClass = eng::FindClass("Border");
    std::vector<Piece> pieces;
    const auto walk = [&](const auto& self, Obj widget, std::vector<eng::Weak> chain) -> void {
        if (!widget || chain.size() > 12) return;
        chain.insert(chain.begin(), eng::MakeWeak(widget));
        const bool panel = eng::IsA(widget, panelClass);
        if (!panel || eng::IsA(widget, borderClass)) {
            pieces.push_back({chain.front(), chain});
            if (names) *names += (names->empty() ? "" : ", ") + eng::ObjName(widget) + " (" + eng::ObjName(eng::ClassOf(widget)) + ")";
        }
        if (!panel) return;
        for (Obj slot : eng::ReadObjArray(widget, "Slots"))
            if (slot) self(self, eng::ReadObj(slot, "Content"), chain);
    };
    walk(walk, eng::ReadObj(eng::ReadObj(copy, "WidgetTree"), "RootWidget"), {});
    return pieces;
}

// --- where it goes -----------------------------------------------------------------------------------------------------
struct Margins { float left = 0, top = 0, right = 0, bottom = 0; };
struct SlotOf { Margins padding; uint8_t across = 0, down = 0; };
SlotOf ReadSlot(Obj widget) {
    SlotOf s;
    if (Obj slot = eng::ReadObj(widget, "Slot")) {
        const Obj cls = eng::ClassOf(slot);
        if (eng::FindProp(cls, "Padding")) eng::ReadBytes(slot, "Padding", &s.padding, sizeof s.padding);
        if (eng::FindProp(cls, "HorizontalAlignment")) eng::ReadBytes(slot, "HorizontalAlignment", &s.across, 1);
        if (eng::FindProp(cls, "VerticalAlignment")) eng::ReadBytes(slot, "VerticalAlignment", &s.down, 1);
    }
    return s;
}
struct Area { double x = 0, y = 0, width = 0, height = 0, scale = 0; };     // pixels of the game's picture; pixels per unit
bool AreaOf(Obj widget, Area* out) {
    Obj controller = game::PlayerController(), lib = eng::FindCdo("SlateBlueprintLibrary");
    if (!controller || !lib) return false;
    const eng::Params geometry = eng::Call(widget, "GetCachedGeometry");
    size_t size = 0;
    const uint8_t* g = geometry.Return(&size);
    if (!g || !size) return false;
    eng::Params local(eng::FunctionOn(lib, "GetLocalSize"));
    local.SetArg(0, g, size);
    eng::Invoke(lib, local);
    const w::Vec2 extent = local.ReturnAs<w::Vec2>(w::Vec2{0, 0});
    if (extent.x < 1 || extent.y < 1) return false;
    w::Vec2 corner[2]{};
    for (int i = 0; i < 2; ++i) {
        eng::Params to(eng::FunctionOn(lib, "LocalToViewport"));
        to.Set("WorldContextObject", controller);
        to.Set("Geometry", g, size);
        to.Set("LocalCoordinate", i ? extent : w::Vec2{0, 0});
        if (!eng::Invoke(lib, to)) return false;
        size_t bytes = 0;
        const uint8_t* pixel = to.Get("PixelPosition", &bytes);
        if (!pixel || bytes != sizeof corner[i]) return false;
        std::memcpy(&corner[i], pixel, sizeof corner[i]);
    }
    *out = {corner[0].x, corner[0].y, corner[1].x - corner[0].x, corner[1].y - corner[0].y, (corner[1].x - corner[0].x) / extent.x};
    return out->scale > 0.05;
}
// Where the widget's top left is in the game's picture, had the player turned it on. It is the last in a column in the
// corner of the screen. The column's own place isn't used: with nothing in it, it has none.
bool WhereItWouldBe(Obj original, w::Vec2 size, Area* out) {
    Obj column = ParentOf(original), around = column ? ParentOf(column) : nullptr;
    Area area;
    if (!around || !AreaOf(around, &area)) return false;
    const SlotOf in = ReadSlot(original), of = ReadSlot(column);
    const auto place = [&](double from, double length, double extent, double before, double after, uint8_t align) {
        before *= area.scale, after *= area.scale, extent *= area.scale;
        if (align == kAlignRight) return from + length - after - extent;
        if (align == w::kAlignCenter) return from + (length + before - after - extent) / 2;
        return from + before;
    };
    const double scale = RenderScale(original);
    const w::Vec2 moved = Translation(original);
    // (a bigger or smaller one grows from its middle)
    out->x = place(area.x, area.width, size.x, of.padding.left + in.padding.left, of.padding.right + in.padding.right, of.across) +
             (moved.x + size.x * (1 - scale) / 2) * area.scale;
    out->y = place(area.y, area.height, size.y, of.padding.top + in.padding.top, of.padding.bottom + in.padding.bottom, of.down) +
             (moved.y + size.y * (1 - scale) / 2) * area.scale;
    out->scale = area.scale * scale;
    return true;
}
// Where the game's picture is in the captured window, and that window's size: Windows captures a window with its frame.
bool Captured(POINT* picture, SIZE* window) {
    const auto handle = static_cast<HWND>(game::WindowHandle());
    if (!handle) return false;
    using Attribute = HRESULT(WINAPI*)(HWND, DWORD, void*, DWORD);
    static const auto attribute = [] {
        const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        return dwm ? reinterpret_cast<Attribute>(reinterpret_cast<void*>(GetProcAddress(dwm, "DwmGetWindowAttribute"))) : nullptr;
    }();
    constexpr DWORD kExtendedFrameBounds = 9;           // DWMWA_EXTENDED_FRAME_BOUNDS: without the shadow
    RECT frame{};
    if ((!attribute || FAILED(attribute(handle, kExtendedFrameBounds, &frame, sizeof frame))) && !GetWindowRect(handle, &frame)) return false;
    POINT corner{0, 0};
    if (!ClientToScreen(handle, &corner) || frame.right <= frame.left || frame.bottom <= frame.top) return false;
    *picture = {corner.x - frame.left, corner.y - frame.top};
    *window = {frame.right - frame.left, frame.bottom - frame.top};
    return true;
}

// --- the pictures ------------------------------------------------------------------------------------------------------
void CloseStudio() {
    if (Obj actor = eng::Get(gStudio.actor)) eng::Call(actor, "K2_DestroyActor");
    gStudio = {};
}
// Copy `i` shows only its piece `i`, as bright as it gets and where it is with nothing pressed.
void Pose(Obj copy, size_t i) {
    static Obj borderClass = eng::FindClass("Border");
    TurnOn(copy, false);                                        // (it collapses then)
    w::SetVisibility(copy, w::kHitTestInvisible);
    const auto pieces = PiecesOf(copy);
    for (size_t k = 0; k < pieces.size(); ++k) {
        Obj widget = eng::Get(pieces[k].widget);
        if (!widget || k == i) continue;
        const struct { float r, g, b, a; } none{0, 0, 0, 0};
        if (eng::IsA(widget, borderClass)) eng::Call(widget, "SetBrushColor", none);     // what it holds may be the piece
        else w::SetVisibility(widget, kHidden);
    }
    if (i >= pieces.size()) return;
    for (const auto& weak : pieces[i].chain)
        if (Obj widget = eng::Get(weak)) {
            eng::Call(widget, "SetRenderOpacity", 1.0f);
            eng::Call(widget, "SetRenderTranslation", w::Vec2{0, 0});
        }
}
bool OpenStudio(Obj original, w::Vec2 size, double scale) {
    Obj controller = game::PlayerController(), statics = eng::FindCdo("GameplayStatics");
    Obj actorClass = eng::FindClass("Actor"), componentClass = eng::FindClass("WidgetComponent");
    if (!controller || !statics || !actorClass || !componentClass) return false;
    Studio studio;
    studio.scale = scale;
    studio.margin = static_cast<int>(std::ceil(kAround * scale));
    studio.cellWidth = static_cast<unsigned>(std::ceil(size.x * scale)) + 2 * static_cast<unsigned>(studio.margin);
    studio.cellHeight = static_cast<unsigned>(std::ceil(size.y * scale)) + 2 * static_cast<unsigned>(studio.margin);
    const auto count = static_cast<unsigned>(gPieces.size());
    if (studio.cellWidth * count > kLargestTarget || studio.cellHeight > kLargestTarget) return false;

    Obj host = nullptr, tree = nullptr, canvas = nullptr;
    if (!w::NewScreen(controller, &host, &tree, &canvas)) return false;
    for (unsigned i = 0; i < count; ++i) {
        Obj copy = Copy(controller, original);
        if (!copy) return false;
        w::AddToCanvas(canvas, copy, 0, 0, {0, 0}, {double(i) * studio.cellWidth + studio.margin, double(studio.margin)});
        eng::Call(copy, "SetRenderTransformPivot", w::Vec2{0, 0});
        eng::Call(copy, "SetRenderScale", w::Vec2{scale, scale});
        studio.copies.push_back(eng::MakeWeak(copy));
    }

    struct Vec3 { double x, y, z; };
    struct Transform { uint8_t bytes[96]; } place{}, none{};
    const auto transform = [](Transform* out, Vec3 at) {
        const eng::Params made = eng::Call(eng::FindCdo("KismetMathLibrary"), "MakeTransform", at, Vec3{0, 0, 0}, Vec3{1, 1, 1});
        size_t bytes = 0;
        const uint8_t* r = made.Return(&bytes);
        if (r && bytes <= sizeof out->bytes) std::memcpy(out->bytes, r, bytes);
    };
    transform(&place, {0, 0, 900000});                          // far above any track
    transform(&none, {0, 0, 0});
    eng::Params begin(eng::FunctionOn(statics, "BeginDeferredActorSpawnFromClass"));
    begin.Set("WorldContextObject", controller);
    begin.Set("ActorClass", actorClass);
    begin.Set("SpawnTransform", place);
    begin.Set("CollisionHandlingOverride", uint8_t{1});
    begin.Set("TransformScaleMethod", uint8_t{1});
    eng::Invoke(statics, begin);
    Obj actor = begin.ReturnObj();
    if (!actor) return false;
    eng::Params finish(eng::FunctionOn(statics, "FinishSpawningActor"));
    finish.Set("Actor", actor);
    finish.Set("SpawnTransform", place);
    finish.Set("TransformScaleMethod", uint8_t{1});
    eng::Invoke(statics, finish);
    studio.actor = eng::MakeWeak(actor);
    gStudio = studio;                                           // from here on CloseStudio cleans up

    eng::Params add(eng::FunctionOn(actor, "AddComponentByClass"));
    add.Set("Class", componentClass);
    add.Set("bManualAttachment", uint8_t{0});
    add.Set("RelativeTransform", none);
    add.Set("bDeferredFinish", uint8_t{1});
    eng::Invoke(actor, add);
    Obj component = add.ReturnObj();
    if (!component) return false;
    // Before it is registered, which is when it makes what it draws with. Colours as on the screen, not linear ones.
    if (!eng::WriteBool(component, "bApplyGammaCorrection", true)) return false;
    eng::Call(component, "SetCollisionEnabled", uint8_t{0});
    eng::Call(component, "SetCastShadow", uint8_t{0});
    eng::WriteBytes(component, "BlendMode", "\x02", 1);         // EWidgetBlendMode::Transparent
    eng::Call(component, "SetBackgroundColor", w::Margin{0, 0, 0, 0});
    eng::Call(component, "SetDrawSize", w::Vec2{double(studio.cellWidth) * count, double(studio.cellHeight)});
    eng::Call(component, "SetTickWhenOffscreen", uint8_t{1});
    eng::Params done(eng::FunctionOn(actor, "FinishAddComponent"));
    done.Set("Component", component);
    done.Set("bManualAttachment", uint8_t{0});
    done.Set("RelativeTransform", none);
    if (!eng::Invoke(actor, done)) return false;
    eng::Call(component, "SetWidget", host);
    gStudio.component = eng::MakeWeak(component);
    return true;
}
// The pictures out of the studio's render target. Waits for the graphics card.
bool TakePictures() {
    Obj component = eng::Get(gStudio.component), lib = eng::FindCdo("KismetRenderingLibrary"), world = game::PlayerController();
    Obj target = component ? eng::Call(component, "GetRenderTarget").ReturnObj() : nullptr;
    if (!target || !lib || !world) return false;
    const auto count = static_cast<unsigned>(gStudio.copies.size());
    int32_t width = 0, height = 0;
    eng::ReadBytes(target, "SizeX", &width, sizeof width);
    eng::ReadBytes(target, "SizeY", &height, sizeof height);
    if (width != static_cast<int32_t>(gStudio.cellWidth * count) || height != static_cast<int32_t>(gStudio.cellHeight)) return false;
    eng::Params read(eng::FunctionOn(lib, "ReadRenderTarget"));
    read.Set("WorldContextObject", world);
    read.Set("TextureRenderTarget", target);
    read.Set("bNormalize", uint8_t{0});
    if (!eng::Invoke(lib, read) || !read.ReturnBool()) return false;
    struct Array {
        const uint8_t* data;
        int32_t num, max;
    } samples{};
    size_t size = 0;
    const uint8_t* bytes = read.Get("OutSamples", &size);
    if (!bytes || size != sizeof samples) return false;
    std::memcpy(&samples, bytes, sizeof samples);
    if (!samples.data || samples.num < width * height) return false;
    auto pictures = Apart(samples.data, count, gStudio.cellWidth, gStudio.cellHeight);
    if (std::none_of(pictures.begin(), pictures.end(), [](const auto& p) { return p != nullptr; })) return false;
    gPictures = std::move(pictures);
    gPicturesScale = gStudio.scale;
    gPictureMargin = gStudio.margin;
    return true;
}
bool SameScale(double a, double b) { return std::abs(a - b) < 0.001 * std::max(a, b); }
// Makes the pictures for this size over some frames, never during a run. True while there are any that fit.
bool HavePictures(Obj original, w::Vec2 size, double scale) {
    if (gPictures.size() == gPieces.size() && SameScale(gPicturesScale, scale)) return true;
    if (race::Active()) return false;
    if (!SameScale(gTriedScale, scale)) {
        CloseStudio();
        gTriedScale = scale;
        gTries = 0;
    }
    if (gTries >= kMostTries) return false;
    if (!eng::Get(gStudio.actor)) {
        gStudio = {};
        if (!OpenStudio(original, size, scale)) {
            CloseStudio();
            if (++gTries == kMostTries) Say("warn", "the game would not draw it for the recorder, so videos don't have it");
            return false;
        }
    }
    for (size_t i = 0; i < gStudio.copies.size(); ++i)
        if (Obj copy = eng::Get(gStudio.copies[i])) Pose(copy, i);
    if (++gStudio.frames < kFramesToDraw * (gTries + 1)) return false;
    const bool taken = TakePictures();
    if (taken) {
        std::string text = "pictures made at scale " + std::to_string(scale) + ", " + std::to_string(gStudio.cellWidth) + "x" +
                           std::to_string(gStudio.cellHeight) + ", with something in them:";
        for (const auto& p : gPictures) text += p ? " yes" : " no";
        Say("info", text);
    } else if (++gTries == kMostTries) Say("warn", "its pictures came out empty, so videos don't have it");
    CloseStudio();
    return taken;
}

// --- the copy that moves -------------------------------------------------------------------------------------------------
void RemoveLive() {
    if (Obj live = eng::Get(gLive)) eng::Call(live, "RemoveFromParent");
    gLive = {};
    gPieces.clear();
}
Obj Live(Obj original) {
    if (Obj live = eng::Get(gLive)) {
        TurnOn(live, true);                                     // the game turns it off when settings are applied
        return live;
    }
    gPieces.clear();
    Obj controller = game::PlayerController();
    Obj live = controller ? Copy(controller, original) : nullptr;
    if (!live) return nullptr;
    eng::Call(live, "SetRenderOpacity", 0.0f);                  // before it is on the screen: it never shows
    eng::Call(live, "AddToViewport", int32_t{-1000});
    TurnOn(live, true);
    gLive = eng::MakeWeak(live);
    std::string names;
    gPieces = PiecesOf(live, &names);
    if (gPieces.size() > kMostParts) gPieces.resize(kMostParts);
    static bool said = false;
    if (!std::exchange(said, true)) Say("info", "a copy for the recording, of " + (names.empty() ? std::string("nothing") : names));
    return live;
}
// The log says so if the copy stands still while the player steers: then this way of doing it doesn't work.
void WatchForLife(const std::vector<Part>& parts) {
    static bool settled = false;
    static int steered = 0;
    static std::vector<Part> first;
    double x = 0, y = 0;
    bool jump = false;
    if (settled || !race::Active() || !race::Input(&x, &y, &jump)) return;
    if (first.empty()) first = parts;
    if (parts != first) {
        settled = true;
        Say("info", "the copy follows the player's input");
    } else if (std::abs(x) + std::abs(y) > 0.5 && ++steered == 300) {
        settled = true;
        Say("warn", "the copy does not follow the player's input");
    }
}
Shown Now(Obj original, unsigned videoWidth, unsigned videoHeight) {
    Obj live = Live(original);
    if (!live || gPieces.empty()) return nullptr;
    const w::Vec2 size = eng::Call(live, "GetDesiredSize").ReturnAs<w::Vec2>(w::Vec2{0, 0});
    POINT picture{};
    SIZE window{};
    Area area;
    if (size.x < 1 || size.y < 1 || !WhereItWouldBe(original, size, &area) || !Captured(&picture, &window)) return nullptr;
    const Placed placed = PlaceOnVideo(window.cx, window.cy, videoWidth, videoHeight);
    const double scale = area.scale * placed.scale;             // the video's pixels per unit
    if (scale < 0.05 || !HavePictures(original, size, scale)) return nullptr;
    if (!SurroundingsShown(original)) return nullptr;
    State state{videoWidth, videoHeight, {}};
    const double left = placed.x + (picture.x + area.x) * placed.scale - gPictureMargin;
    const double top = placed.y + (picture.y + area.y) * placed.scale - gPictureMargin;
    for (size_t i = 0; i < gPieces.size(); ++i) {
        if (!gPictures[i]) continue;
        w::Vec2 at{0, 0};
        float opacity = 1;
        for (const auto& weak : gPieces[i].chain) {
            Obj widget = eng::Get(weak);
            if (!widget || !Visible(widget)) opacity = 0;
            if (opacity <= 0) break;
            const w::Vec2 by = Translation(widget);
            at.x += by.x, at.y += by.y;
            opacity *= Opacity(widget);
        }
        state.parts.push_back({gPictures[i], static_cast<int>(std::lround(left + at.x * scale)), static_cast<int>(std::lround(top + at.y * scale)), opacity});
    }
    WatchForLife(state.parts);
    if (gLast && *gLast == state) return gLast;
    return std::make_shared<const State>(std::move(state));
}
}

std::shared_ptr<const Timeline> GameTimeline() { return gTimeline; }

void Frame(bool on, unsigned videoWidth, unsigned videoHeight) {
    static bool wasOn = false;
    if (gGeneration != game::Generation()) {                    // a new map: what was made in the old one went with it
        gGeneration = game::Generation();
        gOriginal = gLive = {};
        gPieces.clear();
        gStudio = {};
        gNextLook = 0;
    }
    if (!on || !race::OnTrack()) {
        if (wasOn) {
            RemoveLive();
            CloseStudio();
            gTimeline->Clear();
            gLast = nullptr;
        }
        wasOn = false;
        return;
    }
    wasOn = true;
    Obj original = Original();
    if (!original || OnScreen(original)) {
        RemoveLive();
        CloseStudio();
        gLast = nullptr;
    } else {
        gLast = Now(original, videoWidth, videoHeight);
    }
    gTimeline->Set(CaptureClock(), gLast);
}

}
