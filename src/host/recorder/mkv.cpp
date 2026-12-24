#include "mkv.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace recording {
namespace {
using Bytes = std::vector<uint8_t>;

void Number(Bytes& out, uint64_t n, unsigned length) {
    for (unsigned i = length; i > 0; --i) out.push_back(static_cast<uint8_t>(n >> ((i - 1) * 8)));
}
unsigned SizeLength(uint64_t n) {
    unsigned length = 1;
    while (length < 8 && n >= ((uint64_t{1} << (length * 7)) - 1)) ++length;
    return length;
}
void Size(Bytes& out, uint64_t n) {
    const unsigned length = SizeLength(n);
    Number(out, n | (uint64_t{1} << (length * 7)), length);
}
Bytes Element(uint32_t id, const Bytes& value) {
    Bytes out;
    unsigned length = id > 0xffffff ? 4 : id > 0xffff ? 3 : id > 0xff ? 2 : 1;
    Number(out, id, length);
    Size(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
    return out;
}
void Add(Bytes& out, uint32_t id, const Bytes& value) {
    Bytes e = Element(id, value);
    out.insert(out.end(), e.begin(), e.end());
}
void UInt(Bytes& out, uint32_t id, uint64_t value) {
    Bytes v;
    unsigned length = 1;
    while (length < 8 && value >> (length * 8)) ++length;
    Number(v, value, length);
    Add(out, id, v);
}
void Text(Bytes& out, uint32_t id, const std::string& value) {
    Add(out, id, Bytes(value.begin(), value.end()));
}
Bytes Double(double value) {
    Bytes out;
    Number(out, std::bit_cast<uint64_t>(value), 8);
    return out;
}
}

bool Mkv::Write(const Bytes& bytes) {
    if (!stream_ || bytes.size() > MAXDWORD) return false;
    ULONG written = 0;
    if (FAILED(stream_->Write(bytes.data(), static_cast<ULONG>(bytes.size()), &written)) ||
        written != bytes.size()) return false;
    position_ += written;
    return true;
}
bool Mkv::Seek(int64_t position) {
    LARGE_INTEGER offset{};
    offset.QuadPart = position;
    if (FAILED(stream_->Seek(offset, STREAM_SEEK_SET, nullptr))) return false;
    position_ = position;
    return true;
}
bool Mkv::Open(IStream* stream, unsigned width, unsigned height, unsigned fps, const std::string& codecId,
               const Bytes& codecPrivate, VideoColour colour, const std::string& fourCC, AudioCodec audioCodec) {
    const bool uncompressed = codecId == "V_UNCOMPRESSED";
    if (stream_ || !stream || !width || !height || codecId.empty() ||
        (uncompressed ? (fourCC != "NV12" || !codecPrivate.empty()) : (codecPrivate.empty() || !fourCC.empty())))
        return false;
    stream_ = stream;
    Bytes header;
    UInt(header, 0x4286, 1);
    UInt(header, 0x42f7, 1);
    UInt(header, 0x42f2, 4);
    UInt(header, 0x42f3, 8);
    Text(header, 0x4282, "matroska");
    UInt(header, 0x4287, 4);
    UInt(header, 0x4285, 2);
    if (!Write(Element(0x1a45dfa3, header)) ||
        !Write({0x18, 0x53, 0x80, 0x67, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff})) return false;
    segment_ = position_;
    Bytes info;
    UInt(info, 0x2ad7b1, 1000);
    Text(info, 0x4d80, "Ballest");
    Text(info, 0x5741, "Ballest PB Recorder");
    Add(info, 0x4489, Double(0));
    Bytes infoElement = Element(0x1549a966, info);
    duration_ = position_ + static_cast<int64_t>(infoElement.size()) - 8;
    if (!Write(infoElement)) return false;
    Bytes video, track, tracks;
    UInt(video, 0xb0, width);
    UInt(video, 0xba, height);
    if (colour.bitsPerChannel) {
        Bytes values;
        UInt(values, 0x55b1, 1);                                   // matrix: BT.709
        UInt(values, 0x55b2, colour.bitsPerChannel);
        UInt(values, 0x55b9, colour.fullRange ? 2 : 1);            // range: full or broadcast
        UInt(values, 0x55ba, 1);                                   // transfer: BT.709
        UInt(values, 0x55bb, 1);                                   // primaries: BT.709
        Add(video, 0x55b0, values);
    }
    if (uncompressed) Add(video, 0x2eb524, Bytes(fourCC.begin(), fourCC.end()));
    UInt(track, 0xd7, 1);
    UInt(track, 0x73c5, 1);
    UInt(track, 0x83, 1);
    UInt(track, 0x9c, 0);
    if (fps) UInt(track, 0x23e383, 1000000000ULL / fps);
    Text(track, 0x86, codecId);
    if (!codecPrivate.empty()) Add(track, 0x63a2, codecPrivate);
    Add(track, 0xe0, video);
    Add(tracks, 0xae, track);
    track.clear();
    Bytes audio;
    Add(audio, 0xb5, Double(48000));
    UInt(audio, 0x9f, 2);
    UInt(audio, 0x6264, 16);
    UInt(track, 0xd7, 2);
    UInt(track, 0x73c5, 2);
    UInt(track, 0x83, 2);
    UInt(track, 0x9c, 0);
    if (audioCodec == AudioCodec::Mp3) Text(track, 0x86, "A_MPEG/L3");
    else if (audioCodec == AudioCodec::Opus) {
        Text(track, 0x86, "A_OPUS");
        Add(track, 0x63a2, OpusHead());
        UInt(track, 0x56bb, 80000000);  // SeekPreRoll: the 80 ms Opus needs to settle after a seek
    } else {
        // AAC-LC, 48 kHz, stereo: the AudioSpecificConfig the encoder's raw frames need
        Text(track, 0x86, "A_AAC");
        Add(track, 0x63a2, {0x11, 0x90});
    }
    Add(track, 0xe1, audio);
    Add(tracks, 0xae, track);
    return Write(Element(0x1654ae6b, tracks));
}
bool Mkv::Packet(unsigned track, int64_t microseconds, bool keyframe, const uint8_t* data, size_t size) {
    if (!stream_ || microseconds < 0 || (track != 1 && track != 2) || !data || !size || size > MAXDWORD - 64) return false;
    const uint64_t time = static_cast<uint64_t>(microseconds);
    const int64_t position = position_ - segment_;
    if (position < 0) return false;
    Bytes timecode;
    UInt(timecode, 0xe7, time);
    const size_t blockSize = size + 4;
    const size_t clusterSize = timecode.size() + 1 + SizeLength(blockSize) + blockSize;
    packet_.clear();
    packet_.reserve(clusterSize + 12);
    Number(packet_, 0x1f43b675, 4);
    Size(packet_, clusterSize);
    packet_.insert(packet_.end(), timecode.begin(), timecode.end());
    packet_.push_back(0xa3);
    Size(packet_, blockSize);
    packet_.insert(packet_.end(), {static_cast<uint8_t>(0x80 | track), 0, 0, static_cast<uint8_t>(keyframe ? 0x80 : 0)});
    packet_.insert(packet_.end(), data, data + size);
    if (!Write(packet_)) return false;
    if (track == 1 && keyframe) cues_.push_back({time, static_cast<uint64_t>(position)});
    end_ = std::max(end_, time);
    return true;
}
bool Mkv::Close() {
    if (!stream_) return false;
    Bytes cues;
    for (const Cue& cue : cues_) {
        Bytes point, position;
        UInt(point, 0xb3, cue.time);
        UInt(position, 0xf7, 1);
        UInt(position, 0xf1, cue.position);
        Add(point, 0xb7, position);
        Add(cues, 0xbb, point);
    }
    bool ok = Write(Element(0x1c53bb6b, cues));
    const int64_t end = position_;
    ok = ok && Seek(duration_) && Write(Double(static_cast<double>(end_))) && Seek(segment_ - 8);
    Bytes size;
    if (end < segment_ || static_cast<uint64_t>(end - segment_) >= (uint64_t{1} << 56) - 1) ok = false;
    else {
        Number(size, static_cast<uint64_t>(end - segment_) | (uint64_t{1} << 56), 8);
        ok = ok && Write(size);
    }
    stream_ = nullptr;
    return ok;
}

bool AvcPacket(const uint8_t* data, size_t size, Bytes& packet, Bytes& config, bool& keyframe) {
    packet.clear();
    keyframe = false;
    Bytes sps, pps;
    auto prefix = [&](size_t at) -> size_t {
        if (at + 3 <= size && data[at] == 0 && data[at + 1] == 0) {
            if (data[at + 2] == 1) return 3;
            if (at + 4 <= size && data[at + 2] == 0 && data[at + 3] == 1) return 4;
        }
        return 0;
    };
    if (!data || !size || !prefix(0)) return false;
    size_t at = 0;
    while (at < size) {
        const size_t start = at + prefix(at);
        size_t end = start;
        while (end < size && !prefix(end)) ++end;
        size_t last = end;
        while (last > start && data[last - 1] == 0) --last;
        const size_t length = last - start;
        if (!length || length > std::numeric_limits<uint32_t>::max()) return false;
        const unsigned type = data[start] & 31;
        keyframe = keyframe || type == 5;
        if (type == 7) sps.assign(data + start, data + last);
        if (type == 8) pps.assign(data + start, data + last);
        Number(packet, length, 4);
        packet.insert(packet.end(), data + start, data + last);
        at = end;
    }
    if (!sps.empty() && !pps.empty()) {
        if (sps.size() < 4 || sps.size() > 65535 || pps.size() > 65535) return false;
        config = {1, sps[1], sps[2], sps[3], 0xff, 0xe1};
        Number(config, sps.size(), 2);
        config.insert(config.end(), sps.begin(), sps.end());
        config.push_back(1);
        Number(config, pps.size(), 2);
        config.insert(config.end(), pps.begin(), pps.end());
    }
    return !packet.empty();
}

namespace {
// Calls nal(start, end) for each NAL unit of an Annex B byte stream (trailing zero bytes trimmed); false if malformed.
template <class F> bool EachNal(const uint8_t* data, size_t size, F nal) {
    auto prefix = [&](size_t at) -> size_t {
        if (at + 3 <= size && data[at] == 0 && data[at + 1] == 0) {
            if (data[at + 2] == 1) return 3;
            if (at + 4 <= size && data[at + 2] == 0 && data[at + 3] == 1) return 4;
        }
        return 0;
    };
    if (!data || !size || !prefix(0)) return false;
    size_t at = 0;
    while (at < size) {
        const size_t start = at + prefix(at);
        size_t end = start;
        while (end < size && !prefix(end)) ++end;
        size_t last = end;
        while (last > start && data[last - 1] == 0) --last;
        if (last == start || last - start > std::numeric_limits<uint32_t>::max()) return false;
        nal(start, last);
        at = end;
    }
    return true;
}
// A NAL unit's payload without its emulation prevention bytes (00 00 03 -> 00 00).
Bytes Rbsp(const uint8_t* data, size_t size) {
    Bytes out;
    size_t zeros = 0;
    for (size_t i = 0; i < size; ++i) {
        if (zeros >= 2 && data[i] == 3) { zeros = 0; continue; }
        zeros = data[i] == 0 ? zeros + 1 : 0;
        out.push_back(data[i]);
    }
    return out;
}
void Leb128(Bytes& out, uint64_t value) {
    do {
        uint8_t byte = value & 0x7f;
        value >>= 7;
        if (value) byte |= 0x80;
        out.push_back(byte);
    } while (value);
}
struct Bits {
    const uint8_t* data;
    size_t size, at = 0;
    bool ok = true;
    uint64_t Read(unsigned count) {
        uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (at >= size * 8) { ok = false; return 0; }
            value = (value << 1) | ((data[at / 8] >> (7 - at % 8)) & 1);
            ++at;
        }
        return value;
    }
    uint64_t Uvlc() {
        unsigned zeros = 0;
        while (ok && !Read(1)) if (++zeros >= 32) { ok = false; return 0; }
        return zeros ? Read(zeros) + (uint64_t{1} << zeros) - 1 : 0;
    }
};
}

