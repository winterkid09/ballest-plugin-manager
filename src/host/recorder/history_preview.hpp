// The small pictures of each recording in the history (history.hpp), kept in the PluginManager data folder: the title card
// of its map (intro.hpp), or its first frame when it has none, and frames from all over it for a slideshow. The title is made
// when the recording is saved, or else the first time it is asked for; the slideshow the first time that is asked for. What
// can't be made is logged and changes nothing else.
#pragma once

#include "reencode.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace recording::history {

constexpr unsigned kPreviewWidth = 320, kPreviewHeight = 180;
constexpr unsigned kSlides = 30;

// The picture's file, "" while there is none. Asked for the first time it is made in the background, and the history's
// Version changes once it is there; what can't be made is not tried again until the next start. Never waits.
std::wstring Preview(uint64_t source);
// The slideshow's files in order, spread evenly over the recording, at most kSlides (fewer when the recording has fewer
// frames); none while there are none. Made in the background when asked for, never during a race. Version doesn't change once
// they are there: ask again. Never waits.
std::vector<std::wstring> Slides(uint64_t source);

// Held by the thread that saves a recording, so that it makes the picture and Preview leaves it alone.
class PreviewClaim {
public:
    explicit PreviewClaim(uint64_t source);
    ~PreviewClaim();
    PreviewClaim(const PreviewClaim&) = delete;
    PreviewClaim& operator=(const PreviewClaim&) = delete;
    void Make();                        // once the source is in memory or on disk
private:
    uint64_t source_;
    bool made_ = false;
};

// The middle of `frame` at 16:9, scaled to kPreviewWidth x kPreviewHeight, written to `path`: a JPEG
// when it ends in .jpg, else a PNG. COM must be running.
bool SavePreview(const VideoFrame& frame, const std::wstring& path);

}
