#include "svt_av1.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <EbSvtAv1Enc.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <thread>

#include "../log.hpp"
#include "common.hpp"

namespace recording {

namespace {

std::set<DWORD> OwnThreadIds()
{
    std::set<DWORD> ids;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return ids;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == GetCurrentProcessId()) ids.insert(entry.th32ThreadID);
    CloseHandle(snapshot);
    return ids;
}

// Lowers the priority of the threads that appeared since `before` and that start in this module (SVT-AV1 is linked into
// it), so a re-encode's workers yield to the game; the game's own threads, which may start meanwhile, are left alone.
// Returns the threads it lowered.
std::vector<uint32_t> LowerNewThreads(const std::set<DWORD>& before)
{
    std::vector<uint32_t> lowered;
    using QueryThread = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<QueryThread>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    HMODULE self = nullptr;
    if (!query || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      reinterpret_cast<LPCWSTR>(&LowerNewThreads), &self))
        return lowered;
    constexpr ULONG kThreadQuerySetWin32StartAddress = 9;
    for (DWORD id : OwnThreadIds()) {
        if (before.count(id)) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, id);
        if (!thread) continue;
        PVOID start = nullptr;
        HMODULE owner = nullptr;
        if (query(thread, kThreadQuerySetWin32StartAddress, &start, sizeof start, nullptr) == 0 && start &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(start), &owner) &&
            owner == self) {
            SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
            lowered.push_back(id);
        }
        CloseHandle(thread);
    }
    return lowered;
}

