#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_anomaly_fields
{
    // A bounded roster of intact authored breakables and covered streamed levels.
    std::optional<std::string_view> ordinary_breakable_roster(RC::Unreal::UWorld* world);
    bool apply_ordinary_breakables(RC::Unreal::UWorld* world, std::string_view roster);
    void maintain_ordinary_breakables(RC::Unreal::UWorld* world);
    void clear_ordinary_breakables();

    std::optional<std::string_view> ordinary_acid_roster(RC::Unreal::UWorld* world);
    bool apply_ordinary_acid(RC::Unreal::UWorld* world, std::string_view roster);
    void maintain_ordinary_acid(RC::Unreal::UWorld* world);
    void clear_ordinary_acid();

    const std::string& ordinary_fixed_rows(RC::Unreal::UWorld* world);
    bool apply_ordinary_fixed(RC::Unreal::UWorld* world, std::string_view roster);
    void clear_ordinary_fixed();

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool exact_observer_gaze(RC::Unreal::UObject* actor, RC::Unreal::UObject* pawn);
}
