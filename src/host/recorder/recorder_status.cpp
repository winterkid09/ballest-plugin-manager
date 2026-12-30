#include "recorder_status.hpp"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "close_guard.hpp"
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

// While recording only one of these four words shows next to the icon; the full reason (status.text) goes to the debug log
// instead (hostlog already logs it where it is set), not onto the overlay live during gameplay.
std::string LineFor(const recording::Status& status) {
    if (status.blocked) return "not recording";
    if (status.degraded) return "warning";
    if (status.active) return "recording";
    return "ready";
}

// --- the bar's words, in the game's font as the menu's are -------------------------------------------------------------
using recording::intro::Line;
std::map<std::string, std::shared_ptr<const Line>> gWords, gPlainWords;     // in the game's font; in Windows' until then
double gNextDraw = 0;
int gDraws = 0;

// Has the game draw the words the bar uses, `extra` (what it says with no recorder on) among them. It takes a few
// milliseconds, so never during a race, and is given up after some tries.
void DrawWords(const std::string& extra) {
    if (gDraws >= 8 || game::Seconds() < gNextDraw || race::Active() || race::Countdown()) return;
    std::vector<std::string> missing;
    for (const std::string& word : {std::string("ready"), std::string("recording"), std::string("warning"), std::string("not recording"), extra})
        if (!word.empty() && !gWords.count(word)) missing.push_back(word);
    if (missing.empty()) return;
    ++gDraws;
    gNextDraw = game::Seconds() + 5;
    std::vector<std::wstring> texts;
    for (const std::string& word : missing) texts.push_back(eng::Widen(word));
    std::vector<Line> lines = introparts::Lines(texts);
    for (size_t i = 0; i < missing.size(); ++i)
        if (!lines[i].Empty()) gWords[missing[i]] = std::make_shared<const Line>(std::move(lines[i]));
}

// Another text (how far a re-encode is while the game waits to close) changes too often to have the game draw it.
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
bool OnScreen(bool on, bool closing, const ui::Window* menu) {
    if (menu && !menu->collapsed) return false;             // in the menu's header
    const bool cursor = game::CursorShown();
    return (closing || (on && (gDuringGameplay || cursor)) || (menu && cursor)) && game::InFront();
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
    view.visible = gOnScreen && ux::PictureBytes(gShown.picture.c_str(), &view.png, &view.pngSize);
    if (view.visible) {
        if (menu && !ux::PictureBytes("pm-play.png", &view.chevron, &view.chevronSize)) view.chevron = nullptr;
        view.text = TextOf(gShown.line);
        view.scale = Scale(view.game);
        Place(menu, &view.x, &view.y);
    }
    statuswindow::Update(view);
}

}  // namespace

Shown Now() { return gNow; }

void Frame() {
    // The recorder is read every frame, so a change (ready to active, or to blocked) shows within the frame. Only a
    // status that is the same as the one on screen waits for the next refresh, which follows the game window.
    recording::Status status;
    const bool on = recording::CurrentStatus(status);
    gNow = {on ? PictureFor(status) : "recording_off_256.png", on ? LineFor(status) : ""};
    // The game is about to close by itself, whether or not the recorder is on.
    const std::string closing = closeguard::Closing();
    if (!closing.empty()) gNow.line = closing;
    ui::Window* menu = ui::StatusWindow();
    const bool onScreen = OnScreen(on, !closing.empty(), menu);
    Shown shown = gNow;
    if (shown.line.empty() && menu) shown.line = menu->statusOff;
    const bool usable = gOnScreen && onScreen && menu && game::CursorShown();
    const auto window = usable ? static_cast<HWND>(game::WindowHandle()) : nullptr;
    double x = 0, y = 0;
    const statuswindow::Grab grab = statuswindow::Drag(usable, window, usable ? Scale(window) : 0, &x, &y);
    if (menu && grab == statuswindow::Grab::Held) {
        ui::MoveStatusPoint(*menu, x, y, false);
    } else if (menu && grab == statuswindow::Grab::Dropped) {
        Place(menu, &x, &y);
        ui::MoveStatusPoint(*menu, x, y, true);
    } else if (menu && grab == statuswindow::Grab::Clicked) {
        ui::SetCollapsed(menu, false);      // (gone from here on the next frame, when the menu is there)
    }
    const bool changed = grab == statuswindow::Grab::Held || onScreen != gOnScreen || shown.picture != gShown.picture || shown.line != gShown.line;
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
