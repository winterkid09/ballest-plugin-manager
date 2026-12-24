#pragma once

#include "capture_format_utils.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>

namespace recording {

// Scales decoded frames (NV12 or P010, tightly packed) to another size on the graphics card's video processor, for a
// re-encode written at a smaller picture than its source. The picture keeps its aspect ratio inside the new size, with
// black bars when it differs. Colour is not converted: the same range and matrix go in and out. Throws Failure when the
// card cannot do it.
class FrameScaler {
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    struct Surfaces {
        ComPtr<ID3D11Texture2D> upload, input, output, download;
        ComPtr<ID3D11VideoProcessorOutputView> outputView;
    };
public:
    FrameScaler(unsigned srcWidth, unsigned srcHeight, unsigned width, unsigned height);
    // `pixels` is srcWidth x srcHeight NV12 (1 byte a sample) or P010 (2); the result is width x height in the same format.
    Bytes Scale(const Bytes& pixels);

private:
    Surfaces& For(size_t bytesPerSample);
    void Configure();

    unsigned srcWidth_, srcHeight_, width_, height_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VideoDevice> video_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    Surfaces nv12_, p010_;
};

}
