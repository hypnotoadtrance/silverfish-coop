#pragma once

#include "resident_avatar_appearance.hpp"
#include "resident_avatar_view.hpp"

#include <span>

namespace silverfish::resident_avatar_equipment
{
    // Call on the game thread after the stock avatar has matched the remote
    // holder. A view owns only mesh components on this exact remote pawn.
    void sync(RC::Unreal::UWorld* world, const resident_avatar_appearance::Descriptor& descriptor,
        const resident_avatar_view::Components& avatar);
    void retain(RC::Unreal::UWorld* world, std::string_view visit,
        std::span<const resident_avatar_appearance::Descriptor> peers);
    void clear();
}
