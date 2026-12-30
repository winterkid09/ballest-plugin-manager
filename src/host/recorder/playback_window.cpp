#include "playback_window.hpp"

#include "../log.hpp"
#include "capture_check.hpp"
#include "input_overlay.hpp"
#include "playback_inlay.hpp"
#include "video_encoder.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <dxgi1_3.h>
#include <mfapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace playback {
using Microsoft::WRL::ComPtr;
using recording::Check;
using recording::Failure;
using recording::Require;
namespace {

constexpr wchar_t kClass[] = L"BallestPluginManagerPlayback";
constexpr double kLeastWidth = 240, kStrip = 40, kReach = 12, kBand = 8;   // on a screen 1080 high
constexpr int64_t kSecond = 10000000;

struct Shared {
    std::mutex mutex;
    std::optional<Show> open;
    bool close = false;
    Game game;
    News news;
    std::shared_ptr<Bell> bell = std::make_shared<Bell>();
};
std::shared_ptr<Shared> gShared;        // of the window that is there, or was closed by the player

RECT AsRect(const Box& b) { return {b.x, b.y, b.Right(), b.Bottom()}; }
Box AsBox(const RECT& r) { return {static_cast<int>(r.left), static_cast<int>(r.top), static_cast<int>(r.right - r.left), static_cast<int>(r.bottom - r.top)}; }

class Player {
public:
    explicit Player(std::shared_ptr<Shared> shared, const Box& box, bool muted) : shared_(std::move(shared)), box_(box), muted_(muted) {}
    ~Player() {
        TheInlay().Show(Clock(), nullptr);
        sound_.reset();
        video_.reset();
        if (window_) {
            SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
            DestroyWindow(window_);
        }
        if (timer_) CloseHandle(timer_);
    }

    void Run() {
        MakeDevice();
        MakeWindow();
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        for (;;) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
            std::optional<Show> open;
            {
                std::lock_guard lock(shared_->mutex);
                if (shared_->close || closed_) break;
                open = std::exchange(shared_->open, std::nullopt);
                game_ = shared_->game;
            }
            if (open) Begin(std::move(*open));
            const int64_t wait = Step(Clock());
            Report();
            Sleep(wait);
        }
    }

private:
    // --- what is shown when ------------------------------------------------------------------------------------------------
    void Begin(Show show) {
        sound_.reset();
        show_ = std::move(show);
        video_ = std::make_unique<Video>(show_.pieces, device_, manager_, shared_->bell);
        video_->Seek(show_.from);
        facts_ = {};
        picture_ = {};
        base_ = show_.from;
        playing_ = show_.playing;
        waiting_ = true;
        scrubbing_ = false;
        follows_ = followed_ = idles_ = false;
        letGo_ = -1;
        pace_ = {};
        // One already under way is let go by: the player wants to see this now. It follows from the next start on.
        run_ = game_.phase == Phase::Racing || game_.phase == Phase::Finished ? game_.run : -1;
        dirty_ = true;
    }

    int64_t Position(int64_t now) const {
        if (follows_ && idles_) return std::min(show_.zero + now - since_, facts_.length);
        if (follows_) return show_.zero + (game_.phase == Phase::Racing ? race_.At(now) : 0);
        if (scrubbing_ || !playing_ || waiting_) return base_;
        return std::min(base_ + now - since_, facts_.length);
    }
    void Go(int64_t at) {
        base_ = std::clamp<int64_t>(at, 0, std::max<int64_t>(0, facts_.length - 1));
        waiting_ = true;
        if (video_) video_->Seek(base_);
        dirty_ = true;
    }
    // The player took over: it no longer goes by the race clock, until the next run.
    void LetGo(int64_t now) {
        followed_ = false;
        if (!follows_) return;
        // (before the clock runs it is only let go until then)
        if (game_.phase == Phase::Countdown) run_ = -1, letGo_ = game_.run;
        base_ = std::clamp<int64_t>(Position(now), 0, facts_.length);
        since_ = now;
        follows_ = idles_ = false;
        EndPace();
    }
    void EndPace() {
        if (pace_.due > 0) {
            std::lock_guard lock(shared_->mutex);
            shared_->news.pace = pace_;
            shared_->news.paceId = show_.id;
        }
        pace_ = {};
    }

    void FollowGame(int64_t now) {
        const bool counts = game_.phase == Phase::Countdown, racing = counts || game_.phase == Phase::Racing;
        if (racing && game_.run != run_ && !(counts && game_.run == letGo_)) {
            // A new run: back to where the clock starts, and there until it does.
            EndPace();
            run_ = game_.run;
            letGo_ = -1;
            follows_ = followed_ = true;
            idles_ = scrubbing_ = false;
            race_.Reset();
            readAt_ = 0;
            video_->Seek(show_.zero);
        }
        if (!follows_) return;
        // The game is paused before its clock runs: the video can be watched meanwhile, and is back at the start when the count goes on.
        if (idles_ != (counts && game_.paused)) {
            idles_ = !idles_;
            since_ = now;
            if (!idles_) video_->Seek(show_.zero);
            dirty_ = true;
        }
        if (game_.phase == Phase::Racing && game_.at != readAt_) {
            readAt_ = game_.at;
            race_.Read(game_.at, game_.elapsed);
        }
        if (game_.phase == Phase::Finished || game_.phase == Phase::None) {
            // Over the line first, or not: the video goes on to its own finish. A run given up stops it.
            base_ = std::clamp<int64_t>(show_.zero + race_.At(now), 0, facts_.length);
            since_ = now;
            waiting_ = false;
            playing_ = game_.phase == Phase::Finished;
            follows_ = false;
            if (!race_.Known()) run_ = -1;          // (its clock never ran: it may still)
            EndPace();
        }
    }

