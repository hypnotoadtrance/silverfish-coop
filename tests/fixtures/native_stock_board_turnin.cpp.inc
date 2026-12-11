// Included after the stock board fixture in the isolated stock zone translation unit.
#include "host_guest_save.hpp"
#include "save_scope.hpp"
#include "stock_quest_journal.hpp"
#include "stock_wallet.hpp"
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/Property/FTextProperty.hpp>

namespace
{
    constexpr auto turnin_save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");

    bool stock_board_turnin_fixture_enabled()
    {
        return stock_board_fixture_enabled();
    }

    struct TurninQuest
    {
        std::string_view id;
        const U::TCHAR* name;
        int cash;
    };

    constexpr std::array turnin_quests{
        TurninQuest{"Jmr_CrossRoads", STR("Jmr_CrossRoads"), 200},
        TurninQuest{"Photo_BrnzQuarry", STR("Photo_BrnzQuarry"), 100},
    };

    struct TurninMap
    {
        U::FNameProperty* key{};
        U::FScriptMap* map{};
        U::FScriptMapLayout layout{};

        template<typename T>
        T* bind(U::UObject* save, const U::TCHAR* field_name)
        {
            auto* property = field<U::FMapProperty>(save, field_name);
            key = property ? U::CastField<U::FNameProperty>(property->GetKeyProp()) : nullptr;
            auto* row = property ? U::CastField<T>(property->GetValueProp()) : nullptr;
            if (!key || !row || key->GetArrayDim() != 1 || row->GetArrayDim() != 1 ||
                key->GetSize() != sizeof(U::FName) || key->GetOffset_Internal() != 0 ||
                !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return nullptr;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                row->GetSize(), row->GetMinAlignment());
            if (layout.ValueOffset != row->GetOffset_Internal()) return nullptr;
            map = property->ContainerPtrToValuePtr<U::FScriptMap>(save);
            if (!map || map->Num() < 0 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 4096) return nullptr;
            return row;
        }

        void* row(const U::FName& name) const
        {
            return name.IsNone() ? nullptr : map->FindValue(&name, layout,
                [this](const void* raw) { return key->GetValueTypeHash(raw); },
                [this](const void* left, const void* right) { return key->Identical(left, right); });
        }

        void* add(U::FName name, U::FProperty* value) const
        {
            return map->FindOrAdd(&name, layout,
                [this](const void* raw) { return key->GetValueTypeHash(raw); },
                [this](const void* left, const void* right) { return key->Identical(left, right); },
                [&](void* slot, void* entry) {
                    key->InitializeValue(slot);
                    key->SetPropertyValue(slot, name);
                    value->InitializeValue(entry);
                });
        }

        bool remove(U::FName name, U::FProperty* value) const
        {
            const auto index = map->FindPairIndex(&name, layout,
                [this](const void* raw) { return key->GetValueTypeHash(raw); },
                [this](const void* left, const void* right) { return key->Identical(left, right); });
            if (index < 0) return false;
            value->DestroyValue(row(name));
            map->RemoveAt(index, layout);
            return !row(name);
        }
    };

    constexpr int mounted_callback_cash = 23;
    constexpr int mounted_callback_xp = 2;

    struct BoardTurnInWitness
    {
        U::FWeakObjectPtr board, signature;
        U::FName quest;
        U::FWeakObjectPtr reward_save;
        int calls{};
    };
    thread_local BoardTurnInWitness turnin_witness;

