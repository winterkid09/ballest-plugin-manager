#include "svt_av1.hpp"

#include <EbSvtAv1Enc.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "log.hpp"

namespace recording {

namespace {

void Log(void*, SvtAv1LogLevel level, const char* tag, const char* format, va_list args)
{
    if (level > SVT_AV1_LOG_WARN) return;
    char text[512];
    vsnprintf(text, sizeof text, format, args);
    std::string line = text;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    hostlog::Write(level == SVT_AV1_LOG_WARN ? "info" : "error", "recorder",
                   std::string("SVT-AV1") + (tag && *tag ? std::string(" ") + tag : "") + ": " + line);
}

// Real-time presets that leave room for the game. On an 8-core Ryzen, 1080p ran at about 120-150 fps on preset 11 and
// 140-157 fps on 12; preset 13 was barely faster. So 1080p at 120 fps has little headroom, and at 144 fps none.
int8_t PresetFor(unsigned width, unsigned height, unsigned fps)
{
    double rate = double(width) * height * fps;
    if (rate <= 1920.0 * 1080 * 30) return 9;
    if (rate <= 1920.0 * 1080 * 60) return 11;
    return 12;
}

}

SvtAv1::~SvtAv1() { Close(); }

bool SvtAv1::Open(unsigned width, unsigned height, unsigned fps, unsigned bitrate, bool tenBit, SvtAv1Mode mode,
                  unsigned crf)
{
    const bool offline = mode == SvtAv1Mode::Offline;
    if (offline && crf > 63) {
        error_ = "SVT-AV1 CRF must be between 0 and 63";
        return false;
    }
    static std::once_flag logging;
    std::call_once(logging, [] { svt_av1_set_log_callback(Log, nullptr); });
    width_ = width;
    height_ = height;
    tenBit_ = tenBit;
    EbSvtAv1EncConfiguration config{};
    if (svt_av1_enc_init_handle(&handle_, &config) != EB_ErrorNone) {
        handle_ = nullptr;
        error_ = "SVT-AV1 could not start";
        return false;
    }
    preset_ = offline ? 3 : PresetFor(width, height, fps);
    config.enc_mode = int8_t(preset_);
    config.rtc = !offline;
    config.source_width = width;
    config.source_height = height;
    config.frame_rate_numerator = fps;
    config.frame_rate_denominator = 1;
    config.encoder_bit_depth = tenBit ? 10 : 8;
    config.encoder_color_format = EB_YUV420;
    config.rate_control_mode = offline ? SVT_AV1_RC_MODE_CQP_OR_CRF : SVT_AV1_RC_MODE_CBR;
    config.pred_structure = offline ? RANDOM_ACCESS : LOW_DELAY;
    if (offline) {
        config.qp = crf;
        config.tune = 5;
    } else {
        config.target_bit_rate = bitrate;
    }
    config.intra_period_length = int32_t(fps) * (offline ? 5 : 1) - 1;
    config.intra_refresh_type = SVT_AV1_KF_REFRESH;
    config.color_primaries = EB_CICP_CP_BT_709;
    config.transfer_characteristics = EB_CICP_TC_BT_709;
    config.matrix_coefficients = EB_CICP_MC_BT_709;
    config.color_range = EB_CR_FULL_RANGE;
    config.chroma_sample_position = EB_CSP_VERTICAL;
    if (svt_av1_enc_set_parameter(handle_, &config) != EB_ErrorNone) {
        error_ = "SVT-AV1 refused the settings (" + std::to_string(width) + "x" + std::to_string(height) + " at " +
                 std::to_string(fps) + " fps)";
        Close();
        return false;
    }
    if (svt_av1_enc_init(handle_) != EB_ErrorNone) {
        error_ = "SVT-AV1 could not start the encoder";
        Close();
        return false;
    }
    started_ = true;
    EbBufferHeaderType* header = nullptr;
    if (svt_av1_enc_stream_header(handle_, &header) != EB_ErrorNone || !header) {
        error_ = "SVT-AV1 gave no sequence header";
        Close();
        return false;
    }
    header_.assign(header->p_buffer, header->p_buffer + header->n_filled_len);
    svt_av1_enc_stream_header_release(header);
    planes_.resize(size_t(width) * height * 3 / 2 * (tenBit ? 2 : 1));
    output_ = std::thread([this] { Collect(); });
    return true;
}

bool SvtAv1::Send(const uint8_t* picture, int64_t time)
{
    if (!started_ || ended_) return false;
    size_t luma = size_t(width_) * height_, chroma = luma / 4;
    EbSvtIOFormat planes{};
    if (tenBit_) {
        // P010 keeps each 10-bit sample in the top bits of 16; SVT-AV1 wants it in the bottom bits, U and V apart.
        const uint16_t* in = reinterpret_cast<const uint16_t*>(picture);
        uint16_t* y = reinterpret_cast<uint16_t*>(planes_.data());
        uint16_t* u = y + luma;
        uint16_t* v = u + chroma;
        for (size_t i = 0; i < luma; i++) y[i] = uint16_t(in[i] >> 6);
        const uint16_t* uv = in + luma;
        for (size_t i = 0; i < chroma; i++) {
            u[i] = uint16_t(uv[2 * i] >> 6);
            v[i] = uint16_t(uv[2 * i + 1] >> 6);
        }
        planes.luma = planes_.data();
        planes.cb = reinterpret_cast<uint8_t*>(u);
        planes.cr = reinterpret_cast<uint8_t*>(v);
    } else {
        uint8_t* u = planes_.data();
        uint8_t* v = u + chroma;
        const uint8_t* uv = picture + luma;
        for (size_t i = 0; i < chroma; i++) {
            u[i] = uv[2 * i];
            v[i] = uv[2 * i + 1];
        }
        planes.luma = const_cast<uint8_t*>(picture);
        planes.cb = u;
        planes.cr = v;
    }
    planes.y_stride = width_;
    planes.cb_stride = planes.cr_stride = width_ / 2;
    EbBufferHeaderType buffer{};
    buffer.size = sizeof buffer;
    buffer.p_buffer = reinterpret_cast<uint8_t*>(&planes);
    buffer.n_filled_len = uint32_t((luma + 2 * chroma) * (tenBit_ ? 2 : 1));
    buffer.pts = time;
    buffer.pic_type = EB_AV1_INVALID_PICTURE;
    if (svt_av1_enc_send_picture(handle_, &buffer) != EB_ErrorNone) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (error_.empty()) error_ = "SVT-AV1 refused a frame";
        return false;
    }
    return true;
}

