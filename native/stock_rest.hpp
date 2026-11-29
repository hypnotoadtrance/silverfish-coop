#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::session_observation
{
    enum class Seat;
    struct Snapshot;
}

namespace silverfish::native_host_resume { struct OrdinaryObservation; }

namespace silverfish::native_stock_rest
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();

    struct Selection
    {
        std::uint64_t sequence{};
        std::string map, pawn, actor;
        int hours{};
        bool insomnia{};
    };

    enum class Outcome { refused, inspected, applied, unverified };
    struct Rest
    {
        std::string map, pawn, actor, bed, level;
        bool eligible{}, insomnia{};
        std::string_view reason;
        int points{};
        double distance{}, range{};
        std::array<double, 3> location{};
        int hours{};
        double before{}, after{};
        std::string_view ping;
    };

    struct Result
    {
        Outcome outcome{Outcome::refused};
        std::string_view reason;
        std::optional<Rest> rest;
    };

    // Calls use the exact current game-thread owner. The observer only arms the stock hook.
    void observe_ordinary(const session_observation::Snapshot&, session_observation::Seat, std::string_view save_scope);
    struct GuestVeto
    {
        std::uint64_t count{};
        std::string_view status;
    };
    std::optional<GuestVeto> ordinary_guest_veto(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
                                                 RC::Unreal::UObject* bed);
    struct HostSelectionStatus
    {
        bool armed{}, lease_fresh{}, pending{}, request_fresh{}, insomnia{};
        int hours{};
        std::string_view decision, guard_decision;
    };
    std::optional<HostSelectionStatus> ordinary_host_selection_status(
        RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* bed);
    bool set_ordinary_host_fixture_menu_guard(
        RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* bed, bool arm);
    std::optional<Selection> take_ordinary_selection(const native_host_resume::OrdinaryObservation&);
    Result inspect_ordinary(const native_host_resume::OrdinaryObservation&, std::string_view actor);
    Result apply_ordinary(const native_host_resume::OrdinaryObservation&, std::string_view actor,
                          std::uint64_t sequence, int hours, bool insomnia);
}
