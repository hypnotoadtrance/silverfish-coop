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
    const std::string& ordinary_mobile_canisters(RC::Unreal::UWorld* world);
    bool apply_ordinary_mobile_canisters(RC::Unreal::UWorld* world, std::string_view roster);

    const std::string& ordinary_drum_fire_rows(RC::Unreal::UWorld* world);
    std::string ordinary_stock_explosion_rows(RC::Unreal::UWorld* world);
    bool apply_ordinary_stock_explosion(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view frame);
    bool apply_ordinary_drum_fire(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view frame);
    std::string maintain_ordinary_mobile_effects(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn);
    void clear_ordinary_mobile_effects();

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool exact_observer_gaze(RC::Unreal::UObject* actor, RC::Unreal::UObject* pawn);
}
