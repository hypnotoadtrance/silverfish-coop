#pragma once

#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::resident_lighter
{
    inline constexpr std::string_view item = "/Game/Classes/Equipment/Eqp_Lighter.Eqp_Lighter_C";
    enum class Mode { none, closed, open, lit };

    Mode capture(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* equipment);
}
