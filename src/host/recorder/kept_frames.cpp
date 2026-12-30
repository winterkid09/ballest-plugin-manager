#include "kept_frames.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <map>
#include <utility>

#include "../log.hpp"

namespace recording {
namespace {
// The file: "BKF1", then the key and the sequence header, each after its length, then the frames: time, length, a sum of the
// bytes, the bytes. A frame that was not completely written ends it.
constexpr char kMagic[4] = {'B', 'K', 'F', '1'};
constexpr size_t kFrameHead = 8 + 4 + 4;
constexpr uint32_t kLargest = 256u << 20;           // no frame, key or header is larger
constexpr uint64_t kMostHeld = 128ull << 20;        // in memory: from there on what there is goes to the file

uint32_t Sum(const uint8_t* bytes, size_t size) {
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < size; ++i) sum = (sum ^ bytes[i]) * 16777619u;
    return sum;
}
class File {
public:
    File(const std::wstring& path, bool write)
        : file_(CreateFileW(path.c_str(), GENERIC_READ | (write ? GENERIC_WRITE : 0), FILE_SHARE_READ, nullptr,
                            write ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~File() { if (*this) CloseHandle(file_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    explicit operator bool() const { return file_ != INVALID_HANDLE_VALUE; }
    bool Seek(uint64_t at) {
        LARGE_INTEGER to{};
        to.QuadPart = static_cast<LONGLONG>(at);
        return SetFilePointerEx(file_, to, nullptr, FILE_BEGIN) != FALSE;
    }
    bool Read(void* to, uint32_t size) {
        DWORD got = 0;
        return ReadFile(file_, to, size, &got, nullptr) && got == size;
    }
    bool Write(const void* from, size_t size) {
        DWORD put = 0;
        return WriteFile(file_, from, static_cast<DWORD>(size), &put, nullptr) && put == size;
    }
    bool EndHere() { return SetEndOfFile(file_) != FALSE; }
    bool Flush() { return FlushFileBuffers(file_) != FALSE; }
    // A length and that many bytes.
    bool ReadBlock(std::vector<uint8_t>& block) {
        uint32_t size = 0;
        if (!Read(&size, sizeof size) || size > kLargest) return false;
        block.resize(size);
        return !size || Read(block.data(), size);
    }
    bool WriteBlock(const void* bytes, size_t size) {
        const uint32_t length = static_cast<uint32_t>(size);
        return Write(&length, sizeof length) && (!size || Write(bytes, size));
    }

private:
    HANDLE file_;
};

std::mutex gLock;
std::map<uint64_t, std::shared_ptr<KeptFrames>> gKept;      // by job
}

KeptFrames::KeptFrames(std::wstring path, std::string key) : path_(std::move(path)), key_(std::move(key)) { Load(); }

void KeptFrames::Load() {
    File file(path_, false);
    if (!file) return;
    char magic[4];
    Bytes key, frame;
    if (!file.Read(magic, sizeof magic) || std::memcmp(magic, kMagic, sizeof magic) != 0 || !file.ReadBlock(key) ||
        std::string(key.begin(), key.end()) != key_ || !file.ReadBlock(header_) || header_.empty()) {
        header_.clear();
        return;
    }
    end_ = sizeof magic + 4 + key.size() + 4 + header_.size();
    for (;;) {
        uint8_t head[kFrameHead];
        OnDisk one{};
        uint32_t sum = 0;
        if (!file.Read(head, sizeof head)) break;
        std::memcpy(&one.time, head, 8);
        std::memcpy(&one.size, head + 8, 4);
        std::memcpy(&sum, head + 12, 4);
        if (!one.size || one.size > kLargest || (!disk_.empty() && one.time <= disk_.back().time)) break;
        frame.resize(one.size);
        if (!file.Read(frame.data(), one.size) || Sum(frame.data(), frame.size()) != sum) break;
        one.at = end_ + kFrameHead;
        end_ = one.at + one.size;
        disk_.push_back(one);
    }
}

void KeptFrames::Begin(const Bytes& header) {
    std::lock_guard lock(lock_);
    next_ = 0;
    if (header_ == header) return;
    CutHere();
    header_ = header;
}
int64_t KeptFrames::Last() {
    std::lock_guard lock(lock_);
    return !memory_.empty() ? memory_.back().time : !disk_.empty() ? disk_.back().time : -1;
}
void KeptFrames::CutHere() {
    if (next_ < disk_.size()) {
        end_ = next_ ? disk_[next_ - 1].at + disk_[next_ - 1].size : 0;     // (0: the file is written anew)
        disk_.resize(next_);
    }
    while (disk_.size() + memory_.size() > next_) {
        held_ -= memory_.back().frame.size();
        memory_.pop_back();
    }
}
bool KeptFrames::Has(int64_t time) {
    std::lock_guard lock(lock_);
    if (next_ >= disk_.size() + memory_.size()) return false;
    if ((next_ < disk_.size() ? disk_[next_].time : memory_[next_ - disk_.size()].time) == time) return true;
    CutHere();
    return false;
}
bool KeptFrames::Next(Bytes& frame) {
    std::lock_guard lock(lock_);
    if (next_ >= disk_.size() + memory_.size()) return false;
    if (next_ >= disk_.size()) {
        frame = memory_[next_++ - disk_.size()].frame;
        return true;
    }
    const OnDisk& one = disk_[next_];
    File file(path_, false);
    frame.resize(one.size);
    if (!file || !file.Seek(one.at) || !file.Read(frame.data(), one.size)) {
        CutHere();
        return false;
    }
    ++next_;
    return true;
}
void KeptFrames::Add(int64_t time, const Bytes& frame) {
    std::lock_guard lock(lock_);
    if (off_ || frame.empty()) return;
    memory_.push_back({time, frame});
    held_ += frame.size();
    next_ = disk_.size() + memory_.size();
    if (held_ > kMostHeld && !Write()) {
        hostlog::Write("warn", "re-encoder", "The re-encode's finished frames can't be written to disk: it starts this file again if the game is closed");
        off_ = true;
        memory_.clear();
        held_ = 0;
        next_ = disk_.size();
    }
}
bool KeptFrames::Write() {
    if (memory_.empty()) return true;
    File file(path_, true);
    if (!file) return false;
    uint64_t end = end_;
    if (!end) {
        if (header_.empty() || !file.Seek(0) || !file.EndHere() || !file.Write(kMagic, sizeof kMagic) || !file.WriteBlock(key_.data(), key_.size()) ||
            !file.WriteBlock(header_.data(), header_.size())) return false;
        end = sizeof kMagic + 4 + key_.size() + 4 + header_.size();
    } else if (!file.Seek(end) || !file.EndHere()) return false;
    std::vector<OnDisk> written;
    for (const InMemory& one : memory_) {
        uint8_t head[kFrameHead];
        const uint32_t size = static_cast<uint32_t>(one.frame.size()), sum = Sum(one.frame.data(), one.frame.size());
        std::memcpy(head, &one.time, 8);
        std::memcpy(head + 8, &size, 4);
        std::memcpy(head + 12, &sum, 4);
        if (!file.Write(head, sizeof head) || !file.Write(one.frame.data(), one.frame.size())) return false;
        written.push_back({one.time, end + kFrameHead, size});
        end += kFrameHead + size;
    }
    if (!file.Flush()) return false;
    disk_.insert(disk_.end(), written.begin(), written.end());
    memory_.clear();
    held_ = 0;
    end_ = end;
    return true;
}
size_t KeptFrames::Save() {
    std::lock_guard lock(lock_);
    if (!Write()) hostlog::Write("warn", "re-encoder", "The re-encode's finished frames could not be written to disk");
    return disk_.size();
}
void KeptFrames::Forget() {
    std::lock_guard lock(lock_);
    next_ = 0;
    CutHere();
    off_ = true;
    DeleteFileW(path_.c_str());
}

std::shared_ptr<KeptFrames> KeepFrames(uint64_t job, const std::wstring& path, const std::string& key) {
    std::lock_guard lock(gLock);
    std::shared_ptr<KeptFrames>& kept = gKept[job];
    if (!kept || kept->Key() != key) kept = std::make_shared<KeptFrames>(path, key);
    return kept;
}
void SaveKeptFrames() {
    std::map<uint64_t, std::shared_ptr<KeptFrames>> all;
    {
        std::lock_guard lock(gLock);
        all = gKept;
    }
    for (const auto& [job, kept] : all)
        if (const size_t frames = kept->Save())
            hostlog::Write("info", "re-encoder", "The " + std::to_string(frames) + " frames the re-encode has finished are kept for the next start");
}
void ForgetKeptFrames(uint64_t job, const std::wstring& path) {
    std::shared_ptr<KeptFrames> kept;
    {
        std::lock_guard lock(gLock);
        if (const auto found = gKept.find(job); found != gKept.end()) {
            kept = std::move(found->second);
            gKept.erase(found);
        }
    }
    if (kept) kept->Forget();
    DeleteFileW(path.c_str());
}

}
