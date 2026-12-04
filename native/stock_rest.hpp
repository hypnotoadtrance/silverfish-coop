#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::session_observation
{
    enum class Seat;
    struct Snapshot;
    struct HostRoster;
}

namespace silverfish::native_host_resume { struct OrdinaryObservation; }
namespace silverfish::native_host_travel { struct Arrival; }
namespace silverfish::native_resident_party_view { struct Target; }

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

    struct RecoveryRules
    {
        bool extraction{}, drop_bone_pile{}, lose_slot_per_death{};
        int keep_slots{};
        bool operator==(const RecoveryRules&) const = default;

        RecoveryRules after_wipe() const
        {
            auto result = *this;
            if (extraction && lose_slot_per_death && keep_slots > 0) --result.keep_slots;
            return result;
        }
    };

    bool settle_wipe_retention(const native_resident_party_view::Target&, const RecoveryRules&, bool inspect_only = false);

    struct RecoveryRoute
    {
        std::string source, destination, bed;
        bool default_start{};
        RecoveryRules rules;
        bool operator==(const RecoveryRoute&) const = default;
    };

    struct RecoveryAnchor
    {
        std::string map, bed, actor, placement;
        std::array<double, 3> position{}, rotation{};
        RecoveryRules rules;
        bool operator==(const RecoveryAnchor&) const = default;
    };

    struct RecoveryMember { std::string_view character, pawn; };

    struct RecoveryPlacement
    {
        std::string character, pawn;
        std::array<double, 3> position{};
        double health{};
    };

    struct RecoveryResult
    {
        Outcome outcome{Outcome::refused};
        std::string_view reason;
        std::vector<RecoveryPlacement> placements;
    };

    struct RecoveryDeparture
    {
        Outcome outcome{Outcome::refused};
        std::string_view reason;
        double health{};
    };

    // Read the canonical saved route before travel. No destination actors need to be loaded.
    std::optional<RecoveryRoute> inspect_recovery_route(const native_host_resume::OrdinaryObservation&,
        std::string_view* diagnostic = nullptr);
    struct SavedRestRoute
    {
        std::string source, destination, bed;
        bool operator==(const SavedRestRoute&) const = default;
    };
    std::optional<SavedRestRoute> inspect_saved_rest(const native_host_resume::OrdinaryObservation&,
        std::string_view& diagnostic);
    std::optional<native_host_travel::Arrival> warp_saved_rest(const session_observation::HostRoster&,
        RC::Unreal::UObject* canonical, const SavedRestRoute&, bool inspect_only, std::string_view& diagnostic,
        bool allow_fallback = false);
    inline constexpr std::array<std::uint8_t, 4> green_factions{2, 8, 4, 5};
    std::optional<std::array<std::uint8_t, green_factions.size()>> inspect_green_reputation(
        const native_host_resume::OrdinaryObservation&);
    bool supports_cube_arrival(std::string_view kind, std::string_view destination);
    std::optional<native_host_travel::Arrival> warp_cube_arrival(const session_observation::HostRoster&,
        RC::Unreal::UObject* canonical, std::string_view kind, bool inspect_only, std::string_view& diagnostic);
    // Resolve the saved arrival in the real destination world and recheck the canonical route.
    std::optional<RecoveryAnchor> resolve_recovery_arrival(const session_observation::HostRoster&,
        RC::Unreal::UObject* canonical, const RecoveryRoute&, std::string_view* diagnostic = nullptr,
        bool allow_fallback = false);
    std::optional<native_host_travel::Arrival> place_recovery_arrival(const session_observation::HostRoster&,
        RC::Unreal::UObject* canonical, const RecoveryRoute&, std::string_view* diagnostic = nullptr,
        RecoveryAnchor* resolved = nullptr, bool allow_fallback = false);

    // Inspect the same-map stock rest point before settling wipe choices.
    std::optional<RecoveryAnchor> inspect_recovery(const native_host_resume::OrdinaryObservation&,
        std::string_view* diagnostic = nullptr);
    // The host has settled stock inventory for the exact admitted wipe participants.
    RecoveryResult recover_same_map(const native_host_resume::OrdinaryObservation&, const RecoveryAnchor&,
        std::span<const RecoveryMember>, bool inspect_only = false);
    // The caller verifies the authenticated wipe receipt and the guest's local visit.
    RecoveryResult recover_local(const native_resident_party_view::Target&, const RecoveryAnchor&,
        const RecoveryPlacement&, bool inspect_only = false);
    RecoveryResult recover_settled_guest(const native_resident_party_view::Target&, const RecoveryAnchor&,
        const RecoveryPlacement&);
    // Clear source holds and restore vitals before normal travel captures the downed seat's save.
    RecoveryDeparture prepare_recovery_departure(const native_resident_party_view::Target&, bool inspect_only = false);
    // Apply the authenticated placement to the fresh pawn after a cross-map return.
    RecoveryResult recover_arrived_local(const native_resident_party_view::Target&, const RecoveryRoute&,
        const RecoveryAnchor&, const RecoveryPlacement&, bool inspect_only = false);
    RecoveryResult recover_arrived_host_guest(const native_resident_party_view::Target&, const RecoveryRoute&,
        const RecoveryAnchor&, const RecoveryPlacement&, bool inspect_only = false);
}
