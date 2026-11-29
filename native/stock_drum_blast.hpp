#pragma once

#include <String/StringType.hpp>

#include <array>

namespace RC::Unreal { class AActor; }

namespace silverfish::stock_drum_blast
{
    inline constexpr auto particle = STR("/Game/Assets/PFX/FX_Blast_FragGrenade_Converted.FX_Blast_FragGrenade_Converted");
    inline constexpr auto sound = STR("/Game/Assets/Sounds/MetaSounds/MS_Grenade01.MS_Grenade01");
    inline constexpr auto attenuation = STR("/Game/Assets/Sounds/SoundClasses/Blast_Attenuation.Blast_Attenuation");
    inline constexpr auto meta_sound = STR("/Script/MetasoundEngine.MetaSoundSource");

    // Stock presentation assets only. The host alone runs ExplosionActor_BP.
    unsigned play(RC::Unreal::AActor* pawn, const std::array<double, 3>& location, double scale, double volume);
}
