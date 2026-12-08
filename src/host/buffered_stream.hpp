#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <objidl.h>

namespace recording {

class BufferedStream final : public IStream {
public:
    explicit BufferedStream(uint64_t bytesPerSecond, uint64_t maxQueuedBytes = 0);
    ~BufferedStream();
    HRESULT Spill(const std::wstring& path);
    void Accelerate();
    HRESULT Finish();
    HRESULT Status();
    HRESULT Discard();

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
    std::atomic<ULONG> references_{1};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Operation> operations_;
    std::thread worker_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::wstring path_;
    uint64_t position_ = 0, size_ = 0, rate_, queuedBytes_ = 0, maxQueuedBytes_ = 0;
    bool finishing_ = false, cancelling_ = false, unlimited_ = false;
    HRESULT error_ = S_OK;
};

}
