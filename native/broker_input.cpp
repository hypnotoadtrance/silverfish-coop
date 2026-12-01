#include "broker_input.hpp"
#include "content_paths.hpp"
#include "interaction_input.hpp"
#include "stock_board_contract.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto world_path = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01");
    constexpr auto speaker_path = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01:PersistentLevel.NPC_Broker_C_1");
    constexpr auto speaker_class = STR("/Game/Classes/NPCs/NPC_Characters/NPC_Broker.NPC_Broker_C");
    constexpr auto dialogue_class = STR("/Game/Classes/ScriptingActors/Dialogue_Controler_BP.Dialogue_Controler_BP_C");
    constexpr auto dialogue_table = STR("/Game/Classes/Libraries/Tables_Dialogue/Dialogue_Broker_DT.Dialogue_Broker_DT");
    constexpr auto scientist_world = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01");
    constexpr auto scientist_speaker = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.NPC_DrMosby_C_1");
    constexpr auto scientist_class = STR("/Game/Classes/NPCs/NPC_Characters/NPC_DrMosby.NPC_DrMosby_C");
    constexpr auto scientist_conversation = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.Dialogue_Controler_BP_C_1");
    constexpr auto scientist_results_conversation =
        STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.Dialogue_Controler_BP_C_4");
    constexpr auto scientist_dialogue_table = STR("/Game/Classes/Libraries/Tables_Dialogue/Dialogue_DrMosby_DT.Dialogue_DrMosby_DT");
    constexpr auto quests_table = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
    constexpr auto response_type = STR("/Game/Classes/Libraries/Structs/DialogueResponce_Struct.DialogueResponce_Struct");
    constexpr auto station_path = STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01:PersistentLevel.ItemRequest_TradeStation_BP_C_1");
    constexpr auto station_class = STR("/Game/Classes/Actors/ItemRequest_TradeStation_BP.ItemRequest_TradeStation_BP_C");
    constexpr auto callback_path = STR("/Game/Classes/Actors/ItemRequest_TradeStation_BP.ItemRequest_TradeStation_BP_C:SendInteractionToActor");
    constexpr auto buyer_enum = STR("/Game/Classes/Libraries/Enums_Lib/QuestTurnIns_Enum.QuestTurnIns_Enum");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr std::uint8_t broker_buyer = 1;
    constexpr auto lease = std::chrono::milliseconds(1500);
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;

    using silverfish::native_broker_input::Quest;
    constexpr std::wstring_view drill_flags[]{STR("Topic_EPC"), STR("Topic_DrillLab")};
    constexpr Quest quests[]{
        {"Clct_EManifest", STR("Clt_DrillHead_Brkr"),
         STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01:PersistentLevel.Dialogue_Controler_BP_C_3"),
         STR("Broker_Questline_02"), STR("/Game/Classes/Items/Books_Items/Item_EtrCartManifest.Item_EtrCartManifest_C"),
         STR("BrokerQuest_03"), nullptr, 1, 10000, 0, {}},
        {"Clt_DrillHead_Brkr", STR("Clct_ECart_Chem_01"),
         STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01:PersistentLevel.Dialogue_Controler_BP_C_2"),
         STR("Broker_Questline_01"), STR("/Game/Classes/Items/Artifacts/Art_DrillHead.Art_DrillHead_C"),
         STR("BrokerQuest_02"), STR("/Game/Classes/Items/Key_Items/Item_DebtVoucher_1Mil.Item_DebtVoucher_1Mil_C"),
         2, 0, 1000000, drill_flags},
        {"Clt_Tape_StoneMaze_01", nullptr, scientist_conversation, STR("Mosby_DrillQuest_01"),
         STR("/Game/Classes/Items/DataTapes/DataTape_StoneMaze_01.DataTape_StoneMaze_01_C"), nullptr,
         STR("/Game/Classes/Armor_Items/Armor_HazOp.Armor_HazOp_C"), 2, 7500, 0, {}, 1, true},
        {"Clt_DrillHead", STR("Clt_Tape_StoneMaze_01"), scientist_conversation, STR("Mosby_DrillQuest_02"),
         STR("/Game/Classes/Items/Artifacts/Art_DrillHead.Art_DrillHead_C"), nullptr,
         STR("/Game/Classes/Armor_Items/Armor_HazzardSuit.Armor_HazzardSuit_C"), 2, 10000, 0, {}, 1, true},
        {"Reverse_Drill", STR("Clt_DrillHead"), scientist_results_conversation, STR("Mosby_DrillQuest_03"),
         nullptr, nullptr, nullptr, 2, 100, 0, {}, 0, true, STR("Mosby_DrillTest")},
        {"Reverse_Drill", STR("Clt_DrillHead"), scientist_conversation, STR("Mosby_Questions"),
         nullptr, nullptr, nullptr, 8, 100, 0, {}, 7, true, nullptr, STR("Topic_DrillReverseOrder")},
    };

    struct Scope
    {
        U::FWeakObjectPtr pawn{}, controller{}, player{}, instance{}, driver{}, connection{}, world{}, station{}, box{};
        U::UFunction* callback{};
        U::FObjectProperty *interactor{}, *component{};
        U::FByteProperty* buyer{};
        Clock::time_point expires{}, pending_expires{};
        std::uint64_t generation{}, pending{};
        bool accepting{};
    };

    std::atomic<bool> installed{};
    std::atomic<std::uint64_t> generation{1};
    std::array callbacks{Hook::ERROR_ID, Hook::ERROR_ID};
    Scope scope;
    std::uint64_t sequence{};

    bool flag(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
            size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return flag("SILVERFISH_COOP_NATIVE_ZONE") && flag("SILVERFISH_COOP_NATIVE_BROKER_INPUT");
    }

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(U::UObject* container, const U::TCHAR* name)
    {
        auto* property = container ? U::CastField<T>(container->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* read(U::FObjectProperty* property, const void* container)
    {
        return property && container ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(container)) : nullptr;
    }

    U::UObject* object(U::UObject* container, const U::TCHAR* name)
    {
        return read(field<U::FObjectProperty>(container, name), container);
    }

    bool is_false(U::UObject* container, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(container, name);
        return property && !property->GetPropertyValueInContainer(container);
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->HasAnyFlags(excluded) && !value->IsUnreachable();
    }

    bool exact(U::UObject* value, U::UClass* type)
    {
        return live(value) && type && value->GetClassPrivate() == type;
    }

    bool in_world(U::UObject* actor, U::UObject* world)
    {
        return live(actor) && is_false(actor, STR("bActorIsBeingDestroyed")) &&
            static_cast<U::AActor*>(actor)->GetWorld() == world;
    }

    bool autonomous(U::UObject* actor)
    {
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 2;
    }

    Address address(U::UObject* value) { return reinterpret_cast<Address>(value); }

    bool live_scope(const Scope& current)
    {
        auto* pawn = current.pawn.Get();
        auto* controller = current.controller.Get();
        auto* player = current.player.Get();
        auto* instance = current.instance.Get();
        auto* world = current.world.Get();
        auto* driver = current.driver.Get();
        auto* connection = current.connection.Get();
        auto* station = current.station.Get();
        auto* box = current.box.Get();
        if (!live(world) || !live(instance) || !live(player) || !live(driver) || !live(connection) || !live(box) ||
            !in_world(pawn, world) || !autonomous(pawn) || !in_world(controller, world) || !autonomous(controller) ||
            !in_world(station, world) || static_cast<U::AActor*>(station)->GetLevel() != object(world, STR("PersistentLevel")) ||
            box->GetOuterPrivate() != station || object(station, STR("Box")) != box || !current.buyer ||
            current.buyer->GetPropertyValueInContainer(station) != broker_buyer ||
            object(world, STR("OwningGameInstance")) != instance || object(world, STR("NetDriver")) != driver ||
            object(driver, STR("World")) != world || object(driver, STR("ServerConnection")) != connection ||
            object(connection, STR("Driver")) != driver || object(controller, STR("Player")) != player ||
            object(player, STR("PlayerController")) != controller || object(controller, STR("Pawn")) != pawn ||
            object(pawn, STR("Controller")) != controller) return false;
        auto* local = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = local ? U::CastField<U::FObjectProperty>(local->GetInner()) : nullptr;
        if (!entry) return false;
        U::FScriptArrayHelper slots(local, local->ContainerPtrToValuePtr<void>(instance));
        return slots.Num() == 1 && read(entry, slots.GetRawPtr(0)) == player;
    }

    bool qualify_action(U::FObjectProperty* argument, U::UClass* type, int offset)
    {
        return argument && type && argument->GetPropertyClass().Get() == type &&
            argument->GetOffset_Internal() == offset && argument->HasAnyPropertyFlags(U::CPF_Parm) &&
            !argument->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
    }

    bool configure(Address requested, bool accepting)
    {
        const auto epoch = generation.load(std::memory_order_acquire);
        if (scope.generation == epoch && address(scope.pawn.Get()) == requested && live_scope(scope))
        {
            scope.accepting = accepting;
            if (!accepting) scope.pending = 0;
            scope.expires = Clock::now() + lease;
            return true;
        }

        scope = {};
        Scope next;
        auto* pawn_type = find<U::UClass>(pawn_class);
        auto* controller_type = find<U::UClass>(controller_class);
        auto* player_type = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* connection_type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
        auto* station_type = find<U::UClass>(station_class);
        auto* world = find<U::UWorld>(world_path);
        auto* station = find<U::UObject>(station_path);
        auto* box = object(station, STR("Box"));
        auto* buyer_type = find<U::UEnum>(buyer_enum);
        if (!pawn_type || !controller_type || !player_type || !connection_type || !buyer_type ||
            !live(world) || !exact(station, station_type) || !exact(box, find<U::UClass>(STR("/Script/Engine.BoxComponent"))))
            return false;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (address(candidate) != requested) return RC::LoopAction::Continue;
            if (exact(candidate, pawn_type)) next.pawn = candidate;
            return RC::LoopAction::Break;
        });
        auto* controller = object(next.pawn.Get(), STR("Controller"));
        auto* player = object(controller, STR("Player"));
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* driver = object(world, STR("NetDriver"));
        auto* connection = object(driver, STR("ServerConnection"));
        if (!exact(controller, controller_type) || !live(player) || !player->IsA(player_type) ||
            !exact(instance, find<U::UClass>(instance_class)) || !live(driver) ||
            !live(connection) || !connection->IsA(connection_type)) return false;
        next.controller = controller;
        next.player = player;
        next.instance = instance;
        next.driver = driver;
        next.connection = connection;
        next.world = world;
        next.station = station;
        next.box = box;
        next.buyer = field<U::FByteProperty>(station, STR("Buyer"));
        next.callback = find<U::UFunction>(callback_path);
        next.interactor = field<U::FObjectProperty>(next.callback, STR("Player"));
        next.component = field<U::FObjectProperty>(next.callback, STR("HitComponent"));
        if (!next.buyer || next.buyer->GetEnum().Get() != buyer_type || !next.callback ||
            next.callback->GetOuterPrivate() != station_type || next.callback->GetNumParms() != 2 ||
            next.callback->GetParmsSize() != sizeof(void*) * 2 || next.callback->GetReturnProperty() ||
            next.callback->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !qualify_action(next.interactor, pawn_type, 0) ||
            !qualify_action(next.component, find<U::UClass>(STR("/Script/Engine.SceneComponent")), sizeof(void*)) ||
            !live_scope(next)) return false;
        next.generation = epoch;
        next.expires = Clock::now() + lease;
        next.accepting = accepting;
        scope = next;
        return true;
    }

    bool available()
    {
        return installed.load(std::memory_order_acquire) && U::IsInGameThreadRaw();
    }

    void intercept(Iteration& iteration, U::UObject* actor, U::UFunction* action, const void* parameters)
    {
        if (!available() || !actor || actor != scope.station.Get() || !action || action != scope.callback ||
            !parameters || iteration.OriginalFunctionCallPrevented() ||
            scope.generation != generation.load(std::memory_order_acquire) || !live_scope(scope)) return;
        auto* pawn = scope.pawn.Get();
        if (read(scope.interactor, parameters) != pawn) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        // Broker handles this physical press. Do not dispatch a second generic
        // cooperative interaction from the same stock wrapper.
        const bool from_input = silverfish::native_interaction_input::consume_current_press(pawn);
        const auto now = Clock::now();
        auto* box = scope.box.Get();
        if (!from_input || !scope.accepting || now >= scope.expires || sequence == max_sequence ||
            (scope.pending && now < scope.pending_expires) || read(scope.component, parameters) != box ||
            object(pawn, STR("InteractionTarget_Component")) != box || !is_false(pawn, STR("Dead")) ||
            !is_false(scope.controller.Get(), STR("Loading"))) return;
        scope.pending = ++sequence;
        scope.pending_expires = now + lease;
    }

    bool row_pointer(const void* data, U::UScriptStruct* schema, U::UObject* table, U::FName row)
    {
        auto* data_table = field<U::FObjectProperty>(schema, STR("DataTable"));
        auto* row_name = field<U::FNameProperty>(schema, STR("RowName"));
        return data && data_table && row_name && !row.IsNone() &&
            read(data_table, data) == table && row_name->GetPropertyValueInContainer(data) == row;
    }

    bool authored_flags(U::UScriptStruct* schema, const void* response, const Quest& profile)
    {
        auto* map = field<U::FMapProperty>(schema, STR("Add_SaveFlags_13_0FEB9B204B1F6F013B6309BF12311EF7"));
        auto* key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
        auto* value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
        if (!key || !value) return false;
        const auto* flags = map->ContainerPtrToValuePtr<U::FScriptMap>(response);
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        if (key->GetOffset_Internal() != 0 || value->GetOffset_Internal() != layout.ValueOffset ||
            flags->Num() != static_cast<int>(profile.issue_flags.size()) ||
            flags->GetMaxIndex() < flags->Num() || flags->GetMaxIndex() > 16) return false;
        for (const auto flag : profile.issue_flags)
        {
            const U::FName name{flag.data(), U::FNAME_Find};
            if (name.IsNone()) return false;
            bool found = false;
            for (int index = 0; index < flags->GetMaxIndex(); ++index)
            {
                if (!flags->IsValidIndex(index)) continue;
                auto* pair = flags->GetData(index, layout);
                if (!pair || key->GetPropertyValueInContainer(pair) != name) continue;
                if (found || value->GetPropertyValueInContainer(pair) != 1) return false;
                found = true;
            }
            if (!found) return false;
        }
        return true;
    }

    template <typename Key, typename Collect>
    void dialogue_effect_map(U::UScriptStruct* schema, const void* response, const U::TCHAR* member, Collect collect)
    {
        namespace journal = silverfish::native_stock_quest_journal;
        auto* map = field<U::FMapProperty>(schema, member);
        auto* key = map ? U::CastField<Key>(map->GetKeyProp()) : nullptr;
        auto* value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
        if (!key || !value || key->GetArrayDim() != 1 || value->GetArrayDim() != 1 || value->GetSize() != sizeof(int))
            return;
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        const auto* flags = map->ContainerPtrToValuePtr<U::FScriptMap>(response);
        if (key->GetOffset_Internal() != 0 || value->GetOffset_Internal() != layout.ValueOffset ||
            flags->Num() < 1 || flags->Num() > journal::dialogue_effect_limit ||
            flags->GetMaxIndex() < flags->Num() || flags->GetMaxIndex() > 32) return;
        for (int index = 0; index < flags->GetMaxIndex(); ++index)
        {
            if (!flags->IsValidIndex(index)) continue;
            const auto* pair = flags->GetData(index, layout);
            if (pair) collect(key, key->GetPropertyValue(pair), value->GetPropertyValueInContainer(pair));
        }
    }

    silverfish::native_stock_quest_journal::DialogueEffects dialogue_effects(U::UScriptStruct* schema, const void* data)
    {
        namespace journal = silverfish::native_stock_quest_journal;
        journal::DialogueEffects result;
        dialogue_effect_map<U::FNameProperty>(schema, data, STR("Add_SaveFlags_13_0FEB9B204B1F6F013B6309BF12311EF7"),
            [&](auto* key, const U::FName& name, int points) {
                if (key->GetSize() != sizeof(U::FName) || name.IsNone()) return;
                auto label = RC::to_utf8_string(name.ToString());
                if (journal::valid_dialogue_flag(label)) result.flags.push_back({std::move(label), points});
            });
        auto* factions = find<U::UEnum>(STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum"));
        if (factions)
            dialogue_effect_map<U::FByteProperty>(schema, data, STR("Rep_Effect_33_CA3AB131482DEE2637F973B7480AA04F"),
                [&](auto* key, unsigned faction, int adjustment) {
                    if (key->GetSize() != 1 || key->GetEnum().Get() != factions || !adjustment) return;
                    const auto name = factions->GetNameByValue(faction);
                    if (!name.IsNone() && !name.ToString().ends_with(STR("_MAX")))
                        result.reputation.push_back({faction, adjustment});
                });
        auto* pings = field<U::FArrayProperty>(schema, STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"));
        auto* key = pings ? U::CastField<U::FStrProperty>(pings->GetInner()) : nullptr;
        if (key && key->GetArrayDim() == 1 && key->GetSize() == 16)
        {
            const int count = U::FScriptArrayHelper(pings, pings->ContainerPtrToValuePtr<void>(data)).Num();
            result.scripted = count > 0 && count <= 32;
        }
        return result;
    }

    const void* cooked_offer(U::UWorld* world, const Quest& profile)
    {
        namespace broker = silverfish::native_broker_input;
        if (!live(world) || world->GetPathName() != (profile.scientist ? scientist_world : world_path) ||
            !broker::resident_offer_speaker(world)) return nullptr;
        auto* conversation = find<U::UObject>(profile.conversation);
        if (!exact(conversation, find<U::UClass>(dialogue_class)) || !conversation->HasAnyFlags(U::RF_WasLoaded) ||
            !in_world(conversation, world) ||
            static_cast<U::AActor*>(conversation)->GetLevel() != object(world, STR("PersistentLevel"))) return nullptr;
        auto* table = find<U::UDataTable>(profile.scientist ? scientist_dialogue_table : dialogue_table);
        auto* journal = find<U::UDataTable>(quests_table);
        auto* schema = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/Conversation_Struct.Conversation_Struct"));
        auto* response_schema = find<U::UScriptStruct>(response_type);
        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* pointer = field<U::FStructProperty>(conversation, STR("ConversationPointer"));
        auto* priority = field<U::FBoolProperty>(conversation, STR("Prioroty"));
        const U::FName row{profile.row, U::FNAME_Find};
        const U::FName root{profile.conversation_root ? profile.conversation_root :
            profile.scientist ? STR("Mosby_Greet") : profile.row, U::FNAME_Find};
        const auto quest_id = RC::to_wstring(profile.id);
        const U::FName quest{quest_id.c_str(), U::FNAME_Find};
        if (!table || !journal || !schema || !response_schema || !handle || table->GetRowStruct().Get() != schema ||
            table->GetRowMap().Num() > 256 || row.IsNone() || quest.IsNone() ||
            (!profile.scientist && (!priority || !priority->GetPropertyValueInContainer(conversation))) ||
            !pointer || pointer->GetStruct().Get() != handle ||
            !row_pointer(pointer->ContainerPtrToValuePtr<void>(conversation), handle, table, root)) return nullptr;

        const auto* line = table->FindRowUnchecked(row);
        auto* responses = field<U::FArrayProperty>(schema, STR("PlayerResponces_6_DA452ED342AF8EEEC7BD299C134AF0F3"));
        auto* response_row = responses ? U::CastField<U::FStructProperty>(responses->GetInner()) : nullptr;
        if (!line || !response_row || response_row->GetStruct().Get() != response_schema) return nullptr;
        U::FScriptArrayHelper choices(responses, responses->ContainerPtrToValuePtr<void>(line));
        if (choices.Num() != profile.choices) return nullptr;
        const auto* result = choices.GetRawPtr(profile.response_index);
        auto* terminal = field<U::FBoolProperty>(response_schema, STR("Terminate_Convo_5_BAA128604982D7FC877B498C6500026C"));
        auto* activate = field<U::FArrayProperty>(response_schema, STR("Activate_Quests_22_323EA585468EFFDA9A12A188EBDF5022"));
        auto* activated = activate ? U::CastField<U::FStructProperty>(activate->GetInner()) : nullptr;
        if (!terminal || !terminal->GetPropertyValueInContainer(result) || !activated || activated->GetStruct().Get() != handle)
            return nullptr;
        U::FScriptArrayHelper offers(activate, activate->ContainerPtrToValuePtr<void>(result));
        if (offers.Num() != 1 || !row_pointer(offers.GetRawPtr(0), handle, journal, quest)) return nullptr;

        for (const auto* name : {STR("Check_TurnIn_Quests_20_4B851D164A4A4164B7B74D80DE4EED23"),
                STR("Add_JournalEntries_17_E77934214DFD7B85991F729C59678191"), STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD")})
        {
            auto* array = field<U::FArrayProperty>(response_schema, name);
            if (!array || U::FScriptArrayHelper(array, array->ContainerPtrToValuePtr<void>(result)).Num() != 0) return nullptr;
        }
        for (const auto* name : {STR("Flags_HideIfMet_28_6501CD9247D8EA6D695B5C9F5FD8C639"),
                STR("Rep_Effect_33_CA3AB131482DEE2637F973B7480AA04F")})
        {
            auto* map = field<U::FMapProperty>(response_schema, name);
            if (!map || map->ContainerPtrToValuePtr<U::FScriptMap>(result)->Num() != 0) return nullptr;
        }
        auto* requirements = field<U::FMapProperty>(response_schema, STR("Flags_PreReq_26_50B864DB4BE3226CB3721BB63C4D74DE"));
        if (!requirements) return nullptr;
        auto* data = requirements->ContainerPtrToValuePtr<U::FScriptMap>(result);
        if (data->Num() != (profile.response_prerequisite ? 1 : 0)) return nullptr;
        if (profile.response_prerequisite)
        {
            auto* key = U::CastField<U::FNameProperty>(requirements->GetKeyProp());
            auto* value = U::CastField<U::FIntProperty>(requirements->GetValueProp());
            const U::FName expected{profile.response_prerequisite, U::FNAME_Find};
            if (!key || key->GetOffset_Internal() != 0 || key->GetSize() != sizeof(U::FName) ||
                !value || value->GetSize() != sizeof(int) || expected.IsNone() ||
                data->GetMaxIndex() < 1 || data->GetMaxIndex() > 16) return nullptr;
            const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            if (value->GetOffset_Internal() != layout.ValueOffset) return nullptr;
            bool found = false;
            for (int index = 0; index < data->GetMaxIndex(); ++index)
                if (data->IsValidIndex(index))
                {
                    const auto* entry = data->GetData(index, layout);
                    found = entry && key->GetPropertyValueInContainer(entry) == expected &&
                        value->GetPropertyValueInContainer(entry) == 1;
                }
            if (!found) return nullptr;
        }
        return authored_flags(response_schema, result, profile) ? result : nullptr;
    }

    // Validate the live stock menu and card before any authored response comparison.
    bool selected_response(U::UWorld* world, U::UObject* pawn, U::UObject* menu, U::UObject* response)
    {
        namespace engine = silverfish::weather_reflection;
        if (!live(pawn) || !exact(menu, find<U::UClass>(STR("/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C"))) ||
            menu->GetWorld() != world ||
            !exact(response, find<U::UClass>(STR("/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C"))) ||
            object(response, STR("ParentWidget_Ref")) != menu) return false;
        engine::Call owner{menu, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        owner.invoke(menu);
        if (owner.output(0) != pawn) return false;
        auto* list = object(menu, STR("VerticalBox_PlayerResponces"));
        if (!exact(list, find<U::UClass>(STR("/Script/UMG.VerticalBox")))) return false;
        engine::Call count{list, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        engine::Call child{list, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true)) return false;
        count.invoke(list);
        const int size = length->GetPropertyValueInContainer(count.data.data());
        if (size < 1 || size > 16) return false;
        for (int index = 0; index < size; ++index)
        {
            child.copy_at(0, index);
            child.invoke(list);
            if (child.output(8) == response) return true;
        }
        return false;
    }

    int set_scope(const Lua& lua)
    {
        bool accepted = false;
        if (available() && lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_bool(2))
        {
            const auto pawn = lua.get_integer();
            const auto accepting = lua.get_bool();
            accepted = pawn > 0 && configure(static_cast<Address>(pawn), accepting);
        }
        lua.set_bool(accepted);
        return 1;
    }

    int take(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto requested = lua.get_integer();
        if (requested <= 0 || address(scope.pawn.Get()) != static_cast<Address>(requested) || !scope.pending) return 0;
        const auto now = Clock::now();
        const auto pending = scope.pending;
        scope.pending = 0;
        if (now >= scope.expires || now >= scope.pending_expires || !scope.accepting ||
            scope.generation != generation.load(std::memory_order_acquire) || !live_scope(scope)) return 0;
        lua.set_integer(static_cast<std::int64_t>(pending));
        return 1;
    }

    int clear(const Lua&)
    {
        silverfish::native_broker_input::clear_scope();
        return 0;
    }
}

namespace silverfish::native_broker_input
{
    U::UObject* resident_speaker(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || world->GetPathName() != world_path) return nullptr;
        auto* actor = find<U::UObject>(speaker_path);
        return exact(actor, find<U::UClass>(speaker_class)) && actor->HasAnyFlags(U::RF_WasLoaded) && in_world(actor, world) &&
            static_cast<U::AActor*>(actor)->GetLevel() == object(world, STR("PersistentLevel")) ? actor : nullptr;
    }

    U::UObject* resident_offer_speaker(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !live(world)) return nullptr;
        if (world->GetPathName() != scientist_world) return resident_speaker(world);
        auto* actor = find<U::UObject>(scientist_speaker);
        auto* alive = field<U::FBoolProperty>(actor, STR("Alive"));
        return exact(actor, find<U::UClass>(scientist_class)) && actor->HasAnyFlags(U::RF_WasLoaded) && in_world(actor, world) &&
            static_cast<U::AActor*>(actor)->GetLevel() == object(world, STR("PersistentLevel")) &&
            alive && alive->GetPropertyValueInContainer(actor) ? actor : nullptr;
    }

    const Quest* quest(std::string_view id)
    {
        const auto match = std::ranges::find(quests, id, &Quest::id);
        return match != std::end(quests) ? match : nullptr;
    }

    bool authored_offer(U::UWorld* world, const Quest& profile)
    {
        return cooked_offer(world, profile) != nullptr;
    }

    const Quest* selected_offer(U::UWorld* world, U::UObject* pawn, U::UObject* menu, U::UObject* response)
    {
        auto* speaker = resident_offer_speaker(world);
        if (!speaker || !selected_response(world, pawn, menu, response) || object(menu, STR("Speaking_NPC")) != speaker) return nullptr;
        auto* entry = field<U::FStructProperty>(response, STR("Entry"));
        if (!entry || entry->GetStruct().Get() != find<U::UScriptStruct>(response_type)) return nullptr;
        const auto* data = entry->ContainerPtrToValuePtr<void>(response);
        for (const auto& offer : quests)
            if (const auto* expected = cooked_offer(world, offer); expected && entry->Identical(data, expected)) return &offer;
        return nullptr;
    }

    QuestResponse selected_quest_response(U::UWorld* world, U::UObject* pawn, U::UObject* menu,
        U::UObject* response, bool host)
    {
        namespace journal = silverfish::native_stock_quest_journal;
        namespace contract = silverfish::stock_board_contract;
        constexpr int quest_limit = 8;
        auto* entry = field<U::FStructProperty>(response, STR("Entry"));
        auto* schema = entry ? entry->GetStruct().Get() : nullptr;
        if (!schema || schema != find<U::UScriptStruct>(response_type) || !selected_response(world, pawn, menu, response))
            return {};
        const auto* data = entry->ContainerPtrToValuePtr<void>(response);
        QuestResponse effects;
        effects.effects = dialogue_effects(schema, data);
        auto* activate = field<U::FArrayProperty>(schema, STR("Activate_Quests_22_323EA585468EFFDA9A12A188EBDF5022"));
        auto* redeem = field<U::FArrayProperty>(schema, STR("Check_TurnIn_Quests_20_4B851D164A4A4164B7B74D80DE4EED23"));
        if (!activate || !redeem) return effects;
        U::FScriptArrayHelper starts(activate, activate->ContainerPtrToValuePtr<void>(data));
        U::FScriptArrayHelper returns(redeem, redeem->ContainerPtrToValuePtr<void>(data));
        if (starts.Num() < 0 || starts.Num() > quest_limit || returns.Num() < 0 || returns.Num() > quest_limit ||
            (!starts.Num() && !returns.Num())) return effects;

        // Events are authored independently of quest starts and turn-ins.

        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* quest_schema = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct"));
        auto* table_field = field<U::FObjectProperty>(handle, STR("DataTable"));
        auto* row_field = field<U::FNameProperty>(handle, STR("RowName"));
        if (!handle || !quest_schema || !table_field || !row_field) return effects;
        const auto collect = [&](U::FArrayProperty* property, U::FScriptArrayHelper& rows,
            std::vector<journal::DialogueQuest>& quests) {
            auto* item = U::CastField<U::FStructProperty>(property->GetInner());
            if (!item || item->GetStruct().Get() != handle) return false;
            quests.reserve(rows.Num());
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* value = rows.GetRawPtr(index);
                auto* table = U::Cast<U::UDataTable>(read(table_field, value));
                const auto row = row_field->GetPropertyValueInContainer(value);
                if (!live(table) || table->GetRowStruct().Get() != quest_schema || row.IsNone() ||
                    !table->FindRowUnchecked(row)) return false;
                auto id = RC::to_utf8_string(row.ToString());
                if (id == "Note_FarmHouse") id = "Note_Farmhouse";
                auto path = RC::to_utf8_string(table->GetPathName());
                if (!content_paths::quest_id(std::string_view{id}) || !journal::valid_template_table(path) ||
                    std::ranges::find(quests, id, &journal::DialogueQuest::id) != quests.end()) return false;
                quests.emplace_back(std::move(id), std::move(path));
            }
            return true;
        };
        QuestResponse selected;
        std::vector<journal::DialogueQuest> candidates;
        if (!collect(activate, starts, selected.activations) || !collect(redeem, returns, candidates) ||
            std::ranges::any_of(candidates, [&](const auto& quest) {
                return std::ranges::find(selected.activations, quest.id, &journal::DialogueQuest::id) != selected.activations.end();
            })) return effects;
        selected.effects = std::move(effects.effects);
        if (host || candidates.empty()) return selected;

        const auto ready = contract::dialogue_turnins(object(pawn, STR("Save")), candidates);
        if (!ready || ready->empty()) return selected;
        const auto speaker = contract::dialogue_speaker_name(world, object(menu, STR("Speaking_NPC")));
        if (speaker.empty()) return selected;
        selected.turnins.reserve(ready->size());
        for (const auto quest : *ready)
            selected.turnins.emplace_back(std::format("{}|{}", speaker, quest));
        return selected;
    }

    U::UObject* resident_station(U::UWorld* world, U::UObject* component)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || world->GetPathName() != world_path) return nullptr;
        auto* station = find<U::UObject>(station_path);
        auto* box = object(station, STR("Box"));
        auto* buyer = field<U::FByteProperty>(station, STR("Buyer"));
        if (!exact(station, find<U::UClass>(station_class)) || !station->HasAnyFlags(U::RF_WasLoaded) ||
            !in_world(station, world) || static_cast<U::AActor*>(station)->GetLevel() != object(world, STR("PersistentLevel")) ||
            !exact(box, find<U::UClass>(STR("/Script/Engine.BoxComponent"))) || box->GetOuterPrivate() != station ||
            (component && component != box) || !buyer || buyer->GetEnum().Get() != find<U::UEnum>(buyer_enum) ||
            buyer->GetPropertyValueInContainer(station) != broker_buyer) return nullptr;
        return station;
    }

    void install_hooks()
    {
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& iteration, U::UObject* actor, U::UFunction* action, void* parameters) {
                intercept(iteration, actor, action, parameters);
            }, {false, false, owner, STR("Route stock local Broker redemption")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& iteration, U::UObject* actor, U::FFrame& frame, void*) {
                if (frame.Object() == actor) intercept(iteration, actor, frame.Node(), frame.Locals());
            }, {false, false, owner, STR("Route Blueprint guest Broker redemption")});
        if (callbacks[0] == Hook::ERROR_ID || callbacks[1] == Hook::ERROR_ID)
        {
            uninstall_hooks();
            return;
        }
        installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        clear_scope();
        for (auto& callback : callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        if (!enabled()) return;
        clear_scope();
        lua.register_function("SilverfishSetNativeBrokerInputScope", set_scope);
        lua.register_function("SilverfishTakeNativeBrokerInputPress", take);
        lua.register_function("SilverfishClearNativeBrokerInputScope", clear);
    }

    void clear_scope()
    {
        generation.fetch_add(1, std::memory_order_acq_rel);
        if (U::IsInGameThreadRaw()) scope = {};
    }
}
