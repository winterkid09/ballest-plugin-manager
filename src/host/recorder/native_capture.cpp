#include "native_capture.hpp"
#include "capture_loop.hpp"

#include <memory>

namespace recording {

int64_t CaptureClock() {
    LARGE_INTEGER counter{}, frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return counter.QuadPart / frequency.QuadPart * 10000000 +
           counter.QuadPart % frequency.QuadPart * 10000000 / frequency.QuadPart;
}

void CaptureWorker(const std::shared_ptr<CaptureState>& state) {
    CaptureLoop loop{state};
    loop.Run();
}

}
