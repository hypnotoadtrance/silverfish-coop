#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <Unreal/FWeakObjectPtr.hpp>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UPendingNetGame; class UWorld; }
namespace silverfish::native_title_entry { struct Input; }
namespace silverfish::session_observation { struct HostRoster; }

namespace silverfish::native_host_travel
{
    struct GuestConnection
    {
        RC::Unreal::UObject *driver{}, *server{};
    };
    struct Arrival
    {
        std::string actor, placement;
        std::array<double, 3> position;
    };
    struct StockMarker
    {
        RC::Unreal::FWeakObjectPtr actor, anchor;
        std::array<double, 3> position, rotation;
        std::string name;
        std::string_view placement;
        bool exact_host_anchor{};
    };

    class Prepared
    {
        enum class Kind { host, host_travel, guest, host_return, guest_return, pending_guest_return };
        Prepared(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
                 RC::Unreal::UObject* statics, RC::Unreal::UObject* function, std::string_view destination,
                 Kind kind, RC::Unreal::UObject* driver = nullptr, RC::Unreal::UObject* server = nullptr);

        RC::Unreal::FWeakObjectPtr world_, controller_, statics_, function_;
        RC::Unreal::FWeakObjectPtr driver_, server_;
        std::wstring destination_;
        Kind kind_;

        friend std::optional<Prepared> prepare(const native_title_entry::Input&, std::string_view);
        friend std::optional<Prepared> prepare_host_travel(RC::Unreal::UWorld*, RC::Unreal::UObject*,
                                                           RC::Unreal::UObject*, std::string_view);
        friend std::optional<Prepared> prepare_guest(const native_title_entry::Input&, std::uint16_t);
        friend std::optional<Prepared> prepare_pending_guest_return(const native_title_entry::Input&);
        friend std::optional<Prepared> prepare_return(RC::Unreal::UWorld*, RC::Unreal::UObject*);
        friend std::optional<Prepared> prepare_guest_return(RC::Unreal::UWorld*, RC::Unreal::UObject*, const GuestConnection&);
        friend bool request(const Prepared&);
    };

    // The caller qualifies the destination and owns the listener and save scope.
    std::optional<Prepared> prepare(const native_title_entry::Input& input, std::string_view map);
    std::optional<Prepared> prepare_host_travel(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
                                                RC::Unreal::UObject* driver, std::string_view map);
    std::optional<Prepared> prepare_guest(const native_title_entry::Input& input, std::uint16_t loopback_port);
    std::optional<Prepared> prepare_pending_guest_return(const native_title_entry::Input& input);
    std::optional<Prepared> prepare_return(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller);
    std::optional<Prepared> prepare_guest_return(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
                                                 const GuestConnection& expected);
    // The result is valid for the current game-thread observation.
    std::optional<GuestConnection> observe_pending_guest(RC::Unreal::UPendingNetGame* pending);
    // Success means stock OpenLevel was called. Observe the new world separately.
    bool request(const Prepared& prepared);
    std::optional<Arrival> place_overlap_arrival(const session_observation::HostRoster& roster,
        std::string_view tag, bool allow_stock_spawn, std::string_view& diagnostic);
    std::optional<Arrival> place_door_arrival(const session_observation::HostRoster& roster,
        std::string_view tag, std::string_view door, std::string_view& diagnostic);
    std::optional<Arrival> place_discovered_door_arrival(const session_observation::HostRoster& roster,
        std::string_view tag, bool allow_stock_spawn, std::string_view& diagnostic);
    bool place_returning_guest(const session_observation::HostRoster& roster, const Arrival& arrival,
        std::string_view pawn, std::string_view& diagnostic);
    bool place_joining_guest(const session_observation::HostRoster& roster, std::string_view pawn,
        std::string_view& diagnostic);
    // The caller authenticates the committed roster and canonical save.
    // Inspect qualifies the same live roster and exact stock marker without moving anyone.
    std::optional<Arrival> warp_entrance_party(const session_observation::HostRoster& roster, std::string_view tag,
        bool inspect_only, std::string_view& diagnostic);
    std::optional<Arrival> warp_stock_party(const session_observation::HostRoster&, const StockMarker&,
        bool inspect_only, std::string_view& diagnostic);
    // The caller qualifies the persisted Matrix pose for this exact map and trip.
    std::optional<Arrival> warp_matrix_party(const session_observation::HostRoster&,
        const std::array<double, 3>& position, const std::array<double, 3>& rotation,
        bool inspect_only, std::string_view& diagnostic);
    std::optional<StockMarker> resolve_player_start(const session_observation::HostRoster&,
        std::string_view name, std::string_view& diagnostic);
    std::optional<Arrival> place_player_start_arrival(const session_observation::HostRoster& roster,
        std::string_view name, std::string_view& diagnostic);
    // The caller verifies its private save and ownership of the outgoing connection.
    bool request_guest_source_title(RC::Unreal::UWorld* world, RC::Unreal::UObject* instance);
    bool request_local_title(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
