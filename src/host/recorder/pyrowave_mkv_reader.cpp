#include "pyrowave_mkv_reader.hpp"

#include "capture_check.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <wrl/client.h>

namespace recording {
namespace {
constexpr uint32_t kSegment = 0x18538067, kInfo = 0x1549a966, kTracks = 0x1654ae6b;
constexpr uint32_t kCluster = 0x1f43b675, kTimecode = 0xe7, kSimpleBlock = 0xa3;
constexpr uint32_t kTrackEntry = 0xae, kTrackNumber = 0xd7, kCodecId = 0x86, kCodecPrivate = 0x63a2;
constexpr uint32_t kVideo = 0xe0, kPixelWidth = 0xb0, kPixelHeight = 0xba, kFourCC = 0x2eb524, kDefaultDuration = 0x23e383;
constexpr uint64_t kMaxElementBytes = 256ull * 1024 * 1024;

class ComStreamBuffer : public std::streambuf {
    Microsoft::WRL::ComPtr<IStream> stream_;
    char buffer_[65536];
protected:
    int_type underflow() override {
        ULONG read = 0;
        if (FAILED(stream_->Read(buffer_, sizeof buffer_, &read)) || !read) return traits_type::eof();
        setg(buffer_, buffer_, buffer_ + read);
        return traits_type::to_int_type(*gptr());
    }
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction, std::ios_base::openmode) override {
        if (direction == std::ios_base::cur && gptr()) offset -= egptr() - gptr();
        LARGE_INTEGER move{};
        move.QuadPart = offset;
        ULARGE_INTEGER position{};
        const DWORD origin = direction == std::ios_base::beg ? STREAM_SEEK_SET
                           : direction == std::ios_base::cur ? STREAM_SEEK_CUR : STREAM_SEEK_END;
        if (FAILED(stream_->Seek(move, origin, &position))) return pos_type(off_type(-1));
        setg(nullptr, nullptr, nullptr);
        return pos_type(static_cast<off_type>(position.QuadPart));
    }
    pos_type seekpos(pos_type position, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(position), std::ios_base::beg, mode);
    }
public:
    explicit ComStreamBuffer(IStream* stream) : stream_(stream) {}
};
class ComInput final : public std::istream {
    ComStreamBuffer buffer_;
public:
    explicit ComInput(IStream* stream) : std::istream(nullptr), buffer_(stream) { rdbuf(&buffer_); }
};
}

bool PyrowaveMkvReader::ReadElement(Element& element) {
    const int first = file_.get();
    if (first == std::char_traits<char>::eof()) return false;
    const auto vintLength = [](uint8_t firstByte) {
        uint8_t mask = 0x80;
        unsigned length = 1;
        while (length <= 8 && !(firstByte & mask)) {
            mask >>= 1;
            ++length;
        }
        return length <= 8 ? length : 0;
    };
    const unsigned idLength = vintLength(static_cast<uint8_t>(first));
    if (!idLength || idLength > 4) return false;
    uint32_t id = static_cast<uint8_t>(first);
    for (unsigned i = 1; i < idLength; ++i) {
        const int byte = file_.get();
        if (byte == std::char_traits<char>::eof()) return false;
        id = (id << 8) | static_cast<uint8_t>(byte);
    }

    const int sizeFirst = file_.get();
    if (sizeFirst == std::char_traits<char>::eof()) return false;
    const unsigned sizeLength = vintLength(static_cast<uint8_t>(sizeFirst));
    if (!sizeLength) return false;
    uint64_t size = static_cast<uint8_t>(sizeFirst) & (0xffu >> sizeLength);
    bool unknownSize = size == ((uint64_t{1} << (7 * sizeLength)) - 1);
    for (unsigned i = 1; i < sizeLength; ++i) {
        const int byte = file_.get();
        if (byte == std::char_traits<char>::eof()) return false;
        size = (size << 8) | static_cast<uint8_t>(byte);
    }
    if (!unknownSize && ((id != kSegment && id != kCluster && size > kMaxElementBytes) || size > fileSize_))
        return false;
    const std::streamoff payload = file_.tellg();
    if (payload < 0) return false;
    const uint64_t start = static_cast<uint64_t>(payload);
    if (!unknownSize && (size > fileSize_ - std::min(start, fileSize_))) return false;
    element = {id, size, unknownSize ? fileSize_ : start + size, unknownSize};
    return true;
}

