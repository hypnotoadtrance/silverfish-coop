#pragma once

#include <chrono>
#include <cstdint>

namespace silverfish::fixture::stock_crate_input_timing
{
    struct Sample
    {
        std::uint64_t sequence{};
        std::int64_t submitted_us{}, dispatched_us{}, enqueued_us{};
    };

    // The stock fixture, early crate dispatch, and sample readback run on the game thread.
    inline thread_local Sample sample;

    inline std::int64_t now_us()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}
