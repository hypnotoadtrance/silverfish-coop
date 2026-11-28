#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { struct FFrame; class FName; class UObject; }
namespace silverfish::shared_loot { struct EscrowOwner; }

namespace silverfish::native_enemy_loot
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    bool count_save_passive(RC::Unreal::UObject* save, const RC::Unreal::FName& name, std::int32_t& count);
    bool count_save_passives(RC::Unreal::UObject* save, std::span<const RC::Unreal::FName> names,
                             std::span<std::int32_t> counts);
    std::string_view save_passive_source(RC::Unreal::UObject* save, const RC::Unreal::FName& name);
    void apply_stock_guest_bounty(RC::Unreal::FFrame& frame, RC::Unreal::FFrame& loot,
                                  RC::Unreal::UObject* npc, RC::Unreal::UObject* instance,
                                  const shared_loot::EscrowOwner& killer);
    bool verified_ammo_roll(std::uintptr_t bandit, std::uintptr_t ammo, shared_loot::EscrowOwner& owner,
                            RC::Unreal::UObject*& actor, bool consume);
    bool qualify_escrow_claimant(std::uintptr_t pawn, std::uintptr_t save, std::uintptr_t stock,
                                 shared_loot::EscrowOwner& owner);
}
