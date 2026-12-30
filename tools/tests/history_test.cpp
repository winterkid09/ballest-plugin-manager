#undef NDEBUG
// The recording history: what a later session finds in it (recordings.json), the sources held in memory, the re-encode
// queue, and what a re-encode that fails does with its source. Real encodes are in native_capture_test.
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/capture_format_utils.hpp"
#include "../../src/host/recorder/history.hpp"
#include "../../src/host/recorder/intro.hpp"
#include "../../src/host/log.hpp"
#include "../../src/host/recorder/mkv.hpp"
#include "../../src/host/recorder/reencode.hpp"
#include "../../src/host/recorder/history_preview.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wincodec.h>
#include <wmcodecdsp.h>

namespace {
using namespace recording;
namespace history = recording::history;
const std::wstring kDir = L"build\\history-test";
const std::string kPlugin = "PB \"Recorder\"";      // a name the file has to escape

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
void Write(const std::wstring& path, const std::string& text) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    assert(file != INVALID_HANDLE_VALUE && WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr));
    CloseHandle(file);
}
std::string Read(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    assert(file != INVALID_HANDLE_VALUE);
    std::string text(GetFileSize(file, nullptr), '\0');
    DWORD read = 0;
    assert(ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr) && read == text.size());
    CloseHandle(file);
    return text;
}
// A first start: nothing on disk, nothing remembered.
void Clean() {
    CreateDirectoryW(kDir.c_str(), nullptr);
    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW((kDir + L"\\*").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do { DeleteFileW((kDir + L"\\" + found.cFileName).c_str()); } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    history::ReloadForTest();
}
Microsoft::WRL::ComPtr<IStream> Memory(const std::string& text) {
    Microsoft::WRL::ComPtr<IStream> stream;
    assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)));
    ULONG written = 0;
    assert(SUCCEEDED(stream->Write(text.data(), static_cast<ULONG>(text.size()), &written)) && written == text.size());
    return stream;
}
Options Settings() {
    Options o;
    o.width = 1920;
    o.height = 1080;
    o.fps = 60;
    o.pyrowave = true;
    o.reencode = true;
    o.reencodeCodec = Codec::AV1;
    o.reencodeWidth = 1280;
    o.reencodeHeight = 720;
    o.reencodeFps = 30;
    o.fitSize = true;
    o.reencodeAudioBitrate = 128000;
    o.maxBytes = 10000000;
    o.minVmaf = 90;
    return o;
}
uint64_t Add(const wchar_t* name, const Options& options = Settings()) {
    Clip clip;
    clip.path = kDir + L"\\temporary.mkv";
    clip.target = kDir + L"\\" + name + L".mkv";
    clip.track = "Pärk\\\n1";
    clip.time = 27.184;
    return history::AddSource(kPlugin, clip, options);
}
uint64_t AddOnDisk(const wchar_t* name, const Options& options = Settings()) {
    const uint64_t source = Add(name, options);
    const std::wstring path = kDir + L"\\" + name + L".mkv";
    Write(path, "not a video");
    history::SourceOnDisk(source, path, 11);
    return source;
}
history::Source SourceOf(uint64_t id) {
    history::Source s;
    assert(history::Find(id, s));
    return s;
}
history::Job JobOf(uint64_t id) {
    history::Job j;
    assert(history::FindJob(id, j));
    return j;
}
using SS = history::SourceState;
using JS = history::JobState;

void Restart() {
    Clean();
    const uint64_t disk = AddOnDisk(L"disk"), memory = Add(L"memory"), saving = Add(L"saving");
    history::Hold(memory, Memory("12345").Get());
    assert(SourceOf(memory).state == SS::Memory && SourceOf(memory).bytes == 5);
    const uint64_t done = history::AddJob(disk, Settings()), running = history::AddJob(disk, Settings()),
                   queued = history::AddJob(disk, Settings()), lost = history::AddJob(memory, Settings());
    Write(kDir + L"\\out.mp4", "1234567");
    history::JobStarted(done);
    history::JobEnded(done, true, {kDir + L"\\out.mp4"}, "");
    history::JobStarted(running);
    history::JobFitted(running, 1280, 720, 60);
    history::JobParts(running, 3);
    history::JobPartDone(running, kDir + L"\\part \u00e9.mp4");
    history::JobTries(running, {{216749998, Codec::AV1, false, 38, 27372501, 27372445}, {216749998, Codec::H265, true, 5971234.5, 9, 9}});
    history::Unfinished u = history::Pending();
    assert(u.unsaved == 2 && u.underWay == 1);

    history::ReloadForTest();
    const auto sources = history::Sources(kPlugin);
    assert(sources.size() == 3 && sources[0].id == saving && sources[2].id == disk && history::Sources("other").empty());
    const history::Source s = SourceOf(disk);
    assert(s.track == "Pärk\\\n1" && s.time == 27.184 && s.state == SS::Disk && s.bytes == 11 && s.recordedAt > 1700000000);
    assert(s.path == kDir + L"\\disk.mkv");
    const Options o = JobOf(queued).options, was = Settings();
    assert(o.width == was.width && o.height == was.height && o.fps == was.fps && o.pyrowave && !o.rawOutput && o.reencode);
    assert(o.reencodeCodec == was.reencodeCodec && o.reencodeWidth == was.reencodeWidth && o.reencodeHeight == was.reencodeHeight);
    assert(o.reencodeFps == was.reencodeFps && o.reencodeAudioBitrate == was.reencodeAudioBitrate);
    assert(o.maxBytes == was.maxBytes && o.minVmaf == was.minVmaf);
    // What was not on disk is gone, with the re-encode that waited for it; the others wait again, finished parts kept.
    assert(SourceOf(memory).state == SS::Lost && SourceOf(saving).state == SS::Lost && !SourceOf(memory).error.empty());
    assert(JobOf(lost).state == JS::Failed && JobOf(queued).state == JS::Queued);
    assert(JobOf(done).state == JS::Finished && JobOf(done).outputBytes == 7);
    const history::Job again = JobOf(running);
    assert(again.state == JS::Queued && again.parts == 3 && again.partsDone.size() == 1 && again.crashes == 1);
    assert(again.partsDone[0] == kDir + L"\\part \u00e9.mp4");
    assert(again.tries.size() == 2 && again.tries[0].start == 216749998 && again.tries[0].codec == Codec::AV1 && !again.tries[0].hardware);
    assert(again.tries[0].setting == 38 && again.tries[0].size == 27372501 && again.tries[0].bytes == 27372445);
    assert(again.tries[1].codec == Codec::H265 && again.tries[1].hardware && again.tries[1].setting == 5971234.5);
    // Each is given out once, to the plugin that made it only, oldest first.
    assert(history::TakeUnfinished("other").empty());
    assert((history::TakeUnfinished(kPlugin) == std::vector<uint64_t>{running, queued}));
    assert(history::TakeUnfinished(kPlugin).empty());
    // Ids are not used twice.
    assert(Add(L"next") > lost);
}

void Crashes() {
    Clean();
    const uint64_t source = AddOnDisk(L"crash"), job = history::AddJob(source, Settings());
    for (unsigned i = 0; i < 5; ++i) {          // the game closed normally: never counted
        history::JobStarted(job);
        history::ClosingNormally();
        history::ReloadForTest();
        assert(JobOf(job).crashes == 0 && JobOf(job).state == JS::Queued);
    }
    for (unsigned i = 1; i <= history::kMostCrashes; ++i) {
        assert(JobOf(job).state == JS::Queued);
        history::JobStarted(job);
        history::ReloadForTest();
        assert(JobOf(job).crashes == i);
    }
    assert(JobOf(job).state == JS::Failed && !JobOf(job).error.empty());
    assert(history::TakeUnfinished(kPlugin).empty());
}

void Damaged() {
    Clean();
    Write(kDir + L"\\recordings.json", "{\"sources\":[");
    history::ReloadForTest();
    assert(history::Sources(kPlugin).empty() && Exists(kDir + L"\\recordings.bad.json"));
    AddOnDisk(L"after");
    history::ReloadForTest();
    assert(history::Sources(kPlugin).size() == 1);
}

void Saving() {
    Clean();
    Write(kDir + L"\\clip.mkv", "someone else's");
    const uint64_t source = Add(L"clip");
    history::Hold(source, Memory("the recording").Get());
    std::string error, second;
    std::thread other([&] { assert(history::SaveHeld(source, second)); });      // both ask: one file
    assert(history::SaveHeld(source, error) && error.empty());
    other.join();
    assert(SourceOf(source).state == SS::Disk && SourceOf(source).path == kDir + L"\\clip (1).mkv");
    assert(Read(kDir + L"\\clip.mkv") == "someone else's" && Read(kDir + L"\\clip (1).mkv") == "the recording");
    assert(!Exists(kDir + L"\\clip (2).mkv") && history::Held(source));
    history::Release(source);
    assert(!history::Held(source) && history::SaveHeld(source, error));

    // A folder that is not there: the recording stays in memory.
    Clip clip;
    clip.target = kDir + L"\\nowhere\\at all\\x.mkv";
    const uint64_t stuck = history::AddSource(kPlugin, clip, Settings());
    history::Hold(stuck, Memory("x").Get());
    assert(!history::SaveHeld(stuck, error) && !error.empty() && SourceOf(stuck).state == SS::Memory && history::Held(stuck));
    assert(!history::SaveEverything(error));
    history::Release(stuck);
    history::SourceLost(stuck, "test");
    const uint64_t third = Add(L"third");
    history::Hold(third, Memory("3").Get());
    assert(history::SaveEverything(error) && Read(kDir + L"\\third.mkv") == "3" && !history::Pending().unsaved);
}

