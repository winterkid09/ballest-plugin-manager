#include "buffered_stream.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <new>
#include <system_error>

namespace recording {

BufferedStream::BufferedStream(uint64_t bytesPerSecond, uint64_t maxQueuedBytes)
    : rate_(bytesPerSecond), maxQueuedBytes_(maxQueuedBytes) {}
BufferedStream::~BufferedStream() { Discard(); }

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
HRESULT BufferedStream::Write(const void* data, ULONG size, ULONG* written) {
    if (written) *written = 0;
    if (!data && size) return STG_E_INVALIDPOINTER;
    if (!size) return S_OK;
    std::lock_guard lock(mutex_);
    if (FAILED(error_)) return error_;
    if (finishing_ || cancelling_ || position_ > UINT64_MAX - size) return STG_E_WRITEFAULT;
    if (maxQueuedBytes_ && size > maxQueuedBytes_ - std::min(maxQueuedBytes_, queuedBytes_)) return STG_E_MEDIUMFULL;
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
    if (FAILED(error_)) return error_;
    if (file_ != INVALID_HANDLE_VALUE) return S_OK;
    file_ = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    path_ = path;
    try { worker_ = std::thread(&BufferedStream::Run, this); }
    catch (const std::system_error&) { return E_OUTOFMEMORY; }
    return S_OK;
}
HRESULT BufferedStream::Status() {
    std::lock_guard lock(mutex_);
    return error_;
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
            if (!unlimited_ && allowance < 1) {
                changed_.wait_for(lock, std::chrono::milliseconds(2));
                continue;
            }
            const size_t count = std::min<size_t>(op.data.size() - op.cursor, unlimited_ ? 65536 :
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
            if (!unlimited_) allowance -= static_cast<double>(count);
            op.offset += count;
            op.cursor += count;
            if (op.cursor == op.data.size()) {
                queuedBytes_ -= op.data.size();
                operations_.pop_front();
            }
        }
        if (FAILED(error_)) break;
    }
}
HRESULT BufferedStream::Finish() {
    {
        std::lock_guard lock(mutex_);
        if (file_ == INVALID_HANDLE_VALUE) return STG_E_INVALIDHANDLE;
        finishing_ = true;
        unlimited_ = true;
        changed_.notify_all();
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
    return result;
}

}
