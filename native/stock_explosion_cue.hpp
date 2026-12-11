#pragma once

#include <String/StringType.hpp>

#include <array>
#include <string>
#include <string_view>

namespace RC::Unreal { class AActor; class UWorld; }

namespace silverfish::stock_explosion_cue
{
    inline constexpr auto frag = STR("/Game/Assets/PFX/FX_Blast_FragGrenade_Converted.FX_Blast_FragGrenade_Converted");
    inline constexpr auto grenade = STR("/Game/Assets/Sounds/MetaSounds/MS_Grenade01.MS_Grenade01");
    inline constexpr auto pop = STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_Pop.MS_Blast_Pop");
    inline constexpr auto launcher = STR("/Game/Assets/Sounds/MetaSounds/MS_GrenadeLauncher.MS_GrenadeLauncher");
    inline constexpr auto flash = STR("/Game/Assets/PFX/FX_Blast_FlashBang.FX_Blast_FlashBang");
    inline constexpr auto observer_absorb = STR("/Game/Assets/Sounds/CUEs/Blast_Cues/ObserverAbsorb_Cue.ObserverAbsorb_Cue");
    inline constexpr auto attenuation = STR("/Game/Assets/Sounds/SoundClasses/Blast_Attenuation.Blast_Attenuation");
    inline constexpr auto meta_sound = STR("/Script/MetasoundEngine.MetaSoundSource");
    inline constexpr auto sound_cue = STR("/Script/Engine.SoundCue");
    inline constexpr auto sound_wave = STR("/Script/Engine.SoundWave");

    struct Media
    {
        std::string_view kind;
        const RC::CharType *particle, *sound;
        const RC::CharType* falloff{attenuation};
        const RC::CharType* sound_class{meta_sound};
        double range{500100};
        bool prop_break{}, spawns_wood_debris{};
    };

    struct GlassShape
    {
        std::array<double, 3> rotation;
        double length;
        std::array<double, 3> break_point;
    };

    inline constexpr Media authored_grenade{"grenadeauthored", nullptr, nullptr};

    struct GrenadeMedia
    {
        std::string particle, sound, sound_type, falloff;
    };

    constexpr const RC::CharType* grenade_sound_class(std::string_view type)
    {
        if (type == "meta") return meta_sound;
        if (type == "cue") return sound_cue;
        if (type == "wave") return sound_wave;
        return nullptr;
    }