bool HevcPacket(const uint8_t* data, size_t size, Bytes& packet, Bytes& config, bool& keyframe) {
    packet.clear();
    keyframe = false;
    Bytes vps, sps, pps;
    const bool parsed = EachNal(data, size, [&](size_t start, size_t last) {
        const unsigned type = (data[start] >> 1) & 63;
        if (type == 35) return;                                   // access unit delimiter
        keyframe = keyframe || (type >= 16 && type <= 21);        // IRAP pictures
        if (type == 32) vps.assign(data + start, data + last);
        if (type == 33) sps.assign(data + start, data + last);
        if (type == 34) pps.assign(data + start, data + last);
        Number(packet, last - start, 4);
        packet.insert(packet.end(), data + start, data + last);
    });
    if (!parsed) return false;
    if (!vps.empty() && !sps.empty() && !pps.empty()) {
        // The SPS after its 2-byte NAL header: 4 bits VPS id, 3 bits sub-layers - 1, 1 bit temporal id nesting, then
        // the 12 bytes of general profile, tier and level the record repeats.
        const Bytes rbsp = Rbsp(sps.data() + 2, sps.size() - 2);
        if (sps.size() < 3 || rbsp.size() < 13 || vps.size() > 65535 || sps.size() > 65535 || pps.size() > 65535) return false;
        const unsigned subLayers = ((rbsp[0] >> 1) & 7) + 1, nested = rbsp[0] & 1;
        // Chroma format and bit depths from the SPS, after the general profile_tier_level and any sub-layer ones.
        Bits bits{rbsp.data(), rbsp.size()};
        bits.at = 8 + 96;
        bool profiles[8]{}, levels[8]{};
        for (unsigned i = 0; i + 1 < subLayers; ++i) {
            profiles[i] = bits.Read(1);
            levels[i] = bits.Read(1);
        }
        if (subLayers > 1) bits.Read(2 * (9 - subLayers));
        for (unsigned i = 0; i + 1 < subLayers; ++i) {
            if (profiles[i]) bits.Read(88);
            if (levels[i]) bits.Read(8);
        }
        bits.Uvlc();                                               // sps id
        const unsigned chroma = static_cast<unsigned>(bits.Uvlc());
        if (chroma == 3) bits.Read(1);
        bits.Uvlc();                                               // width
        bits.Uvlc();                                               // height
        if (bits.Read(1)) for (int i = 0; i < 4; ++i) bits.Uvlc();  // conformance window
        const unsigned lumaDepth = static_cast<unsigned>(bits.Uvlc()), chromaDepth = static_cast<unsigned>(bits.Uvlc());
        if (!bits.ok || chroma > 3 || lumaDepth > 7 || chromaDepth > 7) return false;
        config = {1};
        config.insert(config.end(), rbsp.begin() + 1, rbsp.begin() + 13);
        // No segmentation or parallelism hints; chroma format and bit depths; frame rate not given; 4-byte NAL lengths.
        config.insert(config.end(), {0xf0, 0x00, 0xfc, static_cast<uint8_t>(0xfc | chroma), static_cast<uint8_t>(0xf8 | lumaDepth),
                                     static_cast<uint8_t>(0xf8 | chromaDepth), 0x00, 0x00});
        config.push_back(static_cast<uint8_t>((subLayers << 3) | (nested << 2) | 3));
        config.push_back(3);
        for (const Bytes* nal : {&vps, &sps, &pps}) {
            config.push_back(static_cast<uint8_t>(0x80 | ((nal->front() >> 1) & 63)));
            Number(config, 1, 2);
            Number(config, nal->size(), 2);
            config.insert(config.end(), nal->begin(), nal->end());
        }
    }
    return !packet.empty();
}

