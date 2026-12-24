#include "../../src/host/recorder/history.hpp"
#include "../../src/host/recorder/native_capture.hpp"
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/reencode.hpp"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <mmsystem.h>
#include <thread>
#include <vector>

namespace hostlog {
std::wstring DataDir() { return L"build"; }
void Write(const char* level, const std::string& source, const std::string& message) {
    std::printf("[%s] [%s] %s\n", level, source.c_str(), message.c_str());
}
}
namespace {
LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT rect{};
        GetClientRect(window, &rect);
        // Part of the picture changes every frame, so the video costs bits as a game picture does and a size cap has
        // video to cut, while staying compressible (fully fresh noise at 1080p overshoots any bitrate).
        static std::vector<uint32_t> noise(32 * 18);
        static uint32_t seed = 1;
        static const bool slowPattern = std::getenv("TEST_SLOW_PATTERN") != nullptr;
        for (size_t i = 0; i < noise.size(); ++i) {
            seed = seed * 1664525 + 1013904223;
            if ((seed >> (slowPattern ? 24 : 29)) == 0) noise[i] = seed >> 5;
        }
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), 32, -18, 1, 32, BI_RGB};
        StretchDIBits(dc, 0, 0, rect.right, rect.bottom, 0, 0, 32, 18, noise.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
bool Pump(const std::shared_ptr<recording::CaptureState>& state, double seconds, bool waitReady = false) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000);
    while (GetTickCount64() < end) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        InvalidateRect(state->options.window, nullptr, FALSE);
        {
            std::lock_guard lock(state->mutex);
            if (!state->error.empty()) { std::fprintf(stderr, "%s\n", state->error.c_str()); return false; }
            if (waitReady && state->ready) return true;
        }
        Sleep(5);
    }
    return !waitReady;
}
std::string Saved(const std::shared_ptr<recording::CaptureState>& state) {
    std::lock_guard lock(state->paths->mutex);
    return state->paths->saved;
}
bool WaitForSave(const std::shared_ptr<recording::CaptureState>& state, const std::string& previous) {
    const ULONGLONG end = GetTickCount64() + 10 * 60 * 1000;
    while (GetTickCount64() < end) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        InvalidateRect(state->options.window, nullptr, FALSE);
        {
            std::lock_guard lock(state->mutex);
            if (!state->error.empty()) {
                std::fprintf(stderr, "%s\n", state->error.c_str());
                return false;
            }
            if (state->saves == 0 && !Saved(state).empty() && Saved(state) != previous) return true;
        }
        Sleep(5);
    }
    std::fprintf(stderr, "timed out waiting for the PB save\n");
    return false;
}
void Enqueue(const std::shared_ptr<recording::CaptureState>& state, recording::Command command) {
    std::lock_guard lock(state->mutex);
    state->commands.push_back(std::move(command));
}
}

