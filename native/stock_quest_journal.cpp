#include "stock_quest_journal.hpp"

#include "content_paths.hpp"
#include "guest_join.hpp"
#include "host_resume.hpp"
#include "local_bridge.hpp"
#include "quest_rewards.hpp"
#include "session_observation.hpp"
#include "stock_board_contract.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace journal = silverfish::native_stock_quest_journal;

namespace
{
    namespace U = RC::Unreal;
    namespace join = silverfish::native_guest_join;
    namespace census = silverfish::session_observation;

    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto table_path = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
    constexpr auto quest_path = STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct");
    constexpr auto item_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr int sparse_limit = 1024;
    constexpr int flag_limit = 16384;
    constexpr int detail_limit = 128;
    constexpr int nullified_quest_step = -7;

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    template <typename T, typename Owner>
    T* field(Owner* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        auto* type = live(object) ? object->GetClassPrivate() : nullptr;
        return type && type == find<U::UClass>(path);
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = live(owner) ? field<U::FObjectProperty>(owner, name) : nullptr;
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool usable(const U::FScriptMap* data, int limit)
    {
        return data && data->Num() >= 0 && data->Num() <= data->GetMaxIndex() && data->GetMaxIndex() <= limit;
    }

    struct NameMap
    {
        U::FMapProperty* map{};
        U::FNameProperty* key{};
        U::FScriptMapLayout layout{};

        bool bind(U::UObject* save, const U::TCHAR* name, U::FProperty* value, int limit)
        {
            map = field<U::FMapProperty>(save, name);
            key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
            if (!value || !key || key->GetArrayDim() != 1 || key->GetSize() != sizeof(U::FName) ||
                key->GetOffset_Internal() != 0 || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash) ||
                value->GetArrayDim() != 1) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            return value->GetOffset_Internal() == layout.ValueOffset && usable(data(save), limit);
        }

        U::FScriptMap* data(U::UObject* save) const { return map->ContainerPtrToValuePtr<U::FScriptMap>(save); }
        auto hash() const { return [this](const void* raw) { return key->GetValueTypeHash(raw); }; }
        auto equal() const { return [this](const void* first, const void* second) { return key->Identical(first, second); }; }

        void* find_value(U::FScriptMap* data, const U::FName& name) const
        {
            return data->FindValue(&name, layout, hash(), equal());
        }

        void* add(U::FScriptMap* data, const U::FName& name, U::FProperty* row) const
        {
            return data->FindOrAdd(&name, layout, hash(), equal(), [&](void* key_value, void* row_value) {
                key->InitializeValue(key_value);
                key->SetPropertyValue(key_value, name);
                row->InitializeValue(row_value);
            });
        }
    };

    struct QuestMap
    {
        U::UScriptStruct* type{};
        U::FStructProperty* row{};
        U::FIntProperty *step{}, *final{};
        U::FIntProperty *cash{}, *xp{};
        U::FBoolProperty* consumed{};
        U::FArrayProperty* rewards{};
        U::FClassProperty* reward{};
        U::FNameProperty* track{};
        NameMap entries;
        std::array<U::FProperty*, 11> display{};

