#include "buffered_stream.hpp"
#include "native_capture.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <system_error>
#include <wrl/client.h>

namespace recording {
namespace {
struct MemorySpan {
    uint64_t end;
    const uint8_t* data;
};
struct MemoryImage {
    Microsoft::WRL::ComPtr<BufferedStream> owner;
    std::map<uint64_t, MemorySpan> spans;
    uint64_t size = 0;

    void Split(uint64_t at) {
        auto it = spans.upper_bound(at);
        if (it == spans.begin()) return;
        --it;
        if (at <= it->first || at >= it->second.end) return;
        const MemorySpan tail{it->second.end, it->second.data + (at - it->first)};
        it->second.end = at;
        spans.emplace(at, tail);
    }
    void Truncate(uint64_t end) {
        Split(end);
        spans.erase(spans.lower_bound(end), spans.end());
        size = end;
    }
    void Put(uint64_t at, const uint8_t* data, uint64_t length) {
        const uint64_t end = at + length;
        Split(at);
        Split(end);
        spans.erase(spans.lower_bound(at), spans.lower_bound(end));
        spans.emplace(at, MemorySpan{end, data});
        size = std::max(size, end);
    }
};

class MemoryReader final : public IStream {
    std::atomic<ULONG> references_{1};
    std::shared_ptr<const MemoryImage> image_;
    uint64_t position_ = 0;
public:
    explicit MemoryReader(std::shared_ptr<const MemoryImage> image, uint64_t position = 0)
        : image_(std::move(image)), position_(position) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_ISequentialStream && iid != IID_IStream) return E_NOINTERFACE;
        *object = static_cast<IStream*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Read(void* data, ULONG count, ULONG* read) override {
        if (read) *read = 0;
        if (!data && count) return STG_E_INVALIDPOINTER;
        const ULONG available = static_cast<ULONG>(std::min<uint64_t>(count, image_->size - std::min(position_, image_->size)));
        auto* out = static_cast<uint8_t*>(data);
        ULONG done = 0;
        while (done < available) {
            auto next = image_->spans.upper_bound(position_);
            if (next != image_->spans.begin()) {
                auto span = std::prev(next);
                if (position_ < span->second.end) {
                    const ULONG n = static_cast<ULONG>(std::min<uint64_t>(available - done, span->second.end - position_));
                    std::memcpy(out + done, span->second.data + (position_ - span->first), n);
                    done += n;
                    position_ += n;
                    continue;
                }
            }
            const uint64_t end = next == image_->spans.end() ? image_->size : next->first;
            const ULONG n = static_cast<ULONG>(std::min<uint64_t>(available - done, end - position_));
            std::memset(out + done, 0, n);
            done += n;
            position_ += n;
        }
        if (read) *read = done;
        return done == count ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER offset, DWORD origin, ULARGE_INTEGER* result) override {
        uint64_t base = 0;
        if (origin == STREAM_SEEK_CUR) base = position_;
        else if (origin == STREAM_SEEK_END) base = image_->size;
        else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
        if (offset.QuadPart < 0) {
            const uint64_t n = static_cast<uint64_t>(-(offset.QuadPart + 1)) + 1;
            if (n > base) return STG_E_INVALIDFUNCTION;
            position_ = base - n;
        } else {
            const uint64_t n = static_cast<uint64_t>(offset.QuadPart);
            if (n > UINT64_MAX - base) return STG_E_INVALIDFUNCTION;
            position_ = base + n;
        }
        if (result) result->QuadPart = position_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream* target, ULARGE_INTEGER count, ULARGE_INTEGER* read, ULARGE_INTEGER* written) override {
        if (!target) return STG_E_INVALIDPOINTER;
        uint8_t bytes[65536];
        uint64_t totalRead = 0, totalWritten = 0;
        HRESULT result = S_OK;
        while (totalRead < count.QuadPart) {
            ULONG got = 0, put = 0;
            const ULONG want = static_cast<ULONG>(std::min<uint64_t>(sizeof bytes, count.QuadPart - totalRead));
            result = Read(bytes, want, &got);
            totalRead += got;
            if (FAILED(result) || !got) break;
            result = target->Write(bytes, got, &put);
            totalWritten += put;
            if (FAILED(result)) break;
            if (put != got) { result = STG_E_WRITEFAULT; break; }
        }
        if (read) read->QuadPart = totalRead;
        if (written) written->QuadPart = totalWritten;
        return FAILED(result) ? result : totalRead == count.QuadPart ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return STG_E_REVERTED; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD) override {
        if (!stat) return E_POINTER;
        std::memset(stat, 0, sizeof *stat);
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = image_->size;
        stat->grfMode = STGM_READ;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream** stream) override {
        if (!stream) return E_POINTER;
        *stream = new (std::nothrow) MemoryReader(image_, position_);
        return *stream ? S_OK : E_OUTOFMEMORY;
    }
};
}

