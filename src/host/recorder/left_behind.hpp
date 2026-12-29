// Runs a call that may never return on a thread of its own and waits for it only so long: closing a graphics card's
// encoder can hang in the driver. No Windows code, so it can be tested alone.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace recording {

class LeftBehind {
public:
    // True once `work` is done, false when `wait` was over first: then it goes on by itself, counted by Running() until it
    // ends, and `late` is told how long it took, on its thread. Without a thread to spare the work is done here.
    bool Run(std::function<void()> work, std::chrono::milliseconds wait, std::function<void(std::chrono::milliseconds)> late) {
        struct Shared {
            std::mutex mutex;
            std::condition_variable changed;
            bool done = false, left = false;
        };
        const auto shared = std::make_shared<Shared>();
        const auto begin = std::chrono::steady_clock::now();
        const auto running = running_;
        try {
            std::thread([shared, running, begin, work, late] {
                work();
                bool left = false;
                {
                    std::lock_guard lock(shared->mutex);
                    shared->done = true;
                    left = shared->left;
                }
                shared->changed.notify_all();
                if (!left) return;
                --*running;
                late(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin));
            }).detach();
        } catch (const std::system_error&) {
            work();
            return true;
        }
        std::unique_lock lock(shared->mutex);
        if (shared->changed.wait_for(lock, wait, [&] { return shared->done; })) return true;
        shared->left = true;
        ++*running_;
        return false;
    }
    unsigned Running() const { return *running_; }

private:
    std::shared_ptr<std::atomic<unsigned>> running_ = std::make_shared<std::atomic<unsigned>>(0u);
};

}