        bool bind_steps()
        {
            step = field<U::FIntProperty>(type, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
            final = field<U::FIntProperty>(type, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
            return step && step->GetSize() == sizeof(int) && final && final->GetSize() == sizeof(int);
        }

        bool bind(U::UObject* save)
        {
            if (!exact(save, save_path)) return false;
            type = find<U::UScriptStruct>(quest_path);
            auto* quests = field<U::FMapProperty>(save, STR("ActiveQuests"));
            row = quests ? U::CastField<U::FStructProperty>(quests->GetValueProp()) : nullptr;
            track = field<U::FNameProperty>(type, STR("TrackFlag_ForStep_111_31112EA54B887C1D869E1291BC819774"));
            return type && row && row->GetStruct().Get() == type && row->GetSize() == type->GetStructureSize() &&
                bind_steps() &&
                track && track->GetSize() == sizeof(U::FName) && entries.bind(save, STR("ActiveQuests"), row, sparse_limit);
        }

        U::FArrayProperty* objective_items() const
        {
            auto* items = field<U::FArrayProperty>(type, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
            auto* objective = items ? U::CastField<U::FClassProperty>(items->GetInner()) : nullptr;
            auto* item_type = find<U::UClass>(item_path);
            return item_type && objective && objective->GetArrayDim() == 1 &&
                objective->GetMetaClass().Get() == item_type ? items : nullptr;
        }

        bool bind_display()
        {
            auto* name = field<U::FTextProperty>(type, STR("DisplayName_2_7285E7CE446EB084E06391BFCE927182"));
            auto* giver = field<U::FTextProperty>(type, STR("QuestGiver_37_600BE36F48EDD8652F17A2B41BEFDEA0"));
            auto* kind = field<U::FByteProperty>(type, STR("QuestType_47_1031681D471E9929E30B17985E174BBE"));
            auto* icon = field<U::FObjectProperty>(type, STR("Icon_91_1888AD0747DA23F500530E9AAC14D830"));
            auto* descriptions = field<U::FArrayProperty>(type, STR("Descriptions_ByStep_20_CE78450B4708786A5D7D71BFE2D3DE0B"));
            auto* images = field<U::FArrayProperty>(type, STR("Images_ByStep_92_0AB9A29B482457A8FB719ABB327DDD56"));
            auto* objectives = objective_items();
            cash = field<U::FIntProperty>(type, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
            xp = field<U::FIntProperty>(type, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
            consumed = field<U::FBoolProperty>(type, STR("ObjectiveItemsAreConsumed_61_4669760345DABF3B531CBF8AFABA6333"));
            rewards = field<U::FArrayProperty>(type, STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A"));
            reward = rewards ? U::CastField<U::FClassProperty>(rewards->GetInner()) : nullptr;
            auto* base_item = find<U::UClass>(item_path);
            auto* texture_type = find<U::UClass>(STR("/Script/Engine.Texture2D"));
            auto* detail = descriptions ? U::CastField<U::FTextProperty>(descriptions->GetInner()) : nullptr;
            auto* image = images ? U::CastField<U::FObjectProperty>(images->GetInner()) : nullptr;
            if (!name || !giver || !kind || !texture_type || !objectives || !icon ||
                icon->GetPropertyClass().Get() != texture_type || !detail || detail->GetArrayDim() != 1 ||
                !image || image->GetArrayDim() != 1 || image->GetPropertyClass().Get() != texture_type ||
                !cash || !xp || !consumed || !base_item || !reward || reward->GetArrayDim() != 1 ||
                reward->GetMetaClass().Get() != base_item || !bind_steps()) return false;
            display = {name, giver, kind, icon, descriptions, images, objectives, cash, xp, consumed, rewards};
            return true;
        }

        bool valid_details(const void* source) const
        {
            for (auto* property : std::span{display}.subspan(4, 3))
            {
                auto* array = U::CastField<U::FArrayProperty>(property);
                const U::FScriptArrayHelper fields(array, array->ContainerPtrToValuePtr<void>(source));
                if (fields.Num() < 0 || fields.Num() > detail_limit) return false;
            }
            return true;
        }

        bool same_display(const void* first, const void* second) const
        {
            return valid_details(first) && valid_details(second) && std::ranges::all_of(display, [&](auto* field) {
                return field->Identical(field->template ContainerPtrToValuePtr<void>(first),
                    field->template ContainerPtrToValuePtr<void>(second));
            });
        }

        bool same_definition(const void* first, const void* second) const
        {
            if (!first || !second || !step) return false;
            // The journal can advance while retaining its original definition.
            for (auto* property : U::TFieldRange<U::FProperty>(type, U::EFieldIterationFlags::None))
                if (property != step && !property->Identical_InContainer(first, second)) return false;
            return true;
        }

        void write_definition(void* destination, const void* source, int current, int objective_step,
            const U::FName& tracker) const
        {
            // A resolved table row includes authored effects and follow-up quests.
            // A fallback row already contains only the fields received from the host.
            row->CopyCompleteValue(destination, source);
            track->SetPropertyValueInContainer(destination, tracker);
            step->SetPropertyValueInContainer(destination, current);
            final->SetPropertyValueInContainer(destination, objective_step);
        }
    };

    U::UDataTable* stock_table(const QuestMap& quests)
    {
        auto* source = find<U::UDataTable>(table_path);
        return exact(source, STR("/Script/Engine.DataTable")) &&
            source->GetRowStruct().Get() == quests.type ? source : nullptr;
    }

    struct Row
    {
        std::string id;
        int step{}, final{};
        std::string source;
        std::string tracker;
        bool verified_template{};
        bool operator==(const Row&) const = default;
    };

    struct ProjectionState
    {
        U::FWeakObjectPtr world, save;
        std::string visit, map;
        std::vector<Row> rows;
        std::vector<journal::DialogueFlag> flags;
        std::vector<std::string> notes;
    };

    ProjectionState last;

    constexpr bool alnum(char byte)
    {
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9');
    }

    bool valid_id(std::string_view id)
    {
        return !id.empty() && id.size() <= 96 && (alnum(id.front()) || id.front() == '_') &&
            std::ranges::all_of(id, [](char byte) { return alnum(byte) || byte == '_' || byte == '-' || byte == '.'; });
    }

    bool valid_table_path(std::string_view path)
    {
        return silverfish::content_paths::object_path(path, journal::table_path_limit);
    }

    U::UDataTable* mounted_table(const QuestMap& quests, std::string_view path)
    {
        auto* table = find<U::UDataTable>(RC::to_wstring(path).c_str());
        return live(table) && table->GetRowStruct().Get() == quests.type &&
            RC::to_utf8_string(table->GetPathName()) == path ? table : nullptr;
    }

    U::UDataTable* load_cooked_quest_table(std::string_view path)
    {
        if (!valid_table_path(path)) return nullptr;
        auto* type = find<U::UClass>(STR("/Script/Engine.DataTable"));
        auto* package = type ? type->GetOuterPrivate() : nullptr;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_type = find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        // The engine can expose the registry through its default object.
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!package || !registry || !registry_type || !registry->IsA(registry_type) ||
            registry->IsUnreachable() || registry->HasAnyFlags(destroyed)) return nullptr;
        const auto wide = RC::to_wstring(path);
        auto data = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(
            U::FName{wide.c_str(), U::FNAME_Add}, true);
        const auto export_separator = wide.rfind(STR('.'));
        if (data.PackageName().ToString() != wide.substr(0, export_separator) ||
            data.AssetName().ToString() != wide.substr(export_separator + 1) ||
            data.AssetClassPath().GetPackageName() != package->GetFName() ||
            data.AssetClassPath().GetAssetName() != type->GetFName()) return nullptr;
        auto* loaded = U::UAssetRegistryHelpers::GetAsset(data);
        return live(loaded) && loaded->GetClassPrivate() == type && loaded->GetPathName() == wide
            ? static_cast<U::UDataTable*>(loaded) : nullptr;
    }

    struct LoadedQuestTable
    {
        U::UDataTable* table;
        std::string path;
    };

    std::vector<LoadedQuestTable> mounted_quest_tables(const QuestMap& quests, U::UDataTable* stock)
    {
        std::vector<LoadedQuestTable> result;
        auto* type = find<U::UClass>(STR("/Script/Engine.DataTable"));
        if (!type || !U::FUObjectHashTables::IsAvailable()) return result;
        U::FUObjectHashTables::Get().ForEachObjectOfClassIncludingDerived(type, [&](U::UObjectBase* candidate) {
            auto* table = static_cast<U::UDataTable*>(candidate);
            if (table == stock || !live(table) || table->GetRowStruct().Get() != quests.type) return;
            auto path = RC::to_utf8_string(table->GetPathName());
            if (valid_table_path(path) && result.size() <= journal::row_limit) result.push_back({table, std::move(path)});
        });
        if (result.size() > journal::row_limit) result.clear();
        return result;
    }

    std::string mounted_source(const QuestMap& quests, std::span<const LoadedQuestTable> tables,
        U::FName key, const void* active, U::FStructProperty* offer_type = nullptr)
    {
        std::string result;
        for (const auto& source : tables)
        {
            const auto* row = source.table->FindRowUnchecked(key);
            if (!row || !quests.valid_details(row) ||
                !(offer_type ? offer_type->Identical(row, active) : quests.same_definition(row, active))) continue;
            if (!result.empty()) return {};
            result = source.path;
        }
        return result;
    }

    std::string wire_id(const U::FName& key)
    {
        if (key.IsNone()) return {};
        auto id = RC::to_utf8_string(std::wstring_view{key.ToString()});
        // The package spelling can reach the stock FName pool first.
        if (id == "Note_FarmHouse") id = "Note_Farmhouse";
        return valid_id(id) ? id : std::string{};
    }

    std::optional<U::FName> known_name(std::string_view id)
    {
        if (!valid_id(id)) return {};
        const auto name = RC::to_wstring(id);
        const U::FName key(name.c_str(), U::FNAME_Find);
        return wire_id(key) == id ? std::optional{key} : std::nullopt;
    }

    std::optional<int> number(std::string_view text)
    {
        int result{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return {};
        return result;
    }

#include "quest_journal_runtime_display.inc"

    struct PropertyDeleter
    {
        U::FProperty* property;
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using PropertyValue = std::unique_ptr<void, PropertyDeleter>;

    struct RequestRow
    {
        Row row;
        U::FName key;
        const void* definition;
        PropertyValue runtime_definition;
    };

    std::optional<Row> parse(std::string_view text)
    {
        const auto name_end = text.find('|');
        const auto step_end = name_end == text.npos ? text.npos : text.find('|', name_end + 1);
        if (step_end == text.npos || !valid_id(text.substr(0, name_end))) return {};
        const auto step = number(text.substr(name_end + 1, step_end - name_end - 1));
        const auto table_start = text.find('|', step_end + 1);
        const auto final = number(text.substr(step_end + 1,
            table_start == text.npos ? text.npos : table_start - step_end - 1));
        if (!step || !final || *final <= 0) return {};
        auto source = table_start == text.npos ? std::string_view{} : text.substr(table_start + 1);
        std::string_view tracker;
        if (!source.starts_with('!'))
        {
            const auto next = source.find('|');
            if (next != source.npos)
            {
                if (next == 0) return {};
                tracker = source.substr(next + 1);
                source = source.substr(0, next);
                if (!tracker.starts_with('!')) return {};
            }
        }
        else
        {
            tracker = source;
            source = {};
        }
        const auto [path, display] = journal::split_source(source);
        if ((!path.empty() && !valid_table_path(path)) || display.size() > journal::runtime_row_limit ||
            (source.empty() && tracker.empty() && table_start != text.npos)) return {};
        if (!tracker.empty())
        {
            tracker.remove_prefix(1);
            if (*step < 0 || !journal::valid_dialogue_flag(tracker)) return {};
        }
        return Row{std::string{text.substr(0, name_end)}, *step, *final, std::string{source}, std::string{tracker}};
    }

    void append_rows(std::string& data, std::span<const Row> rows)
    {
        for (const auto& row : rows)
        {
            data.append(std::format("native-stock-quest-row\t{}\t{}\t{}", row.id, row.step, row.final));
            if (!row.source.empty()) data.append("\t").append(row.source);
            if (!row.tracker.empty()) data.append("\t!").append(row.tracker);
            data.push_back('\n');
        }
    }

    bool current_save(U::UWorld* world, U::AActor* pawn, U::UObject* controller, U::UObject* save)
    {
        auto* instance = object(world, STR("OwningGameInstance"));
        return exact(instance, instance_path) && exact(save, save_path) && live(pawn) && live(controller) &&
            pawn->GetWorld() == world && object(controller, STR("Pawn")) == pawn &&
            object(pawn, STR("Controller")) == controller && object(pawn, STR("Save")) == save &&
            object(instance, STR("SaveSlot_Ref")) == save;
    }

    U::UObject* host_save(const census::Snapshot& host)
    {
        if (!live(host.world) || !live(host.driver) || host.server_connection || host.pawns.empty() ||
            object(host.world, STR("NetDriver")) != host.driver || object(host.driver, STR("World")) != host.world ||
            !field<U::FObjectProperty>(host.driver, STR("ServerConnection")) ||
            object(host.driver, STR("ServerConnection"))) return nullptr;
        const auto& local = host.pawns.front();
        auto* role = field<U::FByteProperty>(local.actor, STR("Role"));
        return local.guest_slot == 0 && local.controller == host.controller && role &&
            role->GetPropertyValueInContainer(local.actor) == 3 &&
            current_save(host.world, local.actor, host.controller, local.save) ? local.save : nullptr;
    }

    U::UObject* guest_save(U::UWorld* world, std::string_view visit, std::string_view map)
    {
        const auto seat = join::clock_seat(world, visit, map);
        return seat && current_save(world, seat->pawn, seat->controller, seat->save) ? seat->save : nullptr;
    }

#include "stock_narrative_journal.inc"
#include "stock_quest_campaign_flags.inc"
#include "stock_quest_photo.inc"

    std::optional<std::vector<Row>> collect(U::UObject* save, QuestMap& quests, U::UDataTable* table,
        const DialogueFlagMap& flags, std::vector<journal::DialogueFlag>& shared)
    {
        std::optional<std::vector<LoadedQuestTable>> mounted;
        const auto* rows = quests.entries.data(save);
        std::vector<Row> result;
        std::vector<std::pair<std::size_t, const void*>> mounted_rows;
        std::size_t runtime_bytes{};
        std::optional<bool> display_bound;
        const auto append_display = [&](std::string& source, const void* row) {
            if (!display_bound.value_or(false) || runtime_bytes >= journal::runtime_body_limit) return;
            auto encoded = capture_runtime_offer(quests, row);
            const auto remaining = journal::runtime_body_limit - runtime_bytes;
            if (encoded.empty() || encoded.size() > remaining) encoded = capture_runtime_display(quests, row);
            if (encoded.size() > remaining) return;
            source.append(encoded);
            runtime_bytes += encoded.size();
        };
        for (int index = 0; index < rows->GetMaxIndex(); ++index)
        {
            if (!rows->IsValidIndex(index)) continue;
            const auto* entry = rows->GetData(index, quests.entries.layout);
            const auto key = quests.entries.key->GetPropertyValue(entry);
            auto id = wire_id(key);
            if (id.empty()) continue;
            const auto* data = quests.row->ContainerPtrToValuePtr<void>(entry);
            const auto final = quests.final->GetPropertyValueInContainer(data);
            if (final <= 0) continue;
            std::string source;
            auto step = quests.step->GetPropertyValueInContainer(data);
            const auto* stock = table->FindRowUnchecked(key);
            if (!display_bound.has_value()) display_bound = quests.bind_display();
            if (*display_bound && !quests.same_definition(stock, data))
            {
                if (!mounted) mounted = mounted_quest_tables(quests, table);
                source = mounted_source(quests, *mounted, key, data);
            }
            if (!source.empty()) mounted_rows.emplace_back(result.size(), data);
            else if (!stock || (*display_bound && (!quests.same_display(stock, data) ||
                     (step == nullified_quest_step && quests.final->GetPropertyValueInContainer(stock) != final))))
            {
                append_display(source, data);
                if (source.empty()) continue;
            }
            std::string tracker;
            const auto flag = quests.track->GetPropertyValueInContainer(data);
            if (!flag.IsNone())
            {
                const auto points = flags.read(flag);
                if (step >= 0 && points) step = *points;
                auto name = RC::to_utf8_string(flag.ToString());
                if (journal::valid_dialogue_flag(name))
                {
                    if (std::ranges::find(shared, name, &journal::DialogueFlag::name) == shared.end())
                        shared.push_back({name, points});
                    // The stock menu can otherwise replace a completed or failed step with the counter.
                    if (step >= 0) tracker = std::move(name);
                }
            }
            if (result.size() == journal::row_limit) return {};
            result.push_back({std::move(id), step, final, std::move(source), std::move(tracker)});
        }
        // A mounted row can travel as a reference alone. Reserve display space
        // for runtime-only rows before spending any on optional fallback text.
        for (const auto& [index, data] : mounted_rows) append_display(result[index].source, data);
        std::ranges::sort(result, {}, &Row::id);
        std::ranges::sort(shared, {}, &journal::DialogueFlag::name);
        return result;
    }

    constexpr std::array scientist_topics{STR("Topic_PostHuman"), STR("Topic_Threshold"), STR("Topic_EatherDrill"),
        STR("Topic_DrillData"), STR("Topic_MicroDrill"), STR("Topic_DrillLab"), STR("Topic_DrillReverseOrder")};
    constexpr std::array scientist_milestones{STR("Mosby_SM_Readings"), STR("Mosby_DrillTest")};

    struct ScientistFlags
    {
        NameMap map;
        U::FIntProperty* value{};
        U::FScriptMap* data{};

        explicit ScientistFlags(U::UObject* save)
        {
            if (!exact(save, save_path)) return;
            auto* property = field<U::FMapProperty>(save, STR("Flags"));
            value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
            if (value && value->GetSize() == sizeof(int) && map.bind(save, STR("Flags"), value, flag_limit))
                data = map.data(save);
        }

        int read(const U::TCHAR* name) const
        {
            const U::FName key{name, U::FNAME_Find};
            const auto* entry = key.IsNone() ? nullptr : map.find_value(data, key);
            return entry ? value->GetPropertyValue(entry) : 0;
        }

        bool raise(const U::TCHAR* name, int wanted) const
        {
            if (wanted <= read(name)) return true;
            const U::FName key{name, U::FNAME_Find};
            if (key.IsNone()) return false;
            auto* entry = map.find_value(data, key);
            if (!entry && data->GetMaxIndex() < flag_limit) entry = map.add(data, key, value);
            if (!entry) return false;
            value->SetPropertyValue(entry, wanted);
            return value->GetPropertyValue(entry) == wanted;
        }

        std::optional<journal::ScientistProgress> read() const
        {
            if (!data) return {};
            journal::ScientistProgress state;
            for (std::size_t i = 0; i < scientist_topics.size(); ++i)
                if (read(scientist_topics[i]) > 0) state.topics |= 1u << i;
            state.readings = read(scientist_milestones[0]);
            state.drill = read(scientist_milestones[1]);
            return state.readings >= 0 && state.readings <= 2 && state.drill >= 0 && state.drill <= 3 ?
                std::optional{state} : std::nullopt;
        }
    };

    bool sync_mosby_progress(U::UObject* save, std::span<const Row> rows)
    {
        const auto completed = [&](std::string_view quest) {
            const auto row = std::ranges::find(rows, quest, &Row::id);
            return row != rows.end() && row->step == -10 && row->final == 2;
        };
        const bool readings = completed("Clt_Tape_StoneMaze_01");
        const bool drill = completed("Clt_DrillHead");
        if (!readings && !drill) return true;

        auto* property = field<U::FMapProperty>(save, STR("Flags"));
        auto* stage = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
        NameMap flags;
        if (!stage || stage->GetSize() != sizeof(int) || !flags.bind(save, STR("Flags"), stage, flag_limit))
            return false;
        auto* values = flags.data(save);
        const auto retain = [&](const U::TCHAR* name) {
            const U::FName key{name, U::FNAME_Find};
            if (key.IsNone()) return false;
            auto* slot = flags.find_value(values, key);
            if (!slot && values->GetMaxIndex() < flag_limit) slot = flags.add(values, key, stage);
            if (!slot) return false;
            if (stage->GetPropertyValue(slot) < 1) stage->SetPropertyValue(slot, 1);
            return stage->GetPropertyValue(slot) >= 1;
        };

        // A completed stock Readings turn-in enables Mosby's follow-up.
        // A guest may already have heard it and reached stage 2 locally.
        return (!readings || retain(STR("Mosby_SM_Readings"))) && (!drill || retain(STR("Mosby_DrillTest")));
    }

    journal::Projection apply(U::UWorld* world, std::string_view visit, std::string_view map,
        std::span<const std::string_view> rows, std::span<const std::string_view> activation_receipts)
    {
        if (rows.size() > journal::row_limit + journal::campaign_flag_limit + journal::note_limit ||
            !silverfish::world_path::package(map))
            return {"native_quest_journal_invalid_payload"};
        auto* save = guest_save(world, visit, map);
        QuestMap quests;
        if (!save || !quests.bind(save) || !quests.bind_display()) return {"native_quest_journal_scope_unavailable"};
        auto* table = stock_table(quests);
        if (!table) return {"native_quest_journal_stock_catalog_unavailable"};

        const bool activation_scope = photo_guest.world.Get() == world && photo_guest.save.Get() == save &&
            photo_guest.visit == visit && photo_guest.map == map;
        std::vector<std::uint64_t> settled;
        if (!activation_receipts.empty())
        {
            if (!activation_scope || activation_receipts.size() != 3 || photo_guest.scope != activation_receipts[0] ||
                photo_guest.pawn != activation_receipts[1]) return {"native_quest_journal_scope_unavailable"};
            for (const auto field : std::views::split(activation_receipts[2], ','))
            {
                const std::string_view value{field.begin(), field.end()};
                std::uint64_t sequence{};
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), sequence);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !sequence ||
                    settled.size() == photo_queue_limit || (!settled.empty() && sequence <= settled.back()))
                    return {"native_quest_journal_invalid_payload"};
                settled.push_back(sequence);
            }
        }

        auto* current = quests.entries.data(save);
        const bool same_projection = last.world.Get() == world && last.save.Get() == save &&
            last.visit == visit && last.map == map;
        std::vector<RequestRow> requested;
        std::vector<std::string> received;
        requested.reserve(rows.size());
        received.reserve(rows.size());
        std::size_t runtime_bytes{};
        std::size_t quest_count{};
        bool deferred_definition{};
        std::vector<journal::DialogueFlag> flags;
        std::vector<std::string> notes;
        std::size_t note_bytes{};
        for (const auto text : rows)
        {
            if (text.starts_with('#'))
            {
                note_bytes += text.size();
                if (notes.size() == journal::note_limit || note_bytes > journal::note_body_limit)
                    return {"native_quest_journal_invalid_payload"};
                notes.emplace_back(text);
                continue;
            }
            if (text.starts_with('!'))
            {
                auto flag = parse_dialogue_flag(text.substr(1), '|', true);
                if (!flag || flags.size() == journal::campaign_flag_limit)
                    return {"native_quest_journal_invalid_payload"};
                flags.emplace_back(std::move(*flag));
                continue;
            }
            if (++quest_count > journal::row_limit) return {"native_quest_journal_invalid_payload"};
            auto value = parse(text);
            if (!value || std::ranges::find(received, value->id) != received.end())
                return {"native_quest_journal_invalid_payload"};
            received.push_back(value->id);

            const auto [path, display_source] = journal::split_source(value->source);
            runtime_bytes += display_source.size();
            if (runtime_bytes > journal::runtime_body_limit) return {"native_quest_journal_invalid_payload"};
            if (display_source.empty() || !path.empty())
            {
                auto* source = path.empty() ? table : mounted_table(quests, path);
                const auto key = known_name(value->id);
                const auto* definition = source && key ? source->FindRowUnchecked(*key) : nullptr;
                if (definition && quests.valid_details(definition))
                {
                    value->verified_template = !path.empty();
                    requested.push_back({std::move(*value), *key, definition, {}});
                    continue;
                }
                if (path.empty()) return {"native_quest_journal_invalid_payload"};
                if (!source && same_projection && key)
                {
                    const auto prior = std::ranges::find(last.rows, value->id, &Row::id);
                    const auto* existing = quests.entries.find_value(current, *key);
                    // The table path identifies the authored row. Preview bytes can change
                    // with the host's display budget without changing that identity.
                    // Keep the last preview if this update carries progress alone.
                    if (prior != last.rows.end() && journal::split_source(prior->source).first == path &&
                        (prior->verified_template || display_source.empty()) && existing &&
                        quests.final->GetPropertyValueInContainer(existing) == prior->final &&
                        quests.valid_details(existing))
                    {
                        value->verified_template = prior->verified_template;
                        deferred_definition = true;
                        requested.push_back({std::move(*value), *key, existing, {}});
                        continue;
                    }
                }
            }
            if (!display_source.empty())
            {
                const auto wide = RC::to_wstring(value->id);
                const U::FName key{wide.c_str(), U::FNAME_Add};
                if (wire_id(key) != value->id || !runtime_text_layout(quests)) continue;
                PropertyValue definition{quests.row->AllocateAndInitializeValue(), {quests.row}};
                if (!definition) continue;
                bool pending_assets{};
                if (display_source.find('^') != std::string_view::npos)
                {
                    if (!write_runtime_offer(quests, definition.get(), display_source, false, &pending_assets)) continue;
                }
                else
                {
                    const auto display = decode_runtime_display(display_source);
                    if (!display) return {"native_quest_journal_invalid_payload"};
                    if (!write_runtime_display(quests, definition.get(), *display, &pending_assets)) continue;
                }
                deferred_definition |= !path.empty() || pending_assets;
                requested.push_back({std::move(*value), key, definition.get(), std::move(definition)});
            }
        }
        std::ranges::sort(requested, {}, [](const RequestRow& row) -> const auto& { return row.row.id; });

        PropertyValue prepared{quests.entries.map->AllocateAndInitializeValue(), {quests.entries.map}};
        if (!prepared) return {"native_quest_journal_staging_unavailable"};
        auto* replacement = static_cast<U::FScriptMap*>(prepared.get());
        // Preserve unrelated local rows. The incoming host rows decide which
        // verified definitions are retained and which mirrored rows are retired.
        for (int index = 0; index < current->GetMaxIndex(); ++index)
        {
            if (!current->IsValidIndex(index)) continue;
            const auto* existing = current->GetData(index, quests.entries.layout);
            const auto key = quests.entries.key->GetPropertyValue(existing);
            const auto id = wire_id(key);
            if (std::ranges::any_of(requested, [&](const auto& entry) { return entry.key == key; })) continue;
            const auto activation = std::ranges::find_if(photo_guest.dialogue, [&](const auto& entry) {
                return entry.quest.id == id;
            });
            const auto* local_row = quests.row->ContainerPtrToValuePtr<void>(existing);
            bool provisional = false;
            if (activation_scope && activation != photo_guest.dialogue.end())
            {
                const auto& path = activation->quest.table;
                const auto* source = journal::loaded_template(quests.type, id, path);
                // The report was only queued after comparing the live row with its
                // authored definition. Keep the same row while that table is unloaded.
                provisional = quests.same_definition(local_row, source) || (activation->sequence &&
                    !find<U::UObject>(RC::to_wstring(path).c_str()) && quests.valid_details(local_row));
            }
            if (provisional)
            {
                // A host frame can be older than the guest's activation. Keep
                // only this row until the host publishes it or settles its report.
                if (std::ranges::binary_search(settled, activation->sequence)) continue;
            }
            else if ((!id.empty() && table->FindRowUnchecked(key)) ||
                (last.save.Get() == save && std::ranges::any_of(last.rows, [&](const auto& prior) {
                    return !prior.source.empty() && prior.id == id;
                }))) continue;
            if (replacement->Num() + requested.size() >= sparse_limit)
                return {"native_quest_journal_staging_limit"};
            auto* kept = quests.entries.add(replacement, key, quests.row);
            if (!kept) return {"native_quest_journal_staging_unavailable"};
            quests.row->CopyCompleteValue(kept, local_row);
        }
        std::vector<Row> expected;
        expected.reserve(requested.size());
        for (const auto& entry : requested)
        {
            U::FName tracker;
            if (!entry.row.tracker.empty())
            {
                const auto shared = std::ranges::find(flags, entry.row.tracker, &journal::DialogueFlag::name);
                if (shared == flags.end() || (shared->points && *shared->points != entry.row.step))
                    return {"native_quest_journal_invalid_payload"};
                tracker = U::FName{RC::to_wstring(entry.row.tracker).c_str(), U::FNAME_Add};
                if (RC::to_utf8_string(tracker.ToString()) != entry.row.tracker)
                    return {"native_quest_journal_invalid_payload"};
            }
            auto* projected = quests.entries.add(replacement, entry.key, quests.row);
            if (!projected) return {"native_quest_journal_staging_unavailable"};
            quests.write_definition(projected, entry.definition, entry.row.step, entry.row.final, tracker);
            expected.push_back(entry.row);
        }
        const bool preserve_notes = notes.size() == 1 && notes.front() == unavailable_notes;
        NarrativeJournal pages;
        PropertyValue staged_pages{nullptr, {nullptr}};
        bool pending_image{};
        if (!preserve_notes)
        {
            if (!pages.bind(save)) return {"native_quest_journal_note_schema_unavailable"};
            staged_pages = pages.stage(notes, pending_image);
            if (!staged_pages) return {"native_quest_journal_invalid_notes"};
        }
        ProjectionState next{world, save, std::string{visit}, std::string{map},
            std::move(expected), std::move(flags), std::move(notes)};
        if (guest_save(world, visit, map) != save) return {"native_quest_journal_scope_unavailable"};
        DialogueFlagMap projected_flags;
        PropertyValue replacement_flags{nullptr, {nullptr}};
        if (!projected_flags.bind(save)) return {"native_quest_journal_scope_unavailable"};
        if (!next.flags.empty() || !projected_flags.matches(next.flags, true))
        {
            replacement_flags = projected_flags.stage(next.flags, FlagUpdate::project);
            if (!replacement_flags) return {"native_quest_journal_flag_readback_mismatch"};
        }
        PropertyValue previous{nullptr, {quests.entries.map}};
        if (!quests.entries.map->Identical(current, replacement))
        {
            previous.reset(quests.entries.map->AllocateAndInitializeValue());
            if (!previous) return {"native_quest_journal_staging_unavailable"};
            quests.entries.map->CopyCompleteValue(previous.get(), current);
            try
            {
                quests.entries.map->CopyCompleteValue(current, replacement);
                if (!quests.entries.map->Identical(current, replacement))
                {
                    quests.entries.map->CopyCompleteValue(current, previous.get());
                    return {"native_quest_journal_readback_mismatch"};
                }
            }
            catch (const std::exception&)
            {
                quests.entries.map->CopyCompleteValue(current, previous.get());
                return {"native_quest_journal_readback_mismatch"};
            }
        }
        if (replacement_flags && !projected_flags.commit(replacement_flags))
        {
            if (previous) quests.entries.map->CopyCompleteValue(current, previous.get());
            return {"native_quest_journal_flag_readback_mismatch"};
        }
        if (map == "/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01")
        {
            if (guest_save(world, visit, map) != save || !sync_mosby_progress(save, next.rows))
                return {"native_quest_journal_mosby_unavailable"};
            silverfish::native_quest_rewards::update_scientist_guest_drives(world, save);
        }
        if (staged_pages && (guest_save(world, visit, map) != save || !pages.apply(staged_pages)))
            return {"native_quest_journal_note_readback_mismatch"};
        if (pending_image)
        {
            // Report the page that was installed so the worker can retry the missing texture.
            auto rendered = pages.capture();
            if (!rendered) return {"native_quest_journal_note_readback_mismatch"};
            next.notes = std::move(*rendered);
        }
        if (activation_scope)
            std::erase_if(photo_guest.dialogue, [&](const auto& activation) {
                return std::ranges::binary_search(settled, activation.sequence) ||
                    std::ranges::any_of(next.rows, [&](const auto& row) { return row.id == activation.quest.id; });
            });
        last = std::move(next);
        return {!deferred_definition && !pending_image && last.rows.size() == quest_count ? "applied" : "partial",
            last.rows.size() + last.flags.size() + last.notes.size()};
    }
}

bool journal::valid_dialogue_flag(std::string_view name)
{
    if (!valid_id(name) || name.size() > flag_name_limit) return false;
    auto folded = std::string{name};
    for (auto& letter : folded)
        if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
    return folded != "none" && !folded.starts_with("player_") && !folded.starts_with("rep_") &&
        !folded.starts_with("sfcoop_") && !folded.starts_with("silverfishcoop_");
}

bool journal::inactive_or_at_step(U::UObject* canonical, std::string_view quest, int step)
{
    if (!U::IsInGameThreadRaw() || !valid_id(quest)) return false;
    QuestMap rows;
    if (!rows.bind(canonical)) return false;
    const U::FName key{RC::to_wstring(quest).c_str(), U::FNAME_Find};
    if (key.IsNone()) return true;
    const auto* entry = rows.entries.find_value(rows.entries.data(canonical), key);
    return !entry || rows.step->GetPropertyValueInContainer(entry) == step;
}

void journal::describe_offers(U::FStructProperty* offer_type, std::span<QuestTemplate> offers)
{
    QuestMap quests;
    quests.type = offer_type->GetStruct().Get();
    auto* stock = stock_table(quests);
    std::optional<std::vector<LoadedQuestTable>> sources;
    bool display_bound{};
    for (auto& offer : offers)
    {
        const auto key = known_name(offer.id);
        if (!key || !offer.row) continue;
        const auto* standard = stock ? stock->FindRowUnchecked(*key) : nullptr;
        if (standard && offer_type->Identical(standard, offer.row)) continue;
        if (!sources)
        {
            display_bound = quests.bind_display();
            sources = display_bound ? mounted_quest_tables(quests, stock) : std::vector<LoadedQuestTable>{};
        }
        offer.source = mounted_source(quests, *sources, *key, offer.row, offer_type);
        if (display_bound) offer.source.append(capture_runtime_offer(quests, offer.row));
    }
}

bool journal::paint_runtime_offer(U::UScriptStruct* schema, void* prepared_row, std::string_view source)
{
    QuestMap quests;
    quests.type = schema;
    return quests.bind_display() && write_runtime_offer(quests, prepared_row, source, true);
}

void journal::resolve_followup_tables(U::FStructProperty* quest_type, std::string_view parent,
    const void* active_parent, std::span<QuestTemplate> children)
{
    if (!quest_type || children.empty()) return;
    QuestMap quests;
    quests.type = quest_type->GetStruct().Get();
    if (!quests.bind_steps()) return;
    auto* stock = stock_table(quests);
    const auto parent_key = known_name(parent);
    const auto same_parent = [&](const void* row) { return quests.same_definition(row, active_parent); };
    const bool stock_parent = stock && parent_key && same_parent(stock->FindRowUnchecked(*parent_key));
    const bool needs_mounted = !stock_parent || std::ranges::any_of(children, [&](const auto& child) {
        const auto name = known_name(child.id);
        return name && !stock->FindRowUnchecked(*name);
    });
    const auto tables = needs_mounted && quests.bind_display() ?
        mounted_quest_tables(quests, stock) : std::vector<LoadedQuestTable>{};
    const LoadedQuestTable* preferred{};
    if (!stock_parent && parent_key)
    {
        for (const auto& candidate : tables)
        {
            if (!same_parent(candidate.table->FindRowUnchecked(*parent_key))) continue;
            if (preferred) { preferred = nullptr; break; }
            preferred = &candidate;
        }
    }

    for (auto& child : children)
    {
        const auto key = known_name(child.id);
        if (!key) continue;
        const LoadedQuestTable* source{};
        const void* definition = preferred ? preferred->table->FindRowUnchecked(*key) : nullptr;
        if (definition) source = preferred;
        else if (const auto* fallback = stock ? stock->FindRowUnchecked(*key) : nullptr)
        {
            child.row = fallback;
            continue;
        }
        else
        {
            for (const auto& candidate : tables)
            {
                if (const auto* row = candidate.table->FindRowUnchecked(*key))
                {
                    if (source)
                    {
                        source = nullptr;
                        break;
                    }
                    source = &candidate;
                    definition = row;
                }
            }
        }
        if (source && quests.valid_details(definition))
        {
            child.source = source->path;
            child.row = definition;
        }
    }
}

bool journal::valid_template_table(std::string_view path)
{
    return valid_table_path(path);
}

const void* journal::loaded_template(U::UScriptStruct* schema, std::string_view id, std::string_view path)
{
    if (!valid_table_path(path)) return nullptr;
    QuestMap quests;
    quests.type = schema;
    auto* table = mounted_table(quests, path);
    const auto key = known_name(id);
    const auto* row = table && key ? table->FindRowUnchecked(*key) : nullptr;
    return row && quests.bind_display() && quests.valid_details(row) ? row : nullptr;
}

std::optional<int> journal::active_step(U::UObject* canonical, std::string_view quest)
{
    if (!U::IsInGameThreadRaw() || !valid_id(quest)) return {};
    QuestMap rows;
    if (!rows.bind(canonical)) return {};
    const U::FName key{RC::to_wstring(quest).c_str(), U::FNAME_Find};
    const auto* entry = key.IsNone() ? nullptr : rows.entries.find_value(rows.entries.data(canonical), key);
    return entry ? std::optional{rows.step->GetPropertyValueInContainer(entry)} : std::nullopt;
}

std::optional<bool> journal::copy_turnin_preview(U::UObject* save, const U::FName& quest,
    U::FStructProperty* property, void* destination)
{
    QuestMap rows;
    if (!U::IsInGameThreadRaw() || quest.IsNone() || !destination || !property ||
        !rows.bind(save) || property->GetStruct().Get() != rows.type || !rows.bind_display()) return {};
    const auto* source = rows.entries.find_value(rows.entries.data(save), quest);
    if (!source || !rows.valid_details(source)) return {};
    if (rows.same_display(source, destination)) return false;
    for (auto* field : rows.display)
        field->CopyCompleteValue(field->ContainerPtrToValuePtr<void>(destination),
            field->ContainerPtrToValuePtr<void>(source));
    return rows.same_display(source, destination) ? std::optional{true} : std::nullopt;
}

bool journal::active_item_objective(U::UObject* canonical, const U::FName& quest, U::UClass* item)
{
    QuestMap rows;
    if (!U::IsInGameThreadRaw() || quest.IsNone() || !live(item) || !rows.bind(canonical)) return false;
    const auto* entry = rows.entries.find_value(rows.entries.data(canonical), quest);
    if (!entry) return false;
    const auto step = rows.step->GetPropertyValueInContainer(entry);
    if (step < 1 || step > rows.final->GetPropertyValueInContainer(entry)) return false;

    auto* objectives = rows.objective_items();
    if (!objectives) return false;
    auto* objective = U::CastField<U::FClassProperty>(objectives->GetInner());
    U::FScriptArrayHelper classes(objectives, objectives->ContainerPtrToValuePtr<void>(entry));
    if (classes.Num() < 1 || classes.Num() > detail_limit) return false;
    for (int index = 0; index < classes.Num(); ++index)
        if (objective->GetObjectPropertyValue(classes.GetRawPtr(index)) == item) return true;
    return false;
}

std::optional<int> journal::save_flag(U::UObject* canonical, std::string_view name)
{
    if (!U::IsInGameThreadRaw() || !exact(canonical, save_path) || !valid_id(name)) return {};
    auto* property = field<U::FMapProperty>(canonical, STR("Flags"));
    auto* value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
    NameMap flags;
    if (!value || value->GetSize() != sizeof(int) || !flags.bind(canonical, STR("Flags"), value, flag_limit)) return {};
    const U::FName key{RC::to_wstring(name).c_str(), U::FNAME_Find};
    const auto* entry = key.IsNone() ? nullptr : flags.find_value(flags.data(canonical), key);
    return entry ? value->GetPropertyValue(entry) : 0;
}

std::optional<journal::MissingContactState> journal::missing_contact_state(U::UObject* save)
{
    if (!U::IsInGameThreadRaw()) return {};
    QuestMap quests;
    if (!quests.bind(save)) return {};
    auto* penalty = field<U::FIntProperty>(quests.type, STR("FailPenalty_36_53777B2F407AD61DE139B3815A07F47F"));
    const auto wallet = save_flag(save, "Player_Cash");
    const auto reputation = save_flag(save, "Rep_Freelancer");
    const auto experience = save_flag(save, "Player_Xp");
    if (!penalty || !wallet || !reputation || !experience) return {};
    const U::FName key{STR("Note_Farmhouse"), U::FNAME_Find};
    const auto* row = key.IsNone() ? nullptr : quests.entries.find_value(quests.entries.data(save), key);
    const auto cost = row ? penalty->GetPropertyValueInContainer(row) : 0;
    if (cost < 0) return {};
    return MissingContactState{row ? std::optional{quests.step->GetPropertyValueInContainer(row)} : std::nullopt,
        cost, *wallet, *reputation, *experience};
}

std::optional<journal::ScientistProgress> journal::scientist_progress(U::UObject* save)
{
    return U::IsInGameThreadRaw() ? ScientistFlags{save}.read() : std::nullopt;
}

std::optional<journal::ScientistProgress> journal::merge_scientist_progress(U::UWorld* world, U::UObject* save,
    ScientistProgress incoming, bool host)
{
    constexpr unsigned allowed_topics = (1u << scientist_topics.size()) - 1;
    if (!U::IsInGameThreadRaw() || !world || census::world_package(world) != scientist_map ||
        incoming.topics > allowed_topics || incoming.readings < 0 || incoming.readings > 2 ||
        incoming.drill < 0 || incoming.drill > 3) return {};
    auto* driver = object(world, STR("NetDriver"));
    auto* instance = object(world, STR("OwningGameInstance"));
    if (!driver || object(driver, STR("World")) != world || (object(driver, STR("ServerConnection")) == nullptr) != host ||
        object(instance, STR("SaveSlot_Ref")) != save) return {};
    ScientistFlags flags{save};
    const auto before = flags.read();
    if (!before) return {};
    auto topics = incoming.topics | before->topics;
    const bool drill_quest = active_step(save, "Clt_DrillHead") == -10;
    bool close_quinn = false;
    if (host)
    {
        const bool read_quest = active_step(save, "Clt_Tape_StoneMaze_01") == -10;
        if (!read_quest || before->readings == 0)
        {
            incoming.readings = 0;
            topics &= ~(1u << 4);
            topics &= ~(1u << 5);
        }
        if (!drill_quest || before->drill == 0)
        {
            incoming.drill = 0;
            topics &= ~(1u << 6);
        }
        if (!(topics & (1u << 0))) topics &= ~(1u << 1);
        if (!(topics & (1u << 2))) topics &= ~(1u << 3);
        if (!(topics & (1u << 4))) topics &= ~(1u << 5);
        close_quinn = incoming.drill == 3 && before->drill < 3 && (topics & (1u << 6));
        incoming.drill = std::min(incoming.drill, 2);
    }
    else
    {
        // Let each seat see the stock follow-up once. A shared turn-in unlocks it locally.
        incoming.readings = std::min(incoming.readings, 1);
        close_quinn = drill_quest && incoming.drill == 3 && before->drill < 3 && (topics & (1u << 6));
        incoming.drill = std::min(incoming.drill, close_quinn ? 2 : 1);
    }
    if (!flags.raise(scientist_milestones[0], incoming.readings) ||
        !flags.raise(scientist_milestones[1], incoming.drill)) return {};
    for (std::size_t i = 0; i < scientist_topics.size(); ++i)
        if ((topics & (1u << i)) && !flags.raise(scientist_topics[i], 1)) return {};
    if (!host) silverfish::native_quest_rewards::update_scientist_guest_drives(world, save);
    // The stock shop-close callback owns the final stage, notice and personal note.
    if (close_quinn && !silverfish::native_quest_rewards::close_scientist_quinn_shop(world, save)) return {};
    return flags.read();
}

std::string journal::canonical_rows(const census::Snapshot& host)
{
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables()) return {};
    try
    {
        auto* save = host_save(host);
        QuestMap quests;
        if (!quests.bind(save)) return {};
        DialogueFlagMap flags;
        auto shared = flags.bind(save) ? flags.known(true) : std::nullopt;
        auto* table = stock_table(quests);
        const auto rows = table && shared ? collect(save, quests, table, flags, *shared) : std::nullopt;
        if (!rows || shared->size() > journal::campaign_flag_limit) return {};
        NarrativeJournal pages;
        const auto notes = pages.bind(save) ? pages.capture().value_or(std::vector<std::string>{std::string{unavailable_notes}})
                                          : std::vector<std::string>{std::string{unavailable_notes}};
        auto result = std::format("native-stock-quest-journal\t{}\n", rows->size() + shared->size() + notes.size());
        append_rows(result, *rows);
        append_dialogue_flags(result, *shared);
        append_narrative_notes(result, notes);
        return result;
    }
    catch (const std::exception&) { return {}; }
}

journal::Projection journal::project(U::UWorld* world, std::string_view visit, std::string_view map,
    std::span<const std::string_view> rows, std::span<const std::string_view> activation_receipts)
{
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables())
        return {"native_quest_journal_scope_unavailable"};
    try { return apply(world, visit, map, rows, activation_receipts); }
    catch (const std::exception&) { return {"native_quest_journal_unavailable"}; }
}

std::string journal::guest_rows(U::UWorld* world)
{
    if (!U::IsInGameThreadRaw() || !world || last.world.Get() != world) return {};
    try
    {
        auto* save = guest_save(world, last.visit, last.map);
        QuestMap quests;
        if (!save || save != last.save.Get() || !quests.bind(save)) return {};
        auto* current = quests.entries.data(save);
        for (const auto& expected : last.rows)
        {
            const auto key = known_name(expected.id);
            const auto* value = key ? quests.entries.find_value(current, *key) : nullptr;
            const auto tracker = value ? quests.track->GetPropertyValueInContainer(value) : U::FName{};
            if (!value || quests.step->GetPropertyValueInContainer(value) != expected.step ||
                quests.final->GetPropertyValueInContainer(value) != expected.final ||
                (tracker.IsNone() ? std::string{} : RC::to_utf8_string(tracker.ToString())) != expected.tracker) return {};
        }
        DialogueFlagMap flags;
        if (!flags.bind(save) || !flags.matches(last.flags, true)) return {};
        NarrativeJournal pages;
        if ((last.notes.size() != 1 || last.notes.front() != unavailable_notes) &&
            (!pages.bind(save) || pages.capture() != std::optional{last.notes})) return {};
        auto result = std::format("native-stock-quest-journal-guest\t{}\t{}\n",
            last.visit, last.rows.size() + last.flags.size() + last.notes.size());
        append_rows(result, last.rows);
        append_dialogue_flags(result, last.flags);
        append_narrative_notes(result, last.notes);
        return result;
    }
    catch (const std::exception&) { return {}; }
}

#include "stock_quest_dialogue.inc"
#include "stock_quest_photo_hooks.inc"

std::optional<bool> journal::track_stock_callback_flags(U::UObject* save, const std::function<bool()>& callback)
{
    if (!U::IsInGameThreadRaw()) return {};
    const U::FWeakObjectPtr original{save};
    DialogueFlagMap flags;
    const auto before = flags.bind(save) ? flags.copy() : PropertyValue{nullptr, {nullptr}};
    if (!callback()) return {};
    return before && original.Get() == save && flags.bind(save) && observe_trigger_rewards(flags, before, {}, true);
}

void journal::clear(U::UWorld* world)
{
    if (U::IsInGameThreadRaw() && (!world || last.world.Get() == world))
    {
        last.world.Reset();
        last.visit.clear();
        last.map.clear();
    }
    if (U::IsInGameThreadRaw() && (!world || photo_guest.world.Get() == world)) photo_guest = {};
    if (U::IsInGameThreadRaw() && !world) photo_host = {};
}
