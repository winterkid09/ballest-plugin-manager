#include "../../src/host/recorder/video_encoder.hpp"
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/pyrowave_mkv_reader.hpp"
#include "../../src/host/recorder/reencode.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

// Frames picked from a recording, at any distance, are the ones that reading all of it gives (the History's slideshows).
static void PickFrames() {
    using namespace recording;
    Microsoft::WRL::ComPtr<IStream> stream;
    Check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "create a stream");
    Options options;
    options.width = 320;
    options.height = 180;
    options.fps = 100;
    options.bitrate = 50000000;
    options.mp4 = false;
    options.pyrowave = true;
    constexpr int64_t kStep = 100000;
    constexpr unsigned kFrames = 60;
    {
        std::unique_ptr<Encoder> encoder;
        try {
            encoder = std::make_unique<Encoder>(options, stream.Get(), 0);
        } catch (const Failure& failure) {
            std::printf("pyrowave_capability_test: picking frames skipped, no encoder here: %s\n", failure.message.c_str());
            return;
        }
        Bytes pixels(static_cast<size_t>(options.width) * options.height * 3 / 2, 128);
        for (unsigned i = 0; i < kFrames; ++i) {
            std::fill_n(pixels.begin(), static_cast<size_t>(options.width) * options.height, static_cast<uint8_t>(20 + i * 3));
            encoder->Frame(pixels, i * kStep, kStep);
        }
        encoder->Finish();
    }
    for (unsigned apart = 1; apart <= 17; ++apart) {
        FrameReader reader(L"", stream.Get(), options);
        for (unsigned i = 0; i < kFrames; i += apart) {
            VideoFrame frame;
            Require(reader.At(i * kStep, frame), "a picked frame is missing");
            const int luma = frame.nv12[static_cast<size_t>(options.width) * options.height / 2];
            if (frame.at != i * kStep || std::abs(luma - static_cast<int>(20 + i * 3)) > 1)
                throw Failure{"frame " + std::to_string(i) + ", " + std::to_string(apart) + " from the last, is another one"};
        }
    }
    std::puts("pyrowave_capability_test: frames picked from a recording: ok");
}

// Two recordings in a row with PyroWave kept open between them: the second starts at once and holds its own pictures.
static void KeepOpen() {
    using namespace recording;
    std::shared_ptr<PyrowaveSession> kept, last;
    for (const unsigned width : {640u, 640u, 320u}) {
        Options options;
        options.width = width;
        options.height = 360;
        options.fps = 100;
        options.bitrate = 50000000;
        options.mp4 = false;
        options.pyrowave = true;
        Microsoft::WRL::ComPtr<IStream> stream;
        Check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "create a stream");
        const auto began = std::chrono::steady_clock::now();
        std::unique_ptr<Encoder> encoder;
        try {
            encoder = std::make_unique<Encoder>(options, stream.Get(), 0, SvtAv1Mode::Realtime, 44, false, &kept);
        } catch (const Failure& failure) {
            std::printf("pyrowave_capability_test: keeping PyroWave open skipped, no encoder here: %s\n", failure.message.c_str());
            return;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        const bool again = last && kept == last;
        Require(kept != nullptr && again == (last != nullptr && width == 640), "PyroWave is kept open for the same size only");
        last = kept;
        const uint8_t luma = again ? 200 : 60;
        Bytes pixels(static_cast<size_t>(width) * options.height * 3 / 2, 128);
        std::fill_n(pixels.begin(), static_cast<size_t>(width) * options.height, luma);
        for (int i = 0; i < 10; ++i) encoder->Frame(pixels, i * 100000, 100000);
        encoder->Finish();
        FrameReader reader(L"", stream.Get(), options);
        VideoFrame frame;
        Require(reader.At(0, frame) && std::abs(frame.nv12[static_cast<size_t>(width) * options.height / 2] - luma) <= 1,
                "a recording made with PyroWave kept open has the wrong picture");
        std::printf("pyrowave_capability_test: %ux%u started in %.1f ms%s\n", width, options.height, ms, again ? ", kept open" : "");
    }
}

