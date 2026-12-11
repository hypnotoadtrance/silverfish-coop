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

namespace RC::Unreal { class AActor; class UClass; class UObject; class UWorld; struct FTransform; }
namespace silverfish::native_interaction_input { struct ResidentPress; }

namespace silverfish::native_actor_pose
{
    bool set_location_rotation(RC::Unreal::AActor* actor, const std::array<double, 3>& position,
                               const std::array<double, 3>& rotation);
}

namespace silverfish::native_actor_spawn
{
    using Initialize = bool(*)(RC::Unreal::AActor*, const void*);
    RC::Unreal::AActor* stock_deferred(RC::Unreal::UWorld*, RC::Unreal::UClass*, const RC::Unreal::FTransform&,
        Initialize, const void* context);
}

namespace silverfish::native_guest_drop_projection
{
    struct ResidentSeat
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *pawn{}, *save{};
        std::string_view session, visit, map, scope;
        bool host{};
    };

    struct ResidentItem
    {
        std::string_view id, class_path;
        std::array<double, 3> position{}, rotation{}, scale{1, 1, 1};
        int count{};
        bool moving{};
        bool held{};
        std::string_view local_actor;
        unsigned stock_reference{};
        std::optional<int> stock_ammo;
        std::uint64_t preview_press{};
    };

    struct ResidentProjection
    {
        // Identity and class borrow the corresponding input row.
        std::string_view id, class_path;
        std::string actor;
        std::uint64_t sequence{};
        std::string_view error;
    };

    struct ResidentFrame
    {
        std::string_view error;
        std::vector<ResidentProjection> items;
    };

    struct ResidentPickup
    {
        std::string epoch, id;
        std::uint64_t sequence{};
        bool heard{};
    };

    struct ResidentOwnedMotion
    {
        std::string id;
        std::array<double, 9> transform{};
        bool awake{};
        bool gone{};
        bool held{};
    };

    std::vector<ResidentOwnedMotion> resident_owned_motion(const ResidentSeat& seat);
    ResidentFrame apply_resident_frame(const ResidentSeat& seat, std::string_view epoch, std::span<const ResidentItem> items);
    bool resident_pickup_in_reach(RC::Unreal::UObject* pawn, RC::Unreal::UObject* component);
    std::optional<ResidentPickup> resident_pickup(const ResidentSeat& seat,
        const native_interaction_input::ResidentPress& press);
    bool resident_nearby_pickup_pending();
    std::optional<ResidentPickup> resident_nearby_pickup(const ResidentSeat& seat);
    bool consume_resident_nearby_pickup(const ResidentSeat& seat, std::uint64_t sequence);
    bool cancel_resident_pickup_preview(const ResidentSeat& seat, std::string_view epoch, std::string_view id,
        std::uint64_t sequence);
    bool retire_resident_item(const ResidentSeat& seat, std::string_view epoch, std::string_view id);
    void clear_resident_scope();
    bool qualifies_resident_original(RC::Unreal::AActor* actor, RC::Unreal::UWorld* world);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    bool owns_actor(RC::Unreal::UObject* actor);
    std::vector<RC::Unreal::UObject*> visible_nearby_actors(RC::Unreal::UObject* pawn,
                                                           std::span<RC::Unreal::UObject* const> shown);
    std::optional<int> nearby_ammo_count(RC::Unreal::UObject* actor, RC::Unreal::UObject* pawn);
    bool queue_nearby_pickup(RC::Unreal::UObject* actor, RC::Unreal::UObject* pawn);
}
