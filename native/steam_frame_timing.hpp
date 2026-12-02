#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

namespace silverfish::steam_frame_timing
{
    using Clock = std::chrono::steady_clock;

    // This layout is shared with the embedded worker's ctypes reader.
    struct Sample
    {
        std::uint64_t frames{}, total_us{}, over_33_ms{}, over_50_ms{}, missed{};
        std::uint64_t longest_us{}, longest_dispatch_us{}, longest_engine_us{}, longest_title_us{};
        std::uint64_t longest_phases_available{};
    };
    static_assert(sizeof(Sample) == 10 * sizeof(std::uint64_t));

    // Inclusive upper bounds in microseconds. Intervals above the last bound
    // go in the overflow bucket. Keep this in sync with the report reader.
    inline constexpr std::array<std::uint64_t, 18> interval_upper_us{
        2500, 4167, 5556, 6945, 8334, 10000, 11112, 13334, 16667,
        20000, 25000, 33333, 41667, 50000, 66667, 100000, 200000, 500000,
    };

    struct SampleWithHistogram
    {
        Sample timing;
        std::array<std::uint64_t, interval_upper_us.size() + 1> interval_counts{};
    };
    static_assert(sizeof(SampleWithHistogram) ==
                  sizeof(Sample) + (interval_upper_us.size() + 1) * sizeof(std::uint64_t));

    class Collector
    {
        using Time = Clock::time_point;
        struct Tick
        {
            std::uint64_t session{};
            Time begin{}, dispatched{}, post{}, end{};
        };

        Tick tick_;
        std::atomic<std::uint64_t> session_{};
        std::atomic<std::uint64_t> missed_{};
        std::mutex mutex_;
        SampleWithHistogram sample_;

        static std::uint64_t elapsed(Time from, Time to)
        {
            return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
        }

        void record(std::uint64_t session, Time next)
        {
            if (tick_.session != session || next <= tick_.begin) return;
            const std::unique_lock lock(mutex_, std::try_to_lock);
            if (!lock)
            {
                if (session_.load(std::memory_order_relaxed) == session)
                    missed_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (session_.load(std::memory_order_relaxed) != session) return;
            const auto interval = elapsed(tick_.begin, next);
            const auto bucket = std::lower_bound(interval_upper_us.begin(), interval_upper_us.end(), interval);
            ++sample_.interval_counts[bucket - interval_upper_us.begin()];
            auto& timing = sample_.timing;
            ++timing.frames;
            timing.total_us += interval;
            timing.over_33_ms += interval >= 33334;
            timing.over_50_ms += interval >= 50000;
            if (interval <= timing.longest_us) return;
            timing.longest_us = interval;
            const bool complete = tick_.dispatched >= tick_.begin && tick_.post >= tick_.dispatched &&
                                  tick_.end >= tick_.post && tick_.end <= next;
            timing.longest_phases_available = complete;
            timing.longest_dispatch_us = complete ? elapsed(tick_.begin, tick_.dispatched) : 0;
            timing.longest_engine_us = complete ? elapsed(tick_.dispatched, tick_.post) : 0;
            timing.longest_title_us = complete ? elapsed(tick_.post, tick_.end) : 0;
        }

    public:
        void enable(bool enabled)
        {
            const std::lock_guard lock(mutex_);
            const auto next = (session_.load(std::memory_order_relaxed) & ~std::uint64_t{1}) + 2;
            session_.store(next | static_cast<std::uint64_t>(enabled), std::memory_order_release);
            sample_ = {};
            missed_.store(0, std::memory_order_relaxed);
        }

        bool begin_dispatch()
        {
            const auto session = session_.load(std::memory_order_acquire);
            if (!(session & 1)) return false;
            const auto now = Clock::now();
            record(session, now);
            tick_ = {session, now};
            return true;
        }

        void end_dispatch() { tick_.dispatched = Clock::now(); }

        bool begin_title()
        {
            if (!(tick_.session & 1) || tick_.session != session_.load(std::memory_order_acquire)) return false;
            tick_.post = Clock::now();
            return true;
        }

        void end_title() { tick_.end = Clock::now(); }

        SampleWithHistogram take()
        {
            const std::lock_guard lock(mutex_);
            auto taken = std::exchange(sample_, SampleWithHistogram{});
            taken.timing.missed = missed_.exchange(0, std::memory_order_relaxed);
            return taken;
        }
    };

    inline Collector collector;
}
