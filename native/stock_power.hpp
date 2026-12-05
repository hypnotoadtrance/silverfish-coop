#pragma once

#include "stock_door.hpp"

#include <functional>

namespace silverfish::native_interaction_input { struct ResidentPress; }
namespace RC::Unreal { class AActor; class UFunction; }

namespace silverfish::native_stock_power
{
    using Seat = native_stock_door::Seat;

    enum class LampCondition { none, intact, broken, removed };

    struct State
    {
        bool powered{};
        LampCondition lamp{};
        std::string media{};
        bool operator==(const State&) const = default;
    };

    struct LightPreview
    {
        std::string actor;
        State state;
        RC::Unreal::UObject* streamed_occurrence{};
    };

    struct LocalOutcome
    {
        std::string actor;
        State state;
        bool locally_applied{true};
        RC::Unreal::UObject* streamed_occurrence{};
        std::vector<LightPreview> lights;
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
    // A rejected observation stays eligible for a later scan.
    void observe_host(const Seat& seat,
        const std::function<bool(std::string_view, const std::optional<State>&)>& publish);
    void record_destroyed_lamp(RC::Unreal::AActor* actor);
    // A resolved persistent actor has no streamed occurrence. An unavailable target has no value.
    std::optional<RC::Unreal::UObject*> projection_target(const Seat& seat, std::string_view actor);
    std::optional<State> read(const Seat& seat, std::string_view actor, std::string_view* reason = nullptr);
    bool media_filename(std::string_view filename);
    Result dispatch(const Seat& seat, RC::Unreal::UObject* guest_pawn,
                    RC::Unreal::UObject* guest_save, std::string_view actor, bool desired);
    std::string_view apply(const Seat& seat, std::string_view actor, const State& state, bool play_motion,
                           std::uint64_t version);
    void maintain_guest(const Seat& seat);
    bool retire_presentation(const Seat& seat, std::string_view actor);
    void clear_scope();
}
