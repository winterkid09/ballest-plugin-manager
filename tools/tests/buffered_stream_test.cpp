#include "../../src/host/buffered_stream.hpp"
#include "../../src/host/native_capture.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>
#include <wrl/client.h>

int main() {
    using namespace recording;
    assert(!ShouldSpill(79, 1199999999, 120));
    assert(ShouldSpill(79, 1200000000, 120));
    assert(ShouldSpill(80, 0, 120));
    assert(!MemoryExhausted(94) && MemoryExhausted(95));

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
    std::puts("buffered_stream_test: thresholds, spill rate, PB flush, seeks and raw queue cap: ok");
}
