#pragma once
#include <string>

namespace recording {
// save: which PBs are kept ("wr", "top10", "author", "gold", "silver", "bronze" or "pb"). audioKbps: one of 32, 64, 96,
// 128, 160, 192, 256 or 320. reencode: after a kept run,
// encode an MP4 (whatever the recording's format) of at most maxFileMb megabytes, and with deleteOriginal remove the
// recording it was made from. codec: "h264", "h265" or "av1". border: Windows' yellow capture frame around the game.
// hardware: prefer the graphics card's video encoder to a software one. rawOutput stores uncompressed NV12 video in
// MKV (format is forced to MKV and bitrate is unused for capture). autoBitrate: megabits is the plugin's Auto
// value for 10-bit H.265/AV1, so an encoder that only takes 8-bit gets it divided by 1.25. reencodeCodec and
// reencodeHardware choose the re-encode's own encoder ("" uses codec and hardware). Called again while the
// recorder is on, it changes the settings from the next attempt.
bool Enable(int owner, const std::string& plugin, int width, int height, int fps, int megabits, int audioKbps,
            const std::string& directory, const std::string& format, int spillMinutes, const std::string& save,
            int maxFileMb, bool reencode, bool deleteOriginal, const std::string& codec, bool border,
            bool hardware, bool autoBitrate, bool rawOutput, const std::string& reencodeCodec = "",
            bool reencodeHardware = false);
std::string DefaultFolder();                            // %USERPROFILE%\Videos\Ballest, as a full path
std::string ResolveFolder(const std::string& directory); // as Enable reads it: a full path, "" if invalid
bool GameSize(int& width, int& height);                  // the game window's client size
void RemoveOwner(int owner);
void Shutdown();
void Frame();
std::string State(int owner);
std::string Error(int owner);
std::string LastSaved(int owner);
}
