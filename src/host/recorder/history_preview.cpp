#include "history_preview.hpp"

#include "capture_check.hpp"
#include "common.hpp"
#include "history.hpp"
#include "intro.hpp"
#include "../log.hpp"
#include "video_encoder.hpp"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

namespace recording::history {
using Microsoft::WRL::ComPtr;
namespace {
std::mutex gLock;
std::set<uint64_t> gThere;              // the picture is there
std::set<uint64_t> gTried;              // being made, or could not be
std::map<uint64_t, std::vector<std::wstring>> gSlides;      // those that are there
std::set<uint64_t> gSlidesTried;
std::deque<uint64_t> gAsked, gSlidesAsked;                  // for the background thread; the pictures come first
bool gWorking = false;

// One file with (a part of) a recording in it, and how much of its start is not the recording's own.
struct Footage {
    std::wstring path;
    ComPtr<IStream> memory;
    Options recorded;
    int64_t skip = 0;
};
// The recording itself, else the files of the first re-encode of it that is still there, in order.
std::vector<Footage> FootageOf(uint64_t id) {
    // The memory first: if it is let go of between the two, the source's file is there by then.
    const ComPtr<IStream> memory = Held(id);
    Source source;
    Require(Find(id, source), "it is not in the history any more");
    if (memory || (source.state == SourceState::Disk && FileExists(source.path))) return {{source.path, memory, source.options}};
    for (const Job& job : Jobs(id)) {
        if (job.state != JobState::Finished) continue;
        Options made;                   // (an MP4, whatever it was made from)
        made.codec = job.options.reencodeCodec;
        std::vector<Footage> files;
        for (size_t i = 0; i < job.outputs.size(); ++i)
            if (FileExists(job.outputs[i]))
                files.push_back({job.outputs[i], nullptr, made,
                                 !i && job.options.intro ? intro::TimingFor(source.countdown).fade : 0});
        if (!files.empty()) return files;
    }
    throw Failure{"none of its files is there"};
}

// The map's card: as it was made with the recording, else from the start of a re-encode that opens with it.
bool SaveCard(uint64_t id, const std::wstring& path) {
    intro::Image card;
    if (intro::Load(IntroFile(id), card)) {
        const std::wstring part = path + L".part";
        if (intro::Save(intro::Fill(card, kPreviewWidth, kPreviewHeight), part) &&
            MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
            return true;
        DeleteFileW(part.c_str());
        return false;
    }
    for (const Job& job : Jobs(id))
        if (job.options.intro && job.state == JobState::Finished && !job.outputs.empty() && FileExists(job.outputs.front())) {
            Options made;
            made.codec = job.options.reencodeCodec;
            return SavePreview(FirstFrame(job.outputs.front(), nullptr, made), path);
        }
    return false;
}

void Make(uint64_t id) {
    std::string error;
    const std::wstring path = PreviewFile(id), old = OldPreviewFile(id);
    CreateDirectoryW(path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
    bool made = false;
    try {
        const Runtime runtime;
        try {
            made = SaveCard(id, path);
        } catch (const Failure&) {      // that re-encode can't be read: a frame will do
        }
        // An earlier version's picture is the first frame already.
        if (!made) made = MoveFileExW(old.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
        if (!made) {
            const Footage first = FootageOf(id).front();
            made = SavePreview(FirstFrame(first.path, first.memory.Get(), first.recorded), path);
            if (!made) error = "it could not be written";
        }
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "out of memory";
    }
    if (!made) {
        hostlog::Write("info", "recorder", "No preview picture for recording " + std::to_string(id) + ": " + error);
        return;
    }
    DeleteFileW(old.c_str());
    std::lock_guard lock(gLock);
    gThere.insert(id);
    Changed();
}

std::wstring SlideFile(const std::wstring& folder, unsigned number) {
    return folder + (number < 10 ? L"\\0" : L"\\") + std::to_wstring(number) + L".jpg";
}
std::vector<std::wstring> SlidesIn(const std::wstring& folder) {
    std::vector<std::wstring> files;
    while (files.size() < kSlides && FileExists(SlideFile(folder, static_cast<unsigned>(files.size()) + 1)))
        files.push_back(SlideFile(folder, static_cast<unsigned>(files.size()) + 1));
    return files;
}

// A recording's footage end to end, and frames from it. Opened anew after a race: its memory is not held on to meanwhile.
class Reel {
public:
    explicit Reel(uint64_t id) : files_(FootageOf(id)) {
        for (const Footage& file : files_) {
            const int64_t length = FrameReader(file.path, file.memory.Get(), file.recorded).Duration();
            // One no longer than its opening is shown with it.
            skips_.push_back(file.skip < length ? file.skip : 0);
            lengths_.push_back(length - skips_.back());
            whole_ += lengths_.back();
        }
    }
    // The frame `part` of the way through, `part` from 0 to 1 and never going back; false when there is no new one there.
    bool At(double part, VideoFrame& frame) {
        int64_t at = static_cast<int64_t>(part * static_cast<double>(whole_));
        size_t file = 0;
        while (file + 1 < files_.size() && at >= lengths_[file]) at -= lengths_[file++];
        at += skips_[file];
        if (!reader_ || file != open_) {
            reader_.reset();
            reader_ = std::make_unique<FrameReader>(files_[file].path, files_[file].memory.Get(), files_[file].recorded);
            open_ = file;
            last_ = -1;
        }
        if (at <= last_ || !reader_->At(at, frame)) return false;
        last_ = frame.at;
        return true;
    }

private:
    std::vector<Footage> files_;
    std::vector<int64_t> skips_, lengths_;
    std::unique_ptr<FrameReader> reader_;
    size_t open_ = 0;
    int64_t whole_ = 0, last_ = -1;
};

void MakeSlides(uint64_t id) {
    std::string error;
    const std::wstring folder = FramesFolder(id), part = folder + L".part";
    std::error_code ignored;
    std::filesystem::remove_all(part, ignored);         // (left when the game closed in the middle)
    std::filesystem::create_directories(part, ignored);
    unsigned made = 0;
    try {
        const Runtime runtime;
        std::unique_ptr<Reel> reel;
        for (unsigned i = 0; i < kSlides; ++i) {
            while (RunActive()) {
                reel.reset();
                Sleep(250);
            }
            if (!reel) reel = std::make_unique<Reel>(id);
            VideoFrame frame;
            if (!reel->At((i + 0.5) / kSlides, frame)) continue;
            Require(SavePreview(frame, SlideFile(part, made + 1)), "a picture could not be written");
            ++made;
        }
        Require(made > 0, "the recording has no video frames");
        std::filesystem::remove_all(folder, ignored);
        Require(MoveFileExW(part.c_str(), folder.c_str(), 0) != FALSE, "the pictures could not be put in place");
    } catch (const Failure& failure) {
        error = failure.message;
    } catch (const std::bad_alloc&) {
        error = "out of memory";
    }
    std::filesystem::remove_all(part, ignored);
    if (!error.empty()) {
        hostlog::Write("info", "recorder", "No slideshow for recording " + std::to_string(id) + ": " + error);
        return;
    }
    std::lock_guard lock(gLock);
    gSlides[id] = SlidesIn(folder);
}

void Work() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        uint64_t id = 0;
        bool slides = false;
        {
            std::lock_guard lock(gLock);
            slides = gAsked.empty();
            std::deque<uint64_t>& asked = slides ? gSlidesAsked : gAsked;
            if (asked.empty()) {
                gWorking = false;
                return;
            }
            id = asked.front();
            asked.pop_front();
        }
        if (slides) MakeSlides(id);
        else Make(id);
    }
}
void StartLocked() {
    if (gWorking) return;
    try {
        std::thread(Work).detach();
        gWorking = true;
    } catch (const std::system_error&) {
        gAsked.clear();
        gSlidesAsked.clear();
    }
}
}

std::wstring Preview(uint64_t id) {
    const std::wstring path = PreviewFile(id);
    std::lock_guard lock(gLock);
    if (gThere.count(id)) return path;
    if (gTried.insert(id).second) {
        if (FileExists(path)) {
            gThere.insert(id);
            return path;
        }
        gAsked.push_back(id);
        StartLocked();
    }
    return {};
}

std::vector<std::wstring> Slides(uint64_t id) {
    Source source;
    if (!Find(id, source) || source.state == SourceState::Saving) return {};        // (nothing to read yet)
    std::lock_guard lock(gLock);
    if (const auto there = gSlides.find(id); there != gSlides.end()) return there->second;
    if (!gSlidesTried.insert(id).second) return {};
    std::vector<std::wstring> files = SlidesIn(FramesFolder(id));
    if (!files.empty()) return gSlides[id] = std::move(files);
    gSlidesAsked.push_back(id);
    StartLocked();
    return {};
}

PreviewClaim::PreviewClaim(uint64_t source) : source_(source) {
    std::lock_guard lock(gLock);
    gTried.insert(source);
}
PreviewClaim::~PreviewClaim() {
    if (made_) return;
    std::lock_guard lock(gLock);        // it was never saved: nothing to make one of now, but its file may turn up
    gTried.erase(source_);
}
void PreviewClaim::Make() {
    made_ = true;
    history::Make(source_);
}

bool SavePreview(const VideoFrame& frame, const std::wstring& path) {
    if (frame.width < 2 || frame.height < 2) return false;
    // The part shown, and the average of the pixels behind each of the picture's.
    const double scale = std::min(static_cast<double>(frame.width) / kPreviewWidth, static_cast<double>(frame.height) / kPreviewHeight);
    const double left = (frame.width - scale * kPreviewWidth) / 2, top = (frame.height - scale * kPreviewHeight) / 2;
    const unsigned halfWidth = frame.width / 2, halfHeight = frame.height / 2;
    const uint8_t* const luma = frame.nv12.data();
    const uint8_t* const chroma = luma + static_cast<size_t>(frame.width) * frame.height;
    const auto range = [](double from, double size, unsigned most) {
        const unsigned first = std::min(static_cast<unsigned>(from), most - 1);
        return std::pair{first, std::clamp(static_cast<unsigned>(std::ceil(from + size)), first + 1, most)};
    };
    std::vector<uint8_t> bgr(static_cast<size_t>(kPreviewWidth) * kPreviewHeight * 3);
    for (unsigned row = 0; row < kPreviewHeight; ++row)
        for (unsigned column = 0; column < kPreviewWidth; ++column) {
            const double x = left + column * scale, y = top + row * scale;
            const auto [x0, x1] = range(x, scale, frame.width);
            const auto [y0, y1] = range(y, scale, frame.height);
            const auto [u0, u1] = range(x / 2, scale / 2, halfWidth);
            const auto [v0, v1] = range(y / 2, scale / 2, halfHeight);
            uint64_t sumY = 0, sumU = 0, sumV = 0;
            for (unsigned r = y0; r < y1; ++r)
                for (unsigned c = x0; c < x1; ++c) sumY += luma[static_cast<size_t>(r) * frame.width + c];
            for (unsigned r = v0; r < v1; ++r)
                for (unsigned c = u0; c < u1; ++c) {
                    const uint8_t* const pair = chroma + static_cast<size_t>(r) * frame.width + c * 2;
                    sumU += pair[0];
                    sumV += pair[1];
                }
            const double colours = static_cast<double>(u1 - u0) * (v1 - v0);
            double light = static_cast<double>(sumY) / (static_cast<double>(x1 - x0) * (y1 - y0));
            double blue = static_cast<double>(sumU) / colours - 128, red = static_cast<double>(sumV) / colours - 128;
            if (!frame.fullRange) {
                light = (light - 16) * 255 / 219;
                blue = blue * 255 / 224;
                red = red * 255 / 224;
            }
            // BT.709
            uint8_t* const pixel = &bgr[(static_cast<size_t>(row) * kPreviewWidth + column) * 3];
            const auto byte = [](double value) { return static_cast<uint8_t>(std::clamp(value + 0.5, 0.0, 255.0)); };
            pixel[0] = byte(light + 1.8556 * blue);
            pixel[1] = byte(light - 0.1873 * blue - 0.4681 * red);
            pixel[2] = byte(light + 1.5748 * red);
        }

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> out;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    // Under another name until it is whole: the game may be told of it as soon as it exists.
    const std::wstring part = path + L".part";
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
              SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(part.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(factory->CreateEncoder(path.ends_with(L".jpg") ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &encoder)) &&
              SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(encoder->CreateNewFrame(&out, nullptr)) && SUCCEEDED(out->Initialize(nullptr)) &&
              SUCCEEDED(out->SetSize(kPreviewWidth, kPreviewHeight)) && SUCCEEDED(out->SetPixelFormat(&format)) &&
              IsEqualGUID(format, GUID_WICPixelFormat24bppBGR) &&
              SUCCEEDED(out->WritePixels(kPreviewHeight, kPreviewWidth * 3, static_cast<UINT>(bgr.size()), bgr.data())) &&
              SUCCEEDED(out->Commit()) && SUCCEEDED(encoder->Commit());
    out.Reset();
    encoder.Reset();
    stream.Reset();
    ok = ok && MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(part.c_str());
    return ok;
}

}
