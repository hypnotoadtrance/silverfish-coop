#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class AActor; class UObject; class UFunction; }

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_guest_primary_input
{
    void observe_weapon_cues(RC::Unreal::AActor* local_pawn, std::string_view map);

    struct ResidentShot
    {
        std::uint64_t sequence;
        std::string_view body;
        bool contact;
    };

    // Both kinds of record share one game-thread FIFO. Pop only after the bridge accepts the row.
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
    };

    ResidentShotFixture press_ordinary_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::string_view guid, RC::Unreal::AActor* target = nullptr);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    bool matches_stock_spade_started(RC::Unreal::UObject* pawn, RC::Unreal::UFunction* function, const void* arguments);
    bool dispatch_crossroads_spade_fixture(RC::Unreal::UObject* pawn, RC::Unreal::UObject* spade, bool down);
}
