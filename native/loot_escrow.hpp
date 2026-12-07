#pragma once

#include "shared_loot.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::Unreal { class UObject; class UClass; class FStructProperty; }

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace silverfish::loot_escrow
{
    struct StockRow
    {
        std::string guid, class_path, text;
    };

    struct RollRow
    {
        RC::Unreal::UObject* actor{}; // Borrowed for the current game-thread call only.
        StockRow row;
        std::string actor_name;
        int ammo{};
        std::array<double, 9> transform{}; // XYZ, pitch/yaw/roll, XYZ scale.
    };

    struct ClaimResult
    {
        bool accepted{};
        std::string_view status;
        int amount{}, before{}, after{};
        std::string inventory_guid;
        std::optional<StockRow> inventory;
    };

    // These calls operate on a verified live roll or a detached stock scratch save.
    // An empty result is success. Output, and the one-use roll, are committed together.
    std::string_view export_stock_roll(RC::Unreal::UObject* crate, const shared_loot::ContainerAddresses& outputs,
                                      std::size_t slots, std::vector<RollRow>& rows);
    std::string_view import_stock_rows(RC::Unreal::UObject* scratch, std::size_t capacity,
                                       std::span<const StockRow> rows);
    ClaimResult claim_stock_row(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
                                RC::Unreal::UObject* stock, RC::Unreal::UObject* scratch,
                                RC::Unreal::UObject* crate, std::string_view guid, std::size_t detached_capacity);

    // A local stock drop already debited the source. Only update the host's
    // detached copy of a guest backpack and verify the typed escrow row.
    std::string_view adopt_stock_drop(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* stock, RC::Unreal::UObject* scratch,
        std::string_view guid, int quantity, int ammo, std::string_view split_source = {}, int split_remaining = 0);
    ClaimResult claim_dropped_stock_row(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* stock, RC::Unreal::UObject* scratch,
        std::string_view guid, std::string_view pickup_flag = {});
    // Build a stock physics actor without taking ownership of the escrow row.
    struct StockDropBody
    {
        std::optional<RollRow> item;
        std::string_view error;
    };
    StockDropBody materialize_stock_drop(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* stock, RC::Unreal::UObject* scratch, std::string_view guid,
        const std::array<double, 9>& transform);

    struct PlacedSourceChange
    {
        std::function<bool()> apply, settled, restore;
    };

    struct PlacedStockRow
    {
        StockRow item;
        bool stacks;
    };

    // Commit the exact inventory row and the corresponding world change together.
    ClaimResult claim_placed_stock_item(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, RC::Unreal::UObject* actor,
        const PlacedSourceChange& source, bool auto_equip = false);
    std::optional<PlacedStockRow> capture_placed_stock_item(RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* actor);
    ClaimResult claim_retained_placed_stock_item(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, const PlacedStockRow& item,
        const PlacedSourceChange& source, bool auto_equip);
    // For a stock interaction whose authored recipe creates an item from class defaults.
    ClaimResult claim_placed_stock_defaults(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, RC::Unreal::UObject* canonical, RC::Unreal::UClass* type,
        const PlacedSourceChange& source);
    // Read from an exact stock InventoryItem_Struct. The actor form also verifies
    // the fields copied by the stock SpawnItemActor call.
    std::optional<StockRow> export_stock_inventory_row(RC::Unreal::UObject* save,
        RC::Unreal::FStructProperty* schema, const void* value);
    std::optional<RollRow> export_stock_drop(RC::Unreal::UObject* save, RC::Unreal::FStructProperty* schema,
        const void* value, RC::Unreal::UObject* actor);
    std::optional<RollRow> export_stock_actor_drop(RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        RC::Unreal::UObject* actor);
    bool convert_stock_item(RC::Unreal::UObject* pawn, RC::Unreal::UObject* actor, void* initialized_row);
    bool stock_stack_matches(RC::Unreal::UObject* pawn, RC::Unreal::FStructProperty* row,
                             const void* previous, const void* expected, int difference);
    bool calculate_stock_stack(RC::Unreal::UObject* pawn, RC::Unreal::FStructProperty* row,
                               const void* previous, void* calculated, int difference);
    bool backpack_has_class(RC::Unreal::UObject* save, RC::Unreal::UClass* item_class);
    bool selected_tool_guid(RC::Unreal::UObject* save, RC::Unreal::UClass* type, std::string& guid);
    bool sealed_package_guid(RC::Unreal::UObject* save, std::string& guid);
    bool capture_sealed_package(RC::Unreal::UObject* pawn, RC::Unreal::UObject* package, std::uintptr_t scratch,
                                std::string& guid);
    bool verify_sealed_package(std::uintptr_t scratch, std::string_view guid, RC::Unreal::UObject* pawn = nullptr,
                               RC::Unreal::UObject* package = nullptr);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