void Availability() {
    Clean();
    const uint64_t source = AddOnDisk(L"seen");
    const auto becomes = [&](SS state) {
        for (int i = 0; i < 500 && SourceOf(source).state != state; ++i) {
            history::Version();
            Sleep(10);
        }
        assert(SourceOf(source).state == state);
    };
    MoveFileW((kDir + L"\\seen.mkv").c_str(), (kDir + L"\\away.mkv").c_str());
    becomes(SS::Removed);
    MoveFileW((kDir + L"\\away.mkv").c_str(), (kDir + L"\\seen.mkv").c_str());
    becomes(SS::Disk);
    // So are the files of a re-encode: the first one still there is what there is to show.
    const uint64_t job = history::AddJob(source, Settings());
    const std::wstring first = kDir + L"\\part1.mp4", second = kDir + L"\\part2.mp4";
    for (const auto& file : {first, second}) Write(file, "x");
    history::JobEnded(job, true, {first, second}, "");
    const auto shows = [&](const std::wstring& file) {
        for (int i = 0; i < 500 && JobOf(job).there != file; ++i) {
            history::Version();
            Sleep(10);
        }
        assert(JobOf(job).there == file && JobOf(job).outputs.size() == 2);
    };
    shows(first);
    DeleteFileW(first.c_str());
    shows(second);
    DeleteFileW(second.c_str());
    const unsigned version = history::Version();
    shows(L"");
    assert(history::Version() != version);
    Write(first, "x");
    shows(first);
}

void Deleting() {
    Clean();
    const uint64_t source = AddOnDisk(L"unwanted"), memory = Add(L"held");
    const std::wstring path = kDir + L"\\unwanted.mkv";
    Write(path, "x");
    history::Hold(memory, Memory("held").Get());
    const auto refused = [](uint64_t id) {
        std::string error;
        return !history::MarkDeleted(id, error) && !error.empty();
    };
    // Not one that is only in memory, unknown, or that a re-encode still needs.
    assert(refused(memory) && refused(12345));
    history::Release(memory);
    const uint64_t job = history::AddJob(source, Settings());
    assert(refused(source));
    history::JobStarted(job);
    assert(refused(source) && Exists(path));
    history::JobEnded(job, true, {}, "");
    // A file in use stays, and is offered again.
    std::string error;
    const HANDLE open = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    assert(open != INVALID_HANDLE_VALUE && history::MarkDeleted(source, error));
    history::DeleteMarked(source);
    assert(SourceOf(source).state == SS::Disk && !SourceOf(source).error.empty() && Exists(path));
    CloseHandle(open);
    // From the moment it was asked for nothing takes the source for a file that is there.
    assert(history::MarkDeleted(source, error) && error.empty() && SourceOf(source).state == SS::Removed && SourceOf(source).error.empty());
    assert(refused(source));
    history::DeleteMarked(source);
    assert(!Exists(path) && SourceOf(source).state == SS::Removed && history::Jobs(source).size() == 1);
    history::DeleteMarked(source);

    // A re-encode's files, all of them; with the last file of a run it leaves the list, not the history.
    const auto listed = [] { return history::WithFiles(kPlugin); };
    history::SourceLost(memory, "test");
    assert(listed().empty() && history::Sources(kPlugin).size() == 2);
    const uint64_t second = history::AddJob(source, Settings());
    const auto refusedJob = [](uint64_t id) {
        std::string why;
        return !history::MarkJobDeleted(id, why) && !why.empty();
    };
    assert((listed() == std::vector<uint64_t>{source}) && refusedJob(second) && refusedJob(job) && refusedJob(12345));
    const std::wstring one = kDir + L"\\one.mp4", two = kDir + L"\\two.mp4";
    for (const auto& file : {one, two}) Write(file, "x");
    history::JobEnded(second, true, {one, two}, "");
    assert((listed() == std::vector<uint64_t>{source}));
    const HANDLE held = CreateFileW(two.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    assert(held != INVALID_HANDLE_VALUE && history::MarkJobDeleted(second, error) && JobOf(second).there.empty() && listed().empty());
    history::DeleteMarkedJob(second);
    assert(!Exists(one) && Exists(two) && JobOf(second).there == two && !JobOf(second).error.empty() && listed().size() == 1);
    CloseHandle(held);
    assert(history::MarkJobDeleted(second, error) && JobOf(second).error.empty());
    history::DeleteMarkedJob(second);
    assert(!Exists(two) && JobOf(second).there.empty() && listed().empty() && JobOf(second).state == JS::Finished);
}

// Blue, green, red of a pixel of a picture file; its size must be a preview's.
std::array<int, 3> PixelOf(const std::wstring& path, int x, int y) {
    assert(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    std::array<int, 3> pixel{};
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        assert(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
        assert(SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)));
        assert(SUCCEEDED(decoder->GetFrame(0, &frame)));
        UINT width = 0, height = 0;
        WICPixelFormatGUID format{};
        assert(SUCCEEDED(frame->GetSize(&width, &height)) && width == history::kPreviewWidth && height == history::kPreviewHeight);
        assert(SUCCEEDED(frame->GetPixelFormat(&format)) && IsEqualGUID(format, GUID_WICPixelFormat24bppBGR));
        const WICRect at{x, y, 1, 1};
        BYTE bytes[4] = {};
        assert(SUCCEEDED(frame->CopyPixels(&at, 4, sizeof bytes, bytes)));
        pixel = {bytes[0], bytes[1], bytes[2]};
    }
    CoUninitialize();
    return pixel;
}
bool Near(const std::array<int, 3>& pixel, int blue, int green, int red) {
    return std::abs(pixel[0] - blue) < 4 && std::abs(pixel[1] - green) < 4 && std::abs(pixel[2] - red) < 4;
}
// A frame whose left half is one colour and whose right half another, as Y, U, V.
Bytes Halves(unsigned width, unsigned height, std::array<uint8_t, 3> left, std::array<uint8_t, 3> right) {
    Bytes nv12(static_cast<size_t>(width) * height * 3 / 2);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) nv12[y * width + x] = (x < width / 2 ? left : right)[0];
    for (unsigned y = 0; y < height / 2; ++y)
        for (unsigned x = 0; x < width; ++x)
            nv12[(height + y) * width + x] = (x / 2 < width / 4 ? left : right)[1 + x % 2];
    return nv12;
}

