// How long the game's frames take around the moment a recording ends, for the log: a stutter there shows in host.log, with
// how much of it was the plugin manager's own work on the game's thread. No Windows code, so it can be tested alone.
#pragma once

#include <algorithm>
#include <cstdio>
#include <deque>
#include <string>

namespace recording {

// All on the game's thread. Times are in seconds, on any steady clock.
class HitchWatch {
public:
    static constexpr double kWindow = 1;        // before and after the recording's end (a restart takes the game 1.1 s)

    // The plugin manager's work in this frame begins. Returns the line for the log once a watch is over, else "".
    std::string FrameBegins(double now) {
        std::string line;
        if (begun_ >= 0) {
            const Frame frame{now, now - begun_, worked_, longestPart_, longestPartName_};
            if (endedAt_ >= 0) {
                if (frame.length > after_.length) after_ = frame;
                if (now - endedAt_ >= kWindow) {
                    line = Line();
                    endedAt_ = -1;
                }
            }
            frames_.push_back(frame);
            while (!frames_.empty() && now - frames_.front().at > kWindow) frames_.pop_front();
        }
        begun_ = partAt_ = now;
        worked_ = longestPart_ = 0;
        longestPartName_ = "";
        return line;
    }
    // A part of that work is done.
    void PartEnds(const char* name, double now) {
        if (now - partAt_ > longestPart_) {
            longestPart_ = now - partAt_;
            longestPartName_ = name;
        }
        partAt_ = now;
        worked_ = now - begun_;
    }
    // A recording ended in this frame. One that follows within the window is part of the same watch.
    void RecordingEnds(double now) {
        if (endedAt_ >= 0) return;
        endedAt_ = now;
        before_ = after_ = {};
        for (const Frame& frame : frames_)
            if (frame.length > before_.length) before_ = frame;
    }

private:
    struct Frame {
        double at = 0, length = 0, worked = 0, part = 0;
        const char* partName = "";
    };
    std::string Line() const {
        char text[240];
        std::snprintf(text, sizeof text,
                      "Longest frame of the game in the second after the recording ended: %.1f ms, of which the plugin manager "
                      "%.1f ms (most in %s, %.1f ms); in the second before: %.1f ms",
                      after_.length * 1000, after_.worked * 1000, after_.partName, after_.part * 1000, before_.length * 1000);
        return text;
    }

    std::deque<Frame> frames_;
    Frame before_, after_;
    double begun_ = -1, endedAt_ = -1, partAt_ = 0, worked_ = 0, longestPart_ = 0;
    const char* longestPartName_ = "";
};

inline HitchWatch gHitchWatch;

}
