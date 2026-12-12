#pragma once

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class AActor;
    class UFunction;
    class UObject;
    class UWorld;
}

namespace silverfish::session_observation
{
    enum class Seat;
    struct Snapshot;
}

namespace silverfish::campaign_npc
{
    enum class StockDeathKind { character, drone, turret };
    struct StockDeath
    {
        RC::Unreal::UFunction* function{};
        StockDeathKind kind{};
    };

    bool is_authored_stock_character_npc(RC::Unreal::UObject* actor);
    bool is_spawned_stock_npc(RC::Unreal::UObject* actor);
    bool is_actor_in_visible_world(RC::Unreal::AActor* actor, RC::Unreal::UWorld* world);
    bool is_stock_npc_damage_function(const RC::Unreal::UFunction* function);
    StockDeath stock_npc_death(RC::Unreal::UObject* actor);
    void observe_resident_identities(const session_observation::Snapshot&, session_observation::Seat, std::string_view visit);
    void clear_resident_identities(RC::Unreal::UWorld* world = nullptr);
    std::string resident_npc_key(RC::Unreal::UWorld*, RC::Unreal::UObject* npc);
    RC::Unreal::AActor* resolve_resident_npc(RC::Unreal::UWorld*, std::string_view key);
    unsigned resident_corpse_number(RC::Unreal::UWorld*, RC::Unreal::UObject* npc);
    RC::Unreal::AActor* resolve_resident_corpse(RC::Unreal::UWorld*, unsigned number);
    bool offer_resident_melee(RC::Unreal::UWorld*, std::string_view visit, std::string_view identity,
        std::string_view clip, double rate, double blend_in, double blend_out);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
