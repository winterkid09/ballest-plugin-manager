#undef NDEBUG
// ReencodeSegments with a stand-in encoder: the parts' ranges, their names, and that parts already made survive a later
// part failing (a part over the cap, or an encode that throws). Real encodes are in native_capture_test.
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/reencode.hpp"

#include <cassert>
#include <cstdio>

namespace {
const std::wstring kDir = L"build\\segments-test";
const std::wstring kOriginal = kDir + L"\\clip.mp4";

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
void Touch(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(file != INVALID_HANDLE_VALUE);
    CloseHandle(file);
}
void Clean() {
    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW((kDir + L"\\*").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do { DeleteFileW((kDir + L"\\" + found.cFileName).c_str()); } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    CreateDirectoryW(kDir.c_str(), nullptr);
    Touch(kOriginal);
}
std::wstring Part(unsigned number, const wchar_t* reencode = L"01", const wchar_t* encoder = L"HW_AV1") {
    return kDir + L"\\clip_Enc" + reencode + L"_" + encoder + L"_Part" + std::to_wstring(number) + L".mp4";
}

struct Call { int64_t start, end; };
// Encodes each part as a file of its own; `failAt` (1-based) is the part that doesn't fit, `throwAt` the one that throws.
struct Fake {
    unsigned failAt = 0, throwAt = 0;
    std::vector<Call> calls;
    bool operator()(int64_t start, int64_t end, std::wstring& made, std::wstring& encoder) {
        calls.push_back({start, end});
        encoder = L"HW_AV1";
        const size_t number = calls.size();
        if (number == throwAt) throw recording::Failure{"fake encode failed"};
        made = kDir + L"\\clip.fit" + std::to_wstring(number) + L".mp4";
        Touch(made);
        return number != failAt;
    }
};
}

int main() {
    const int64_t duration = 1000;
    std::vector<std::wstring> made;
    std::string error = "stale";
    recording::Options pyrowaveInput;
    pyrowaveInput.pyrowave = true;
    bool wasSegmented = true;
    bool inputParserReached = false;
    try {
        recording::ReencodeToMp4Segmented(L"missing-pyrowave.mkv", pyrowaveInput, made, error, &wasSegmented);
    } catch (const recording::Failure& failure) {
        inputParserReached = failure.message.find("could not open PyroWave recording") != std::string::npos;
    }
    assert(inputParserReached && !wasSegmented && made.empty());
    bool lowLevelRejected = false;
    try {
        recording::Reencode(L"missing-pyrowave.mkv", L"unused.mp4", pyrowaveInput, 1000000);
    } catch (const recording::Failure& failure) {
        lowLevelRejected = failure.message.find("output codec") != std::string::npos;
    }
    assert(lowLevelRejected);
    bool plannerReached = false;
    try {
        std::wstring ignored, encoder;
        recording::ReencodeToMp4Range(L"missing-pyrowave.mkv", pyrowaveInput, 0, 0, ignored, encoder);
    } catch (const recording::Failure& failure) {
        plannerReached = failure.message.find("could not open PyroWave recording") != std::string::npos;
    }
    assert(plannerReached);

    // Every part fits: contiguous ranges from the original, the last to its end, parts named in order, nothing left over.
    Clean();
    Fake fake;
    assert(recording::ReencodeSegments(kOriginal, duration, 3, std::ref(fake), made, error));
    assert(error.empty() && made.size() == 3);
    assert(fake.calls.size() == 3);
    assert(fake.calls[0].start == 0 && fake.calls[0].end == 333);
    assert(fake.calls[1].start == 333 && fake.calls[1].end == 667);
    assert(fake.calls[2].start == 667 && fake.calls[2].end == 0);
    for (unsigned i = 1; i <= 3; ++i) assert(made[i - 1] == Part(i) && Exists(Part(i)));
    for (unsigned i = 1; i <= 3; ++i)
        assert(!Exists(kDir + L"\\clip.part" + std::to_wstring(i) + L".HW_AV1.fit.mp4") && !Exists(kDir + L"\\clip.fit" + std::to_wstring(i) + L".mp4"));
    assert(Exists(kOriginal));

    // Part 3 of 4 does not fit: parts 1 and 2 are kept and named, part 3's file is deleted, part 4 is never started.
    Clean();
    made.clear();
    fake = Fake{};
    fake.failAt = 3;
    assert(!recording::ReencodeSegments(kOriginal, duration, 4, std::ref(fake), made, error));
    assert(error == "PB saved, but re-encode segmentation failed at part 3");
    assert(fake.calls.size() == 3);
    assert(made.size() == 2 && made[0] == Part(1) && made[1] == Part(2));
    assert(Exists(Part(1)) && Exists(Part(2)) && !Exists(Part(3)) && !Exists(Part(4)));
    assert(!Exists(kDir + L"\\clip.fit3.mp4") && !Exists(kDir + L"\\clip.part3.HW_AV1.fit.mp4"));
    assert(!Exists(kDir + L"\\clip.part1.HW_AV1.fit.mp4") && !Exists(kDir + L"\\clip.part2.HW_AV1.fit.mp4"));
    assert(Exists(kOriginal));

    // An encode that throws is the same: part 1 stays.
    Clean();
    made.clear();
    fake = Fake{};
    fake.throwAt = 2;
    assert(!recording::ReencodeSegments(kOriginal, duration, 3, std::ref(fake), made, error));
    assert(error == "PB saved, but re-encode segmentation failed at part 2");
    assert(fake.calls.size() == 2 && made.size() == 1 && made[0] == Part(1) && Exists(Part(1)) && !Exists(Part(2)));

    // The first part failing leaves nothing but the original.
    Clean();
    made.clear();
    fake = Fake{};
    fake.failAt = 1;
    assert(!recording::ReencodeSegments(kOriginal, duration, 2, std::ref(fake), made, error));
    assert(error == "PB saved, but re-encode segmentation failed at part 1" && made.empty() && !Exists(Part(1)) && Exists(kOriginal));

    // The next re-encode of the same recording takes the next number for all its parts, also with another encoder; the
    // files that were there are untouched.
    Clean();
    made.clear();
    Touch(Part(1, L"01", L"SW_H264"));
    fake = Fake{};
    assert(recording::ReencodeSegments(kOriginal, duration, 2, std::ref(fake), made, error));
    assert(made.size() == 2 && made[0] == Part(1, L"02") && made[1] == Part(2, L"02") && Exists(Part(1, L"01", L"SW_H264")) && Exists(made[0]));

    // Taken up again after the game closed in part 3 of 4: the cut is kept, parts 1 and 2 are named as they are, and a
    // part whose file has gone since is made again. Part 1 is from a version whose part files didn't say the encoder; part 2
    // fell back to another one than the rest.
    Clean();
    made.clear();
    const std::wstring first = kDir + L"\\clip.part1.fit.mp4", second = kDir + L"\\clip.part2.SW_H264.fit.mp4";
    Touch(first);
    Touch(second);
    std::vector<std::wstring> logged;
    recording::PartLog log;
    log.count = 4;
    log.encoder = L"HW_H265";
    log.done = {first, second};
    log.planned = [](uint64_t) {};
    log.finished = [&](const std::wstring& file) { logged.push_back(file); };
    fake = Fake{};
    assert(recording::ReencodeSegments(kOriginal, duration, 4, std::ref(fake), made, error, &log));
    assert(fake.calls.size() == 2 && fake.calls[0].start == 500 && fake.calls[0].end == 750 && fake.calls[1].end == 0);
    assert(made.size() == 4 && logged.size() == 2);
    assert(made[0] == Part(1, L"01", L"HW_H265") && made[1] == Part(2, L"01", L"SW_H264") && made[2] == Part(3) && made[3] == Part(4));
    for (const auto& file : made) assert(Exists(file));
    Clean();
    made.clear();
    fake = Fake{};
    assert(recording::ReencodeSegments(kOriginal, duration, 4, std::ref(fake), made, error, &log));
    assert(fake.calls.size() == 4 && fake.calls[0].start == 0 && made.size() == 4);

    // Another re-encode of the same recording leaves those alone: each has temporary names of its own.
    Clean();
    made.clear();
    Touch(first);
    recording::PartLog other;
    other.tag = L".job7";
    logged.clear();
    other.finished = log.finished;
    fake = Fake{};
    assert(recording::ReencodeSegments(kOriginal, duration, 2, std::ref(fake), made, error, &other));
    assert(made.size() == 2 && Exists(first) && logged[0] == kDir + L"\\clip.job7.part1.HW_AV1.fit.mp4");

    // Stopped in part 2, for another re-encode: not a failure, and part 1 stays under its temporary name for the next time.
    Clean();
    made.clear();
    logged.clear();
    bool stopped = false;
    try {
        recording::ReencodeSegments(kOriginal, duration, 2, [&](int64_t start, int64_t end, std::wstring& file, std::wstring& encoder) {
            if (start) throw recording::Stopped{};
            return fake(start, end, file, encoder);
        }, made, error, &other);
    } catch (const recording::Stopped&) {
        stopped = true;
    }
    assert(stopped && made.empty() && logged.size() == 1 && Exists(logged[0]));
    DeleteFileW(logged[0].c_str());

    // Never more parts than 100 ns units, never an empty one.
    Clean();
    made.clear();
    fake = Fake{};
    assert(recording::ReencodeSegments(kOriginal, 3, 50, std::ref(fake), made, error));
    assert(made.size() == 3 && fake.calls.size() == 3 && fake.calls[0].start == 0 && fake.calls[0].end == 1);

    Clean();
    std::puts("reencode_segments_test: parts, names and kept parts on failure: ok");
    return 0;
}
