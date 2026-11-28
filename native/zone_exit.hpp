#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class AActor;
    class UWorld;
}

namespace silverfish::native_zone
{
    // Qualify a campaign destination against the installed cooked Asset Registry on the game thread.
    bool cooked_campaign_world(std::string_view package);
    std::optional<std::string> creator_destination(std::string_view target);
    bool visible_actor_level(RC::Unreal::AActor* actor, RC::Unreal::UWorld* world);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
