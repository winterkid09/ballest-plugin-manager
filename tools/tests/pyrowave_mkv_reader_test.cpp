#undef NDEBUG
#include "../../src/host/recorder/capture_check.hpp"
#include "../../src/host/recorder/mkv.hpp"
#include "../../src/host/log.hpp"
#include "../../src/host/recorder/pyrowave_mkv_reader.hpp"
#include "../../src/host/recorder/reencode.hpp"
#include "../../src/host/recorder/video_encoder.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <wrl/client.h>

namespace {
void Le32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<uint8_t>(value >> shift));
}
}

int main(int argc, char** argv) {
    try {
    if (argc == 2) {
        const std::filesystem::path input(argv[1]);
        recording::PyrowaveMkvReader reader(input.wstring());
        recording::PyrowaveDecoder decoder(reader.width, reader.height);
        recording::PyrowaveFrame frame;
        recording::Require(reader.Next(frame), "PyroWave recording has no video frames");
        const recording::Bytes pixels = decoder.Decode(frame.packets);
        assert(pixels.size() == static_cast<size_t>(reader.width) * reader.height * 3 / 2);
        std::printf("pyrowave_mkv_reader_test: decoded one %ux%u frame at %u FPS (%zu bytes): ok\n", reader.width,
                    reader.height, reader.fps, pixels.size());
        return 0;
    }
    if (argc == 3 || (argc == 4 && (std::string(argv[3]) == "--split" || std::string(argv[3]) == "--split-memory" ||
                                    std::string(argv[3]) == "--split-memory-fail"))) {
        const std::filesystem::path input(argv[1]), output(argv[2]);
        const std::filesystem::path localInput =
            L"build\\PyroWave_input_smoke_" + std::to_wstring(GetCurrentProcessId()) + L".mkv";
        const bool memoryMode = argc == 4 && (std::string(argv[3]) == "--split-memory" ||
                                               std::string(argv[3]) == "--split-memory-fail");
        Microsoft::WRL::ComPtr<recording::BufferedStream> buffered;
        Microsoft::WRL::ComPtr<IStream> memory, metadata;
        if (memoryMode) {
            std::ifstream source(input, std::ios::binary);
            assert(source.is_open());
            buffered.Attach(new recording::BufferedStream(0, 0, 0, true));
            char bytes[65536];
            while (source.read(bytes, sizeof bytes) || source.gcount()) {
                ULONG written = 0;
                assert(SUCCEEDED(buffered->Write(bytes, static_cast<ULONG>(source.gcount()), &written)) &&
                       written == source.gcount());
            }
            assert(source.eof());
            assert(SUCCEEDED(buffered->OpenMemory(&memory)) && SUCCEEDED(memory->Clone(&metadata)));
        } else std::filesystem::copy_file(input, localInput, std::filesystem::copy_options::overwrite_existing);
        std::unique_ptr<recording::PyrowaveMkvReader> readerPtr = memoryMode
            ? std::make_unique<recording::PyrowaveMkvReader>(metadata.Get())
            : std::make_unique<recording::PyrowaveMkvReader>(localInput.wstring());
        const auto& reader = *readerPtr;
        recording::Options options;
        options.width = reader.width;
        options.height = reader.height;
        options.fps = reader.fps;
        options.pyrowave = true;
        const bool split = argc == 4;
        options.bitrate = 3000000;
        options.audioBitrate = 96000;
        options.reencodeCodec = split ? recording::Codec::AV1 : recording::Codec::H264;
        options.reencodeHardware = false;
        options.reencodeWidth = std::min(reader.width, split ? 640u : 1280u);
        options.reencodeHeight = std::min(reader.height, split ? 360u : 720u);
        options.reencodeFps = reader.fps >= 25 && reader.fps % 25 == 0 ? 25 : reader.fps;
        if (split) {
            options.maxBytes = 150000;
            options.minVmaf = 90;
        }
        std::vector<std::wstring> made;
        std::string error;
        bool segmented = true;
        const bool fits = recording::ReencodeToMp4Segmented(localInput.wstring(), options, made, error, &segmented, memory.Get());
        if (argc == 4 && std::string(argv[3]) == "--split-memory-fail") {
            for (size_t i = 0; i < hostlog::LineCount(); ++i) {
                const std::string line = hostlog::Line(i);
                if (!fits && line.find("Re-encode try 1:") != std::string::npos && line.find("failed:") != std::string::npos) {
                    std::printf("pyrowave_mkv_reader_test: failed fit logged: %s\n", line.c_str());
                    return 0;
                }
            }
            std::fprintf(stderr, "expected an unsuccessful fit to be logged\n");
            return 1;
        }
        if (!fits) {
            std::fprintf(stderr, "re-encode failed: %s\n", error.c_str());
            for (size_t i = 0; i < hostlog::LineCount(); ++i)
                std::fprintf(stderr, "%s\n", hostlog::Line(i).c_str());
        }
        assert(fits && (split ? segmented && made.size() > 1 : !segmented && made.size() == 1));
        if (memoryMode) {
            size_t attempts = 0, fitsLogged = 0;
            for (size_t i = 0; i < hostlog::LineCount(); ++i) {
                const std::string line = hostlog::Line(i);
                if (line.find("Re-encode try ") == std::string::npos) continue;
                ++attempts;
                const bool under = line.find(", fits)") != std::string::npos;
                const bool over = line.find(", exceeds cap)") != std::string::npos;
                assert(under || over || line.find("failed:") != std::string::npos);
                if (under) ++fitsLogged;
            }
            assert(attempts >= made.size() && fitsLogged >= made.size());
            for (unsigned attempt = 1; attempt <= 5; ++attempt) {
                const auto work = localInput.parent_path() /
                    (localInput.stem().wstring() + L".fit" + std::to_wstring(attempt) + L".mp4");
                assert(!std::filesystem::exists(work));
            }
        }
        for (size_t i = 0; i < made.size(); ++i) {
            assert(recording::FileBytes(made[i]) > 0 && (!split || recording::FileBytes(made[i]) < options.maxBytes));
            const auto part = split ? std::filesystem::path(output.wstring() + std::to_wstring(i) + L".mp4") : output;
            std::filesystem::copy_file(made[i], part, std::filesystem::copy_options::overwrite_existing);
            DeleteFileW(made[i].c_str());
        }
        if (memoryMode) assert(GetFileAttributesW(localInput.c_str()) == INVALID_FILE_ATTRIBUTES);
        else DeleteFileW(localInput.c_str());
        std::puts("pyrowave_mkv_reader_test: planned PyroWave video/audio to standard MP4: ok");
        return 0;
    }

    Microsoft::WRL::ComPtr<IStream> stream;
    assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)));

    std::vector<uint8_t> codecPrivate{'P', 'W', 'V', '1'};
    Le32(codecPrivate, 320);
    Le32(codecPrivate, 180);
    Le32(codecPrivate, 30);
    Le32(codecPrivate, 41666);
    codecPrivate.push_back(0);

    recording::Mkv writer;
    assert(writer.Open(stream.Get(), 320, 180, 30, "V_PYROWAVE", codecPrivate, recording::VideoColour{8, true}));
    const uint8_t packet[] = {1, 0, 0, 0, 1, 0, 0, 0, 0x5a};
    assert(writer.Packet(1, 1000000, true, packet, sizeof packet));
    assert(writer.Close());

    STATSTG stat{};
    assert(SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME)));
    std::vector<uint8_t> file(static_cast<size_t>(stat.cbSize.QuadPart));
    LARGE_INTEGER start{};
    assert(SUCCEEDED(stream->Seek(start, STREAM_SEEK_SET, nullptr)));
    ULONG read = 0;
    assert(SUCCEEDED(stream->Read(file.data(), static_cast<ULONG>(file.size()), &read)) && read == file.size());
    assert(SUCCEEDED(stream->Seek(start, STREAM_SEEK_SET, nullptr)));
    recording::PyrowaveMkvReader memoryReader(stream.Get());
    recording::PyrowaveFrame memoryFrame;
    assert(memoryReader.width == 320 && memoryReader.height == 180 && memoryReader.fps == 30);
    assert(memoryReader.Next(memoryFrame) && memoryFrame.at == 10000000 && memoryFrame.packets.size() == 1 &&
           memoryFrame.packets[0] == std::vector<uint8_t>{0x5a});
    Microsoft::WRL::ComPtr<IStream> rawStream;
    assert(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &rawStream)));
    recording::Mkv rawWriter;
    assert(rawWriter.Open(rawStream.Get(), 320, 180, 30, "V_UNCOMPRESSED", {}, recording::VideoColour{8, false}, "NV12"));
    std::vector<uint8_t> rawPixels(320 * 180 * 3 / 2, 0x75);
    assert(rawWriter.Packet(1, 1000000, true, rawPixels.data(), rawPixels.size()) && rawWriter.Close());
    assert(SUCCEEDED(rawStream->Seek(start, STREAM_SEEK_SET, nullptr)));
    recording::PyrowaveMkvReader rawReader(rawStream.Get(), true);
    recording::PyrowaveFrame rawFrame;
    assert(rawReader.width == 320 && rawReader.height == 180 && rawReader.fps == 30);
    assert(rawReader.Next(rawFrame) && rawFrame.at == 10000000 && rawFrame.packets.size() == 1 &&
           rawFrame.packets[0] == rawPixels);
    const wchar_t* path = L"build\\pyrowave-reader-test.mkv";
    {
        std::ofstream output(std::filesystem::path(path), std::ios::binary);
        assert(output.is_open());
        output.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
        assert(output.good());
    }

    recording::PyrowaveMkvReader reader(path);
    assert(reader.width == 320 && reader.height == 180 && reader.fps == 30);
    assert(reader.duration == 10000000 + 10000000 / 30);
    recording::PyrowaveFrame frame;
    assert(reader.Next(frame));
    assert(frame.at == 10000000 && frame.packets.size() == 1 && frame.packets[0] == std::vector<uint8_t>{0x5a});
    assert(!reader.Next(frame));
    DeleteFileW(path);
    std::puts("pyrowave_mkv_reader_test: metadata, timestamps and packet framing: ok");
    } catch (const recording::Failure& failure) {
        if (argc == 4 && std::string(argv[3]) == "--split-memory-fail") {
            for (size_t i = 0; i < hostlog::LineCount(); ++i) {
                const std::string line = hostlog::Line(i);
                if (line.find("Re-encode try 1:") != std::string::npos && line.find("failed:") != std::string::npos) {
                    std::printf("pyrowave_mkv_reader_test: failed fit logged: %s\n", line.c_str());
                    return 0;
                }
            }
        }
        std::fprintf(stderr, "pyrowave_mkv_reader_test: %s\n", failure.message.c_str());
        return 1;
    }
}
