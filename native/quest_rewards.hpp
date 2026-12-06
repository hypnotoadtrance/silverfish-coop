#pragma once
#include "loot_escrow.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace RC::LuaMadeSimple
{
    class Lua;
}

namespace RC::Unreal
{
    class UClass;
    class UObject;
    class UWorld;
}

namespace silverfish::native_quest_rewards
{
    using BoardObjectiveGuid = std::array<std::uint32_t, 4>;

    struct BoardObjective
    {
        RC::Unreal::UClass* type{};
        BoardObjectiveGuid guid{};
        int units{};
    };

    struct BoardRedemptionRequest
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *pawn{}, *participant_save{}, *canonical_save{};
        std::wstring_view quest;
        int final_step{}, cash{}, xp{};
        std::span<const BoardObjective> objectives;
        std::span<RC::Unreal::UClass* const> rewards;
        bool report_inventory{};
        bool consume_objectives{true};
    };

    struct BoardAward
    {
        loot_escrow::StockRow row;
        int copies{};
    };

    struct BoardRedemptionResult
    {
        bool redeemed{};
        std::string_view message;
        std::vector<BoardObjectiveGuid> consumed;
        std::vector<BoardAward> awards;
        std::vector<loot_escrow::StockRow> remainders;
    };

    // Call synchronously on the game thread with the live host roster and detached guest save.
    BoardRedemptionResult redeem_board_objectives(const BoardRedemptionRequest& request);
    std::optional<int> stock_debt_voucher_value(RC::Unreal::UClass* type);
    bool scientist_board_qualified(RC::Unreal::UWorld* world, RC::Unreal::UObject* board);
    bool scientist_board_turn_in(RC::Unreal::UWorld* world, RC::Unreal::UObject* board,
        RC::Unreal::UObject* canonical_save, std::string_view quest);
    void update_scientist_guest_drives(RC::Unreal::UWorld* world, RC::Unreal::UObject* private_save);
    bool close_scientist_quinn_shop(RC::Unreal::UWorld* world, RC::Unreal::UObject* save);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool active_dead_drop(RC::Unreal::UObject* canonical_save, RC::Unreal::UObject* item);
    bool active_missing_contact(RC::Unreal::UObject* canonical_save);
}