namespace {
// The level byte sits 11 bytes into profile_tier_level, which starts 4 payload bytes into a VPS and 1 into an SPS (after
// the 2-byte NAL header). Payload positions are counted past emulation prevention bytes; a level byte below 4 could
// itself follow one, so only a valid-looking low level (4 and up) is rewritten.
void RaiseNalLevel(uint8_t* nal, size_t size, uint8_t level) {
    if (size < 3) return;
    const unsigned type = (nal[0] >> 1) & 63;
    if (type != 32 && type != 33) return;
    const size_t wanted = (type == 32 ? 4 : 1) + 11;
    size_t index = 0, zeros = 0;
    for (size_t i = 2; i < size; ++i) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        if (index == wanted) {
            if (nal[i] >= 4 && nal[i] < level) nal[i] = level;
            return;
        }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        ++index;
    }
}
}

void RaiseHevcLevel(uint8_t* data, size_t size, uint8_t level, bool record) {
    if (!data) return;
    if (!record) {
        EachNal(data, size, [&](size_t start, size_t last) { RaiseNalLevel(data + start, last - start, level); });
        return;
    }
    // hvcC: the record's level at byte 12, then from byte 22 the arrays of VPS, SPS, PPS... with 2-byte lengths.
    if (size < 23) return;
    if (data[12] < level) data[12] = level;
    size_t at = 23;
    for (unsigned array = 0; array < data[22]; ++array) {
        if (at + 3 > size) return;
        const unsigned count = (data[at + 1] << 8) | data[at + 2];
        at += 3;
        for (unsigned i = 0; i < count; ++i) {
            if (at + 2 > size) return;
            const size_t length = (data[at] << 8) | data[at + 1];
            at += 2;
            if (at + length > size) return;
            RaiseNalLevel(data + at, length, level);
            at += length;
        }
    }
}

