#include "recorder_status.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "close_guard.hpp"
#include "../game.hpp"
#include "../log.hpp"
#include "../storage.hpp"
#include "recording.hpp"
#include "status_window.hpp"
#include "../ux.hpp"

namespace recstatus {
namespace {

// Bottom-left, in the UI's units (the same ones ux::ScreenSize reports, so the viewport scale is already applied).
constexpr statuswindow::Layout kLayout{40, 32, 64, 10, 15};     // icon size, left margin, bottom offset, gap, text size
constexpr double kRefreshSeconds = 1;
// Where the player dragged it, with the recorder plugin's window positions.
const std::string kPlugin = "pb-recorder", kKeyX = "window.status.x", kKeyY = "window.status.y";
statuswindow::Place gPlace;
bool gPlaceRead = false;

bool gShown = false, gOnScreen = false, gDuringGameplay = true;
double gNextRefresh = 0;
std::string gPicture, gLine;                // as displayed

const char* PictureFor(const recording::Status& status) {
    if (status.blocked) return "recording_blocked_256.png";
    if (status.degraded) return "recording_degraded_256.png";
    if (status.active) return "recording_active_256.png";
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

void ReadPlace() {
    gPlaceRead = true;
    gPlace.set = storage::Has(kPlugin, kKeyX) && storage::Has(kPlugin, kKeyY);
    if (!gPlace.set) return;
    gPlace.x = std::clamp(std::atof(storage::Get(kPlugin, kKeyX, "0").c_str()), 0.0, 1.0);
    gPlace.y = std::clamp(std::atof(storage::Get(kPlugin, kKeyY, "0").c_str()), 0.0, 1.0);
}

void SavePlace() {
    char x[32], y[32];
    std::snprintf(x, sizeof x, "%.5f", gPlace.x);
    std::snprintf(y, sizeof y, "%.5f", gPlace.y);
    storage::Set(kPlugin, kKeyX, x);
    storage::Set(kPlugin, kKeyY, y);
    hostlog::Info(std::string("recorder status moved to ") + x + ", " + y + " of the game window");
}

// The player can turn it off for while they play; it then shows only with the cursor (menus, the pause menu). With this
// window over the game, Windows puts the two pictures together before the monitor gets them. Measured with PresentMon on an
// RX 7900 XTX (4K, 240 Hz, borderless) with the recorder off: 8.6 ms from drawn to on screen without the icon, 15.5 ms with
// it. While recording, hiding it alone did not bring that time down; what else does this isn't known yet.
bool OnScreen(bool shown, bool closing) {
    return shown && (closing || gDuringGameplay || game::CursorShown()) && game::InFront();
}

void Show() {
    statuswindow::View view;
    view.game = static_cast<HWND>(game::WindowHandle());
    // Only with the game in front: a topmost window would otherwise float over whatever the player switched to.
    view.visible = gOnScreen && ux::PictureBytes(gPicture.c_str(), &view.png, &view.pngSize);
    view.text = gLine;
    view.place = gPlace;
    RECT client{};
    double sw = 1920, sh = 1080;
    ux::ScreenSize(&sw, &sh);
    view.scale = view.game && GetClientRect(view.game, &client) && sh > 0 ? client.bottom / sh : 1;
    statuswindow::Update(view, kLayout);
}

}  // namespace

void Frame() {
    // The recorder is read every frame, so a change (ready to active, or to blocked) shows within the frame. Only a
    // status that is the same as the one on screen waits for the next refresh, which follows the game window.
    recording::Status status;
    bool shown = recording::CurrentStatus(status);
    std::string picture = shown ? PictureFor(status) : "", line = shown ? LineFor(status) : "";
    // The game is about to close by itself, whether or not the recorder is on.
    const std::string closing = closeguard::Closing();
    if (!closing.empty()) {
        if (!shown) picture = "recording_ready_256.png";
        line = closing;
        shown = true;
    }
    if (!gPlaceRead) ReadPlace();
    const bool onScreen = OnScreen(shown, !closing.empty());
    const bool draggable = gShown && onScreen && game::CursorShown();
    const statuswindow::Grab grab =
        statuswindow::Drag(draggable, draggable ? static_cast<HWND>(game::WindowHandle()) : nullptr, gPlace);
    if (grab == statuswindow::Grab::Dropped) SavePlace();
    const bool changed = grab == statuswindow::Grab::Held || shown != gShown || onScreen != gOnScreen ||
                         picture != gPicture || line != gLine;
    const double now = game::Seconds();
    if (!changed && now < gNextRefresh) return;
    gNextRefresh = now + kRefreshSeconds;
    gShown = shown;
    gOnScreen = onScreen;
    gPicture = picture;
    gLine = line;
    Show();
}

void ShowDuringGameplay(bool on) { gDuringGameplay = on; }

void ResetPlace(const std::string& pluginId) {
    if (pluginId != kPlugin) return;
    storage::Erase(kPlugin, kKeyX);
    storage::Erase(kPlugin, kKeyY);
    gPlace = {};
    gNextRefresh = 0;
}

void Shutdown() { statuswindow::Shutdown(); }

}
