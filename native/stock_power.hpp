#pragma once

#include "stock_door.hpp"

namespace silverfish::native_interaction_input { struct ResidentPress; }
namespace RC::Unreal { class UFunction; }

namespace silverfish::native_stock_power
{
    using Seat = native_stock_door::Seat;

    enum class LampCondition { none, intact, broken, removed };

    struct State
    {
        bool powered{};
        LampCondition lamp{};
        bool operator==(const State&) const = default;
    };

    struct LocalOutcome
    {
        std::string actor;
        State state;
        bool locally_applied{true};
    };

    struct Result
    {
        std::optional<State> state;
        std::string_view reason;
    };

    // Capture before the stock dispatch so local execution cannot double-toggle.
    std::optional<bool> capture_press(const Seat& seat, RC::Unreal::UObject* component);
    RC::Unreal::UObject* capture_ignition(const Seat& seat, RC::Unreal::UObject* actor,
        RC::Unreal::UFunction* function, const void* parameters);
    RC::Unreal::UObject* lantern_focus(const Seat& seat, RC::Unreal::UObject* looked_at);
    std::optional<LocalOutcome> from_press(const Seat& seat, const native_interaction_input::ResidentPress& press);
    std::vector<LocalOutcome> observe_host(const Seat& seat);
    std::optional<State> read(const Seat& seat, std::string_view actor, std::string_view* reason = nullptr);
    Result dispatch(const Seat& seat, RC::Unreal::UObject* guest_pawn,
                    RC::Unreal::UObject* guest_save, std::string_view actor, bool desired);
    std::string_view apply(const Seat& seat, std::string_view actor, State state);
    void clear_scope();
}
