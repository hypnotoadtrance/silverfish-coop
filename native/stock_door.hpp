#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace RC::Unreal { class UObject; class UFunction; class UWorld; }

namespace silverfish::native_stock_door
{
    // All pointers are borrowed from the caller's exact game-thread resident seat.
    struct Seat
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *driver{}, *server{}, *controller{}, *pawn{}, *save{};
    };

    struct Intent
    {
        std::string actor;
        bool open{};
    };

    struct Outcome
    {
        bool locked{}, broken{}, open{};
        std::array<double, 3> rotation{}, location{}, panel_location{}, knob_location{};
        std::uint8_t collision{};
    };

    inline constexpr std::size_t max_observed_doors = 240;

    enum class Stage { refused, pending, settled };
    struct Dispatch
    {
        Stage stage{Stage::refused};
        std::string_view reason;
        std::optional<Outcome> current, goal;
    };

    bool qualified_seat(const Seat& seat);
    bool observe_component_motion();
    std::optional<Outcome> animate_owned_component(RC::Unreal::UObject* actor, RC::Unreal::UObject* component,
        const wchar_t* destination, float seconds);
    std::optional<bool> owned_component_arrived(RC::Unreal::UObject* actor, RC::Unreal::UObject* component,
        const Outcome& goal);
    bool qualified_guest(const Seat& seat, RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached_save);

    // The input owner supplies the exact component captured by the stock press.
    std::optional<Intent> from_press(const Seat& seat, RC::Unreal::UObject* knob);
    bool guest_stock_callback(const Seat& seat, RC::Unreal::UObject* actor, RC::Unreal::UFunction* function,
        const void* args);
    void preview_guest(const Seat& seat, RC::Unreal::UObject* knob, const Intent& intent, std::uint64_t sequence);
    void maintain_guest_previews(const Seat& seat);
    void cancel_guest_preview(const Seat& seat, std::uint64_t sequence, std::string_view actor);
    // Report settled stock motions and retry earlier observations as the cache frees room.
    void observe_host(const Seat& seat, std::size_t available,
        const std::function<bool(std::string_view, RC::Unreal::UObject*, const Outcome&)>& publish);
    bool streamed_actor_visible(const Seat& seat, RC::Unreal::UObject* actor);
    std::optional<Outcome> read(const Seat& seat, std::string_view actor, std::string_view* diagnostic = nullptr,
        RC::Unreal::UObject** occurrence = nullptr);
    std::optional<std::array<Outcome, 2>> streamed_endpoints(const Seat& seat, RC::Unreal::UObject* actor,
        const Outcome& current);
    bool unlocked_hinge(RC::Unreal::UObject* actor);
    std::optional<Outcome> restore_streamed_hinge(const Seat& seat, std::string_view actor,
        const Outcome& expected, RC::Unreal::UObject*& occurrence);
    Dispatch dispatch(const Seat& seat, RC::Unreal::UObject* guest_pawn,
        RC::Unreal::UObject* exact_detached_save, std::string_view actor, bool open);
    std::optional<Outcome> settled(const Seat& seat, std::string_view actor, bool open);
    std::string_view apply(const Seat& seat, std::string_view actor, const Outcome& expected, bool animate);
    void clear_scope();
    void shutdown();
}
