#pragma once

#include "title_entry.hpp"

#include <span>

namespace RC::Unreal { class UEngine; class UFunction; }

namespace silverfish::native_title_menu
{
    bool enabled();
    void install_hooks();
    void uninstall_hooks();
    void tick(RC::Unreal::UEngine* engine);
    void travel(bool entering_title);
    void observe_stock_title(const native_title_entry::Input& input);
    std::string status_rows(bool stock_observation = false);

    bool fixture_command(std::span<const std::string_view> arguments, const native_title_entry::Input& input);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
