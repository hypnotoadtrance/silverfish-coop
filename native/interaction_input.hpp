#pragma once

#include "stock_door.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UObject;
    class UWorld;
    struct FFrame;
}

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_interaction_input
{
    // The snapshot and returned object pointers are borrowed on the game thread.
    struct ResidentPress
    {
        std::uint64_t sequence{};
        RC::Unreal::UObject* pawn{};
        RC::Unreal::UObject* component{};
        std::optional<bool> desired_power;
        std::optional<int> revive_player;
        bool placed_loose_pickup{};
        bool broker_station{};
        std::string_view broker_offer;
        bool host_crate{}, host_crate_published{}, host_vehicle_pry{}, guest_vehicle_pry{};
        bool nearby_pickup{};
        std::uint64_t revive_injury{};
    };
    bool configure_resident_interaction(const session_observation::Snapshot& snapshot);
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
    std::string_view probe_resident_revive_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* target);
    bool inject_resident_revive_fixture(RC::Unreal::UObject* pawn, bool pressed);
    std::string_view resident_revive_fixture_status(RC::Unreal::UObject* pawn);
#endif
    bool configure_resident_host_interaction(const session_observation::Snapshot& snapshot, std::string_view scope);
    std::optional<ResidentPress> peek_resident_interaction();
    std::optional<ResidentPress> peek_resident_interaction(std::uint64_t inspected_sequence);
    bool captured_resident_pickup(std::uint64_t sequence);
    std::optional<native_stock_door::Intent> captured_resident_door(std::uint64_t sequence);
    std::optional<std::uint64_t> reserve_resident_interaction_sequence();
    bool consume_resident_interaction(std::uint64_t sequence);
    bool record_resident_host_crate_press(RC::Unreal::UObject* pawn, RC::Unreal::UObject* box, RC::Unreal::FFrame* frame);
    bool record_resident_host_vehicle_pry(RC::Unreal::UObject* pawn, RC::Unreal::UObject* box);
    std::uint64_t resident_guest_interaction_generation(RC::Unreal::UObject* pawn);
    bool record_resident_guest_vehicle_pry(RC::Unreal::UObject* pawn, RC::Unreal::UObject* box, std::uint64_t generation);
    void mark_resident_host_crate_published(std::uint64_t sequence);

    enum class SewerInput { enter, response, offer };
    struct ResidentSewerPress
    {
        std::uint64_t sequence{};
        SewerInput kind{};
        int ordinal{};
    };
    std::optional<ResidentSewerPress> peek_resident_sewer(RC::Unreal::UObject* pawn);
    bool consume_resident_sewer(std::uint64_t sequence);
    // The stock renderer supplies its exact indexed choice widgets.
    bool bind_resident_sewer_menu(RC::Unreal::UObject* pawn, std::uint64_t trigger,
        RC::Unreal::UObject* menu, bool dialogue, std::span<RC::Unreal::UObject* const> choices);
    void clear_resident_interaction();
    bool resident_loose_pickup_active(RC::Unreal::UObject* pawn);
    bool resident_interaction_in_reach(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor,
        RC::Unreal::UObject* component);
    bool queue_resident_loose_pickup(RC::Unreal::UObject* pawn, RC::Unreal::UObject* component);
    std::string_view arm_resident_prop_movement(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor,
        RC::Unreal::UObject* root, std::string_view lease, std::int64_t duration_ms);
    void release_resident_prop_movement();
    struct ResidentActorMenu
    {
        RC::Unreal::UObject* menu{};
        RC::Unreal::UObject* actor{};
    };
    RC::Unreal::UObject* resident_stock_board_target(const ResidentPress& press);
    std::optional<ResidentActorMenu> resident_stock_board_menu(const session_observation::Snapshot& snapshot);
    std::optional<ResidentActorMenu> resident_stock_shop_menu(const session_observation::Snapshot& snapshot);

    bool has_current_host_press(RC::Unreal::UObject* pawn);
    RC::Unreal::UWorld* current_listen_world();
    bool consume_current_press(RC::Unreal::UObject* pawn);
    RC::Unreal::UObject* current_local_pawn(std::uintptr_t address);
    bool is_resident_pawn(RC::Unreal::UObject* pawn, bool host);
    RC::Unreal::UObject* current_guest_pawn(std::uintptr_t address);
    bool local_interaction_in_reach(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor, RC::Unreal::UObject* component);
    bool guest_interaction_in_reach(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor, RC::Unreal::UObject* component);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
