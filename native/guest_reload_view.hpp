#pragma once

#include <string>
#include <string_view>

namespace RC::Unreal { class UWorld; }

namespace silverfish::native_guest_reload_view
{
    // Game-thread presentation of a settled reload on the exact ordinary guest visit.
    // An empty path means that the stock clip did not play.
    std::string play(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map,
        std::string_view pawn_name, std::string_view guid, int previous_ammo, bool underbarrel);
    void install_hooks();
    void uninstall_hooks();
}