void Previews() {
    Clean();
    std::filesystem::remove_all(kDir + L"\\previews");
    // The colours, from both ranges, and the middle of a frame that is not 16:9.
    const std::wstring picture = kDir + L"\\picture.png";
    assert(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    VideoFrame frame{640, 360, true, Halves(640, 360, {54, 99, 255}, {255, 128, 128})};     // red, white
    assert(history::SavePreview(frame, picture) && Near(PixelOf(picture, 40, 90), 0, 0, 255) && Near(PixelOf(picture, 280, 90), 255, 255, 255));
    frame = {640, 360, false, Halves(640, 360, {63, 102, 240}, {16, 128, 128})};             // the same red, black
    assert(history::SavePreview(frame, picture) && Near(PixelOf(picture, 40, 90), 0, 0, 255) && Near(PixelOf(picture, 280, 90), 0, 0, 0));
    for (const auto& [width, height] : {std::pair{2560u, 1080u}, std::pair{1024u, 768u}, std::pair{200u, 100u}, std::pair{1366u, 768u}}) {
        frame = {width, height, true, Halves(width, height, {0, 128, 128}, {255, 128, 128})};
        assert(history::SavePreview(frame, picture) && Near(PixelOf(picture, 150, 0), 0, 0, 0) && Near(PixelOf(picture, 170, 179), 255, 255, 255));
    }
    assert(!history::SavePreview({}, picture) && !history::SavePreview(frame, kDir + L"\\nowhere\\picture.png"));
    CoUninitialize();

    // Of a recording from before there were pictures: made once asked for, from its first frame, and then the list changed.
    Options options = Settings();
    options.pyrowave = false;
    options.rawOutput = true;
    const std::wstring path = kDir + L"\\raw.mkv";
    {
        Microsoft::WRL::ComPtr<IStream> memory;
        assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)));
        Mkv mkv;
        assert(mkv.Open(memory.Get(), 320, 180, 30, "V_UNCOMPRESSED", {}, VideoColour{8, false}, "NV12"));
        const Bytes first = Halves(320, 180, {63, 102, 240}, {235, 128, 128}), second(first.size(), 128);
        assert(mkv.Packet(1, 0, true, first.data(), first.size()) && mkv.Packet(1, 333333, true, second.data(), second.size()) && mkv.Close());
        history::WriteStream(memory.Get(), path, false);
    }
    const auto add = [&](const std::wstring& file) {
        Clip clip;
        clip.path = file;
        const uint64_t id = history::AddSource(kPlugin, clip, options);
        history::SourceOnDisk(id, file, 1);
        return id;
    };
    const auto wait = [](uint64_t id) {
        for (int i = 0; i < 200 && history::Preview(id).empty(); ++i) Sleep(10);
        return history::Preview(id);
    };
    const uint64_t source = add(path), gone = add(kDir + L"\\gone.mkv");
    const unsigned before = history::Version();
    assert(history::Preview(gone).empty() && history::Preview(source).empty());
    const std::wstring made = wait(source);
    assert(made == history::PreviewFile(source) && Exists(made) && history::Version() != before);
    assert(Near(PixelOf(made, 40, 90), 0, 0, 255) && Near(PixelOf(made, 280, 90), 255, 255, 255));
    assert(history::Preview(gone).empty() && !Exists(history::PreviewFile(gone)));
    // While a recording is being saved it is that thread's to make.
    const uint64_t saving = add(path);
    {
        history::PreviewClaim claim(saving);
        assert(history::Preview(saving).empty());
        Sleep(50);
        assert(history::Preview(saving).empty() && !Exists(history::PreviewFile(saving)));
        claim.Make();
        assert(history::Preview(saving) == history::PreviewFile(saving));
    }
    const uint64_t unsaved = add(path);
    { history::PreviewClaim claim(unsaved); }
    assert(!wait(unsaved).empty());
    // An earlier version's picture is taken over, unless there is a card, which goes first.
    const uint64_t old = add(kDir + L"\\gone.mkv"), carded = add(kDir + L"\\gone.mkv");
    for (const uint64_t id : {old, carded}) Write(history::OldPreviewFile(id), "old");
    assert(CreateDirectoryW((kDir + L"\\intros").c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    assert(intro::Save({640, 360, Bytes(640 * 360 * 4, 200)}, history::IntroFile(carded)));
    assert(Read(wait(old)) == "old" && Near(PixelOf(wait(carded), 5, 5), 200, 200, 200) && !Exists(history::OldPreviewFile(carded)));
    CoUninitialize();

    // The slideshow: frames spread evenly, none twice, made only between races. Each frame here is a grey of its own.
    const auto film = [&](const std::wstring& file, int frames) {
        Microsoft::WRL::ComPtr<IStream> memory;
        assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)));
        Mkv mkv;
        assert(mkv.Open(memory.Get(), 320, 180, 30, "V_UNCOMPRESSED", {}, VideoColour{8, false}, "NV12"));
        for (int i = 0; i < frames; ++i) {
            const uint8_t grey = static_cast<uint8_t>(16 + i);
            const Bytes picture = Halves(320, 180, {grey, 128, 128}, {grey, 128, 128});
            assert(mkv.Packet(1, i * 333333ll, true, picture.data(), picture.size()));
        }
        assert(mkv.Close());
        history::WriteStream(memory.Get(), file, false);
        return add(file);
    };
    const auto slides = [](uint64_t id) {
        for (int i = 0; i < 500 && history::Slides(id).empty(); ++i) Sleep(10);
        return history::Slides(id);
    };
    const uint64_t longer = film(kDir + L"\\long.mkv", 180), brief = film(kDir + L"\\brief.mkv", 4);
    history::RunActive() = true;
    assert(history::Slides(longer).empty());
    Sleep(400);
    assert(history::Slides(longer).empty());
    history::RunActive() = false;
    const auto shown = slides(longer);
    assert(shown.size() == history::kSlides);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (size_t i = 0; i < shown.size(); ++i) {
        const int grey = static_cast<int>(std::lround((6.0 * static_cast<double>(i) + 3) * 255 / 219));    // every sixth frame
        const auto pixel = PixelOf(shown[i], 100, 100);
        assert(std::abs(pixel[0] - grey) <= 4);
    }
    CoUninitialize();
    assert(slides(brief).size() >= 3 && slides(brief).size() <= 4 && history::Slides(gone).empty());
    // Forgotten with its recording.
    for (int i = 0; i < 200; ++i) add(path);
    history::Source s;
    assert(!history::Find(source, s) && !Exists(made) && !history::Find(longer, s) && !Exists(history::FramesFolder(longer)));
}

// Every map has a folder: what an earlier version left beside each other is moved into them, once.
void Folders() {
    assert(history::FolderName("Park") == L"Park" && history::FolderName("a/b: c?") == L"a_b_ c_" && history::FolderName(" x. ") == L"x");
    assert(history::FolderName("con") == L"_con" && history::FolderName("LPT1.x") == L"_LPT1.x" && history::FolderName("Console") == L"Console");
    assert(history::FolderName(std::string(63, 'a') + ". b") == std::wstring(63, L'a') && history::FolderName("..").empty());
    Clean();
    std::filesystem::remove_all(kDir + L"\\Two  Words");
    Clip clip;
    clip.track = "Two  Words";
    clip.path = kDir + L"\\old.mkv";
    const uint64_t source = history::AddSource(kPlugin, clip, Settings());
    Write(clip.path, "source");
    history::SourceOnDisk(source, clip.path, 6);
    const std::wstring first = kDir + L"\\old (re-encode_part1).mp4", second = kDir + L"\\old (re-encode_part2).mp4";
    Write(first, "1");
    const uint64_t job = history::AddJob(source, Settings());
    history::JobEnded(job, true, {first, second}, "");          // the second was deleted since
    std::string file = Read(kDir + L"\\recordings.json");       // as that version wrote it
    file.replace(file.find("],\"layouts\":[]"), 14, "]");
    Write(kDir + L"\\recordings.json", file);
    history::ReloadForTest();
    const std::wstring folder = kDir + L"\\Two  Words\\";
    assert(SourceOf(source).path == folder + L"old.mkv" && Read(folder + L"old.mkv") == "source" && !Exists(clip.path));
    assert(JobOf(job).outputs[0] == folder + L"old (re-encode_part1).mp4" && Exists(JobOf(job).outputs[0]) && JobOf(job).outputs[1] == second);
    assert(JobOf(job).there == JobOf(job).outputs[0]);
    history::ReloadForTest();
    assert(SourceOf(source).path == folder + L"old.mkv" && !Exists(folder + L"Two  Words"));
    // A source saved from memory makes its folder.
    std::filesystem::remove_all(kDir + L"\\New map");
    clip.target = kDir + L"\\New map\\new.mkv";
    const uint64_t held = history::AddSource(kPlugin, clip, Settings());
    history::Hold(held, Memory("held").Get());
    std::string error;
    assert(history::SaveHeld(held, error) && Read(clip.target) == "held");
    history::Release(held);
}

