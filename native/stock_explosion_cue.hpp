#pragma once

#include <String/StringType.hpp>

#include <array>
#include <string_view>

namespace RC::Unreal { class AActor; }

namespace silverfish::stock_explosion_cue
{
    struct Media
    {
        std::string_view kind;
        const RC::CharType *particle, *sound;
    };

    inline constexpr auto frag = STR("/Game/Assets/PFX/FX_Blast_FragGrenade_Converted.FX_Blast_FragGrenade_Converted");
    inline constexpr auto grenade = STR("/Game/Assets/Sounds/MetaSounds/MS_Grenade01.MS_Grenade01");
    inline constexpr auto pop = STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_Pop.MS_Blast_Pop");
    inline constexpr auto attenuation = STR("/Game/Assets/Sounds/SoundClasses/Blast_Attenuation.Blast_Attenuation");
    inline constexpr auto meta_sound = STR("/Script/MetasoundEngine.MetaSoundSource");
    inline constexpr std::array profiles{
        Media{"fueldrum", frag, grenade},
        Media{"canister", frag, pop},
        Media{"pipebomb", frag, grenade},
        Media{"flashbang", STR("/Game/Assets/PFX/FX_Blast_FlashBang.FX_Blast_FlashBang"), pop},
        Media{"fixedtank", frag, grenade},
        Media{"powerbox", STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted"),
            STR("/Game/Assets/Sounds/MetaSounds/MS_ElectricBlast.MS_ElectricBlast")},
        Media{"fixedfire", frag, STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_Firey.MS_Blast_Firey")},
    };

    constexpr const Media* find(std::string_view kind)
    {
        for (const auto& profile : profiles)
            if (profile.kind == kind) return &profile;
        return nullptr;
    }

    // Plays stock presentation assets. The gameplay graph runs on the authority.
    unsigned play(RC::Unreal::AActor* pawn, const Media& media, const std::array<double, 3>& location, double scale, double volume);
}
