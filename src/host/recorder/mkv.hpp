#pragma once

#include "audio_encoder.hpp"

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>
#include <objidl.h>

namespace recording {

struct VideoColour { unsigned bitsPerChannel = 0; bool fullRange = false; };

// Streaming Matroska: compressed video or uncompressed NV12 (track 1) and 48 kHz stereo AAC-LC, MP3 or Opus (track 2), with a seek
// index finalized at the end.
class Mkv {
public:
    Mkv() = default;
    Mkv(const Mkv&) = delete;
    Mkv& operator=(const Mkv&) = delete;
    // fps: the constant frame rate, which sets the default frame duration. codecId: the Matroska video codec
    // ("V_MPEG4/ISO/AVC", "V_MPEGH/ISO/HEVC", "V_AV1", "V_PYROWAVE" or "V_UNCOMPRESSED") and codecPrivate its
    // configuration record. NV12's fourCC is required for V_UNCOMPRESSED. colour: when bitsPerChannel is set, BT.709 colour metadata.
    // audio: what the audio packets are (not Auto).
    bool Open(IStream* stream, unsigned width, unsigned height, unsigned fps, const std::string& codecId,
              const std::vector<uint8_t>& codecPrivate, VideoColour colour = {}, const std::string& fourCC = {},
              AudioCodec audio = AudioCodec::Aac);
    // microseconds: the timecode scale, fine enough that a 120 FPS frame interval is not rounded to whole milliseconds
    bool Packet(unsigned track, int64_t microseconds, bool keyframe, const uint8_t* data, size_t size);
    bool Close();

private:
    struct Cue { uint64_t time, position; };
    IStream* stream_ = nullptr;
    int64_t segment_ = 0, duration_ = 0;
    int64_t position_ = 0;
    uint64_t end_ = 0;
    std::vector<Cue> cues_;
    std::vector<uint8_t> packet_;
    bool Write(const std::vector<uint8_t>& bytes);
    bool Seek(int64_t position);
};

// An encoder's output for one frame as a Matroska block, and the codec's configuration record once the frame carries the
// stream headers (left as it is otherwise); keyframe: the frame can be decoded on its own.
//   AvcPacket:  Annex B H.264 to 4-byte length-prefixed NAL units; config: avcC
//   HevcPacket: Annex B H.265 to 4-byte length-prefixed NAL units (access unit delimiters dropped); config: hvcC
//   Av1Packet:  AV1 OBUs, each given a size field, temporal delimiters dropped; config: av1C
bool AvcPacket(const uint8_t* data, size_t size, std::vector<uint8_t>& packet, std::vector<uint8_t>& config,
               bool& keyframe);
bool HevcPacket(const uint8_t* data, size_t size, std::vector<uint8_t>& packet, std::vector<uint8_t>& config,
                bool& keyframe);
bool Av1Packet(const uint8_t* data, size_t size, std::vector<uint8_t>& packet, std::vector<uint8_t>& config,
               bool& keyframe);
// Raises general_level_idc to `level` (30 x the H.265 level) where it is lower, in place: in the VPS and SPS of an
// Annex B frame, or of an hvcC record (and the record's own copy) with `record`. Some encoders write an invalid level.
void RaiseHevcLevel(uint8_t* data, size_t size, uint8_t level, bool record = false);
// For AV1, in the sequence headers of an OBU stream, in place: raises seq_level_idx (the level index, 8 is 4.0) where it
// is lower, and with fullRange sets color_range. Some encoders write a level too low for the frame rate, or limited
// range for full-range input.
void FixAv1Sequence(uint8_t* data, size_t size, uint8_t level, bool fullRange);
// The coded frame size in an AV1 sequence header OBU; false if `obu` is not one.
bool Av1CodedSize(const uint8_t* obu, size_t size, unsigned& width, unsigned& height);

}
