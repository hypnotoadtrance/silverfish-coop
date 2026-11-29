#pragma once

#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_shop_view
{
    // These resident entry points require an admitted current guest visit and run on the game thread.
    RC::Unreal::UObject* resident_target(RC::Unreal::UWorld* world, RC::Unreal::UObject* focused_component);
    std::string begin(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* merchant,
        std::string_view visit, RC::Unreal::UObject* existing_screen = nullptr);
    std::string apply_ordinary(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
        std::string_view catalog_body = {});
    std::string rows(RC::Unreal::UWorld* world);
    std::string take_event(RC::Unreal::UWorld* world);
    void clear_ordinary(RC::Unreal::UWorld* world = nullptr);

    void install_hooks();
    bool observes_stock_saves();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
