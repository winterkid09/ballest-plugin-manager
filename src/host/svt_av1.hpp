#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct EbComponentType;

namespace recording {

enum class SvtAv1Mode { Realtime, Offline };

// SVT-AV1, the AV1 software encoder (built from its release source by build.sh). Realtime mode is low-delay CBR;
// offline mode uses VMAF-tuned CRF and random access. Both encode 4:2:0 BT.709 full range at 8 or 10 bits.
// Pictures go in from the recording thread; a thread of its own collects the encoded frames.
class SvtAv1 {
public:
    struct Packet { int64_t time; std::vector<uint8_t> data; };
    SvtAv1() = default;
    SvtAv1(const SvtAv1&) = delete;
    SvtAv1& operator=(const SvtAv1&) = delete;
    ~SvtAv1();
    // False, with Error() saying why, if SVT-AV1 refused the settings.
    bool Open(unsigned width, unsigned height, unsigned fps, unsigned bitrate, bool tenBit,
              SvtAv1Mode mode = SvtAv1Mode::Realtime, unsigned crf = 44);
    // The sequence header OBU, for the container's codec configuration.
    const std::vector<uint8_t>& Header() const { return header_; }
    // One NV12 (8-bit) or P010 (10-bit) picture of the opened size, shown at `time`.
    bool Send(const uint8_t* picture, int64_t time);
    // Ends the stream and waits for the last frames; Take then has every frame.
    bool Finish();
    // The encoded frames ready since the last call, in order.
    std::vector<Packet> Take();
    std::string Error();
    int Preset() const { return preset_; }

private:
    EbComponentType* handle_ = nullptr;
    bool started_ = false, tenBit_ = false;
    std::atomic<bool> ended_{false};
    unsigned width_ = 0, height_ = 0;
    int preset_ = 0;
    std::vector<uint8_t> header_, planes_;
    std::thread output_;
    std::mutex mutex_;
    std::deque<Packet> packets_;
    std::string error_;
    void Collect();
    void Close();
};

}
