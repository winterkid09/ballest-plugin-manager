#include "../../src/host/recorder/native_capture.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace {

BOOL CALLBACK FindGameWindow(HWND window, LPARAM context)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return TRUE;
    wchar_t path[MAX_PATH]{};
    DWORD length = MAX_PATH;
    bool found = false;
    if (QueryFullProcessImageNameW(process, 0, path, &length)) {
        const std::wstring fullPath(path, length);
        const std::size_t slash = fullPath.find_last_of(L"\\/");
        const std::wstring name = fullPath.substr(slash == std::wstring::npos ? 0 : slash + 1);
        found = _wcsicmp(name.c_str(), L"Ballest-Win64-Shipping.exe") == 0;
    }
    CloseHandle(process);
    if (found) {
        *reinterpret_cast<HWND*>(context) = window;
        return FALSE;
    }
    return TRUE;
}

bool WaitFor(const std::shared_ptr<recording::CaptureState>& state, bool ready)
{
    const ULONGLONG deadline = GetTickCount64() + 30000;
    while (GetTickCount64() < deadline) {
        {
            std::lock_guard lock(state->mutex);
            if (!state->error.empty()) {
                std::fprintf(stderr, "%s\n", state->error.c_str());
                return false;
            }
            if (state->ready == ready) return true;
        }
        Sleep(10);
    }
    std::fprintf(stderr, "timed out waiting for capture worker\n");
    return false;
}

void Enqueue(const std::shared_ptr<recording::CaptureState>& state, recording::Command command)
{
    std::lock_guard lock(state->mutex);
    state->commands.push_back(std::move(command));
}

std::string Saved(const std::shared_ptr<recording::CaptureState>& state) {
    std::lock_guard lock(state->paths->mutex);
    return state->paths->saved;
}
bool WaitForSave(const std::shared_ptr<recording::CaptureState>& state)
{
    const ULONGLONG deadline = GetTickCount64() + 60000;
    while (GetTickCount64() < deadline) {
        {
            std::lock_guard lock(state->mutex);
            if (!state->error.empty()) {
                std::fprintf(stderr, "%s\n", state->error.c_str());
                return false;
            }
            if (!state->recording && !Saved(state).empty()) return true;
        }
        Sleep(10);
    }
    std::fprintf(stderr, "timed out waiting for captured output\n");
    return false;
}

}

namespace hostlog {
std::wstring DataDir() { return L"build"; }
void Write(const char* level, const std::string& source, const std::string& message)
{
    std::printf("[%s] [%s] %s\n", level, source.c_str(), message.c_str());
}
}

int main(int argc, char** argv)
{
    if (argc != 6) {
        std::fprintf(stderr, "usage: vmaf_capture_test width height fps Mbps seconds\n");
        return 2;
    }
    const unsigned width = static_cast<unsigned>(std::stoul(argv[1]));
    const unsigned height = static_cast<unsigned>(std::stoul(argv[2]));
    const unsigned fps = static_cast<unsigned>(std::stoul(argv[3]));
    const unsigned bitrate = static_cast<unsigned>(std::stoul(argv[4])) * 1000000;
    const unsigned seconds = static_cast<unsigned>(std::stoul(argv[5]));
    if (width < 256 || height < 144 || (width & 1) || (height & 1) || !fps || !seconds || bitrate < 1000000) {
        std::fprintf(stderr, "invalid dimensions, frame rate, bitrate, or duration\n");
        return 2;
    }
    HWND window = nullptr;
    EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&window));
    if (!window) {
        std::fprintf(stderr, "could not find the sandboxed Ballest window\n");
        return 1;
    }

    const std::string tag = std::to_string(GetTickCount64());
    const std::wstring stem = L"build\\vmaf\\testmap-" + std::wstring(tag.begin(), tag.end());
    const std::wstring rawPath = stem + L".p010";
    const std::wstring temporaryPath = stem + L".tmp.mkv";
    const std::wstring outputPath = stem + L".mkv";
    FILE* raw = _wfopen(rawPath.c_str(), L"wb");
    if (!raw) {
        std::fprintf(stderr, "could not create raw reference file\n");
        return 1;
    }

    auto state = std::make_shared<recording::CaptureState>();
    state->options.window = window;
    state->options.width = width;
    state->options.height = height;
    state->options.fps = fps;
    state->options.bitrate = bitrate;
    state->options.audioBitrate = 32000;
    state->options.codec = recording::Codec::AV1;
    state->options.hardware = false;
    state->options.mp4 = false;
    state->options.directory = L"build\\vmaf";
    uint64_t frames = 0;
    state->rawFrameSink = [&](const uint8_t* pixels, std::size_t size) {
        const bool ok = std::fwrite(pixels, 1, size, raw) == size;
        if (ok) ++frames;
        return ok;
    };

    std::thread worker(recording::CaptureWorker, state);
    bool ok = WaitFor(state, true);
    const recording::Clip clip{1, temporaryPath, "testmap", 0, outputPath};
    if (ok) {
        Enqueue(state, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        std::printf("Recording %u seconds at %ux%u %u fps, %u Mbps; use slow, medium, and fast camera turns.\n",
                    seconds, width, height, fps, bitrate / 1000000);
        Sleep(seconds * 1000);
        Enqueue(state, {recording::Command::Finish, clip, true, recording::CaptureClock()});
        ok = WaitForSave(state);
    }
    state->stop = true;
    worker.join();
    while (state->saves.load() != 0) Sleep(20);
    const bool rawOk = std::fclose(raw) == 0;
    {
        std::lock_guard lock(state->mutex);
        if (!state->error.empty()) {
            std::fprintf(stderr, "%s\n", state->error.c_str());
            ok = false;
        }
    }
    if (!rawOk) {
        std::fprintf(stderr, "could not finish writing raw reference file\n");
        ok = false;
    }
    if (!ok) return 1;

    const HANDLE output = CreateFileW(outputPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "capture output was not saved\n");
        return 1;
    }
    CloseHandle(output);
    std::printf("frames: %llu\nraw: build\\vmaf\\testmap-%s.p010\nencoded: build\\vmaf\\testmap-%s.mkv\n",
                static_cast<unsigned long long>(frames), tag.c_str(), tag.c_str());
    return frames ? 0 : 1;
}
