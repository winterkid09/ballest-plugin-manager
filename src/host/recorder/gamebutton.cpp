#include "gamebutton.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "../layout.hpp"
#include "../log.hpp"

using eng::Obj;

namespace gamebutton {
namespace {

const char* const kClicked = "BndEvt__WBP_ButtonBase_Button_33_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature";
using NativeFunction = void (*)(Obj context, uint8_t* frame, void* result);
NativeFunction gOriginal = nullptr;
Obj gFn = nullptr;
bool gFailed = false;
std::vector<Handler> gHandlers;

void Hooked(Obj context, uint8_t* frame, void* result) {
    bool taken = false;
    if (context)
        for (const Handler handler : gHandlers) taken = handler(context) || taken;
    if (!taken) gOriginal(context, frame, result);
}

}  // namespace

void OnClick(Handler handler) {
    if (std::find(gHandlers.begin(), gHandlers.end(), handler) == gHandlers.end()) gHandlers.push_back(handler);
}

void Watch() {
    static ULONGLONG lastLook = 0;
    if (gFailed || GetTickCount64() - lastLook < 2000) return;
    lastLook = GetTickCount64();
    Obj fn = eng::FindFunction(eng::FindClass("WBP_ButtonBase_C"), kClicked);
    if (!fn || fn == gFn) return;
    NativeFunction entry = nullptr;
    std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
    if (entry == &Hooked) {
        gFn = fn;
        return;
    }
    // a Blueprint function: the game exe's interpreter entry (anything else isn't as measured)
    if (!entry || (gOriginal && entry != gOriginal) || !eng::InImage(reinterpret_cast<void*>(entry))) {
        hostlog::Warn("game buttons: their click event isn't as measured; clicks on them can't be seen");
        gFailed = true;
        return;
    }
    gOriginal = entry;
    const NativeFunction hooked = &Hooked;
    std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
    gFn = fn;
}

bool Watching() { return gFn != nullptr; }

// Measured (menubutton.cpp): WBP_MenuTextGroup_C holds a VerticalBox of play, create, customize, settings and quit;
// plugins' entries go in after "play", so quit stays the last. A widget's outer is its tree, whose outer is the widget
// that owns it.
bool IsMainMenuQuit(Obj button) {
    Obj slot = button ? eng::ReadObj(button, "Slot") : nullptr;
    Obj box = slot ? eng::ReadObj(slot, "Parent") : nullptr;
    Obj tree = box ? eng::OuterOf(box) : nullptr;
    Obj group = tree ? eng::OuterOf(tree) : nullptr;
    if (!group || eng::ObjName(eng::ClassOf(group)) != "WBP_MenuTextGroup_C") return false;
    const auto slots = eng::ReadObjArray(box, "Slots");
    return slots.size() >= 5 && slots.back() == slot;
}

}  // namespace gamebutton