namespace {
// Gives a recording's memory back in small steps. PyroWave holds gigabytes, in thousands of blocks: freeing 3 GB took the
// recording thread 146 ms (measured on Windows), and under Wine other threads waited up to 16 ms for new memory meanwhile.
constexpr size_t kFreeStep = size_t{8} * 1048576;
template <class Operations> void FreeSlowly(Operations& operations) {
    size_t freed = 0;
    while (!operations.empty()) {
        freed += operations.front().data.capacity();
        operations.pop_front();
        if (freed < kFreeStep) continue;
        freed = 0;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        // With the computer short of memory, having it back soon matters more.
        if (!GlobalMemoryStatusEx(&memory) || !MemoryLow(memory.ullAvailPhys, memory.dwMemoryLoad)) Sleep(1);
    }
}
}

BufferedStream::BufferedStream(uint64_t bytesPerSecond, uint64_t maxQueuedBytes, uint64_t maxMemoryBytes, bool memoryOnly)
    : rate_(bytesPerSecond), maxQueuedBytes_(maxQueuedBytes), maxMemoryBytes_(maxMemoryBytes), memoryOnly_(memoryOnly) {}
BufferedStream::~BufferedStream() {
    Discard();
    if (queuedBytes_ > kFreeStep) FreeInBackground();       // one that OpenMemory's readers had been reading
}

HRESULT BufferedStream::QueryInterface(REFIID iid, void** object) {
    if (!object) return E_POINTER;
    *object = nullptr;
    if (iid == IID_IUnknown || iid == IID_ISequentialStream || iid == IID_IStream) {
        *object = static_cast<IStream*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG BufferedStream::AddRef() { return ++references_; }
ULONG BufferedStream::Release() {
    const ULONG left = --references_;
    if (!left) delete this;
    return left;
}
HRESULT BufferedStream::Read(void*, ULONG, ULONG*) { return STG_E_ACCESSDENIED; }
// A write that would pass the memory limit spills to disk and waits, at full write speed, until it fits. Waiting longer
// than this means the disk cannot keep up, and the stream fails rather than let memory grow.
constexpr std::chrono::seconds kMemoryWait{5};
HRESULT BufferedStream::MakeRoom(std::unique_lock<std::mutex>& lock, uint64_t size) {
    HRESULT result = S_OK;
    if (file_ == INVALID_HANDLE_VALUE) result = spillPath_.empty() ? STG_E_MEDIUMFULL : SpillLocked(spillPath_);
    if (SUCCEEDED(result)) {
        pressure_ = true;
        changed_.notify_all();
        drained_.wait_for(lock, kMemoryWait, [&] {
            return FAILED(error_) || cancelling_ || finishing_ || queuedBytes_ == 0 ||
                   queuedBytes_ + size <= maxMemoryBytes_;
        });
        pressure_ = false;
        if (FAILED(error_)) return error_;
        if (cancelling_ || finishing_) return STG_E_WRITEFAULT;
        if (queuedBytes_ == 0 || queuedBytes_ + size <= maxMemoryBytes_) return S_OK;
        result = STG_E_MEDIUMFULL;
    }
    memoryFull_ = true;
    error_ = result;
    return result;
}
HRESULT BufferedStream::Write(const void* data, ULONG size, ULONG* written) {
    if (written) *written = 0;
    if (!data && size) return STG_E_INVALIDPOINTER;
    if (!size) return S_OK;
    if (memoryGuard_) {
        const HRESULT result = memoryGuard_(size);
        if (FAILED(result)) {
            std::lock_guard lock(mutex_);
            if (SUCCEEDED(error_)) error_ = result;
            return result;
        }
    }
    std::unique_lock lock(mutex_);
    if (FAILED(error_)) return error_;
    if (finishing_ || cancelling_ || sealed_ || position_ > UINT64_MAX - size) return STG_E_WRITEFAULT;
    if (memoryOnly_ && maxMemoryBytes_ && size > maxMemoryBytes_ - std::min(maxMemoryBytes_, queuedBytes_)) {
        memoryFull_ = true;
        return error_ = STG_E_MEDIUMFULL;
    }
    if (maxQueuedBytes_ && size > maxQueuedBytes_ - std::min(maxQueuedBytes_, queuedBytes_)) return STG_E_MEDIUMFULL;
    if (maxMemoryBytes_ && queuedBytes_ != 0 && queuedBytes_ + size > maxMemoryBytes_) {
        const HRESULT room = MakeRoom(lock, size);
        if (FAILED(room)) return room;
    }
    try {
        Operation op{position_, {}, false};
        const auto* bytes = static_cast<const uint8_t*>(data);
        op.data.assign(bytes, bytes + size);
        operations_.push_back(std::move(op));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    queuedBytes_ += size;
    position_ += size;
    size_ = std::max(size_, position_);
    if (written) *written = size;
    changed_.notify_one();
    return S_OK;
}
void BufferedStream::SetMemoryGuard(std::function<HRESULT(uint64_t)> guard) {
    std::lock_guard lock(mutex_);
    memoryGuard_ = std::move(guard);
}
HRESULT BufferedStream::Seek(LARGE_INTEGER offset, DWORD origin, ULARGE_INTEGER* position) {
    std::lock_guard lock(mutex_);
    uint64_t base = 0;
    if (origin == STREAM_SEEK_CUR) base = position_;
    else if (origin == STREAM_SEEK_END) base = size_;
    else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
    if (offset.QuadPart < 0) {
        const uint64_t magnitude = static_cast<uint64_t>(-(offset.QuadPart + 1)) + 1;
        if (magnitude > base) return STG_E_INVALIDFUNCTION;
        position_ = base - magnitude;
    } else {
        const uint64_t add = static_cast<uint64_t>(offset.QuadPart);
        if (base > UINT64_MAX - add) return STG_E_INVALIDFUNCTION;
        position_ = base + add;
    }
    if (position) position->QuadPart = position_;
    return S_OK;
}
HRESULT BufferedStream::SetSize(ULARGE_INTEGER size) {
    std::lock_guard lock(mutex_);
    if (FAILED(error_)) return error_;
    if (sealed_) return STG_E_ACCESSDENIED;
    try { operations_.push_back({size.QuadPart, {}, true}); }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    size_ = size.QuadPart;
    changed_.notify_one();
    return S_OK;
}
HRESULT BufferedStream::CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) { return E_NOTIMPL; }
HRESULT BufferedStream::Commit(DWORD) { return S_OK; }
HRESULT BufferedStream::Revert() { return STG_E_REVERTED; }
HRESULT BufferedStream::LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) { return STG_E_INVALIDFUNCTION; }
HRESULT BufferedStream::UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) { return STG_E_INVALIDFUNCTION; }
HRESULT BufferedStream::Stat(STATSTG* stat, DWORD) {
    if (!stat) return E_POINTER;
    std::lock_guard lock(mutex_);
    std::memset(stat, 0, sizeof *stat);
    stat->type = STGTY_STREAM;
    stat->cbSize.QuadPart = size_;
    stat->grfMode = STGM_READWRITE;
    return S_OK;
}
HRESULT BufferedStream::Clone(IStream**) { return E_NOTIMPL; }

