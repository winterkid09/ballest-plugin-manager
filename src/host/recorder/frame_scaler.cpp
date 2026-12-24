#include "frame_scaler.hpp"
#include "capture_check.hpp"

#include <algorithm>
#include <cstring>

namespace recording {

FrameScaler::FrameScaler(unsigned srcWidth, unsigned srcHeight, unsigned width, unsigned height)
    : srcWidth_(srcWidth), srcHeight_(srcHeight), width_(width), height_(height) {
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                            D3D11_SDK_VERSION, &device_, nullptr, &context_), "create re-encode GPU device");
    Check(device_.As(&video_), "get GPU video scaler");
    Check(context_.As(&videoContext_), "get GPU video scaler context");
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = {1, 1};
    content.OutputFrameRate = {1, 1};
    content.InputWidth = srcWidth_;
    content.InputHeight = srcHeight_;
    content.OutputWidth = width_;
    content.OutputHeight = height_;
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    Check(video_->CreateVideoProcessorEnumerator(&content, &enumerator_), "create re-encode scaling pipeline");
    Check(video_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_), "create re-encode GPU scaler");
    Configure();
}

void FrameScaler::Configure() {
    videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    const RECT source{0, 0, static_cast<LONG>(srcWidth_), static_cast<LONG>(srcHeight_)};
    const RECT target{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    const double scale = std::min(double(width_) / srcWidth_, double(height_) / srcHeight_);
    // Even coordinates keep the 4:2:0 chroma on whole samples.
    const LONG w = static_cast<LONG>(srcWidth_ * scale) & ~1L, h = static_cast<LONG>(srcHeight_ * scale) & ~1L;
    const LONG left = ((target.right - w) / 2) & ~1L, top = ((target.bottom - h) / 2) & ~1L;
    const RECT placed{left, top, left + w, top + h};
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1;
    videoContext_->VideoProcessorSetOutputBackgroundColor(processor_.Get(), FALSE, &black);
    videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &source);
    videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &placed);
    videoContext_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &target);
    // The same range and matrix in and out, so the processor only scales.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{};
    yuv.YCbCr_Matrix = 1;
    yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &yuv);
    videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &yuv);
}

FrameScaler::Surfaces& FrameScaler::For(size_t bytesPerSample) {
    Surfaces& surfaces = bytesPerSample == 2 ? p010_ : nv12_;
    if (surfaces.upload) return surfaces;
    const DXGI_FORMAT format = bytesPerSample == 2 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    UINT support = 0;
    Check(enumerator_->CheckVideoProcessorFormat(format, &support), "check the re-encode scaler's format");
    Require((support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) && (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT),
            "the graphics card cannot scale this picture format");
    const auto texture = [&](unsigned width, unsigned height, D3D11_USAGE usage, UINT bind, UINT access,
                             ComPtr<ID3D11Texture2D>& out) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = usage;
        desc.BindFlags = bind;
        desc.CPUAccessFlags = access;
        Check(device_->CreateTexture2D(&desc, nullptr, &out), "create re-encode scaling surface");
    };
    ComPtr<ID3D11Texture2D> upload, input, output, download;
    texture(srcWidth_, srcHeight_, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE, upload);
    texture(srcWidth_, srcHeight_, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, input);
    texture(width_, height_, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, output);
    texture(width_, height_, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, download);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    Check(video_->CreateVideoProcessorOutputView(output.Get(), enumerator_.Get(), &view, &surfaces.outputView),
          "create re-encode scaler output view");
    surfaces.upload = upload;
    surfaces.input = input;
    surfaces.output = output;
    surfaces.download = download;
    return surfaces;
}

Bytes FrameScaler::Scale(const Bytes& pixels) {
    const size_t samples = static_cast<size_t>(srcWidth_) * srcHeight_ * 3 / 2;
    Require(samples > 0 && (pixels.size() == samples || pixels.size() == samples * 2), "the frame to scale has an unexpected size");
    const size_t bytes = pixels.size() / samples;
    Surfaces& surfaces = For(bytes);
    const size_t row = static_cast<size_t>(srcWidth_) * bytes;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Check(context_->Map(surfaces.upload.Get(), 0, D3D11_MAP_WRITE, 0, &mapped), "write the frame to scale");
    for (unsigned y = 0; y < srcHeight_ * 3 / 2; ++y)
        std::memcpy(static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    pixels.data() + static_cast<size_t>(y) * row, row);
    context_->Unmap(surfaces.upload.Get(), 0);
    context_->CopyResource(surfaces.input.Get(), surfaces.upload.Get());
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> input;
    Check(video_->CreateVideoProcessorInputView(surfaces.input.Get(), enumerator_.Get(), &view, &input),
          "create re-encode scaler input view");
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    Check(videoContext_->VideoProcessorBlt(processor_.Get(), surfaces.outputView.Get(), 0, 1, &stream),
          "scale the frame for the re-encode");
    context_->CopyResource(surfaces.download.Get(), surfaces.output.Get());
    Check(context_->Map(surfaces.download.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read the scaled frame");
    const size_t outRow = static_cast<size_t>(width_) * bytes;
    Bytes scaled(outRow * height_ * 3 / 2);
    for (unsigned y = 0; y < height_ * 3 / 2; ++y)
        std::memcpy(scaled.data() + static_cast<size_t>(y) * outRow,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, outRow);
    context_->Unmap(surfaces.download.Get(), 0);
    return scaled;
}

}
