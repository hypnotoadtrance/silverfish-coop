#pragma once

#include <optional>
#include <string>

namespace RC::LuaMadeSimple { class Lua; }
namespace silverfish::native_host_resume { struct OrdinaryObservation; }

namespace silverfish::native_world_scene
{
    // Consume the synchronous, save-qualified observation from the ordinary host owner.
    std::optional<std::string> read_ordinary_host_rows(const native_host_resume::OrdinaryObservation& host);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
