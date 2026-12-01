#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <utility>

namespace silverfish::local_bridge
{
    // All operations use the input FIFO's mutex. The waiter releases it while sleeping.
    class ResidentCrateInputWake
    {
    public:
        enum class Seat { guest, host };
        // Return masks are read by LocalBridge.resident_crate_input_wake.
        // The original single notification is 1.
        enum Channel : int { crate = 2, stock = 4, combat = 8, presentation = 16 };

        std::uint64_t start(Seat seat)
        {
            if (token_) return 0;
            seat_ = seat;
            if (!++last_token_) ++last_token_;
            revision_ = 0;
            pending_ = 0;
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
            if (token_) signal(channel_for(record));
        }

        void published_weapon_cue()
        {
            signal(presentation);
        }

        int wait(std::unique_lock<std::mutex>& lock, std::uint64_t token, std::uint64_t& cursor,
                 std::chrono::milliseconds timeout)
        {
            if (!token) return -1;
            if (!changed_.wait_for(lock, timeout, [&] { return token != token_ || cursor != revision_; })) return 0;
            if (token != token_) return -1;
            cursor = revision_;
            return std::exchange(pending_, 0);
        }

    private:
        void signal(int channel)
        {
            if (!token_ || !channel) return;
            pending_ |= channel;
            ++revision_;
            changed_.notify_one();
        }

        int channel_for(std::string_view record) const
        {
            if (seat_ == Seat::host)
                return record.starts_with("native-resident-crate-host\t") ||
                    record.starts_with("native-resident-placed-pickup-host\t") ? crate : 0;
            if (record.starts_with("native-resident-crate-press\t") ||
                record.starts_with("native-resident-lockpick-input\t")) return crate;
            if (record.starts_with("native-resident-world-loot-press\t") ||
                record.starts_with("native-resident-placed-pickup-guest\t") ||
                record.starts_with("native-stock-door-press\t") ||
                record.starts_with("native-resident-stock-switch-press\t") ||
                record.starts_with("native-resident-ladder-input\t") ||
                record.starts_with("native-resident-broker-guest\t") ||
                record.starts_with("native-resident-broker-offer-input\t") ||
                record.starts_with("native-resident-inventory-drop-guest\t")) return stock;
            if (record.starts_with("native-guest-reload-intent\t") ||
                record.starts_with("native-resident-weapon-reload-result\t") ||
                record.starts_with("native-resident-weapon-shot\t") ||
                record.starts_with("native-resident-weapon-contact\t") ||
                record.starts_with("native-resident-melee-contact\t") ||
                record.starts_with("native-resident-dig-contact\t")) return combat;
            return 0;
        }

        std::condition_variable changed_;
        int pending_{};
        Seat seat_{Seat::guest};
        std::uint64_t last_token_{}, token_{}, revision_{};
    };
}
