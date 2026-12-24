#pragma once

#include "capture_format_utils.hpp"

#include <cstdint>
#include <istream>
#include <memory>
#include <string>
#include <vector>
#include <objidl.h>

namespace recording {

struct PyrowaveFrame {
    int64_t at = 0;
    std::vector<Bytes> packets;
};

class PyrowaveMkvReader {
    struct Element {
        uint32_t id = 0;
        uint64_t size = 0;
        uint64_t end = 0;
        bool unknownSize = false;
    };

    std::unique_ptr<std::istream> input_;
    std::istream& file_;
    uint64_t fileSize_ = 0;
    uint64_t clusterEnd_ = 0;
    uint64_t clusterTime_ = 0;
    uint32_t videoTrack_ = 0;
    bool inCluster_ = false;
    bool haveClusterTime_ = false;
    bool ended_ = false;
    bool raw_ = false;
    int64_t from_ = 0;          // video before this is not read (SkipTo)
    std::string fourcc_;

    bool ReadElement(Element& element);
    bool ReadUint(uint64_t size, uint64_t& value);
    bool ReadBytes(uint64_t size, Bytes& bytes);
    bool Skip(uint64_t size);
    bool SkipEarly(const Element& block, bool& skipped);
    bool ParseInfo(uint64_t end, double& duration);
    bool ParseTracks(uint64_t end);
    bool ParseTrack(uint64_t end);
    bool ParseVideo(uint64_t end);
    bool ParseClusterElement(const Element& element, PyrowaveFrame& frame);
    void Open();

public:
    unsigned width = 0, height = 0, fps = 0;
    int64_t duration = 0;

    explicit PyrowaveMkvReader(const std::wstring& path, bool raw = false);
    explicit PyrowaveMkvReader(IStream* stream, bool raw = false);
    bool Next(PyrowaveFrame& frame);
    // Next goes on with the first frame at or after `at` (100 ns units), further on than where it is. The frames between are
    // passed over without being read.
    void SkipTo(int64_t at) { from_ = at; }
};

}