    // Shows what is due; how long nothing is, in 100 ns units.
    int64_t Step(int64_t now) {
        if (!video_) return kSecond / 5;
        const bool begins = (game_.phase == Phase::Countdown || game_.phase == Phase::Racing) && game_.run != run_ && game_.run != tried_;
        if (begins && !video_->Now().error.empty()) {
            // Every run is another chance.
            video_ = std::make_unique<Video>(show_.pieces, device_, manager_, shared_->bell);
            video_->Seek(show_.zero);
            tried_ = game_.run;
        }
        const Video::Facts facts = video_->Now();
        if (facts.open != facts_.open || facts.error != facts_.error) {
            const bool first = !facts_.open && facts.open;
            if (facts.error != facts_.error && !facts.error.empty()) hostlog::Write("warn", "playback", "The video can't be played: " + facts.error);
            facts_ = facts;
            if (first && show_.zero < 0) show_.zero = std::max<int64_t>(0, facts.length - show_.fromEnd);
            dirty_ = true;
            if (first || !shown_) Place(first ? static_cast<double>(facts.width) / facts.height : 16.0 / 9);
        }
        if (!facts_.error.empty()) {
            if (sound_) sound_->Stop();
        } else if (facts_.open) {
            FollowGame(now);
        }
        KeepOnTop();
        // A recording that should have this window in it: from its first frame on.
        const auto recorded = visible_ && !cannotRecord_ ? TheInlay().Wanted(now) : std::nullopt;
        if (recorded != recorded_) recorded_ = recorded, dirty_ = true;
        if (!recorded_) HideRecorded(now);
        const int64_t period = Period();
        int64_t next = kSecond / 10;
        if (facts_.open && facts_.error.empty()) {
            if (scrubbing_) SeekScrubbed(now), next = kSecond / 50;
            if (waiting_ && video_->Ready()) waiting_ = false, since_ = now;
            const int64_t at = Position(now);
            const bool runs = Runs();
            if (runs && at >= facts_.length && !follows_) {
                base_ = facts_.length;
                playing_ = false;
                dirty_ = true;
            }
            Voice(at, now, runs);
            if (runs) video_->Hurry(at);
            // (a little early, so a screen in step with the video doesn't miss every other picture)
            const int64_t early = now - drawnAt_ - period + period / 8;
            if (early >= 0) {
                int64_t passed = 0;
                if (video_->Take(at, picture_, &passed)) {
                    dirty_ = true;
                    // Those the screen could not have shown are not missing.
                    if (follows_ && game_.phase == Phase::Racing && at < facts_.length)
                        pace_.Add(std::max<int64_t>(1, std::llround(static_cast<double>(passed) * std::min(1.0, FramesPerShown(period)))));
                }
            } else {
                next = -early;
            }
            if (runs && early >= 0) {
                const int64_t due = video_->NextAt();
                next = due < 0 ? kSecond / 20 : std::clamp<int64_t>(due - at, 0, kSecond / 10);
            }
            if (hovered_ && runs && now - barAt_ > kSecond / 30) dirty_ = true;
        }
        if (dirty_ && shown_ && (now - drawnAt_ >= period / 2 || resizing_)) {
            dirty_ = false;
            Draw(now);
            drawnAt_ = Clock();
        } else if (dirty_ && shown_) {
            next = std::min(next, period / 2);
        }
        if (HandOver()) next = std::min(next, kSecond / 1000);
        return next;
    }
    // Of the frames that went by, how many a screen with this `period` had time for.
    double FramesPerShown(int64_t period) const {
        return facts_.fps > 0 && period > 0 ? 1e7 / static_cast<double>(period) / facts_.fps : 1;
    }
    bool Runs() const { return follows_ ? game_.phase == Phase::Racing || idles_ : playing_ && !waiting_ && !scrubbing_; }

    void Voice(int64_t at, int64_t now, bool runs) {
        if (!runs || muted_ || game_.quiet || at >= facts_.length) {
            if (sound_) sound_->Stop();
            voiceAt_ = 0;
            return;
        }
        if (!sound_) sound_ = std::make_unique<Sound>(show_.pieces);
        if (voiceAt_ && now - voiceAt_ < kSecond / 2) return;
        voiceAt_ = now;
        sound_->Play(at, now, game_.unrecorded);
    }

