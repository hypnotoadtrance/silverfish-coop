#include "../../native/resident_crate_input_wake.hpp"

#include <cassert>
#include <future>
#include <thread>

int main()
{
    using namespace std::chrono_literals;
    silverfish::local_bridge::ResidentCrateInputWake wake;
    using Seat = decltype(wake)::Seat;
    std::mutex mutex;
    std::uint64_t token{}, cursor{};
    {
        std::unique_lock lock(mutex);
        token = wake.start(Seat::guest);
        assert(token && !wake.start(Seat::host));
        wake.published("native-stock-door-press\t1");
        assert(wake.wait(lock, token, cursor, 0ms) == 0);
        wake.published("native-resident-crate-press\t1");
        wake.published("native-resident-crate-press\t2\nnative-loot-outcome-reply\t2");
        assert(wake.wait(lock, token, cursor, 0ms) == 1 && cursor == 2);
        wake.published("native-resident-world-loot-host\t3");
        assert(wake.wait(lock, token, cursor, 0ms) == 0);
        wake.published("native-resident-world-loot-press\t3");
        wake.published("native-resident-placed-pickup-guest\t4");
        assert(wake.wait(lock, token, cursor, 0ms) == 1 && cursor == 4);
        wake.published("native-resident-lockpick-input\t5");
        assert(wake.wait(lock, token, cursor, 0ms) == 1 && cursor == 5);
        assert(wake.wait(lock, token, cursor, 0ms) == 0);
    }

    std::promise<void> blocked;
    std::jthread waiter([&] {
        std::unique_lock lock(mutex);
        blocked.set_value();
        assert(wake.wait(lock, token, cursor, 2s) == 1 && cursor == 6);
    });
    blocked.get_future().wait();
    {
        std::lock_guard lock(mutex);
        wake.published("native-guest-reload-intent\t6");
    }
    waiter.join();

    std::promise<void> waiting_to_detach;
    std::jthread old_waiter([&] {
        std::unique_lock lock(mutex);
        waiting_to_detach.set_value();
        assert(wake.wait(lock, token, cursor, 2s) == -1);
    });
    waiting_to_detach.get_future().wait();
    {
        std::unique_lock lock(mutex);
        wake.detach();
        const auto replacement = wake.start(Seat::host);
        assert(replacement && replacement != token);
        wake.retire(token);
        wake.published("native-resident-crate-press\t1");
        wake.published("native-resident-placed-pickup-guest\t2");
        wake.published("native-guest-reload-intent\t3");
        std::uint64_t next{};
        assert(wake.wait(lock, replacement, next, 0ms) == 0 && next == 0);
        wake.published("native-resident-crate-host\t3");
        wake.published("native-resident-placed-pickup-host\t4");
        assert(wake.wait(lock, replacement, next, 0ms) == 1 && next == 2);
        wake.retire(replacement);
        assert(wake.wait(lock, replacement, next, 0ms) == -1);
    }
    old_waiter.join();
}
