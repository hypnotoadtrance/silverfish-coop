#pragma once

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UEngine; class UPendingNetGame; class UWorld; }

namespace silverfish::local_bridge
{
    bool queue_input(std::string record);
    bool publish_weapon_cue(std::string_view area, std::string_view record, int remaining_ms = 250);
    void append_status_text(std::string& row, std::string_view text);
    void append_status_number(std::string& row, double value);
    void initialize();
    void install_native_dispatch();
    void uninstall_native_dispatch();
    void tick_native_title(RC::Unreal::UEngine* engine);
    bool native_title_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen,
        std::wstring_view host, int port, RC::Unreal::UPendingNetGame* pending);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void release_script_driver();
    void stop();
}
