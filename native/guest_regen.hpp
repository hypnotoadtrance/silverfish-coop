#pragma once

#include <span>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UObject;
}

namespace silverfish::native_guest_regen
{
    bool qualifies_detached_guest(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached, RC::Unreal::UObject* stock);
    std::string_view pulse_resident(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        RC::Unreal::UObject* stock, bool standing);
    void retain_resident(std::span<RC::Unreal::UObject* const> pawns);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
