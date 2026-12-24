// Clicks on the game's own menu buttons, however they came (mouse, keyboard, pad): the click event every WBP_ButtonBase_C
// shares (its HitBox's OnClicked handler, a Blueprint function) is wrapped once, for everyone in the host who asks.
// Game thread only.
#pragma once
#include "../engine.hpp"

namespace gamebutton {

// Called with the WBP_ButtonBase_C clicked, inside the game's own call, outside the host's frame: only read, and set
// flags for the next frame. True: the click goes no further and the game never hears of it.
using Handler = bool (*)(eng::Obj button);
void OnClick(Handler handler);          // once per handler, for good
void Watch();                           // wraps the event, again if its class was loaded anew; call it every frame
bool Watching();
bool IsMainMenuQuit(eng::Obj button);   // the main menu's own "quit" entry (the last of its list)

}  // namespace gamebutton
