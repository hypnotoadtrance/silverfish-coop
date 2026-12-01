#pragma once

#include "stock_quest_journal.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_broker_input
{
    struct Quest
    {
        std::string_view id;
        const wchar_t *predecessor, *conversation, *row, *objective, *ping, *reward;
        int choices, cash, debt;
        std::span<const std::wstring_view> issue_flags;
        int response_index{};
        bool scientist{};
        const wchar_t* conversation_root{};
        const wchar_t* response_prerequisite{};
    };

    void install_hooks();
    void uninstall_hooks();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    void clear_scope();
    RC::Unreal::UObject* resident_station(RC::Unreal::UWorld* world, RC::Unreal::UObject* component = nullptr);
    RC::Unreal::UObject* resident_speaker(RC::Unreal::UWorld* world);
    RC::Unreal::UObject* resident_offer_speaker(RC::Unreal::UWorld* world);
    const Quest* quest(std::string_view id);
    bool authored_offer(RC::Unreal::UWorld* world, const Quest& quest);
    // Menu comes from the current local controller's actual top menu.
    const Quest* selected_offer(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* menu, RC::Unreal::UObject* response);
    struct QuestResponse
    {
        std::vector<native_stock_quest_journal::DialogueQuest> activations;
        std::vector<std::string> turnins;
        native_stock_quest_journal::DialogueEffects effects;
    };
    QuestResponse selected_quest_response(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* menu, RC::Unreal::UObject* response, bool host);
}
