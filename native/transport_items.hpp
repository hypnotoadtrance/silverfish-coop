#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_transport
{
    struct ResidentPersonalUse
    {
        std::uint64_t sequence;
        std::string_view body;
    };

    // Only call on the game thread. The record stays queued until consumed.
    std::optional<ResidentPersonalUse> observe_resident_personal_use(const session_observation::Snapshot& snapshot,
        RC::Unreal::UObject* save, RC::Unreal::UObject* inventory_screen);
    void consume_resident_personal_use(std::uint64_t sequence);
    void retire_resident_personal_use();

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
