#pragma once

#include "stock_door.hpp"

namespace RC::LuaMadeSimple { class Lua; }

namespace silverfish::native_mindcore_carry
{
    using Seat = native_stock_door::Seat;
    using Point = std::array<double, 3>;
    inline constexpr std::string_view actor_name{
        "MindCore_BP_C /Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.MindCore_BP_C_1"};
    enum class Edge { grab, hold, release };
    struct GuestEdge
    {
        std::uint64_t sequence{};
        bool grab{}, pickup{};
        double pitch{}, yaw{};
    };
    struct GuestAim
    {
        double pitch{}, yaw{};
        Point grip{};
    };
    struct CarryResult
    {
        bool accepted{};
        std::string_view state, reason;
    };

    bool observe_resident_guest(const Seat&, bool owns_core);
    std::optional<GuestEdge> peek_resident_input(RC::Unreal::UWorld*);
    bool consume_resident_input(RC::Unreal::UWorld*, std::uint64_t sequence);
    std::optional<GuestAim> resident_aim(RC::Unreal::UWorld*);
    void clear_resident_guest();
    CarryResult resident_authority(const Seat&, RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        std::string_view lease, std::uint64_t sequence, Edge, double pitch, double yaw,
        const std::optional<Point>& grip = {});
    std::string resident_authority_row(const Seat&);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