int main(int argc, char** argv) {
    if (argc < 5 || argc > 8) { std::fprintf(stderr, "native_capture_test width height fps mp4|mkv [Mbps] [h264|h265|av1[-hw]|raw|pyrowave] [quick|capture]\n"); return 2; }
    const bool rawTest = argc >= 7 && std::string(argv[6]) == "raw";
    const bool captureOnly = argc == 8 && std::string(argv[7]) == "capture";
    const bool full = !(argc == 8 && std::string(argv[7]) == "quick");  // quick: only record and re-encode
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BallestRecorderTest";
    if (!RegisterClassW(&wc)) return 1;
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE, wc.lpszClassName, L"Recorder test", WS_POPUP,
                                  50, 50, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return 1;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    HWAVEOUT audio = nullptr;
    if (waveOutOpen(&audio, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return 1;
    std::vector<int16_t> samples(48000 * 2);
    for (size_t i = 0; i < samples.size() / 2; ++i)
        samples[i * 2] = samples[i * 2 + 1] = static_cast<int16_t>(std::sin(double(i) * 440 * 6.283185307 / 48000) * 8);  // about -72 dBFS: captured but inaudible
    WAVEHDR sound{};
    sound.lpData = reinterpret_cast<char*>(samples.data());
    sound.dwBufferLength = static_cast<DWORD>(samples.size() * 2);
    sound.dwFlags = WHDR_BEGINLOOP | WHDR_ENDLOOP;
    sound.dwLoops = 100;
    waveOutPrepareHeader(audio, &sound, sizeof sound);
    waveOutWrite(audio, &sound, sizeof sound);
    auto state = std::make_shared<recording::CaptureState>();
    std::atomic<unsigned> framesSeen{0};
    state->rawFrameSink = [&](const uint8_t*, size_t) {
        ++framesSeen;
        return true;
    };
    state->options.window = window;
    state->options.width = static_cast<unsigned>(std::stoul(argv[1]));
    state->options.height = static_cast<unsigned>(std::stoul(argv[2]));
    state->options.fps = static_cast<unsigned>(std::stoul(argv[3]));
    if (argc >= 6) state->options.bitrate = static_cast<unsigned>(std::stoul(argv[5])) * 1000000;
    if (argc >= 7) {
        const std::string codec = argv[6];  // h264, h265 or av1, with "-hw" for the graphics card's encoder, "-auto" for an Auto bitrate
        state->options.hardware = codec.find("-hw") != std::string::npos;
        state->options.autoBitrate = codec.find("-auto") != std::string::npos;
        state->options.pyrowave = codec == "pyrowave";
        state->options.codec = codec.rfind("h265", 0) == 0 ? recording::Codec::H265 : codec.rfind("av1", 0) == 0 ? recording::Codec::AV1 : recording::Codec::H264;
    }
    state->options.mp4 = std::string(argv[4]) == "mp4";
    state->options.rawOutput = rawTest;
    if (const char* mib = std::getenv("TEST_BUFFER_MIB"))
        state->options.bufferBytes = std::stoull(mib) * 1048576;
    const char* memoryMode = std::getenv("TEST_MEMORY_REENCODE");
    if (memoryMode) {
        state->options.reencode = state->options.reencodeMemory = true;
        state->options.deleteOriginal = std::string(memoryMode) == "delete";
        state->options.bufferBytes = uint64_t{64} * 1048576;
        state->options.reencodeCodec = recording::Codec::H264;
        state->options.reencodeHardware = false;
    }
    if (rawTest || state->options.pyrowave) state->options.mp4 = false;
    if (!memoryMode) {
        state->options.reencodeCodec = state->options.codec;  // re-encode with the recording's encoder, as before
        state->options.reencodeHardware = state->options.hardware;
    }
    state->options.directory = L"build";
    const std::wstring ext = state->options.mp4 ? L".mp4" : L".mkv";
    const std::wstring nonpb = L"build\\recorder-nonpb" + ext;
    const std::wstring temp = L"build\\recorder-temp" + ext;
    const std::wstring target = L"build\\recorder-pb" + ext;
    const std::wstring collision = L"build\\recorder-pb (1)" + ext;
    DeleteFileW(nonpb.c_str());
    DeleteFileW(temp.c_str());
    DeleteFileW(target.c_str());
    DeleteFileW(collision.c_str());
    std::thread worker(recording::CaptureWorker, state);
    bool ok = Pump(state, 15, true);
    if (framesSeen != 0) {
        std::fprintf(stderr, "warm-up frames leaked to the raw frame sink\n");
        ok = false;
    }
    if (rawTest || captureOnly) {
        const std::wstring raw = rawTest ? L"build\\recorder-raw.mkv" : L"build\\recorder-capture" + ext;
        DeleteFileW(raw.c_str());
        const std::wstring converted = raw.substr(0, raw.find_last_of(L'.')) + L"_Enc01_" +
            recording::history::EncoderTag(state->options.reencodeCodec, state->options.reencodeHardware) + L".mp4";
        if (memoryMode) DeleteFileW(converted.c_str());
        recording::Clip rawClip{10, temp, "raw", 2, raw};
        if (ok) {
            std::string previous;
            {
                std::lock_guard lock(state->mutex);
                previous = Saved(state);
            }
            Enqueue(state, {recording::Command::Begin, rawClip, false, recording::CaptureClock()});
            const char* captureSeconds = std::getenv("TEST_CAPTURE_SECONDS");
            ok = Pump(state, captureSeconds ? std::stod(captureSeconds) : 2);
            if (memoryMode && GetFileAttributesW(temp.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::fprintf(stderr, "memory re-encoding wrote the source before the attempt ended\n");
                ok = false;
            }
            if (rawTest && std::getenv("TEST_BUFFER_MIB")) {
                const bool spilled = GetFileAttributesW(temp.c_str()) != INVALID_FILE_ATTRIBUTES;
                const bool expected = state->options.bufferBytes <= 1048576;
                if (spilled != expected) {
                    std::fprintf(stderr, "raw buffer spill mismatch: expected %d, got %d\n", expected, spilled);
                    ok = false;
                }
            }
            Enqueue(state, {recording::Command::Finish, rawClip, true, recording::CaptureClock()});
            ok = Pump(state, 1) && ok;
            ok = WaitForSave(state, previous) && ok;
            if (memoryMode) {
                const bool originalExists = GetFileAttributesW(raw.c_str()) != INVALID_FILE_ATTRIBUTES;
                const bool convertedExists = GetFileAttributesW(converted.c_str()) != INVALID_FILE_ATTRIBUTES;
                const bool distinctOutput = raw != converted;
                if ((distinctOutput && originalExists == state->options.deleteOriginal) || !convertedExists ||
                    GetFileAttributesW(temp.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    std::fprintf(stderr, "memory re-encode outputs: original=%d converted=%d\n", originalExists, convertedExists);
                    ok = false;
                }
            }
            WIN32_FILE_ATTRIBUTE_DATA data{};
            const std::wstring& result = memoryMode && state->options.deleteOriginal ? converted : raw;
            const uint64_t bytes = GetFileAttributesExW(result.c_str(), GetFileExInfoStandard, &data)
                ? (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow : 0;
            const uint64_t oneSecond = static_cast<uint64_t>(state->options.width) * state->options.height * 3 / 2 *
                                       state->options.fps;
            ok = ok && bytes > (rawTest && !(memoryMode && state->options.deleteOriginal) ? oneSecond : 0);
            if (!ok) std::fprintf(stderr, "raw MKV size %llu; expected more than %llu bytes\n",
                                  static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(oneSecond));
        }
        state->stop = true;
        worker.join();
        waveOutReset(audio);
        waveOutUnprepareHeader(audio, &sound, sizeof sound);
        waveOutClose(audio);
        DestroyWindow(window);
        if (!std::getenv("KEEP_RAW_TEST")) DeleteFileW(raw.c_str());
        if (memoryMode && !std::getenv("KEEP_RAW_TEST")) DeleteFileW(converted.c_str());
        std::printf("%s: warmed capture encoder writes video and AAC\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    recording::Clip clip{1, nonpb, "test", 0, {}};
    if (ok && full) {
        Enqueue(state, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(state, 2);
        ok = ok && GetFileAttributesW(clip.path.c_str()) == INVALID_FILE_ATTRIBUTES;
        Enqueue(state, {recording::Command::Finish, clip, false, recording::CaptureClock()});
        ok = Pump(state, 0.5) && ok;
        ok = ok && GetFileAttributesW(clip.path.c_str()) == INVALID_FILE_ATTRIBUTES;
    }
    clip = {2, temp, "test", 2, target};
    if (ok && full) {
        Enqueue(state, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(state, 2);
        Enqueue(state, {recording::Command::Finish, clip, true, recording::CaptureClock()});
        ok = Pump(state, 1) && ok;
        std::lock_guard lock(state->mutex);
        ok = ok && !Saved(state).empty() && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES &&
             GetFileAttributesW(temp.c_str()) == INVALID_FILE_ATTRIBUTES;
    }
    clip = {3, temp, "test", 2, target};
    if (ok && full) {
        WIN32_FILE_ATTRIBUTE_DATA before{};
        ok = GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &before);
        Enqueue(state, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(state, 1) && ok;
        Enqueue(state, {recording::Command::Finish, clip, true, recording::CaptureClock()});
        ok = Pump(state, 1) && ok;
        std::lock_guard lock(state->mutex);
        WIN32_FILE_ATTRIBUTE_DATA after{};
        ok = ok && GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &after) &&
             before.nFileSizeHigh == after.nFileSizeHigh && before.nFileSizeLow == after.nFileSizeLow &&
             GetFileAttributesW(collision.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    if (ok && full) {
        clip = {4, temp, "test", 2, target + L"\\invalid" + ext};
        Enqueue(state, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(state, 1);
        Enqueue(state, {recording::Command::Finish, clip, true, recording::CaptureClock()});
        Sleep(1000);
        std::lock_guard lock(state->mutex);
        ok = ok && !state->error.empty() && GetFileAttributesW(temp.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    state->stop = true;
    worker.join();
    DeleteFileW(temp.c_str());
    if (ok && full) {
        HANDLE existing = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        ok = existing != INVALID_HANDLE_VALUE;
        if (ok && full) {
            DWORD written = 0;
            ok = WriteFile(existing, "original", 8, &written, nullptr) && written == 8;
            CloseHandle(existing);
            auto second = std::make_shared<recording::CaptureState>();
            second->options = state->options;
            second->options.spillSeconds = 1;
            std::thread secondWorker(recording::CaptureWorker, second);
            ok = Pump(second, 15, true) && ok;
            Enqueue(second, {recording::Command::Begin, clip, false, recording::CaptureClock()});
            Sleep(2500);
            second->stop = true;
            secondWorker.join();
            WIN32_FILE_ATTRIBUTE_DATA data{};
            ok = ok && second->finished && !second->error.empty() &&
                 GetFileAttributesExW(temp.c_str(), GetFileExInfoStandard, &data) && data.nFileSizeLow == 8;
            DeleteFileW(temp.c_str());
        }
    }
    if (ok && full) {
        auto third = std::make_shared<recording::CaptureState>();
        third->options = state->options;
        third->options.spillSeconds = 1;
        std::thread thirdWorker(recording::CaptureWorker, third);
        ok = Pump(third, 15, true);
        clip = {5, temp, "test", 0, {}};
        Enqueue(third, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(third, 0.5) && ok;
        ok = ok && GetFileAttributesW(temp.c_str()) == INVALID_FILE_ATTRIBUTES;
        ok = Pump(third, 1.2) && ok;
        ok = ok && GetFileAttributesW(temp.c_str()) != INVALID_FILE_ATTRIBUTES;
        Enqueue(third, {recording::Command::Finish, clip, false, recording::CaptureClock()});
        ok = Pump(third, 0.5) && ok;
        ok = ok && GetFileAttributesW(temp.c_str()) == INVALID_FILE_ATTRIBUTES;
        const std::wstring spilled = L"build\\recorder-spilled" + ext;
        DeleteFileW(spilled.c_str());
        clip = {6, temp, "test", 2, spilled};
        Enqueue(third, {recording::Command::Begin, clip, false, recording::CaptureClock()});
        ok = Pump(third, 1.7) && ok;
        Enqueue(third, {recording::Command::Finish, clip, true, recording::CaptureClock()});
        ok = Pump(third, 1) && ok;
        ok = ok && GetFileAttributesW(spilled.c_str()) != INVALID_FILE_ATTRIBUTES;
        third->stop = true;
        thirdWorker.join();
    }
    if (ok) {
        // Re-encode: a saved run is made smaller than a cap and always ends up an MP4, whatever it was recorded as.
        auto fourth = std::make_shared<recording::CaptureState>();
        fourth->options = state->options;
        fourth->options.bitrate = 8000000;
        std::thread fourthWorker(recording::CaptureWorker, fourth);
        ok = Pump(fourth, 15, true);
        const std::wstring full = L"build\\recorder-full" + ext;
        // A re-encode's name says what made it.
        const auto reencode = [&](const std::wstring& stem) {
            return stem + L"_Enc01_" + recording::history::EncoderTag(state->options.reencodeCodec, state->options.reencodeHardware);
        };
        const std::wstring smallSource = L"build\\recorder-small" + ext;
        const std::wstring small = reencode(L"build\\recorder-small") + L".mp4";
        const std::wstring copy = reencode(L"build\\recorder-both") + L".mp4";
        const std::wstring both = L"build\\recorder-both" + ext;
        for (const auto& file : {full, smallSource, small, copy, both}) DeleteFileW(file.c_str());
        const auto record = [&](unsigned id, const std::wstring& target) {
            recording::Clip run{id, temp, "test", 3, target};
            std::string previous;
            {
                std::lock_guard lock(fourth->mutex);
                previous = Saved(fourth);
            }
            Enqueue(fourth, {recording::Command::Begin, run, false, recording::CaptureClock()});
            bool pumped = Pump(fourth, 3);
            Enqueue(fourth, {recording::Command::Finish, run, true, recording::CaptureClock()});
            pumped = Pump(fourth, 1) && pumped;
            return WaitForSave(fourth, previous) && pumped;
        };
        const auto bytes = [](const std::wstring& file) {
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data)) return uint64_t(0);
            return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        };
        ok = record(7, full) && ok;
        const uint64_t original = bytes(full);
        ok = ok && original > 50000;
        {
            // A cap that cannot hold the whole run at the transparent rate (planned at 1080p, which the 320x180 source is
            // not cut down to) cuts it into the fewest parts that each fit: every part is its own MP4 under the cap, named
            // in order, each encoded from the original, which is left alone.
            recording::Options planned = state->options;
            planned.width = 1920;
            planned.height = 1080;
            planned.maxBytes = original * 95 / 100;
            const auto partName = [&](unsigned number) {
                return reencode(L"build\\recorder-full") + L"_Part" + std::to_wstring(number) + L".mp4";
            };
            for (unsigned number = 1; number <= 12; ++number) DeleteFileW(partName(number).c_str());
            std::vector<std::wstring> parts;
            std::string failure;
            bool segmented = false, fits = false;
            std::thread([&] {
                try {
                    fits = recording::ReencodeToMp4Segmented(full, planned, parts, failure, &segmented);
                } catch (const recording::Failure& thrown) {
                    failure = thrown.message;
                }
            }).join();
            bool partsFit = true;
            for (unsigned number = 1; number <= parts.size(); ++number)
                partsFit = partsFit && parts[number - 1] == partName(number) && bytes(parts[number - 1]) > 0 &&
                           bytes(parts[number - 1]) < planned.maxBytes;
            const bool segmentsOk = fits && segmented && failure.empty() && parts.size() >= 2 && partsFit && bytes(full) == original;
            ok = ok && segmentsOk;
            std::printf("segments: %s\n", segmentsOk ? "ok" : "FAILED");
            if (!segmentsOk) std::fprintf(stderr, "segments: cap %llu fits %d segmented %d parts %zu (all fit %d) error \"%s\"\n",
                                  static_cast<unsigned long long>(planned.maxBytes), fits, segmented, parts.size(), partsFit, failure.c_str());
            for (unsigned number = 1; number <= 12; ++number) DeleteFileW(partName(number).c_str());
        }
        const uint64_t cap = original / 10 * 9;
        // Delete original: only the smaller MP4 is left, under the cap.
        fourth->options.reencode = fourth->options.deleteOriginal = true;
        fourth->options.maxBytes = cap;
        ok = record(8, smallSource) && ok;
        ok = ok && bytes(small) > 0 && bytes(small) < cap && bytes(smallSource) == 0;
        // Keep original: both stay, the copy named apart.
        fourth->options.deleteOriginal = false;
        ok = record(9, both) && ok;
        ok = ok && bytes(both) > 0 && bytes(copy) > 0 && bytes(copy) < cap;
        if (!ok) std::fprintf(stderr, "re-encode: original %llu cap %llu small %llu copy %llu\n", static_cast<unsigned long long>(original),
                              static_cast<unsigned long long>(cap), static_cast<unsigned long long>(bytes(small)), static_cast<unsigned long long>(bytes(copy)));
        // A cap far above the original is a ceiling, not a target: an MP4 under it is kept as it is, and a
        // conversion is encoded at the original's quality, never grown toward the cap.
        const std::wstring convert = L"build\\recorder-convert" + ext;
        const std::wstring convertCopy = reencode(L"build\\recorder-convert") + L".mp4";
        for (const auto& file : {convert, convertCopy}) DeleteFileW(file.c_str());
        const uint64_t wideCap = original * 10;
        fourth->options.maxBytes = wideCap;
        ok = record(10, convert) && ok;
        if (state->options.mp4)
            ok = ok && bytes(convert) > 0 && GetFileAttributesW(convertCopy.c_str()) == INVALID_FILE_ATTRIBUTES;
        else
            ok = ok && bytes(convert) > 0 && bytes(convertCopy) > 0 && bytes(convertCopy) < wideCap * 2 / 3;
        if (!ok) std::fprintf(stderr, "convert: original %llu wide cap %llu converted %llu\n", static_cast<unsigned long long>(bytes(convert)),
                              static_cast<unsigned long long>(wideCap), static_cast<unsigned long long>(bytes(convertCopy)));
        for (const auto& file : {convert, convertCopy}) DeleteFileW(file.c_str());
        fourth->stop = true;
        fourthWorker.join();
    }
    waveOutReset(audio);
    waveOutUnprepareHeader(audio, &sound, sizeof sound);
    waveOutClose(audio);
    DestroyWindow(window);
    std::printf("%s: native window video, process audio, non-PB discard and re-encode\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
