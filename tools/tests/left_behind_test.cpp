// A call that may never return: the caller waits only so long, and the call is counted for as long as it goes on.
#include "../../src/host/recorder/left_behind.hpp"

#include <cstdio>

int main() {
    using namespace std::chrono_literals;
    int failed = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (ok) return;
        std::printf("left_behind_test: FAILED: %s\n", what);
        ++failed;
    };
    recording::LeftBehind calls;
    std::atomic<bool> hang{false};
    std::atomic<int> ended{0}, late{0};
    const auto call = [&] {
        while (hang) std::this_thread::sleep_for(1ms);
        ++ended;
    };
    const auto told = [&](std::chrono::milliseconds took) { late = static_cast<int>(took.count()); };
    expect(calls.Run(call, 5000ms, told) && ended == 1 && calls.Running() == 0, "a call that returns is waited for");
    hang = true;
    const auto begin = std::chrono::steady_clock::now();
    expect(!calls.Run(call, 50ms, told) && !calls.Run(call, 50ms, told), "one that doesn't is left behind");
    expect(std::chrono::steady_clock::now() - begin < 2s, "after the time given");
    expect(calls.Running() == 2 && ended == 1 && late == 0, "and counted");
    hang = false;
    for (int i = 0; i < 1000 && (ended < 3 || !late || calls.Running()); ++i) std::this_thread::sleep_for(5ms);
    expect(ended == 3 && calls.Running() == 0 && late >= 50, "until it returns after all");
    if (failed) return 1;
    std::puts("left_behind_test: ok");
}
