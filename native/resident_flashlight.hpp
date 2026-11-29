#pragma once

#include <cstdint>

namespace RC::Unreal { class UClass; class UObject; class UWorld; }

namespace silverfish::resident_flashlight
{
    struct State
    {
        // Nonzero tokens pair each stock profile's off and on states.
        std::uint8_t held{}, offhand{}, visor{};
        bool operator==(const State&) const = default;
    };

    inline constexpr std::uint8_t regular_off = 5, regular_on = 6, last_token = 10;

    State capture(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* held, RC::Unreal::UClass* helmet);
}
