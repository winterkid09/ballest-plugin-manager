// Read-only access to the game's own GameUserSettings.ini (%LOCALAPPDATA%\Ballest\Saved\Config\Windows), the
// standard Unreal file its options menu saves to. Used so the recorder's Auto controls can follow the game's own
// frame rate limit and resolution instead of the OS/display.
#pragma once

namespace gameusersettings {

// FrameRateLimit, as the game's options menu wrote it. False if the file or key is missing/unreadable; `fps` is 0
// when the game itself is uncapped.
bool FrameRateLimit(double& fps);
// ResolutionSizeX/ResolutionSizeY. False if the file or either key is missing/unreadable, or either is not positive.
bool Resolution(int& width, int& height);

}  // namespace gameusersettings
