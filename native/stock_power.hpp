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
        std::uint64_t media_origin_ms{};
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
        bool linked_door{};
    };

    struct Result
    {
        std::optional<State> state;
        std::string_view reason;
        // Borrowed on this game-thread call only. The bridge retains weak references.
        RC::Unreal::UObject *pending_latch{}, *pending_door{};
    };

    Result confirm_latch(const Seat& seat, std::string_view actor, bool desired,
                         RC::Unreal::UObject* latch, RC::Unreal::UObject* door);

    bool uses_stock_interaction(RC::Unreal::UObject* actor, RC::Unreal::UFunction* function);
    // Capture before the stock dispatch so local execution cannot double-toggle.
    std::optional<bool> capture_press(const Seat& seat, RC::Unreal::UObject* component);
    RC::Unreal::UObject* capture_ignition(const Seat& seat, RC::Unreal::UObject* actor,
        RC::Unreal::UFunction* function, const void* parameters);
    RC::Unreal::UObject* lantern_focus(const Seat& seat, RC::Unreal::UObject* looked_at);
    std::optional<LocalOutcome> from_press(const Seat& seat, const native_interaction_input::ResidentPress& press);
    // A rejected observation stays eligible for a later scan. The last argument
    // marks an independent power device that left view because its owning level unloaded.
    void observe_host(const Seat& seat,
        const std::function<bool(std::string_view, const std::optional<State>&, bool retain_device)>& publish,
        const std::function<std::optional<State>(std::string_view)>& retained_power);
    void record_destroyed_lamp(RC::Unreal::AActor* actor);
    std::optional<State> read(const Seat& seat, std::string_view actor, std::string_view* reason = nullptr);
    bool media_filename(std::string_view filename);
    Result dispatch(const Seat& seat, RC::Unreal::UObject* guest_pawn,
                    RC::Unreal::UObject* guest_save, std::string_view actor, bool desired);
    enum class Projection { applied, deferred, unavailable };
    // Prepare returns whether to animate, or no value when the caller cannot admit the projection.
    // A persistent device passes a null streamed occurrence.
    constexpr std::uint64_t max_media_position_ms = 12 * 60 * 60 * 1000;
    Projection apply(const Seat& seat, std::string_view actor, const State& state, std::uint64_t version,
                     std::optional<std::uint64_t> media_position_ms,
                     const std::function<std::optional<bool>(RC::Unreal::UObject*)>& prepare);
    void maintain_guest(const Seat& seat);
    bool retire_presentation(const Seat& seat, std::string_view actor);
    void clear_scope();
}