// Single folder mode: new recordings go straight into the output folder, and the ones there move out of their maps' folders,
// or back into them, when asked to.
void SingleFolder() {
    Clean();
    const std::wstring root = kDir + L"\\Output", park = root + L"\\Park", other = kDir + L"\\Other", run = L"\\Ballest_Park_0-00-29.905_Player";
    for (const std::wstring& folder : {root, other}) std::filesystem::remove_all(folder);
    std::filesystem::create_directories(park);
    std::filesystem::create_directories(other + L"\\Park");
    assert(history::FolderFor(kPlugin, root, "Park") == park);
    const auto add = [](const std::string& track, const std::wstring& path) {
        Clip clip;
        clip.track = track;
        clip.path = path;
        const uint64_t id = history::AddSource(kPlugin, clip, Settings());
        Write(path, "source");
        history::SourceOnDisk(id, path, 6);
        return id;
    };
    const auto ended = [](uint64_t of, const std::vector<std::wstring>& files) {
        for (const std::wstring& file : files) Write(file, "made");
        const uint64_t job = history::AddJob(of, Settings());
        history::JobEnded(job, true, files, "");
        return job;
    };
    const uint64_t done = add("Park", park + run + L"_Src00_SW_PYW.mkv");
    const uint64_t made = ended(done, {park + run + L"_Enc01_HW_AV1_Part1.mp4", park + run + L"_Enc01_HW_AV1_Part2.mp4"});
    const uint64_t busy = add("Park", park + L"\\Ballest_Park_0-00-31.000_Player_Src00_SW_PYW.mkv");
    const uint64_t waiting = history::AddJob(busy, Settings());
    const uint64_t elsewhere = add("Park", other + L"\\Park" + run + L"_Src00_SW_PYW.mkv");
    const std::wstring forgotten = L"\\Ballest_Park_0-01-00.000123456789012_Player_2_Src00_HW_AV1.mkv";
    Write(park + forgotten, "forgotten");
    Write(park + L"\\my notes.txt", "mine");
    assert(history::FilesToMove(kPlugin, root, true) == 4 && history::FilesToMove(kPlugin, root, false) == 0 && history::FilesToMove("other", root, true) == 0);
    // The setting alone moves nothing.
    history::SetSingleFolder(kPlugin, true);
    assert(history::FolderFor(kPlugin, root, "Park") == root && Exists(SourceOf(done).path) && SourceOf(done).path.find(park) == 0);
    history::MoveFiles(kPlugin, root, true);
    assert(SourceOf(done).path == root + run + L"_Src00_SW_PYW.mkv" && SourceOf(done).state == SS::Disk && Read(SourceOf(done).path) == "source");
    assert(JobOf(made).outputs[0] == root + run + L"_Enc01_HW_AV1_Part1.mp4" && Exists(JobOf(made).outputs[1]) && JobOf(made).there == JobOf(made).outputs[0]);
    assert(Exists(root + forgotten) && Exists(park + L"\\my notes.txt"));
    assert(SourceOf(elsewhere).path.find(other + L"\\Park") == 0);          // not in the output folder
    // One a re-encode waits for follows when that is done, also in a later session.
    assert(SourceOf(busy).path.find(park) == 0 && Exists(SourceOf(busy).path));
    history::ReloadForTest();
    history::SetSingleFolder(kPlugin, true);
    assert(SourceOf(busy).path.find(park) == 0);
    Write(park + L"\\Ballest_Park_0-00-31.000_Player_Enc01_SW_AV1.mp4", "made");
    history::JobEnded(waiting, true, {park + L"\\Ballest_Park_0-00-31.000_Player_Enc01_SW_AV1.mp4"}, "");
    assert(SourceOf(busy).path == root + L"\\Ballest_Park_0-00-31.000_Player_Src00_SW_PYW.mkv" && Exists(SourceOf(busy).path));
    assert(JobOf(waiting).there == root + L"\\Ballest_Park_0-00-31.000_Player_Enc01_SW_AV1.mp4" && Exists(JobOf(waiting).there));
    assert(history::FilesToMove(kPlugin, root, true) == 0);
    // Back again. Another run of the same map and time is in the map's folder: this one gets a number, in all its names.
    history::SetSingleFolder(kPlugin, false);
    const uint64_t same = add("Park", park + run + L"_Src00_HW_H265.mkv");
    history::MoveFiles(kPlugin, root, false);
    assert(SourceOf(done).path == park + run + L" (2)_Src00_SW_PYW.mkv" && Exists(SourceOf(done).path) && Exists(SourceOf(same).path));
    assert(JobOf(made).outputs[1] == park + run + L" (2)_Enc01_HW_AV1_Part2.mp4" && Exists(JobOf(made).there) && Exists(park + forgotten));
    // Once more without the notes: the map's folder is empty, and goes. A file in use stays, and moves at the next start.
    DeleteFileW((park + L"\\my notes.txt").c_str());
    history::SetSingleFolder(kPlugin, true);
    const HANDLE inUse = CreateFileW(SourceOf(same).path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    history::MoveFiles(kPlugin, root, true);
    assert(SourceOf(same).path.find(park) == 0 && SourceOf(done).path.find(root + L"\\Ballest") == 0 && Exists(park));
    CloseHandle(inUse);
    history::ReloadForTest();
    assert(SourceOf(same).path.find(root + L"\\Ballest") == 0 && Exists(SourceOf(same).path) && !Exists(park));
    // A map's folder made here opens in Explorer's Details view, and goes with its last video. One that is there stays as it is.
    const std::wstring view = park + L"\\desktop.ini";
    const auto has = [](const std::wstring& path, DWORD attributes) { return (GetFileAttributesW(path.c_str()) & attributes) == attributes; };
    history::SetSingleFolder(kPlugin, false);
    history::MoveFiles(kPlugin, root, false);
    assert(SourceOf(done).path.find(park) == 0 && Read(view).find("FolderType=Generic") != std::string::npos);
    // (Wine has no read-only folders)
    SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_READONLY);
    assert(has(view, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM) && has(park, FILE_ATTRIBUTE_READONLY) == has(other, FILE_ATTRIBUTE_READONLY));
    SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_NORMAL);
    history::SetSingleFolder(kPlugin, true);
    history::MoveFiles(kPlugin, root, true);
    assert(SourceOf(done).path.find(root + L"\\Ballest") == 0 && !Exists(park));
    std::filesystem::create_directories(park);
    history::MakeFolderOf(park + L"\\a.mkv");
    assert(!Exists(view));
    // The player's own desktop.ini (an icon, say) keeps the folder.
    Write(view, "[.ShellClassInfo]");
    history::SetSingleFolder(kPlugin, false);
    history::MoveFiles(kPlugin, root, false);
    history::SetSingleFolder(kPlugin, true);
    history::MoveFiles(kPlugin, root, true);
    assert(Read(view) == "[.ShellClassInfo]");
    // An output folder named like the map is no map's folder.
    const std::wstring named = root + L"\\Named";
    std::filesystem::create_directories(named);
    const uint64_t flat = add("Named", named + L"\\Ballest_Named_0-00-01.000_Player_Src00_SW_PYW.mkv");
    assert(history::FilesToMove(kPlugin, named, true) == 0 && history::FilesToMove(kPlugin, named, false) == 1);
    history::SetSingleFolder(kPlugin, false);
    history::MoveFiles(kPlugin, named, false);
    assert(SourceOf(flat).path == named + L"\\Named\\Ballest_Named_0-00-01.000_Player_Src00_SW_PYW.mkv" && Exists(SourceOf(flat).path));
    // Without being asked nothing moves, also at the next start.
    history::SetSingleFolder(kPlugin, true);
    history::ReloadForTest();
    assert(SourceOf(flat).path.find(named + L"\\Named\\") == 0);
}

// The files' names: a recording is Src00 of its run, its re-encodes Enc01 and on, and no name is ever given twice.
void Names() {
    Clean();
    Options options = Settings();
    options.pyrowave = options.rawOutput = false;
    options.codec = Codec::H265;
    options.hardware = true;
    assert(history::SourceTag(options) == L"HW_H265" && history::EncoderTag(Codec::AV1, false) == L"SW_AV1" && history::EncoderTag(Codec::H264, true) == L"HW_H264");
    options.pyrowave = true;
    const std::wstring run = kDir + L"\\Ballest_map_0-00-29.905_Player";
    const std::wstring name = history::SourceName(run, options);
    assert(name == run + L"_Src00_SW_PYW" && history::RunName(name + L".mkv") == run && history::RunName(run + L".mkv") == run);
    assert(history::FreeRunName(run) == run && history::NextReencode(name + L".mkv") == 1);
    // A run is known while its recording is only in memory; the same time again is a run of its own.
    Clip clip;
    clip.track = "map";
    clip.path = kDir + L"\\temporary.mkv";
    clip.target = name + L".mkv";
    const uint64_t source = history::AddSource(kPlugin, clip, options);
    assert(history::FreeRunName(run) == run + L" (2)");
    // Numbers go on from the highest, also when a re-encode's file was deleted, or the history doesn't know the file.
    const auto ended = [](uint64_t of, const std::wstring& file) { history::JobEnded(history::AddJob(of, Settings()), true, {file}, ""); };
    ended(source, run + L"_Enc01_HW_AV1.mp4");
    assert(history::NextReencode(name + L".mkv") == 2);
    Write(run + L"_Enc04_SW_AV1_Part1.mp4", "4");
    assert(history::NextReencode(name + L".mkv") == 5);
    Write(run + L"_Enc120_SW_AV1.mp4", "120");
    assert(history::NextReencode(name + L".mkv") == 121);
    // Only the player's name differs in its end: another run.
    assert(history::FreeRunName(run + L"2") == run + L"2" && history::NextReencode(run + L"2.mkv") == 1);
    // One from before the numbers keeps its name, and its earlier re-encodes count.
    const std::wstring before = kDir + L"\\Ballest_map_0-00-31.000_Player";
    clip.target = before + L".mkv";
    const uint64_t old = history::AddSource(kPlugin, clip, options);
    assert(history::NextReencode(clip.target) == 1 && history::FreeRunName(before) == before + L" (2)");
    ended(old, before + L".mp4");
    ended(old, before + L" (re-encoded).mp4");
    assert(history::NextReencode(clip.target) == 3);
    ended(old, before + L"_Enc03_HW_AV1.mp4");
    assert(history::NextReencode(clip.target) == 4);
    // Files the history has forgotten are a run too.
    const std::wstring forgotten = kDir + L"\\Ballest_map_0-00-32.000_Player";
    Write(forgotten + L" (re-encoded).mp4", "old");
    Write(forgotten + L" (2)_Src00_HW_AV1.mkv", "new");
    assert(history::FreeRunName(forgotten) == forgotten + L" (3)");
    DeleteFileW((run + L"_Enc04_SW_AV1_Part1.mp4").c_str());
    DeleteFileW((run + L"_Enc120_SW_AV1.mp4").c_str());
    DeleteFileW((forgotten + L" (re-encoded).mp4").c_str());
    DeleteFileW((forgotten + L" (2)_Src00_HW_AV1.mkv").c_str());
}