HRESULT BufferedStream::Spill(const std::wstring& path) {
    std::lock_guard lock(mutex_);
    return SpillLocked(path);
}
HRESULT BufferedStream::SpillLocked(const std::wstring& path) {
    if (FAILED(error_)) return error_;
    if (sealed_ || memoryOnly_) return STG_E_ACCESSDENIED;
    if (file_ != INVALID_HANDLE_VALUE) return S_OK;
    file_ = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    path_ = path;
    try { worker_ = std::thread(&BufferedStream::Run, this); }
    catch (const std::system_error&) { return E_OUTOFMEMORY; }
    return S_OK;
}
void BufferedStream::SetSpillPath(const std::wstring& path) {
    std::lock_guard lock(mutex_);
    spillPath_ = path;
}
HRESULT BufferedStream::Status() {
    std::lock_guard lock(mutex_);
    return error_;
}
HRESULT BufferedStream::OpenMemory(IStream** stream) {
    if (!stream) return E_POINTER;
    *stream = nullptr;
    std::lock_guard lock(mutex_);
    if (FAILED(error_)) return error_;
    if (sealed_ || cancelling_ || finishing_ || file_ != INVALID_HANDLE_VALUE) return STG_E_INVALIDFUNCTION;
    try {
        auto image = std::make_shared<MemoryImage>();
        image->owner = this;
        for (const auto& op : operations_) {
            if (op.resize) image->Truncate(op.offset);
            else if (!op.data.empty()) image->Put(op.offset, op.data.data(), op.data.size());
        }
        image->Truncate(size_);
        *stream = new (std::nothrow) MemoryReader(std::move(image));
        if (!*stream) return E_OUTOFMEMORY;
        sealed_ = true;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
uint64_t BufferedStream::MemoryBytes() {
    std::lock_guard lock(mutex_);
    return queuedBytes_;
}
uint64_t BufferedStream::FlushedBytes() {
    std::lock_guard lock(mutex_);
    return flushedBytes_;
}
bool BufferedStream::Spilling() {
    std::lock_guard lock(mutex_);
    return file_ != INVALID_HANDLE_VALUE;
}
bool BufferedStream::MemoryLimitExceeded() {
    std::lock_guard lock(mutex_);
    return memoryFull_;
}
void BufferedStream::Accelerate() {
    std::lock_guard lock(mutex_);
    unlimited_ = true;
    changed_.notify_all();
}
void BufferedStream::Run() {
    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();
    double allowance = 0;
    std::unique_lock lock(mutex_);
    while (!cancelling_) {
        if (operations_.empty()) {
            if (finishing_) break;
            changed_.wait(lock);
            last = Clock::now();
            continue;
        }
        Operation& op = operations_.front();
        if (op.resize) {
            LARGE_INTEGER offset{};
            offset.QuadPart = static_cast<LONGLONG>(op.offset);
            lock.unlock();
            const bool ok = SetFilePointerEx(file_, offset, nullptr, FILE_BEGIN) && SetEndOfFile(file_);
            const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            lock.lock();
            if (!ok) error_ = HRESULT_FROM_WIN32(error);
            operations_.pop_front();
        } else {
            const auto now = Clock::now();
            allowance = std::min<double>(static_cast<double>(rate_),
                allowance + std::chrono::duration<double>(now - last).count() * static_cast<double>(rate_));
            last = now;
            // A write waiting for memory to free up, or the end of the recording, is not held to the rate.
            const bool burst = unlimited_ || pressure_;
            if (!burst && allowance < 1) {
                changed_.wait_for(lock, std::chrono::milliseconds(2));
                continue;
            }
            const size_t count = std::min<size_t>(op.data.size() - op.cursor, burst ? 65536 :
                std::min<size_t>(65536, static_cast<size_t>(allowance)));
            LARGE_INTEGER offset{};
            offset.QuadPart = static_cast<LONGLONG>(op.offset);
            DWORD written = 0;
            const uint8_t* bytes = op.data.data() + op.cursor;
            lock.unlock();
            const bool ok = SetFilePointerEx(file_, offset, nullptr, FILE_BEGIN) &&
                WriteFile(file_, bytes, static_cast<DWORD>(count), &written, nullptr) && written == count;
            DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && !error) error = ERROR_WRITE_FAULT;
            lock.lock();
            if (!ok) error_ = HRESULT_FROM_WIN32(error);
            if (!burst) allowance -= static_cast<double>(count);
            if (ok) flushedBytes_ += count;
            if (ok) gBytesToDisk += count;
            op.offset += count;
            op.cursor += count;
            if (op.cursor == op.data.size()) {
                queuedBytes_ -= op.data.size();
                operations_.pop_front();
                drained_.notify_all();
            }
        }
        if (FAILED(error_)) break;
    }
    drained_.notify_all();
}
HRESULT BufferedStream::Finish() {
    {
        std::lock_guard lock(mutex_);
        if (file_ == INVALID_HANDLE_VALUE) return STG_E_INVALIDHANDLE;
        finishing_ = true;
        unlimited_ = true;
        changed_.notify_all();
        drained_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    HRESULT result = Status();
    if (SUCCEEDED(result) && !FlushFileBuffers(file_)) result = HRESULT_FROM_WIN32(GetLastError());
    if (!CloseHandle(file_) && SUCCEEDED(result)) result = HRESULT_FROM_WIN32(GetLastError());
    file_ = INVALID_HANDLE_VALUE;
    path_.clear();
    return result;
}
HRESULT BufferedStream::Discard() {
    {
        std::lock_guard lock(mutex_);
        cancelling_ = true;
        changed_.notify_all();
        drained_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    HRESULT result = S_OK;
    if (file_ != INVALID_HANDLE_VALUE) {
        if (!CloseHandle(file_)) result = HRESULT_FROM_WIN32(GetLastError());
        file_ = INVALID_HANDLE_VALUE;
    }
    if (!path_.empty() && !DeleteFileW(path_.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
        result = HRESULT_FROM_WIN32(GetLastError());
    path_.clear();
    // (OpenMemory's readers read these bytes until they are gone, and the stream with them)
    if (queuedBytes_ > kFreeStep && !sealed_) FreeInBackground();
    return result;
}
void BufferedStream::FreeInBackground() {
    queuedBytes_ = 0;
    try {
        auto operations = std::make_shared<std::deque<Operation>>(std::move(operations_));
        std::thread([operations] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            FreeSlowly(*operations);
        }).detach();
    } catch (const std::exception&) {
        operations_.clear();        // no thread or no memory for one: freed here and now
    }
}

}