// The processors a re-encode may use while a race is on: the last quarter of the physical cores, whole (both SMT
// threads of each), the least efficient kind first on a processor that has two kinds. The game keeps whole cores to
// itself, with no SMT sibling busy beside its threads. Empty when Windows will not say.
std::vector<ULONG> BackgroundCpuSets()
{
    using GetInformation = BOOL(WINAPI*)(void*, ULONG, PULONG, HANDLE, ULONG);
    const auto get = reinterpret_cast<GetInformation>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemCpuSetInformation")));
    if (!get) return {};
    ULONG bytes = 0;
    get(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    if (!bytes) return {};
    std::vector<uint8_t> buffer(bytes);
    if (!get(buffer.data(), bytes, &bytes, GetCurrentProcess(), 0)) return {};
    // SYSTEM_CPU_SET_INFORMATION: Size and Type (0: a CPU set), then Id, Group (2), LogicalProcessorIndex, CoreIndex,
    // LastLevelCacheIndex, NumaNodeIndex, EfficiencyClass, and a byte of flags whose lowest bit is Parked.
    struct Core { unsigned efficiency, order; std::vector<ULONG> ids; };
    std::map<unsigned, Core> cores;
    for (size_t at = 0; at + 20 <= bytes;) {
        const uint8_t* entry = buffer.data() + at;
        DWORD size = 0, type = 0, id = 0;
        WORD group = 0;
        std::memcpy(&size, entry, sizeof size);
        std::memcpy(&type, entry + 4, sizeof type);
        if (size < 20 || at + size > bytes) break;
        if (type == 0 && !(entry[19] & 1)) {
            std::memcpy(&id, entry + 8, sizeof id);
            std::memcpy(&group, entry + 12, sizeof group);
            const unsigned order = (unsigned(group) << 8) | entry[15];
            Core& core = cores[order];
            core.efficiency = entry[18];
            core.order = order;
            core.ids.push_back(id);
        }
        at += size;
    }
    std::vector<const Core*> ranked;
    for (const auto& [order, core] : cores) ranked.push_back(&core);
    std::sort(ranked.begin(), ranked.end(), [](const Core* a, const Core* b) {
        return a->efficiency != b->efficiency ? a->efficiency < b->efficiency : a->order > b->order;
    });
    std::vector<ULONG> ids;
    for (size_t i = 0; i < std::max<size_t>(1, ranked.size() / 4) && i < ranked.size(); ++i)
        ids.insert(ids.end(), ranked[i]->ids.begin(), ranked[i]->ids.end());
    return ids;
}

void Log(void*, SvtAv1LogLevel level, const char* tag, const char* format, va_list args)
{
    if (level > SVT_AV1_LOG_WARN) return;
    char text[512];
    vsnprintf(text, sizeof text, format, args);
    std::string line = text;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    hostlog::Write(level == SVT_AV1_LOG_WARN ? "info" : "error", "re-encoder",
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
                  unsigned crf, unsigned threads)
{
    const bool offline = mode == SvtAv1Mode::Offline;
    if (offline && crf > kMaxCrf) {
        error_ = "SVT-AV1 CRF must be between 0 and " + std::to_string(kMaxCrf);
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
    preset_ = offline ? 4 : PresetFor(width, height, fps);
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
        // CRF 64 to 70 is written as 63 and the rest in quarter steps.
        config.qp = std::min(crf, 63u);
        config.extended_crf_qindex_offset = uint8_t((crf - config.qp) * 4);
        config.tune = 0;            // VQ: detail for the eye, over a VMAF score
        // The fork's default is 1. On game recordings 0 to 4 look and score the same at equal size, and 0 is the fastest.
        config.ac_bias = 0;
    } else {
        config.target_bit_rate = bitrate;
    }
    config.intra_period_length = int32_t(fps) * (offline ? 5 : 2) - 1;
    config.intra_refresh_type = SVT_AV1_KF_REFRESH;
    config.color_primaries = EB_CICP_CP_BT_709;
    config.transfer_characteristics = EB_CICP_TC_BT_709;
    config.matrix_coefficients = EB_CICP_MC_BT_709;
    config.color_range = EB_CR_FULL_RANGE;
    config.chroma_sample_position = EB_CSP_VERTICAL;
    // SVT-AV1 takes a level (1-6) sized for a number of cores, not a thread count: the level it would pick for `threads`.
    if (threads) config.level_of_parallelism = threads <= 1 ? 1 : threads <= 2 ? 2 : threads <= 5 ? 3 : threads <= 11 ? 4 : threads <= 23 ? 5 : 6;
    if (svt_av1_enc_set_parameter(handle_, &config) != EB_ErrorNone) {
        error_ = "SVT-AV1 refused the settings (" + std::to_string(width) + "x" + std::to_string(height) + " at " +
                 std::to_string(fps) + " fps)";
        Close();
        return false;
    }
    // A limited encode also runs its workers below the game's priority.
    std::set<DWORD> before;
    if (threads) before = OwnThreadIds();
    if (svt_av1_enc_init(handle_) != EB_ErrorNone) {
        error_ = "SVT-AV1 could not start the encoder";
        Close();
        return false;
    }
    if (threads) workers_ = LowerNewThreads(before);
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

// A race is on (`on`): the workers go to the idle priority, the lowest memory priority and the power-saving (EcoQoS)
// mode, and onto a few whole cores of their own. Off: they get everything back. Each part is best effort, since what
// Windows offers differs between versions.
bool SvtAv1::SetBackground(bool on)
{
    if (workers_.empty()) return false;
    if (on == background_) return true;
    background_ = on;
    using SetCpuSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    using SetInformation = BOOL(WINAPI*)(HANDLE, int, PVOID, DWORD);
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    const auto setCpuSets = reinterpret_cast<SetCpuSets>(reinterpret_cast<void*>(GetProcAddress(kernel, "SetThreadSelectedCpuSets")));
    const auto setInformation = reinterpret_cast<SetInformation>(reinterpret_cast<void*>(GetProcAddress(kernel, "SetThreadInformation")));
    if (on && cpuSets_.empty()) cpuSets_ = BackgroundCpuSets();
    ULONG memory = on ? MEMORY_PRIORITY_VERY_LOW : MEMORY_PRIORITY_NORMAL;      // a MEMORY_PRIORITY_INFORMATION
    THREAD_POWER_THROTTLING_STATE power{THREAD_POWER_THROTTLING_CURRENT_VERSION, THREAD_POWER_THROTTLING_EXECUTION_SPEED,
                                        on ? ULONG(THREAD_POWER_THROTTLING_EXECUTION_SPEED) : 0};
    for (const uint32_t id : workers_) {
        const HANDLE thread = OpenThread(THREAD_SET_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, id);
        if (!thread) continue;
        SetThreadPriority(thread, on ? THREAD_PRIORITY_IDLE : THREAD_PRIORITY_BELOW_NORMAL);
        if (setCpuSets) setCpuSets(thread, on && !cpuSets_.empty() ? cpuSets_.data() : nullptr, on ? ULONG(cpuSets_.size()) : 0);
        if (setInformation) {
            setInformation(thread, ThreadMemoryPriority, &memory, sizeof memory);
            setInformation(thread, ThreadPowerThrottling, &power, sizeof power);
        }
        CloseHandle(thread);
    }
    hostlog::Write("info", LogSource(),
                   !on ? std::string("The run is over: the re-encode has every processor again")
                   : cpuSets_.empty() ? std::string("A run is on: the re-encode is at the lowest priority (Windows would not name processors for it)")
                                      : "A run is on: the re-encode is on " + std::to_string(cpuSets_.size()) +
                                            " processors of its own, at the lowest priority");
    return true;
}

void SvtAv1::Close()
{
    workers_.clear();
    if (started_) Finish();
    if (handle_) {
        if (started_) svt_av1_enc_deinit(handle_);
        svt_av1_enc_deinit_handle(handle_);
        handle_ = nullptr;
    }
    started_ = false;
}

}
