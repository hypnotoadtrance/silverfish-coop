#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_session_exit_input
{
    struct PauseOffer
    {
        std::string token;
        std::uint64_t press{};
    };

    struct PartyHudPreferences
    {
        bool enabled{true}, roster{true}, portraits{true}, names{true}, health{true}, markers{true};
        enum class Size { compact, normal, large } size{Size::normal};
        bool operator==(const PartyHudPreferences&) const = default;
    };

    // Preferences belong to this local game process. Read on the game thread.
    const PartyHudPreferences& party_hud_preferences();

    // Borrow the game-thread observation only for this call.
    std::optional<PauseOffer> observe_host(RC::Unreal::UWorld* world, RC::Unreal::UObject* driver,
        RC::Unreal::UObject* controller, RC::Unreal::UObject* pawn);
    std::optional<PauseOffer> observe_guest(RC::Unreal::UWorld* world, RC::Unreal::UObject* driver,
        RC::Unreal::UObject* server, RC::Unreal::UObject* controller, RC::Unreal::UObject* pawn);
    void clear_host();
    void clear_guest();
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
