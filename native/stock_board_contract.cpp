#include "stock_board_contract.hpp"
#include "broker_input.hpp"

#include "content_paths.hpp"
#include "quest_rewards.hpp"
#include "session_observation.hpp"
#include "stock_quest_journal.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace board_contract = silverfish::stock_board_contract;

namespace
{
    namespace U = RC::Unreal;
    namespace rewards = silverfish::native_quest_rewards;
    namespace journal = silverfish::native_stock_quest_journal;
    using silverfish::session_observation::Snapshot;
    using silverfish::content_paths::quest_id;
    using Guid = rewards::BoardObjectiveGuid;
    using Source = board_contract::Source;
    namespace broker_input = silverfish::native_broker_input;

    constexpr auto npc_path = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C");
    constexpr auto board_path = STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C");
    constexpr auto turn_in_enum_path = STR("/Game/Classes/Libraries/Enums_Lib/QuestTurnIns_Enum.QuestTurnIns_Enum");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto quest_path = STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct");
    constexpr auto table_path = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
    constexpr auto item_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto base_item_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto guid_path = STR("/Script/CoreUObject.Guid");
    constexpr int complete = -10;
    constexpr int max_menu = 128, max_journal = 4096, max_inventory = 4096;

    template <class T> T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <class T> T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* result = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return result && result->GetArrayDim() == 1 ? result : nullptr;
    }

    bool live(U::UObject* value)
    {
        constexpr auto flags = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->HasAnyFlags(flags) && !value->IsUnreachable();
    }

    bool exact(U::UObject* value, const U::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(path);
    }

    U::UObject* object_value(const U::FObjectProperty* property, const void* data)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(data));
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? object_value(property, owner) : nullptr;
    }

    std::optional<bool> flag(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(owner, name);
        return property ? std::optional{property->GetPropertyValueInContainer(owner)} : std::nullopt;
    }

    bool authority(U::UObject* actor)
    {
        auto* property = field<U::FByteProperty>(actor, STR("Role"));
        return property && property->GetPropertyValueInContainer(actor) == 3;
    }

    bool active_actor(U::AActor* actor, U::UWorld* world)
    {
        return live(actor) && flag(actor, STR("bActorIsBeingDestroyed")) == false && actor->GetWorld() == world;
    }

    std::string quest_text(U::FName key)
    {
        auto text = RC::to_string(key.ToString());
        // Stock uses the associated package's capitalization for this FName.
        return text == "Note_FarmHouse" ? "Note_Farmhouse" : text;
    }

    std::optional<U::FName> quest_name(std::string_view id)
    {
        if (!quest_id(id)) return {};
        const U::FName key{RC::to_wstring(id).c_str(), U::FNAME_Find};
        return !key.IsNone() && quest_text(key) == id ? std::optional{key} : std::nullopt;
    }

    struct Call
    {
        static constexpr int capacity = 64;
        U::UFunction* function{};
        alignas(std::max_align_t) std::array<std::byte, capacity> data{};

        Call(U::UClass* owner, const U::TCHAR* name, int params)
        {
            const U::FName key{name, U::FNAME_Find};
            auto* candidate = owner && !key.IsNone() ? owner->GetFunctionByNameInChain(key) : nullptr;
            if (live(candidate) && candidate->GetNumParms() == params && candidate->GetParmsSize() <= capacity)
                function = candidate;
        }

        template <class T> T* param(const U::TCHAR* name, bool out = false) const
        {
            auto* property = field<T>(function, name);
            return property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
                property->HasAnyPropertyFlags(U::CPF_OutParm) == out && property->GetOffset_Internal() >= 0 &&
                property->GetOffset_Internal() + property->GetSize() <= function->GetParmsSize() ? property : nullptr;
        }

        void invoke(U::UObject* target) { target->ProcessEvent(function, data.data()); }
    };

    constexpr auto turn_in_signature = STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C:TurnedInQuest__DelegateSignature");

    bool quest_parameter(U::UFunction* function, bool delegate_signature)
    {
        auto* quest = field<U::FNameProperty>(function, STR("QuestID"));
        return live(function) && quest && quest->GetSize() == sizeof(U::FName) &&
            quest->GetOffset_Internal() == 0 && quest->HasAnyPropertyFlags(U::CPF_Parm) &&
            !quest->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReferenceParm) &&
            function->GetNumParms() == 1 && function->GetParmsSize() == sizeof(U::FName) &&
            !function->GetReturnProperty() && (delegate_signature ||
                !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static));
    }

    struct TurnInCallback
    {
        U::FWeakObjectPtr receiver, function;
        U::FName name;
    };

    std::optional<std::vector<TurnInCallback>> turn_in_callbacks(U::AActor* board, U::UWorld* world, bool host)
    {
        auto* property = field<U::FMulticastInlineDelegateProperty>(board, STR("TurnedInQuest"));
        auto* signature = find<U::UFunction>(turn_in_signature);
        if (!active_actor(board, world) || !property || !signature ||
            property->GetSignatureFunction().Get() != signature ||
            property->GetSize() != sizeof(U::FMulticastScriptDelegate)) return {};
        const auto* delegate = property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(board);
        if (!delegate->IsBound()) return std::vector<TurnInCallback>{};
        if (delegate->Num() > 32 || !quest_parameter(signature, true)) return {};
        std::vector<TurnInCallback> callbacks;
        auto* component = find<U::UClass>(STR("/Script/Engine.ActorComponent"));
        for (const auto& binding : delegate->InvocationList)
        {
            auto* receiver = binding.GetUObject();
            const auto name = binding.GetFunctionName();
            if (!live(receiver) || name.IsNone()) continue;
            auto* owner = U::Cast<U::AActor>(receiver);
            if (!owner && component && receiver->IsA(component)) owner = U::Cast<U::AActor>(receiver->GetOuterPrivate());
            if (!active_actor(owner, world) || (host && !authority(owner))) return {};
            auto* level = owner->GetLevel();
            if (!live(level) || owner->GetOuterPrivate() != level ||
                (!owner->HasAnyFlags(U::RF_WasLoaded) && owner != object(level, STR("LevelScriptActor"))) ||
                !silverfish::native_zone::visible_actor_level(owner, world)) return {};
            auto* function = receiver->GetFunctionByNameInChain(name);
            if (!quest_parameter(function, false)) return {};
            callbacks.push_back({receiver, function, name});
        }
        return callbacks;
    }

    bool same_callback(const TurnInCallback& before, const TurnInCallback& after)
    {
        return before.receiver.Get() && before.function.Get() && before.receiver.Get() == after.receiver.Get() &&
            before.function.Get() == after.function.Get() && before.name == after.name;
    }

    struct Board
    {
        U::AActor* actor{};
        U::UClass* base{};
        U::UEnum* redemption_type{};
        U::FArrayProperty* redeemable{};
        U::FNameProperty* redemption_key{};
        int turn_in{};
        bool here{}, global{}, authored_turn_in{};
    };

    std::optional<Board> certify_board(U::AActor* actor, U::UWorld* world, U::UClass* base)
    {
        if (!base || !active_actor(actor, world) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !actor->IsA(base) || !silverfish::native_zone::visible_actor_level(actor, world) ||
            object(actor, STR("As Game Instance FP")) != object(world, STR("OwningGameInstance"))) return {};
        constexpr std::array functions{STR("SendInteractionToActor"), STR("Send_PowerSignal"),
            STR("Configure_Stock"), STR("TurnIn_Contracts")};
        if (!std::ranges::all_of(functions, [&](const auto* name) {
                const U::FName key{name, U::FNAME_Find};
                auto* stock = base->GetFunctionByNameInChain(key);
                return stock && actor->GetClassPrivate()->GetFunctionByNameInChain(key) == stock;
            })) return {};

        auto* box = object(actor, STR("Box"));
        auto* collision = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"));
        auto* collision_value = field<U::FByteProperty>(collision, STR("ReturnValue"));
        if (!exact(box, STR("/Script/Engine.BoxComponent")) || box->GetOuterPrivate() != actor ||
            !collision_value || collision_value != collision->GetReturnProperty() || collision->GetNumParms() != 1 ||
            collision->GetParmsSize() != 1 || collision_value->GetOffset_Internal() != 0 ||
            !collision->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        std::uint8_t mode{};
        box->ProcessEvent(collision, &mode);
        if (mode != 1 && mode != 3) return {};

        auto* id = field<U::FByteProperty>(actor, STR("TurnIn_ID"));
        auto* id_type = find<U::UEnum>(turn_in_enum_path);
        const auto here = flag(actor, STR("BountyBoard_RedeemableHere"));
        const auto global = flag(actor, STR("AcceptAllGlobalContracts"));
        if (!id || !id_type || id->GetEnum().Get() != id_type || !here || !global ||
            flag(actor, STR("ShowAllContracts")) != false || !flag(actor, STR("Display_GlobalContracts"))) return {};
        const auto turn_in = id->GetPropertyValueInContainer(actor);
        const auto name = id_type->GetNameByValue(turn_in);
        if (name.IsNone() || name.ToString().ends_with(STR("_MAX"))) return {};
        auto* list = field<U::FArrayProperty>(actor, STR("RedeemableQuests"));
        auto* key = list ? U::CastField<U::FNameProperty>(list->GetInner()) : nullptr;
        auto* delegate = field<U::FMulticastInlineDelegateProperty>(actor, STR("TurnedInQuest"));
        auto* signature = find<U::UFunction>(turn_in_signature);
        if (!key || key->GetSize() != sizeof(U::FName) || !delegate || !signature ||
            delegate->GetSignatureFunction().Get() != signature || delegate->GetSize() != sizeof(U::FMulticastScriptDelegate)) return {};
        const auto* callbacks = delegate->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor);
        return Board{actor, base, id_type, list, key, turn_in, *here, *global, callbacks->Num() != 0};
    }

    U::AActor* placed_actor(U::UWorld* world, std::string_view name, U::UClass* base)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || name.empty() || name.size() > 512) return nullptr;
        const bool streamed = name.starts_with("stream:");
        if (streamed) name.remove_prefix(7);
        const auto space = name.find(' ');
        const auto level = name.find(":PersistentLevel.", space);
        if (space == name.npos || level == name.npos || !name.substr(0, space).ends_with("_C")) return {};
        const auto package = name.substr(space + 1, level - space - 1);
        const auto instance = name.substr(level + 17);
        if (!silverfish::world_path::object(package) || instance.empty() || !std::ranges::all_of(instance, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
            })) return {};
        const auto world_name = RC::to_string(world->GetPathName());
        if ((package == world_name) == streamed) return {};
        auto* candidate = find<U::UObject>(RC::to_wstring(name.substr(space + 1)).c_str());
        if (!base || !live(candidate) || !candidate->IsA(base) || RC::to_string(candidate->GetFullName()) != name) return {};
        auto* actor = static_cast<U::AActor*>(candidate);
        if (!active_actor(actor, world) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !silverfish::native_zone::visible_actor_level(actor, world) ||
            (actor->GetOuterPrivate() == object(world, STR("PersistentLevel"))) == streamed) return {};
        return actor;
    }

    std::optional<Board> resolve(U::UWorld* world, std::string_view name)
    {
        auto* base = find<U::UClass>(board_path);
        return certify_board(placed_actor(world, name, base), world, base);
    }

    bool speaking_actor(U::AActor* actor, U::UWorld* world)
    {
        auto* base = find<U::UClass>(npc_path);
        return base && active_actor(actor, world) && actor->IsA(base) && actor->HasAnyFlags(U::RF_WasLoaded) &&
            silverfish::native_zone::visible_actor_level(actor, world) && flag(actor, STR("Alive")) == true;
    }

    struct Context
    {
        U::UWorld* world{};
        U::UObject *driver{}, *instance{}, *host{}, *save{}, *participant{}, *receiving{};
        Board board;
    };

    bool controlled(const silverfish::session_observation::Pawn& seat, U::UWorld* world, U::UObject* instance)
    {
        return exact(seat.actor, pawn_path) && active_actor(seat.actor, world) && authority(seat.actor) &&
            exact(seat.controller, controller_path) && active_actor(static_cast<U::AActor*>(seat.controller), world) &&
            authority(seat.controller) && object(seat.controller, STR("Pawn")) == seat.actor &&
            object(seat.actor, STR("Controller")) == seat.controller && object(seat.actor, STR("As Game Instance FP")) == instance &&
            exact(seat.save, save_path) && object(seat.actor, STR("Save")) == seat.save;
    }

    std::optional<Context> context(const Snapshot& host, std::string_view pawn, std::string_view name,
        Source source = Source::board)
    {
        auto* world = host.world;
        auto* driver = host.driver;
        if (!U::IsInGameThreadRaw() || !live(world) || !live(driver) || host.server_connection || host.pawns.empty() ||
            host.pawns.size() > 17 || host.map != silverfish::session_observation::world_package(world) ||
            object(world, STR("NetDriver")) != driver || object(driver, STR("World")) != world ||
            !field<U::FObjectProperty>(driver, STR("ServerConnection")) || object(driver, STR("ServerConnection"))) return {};
        auto* instance = object(world, STR("OwningGameInstance"));
        const auto& local = host.pawns.front();
        if (!exact(instance, instance_path) || local.controller != host.controller || !controlled(local, world, instance) ||
            object(instance, STR("SaveSlot_Ref")) != local.save || object(instance, STR("As Player FP")) != local.actor) return {};

        const auto seat = std::ranges::find(host.pawns, pawn, &silverfish::session_observation::Pawn::name);
        if (seat == host.pawns.end() || !controlled(*seat, world, instance) || flag(seat->actor, STR("Dead")) != false ||
            RC::to_string(seat->actor->GetFullName()) != pawn) return {};
        if (seat != host.pawns.begin())
        {
            auto* connection = object(seat->controller, STR("Player"));
            auto* connection_type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
            auto* connections = field<U::FArrayProperty>(driver, STR("ClientConnections"));
            auto* member = connections ? U::CastField<U::FObjectProperty>(connections->GetInner()) : nullptr;
            if (seat->save == local.save || !live(connection) || !connection_type || !connection->IsA(connection_type) ||
                object(connection, STR("Driver")) != driver || object(connection, STR("OwningActor")) != seat->controller ||
                object(connection, STR("PlayerController")) != seat->controller || !member) return {};
            U::FScriptArrayHelper rows(connections, connections->ContainerPtrToValuePtr<void>(driver));
            if (rows.Num() < 1 || rows.Num() > 16) return {};
            int matches{};
            for (int index = 0; index < rows.Num(); ++index)
                if (object_value(member, rows.GetRawPtr(index)) == connection) ++matches;
            if (matches != 1 || std::ranges::count(host.pawns, seat->save, &silverfish::session_observation::Pawn::save) != 1) return {};
        }
        if (source == Source::dialogue_turnin)
        {
            auto* actor = placed_actor(world, name, find<U::UClass>(npc_path));
            auto* redemption = find<U::UEnum>(turn_in_enum_path);
            if (!speaking_actor(actor, world) || !redemption || !authority(actor)) return {};
            return Context{world, driver, instance, local.actor, local.save, seat->actor, seat->save,
                Board{actor, actor->GetClassPrivate(), redemption}};
        }
        if (source != Source::board)
        {
            auto* actor = U::Cast<U::AActor>(source == Source::broker_station
                ? broker_input::resident_station(world) : broker_input::resident_offer_speaker(world));
            auto* redemption = find<U::UEnum>(turn_in_enum_path);
            if (!actor || !redemption || !authority(actor) || RC::to_utf8_string(actor->GetFullName()) != name) return {};
            const int turn_in = host.map == "/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01" ? 4 : 1;
            return Context{world, driver, instance, local.actor, local.save, seat->actor, seat->save,
                Board{actor, actor->GetClassPrivate(), redemption, nullptr, nullptr, turn_in}};
        }
        const auto board = resolve(world, name);
        if (!board || !authority(board->actor)) return {};
        return Context{world, driver, instance, local.actor, local.save, seat->actor, seat->save, *board};
    }

    bool unchanged(const Context& before, const Snapshot& host, std::string_view pawn, std::string_view name,
        Source source = Source::board)
    {
        const auto after = context(host, pawn, name, source);
        return after && before.world == after->world && before.driver == after->driver &&
            before.instance == after->instance && before.host == after->host && before.save == after->save &&
            before.participant == after->participant && before.receiving == after->receiving && before.board.actor == after->board.actor;
    }

    bool configure(const Board& board)
    {
        Call call(board.base, STR("Configure_Stock"), 0);
        if (!call.function || call.function->GetParmsSize() != 0) return false;
        call.invoke(board.actor);
        return true;
    }

    struct Map
    {
        U::FProperty *key{}, *value{};
        U::FScriptMap* rows{};
        U::FScriptMapLayout layout{};

        template <class Key, class Value> bool bind(U::UObject* owner, void* data, const U::TCHAR* name, int maximum)
        {
            auto* source = field<U::FMapProperty>(owner, name);
            key = source ? U::CastField<Key>(source->GetKeyProp()) : nullptr;
            value = source ? U::CastField<Value>(source->GetValueProp()) : nullptr;
            if (!key || !value || key->GetOffset_Internal() != 0 || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash) ||
                key->GetArrayDim() != 1 || value->GetArrayDim() != 1) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
            if (value->GetOffset_Internal() != layout.ValueOffset) return false;
            rows = source->ContainerPtrToValuePtr<U::FScriptMap>(data);
            return rows->Num() >= 0 && rows->Num() <= rows->GetMaxIndex() && rows->GetMaxIndex() <= maximum;
        }

        template <class Visitor> bool visit(Visitor&& visit_row) const
        {
            for (int index = 0; index < rows->GetMaxIndex(); ++index)
            {
                if (!rows->IsValidIndex(index)) continue;
                auto* entry = rows->GetData(index, layout);
                if (!entry || !visit_row(entry, value->ContainerPtrToValuePtr<void>(entry))) return false;
            }
            return true;
        }

        auto hash() const { return [this](const void* raw) { return key->GetValueTypeHash(raw); }; }
        auto equality() const { return [this](const void* a, const void* b) { return key->Identical(a, b); }; }

        void* get(const U::FName& name) const { return rows->FindValue(&name, layout, hash(), equality()); }

        bool add(const U::FName& name, const void* row) const
        {
            if (!row || rows->Num() >= max_journal || get(name)) return false;
            auto* added = rows->FindOrAdd(&name, layout, hash(), equality(), [&](void* key_buffer, void* value_buffer) {
                key->InitializeValue(key_buffer);
                key->CopyCompleteValue(key_buffer, &name);
                value->InitializeValue(value_buffer);
                value->CopyCompleteValue(value_buffer, row);
            });
            return added && get(name) == added && value->Identical(added, row);
        }
    };

    bool quest_map(Map& result, U::UObject* owner, const U::TCHAR* name, int maximum, U::UScriptStruct* schema)
    {
        return schema && result.bind<U::FNameProperty, U::FStructProperty>(owner, owner, name, maximum) &&
            result.key->GetSize() == sizeof(U::FName) && static_cast<U::FStructProperty*>(result.value)->GetStruct().Get() == schema;
    }

    U::UDataTable* quest_table(U::UScriptStruct* schema)
    {
        auto* object = find<U::UObject>(table_path);
        if (!exact(object, STR("/Script/Engine.DataTable"))) return nullptr;
        auto* table = static_cast<U::UDataTable*>(object);
        const int entries = table->GetRowMap().Num();
        return table->GetRowStruct().Get() == schema && entries > 0 && entries <= max_journal ? table : nullptr;
    }

    struct QuestFields
    {
        U::UScriptStruct* schema = find<U::UScriptStruct>(quest_path);
        U::FIntProperty* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        U::FIntProperty* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        U::FIntProperty* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
        U::FIntProperty* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
        U::FNameProperty* tracking = field<U::FNameProperty>(schema, STR("TrackFlag_ForStep_111_31112EA54B887C1D869E1291BC819774"));
        U::FByteProperty* redeem = field<U::FByteProperty>(schema, STR("RedeemAt_83_FAE34B6C471D2019508A4898E9A0080F"));
        U::FByteProperty* kind = field<U::FByteProperty>(schema, STR("QuestType_47_1031681D471E9929E30B17985E174BBE"));
        U::FArrayProperty* objectives = field<U::FArrayProperty>(schema, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
        U::FArrayProperty* items = field<U::FArrayProperty>(schema, STR("Reward_Items_32_2B334D5F4DBA7AA760BF33A8E93A4C0A"));
        U::FBoolProperty* consumed = field<U::FBoolProperty>(schema, STR("ObjectiveItemsAreConsumed_61_4669760345DABF3B531CBF8AFABA6333"));
        U::FStrProperty* ping = field<U::FStrProperty>(schema, STR("GlobalPing_OnTurnIn_108_68CA1968452BFC635A107EBB1EE3AA7F"));
        U::FArrayProperty* followups = field<U::FArrayProperty>(schema, STR("Add_Quests_OnComplete_66_06ACA8C44193595C2DFAD8A85B7FC8B9"));
        U::FNameProperty* followup_key = followups ? U::CastField<U::FNameProperty>(followups->GetInner()) : nullptr;

        bool bind(const Board& board) const
        {
            return schema && step && final && cash && xp && tracking && redeem && redeem->GetEnum().Get() == board.redemption_type &&
                kind && objectives && items && consumed && ping && followup_key;
        }

        std::optional<int> start(const void* row) const
        {
            if (!row) return {};
            const auto first = step->GetPropertyValueInContainer(row);
            return first > 0 && first <= final->GetPropertyValueInContainer(row) ? std::optional{first} : std::nullopt;
        }

        int tracked(const Map& flags, const void* row) const
        {
            const auto current = step->GetPropertyValueInContainer(row);
            if (current <= 0) return current;
            const auto key = tracking->GetPropertyValueInContainer(row);
            const auto* value = key.IsNone() ? nullptr : flags.get(key);
            return value ? static_cast<U::FIntProperty*>(flags.value)->GetPropertyValue(value) : current;
        }
    };

    bool accepts(const Board& board, const QuestFields& fields, U::FName key, const void* row)
    {
        U::FScriptArrayHelper list(board.redeemable, board.redeemable->ContainerPtrToValuePtr<void>(board.actor));
        if (list.Num() < 0 || list.Num() > max_menu) return false;
        for (int index = 0; index < list.Num(); ++index)
            if (board.redemption_key->GetPropertyValue(list.GetRawPtr(index)) == key) return true;
        const auto id = fields.redeem->GetPropertyValueInContainer(row);
        return board.here && (id == board.turn_in || (id == 0 && board.global));
    }

    struct Item
    {
        U::UClass* type{};
        std::string path;
        bool stacks{};
    };

    std::optional<std::vector<Item>> item_classes(U::FArrayProperty* items, const void* row, int limit, bool keep_repeats)
    {
        auto* inner = U::CastField<U::FClassProperty>(items->GetInner());
        auto* base = find<U::UClass>(base_item_path);
        if (!inner || !base || inner->GetMetaClass().Get() != base) return {};
        U::FScriptArrayHelper array(items, items->ContainerPtrToValuePtr<void>(row));
        if (array.Num() < 0 || array.Num() > limit) return {};
        std::vector<Item> result;
        result.reserve(array.Num());
        for (int index = 0; index < array.Num(); ++index)
        {
            auto* type = static_cast<U::UClass*>(object_value(inner, array.GetRawPtr(index)));
            if (!live(type) || !type->IsChildOf(base)) return {};
            if (!keep_repeats && std::ranges::find(result, type, &Item::type) != result.end()) continue;
            const auto path = type->GetPathName();
            auto* defaults = type->GetClassDefaultObject().Get();
            if (!silverfish::content_paths::item_class(std::wstring_view{path}) || find<U::UClass>(path.c_str()) != type ||
                !defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(U::RF_ClassDefaultObject)) return {};
            const auto stacks = flag(defaults, STR("Stacks"));
            if (!stacks) return {};
            result.push_back({type, RC::to_string(path), *stacks});
        }
        return result;
    }

    struct Followup
    {
        U::FName key;
        std::optional<int> step;
        bool present{};
        std::string table;
        bool suppress_stock{};
    };

    std::optional<std::vector<Followup>> followups(const QuestFields& fields, const Map& active, U::FName parent, const void* row)
    {
        U::FScriptArrayHelper authored(fields.followups, fields.followups->ContainerPtrToValuePtr<void>(row));
        if (authored.Num() < 0 || authored.Num() > 16) return {};
        std::vector<Followup> result;
        std::vector<journal::QuestTemplate> mounted;
        auto* table = authored.Num() ? quest_table(fields.schema) : nullptr;
        const void* parent_template = table ? table->FindRowUnchecked(parent) : nullptr;
        for (int index = 0; index < authored.Num(); ++index)
        {
            const auto name = fields.followup_key->GetPropertyValue(authored.GetRawPtr(index));
            if (name == parent || !quest_id(std::string_view{quest_text(name)}) ||
                std::ranges::find(result, name, &Followup::key) != result.end()) return {};
            if (const auto* existing = active.get(name))
                result.push_back({name, fields.step->GetPropertyValueInContainer(existing), true, {}});
            else
            {
                mounted.push_back({quest_text(name), nullptr, {}});
                result.push_back({name, {}, false, {}});
            }
        }
        journal::resolve_followup_tables(static_cast<U::FStructProperty*>(active.value), quest_text(parent), row, mounted);
        const auto* authored_values = fields.followups->ContainerPtrToValuePtr<void>(row);
        const bool matches_stock_chain = !mounted.empty() && parent_template && fields.followups->Identical(authored_values,
            fields.followups->ContainerPtrToValuePtr<void>(parent_template));
        auto missing = mounted.begin();
        for (auto& next : result)
        {
            if (next.step) continue;
            if (missing->row)
            {
                next.step = fields.start(missing->row);
                if (!next.step) return {};
                next.table = std::move(missing->source);
                next.suppress_stock = !next.table.empty() && table && table->FindRowUnchecked(next.key);
            }
            else if (!matches_stock_chain) return {};
            ++missing;
        }
        if (std::ranges::count_if(result, [](const auto& next) { return next.step && !next.present; }) >
            max_journal - active.rows->Num()) return {};
        return result;
    }

    struct Recipe
    {
        int final{}, cash{}, xp{}, step{};
        bool consume_objectives{}, empty_consumption{};
        std::vector<Item> objectives, rewards;
        std::vector<Followup> followups;
        std::int64_t debt_reduction{};
    };

    std::optional<Recipe> recipe(const QuestFields& fields, const Map& active, const Map& flags, U::FName key, void* row,
        const broker_input::Quest* broker = nullptr, bool station = false)
    {
        const auto final = fields.final->GetPropertyValueInContainer(row);
        const auto cash = fields.cash->GetPropertyValueInContainer(row);
        const auto xp = fields.xp->GetPropertyValueInContainer(row);
        if ((!broker && fields.kind->GetPropertyValueInContainer(row) != (station ? 1 : 2)) ||
            final < 1 || cash < 0 || xp < 0) return {};
        auto objectives = item_classes(fields.objectives, row, 16, false);
        auto items = item_classes(fields.items, row, 8, true);
        if (!objectives || !items) return {};
        const auto consumed = fields.consumed->GetPropertyValueInContainer(row);
        const auto* signal_value = fields.ping->ContainerPtrToValuePtr<U::FString>(row);
        if (signal_value->Len() < 0 || signal_value->Len() > 96) return {};
        const std::wstring_view signal{**signal_value, static_cast<std::size_t>(signal_value->Len())};
        const bool empty = objectives->empty();
        if (station && empty) return {};
        if (!broker && signal != STR("None") && !signal.empty())
        {
            if ((station ? !signal.starts_with(STR("BrokerQuest_")) : (!empty || !items->empty())) ||
                !std::ranges::all_of(signal, [](wchar_t c) {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
                })) return {};
        }
        if (broker)
        {
            auto* objective = broker->objective ? find<U::UClass>(broker->objective) : nullptr;
            Map prerequisites;
            const bool expected_signal = broker->scientist ? signal.empty() || signal == STR("None") : signal == broker->ping;
            const bool expected_objective = broker->objective
                ? consumed && objective && objectives->size() == 1 && objectives->front().type == objective
                : objectives->empty() && !consumed;
            if (final != 2 || cash != broker->cash || xp != (broker->scientist && broker->objective ? 3 : 1) ||
                !expected_signal || !expected_objective ||
                items->size() != (broker->reward ? 1u : 0u) ||
                !prerequisites.bind<U::FNameProperty, U::FIntProperty>(fields.schema, row,
                    STR("PreReq_Flags_105_3FA9C82A48BE1675F41E15A54570DBAD"), max_journal) ||
                prerequisites.rows->Num() != 0) return {};
            if (broker->reward)
            {
                auto* reward = find<U::UClass>(broker->reward);
                if (!reward || items->front().type != reward ||
                    (!broker->scientist && rewards::stock_debt_voucher_value(reward) != broker->debt)) return {};
            }
            if (broker->scientist && fields.kind->GetPropertyValueInContainer(row) != 1) return {};
        }
        std::int64_t debt_reduction{};
        for (const auto& reward : *items)
        {
            if (std::ranges::find(*objectives, reward.type, &Item::type) != objectives->end()) return {};
            debt_reduction += rewards::stock_debt_voucher_value(reward.type).value_or(0);
        }
        auto chain = followups(fields, active, key, row);
        if (!chain) return {};
        return Recipe{final, cash, xp, fields.tracked(flags, row), !empty && consumed, empty && consumed,
            std::move(*objectives), std::move(*items), std::move(*chain), debt_reduction};
    }

    const broker_input::Quest* scientist_recipe(const Context& room, std::string_view id)
    {
        if (room.board.turn_in != 4 || !room.board.authored_turn_in) return nullptr;
        const auto* quest = broker_input::quest(id);
        return quest && quest->scientist && rewards::scientist_board_qualified(room.world, room.board.actor) ? quest : nullptr;
    }

    struct Owned
    {
        U::UClass* type{};
        Guid guid{};
        int units{};
        bool operator==(const Owned&) const = default;
    };

    struct Inventory
    {
        U::UScriptStruct* schema = find<U::UScriptStruct>(item_path);
        U::FClassProperty* type = field<U::FClassProperty>(schema, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        U::FIntProperty* units = field<U::FIntProperty>(schema, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        U::FStructProperty* guid = field<U::FStructProperty>(schema, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        U::UScriptStruct* guid_type = find<U::UScriptStruct>(guid_path);
        std::array<U::FIntProperty*, 4> guid_words{};
        U::FArrayProperty *backpack{}, *equipment{};

        bool bind(U::UObject* save)
        {
            backpack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
            equipment = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
            if (!schema || !type || !units || !guid || !guid_type || guid->GetSize() != sizeof(Guid) ||
                guid->GetStruct().Get() != guid_type || !backpack || !equipment) return false;
            const std::array words{STR("A"), STR("B"), STR("C"), STR("D")};
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                guid_words[index] = field<U::FIntProperty>(guid_type, words[index]);
                if (!guid_words[index] || guid_words[index]->GetOffset_Internal() != static_cast<int>(index * sizeof(std::uint32_t)))
                    return false;
            }
            for (auto* array : {backpack, equipment})
            {
                auto* row = U::CastField<U::FStructProperty>(array->GetInner());
                if (!row || row->GetArrayDim() != 1 || row->GetStruct().Get() != schema) return false;
            }
            return true;
        }

        std::optional<std::vector<Owned>> objectives(U::UObject* save, const std::vector<Item>& required) const
        {
            std::vector<Owned> result;
            for (auto* array : {backpack, equipment})
            {
                U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(save));
                if (rows.Num() < 0 || rows.Num() > max_inventory) return {};
                for (int index = 0; index < rows.Num(); ++index)
                {
                    const auto* row = rows.GetRawPtr(index);
                    auto* item = static_cast<U::UClass*>(object_value(type, row));
                    const auto match = std::ranges::find(required, item, &Item::type);
                    if (match == required.end()) continue;
                    const int count = units->GetPropertyValueInContainer(row);
                    if (array != backpack || count < (match->stacks ? 1 : -1)) return {};
                    Guid id{};
                    const auto* data = guid->ContainerPtrToValuePtr<void>(row);
                    for (std::size_t word = 0; word < id.size(); ++word)
                        id[word] = static_cast<std::uint32_t>(guid_words[word]->GetPropertyValueInContainer(data));
                    if (id == Guid{} || std::ranges::find(result, id, &Owned::guid) != result.end()) return {};
                    result.push_back({item, id, count});
                }
            }
            return result;
        }

        using Totals = std::unordered_map<U::UClass*, int>;

        std::optional<Totals> totals(U::UObject* save, const std::vector<Item>& awarded) const
        {
            Totals result;
            for (const auto& item : awarded) result.try_emplace(item.type, 0);
            U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() < 0 || rows.Num() > max_inventory) return {};
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* row = rows.GetRawPtr(index);
                const auto item = std::ranges::find(awarded, object_value(type, row), &Item::type);
                if (item == awarded.end()) continue;
                const int count = item->stacks ? units->GetPropertyValueInContainer(row) : 1;
                auto& total = result.at(item->type);
                if (count < 1 || count > std::numeric_limits<int>::max() - total) return {};
                total += count;
            }
            return result;
        }
    };

    struct Deposit
    {
        Owned item;
        int remaining{};
        Guid consumed{};
    };

    std::optional<std::vector<Deposit>> select_deposits(const std::vector<Owned>& owned, const std::vector<Item>& required)
    {
        std::vector<Deposit> result;
        for (const auto& item : required)
        {
            const auto found = std::ranges::find(owned, item.type, &Owned::type);
            if (found == owned.end()) return {};
            result.push_back({*found, item.stacks ? found->units - 1 : 0, {}});
        }
        return result;
    }

    std::optional<int> flag_value(const Map& flags, U::FName key)
    {
        const auto* value = flags.get(key);
        return value ? std::optional{static_cast<U::FIntProperty*>(flags.value)->GetPropertyValue(value)} : std::nullopt;
    }

    U::FName cash_key() { return U::FName{STR("Player_Cash"), U::FNAME_Find}; }
    U::FName xp_key() { return U::FName{STR("Player_Xp"), U::FNAME_Find}; }

    const U::FName& earned_xp_key()
    {
        static const U::FName key{STR("SFCoop_QuestXPEarned"), U::FNAME_Add};
        return key;
    }

    struct QuestXpFlags
    {
        using Values = std::array<std::optional<int>, 2>;
        Map map;
        std::array<U::FName, 2> keys;

        bool bind(U::UObject* save)
        {
            if (!U::IsInGameThreadRaw() || !exact(save, save_path) ||
                !map.bind<U::FNameProperty, U::FIntProperty>(save, save, STR("Flags"), max_journal) ||
                map.key->GetSize() != sizeof(U::FName) || map.value->GetSize() != sizeof(std::int32_t)) return false;
            keys = {xp_key(), earned_xp_key()};
            return !keys[0].IsNone() && !keys[1].IsNone() && keys[0] != keys[1];
        }

        Values read() const { return {flag_value(map, keys[0]), flag_value(map, keys[1])}; }

        bool set(std::size_t index, std::optional<int> target) const
        {
            const auto name = keys[index];
            auto* entry = map.get(name);
            if (entry && target)
                static_cast<U::FIntProperty*>(map.value)->SetPropertyValue(entry, *target);
            else if (target)
                return map.add(name, &*target);
            else if (entry)
            {
                const auto found = map.rows->FindPairIndex(&name, map.layout, map.hash(), map.equality());
                if (found == U::INDEX_NONE) return false;
                map.rows->RemoveAt(found, map.layout);
            }
            return flag_value(map, name) == target;
        }
    };

    board_contract::QuestXpState quest_xp_state(const QuestXpFlags::Values& flags)
    {
        return {flags[0].value_or(0), flags[1].value_or(0)};
    }

    bool valid_quest_xp(const board_contract::QuestXpState& state)
    {
        return state.balance >= 0 && state.earned >= 0;
    }

    std::string_view replace_quest_xp(const QuestXpFlags& flags, const QuestXpFlags::Values& before,
        const board_contract::QuestXpState& next, const auto& same_owner)
    {
        const QuestXpFlags::Values after{next.balance, next.earned};
        const auto missing = static_cast<int>(std::ranges::count_if(before, [](const auto& value) { return !value; }));
        if (!same_owner() || flags.map.rows->Num() > max_journal - missing || flags.read() != before)
            return "guest_quest_xp_flags_unavailable";
        try
        {
            if (flags.set(0, after[0]) && flags.set(1, after[1]) && same_owner() && flags.read() == after)
                return {};
        }
        catch (const std::exception&) {}

        // Restore only the two values this transaction owns, including missing keys.
        try
        {
            if (same_owner())
            {
                const auto observed = flags.read();
                for (std::size_t index = 0; index < before.size(); ++index)
                    if (observed[index] != before[index] && observed[index] == after[index])
                        flags.set(index, before[index]);
                if (same_owner() && flags.read() == before) return "guest_quest_xp_write_rolled_back";
            }
        }
        catch (const std::exception&) {}
        return "mutation_unverified_guest_quest_xp";
    }

    std::optional<int> reputation_instances(const Context& context)
    {
        Call call(context.instance->GetClassPrivate(), STR("FindPassiveEffect"), 4);
        auto* name = call.param<U::FNameProperty>(STR("EffectName"));
        auto* count = call.param<U::FBoolProperty>(STR("CountInstances"));
        auto* active = call.param<U::FBoolProperty>(STR("EffectActive"), true);
        auto* instances = call.param<U::FIntProperty>(STR("Instances"), true);
        if (!name || !count || !active || !instances || call.function->GetReturnProperty() ||
            call.function->GetOuterPrivate() != context.instance->GetClassPrivate()) return {};
        const U::FName trait{STR("IntensePersonality"), U::FNAME_Find};
        if (trait.IsNone()) return {};
        name->SetPropertyValueInContainer(call.data.data(), trait);
        count->SetPropertyValueInContainer(call.data.data(), true);
        call.invoke(context.instance);
        const int amount = instances->GetPropertyValueInContainer(call.data.data());
        return amount >= 0 ? std::optional{amount} : std::nullopt;
    }

    std::optional<U::FName> reputation_flag(const Context& context, U::UEnum* factions, std::uint8_t value)
    {
        auto* library = find<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Characters.Default__FL_Characters_C"));
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject)) return {};
        Call call(library->GetClassPrivate(), STR("Compose_FactionRep_FlagName"), 3);
        auto* faction = call.param<U::FByteProperty>(STR("Faction"));
        auto* world = call.param<U::FObjectProperty>(STR("__WorldContext"));
        auto* result = call.param<U::FNameProperty>(STR("Name"), true);
        if (!faction || !world || !result || !factions || faction->GetEnum().Get() != factions ||
            call.function->GetReturnProperty() || call.function->GetOuterPrivate() != library->GetClassPrivate()) return {};
        faction->SetPropertyValueInContainer(call.data.data(), value);
        world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(call.data.data()), context.host);
        call.invoke(library);
        const auto name = result->GetPropertyValueInContainer(call.data.data());
        return name.ToString().starts_with(STR("Rep_")) ? std::optional{name} : std::nullopt;
    }

    struct Effect { U::FName key; int amount{}; };

    std::optional<int> adjusted_reputation(std::optional<int> previous, int delta, int instances)
    {
        const auto scaled = static_cast<std::int64_t>(delta) * (previous ? static_cast<std::int64_t>(instances) + 1 : 1);
        const auto result = previous.value_or(0) + scaled;
        return std::in_range<int>(scaled) && std::in_range<int>(result) ? std::optional{static_cast<int>(result)} : std::nullopt;
    }

    std::optional<std::vector<Effect>> scientist_offer_effects(const QuestFields& fields, const Map& active,
        const Map& flags, const broker_input::Quest& offer, const void* row)
    {
        const auto objectives = item_classes(fields.objectives, row, 1, true);
        const auto rewards = item_classes(fields.items, row, 1, true);
        if (offer.id == "Reverse_Drill")
        {
            const U::FName prerequisite{offer.predecessor, U::FNAME_Find};
            const U::FName tested{STR("Mosby_DrillTest"), U::FNAME_Find};
            const U::FName topic{STR("Topic_DrillReverseOrder"), U::FNAME_Find};
            const auto* parent = prerequisite.IsNone() ? nullptr : active.get(prerequisite);
            const auto tested_stage = flag_value(flags, tested).value_or(0);
            if (!parent || fields.step->GetPropertyValueInContainer(parent) != complete || tested.IsNone() || topic.IsNone() ||
                tested_stage < 1 || tested_stage > 3 || !objectives || !objectives->empty() || !rewards || !rewards->empty() ||
                fields.kind->GetPropertyValueInContainer(row) != 1 || fields.final->GetPropertyValueInContainer(row) != 2 ||
                fields.cash->GetPropertyValueInContainer(row) != offer.cash || fields.xp->GetPropertyValueInContainer(row) != 1 ||
                fields.consumed->GetPropertyValueInContainer(row)) return {};
            return std::vector<Effect>{{tested, std::max(2, tested_stage)}, {topic, 1}};
        }
        if (fields.final->GetPropertyValueInContainer(row) != 2 || fields.kind->GetPropertyValueInContainer(row) != 1 ||
            fields.cash->GetPropertyValueInContainer(row) != offer.cash || fields.xp->GetPropertyValueInContainer(row) != 3 ||
            !fields.consumed->GetPropertyValueInContainer(row) || !objectives || objectives->size() != 1 ||
            objectives->front().type != find<U::UClass>(offer.objective) || !rewards || rewards->size() != 1 ||
            rewards->front().type != find<U::UClass>(offer.reward)) return {};

        const U::FName readings{STR("Mosby_SM_Readings"), U::FNAME_Find};
        if (readings.IsNone()) return {};
        const int stage = flag_value(flags, readings).value_or(0);
        std::vector<Effect> result;
        const auto retain = [&](U::FName name, int value) {
            if (name.IsNone()) return false;
            result.push_back({name, std::max(value, flag_value(flags, name).value_or(0))});
            return true;
        };
        // A guest already reached the authored offer through the stock choices.
        // Mirror their qualifying topics when the party accepts the quest.
        if (!offer.predecessor)
        {
            if (stage != 0 || !retain(U::FName{STR("Topic_EatherDrill"), U::FNAME_Find}, 1) ||
                !retain(U::FName{STR("Topic_DrillData"), U::FNAME_Find}, 1)) return {};
        }
        else
        {
            const U::FName predecessor{offer.predecessor, U::FNAME_Find};
            const U::FName tested{STR("Mosby_DrillTest"), U::FNAME_Find};
            const auto* parent = predecessor.IsNone() ? nullptr : active.get(predecessor);
            if (!parent || fields.step->GetPropertyValueInContainer(parent) != complete || stage < 1 ||
                tested.IsNone() || flag_value(flags, tested).value_or(0) >= 1 || !retain(readings, 2) ||
                !retain(U::FName{STR("Topic_MicroDrill"), U::FNAME_Find}, 1)) return {};
        }
        return result;
    }

    std::optional<std::vector<Effect>> effects(const Context& context, const QuestFields& fields, const Map& flags, void* row)
    {
        Map set, reputation;
        if (!set.bind<U::FNameProperty, U::FIntProperty>(fields.schema, row, STR("Set_FlagsOnComplete_73_4E24EFBB44C3458694C7DCB8CEF1D03F"), 16) ||
            !reputation.bind<U::FByteProperty, U::FIntProperty>(fields.schema, row, STR("ReputationGain_86_DA02B32344A59A6C236B848B22520EEC"), 16)) return {};
        const auto instances = reputation.rows->Num() ? reputation_instances(context) : std::optional{0};
        if (!instances) return {};
        std::vector<Effect> result;
        const auto add = [&](U::FName key, std::int64_t amount) {
            if (!quest_id(std::wstring_view{key.ToString()}) || key == cash_key() || key == xp_key() || key == earned_xp_key() ||
                std::ranges::find(result, key, &Effect::key) != result.end() || !std::in_range<int>(amount)) return false;
            result.push_back({key, static_cast<int>(amount)});
            return true;
        };
        if (!set.visit([&](const void* key, const void* value) {
                return add(static_cast<U::FNameProperty*>(set.key)->GetPropertyValue(key),
                    static_cast<U::FIntProperty*>(set.value)->GetPropertyValue(value));
            }) || !reputation.visit([&](const void* key, const void* value) {
                auto* faction = static_cast<U::FByteProperty*>(reputation.key);
                const auto name = reputation_flag(context, faction->GetEnum().Get(), faction->GetPropertyValue(key));
                if (!name) return false;
                const auto delta = static_cast<U::FIntProperty*>(reputation.value)->GetPropertyValue(value);
                const auto points = adjusted_reputation(flag_value(flags, *name), delta, *instances);
                return points && add(*name, *points);
            })) return {};
        return result;
    }

    bool apply_start(const Context& context, const QuestFields& fields, const Map& active, U::FName name,
        const void* offer, std::span<const Effect> issue_flags)
    {
        auto* templates = quest_table(fields.schema);
        const auto* stock = templates ? templates->FindRowUnchecked(name) : nullptr;
        // The board can configure a different quest under a name also used by the stock table.
        if (!stock || !active.value->Identical(stock, offer))
            return issue_flags.empty() && active.add(name, offer);
        Call add(context.instance->GetClassPrivate(), STR("AddQuest_ByName"), 1);
        auto* id = add.param<U::FNameProperty>(STR("Quest_ID"));
        if (!id || add.function->GetReturnProperty() || add.function->GetOuterPrivate() != context.instance->GetClassPrivate())
            return false;
        if (!issue_flags.empty())
        {
            // Stock response cards apply authored flags before creating the journal entry.
            Call set(context.instance->GetClassPrivate(), STR("Add_PointTo_SaveFlag"), 4);
            auto* flag = set.param<U::FNameProperty>(STR("KeyID"));
            auto* value = set.param<U::FIntProperty>(STR("Value"));
            auto* overwrite = set.param<U::FBoolProperty>(STR("Overwrite"));
            auto* decrease = set.param<U::FBoolProperty>(STR("Force_Decrease"));
            if (!flag || !value || !overwrite || !decrease || set.function->GetReturnProperty() ||
                set.function->GetOuterPrivate() != context.instance->GetClassPrivate()) return false;
            overwrite->SetPropertyValueInContainer(set.data.data(), true);
            decrease->SetPropertyValueInContainer(set.data.data(), false);
            for (const auto& effect : issue_flags)
            {
                flag->SetPropertyValueInContainer(set.data.data(), effect.key);
                value->SetPropertyValueInContainer(set.data.data(), effect.amount);
                set.invoke(context.instance);
            }
        }
        id->SetPropertyValueInContainer(add.data.data(), name);
        add.invoke(context.instance);
        return true;
    }

    bool stock_turn_in(const Context& context, U::FName name)
    {
        auto* library = find<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C"));
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject)) return false;
        Call call(library->GetClassPrivate(), STR("TurnIn_Quest"), 6);
        auto* quest = call.param<U::FNameProperty>(STR("Quest"), true);
        auto* instance = call.param<U::FObjectProperty>(STR("GameInstance"));
        auto* immediate = call.param<U::FBoolProperty>(STR("NoConfirmation"));
        auto* host = call.param<U::FObjectProperty>(STR("__WorldContext"));
        auto* success = call.param<U::FBoolProperty>(STR("Success"), true);
        auto* popup = call.param<U::FObjectProperty>(STR("ConfirmationPopup"), true);
        if (!quest || !quest->HasAllPropertyFlags(U::CPF_ConstParm | U::CPF_ReferenceParm) || !instance || !immediate ||
            !host || !success || !popup || call.function->GetReturnProperty() ||
            call.function->GetOuterPrivate() != library->GetClassPrivate()) return false;
        quest->SetPropertyValueInContainer(call.data.data(), name);
        immediate->SetPropertyValueInContainer(call.data.data(), true);
        instance->SetObjectPropertyValue(instance->ContainerPtrToValuePtr<void>(call.data.data()), context.instance);
        host->SetObjectPropertyValue(host->ContainerPtrToValuePtr<void>(call.data.data()), context.host);
        call.invoke(library);
        return success->GetPropertyValueInContainer(call.data.data()) && !object_value(popup, call.data.data());
    }

    bool args_text(std::string_view value)
    {
        return !value.empty() && value.size() <= 512 && std::ranges::all_of(value, [](char c) { return c >= ' ' && c <= '~'; });
    }

    std::optional<std::vector<std::string_view>> policy(std::string_view values)
    {
        std::vector<std::string_view> result;
        if (values == "-") return result;
        if (values.size() > 2048) return {};
        for (;;)
        {
            const auto comma = values.find(',');
            const auto value = values.substr(0, comma);
            if (!quest_id(value) || std::ranges::find(result, value) != result.end()) return {};
            result.push_back(value);
            if (comma == values.npos) return result;
            values.remove_prefix(comma + 1);
        }
    }

    std::string csv(const std::vector<std::string>& values)
    {
        std::string result;
        for (const auto& value : values)
        {
            if (!result.empty()) result += ',';
            result += value;
        }
        return result.empty() ? "-" : result;
    }

    std::string guid_text(const Guid& guid)
    {
        return guid == Guid{} ? "-" : std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    std::string number(std::optional<int> value) { return value ? std::to_string(*value) : "-"; }

    struct Outcome
    {
        std::string_view state = "already";
        std::optional<int> before, after, expected;
        int cash_before{}, cash_after{}, xp_before{}, xp_after{}, cash{}, xp{};
        int callback_cash{}, callback_xp{};
        std::vector<Deposit> deposits;
        std::string rewards = "-", followups = "-";
        std::vector<rewards::BoardAward> guest_awards;
        std::vector<silverfish::loot_escrow::StockRow> guest_remainders;
        bool guest_inventory{};

        std::string additional(bool include_consumed) const
        {
            std::vector<std::string> entries;
            for (std::size_t index = 1; index < deposits.size(); ++index)
            {
                const auto& part = deposits[index];
                auto entry = std::format("{}:{}:{}", guid_text(part.item.guid), part.item.units, part.remaining);
                if (include_consumed) entry.append(":").append(guid_text(part.consumed));
                entries.push_back(std::move(entry));
            }
            return csv(entries);
        }

        std::string inspection() const
        {
            auto text = std::format("{}|{}|{}|{}|{}", number(before), number(expected), cash, xp,
                deposits.empty() ? "-" : std::to_string(deposits.front().remaining));
            if (deposits.size() > 1) text.append("|").append(additional(false));
            if (followups != "-") text.append("|followups=").append(followups);
            return text;
        }

        std::string wire(std::string_view map, std::string_view pawn, std::string_view board, std::string_view quest,
            std::string_view verb, std::string_view mode) const
        {
            const Deposit* first = deposits.empty() ? nullptr : &deposits.front();
            auto row = std::format("native-board-contract\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                verb, mode, map, pawn, board, quest, state, number(before), number(after), number(expected), cash_before, cash_after,
                xp_before, xp_after, cash, xp, first ? guid_text(first->item.guid) : "-", first ? number(first->item.units) : "-",
                first ? number(first->remaining) : "-", first ? guid_text(first->consumed) : "-", additional(true), rewards, followups);
            if (callback_cash || callback_xp) row.append(std::format("\t{},{}", callback_cash, callback_xp));
            row.push_back('\n');
            return row;
        }
    };

    board_contract::Result refusal(std::string_view reason)
    {
        return {false, "stock_board_contract_" + std::string(reason), {}};
    }

    board_contract::Result unverified(std::string_view reason = "mutation_unverified_stock_board_contract")
    {
        return {false, std::string(reason), {}};
    }

    std::optional<std::vector<std::string>> station_turnins(const Context& room, const QuestFields& fields,
        const Map& active, const Map& flags)
    {
        Inventory inventory;
        if (!inventory.bind(room.receiving)) return {};
        std::vector<std::string> eligible;
        const bool read = active.visit([&](const void* entry, void* row) {
            if (fields.step->GetPropertyValueInContainer(row) <= 0 ||
                fields.redeem->GetPropertyValueInContainer(row) != room.board.turn_in) return true;
            const auto key = static_cast<U::FNameProperty*>(active.key)->GetPropertyValue(entry);
            auto id = quest_text(key);
            if (!quest_id(std::string_view{id})) return true;
            const auto qualified = recipe(fields, active, flags, key, row, nullptr, true);
            if (!qualified || qualified->step <= 0) return true;
            const auto owned = inventory.objectives(room.receiving, qualified->objectives);
            if (owned && select_deposits(*owned, qualified->objectives) &&
                (qualified->rewards.empty() || inventory.totals(room.receiving, qualified->rewards)) &&
                effects(room, fields, flags, row)) eligible.push_back(std::move(id));
            return true;
        });
        if (!read) return {};
        return eligible;
    }

    std::optional<std::string_view> payout(const Context& context, const QuestFields& fields, const Map& active,
        const Recipe& recipe, U::FName key, Outcome& proof, std::span<const Deposit> presence, bool scientist)
    {
        auto& deposits = proof.deposits;
        const auto required = recipe.consume_objectives ? std::span<const Deposit>{deposits} : presence;
        auto* before = active.get(key);
        if (!before) return "board_objective_active_recipe_required";
        const auto destroy = [&](void* value) { fields.followups->DestroyAndFreeValue(value); };
        std::unique_ptr<void, decltype(destroy)> authored{nullptr, destroy}, staged{nullptr, destroy};
        if (std::ranges::any_of(recipe.followups, &Followup::suppress_stock))
        {
            auto* values = fields.followups->ContainerPtrToValuePtr<void>(before);
            authored.reset(fields.followups->AllocateAndInitializeValue());
            staged.reset(fields.followups->AllocateAndInitializeValue());
            if (!authored || !staged) return "stock_board_followup_preparation_unavailable";
            fields.followups->CopyCompleteValue(authored.get(), values);
            fields.followups->CopyCompleteValue(staged.get(), values);
            U::FScriptArrayHelper names(fields.followups, staged.get());
            for (int index = names.Num() - 1; index >= 0; --index)
            {
                const auto name = fields.followup_key->GetPropertyValue(names.GetRawPtr(index));
                const auto found = std::ranges::find(recipe.followups, name, &Followup::key);
                if (found != recipe.followups.end() && found->suppress_stock) names.RemoveValues(index, 1);
            }
        }
        const U::FWeakObjectPtr save{context.save};
        const auto restore = [&] {
            if (!recipe.empty_consumption && !authored) return true;
            Map current;
            if (save.Get() != context.save || !quest_map(current, context.save, STR("ActiveQuests"), max_journal, fields.schema))
                return false;
            auto* row = current.get(key);
            if (!row) return false;
            if (recipe.empty_consumption) fields.consumed->SetPropertyValueInContainer(row, true);
            if (authored)
            {
                auto* values = fields.followups->ContainerPtrToValuePtr<void>(row);
                fields.followups->CopyCompleteValue(values, authored.get());
                if (!fields.followups->Identical(values, authored.get())) return false;
            }
            return !recipe.empty_consumption || fields.consumed->GetPropertyValueInContainer(row);
        };
        std::optional<std::string_view> error;
        try
        {
            if (staged)
            {
                // Stock turns child names into stock rows during payout. Install a mounted
                // replacement after verifying the payout, before notifying board listeners.
                auto* values = fields.followups->ContainerPtrToValuePtr<void>(before);
                fields.followups->CopyCompleteValue(values, staged.get());
                if (!fields.followups->Identical(values, staged.get()))
                    return restore() ? "stock_board_followup_staging_unavailable" : "mutation_unverified_stock_board_restore";
            }
            if (recipe.empty_consumption) fields.consumed->SetPropertyValueInContainer(before, false);
            if (context.save != context.receiving && (!required.empty() || !recipe.rewards.empty()))
            {
                std::vector<rewards::BoardObjective> requested;
                std::vector<U::UClass*> items;
                for (const auto& part : required) requested.push_back({part.item.type, part.item.guid, part.item.units});
                for (const auto& item : recipe.rewards) items.push_back(item.type);
                const auto name = key.ToString();
                auto result = rewards::redeem_board_objectives({context.world, context.participant, context.receiving,
                    context.save, name, recipe.final, recipe.cash, recipe.xp, requested, items, true, recipe.consume_objectives});
                if (!result.redeemed) error = result.message;
                else if (result.consumed.size() != deposits.size()) error = "mutation_unverified_stock_board_objective_guids";
                else if (scientist && result.awards.size() != 1) error = "mutation_unverified_scientist_stock_award";
                else
                {
                    proof.guest_inventory = true;
                    proof.guest_awards = std::move(result.awards);
                    proof.guest_remainders = std::move(result.remainders);
                    for (std::size_t index = 0; index < deposits.size(); ++index)
                    {
                        auto& part = deposits[index];
                        const auto& spent = result.consumed[index];
                        const auto prior = std::span{result.consumed}.first(index);
                        if (spent == Guid{} || (spent == part.item.guid) != (part.remaining == 0) ||
                            std::ranges::find(prior, spent) != prior.end())
                        {
                            error = "mutation_unverified_stock_board_objective_guid";
                            break;
                        }
                        part.consumed = spent;
                    }
                }
            }
            else if (!stock_turn_in(context, key)) error = "mutation_unverified_stock_board_contract";
            else
            {
                for (auto& part : deposits) if (part.remaining == 0) part.consumed = part.item.guid;
            }
        }
        catch (const std::exception&)
        {
            error = "mutation_unverified_stock_board_contract";
        }
        return restore() ? error : std::optional<std::string_view>{"mutation_unverified_stock_board_restore"};
    }
}

