#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class AActor; class UObject; class UClass; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_anomaly_fields
{
    void maintain_ordinary_traps(RC::Unreal::UWorld* world, bool host);
    void observe_ordinary_observer_host(const session_observation::Snapshot& snapshot);
    void watch_ordinary_observer_throw(RC::Unreal::UObject* item);
    bool take_ordinary_observer_throw();
    void offer_ordinary_observer(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* item, double pitch, double yaw);
    bool ordinary_observer_holds_item(RC::Unreal::UWorld* world, RC::Unreal::UObject* box);
    const std::string& ordinary_electrode_roster(RC::Unreal::UWorld* world);
    const std::string& ordinary_angler_rows(RC::Unreal::UWorld* world);
    bool apply_ordinary_angler(RC::Unreal::UWorld* world, std::string_view roster);
    bool apply_ordinary_electrodes(RC::Unreal::UWorld* world, std::string_view roster);
    void clear_ordinary_traps();

    // A bounded roster of intact authored breakables and covered streamed levels.
    inline constexpr std::size_t ordinary_breakable_roster_bytes = 30 * 1024;
    inline constexpr std::size_t ordinary_breakable_body_bytes = 3 * (ordinary_breakable_roster_bytes + 1);
    struct BreakableRoster
    {
        std::string_view intact, retired_streamed;
    };
    std::optional<BreakableRoster> ordinary_breakable_roster(RC::Unreal::UWorld* world);
    bool apply_ordinary_breakables(RC::Unreal::UWorld* world, std::string_view roster,
        std::string_view overflow = {}, std::string_view retired_streamed = {});
    void maintain_ordinary_breakables(RC::Unreal::UWorld* world);
    void clear_ordinary_breakables();

    std::optional<std::string_view> ordinary_acid_roster(RC::Unreal::UWorld* world);
    bool apply_ordinary_acid(RC::Unreal::UWorld* world, std::string_view roster);
    void maintain_ordinary_acid(RC::Unreal::UWorld* world);
    void clear_ordinary_acid();

    const std::string& ordinary_fixed_rows(RC::Unreal::UWorld* world);
    bool apply_ordinary_fixed(RC::Unreal::UWorld* world, std::string_view roster);
    void maintain_ordinary_fixed(RC::Unreal::UWorld* world);
    void clear_ordinary_fixed();
    const std::string& ordinary_mobile_canisters(RC::Unreal::UWorld* world);
    bool apply_ordinary_mobile_canisters(RC::Unreal::UWorld* world, std::string_view roster);

    const std::string& ordinary_drum_fire_rows(RC::Unreal::UWorld* world);
    std::string ordinary_stock_explosion_rows(RC::Unreal::UWorld* world);
    std::string_view settle_projectile_detonation(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UClass* projectile, std::string_view payload);
    std::string sample_projectile_prop(RC::Unreal::UWorld* world, RC::Unreal::AActor* actor);
    unsigned settle_projectile_prop(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UClass* projectile, std::string_view scope, std::string_view payload);
    RC::Unreal::UObject* projectile_prop_shooter(RC::Unreal::UWorld* world, RC::Unreal::UObject* source);
    bool apply_ordinary_stock_explosion(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view frame);
    bool apply_ordinary_drum_fire(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view frame);
    std::string maintain_ordinary_mobile_effects(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn);
    void clear_ordinary_mobile_effects();
    bool begin_ordinary_throw_preview(RC::Unreal::UWorld* world, RC::Unreal::AActor* pawn,
        RC::Unreal::UClass* projectile, RC::Unreal::UObject* model, const std::array<double, 3>& origin,
        const std::array<double, 3>& velocity, const std::array<double, 3>& rotation, double seconds);
    bool ordinary_throw_preview_pending();
    void advance_ordinary_throw_preview(RC::Unreal::UWorld* world);
    bool play_ordinary_short_bolt(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        const std::array<double, 3>& origin, const std::array<double, 3>& impact,
        const std::array<double, 3>& rotation);
    RC::Unreal::UObject* ordinary_flare_capsule(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, bool host);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool exact_observer_gaze(RC::Unreal::UObject* actor, RC::Unreal::UObject* pawn);
}
