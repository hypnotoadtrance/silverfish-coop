#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace silverfish::local_bridge
{
    // All operations use the input FIFO's mutex. The waiter releases it while sleeping.
    class ResidentCrateInputWake
    {
    public:
        enum class Seat { guest, host };

        std::uint64_t start(Seat seat)
        {
            if (token_) return 0;
            seat_ = seat;
            if (!++last_token_) ++last_token_;
            revision_ = 0;
            return token_ = last_token_;
        }

        void retire(std::uint64_t token)
        {
            if (!token || token != token_) return;
            token_ = 0;
            changed_.notify_all();
        }

        void detach()
        {
            retire(token_);
        }

        void published(std::string_view record)
        {
            if (!token_) return;
            const bool relevant = seat_ == Seat::host
                ? record.starts_with("native-resident-crate-host\t") ||
                  record.starts_with("native-resident-placed-pickup-host\t")
                : record.starts_with("native-resident-crate-press\t") ||
                  record.starts_with("native-resident-lockpick-input\t") ||
                  record.starts_with("native-resident-world-loot-press\t") ||
                  record.starts_with("native-resident-placed-pickup-guest\t") ||
                  record.starts_with("native-guest-reload-intent\t") ||
                  record.starts_with("native-resident-weapon-reload-result\t");
            if (!relevant) return;
            ++revision_;
            changed_.notify_one();
        }

        int wait(std::unique_lock<std::mutex>& lock, std::uint64_t token, std::uint64_t& cursor,
                 std::chrono::milliseconds timeout)
        {
            if (!token) return -1;
            if (!changed_.wait_for(lock, timeout, [&] { return token != token_ || cursor != revision_; })) return 0;
            if (token != token_) return -1;
            cursor = revision_;
            return 1;
        }

    private:
        std::condition_variable changed_;
        Seat seat_{Seat::guest};
        std::uint64_t last_token_{}, token_{}, revision_{};
    };
}
