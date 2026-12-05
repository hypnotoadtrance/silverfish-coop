#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "stock_door.hpp"

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::loot_escrow { struct ClaimResult; }

namespace silverfish::native_authored_pickup
{
    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    std::string pickup_flag(RC::Unreal::UObject* actor, RC::Unreal::UWorld* world);
    struct ResidentSource
    {
        RC::Unreal::UObject *actor{}, *box{}; // Borrowed for the current game-thread call.
        std::string source, class_path;
    };

    struct StockRespawn
    {
        std::string source, class_path;
        bool available{};
    };

    struct StockRespawnFrame
    {
        std::uint64_t revision{};
        std::vector<StockRespawn> rows;
    };

    std::uint64_t resident_stock_respawn_revision(RC::Unreal::UWorld* world);
    std::optional<StockRespawnFrame> resident_stock_respawns(RC::Unreal::UWorld* world,
        RC::Unreal::UObject* pawn, RC::Unreal::UObject* canonical, std::uint64_t known_revision);

    std::optional<ResidentSource> resident_source(RC::Unreal::UWorld* world, RC::Unreal::UObject* focus,
                                                    bool ordinary_persistent = false);
    // Stock quest placement is qualified against the same local seat as authored pickup.
    std::string observe_resident_quest_placement(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view map, std::string_view visit, bool host);
    bool project_resident_quest_placement(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view source, std::string_view class_path,
        const std::array<double, 9>& pose);
    std::string_view observe_resident_authored_quests(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, bool host);
    std::string_view present_resident_authored_quest(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        std::string_view visit, std::string_view source, std::string_view class_path, std::string_view quest, bool host,
        const std::array<double, 9>* pose, std::uint32_t* lease = nullptr);
    std::optional<std::vector<std::uint32_t>> renew_resident_authored_quests(RC::Unreal::UWorld* world,
        RC::Unreal::UObject* pawn, std::string_view visit, std::span<const std::uint32_t> leases);
    std::optional<ResidentSource> resident_nearby_source(RC::Unreal::UWorld* world, RC::Unreal::UObject* screen,
        RC::Unreal::UObject* pawn, const std::array<std::uint32_t, 4>& guid);
    // The caller authenticates the current session/visit and exact host or detached guest save.
    loot_escrow::ClaimResult claim_resident(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, std::string_view source, std::string_view class_path,
        int& respawn_mode, std::string& quest, bool auto_equip = false);
    bool preview_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool restore_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool retire_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool retire_resident_streamed(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool replenish_resident_streamed(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    void maintain_resident_previews(RC::Unreal::UWorld* current);
    bool queue_nearby_pickup(RC::Unreal::UObject* screen, RC::Unreal::UObject* pawn,
                             const std::array<std::uint32_t, 4>& guid);
    RC::Unreal::UWorld* qualify_mindcore_results(std::uintptr_t pawn, std::uintptr_t detached, std::uintptr_t canonical,
                                               std::string_view guid);
    RC::Unreal::UWorld* qualify_resident_mindcore_results(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        RC::Unreal::UObject* canonical, std::string_view guid);
    std::string resident_mindcore_results_guid(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
        RC::Unreal::UObject* canonical);
    struct TapeResult
    {
        std::string status, station, blank;
        std::optional<int> step, stage;
        int cash{}, xp{};
    };
    TapeResult resident_tape(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, std::string_view profile,
        std::string_view blank, std::string_view replacement);
    std::string project_resident_tape(const native_stock_door::Seat& seat, std::string_view profile,
        std::string_view blank, std::string_view replacement);
}
