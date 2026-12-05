#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class AActor; class UObject; class UFunction; class UWorld; }

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_guest_primary_input
{
    void observe_weapon_cues(RC::Unreal::AActor* local_pawn, std::string_view map);
    bool publish_resident_weapon_cue(std::string_view map, std::string_view cue);
    bool play_resident_decal(RC::Unreal::UWorld* world, std::string_view material, std::string_view surface,
        const std::array<double, 3>& point, const std::array<double, 3>& rotation, const std::array<double, 3>& size);
    void observe_weapon_cycle(RC::Unreal::UObject* rig, RC::Unreal::UObject* animation);

    enum class WeaponRecordKind { shot, contact, reload };

    struct ResidentShot
    {
        std::uint64_t sequence;
        std::string_view body;
        WeaponRecordKind kind;
    };

    void observe_projectile_detonation(RC::Unreal::AActor* projectile, std::string_view payload);
    inline constexpr unsigned projectile_prop_limit = 4;
    void observe_projectile_prop(RC::Unreal::AActor* projectile, RC::Unreal::AActor* actor);
    bool acknowledge_projectile_prop(RC::Unreal::UWorld* world, std::string_view session,
        std::string_view visit, std::uint64_t sequence, unsigned reference);
    bool can_queue_local_reload(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save);
    std::uint64_t queue_local_reload(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, std::string& body);

    // Shots, reloads and contacts share one game-thread FIFO. Pop after the bridge accepts the row.
    std::optional<ResidentShot> observe_resident_shot(const session_observation::Snapshot& snapshot,
        RC::Unreal::UObject* save);
    void consume_resident_shot(std::uint64_t sequence);
    void retire_resident_shots();

    struct ResidentShotFixture
    {
        bool accepted{};
        std::string_view message;
        int before{-1}, after{-1};
        std::uint64_t sequence{};
        int projectile_births{};
    };

    bool arm_spawned_defeat_fixture(RC::Unreal::AActor* target, bool defer_reference = true);
    std::string read_projectile_fixture_flight(std::uint64_t sequence);
    ResidentShotFixture press_ordinary_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view guid, RC::Unreal::AActor* target = nullptr, bool aim_through_release = false);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    bool matches_stock_spade_started(RC::Unreal::UObject* pawn, RC::Unreal::UFunction* function, const void* arguments);
    bool dispatch_crossroads_spade_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* spade, bool down);
}
