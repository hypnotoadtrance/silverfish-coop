#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class FName; class FStructProperty; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_death
{
    bool friendly_fire_pair(RC::Unreal::UObject* attacker, RC::Unreal::UObject* target);
}

namespace silverfish::native_guest_melee
{
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void uninstall_hooks();
    bool ordinary_world(RC::Unreal::UWorld* world);
    bool ordinary_weapon(RC::Unreal::UObject* weapon);
    std::string player_contact_identity(RC::Unreal::UObject* pawn);
    RC::Unreal::UObject* player_contact_target(std::string_view identity, RC::Unreal::UWorld* world);
    RC::Unreal::UObject* player_contact_capsule(RC::Unreal::UObject* pawn);
    bool present_local_input(RC::Unreal::UObject* pawn, RC::Unreal::UObject* weapon, bool down,
                             std::string_view guid = {});
    RC::Unreal::UObject* fixture_first_combo_contact(RC::Unreal::UObject* pawn, RC::Unreal::UObject* weapon);

    struct MeleeContact
    {
        std::string identity, component;
        std::array<double, 3> offset{}, direction{};
        std::array<double, 11> damage{};
        double knockback{};
        bool breach{};
        // An empty name is a stock hit with no bone. Legacy Lua reports omit it.
        std::optional<std::string> bone;
    };

    bool valid_contact_bone(std::string_view bone);
    bool resolve_contact_bone(RC::Unreal::UObject* mesh, std::string_view bone, RC::Unreal::FName& resolved);
    bool build_stock_contact_hit(RC::Unreal::UObject* target, RC::Unreal::UObject* component,
        const std::array<double, 3>& point, const std::array<double, 3>& direction,
        RC::Unreal::FStructProperty* result, void* destination);

    struct ResidentContact
    {
        std::uint64_t sequence{};
        std::string guid;
        MeleeContact contact;
    };

    struct MeleeContactResult
    {
        std::string_view status;
        double before{}, after{}, damage{};
        bool lethal{}, applied{};
    };

    // The bridge calls these on the game thread. Pop only after enqueuing the report.
    std::optional<ResidentContact> observe_ordinary_contact(const session_observation::Snapshot& snapshot);
    void consume_ordinary_contact(std::uint64_t sequence);
    void retire_ordinary_contacts();
#ifdef SILVERFISH_PRIVATE_STOCK_MELEE_IDENTITY
    bool hold_fixture_npc_identity(RC::Unreal::UObject* target);
    bool release_fixture_npc_identity(RC::Unreal::UObject* target, bool require_contact = true);
#endif
    // The caller authenticates the visit and owns operation deduplication.
    MeleeContactResult apply_ordinary_contact(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        RC::Unreal::UObject* canonical, std::string_view guid, const MeleeContact& contact);

    struct StockCameraPose
    {
        std::array<double, 3> rotation{};
        std::optional<std::array<double, 3>> location;
    };

    bool apply_stock_camera_pose(RC::Unreal::UObject* camera, RC::Unreal::UObject* controller,
                                 const std::optional<StockCameraPose>& pose, StockCameraPose& previous);
    bool restore_stock_camera_pose(RC::Unreal::UObject* camera, const StockCameraPose& previous);
}
