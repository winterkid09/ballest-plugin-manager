#pragma once
#include <windows.h>

#include <cstddef>
#include <memory>

#include "intro.hpp"

// The recorder's status bar (its icon, a word, and the chevron that opens the recorder's menu) in a window of its own: a
// topmost popup laid over the game window. It is not part of the game's window, so the game-window capture
// (Windows.Graphics.Capture) never holds it, and it is also marked as excluded from any capture.
namespace statuswindow {
struct View {
    HWND game = nullptr;
    const unsigned char* png = nullptr;     // the picture, as a PNG; must stay valid (it is compared by address); null: none
    std::size_t pngSize = 0;
    const unsigned char* chevron = nullptr; // the same for the chevron; null for a bar without
    std::size_t chevronSize = 0;
    std::shared_ptr<const recording::intro::Line> text;     // (compared by address too)
    bool lines = false;                     // the two lines that drag a menu, in the text's place
    double scale = 1;                       // pixels per UI unit
    double x = 0, y = 0;                    // the middle of its top edge in the game window, in UI units
    bool visible = false;
};
// Draws `view` in the game window's client area, moved as little as it takes to lie inside it, redrawing only what
// changed (sizes: placement::kBar); hides the window when `view` is not visible or the game window is hidden or minimized.
// Call it from the thread that owns the window (the game thread).
void Update(const View& view);
// Where the top left of the picture is, in UI units, when `view` is drawn with one and a chevron (neither has to be given).
bool PictureAt(const View& view, double* x, double* y);
// Lets the player drag and click it: call it every frame, with `allowed` while the cursor is on screen. It takes clicks
// only while the pointer is on it, and lets them through to the game otherwise. While it is Held, `x` and `y` are where it
// is dragged to, as in View (call Update). Clicked: pressed and let go without being dragged.
enum class Grab { None, Held, Dropped, Clicked };
Grab Drag(bool allowed, HWND game, double scale, double* x, double* y);
void Shutdown();
}
