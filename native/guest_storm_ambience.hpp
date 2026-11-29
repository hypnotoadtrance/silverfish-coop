#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UWorld; }

namespace silverfish::native_guest_storm_ambience
{
    // These entry points run on the game thread and require the admitted guest weather lease.
    std::string apply_ordinary(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
        std::int64_t bridge_sequence);
    std::string rows(RC::Unreal::UWorld* world);
    void clear(RC::Unreal::UWorld* world = nullptr);
}
