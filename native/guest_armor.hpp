#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; }

namespace silverfish::native_guest_armor
{
    // Update derived stats on the joined pawn from its current private worn rows.
    std::string_view refresh_detached_worn(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    bool worn_crafting_passive(std::uintptr_t pawn, std::uintptr_t save, std::array<std::uint32_t, 4>& suit);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