std::string board_contract::dialogue_speaker_name(U::UWorld* world, U::UObject* actor)
{
    auto* speaker = U::Cast<U::AActor>(actor);
    if (!U::IsInGameThreadRaw() || !speaking_actor(speaker, world)) return {};
    auto name = RC::to_utf8_string(speaker->GetFullName());
    if (speaker->GetOuterPrivate() != object(world, STR("PersistentLevel"))) name.insert(0, "stream:");
    return placed_actor(world, name, find<U::UClass>(npc_path)) == speaker ? name : std::string{};
}

std::optional<std::vector<std::string_view>> board_contract::dialogue_turnins(U::UObject* save,
    std::span<const journal::DialogueQuest> quests)
{
    if (quests.empty()) return std::vector<std::string_view>{};
    if (!U::IsInGameThreadRaw() || !exact(save, save_path)) return {};
    QuestFields fields;
    Board board;
    board.redemption_type = find<U::UEnum>(turn_in_enum_path);
    Map active, flags;
    if (!board.redemption_type || !fields.bind(board) ||
        !quest_map(active, save, STR("ActiveQuests"), max_journal, fields.schema) ||
        !flags.bind<U::FNameProperty, U::FIntProperty>(save, save, STR("Flags"), max_journal)) return {};
    std::vector<std::string_view> ready;
    ready.reserve(quests.size());
    for (const auto& quest : quests)
    {
        const auto key = quest_name(quest.id);
        if (!key) return {};
        auto* row = active.get(*key);
        if (!row || fields.step->GetPropertyValueInContainer(row) <= 0) continue;
        const auto qualified = recipe(fields, active, flags, *key, row);
        if (!qualified) return {};
        // Inventory requirements are checked against the acting player's detached inventory during settlement.
        if (qualified->step > 0 && (!qualified->objectives.empty() || qualified->step >= qualified->final))
            ready.emplace_back(quest.id);
    }
    return ready;
}