bool PyrowaveMkvReader::ReadUint(uint64_t size, uint64_t& value) {
    if (size == 0 || size > 8) return false;
    value = 0;
    for (uint64_t i = 0; i < size; ++i) {
        const int byte = file_.get();
        if (byte == std::char_traits<char>::eof()) return false;
        value = (value << 8) | static_cast<uint8_t>(byte);
    }
    return true;
}

bool PyrowaveMkvReader::ReadBytes(uint64_t size, Bytes& bytes) {
    if (size > kMaxElementBytes || size > std::numeric_limits<size_t>::max()) return false;
    bytes.resize(static_cast<size_t>(size));
    return size == 0 || static_cast<bool>(file_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)));
}

bool PyrowaveMkvReader::Skip(uint64_t size) {
    if (size > fileSize_) return false;
    const std::streamoff current = file_.tellg();
    if (current < 0 || static_cast<uint64_t>(current) > fileSize_ || size > fileSize_ - static_cast<uint64_t>(current))
        return false;
    file_.seekg(static_cast<std::streamoff>(size), std::ios::cur);
    return static_cast<bool>(file_);
}

bool PyrowaveMkvReader::ParseInfo(uint64_t end, double& durationValue) {
    while (static_cast<uint64_t>(file_.tellg()) < end) {
        Element item;
        if (!ReadElement(item) || item.unknownSize || item.end > end) return false;
        if (item.id == 0x4489 && item.size == 8) {
            uint64_t bits = 0;
            if (!ReadUint(8, bits)) return false;
            durationValue = std::bit_cast<double>(bits);
        } else if (!Skip(item.size)) return false;
    }
    return true;
}

bool PyrowaveMkvReader::ParseVideo(uint64_t end) {
    while (static_cast<uint64_t>(file_.tellg()) < end) {
        Element item;
        if (!ReadElement(item) || item.unknownSize || item.end > end) return false;
        uint64_t value = 0;
        if (item.id == kPixelWidth) {
            if (!ReadUint(item.size, value) || value > 7680) return false;
            width = static_cast<unsigned>(value);
        } else if (item.id == kPixelHeight) {
            if (!ReadUint(item.size, value) || value > 4320) return false;
            height = static_cast<unsigned>(value);
        } else if (item.id == kFourCC) {
            Bytes bytes;
            if (!ReadBytes(item.size, bytes)) return false;
            fourcc_.assign(bytes.begin(), bytes.end());
        } else if (!Skip(item.size)) return false;
    }
    return true;
}

bool PyrowaveMkvReader::ParseTrack(uint64_t end) {
    uint64_t trackNumber = 0, defaultDuration = 0;
    std::string codec;
    Bytes privateData;
    unsigned trackWidth = 0, trackHeight = 0;
    while (static_cast<uint64_t>(file_.tellg()) < end) {
        Element item;
        if (!ReadElement(item) || item.unknownSize || item.end > end) return false;
        if (item.id == kTrackNumber) {
            if (!ReadUint(item.size, trackNumber)) return false;
        } else if (item.id == kDefaultDuration) {
            if (!ReadUint(item.size, defaultDuration)) return false;
        } else if (item.id == kCodecId) {
            Bytes value;
            if (!ReadBytes(item.size, value)) return false;
            codec.assign(value.begin(), value.end());
        } else if (item.id == kCodecPrivate) {
            if (!ReadBytes(item.size, privateData)) return false;
        } else if (item.id == kVideo) {
            if (!ParseVideo(item.end)) return false;
            trackWidth = width;
            trackHeight = height;
            width = height = 0;
        } else if (!Skip(item.size)) return false;
    }
    if (raw_) {
        if (codec != "V_UNCOMPRESSED") return true;
        Require(trackNumber > 0 && trackNumber <= 127 && fourcc_ == "NV12" && trackWidth >= 2 && !(trackWidth & 1) &&
                    trackHeight >= 2 && !(trackHeight & 1) && defaultDuration > 0,
                "raw Matroska track format is unsupported");
        const uint64_t rate = (1000000000ull + defaultDuration / 2) / defaultDuration;
        Require(rate >= 1 && rate <= 240, "raw Matroska frame rate is unsupported");
        videoTrack_ = static_cast<uint32_t>(trackNumber);
        width = trackWidth;
        height = trackHeight;
        fps = static_cast<unsigned>(rate);
        return true;
    }
    if (codec != "V_PYROWAVE") return true;
    Require(trackNumber > 0 && trackNumber <= 127 && privateData.size() == 21 &&
                std::memcmp(privateData.data(), "PWV1", 4) == 0,
            "PyroWave Matroska track has invalid codec metadata");
    const auto le32 = [&](size_t offset) {
        return uint32_t{privateData[offset]} | (uint32_t{privateData[offset + 1]} << 8) |
               (uint32_t{privateData[offset + 2]} << 16) | (uint32_t{privateData[offset + 3]} << 24);
    };
    const unsigned privateWidth = le32(4), privateHeight = le32(8), privateFps = le32(12);
    Require(privateData[20] == 0 && privateWidth == trackWidth && privateHeight == trackHeight &&
                privateWidth >= 2 && privateWidth <= 7680 && !(privateWidth & 1) &&
                privateHeight >= 2 && privateHeight <= 4320 && !(privateHeight & 1) &&
                privateFps >= 1 && privateFps <= 600,
            "PyroWave Matroska track format is unsupported");
    videoTrack_ = static_cast<uint32_t>(trackNumber);
    width = privateWidth;
    height = privateHeight;
    fps = privateFps;
    return true;
}

