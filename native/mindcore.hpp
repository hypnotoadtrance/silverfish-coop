#pragma once

#include "stock_door.hpp"

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class AActor; class UObject; class UWorld; }

namespace silverfish::native_mindcore
{
    inline constexpr std::string_view map{"/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P"};
    using Seat = native_stock_door::Seat;
    struct SceneState
    {
        int stage{};
        bool installed{};
    };

    // These operate on the exact authored console and current authenticated stock seat.
    std::optional<SceneState> observe_resident_host(const Seat& seat);
    bool observe_resident_guest(const Seat& seat);
    bool guard_resident_guest_overlap(RC::Unreal::UWorld* world, RC::Unreal::UObject* cradle,
        RC::Unreal::UObject* capsule, RC::Unreal::UObject* other);
    std::string scene_row(const SceneState&);
    struct TapeResult { std::string_view status; int stage{}; };
    TapeResult resident_tape(const Seat& seat, RC::Unreal::UObject* guest, RC::Unreal::UObject* save,
        std::string_view operation, std::string_view guid);

    RC::Unreal::AActor* qualified_instructions_cradle(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical,
                                                     RC::Unreal::UObject* station);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