void SvtAv1::Collect()
{
    for (;;) {
        EbBufferHeaderType* out = nullptr;
        EbErrorType result = svt_av1_enc_get_packet(handle_, &out, ended_ ? 1 : 0);
        if (result == EB_NoErrorEmptyQueue) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (result != EB_ErrorNone || !out) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (error_.empty()) error_ = "SVT-AV1 failed while encoding";
            return;
        }
        bool last = (out->flags & EB_BUFFERFLAG_EOS) != 0;
        if (out->n_filled_len) {
            Packet packet{out->pts, std::vector<uint8_t>(out->p_buffer, out->p_buffer + out->n_filled_len)};
            std::lock_guard<std::mutex> lock(mutex_);
            packets_.push_back(std::move(packet));
        }
        svt_av1_enc_release_out_buffer(&out);
        if (last) return;
    }
}

bool SvtAv1::Finish()
{
    if (!started_) return false;
    if (!ended_) {
        ended_ = true;
        EbBufferHeaderType eos{};
        eos.size = sizeof eos;
        eos.flags = EB_BUFFERFLAG_EOS;
        eos.pic_type = EB_AV1_INVALID_PICTURE;
        svt_av1_enc_send_picture(handle_, &eos);
    }
    if (output_.joinable()) output_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    return error_.empty();
}

std::vector<SvtAv1::Packet> SvtAv1::Take()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Packet> ready(std::make_move_iterator(packets_.begin()), std::make_move_iterator(packets_.end()));
    packets_.clear();
    return ready;
}

std::string SvtAv1::Error()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

void SvtAv1::Close()
{
    if (started_) Finish();
    if (handle_) {
        if (started_) svt_av1_enc_deinit(handle_);
        svt_av1_enc_deinit_handle(handle_);
        handle_ = nullptr;
    }
    started_ = false;
}

}