bool PyrowaveMkvReader::ParseTracks(uint64_t end) {
    while (static_cast<uint64_t>(file_.tellg()) < end) {
        Element item;
        if (!ReadElement(item) || item.unknownSize || item.end > end) return false;
        if (item.id == kTrackEntry) {
            if (!ParseTrack(item.end)) return false;
        } else if (!Skip(item.size)) return false;
    }
    return true;
}

PyrowaveMkvReader::PyrowaveMkvReader(const std::wstring& path, bool raw)
    : input_(std::make_unique<std::ifstream>(std::filesystem::path(path), std::ios::binary)), file_(*input_), raw_(raw) {
    Open();
}

PyrowaveMkvReader::PyrowaveMkvReader(IStream* stream, bool raw)
    : input_(std::make_unique<ComInput>(stream)), file_(*input_), raw_(raw) {
    Require(stream != nullptr, "could not open PyroWave recording in memory");
    Open();
}

void PyrowaveMkvReader::Open() {
    Require(static_cast<bool>(file_), "could not open PyroWave recording for re-encoding");
    file_.seekg(0, std::ios::end);
    const std::streamoff length = file_.tellg();
    Require(length > 0, "could not measure PyroWave recording");
    fileSize_ = static_cast<uint64_t>(length);
    file_.seekg(0, std::ios::beg);
    Element segment;
    bool foundSegment = false;
    while (ReadElement(segment)) {
        if (segment.id == kSegment) {
            foundSegment = true;
            break;
        }
        if (!Skip(segment.size)) break;
    }
    Require(foundSegment, "recording is not a supported Matroska file");
    double durationUs = 0;
    bool haveInfo = false, haveTracks = false;
    while (ReadElement(segment)) {
        if (segment.id == kCluster) {
            const std::streamoff start = file_.tellg();
            Require(start >= 0, "could not read PyroWave Matroska cluster");
            clusterEnd_ = segment.unknownSize ? fileSize_ : segment.end;
            file_.seekg(start);
            inCluster_ = true;
            break;
        }
        if (segment.id == kInfo) {
            Require(ParseInfo(segment.end, durationUs), "PyroWave Matroska metadata is malformed");
            haveInfo = true;
        } else if (segment.id == kTracks) {
            Require(ParseTracks(segment.end), "PyroWave Matroska tracks are malformed");
            haveTracks = true;
        } else if (segment.unknownSize || !Skip(segment.size)) {
            throw Failure{"PyroWave Matroska segment is malformed"};
        }
    }
    Require(haveInfo && haveTracks && videoTrack_ != 0 && fps > 0 && std::isfinite(durationUs) &&
                durationUs > 0 && durationUs <= static_cast<double>(INT64_MAX) / 10,
            "recording has no supported PyroWave video stream or duration");
    duration = static_cast<int64_t>(std::llround(durationUs * 10)) + 10000000 / fps;
}

