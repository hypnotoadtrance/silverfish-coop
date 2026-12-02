#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::shared_loot { struct EscrowOwner; }

namespace silverfish::stock_enemy_drops
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool track_observer_reward(RC::Unreal::UObject* observer, RC::Unreal::UObject* reward);
    bool verify_live_drop(std::uintptr_t host, std::uintptr_t actor, std::uint64_t sequence,
                          shared_loot::EscrowOwner& context, RC::Unreal::UObject*& drop);
    enum class OrdinaryOrigin { enemy, buried, reward };
    struct OrdinaryDrop { std::uint64_t sequence; OrdinaryOrigin origin; std::string_view body; };
    std::optional<OrdinaryDrop> observe_ordinary_drop(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* canonical);
    void consume_ordinary_drop(std::uint64_t sequence);
    inline constexpr std::string_view ordinary_drop_prefix = "stock:";
    struct OrdinaryProjection { RC::Unreal::UObject* actor{}; bool restore{}; };
    OrdinaryProjection project_ordinary_drop(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        std::string_view guid, std::string_view class_path);
    bool release_ordinary_drop(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, std::string_view guid);
    void retire_claimed_ordinary_drop(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, std::string_view guid);
    bool has_ordinary_drops();
    bool waiting_for_ordinary_adoption(RC::Unreal::UObject*);
    bool reserve_farmhouse_birth(RC::Unreal::UWorld*, RC::Unreal::UObject* source, RC::Unreal::UObject* canonical);
    bool pending_farmhouse_birth(RC::Unreal::UWorld*);
    bool match_buried_pickup(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        std::string_view guid, std::string_view class_path, std::string_view pickup_flag);
    void confirm_buried_pickup(RC::Unreal::UWorld*, std::string_view guid, std::string_view pickup_flag);
    void clear_ordinary_drops();
}
