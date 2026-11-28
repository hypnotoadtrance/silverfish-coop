#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_session_exit_input
{
    struct HostOffer
    {
        std::string token;
        std::uint64_t press{};
    };

    // Borrow the game-thread observation only for this call.
    std::optional<HostOffer> observe_host(RC::Unreal::UWorld* world, RC::Unreal::UObject* driver,
        RC::Unreal::UObject* controller, RC::Unreal::UObject* pawn);
    void clear_host();
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
