#pragma once

#include <optional>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_inventory_view
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();

    struct OrdinaryView
    {
        RC::Unreal::UObject* screen; // Borrowed for the current game-thread call.
        int backpack_cards;
    };

    // The resident guest uses the stock controller's Inventory action directly.
    // Verify the menu is bound to that exact guest's hydrated save.
    std::optional<OrdinaryView> observe_ordinary(const session_observation::Snapshot& snapshot);
    void refresh_ordinary_pickup(const session_observation::Snapshot& snapshot, RC::Unreal::UObject* save);
}
