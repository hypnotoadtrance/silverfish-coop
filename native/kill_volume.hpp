#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace silverfish::native_death { struct ResidentHost; struct ResidentGuest; }

namespace RC::LuaMadeSimple { class Lua; }

namespace silverfish::native_kill_volume
{
    void append_resident_host(std::string& frame, const native_death::ResidentHost& host,
        std::span<const native_death::ResidentGuest> guests, std::uint64_t party_visit);
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