void Queue() {
    Clean();
    const uint64_t source = AddOnDisk(L"queue");
    std::vector<uint64_t> jobs, ran;
    for (int i = 0; i < 4; ++i) jobs.push_back(history::AddJob(source, Settings()));
    std::vector<std::thread> threads;
    for (auto it = jobs.rbegin(); it != jobs.rend(); ++it)      // the threads start in the wrong order
        threads.emplace_back([&ran, job = *it] {
            history::Turn turn(job);
            ran.push_back(job);                                 // one at a time: no lock
            Sleep(5);
        });
    for (auto& thread : threads) thread.join();
    assert(ran == jobs);
    // A re-encode that would delete the source leaves that to the last one waiting for it.
    history::JobStarted(jobs[0]);
    assert(history::PassDeletionOn(source) && JobOf(jobs[3]).options.deleteOriginal && !JobOf(jobs[1]).options.deleteOriginal);
    for (const uint64_t job : jobs) history::Drop(job, "test");
    assert(!history::PassDeletionOn(source) && !history::Waiting(source));
}

// RunJob with sources that can't be decoded.
void Failing() {
    Clean();
    Options options = Settings();
    options.deleteOriginal = true;
    const uint64_t gone = AddOnDisk(L"gone", options), goneJob = history::AddJob(gone, options);
    DeleteFileW((kDir + L"\\gone.mkv").c_str());
    RunJob(goneJob);
    assert(JobOf(goneJob).state == JS::Failed && JobOf(goneJob).error.find("gone") != std::string::npos);

    // On disk: still there, although it was to be deleted afterwards.
    const uint64_t disk = AddOnDisk(L"bad", options), diskJob = history::AddJob(disk, options);
    RunJob(diskJob);
    assert(JobOf(diskJob).state == JS::Failed && Exists(kDir + L"\\bad.mkv") && SourceOf(disk).state == SS::Disk);

    // Only in memory: kept there while another re-encode of it waits, then written to disk rather than lost.
    options.reencodeMemory = true;
    const uint64_t memory = Add(L"memory", options);
    history::Hold(memory, Memory("not a video").Get());
    const uint64_t first = history::AddJob(memory, options), second = history::AddJob(memory, options);
    RunJob(first);
    assert(JobOf(first).state == JS::Failed && SourceOf(memory).state == SS::Memory && !Exists(kDir + L"\\memory.mkv"));
    RunJob(second);
    assert(JobOf(second).state == JS::Failed && JobOf(second).error.find("saved to disk") != std::string::npos);
    assert(SourceOf(memory).state == SS::Disk && Read(kDir + L"\\memory.mkv") == "not a video" && !history::Held(memory));
    assert(history::Current().job == 0);
}

// Cancelling a queued re-encode, and switching to one: a race that is on holds each when its turn has come.
void Switching() {
    Clean();
    Options options = Settings();
    options.reencodeDuringRun = RunPolicy::Pause;
    const uint64_t disk = AddOnDisk(L"switched"), memory = Add(L"only", options);
    Write(kDir + L"\\switched.mkv", "not a video");
    history::Hold(memory, Memory("not a video").Get());
    history::RunActive() = true;
    std::vector<uint64_t> jobs;
    std::vector<std::thread> threads;
    for (const uint64_t source : {disk, disk, disk, memory}) jobs.push_back(history::AddJob(source, options));
    for (const uint64_t job : jobs) threads.emplace_back(RunJob, job);
    const auto until = [](auto&& done) {
        for (int i = 0; i < 500 && !done(); ++i) Sleep(10);
        assert(done());
    };
    const auto turnOf = [&](uint64_t job) { until([&] { return history::Current().job == job; }); };
    std::string error;
    turnOf(jobs[0]);
    // The one switched to comes first and the one it takes the turn from right behind it, before those asked for earlier.
    assert(history::SwitchTo(jobs[2], error) && error.empty());
    turnOf(jobs[2]);
    assert(JobOf(jobs[0]).state == JS::Queued && JobOf(jobs[2]).sooner > JobOf(jobs[0]).sooner && JobOf(jobs[0]).sooner > 0);
    assert(history::SwitchTo(jobs[2], error) && !history::SwitchTo(12345, error) && !error.empty());
    // Cancelled while its turn has come: gone, and the next one follows. Its source is as it was.
    error.clear();
    assert(history::Cancel(jobs[2], error) && error.empty() && history::Cancelled(jobs[2]) && history::Jobs(disk).size() == 2);
    turnOf(jobs[0]);
    // The last one that needs a source held only in memory: it goes to disk.
    assert(history::Cancel(jobs[3], error) && !history::Cancel(jobs[3], error) && !error.empty());
    until([&] { return SourceOf(memory).state == SS::Disk && !history::Held(memory); });
    assert(Read(kDir + L"\\only.mkv") == "not a video" && history::Jobs(memory).empty());
    history::RunActive() = false;
    for (auto& thread : threads) thread.join();
    for (const uint64_t job : {jobs[0], jobs[1]}) assert(JobOf(job).state == JS::Failed);
    assert(!history::Cancel(jobs[0], error) && !history::SwitchTo(jobs[0], error) && history::Current().job == 0);

    // The order, and finished parts, survive the game closing; a cancelled one's parts are deleted.
    const uint64_t early = history::AddJob(disk, options), late = history::AddJob(disk, options);
    const std::wstring part = kDir + L"\\late.part1.fit.mp4";
    Write(part, "x");
    history::JobPartDone(late, part);
    assert(history::SwitchTo(late, error));
    history::ReloadForTest();
    assert((history::TakeUnfinished(kPlugin) == std::vector<uint64_t>{early, late}));
    {
        history::Turn turn(late);           // (would wait for ever if `early` came first)
        assert(Exists(part) && JobOf(late).partsDone.size() == 1);
    }
    assert(history::Cancel(late, error) && !Exists(part) && history::Cancel(early, error));
}

// "Slow down" chosen while a race holds a re-encode: that one goes on during the race, and so do those queued or added
// later, though their recordings were made under "pause".
void ChangedDuringRun() {
    Clean();
    Options options = Settings();
    options.reencodeDuringRun = RunPolicy::Pause;
    const uint64_t disk = AddOnDisk(L"held");
    Write(kDir + L"\\held.mkv", "not a video");
    history::RunActive() = true;
    const uint64_t running = history::AddJob(disk, options), queued = history::AddJob(disk, options);
    std::thread first(RunJob, running), second(RunJob, queued);
    for (int i = 0; i < 500 && !history::Current().paused; ++i) Sleep(10);
    assert(history::Current().paused && history::Current().job == running);
    history::SetRunPolicy("other", RunPolicy::Throttle);
    Sleep(600);
    assert(history::Current().paused && history::Current().job == running);
    history::SetRunPolicy(kPlugin, RunPolicy::Throttle);
    first.join();
    second.join();
    assert(history::RunActive() && !history::Current().paused);
    for (const uint64_t job : {running, queued}) assert(JobOf(job).state == JS::Failed);      // (it is not a video)
    assert(JobOf(history::AddJob(disk, options)).options.reencodeDuringRun == RunPolicy::Throttle);
    history::SetRunPolicy(kPlugin, RunPolicy::Pause);
    assert(JobOf(running).options.reencodeDuringRun == RunPolicy::Throttle);                  // ended: left as it was
    history::RunActive() = false;
}

uint64_t AddRun(const char* track, const char* map, double time, Achievement achievement = Achievement::PersonalBest, const char* board = "",
                bool kept = false, const char* day = "") {
    static int number = 0;
    Clip clip;
    clip.target = kDir + L"\\run" + std::to_wstring(++number) + L".mkv";
    clip.track = track;
    clip.map = map;
    clip.board = board;
    clip.clip = kept;
    clip.daily = day;
    clip.time = time;
    clip.achievement = achievement;
    Options options = Settings();
    options.deleteOriginal = true;
    const uint64_t source = history::AddSource(kPlugin, clip, options);
    Write(clip.target, "not a video");
    history::SourceOnDisk(source, clip.target, 11);
    return source;
}
using Ids = std::vector<uint64_t>;

