#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_bag_projection
{
    struct ResidentSeat
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *pawn{}, *save{};
        std::string_view session, visit, map, scope;
        bool host{};
    };

    struct ResidentBag
    {
        std::string_view id;
        std::array<double, 3> source{};
        double visual_z{};
    };

    struct ResidentPress
    {
        std::string id;
        std::uint64_t sequence{};
    };

    // Exact owner-only rows from the bag ledger. Empty frame retires all bag views for this seat.
    std::string_view apply_resident_bags(const ResidentSeat& seat, std::string_view epoch,
                                        std::span<const ResidentBag> rows);
    std::optional<ResidentPress> peek_resident_press(const ResidentSeat& seat);
    bool consume_resident_press(const ResidentSeat& seat, std::uint64_t sequence);
    bool retire_resident_bag(const ResidentSeat& seat, std::string_view epoch, std::string_view id);

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
}
