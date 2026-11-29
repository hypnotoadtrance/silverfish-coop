#pragma once

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_broker_input
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    RC::Unreal::UObject* resident_station(RC::Unreal::UWorld* world, RC::Unreal::UObject* component = nullptr);
}