bool PyrowaveMkvReader::ParseClusterElement(const Element& element, PyrowaveFrame& frame) {
    if (element.id == kTimecode) {
        haveClusterTime_ = ReadUint(element.size, clusterTime_);
        return haveClusterTime_;
    }
    if (element.id != kSimpleBlock) return Skip(element.size);

    Bytes block;
    if (!ReadBytes(element.size, block) || block.size() < 4) return false;
    size_t at = 0;
    uint8_t first = block[at++];
    uint8_t mask = 0x80;
    unsigned trackLength = 1;
    while (trackLength <= 8 && !(first & mask)) {
        mask >>= 1;
        ++trackLength;
    }
    if (trackLength > 8 || block.size() < trackLength + 3) return false;
    uint64_t track = first & (0xffu >> trackLength);
    for (unsigned i = 1; i < trackLength; ++i) track = (track << 8) | block[at++];
    const int16_t relative = static_cast<int16_t>((uint16_t{block[at]} << 8) | block[at + 1]);
    at += 2;
    const uint8_t flags = block[at++];
    if (flags & 0x06) return false;  // Matroska lacing is not used by this writer.
    if (track != videoTrack_) return true;
    if (!haveClusterTime_) return false;
    const int64_t timestamp = static_cast<int64_t>(clusterTime_) + relative;
    if (timestamp < 0 || timestamp > INT64_MAX / 10 || block.size() - at < 4) return false;
    if (raw_) {
        if (block.size() - at != static_cast<size_t>(width) * height * 3 / 2) return false;
        frame.at = timestamp * 10;
        frame.packets.clear();
        frame.packets.emplace_back(block.begin() + static_cast<std::ptrdiff_t>(at), block.end());
        return true;
    }

    const auto le32 = [&](size_t offset) {
        return uint32_t{block[offset]} | (uint32_t{block[offset + 1]} << 8) |
               (uint32_t{block[offset + 2]} << 16) | (uint32_t{block[offset + 3]} << 24);
    };
    const uint32_t count = le32(at);
    at += 4;
    if (!count || count > 4096) return false;
    std::vector<Bytes> packets;
    packets.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (block.size() - at < 4) return false;
        const uint32_t size = le32(at);
        at += 4;
        if (!size || size > block.size() - at) return false;
        packets.emplace_back(block.begin() + static_cast<std::ptrdiff_t>(at),
                             block.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
    }
    if (at != block.size()) return false;
    frame.at = timestamp * 10;
    frame.packets = std::move(packets);
    return true;
}

// Passes over `block` when it is video from before `from_`; else the file is back at its start.
bool PyrowaveMkvReader::SkipEarly(const Element& block, bool& skipped) {
    skipped = false;
    Bytes head;
    if (!from_ || !haveClusterTime_ || block.size < 4) return true;
    if (!ReadBytes(4, head)) return false;
    // A track number under 127 is one byte, with its top bit set; any other block is left to ParseClusterElement.
    const int64_t at = (static_cast<int64_t>(clusterTime_) + static_cast<int16_t>((uint16_t{head[1]} << 8) | head[2])) * 10;
    skipped = (head[0] & 0x80) && (head[0] & 0x7fu) == videoTrack_ && at < from_;
    if (skipped) return Skip(block.size - 4);
    file_.seekg(-4, std::ios::cur);
    return file_.good();
}

bool PyrowaveMkvReader::Next(PyrowaveFrame& frame) {
    if (ended_) return false;
    for (;;) {
        if (inCluster_) {
            const std::streamoff current = file_.tellg();
            if (current < 0 || static_cast<uint64_t>(current) >= clusterEnd_) {
                inCluster_ = false;
                haveClusterTime_ = false;
                continue;
            }
            Element item;
            if (!ReadElement(item) || item.unknownSize || item.end > clusterEnd_) {
                ended_ = true;
                throw Failure{"PyroWave Matroska cluster is malformed"};
            }
            if (item.id == kSimpleBlock) {
                PyrowaveFrame next;
                bool skipped = false;
                if (!SkipEarly(item, skipped) || (!skipped && !ParseClusterElement(item, next))) {
                    ended_ = true;
                    throw Failure{"PyroWave Matroska video packet is malformed"};
                }
                if (!next.packets.empty()) {
                    frame = std::move(next);
                    return true;
                }
            } else if (!ParseClusterElement(item, frame)) {
                ended_ = true;
                throw Failure{"PyroWave Matroska cluster is malformed"};
            }
            continue;
        }
        Element top;
        if (!ReadElement(top)) {
            ended_ = true;
            return false;
        }
        if (top.id == kCluster) {
            const std::streamoff start = file_.tellg();
            if (start < 0) throw Failure{"could not read PyroWave Matroska cluster"};
            clusterEnd_ = top.unknownSize ? fileSize_ : top.end;
            inCluster_ = true;
        } else if (top.unknownSize || !Skip(top.size)) {
            ended_ = true;
            throw Failure{"PyroWave Matroska segment is malformed"};
        }
    }
}

}
