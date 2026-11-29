#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_guest_world_view
{
    // Run only on the game thread. Inputs are the authenticated local bridge request.
    std::string apply_ordinary(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
        std::int64_t bridge_sequence);
    std::string rows(RC::Unreal::UWorld* world);
    bool has_lease(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map);
    RC::Unreal::UObject* storm_day(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map);
    void clear(RC::Unreal::UWorld* world = nullptr);
}
