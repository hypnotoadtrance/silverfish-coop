#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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

    std::optional<StockRespawnFrame> resident_stock_respawns(RC::Unreal::UWorld* world,
        RC::Unreal::UObject* canonical, std::uint64_t known_revision);

    std::optional<ResidentSource> resident_source(RC::Unreal::UWorld* world, RC::Unreal::UObject* focus);
    std::optional<ResidentSource> resident_nearby_source(RC::Unreal::UWorld* world, RC::Unreal::UObject* screen,
        RC::Unreal::UObject* pawn, const std::array<std::uint32_t, 4>& guid);
    // The caller authenticates the current session/visit and exact host or detached guest save.
    loot_escrow::ClaimResult claim_resident(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, std::string_view source, std::string_view class_path,
        int& respawn_mode);
    bool preview_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool restore_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    bool retire_resident(RC::Unreal::UWorld* world, std::string_view source, std::string_view class_path);
    void maintain_resident_previews(RC::Unreal::UWorld* current);
    bool queue_nearby_pickup(RC::Unreal::UObject* screen, RC::Unreal::UObject* pawn,
                             const std::array<std::uint32_t, 4>& guid);
    RC::Unreal::UWorld* qualify_mindcore_results(std::uintptr_t pawn, std::uintptr_t detached, std::uintptr_t canonical,
                                               std::string_view guid);
}
