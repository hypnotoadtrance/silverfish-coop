#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_datasilo_lift
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);

    struct LabTerminalPower
    {
        std::uint64_t sequence;
        bool powered;
    };

    inline constexpr std::string_view lab_terminal_actor{
        "Terminal_BP_C /Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P:PersistentLevel.Terminal_BP_C_1"};
    void observe_lab_terminal(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, bool guest);
    std::optional<LabTerminalPower> pending_lab_terminal_power();
    void consume_lab_terminal_power(std::uint64_t sequence);
    std::optional<bool> lab_terminal_power(RC::Unreal::UWorld*);
    bool apply_lab_terminal_power(RC::Unreal::UWorld*, bool powered, bool guest);
}
