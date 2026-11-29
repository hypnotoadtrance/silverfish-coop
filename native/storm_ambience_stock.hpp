#pragma once

#include <array>

namespace silverfish::storm_ambience_stock
{
    struct Profile
    {
        const wchar_t *variant, *particle{}, *sound{}, *fog{};
        float pitch{1.0f};
    };

    inline constexpr auto wind =
        L"/Game/Assets/Sounds/WAVs/Ambiant_Wav/Exterior_Amb/Wind_Strong_01.Wind_Strong_01";
    inline constexpr std::array profiles{
        Profile{L"/Game/Classes/Weather/Storms/StormMaster_BP.StormMaster_BP_C",
            L"/Game/Assets/PFX/NI_AnomStorm_01.NI_AnomStorm_01", wind,
            L"/Game/Assets/Materials/Mat_Functions/Mat_CustomFog.Mat_CustomFog"},
        Profile{L"/Game/Classes/Weather/Storms/LightningStorm_BP.LightningStorm_BP_C",
            L"/Game/Assets/PFX/NI_LightningStorm.NI_LightningStorm", wind},
        Profile{L"/Game/Classes/Weather/Storms/TheFog_BP.TheFog_BP_C"},
        Profile{L"/Game/Classes/Weather/Storms/EatherFlare_BP.EatherFlare_BP_C", nullptr, wind,
            L"/Game/Assets/Materials/Mat_Functions/Mat_FlareFog.Mat_FlareFog"},
        Profile{L"/Game/Classes/Weather/Storms/NightLightStorm_BP.NightLightStorm_BP_C", nullptr,
            L"/Game/Assets/Sounds/WAVs/Ambiant_Wav/Ambience_Psychedelic_Loop_002.Ambience_Psychedelic_Loop_002",
            nullptr, .6f},
        Profile{L"/Game/Classes/Weather/Storms/PestilenceStorm_BP.PestilenceStorm_BP_C", nullptr,
            L"/Game/Assets/Sounds/WAVs/Anomaly_Wav/578267__brunoauzet__black-bees-swarm.578267__brunoauzet__black-bees-swarm",
            L"/Game/Assets/Materials/Mat_Functions/Mat_PestilenceFog.Mat_PestilenceFog"},
    };
}
