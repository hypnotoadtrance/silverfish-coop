#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_host_weather
{
    struct Profile
    {
        std::string_view map, world, day, sky, fog, cloud;
    };

    struct Targets
    {
        RC::Unreal::UObject *day{}, *north{}, *sun{}, *light{};
        RC::Unreal::UObject *sky{}, *sky_mesh{}, *sky_material{};
        RC::Unreal::UObject *fog{}, *height{}, *cloud{}, *volume{}, *material{};
    };

    struct Sample
    {
        std::array<double, 3> north{}, sun{};
        bool visible{};
        double intensity{}, seconds{};
        std::optional<std::array<float, 4>> sky;
        std::optional<std::array<double, 2>> fog;
        std::optional<std::array<double, 3>> cloud;
        // Intensity followed by the world-space rain direction.
        std::optional<std::array<double, 4>> rain;
    };

    const Profile* profile(std::string_view area);
    std::optional<Profile> profile_for_actor(std::string_view area, std::string_view day);
    std::optional<Targets> resolve_targets(RC::Unreal::UWorld* world, RC::Unreal::UObject* instance,
        const Profile& profile);
    std::optional<Sample> read_view(RC::Unreal::UWorld* world, RC::Unreal::UObject* save,
        const Profile& profile, const Targets& targets);

    void append_resident(std::string& frame, const session_observation::Snapshot& host);
    void retire_resident();
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
