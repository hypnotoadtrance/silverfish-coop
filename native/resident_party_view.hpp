#pragma once

#include <optional>
#include <cstdint>
#include <span>
#include <string_view>

namespace RC::Unreal { class AActor; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_resident_party_view
{
    enum class Seat { host, host_guest, guest };
    enum class State { standing, downed };

    // Borrowed for the synchronous game-thread call. The worker authenticates
    // the host-side guest through its live detached-save roster.
    struct Target
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *driver{}, *server_connection{};
        RC::Unreal::AActor* pawn{};
        RC::Unreal::UObject *controller{}, *save{}, *canonical_save{};
        std::string_view scope, visit, map;
        Seat seat{};
    };

    struct View
    {
        State state{};
        bool crouched{};
        double speed{}, jump_velocity{};
        double health{};
        bool revived{};
    };

    struct Result
    {
        std::optional<View> view;
        std::string_view reason;
    };

    Result project(const Target& target, State state, std::optional<double> health = {}, std::uint64_t injury = 0);
    bool downed(const Target& target);
    bool downed(RC::Unreal::UWorld* world, const RC::Unreal::AActor* pawn);
    inline constexpr std::size_t marker_limit = 4;
    struct Casualty { int player{}; std::uint64_t injury{}; };
    bool lease_guest_markers(const Target& viewer, std::span<const Casualty> players);
    void observe_markers(const session_observation::Snapshot& seat,
        std::span<RC::Unreal::AActor* const> admitted, std::string_view guest_visit = {});
    std::uint64_t observed_casualty(RC::Unreal::UWorld* world, const RC::Unreal::AActor* viewer,
        const RC::Unreal::AActor* target);
    bool visible_casualty_marker(RC::Unreal::UWorld* world, const RC::Unreal::AActor* viewer,
        const RC::Unreal::AActor* target);
    void show_revive_progress(RC::Unreal::UWorld* world, RC::Unreal::AActor* viewer,
        RC::Unreal::AActor* target, double progress);
    void clear_revive_progress();
    void maintain(RC::Unreal::UWorld* world, std::span<RC::Unreal::AActor* const> admitted);
    void clear(RC::Unreal::UWorld* world = nullptr);
    void uninstall_hooks();
}
