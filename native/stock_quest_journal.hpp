#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RC::Unreal { class AActor; class FName; class UClass; class UWorld; class UObject; class UScriptStruct; class FStructProperty; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_quest_journal
{
    inline constexpr std::size_t row_limit = 128;
    inline constexpr std::size_t table_path_limit = 180;
    inline constexpr std::size_t runtime_row_limit = 3 * 1024;
    inline constexpr std::size_t runtime_body_limit = 16 * 1024;
    inline constexpr std::size_t note_limit = 128;
    inline constexpr std::size_t note_row_limit = 4096;
    inline constexpr std::size_t note_body_limit = 48 * 1024;
    inline constexpr std::size_t note_report_limit = note_row_limit + 6;
    inline constexpr std::size_t row_bytes_limit = note_row_limit;
    inline constexpr std::size_t flag_name_limit = 96;
    inline constexpr std::size_t dialogue_effect_limit = 8;
    inline constexpr std::size_t dialogue_flag_limit = 128;
    inline constexpr std::size_t campaign_flag_limit = dialogue_flag_limit + row_limit;
    inline constexpr std::size_t body_limit = row_limit * (131 + table_path_limit + flag_name_limit) +
        runtime_body_limit + campaign_flag_limit * (flag_name_limit + 15) + note_body_limit;

    inline std::pair<std::string_view, std::string_view> split_source(std::string_view source)
    {
        const auto text = source.find('~');
        if (text == source.npos) return {source, {}};
        return {source.substr(0, text), source.substr(text)};
    }

    struct Projection
    {
        std::string_view status;
        std::size_t count{};
    };

    struct QuestTemplate
    {
        std::string id;
        const void* row{};
        std::string source;
    };

    struct DialogueQuest
    {
        std::string id, table;
    };

    struct DialogueFlag
    {
        std::string name;
        std::optional<int> points;
        bool operator==(const DialogueFlag&) const = default;
    };

    struct DialogueReputation
    {
        unsigned faction{};
        int adjustment{};
    };

    struct DialogueEffects
    {
        std::vector<DialogueFlag> flags;
        std::vector<DialogueReputation> reputation;
        bool scripted{};
    };

    bool valid_dialogue_flag(std::string_view name);
    // Null means the callback could not be verified. False means its outcome
    // was verified but the journal could not register the changed flags.
    std::optional<bool> track_stock_callback_flags(RC::Unreal::UObject* save, const std::function<bool()>& callback);

    // Capture the offer while the authored rows are still bound to the current board.
    void describe_offers(RC::Unreal::FStructProperty* offer_type, std::span<QuestTemplate> offers);
    bool paint_runtime_offer(RC::Unreal::UScriptStruct* schema, void* prepared_row, std::string_view source);
    void resolve_followup_tables(RC::Unreal::FStructProperty* quest_type, std::string_view parent,
        const void* active_parent, std::span<QuestTemplate> children);
    bool valid_template_table(std::string_view path);
    const void* loaded_template(RC::Unreal::UScriptStruct* schema, std::string_view id, std::string_view path);

    // The caller supplies the authenticated local snapshot on Unreal's game thread.
    std::string canonical_rows(const session_observation::Snapshot& host);
    bool inactive_or_at_step(RC::Unreal::UObject* canonical, std::string_view quest, int step);
    std::optional<int> active_step(RC::Unreal::UObject* canonical, std::string_view quest);
    std::optional<bool> copy_turnin_preview(RC::Unreal::UObject* save, const RC::Unreal::FName& quest,
        RC::Unreal::FStructProperty* property, void* destination);
    bool active_item_objective(RC::Unreal::UObject* canonical, const RC::Unreal::FName& quest,
        RC::Unreal::UClass* item);
    std::optional<int> save_flag(RC::Unreal::UObject* canonical, std::string_view key);
    struct MissingContactState
    {
        std::optional<int> step;
        int penalty{}, wallet{}, reputation{}, experience{};
    };
    std::optional<MissingContactState> missing_contact_state(RC::Unreal::UObject* canonical);
    inline constexpr std::string_view scientist_map{"/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01"};
    struct ScientistProgress
    {
        unsigned topics{};
        int readings{}, drill{};
        bool operator==(const ScientistProgress&) const = default;
    };
    std::optional<ScientistProgress> scientist_progress(RC::Unreal::UObject* save);
    std::optional<ScientistProgress> merge_scientist_progress(RC::Unreal::UWorld* world,
        RC::Unreal::UObject* save, ScientistProgress incoming, bool host);

    // Rows can carry either a loaded table object path or bounded display data.
    Projection project(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map,
        std::span<const std::string_view> rows, std::span<const std::string_view> activation_receipts = {});
    std::string guest_rows(RC::Unreal::UWorld* world);
    void clear(RC::Unreal::UWorld* world = nullptr);

    void install_photo_hooks();
    void uninstall_photo_hooks();
    void observe_guest_photo(const session_observation::Snapshot& guest);
    std::uint64_t observe_host_photo(const session_observation::Snapshot& host);
    void observe_dialogue_choice(RC::Unreal::UWorld* world, bool host, std::span<DialogueQuest> quests);
    void arm_dialogue_effects(RC::Unreal::UWorld* world, bool host, RC::Unreal::UObject* card, DialogueEffects effects);
    void arm_dialogue_turnins(RC::Unreal::UWorld* world, RC::Unreal::UObject* card, std::vector<std::string> targets,
        std::vector<DialogueQuest> activations);
    std::string_view settle_dialogue(const session_observation::Snapshot& host, std::uint64_t visit,
        std::string_view operation, std::string_view activation, RC::Unreal::AActor* guest);
    std::string_view settle_photo(const session_observation::Snapshot& host, std::uint64_t visit, std::string_view operation,
        std::string_view actor, std::string_view component, std::string_view claim);
}
