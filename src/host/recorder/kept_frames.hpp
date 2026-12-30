// The frames a software AV1 re-encode has finished of the file it is making, so that it can go on after them when the game
// was closed in the middle. The encoder's own state can't be kept, but it isn't needed: what it gives out for each frame of
// the video, in order, is complete up to there, and a new encoder begins with a keyframe that needs nothing before it. So the
// file is the kept frames, then those of the new encoder. Only the frames still inside the old one are made again.
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace recording {

// The frames of one try. They are held in memory and written to `path` when the game closes (or when they get large).
// Any thread may call Save; the rest is the encoding thread's.
class KeptFrames {
public:
    using Bytes = std::vector<uint8_t>;
    // Takes what an earlier session left at `path`, if it was made with the same `key` (everything that decides which frames
    // the file has and how they look).
    KeptFrames(std::wstring path, std::string key);
    const std::string& Key() const { return key_; }
    // An encoder starts, with this sequence header: its file gets the kept frames first, from the beginning. They are
    // forgotten if they were made with another.
    void Begin(const Bytes& header);
    // The time of the last frame there is, -1 when there is none.
    int64_t Last();
    // Whether the next kept frame is the one for `time`. When it is for another, it and those after it are forgotten.
    bool Has(int64_t time);
    // Takes the next kept frame. False, forgetting it and those after it, when it can't be read.
    bool Next(Bytes& frame);
    void Add(int64_t time, const Bytes& frame);
    // Writes what is not in the file yet. How many frames it has now.
    size_t Save();
    void Forget();                      // and the file

private:
    struct OnDisk { int64_t time; uint64_t at; uint32_t size; };
    struct InMemory { int64_t time; Bytes frame; };
    void Load();
    void CutHere();
    bool Write();
    std::mutex lock_;
    const std::wstring path_;
    const std::string key_;
    Bytes header_;
    std::vector<OnDisk> disk_;          // these first
    std::deque<InMemory> memory_;
    uint64_t end_ = 0, held_ = 0;       // where the file's whole frames end; the bytes in memory_
    size_t next_ = 0;
    bool off_ = false;                  // too large for memory, and the disk doesn't take them
};

// The frames of `job`'s try with `key`: those it has already in this session or left in the file at `path`, or none yet.
std::shared_ptr<KeptFrames> KeepFrames(uint64_t job, const std::wstring& path, const std::string& key);
void SaveKeptFrames();                                          // every job's
void ForgetKeptFrames(uint64_t job, const std::wstring& path);  // and the file, also an earlier session's

}
