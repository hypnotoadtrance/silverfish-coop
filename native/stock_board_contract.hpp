#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::Unreal { class AActor; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }
namespace silverfish::native_stock_quest_journal { struct DialogueQuest; struct DialogueReputation; }

namespace silverfish::stock_board_contract
{
    enum class Source { board, broker_station, broker_dialogue, dialogue_turnin };

    struct Result
    {
        bool accepted{};
        std::string message, row;
    };

    struct DetachedQuestXpResult
    {
        bool applied{};
        std::string_view message;
        int before{}, after{};
        int earned_before{}, earned_after{};
    };

    struct QuestXpState
    {
        int balance{}, earned{};
        bool operator==(const QuestXpState&) const = default;
    };

    // The caller verifies the current roster and owns the operation's retry receipt.
    DetachedQuestXpResult grant_detached_quest_xp(RC::Unreal::UObject* detached_save,
        RC::Unreal::UObject* canonical_save, int amount);

    std::optional<QuestXpState> read_quest_xp(RC::Unreal::UObject* save);
    // Called only during first hydration of the verified private guest save.
    std::string_view initialize_guest_quest_xp(RC::Unreal::UObject* private_save, QuestXpState initial);
    // The caller verifies the exact guest visit and owns the host frame receipt.
    DetachedQuestXpResult project_guest_quest_xp(RC::Unreal::UObject* private_save, int host_earned);

    // Full stock actor name, with the wire's stream: prefix for visible streamed levels.
    RC::Unreal::AActor* resolve_board(RC::Unreal::UWorld* world, std::string_view full_name);
    std::string dialogue_speaker_name(RC::Unreal::UWorld* world, RC::Unreal::UObject* speaker);
    std::optional<std::vector<std::string_view>> dialogue_turnins(RC::Unreal::UObject* save,
        std::span<const native_stock_quest_journal::DialogueQuest> quests);
    // The current campaign save and party visit are checked by the dialogue journal.
    bool apply_dialogue_reputation(RC::Unreal::UWorld* world, RC::Unreal::AActor* pawn,
        RC::Unreal::UObject* save, std::span<const native_stock_quest_journal::DialogueReputation> effects);
    bool stock_turn_in_bindings(RC::Unreal::AActor* board, RC::Unreal::UWorld* world);

    // The bridge authenticates the stock selection in the current visit before calling these.
    Result catalog(const session_observation::Snapshot& host, std::string_view pawn, std::string_view board,
        std::string_view specialized = "-", std::string_view excluded = "-");
    Result action(const session_observation::Snapshot& host, std::string_view pawn, std::string_view board,
        std::string_view quest, std::string_view verb, std::string_view mode,
        std::span<const std::string_view> inspected = {}, Source source = Source::board);
}
