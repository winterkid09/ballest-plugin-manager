#include "../../src/host/recorder/buffered_stream.hpp"
#include "../../src/host/recorder/native_capture.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>
#include <wrl/client.h>
#include <psapi.h>

int main() {
    using namespace recording;
    assert(!ShouldSpill(79, 1199999999, 120));
    assert(ShouldSpill(79, 1200000000, 120));
    assert(ShouldSpill(80, 0, 120));
    assert(!MemoryExhausted(uint64_t{2048} << 20, 60) && !MemoryExhausted(uint64_t{2048} << 20, 99));
    assert(MemoryExhausted((uint64_t{512} << 20) - 1, 60) && !MemoryExhausted(uint64_t{512} << 20, 60));
    assert(MemoryExhausted(uint64_t{1000} << 20, 95) && !MemoryExhausted(uint64_t{1000} << 20, 94));
    assert(!MemoryExhausted(uint64_t{1024} << 20, 99));
    assert(!MemoryLow(uint64_t{4096} << 20, 84) && MemoryLow(uint64_t{4096} << 20, 85));
    assert(MemoryLow((uint64_t{2048} << 20) - 1, 10) && !MemoryLow(uint64_t{2048} << 20, 10));
    assert(MemoryBufferLimit(73000000, 120) < (uint64_t{1700} << 20) && MemoryBufferLimit(73000000, 120) > (uint64_t{1100} << 20));

    const std::wstring path = L"build\\buffered-stream-test-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    Microsoft::WRL::ComPtr<BufferedStream> stream;
    stream.Attach(new BufferedStream(1000000));
    std::vector<uint8_t> data(4000000, 0x5a);
    ULONG written = 0;
    assert(SUCCEEDED(stream->Write(data.data(), static_cast<ULONG>(data.size()), &written)) && written == data.size());
    LARGE_INTEGER start{};
    assert(SUCCEEDED(stream->Seek(start, STREAM_SEEK_SET, nullptr)));
    const uint8_t header[] = {1, 2, 3};
    assert(SUCCEEDED(stream->Write(header, sizeof header, &written)));
    assert(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES);
    const auto began = std::chrono::steady_clock::now();
    assert(SUCCEEDED(stream->Spill(path)));
    Sleep(600);
    WIN32_FILE_ATTRIBUTE_DATA file{};
    assert(GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file));
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    assert(file.nFileSizeHigh == 0 && file.nFileSizeLow <= seconds * 1000000 + 65536);
    assert(file.nFileSizeLow < data.size());
    const auto flushBegan = std::chrono::steady_clock::now();
    assert(SUCCEEDED(stream->Finish()));
    assert(std::chrono::steady_clock::now() - flushBegan < std::chrono::seconds(3));
    HANDLE input = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    assert(input != INVALID_HANDLE_VALUE);
    DWORD read = 0;
    assert(ReadFile(input, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) && read == data.size());
    assert(data[0] == 1 && data[1] == 2 && data[2] == 3 && data.back() == 0x5a);
    CloseHandle(input);
    assert(DeleteFileW(path.c_str()));

    Microsoft::WRL::ComPtr<BufferedStream> bounded;
    bounded.Attach(new BufferedStream(0, 8));
    const uint8_t queued[8] = {};
    assert(SUCCEEDED(bounded->Write(queued, sizeof queued, &written)) && written == sizeof queued);
    assert(bounded->Write(queued, 1, &written) == STG_E_MEDIUMFULL && written == 0);
    assert(SUCCEEDED(bounded->Discard()));

    // The memory limit: past it, a write spills to the armed path and goes on at full speed instead of growing memory.
    const std::wstring limitedPath = L"build\\buffered-stream-limit-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    Microsoft::WRL::ComPtr<BufferedStream> limited;
    limited.Attach(new BufferedStream(1000, 0, 100000));
    limited->SetSpillPath(limitedPath);
    assert(!limited->Spilling());
    const std::vector<uint8_t> chunk(30000, 0x33);
    for (int i = 0; i < 20; ++i) {
        assert(SUCCEEDED(limited->Write(chunk.data(), static_cast<ULONG>(chunk.size()), &written)));
        assert(limited->MemoryBytes() <= 100000);
        if (i < 3) assert(GetFileAttributesW(limitedPath.c_str()) == INVALID_FILE_ATTRIBUTES);
    }
    assert(GetFileAttributesW(limitedPath.c_str()) != INVALID_FILE_ATTRIBUTES);
    assert(limited->Spilling());
    assert(limited->FlushedBytes() > 0 && !limited->MemoryLimitExceeded());
    assert(SUCCEEDED(limited->Finish()));
    assert(limited->FlushedBytes() == 20 * chunk.size() && limited->MemoryBytes() == 0);
    assert(DeleteFileW(limitedPath.c_str()));

    // With nowhere to spill, a write past the limit fails the stream.
    Microsoft::WRL::ComPtr<BufferedStream> stuck;
    stuck.Attach(new BufferedStream(0, 0, 100));
    assert(SUCCEEDED(stuck->Write(chunk.data(), 60, &written)));
    assert(stuck->Write(chunk.data(), 60, &written) == STG_E_MEDIUMFULL && stuck->MemoryLimitExceeded());
    assert(stuck->Write(chunk.data(), 1, &written) == STG_E_MEDIUMFULL);
    assert(SUCCEEDED(stuck->Discard()));

    // A recording's memory goes back by itself after it is thrown away, without the caller waiting for it.
    const auto committed = [] {
        PROCESS_MEMORY_COUNTERS counters{};
        assert(GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters));
        return static_cast<uint64_t>(counters.PagefileUsage);
    };
    const uint64_t committedBefore = committed();
    Microsoft::WRL::ComPtr<BufferedStream> large;
    large.Attach(new BufferedStream(0));
    const std::vector<uint8_t> picture(300000, 0x44);
    for (int i = 0; i < 1000; ++i) assert(SUCCEEDED(large->Write(picture.data(), static_cast<ULONG>(picture.size()), &written)));
    assert(committed() > committedBefore + 250000000 && large->MemoryBytes() == 300000000);
    assert(SUCCEEDED(large->Discard()) && large->MemoryBytes() == 0);
    large.Reset();
    int waited = 0;
    while (committed() > committedBefore + 30000000 && ++waited < 500) Sleep(10);
    assert(waited < 500);

    Microsoft::WRL::ComPtr<BufferedStream> memory;
    memory.Attach(new BufferedStream(0, 0, 1024));
    const uint8_t initial[] = {1, 2, 3, 4, 5, 6};
    assert(SUCCEEDED(memory->Write(initial, sizeof initial, &written)));
    LARGE_INTEGER at{};
    at.QuadPart = 2;
    assert(SUCCEEDED(memory->Seek(at, STREAM_SEEK_SET, nullptr)));
    const uint8_t patch[] = {9, 8};
    assert(SUCCEEDED(memory->Write(patch, sizeof patch, &written)));
    ULARGE_INTEGER length{};
    length.QuadPart = 5;
    assert(SUCCEEDED(memory->SetSize(length)));
    at.QuadPart = 7;
    assert(SUCCEEDED(memory->Seek(at, STREAM_SEEK_SET, nullptr)));
    assert(SUCCEEDED(memory->Write(patch, 1, &written)));
    Microsoft::WRL::ComPtr<IStream> reader, clone;
    assert(SUCCEEDED(memory->OpenMemory(&reader)));
    assert(memory->Write(patch, 1, &written) == STG_E_WRITEFAULT);
    uint8_t actual[8]{};
    ULONG got = 0;
    assert(SUCCEEDED(reader->Read(actual, 3, &got)) && got == 3);
    assert(SUCCEEDED(reader->Clone(&clone)));
    assert(SUCCEEDED(reader->Read(actual + 3, 5, &got)) && got == 5);
    const uint8_t expected[] = {1, 2, 9, 8, 5, 0, 0, 9};
    assert(std::equal(std::begin(actual), std::end(actual), std::begin(expected)));
    uint8_t cloned[5]{};
    assert(SUCCEEDED(clone->Read(cloned, 5, &got)) && got == 5);
    assert(std::equal(std::begin(cloned), std::end(cloned), std::begin(expected) + 3));
    assert(reader->Read(actual, 1, &got) == S_FALSE && got == 0);

    Microsoft::WRL::ComPtr<BufferedStream> memoryOnly;
    memoryOnly.Attach(new BufferedStream(0, 0, 5, true));
    memoryOnly->SetSpillPath(limitedPath);
    assert(memoryOnly->Spill(limitedPath) == STG_E_ACCESSDENIED);
    assert(memoryOnly->Write(initial, sizeof initial, &written) == STG_E_MEDIUMFULL);
    assert(memoryOnly->MemoryLimitExceeded());
    assert(GetFileAttributesW(limitedPath.c_str()) == INVALID_FILE_ATTRIBUTES);

    Microsoft::WRL::ComPtr<BufferedStream> guarded;
    guarded.Attach(new BufferedStream(0, 0, 0, true));
    int calls = 0;
    guarded->SetMemoryGuard([&](uint64_t bytes) {
        assert(bytes == sizeof initial);
        ++calls;
        return E_OUTOFMEMORY;
    });
    assert(guarded->Write(initial, sizeof initial, &written) == E_OUTOFMEMORY && calls == 1);
    assert(guarded->Status() == E_OUTOFMEMORY);
    std::puts("buffered_stream_test: thresholds, spill rate, PB flush, seeks, raw queue cap and memory limit: ok");
}
