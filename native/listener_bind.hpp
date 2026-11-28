#pragma once

#include <cstdint>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UWorld; }

namespace silverfish::native_listener_bind
{
    // The caller supplies its current game-thread world. The next matching listen load owns the arm.
    bool arm_host(RC::Unreal::UWorld* world, std::string_view destination, std::uint16_t port);
    void cancel_host(RC::Unreal::UWorld* world, std::uint16_t port);
    // The caller supplies its current world before requesting stock client travel.
    bool arm_guest(RC::Unreal::UWorld* world);
    void cancel_guest(RC::Unreal::UWorld* world);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
