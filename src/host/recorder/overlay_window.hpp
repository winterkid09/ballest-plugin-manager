#pragma once
#include <windows.h>

#include <cstdint>
#include <memory>
#include <vector>

// A picture over the game in a window of its own: only the player sees it. It isn't part of the game's window, so the
// recorder's capture never holds it, it is marked as excluded from any other, and it lets all clicks through. The window
// belongs to a thread of its own, so showing a new picture doesn't hold up the game.
namespace overlaywindow {
struct Image {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;               // BGRA, rows top down, colours already multiplied by their alpha
};
// `image` with its top left at x, y of the screen; null hides it. Cheap when nothing changed.
void Show(std::shared_ptr<const Image> image, int x, int y);
void Shutdown();                                // takes it down, for good
}
