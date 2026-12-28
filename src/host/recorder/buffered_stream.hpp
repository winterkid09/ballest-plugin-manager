#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <objidl.h>

namespace recording {

// Bytes of recordings written to disk since the game started: whoever waits for a write sees by it that it goes on.
inline std::atomic<uint64_t> gBytesToDisk{0};

// maxQueuedBytes: a write that would put more than this in memory fails at once (0: no such limit).
// maxMemoryBytes: a hard limit on the bytes held in memory. A write that would pass it makes the stream spill to the
// path given by SetSpillPath (if it has not yet) and write at full speed until the data fits; if the disk cannot take it
// in time, the stream fails with STG_E_MEDIUMFULL and MemoryLimitExceeded() is true (0: no such limit).
class BufferedStream final : public IStream {
public:
    explicit BufferedStream(uint64_t bytesPerSecond, uint64_t maxQueuedBytes = 0, uint64_t maxMemoryBytes = 0,
                            bool memoryOnly = false);
    ~BufferedStream();
    HRESULT Spill(const std::wstring& path);
    // Where a write that passes the memory limit spills to; the file is only made then (or by Spill).
    void SetSpillPath(const std::wstring& path);
    void Accelerate();
    HRESULT Finish();
    HRESULT Status();
    // Throws the recording away. Its memory is given back a little at a time by a thread of its own, so this
    // doesn't wait for it.
    HRESULT Discard();
    // Freezes an unspilled recording and opens a seekable, read-only view without copying its payload.
    HRESULT OpenMemory(IStream** stream);
    void SetMemoryGuard(std::function<HRESULT(uint64_t)> guard);
    uint64_t MemoryBytes();         // held in memory, not yet written to the file
    uint64_t FlushedBytes();        // written to the file so far
    bool Spilling();
    bool MemoryLimitExceeded();     // the stream failed because the disk could not empty the memory in time

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE Read(void*, ULONG, ULONG*) override;
    HRESULT STDMETHODCALLTYPE Write(const void* data, ULONG size, ULONG* written) override;
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER offset, DWORD origin, ULARGE_INTEGER* position) override;
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override;
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override;
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override;
    HRESULT STDMETHODCALLTYPE Revert() override;
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override;
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override;
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override;

private:
    struct Operation {
        uint64_t offset;
        std::vector<uint8_t> data;
        bool resize = false;
        size_t cursor = 0;
    };
    void Run();
    void FreeInBackground();
    HRESULT SpillLocked(const std::wstring& path);
    HRESULT MakeRoom(std::unique_lock<std::mutex>& lock, uint64_t size);
    std::atomic<ULONG> references_{1};
    std::mutex mutex_;
    std::condition_variable changed_, drained_;
    std::deque<Operation> operations_;
    std::thread worker_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::wstring path_, spillPath_;
    uint64_t position_ = 0, size_ = 0, rate_, queuedBytes_ = 0, flushedBytes_ = 0, maxQueuedBytes_ = 0,
             maxMemoryBytes_ = 0;
    bool finishing_ = false, cancelling_ = false, unlimited_ = false, pressure_ = false, memoryFull_ = false;
    bool sealed_ = false;
    bool memoryOnly_ = false;
    std::function<HRESULT(uint64_t)> memoryGuard_;
    HRESULT error_ = S_OK;
};

}