// An AV1 sequence header payload: the first operating point's profile, level and tier (levelBit is where its
// seq_level_idx starts), the coded frame size, and from color_config the bit depth and where color_range is (0: absent).
struct Av1Sequence {
    unsigned profile = 0, level = 0, tier = 0, width = 0, height = 0, bitDepth = 8;
    size_t levelBit = 0, rangeBit = 0;
    bool tiered = false, monochrome = false, fullRange = false;
};
bool ReadAv1Sequence(const uint8_t* payload, size_t size, Av1Sequence& out) {
    Bits bits{payload, size};
    out.profile = static_cast<unsigned>(bits.Read(3));
    bits.Read(1);
    const bool reduced = bits.Read(1);
    unsigned delayBits = 0;
    bool decoderModel = false, displayDelay = false;
    unsigned points = 1;
    if (!reduced) {
        if (bits.Read(1)) {                                   // timing info
            bits.Read(32);
            bits.Read(32);
            if (bits.Read(1)) bits.Uvlc();
            decoderModel = bits.Read(1);
            if (decoderModel) {
                delayBits = static_cast<unsigned>(bits.Read(5)) + 1;
                bits.Read(32);
                bits.Read(10);
            }
        }
        displayDelay = bits.Read(1);
        points = static_cast<unsigned>(bits.Read(5)) + 1;
    }
    for (unsigned i = 0; i < points; ++i) {
        if (!reduced) bits.Read(12);                          // operating_point_idc
        const size_t levelBit = bits.at;
        const unsigned level = static_cast<unsigned>(bits.Read(5));
        unsigned tier = 0;
        const bool tiered = !reduced && level > 7;            // seq_tier only follows levels above 7
        if (tiered) tier = static_cast<unsigned>(bits.Read(1));
        if (i == 0) {
            out.levelBit = levelBit;
            out.level = level;
            out.tier = tier;
            out.tiered = tiered;
        }
        if (decoderModel && bits.Read(1)) bits.Read(delayBits * 2 + 1);
        if (displayDelay && bits.Read(1)) bits.Read(4);
    }
    const unsigned widthBits = static_cast<unsigned>(bits.Read(4)) + 1, heightBits = static_cast<unsigned>(bits.Read(4)) + 1;
    out.width = static_cast<unsigned>(bits.Read(widthBits)) + 1;
    out.height = static_cast<unsigned>(bits.Read(heightBits)) + 1;
    if (!reduced && bits.Read(1)) bits.Read(7);               // frame id numbers
    bits.Read(3);                                             // 128x128 superblocks, filter intra, intra edge filter
    if (!reduced) {
        bits.Read(4);                                         // interintra, masked compound, warped motion, dual filter
        const bool orderHint = bits.Read(1);
        if (orderHint) bits.Read(2);                          // jnt comp, ref frame mvs
        unsigned screenContent = 2;
        if (!bits.Read(1)) screenContent = static_cast<unsigned>(bits.Read(1));
        if (screenContent > 0 && !bits.Read(1)) bits.Read(1); // integer mv
        if (orderHint) bits.Read(3);
    }
    bits.Read(3);                                             // superres, cdef, restoration
    const bool high = bits.Read(1);
    out.bitDepth = out.profile == 2 && high ? (bits.Read(1) ? 12 : 10) : high ? 10 : 8;
    out.monochrome = out.profile != 1 && bits.Read(1);
    unsigned primaries = 2, transfer = 2, matrix = 2;
    if (bits.Read(1)) {
        primaries = static_cast<unsigned>(bits.Read(8));
        transfer = static_cast<unsigned>(bits.Read(8));
        matrix = static_cast<unsigned>(bits.Read(8));
    }
    if (out.monochrome || !(primaries == 1 && transfer == 13 && matrix == 0)) {
        out.rangeBit = bits.at;
        out.fullRange = bits.Read(1);
    }
    return bits.ok;
}
// The level only where the seq_tier bit is already there (both levels above 7), and color_range only where the bit is
// present, so the length does not change.
void FixAv1SequenceHeader(uint8_t* payload, size_t size, uint8_t level, bool fullRange) {
    Av1Sequence sequence;
    if (!ReadAv1Sequence(payload, size, sequence)) return;
    if (fullRange && sequence.rangeBit && !sequence.fullRange)
        payload[sequence.rangeBit / 8] |= static_cast<uint8_t>(0x80 >> (sequence.rangeBit % 8));
    if (!sequence.tiered || level <= 7 || level > 31 || level <= sequence.level) return;
    for (unsigned i = 0; i < 5; ++i) {
        const size_t bit = sequence.levelBit + i;
        const uint8_t mask = static_cast<uint8_t>(0x80 >> (bit % 8));
        if ((level >> (4 - i)) & 1) payload[bit / 8] |= mask;
        else payload[bit / 8] &= static_cast<uint8_t>(~mask);
    }
}
void FixAv1Sequence(uint8_t* data, size_t size, uint8_t level, bool fullRange) {
    size_t at = 0;
    while (data && at < size) {
        const uint8_t header = data[at];
        if (header & 0x80) return;
        size_t payload = at + 1 + ((header & 4) ? 1 : 0);
        if (payload > size) return;
        uint64_t length = size - payload;
        if (header & 2) {
            length = 0;
            unsigned shift = 0;
            for (;;) {
                if (payload >= size || shift > 56) return;
                const uint8_t byte = data[payload++];
                length |= static_cast<uint64_t>(byte & 0x7f) << shift;
                shift += 7;
                if (!(byte & 0x80)) break;
            }
        }
        if (length > size - payload) return;
        if (((header >> 3) & 15) == 1) FixAv1SequenceHeader(data + payload, static_cast<size_t>(length), level, fullRange);
        at = payload + static_cast<size_t>(length);
    }
}