bool board_contract::apply_dialogue_reputation(U::UWorld* world, U::AActor* pawn, U::UObject* save,
    std::span<const journal::DialogueReputation> effects)
{
    auto* instance = object(world, STR("OwningGameInstance"));
    if (!live(instance) || object(instance, STR("SaveSlot_Ref")) != save || !live(pawn) || pawn->GetWorld() != world ||
        object(pawn, STR("Save")) != save || effects.empty() || effects.size() > journal::dialogue_effect_limit) return false;
    Context context;
    context.world = world;
    context.instance = instance;
    context.host = pawn;
    context.save = save;
    auto* factions = find<U::UEnum>(STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum"));
    Call apply(instance->GetClassPrivate(), STR("AddPlayerRep"), 2);
    auto* faction = apply.param<U::FByteProperty>(STR("Faction"));
    auto* adjustment = apply.param<U::FIntProperty>(STR("RepDifference"));
    Map flags;
    if (!factions || !faction || faction->GetEnum().Get() != factions || !adjustment ||
        apply.function->GetOuterPrivate() != instance->GetClassPrivate() || apply.function->GetReturnProperty() ||
        apply.function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
        !flags.bind<U::FNameProperty, U::FIntProperty>(save, save, STR("Flags"), max_journal)) return false;

    const auto instances = reputation_instances(context);
    if (!instances) return false;
    std::vector<Effect> expected;
    expected.reserve(effects.size());
    for (auto effect : effects)
    {
        if (!std::in_range<std::uint8_t>(effect.faction) || !effect.adjustment) return false;
        const auto index = static_cast<std::uint8_t>(effect.faction);
        const auto enum_name = factions->GetNameByValue(index);
        if (enum_name.IsNone() || enum_name.ToString().ends_with(STR("_MAX"))) return false;
        const auto key = reputation_flag(context, factions, index);
        if (!key || std::ranges::find(expected, *key, &Effect::key) != expected.end()) return false;
        const auto target = adjusted_reputation(flag_value(flags, *key), effect.adjustment, *instances);
        if (!target) return false;
        expected.push_back({*key, *target});
    }

    for (auto effect : effects)
    {
        if (object(instance, STR("SaveSlot_Ref")) != save) return false;
        faction->SetPropertyValueInContainer(apply.data.data(), static_cast<std::uint8_t>(effect.faction));
        adjustment->SetPropertyValueInContainer(apply.data.data(), effect.adjustment);
        apply.invoke(instance);
    }
    return object(instance, STR("SaveSlot_Ref")) == save && std::ranges::all_of(expected, [&](const auto& effect) {
        return flag_value(flags, effect.key) == effect.amount;
    });
}

bool board_contract::stock_turn_in_bindings(U::AActor* board, U::UWorld* world)
{
    return U::IsInGameThreadRaw() && turn_in_callbacks(board, world, false).has_value();
}

U::AActor* board_contract::resolve_board(U::UWorld* world, std::string_view full_name)
{
    const auto board = resolve(world, full_name);
    return board ? board->actor : nullptr;
}

board_contract::Result board_contract::catalog(const Snapshot& host, std::string_view pawn, std::string_view board,
    std::string_view specialized, std::string_view excluded)
{
    const auto special = policy(specialized), excluded_ids = policy(excluded);
    if (!args_text(pawn) || !args_text(board) || !special || !excluded_ids) return refusal("arguments");
    const auto room = context(host, pawn, board);
    if (!room) return refusal("interaction_unqualified");
    if (!configure(room->board)) return refusal("catalog_scope_changed");
    QuestFields fields;
    Map active, offers, flags;
    if (!fields.bind(room->board) || !quest_map(active, room->save, STR("ActiveQuests"), max_journal, fields.schema) ||
        !quest_map(offers, room->board.actor, STR("Contracts"), max_menu, fields.schema) ||
        !flags.bind<U::FNameProperty, U::FIntProperty>(room->save, room->save, STR("Flags"), max_journal)) return refusal("catalog_extent");

    std::vector<journal::QuestTemplate> available;
    std::vector<std::string> ready;
    Inventory inventory;
    const bool inventory_ready = inventory.bind(room->receiving);
    const bool ordinary_turn_in = !room->board.authored_turn_in ||
        turn_in_callbacks(room->board.actor, room->world, true).has_value();
    const auto offers_read = offers.visit([&](const void* entry, void* row) {
        const auto key = static_cast<U::FNameProperty*>(offers.key)->GetPropertyValue(entry);
        auto id = quest_text(key);
        if (quest_id(std::string_view{id}) && !active.get(key) && fields.start(row))
            available.push_back({std::move(id), row, {}});
        return true;
    });
    if (!offers_read) return refusal("catalog_scope_changed");
    journal::describe_offers(static_cast<U::FStructProperty*>(offers.value), available);
    const auto catalogued = active.visit([&](const void* entry, void* row) {
        const auto key = static_cast<U::FNameProperty*>(active.key)->GetPropertyValue(entry);
        auto id = quest_text(key);
        if (!quest_id(std::string_view{id}) || std::ranges::find(*excluded_ids, id) != excluded_ids->end() ||
            fields.step->GetPropertyValueInContainer(row) <= 0 || !accepts(room->board, fields, key, row)) return true;
        if (std::ranges::find(*special, id) != special->end())
        {
            const auto objectives = item_classes(fields.objectives, row, 16, false);
            const auto final = fields.final->GetPropertyValueInContainer(row);
            if (!objectives || final < 1 || fields.tracked(flags, row) <= 0) return true;
            if (objectives->empty() ? fields.tracked(flags, row) >= final :
                inventory_ready && inventory.objectives(room->receiving, *objectives).transform([&](const auto& owned) {
                    return select_deposits(owned, *objectives).has_value();
                }).value_or(false)) ready.push_back(std::move(id));
            return true;
        }
        const auto* scientist = scientist_recipe(*room, id);
        const auto qualified = recipe(fields, active, flags, key, row, scientist);
        if ((!ordinary_turn_in && !scientist) || !qualified || qualified->step <= 0) return true;
        if (!qualified->objectives.empty())
        {
            if (!inventory_ready) return true;
            const auto owned = inventory.objectives(room->receiving, qualified->objectives);
            if (!owned || !select_deposits(*owned, qualified->objectives)) return true;
        }
        else if (qualified->step < qualified->final) return true;
        if (!qualified->rewards.empty() && (!inventory_ready || !inventory.totals(room->receiving, qualified->rewards))) return true;
        if (effects(*room, fields, flags, row)) ready.push_back(std::move(id));
        return true;
    });
    if (!catalogued || !unchanged(*room, host, pawn, board)) return refusal("catalog_scope_changed");
    std::ranges::sort(available, {}, &journal::QuestTemplate::id);
    std::vector<std::string> offered;
    struct OfferFallback { std::size_t index{}, bytes{}; std::string_view display; };
    std::vector<OfferFallback> fallbacks;
    offered.reserve(available.size());
    // Bound the action reply, including JSON quotes, duplicate metadata keys, and the outer receipt.
    constexpr std::size_t action_budget = 32 * 1024;
    std::size_t encoded_size = 2048 + host.map.size() + pawn.size() + board.size();
    for (const auto& item : available) encoded_size += item.id.size() + 3;
    for (const auto& name : ready) encoded_size += name.size() + 3;
    const auto metadata_bytes = [](std::string_view id, std::string_view text) {
        return id.size() + text.size() + 6 +
            std::ranges::count_if(text, [](char c) { return c == '"' || c == '\\'; });
    };
    for (auto& entry : available)
    {
        if (!entry.source.empty())
        {
            const auto [table, display] = journal::split_source(entry.source);
            const auto required = table.empty() ? display : table;
            const auto metadata = metadata_bytes(entry.id, required);
            if (encoded_size + metadata > action_budget) continue;
            encoded_size += metadata;
            if (!table.empty() && !display.empty())
                fallbacks.push_back({offered.size(), metadata_bytes(entry.id, display), display});
            entry.id.append("|").append(required);
        }
        offered.push_back(std::move(entry.id));
    }
    // Optional previews must never displace an offer that fits by reference.
    for (const auto& fallback : fallbacks)
    {
        if (encoded_size + fallback.bytes > action_budget) continue;
        encoded_size += fallback.bytes;
        offered[fallback.index].append(fallback.display);
    }
    std::ranges::sort(ready);
    if (ready.size() > max_menu) ready.resize(max_menu);
    return {true, "Verified the current stock board options",
        std::format("native-board-contract-catalog\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", host.map, pawn, board,
            offered.size(), ready.size(), csv(offered), csv(ready))};
}

board_contract::Result board_contract::action(const Snapshot& host, std::string_view pawn, std::string_view board,
    std::string_view quest, std::string_view verb, std::string_view mode, std::span<const std::string_view> inspected,
    Source source)
{
    const bool start = verb == "start", applying = mode == "apply";
    const bool dialogue = source == Source::dialogue_turnin;
    const bool station = source == Source::broker_station;
    const bool discover = station && mode == "inspect" && quest == "-";
    const auto* broker = source == Source::broker_dialogue ? broker_input::quest(quest) : nullptr;
    if ((!start && verb != "turnin") || (!applying && mode != "inspect") || (!discover && !quest_id(quest)) ||
        ((dialogue || station) && start) || (source == Source::broker_dialogue && (!broker || !start)) ||
        !args_text(pawn) || !args_text(board) || (applying ? inspected.size() < 3 || inspected.size() > 4 : !inspected.empty()))
        return refusal("arguments");
    const auto room = context(host, pawn, board, source);
    if (!room) return refusal("interaction_unqualified");
    QuestFields fields;
    Map active, flags;
    if (!fields.bind(room->board) || !quest_map(active, room->save, STR("ActiveQuests"), max_journal, fields.schema) ||
        !flags.bind<U::FNameProperty, U::FIntProperty>(room->save, room->save, STR("Flags"), max_journal)) return refusal("interaction_unqualified");

    std::string selected;
    if (station)
    {
        const auto eligible = station_turnins(*room, fields, active, flags);
        if (!eligible) return refusal("inventory_unqualified");
        if (eligible->empty()) return refusal("missing_objective");
        if (eligible->size() > 1) return refusal("ambiguous_station_turnin");
        if (!discover && quest != eligible->front()) return refusal("objective_changed");
        selected = eligible->front();
        quest = selected;
    }
    const auto key = quest_name(quest);
    if (!key) return refusal("interaction_unqualified");
    const auto* scientist = source == Source::board && !start ? scientist_recipe(*room, quest) : nullptr;

    const auto result = [&](const Outcome& proof, std::string message) {
        auto rows = proof.wire(host.map, pawn, board, quest, verb, mode);
        if (proof.guest_inventory)
        {
            for (const auto& deposit : proof.deposits)
            {
                const auto guid = guid_text(deposit.item.guid);
                const auto path = RC::to_utf8_string(deposit.item.type->GetPathName());
                if (deposit.remaining == 0)
                    rows.append(std::format("native-board-inventory\tremove\t{}\t{}\t{}\t-\n",
                        guid, path, deposit.item.units));
                else
                {
                    const auto remainder = std::ranges::find(proof.guest_remainders, guid,
                        &silverfish::loot_escrow::StockRow::guid);
                    if (remainder == proof.guest_remainders.end()) return unverified();
                    rows.append(std::format("native-board-inventory\treduce\t{}\t{}\t{}\t{}\n",
                        guid, path, deposit.item.units, remainder->text));
                }
            }
            for (const auto& award : proof.guest_awards)
                rows.append(std::format("native-board-inventory\treceive\t{}\t{}\t{}\t{}\n",
                    award.row.guid, award.row.class_path, award.copies == 1 ? 0 : award.copies, award.row.text));
        }
        return Result{true, std::move(message), std::move(rows)};
    };
    auto* quest_row = active.get(*key);
    Outcome proof;
    proof.before = quest_row ? std::optional{fields.step->GetPropertyValueInContainer(quest_row)} : std::nullopt;
    proof.after = proof.before;
    proof.cash_after = proof.cash_before = flag_value(flags, cash_key()).value_or(0);
    proof.xp_after = proof.xp_before = flag_value(flags, xp_key()).value_or(0);
    if ((start && quest_row) || (!start && proof.before == complete)) return result(proof, "Stock board contract already recorded");

    std::vector<TurnInCallback> callbacks;
    const void* offer{};
    std::optional<Recipe> qualifying;
    std::vector<Owned> owned;
    std::vector<Deposit> presence;
    Inventory::Totals previous_rewards;
    std::vector<Effect> expected_effects;
    Inventory inventory;
    if (start)
    {
        if (broker)
        {
            auto* templates = quest_table(fields.schema);
            auto* stock = templates ? templates->FindRowUnchecked(*key) : nullptr;
            if (!broker_input::authored_offer(room->world, *broker) || !stock ||
                fields.start(stock) != 1 ||
                fields.redeem->GetPropertyValueInContainer(stock) != room->board.turn_in)
                return refusal("dialogue_offer_unqualified");
            if (broker->scientist)
            {
                auto effects = scientist_offer_effects(fields, active, flags, *broker, stock);
                if (!effects) return refusal("dialogue_effect_unqualified");
                expected_effects = std::move(*effects);
            }
            else
            {
                if (!recipe(fields, active, flags, *key, stock, broker)) return refusal("dialogue_offer_unqualified");
                const U::FName predecessor{broker->predecessor, U::FNAME_Find};
                const auto* parent = predecessor.IsNone() ? nullptr : active.get(predecessor);
                if (!parent || fields.step->GetPropertyValueInContainer(parent) != complete)
                    return refusal("dialogue_predecessor_incomplete");
                for (const auto flag : broker->issue_flags)
                {
                    const U::FName name{flag.data(), U::FNAME_Find};
                    if (name.IsNone()) return refusal("dialogue_effect_unqualified");
                    expected_effects.push_back({name, std::max(1, flag_value(flags, name).value_or(0))});
                }
            }
            offer = stock;
        }
        else
        {
            if (!configure(room->board)) return refusal("interaction_unqualified");
            Map offers;
            if (!quest_map(offers, room->board.actor, STR("Contracts"), max_menu, fields.schema)) return refusal("catalog_extent");
            offer = offers.get(*key);
        }
        if (!offer) return refusal("not_offered");
        proof.expected = fields.start(offer);
        if (!proof.expected) return refusal("offer_step_unqualified");
    }
    else
    {
        if (room->board.authored_turn_in && !scientist)
        {
            auto bindings = turn_in_callbacks(room->board.actor, room->world, true);
            if (!bindings) return refusal("turnin_callback_scope_unavailable");
            callbacks = std::move(*bindings);
        }
        if (!quest_row || !proof.before || *proof.before <= 0 ||
            (!dialogue && !station && !accepts(room->board, fields, *key, quest_row)))
            return refusal("wrong_turnin");
        qualifying = recipe(fields, active, flags, *key, quest_row, scientist, station);
        if (!qualifying) return refusal("specialized_recipe");
        if (qualifying->step <= 0) return refusal("objective_not_complete");
        if ((!qualifying->objectives.empty() || !qualifying->rewards.empty()) && !inventory.bind(room->receiving))
            return refusal("inventory_unqualified");
        if (!qualifying->objectives.empty())
        {
            auto inventory_rows = inventory.objectives(room->receiving, qualifying->objectives);
            if (!inventory_rows) return refusal("objective_requires_unambiguous_backpack_stack");
            auto selected = select_deposits(*inventory_rows, qualifying->objectives);
            if (!selected) return refusal("missing_objective");
            owned = std::move(*inventory_rows);
            if (qualifying->consume_objectives) proof.deposits = std::move(*selected);
            else presence = std::move(*selected);
        }
        else if (qualifying->step < qualifying->final) return refusal("objective_not_complete");
        if (!qualifying->rewards.empty())
        {
            auto totals = inventory.totals(room->receiving, qualifying->rewards);
            if (!totals) return refusal("reward_quantity_unqualified");
            previous_rewards = std::move(*totals);
            std::vector<std::string> paths;
            for (const auto& item : qualifying->rewards)
                if (!rewards::stock_debt_voucher_value(item.type)) paths.push_back(item.path);
            proof.rewards = csv(paths);
        }
        auto qualified_effects = effects(*room, fields, flags, quest_row);
        if (!qualified_effects) return refusal("effect_unqualified");
        expected_effects = std::move(*qualified_effects);
        if (qualifying->debt_reduction)
        {
            const U::FName debt_key{STR("Player_Debt"), U::FNAME_Find};
            const auto debt = flag_value(flags, debt_key);
            if (!debt || !std::in_range<int>(static_cast<std::int64_t>(*debt) - qualifying->debt_reduction) ||
                std::ranges::find(expected_effects, debt_key, &Effect::key) != expected_effects.end())
                return refusal("effect_unqualified");
            expected_effects.push_back({debt_key, static_cast<int>(*debt - qualifying->debt_reduction)});
        }
        std::vector<std::string> followups;
        for (const auto& chain : qualifying->followups)
        {
            if (!chain.step) continue;
            auto entry = std::format("{}:{}:{}", quest_text(chain.key), *chain.step, chain.present ? 1 : 0);
            if (!chain.table.empty()) entry.append(":").append(chain.table);
            followups.push_back(std::move(entry));
        }
        proof.followups = csv(followups);
        proof.expected = complete;
        proof.cash = qualifying->cash;
        proof.xp = qualifying->xp;
        if (!std::in_range<int>(static_cast<std::int64_t>(proof.cash_before) + proof.cash) ||
            !std::in_range<int>(static_cast<std::int64_t>(proof.xp_before) + proof.xp)) return refusal("turnin_unqualified");
    }
    proof.state = "qualified";
    if (!applying) return result(proof, "Qualified current stock board contract");
    const auto* first = proof.deposits.empty() ? nullptr : &proof.deposits.front();
    if (inspected[0] != (first ? guid_text(first->item.guid) : "-") ||
        inspected[1] != (first ? number(first->item.units) : "-")) return refusal("objective_changed");
    if (inspected[2] != proof.inspection() || (inspected.size() == 4 ? inspected[3] : "-") != proof.rewards)
        return refusal("inspection_changed");
    if (!unchanged(*room, host, pawn, board, source)) return refusal("interaction_unqualified");

    const U::FWeakObjectPtr world_lease{room->world}, save_lease{room->save}, board_lease{room->board.actor};
    const auto still_bound = [&] {
        return world_lease.Get() == room->world && save_lease.Get() == room->save && board_lease.Get() == room->board.actor &&
            unchanged(*room, host, pawn, board, source);
    };
    const auto read_result = [&] {
        const auto* row = active.get(*key);
        proof.after = row ? std::optional{fields.step->GetPropertyValueInContainer(row)} : std::nullopt;
        proof.cash_after = flag_value(flags, cash_key()).value_or(0);
        proof.xp_after = flag_value(flags, xp_key()).value_or(0);
        return proof.after == proof.expected;
    };
    const auto verify_payout = [&] {
        return read_result() && proof.cash_after == static_cast<std::int64_t>(proof.cash_before) + proof.cash &&
            proof.xp_after == static_cast<std::int64_t>(proof.xp_before) + proof.xp;
    };
    bool callback_flags_tracked = true;
    try
    {
        if (start)
        {
            if (!apply_start(*room, fields, active, *key, offer, expected_effects) ||
                (!broker && !configure(room->board))) return unverified();
        }
        else
        {
            if (const auto error = payout(*room, fields, active, *qualifying, *key, proof, presence,
                scientist && !qualifying->rewards.empty()))
                return error->starts_with("mutation_unverified_") ? unverified(*error) : refusal(*error);
            if (!previous_rewards.empty())
            {
                const auto after = inventory.totals(room->receiving, qualifying->rewards);
                if (!after || after->size() != previous_rewards.size()) return unverified();
                for (const auto& [type, prior] : previous_rewards)
                {
                    const bool voucher = rewards::stock_debt_voucher_value(type).has_value();
                    const auto copies = std::ranges::count(qualifying->rewards, type, &Item::type);
                    const auto added = after->at(type) - prior;
                    if (voucher ? added != 0 : added < copies) return unverified();
                }
            }
            if (!owned.empty())
            {
                for (const auto& deposit : proof.deposits)
                {
                    const auto prior = std::ranges::find(owned, deposit.item.guid, &Owned::guid);
                    if (prior == owned.end()) return unverified();
                    if (deposit.remaining == 0) owned.erase(prior);
                    else prior->units = deposit.remaining;
                }
                const auto actual = inventory.objectives(room->receiving, qualifying->objectives);
                if (!actual || *actual != owned) return unverified();
            }
            if (std::ranges::any_of(qualifying->followups, [](const auto& next) { return !next.table.empty(); }) &&
                (!still_bound() || !verify_payout())) return unverified();
            for (const auto& next : qualifying->followups)
            {
                const auto* row = active.get(next.key);
                if (!next.table.empty())
                {
                    const auto* definition = journal::loaded_template(fields.schema, quest_text(next.key), next.table);
                    if (!definition || fields.start(definition) != next.step) return unverified();
                    if (!row)
                    {
                        if (!active.add(next.key, definition)) return unverified();
                        row = active.get(next.key);
                    }
                    if (!row || !active.value->Identical(row, definition)) return unverified();
                }
                if (next.step ? !row || fields.step->GetPropertyValueInContainer(row) != *next.step : row != nullptr)
                    return unverified();
            }
            if (scientist && (!configure(room->board) ||
                !rewards::scientist_board_turn_in(room->world, room->board.actor, room->save, quest)))
                return unverified("mutation_unverified_scientist_drive_update");
            if (!callbacks.empty())
            {
                if (!still_bound() || !configure(room->board) || !still_bound() || !verify_payout())
                    return unverified("mutation_unverified_board_turnin_callback_scope");
                const auto paid_cash = proof.cash_after, paid_xp = proof.xp_after;
                const auto tracked = journal::track_stock_callback_flags(room->save, [&] {
                    for (const auto& callback : callbacks)
                    {
                        if (!still_bound()) return false;
                        const auto current = turn_in_callbacks(room->board.actor, room->world, true);
                        if (!current || !std::ranges::any_of(*current, [&](const TurnInCallback& binding) {
                                return same_callback(callback, binding);
                            })) return false;
                        auto parameter = *key;
                        callback.receiver.Get()->ProcessEvent(static_cast<U::UFunction*>(callback.function.Get()), &parameter);
                    }
                    if (!still_bound() || !read_result()) return false;
                    // Stock callbacks can also debit the wallet. Settle the actual change with the payout.
                    const auto extra_cash = static_cast<std::int64_t>(proof.cash_after) - paid_cash;
                    const auto extra_xp = static_cast<std::int64_t>(proof.xp_after) - paid_xp;
                    if (proof.cash_before < 0 || proof.cash_after < 0 || !std::in_range<int>(extra_cash) ||
                        extra_xp < 0 || !std::in_range<int>(proof.cash + extra_cash) ||
                        !std::in_range<int>(proof.xp + extra_xp)) return false;
                    proof.callback_cash = static_cast<int>(extra_cash);
                    proof.callback_xp = static_cast<int>(extra_xp);
                    return true;
                });
                if (!tracked) return unverified("mutation_unverified_board_turnin_callback_scope");
                callback_flags_tracked = *tracked;
            }
        }
        if (callbacks.empty() && (!still_bound() || !verify_payout())) return unverified();
        for (const auto& effect : expected_effects)
            if (flag_value(flags, effect.key) != effect.amount) return unverified();
    }
    catch (const std::exception&)
    {
        return unverified();
    }
    proof.state = "applied";
    return result(proof, callback_flags_tracked ? "Verified stock board contract action" :
        "Verified stock board contract action with callback flag tracking unavailable");
}

board_contract::DetachedQuestXpResult board_contract::grant_detached_quest_xp(U::UObject* detached_save,
    U::UObject* canonical_save, int amount)
{
    if (!U::IsInGameThreadRaw() || detached_save == canonical_save || !exact(detached_save, save_path) ||
        !exact(canonical_save, save_path)) return {false, "guest_quest_xp_save_not_detached"};
    if (amount <= 0) return {false, "guest_quest_xp_delta_out_of_range"};

    QuestXpFlags guest, host;
    if (!guest.bind(detached_save) || !host.bind(canonical_save) || guest.map.rows == host.map.rows ||
        guest.map.key != host.map.key || guest.map.value != host.map.value)
        return {false, "guest_quest_xp_flags_unavailable"};
    const auto original = guest.read();
    const auto before = quest_xp_state(original);
    const int limit = std::numeric_limits<int>::max() - amount;
    if (!valid_quest_xp(before) || before.balance > limit || before.earned > limit)
        return {false, "guest_quest_xp_balance_out_of_range"};
    const QuestXpState after{before.balance + amount, before.earned + amount};
    const auto canonical_xp = host.read();
    const auto current = [&] {
        return live(detached_save) && live(canonical_save) && host.read() == canonical_xp;
    };
    const auto error = replace_quest_xp(guest, original, after, current);
    return error.empty() ? DetachedQuestXpResult{true, {}, before.balance, after.balance, before.earned, after.earned}
                         : DetachedQuestXpResult{false, error};
}

std::optional<board_contract::QuestXpState> board_contract::read_quest_xp(U::UObject* save)
{
    QuestXpFlags flags;
    if (!flags.bind(save)) return {};
    const auto state = quest_xp_state(flags.read());
    return valid_quest_xp(state) ? std::optional{state} : std::nullopt;
}

std::string_view board_contract::initialize_guest_quest_xp(U::UObject* private_save, QuestXpState initial)
{
    QuestXpFlags flags;
    if (!flags.bind(private_save)) return "guest_quest_xp_flags_unavailable";
    const auto original = flags.read();
    const auto before = quest_xp_state(original);
    if (!valid_quest_xp(initial) || !valid_quest_xp(before)) return "guest_quest_xp_balance_out_of_range";
    if (original[1]) return before == initial ? "" : "guest_quest_xp_already_initialized";
    if (before.balance != 0 && before.balance != initial.balance) return "guest_quest_xp_bootstrap_balance_changed";
    return replace_quest_xp(flags, original, initial, [&] { return live(private_save); });
}

board_contract::DetachedQuestXpResult board_contract::project_guest_quest_xp(U::UObject* private_save, int host_earned)
{
    QuestXpFlags flags;
    if (!flags.bind(private_save)) return {false, "guest_quest_xp_flags_unavailable"};
    const auto original = flags.read();
    const auto before = quest_xp_state(original);
    if (host_earned < 0 || !valid_quest_xp(before)) return {false, "guest_quest_xp_balance_out_of_range"};
    if (!original[1]) return {false, "guest_quest_xp_bootstrap_required"};
    if (host_earned <= before.earned) return {true, {}, before.balance, before.balance, before.earned, before.earned};
    const int amount = host_earned - before.earned;
    if (before.balance > std::numeric_limits<int>::max() - amount)
        return {false, "guest_quest_xp_balance_out_of_range"};
    const QuestXpState after{before.balance + amount, host_earned};
    const auto error = replace_quest_xp(flags, original, after, [&] { return live(private_save); });
    return error.empty() ? DetachedQuestXpResult{true, {}, before.balance, after.balance, before.earned, after.earned}
                         : DetachedQuestXpResult{false, error};
}
