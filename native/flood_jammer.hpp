#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_flood_jammer
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void append_ordinary_objective(std::string& frame, const session_observation::Snapshot& connection);
    std::string_view observe_ordinary_projection(RC::Unreal::UWorld* world);
    std::uint64_t observe_ordinary_guest_instance(RC::Unreal::UWorld* world);
    bool apply_ordinary_projection(RC::Unreal::UWorld* world, std::uint64_t instance, std::string_view state);
}
