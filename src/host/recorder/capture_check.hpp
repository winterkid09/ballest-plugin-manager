#pragma once

#include <string>
#include <windows.h>

namespace recording {

// What the recorder throws when a step fails; `message` is shown to the player.
struct Failure { std::string message; };
// Throws Failure naming `operation` (and the HRESULT) when `result` is a failure.
void Check(HRESULT result, const char* operation);
// Throws Failure naming `operation` when `ok` is false.
void Require(bool ok, const char* operation);

}
