#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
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

    struct ResidentShopMove
    {
        std::string guid;
        bool sell;
        int value, quantity;
    };

    struct ResidentShopUnload
    {
        std::string guid;
        int rounds;
    };

    // These calls belong to one admitted guest's exact top stock shop widget.
    bool enroll_resident_shop(const session_observation::Snapshot& snapshot, RC::Unreal::UObject* save,
        RC::Unreal::UObject* screen, bool ready);
    bool replace_resident_shop_preview(RC::Unreal::UObject* screen, const std::array<RC::Unreal::UObject*, 3>& sources,
        const std::array<RC::Unreal::UObject*, 3>& backups);
    std::optional<ResidentShopMove> take_resident_shop_move(RC::Unreal::UObject* screen);
    std::optional<ResidentShopUnload> take_resident_shop_unload(RC::Unreal::UObject* screen);
    void retire_resident_shop(RC::Unreal::UObject* screen);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