// Which runs are on one map, and which of them is its best.
void MapsAndRuns() {
    Clean();
    assert(history::MapId("custom:123:File_Maker") == "custom:123" && history::MapId("custom:123:") == "custom:123");
    assert(history::WorkshopId("custom:123:File_Maker") == 123 && !history::WorkshopId("custom:local:123") && !history::WorkshopId("map:Level:1") && !history::WorkshopId(""));
    assert(history::MapId("custom:local:123") == "custom:local:123" && history::MapId("map:Level:1") == "map:Level:1" && history::MapId("").empty());
    const uint64_t old = AddRun("Eclipsed", "", 30), slow = AddRun("Eclipsed", "custom:1:Eclipsed_A", 29), best = AddRun("Eclipsed", "custom:1:Renamed_A", 28),
                   other = AddRun("\u00c4pfel", "custom:local:Apfel", 50), notBest = AddRun("Eclipsed", "custom:1:Eclipsed_A", 20, Achievement::None);
    assert((history::Maps(kPlugin) == Ids{best, other}) && history::Maps("other").empty());
    assert((history::RunsOfMap(old) == Ids{best, notBest, slow, old}) && (history::RunsOfMap(other) == Ids{other}));
    assert((history::Maps(kPlugin, "ECLIP") == Ids{best}) && (history::Maps(kPlugin, "\u00e4PF") == Ids{other}) && history::Maps(kPlugin, "x").empty());
    assert(history::MapKey(old) == "custom:1:Eclipsed_A" && history::MapBoard(old).empty());
    // Two maps of that name: it isn't known which one the old run is on, until one is entered on which no run was faster.
    const uint64_t second = AddRun("Eclipsed", "map:Eclipsed", 60);
    assert((history::Maps(kPlugin) == Ids{second, best, other, old}) && history::MapKey(old).empty());
    const auto unknown = history::UnknownMaps(kPlugin);
    assert(unknown.size() == 1 && unknown[0].track == "Eclipsed" && unknown[0].best == 30 && unknown[0].source == old);
    history::NoteMap("map:Eclipsed", "Eclipsed", 60, "Board A");
    assert(history::MapKey(old).empty() && history::MapBoard(second) == "Board A");
    history::NoteMap("custom:1:Eclipsed_A", "Eclipsed", 0, "");
    assert(history::MapKey(old).empty());
    history::NoteMap("custom:1:Eclipsed_A", "Eclipsed", 28, "");
    assert(history::MapKey(old) == "custom:1:Eclipsed_A" && history::UnknownMaps(kPlugin).empty());
    const uint64_t named = AddRun("Never entered", "", 12);
    history::SetMap(named, "custom:77:");
    history::ReloadForTest();
    assert(history::MapKey(named) == "custom:77:" && history::MapBoard(second) == "Board A" && (history::RunsOfMap(best) == Ids{best, notBest, slow, old}));
    // A Daily challenge is a map of its own, whatever map it is on, and so is the next day's.
    const auto daily = [](double time, const char* day, const char* board) { return AddRun("Eclipsed", "custom:1:Eclipsed_A", time, Achievement::PersonalBest, board, false, day); };
    const uint64_t slower = daily(25, "2026-12-29", ""), faster = daily(24, "2026-12-29", "Daily A"), next = daily(27, "2026-12-30", "Daily B");
    assert((history::Maps(kPlugin, "eclipsed") == Ids{next, faster, second, best}) && (history::RunsOfMap(slower) == Ids{faster, slower}));
    assert((history::RunsOfMap(best) == Ids{best, notBest, slow, old}) && (history::RunsOfMap(next) == Ids{next}));
    assert(history::MapKey(next) == "custom:1:Eclipsed_A" && history::MapBoard(slower) == "Daily A" && history::MapBoard(next) == "Daily B" && history::MapBoard(best).empty());
    AddRun("No map", "", 9, Achievement::PersonalBest, "", false, "2026-12-30");
    assert(history::UnknownMaps(kPlugin).empty());
}

// A map's new personal best takes the re-encodes of its slower runs out of the queue, and their sources as the settings say.
void Slower() {
    Clean();
    Options options = Settings();
    options.deleteOriginal = true;
    options.reencodeDuringRun = RunPolicy::Pause;
    const auto until = [](auto&& done) {
        for (int i = 0; i < 500 && !done(); ++i) Sleep(10);
        assert(done());
    };
    const char* const map = "custom:5:Hill";
    history::SetCancelRules(kPlugin, {true, true});
    const uint64_t running = AddRun("Hill", map, 40, Achievement::PersonalBest, "Hill"), queued = AddRun("Hill", map, 39), asked = AddRun("Hill", map, 38),
                   locked = AddRun("Hill", map, 37), daily = AddRun("Hill", map, 36, Achievement::PersonalBest, "Daily"), elsewhere = AddRun("Dale", "custom:6:Dale", 99),
                   clip = AddRun("Hill", map, 50, Achievement::None), big = AddRun("Hill", map, 35.5),
                   scissors = AddRun("Hill", map, 45, Achievement::PersonalBest, "Hill", true),
                   today = AddRun("Hill", map, 46, Achievement::PersonalBest, "", false, "2026-12-30");
    history::RunActive() = true;
    std::vector<uint64_t> jobs;
    std::vector<std::thread> threads;
    for (const uint64_t source : {running, queued, asked, locked, daily, elsewhere, clip, big, scissors, today}) jobs.push_back(history::AddJob(source, options, source == asked));
    for (const uint64_t job : jobs) threads.emplace_back(RunJob, job);
    until([&] { return history::Current().job == jobs[0]; });
    std::string error;
    assert(history::SetLocked(jobs[3], true) && JobOf(jobs[3]).locked && !history::Cancel(jobs[3], error) && !error.empty());
    assert(history::SetLocked(queued, true) && !history::SetLocked(12345, true));
    // No personal best: nothing happens. The same for a run no faster than any.
    history::CancelSlower(clip);
    history::CancelSlower(running);
    assert(history::Jobs(running).size() == 1 && history::Jobs(queued).size() == 1);
    const uint64_t best = AddRun("Hill", map, 35, Achievement::PersonalBest, "Hill");
    history::SetCancelRules(kPlugin, {false, true});         // turned off
    history::CancelSlower(best);
    assert(history::Jobs(running).size() == 1 && history::Jobs(queued).size() == 1);
    history::SetCancelRules(kPlugin, {true, true});
    history::CancelSlower(best);
    until([&] { return history::Jobs(running).empty() && history::Jobs(queued).empty() && history::Jobs(big).empty(); });
    for (const uint64_t source : {asked, locked, daily, elsewhere, clip, scissors, today}) assert(history::Jobs(source).size() == 1);
    until([&] { return SourceOf(running).state == SS::Removed && SourceOf(big).state == SS::Removed; });
    assert(!Exists(SourceOf(running).path) && SourceOf(queued).state == SS::Disk && Exists(SourceOf(queued).path));      // (locked)
    history::RunActive() = false;
    for (auto& thread : threads) thread.join();
    assert(history::Current().job == 0);
    // Locked: neither deleted by hand nor by a re-encode, also in a later session.
    history::ReloadForTest();
    assert(SourceOf(queued).locked && JobOf(jobs[3]).locked && !history::MayDelete(queued));
    error.clear();
    assert(!history::MarkDeleted(queued, error) && error.find("locked") != std::string::npos);
    assert(history::SetLocked(queued, false) && history::MayDelete(queued));
    error.clear();
    assert(history::MarkDeleted(queued, error));
    history::DeleteMarked(queued);
    // Cancelled by a new personal best or by hand: the source goes only if the player wants that, whatever the sizes. One in memory
    // that stays is written then.
    history::KeepSizes sizes;
    sizes.fill(1 << 20);
    double time = 20;
    for (const bool drop : {false, true})
        for (const bool byHand : {false, true}) {
            history::SetKeepSizes(kPlugin, drop ? sizes : history::KeepSizes{});
            history::SetCancelRules(kPlugin, {true, drop});
            const uint64_t memory = AddRun("Lake", "custom:7:Lake", time--);
            DeleteFileW(SourceOf(memory).path.c_str());
            history::Hold(memory, Memory("not a video").Get());
            const uint64_t job = history::AddJob(memory, options);
            assert(history::Drops(job) == drop);
            history::RunActive() = true;
            std::thread run(RunJob, job);
            until([&] { return history::Current().job == job; });
            if (byHand) assert(history::Cancel(job, error));
            else history::CancelSlower(AddRun("Lake", "custom:7:Lake", time--));
            run.join();
            history::RunActive() = false;
            assert(SourceOf(memory).state == (drop ? SS::Removed : SS::Disk) && Exists(SourceOf(memory).path) != drop && !history::Held(memory));
        }
    // Another re-encode still needs it, it is locked, or the player saved it.
    const uint64_t kept = AddRun("Lake", "custom:7:Lake", 5), one = history::AddJob(kept, options), two = history::AddJob(kept, options);
    assert(!history::Drops(one) && history::Cancel(two, error) && history::Drops(one));
    assert(history::SetLocked(kept, true) && !history::Drops(one) && !history::MayDrop(kept) && history::SetLocked(kept, false) && history::MayDrop(kept));
    history::Keep(kept);
    assert(!history::Drops(one) && !history::MayDrop(kept) && history::Cancel(one, error));
    history::SetCancelRules(kPlugin, {});
}

