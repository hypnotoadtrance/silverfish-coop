#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_black_stone
{
    struct Observation
    {
        bool installed{}, armed{}, fresh{};
        std::string_view status;
        std::string guid;
        std::string_view entry;
    };

    std::optional<Observation> observe_resident(const session_observation::Snapshot& snapshot,
        std::string_view save_scope, bool accepting);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