    // --- the window --------------------------------------------------------------------------------------------------------
    static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<Player*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_ERASEBKGND) return 1;
        return self ? self->On(message, w, l) : DefWindowProcW(window, message, w, l);
    }

    void MakeWindow() {
        HINSTANCE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Proc),
                           &module);
        WNDCLASSEXW cls{};
        cls.cbSize = sizeof cls;
        cls.lpfnWndProc = Proc;
        cls.hInstance = module;
        cls.lpszClassName = kClass;
        Require(RegisterClassExW(&cls) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS, "make the playback window");
        // Not owned by or a child of the game's window: only that window's own surface is captured.
        window_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClass, L"Playback", WS_POPUP, 0, 0, 320, 180, nullptr, nullptr,
                                  module, nullptr);
        Require(window_ != nullptr, "make the playback window");
        SetWindowDisplayAffinity(window_, WDA_EXCLUDEFROMCAPTURE);      // best effort: Windows 10 2004 and later
        SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        Check(device_.As(&dxgi), "make the playback window");
        Check(dxgi->GetAdapter(&adapter), "make the playback window");
        Check(adapter->GetParent(IID_PPV_ARGS(&factory)), "make the playback window");
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = 320, desc.Height = 180;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Check(factory->CreateSwapChainForHwnd(device_.Get(), window_, &desc, nullptr, nullptr, &chain_), "make the playback window");
        factory->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        dxgi->SetMaximumFrameLatency(1);
        dxgi->SetGPUThreadPriority(-2);         // the game's pictures first
    }

    MONITORINFOEXW Monitor(const Box& box) const {
        const RECT r = AsRect(box);
        MONITORINFOEXW info{};
        info.cbSize = sizeof info;
        GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &info);
        return info;
    }
    double Scale() const { return std::max(0.5, AsBox(Monitor(box_).rcMonitor).height / 1080.0); }
    int Units(double u) const { return std::max(1, static_cast<int>(std::lround(u * Scale()))); }

    // The screen the window is on, what of it is free of the taskbar, and the game's window.
    std::vector<Box> Areas() const {
        const MONITORINFOEXW monitor = Monitor(box_);
        std::vector<Box> areas{AsBox(monitor.rcMonitor), AsBox(monitor.rcWork)};
        RECT client{};
        POINT origin{};
        if (game_.window && !IsIconic(game_.window) && GetClientRect(game_.window, &client) && ClientToScreen(game_.window, &origin) && client.right > 0)
            areas.push_back({static_cast<int>(origin.x), static_cast<int>(origin.y), static_cast<int>(client.right), static_cast<int>(client.bottom)});
        return areas;
    }
    // Shows it in the video's shape, where it was or in the top right corner of the game.
    void Place(double aspect) {
        aspect_ = aspect;
        if (box_.width <= 0) {
            const Box over = Areas().back();
            box_.width = std::clamp(static_cast<int>(over.width * 0.26), Units(kLeastWidth), std::max(Units(kLeastWidth), over.width));
            box_.x = over.Right() - box_.width;
            box_.y = over.y;
        }
        const Box room = AsBox(Monitor(box_).rcMonitor);
        const bool low = box_.height > 0 && box_.Bottom() == room.Bottom();     // (in a lower corner it stays there)
        const int bottom = box_.Bottom();
        box_.width = std::clamp(box_.width, std::min(Units(kLeastWidth), room.width), std::min(room.width, static_cast<int>(room.height * aspect)));
        box_.height = HeightFor(box_.width, aspect);
        if (low) box_.y = bottom - box_.height;
        box_.x = std::clamp(box_.x, room.x, std::max(room.x, room.Right() - box_.width));
        box_.y = std::clamp(box_.y, room.y, std::max(room.y, room.Bottom() - box_.height));
        SetWindowPos(window_, nullptr, box_.x, box_.y, box_.width, box_.height, SWP_NOZORDER | SWP_NOACTIVATE);
        shown_ = true;
        periodAt_ = 0;
        dirty_ = true;
    }
    // Over the game while the player is in it; else it lies right above the game's window, under what they switched to.
    void KeepOnTop() {
        const bool visible = shown_ && !(game_.window && IsIconic(game_.window));
        const int64_t now = Clock();
        if (visible == visible_ && game_.inFront == onTop_ && now - toppedAt_ < kSecond) return;
        toppedAt_ = now;
        constexpr UINT kKeep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (visible != visible_) {
            visible_ = visible;
            ShowWindow(window_, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
            dirty_ = true;
        }
        if (game_.inFront) {
            SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0, kKeep);
        } else if (onTop_ && game_.window) {
            SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0, kKeep);
            HWND above = GetWindow(game_.window, GW_HWNDPREV);
            if (above && above != window_) SetWindowPos(window_, above, 0, 0, 0, 0, kKeep);
        }
        onTop_ = game_.inFront;
    }
    // How long the screen shows one picture.
    int64_t Period() {
        const int64_t now = Clock();
        if (periodAt_ && now - periodAt_ < 2 * kSecond) return period_;
        periodAt_ = now;
        DEVMODEW mode{};
        mode.dmSize = sizeof mode;
        const MONITORINFOEXW monitor = Monitor(box_);
        const DWORD hertz = EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 60;
        return period_ = kSecond / static_cast<int64_t>(hertz);
    }

    // --- the mouse ---------------------------------------------------------------------------------------------------------
    enum class Part { Picture, Edge, Close, Play, Bar, Voice };
    struct Layout {
        int strip = 0, top = 0, left = 0, right = 0;        // the strip's height and top; where the bar begins and ends
        int voice = 0, close = 0;                           // where the speaker begins; the size of the cross
        bool text = false;
    };
    Layout Parts() const {
        Layout p;
        p.strip = std::min(Units(kStrip), box_.height / 3);
        p.top = box_.height - p.strip;
        p.voice = box_.width - p.strip;
        p.text = box_.width >= Units(380);
        p.left = p.strip + p.strip / 4;
        p.right = p.voice - (p.text ? Units(150) : p.strip / 4);
        p.close = p.strip * 4 / 5;
        return p;
    }
    Part PartAt(int x, int y) const {
        const Layout p = Parts();
        const int band = Units(kBand);
        if (x >= box_.width - p.close && y < p.close && x < box_.width - band / 2 && y >= band / 2) return Part::Close;
        if (SidesAt(x, y, box_.width, box_.height, band)) return Part::Edge;
        if (y < p.top) return Part::Picture;
        return x < p.strip ? Part::Play : x >= p.voice ? Part::Voice : x >= p.left - band && x <= p.right + band ? Part::Bar : Part::Picture;
    }
    int64_t PlaceOnBar(int x) const {
        const Layout p = Parts();
        return static_cast<int64_t>(std::clamp((x - p.left) / static_cast<double>(std::max(1, p.right - p.left)), 0.0, 1.0) * static_cast<double>(facts_.length));
    }
    // (While the game has hidden the pointer, a click that ends up here means nothing.)
    bool Usable() const { return game_.cursor || !game_.inFront; }

    LRESULT On(UINT message, WPARAM w, LPARAM l) {
        const int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        switch (message) {
            case WM_PAINT:
                ValidateRect(window_, nullptr);
                dirty_ = true;
                return 0;
            case WM_DISPLAYCHANGE:
                if (shown_) Place(aspect_);
                return 0;
            case WM_SETCURSOR: {
                POINT at{};
                GetCursorPos(&at);
                const int cx = at.x - box_.x, cy = at.y - box_.y;
                const Part part = PartAt(cx, cy);
                const unsigned sides = part == Part::Edge ? SidesAt(cx, cy, box_.width, box_.height, Units(kBand)) : 0;
                const LPSTR shape = sides == (kLeft | kTop) || sides == (kRight | kBottom)   ? IDC_SIZENWSE
                                     : sides == (kRight | kTop) || sides == (kLeft | kBottom) ? IDC_SIZENESW
                                     : sides & (kLeft | kRight)                               ? IDC_SIZEWE
                                     : sides                                                  ? IDC_SIZENS
                                     : part == Part::Picture                                  ? IDC_ARROW
                                                                                              : IDC_HAND;
                SetCursor(LoadCursorA(nullptr, shape));
                return TRUE;
            }
            case WM_MOUSELEAVE:
                tracked_ = false;
                hovered_ = pressed_;
                dirty_ = true;
                return 0;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
                if (Usable()) Press(x, y);
                return 0;
            case WM_MOUSEMOVE:
                if (Usable()) Move(x, y);
                return 0;
            case WM_LBUTTONUP:
                if (pressed_) LetUp(x, y);
                return 0;
            case WM_CAPTURECHANGED:
                pressed_ = resizing_ = false;
                if (scrubbing_) EndScrub();
                return 0;
            default:
                return DefWindowProcW(window_, message, w, l);
        }
    }
    void Press(int x, int y) {
        SetCapture(window_);
        pressed_ = hovered_ = true;
        moved_ = false;
        part_ = PartAt(x, y);
        sides_ = part_ == Part::Edge ? SidesAt(x, y, box_.width, box_.height, Units(kBand)) : 0;
        GetCursorPos(&from_);
        was_ = box_;
        if (part_ == Part::Bar && facts_.open) {
            const int64_t now = Clock();
            LetGo(now);
            base_ = Position(now);
            scrubbing_ = true;
            sought_ = -1;
            exact_ = false;
            Scrub(x);
        }
        dirty_ = true;
    }
    void Move(int x, int y) {
        if (!hovered_ || !tracked_) {
            hovered_ = tracked_ = dirty_ = true;
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, window_, 0};
            TrackMouseEvent(&track);
        }
        if (!pressed_) {
            const Part over = PartAt(x, y);
            if (over != over_) over_ = over, dirty_ = true;
            return;
        }
        if (part_ == Part::Bar) {
            Scrub(x);
            return;
        }
        if (part_ != Part::Picture && part_ != Part::Edge) return;
        POINT at{};
        GetCursorPos(&at);
        const int dx = static_cast<int>(at.x - from_.x), dy = static_cast<int>(at.y - from_.y);
        if (!moved_ && std::max(std::abs(dx), std::abs(dy)) < Units(4)) return;
        moved_ = true;
        const Box before = box_;
        if (part_ == Part::Picture) {
            box_ = Box{was_.x + dx, was_.y + dy, was_.width, was_.height};      // (the screen it is dragged to counts)
            box_ = Moved(was_, dx, dy, Areas(), Units(kReach));
        } else {
            resizing_ = true;
            box_ = Resized(was_, sides_, dx, dy, aspect_, Units(kLeastWidth), AsBox(Monitor(was_).rcMonitor), Areas(), Units(kReach));
        }
        if (box_ == before) return;
        SetWindowPos(window_, nullptr, box_.x, box_.y, box_.width, box_.height, SWP_NOZORDER | SWP_NOACTIVATE);
        if (box_.width != before.width || box_.height != before.height || recorded_) dirty_ = true;
        periodAt_ = 0;
    }
    void LetUp(int x, int y) {
        const bool click = !moved_ && PartAt(x, y) == part_;
        const Part part = part_;
        pressed_ = resizing_ = false;
        ReleaseCapture();               // (WM_CAPTURECHANGED ends a scrub)
        if (moved_) placed_ = true;
        // (let go beside it, there is no other sign that the pointer left)
        POINT at{};
        if (GetCursorPos(&at) && (at.x < box_.x || at.x >= box_.Right() || at.y < box_.y || at.y >= box_.Bottom())) hovered_ = false;
        const int64_t now = Clock();
        if (click && part == Part::Close) closed_ = true;
        if (click && part == Part::Voice) muted_ = !muted_, voiceAt_ = 0;
        if (click && (part == Part::Play || part == Part::Picture) && facts_.open && facts_.error.empty()) {
            const bool ran = Runs();
            LetGo(now);
            base_ = Position(now);
            since_ = now;
            playing_ = !ran;
            if (playing_ && base_ >= facts_.length) Go(0);
        }
        dirty_ = true;
    }
    void Scrub(int x) {
        const int64_t place = PlaceOnBar(x);
        if (place == base_ && sought_ >= 0) return;
        base_ = place;
        scrubbedAt_ = Clock();
        dirty_ = true;
        SeekScrubbed(scrubbedAt_);
    }
    // While the pointer moves, the pictures that are quickly there, one after another; the exact one once it rests.
    void SeekScrubbed(int64_t now) {
        const bool rests = now - scrubbedAt_ > kSecond / 12;
        if (sought_ == base_ && (exact_ || !rests)) return;
        if (!rests && !exact_ && sought_ >= 0 && !video_->Ready()) return;
        sought_ = base_;
        exact_ = rests;
        video_->Seek(base_, !rests);
    }
    void EndScrub() {
        scrubbing_ = false;
        const bool there = exact_ && sought_ == base_ && base_ < facts_.length;      // (or on its way)
        sought_ = -1;
        exact_ = false;
        if (there) waiting_ = true, dirty_ = true;
        else Go(base_);
    }

    // --- drawing -----------------------------------------------------------------------------------------------------------
    void MakeDevice() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                D3D11_SDK_VERSION, &device_, nullptr, &context_), "start the graphics card for playback");
        ComPtr<ID3D10Multithread> threads;
        Check(device_.As(&threads), "share the graphics card with the decoder");
        threads->SetMultithreadProtected(TRUE);
        Check(device_.As(&videoDevice_), "use the graphics card's video unit");
        Check(context_.As(&videoContext_), "use the graphics card's video unit");
        UINT token = 0;
        Check(MFCreateDXGIDeviceManager(&token, &manager_), "share the graphics card with the decoder");
        Check(manager_->ResetDevice(device_.Get(), token), "share the graphics card with the decoder");
        Check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr, reinterpret_cast<void**>(shapes_.GetAddressOf())),
              "draw the playback controls");
        Check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(letters_.GetAddressOf())),
              "draw the playback controls");
    }

    // The graphics card's video unit, for one size of picture and of target.
    struct Scaler {
        ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
        ComPtr<ID3D11VideoProcessor> processor;
        std::tuple<unsigned, unsigned, unsigned, unsigned> madeFor{};
    };
    void MakeProcessor(Scaler& scaler, unsigned width, unsigned height) {
        if (scaler.processor && scaler.madeFor == std::tuple{picture_.width, picture_.height, width, height}) return;
        scaler.processor.Reset();
        scaler.enumerator.Reset();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = picture_.width, content.InputHeight = picture_.height;
        content.OutputWidth = width, content.OutputHeight = height;
        content.InputFrameRate = content.OutputFrameRate = {60, 1};
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        Check(videoDevice_->CreateVideoProcessorEnumerator(&content, &scaler.enumerator), "scale the video");
        Check(videoDevice_->CreateVideoProcessor(scaler.enumerator.Get(), 0, &scaler.processor), "scale the video");
        videoContext_->VideoProcessorSetStreamFrameFormat(scaler.processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        // The driver's own sharpening, noise reduction and the like stay off: the picture as it is, only scaled.
        videoContext_->VideoProcessorSetStreamAutoProcessingMode(scaler.processor.Get(), 0, FALSE);
        scaler.madeFor = {picture_.width, picture_.height, width, height};
    }

    // `colours`: those of the target; all zero is RGB, 0 to 255.
    void DrawPicture(Scaler& scaler, ID3D11Texture2D* target, unsigned width, unsigned height, const D3D11_VIDEO_PROCESSOR_COLOR_SPACE& colours) {
        MakeProcessor(scaler, width, height);
        videoContext_->VideoProcessorSetOutputColorSpace(scaler.processor.Get(), &colours);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{};
        yuv.YCbCr_Matrix = 1;                           // BT.709
        yuv.Nominal_Range = picture_.fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext_->VideoProcessorSetStreamColorSpace(scaler.processor.Get(), 0, &yuv);
        const RECT from{0, 0, static_cast<LONG>(picture_.width), static_cast<LONG>(picture_.height)};
        const RECT to{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        videoContext_->VideoProcessorSetStreamSourceRect(scaler.processor.Get(), 0, TRUE, &from);
        videoContext_->VideoProcessorSetStreamDestRect(scaler.processor.Get(), 0, TRUE, &to);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in{};
        in.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        in.Texture2D.ArraySlice = picture_.slice;
        ComPtr<ID3D11VideoProcessorInputView> input;
        Check(videoDevice_->CreateVideoProcessorInputView(picture_.texture.Get(), scaler.enumerator.Get(), &in, &input), "draw a picture of the video");
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
        out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> output;
        Check(videoDevice_->CreateVideoProcessorOutputView(target, scaler.enumerator.Get(), &out, &output), "draw a picture of the video");
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input.Get();
        Check(videoContext_->VideoProcessorBlt(scaler.processor.Get(), output.Get(), 0, 1, &stream), "draw a picture of the video");
    }

    struct Pen {
        ComPtr<ID2D1RenderTarget> target;
        ComPtr<ID2D1SolidColorBrush> brush;
        ID2D1Factory* shapes;
        void Colour(float grey, float alpha) const { brush->SetColor({grey, grey, grey, alpha}); }
        void Fill(double x, double y, double w, double h, double round = 0) const {
            const D2D1_RECT_F r{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + w), static_cast<float>(y + h)};
            target->FillRoundedRectangle(D2D1_ROUNDED_RECT{r, static_cast<float>(round), static_cast<float>(round)}, brush.Get());
        }
        void Shape(std::initializer_list<std::pair<double, double>> points) const {
            ComPtr<ID2D1PathGeometry> path;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(shapes->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
            bool first = true;
            for (const auto& [x, y] : points) {
                const D2D1_POINT_2F p{static_cast<float>(x), static_cast<float>(y)};
                if (std::exchange(first, false)) sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
                else sink->AddLine(p);
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) target->FillGeometry(path.Get(), brush.Get());
        }
        void Line(double x1, double y1, double x2, double y2, double thick) const {
            target->DrawLine({static_cast<float>(x1), static_cast<float>(y1)}, {static_cast<float>(x2), static_cast<float>(y2)}, brush.Get(), static_cast<float>(thick));
        }
    };
    void Write(const Pen& pen, const std::wstring& text, double x, double y, double w, double h, double size, DWRITE_TEXT_ALIGNMENT side) {
        ComPtr<IDWriteTextFormat> format;
        if (FAILED(letters_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              static_cast<float>(size), L"", &format))) return;
        format->SetTextAlignment(side);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const D2D1_RECT_F r{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + w), static_cast<float>(y + h)};
        pen.target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), &r, pen.brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP,
                             DWRITE_MEASURING_MODE_NATURAL);
    }

    // The strip with the controls, the cross, or why there is no picture.
    void DrawControls(IDXGISurface* surface, int64_t at) {
        Pen pen;
        pen.shapes = shapes_.Get();
        D2D1_RENDER_TARGET_PROPERTIES how{};
        how.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        how.dpiX = how.dpiY = 96;
        const D2D1_COLOR_F white{1, 1, 1, 1};
        if (FAILED(shapes_->CreateDxgiSurfaceRenderTarget(surface, &how, &pen.target)) || FAILED(pen.target->CreateSolidColorBrush(&white, nullptr, &pen.brush))) return;
        const Layout p = Parts();
        const double u = Scale(), width = box_.width, middle = p.top + p.strip / 2.0;
        pen.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        pen.target->BeginDraw();
        if (!facts_.error.empty()) {
            pen.Colour(1, 0.9f);
            const std::string say = "This video can't be played: " + facts_.error;
            std::wstring wide(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, say.c_str(), -1, nullptr, 0)), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, say.c_str(), -1, wide.data(), static_cast<int>(wide.size()));
            wide.resize(std::wcslen(wide.c_str()));
            Write(pen, wide, 16 * u, p.close, width - 32 * u, box_.height - 2.0 * p.close, 13 * u, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        const auto ink = [&](Part part) { pen.Colour(1, over_ == part || (pressed_ && part_ == part) ? 1.0f : 0.8f); };
        const double c = p.close, half = c * 0.17;
        pen.Colour(0, 0.6f);
        pen.Fill(width - c, 0, c, c, 0);
        ink(Part::Close);
        pen.Line(width - c / 2 - half, c / 2 - half, width - c / 2 + half, c / 2 + half, 2 * u);
        pen.Line(width - c / 2 - half, c / 2 + half, width - c / 2 + half, c / 2 - half, 2 * u);
        if (facts_.open && facts_.error.empty()) {
            pen.Colour(0, 0.6f);
            pen.Fill(0, p.top, width, p.strip);
            const double s = p.strip * 0.2, x = p.strip / 2.0;
            ink(Part::Play);
            if (follows_ || playing_) {
                pen.Fill(x - s * 0.8, middle - s, s * 0.55, 2 * s);
                pen.Fill(x + s * 0.25, middle - s, s * 0.55, 2 * s);
            } else {
                pen.Shape({{x - s * 0.7, middle - s}, {x + s, middle}, {x - s * 0.7, middle + s}});
            }
            const double part = facts_.length > 0 ? std::clamp(static_cast<double>(at) / static_cast<double>(facts_.length), 0.0, 1.0) : 0;
            const double bar = p.right - p.left, thick = 4 * u;
            pen.Colour(1, 0.3f);
            pen.Fill(p.left, middle - thick / 2, bar, thick, thick / 2);
            ink(Part::Bar);
            pen.Fill(p.left, middle - thick / 2, bar * part, thick, thick / 2);
            const double knob = (over_ == Part::Bar || scrubbing_ ? 14 : 10) * u;
            pen.Fill(p.left + bar * part - knob / 2, middle - knob / 2, knob, knob, knob / 2);
            if (p.text) {
                const std::string now = TextOf(at - show_.zero).text;
                pen.Colour(1, 0.9f);
                Write(pen, std::wstring(now.begin(), now.end()), p.right, p.top, p.voice - p.right, p.strip, 15 * u, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            const double v = p.voice + p.strip / 2.0;
            const bool silent = muted_ || game_.quiet;
            ink(Part::Voice);
            pen.Shape({{v - s * 1.2, middle - s * 0.4}, {v - s * 0.7, middle - s * 0.4}, {v, middle - s}, {v, middle + s}, {v - s * 0.7, middle + s * 0.4},
                       {v - s * 1.2, middle + s * 0.4}});
            if (silent) {
                pen.Line(v + s * 0.35, middle - s * 0.4, v + s * 1.15, middle + s * 0.4, 1.6 * u);
                pen.Line(v + s * 0.35, middle + s * 0.4, v + s * 1.15, middle - s * 0.4, 1.6 * u);
            } else {
                pen.Line(v + s * 0.45, middle - s * 0.35, v + s * 0.45, middle + s * 0.35, 1.6 * u);
                pen.Line(v + s * 0.95, middle - s * 0.75, v + s * 0.95, middle + s * 0.75, 1.6 * u);
            }
        }
        pen.target->EndDraw();
    }

    void Draw(int64_t now) {
        const auto w = static_cast<unsigned>(box_.width), h = static_cast<unsigned>(box_.height);
        if (w != drawnWidth_ || h != drawnHeight_) {
            Check(chain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0), "resize the playback window");
            drawnWidth_ = w, drawnHeight_ = h;
        }
        ComPtr<ID3D11Texture2D> target;
        Check(chain_->GetBuffer(0, IID_PPV_ARGS(&target)), "draw the playback window");
        if (picture_.texture && facts_.error.empty()) {
            DrawPicture(screen_, target.Get(), w, h, {});
        } else {
            ComPtr<ID3D11RenderTargetView> view;
            Check(device_->CreateRenderTargetView(target.Get(), nullptr, &view), "draw the playback window");
            const float dark[4] = {0.05f, 0.05f, 0.06f, 1};
            context_->ClearRenderTargetView(view.Get(), dark);
        }
        if ((hovered_ && Usable()) || !facts_.error.empty()) {
            ComPtr<IDXGISurface> surface;
            if (SUCCEEDED(target.As(&surface))) DrawControls(surface.Get(), Position(now));
            barAt_ = now;
        }
        if (recorded_) Record(now);
        // (while it is resized the size counts, not the screen's beat)
        const HRESULT hr = chain_->Present(resizing_ ? 0 : 1, 0);
        Check(hr, "show the playback window");
    }

    // --- the recording's picture of it ---------------------------------------------------------------------------------------
    // The captured window of the game: Windows captures it with its frame.
    std::optional<Box> Captured() const {
        using Attribute = HRESULT(WINAPI*)(HWND, DWORD, void*, DWORD);
        static const auto attribute = [] {
            const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
            return dwm ? reinterpret_cast<Attribute>(reinterpret_cast<void*>(GetProcAddress(dwm, "DwmGetWindowAttribute"))) : nullptr;
        }();
        constexpr DWORD kExtendedFrameBounds = 9;       // DWMWA_EXTENDED_FRAME_BOUNDS: without the shadow
        RECT frame{};
        if (!game_.window || IsIconic(game_.window)) return std::nullopt;
        if ((!attribute || FAILED(attribute(game_.window, kExtendedFrameBounds, &frame, sizeof frame))) && !GetWindowRect(game_.window, &frame)) return std::nullopt;
        return AsBox(frame);
    }
    // One copy on its way from the graphics card.
    struct Copy {
        ComPtr<ID3D11Texture2D> output, staging;
        unsigned width = 0, height = 0;
        bool fullRange = false, busy = false;
        int64_t at = 0;
        int x = 0, y = 0;
    };
    ComPtr<ID3D11Texture2D> Plane(unsigned width, unsigned height, D3D11_USAGE usage, UINT bind, UINT access) const {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width, desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.Usage = usage, desc.BindFlags = bind, desc.CPUAccessFlags = access;
        ComPtr<ID3D11Texture2D> texture;
        Check(device_->CreateTexture2D(&desc, nullptr, &texture), "copy the playback window for the recording");
        return texture;
    }
    // The picture without the controls, at the size and place the window has on the recorded video.
    void Record(int64_t now) {
        const auto captured = Captured();
        const auto on = captured ? recording::inputoverlay::PlaceOnVideo(captured->width, captured->height, recorded_->width, recorded_->height)
                                 : recording::inputoverlay::Placed{};
        const auto even = [](double v) { return static_cast<int>(std::lround(v / 2)) * 2; };
        const int width = even(box_.width * on.scale), height = even(box_.height * on.scale);
        const int x = captured ? even(on.x + (box_.x - captured->x) * on.scale) : 0, y = captured ? even(on.y + (box_.y - captured->y) * on.scale) : 0;
        if (!picture_.texture || !facts_.error.empty() || width < 16 || height < 16 || x >= static_cast<int>(recorded_->width) ||
            y >= static_cast<int>(recorded_->height) || x + width <= 0 || y + height <= 0) {
            HideRecorded(now);
            return;
        }
        const auto free = std::find_if(copies_.begin(), copies_.end(), [](const Copy& one) { return !one.busy; });
        if (free == copies_.end()) return;                  // (the graphics card is behind: the one before stays)
        const auto w = static_cast<unsigned>(width), h = static_cast<unsigned>(height);
        try {
            if (free->width != w || free->height != h) {
                free->width = free->height = 0;
                free->output = Plane(w, h, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
                free->staging = Plane(w, h, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
                free->width = w, free->height = h;
            }
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE colours{};
            colours.YCbCr_Matrix = 1;                       // BT.709
            colours.Nominal_Range = recorded_->fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            DrawPicture(forVideo_, free->output.Get(), w, h, colours);
        } catch (const Failure& failure) {
            // The window itself goes on.
            if (!std::exchange(cannotRecord_, true)) hostlog::Write("warn", "playback", "The playback window can't be put into recordings: " + failure.message);
            HideRecorded(now);
            return;
        }
        context_->CopyResource(free->staging.Get(), free->output.Get());
        context_->Flush();
        free->busy = true;
        free->fullRange = recorded_->fullRange;
        free->at = now;
        free->x = x, free->y = y;
        inRecording_ = true;
    }
    void HideRecorded(int64_t now) {
        if (std::exchange(inRecording_, false)) TheInlay().Show(now, nullptr), hiddenAt_ = now;
    }
    // Hands over the copies that have arrived, oldest first; whether some are still on their way.
    bool HandOver() {
        for (;;) {
            Copy* next = nullptr;
            for (Copy& one : copies_)
                if (one.busy && (!next || one.at < next->at)) next = &one;
            if (!next) return false;
            D3D11_MAPPED_SUBRESOURCE from{};
            const HRESULT hr = context_->Map(next->staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &from);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return true;
            next->busy = false;
            Check(hr, "copy the playback window for the recording");
            auto shot = std::make_shared<Shot>();
            shot->width = next->width, shot->height = next->height;
            shot->fullRange = next->fullRange;
            shot->nv12.resize(static_cast<size_t>(next->width) * next->height * 3 / 2);
            for (size_t row = 0; row < static_cast<size_t>(next->height) * 3 / 2; ++row)
                std::memcpy(&shot->nv12[row * next->width], static_cast<const BYTE*>(from.pData) + row * from.RowPitch, next->width);
            context_->Unmap(next->staging.Get(), 0);
            if (next->at > hiddenAt_) TheInlay().Show(next->at, std::move(shot), next->x, next->y);
        }
    }

    // --- the rest ----------------------------------------------------------------------------------------------------------
    void Report() {
        std::lock_guard lock(shared_->mutex);
        News& news = shared_->news;
        news.open = true;
        news.window = window_;
        news.id = show_.id;
        news.error = facts_.error;
        news.box = box_;
        news.placed = news.placed || std::exchange(placed_, false);
        news.muted = muted_;
        news.following = followed_;
        news.clock = Clock();
        news.at = Position(news.clock);
    }
    void Sleep(int64_t wait) {
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<int64_t>(1, wait);
        const HANDLE handles[] = {shared_->bell->event, timer_};
        DWORD count = 1;
        if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) count = 2;
        MsgWaitForMultipleObjectsEx(count, handles, count == 2 ? INFINITE : static_cast<DWORD>(wait / 10000 + 1), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    std::shared_ptr<Shared> shared_;
    Game game_;
    Show show_;
    HWND window_ = nullptr;
    HANDLE timer_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    Scaler screen_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    ComPtr<IDXGISwapChain1> chain_;
    ComPtr<ID2D1Factory> shapes_;
    ComPtr<IDWriteFactory> letters_;
    unsigned drawnWidth_ = 0, drawnHeight_ = 0;
    // For the recording.
    std::optional<Inlay::Video> recorded_;
    Scaler forVideo_;
    std::array<Copy, 3> copies_;
    bool inRecording_ = false, cannotRecord_ = false;
    int64_t hiddenAt_ = 0;

    std::unique_ptr<Video> video_;
    std::unique_ptr<Sound> sound_;
    Video::Facts facts_;
    Picture picture_;
    // Without the race clock: at `base_` since `since_`, or standing there.
    int64_t base_ = 0, since_ = 0;
    bool playing_ = false, waiting_ = false;    // waiting: for the picture there to be decoded
    bool scrubbing_ = false;
    int64_t sought_ = -1, scrubbedAt_ = 0;      // while scrubbing: the place last asked for, when the pointer last moved
    bool exact_ = false;                        // that place itself was asked for, not just a picture near it
    // With it.
    bool follows_ = false, followed_ = false;
    bool idles_ = false;                        // it plays on its own while the game is paused in the countdown
    int run_ = -1, tried_ = -1, letGo_ = -1;    // letGo_: the run whose countdown the player took over in
    int64_t readAt_ = 0;
    RaceClock race_;
    Pace pace_;

    Box box_;
    double aspect_ = 16.0 / 9;
    bool muted_ = false, shown_ = false, visible_ = false, onTop_ = true, closed_ = false, placed_ = false, dirty_ = true;
    int64_t drawnAt_ = 0, barAt_ = 0, toppedAt_ = 0, voiceAt_ = 0, period_ = kSecond / 60, periodAt_ = 0;
    // The mouse.
    bool hovered_ = false, tracked_ = false, pressed_ = false, moved_ = false, resizing_ = false;
    Part part_ = Part::Picture, over_ = Part::Picture;
    unsigned sides_ = 0;
    POINT from_{};
    Box was_;
};

void Work(const std::shared_ptr<Shared>& shared, const Box& box, bool muted) {
    std::string error;
    // The picture's own pixels, on every screen.
    using SetAwareness = HANDLE(WINAPI*)(HANDLE);
    if (auto set = reinterpret_cast<SetAwareness>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"))))
        set(reinterpret_cast<HANDLE>(-4));      // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    try {
        const recording::Runtime runtime;
        Player(shared, box, muted).Run();
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "out of memory";
    }
    if (!error.empty()) hostlog::Write("error", "playback", "The playback window was closed: " + error);
    std::lock_guard lock(shared->mutex);
    shared->news.open = false;
    shared->news.window = nullptr;
    shared->news.error = error;
}
}

void Open(Show show, const Box& box, bool muted) {
    if (gShared) {
        std::lock_guard lock(gShared->mutex);
        if (gShared->news.open && !gShared->close) {
            gShared->open = std::move(show);
            gShared->bell->Ring();
            return;
        }
    }
    auto shared = std::make_shared<Shared>();
    shared->news.open = true;
    shared->news.id = show.id;
    shared->news.box = box;
    shared->news.muted = muted;
    shared->open = std::move(show);
    if (gShared) {
        std::lock_guard lock(gShared->mutex);
        shared->game = gShared->game;
    }
    gShared = shared;
    try {
        std::thread(Work, shared, box, muted).detach();
    } catch (const std::system_error&) {
        gShared->news.open = false;
        gShared->news.error = "no thread for the window";
    }
}
void Close() {
    if (!gShared) return;
    {
        std::lock_guard lock(gShared->mutex);
        gShared->close = true;
        gShared->bell->Ring();
    }
    gShared.reset();
}
void Tell(const Game& game) {
    if (!gShared) return;
    std::lock_guard lock(gShared->mutex);
    const Game& was = gShared->game;
    const bool now = was.phase != game.phase || was.run != game.run || was.cursor != game.cursor || was.quiet != game.quiet || was.paused != game.paused || was.inFront != game.inFront;
    gShared->game = game;
    if (now) gShared->bell->Ring();
}
News Ask() {
    if (!gShared) return {};
    std::lock_guard lock(gShared->mutex);
    News news = gShared->news;
    gShared->news.placed = false;
    gShared->news.paceId = 0;
    return news;
}

}