// Re-encodes in the order they were done, as their files are numbered; then those to come, in the order they will be made.
void Order() {
    Clean();
    const uint64_t source = AddOnDisk(L"order"), other = AddOnDisk(L"other");
    Ids jobs;
    for (int i = 0; i < 4; ++i) jobs.push_back(history::AddJob(i == 1 ? other : source, Settings()));
    const auto order = [&] {
        Ids ids;
        for (const auto& job : history::Jobs(source)) ids.push_back(job.id);
        return ids;
    };
    std::string error;
    assert((order() == Ids{jobs[0], jobs[2], jobs[3]}));
    assert(history::SwitchTo(jobs[3], error) && (order() == Ids{jobs[3], jobs[0], jobs[2]}));
    history::JobStarted(jobs[3]);
    history::JobEnded(jobs[3], true, {kDir + L"\\order_Enc01_SW_AV1.mp4"}, "");
    assert((order() == Ids{jobs[3], jobs[0], jobs[2]}));
    history::JobStarted(jobs[0]);
    history::JobEnded(jobs[0], true, {kDir + L"\\order_Enc02_SW_AV1.mp4"}, "");
    assert((order() == Ids{jobs[3], jobs[0], jobs[2]}) && history::Jobs(other).size() == 1);
    history::ReloadForTest();
    assert((order() == Ids{jobs[3], jobs[0], jobs[2]}) && JobOf(jobs[1]).source == other);
    // Written by an earlier version, in the order they were asked for: by their files' numbers from now on. One that failed stays.
    const uint64_t older = AddOnDisk(L"older");
    Ids asked;
    for (int i = 0; i < 4; ++i) asked.push_back(history::AddJob(older, Settings()));
    const wchar_t* const files[] = {L"\\older_Enc03_SW_AV1.mp4", nullptr, L"\\older_Enc01_HW_H264.mp4", L"\\older_Enc02_SW_AV1.mp4"};
    for (size_t i = 0; i < 4; ++i) {
        history::JobStarted(asked[i]);
        if (files[i]) history::JobEnded(asked[i], true, {kDir + files[i]}, "");
        else history::JobEnded(asked[i], false, {}, "failed");
    }
    history::ReloadForTest();
    std::vector<uint64_t> now;
    for (const auto& job : history::Jobs(older)) now.push_back(job.id);
    assert((now == Ids{asked[2], asked[1], asked[3], asked[0]}));
}

// Which sources a successful re-encode may delete.
void KeepSizes() {
    Clean();
    const auto add = [](Achievement achievement, uint64_t bytes) {
        Clip clip;
        clip.target = kDir + L"\\sized.mkv";
        clip.achievement = achievement;
        if (achievement == Achievement::Gold) clip.countdown = 9310000;
        const uint64_t source = history::AddSource(kPlugin, clip, Settings());
        history::SourceOnDisk(source, clip.target, bytes);
        return source;
    };
    using A = Achievement;
    assert(!history::HasKeepSizes(kPlugin) && history::MayDelete(add(A::WorldRecord, 1)));      // no sizes: as Enable said
    assert(!history::MayDelete(12345));
    history::SetKeepSizes("other", {});
    history::KeepSizes sizes = {0, 10, 20, 5, 30, 30, 40, 100};     // silver under bronze: raised to it
    history::SetKeepSizes(kPlugin, sizes);
    const std::pair<A, uint64_t> largest[] = {{A::PersonalBest, 10}, {A::Bronze, 20}, {A::Silver, 20}, {A::Gold, 30},
                                              {A::Author, 30}, {A::Top10, 40}, {A::WorldRecord, 100}, {A::Unknown, 100}};
    for (const auto& [achievement, bytes] : largest)
        assert(!history::MayDelete(add(achievement, bytes)) && history::MayDelete(add(achievement, bytes + 1)));
    assert(history::MayDelete(add(A::None, 1)));
    // A re-encode that failed before changes nothing.
    const uint64_t pb = add(A::PersonalBest, 11);
    history::Drop(history::AddJob(pb, Settings()), "test");
    assert(history::MayDelete(pb));
    // One the player saved to disk themselves is kept, in a later session too.
    const uint64_t asked = add(A::None, 500);
    assert(history::MayDelete(asked));
    history::Keep(asked);
    assert(!history::MayDelete(asked) && SourceOf(asked).keep && !SourceOf(pb).keep);
    // What the run achieved is known in a later session; an entry from before it was written counts as the best there is.
    const uint64_t gold = add(A::Gold, 35);
    Clip fourth;
    fourth.target = kDir + L"\\fourth.mkv";
    fourth.achievement = A::Top10;
    fourth.rank = 4;
    fourth.board = "Map_\"Test\"_01";
    fourth.daily = "2026-12-30";
    const uint64_t placed = history::AddSource(kPlugin, fourth, Settings());
    history::SourceOnDisk(placed, fourth.target, 1);
    // A clip is kept whatever its size, in a later session too.
    Clip clip;
    clip.target = kDir + L"\\clip.mkv";
    clip.achievement = A::None;
    clip.clip = true;
    const uint64_t scissors = history::AddSource(kPlugin, clip, Settings());
    history::SourceOnDisk(scissors, clip.target, 1000);
    assert(!history::MayDelete(scissors) && !SourceOf(gold).clip);
    // Only a clip can be named, and a long name is cut between characters.
    std::string longest;
    for (int i = 0; i < 100; ++i) longest += "\u00c4";
    assert(!history::RenameClip(gold, "Gold") && SourceOf(gold).name.empty() && !history::RenameClip(12345, "Nothing"));
    assert(history::RenameClip(scissors, longest + "\u00c4 more") && SourceOf(scissors).name == longest);
    assert(history::RenameClip(scissors, "   ") && SourceOf(scissors).name.empty());
    assert(history::RenameClip(scissors, "  My \"best\"\n sh\u00f6t ") && SourceOf(scissors).name == "My \"best\" sh\u00f6t");
    std::string file = Read(kDir + L"\\recordings.json");
    history::ReloadForTest();
    history::SetKeepSizes(kPlugin, sizes);
    assert(!history::MayDelete(scissors) && SourceOf(scissors).clip && !SourceOf(gold).clip && SourceOf(scissors).name == "My \"best\" sh\u00f6t");
    assert(SourceOf(gold).achievement == A::Gold && history::MayDelete(gold) && SourceOf(gold).rank == 0);
    assert(!history::MayDelete(asked) && SourceOf(asked).keep && !SourceOf(gold).keep);
    assert(SourceOf(placed).board == "Map_\"Test\"_01" && SourceOf(gold).board.empty());
    assert(SourceOf(placed).achievement == A::Top10 && SourceOf(placed).rank == 4 && SourceOf(placed).daily == "2026-12-30");
    assert(SourceOf(gold).countdown == 9310000 && SourceOf(pb).countdown == -1);        // so is how long it counted down
    for (size_t at; (at = file.find("\"achievement\":\"gold\",")) != std::string::npos;) file.erase(at, 21);
    Write(kDir + L"\\recordings.json", file);
    history::ReloadForTest();
    history::SetKeepSizes(kPlugin, sizes);
    assert(SourceOf(gold).achievement == A::Unknown && !history::MayDelete(gold));
}

// A run that comes with its map's parts gets a card of its own, which lasts as long as its source.
void Intro() {
    Clean();
    const auto save = [](bool parts, bool wanted) {
        Options options = Settings();
        options.width = 640;
        options.height = 360;
        Microsoft::WRL::ComPtr<BufferedStream> buffer;
        buffer.Attach(new BufferedStream(0, 0, 1024, true));
        ULONG written = 0;
        assert(SUCCEEDED(buffer->Write("not a video", 11, &written)));
        options.reencodeMemory = true;
        Clip clip;
        clip.target = kDir + L"\\intro.mkv";
        if (parts) clip.intro = std::make_shared<intro::Parts>();
        clip.introWanted = wanted;
        clip.source = history::AddSource(kPlugin, clip, options);
        const auto state = std::make_shared<CaptureState>();
        state->saves = 1;
        SavePb(state, buffer, clip, options, false);
        return clip.source;
    };
    const uint64_t with = save(true, true), without = save(false, true), unwanted = save(true, false);
    intro::Image card;
    assert(intro::Load(history::IntroFile(with), card) && card.width == 640 && card.height == 360);
    assert(!Exists(history::IntroFile(without)) && Exists(history::IntroFile(unwanted)));
    history::ReloadForTest();
    assert(history::Jobs(with)[0].options.intro && !history::Jobs(without)[0].options.intro && !history::Jobs(unwanted)[0].options.intro);
    history::SourceRemoved(with);
    assert(!Exists(history::IntroFile(with)));
    // A history that starts over numbers its sources from 1 again: an old card must not become a new run's.
    const uint64_t last = history::AddSource(kPlugin, {}, Settings());
    Write(history::IntroFile(last + 1), "old");
    assert(history::AddSource(kPlugin, {}, Settings()) == last + 1 && !Exists(history::IntroFile(last + 1)));
}

// SavePb asks once the size is known: a source to be kept goes to disk before its re-encode, not after it.
void SaveKept() {
    for (const bool keep : {true, false}) {
        Clean();
        history::KeepSizes sizes;
        sizes.fill(keep ? 11 : 10);
        history::SetKeepSizes(kPlugin, sizes);
        Options options = Settings();
        options.deleteOriginal = options.reencodeMemory = true;
        Microsoft::WRL::ComPtr<BufferedStream> buffer;
        buffer.Attach(new BufferedStream(0, 0, 1024, true));
        ULONG written = 0;
        assert(SUCCEEDED(buffer->Write("not a video", 11, &written)) && written == 11);
        Clip clip;
        clip.target = kDir + L"\\kept.mkv";
        clip.achievement = Achievement::PersonalBest;
        clip.source = history::AddSource(kPlugin, clip, options);
        const auto state = std::make_shared<CaptureState>();
        state->saves = 1;
        SavePb(state, buffer, clip, options, false);
        const auto jobs = history::Jobs(clip.source);
        assert(jobs.size() == 1 && jobs[0].state == JS::Failed && jobs[0].options.deleteOriginal != keep);
        // Kept: there already. To be deleted: only in memory until the re-encode failed.
        assert((jobs[0].error.find("saved to disk") == std::string::npos) == keep);
        assert(SourceOf(clip.source).state == SS::Disk && Read(kDir + L"\\kept.mkv") == "not a video");
    }
}

