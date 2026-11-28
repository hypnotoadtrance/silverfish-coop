#pragma once

namespace RC::LuaMadeSimple
{
    class Lua;
}
namespace RC::Unreal { class UObject; }

namespace silverfish::inventory_census
{
    bool verify_stash_snapshot(RC::Unreal::UObject* save, RC::Unreal::UObject* loaded);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
