// Which encoders work at which size and frame rate, asked from the game thread and found out on another one: starting
// a graphics card's encoder takes tens of milliseconds, too long for a frame. No Windows code, so it can be tested alone.
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

namespace recording {

class EncoderSupport {
public:
    // width, height, fps, codec
    using Key = std::tuple<unsigned, unsigned, unsigned, int>;
    enum class Exists { No, Yes, Unknown };

    // `exists` (quick, on the asking thread, once a codec): is there any encoder for the codec; Unknown when only the
    // probe can tell.
    // `probe` (slow, on the worker): does it start with these settings. Must not throw.
    // `spawn` runs the given work on a thread of its own; false if it could not.
    EncoderSupport(std::function<Exists(int)> exists, std::function<bool(const Key&)> probe,
                   std::function<bool(std::function<void()>)> spawn)
        : exists_(std::move(exists)), probe_(std::move(probe)), spawn_(std::move(spawn)) {}

    // Never waits for a probe. Until this one is done the answer is the codec's last result (before the first: whether
    // an encoder is known to exist), so a caller that wants the real one asks again a little later.
    bool Supported(const Key& key) {
        const int codec = std::get<3>(key);
        std::unique_lock lock(mutex_);
        auto existing = existing_.find(codec);
        if (existing == existing_.end()) existing = existing_.emplace(codec, exists_(codec)).first;
        if (existing->second == Exists::No) return false;
        if (const auto known = results_.find(key); known != results_.end()) return known->second;
        if (queued_.insert(key).second) queue_.push_back(key);
        const auto last = last_.find(codec);
        const bool meanwhile = last == last_.end() ? existing->second == Exists::Yes : last->second;
        if (working_) return meanwhile;
        working_ = true;
        lock.unlock();
        if (!spawn_([this] { Work(); })) {
            lock.lock();
            working_ = false;       // the next question tries again
        }
        return meanwhile;
    }

private:
    void Work() {
        std::unique_lock lock(mutex_);
        while (!queue_.empty()) {
            const Key key = queue_.front();
            queue_.pop_front();
            lock.unlock();
            const bool works = probe_(key);
            lock.lock();
            results_[key] = works;
            last_[std::get<3>(key)] = works;
            queued_.erase(key);
        }
        working_ = false;
    }

    std::function<Exists(int)> exists_;
    std::function<bool(const Key&)> probe_;
    std::function<bool(std::function<void()>)> spawn_;
    std::mutex mutex_;
    std::map<int, Exists> existing_;
    std::map<int, bool> last_;
    std::map<Key, bool> results_;
    std::set<Key> queued_;
    std::deque<Key> queue_;
    bool working_ = false;
};

}