// Wine and a bare Windows image have no AAC encoder; a re-encode only asks it which bit rates it has before its tries.
struct AacStub : IMFTransform, IClassFactory {       // (one that lives as long as the test)
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == IID_IClassFactory) *out = static_cast<IClassFactory*>(this);
        else if (id == __uuidof(IMFTransform) || id == IID_IUnknown) *out = static_cast<IMFTransform*>(this);
        else return *out = nullptr, E_NOINTERFACE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown*, REFIID id, void** out) override { return QueryInterface(id, out); }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetOutputAvailableType(DWORD, DWORD index, IMFMediaType** type) override {
        if (index || FAILED(MFCreateMediaType(type))) return MF_E_NO_MORE_TYPES;
        (*type)->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        (*type)->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        (*type)->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamLimits(DWORD*, DWORD*, DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStreamCount(DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStreamIDs(DWORD, DWORD*, DWORD, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputStreamInfo(DWORD, MFT_INPUT_STREAM_INFO*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputStreamInfo(DWORD, MFT_OUTPUT_STREAM_INFO*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAttributes(IMFAttributes**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputStreamAttributes(DWORD, IMFAttributes**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputStreamAttributes(DWORD, IMFAttributes**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddInputStreams(DWORD, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputAvailableType(DWORD, DWORD, IMFMediaType**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetInputType(DWORD, IMFMediaType*, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetOutputType(DWORD, IMFMediaType*, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputCurrentType(DWORD, IMFMediaType**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputCurrentType(DWORD, IMFMediaType**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputStatus(DWORD, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputStatus(DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessEvent(DWORD, IMFMediaEvent*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessMessage(MFT_MESSAGE_TYPE, ULONG_PTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessInput(DWORD, IMFSample*, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessOutput(DWORD, DWORD, MFT_OUTPUT_DATA_BUFFER*, DWORD*) override { return E_NOTIMPL; }
};

// A second of grey frames, as recorded with rawOutput.
Microsoft::WRL::ComPtr<IStream> Grey() {
    Microsoft::WRL::ComPtr<IStream> memory;
    assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)));
    Mkv mkv;
    assert(mkv.Open(memory.Get(), 320, 180, 30, "V_UNCOMPRESSED", {}, VideoColour{8, false}, "NV12"));
    const Bytes grey(320 * 180 * 3 / 2, 128);
    for (int i = 0; i < 30; ++i) assert(mkv.Packet(1, i * 33333, true, grey.data(), grey.size()));
    assert(mkv.Close());
    return memory;
}

// A re-encode closed on after its second try, which was final: taken up again it uses that try instead of encoding (it
// couldn't here), and only then deletes its source. With a try's file damaged it has to encode, fails, and keeps the source.
void GoingOn() {
    assert(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    static AacStub stub;
    DWORD cookie = 0;
    assert(SUCCEEDED(CoRegisterClassObject(CLSID_AACMFTEncoder, static_cast<IClassFactory*>(&stub), CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie)));
    for (const bool whole : {true, false}) {
        Clean();
        Options options = Settings();
        options.pyrowave = false;
        options.rawOutput = options.deleteOriginal = true;
        options.width = 320;
        options.height = 180;
        options.fps = 30;
        options.reencodeWidth = options.reencodeHeight = 0;
        options.maxBytes = 1000000;
        const std::wstring path = kDir + L"\\going.mkv";
        history::WriteStream(Grey().Get(), path, false);
        const uint64_t source = Add(L"going", options);
        history::SourceOnDisk(source, path, 1);
        const uint64_t job = history::AddJob(source, options);
        history::JobStarted(job);
        const std::wstring own = std::to_wstring(job);
        Write(kDir + L"\\going.job" + own + L".fit1.mp4", std::string(1500000, 'a'));
        Write(kDir + L"\\going.job" + own + L".fit2.mp4", std::string(965000, whole ? 'b' : 'c'));
        Write(kDir + L"\\going.job" + own + L".fit3.mp4", "half a try");
        history::JobTries(job, {{0, Codec::AV1, false, 30, 1500000, 1500000}, {0, Codec::AV1, false, 36, 965000, whole ? 965000u : 965001u}});
        history::ReloadForTest();
        assert(history::TakeUnfinished(kPlugin).size() == 1);
        RunJob(job);
        const history::Job after = JobOf(job);
        if (!whole) std::printf("history_test: (a damaged try: %s)\n", after.error.c_str());
        assert(after.tries.empty() && !Exists(kDir + L"\\going.job" + own + L".fit1.mp4") && !Exists(kDir + L"\\going.job" + own + L".fit2.mp4") && !Exists(kDir + L"\\going.job" + own + L".fit3.mp4"));
        assert(after.state == (whole ? JS::Finished : JS::Failed) && Exists(path) != whole);
        assert(!whole || Read(after.outputs.front()) == std::string(965000, 'b'));
        assert(!whole || after.outputs.front() == kDir + L"\\going_Enc01_SW_AV1.mp4");     // named by what made it
    }
    // The same with the source and its best try only in memory, as after switching to another re-encode: no file of either is
    // written while the game runs. Closing it writes both, and the next session goes on after the tries.
    for (const bool closing : {false, true}) {
        Clean();
        Options options = Settings();
        options.pyrowave = false;
        options.rawOutput = options.deleteOriginal = options.reencodeMemory = true;
        options.width = 320;
        options.height = 180;
        options.fps = 30;
        options.reencodeWidth = options.reencodeHeight = 0;
        options.maxBytes = 1000000;
        const std::wstring path = kDir + L"\\going.mkv";
        const uint64_t source = Add(L"going", options);
        history::Hold(source, Grey().Get());
        const uint64_t job = history::AddJob(source, options);
        const std::wstring fit = kDir + L"\\going.job" + std::to_wstring(job) + L".fit2.mp4";
        history::JobTries(job, {{0, Codec::AV1, false, 30, 1500000, 0}, {0, Codec::AV1, false, 36, 965000, 0}});
        history::HeldTry held{1, nullptr, false, [fit](IStream* from) {
            history::WriteStream(from, fit, true);
            return uint64_t{965000};
        }};
        assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &held.file)));
        const std::string best(965000, 'b');
        assert(SUCCEEDED(held.file->Write(best.data(), 965000, nullptr)));
        history::HoldTry(job, held);
        assert(!Exists(path) && !Exists(fit) && history::Pending().unsaved == 1);
        if (closing) {
            std::string error;
            assert(history::SaveEverything(error) && Exists(path) && Read(fit) == best);
            assert(JobOf(job).tries[1].bytes == 965000 && !JobOf(job).tries[0].bytes && history::Pending().unsaved == 0);
            history::ReloadForTest();
            assert(history::TakeUnfinished(kPlugin).size() == 1);
        }
        const uint64_t before = gBytesToDisk;
        RunJob(job);
        const history::Job after = JobOf(job);
        if (after.state != JS::Finished) std::printf("history_test: %s\n", after.error.c_str());
        assert(after.state == JS::Finished && Read(after.outputs.front()) == best);
        assert(gBytesToDisk - before == (closing ? 0 : 965000));        // the finished file, never the source
        assert(!Exists(path) && !Exists(fit) && !history::FindHeldTry(job, held));
    }
    CoRevokeClassObject(cookie);
    CoUninitialize();
}

// Many sources: the oldest are forgotten, but never one that is not finished with.
void Limit() {
    Clean();
    const uint64_t waiting = AddOnDisk(L"waiting"), job = history::AddJob(waiting, Settings()), oldest = AddOnDisk(L"old");
    for (int i = 0; i < 200; ++i) AddOnDisk(L"old");
    history::Source s;
    assert(history::Find(waiting, s) && !history::Find(oldest, s) && history::Sources(kPlugin).size() == 200);
    history::Drop(job, "test");
}
}

namespace hostlog {
std::wstring DataDir() { return kDir; }
void Open() {}
void Write(const char*, const std::string&, const std::string&) {}
std::string Hex(unsigned long long) { return {}; }
size_t LineCount() { return 0; }
std::string Line(size_t) { return {}; }
void OpenFile() {}
}

int main() {
    Previews();         // first: a session never sees an id twice, and it goes by that
    Restart();
    Crashes();
    Damaged();
    Saving();
    Availability();
    Deleting();
    Folders();
    SingleFolder();
    Names();
    Queue();
    Failing();
    Switching();
    ChangedDuringRun();
    MapsAndRuns();
    Slower();
    Order();
    KeepSizes();
    Intro();
    SaveKept();
    GoingOn();
    Limit();
    Clean();
    std::puts("history_test: restart, crashes, sources in memory, the queue, switching, failed re-encodes, kept sources and previews: ok");
    return 0;
}
