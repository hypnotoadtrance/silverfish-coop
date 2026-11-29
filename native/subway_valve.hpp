#pragma once

#include "stock_door.hpp"

namespace RC::Unreal { class UFunction; }

namespace silverfish::native_subway_valve
{
    inline constexpr std::string_view actor_name{
        "ValveSwitch_BP_C /Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P:PersistentLevel.ValveSwitch_BP_C_1"};
    inline constexpr std::string_view map{"/Game/Classes/Maps/Maps_Dungeons/Subway_01_P"};
    using Seat = native_stock_door::Seat;

    bool stock_callback(RC::Unreal::UWorld*, RC::Unreal::UObject* actor, RC::Unreal::UFunction*,
        const void* args, RC::Unreal::UObject* pawn);
    bool host_ready(const Seat&);
    bool input_target(const Seat&, RC::Unreal::UObject* box);
    // The shared switch value represents whether Flood Control has closed.
    std::optional<bool> observe_host(const Seat&);
    bool close(const Seat&, RC::Unreal::UObject* pawn);
    bool project(const Seat&, bool closed);
    void clear();
}
