#pragma once

#include "stock_alert.hpp"
#include "stock_cash.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/World.hpp>

#include <chrono>
#include <deque>
#include <string>
#include <string_view>

namespace silverfish::resident_cash_popup
{
    using Clock = std::chrono::steady_clock;
    namespace U = RC::Unreal;

    class Queue
    {
        U::FWeakObjectPtr world_, pawn_, widget_;
        std::string visit_;
        std::deque<int> pending_;
        std::deque<std::string> seen_;
        Clock::time_point next_check_{};

    public:
        void clear()
        {
            stock_alert::remove(widget_.Get());
            *this = {};
        }

        bool enqueue(U::UWorld* world, U::UObject* pawn, std::string_view visit,
            std::string_view operation, std::basic_string_view<U::TCHAR> class_path, int amount)
        {
            if (!stock_cash::profile(class_path, amount)) return false;
            if (world_.Get() != world || pawn_.Get() != pawn || visit_ != visit)
            {
                clear();
                world_ = world;
                pawn_ = pawn;
                visit_ = visit;
            }
            if (std::ranges::find(seen_, operation) != seen_.end()) return true;
            if (pending_.size() >= 16) return false;
            pending_.push_back(amount);
            seen_.emplace_back(operation);
            if (seen_.size() > 64) seen_.pop_front();
            return true;
        }

        void advance(U::UWorld* world, U::UObject* pawn, std::string_view visit)
        {
            if (!world_.Get() && pending_.empty()) return;
            if (world_.Get() != world || pawn_.Get() != pawn || visit_ != visit ||
                !weather_reflection::live_actor(pawn, world))
            {
                clear();
                return;
            }
            const auto now = Clock::now();
            if (pending_.empty() || now < next_check_) return;
            next_check_ = now + std::chrono::milliseconds{250};
            if (stock_alert::visible(widget_.Get())) return;
            const auto message = RC::StringType{STR("Received $")} +
                RC::to_generic_string(std::to_string(pending_.front())) + STR("!");
            if (auto* rendered = stock_alert::show(pawn, message.c_str()))
            {
                widget_ = rendered;
                pending_.pop_front();
            }
        }
    };
}
