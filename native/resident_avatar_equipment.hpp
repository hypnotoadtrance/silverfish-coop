#pragma once

#include "resident_avatar_appearance.hpp"
#include "resident_avatar_view.hpp"

#include <array>
#include <span>

namespace RC::Unreal { class UFunction; }

namespace silverfish::resident_avatar_equipment
{
    // Call on the game thread after the stock avatar has matched the remote
    // holder. A view owns only mesh components on this exact remote pawn.
    void sync(RC::Unreal::UWorld* world, const resident_avatar_appearance::Descriptor& descriptor,
        const resident_avatar_view::Components& avatar, bool between_samples = false);
    bool play_cycle(RC::Unreal::UWorld* world, RC::Unreal::AActor* listener, std::string_view visit,
        std::int32_t player, std::string_view weapon, std::string_view animation);
    bool play_recoil(RC::Unreal::UWorld* world, RC::Unreal::AActor* listener, std::string_view visit,
        std::int32_t player, std::string_view weapon, const std::array<double, 3>& offset,
        const std::array<double, 3>& angles, double recovery);
    void advance_remote_uses(RC::Unreal::UWorld* world, std::string_view visit,
        std::span<const resident_avatar_appearance::Descriptor> peers);
    void retain(RC::Unreal::UWorld* world, std::string_view visit,
        std::span<const resident_avatar_appearance::Descriptor> peers);
    void retire_for_pawn(RC::Unreal::AActor* pawn);
    void clear();

    void observe_consumable_use(RC::Unreal::UObject* item, RC::Unreal::UFunction* function,
        RC::Unreal::UObject* pawn, std::string_view map);
    // Play the stock mesh and audio for an already settled use. Returns the clip length in ms.
    int present_local_consumable(RC::Unreal::UWorld* world, RC::Unreal::AActor* pawn,
        std::string_view map, std::string_view item);
    bool local_consumable_pending();
    void advance_local_consumable(RC::Unreal::UWorld* world);

    enum UseView : unsigned { use_audio = 1, use_visual = 2 };
    bool taking_bite(RC::Unreal::UWorld* world, std::string_view visit, std::int32_t player_id);
    unsigned play_consumable(RC::Unreal::UWorld* world, RC::Unreal::UObject* listener,
        std::string_view visit, std::int32_t player_id, std::string_view item, const std::array<double, 3>& location);
    bool play_pickup(RC::Unreal::UWorld* world, RC::Unreal::UObject* listener,
        std::string_view item, const std::array<double, 3>& location);
}
