#pragma once

#include <array>
#include <cstdint>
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
        // Stock debt vouchers apply immediately and never enter the recipient's inventory.
        bool immediate_voucher{};
    };

    struct BoardRedemptionResult
    {
        bool redeemed{};
        std::string_view message;
        std::vector<BoardObjectiveGuid> consumed;
    };

    // Call synchronously on the game thread with the live host roster and detached guest save.
    BoardRedemptionResult redeem_board_objectives(const BoardRedemptionRequest& request);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool active_dead_drop(RC::Unreal::UObject* canonical_save, RC::Unreal::UObject* item);
    bool active_missing_contact(RC::Unreal::UObject* canonical_save);
}