    U::FMulticastInlineDelegateProperty* turnin_delegate(U::AActor* board)
    {
        auto* property = field<U::FMulticastInlineDelegateProperty>(board, STR("TurnedInQuest"));
        auto* signature = find<U::UFunction>(STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C:TurnedInQuest__DelegateSignature"));
        return property && signature && property->GetSignatureFunction().Get() == signature &&
            property->GetSize() == sizeof(U::FMulticastScriptDelegate) ? property : nullptr;
    }

    bool watch_turnin(U::AActor* board, U::FName quest, U::UObject* reward_save = nullptr)
    {
        auto* property = turnin_delegate(board);
        auto* signature = property ? property->GetSignatureFunction().Get() : nullptr;
        auto* parameter = field<U::FNameProperty>(signature, STR("QuestID"));
        if (!parameter || parameter->GetOffset_Internal() != 0 || signature->GetNumParms() != 1 ||
            signature->GetParmsSize() != sizeof(U::FName) || signature->GetReturnProperty() ||
            property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(board)->IsBound()) return false;
        static const auto hook = Hooks::RegisterProcessEventPreCallback(
            [](auto& event, U::UObject* receiver, U::UFunction* function, void* arguments) {
                auto& witness = turnin_witness;
                if (!arguments || witness.board.Get() != receiver || witness.signature.Get() != function) return;
                if (*static_cast<U::FName*>(arguments) == witness.quest)
                {
                    ++witness.calls;
                    if (auto* save = witness.reward_save.Get())
                    {
                        auto* actor = static_cast<U::AActor*>(receiver);
                        auto* instance = object_field(actor->GetWorld(), STR("OwningGameInstance"));
                        silverfish::stock_wallet::Wallet wallet;
                        TurninMap flags;
                        const U::FName key{STR("Player_Xp"), U::FNAME_Find};
                        auto* value = flags.bind<U::FIntProperty>(save, STR("Flags"));
                        if (value && flags.row(key) && wallet.bind(instance))
                        {
                            wallet.change(instance, mounted_callback_cash, false);
                            value = flags.bind<U::FIntProperty>(save, STR("Flags"));
                            if (auto* xp = value ? flags.row(key) : nullptr)
                                value->SetPropertyValue(xp, value->GetPropertyValue(xp) + mounted_callback_xp);
                        }
                    }
                }
                event.PreventOriginalFunctionCall();
            }, {false, true, STR("SilverfishCoopNative"), STR("Observe the isolated board turn-in delegate")});
        if (hook == Hooks::ERROR_ID) return false;
        // The isolated witness uses the board's own signature and adds rewards only when requested.
        U::FScriptDelegate binding;
        binding.BindUFunction(board, signature->GetFName());
        property->AddDelegate(binding, board, property->ContainerPtrToValuePtr<void>(board));
        turnin_witness = {board, signature, quest, reward_save};
        if (silverfish::stock_board_contract::stock_turn_in_bindings(board, board->GetWorld())) return true;
        property->RemoveDelegate(binding, board, property->ContainerPtrToValuePtr<void>(board));
        turnin_witness = {};
        return false;
    }

    std::string finish_turnin_witness()
    {
        auto* board = U::Cast<U::AActor>(turnin_witness.board.Get());
        auto* signature = U::Cast<U::UFunction>(turnin_witness.signature.Get());
        auto* property = turnin_delegate(board);
        if (!property || !signature) return "stock_board_turnin_witness_unavailable";
        U::FScriptDelegate binding;
        binding.BindUFunction(board, signature->GetFName());
        property->RemoveDelegate(binding, board, property->ContainerPtrToValuePtr<void>(board));
        const auto calls = turnin_witness.calls;
        turnin_witness = {};
        return std::format("stock-board-turnin-callback\t{}", calls);
    }

    std::string stock_board_seed_turnin(U::UObject* canonical, U::AActor* board, const TurninQuest& quest, int previous)
    {
        auto* delegate = turnin_delegate(board);
        if (!delegate || delegate->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(board)->IsBound() ||
            !bool_field(board, STR("BountyBoard_RedeemableHere"), true) ||
            !bool_field(board, STR("AcceptAllGlobalContracts"), true)) return "stock_board_turnin_requires_ordinary_global_board";
        TurninMap active;
        auto* binding = active.bind<U::FStructProperty>(canonical, STR("ActiveQuests"));
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        if (!binding || !schema || binding->GetStruct().Get() != schema) return "stock_board_turnin_journal_schema_unavailable";
        const U::FName name{quest.name, U::FNAME_Find};
        auto* entry = active.row(name);
        if (!entry) return "stock_board_turnin_exact_active_row_unavailable";

        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        auto* tracking = field<U::FNameProperty>(schema, STR("TrackFlag_ForStep_111_31112EA54B887C1D869E1291BC819774"));
        auto* kind = field<U::FByteProperty>(schema, STR("QuestType_47_1031681D471E9929E30B17985E174BBE"));
        auto* redemption = field<U::FByteProperty>(schema, STR("RedeemAt_83_FAE34B6C471D2019508A4898E9A0080F"));
        auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
        auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
        auto* ping = field<U::FStrProperty>(schema, STR("GlobalPing_OnTurnIn_108_68CA1968452BFC635A107EBB1EE3AA7F"));
        const auto empty = [&](const U::TCHAR* field_name) {
            auto* property = field<U::FArrayProperty>(schema, field_name);
            return property && U::FScriptArrayHelper(property, property->ContainerPtrToValuePtr<void>(entry)).Num() == 0;
        };
        if (!step || !final || !tracking || !kind || !redemption || !cash || !xp || !ping ||
            step->GetPropertyValueInContainer(entry) != previous || final->GetPropertyValueInContainer(entry) != 2 ||
            !tracking->GetPropertyValueInContainer(entry).IsNone() || kind->GetPropertyValueInContainer(entry) != 2 ||
            redemption->GetPropertyValueInContainer(entry) != 0 || cash->GetPropertyValueInContainer(entry) != quest.cash ||
            xp->GetPropertyValueInContainer(entry) != 1 ||
            !empty(STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083")) ||
            !empty(STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A")) ||
            !empty(STR("Add_Quests_OnComplete_66_06ACA8C44193595C2DFAD8A85B7FC8B9")))
            return "stock_board_turnin_objective_or_reward_changed";
        const auto* signal = ping->ContainerPtrToValuePtr<U::FString>(entry);
        if (signal->Len() != 0 && (signal->Len() != 4 || !**signal || std::wstring_view{**signal, 4} != STR("None")))
            return "stock_board_turnin_objective_effect_changed";

        // Stand in for completing the real objective without changing maps or minting rewards.
        step->SetPropertyValueInContainer(entry, 2);
        if (step->GetPropertyValueInContainer(entry) != 2) return "stock_board_turnin_objective_unverified";
        return std::format("stock-board-objective-ready\t{}\t{}\t2\t{}\t1", quest.id, previous, quest.cash);
    }

    std::optional<int> stock_board_turnin_flag(U::UObject* save, const U::TCHAR* name)
    {
        if (!exact(save, turnin_save_type)) return {};
        TurninMap flags;
        auto* value = flags.bind<U::FIntProperty>(save, STR("Flags"));
        const U::FName key{name, U::FNAME_Find};
        if (!value || value->GetSize() != sizeof(std::int32_t) || key.IsNone()) return {};
        const auto* entries = flags.row(key);
        const auto balance = entries ? value->GetPropertyValue(entries) : 0;
        return balance >= 0 ? std::optional{balance} : std::nullopt;
    }

    std::string stock_board_turnin_xp_read(const Seat& seat, U::UObject* canonical, std::string_view identity)
    {
        const auto separator = identity.find('|');
        if (separator == identity.npos || separator == 0 || separator == identity.size() - 1 ||
            identity.find('|', separator + 1) != identity.npos) return "stock_board_turnin_exact_guest_required";
        const auto pawn = identity.substr(0, separator), character = identity.substr(separator + 1);
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        const auto observed = session::observe_host_roster(world, stock_board_map, seat.controller.Get(), local, 1);
        if (!observed.roster || observed.roster->guests.size() != 1 ||
            observed.roster->guests.front().pawn_name != pawn ||
            observed.roster->guests.front().state != session::RosterMemberState::ready)
            return "stock_board_turnin_exact_guest_required";
        auto* detached = silverfish::native_host_guest_save::find_live(*observed.roster, canonical,
            silverfish::native_save_scope::selected_id(), character, pawn);
        if (detached == canonical) return "stock_board_turnin_exact_guest_required";
        const auto host = stock_board_turnin_flag(canonical, STR("Player_Xp"));
        const auto guest = stock_board_turnin_flag(detached, STR("Player_Xp"));
        const auto wallet = stock_board_turnin_flag(canonical, STR("Player_Cash"));
        if (!host || !guest || !wallet) return "stock_board_turnin_balances_unavailable";
        return std::format("stock-board-balances\t{}\t{}\t{}", *host, *guest, *wallet);
    }

    constexpr auto mounted_table_path = STR("/Game/Classes/Libraries/DataTables/Quests_DT.SFCoop-MountedQuestFixture");
    constexpr auto mounted_quest_name = STR("SFCoop_MountedQuestFixture");
    constexpr auto mounted_child_name = STR("SFCoop_MountedQuestFollowup");
    constexpr auto mounted_companion_name = STR("SFCoop_MountedQuestCompanion");
    constexpr auto dialogue_start_name = STR("SFCoop_MountedQuestDialogueStart");
    constexpr auto stock_dialogue_start_name = STR("Photo_BrnzQuarry");
    constexpr int journal_delta_rows = 8;
    // Keep the stock table unmodified so a successful acceptance must use the board's live definition.
    constexpr auto runtime_quest_name = STR("Clt_Brandy");
    constexpr auto runtime_quest_title = STR("Caf\u00e9; mark | target 50%");
    constexpr auto runtime_quest_details = STR("First visit, confirm.\nThen report.");
    U::FWeakObjectPtr mounted_board, mounted_configure;
    U::FName configured_offer;

    U::FName journal_delta_key(int index)
    {
        return U::FName{RC::to_wstring(std::format("SFCoop_JournalDelta_{}", index)).c_str(), U::FNAME_Add};
    }

    struct RuntimeQuestText
    {
        U::FTextProperty *title{}, *description{};
        U::FArrayProperty* descriptions{};

        bool bind(U::UScriptStruct* schema)
        {
            title = field<U::FTextProperty>(schema, STR("DisplayName_2_7285E7CE446EB084E06391BFCE927182"));
            descriptions = field<U::FArrayProperty>(schema, STR("Descriptions_ByStep_20_CE78450B4708786A5D7D71BFE2D3DE0B"));
            description = descriptions ? U::CastField<U::FTextProperty>(descriptions->GetInner()) : nullptr;
            const auto size = U::FText::StaticSize();
            return title && description && size > 0 && size <= U::FText::MaxStorageSize &&
                title->GetSize() == size && description->GetSize() == size;
        }

        void set(void* entry)
        {
            U::FScriptArrayHelper lines(descriptions, descriptions->ContainerPtrToValuePtr<void>(entry));
            lines.EmptyValues();
            const auto copy = [](U::FTextProperty* property, void* destination, const U::TCHAR* value) {
                const U::FText text{value};
                alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
                text.CopyBorrowedTo(buffer.data());
                property->CopyCompleteValue(destination, buffer.data());
            };
            copy(title, title->ContainerPtrToValuePtr<void>(entry), runtime_quest_title);
            copy(description, lines.GetRawPtr(lines.AddValues(1)), full_description().c_str());
        }

        static auto full_description() -> std::wstring
        {
            // Deliberately exceed the wire preview limit in both UTF-16 and escaped UTF-8.
            auto result = std::wstring{runtime_quest_details};
            result.append(4000, L'\u00e9');
            return result;
        }

        bool matches(const void* entry, bool preview = false)
        {
            U::FScriptArrayHelper lines(descriptions, descriptions->ContainerPtrToValuePtr<void>(entry));
            if (lines.Num() != 1 || read(title, title->ContainerPtrToValuePtr<void>(entry)) != runtime_quest_title) return false;
            const auto observed = read(description, lines.GetRawPtr(0));
            if (!preview) return observed == full_description();
            const std::wstring_view prefix = runtime_quest_details;
            const auto expected = full_description();
            return observed.starts_with(prefix) && observed.ends_with(STR("...")) &&
                observed.size() > prefix.size() + 3 &&
                expected.starts_with(std::wstring_view{observed}.substr(0, observed.size() - 3));
        }

        static auto read(U::FTextProperty* property, const void* source) -> std::wstring
        {
            alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
            property->InitializeValue(buffer.data());
            property->CopySingleValue(buffer.data(), source);
            return U::FText::StealFromBuffer(buffer.data()).ToString();
        }
    };

    bool check_runtime_offer(U::UObject* widget)
    {
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        auto* property = field<U::FStructProperty>(widget, STR("QuestStruct_Ref"));
        auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
        auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
        RuntimeQuestText text;
        if (!schema || !property || property->GetStruct().Get() != schema || !cash || !xp || !text.bind(schema)) return false;
        const auto* entry = property->ContainerPtrToValuePtr<void>(widget);
        auto* rewards = field<U::FArrayProperty>(schema, STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A"));
        auto* item = rewards ? U::CastField<U::FClassProperty>(rewards->GetInner()) : nullptr;
        if (!item) return false;
        U::FScriptArrayHelper awards(rewards, rewards->ContainerPtrToValuePtr<void>(entry));
        return text.matches(entry, true) && cash->GetPropertyValueInContainer(entry) == 123 &&
            xp->GetPropertyValueInContainer(entry) == 4 && awards.Num() == 1 &&
            item->GetObjectPropertyValue(awards.GetRawPtr(0)) == find<U::UClass>(fixture_bandage_class);
    }

    bool check_mounted_offer_preview(U::UObject* widget)
    {
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        auto* property = field<U::FStructProperty>(widget, STR("QuestStruct_Ref"));
        auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
        auto* stock = find<U::UDataTable>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT"));
        const U::FName reference{stock_dialogue_start_name, U::FNAME_Find};
        RuntimeQuestText text;
        if (!schema || !property || property->GetStruct().Get() != schema || !cash || !text.bind(schema) ||
            !stock || stock->GetRowStruct().Get() != schema || reference.IsNone()) return false;
        const auto* expected = stock->FindRowUnchecked(reference);
        const auto* entry = property->ContainerPtrToValuePtr<void>(widget);
        return expected && cash->GetPropertyValueInContainer(entry) == cash->GetPropertyValueInContainer(expected) &&
            text.read(text.title, text.title->ContainerPtrToValuePtr<void>(entry)) ==
                text.read(text.title, text.title->ContainerPtrToValuePtr<void>(expected));
    }

    std::string stock_mounted_board_fixture(const Seat& seat, std::string_view action, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* board = silverfish::stock_board_contract::resolve_board(world, stock_board_actor);
        auto* table = find<U::UDataTable>(mounted_table_path);
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        const bool runtime = action.starts_with("mounted-runtime-board-");
        const auto verb = action.substr(action.find_last_of('-') + 1);
        const bool preview = role == Role::client && !runtime && verb == "fallback";
        const U::FName name{runtime ? runtime_quest_name : mounted_quest_name, role == Role::host ? U::FNAME_Add : U::FNAME_Find};
        const U::FName reference{runtime ? mounted_child_name : mounted_quest_name, U::FNAME_Find};
        const auto* stock = runtime ? find<U::UDataTable>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT")) : nullptr;
        TurninMap contracts;
        auto* value = board ? contracts.bind<U::FStructProperty>(board, STR("Contracts")) : nullptr;
        if (!value || !schema || name.IsNone() || value->GetStruct().Get() != schema ||
            (preview ? table != nullptr : !table || table->GetRowStruct().Get() != schema ||
                !table->FindRowUnchecked(reference)) ||
            (runtime && (!stock || stock->GetRowStruct().Get() != schema || !stock->FindRowUnchecked(name))))
            return "stock_mounted_board_fixture_unavailable";
        if (role == Role::client && (verb == "pick" || verb == "turnin" || preview))
        {
            if (contracts.row(name)) return "stock_mounted_board_unexpected_local_offer";
            return stock_board_click(seat, board, verb == "turnin",
                runtime ? "Clt_Brandy" : "SFCoop_MountedQuestFixture", true,
                runtime ? check_runtime_offer : preview ? check_mounted_offer_preview : nullptr);
        }
        if (role != Role::host) return "stock_mounted_board_fixture_invalid";
        if (verb == "disable")
        {
            mounted_board.Reset();
            mounted_configure.Reset();
            if (contracts.row(name) && !contracts.remove(name, value)) return "stock_mounted_board_cleanup_unverified";
            return "stock-mounted-board-disabled";
        }
        auto* function = find<U::UFunction>(STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C:Configure_Stock"));
        if (verb != "enable" || !function || mounted_board.Get())
            return "stock_mounted_board_fixture_invalid";
        static const auto hook = Hooks::RegisterProcessEventPostCallback(
            [](auto&, U::UObject* receiver, U::UFunction* called, void*) {
                if (receiver != mounted_board.Get() || called != mounted_configure.Get()) return;
                auto* source = find<U::UDataTable>(mounted_table_path);
                const bool runtime = configured_offer == U::FName{runtime_quest_name, U::FNAME_Find};
                const U::FName reference{runtime ? mounted_child_name : mounted_quest_name, U::FNAME_Find};
                TurninMap offers;
                auto* property = offers.bind<U::FStructProperty>(receiver, STR("Contracts"));
                if (!property || !source || property->GetStruct().Get() != source->GetRowStruct().Get()) return;
                const auto* definition = source->FindRowUnchecked(reference);
                if (!definition) return;
                auto* entry = offers.add(configured_offer, property);
                if (!entry) return;
                property->CopyCompleteValue(entry, definition);
                if (runtime)
                {
                    auto* schema = property->GetStruct().Get();
                    auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
                    auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
                    auto* consumed = field<U::FBoolProperty>(schema, STR("ObjectiveItemsAreConsumed_61_4669760345DABF3B531CBF8AFABA6333"));
                    auto* objectives = field<U::FArrayProperty>(schema, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
                    auto* rewards = field<U::FArrayProperty>(schema, STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A"));
                    auto* objective = objectives ? U::CastField<U::FClassProperty>(objectives->GetInner()) : nullptr;
                    auto* reward = rewards ? U::CastField<U::FClassProperty>(rewards->GetInner()) : nullptr;
                    auto* ammunition = load_fixture_item_class(STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"),
                        STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP"));
                    auto* bandage = load_fixture_item_class(fixture_bandage_class,
                        STR("/Game/Classes/Items/Item_Bandage.Item_Bandage"));
                    RuntimeQuestText text;
                    if (!cash || !xp || !consumed || !objective || !reward || !ammunition || !bandage || !text.bind(schema))
                        return;
                    text.set(entry);
                    cash->SetPropertyValueInContainer(entry, 123);
                    xp->SetPropertyValueInContainer(entry, 4);
                    consumed->SetPropertyValueInContainer(entry, false);
                    U::FScriptArrayHelper needed(objectives, objectives->ContainerPtrToValuePtr<void>(entry));
                    U::FScriptArrayHelper awarded(rewards, rewards->ContainerPtrToValuePtr<void>(entry));
                    needed.EmptyValues();
                    awarded.EmptyValues();
                    objective->SetObjectPropertyValue(needed.GetRawPtr(needed.AddValues(1)), ammunition);
                    reward->SetObjectPropertyValue(awarded.GetRawPtr(awarded.AddValues(1)), bandage);
                }
            }, {false, true, STR("SilverfishCoopNative"), STR("Stage one isolated mounted board offer")});
        if (hook == Hooks::ERROR_ID) return "stock_mounted_board_hook_unavailable";
        mounted_board = board;
        mounted_configure = function;
        configured_offer = name;
        return "stock-mounted-board-enabled";
    }

    bool mount_shadow_mission_tables(U::UDataTable* stock, U::UScriptStruct* schema)
    {
        const U::FName id{STR("Photo_DB_Turrets"), U::FNAME_Find};
        const auto* row = stock->FindRowUnchecked(id);
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* followups = field<U::FArrayProperty>(schema, STR("Add_Quests_OnComplete_66_06ACA8C44193595C2DFAD8A85B7FC8B9"));
        auto* name = followups ? U::CastField<U::FNameProperty>(followups->GetInner()) : nullptr;
        if (id.IsNone() || !row || !step || !name) return false;
        const std::array definitions{
            std::pair{STR("SFCoopShadowMissionFixture"), mounted_child_name},
            std::pair{STR("SFCoopDecoyMissionFixture"), mounted_companion_name},
        };
        for (const auto& [table_name, followup] : definitions)
        {
            auto* table = U::UObjectGlobals::NewObject<U::UDataTable>(stock->GetOuterPrivate(), stock->GetClassPrivate(),
                U::FName{table_name, U::FNAME_Add}, U::RF_MarkAsRootSet);
            if (!table) return false;
            table->GetRowStruct() = schema;
            table->AddRow(id, row, schema);
            auto* definition = table->FindRowUnchecked(id);
            if (!definition) return false;
            // Both tables match the base quest preview. Only the follow-up differs.
            step->SetPropertyValueInContainer(definition, 1);
            U::FScriptArrayHelper children(followups, followups->ContainerPtrToValuePtr<void>(definition));
            children.EmptyValues();
            name->SetPropertyValue(children.GetRawPtr(children.AddValues(1)), U::FName{followup, U::FNAME_Find});
        }
        return true;
    }

    std::string stock_mounted_journal_fixture(U::UObject* save, std::string_view action, Role role)
    {
        constexpr auto stock_path = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
        const bool child = action == "mounted-view-child" || action == "mounted-retire-child";
        const bool companion = action == "mounted-finish-companion" || action == "mounted-retire-companion";
        constexpr std::array names{
            std::pair{"mounted-retire-dialogue-start", dialogue_start_name},
            std::pair{"mounted-retire-dialogue-stock", stock_dialogue_start_name},
            std::pair{"mounted-retire-dialogue-stock-id", STR("Sab_Fuel_01")},
            std::pair{"mounted-retire-document-stock-id", STR("Photo_DB_Turrets")},
            std::pair{"mounted-complete-document-stock-id", STR("Photo_DB_Turrets")},
            std::pair{"mounted-retire-stock-id-child", runtime_quest_name},
            std::pair{"mounted-view-stock-id-child", runtime_quest_name},
        };
        const auto extra = std::ranges::find_if(names, [action](const auto& entry) { return action == entry.first; });
        const auto* row_name = extra != names.end() ? extra->second
            : child ? mounted_child_name : companion ? mounted_companion_name : mounted_quest_name;
        const U::FName name{row_name, U::FNAME_Add};
        TurninMap active;
        auto* row = active.bind<U::FStructProperty>(save, STR("ActiveQuests"));
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        auto* title = field<U::FTextProperty>(schema, STR("DisplayName_2_7285E7CE446EB084E06391BFCE927182"));
        if (!row || !schema || row->GetStruct().Get() != schema || !step || !final || !title)
            return "stock_mounted_journal_schema_unavailable";

        if (role == Role::host && action == "mounted-objective-qualification")
        {
            namespace journal = silverfish::native_stock_quest_journal;
            const U::FName key{STR("SFCoopObjectiveQualificationFixture"), U::FNAME_Add};
            auto* objectives = field<U::FArrayProperty>(schema, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
            auto* objective = objectives ? U::CastField<U::FClassProperty>(objectives->GetInner()) : nullptr;
            auto* bandage = load_fixture_item_class(fixture_bandage_class,
                STR("/Game/Classes/Items/Item_Bandage.Item_Bandage"));
            auto* peaches = load_fixture_item_class(fixture_food_class,
                STR("/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches"));
            if (!objective || !bandage || !peaches || active.row(key) ||
                journal::active_item_objective(save, key, bandage)) return "stock_objective_fixture_setup_unavailable";
            auto* entry = active.add(key, row);
            if (!entry) return "stock_objective_fixture_row_unavailable";
            U::FScriptArrayHelper items(objectives, objectives->ContainerPtrToValuePtr<void>(entry));
            items.AddValues(2);
            objective->SetObjectPropertyValue(items.GetRawPtr(0), bandage);
            objective->SetObjectPropertyValue(items.GetRawPtr(1), peaches);
            final->SetPropertyValueInContainer(entry, 3);
            step->SetPropertyValueInContainer(entry, 0);
            const bool inactive = !journal::active_item_objective(save, key, bandage);
            step->SetPropertyValueInContainer(entry, 3);
            const bool first = journal::active_item_objective(save, key, bandage);
            const bool second = journal::active_item_objective(save, key, peaches);
            const bool unrelated = !journal::active_item_objective(save, key, objective->GetMetaClass().Get());
            step->SetPropertyValueInContainer(entry, 4);
            const bool out_of_range = !journal::active_item_objective(save, key, bandage);
            step->SetPropertyValueInContainer(entry, -10);
            const bool completed = !journal::active_item_objective(save, key, peaches);
            const bool restored = active.remove(key, row) && !journal::active_item_objective(save, key, bandage);
            if (inactive && first && second && unrelated && out_of_range && completed && restored)
                return "stock-objective-qualification-verified";
            return std::format("stock_objective_fixture_unverified {} {} {} {} {} {} {}", inactive, first, second,
                unrelated, out_of_range, completed, restored);
        }

        auto* table = find<U::UDataTable>(mounted_table_path);
        if (role == Role::host && action.starts_with("mounted-journal-delta-"))
        {
            if (action == "mounted-journal-delta-step")
            {
                auto* entry = active.row(journal_delta_key(0));
                if (!entry || step->GetPropertyValueInContainer(entry) != 1 ||
                    final->GetPropertyValueInContainer(entry) < 2) return "stock_journal_delta_step_unavailable";
                step->SetPropertyValueInContainer(entry, 2);
                return "stock-journal-delta-advanced";
            }
            const bool seed = action == "mounted-journal-delta-seed";
            if (!seed && action != "mounted-journal-delta-clear") return "stock_journal_delta_action_unavailable";
            for (int index = 0; index < journal_delta_rows; ++index)
            {
                const auto key = journal_delta_key(index);
                auto* existing = active.row(key);
                if (seed)
                {
                    const auto* definition = table ? table->FindRowUnchecked(key) : nullptr;
                    auto* entry = !existing && definition ? active.add(key, row) : nullptr;
                    if (!entry) return "stock_journal_delta_seed_unavailable";
                    row->CopyCompleteValue(entry, definition);
                }
                else if (existing && !active.remove(key, row)) return "stock_journal_delta_clear_unavailable";
            }
            return seed ? "stock-journal-delta-seeded" : "stock-journal-delta-cleared";
        }
        const bool ensure_table = action == "mounted-ensure";
        const bool deposit = action == "mounted-seed-deposit" || action == "mounted-mount-deposit";
        if (ensure_table && table)
        {
            const U::FName document{STR("SFCoop_MountedMissionDocument"), U::FNAME_Find};
            return table->GetRowStruct().Get() == schema && !document.IsNone() && table->FindRowUnchecked(document)
                ? "stock-mounted-journal-mounted" : "stock_mounted_journal_document_unavailable";
        }
        if (ensure_table || (role == Role::host && (action == "mounted-seed" || action == "mounted-seed-deposit")) ||
            (role == Role::client && (action == "mounted-mount" || action == "mounted-mount-deposit")))
        {
            auto* stock = find<U::UDataTable>(stock_path);
            const U::FName reference{STR("Photo_BrnzQuarry"), U::FNAME_Find};
            const auto* definition = stock && !reference.IsNone() ? stock->FindRowUnchecked(reference) : nullptr;
            if (table || !definition || stock->GetRowStruct().Get() != schema)
                return "stock_mounted_journal_source_unavailable";
            table = U::UObjectGlobals::NewObject<U::UDataTable>(stock->GetOuterPrivate(), stock->GetClassPrivate(),
                U::FName{STR("SFCoop-MountedQuestFixture"), U::FNAME_Add}, U::RF_MarkAsRootSet);
            if (!table || table->GetPathName() != mounted_table_path) return "stock_mounted_journal_table_unavailable";
            table->GetRowStruct() = schema;
            table->AddRow(name, definition, schema);
            auto* mounted = table->FindRowUnchecked(name);
            if (!mounted) return "stock_mounted_journal_template_unavailable";
            step->SetPropertyValueInContainer(mounted, 1);
            const U::FName followup{mounted_child_name, U::FNAME_Add};
            table->AddRow(followup, mounted, schema);
            auto* next = table->FindRowUnchecked(followup);
            auto* follows = field<U::FArrayProperty>(schema, STR("Add_Quests_OnComplete_66_06ACA8C44193595C2DFAD8A85B7FC8B9"));
            auto* follows_name = follows ? U::CastField<U::FNameProperty>(follows->GetInner()) : nullptr;
            if (!next || !follows_name) return "stock_mounted_journal_followup_unavailable";
            const U::FName companion_key{mounted_companion_name, U::FNAME_Add};
            table->AddRow(companion_key, next, schema);
            auto* companion_row = table->FindRowUnchecked(companion_key);
            auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
            auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
            if (!companion_row || !cash || !xp) return "stock_mounted_journal_companion_unavailable";
            const U::FName dialogue_key{dialogue_start_name, U::FNAME_Add};
            table->AddRow(dialogue_key, companion_row, schema);
            if (!table->FindRowUnchecked(dialogue_key)) return "stock_mounted_journal_dialogue_start_unavailable";
            const U::FName document_key{STR("SFCoop_MountedMissionDocument"), U::FNAME_Add};
            table->AddRow(document_key, companion_row, schema);
            if (!table->FindRowUnchecked(document_key)) return "stock_mounted_journal_document_unavailable";
            for (const auto* key : {STR("SFCoop_MountedForcedGuest"), STR("Photo_DB_Turrets"), STR("Sab_Fuel_01")})
                table->AddRow(U::FName{key, U::FNAME_Add}, companion_row, schema);
            for (int index = 0; index < journal_delta_rows; ++index)
                table->AddRow(journal_delta_key(index), next, schema);
            cash->SetPropertyValueInContainer(companion_row, 137);
            xp->SetPropertyValueInContainer(companion_row, 2);
            U::FScriptArrayHelper sequence(follows, follows->ContainerPtrToValuePtr<void>(mounted));
            if (sequence.Num() != 0) return "stock_mounted_journal_source_changed";
            follows_name->SetPropertyValue(sequence.GetRawPtr(sequence.AddValues(1)), followup);
            if (!deposit)
            {
                const U::FName stock_child{runtime_quest_name, U::FNAME_Find};
                if (stock_child.IsNone() || !stock->FindRowUnchecked(stock_child) || active.row(stock_child))
                    return "stock_mounted_journal_stock_child_unavailable";
                table->AddRow(stock_child, next, schema);
                if (!table->FindRowUnchecked(stock_child))
                    return "stock_mounted_journal_stock_child_unavailable";
                follows_name->SetPropertyValue(sequence.GetRawPtr(sequence.AddValues(1)), stock_child);
            }
            if (deposit)
            {
                auto* objectives = field<U::FArrayProperty>(schema, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
                auto* objective_type = objectives ? U::CastField<U::FClassProperty>(objectives->GetInner()) : nullptr;
                auto* consume = field<U::FBoolProperty>(schema, STR("ObjectiveItemsAreConsumed_61_4669760345DABF3B531CBF8AFABA6333"));
                auto* ammunition = load_fixture_item_class(STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"),
                    STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP"));
                if (!objective_type || !consume || !ammunition) return "stock_mounted_objective_unavailable";
                U::FScriptArrayHelper required(objectives, objectives->ContainerPtrToValuePtr<void>(mounted));
                if (required.Num() != 0) return "stock_mounted_journal_source_changed";
                objective_type->SetObjectPropertyValue(required.GetRawPtr(required.AddValues(1)), ammunition);
                consume->SetPropertyValueInContainer(mounted, true);
            }
            if (!mount_shadow_mission_tables(stock, schema)) return "stock_shadow_mission_tables_unavailable";
            if (ensure_table || role == Role::client) return "stock-mounted-journal-mounted";
            auto* entry = active.add(name, row);
            if (!entry) return "stock_mounted_journal_active_unavailable";
            row->CopyCompleteValue(entry, mounted);
            step->SetPropertyValueInContainer(entry, 1);
            return std::format("stock-mounted-journal-seeded\t{}\t{}", 1, final->GetPropertyValueInContainer(entry));
        }
        auto* entry = active.row(name);
        if (role == Role::host && action == "mounted-advance")
        {
            if (!entry || step->GetPropertyValueInContainer(entry) != 1)
                return "stock_mounted_journal_advance_unavailable";
            const int end = final->GetPropertyValueInContainer(entry);
            if (end <= 1) return "stock_mounted_journal_advance_unavailable";
            step->SetPropertyValueInContainer(entry, end);
            return std::format("stock-mounted-journal-advanced\t{}", end);
        }
        if (role == Role::host && action == "mounted-complete-document-stock-id" && entry)
        {
            step->SetPropertyValueInContainer(entry, -10);
            return "stock-mounted-document-completed";
        }
        if (role == Role::host && action.starts_with("mounted-retire") &&
            (action == "mounted-retire" || child || companion || extra != names.end()))
            return active.remove(name, row) ? "stock-mounted-journal-absent" : "stock_mounted_journal_removal_unverified";
        if (role == Role::host && action == "mounted-finish-companion")
        {
            const auto* definition = table ? table->FindRowUnchecked(name) : nullptr;
            if (!definition || entry) return "stock_mounted_journal_companion_unavailable";
            const auto end = final->GetPropertyValueInContainer(definition);
            auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
            auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
            if (end <= 1 || !cash || !xp) return "stock_mounted_journal_companion_unavailable";
            auto* added = active.add(name, row);
            if (!added) return "stock_mounted_journal_companion_unavailable";
            row->CopyCompleteValue(added, definition);
            step->SetPropertyValueInContainer(added, end);
            return std::format("stock-mounted-journal-finished\t{}\t{}\t{}", end,
                cash->GetPropertyValueInContainer(added), xp->GetPropertyValueInContainer(added));
        }
        const bool reward_callback = action == "mounted-finish-callback";
        if (role == Role::host && (action == "mounted-finish" || action == "mounted-finish-voucher" || reward_callback))
        {
            if (!entry || step->GetPropertyValueInContainer(entry) != 1 ||
                active.row(U::FName{mounted_child_name, U::FNAME_Find})) return "stock_mounted_journal_finish_unavailable";
            const int end = final->GetPropertyValueInContainer(entry);
            auto* reward = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
            auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
            if (end <= 1 || !reward || !xp) return "stock_mounted_journal_reward_unavailable";
            if (action == "mounted-finish-voucher")
            {
                auto* rewards = field<U::FArrayProperty>(schema, STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A"));
                auto* reward_type = rewards ? U::CastField<U::FClassProperty>(rewards->GetInner()) : nullptr;
                auto* voucher = load_fixture_item_class(
                    STR("/Game/Classes/Items/Key_Items/Item_DebtVoucher_3Mil.Item_DebtVoucher_3Mil_C"),
                    STR("/Game/Classes/Items/Key_Items/Item_DebtVoucher_3Mil.Item_DebtVoucher_3Mil"));
                auto* bandage = load_fixture_item_class(fixture_bandage_class,
                    STR("/Game/Classes/Items/Item_Bandage.Item_Bandage"));
                if (!reward_type || !voucher || !bandage) return "stock_mounted_voucher_schema_unavailable";
                U::FScriptArrayHelper rows(rewards, rewards->ContainerPtrToValuePtr<void>(entry));
                if (rows.Num() != 0) return "stock_mounted_voucher_reward_unavailable";
                rows.AddValues(2);
                reward_type->SetObjectPropertyValue(rows.GetRawPtr(0), voucher);
                reward_type->SetObjectPropertyValue(rows.GetRawPtr(1), bandage);
            }
            if (reward_callback)
            {
                auto* board = U::Cast<U::AActor>(mounted_board.Get());
                if (!board || !watch_turnin(board, name, save)) return "stock_mounted_callback_witness_unavailable";
            }
            step->SetPropertyValueInContainer(entry, end);
            auto report = std::format("stock-mounted-journal-finished\t{}\t{}\t{}", end,
                reward->GetPropertyValueInContainer(entry), xp->GetPropertyValueInContainer(entry));
            if (reward_callback) report.append(std::format("\t{}\t{}", mounted_callback_cash, mounted_callback_xp));
            return report;
        }
        const bool fallback = action == "mounted-view-fallback";
        if (role != Role::client || (!fallback && action != "mounted-view" && action != "mounted-view-child" &&
            action != "mounted-view-stock-id-child"))
            return "stock_mounted_journal_fixture_invalid";
        if (!entry) return "stock-mounted-journal-absent";
        if (fallback)
        {
            auto* stock = find<U::UDataTable>(stock_path);
            const U::FName reference{STR("Photo_BrnzQuarry"), U::FNAME_Find};
            const auto* definition = stock && stock->GetRowStruct().Get() == schema && !reference.IsNone() ?
                stock->FindRowUnchecked(reference) : nullptr;
            if (table || !definition || title->GetSize() != U::FText::StaticSize() ||
                U::FText::StaticSize() > U::FText::MaxStorageSize ||
                RuntimeQuestText::read(title, title->ContainerPtrToValuePtr<void>(entry)) !=
                    RuntimeQuestText::read(title, title->ContainerPtrToValuePtr<void>(definition)))
                return "stock_mounted_journal_fallback_unverified";
        }
        else
        {
            const auto* definition = table ? table->FindRowUnchecked(name) : nullptr;
            if (!definition || !title->Identical(title->ContainerPtrToValuePtr<void>(entry),
                title->ContainerPtrToValuePtr<void>(definition))) return "stock_mounted_journal_display_unverified";
        }
        return std::format("stock-mounted-journal-visible\t{}\t{}", step->GetPropertyValueInContainer(entry),
            final->GetPropertyValueInContainer(entry));
    }

    std::string stock_runtime_journal_fixture(U::UObject* save, std::string_view action, Role role)
    {
        TurninMap active;
        auto* row = active.bind<U::FStructProperty>(save, STR("ActiveQuests"));
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        RuntimeQuestText text;
        if (!row || !schema || row->GetStruct().Get() != schema || !step || !final || !text.bind(schema))
            return "stock_runtime_journal_schema_unavailable";
        const U::FName name{runtime_quest_name, role == Role::host ? U::FNAME_Add : U::FNAME_Find};
        auto* entry = active.row(name);
        if (role == Role::host && action == "mounted-runtime-finish")
        {
            if (!entry || !text.matches(entry) || step->GetPropertyValueInContainer(entry) != 1 ||
                final->GetPropertyValueInContainer(entry) != 2) return "stock_runtime_journal_host_definition_unverified";
            step->SetPropertyValueInContainer(entry, 2);
            return "stock-runtime-journal-ready";
        }
        if (role == Role::host && action == "mounted-runtime-retire")
        {
            if (!entry || !text.matches(entry)) return "stock_runtime_journal_host_definition_unverified";
            return active.remove(name, row) ? "stock-runtime-journal-absent" : "stock_runtime_journal_retire_failed";
        }
        if (role != Role::client || action != "mounted-runtime-view") return "stock_runtime_journal_fixture_invalid";
        if (!entry) return "stock-runtime-journal-absent";
        if (!text.matches(entry, true)) return "stock_runtime_journal_text_unverified";
        return std::format("stock-runtime-journal-visible\t{}\t{}", step->GetPropertyValueInContainer(entry),
            final->GetPropertyValueInContainer(entry));
    }

    std::string stock_counter_fixture(const Seat& seat, U::UObject* save, std::string_view operation, Role role)
    {
        constexpr auto updater_class = STR("/Game/Classes/ScriptingActors/SaveFlag_Updater_BP.SaveFlag_Updater_BP_C");
        const U::FName quest{STR("Sab_Fuel_01"), U::FNAME_Find};
        const U::FName key{STR("Kill_ForestTank"), U::FNAME_Add};
        TurninMap quests, flags;
        auto* row = quests.bind<U::FStructProperty>(save, STR("ActiveQuests"));
        auto* count = flags.bind<U::FIntProperty>(save, STR("Flags"));
        auto* schema = row ? row->GetStruct().Get() : nullptr;
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* track = field<U::FNameProperty>(schema, STR("TrackFlag_ForStep_111_31112EA54B887C1D869E1291BC819774"));
        if (!step || !track || !count || quest.IsNone()) return "stock_counter_fixture_layout_unavailable";
        auto* active = quests.row(quest);
        const auto* counter = flags.row(key);
        if (operation == "counter-read")
        {
            if (!active) return "stock-counter-quest-absent";
            return std::format("stock-counter\t{}\t{}\t{}", step->GetPropertyValueInContainer(active),
                counter ? std::to_string(count->GetPropertyValue(counter)) : "-",
                RC::to_utf8_string(track->GetPropertyValueInContainer(active).ToString()));
        }
        if (role != Role::host) return "stock_counter_fixture_role_unavailable";
        if (operation == "counter-seed" && !active && !counter)
        {
            auto* stock = find<U::UDataTable>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT"));
            const auto* authored = stock && stock->GetRowStruct().Get() == schema ? stock->FindRowUnchecked(quest) : nullptr;
            if (!authored || track->GetPropertyValueInContainer(authored) != key)
                return "stock_counter_fixture_recipe_unavailable";
            auto* target = quests.add(quest, row);
            auto* value = flags.add(key, count);
            if (!target || !value) return "stock_counter_fixture_seed_unavailable";
            row->CopyCompleteValue(target, authored);
            // Exercise a saved row whose stock Journal already recorded a count of zero.
            step->SetPropertyValueInContainer(target, 0);
            count->SetPropertyValue(value, 0);
            return "stock-counter-seeded";
        }
        if (!active || !counter) return "stock_counter_fixture_seed_missing";
        if (operation == "counter-complete")
        {
            step->SetPropertyValueInContainer(active, -10);
            return "stock-counter-completed";
        }
        if (operation == "counter-clear")
            return flags.remove(key, count) ? "stock-counter-cleared" : "stock_counter_fixture_remove_failed";
        if (operation != "counter-increment") return "stock_counter_fixture_action_unavailable";

        auto* type = load_simmi_script_class(updater_class);
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        if (!type || !live(pawn)) return "stock_counter_fixture_updater_class_unavailable";
        std::string_view diagnostic;
        auto* actor = stock_weather_spawn(U::Cast<U::UWorld>(seat.world.Get()), pawn, type,
            pawn->K2_GetActorLocation(), 1, [&](U::AActor* updater) {
                auto* flag = field<U::FNameProperty>(updater, STR("Key ID"));
                auto* amount = field<U::FIntProperty>(updater, STR("Value"));
                auto* overwrite = field<U::FBoolProperty>(updater, STR("Overwrite"));
                if (!flag || !amount || !overwrite) return false;
                flag->SetPropertyValueInContainer(updater, key);
                amount->SetPropertyValueInContainer(updater, 1);
                overwrite->SetPropertyValueInContainer(updater, false);
                return true;
            }, nullptr, &diagnostic);
        if (!actor) return std::string(diagnostic);
        auto* signal = actor->GetFunctionByNameInChain(U::FName{STR("Send_PowerSignal"), U::FNAME_Find});
        auto* powered = field<U::FBoolProperty>(signal, STR("Powered"));
        auto* instigator = field<U::FObjectProperty>(signal, STR("Instigator"));
        const bool qualified = powered && instigator && signal->GetOuterPrivate() == type &&
            signal->GetNumParms() == 2 && signal->GetParmsSize() == 16 &&
            powered->GetOffset_Internal() == 0 && instigator->GetOffset_Internal() == 8 &&
            instigator->GetPropertyClass().Get() == find<U::UClass>(STR("/Script/Engine.Actor"));
        const int before = count->GetPropertyValue(counter);
        if (qualified)
        {
            alignas(8) std::array<std::byte, 16> args{};
            powered->SetPropertyValueInContainer(args.data(), true);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), pawn);
            actor->ProcessEvent(signal, args.data());
        }
        actor->K2_DestroyActor();
        if (!qualified) return "stock_counter_fixture_signal_schema";
        counter = flags.row(key);
        return counter && count->GetPropertyValue(counter) == before + 1 ?
            "stock-counter-advanced" : "stock_counter_fixture_increment_failed";
    }

    std::string stock_board_turnin_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        if (!stock_board_turnin_fixture_enabled() || session::world_package(world) != stock_board_map ||
            !bool_field(seat.pawn.Get(), STR("Dead"), false) || !exact(canonical, turnin_save_type) ||
            object_field(seat.pawn.Get(), STR("Save")) != canonical)
            return "stock_board_turnin_fixture_scope_unavailable";
        if ((request.action == 72 && role == Role::host || request.action == 74 && role == Role::client) &&
            request.pawn == "voucher-debt")
        {
            const auto debt = stock_board_turnin_flag(canonical, STR("Player_Debt"));
            return debt ? std::format("stock-board-voucher-debt\t{}", *debt) : "stock_board_voucher_debt_unavailable";
        }
        if (request.action == 74 && role == Role::client && request.pawn == "voucher-backpack")
        {
            auto* backpack = field<U::FArrayProperty>(canonical, STR("PlayerBackpack"));
            auto* row = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
            auto* schema = row ? row->GetStruct().Get() : nullptr;
            auto* item_class = field<U::FClassProperty>(schema, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
            auto* bandage = load_fixture_item_class(fixture_bandage_class,
                STR("/Game/Classes/Items/Item_Bandage.Item_Bandage"));
            if (!item_class || !bandage) return "stock_board_voucher_backpack_unavailable";
            U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(canonical));
            std::vector<std::string> ids;
            for (int i = 0; i < rows.Num(); ++i)
            {
                const auto* item = rows.GetRawPtr(i);
                if (item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(item)) != bandage) continue;
                const auto exported = silverfish::loot_escrow::export_stock_inventory_row(canonical, row, item);
                if (!exported) return "stock_board_voucher_backpack_row_unavailable";
                ids.push_back(exported->guid);
            }
            std::ranges::sort(ids);
            std::string result = "stock-board-voucher-backpack";
            for (const auto& id : ids) result.append("\t").append(id);
            return result;
        }
        if (((request.action == 72 && role == Role::host) || (request.action == 74 && role == Role::client)) &&
            request.pawn.starts_with("counter-"))
            return stock_counter_fixture(seat, canonical, request.pawn, role);
        if (((request.action == 72 && role == Role::host) || (request.action == 74 && role == Role::client)) &&
            request.pawn.starts_with("mounted-"))
        {
            if (request.pawn.starts_with("mounted-board-") || request.pawn.starts_with("mounted-runtime-board-"))
                return stock_mounted_board_fixture(seat, request.pawn, role);
            if (request.pawn.starts_with("mounted-runtime-")) return stock_runtime_journal_fixture(canonical, request.pawn, role);
            return stock_mounted_journal_fixture(canonical, request.pawn, role);
        }
        if (request.action == 72 && role == Role::host)
        {
            if (request.pawn == "callback") return finish_turnin_witness();
            return stock_board_turnin_xp_read(seat, canonical, request.pawn);
        }
        if (request.action == 74 && role == Role::client)
        {
            if (request.pawn == "xp")
            {
                const auto xp = silverfish::stock_board_contract::read_quest_xp(canonical);
                return xp ? std::format("stock-board-guest-xp\t{}\t{}", xp->balance, xp->earned)
                          : "stock_board_turnin_guest_xp_unavailable";
            }
            const auto cash = stock_board_turnin_flag(canonical, STR("Player_Cash"));
            const auto debt = stock_board_turnin_flag(canonical, STR("Player_Debt"));
            if (!cash || !debt) return "stock_board_turnin_guest_wallet_unavailable";
            if (request.pawn.empty()) return std::format("stock-board-guest-wallet\t{}\t{}", *cash, *debt);
            const bool credit = request.pawn == "credit";
            if ((!credit && request.pawn != "debit") || *cash < 7 || *cash > std::numeric_limits<int>::max() - 7)
                return "stock_board_turnin_guest_wallet_edit_unavailable";
            silverfish::stock_wallet::Wallet wallet;
            auto* instance = seat.instance.Get();
            if (!wallet.bind(instance) || wallet.amount(instance) != *cash)
                return "stock_board_turnin_guest_wallet_unavailable";
            wallet.change(instance, 7, !credit);
            const auto after = stock_board_turnin_flag(canonical, STR("Player_Cash"));
            if (!after || *after != *cash + (credit ? 7 : -7))
                return "stock_board_turnin_guest_wallet_edit_unverified";
            return std::format("stock-board-guest-wallet-edit\t{}\t{}", *cash, *after);
        }
        const std::string_view selection = request.pawn;
        constexpr std::string_view reopen_prefix = "reopen|";
        const bool reopening = request.action == 70 && role == Role::host && selection.starts_with(reopen_prefix);
        const auto id = reopening ? selection.substr(reopen_prefix.size()) : selection;
        const auto quest = std::ranges::find(turnin_quests, id, &TurninQuest::id);
        if (quest == turnin_quests.end()) return "stock_board_turnin_fixture_quest_unavailable";
        auto* board = silverfish::stock_board_contract::resolve_board(world, stock_board_actor);
        if (!board) return "stock_board_turnin_fixture_board_unavailable";
        if (request.action == 70 && role == Role::host)
        {
            auto ready = stock_board_seed_turnin(canonical, board, *quest, reopening ? -10 : 1);
            if (ready.starts_with("stock-board-objective-ready\t") &&
                !watch_turnin(board, U::FName{quest->name, U::FNAME_Find}))
                return "stock_board_turnin_witness_unavailable";
            return ready;
        }
        if (request.action == 71 && role == Role::client) return stock_board_click(seat, board, true, quest->id, true);
        return "stock_board_turnin_fixture_action_unavailable";
    }
}
