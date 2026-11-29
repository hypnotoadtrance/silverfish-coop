#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UWorld; }

namespace silverfish::native_guest_lightning
{
    struct Playback
    {
        const char* status;
        std::array<bool, 4> flags{};
        bool played{};
    };

    // The presentation lease and the exact connected visit must still be current.
    Playback play_ordinary(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map,
        std::uint64_t serial, const std::array<double, 3>& position, const std::array<double, 3>& rotation);
    const char* play_siren_ordinary(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map,
        std::uint64_t serial, std::string_view source, int cue, double remaining);
    std::string rows_ordinary(RC::Unreal::UWorld* world);
    // A null scope clears presentations from every tracked guest world.
    void clear_ordinary(RC::Unreal::UWorld* world);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
