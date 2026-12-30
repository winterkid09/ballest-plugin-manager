#include "recorder_status.hpp"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../engine.hpp"
#include "../game.hpp"
#include "../placement.hpp"
#include "../race.hpp"
#include "../ui.hpp"
#include "intro_parts.hpp"
#include "recording.hpp"
#include "status_window.hpp"
#include "../ux.hpp"

namespace recstatus {
namespace {

constexpr double kRefreshSeconds = 1;

Shown gNow{"recording_off_256.png", ""};
bool gOnScreen = false, gDuringGameplay = true;
double gNextRefresh = 0;
Shown gShown;                               // as displayed

const char* PictureFor(const recording::Status& status) {
    if (status.blocked) return "recording_blocked_256.png";
    if (status.degraded) return "recording_degraded_256.png";
    if (status.active) return "recording_active_light_256.png";     // (on the dark bar: the other one is black)
    return "recording_ready_256.png";
}

// Said from the clip key on until the run ends: that the key did something, and that this run is kept.
constexpr const char* kClipLine = "saving clip";
// While recording only one of these few words shows next to the icon; the full reason (status.text) goes to the debug log
// instead (hostlog already logs it where it is set), not onto the overlay live during gameplay.
std::string LineFor(const recording::Status& status) {
    if (status.blocked) return "not recording";
    if (status.clip) return kClipLine;
    if (status.degraded) return "warning";
    if (status.active) return "recording";
    return "ready";
}

// --- the bar's words, in the game's font as the menu's are -------------------------------------------------------------
using recording::intro::Line;
std::map<std::string, std::shared_ptr<const Line>> gWords, gPlainWords;     // in the game's font; in Windows' until then
double gNextDraw = 0;
int gDraws = 0;
// How far down a word's capitals reach, and how tall they are, in the lines the game drew (at introparts::kTextPoints).
double gBaseline = 0, gCap = 0;

// Has the game draw the words the bar uses, `extra` (what it says with no recorder on) among them. It takes a few
// milliseconds, so never during a race, and is given up after some tries.
void DrawWords(const std::string& extra) {
    if (gDraws >= 8 || game::Seconds() < gNextDraw || race::Active() || race::Countdown()) return;
    std::vector<std::string> missing;
    for (const std::string& word : {std::string("ready"), std::string("recording"), std::string("warning"), std::string("not recording"), std::string(kClipLine), extra})
        if (!word.empty() && !gWords.count(word)) missing.push_back(word);
    if (missing.empty()) return;
    ++gDraws;
    gNextDraw = game::Seconds() + 5;
    std::vector<std::wstring> texts;
    for (const std::string& word : missing) texts.push_back(eng::Widen(word));
    std::vector<Line> lines = introparts::Lines(texts);
    for (size_t i = 0; i < missing.size(); ++i)
        if (!lines[i].Empty()) {
            if (lines[i].cap > gCap) gCap = lines[i].cap, gBaseline = lines[i].baseline;
            gWords[missing[i]] = std::make_shared<const Line>(std::move(lines[i]));
        }
}

// A text the game has not drawn (yet) is drawn in one of Windows' fonts.
std::shared_ptr<const Line> TextOf(const std::string& text) {
    if (const auto it = gWords.find(text); it != gWords.end()) return it->second;
    if (gPlainWords.size() > 16) gPlainWords.clear();
    auto& line = gPlainWords[text];
    if (!line) line = std::make_shared<const Line>(recording::intro::WindowsLine(eng::Widen(text), false));
    return line;
}

// The player can turn it off for while they play; it then shows only with the cursor (menus, the pause menu). With this
// window over the game, Windows puts the two pictures together before the monitor gets them. Measured with PresentMon on an
// RX 7900 XTX (4K, 240 Hz, borderless) with the recorder off: 8.6 ms from drawn to on screen without the icon, 15.5 ms with
// it. While recording, hiding it alone did not bring that time down; what else does this isn't known yet.
bool OnScreen(bool on, const ui::Window* menu) {
    if (menu && !menu->collapsed) return false;             // in the menu's header
    const bool cursor = game::CursorShown();
    return ((on && gDuringGameplay) || (menu && cursor)) && game::InFront();
}

// Where the bar's top middle is, in widget units.
void Place(const ui::Window* menu, double* x, double* y) {
    if (menu && ui::StatusPoint(*menu, x, y)) return;
    double sw = 1920, sh = 1080;
    ux::ScreenSize(&sw, &sh);
    *x = sw / 2;
    *y = placement::kBar.top;
}

// Pixels per widget unit.
double Scale(HWND game) {
    RECT client{};
    double sw = 1920, sh = 1080;
    ux::ScreenSize(&sw, &sh);
    return game && GetClientRect(game, &client) && sh > 0 ? client.bottom / sh : 1;
}

void Show(const ui::Window* menu) {
    statuswindow::View view;
    view.game = static_cast<HWND>(game::WindowHandle());
    // Only with the game in front: a topmost window would otherwise float over whatever the player switched to.
    view.visible = gOnScreen;
    const bool status = !menu || menu->statusShown;
    if (view.visible && status) view.visible = ux::PictureBytes(gShown.picture.c_str(), &view.png, &view.pngSize);
    if (view.visible) {
        view.lines = !status && menu->statusMovable;
        if (menu && !ux::PictureBytes("pm-play.png", &view.chevron, &view.chevronSize)) view.chevron = nullptr;
        if (!view.lines) view.text = TextOf(gShown.line);
        view.scale = Scale(view.game);
        Place(menu, &view.x, &view.y);
    }
    statuswindow::Update(view);
}

}  // namespace

Shown Now() { return gNow; }

double TextSize() {
    // (until then, about what the game's font comes to)
    return gCap > 0 ? placement::kBar.textSize * introparts::kTextPoints / gCap : placement::kBar.textSize * 1.07;
}
double TextWidth(const std::string& word) {
    const auto it = gWords.find(word);
    return it != gWords.end() && it->second->cap > 0 ? it->second->width * placement::kBar.textSize / it->second->cap : 0;
}
double TextIndent(const std::string& word) {
    const auto it = gWords.find(word);
    return it != gWords.end() && it->second->cap > 0 ? it->second->indent * placement::kBar.textSize / it->second->cap : 0;
}
bool BarPicture(const ui::Window& menu, const std::string& word, double* x, double* y) {
    statuswindow::View view;
    view.game = static_cast<HWND>(game::WindowHandle());
    view.text = TextOf(word);
    view.scale = Scale(view.game);
    Place(&menu, &view.x, &view.y);
    return statuswindow::PictureAt(view, x, y);
}
double TextShift(double lineHeight) {
    if (gCap <= 0 || lineHeight <= 0) return 0;
    return lineHeight / 2 - (gBaseline - gCap / 2) * placement::kBar.textSize / gCap;
}

void Frame() {
    // The recorder is read every frame, so a change (ready to active, or to blocked) shows within the frame. Only a
    // status that is the same as the one on screen waits for the next refresh, which follows the game window.
    recording::Status status;
    const bool on = recording::CurrentStatus(status);
    gNow = {on ? PictureFor(status) : "recording_off_256.png", on ? LineFor(status) : ""};
    ui::Window* menu = ui::StatusWindow();
    const bool onScreen = OnScreen(on, menu);
    Shown shown = gNow;
    if (menu && (shown.line.empty() || !menu->statusShown)) shown.line = menu->statusOff;
    const bool usable = gOnScreen && onScreen && menu && game::CursorShown();
    const auto window = usable ? static_cast<HWND>(game::WindowHandle()) : nullptr;
    double x = 0, y = 0;
    statuswindow::Grab grab = statuswindow::Drag(usable, window, usable ? Scale(window) : 0, &x, &y);
    if (menu && !menu->statusMovable)       // it stays where it is, so any press on it is a click
        grab = grab == statuswindow::Grab::Dropped ? statuswindow::Grab::Clicked : grab == statuswindow::Grab::Held ? statuswindow::Grab::None : grab;
    if (menu && grab == statuswindow::Grab::Held) {
        ui::MoveStatusPoint(*menu, x, y, false);
    } else if (menu && grab == statuswindow::Grab::Dropped) {
        Place(menu, &x, &y);
        ui::MoveStatusPoint(*menu, x, y, true);
    } else if (menu && grab == statuswindow::Grab::Clicked) {
        ui::SetCollapsed(menu, false);      // (gone from here on the next frame, when the menu is there)
    }
    if (menu && !menu->collapsed) DrawWords(menu->statusOff);       // its header needs their sizes
    static bool lines = false, movable = false;
    const bool look = menu && (menu->statusShown != lines || menu->statusMovable != movable);
    if (look) lines = menu->statusShown, movable = menu->statusMovable;
    const bool changed = look || grab == statuswindow::Grab::Held || onScreen != gOnScreen || shown.picture != gShown.picture || shown.line != gShown.line;
    const double now = game::Seconds();
    if (!changed && now < gNextRefresh) return;
    gNextRefresh = now + kRefreshSeconds;
    gOnScreen = onScreen;
    gShown = shown;
    if (onScreen) DrawWords(menu ? menu->statusOff : "");
    Show(menu);
}

void ShowDuringGameplay(bool on) { gDuringGameplay = on; }

void Shutdown() { statuswindow::Shutdown(); }

}
