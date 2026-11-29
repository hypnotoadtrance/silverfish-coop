#pragma once

#include "loot_escrow.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UClass; class UFunction; }
namespace silverfish::session_observation { struct Snapshot; enum class Seat; }

namespace silverfish::resident_critter
{
    struct Pickup
    {
        RC::Unreal::UObject* actor{};
        std::string source;
        std::string_view item;
    };

    // Use the admitted ordinary visit's exact net driver and local pawn.
    void observe(const session_observation::Snapshot& snapshot, session_observation::Seat seat);
    void clear();
    void uninstall_hooks();
    bool stock_interaction(RC::Unreal::UObject* actor, RC::Unreal::UFunction* function);
    std::optional<Pickup> focused(RC::Unreal::UWorld*, RC::Unreal::UObject* component);
    bool source(std::string_view occurrence);
    using Grant = loot_escrow::ClaimResult (*)(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, RC::Unreal::UClass* item,
        const loot_escrow::PlacedSourceChange& change);
    loot_escrow::ClaimResult claim(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* canonical, std::string_view occurrence, std::string_view item, Grant grant);
    bool retire(RC::Unreal::UWorld*, std::string_view occurrence, std::string_view item);
    bool restore(RC::Unreal::UWorld*, std::string_view occurrence, std::string_view item);
}