bool Av1Packet(const uint8_t* data, size_t size, Bytes& packet, Bytes& config, bool& keyframe) {
    packet.clear();
    keyframe = false;
    if (!data || !size) return false;
    Bytes sequence;
    size_t at = 0;
    while (at < size) {
        const uint8_t header = data[at];
        const unsigned type = (header >> 3) & 15;
        const bool extension = header & 4, sized = header & 2;
        if (header & 0x80) return false;
        size_t payload = at + 1 + (extension ? 1 : 0);
        if (payload > size) return false;
        uint64_t length = 0;
        if (sized) {
            unsigned shift = 0;
            for (;;) {
                if (payload >= size || shift > 56) return false;
                const uint8_t byte = data[payload++];
                length |= static_cast<uint64_t>(byte & 0x7f) << shift;
                shift += 7;
                if (!(byte & 0x80)) break;
            }
        } else {
            length = size - payload;
        }
        if (length > size - payload) return false;
        if (type != 2) {                                          // temporal delimiters are left out in Matroska
            Bytes obu{static_cast<uint8_t>(header | 2)};
            if (extension) obu.push_back(data[at + 1]);
            Leb128(obu, length);
            obu.insert(obu.end(), data + payload, data + payload + length);
            if (type == 1) sequence = obu;
            // A frame (6) or frame header (3) OBU: show_existing_frame then frame_type, KEY_FRAME being 0.
            if ((type == 6 || type == 3) && length && !(data[payload] & 0x80) && ((data[payload] >> 5) & 3) == 0)
                keyframe = true;
            packet.insert(packet.end(), obu.begin(), obu.end());
        }
        at = payload + static_cast<size_t>(length);
    }
    if (!sequence.empty()) {
        // av1C: marker and version, then profile, level and tier of the first operating point and the bit depth from
        // the sequence header; 4:2:0; the sequence header as the only config OBU.
        size_t skip = 1 + ((sequence[0] & 4) ? 1 : 0);
        while (skip < sequence.size() && (sequence[skip] & 0x80)) ++skip;
        ++skip;
        if (skip >= sequence.size()) return false;
        Av1Sequence seq;
        if (!ReadAv1Sequence(sequence.data() + skip, sequence.size() - skip, seq)) return false;
        const uint8_t depth = static_cast<uint8_t>((seq.bitDepth > 8 ? 0x40 : 0) | (seq.bitDepth == 12 ? 0x20 : 0) |
                                                   (seq.monochrome ? 0x10 : 0) | 0x0c);
        config = {0x81, static_cast<uint8_t>((seq.profile << 5) | seq.level), static_cast<uint8_t>((seq.tier << 7) | depth), 0};
        config.insert(config.end(), sequence.begin(), sequence.end());
    }
    return !packet.empty();
}

bool Av1CodedSize(const uint8_t* obu, size_t size, unsigned& width, unsigned& height) {
    if (size < 3 || obu[0] & 0x80 || ((obu[0] >> 3) & 15) != 1) return false;
    size_t skip = 1 + ((obu[0] & 4) ? 1 : 0);
    if (obu[0] & 2) {
        while (skip < size && (obu[skip] & 0x80)) ++skip;
        ++skip;
    }
    Av1Sequence seq;
    if (skip >= size || !ReadAv1Sequence(obu + skip, size - skip, seq)) return false;
    width = seq.width;
    height = seq.height;
    return true;
}
}
