#include "record_check.hpp"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "../log.hpp"
#include "../steam.hpp"

namespace recording::recordcheck {
namespace {
constexpr double kScoreUnitsPerSecond = 100000;
constexpr std::chrono::seconds kPatience{10};

struct Question {
    std::string board;
    int64_t score = 0;
    bool answered = false, known = false, beaten = false;
};
std::mutex gLock;
std::condition_variable gAnswered;
std::vector<std::shared_ptr<Question>> gAsked;      // not yet passed on to Steam
bool gStopped = false;

void Answer(const std::shared_ptr<Question>& question, bool known, bool beaten) {
    {
        std::lock_guard lock(gLock);
        question->answered = true;
        question->known = known;
        question->beaten = beaten;
    }
    gAnswered.notify_all();
}
}  // namespace

bool Beaten(const std::string& board, double seconds, const std::function<bool()>& closing) {
    if (board.empty() || !(seconds > 0)) return false;
    const auto question = std::make_shared<Question>();
    question->board = board;
    question->score = std::llround(seconds * kScoreUnitsPerSecond);
    std::unique_lock lock(gLock);
    if (gStopped) return false;
    gAsked.push_back(question);
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    bool givenUp = false;
    while (!question->answered && !gStopped && !givenUp && std::chrono::steady_clock::now() < deadline) {
        gAnswered.wait_for(lock, std::chrono::milliseconds(100));
        givenUp = closing();
    }
    if (!question->known && !gStopped && !givenUp)
        hostlog::Write("warn", "re-encoder", "Steam did not say whether this world record still stands; the intro keeps \"World Record\"");
    return question->beaten;
}

void Frame() {
    std::vector<std::shared_ptr<Question>> asked;
    {
        std::lock_guard lock(gLock);
        asked.swap(gAsked);
    }
    for (const auto& question : asked)
        steam::FindLeaderboard(question->board, [question](uint64_t handle) {
            if (!handle) return Answer(question, false, false);
            steam::DownloadEntries(handle, 1, 1, [question](bool ok, std::vector<steam::Entry> entries) {
                if (!ok || entries.empty()) return Answer(question, false, false);
                // The run's own entry may be a unit off, however the game rounds it.
                const bool own = entries.front().steamId == steam::OwnSteamId();
                Answer(question, true, entries.front().score < question->score - (own ? 1 : 0));
            });
        });
}

void Stop() {
    {
        std::lock_guard lock(gLock);
        gStopped = true;
    }
    gAnswered.notify_all();
}

}  // namespace recording::recordcheck