    inline constexpr std::array profiles{
        Media{"charge", STR("/Game/Assets/PFX/NI_Starburst_Charge.NI_Starburst_Charge"),
            STR("/Game/Assets/Sounds/CUEs/Anomally_Cue/Starburst_Charge_Cue.Starburst_Charge_Cue"), nullptr, sound_cue, 4000},
        Media{"blast", frag, grenade},
        Media{"wandering", STR("/Game/Assets/PFX/NI_Singularity_01.NI_Singularity_01"),
            STR("/Game/Assets/Sounds/CUEs/Blast_Cues/Teleport_Cue.Teleport_Cue"), nullptr, sound_cue},
        Media{"glassthread", STR("/Game/Assets/PFX/NI_ThreadSnap.NI_ThreadSnap"),
            STR("/Game/Assets/Sounds/CUEs/Anomally_Cue/ThreadSnap_Cue.ThreadSnap_Cue"),
            STR("/Game/Assets/Sounds/SoundClasses/Default_Attenuation.Default_Attenuation"), sound_cue, 8000},
        Media{"vortex", STR("/Game/Assets/PFX/NI_Singularity_01.NI_Singularity_01"),
            observer_absorb, attenuation, sound_cue},
        Media{"observersparks", STR("/Game/Assets/PFX/NI_Sparks.NI_Sparks"), observer_absorb, attenuation, sound_cue},
        Media{"observerred", STR("/Game/Assets/PFX/FX_Blast_Pulse_Red.FX_Blast_Pulse_Red"), observer_absorb, attenuation, sound_cue},
        Media{"observergreen", STR("/Game/Assets/PFX/FX_Blast_Pulse_Green.FX_Blast_Pulse_Green"), observer_absorb, attenuation, sound_cue},
        Media{"observerblue", STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted"),
            observer_absorb, attenuation, sound_cue},
        Media{"observerpurple", STR("/Game/Assets/PFX/FX_Blast_Pulse_Purple.FX_Blast_Pulse_Purple"), observer_absorb, attenuation, sound_cue},
        Media{"observergold", STR("/Game/Assets/PFX/FX_Blast_Pulse_Gold.FX_Blast_Pulse_Gold"), observer_absorb, attenuation, sound_cue},
        Media{"electrode", STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted"),
            STR("/Game/Assets/Sounds/MetaSounds/MS_ElectricBlast.MS_ElectricBlast"),
            STR("/Game/Assets/Sounds/SoundClasses/Weapon_ShortRange_Attenuation.Weapon_ShortRange_Attenuation"),
            meta_sound, 8100},
        Media{"fueldrum", frag, grenade},
        Media{"canister", frag, pop},
        Media{"pipebomb", frag, grenade},
        Media{"flashbang", flash, pop},
        Media{"grenadehe", STR("/Game/Assets/PFX/FX_Blast_HEGrenade.FX_Blast_HEGrenade"),
            STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_HENade.MS_Blast_HENade")},
        Media{"fixedtank", frag, grenade},
        Media{"powerbox", STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted"),
            STR("/Game/Assets/Sounds/MetaSounds/MS_ElectricBlast.MS_ElectricBlast")},
        Media{"fixedfire", frag, STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_Firey.MS_Blast_Firey")},
    };

    inline constexpr auto projectile_falloff =
        STR("/Game/Assets/Sounds/SoundClasses/Weapon_ShortRange_Attenuation.Weapon_ShortRange_Attenuation");
    inline constexpr auto frag_round =
        STR("/Game/Assets/Sounds/CUEs/Blast_Cues/FragRound_Cue.FragRound_Cue");
    inline constexpr auto frag_particle = STR("/Game/Assets/PFX/NI_FragBullet.NI_FragBullet");
    inline constexpr auto plasma_impact = STR("/Game/Assets/PFX/NI_PlazImpact.NI_PlazImpact");

    inline constexpr auto fireball = STR("/Game/Assets/PFX/FX_Blast_FireBall_Converted.FX_Blast_FireBall_Converted");

    // Match the effect authored on the spawned stock explosion. Different
    // projectile classes and mounted content can use the same assets.
    inline constexpr std::array projectile_profiles{
        Media{"projectilefrag", frag, grenade},
        Media{"projectilelightning", flash,
            STR("/Game/Assets/Sounds/MetaSounds/MS_LightningStrike.MS_LightningStrike")},
        Media{"projectilethermo", fireball, STR("/Game/Assets/Sounds/MetaSounds/MS_Thermoberic.MS_Thermoberic")},
        Media{"projectilefireball", fireball, STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_Molotov.MS_Blast_Molotov")},
        Media{"projectileartillery", frag, STR("/Game/Assets/Sounds/MetaSounds/MS_Blast_HENade.MS_Blast_HENade")},
        Media{"projectilecluster", STR("/Game/Assets/PFX/NI_WaterSplash_Flat.NI_WaterSplash_Flat"), launcher},
        Media{"projectileflare", flash, launcher},
        Media{"projectilefragrocket", STR("/Game/Assets/PFX/FX_Blast_FragRocket.FX_Blast_FragRocket"), pop},
        Media{"projectileplasma", plasma_impact,
            STR("/Game/Assets/Sounds/CUEs/Blast_Cues/PlasmaImpact_Cue.PlasmaImpact_Cue"), attenuation, sound_cue},
        Media{"projectilepayload", frag_particle, frag_round, attenuation, sound_cue},
        Media{"projectilefraground", frag_particle,
            frag_round, projectile_falloff, sound_cue, 8100},
        Media{"projectileairburst", plasma_impact, frag_round, projectile_falloff, sound_cue, 8100},
        Media{"projectilefragshell", STR("/Game/Assets/PFX/NI_FragBullet_Shell.NI_FragBullet_Shell"),
            pop, projectile_falloff, meta_sound, 8100},
        Media{"projectilepulseround", STR("/Game/Assets/PFX/NI_FragBullet_Nuke.NI_FragBullet_Nuke"),
            STR("/Game/Assets/Sounds/CUEs/Blast_Cues/NukeRound_Cue.NukeRound_Cue"), projectile_falloff, sound_cue, 8100},
    };

    inline constexpr auto prop_attenuation =
        STR("/Game/Assets/Sounds/SoundClasses/Default_Attenuation.Default_Attenuation");
    inline constexpr auto wood_break_sound =
        STR("/Game/Assets/Sounds/CUEs/PhysImpact_Cues/Destruction_Wood_Cue.Destruction_Wood_Cue");

    inline constexpr std::array prop_breaks{
        Media{"bottle", STR("/Game/Assets/PFX/NI_BrokenBottle_WtLiquid.NI_BrokenBottle_WtLiquid"),
            STR("/Game/Assets/Sounds/CUEs/BulletHit_Cues/Impact_Glass_Liquid_Cue.Impact_Glass_Liquid_Cue"), prop_attenuation, sound_cue, 8000, true},
        Media{"ceramic", STR("/Game/Assets/PFX/NI_China_Break.NI_China_Break"),
            STR("/Game/Assets/Sounds/CUEs/BulletHit_Cues/Impact_Glass_Cue.Impact_Glass_Cue"), prop_attenuation, sound_cue, 8000, true},
        Media{"platestand", STR("/Game/Assets/PFX/NI_China_Break.NI_China_Break"),
            STR("/Game/Assets/Sounds/CUEs/PhysImpact_Cues/Impact_SmallGlass_Cue.Impact_SmallGlass_Cue"), prop_attenuation, sound_cue, 8000, true},
        Media{"glass", STR("/Game/Assets/PFX/NI_BHit_Glass.NI_BHit_Glass"),
            STR("/Game/Assets/Sounds/CUEs/BulletHit_Cues/Impact_Glass_Cue.Impact_Glass_Cue"), prop_attenuation, sound_cue, 8000, true},
        Media{"paper", STR("/Game/Assets/PFX/NI_PaperScatter_Omni.NI_PaperScatter_Omni"),
            STR("/Game/Assets/Sounds/CUEs/BulletHit_Cues/BHit_Paper_Cue.BHit_Paper_Cue"), prop_attenuation, sound_cue, 8000, true},
        Media{"cardboard", STR("/Game/Assets/PFX/NI_CardboardBox_Break.NI_CardboardBox_Break"),
            STR("/Game/Assets/Sounds/CUEs/BulletHit_Cues/Break_CardboardBox.Break_CardboardBox"), prop_attenuation, sound_cue, 8000, true},
        Media{"wood", nullptr, wood_break_sound, prop_attenuation, sound_cue, 8000, true, true},
        Media{"woodchips", STR("/Game/Assets/PFX/NI_BHit_Wood.NI_BHit_Wood"), wood_break_sound, prop_attenuation, sound_cue, 8000, true, true},
    };

    constexpr const Media* find(std::string_view kind)
    {
        for (const auto& profile : profiles)
            if (profile.kind == kind) return &profile;
        for (const auto& profile : projectile_profiles)
            if (profile.kind == kind) return &profile;
        for (const auto& profile : prop_breaks)
            if (profile.kind == kind) return &profile;
        return nullptr;
    }

    // Plays stock presentation assets. The gameplay graph runs on the authority.
    unsigned play(RC::Unreal::AActor* pawn, const Media& media, const std::array<double, 3>& location,
        double scale, double volume, bool verify_cooked_class = false, unsigned completed_effects = 0);
    unsigned play_glass(RC::Unreal::AActor* pawn, const Media& media, const std::array<double, 3>& location,
        const GlassShape& shape);
    unsigned play_grenade(RC::Unreal::AActor* pawn, const GrenadeMedia& media, const std::array<double, 3>& location,
        double scale, double volume);
    void maintain_charges(RC::Unreal::UWorld* world);
}
