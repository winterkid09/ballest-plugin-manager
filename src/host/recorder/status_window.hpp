#pragma once
#include <windows.h>

#include <cstddef>
#include <string>

// The recorder's status picture and text, in a window of their own: a topmost popup laid over a corner of
// the game window (the player can drag it anywhere on it). It is not part of the game's window, so the game-window capture (Windows.Graphics.Capture) never
// holds it, and it is also marked as excluded from any capture.
namespace statuswindow {
// All in the UI's units (what ux::ScreenSize reports); `scale` in View turns them into pixels.
struct Layout {
    double iconSize, marginLeft, bottomOffset, gap, textSize;
};
// Where the player dragged it: the icon's middle, as fractions of the game window's width and height (so that it is in the
// same place at any size). Not set: where Layout puts it.
struct Place {
    bool set = false;
    double x = 0, y = 0;
};
struct View {
    HWND game = nullptr;
    const unsigned char* png = nullptr;     // the picture, as a PNG; must stay valid (it is compared by address)
    std::size_t pngSize = 0;
    std::string text;                       // UTF-8
    double scale = 1;                       // pixels per UI unit
    bool visible = false;
    Place place;
};
// Draws `view` in the game window's client area, the text left of the icon when that is on the right half, redrawing only what changed; hides the window when `view` is
// not visible or the game window is hidden or minimized. Call it from the thread that owns the window (the game thread).
void Update(const View& view, const Layout& layout);
// Lets the player drag it: call it every frame, with `allowed` while the cursor is on screen. It takes clicks only while the
// pointer is on it, and lets them through to the game otherwise. While it is Held, `place` follows the pointer (call Update).
enum class Grab { None, Held, Dropped };
Grab Drag(bool allowed, HWND game, Place& place);
void Shutdown();
}
