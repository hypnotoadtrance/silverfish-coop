#pragma once

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UEngine; class UWorld; }

namespace silverfish::local_bridge
{
    bool queue_input(std::string record);
    void append_status_text(std::string& row, std::string_view text);
    void append_status_number(std::string& row, double value);
    void initialize();
    void install_native_dispatch();
    void uninstall_native_dispatch();
    void tick_native_title(RC::Unreal::UEngine* engine);
    void native_title_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen, bool remote);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void release_script_driver();
    void stop();
}