int main(int argc, char** argv) {
    const bool detailed = argc == 2 && std::string(argv[1]) == "--benchmark-detailed";
    if (detailed || (argc == 2 && std::string(argv[1]) == "--benchmark")) {
        try {
            recording::Runtime runtime;
            Microsoft::WRL::ComPtr<IStream> stream;
            recording::Check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "create benchmark stream");
            recording::Options options;
            options.width = 1920;
            options.height = 1080;
            options.fps = 240;
            options.bitrate = detailed ? 598000000 : 150000000;
            options.mp4 = false;
            options.pyrowave = true;
            recording::Encoder encoder(options, stream.Get(), 0);
            const size_t yBytes = static_cast<size_t>(options.width) * options.height;
            recording::Bytes pixels(yBytes * 3 / 2, 128);
            std::fill_n(pixels.begin(), yBytes, uint8_t{81});
            std::vector<double> times;
            constexpr unsigned frames = 120;
            for (unsigned i = 0; i < frames; ++i) {
                if (detailed && i) {
                    for (unsigned y = 0; y < options.height; ++y)
                        for (unsigned x = 0; x < options.width; ++x)
                            pixels[static_cast<size_t>(y) * options.width + x] =
                                static_cast<uint8_t>((x / 8) ^ (y / 8) ^ i);
                }
                const auto before = std::chrono::steady_clock::now();
                encoder.Frame(pixels, static_cast<int64_t>(i) * 10000000 / options.fps, 10000000 / options.fps);
                times.push_back(std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - before).count());
            }
            encoder.Finish();
            const double first = times.front();
            double total = 0;
            for (size_t i = 1; i < times.size(); ++i) total += times[i];
            std::sort(times.begin() + 1, times.end());
            std::printf("1080p PyroWave (%u Mbps, %s): first %.3f ms, steady mean %.3f ms, p95 %.3f ms, %.1f frames/s\n",
                        options.bitrate / 1000000, detailed ? "moving pattern" : "flat frame",
                        first, total / (frames - 1), times[114], (frames - 1) * 1000 / total);

            STATSTG stat{};
            recording::Check(stream->Stat(&stat, STATFLAG_NONAME), "size benchmark recording");
            recording::Bytes file(static_cast<size_t>(stat.cbSize.QuadPart));
            LARGE_INTEGER zero{};
            recording::Check(stream->Seek(zero, STREAM_SEEK_SET, nullptr), "rewind benchmark recording");
            ULONG got = 0;
            recording::Check(stream->Read(file.data(), static_cast<ULONG>(file.size()), &got), "read benchmark recording");
            recording::Require(got == file.size(), "incomplete benchmark recording");
            const wchar_t* path = L"build\\pyrowave-encoder-test.mkv";
            {
                std::ofstream output(path, std::ios::binary);
                output.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
                recording::Require(output.good(), "write benchmark recording");
            }
            {
                recording::PyrowaveMkvReader reader(path);
                recording::PyrowaveDecoder decoder(options.width, options.height);
                recording::PyrowaveFrame frame;
                unsigned count = 0;
                while (reader.Next(frame)) {
                    recording::Require(frame.at == static_cast<int64_t>(count) * 10000000 / options.fps / 10 * 10,
                                       "PyroWave frame timestamps changed");
                    if (!count) {
                        const auto decoded = decoder.Decode(frame.packets);
                        std::printf("Full-range luma: input 81, decoded %u\n", unsigned(decoded[yBytes / 2]));
                        recording::Require(std::abs(int(decoded[yBytes / 2]) - 81) <= 2,
                                           "full-range pixels were expanded a second time");
                    }
                    ++count;
                }
                recording::Require(count == frames, "warm-up frames leaked into the recording");
            }
            DeleteFileW(path);
            return 0;
        } catch (const recording::Failure& failure) {
            std::fprintf(stderr, "%s\n", failure.message.c_str());
            return 1;
        }
    }
    bool decodes = false;
    try {
        recording::PyrowaveDecoder decoder(320, 180);
        std::puts("pyrowave_capability_test: decoder API and Vulkan device initialized");
        decodes = true;
    } catch (const recording::Failure& failure) {
        if (failure.message.find("PyroWave") != 0) {
            std::fprintf(stderr, "PyroWave decoder capability failure was unclear: %s\n", failure.message.c_str());
            return 1;
        }
        std::puts("pyrowave_capability_test: unavailable decoder capability fails explicitly: ok");
    }
    if (decodes) {
        try {
            const recording::Runtime runtime;
            PickFrames();
            KeepOpen();
        } catch (const recording::Failure& failure) {
            std::fprintf(stderr, "Picking PyroWave frames failed: %s\n", failure.message.c_str());
            return 1;
        }
    }

    recording::Options options;
    options.width = 320;
    options.height = 180;
    options.fps = 30;
    options.mp4 = false;
    options.pyrowave = true;

    try {
        recording::Encoder encoder(options, nullptr, 0);
    } catch (const recording::Failure& failure) {
        const bool pyrowaveFailure = failure.message.find("PyroWave") == 0;
        const bool probeReachedOutput = failure.message == "create PyroWave Matroska recording";
        if (!pyrowaveFailure && !probeReachedOutput) {
            std::fprintf(stderr, "PyroWave selection unexpectedly fell back: %s\n", failure.message.c_str());
            return 1;
        }
        std::puts(pyrowaveFailure ? "pyrowave_capability_test: unavailable capability fails explicitly without fallback: ok"
                                  : "pyrowave_capability_test: PyroWave API and Vulkan device initialized: ok");
        return 0;
    }

    std::fprintf(stderr, "PyroWave encoder accepted an invalid output stream\n");
    return 1;
}
