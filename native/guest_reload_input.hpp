#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_guest_reload_input
{
    struct Intent
    {
        std::uint64_t sequence;
        std::string_view guid, ammo;
        bool underbarrel;
    };

    struct FixtureResult
    {
        bool accepted;
        std::string_view message;
        std::uint64_t sequence{};
        int wrappers{};
    };

    // The snapshot, record and its string views belong to the game thread.
    std::optional<Intent> observe_ordinary(const session_observation::Snapshot& snapshot);
    void retire_ordinary();
    bool local_result_pending();
    void observe_local_result();
    FixtureResult probe_ordinary(RC::Unreal::UWorld* world, std::string_view pawn_name);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
