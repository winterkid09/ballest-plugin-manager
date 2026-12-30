#undef NDEBUG
// Whether a world record has been beaten since (record_check.hpp), with a Steam that answers as told: who counts as faster,
// and that nobody waits for an answer that can't come.
#include "../../src/host/recorder/record_check.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

#include "../../src/host/log.hpp"
#include "../../src/host/steam.hpp"

namespace fixture {
std::vector<steam::Entry> board;
bool found = true, ok = true, silent = false;
std::string asked;
std::atomic<int> warnings{0};
}
namespace steam {
uint64_t OwnSteamId() { return 1; }
void FindLeaderboard(const std::string& name, std::function<void(uint64_t)> done) {
    fixture::asked = name;
    if (!fixture::silent) done(fixture::found ? 7 : 0);
}
void DownloadEntries(uint64_t board, int first, int last, std::function<void(bool, std::vector<Entry>)> done) {
    assert(board == 7 && first == 1 && last == 1);
    done(fixture::ok, fixture::board);
}
}
namespace hostlog {
void Write(const char*, const std::string&, const std::string&) { ++fixture::warnings; }
}

namespace {
using recording::recordcheck::Beaten;
// Beaten on a thread of its own while this one makes frames, as in the game.
bool Ask(const std::string& board, double seconds) {
    std::atomic<bool> done{false};
    bool beaten = false;
    std::thread asker([&] {
        beaten = Beaten(board, seconds, [] { return false; });
        done = true;
    });
    while (!done) {
        recording::recordcheck::Frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    asker.join();
    return beaten;
}
void Top(uint64_t who, int score) {
    steam::Entry entry;
    entry.steamId = who;
    entry.rank = 1;
    entry.score = score;
    fixture::board = {entry};
}
}

int main() {
    using namespace std::chrono;
    const double run = 12.345678912345;             // 1234568 on the board
    Top(2, 1234567);
    assert(Ask("Map_Test", run) && fixture::asked == "Map_Test");
    Top(2, 1234568);
    assert(!Ask("Map_Test", run));                  // the same time: it still stands
    Top(2, 1300000);
    assert(!Ask("Map_Test", run));                  // not on the board yet, or taken off it
    Top(1, 1234567);
    assert(!Ask("Map_Test", run));                  // the run itself, rounded down
    Top(1, 1200000);
    assert(Ask("Map_Test", run));                   // the player's own better one
    assert(!fixture::warnings);
    // Nothing known: it is not called beaten.
    Top(2, 1);
    fixture::ok = false;
    assert(!Ask("Map_Test", run) && fixture::warnings == 1);
    fixture::ok = true;
    fixture::found = false;
    assert(!Ask("Map_Test", run) && fixture::warnings == 2);
    fixture::found = true;
    fixture::board.clear();
    assert(!Ask("Map_Test", run) && fixture::warnings == 3);
    Top(2, 1);
    fixture::asked.clear();
    assert(!Ask("", run) && !Ask("Map_Test", 0) && fixture::asked.empty());
    // While the game closes there are no frames.
    const auto from = steady_clock::now();
    assert(!Beaten("Map_Test", run, [] { return true; }) && steady_clock::now() - from < seconds(2));
    std::thread stopper([] {
        std::this_thread::sleep_for(milliseconds(50));
        recording::recordcheck::Stop();
    });
    assert(!Beaten("Map_Test", run, [] { return false; }) && steady_clock::now() - from < seconds(4));
    stopper.join();
    assert(!Beaten("Map_Test", run, [] { return false; }) && fixture::warnings == 3);
    std::puts("record_check_test: ok");
    return 0;
}
