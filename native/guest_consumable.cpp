#include "guest_consumable.hpp"
#include "content_paths.hpp"
#include "enemy_loot.hpp"
#include "guest_join.hpp"
#include "guest_meal_profiles.hpp"
#include "guest_regen.hpp"
#include "guest_sickness.hpp"
#include "host_resume.hpp"
#include "loot_escrow.hpp"
#include "native_death.hpp"
#include "stock_quest_journal.hpp"
#include "transport_items.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <vector>
#include <string>
#include <string_view>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;
    using Guid = std::array<std::uint32_t, 4>;

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto item_base_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto health_item_path = STR("/Game/Classes/Items/HealthItem_Master_BP.HealthItem_Master_BP_C");
    constexpr auto bandage_path = STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C");
    constexpr auto homebrew_medicine_path = STR("/Game/Classes/Items/Item_HomeBrew_Med.Item_HomeBrew_Med_C");
    constexpr auto blue_mushroom_path = STR("/Game/Classes/Items/Item_BlueMushroom.Item_BlueMushroom_C");
    constexpr auto starter_bag_path = STR("/Game/Classes/Items/Random_GearBag_Starter.Random_GearBag_Starter_C");
    constexpr auto hyper_bag_path = STR("/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C");
    constexpr auto mail_path = STR("/Game/Classes/Items/Package_Mail.Package_Mail_C");
    constexpr auto small_mail_path = STR("/Game/Classes/Items/Package_Mail_Small.Package_Mail_Small_C");
    constexpr auto missing_contact_path = STR("/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C");
    constexpr auto stock_container_path = STR("/Game/Classes/Items/Container_Item_Master.Container_Item_Master_C");
    constexpr auto stock_container_effects =
        STR("/Game/Classes/Items/Container_Item_Master.Container_Item_Master_C:ApplyItemEffects");
    constexpr auto boost_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:GiveRegenBoost");
    constexpr auto intox_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Apply_PlayerIntox");
    constexpr std::array guid_component{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr int max_clients = 4;
    constexpr int max_inventory = 4096;
    constexpr int max_package_rewards = 16;
    using silverfish::native_guest_consumable::Consumable;
    constexpr Consumable bandage{bandage_path, 15, 0.05, 45.0, 0.0};

    bool opt_in(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
               size == value.size() && value[0] == '1';
    }

    bool enabled() { return opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE"); }

    Unreal::FWeakObjectPtr time_dilation_function;
    Unreal::CallbackId time_dilation_hook = Unreal::InvalidCallbackId;

    void install_personal_time_shift()
    {
        namespace reflect = silverfish::weather_reflection;
        if (time_dilation_hook != Unreal::InvalidCallbackId || !opt_in("SILVERFISH_COOP_RESIDENT_TITLE") ||
            !opt_in("SILVERFISH_COOP_NATIVE_ZONE")) return;
        auto* library = reflect::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflect::Call setter{library, STR("/Script/Engine.GameplayStatics:SetGlobalTimeDilation"),
            2, sizeof(void*) + sizeof(float), true};
        auto* context = setter.param<Unreal::FObjectProperty>(STR("WorldContextObject"), 0, sizeof(void*));
        auto* scale = setter.param<Unreal::FFloatProperty>(STR("TimeDilation"), sizeof(void*), sizeof(float));
        if (!context || !scale || setter.target->GetReturnProperty() ||
            context->GetPropertyClass().Get() != reflect::find<Unreal::UClass>(STR("/Script/CoreUObject.Object"))) return;
        auto* method = setter.target;
        time_dilation_hook = method->RegisterPreHook(
            [method, context, scale](Unreal::UnrealScriptFunctionCallableContext& call, void*) {
                if (!Unreal::IsInGameThreadRaw() ||
                    (call.TheStack.Node() != method && call.TheStack.CurrentNativeFunction() != method)) return;
                const bool host = silverfish::native_host_resume::ordinary_active();
                const bool guest = silverfish::native_guest_join::ordinary_active();
                auto* params = call.TheStack.Locals();
                if (host == guest || !params || scale->GetPropertyValueInContainer(params) >= 1.f) return;
                auto* instance = context->GetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(params));
                if (!reflect::exact(instance, instance_path) || reflect::flag(instance, STR("Time Shifted")) != true) return;
                auto* pawn = reflect::object_field(instance, STR("As Player FP"));
                if (!reflect::exact(pawn, pawn_path)) return;
                auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
                if (!reflect::live_actor(pawn, world) || reflect::object_field(world, STR("OwningGameInstance")) != instance)
                    return;
                auto* driver = reflect::object_field(world, STR("NetDriver"));
                const auto* server_property = reflect::member<Unreal::FObjectProperty>(driver, STR("ServerConnection"));
                auto* server = reflect::object_field(driver, STR("ServerConnection"));
                if (!server_property || reflect::object_field(driver, STR("World")) != world ||
                    (guest ? !server || reflect::object_field(server, STR("Driver")) != driver : server != nullptr) ||
                    reflect::read_bool(pawn, STR("/Script/Engine.Pawn:IsLocallyControlled")) != true) return;
                // The stock graph still applies the local movement, acceleration and audio effect.
                scale->SetPropertyValueInContainer(params, 1.f);
            }, nullptr);
        if (time_dilation_hook != Unreal::InvalidCallbackId) time_dilation_function = method;
    }
    bool mre_enabled() { return enabled() && opt_in("SILVERFISH_COOP_NATIVE_GUEST_MRE"); }

    template <typename T>
    T* find(const Unreal::TCHAR* path)
    {
        return Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* property = owner ? Unreal::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    Unreal::UObject* read_object(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool read_bool(Unreal::UObject* owner, const Unreal::TCHAR* name, bool expected)
    {
        auto* property = field<Unreal::FBoolProperty>(owner, name);
        return property && property->GetPropertyValueInContainer(owner) == expected;
    }

    template <typename T>
    bool number_is(Unreal::UObject* owner, const Unreal::TCHAR* name, auto expected)
    {
        auto* property = field<T>(owner, name);
        return property && property->GetPropertyValueInContainer(owner) == expected;
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(Unreal::UObject* object, Unreal::UClass* type)
    {
        return type && live(object) && object->GetClassPrivate() == type;
    }

    Unreal::UObject* class_defaults(Unreal::UClass* type)
    {
        constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        if (!live(type)) return nullptr;
        auto* defaults = type->GetClassDefaultObject().Get();
        if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            defaults->GetClassPrivate() != type || defaults->IsUnreachable() || defaults->HasAnyFlags(destroyed))
            return nullptr;
        return defaults;
    }

    Unreal::UObject* personal_consumable_defaults(Unreal::UClass* type, bool resident = false)
    {
        auto* base = find<Unreal::UClass>(health_item_path);
        if (!live(type) || !base || type == base || !type->IsChildOf(base)) return nullptr;
        const auto path = type->GetPathName();
        if (!resident && (path == bandage_path || std::ranges::any_of(silverfish::native_guest_consumable::consumables,
                [&](const auto& profile) { return profile.path == path; }))) return nullptr;

        // The resident guest runs the stock menu action locally. The host only
        // settles its observed debit and personal deltas, so derived Blueprint
        // effects do not need an item-specific handler there.
        const auto no_args_script = [](Unreal::UFunction* function) {
            return live(function) && function->GetNumParms() == 0 && function->GetParmsSize() == 0 &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net);
        };
        const auto resident_override = [&](Unreal::UFunction* function) {
            auto* owner = no_args_script(function) ?
                Unreal::Cast<Unreal::UClass>(function->GetOuterPrivate()) : nullptr;
            return live(owner) && owner->IsChildOf(base) && type->IsChildOf(owner);
        };

        // The legacy scratch preview runs an item itself. Retain its narrower
        // rules for scripts that were verified to work with the scratch save.
        const bool direct_child = type->GetSuperClass() == base;
        const bool legacy_blue_mushroom = !resident && path == blue_mushroom_path && direct_child;
        const bool legacy_override = legacy_blue_mushroom ||
            (!resident && path == homebrew_medicine_path && direct_child);
        const auto direct_override = [&](Unreal::UFunction* function) {
            return no_args_script(function) && function->GetOuterPrivate() == type;
        };

        constexpr std::array inherited{
            STR("Use_Item_Primary"), STR("ApplyTempEffects"), STR("GetFoodAmmount"),
        };
        for (const auto* name : inherited)
        {
            const Unreal::FName entry{name, Unreal::FNAME_Find};
            auto* stock = base->GetFunctionByNameInChain(entry);
            if (!stock || type->GetFunctionByNameInChain(entry) != stock) return nullptr;
        }

        const Unreal::FName effect_name{STR("ApplyItemEffects"), Unreal::FNAME_Find};
        auto* stock_effect = base->GetFunctionByNameInChain(effect_name);
        auto* effect = type->GetFunctionByNameInChain(effect_name);
        if (!stock_effect) return nullptr;
        if (resident)
        {
            if (!resident_override(effect)) return nullptr;
        }
        else if (legacy_override ? !direct_override(effect) : effect != stock_effect)
            return nullptr;

        const Unreal::FName construction{STR("UserConstructionScript"), Unreal::FNAME_Find};
        if (!construction.IsNone())
        {
            auto* script = type->GetFunctionByNameInChain(construction);
            auto* stock_script = base->GetFunctionByNameInChain(construction);
            if (script != stock_script && !(resident ? resident_override(script) :
                legacy_blue_mushroom && direct_override(script))) return nullptr;
            if (legacy_blue_mushroom && script == stock_script) return nullptr;
        }
        for (const auto* name : {STR("ReceiveTick"), STR("ReceiveEndPlay")})
        {
            const Unreal::FName entry{name, Unreal::FNAME_Find};
            if (!entry.IsNone() && type->GetFunctionByNameInChain(entry) != base->GetFunctionByNameInChain(entry))
                return nullptr;
        }
        const Unreal::FName begin_play{STR("ReceiveBeginPlay"), Unreal::FNAME_Find};
        // The guest preview runs the inherited initializer when a derived
        // consumable overrides BeginPlay. The host never spawns this actor.
        if (!no_args_script(base->GetFunctionByNameInChain(begin_play)) ||
            !no_args_script(type->GetFunctionByNameInChain(begin_play))) return nullptr;

        auto* defaults = class_defaults(type);
        auto* timed = field<Unreal::FMapProperty>(defaults, STR("TempEffects/Hours"));
        auto* infection = field<Unreal::FIntProperty>(defaults, STR("Infection"));
        if (!timed || !infection || (!resident && timed->ContainerPtrToValuePtr<Unreal::FScriptMap>(defaults)->Num() != 0))
            return nullptr;
        const auto dose = infection->GetPropertyValueInContainer(defaults);
        if (dose < -120 || dose > 120) return nullptr;
        return defaults;
    }

    bool authority(Unreal::UObject* actor, Unreal::UWorld* world)
    {
        return live(actor) && number_is<Unreal::FByteProperty>(actor, STR("Role"), 3) &&
               read_bool(actor, STR("bActorIsBeingDestroyed"), false) &&
               static_cast<Unreal::AActor*>(actor)->GetWorld() == world;
    }

    Address address(Unreal::UObject* object) { return reinterpret_cast<Address>(object); }

    bool parse_guid(std::string_view text, Guid& guid)
    {
        if (text.size() != 32 || !std::ranges::all_of(text, [](char word) {
                return (word >= '0' && word <= '9') || (word >= 'A' && word <= 'F');
            })) return false;
        for (std::size_t index = 0; index < guid.size(); ++index)
        {
            const auto* begin = text.data() + index * 8;
            const auto parsed = std::from_chars(begin, begin + 8, guid[index], 16);
            if (parsed.ec != std::errc{} || parsed.ptr != begin + 8) return false;
        }
        return guid != Guid{};
    }

    int result(const Lua& lua, bool ok, std::string_view status)
    {
        lua.set_bool(ok);
        lua.set_string(status);
        return 2;
    }

    struct Scope
    {
        Unreal::UWorld* world{};
        Unreal::UObject* pawn{};
        Unreal::UObject* guest{};
        Unreal::UObject* stock{};
        Unreal::UObject* instance{};
        Unreal::UObject* controller{};
        Unreal::UObject* connection{};
        bool local_host{};

        bool current() const
        {
            if (!live(world) || !authority(pawn, world) || !authority(controller, world) ||
                !live(guest) || !live(stock) || (guest == stock) != local_host || !live(instance) || !live(connection) ||
                read_object(pawn, STR("Save")) != guest || read_object(world, STR("OwningGameInstance")) != instance ||
                read_object(pawn, STR("As Game Instance FP")) != instance ||
                read_object(instance, STR("SaveSlot_Ref")) != stock || read_object(pawn, STR("Controller")) != controller ||
                read_object(controller, STR("Pawn")) != pawn || read_object(controller, STR("Player")) != connection)
                return false;

            auto* driver = read_object(world, STR("NetDriver"));
            auto* clients = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
            auto* client_entry = clients ? Unreal::CastField<Unreal::FObjectProperty>(clients->GetInner()) : nullptr;
            auto* locals = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
            auto* local_entry = locals ? Unreal::CastField<Unreal::FObjectProperty>(locals->GetInner()) : nullptr;
            auto* connection_class = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
            auto* local_class = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
            if (!live(driver) || !field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) ||
                read_object(driver, STR("ServerConnection")) || read_object(driver, STR("World")) != world ||
                !local_entry || !local_class) return false;

            Unreal::FScriptArrayHelper local_players(locals, locals->ContainerPtrToValuePtr<void>(instance));
            if (local_players.Num() != 1) return false;
            auto* local_player = local_entry->GetObjectPropertyValue(local_players.GetRawPtr());
            auto* host_controller = read_object(local_player, STR("PlayerController"));
            auto* host_pawn = read_object(host_controller, STR("Pawn"));
            if (!live(local_player) || !local_player->IsA(local_class) ||
                !exact(host_controller, controller->GetClassPrivate()) || !authority(host_controller, world) ||
                read_object(host_controller, STR("Player")) != local_player ||
                !exact(host_pawn, pawn->GetClassPrivate()) || !authority(host_pawn, world) ||
                read_object(host_pawn, STR("Controller")) != host_controller ||
                read_object(host_pawn, STR("Save")) != stock) return false;

            if (local_host) return local_player == connection && host_pawn == pawn &&
                read_object(instance, STR("As Player FP")) == pawn;
            if (!client_entry || !connection_class || !connection->IsA(connection_class) ||
                read_object(connection, STR("Driver")) != driver || read_object(connection, STR("OwningActor")) != controller ||
                read_object(connection, STR("PlayerController")) != controller) return false;
            Unreal::FScriptArrayHelper remotes(clients, clients->ContainerPtrToValuePtr<void>(driver));
            if (remotes.Num() < 1 || remotes.Num() > max_clients) return false;
            std::array<Unreal::UObject*, max_clients> seen{};
            bool found = false;
            for (int index = 0; index < remotes.Num(); ++index)
            {
                auto* member = client_entry->GetObjectPropertyValue(remotes.GetRawPtr(index));
                if (!live(member) || !member->IsA(connection_class) ||
                    std::ranges::find(seen, member) != seen.end()) return false;
                seen[static_cast<std::size_t>(index)] = member;
                if (member == connection) found = true;
                else if (read_object(read_object(read_object(member, STR("PlayerController")), STR("Pawn")),
                                     STR("Save")) == guest) return false;
            }
            return found;
        }

        bool bind_exact(Unreal::UObject* candidate, Address guest_address, Address stock_address, bool host = false)
        {
            auto* pawn_class = find<Unreal::UClass>(pawn_path);
            auto* save_class = find<Unreal::UClass>(save_path);
            auto* instance_class = find<Unreal::UClass>(instance_path);
            auto* controller_class = find<Unreal::UClass>(controller_path);
            if (!save_class || !instance_class || !controller_class || !exact(candidate, pawn_class)) return false;
            pawn = candidate;
            world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
            guest = read_object(pawn, STR("Save"));
            instance = read_object(world, STR("OwningGameInstance"));
            stock = read_object(instance, STR("SaveSlot_Ref"));
            controller = read_object(pawn, STR("Controller"));
            connection = read_object(controller, STR("Player"));
            local_host = host;
            return exact(guest, save_class) && exact(stock, save_class) && exact(instance, instance_class) &&
                   exact(controller, controller_class) && address(guest) == guest_address &&
                   address(stock) == stock_address && current();
        }

        bool bind(Address pawn_address, Address guest_address, Address stock_address)
        {
            Unreal::UObject* candidate{};
            Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
                if (address(object) != pawn_address) return RC::LoopAction::Continue;
                candidate = object;
                return RC::LoopAction::Break;
            });
            return candidate && bind_exact(candidate, guest_address, stock_address);
        }
    };

    struct RowLayout
    {
        Unreal::UScriptStruct* type = find<Unreal::UScriptStruct>(item_path);
        Unreal::UClass* item_base = find<Unreal::UClass>(item_base_path);
        Unreal::FClassProperty* item_class = field<Unreal::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        Unreal::FIntProperty* quantity = field<Unreal::FIntProperty>(type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        Unreal::FDoubleProperty* weight = field<Unreal::FDoubleProperty>(type, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
        Unreal::FIntProperty* value = field<Unreal::FIntProperty>(type, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
        Unreal::FNameProperty* tag = field<Unreal::FNameProperty>(type, STR("DataTag_22_F7E8E22945F4F943ADE1AE85C4A2B99D"));
        Unreal::FStructProperty* data = field<Unreal::FStructProperty>(type, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        Unreal::FStructProperty* guid = field<Unreal::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        std::array<Unreal::FIntProperty*, 4> words{};

        bool bind()
        {
            auto* guid_type = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            auto* data_type = find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
            if (!type || !item_base || !item_class || item_class->GetMetaClass().Get() != item_base ||
                !quantity || !weight || !value || !tag || !data_type || !data || data->GetStruct().Get() != data_type ||
                !guid_type || !guid || guid->GetStruct().Get() != guid_type || guid->GetSize() != sizeof(Guid)) return false;
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                words[index] = field<Unreal::FIntProperty>(guid_type, guid_component[index]);
                if (!words[index] || words[index]->GetOffset_Internal() != static_cast<int>(index * sizeof(std::uint32_t)))
                    return false;
            }
            return true;
        }

        bool matches_type(Unreal::FStructProperty* property) const
        {
            return property && property->GetStruct().Get() == type;
        }

        bool matches_array(Unreal::FArrayProperty* property) const
        {
            return property && matches_type(Unreal::CastField<Unreal::FStructProperty>(property->GetInner()));
        }

        Unreal::UObject* read_class(const void* row) const
        {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(row));
        }

        Guid identity(const void* row) const
        {
            const auto* source = guid->ContainerPtrToValuePtr<void>(row);
            Guid result{};
            for (std::size_t index = 0; index < words.size(); ++index)
                result[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(source));
            return result;
        }

        bool stock_consumable(const void* row, int units, const Consumable& profile) const
        {
            auto* type = find<Unreal::UClass>(profile.path);
            auto* health_item = find<Unreal::UClass>(health_item_path);
            if (!type || !health_item || !type->IsChildOf(health_item) || read_class(row) != type) return false;
            auto* defaults = type->GetClassDefaultObject().Get();
            auto* effect_map = field<Unreal::FMapProperty>(defaults, STR("TempEffects/Hours"));
            auto* default_tag = field<Unreal::FNameProperty>(defaults, STR("DataTag"));
            auto* default_payload = field<Unreal::FStructProperty>(defaults, STR("DataStruct"));
            if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
                defaults->GetClassPrivate() != type || !read_bool(defaults, STR("Stacks"), true) ||
                !number_is<Unreal::FIntProperty>(defaults, STR("Value"), profile.value) ||
                !number_is<Unreal::FDoubleProperty>(defaults, STR("Weight"), profile.weight) ||
                !number_is<Unreal::FDoubleProperty>(defaults, STR("Regen_Health"), profile.regen_gain) ||
                !number_is<Unreal::FDoubleProperty>(defaults, STR("Instant_Health"), profile.instant) ||
                !number_is<Unreal::FDoubleProperty>(defaults, STR("Regen_Boost"), profile.food) ||
                !number_is<Unreal::FDoubleProperty>(defaults, STR("Regen_SpeedStim"), profile.stim) ||
                !number_is<Unreal::FIntProperty>(defaults, STR("Infection"), profile.infection) ||
                !effect_map || effect_map->ContainerPtrToValuePtr<Unreal::FScriptMap>(defaults)->Num() != 0 ||
                !default_tag || !matches_payload(default_payload)) return false;
            if (profile.food > 0.0 && !read_bool(defaults, STR("CanCook"), profile.can_cook)) return false;
            if (profile.fatigue && !number_is<Unreal::FIntProperty>(defaults, STR("Ammount_Fatigue"), profile.fatigue)) return false;
            return units > 0 && units <= INT32_MAX / profile.value &&
                   weight->GetPropertyValueInContainer(row) == units * profile.weight &&
                   value->GetPropertyValueInContainer(row) == units * profile.value &&
                   tag->Identical(tag->ContainerPtrToValuePtr<void>(row), default_tag->ContainerPtrToValuePtr<void>(defaults)) &&
                   data->Identical(data->ContainerPtrToValuePtr<void>(row), default_payload->ContainerPtrToValuePtr<void>(defaults));
        }

        bool matches_payload(Unreal::FStructProperty* property) const
        {
            return property && property->GetStruct().Get() == data->GetStruct().Get();
        }

        void set_remaining(void* row, int remaining, double unit_weight, int unit_value) const
        {
            // Stock FL_Items.StackItem_Stats applies the quantity difference and recomputes both totals.
            quantity->SetPropertyValueInContainer(row, remaining);
            weight->SetPropertyValueInContainer(row, remaining * unit_weight);
            value->SetPropertyValueInContainer(row, remaining * unit_value);
        }

        void set_remaining(void* row, int remaining, const Consumable& profile) const
        {
            set_remaining(row, remaining, profile.weight, profile.value);
        }
    };

    struct Inventory
    {
        RowLayout row;
        Unreal::FArrayProperty* backpack{};
        int selected{-1};
        int units{};

        template <typename Qualify>
        std::string_view locate_row(const Scope& scope, const Guid& requested, Qualify qualify)
        {
            backpack = field<Unreal::FArrayProperty>(scope.guest, STR("PlayerBackpack"));
            auto* equipment = field<Unreal::FArrayProperty>(scope.guest, STR("PlayerEquipment"));
            auto* armor = field<Unreal::FStructProperty>(scope.guest, STR("PlayerArmor"));
            auto* helmet = field<Unreal::FStructProperty>(scope.guest, STR("PlayerHelmet"));
            if (!row.bind() || !row.matches_array(backpack) || !row.matches_array(equipment) ||
                !row.matches_type(armor) || !row.matches_type(helmet)) return "guest_bandage_refused_inventory_schema";
            for (auto* worn : {armor, helmet})
            {
                const auto* item = worn->ContainerPtrToValuePtr<void>(scope.guest);
                if (row.identity(item) == requested) return "guest_bandage_refused_guid_conflict";
            }

            Unreal::FScriptArrayHelper bag(backpack, bag_data(scope.guest));
            Unreal::FScriptArrayHelper host(backpack, bag_data(scope.stock));
            Unreal::FScriptArrayHelper equipped(equipment, equipment->ContainerPtrToValuePtr<void>(scope.guest));
            if (bag.Num() < 0 || bag.Num() > max_inventory || equipped.Num() < 0 || equipped.Num() > max_inventory ||
                host.Num() < 0 || host.Num() > max_inventory ||
                (host.Num() && bag.Num() && host.GetRawPtr() == bag.GetRawPtr()))
                return "guest_bandage_refused_inventory_extent";
            for (int index = 0; index < equipped.Num(); ++index)
            {
                const auto* item = equipped.GetRawPtr(index);
                if (row.identity(item) == requested) return "guest_bandage_refused_guid_conflict";
            }
            for (int index = 0; index < bag.Num(); ++index)
            {
                const auto* item = bag.GetRawPtr(index);
                if (row.identity(item) != requested) continue;
                if (selected != -1) return "guest_bandage_refused_guid_conflict";
                selected = index;
                units = row.quantity->GetPropertyValueInContainer(item);
                if (!qualify(item, units)) return "guest_bandage_refused_stock_stack";
            }
            return selected >= 0 ? "" : "guest_bandage_refused_owned_guid";
        }

        std::string_view locate(const Scope& scope, const Guid& requested, const Consumable& profile)
        {
            return locate_row(scope, requested, [&](const void* item, int& count) {
                if (&profile != &bandage && count == 0) count = 1;
                return row.stock_consumable(item, count, profile);
            });
        }

        void* bag_data(Unreal::UObject* save) const { return backpack->ContainerPtrToValuePtr<void>(save); }
    };

    struct Vitals
    {
        double health{};
        double regen{};
        double food{};
        double stim{};

        bool finite() const
        {
            return std::isfinite(health) && std::isfinite(regen) && std::isfinite(food) && std::isfinite(stim);
        }

        bool operator==(const Vitals&) const = default;
    };

    struct Health
    {
        Unreal::FDoubleProperty* health{};
        Unreal::FDoubleProperty* regen{};
        Unreal::FDoubleProperty* food{};
        Unreal::FDoubleProperty* stim{};
        Unreal::FDoubleProperty* maximum{};
        Unreal::FArrayProperty* cache{};
        Vitals before{};
        double max_health{};
        bool hemophilia{};

        Vitals read(Unreal::UObject* save) const
        {
            return {
                health->GetPropertyValueInContainer(save), regen->GetPropertyValueInContainer(save),
                food->GetPropertyValueInContainer(save), stim->GetPropertyValueInContainer(save),
            };
        }

        std::string_view bind(const Scope& scope, bool stock_effects = true)
        {
            health = field<Unreal::FDoubleProperty>(scope.guest, STR("PlayerHealth"));
            regen = field<Unreal::FDoubleProperty>(scope.guest, STR("PlayerRegen"));
            food = field<Unreal::FDoubleProperty>(scope.guest, STR("PlayerFood"));
            stim = field<Unreal::FDoubleProperty>(scope.guest, STR("PlayerStim"));
            maximum = field<Unreal::FDoubleProperty>(scope.pawn, STR("MaxHealth"));
            cache = field<Unreal::FArrayProperty>(scope.instance, STR("PassiveEffects"));
            auto* names = cache ? Unreal::CastField<Unreal::FNameProperty>(cache->GetInner()) : nullptr;
            if (!health || !regen || !food || !stim || !maximum ||
                (stock_effects && (!names || names->GetArrayDim() != 1 || names->GetOffset_Internal() != 0)))
                return "guest_bandage_refused_health_schema";

            before = read(scope.guest);
            max_health = maximum->GetPropertyValueInContainer(scope.pawn);
            if (!before.finite() || !std::isfinite(max_health) || max_health < (stock_effects ? 25.0 : 1.0) ||
                before.health <= 0.0 || before.health > max_health || before.regen < 0.0 || before.regen > max_health ||
                before.food < 0.0 || before.food > 200.0 || before.stim < 0.0 ||
                !read_bool(scope.pawn, STR("Dead"), false) ||
                (stock_effects && (!read_bool(scope.pawn, STR("UsingItem"), false) ||
                    !read_bool(scope.pawn, STR("IsWeaponBlocked"), false) ||
                    !read_bool(scope.pawn, STR("HeadUnderWater"), false))))
                return "guest_bandage_refused_guest_vitals";
            if (!stock_effects) return {};

            std::int32_t count{};
            if (!silverfish::native_enemy_loot::count_save_passive(
                    scope.guest, Unreal::FName{STR("Hemophilia"), Unreal::FNAME_Find}, count))
                return "guest_bandage_refused_trait_schema";
            hemophilia = count > 0;
            return {};
        }

        Vitals expected(double regen_gain, double instant = 0.0, double over_stim = 0.0) const
        {
            auto result = before;
            const double amount = hemophilia && regen_gain > 0.0 ? regen_gain * 0.6 : regen_gain;
            const double instant_gain = hemophilia ? instant * 0.6 : instant;
            result.health = std::clamp(before.health + instant_gain, 0.0, max_health);
            result.regen = std::clamp(std::min(before.regen + instant_gain, max_health) + amount, 25.0, max_health);
            result.stim = std::max(before.stim, over_stim);
            return result;
        }

        void write_healing(Unreal::UObject* save, const Vitals& vitals) const
        {
            health->SetPropertyValueInContainer(save, vitals.health);
            regen->SetPropertyValueInContainer(save, vitals.regen);
            stim->SetPropertyValueInContainer(save, vitals.stim);
        }

        void write(Unreal::UObject* save, const Vitals& vitals) const
        {
            food->SetPropertyValueInContainer(save, vitals.food);
            write_healing(save, vitals);
        }

        bool unchanged_except_regen(Unreal::UObject* save) const
        {
            auto current = read(save);
            current.regen = before.regen;
            return current == before;
        }

    };

    struct ValueDelete
    {
        Unreal::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, ValueDelete>;

    Value copy_value(Unreal::FProperty* property, const void* current)
    {
        Value value(property->AllocateAndInitializeValue(), {property});
        if (value) property->CopyCompleteValue(value.get(), current);
        return value;
    }

    struct Intoxication
    {
        Unreal::FMapProperty* map{};
        Unreal::FNameProperty* key{};
        Unreal::FIntProperty* number{};
        Unreal::FScriptMapLayout layout{};
        Unreal::FName flag{STR("Player_Intox"), Unreal::FNAME_Find};

        bool bind(Unreal::UObject* save)
        {
            map = field<Unreal::FMapProperty>(save, STR("Flags"));
            key = map ? Unreal::CastField<Unreal::FNameProperty>(map->GetKeyProp()) : nullptr;
            number = map ? Unreal::CastField<Unreal::FIntProperty>(map->GetValueProp()) : nullptr;
            if (!key || !number || key->GetArrayDim() != 1 || number->GetArrayDim() != 1 ||
                key->GetSize() != sizeof(Unreal::FName) || key->GetOffset_Internal() != 0 ||
                number->GetSize() != sizeof(int) || flag.IsNone() || flag.ToString() != STR("Player_Intox") ||
                !key->HasAnyPropertyFlags(Unreal::CPF_HasGetValueTypeHash)) return false;
            layout = Unreal::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                number->GetSize(), number->GetMinAlignment());
            return number->GetOffset_Internal() == layout.ValueOffset && usable(data(save));
        }

        Unreal::FScriptMap* data(Unreal::UObject* save) const
        {
            return map->ContainerPtrToValuePtr<Unreal::FScriptMap>(save);
        }

        bool usable(const Unreal::FScriptMap* entries) const
        {
            return entries && entries->Num() >= 0 && entries->Num() <= entries->GetMaxIndex() && entries->GetMaxIndex() < 16384;
        }

        auto hash() const { return [this](const void* raw) { return key->GetValueTypeHash(raw); }; }
        auto identical_key() const { return [this](const void* a, const void* b) { return key->Identical(a, b); }; }

        void* find_value(Unreal::FScriptMap* entries, const Unreal::FName& name) const
        {
            return entries->FindValue(&name, layout, hash(), identical_key());
        }

        int read(Unreal::FScriptMap* entries, const Unreal::FName& name) const
        {
            const auto* value = find_value(entries, name);
            return value ? number->GetPropertyValue(value) : 0;
        }

        int read(Unreal::FScriptMap* entries) const { return read(entries, flag); }

        bool write(Unreal::FScriptMap* entries, const Unreal::FName& name, int expected) const
        {
            if (!usable(entries) || name.IsNone()) return false;
            const int count = entries->Num();
            const bool existed = find_value(entries, name) != nullptr;
            auto* value = entries->FindOrAdd(&name, layout, hash(), identical_key(), [&](void* destination, void* data) {
                key->InitializeValue(destination);
                key->SetPropertyValue(destination, name);
                number->InitializeValue(data);
            });
            if (!value) return false;
            number->SetPropertyValue(value, expected);
            return entries->Num() == count + !existed && read(entries, name) == expected;
        }

        bool write(Unreal::FScriptMap* entries, int expected) const
        {
            return expected >= 0 && expected <= 100 && write(entries, flag, expected);
        }
    };

    const Unreal::FName& fatigue_flag()
    {
        static const Unreal::FName name{STR("Player_Fatigue")};
        return name;
    }

    constexpr auto timed_effects_field = STR("PlayerTempEffects");
    constexpr auto timespan_path = STR("/Script/CoreUObject.Timespan");
    using silverfish::native_guest_consumable::max_timed_effect_changes;
    constexpr std::size_t max_timed_effect_name = 256;
    bool valid_effect_name(std::string_view name)
    {
        return !name.empty() && name.size() <= max_timed_effect_name &&
            std::ranges::all_of(name, [](unsigned char byte) { return byte >= 32 && byte != 127; });
    }
    constexpr std::int64_t remove_timed_effect = -1;

    struct TimedEffect
    {
        Unreal::FName name;
        std::int64_t expires;
    };

    struct GuestTimedEffectClock
    {
        Unreal::FWeakObjectPtr save;
        std::string visit;
        std::int64_t host_ticks{}, local_ticks{}, unmatched_local{};

        bool current(Unreal::UObject* expected, std::string_view epoch) const
        {
            return expected && save.Get() == expected && !visit.empty() && visit == epoch;
        }
    } guest_timed_clock;

    std::optional<std::int64_t> stock_time(Unreal::UObject* save)
    {
        auto* time = field<Unreal::FStructProperty>(save, STR("GameTime"));
        auto* timespan = find<Unreal::UScriptStruct>(timespan_path);
        if (!time || !timespan || time->GetStruct().Get() != timespan ||
            time->GetSize() != sizeof(std::int64_t)) return {};
        std::int64_t ticks{};
        std::memcpy(&ticks, time->ContainerPtrToValuePtr<void>(save), sizeof(ticks));
        return ticks >= 0 ? std::optional{ticks} : std::nullopt;
    }

    std::optional<TimedEffect> rebase_timed_effect(TimedEffect effect, std::int64_t now)
    {
        if (effect.expires == remove_timed_effect) return effect;
        if (effect.expires > std::numeric_limits<std::int64_t>::max() - now) return {};
        effect.expires += now;
        return effect;
    }

    struct TimedEffects
    {
        Unreal::FMapProperty* map{};
        Unreal::FNameProperty* key{};
        Unreal::FStructProperty* expiry{};
        Unreal::FScriptMapLayout layout{};

        bool bind(Unreal::UObject* save)
        {
            map = field<Unreal::FMapProperty>(save, timed_effects_field);
            key = map ? Unreal::CastField<Unreal::FNameProperty>(map->GetKeyProp()) : nullptr;
            expiry = map ? Unreal::CastField<Unreal::FStructProperty>(map->GetValueProp()) : nullptr;
            auto* span = find<Unreal::UScriptStruct>(timespan_path);
            if (!key || !expiry || !span || expiry->GetStruct().Get() != span ||
                key->GetArrayDim() != 1 || expiry->GetArrayDim() != 1 || key->GetOffset_Internal() ||
                key->GetSize() != sizeof(Unreal::FName) || expiry->GetSize() != sizeof(std::int64_t) ||
                !key->HasAnyPropertyFlags(Unreal::CPF_HasGetValueTypeHash)) return false;
            layout = Unreal::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                expiry->GetSize(), expiry->GetMinAlignment());
            return expiry->GetOffset_Internal() == layout.ValueOffset;
        }

        Unreal::FScriptMap* data(Unreal::UObject* save) const
        {
            return map->ContainerPtrToValuePtr<Unreal::FScriptMap>(save);
        }

        auto hash() const { return [this](const void* value) { return key->GetValueTypeHash(value); }; }
        auto same_key() const { return [this](const void* a, const void* b) { return key->Identical(a, b); }; }

        std::optional<std::vector<TimedEffect>> read(const Unreal::FScriptMap* entries) const
        {
            const int count = entries->Num(), extent = entries->GetMaxIndex();
            if (count < 0 || count > extent || extent > max_inventory) return {};
            std::vector<TimedEffect> result;
            result.reserve(count);
            for (int index = 0; index < extent; ++index)
            {
                if (!entries->IsValidIndex(index)) continue;
                const auto* row = entries->GetData(index, layout);
                if (!row) return {};
                std::int64_t ticks{};
                std::memcpy(&ticks, expiry->ContainerPtrToValuePtr<void>(row), sizeof(ticks));
                const auto name = key->GetPropertyValue(row);
                if (name.IsNone() || std::ranges::find(result, name, &TimedEffect::name) != result.end()) return {};
                result.push_back({name, ticks});
            }
            return std::ssize(result) == count ? std::optional{std::move(result)} : std::nullopt;
        }

        bool write(Unreal::FScriptMap* rows, TimedEffect change, std::int64_t now) const
        {
            if (change.expires < now)
            {
                const auto index = rows->FindPairIndex(&change.name, layout, hash(), same_key());
                if (index != Unreal::INDEX_NONE) rows->RemoveAt(index, layout);
                return !rows->FindValue(&change.name, layout, hash(), same_key());
            }
            auto* target = rows->FindOrAdd(&change.name, layout, hash(), same_key(), [&](void* new_key, void* new_value) {
                key->InitializeValue(new_key);
                key->SetPropertyValue(new_key, change.name);
                expiry->InitializeValue(new_value);
            });
            if (!target) return false;
            std::memcpy(target, &change.expires, sizeof(change.expires));
            auto* value = rows->FindValue(&change.name, layout, hash(), same_key());
            return value && std::memcmp(value, &change.expires, sizeof(change.expires)) == 0;
        }
    };

    std::string encoded_effect_name(Unreal::FName name)
    {
        const auto text = RC::to_utf8_string(name.ToString());
        if (!valid_effect_name(text)) return {};
        constexpr std::string_view hex = "0123456789ABCDEF";
        std::string result;
        result.reserve(text.size() * 2);
        for (const unsigned char byte : text)
        {
            result.push_back(hex[byte >> 4]);
            result.push_back(hex[byte & 15u]);
        }
        return result;
    }

    std::optional<std::string> encode_timed_effects(std::span<const TimedEffect> changes)
    {
        std::vector<std::string> rows;
        rows.reserve(changes.size());
        for (const auto& effect : changes)
        {
            const auto name = encoded_effect_name(effect.name);
            if (name.empty() || effect.expires < remove_timed_effect) return {};
            rows.push_back(std::format("{}:{}", name, effect.expires));
        }
        std::ranges::sort(rows);
        std::string result;
        for (const auto& row : rows)
        {
            if (!result.empty()) result.push_back(';');
            result += row;
        }
        return result;
    }

    std::optional<std::string> timed_effect_changes(Unreal::UObject* save, const void* before)
    {
        TimedEffects effects;
        if (!before || !live(save) || !effects.bind(save)) return {};
        const auto* current = effects.data(save);
        if (effects.map->Identical(before, current)) return std::string{};
        const auto original = effects.read(static_cast<const Unreal::FScriptMap*>(before));
        const auto latest = effects.read(current);
        if (!original || !latest) return {};
        std::vector<TimedEffect> changed;
        for (const auto& effect : *latest)
        {
            const auto row = std::ranges::find(*original, effect.name, &TimedEffect::name);
            if (row == original->end() || row->expires != effect.expires) changed.push_back(effect);
        }
        for (const auto& effect : *original)
            if (std::ranges::find(*latest, effect.name, &TimedEffect::name) == latest->end())
                changed.push_back({effect.name, remove_timed_effect});
        if (changed.size() > max_timed_effect_changes) return {};
        return encode_timed_effects(changed);
    }

    struct PersonalOutcome
    {
        std::string_view status;
        int before{}, remaining{};
        Vitals after;
        int fatigue{}, intox{}, sickness{};
    };

    struct PersonalUse
    {
        std::string_view path;
        std::int64_t count{};
        Vitals delta;
        std::int64_t fatigue{}, intox{}, sickness{};
        std::vector<TimedEffect> timed;
        std::optional<std::int64_t> timed_at;
    };

    PersonalOutcome apply_personal_use(const Scope& scope, const Guid& guid, const PersonalUse& use, bool resident)
    {
        const auto refuse = [](std::string_view reason) { return PersonalOutcome{reason}; };
        const auto& [path, observed_count, delta, fatigue_change, intox_change, sickness_change, timed_changes, timed_at] = use;
        if (!path.starts_with('/') || !path.ends_with("_C") || path.size() > 512 ||
            observed_count < 1 || observed_count > INT32_MAX || !delta.finite() ||
            fatigue_change < -100 || fatigue_change > 100 || intox_change < -100 || intox_change > 100)
            return refuse("observation");

        Inventory inventory;
        Unreal::UObject* defaults{};
        const std::wstring requested_class(path.begin(), path.end());
        const auto locate = inventory.locate_row(scope, guid, [&](const void* item, int& count) {
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.row.read_class(item));
            if (!live(type) || type->GetPathName() != requested_class) return false;
            defaults = personal_consumable_defaults(type, resident);
            auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
            if (!stacks) return false;
            const bool stackable = stacks->GetPropertyValueInContainer(defaults);
            if (count == 0 || (count == -1 && !stackable)) count = 1;
            return count == observed_count && (stackable || count == 1);
        });
        if (!locate.empty()) return refuse("owned_consumable_stack");
        const auto dose = field<Unreal::FIntProperty>(defaults, STR("Infection"))->GetPropertyValueInContainer(defaults);
        if (sickness_change < std::min(dose, 0) || sickness_change > std::max(dose, 0)) return refuse("infection_delta");

        Health health;
        constexpr double max_resource = 1'000'000.0;
        if (!health.bind(scope, false).empty() || health.max_health > max_resource ||
            health.before.stim > max_resource || std::abs(delta.food) > 200.0 ||
            std::abs(delta.health) > health.max_health || std::abs(delta.regen) > health.max_health ||
            std::abs(delta.stim) > max_resource || (!resident && health.before.health + delta.health <= 0.0))
            return refuse("vitals");

        // The host may advance its own simulation before the receipt arrives.
        // Apply the observed personal change to the host's live guest values.
        const Vitals after{
            std::min(health.before.health + delta.health, health.max_health),
            std::clamp(health.before.regen + delta.regen, 0.0, health.max_health),
            std::clamp(health.before.food + delta.food, 0.0, 200.0),
            std::clamp(health.before.stim + delta.stim, 0.0, max_resource),
        };
        const bool harmful = resident && delta.health < 0.;
        const bool fatal = harmful && after.health <= 0.;
        auto* delay = harmful && !fatal ? field<Unreal::FDoubleProperty>(scope.pawn, STR("Regen_Delay")) : nullptr;
        auto* maximum_delay = harmful && !fatal ? field<Unreal::FDoubleProperty>(scope.pawn, STR("Max_RegenDelay")) : nullptr;
        const double delay_expected = maximum_delay ? maximum_delay->GetPropertyValueInContainer(scope.pawn) : 0.;
        if (fatal && !silverfish::native_death::resident_passive_fatal(scope.world, scope.pawn, scope.guest, false))
            return refuse("timed_effect_fatal_owner");
        if (harmful && !fatal && (!delay || !maximum_delay || !std::isfinite(delay_expected) || delay_expected < 0.))
            return refuse("timed_effect_damage_schema");

        auto* bag = inventory.backpack;
        auto* rows = inventory.bag_data(scope.guest);
        auto* stock_rows = inventory.bag_data(scope.stock);
        Intoxication personal, stock;
        auto* pawn_intox = field<Unreal::FIntProperty>(scope.pawn, STR("Intoxication"));
        const Vitals stock_vitals = health.read(scope.stock);
        if (!pawn_intox || !stock_vitals.finite() || !personal.bind(scope.guest) || !stock.bind(scope.stock) ||
            personal.map != stock.map) return refuse("protected_state");
        auto* flags = personal.map;
        auto* guest_flags = personal.data(scope.guest);
        auto* stock_flags = stock.data(scope.stock);
        const auto fatigue_before = personal.read(guest_flags, fatigue_flag());
        const auto intox_before = personal.read(guest_flags);
        const Unreal::FName sickness{STR("Sickness"), Unreal::FNAME_Find};
        if (sickness.IsNone()) return refuse("sickness_schema");
        const auto sickness_before = personal.read(guest_flags, sickness);
        const auto pawn_before = pawn_intox->GetPropertyValueInContainer(scope.pawn);
        if (fatigue_before < 0 || fatigue_before > 100 || intox_before < 0 || intox_before > 100)
            return refuse("personal_flags");
        std::int32_t trauma{};
        if (fatigue_change && !silverfish::native_enemy_loot::count_save_passive(
                scope.guest, Unreal::FName{STR("LingeringTrauma"), Unreal::FNAME_Find}, trauma))
            return refuse("fatigue_schema");
        const int fatigue_after = fatigue_change ?
            std::clamp(fatigue_before + static_cast<int>(fatigue_change), trauma > 0 ? 15 : 0, 100) : fatigue_before;
        const int intox_after = std::clamp(intox_before + static_cast<int>(intox_change), 0, 100);
        const auto next_sickness = static_cast<std::int64_t>(sickness_before) + sickness_change;
        if (next_sickness < INT32_MIN || next_sickness > INT32_MAX) return refuse("sickness_value");
        const auto sickness_after = static_cast<int>(next_sickness);
        const int pawn_after = intox_change ? intox_after : pawn_before;
        const auto before_rows = copy_value(bag, rows);
        const auto next_rows = copy_value(bag, rows);
        const auto stock_before = copy_value(bag, stock_rows);
        const auto guest_flags_before = copy_value(flags, guest_flags);
        const auto stock_flags_before = copy_value(flags, stock_flags);
        const auto guest_flags_after = copy_value(flags, guest_flags);
        if (!before_rows || !next_rows || !stock_before || !guest_flags_before || !stock_flags_before || !guest_flags_after)
            return refuse("snapshot");
        TimedEffects effects;
        Value guest_effects_before, guest_effects_after, stock_effects_before;
        Unreal::FScriptMap *guest_effects{}, *stock_effects{};
        if (!timed_changes.empty())
        {
            const auto now = stock_time(scope.stock);
            if (!now || !effects.bind(scope.guest) || !effects.read(effects.data(scope.guest)) ||
                scope.guest->GetClassPrivate() != scope.stock->GetClassPrivate())
                return refuse("timed_effect_schema");
            guest_effects = effects.data(scope.guest);
            stock_effects = effects.data(scope.stock);
            guest_effects_before = copy_value(effects.map, guest_effects);
            guest_effects_after = copy_value(effects.map, guest_effects);
            stock_effects_before = copy_value(effects.map, stock_effects);
            if (!guest_effects_before || !guest_effects_after || !stock_effects_before)
                return refuse("timed_effect_snapshot");
            const auto origin = std::min(*now, timed_at.value_or(*now));
            for (const auto& effect : timed_changes)
            {
                const auto deadline = rebase_timed_effect(effect, origin);
                if (!deadline || !effects.write(static_cast<Unreal::FScriptMap*>(guest_effects_after.get()), *deadline, *now))
                    return refuse("timed_effect_preparation");
            }
        }
        auto* prepared_flags = static_cast<Unreal::FScriptMap*>(guest_flags_after.get());
        if ((fatigue_change && !personal.write(prepared_flags, fatigue_flag(), fatigue_after)) ||
            (intox_change && !personal.write(prepared_flags, intox_after)) ||
            (sickness_change && !personal.write(prepared_flags, sickness, sickness_after))) return refuse("prepared_flags");
        const auto protected_unchanged = [&] {
            return scope.current() && health.read(scope.stock) == stock_vitals &&
                health.maximum->GetPropertyValueInContainer(scope.pawn) == health.max_health &&
                bag->Identical(stock_rows, stock_before.get()) &&
                flags->Identical(stock_flags, stock_flags_before.get()) &&
                (!stock_effects || effects.map->Identical(stock_effects, stock_effects_before.get()));
        };
        const auto verified = [&](const Vitals& expected, const void* expected_rows,
                                  const void* expected_flags, const void* expected_effects, int expected_intox) {
            return protected_unchanged() && health.read(scope.guest) == expected && bag->Identical(rows, expected_rows) &&
                flags->Identical(guest_flags, expected_flags) &&
                (!guest_effects || effects.map->Identical(guest_effects, expected_effects)) &&
                pawn_intox->GetPropertyValueInContainer(scope.pawn) == expected_intox;
        };

        const int remaining = inventory.units - 1;
        Unreal::FScriptArrayHelper prepared(bag, next_rows.get());
        if (remaining == 0)
            prepared.RemoveValues(inventory.selected);
        else
        {
            auto* value = field<Unreal::FIntProperty>(defaults, STR("Value"));
            auto* weight = field<Unreal::FDoubleProperty>(defaults, STR("Weight"));
            if (!value || !weight) return refuse("stack_schema");
            const auto unit_value = value->GetPropertyValueInContainer(defaults);
            const auto unit_weight = weight->GetPropertyValueInContainer(defaults);
            if (unit_value < 0 || (unit_value && remaining > INT32_MAX / unit_value) ||
                unit_weight < 0.0 || !std::isfinite(remaining * unit_weight))
                return refuse("stack_totals");
            auto* item = prepared.GetRawPtr(inventory.selected);
            auto* row_property = Unreal::CastField<Unreal::FStructProperty>(bag->GetInner());
            Unreal::FScriptArrayHelper original(bag, before_rows.get());
            inventory.row.set_remaining(item, remaining, unit_weight, unit_value);
            const bool stock_math = silverfish::loot_escrow::stock_stack_matches(
                scope.pawn, row_property, original.GetRawPtr(inventory.selected), item, -1);
            if (!verified(health.before, before_rows.get(), guest_flags_before.get(), guest_effects_before.get(), pawn_before))
                return {"mutation_unverified_guest_personal_consumable_stack_calculation"};
            if (!stock_math) return refuse("stock_stack_calculation");
        }

        health.write(scope.guest, after);
        bag->CopyCompleteValue(rows, next_rows.get());
        if (fatigue_change || intox_change || sickness_change) flags->CopyCompleteValue(guest_flags, prepared_flags);
        if (intox_change) pawn_intox->SetPropertyValueInContainer(scope.pawn, pawn_after);
        if (guest_effects) effects.map->CopyCompleteValue(guest_effects, guest_effects_after.get());
        if (!verified(after, next_rows.get(), prepared_flags, guest_effects_after.get(), pawn_after))
        {
            if (protected_unchanged())
            {
                health.write(scope.guest, health.before);
                bag->CopyCompleteValue(rows, before_rows.get());
                flags->CopyCompleteValue(guest_flags, guest_flags_before.get());
                pawn_intox->SetPropertyValueInContainer(scope.pawn, pawn_before);
                if (guest_effects) effects.map->CopyCompleteValue(guest_effects, guest_effects_before.get());
                if (verified(health.before, before_rows.get(), guest_flags_before.get(), guest_effects_before.get(), pawn_before))
                    return refuse("commit_rolled_back");
            }
            return {"mutation_unverified_guest_personal_consumable_commit"};
        }

        if (fatal && !silverfish::native_death::resident_passive_fatal(scope.world, scope.pawn, scope.guest, true))
            return {"mutation_unverified_guest_personal_consumable_fatal"};
        if (delay) delay->SetPropertyValueInContainer(scope.pawn, delay_expected);
        return {"used", inventory.units, remaining, after, fatigue_after, intox_after, sickness_after};
    }

    int settle_personal_consumable(const Lua& lua)
    {
        const auto refuse = [&](std::string_view reason) {
            return result(lua, false, std::string("guest_personal_consumable_refused_").append(reason));
        };
        const auto arguments = lua.get_stack_size();
        if (!enabled() || !Unreal::IsInGameThreadRaw() || (arguments != 10 && arguments != 12 && arguments != 13) ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) ||
            !lua.is_string(4) || !lua.is_string(5) || !lua.is_integer(6))
            return refuse("arguments");
        for (int index = 7; index <= 10; ++index)
            if (!lua.is_number(index)) return refuse("arguments");
        for (int index = 11; index <= arguments; ++index)
            if (!lua.is_integer(index)) return refuse("arguments");

        const auto pawn = lua.get_integer(), detached = lua.get_integer(), canonical = lua.get_integer();
        Guid guid{};
        if (pawn <= 0 || detached <= 0 || canonical <= 0 || detached == canonical || !parse_guid(lua.get_string(), guid))
            return refuse("identity");
        const std::string path{lua.get_string()};
        PersonalUse use{path, lua.get_integer()};
        auto& delta = use.delta;
        delta.food = lua.get_number();
        delta.health = lua.get_number();
        delta.regen = lua.get_number();
        delta.stim = lua.get_number();
        use.fatigue = arguments >= 12 ? lua.get_integer() : 0;
        use.intox = arguments >= 12 ? lua.get_integer() : 0;
        use.sickness = arguments == 13 ? lua.get_integer() : 0;
        Scope scope;
        if (!scope.bind(pawn, detached, canonical)) return refuse("exact_detached_save");
        const auto applied = apply_personal_use(scope, guid, use, false);
        if (applied.status.starts_with("mutation_unverified_")) return result(lua, false, applied.status);
        if (applied.status != "used") return refuse(applied.status);
        result(lua, true, "used");
        lua.set_integer(applied.before);
        lua.set_integer(applied.remaining);
        lua.set_number(applied.after.food);
        lua.set_number(applied.after.health);
        lua.set_number(applied.after.regen);
        lua.set_number(applied.after.stim);
        lua.set_integer(applied.fatigue);
        lua.set_integer(applied.intox);
        lua.set_integer(applied.sickness);
        return 11;
    }

    template <std::size_t Size>
    bool split_exact(std::string_view value, char separator, std::array<std::string_view, Size>& fields)
    {
        for (std::size_t i = 0; i + 1 < Size; ++i)
        {
            const auto end = value.find(separator);
            if (end == value.npos || end == 0) return false;
            fields[i] = value.substr(0, end);
            value.remove_prefix(end + 1);
        }
        fields.back() = value;
        return !value.empty() && value.find(separator) == value.npos;
    }

    bool parse_number(std::string_view value, auto& out)
    {
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, out);
        return result.ec == std::errc{} && result.ptr == end;
    }

    bool parse_timed_effects(std::string_view text, std::vector<TimedEffect>& effects, std::size_t limit)
    {
        if (text.empty()) return false;
        while (!text.empty())
        {
            if (effects.size() == limit) return false;
            const auto end = text.find(';');
            std::array<std::string_view, 2> fields;
            if (!split_exact(text.substr(0, end), ':', fields) || fields[0].size() % 2 ||
                fields[0].size() > max_timed_effect_name * 2) return false;
            std::string decoded;
            decoded.reserve(fields[0].size() / 2);
            for (std::size_t index = 0; index < fields[0].size(); index += 2)
            {
                unsigned value{};
                if (!std::ranges::all_of(fields[0].substr(index, 2), [](char input) {
                        return (input >= '0' && input <= '9') || (input >= 'A' && input <= 'F');
                    })) return false;
                const auto* begin = fields[0].data() + index;
                const auto [last, status] = std::from_chars(begin, begin + 2, value, 16);
                if (status != std::errc{} || last != begin + 2) return false;
                decoded.push_back(static_cast<char>(value));
            }
            TimedEffect effect{};
            if (!valid_effect_name(decoded) ||
                !parse_number(fields[1], effect.expires) || effect.expires < remove_timed_effect) return false;
            const auto wide = RC::to_wstring(decoded);
            if (RC::to_utf8_string(wide) != decoded) return false;
            effect.name = Unreal::FName{wide.c_str(), Unreal::FNAME_Add};
            if (effect.name.IsNone() || std::ranges::find(effects, effect.name, &TimedEffect::name) != effects.end())
                return false;
            effects.push_back(effect);
            if (end == text.npos) return true;
            text.remove_prefix(end + 1);
        }
        return false;
    }

    bool parse_personal_use(std::string_view body, Guid& guid, PersonalUse& use)
    {
        if (body.empty() || body.size() > silverfish::native_guest_consumable::max_personal_use_body) return false;
        const auto extension = body.find_last_of('|');
        if (extension != body.npos && std::ranges::count(body, '|') == 4)
        {
            auto timed = body.substr(extension + 1);
            if (const auto separator = timed.find('@'); separator != timed.npos)
            {
                std::int64_t origin{};
                if (!parse_number(timed.substr(0, separator), origin) || origin < 0) return false;
                use.timed_at = origin;
                timed.remove_prefix(separator + 1);
            }
            if (!parse_timed_effects(timed, use.timed, max_timed_effect_changes)) return false;
            body = body.substr(0, extension);
        }
        std::array<std::string_view, 4> fields;
        std::array<std::string_view, 7> deltas;
        if (!split_exact(body, '|', fields) || !parse_guid(fields[0], guid) ||
            !parse_number(fields[2], use.count) || !split_exact(fields[3], ',', deltas)) return false;
        use.path = fields[1];
        if (!std::ranges::all_of(use.path, [](unsigned char value) { return value >= 0x21 && value <= 0x7e; }))
            return false;
        return parse_number(deltas[0], use.delta.food) && parse_number(deltas[1], use.delta.health) &&
            parse_number(deltas[2], use.delta.regen) && parse_number(deltas[3], use.delta.stim) &&
            parse_number(deltas[4], use.fatigue) && parse_number(deltas[5], use.intox) &&
            parse_number(deltas[6], use.sickness);
    }

    int use(const Lua& lua)
    {
        const auto refuse = [&](std::string_view reason) { return result(lua, false, reason); };
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 4 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) || !lua.is_string(4))
            return refuse("guest_bandage_refused_scope");
        const auto pawn_address = lua.get_integer();
        const auto guest_address = lua.get_integer();
        const auto stock_address = lua.get_integer();
        Guid guid{};
        if (pawn_address <= 0 || guest_address <= 0 || stock_address <= 0 ||
            guest_address == stock_address || !parse_guid(lua.get_string(), guid))
            return refuse("guest_bandage_refused_identity");

        Scope scope;
        if (!scope.bind(pawn_address, guest_address, stock_address)) return refuse("guest_bandage_refused_exact_detached_save");
        Inventory inventory;
        if (const auto error = inventory.locate(scope, guid, bandage); !error.empty()) return refuse(error);
        Health health;
        if (const auto error = health.bind(scope); !error.empty()) return refuse(error);

        auto* bag = inventory.backpack;
        auto* source = inventory.bag_data(scope.guest);
        const auto host_vitals = health.read(scope.stock);
        auto* flags = field<Unreal::FMapProperty>(scope.stock, STR("Flags"));
        if (!flags || !host_vitals.finite()) return refuse("guest_bandage_refused_host_state");
        const auto source_before = copy_value(bag, source);
        const auto expected_bag = copy_value(bag, source);
        const auto stock_bag = copy_value(bag, inventory.bag_data(scope.stock));
        const auto stock_flags = copy_value(flags, flags->ContainerPtrToValuePtr<void>(scope.stock));
        const auto cache = copy_value(health.cache, health.cache->ContainerPtrToValuePtr<void>(scope.instance));
        if (!source_before || !expected_bag || !stock_bag || !stock_flags || !cache)
            return refuse("guest_bandage_refused_checkpoint");

        const int remaining = inventory.units - 1;
        Unreal::FScriptArrayHelper expected_rows(bag, expected_bag.get());
        if (remaining == 0) expected_rows.RemoveValues(inventory.selected);
        else inventory.row.set_remaining(expected_rows.GetRawPtr(inventory.selected), remaining, bandage);

        const auto stock_unchanged = [&] {
            return scope.current() && health.read(scope.stock) == host_vitals &&
                bag->Identical(inventory.bag_data(scope.stock), stock_bag.get()) &&
                flags->Identical(flags->ContainerPtrToValuePtr<void>(scope.stock), stock_flags.get()) &&
                health.cache->Identical(health.cache->ContainerPtrToValuePtr<void>(scope.instance), cache.get());
        };
        const auto preflight = [&] {
            return health.unchanged_except_regen(scope.guest) &&
                health.maximum->GetPropertyValueInContainer(scope.pawn) == health.max_health;
        };
        const auto rollback = [&](bool bag_written) {
            if (!stock_unchanged() || !preflight()) return false;
            // Before the explicit debit, any different bag was changed by another
            // callback and its contents cannot be safely restored here.
            if (bag_written) bag->CopyCompleteValue(source, source_before.get());
            if (!bag->Identical(source, source_before.get())) return false;
            health.regen->SetPropertyValueInContainer(scope.guest, health.before.regen);
            return stock_unchanged() && health.read(scope.guest) == health.before &&
                   bag->Identical(source, source_before.get());
        };

        const auto expected_vitals = health.expected(bandage.regen_gain);
        // GainHealth would read the host's traits. The Bandage only changes the
        // selected guest's stock regeneration buffer and the exact consumed row.
        health.regen->SetPropertyValueInContainer(scope.guest, expected_vitals.regen);
        if (!stock_unchanged() || !preflight() || health.read(scope.guest) != expected_vitals ||
            !bag->Identical(source, source_before.get()))
            return refuse(rollback(false) ? "guest_bandage_refused_heal_rolled_back"
                                          : "mutation_unverified_guest_bandage_heal");

        bag->CopyCompleteValue(source, expected_bag.get());
        if (!stock_unchanged() || !preflight() || health.read(scope.guest) != expected_vitals ||
            !bag->Identical(source, expected_bag.get()))
            return refuse(rollback(true) ? "guest_bandage_refused_debit_rolled_back"
                                         : "mutation_unverified_guest_bandage_debit");

        result(lua, true, "used");
        lua.set_integer(inventory.units);
        lua.set_integer(remaining);
        lua.set_number(health.before.regen);
        lua.set_number(expected_vitals.regen);
        lua.set_number(health.before.health);
        lua.set_number(expected_vitals.health);
        lua.set_number(health.max_health);
        lua.set_bool(health.hemophilia);
        return 10;
    }

    Unreal::UFunction* stock_mail_effects(Unreal::UClass* type)
    {
        if (!live(type)) return nullptr;
        const auto path = type->GetPathName();
        if (!silverfish::content_paths::item_class(std::basic_string_view{path.data(), path.size()}, 512))
            return nullptr;
        const Unreal::FName apply{STR("ApplyItemEffects"), Unreal::FNAME_Find};
        auto* effects = type->GetFunctionByNameInChain(apply);
        if (!effects || effects->GetNumParms() || effects->GetParmsSize() ||
            effects->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return nullptr;
        auto* base = Unreal::Cast<Unreal::UClass>(effects->GetOuterPrivate());
        if (!live(base)) return nullptr;
        const auto owner_path = base->GetPathName();
        if (owner_path != mail_path && owner_path != small_mail_path) return nullptr;
        if (type == base) return effects;
        if (!type->IsChildOf(base)) return nullptr;
        auto* defaults = class_defaults(type);
        if (!read_bool(defaults, STR("AddToInventory"), false) || !read_bool(defaults, STR("Stacks"), false))
            return nullptr;
        return effects;
    }

    Unreal::UObject* stock_container_defaults(Unreal::UClass* type, bool starter = false)
    {
        auto* base = find<Unreal::UClass>(stock_container_path);
        auto* item = find<Unreal::UClass>(item_base_path);
        if (!base || !item || !live(type) || type == base || !type->IsChildOf(base) ||
            silverfish::native_guest_consumable::qualifies_mail_package(type) ||
            silverfish::native_guest_consumable::qualifies_missing_contact_package(type)) return nullptr;
        const auto path = type->GetPathName();
        if ((path == starter_bag_path || path == hyper_bag_path) != starter) return nullptr;

        auto* defaults = class_defaults(type);
        auto* stock = find<Unreal::UFunction>(stock_container_effects);
        auto* effects = type->GetFunctionByNameInChain(Unreal::FName{STR("ApplyItemEffects"), Unreal::FNAME_Find});
        auto* contents = field<Unreal::FArrayProperty>(type, STR("Contents"));
        auto* entry = contents ? Unreal::CastField<Unreal::FClassProperty>(contents->GetInner()) : nullptr;
        if (!stock || effects != stock || stock->GetOuterPrivate() != base || stock->GetNumParms() ||
            stock->GetParmsSize() || stock->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !entry || entry->GetMetaClass().Get() != item || entry->GetOffset_Internal() != 0 ||
            !read_bool(defaults, STR("AddToInventory"), true) || !read_bool(defaults, STR("Important"), false) ||
            !read_bool(defaults, STR("Stacks"), false)) return nullptr;

        if (starter) return defaults; // ReceiveBeginPlay fills Contents on the opened instance.
        Unreal::FScriptArrayHelper choices(contents, contents->ContainerPtrToValuePtr<void>(defaults));
        return choices.Num() > 0 && choices.Num() <= max_package_rewards ? defaults : nullptr;
    }

    struct PackageReward
    {
        Guid guid{};
        int before{}, after{};
    };

    bool matching_reward_payload(const RowLayout& row, const void* left, const void* right)
    {
        return row.tag->Identical(row.tag->ContainerPtrToValuePtr<void>(left), row.tag->ContainerPtrToValuePtr<void>(right)) &&
            row.data->Identical(row.data->ContainerPtrToValuePtr<void>(left), row.data->ContainerPtrToValuePtr<void>(right));
    }

    enum class Package { starter, mail, missing_contact, stock_container };

    struct PackageOutcome
    {
        std::string status, variant, rewards;
    };

    PackageOutcome open_stock_package(const Scope& scope, const Guid& source, Package package,
        std::wstring_view expected_type = {}, std::optional<int> expected_count = {},
        silverfish::native_guest_consumable::SealedResult* receipt = nullptr, bool confirmed = false)
    {
        const bool container = package == Package::stock_container;
        const bool mail = package == Package::mail;
        const bool sealed = package == Package::missing_contact;
        const auto* kind = container ? "guest_stock_container" : mail ? "guest_mail_package" :
            sealed ? "guest_missing_contact_package" : "guest_starter_bag";
        const auto refuse = [&](std::string_view reason) {
            return PackageOutcome{std::format("{}_refused_{}", kind, reason)};
        };
        const auto uncertain = [&](std::string_view reason) {
            return PackageOutcome{std::format("mutation_unverified_{}_{}", kind, reason)};
        };
        if (!scope.current() || !read_bool(scope.pawn, STR("Dead"), false) ||
            !read_bool(scope.pawn, STR("HeadUnderWater"), false))
            return refuse("owner");
        namespace journal = silverfish::native_stock_quest_journal;
        const auto quest_before = receipt ? journal::missing_contact_state(scope.stock) : std::nullopt;
        if (receipt && (!sealed || !quest_before ||
            (quest_before->step && (!confirmed || *quest_before->step <= 0))))
            return refuse("quest_confirmation");

        RowLayout row;
        auto* backpack = field<Unreal::FArrayProperty>(scope.guest, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(scope.guest, STR("PlayerEquipment"));
        auto* armor = field<Unreal::FStructProperty>(scope.guest, STR("PlayerArmor"));
        auto* helmet = field<Unreal::FStructProperty>(scope.guest, STR("PlayerHelmet"));
        auto* flags = field<Unreal::FMapProperty>(scope.stock, STR("Flags"));
        auto* quests = receipt ? field<Unreal::FMapProperty>(scope.stock, STR("ActiveQuests")) : nullptr;
        auto* destroy = find<Unreal::UFunction>(STR("/Script/Engine.Actor:K2_DestroyActor"));
        if (!row.bind() || !row.matches_array(backpack) || !row.matches_array(equipment) ||
            !row.matches_type(armor) || !row.matches_type(helmet) || !flags || !destroy ||
            destroy->GetNumParms() || destroy->GetParmsSize() || !destroy->HasAnyFunctionFlags(Unreal::FUNC_Native))
            return refuse("schema");

        auto* guest_rows = backpack->ContainerPtrToValuePtr<void>(scope.guest);
        auto* stock_rows = backpack->ContainerPtrToValuePtr<void>(scope.stock);
        Unreal::FScriptArrayHelper guest(backpack, guest_rows), host(backpack, stock_rows);
        if (guest.Num() < 1 || guest.Num() > max_inventory || host.Num() > max_inventory ||
            (!scope.local_host && host.Num() && guest.GetRawPtr() == host.GetRawPtr()))
            return refuse("inventory");

        const auto rows_contain = [&](Unreal::FScriptArrayHelper& rows, const Guid& guid) {
            for (int index = 0; index < rows.Num(); ++index)
                if (row.identity(rows.GetRawPtr(index)) == guid) return true;
            return false;
        };
        const auto gear_contains = [&](Unreal::UObject* save, const Guid& guid) {
            Unreal::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
            return slots.Num() > max_inventory || rows_contain(slots, guid) ||
                row.identity(armor->ContainerPtrToValuePtr<void>(save)) == guid ||
                row.identity(helmet->ContainerPtrToValuePtr<void>(save)) == guid;
        };
        int selected = -1;
        Unreal::UClass* type{};
        for (int index = 0; index < guest.Num(); ++index)
        {
            const auto* item = guest.GetRawPtr(index);
            if (row.identity(item) != source) continue;
            if (selected != -1) return refuse("duplicate");
            selected = index;
            type = Unreal::Cast<Unreal::UClass>(row.read_class(item));
        }
        const auto bag_path = type ? type->GetPathName() : RC::StringType{};
        auto* container_defaults = container ? stock_container_defaults(type) : nullptr;
        auto* mail_effects = mail ? stock_mail_effects(type) : nullptr;
        const bool supported = container ? container_defaults != nullptr :
            sealed ? bag_path == missing_contact_path :
            mail ? mail_effects && (!expected_type.empty() || bag_path == mail_path || bag_path == small_mail_path) :
            bag_path == starter_bag_path || bag_path == hyper_bag_path;
        if (selected == -1 || !supported || (!expected_type.empty() && bag_path != expected_type) ||
            !type->IsChildOf(row.item_base) || (!scope.local_host && rows_contain(host, source)) ||
            gear_contains(scope.guest, source) || (!scope.local_host && gear_contains(scope.stock, source)))
            return refuse("exact_bag");
        const auto* selected_row = guest.GetRawPtr(selected);
        const auto quantity = row.quantity->GetPropertyValueInContainer(selected_row);
        if ((expected_count && *expected_count != quantity) ||
            ((container || mail || sealed) && (quantity < -1 || quantity > 1)))
            return refuse("quantity");
        auto* never_drop = container ? field<Unreal::FBoolProperty>(row.type, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D")) : nullptr;
        if (container && (!never_drop || never_drop->GetPropertyValueInContainer(selected_row)))
            return refuse("stock_container_row");

        auto* contents = field<Unreal::FArrayProperty>(type, STR("Contents"));
        auto* entry = contents ? Unreal::CastField<Unreal::FClassProperty>(contents->GetInner()) : nullptr;
        auto* row_property = Unreal::CastField<Unreal::FStructProperty>(backpack->GetInner());
        const auto before = copy_value(backpack, guest_rows);
        const auto prepared = copy_value(backpack, guest_rows);
        const auto host_before = copy_value(backpack, stock_rows);
        const auto host_flags = copy_value(flags, flags->ContainerPtrToValuePtr<void>(scope.stock));
        const auto host_quests = quests ? copy_value(quests, quests->ContainerPtrToValuePtr<void>(scope.stock)) : Value{};
        const auto host_pack_same = [&] { return scope.local_host || backpack->Identical(stock_rows, host_before.get()); };
        const auto quest_map_same = [&] { return !quests || quests->Identical(quests->ContainerPtrToValuePtr<void>(scope.stock), host_quests.get()); };
        if (!entry || entry->GetMetaClass().Get() != row.item_base || !before || !prepared || !host_before || !host_flags ||
            (receipt && (!quests || !host_quests)))
            return refuse("snapshot");
        const auto unchanged = [&] {
            return scope.current() && host_pack_same() && quest_map_same() &&
                flags->Identical(flags->ContainerPtrToValuePtr<void>(scope.stock), host_flags.get());
        };
        const auto generation_failed = [&](std::string_view reason) {
            if (!scope.current()) return uncertain("owner_changed");
            if (!host_pack_same())
                return uncertain("host_backpack");
            if (!quest_map_same() || !flags->Identical(flags->ContainerPtrToValuePtr<void>(scope.stock), host_flags.get()))
                return uncertain("host_flags");
            if (!backpack->Identical(guest_rows, before.get()))
                return uncertain("guest_backpack");
            return refuse(reason);
        };

        // Set the no-respawn policy before BeginPlay so temporary stock items
        // cannot create world persistence entries in the canonical save.
        struct Deferred
        {
            Unreal::UObject* context{};
            Unreal::UClass* item{};
            Unreal::FTransform_As500Plus transform;
            std::uint8_t collision{1};
            Unreal::UObject* owner{};
            std::uint8_t scale{1};
            Unreal::AActor* result{};
        } begin;
        struct Finished
        {
            Unreal::AActor* actor{};
            Unreal::FTransform_As500Plus transform;
            std::uint8_t scale{1};
            Unreal::AActor* result{};
        } finish;
        static_assert(offsetof(Deferred, transform) == 0x10 && offsetof(Deferred, result) == 0x88);
        static_assert(offsetof(Finished, transform) == 0x10 && offsetof(Finished, result) == 0x78);
        auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* deferred = find<Unreal::UFunction>(STR("/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass"));
        auto* complete = find<Unreal::UFunction>(STR("/Script/Engine.GameplayStatics:FinishSpawningActor"));
        auto* actor_class = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        auto* transform = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Transform"));
        const auto spawn_function = [&](Unreal::UFunction* function, int count, int size, int output) {
            auto* position = field<Unreal::FStructProperty>(function, STR("SpawnTransform"));
            auto* result_actor = field<Unreal::FObjectProperty>(function, STR("ReturnValue"));
            return statics && actor_class && transform && function && function->GetOuterPrivate() == statics->GetClassPrivate() &&
                function->HasAnyFunctionFlags(Unreal::FUNC_Native) && function->GetNumParms() == count &&
                function->GetParmsSize() == size && position && position->GetStruct().Get() == transform &&
                position->GetSize() == 0x60 && position->GetOffset_Internal() == 0x10 && result_actor &&
                function->GetReturnProperty() == result_actor && result_actor->GetOffset_Internal() == output &&
                result_actor->GetPropertyClass().Get() == actor_class;
        };
        auto* item_arg = field<Unreal::FClassProperty>(deferred, STR("ActorClass"));
        if (!spawn_function(deferred, 7, 0x90, 0x88) || !spawn_function(complete, 4, 0x80, 0x78) ||
            !item_arg || item_arg->GetOffset_Internal() != 8 || item_arg->GetMetaClass().Get() != actor_class)
            return refuse("spawn_schema");

        auto position = static_cast<Unreal::AActor*>(scope.pawn)->K2_GetActorLocation();
        if (mail)
        {
            const auto yaw = static_cast<Unreal::AActor*>(scope.pawn)->K2_GetActorRotation().GetYaw();
            constexpr double degrees_to_radians = 0.017453292519943295;
            if (!std::isfinite(yaw)) return refuse("pose");
            position.SetX(position.GetX() + 100.0 * std::cos(yaw * degrees_to_radians));
            position.SetY(position.GetY() + 100.0 * std::sin(yaw * degrees_to_radians));
        }
        position.SetZ(position.GetZ() + (mail ? 10.0 : 1500.0));
        begin.context = scope.pawn;
        begin.owner = scope.pawn;
        begin.transform = Unreal::FTransform{Unreal::FQuat(0, 0, 0, 1), position, Unreal::FVector(1, 1, 1)};
        const auto spawn = [&](Unreal::UClass* item, bool& qualified) {
            qualified = false;
            begin.item = item;
            begin.result = nullptr;
            statics->ProcessEvent(deferred, &begin);
            auto* actor = begin.result;
            if (!exact(actor, item) || !authority(actor, scope.world) || actor->HasAnyFlags(Unreal::RF_WasLoaded)) return actor;
            auto* respawn = field<Unreal::FByteProperty>(actor, STR("Item_RespawnMode"));
            auto* instigator = field<Unreal::FObjectProperty>(actor, STR("Instigator"));
            if (!respawn || !instigator || !scope.pawn->IsA(instigator->GetPropertyClass().Get())) return actor;
            actor->SetFlags(Unreal::RF_Transient);
            actor->SetActorEnableCollision(false);
            actor->SetActorHiddenInGame(true);
            respawn->SetPropertyValueInContainer(actor, 0);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), scope.pawn);
            finish.actor = actor;
            finish.transform = begin.transform;
            finish.result = nullptr;
            statics->ProcessEvent(complete, &finish);
            qualified = finish.result == actor && authority(actor, scope.world) && respawn->GetPropertyValueInContainer(actor) == 0;
            if (qualified)
            {
                actor->SetActorEnableCollision(false);
                actor->SetActorHiddenInGame(true);
            }
            return actor;
        };
        const auto retire = [&](Unreal::AActor* actor) {
            if (!live(actor) || read_bool(actor, STR("bActorIsBeingDestroyed"), true)) return true;
            const Unreal::FWeakObjectPtr pointer{actor};
            actor->K2_DestroyActor();
            auto* remaining = pointer.Get();
            return !live(remaining) || read_bool(remaining, STR("bActorIsBeingDestroyed"), true) ||
                static_cast<Unreal::AActor*>(remaining)->GetWorld() != scope.world;
        };
        const auto refused_bag = [&](Unreal::AActor* actor) {
            return retire(actor) ? generation_failed("stock_contents") : uncertain("retire_bag");
        };
        bool bag_ready{};
        auto* bag = container ? nullptr : spawn(type, bag_ready);
        if (!container && !bag_ready) return refused_bag(bag);
        auto* effects = mail_effects;
        if (sealed)
        {
            effects = type->GetFunctionByNameInChain(Unreal::FName{STR("ApplyItemEffects"), Unreal::FNAME_Find});
            if (!effects || effects->GetOuterPrivate() != type || effects->GetNumParms() || effects->GetParmsSize() ||
                effects->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return refused_bag(bag);
        }
        if (sealed)
        {
            auto* quest = field<Unreal::FNameProperty>(bag, STR("Quest_ID"));
            static const Unreal::FName id{STR("Note_Farmhouse")};
            if (!quest || quest->GetPropertyValue(quest->ContainerPtrToValuePtr<void>(bag)) != id ||
                !read_bool(bag, STR("AddToInventory"), true) ||
                read_object(bag, STR("As Game Instance FP")) != scope.instance) return refused_bag(bag);
        }
        if (mail)
        {
            if (mail_effects->GetOuterPrivate() != type &&
                (!read_bool(bag, STR("AddToInventory"), false) || !read_bool(bag, STR("Stacks"), false)))
                return refused_bag(bag);
            auto* lifespan = find<Unreal::UFunction>(STR("/Script/Engine.Actor:SetLifeSpan"));
            auto* seconds = field<Unreal::FFloatProperty>(lifespan, STR("InLifespan"));
            if (!lifespan || !seconds ||
                lifespan->GetNumParms() != 1 || lifespan->GetParmsSize() != sizeof(float) || seconds->GetOffset_Internal() != 0)
                return refused_bag(bag);

            Unreal::FScriptArrayHelper destination(backpack, prepared.get());
            destination.RemoveValues(selected);
            if (!unchanged() || !backpack->Identical(guest_rows, before.get())) return refused_bag(bag);
            backpack->CopyCompleteValue(guest_rows, prepared.get());
            if (!unchanged() || !backpack->Identical(guest_rows, prepared.get()))
            {
                if (!unchanged()) return uncertain("commit");
                backpack->CopyCompleteValue(guest_rows, before.get());
                return refused_bag(bag);
            }

            // The stock graph schedules the junk spawn after UseTime. Keep the
            // hidden package alive until that callback can run in this world.
            float lifetime = 15.0f;
            bag->ProcessEvent(lifespan, &lifetime);
            bag->ProcessEvent(effects, nullptr);
            if (!unchanged() || !backpack->Identical(guest_rows, prepared.get()))
                return uncertain("effect");
            return {"used", bag_path == mail_path ? "regular" : "small"};
        }
        auto* contents_owner = container ? container_defaults : bag;
        Unreal::FScriptArrayHelper stock_contents(contents, contents->ContainerPtrToValuePtr<void>(contents_owner));
        std::array<Unreal::UClass*, max_package_rewards> rewards{};
        int reward_count = 0;
        if (stock_contents.Num() < 1 || stock_contents.Num() > max_package_rewards) return refused_bag(bag);
        for (int index = 0; index < stock_contents.Num(); ++index)
        {
            auto* value = entry->GetObjectPropertyValue(stock_contents.GetRawPtr(index));
            if (!value) continue;
            auto* reward = Unreal::Cast<Unreal::UClass>(value);
            if (!live(reward) || !reward->IsChildOf(row.item_base) || reward->GetPathName() == starter_bag_path ||
                reward->GetPathName() == hyper_bag_path) return refused_bag(bag);
            rewards[reward_count++] = reward;
        }
        if (!sealed)
        {
            if (!retire(bag)) return uncertain("retire_bag");
            bag = nullptr;
        }
        const auto reward_failed = [&](std::string_view reason) {
            return retire(bag) ? generation_failed(reason) : uncertain("retire_bag");
        };
        if (reward_count == 0 || (!container && guest.Num() - 1 + reward_count > max_inventory))
            return reward_failed("stock_contents");

        Unreal::FScriptArrayHelper destination(backpack, prepared.get());
        destination.RemoveValues(selected);
        std::string awarded;
        std::vector<silverfish::loot_escrow::StockRow> typed;
        std::array<PackageReward, max_package_rewards> changed{};
        std::size_t changed_count = 0;
        for (int index = 0; index < reward_count; ++index)
        {
            bool reward_ready{};
            auto* actor = spawn(rewards[index], reward_ready);
            const auto converted = Value(row_property->AllocateAndInitializeValue(), {row_property});
            const bool valid_row = reward_ready && converted &&
                silverfish::loot_escrow::convert_stock_item(scope.pawn, actor, converted.get());
            if (!retire(actor))
            {
                retire(bag);
                return uncertain("retire_reward");
            }
            if (!valid_row) return reward_failed("stock_reward");
            auto guid = row.identity(converted.get());
            if (guid == Guid{} || guid == source || rows_contain(destination, guid) ||
                (!scope.local_host && rows_contain(host, guid)) ||
                gear_contains(scope.guest, guid) || (!scope.local_host && gear_contains(scope.stock, guid)))
                return reward_failed("reward_identity");
            void* stack{};
            int before_units = 0;
            int reward_units = 1;
            if (container)
            {
                auto* reward = rewards[index];
                auto* defaults = reward->GetClassDefaultObject().Get();
                auto* stackable = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
                if (row.read_class(converted.get()) != reward || !stackable)
                    return reward_failed("stock_reward");
                if (stackable->GetPropertyValueInContainer(defaults))
                {
                    reward_units = row.quantity->GetPropertyValueInContainer(converted.get());
                    if (reward_units < 1) return reward_failed("stock_reward_units");
                    for (int item = 0; item < destination.Num(); ++item)
                    {
                        auto* candidate = destination.GetRawPtr(item);
                        if (row.read_class(candidate) == reward &&
                            !never_drop->GetPropertyValueInContainer(candidate) &&
                            !never_drop->GetPropertyValueInContainer(converted.get()) &&
                            matching_reward_payload(row, candidate, converted.get()))
                        {
                            stack = candidate;
                            break;
                        }
                    }
                }
            }
            if (stack)
            {
                guid = row.identity(stack);
                before_units = row.quantity->GetPropertyValueInContainer(stack);
                if (before_units <= 0 || before_units > INT32_MAX - reward_units ||
                    guid == Guid{} || guid == source || rows_contain(host, guid) ||
                    gear_contains(scope.guest, guid) || gear_contains(scope.stock, guid))
                    return reward_failed("stock_reward_stack");
                for (int item = 0; item < destination.Num(); ++item)
                {
                    const auto* candidate = destination.GetRawPtr(item);
                    if (candidate != stack && row.identity(candidate) == guid)
                        return reward_failed("reward_identity");
                }
                if (!silverfish::loot_escrow::calculate_stock_stack(scope.pawn, row_property, stack, converted.get(), reward_units) ||
                    row.identity(converted.get()) != guid || row.read_class(converted.get()) != row.read_class(stack) ||
                    row.quantity->GetPropertyValueInContainer(converted.get()) != before_units + reward_units ||
                    !matching_reward_payload(row, stack, converted.get()) ||
                    !std::isfinite(row.weight->GetPropertyValueInContainer(converted.get())) ||
                    row.weight->GetPropertyValueInContainer(converted.get()) < 0.0 ||
                    row.value->GetPropertyValueInContainer(converted.get()) < 0)
                    return reward_failed("stock_reward_stack");
            }
            else
            {
                if (destination.Num() >= max_inventory) return reward_failed("stock_contents");
                stack = destination.GetRawPtr(destination.AddValue());
            }
            row_property->CopyCompleteValue(stack, converted.get());
            if (receipt)
            {
                const auto exported = silverfish::loot_escrow::export_stock_inventory_row(scope.guest, row_property, stack);
                if (!exported) return reward_failed("stock_reward_payload");
                typed.push_back(*exported);
            }
            if (container)
            {
                auto outcome = std::ranges::find(changed, guid, &PackageReward::guid);
                if (outcome == changed.end())
                    changed[changed_count++] = {guid, before_units, before_units + reward_units};
                else
                    outcome->after = before_units + reward_units;
            }
            else
            {
                if (!awarded.empty()) awarded.push_back(',');
                awarded += std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
            }
        }
        if (!unchanged() || !backpack->Identical(guest_rows, before.get()))
            return reward_failed("stock_contents");
        backpack->CopyCompleteValue(guest_rows, prepared.get());
        if (!unchanged() || !backpack->Identical(guest_rows, prepared.get()))
        {
            if (!unchanged())
            {
                retire(bag);
                return uncertain("commit");
            }
            backpack->CopyCompleteValue(guest_rows, before.get());
            return reward_failed("commit");
        }
        if (sealed)
        {
            // The stock parent would grant the contents through a delayed local
            // pickup. They are already in the opener's detached backpack.
            stock_contents.EmptyValues();
            bag->ProcessEvent(effects, nullptr);
            const auto done = retire(bag);
            if (!scope.current()) return uncertain("effect");
            if (!receipt)
            {
                if (!done || !host_pack_same() || !backpack->Identical(guest_rows, prepared.get())) return uncertain("effect");
            }
            else
            {
                const auto after = journal::missing_contact_state(scope.stock);
                const auto expected_wallet = static_cast<std::int64_t>(quest_before->wallet) - quest_before->penalty;
                const auto reputation_loss = after ? static_cast<std::int64_t>(quest_before->reputation) - after->reputation : 0;
                const bool verified = after && after->step == -7 && after->wallet == expected_wallet &&
                    after->experience == static_cast<std::int64_t>(quest_before->experience) + 1 &&
                    (quest_before->step ? reputation_loss >= 180 && reputation_loss % 180 == 0 : reputation_loss == 0);
                if (!done || !verified || !host_pack_same() || !backpack->Identical(guest_rows, prepared.get()))
                {
                    backpack->CopyCompleteValue(guest_rows, before.get());
                    if (!scope.local_host) backpack->CopyCompleteValue(stock_rows, host_before.get());
                    flags->CopyCompleteValue(flags->ContainerPtrToValuePtr<void>(scope.stock), host_flags.get());
                    quests->CopyCompleteValue(quests->ContainerPtrToValuePtr<void>(scope.stock), host_quests.get());
                    return done && unchanged() && backpack->Identical(guest_rows, before.get())
                        ? refuse("effect_rolled_back") : uncertain("effect");
                }
                receipt->wallet = after->wallet;
                receipt->reputation = after->reputation;
                receipt->awards = std::move(typed);
            }
        }
        if (container)
        {
            for (std::size_t index = 0; index < changed_count; ++index)
            {
                const auto& [guid, before_units, after_units] = changed[index];
                if (!awarded.empty()) awarded.push_back(',');
                awarded += std::format("{:08X}{:08X}{:08X}{:08X}:{}:{}", guid[0], guid[1], guid[2], guid[3],
                    before_units, after_units);
            }
        }
        return {"used", container ? RC::to_utf8_string(bag_path) :
            sealed ? "sealed" : bag_path == starter_bag_path ? "random" : "hyperrandom", std::move(awarded)};
    }

    int open_stock_package(const Lua& lua, Package package)
    {
        const auto* kind = package == Package::stock_container ? "guest_stock_container" :
            package == Package::mail ? "guest_mail_package" :
            package == Package::missing_contact ? "guest_missing_contact_package" : "guest_starter_bag";
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 4 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) || !lua.is_string(4))
            return result(lua, false, std::format("{}_refused_scope", kind));
        const auto pawn = lua.get_integer(), detached = lua.get_integer(), stock = lua.get_integer();
        Guid source{};
        Scope scope;
        if (pawn <= 0 || detached <= 0 || stock <= 0 || !parse_guid(lua.get_string(), source) ||
            !scope.bind(pawn, detached, stock)) return result(lua, false, std::format("{}_refused_owner", kind));
        const auto opened = open_stock_package(scope, source, package);
        if (opened.status != "used") return result(lua, false, opened.status);
        result(lua, true, opened.status);
        lua.set_string(opened.variant);
        if (package == Package::mail) return 3;
        lua.set_string(opened.rewards);
        return 4;
    }

    int open_starter_bag(const Lua& lua) { return open_stock_package(lua, Package::starter); }
    int open_mail_package(const Lua& lua) { return open_stock_package(lua, Package::mail); }
    int open_missing_contact_package(const Lua& lua) { return open_stock_package(lua, Package::missing_contact); }
    int open_stock_container(const Lua& lua) { return open_stock_package(lua, Package::stock_container); }

    struct CookingEffect
    {
        double food{}, health{}, regen{};
        int fatigue{}, intox{};

        bool valid_delta() const
        {
            return food >= -200 && food <= 200 && health >= 0 && health <= 1000 &&
                regen >= 0 && regen <= 1000 && fatigue >= -100 && fatigue <= 0 && intox >= -100 && intox <= 0;
        }
        bool operator==(const CookingEffect&) const = default;
    };

    using CookedMealResult = silverfish::native_guest_consumable::CookedMealResult;
    constexpr std::string_view cooked_meal_refused = "guest_cooked_meal_refused_scope";
    constexpr auto cooked_meal_receipt_limit = 8;
    constexpr auto cooked_meal_sequence_limit = std::uint64_t{1} << 53;

    bool parse_cooking_effect(std::string_view body, CookingEffect& delta)
    {
        std::array<std::string_view, 5> fields;
        return body.size() <= 128 && split_exact(body, ',', fields) &&
            parse_number(fields[0], delta.food) && parse_number(fields[1], delta.health) &&
            parse_number(fields[2], delta.regen) && parse_number(fields[3], delta.fatigue) &&
            parse_number(fields[4], delta.intox) && delta.valid_delta() && delta != CookingEffect{};
    }

    CookingEffect cooking_vitals(const Scope& scope, const Health& health, const Intoxication& flags)
    {
        const auto vitals = health.read(scope.guest);
        auto* entries = flags.data(scope.guest);
        return {vitals.food, vitals.health, vitals.regen, flags.read(entries, fatigue_flag()), flags.read(entries)};
    }

    Hook::GlobalCallbackId cooking_pre = Hook::ERROR_ID, cooking_post = Hook::ERROR_ID;
    struct LocalCook
    {
        Unreal::FWeakObjectPtr pawn, save;
        Unreal::FWeakObjectPtr world, controller, driver, server;
        std::string session, visit, map, scope;
        bool armed{};
        Unreal::FFrame* frame{};
        CookingEffect before;
        std::optional<int> fatigue_effect, intox_effect;
        std::uint64_t latest_meal{};
        std::deque<std::pair<std::uint64_t, CookingEffect>> receipts;
    };
    LocalCook local_cook;
    std::uint64_t recipe_sequence{};

    bool local_cooking_scope(Scope& scope)
    {
        scope.pawn = local_cook.pawn.Get();
        scope.guest = local_cook.save.Get();
        if (!live(scope.pawn) || !live(scope.guest) || read_object(scope.pawn, STR("Save")) != scope.guest) return false;
        scope.world = static_cast<Unreal::AActor*>(scope.pawn)->GetWorld();
        scope.instance = read_object(scope.world, STR("OwningGameInstance"));
        auto* driver = read_object(scope.world, STR("NetDriver"));
        auto* server = read_object(driver, STR("ServerConnection"));
        if (!local_cook.session.empty())
        {
            auto* controller = local_cook.controller.Get();
            if (scope.world != local_cook.world.Get() || !live(controller) || driver != local_cook.driver.Get() ||
                server != local_cook.server.Get() || read_object(scope.pawn, STR("Controller")) != controller ||
                read_object(controller, STR("Pawn")) != scope.pawn ||
                !silverfish::native_guest_join::ordinary_visit_matches(scope.world, local_cook.session,
                    local_cook.visit, local_cook.map, local_cook.scope)) return false;
        }
        return live(scope.instance) && live(server) &&
            read_object(scope.instance, STR("SaveSlot_Ref")) == scope.guest &&
            read_object(scope.pawn, STR("As Game Instance FP")) == scope.instance;
    }

    void read_cooking_start(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* fire, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw() || !local_cook.armed || iteration.OriginalFunctionCallPrevented()) return;
        auto* call = frame.Node();
        if (!call) return;

        static const Unreal::FName eat_name{STR("EatFood")};
        static const Unreal::FName fatigue_name{STR("Add_PlayerFatigue")};
        static const Unreal::FName intox_name{STR("Apply_PlayerIntox")};
        const auto name = call->GetFName();
        if (local_cook.frame)
        {
            const bool fatigue = name == fatigue_name;
            const bool intox = name == intox_name && fire == local_cook.pawn.Get();
            if ((!fatigue && !intox) || !frame.Locals()) return;
            auto* ancestor = frame.PreviousFrame();
            for (int i = 0; ancestor && ancestor != local_cook.frame && i < 6; ++i) ancestor = ancestor->PreviousFrame();
            if (ancestor != local_cook.frame) return;
            auto* owner = call->GetOuterPrivate();
            const auto* expected = fatigue
                ? STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C") : pawn_path;
            if (!live(owner) || owner->GetPathName() != expected) return;
            auto* difference = field<Unreal::FIntProperty>(call, STR("Difference"));
            if (difference && difference->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                difference->GetOffset_Internal() == (fatigue ? 8 : 0))
            {
                const int amount = difference->GetPropertyValueInContainer(frame.Locals());
                (fatigue ? local_cook.fatigue_effect : local_cook.intox_effect) = amount;
            }
            return;
        }
        if (name != eat_name || local_cook.receipts.size() >= cooked_meal_receipt_limit ||
            recipe_sequence >= cooked_meal_sequence_limit - 1 || !live(fire)) return;
        Scope scope;
        if (!local_cooking_scope(scope)) return;
        auto* owner = call->GetOuterPrivate();
        if (!live(owner) || owner->GetPathName() != STR("/Game/Classes/Actors/CampFire_BP.CampFire_BP_C") ||
            fire->GetClassPrivate()->GetFunctionByNameInChain(eat_name) != call ||
            static_cast<Unreal::AActor*>(fire)->GetWorld() != scope.world) return;
        Health health;
        Intoxication flags;
        if (!health.bind(scope, false).empty() || !flags.bind(scope.guest)) return;
        auto* portion = field<Unreal::FDoubleProperty>(fire, STR("Food_AmmountReady"));
        if (!portion || !(portion->GetPropertyValueInContainer(fire) > 0)) return;
        local_cook.frame = &frame;
        local_cook.before = cooking_vitals(scope, health, flags);
        local_cook.fatigue_effect.reset();
        local_cook.intox_effect.reset();
    }

    void read_cooking_end(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* fire, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw() || &frame != local_cook.frame) return;
        local_cook.frame = nullptr;
        Scope scope;
        Health health;
        Intoxication flags;
        if (iteration.OriginalFunctionCallPrevented() || !live(fire) ||
            !number_is<Unreal::FDoubleProperty>(fire, STR("Food_AmmountReady"), 0.0) ||
            !local_cooking_scope(scope) || !health.bind(scope, false).empty() || !flags.bind(scope.guest)) return;
        const auto after = cooking_vitals(scope, health, flags);
        const auto before = local_cook.before;
        // The stock helper clamps personal flags against the guest's local copy.
        // Replay the helper's requested adjustment against the campaign value.
        const CookingEffect delta{after.food - before.food, after.health - before.health, after.regen - before.regen,
            local_cook.fatigue_effect.value_or(after.fatigue - before.fatigue),
            local_cook.intox_effect.value_or(after.intox - before.intox)};
        if (delta.valid_delta() && delta != CookingEffect{})
        {
            local_cook.latest_meal = ++recipe_sequence;
            local_cook.receipts.emplace_back(local_cook.latest_meal, delta);
        }
    }

    int poll_cooking(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || cooking_pre == Hook::ERROR_ID || cooking_post == Hook::ERROR_ID) return 0;
        if (!local_cook.session.empty()) return 0;
        if (lua.get_stack_size() == 0)
        {
            if (local_cook.armed) local_cook = {};
            return 0;
        }
        if (lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        auto* pawn = reinterpret_cast<Unreal::UObject*>(lua.get_integer());
        auto* save = reinterpret_cast<Unreal::UObject*>(lua.get_integer());
        if (local_cook.pawn.Get() != pawn || local_cook.save.Get() != save)
        {
            local_cook = {};
            if (!live(pawn) || !live(save) || pawn->GetClassPrivate()->GetPathName() != pawn_path ||
                save->GetClassPrivate()->GetPathName() != save_path) return 0;
            local_cook.pawn = pawn;
            local_cook.save = save;
            local_cook.armed = true;
        }
        // Polling can run in a map with no campfire package. Qualify stock functions only from their live script frames.
        if (local_cook.receipts.empty()) return 0;
        const auto [sequence, delta] = local_cook.receipts.front();
        local_cook.receipts.pop_front();
        lua.set_integer(static_cast<std::int64_t>(sequence));
        lua.set_number(delta.food);
        lua.set_number(delta.health);
        lua.set_number(delta.regen);
        lua.set_integer(delta.fatigue);
        lua.set_integer(delta.intox);
        return 6;
    }

    CookedMealResult apply_cooking_effect(const Scope& scope, const CookingEffect& delta)
    {
        Health vitals;
        Intoxication flags;
        if (!delta.valid_delta() || delta == CookingEffect{} ||
            !vitals.bind(scope, false).empty() || !flags.bind(scope.guest)) return {cooked_meal_refused};
        auto* entries = flags.data(scope.guest);
        auto* pawn_intox = field<Unreal::FIntProperty>(scope.pawn, STR("Intoxication"));
        const auto before = cooking_vitals(scope, vitals, flags);
        if (!pawn_intox || before.fatigue < 0 || before.fatigue > 100 || before.intox < 0 || before.intox > 100)
            return {cooked_meal_refused};
        const int pawn_intox_before = pawn_intox->GetPropertyValueInContainer(scope.pawn);
        auto expected = before;
        Value initial_flags, next_flags;
        if (delta.fatigue || delta.intox)
        {
            std::int32_t trauma{};
            const Unreal::FName trait{STR("LingeringTrauma"), Unreal::FNAME_Find};
            if (delta.fatigue && !silverfish::native_enemy_loot::count_save_passive(scope.guest, trait, trauma))
                return {cooked_meal_refused};
            initial_flags = copy_value(flags.map, entries);
            next_flags = copy_value(flags.map, entries);
            if (!initial_flags || !next_flags) return {cooked_meal_refused};
            auto* staged = static_cast<Unreal::FScriptMap*>(next_flags.get());
            if (delta.fatigue)
            {
                expected.fatigue = std::clamp(before.fatigue + delta.fatigue, trauma > 0 ? 15 : 0, 100);
                if (!flags.write(staged, fatigue_flag(), expected.fatigue)) return {cooked_meal_refused};
            }
            if (delta.intox)
            {
                expected.intox = std::clamp(before.intox + delta.intox, 0, 100);
                if (!flags.write(staged, expected.intox)) return {cooked_meal_refused};
            }
        }
        auto after = vitals.before;
        after.food = std::clamp(after.food + delta.food, 0.0, 200.0);
        after.health = std::clamp(after.health + delta.health, 0.0, vitals.max_health);
        after.regen = std::clamp(after.regen + delta.regen, 0.0, vitals.max_health);
        expected.food = after.food;
        expected.health = after.health;
        expected.regen = after.regen;
        if (next_flags) flags.map->CopyCompleteValue(entries, next_flags.get());
        if (delta.intox) pawn_intox->SetPropertyValueInContainer(scope.pawn, expected.intox);
        vitals.write(scope.guest, after);
        const auto observed = cooking_vitals(scope, vitals, flags);
        if (observed == expected && (!delta.intox || pawn_intox->GetPropertyValueInContainer(scope.pawn) == expected.intox))
            return {"applied", observed.food, observed.health, observed.regen, observed.fatigue, observed.intox};

        if (initial_flags) flags.map->CopyCompleteValue(entries, initial_flags.get());
        if (delta.intox) pawn_intox->SetPropertyValueInContainer(scope.pawn, pawn_intox_before);
        vitals.write(scope.guest, vitals.before);
        return {"mutation_unverified_guest_cooked_meal"};
    }

    int settle_cooking(const Lua& lua)
    {
        const auto refuse = [&] { return result(lua, false, cooked_meal_refused); };
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 8) return refuse();
        for (int i = 1; i <= 8; ++i)
            if (i >= 4 && i <= 6 ? !lua.is_number(i) : !lua.is_integer(i)) return refuse();
        const auto pawn = lua.get_integer(), guest = lua.get_integer(), stock = lua.get_integer();
        const auto food = lua.get_number(), health = lua.get_number(), regen = lua.get_number();
        const auto fatigue = lua.get_integer(), intox = lua.get_integer();
        if (pawn <= 0 || guest <= 0 || stock <= 0 || fatigue < -100 || fatigue > 0 || intox < -100 || intox > 0) return refuse();
        Scope scope;
        if (!scope.bind(pawn, guest, stock)) return refuse();
        const auto observed = apply_cooking_effect(scope,
            {food, health, regen, static_cast<int>(fatigue), static_cast<int>(intox)});
        if (observed.status != "applied") return result(lua, false, observed.status);
        lua.set_bool(true);
        lua.set_number(observed.food);
        lua.set_number(observed.health);
        lua.set_number(observed.regen);
        lua.set_integer(observed.fatigue);
        lua.set_integer(observed.intox);
        return 6;
    }

    struct FoodFunctions
    {
        Unreal::UFunction* effect{};
        Unreal::UFunction* intox{};
        Unreal::FIntProperty* difference{};
        Unreal::FIntProperty* pawn_intox{};

        bool bind()
        {
            auto* pawn = find<Unreal::UClass>(pawn_path);
            const auto function = [pawn](const Unreal::TCHAR* path, std::size_t size) -> Unreal::UFunction* {
                auto* value = find<Unreal::UFunction>(path);
                return pawn && value && value->GetOuterPrivate() == pawn && value->GetNumParms() == 1 &&
                    value->GetParmsSize() == size && !value->GetReturnProperty() &&
                    !value->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ? value : nullptr;
            };
            auto* food = function(boost_path, sizeof(double));
            auto* apply = function(intox_path, sizeof(int));
            auto* amount = field<Unreal::FDoubleProperty>(food, STR("Ammount"));
            auto* difference_field = field<Unreal::FIntProperty>(apply, STR("Difference"));
            auto* pawn_field = field<Unreal::FIntProperty>(pawn, STR("Intoxication"));
            const auto input = [](Unreal::FProperty* property) {
                return property && property->GetOffset_Internal() == 0 && property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                    !property->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
            };
            if (!input(amount) || !input(difference_field) || !pawn_field) return false;
            effect = food;
            intox = apply;
            difference = difference_field;
            pawn_intox = pawn_field;
            return true;
        }
    } food_functions;

    struct DuringMeal
    {
        Unreal::UObject* pawn{};
        int expected_delta{};
        int call_count{};
        bool applied{};
    };
    thread_local DuringMeal* meal{};
    Hook::GlobalCallbackId intox_hook = Hook::ERROR_ID;

    struct ScopedMeal
    {
        explicit ScopedMeal(DuringMeal& receipt) { meal = &receipt; }
        ~ScopedMeal() { meal = nullptr; }
        ScopedMeal(const ScopedMeal&) = delete;
        ScopedMeal& operator=(const ScopedMeal&) = delete;
    };

    void redirect_guest_intox(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* pawn, Unreal::FFrame& frame, void*)
    {
        if (!food_functions.intox || frame.Node() != food_functions.intox || !Unreal::IsInGameThreadRaw() ||
            iteration.OriginalFunctionCallPrevented() || !pawn || frame.Object() != pawn || !frame.Locals()) return;
        auto* guest = read_object(pawn, STR("Save"));
        auto* instance = read_object(pawn, STR("As Game Instance FP"));
        auto* stock = read_object(instance, STR("SaveSlot_Ref"));
        if (!silverfish::native_guest_regen::qualifies_detached_guest(pawn, guest, stock)) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        const int delta = food_functions.difference->GetPropertyValueInContainer(frame.Locals());
        auto* caller = frame.PreviousFrame();
        auto* active = meal && pawn == meal->pawn ? meal : nullptr;
        // A prepared meal has already checked the guest's positive intoxication branch.
        if (!active && (delta > 0 || delta < -100)) return;
        if (active && (++active->call_count != 1 || !caller || caller->Node() != food_functions.effect ||
            caller->Object() != pawn || delta != active->expected_delta)) return;

        Intoxication personal;
        if (!personal.bind(guest)) return;
        auto* flags = personal.data(guest);
        const int previous = personal.read(flags);
        if (previous < 0 || previous > 100) return;
        const int after = std::clamp(previous + delta, 0, 100);
        if (!personal.write(flags, after)) return;
        food_functions.pawn_intox->SetPropertyValueInContainer(pawn, after);
        if (active) active->applied = food_functions.pawn_intox->GetPropertyValueInContainer(pawn) == after;
    }

    bool food_available()
    {
        return Unreal::IsInGameThreadRaw() && intox_hook != Hook::ERROR_ID && (food_functions.effect || food_functions.bind());
    }

    int prepare_food(const Lua& lua)
    {
        return result(lua, lua.get_stack_size() == 0 && food_available(), "stock_guest_mre_isolation");
    }

    int seed_mre_test(const Lua& lua)
    {
        const auto refusal = [&](std::string_view reason) { return result(lua, false, reason); };
        if (!opt_in("SILVERFISH_COOP_HEADLESS") || !opt_in("SILVERFISH_COOP_NATIVE_FIXTURES") || !food_available() ||
            lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3))
            return refusal("guest_mre_refused_fixture_arguments");
        const auto pawn = lua.get_integer(), guest = lua.get_integer(), stock = lua.get_integer();
        Scope scope;
        Health health;
        Intoxication personal, canonical;
        if (pawn <= 0 || guest <= 0 || stock <= 0 || !scope.bind(pawn, guest, stock) || !health.bind(scope).empty() ||
            !personal.bind(scope.guest) || !canonical.bind(scope.stock))
            return refusal("guest_mre_refused_fixture_scope");
        auto* flags = personal.data(scope.guest);
        auto* stock_flags = canonical.data(scope.stock);
        const auto before = copy_value(personal.map, flags);
        const auto expected = copy_value(personal.map, flags);
        const auto stock_before = copy_value(canonical.map, stock_flags);
        const auto stock_vitals = health.read(scope.stock);
        constexpr int test_intoxication = 42;
        if (health.max_health != 250.0 || health.before.health != 250.0 || health.before.regen != 250.0 ||
            !stock_vitals.finite() || !before || !expected || !stock_before ||
            !personal.write(static_cast<Unreal::FScriptMap*>(expected.get()), test_intoxication))
            return refusal("guest_mre_refused_fixture_snapshot");
        // Seed the isolated test frame before exercising normal stock item use.
        auto vitals = health.before;
        vitals.food = 17.0;
        vitals.health = 210.0;
        vitals.regen = 230.0;
        const auto write_baseline = [&](const Vitals& value) {
            health.food->SetPropertyValueInContainer(scope.guest, value.food);
            health.health->SetPropertyValueInContainer(scope.guest, value.health);
            health.regen->SetPropertyValueInContainer(scope.guest, value.regen);
        };
        const int pawn_before = food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn);
        personal.map->CopyCompleteValue(flags, expected.get());
        write_baseline(vitals);
        food_functions.pawn_intox->SetPropertyValueInContainer(scope.pawn, test_intoxication);
        const auto safe_stock = [&] { return scope.current() && health.read(scope.stock) == stock_vitals &&
            canonical.map->Identical(stock_flags, stock_before.get()); };
        if (!safe_stock() || !personal.map->Identical(flags, expected.get()) || health.read(scope.guest) != vitals ||
            food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn) != test_intoxication)
        {
            if (!safe_stock()) return refusal("mutation_unverified_guest_mre_fixture");
            personal.map->CopyCompleteValue(flags, before.get());
            write_baseline(health.before);
            food_functions.pawn_intox->SetPropertyValueInContainer(scope.pawn, pawn_before);
            return refusal(safe_stock() && personal.map->Identical(flags, before.get()) && health.read(scope.guest) == health.before &&
                food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn) == pawn_before
                ? "guest_mre_refused_fixture_rolled_back" : "mutation_unverified_guest_mre_fixture");
        }
        result(lua, true, "verified");
        lua.set_number(vitals.food);
        lua.set_integer(test_intoxication);
        lua.set_integer(canonical.read(stock_flags));
        return 5;
    }

    int stock_antibiotic_roll()
    {
        auto* library = find<Unreal::UObject>(STR("/Script/Engine.Default__KismetMathLibrary"));
        auto* roll = find<Unreal::UFunction>(STR("/Script/Engine.KismetMathLibrary:RandomIntegerInRange"));
        auto* minimum = field<Unreal::FIntProperty>(roll, STR("Min"));
        auto* maximum = field<Unreal::FIntProperty>(roll, STR("Max"));
        auto* result = field<Unreal::FIntProperty>(roll, STR("ReturnValue"));
        if (!library || !roll || roll->GetOuterPrivate() != library->GetClassPrivate() || roll->GetNumParms() != 3 ||
            roll->GetParmsSize() != 12 || !minimum || !maximum || !result || result != roll->GetReturnProperty() ||
            minimum->GetOffset_Internal() != 0 || maximum->GetOffset_Internal() != 4 || result->GetOffset_Internal() != 8) return 0;
        std::array<std::int32_t, 3> values{1, 3, 0};
        library->ProcessEvent(roll, values.data());
        return values[2];
    }

    int use_meal(const Lua& lua)
    {
        if (lua.get_stack_size() != 5 || !lua.is_string(5)) return result(lua, false, "guest_meal_refused_arguments");
        const auto entry = lua.get_string(5);
        const auto& consumables = silverfish::native_guest_consumable::consumables;
        const auto found = std::ranges::find(consumables, entry, &Consumable::entry);
        if (found == consumables.end()) return result(lua, false, "guest_meal_refused_profile");
        const auto& profile = *found;
        std::string kind(profile.entry.substr(4));
        std::ranges::replace(kind, '-', '_');
        const auto refuse = [&](std::string_view reason) {
            return result(lua, false, std::string("guest_").append(kind).append("_refused_").append(reason));
        };
        const auto unverified = [&](std::string_view reason) {
            return result(lua, false, std::string("mutation_unverified_guest_").append(kind).append("_").append(reason));
        };
        if (!food_available() || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_integer(3) || !lua.is_string(4) || meal) return refuse("arguments");
        const auto pawn_address = lua.get_integer(), guest_address = lua.get_integer(), stock_address = lua.get_integer();
        Guid guid{};
        if (pawn_address <= 0 || guest_address <= 0 || stock_address <= 0 || guest_address == stock_address ||
            !parse_guid(lua.get_string(), guid)) return refuse("identity");
        Scope scope;
        if (!scope.bind(pawn_address, guest_address, stock_address)) return refuse("exact_detached_save");
        Inventory inventory;
        if (!inventory.locate(scope, guid, profile).empty()) return refuse("stock_owned_stack");
        Health health;
        if (!health.bind(scope).empty() || health.max_health > 10'000)
            return refuse("vitals_or_traits");

        std::int32_t gourmand{}, healthy_eating{}, bonus{};
        if (!silverfish::native_enemy_loot::count_save_passive(
                scope.guest, Unreal::FName{STR("Gourmand"), Unreal::FNAME_Find}, gourmand) ||
            !silverfish::native_enemy_loot::count_save_passive(
                scope.guest, Unreal::FName{STR("HealthyEating"), Unreal::FNAME_Find}, healthy_eating) ||
            ((gourmand || healthy_eating) &&
                !silverfish::native_guest_sickness::read_passive_amplification(scope.guest, bonus)))
            return refuse("food_traits");
        gourmand += gourmand > 0 ? bonus : 0;
        healthy_eating += healthy_eating > 0 ? bonus : 0;
        // The stock HealthItem graph uses the effective food amount for HealthyEating.
        const double appetite = profile.food * (1.0 - static_cast<double>(gourmand) * 0.2);
        const double regen = profile.regen_gain + static_cast<double>(healthy_eating) * appetite * 0.3;
        const int delta = static_cast<int>(appetite * -0.1);
        if (delta > 0)
        {
            std::int32_t drunk_power{};
            if (!silverfish::native_enemy_loot::count_save_passive(
                    scope.guest, Unreal::FName{STR("DrunkPower"), Unreal::FNAME_Find}, drunk_power) || drunk_power)
                return refuse("positive_intoxication_effect");
        }

        Intoxication personal, canonical;
        if (!personal.bind(scope.guest) || !canonical.bind(scope.stock) || personal.map != canonical.map)
            return refuse("intoxication_schema");
        auto* guest_flags = personal.data(scope.guest);
        auto* host_flags = canonical.data(scope.stock);
        const Unreal::FName sickness{STR("Sickness"), Unreal::FNAME_Find};
        if (sickness.IsNone()) return refuse("sickness_schema");
        // Honey Egg's stock ApplyItemEffects adds fatigue through the global save.
        // Apply its audited Add_PlayerFatigue result to this guest's own flag map.
        const Unreal::FName fatigue{STR("Player_Fatigue"), Unreal::FNAME_Find};
        int fatigue_before{}, fatigue_after{}, fatigue_minimum{};
        if (profile.fatigue)
        {
            std::int32_t trauma{};
            if (fatigue.IsNone() || !silverfish::native_enemy_loot::count_save_passive(
                    scope.guest, Unreal::FName{STR("LingeringTrauma"), Unreal::FNAME_Find}, trauma))
                return refuse("fatigue_schema");
            fatigue_before = personal.read(guest_flags, fatigue);
            if (fatigue_before < 0 || fatigue_before > 100) return refuse("fatigue_value");
            fatigue_minimum = trauma > 0 ? 15 : 0;
            fatigue_after = std::clamp(fatigue_before + profile.fatigue, fatigue_minimum, 100);
        }
        const auto sickness_before = personal.read(guest_flags, sickness);
        std::int32_t sickness_after = sickness_before;
        int dose = profile.infection;
        const Unreal::FName resistance{STR("Use_AntiBio"), Unreal::FNAME_Find};
        int resistance_before{}, resistance_after{};
        if (profile.antibiotic)
        {
            if (resistance.IsNone()) return refuse("antibiotic_schema");
            resistance_before = personal.read(guest_flags, resistance);
            if (resistance_before < 0 || resistance_before > INT32_MAX - 3)
                return refuse("antibiotic_resistance");
            const auto increase = stock_antibiotic_roll();
            if (increase < 1 || increase > 3) return refuse("antibiotic_roll");
            resistance_after = resistance_before + increase;
            dose += resistance_before;
        }
        if (dose > 0)
        {
            std::int32_t iron_gut{};
            if (!silverfish::native_enemy_loot::count_save_passive(
                    scope.guest, Unreal::FName{STR("IronGut"), Unreal::FNAME_Find}, iron_gut))
                return refuse("infection_passive");
            if (iron_gut) dose = 0;
        }
        if (dose && (!silverfish::native_guest_sickness::food_infection(
                scope.pawn, scope.guest, scope.stock, dose, sickness_after, false) || sickness_after != sickness_before))
            return refuse("infection_schema");

        auto* bag = inventory.backpack;
        auto* guest_rows = inventory.bag_data(scope.guest);
        auto* host_rows = inventory.bag_data(scope.stock);
        const int intox_before = personal.read(guest_flags), pawn_before = food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn);
        const int host_intox = canonical.read(host_flags);
        const auto host_vitals = health.read(scope.stock);
        if (intox_before < 0 || intox_before > 100 || host_intox < 0 || host_intox > 100 ||
            pawn_before < 0 || pawn_before > 100 || !host_vitals.finite()) return refuse("intoxication_values");

        const auto backup_flags = copy_value(personal.map, guest_flags);
        const auto expected_flags = copy_value(personal.map, guest_flags);
        const auto stock_flags = copy_value(canonical.map, host_flags);
        const auto backup_bag = copy_value(bag, guest_rows);
        const auto expected_bag = copy_value(bag, guest_rows);
        const auto stock_bag = copy_value(bag, host_rows);
        const auto cache = copy_value(health.cache, health.cache->ContainerPtrToValuePtr<void>(scope.instance));
        if (!backup_flags || !expected_flags || !stock_flags || !backup_bag || !expected_bag || !stock_bag || !cache)
            return refuse("snapshot");

        auto expected = health.expected(regen, profile.instant, profile.stim);
        expected.food = std::clamp(health.before.food + appetite, 0.0, 200.0);
        const int intox_after = std::clamp(intox_before + delta, 0, 100);
        if (!personal.write(static_cast<Unreal::FScriptMap*>(expected_flags.get()), intox_after))
            return refuse("prepared_intoxication");
        const int remaining = inventory.units - 1;
        Unreal::FScriptArrayHelper prepared(bag, expected_bag.get());
        if (remaining == 0) prepared.RemoveValues(inventory.selected);
        else inventory.row.set_remaining(prepared.GetRawPtr(inventory.selected), remaining, profile);

        const auto stock_unchanged = [&] {
            return scope.current() && bag->Identical(host_rows, stock_bag.get()) && canonical.map->Identical(host_flags, stock_flags.get()) &&
                health.read(scope.stock) == host_vitals && health.maximum->GetPropertyValueInContainer(scope.pawn) == health.max_health &&
                health.cache->Identical(health.cache->ContainerPtrToValuePtr<void>(scope.instance), cache.get());
        };
        const auto prove = [&](const void* expected_rows, const Vitals& expected_vitals) {
            return stock_unchanged() && health.read(scope.guest) == expected_vitals && bag->Identical(guest_rows, expected_rows) &&
                personal.map->Identical(guest_flags, expected_flags.get()) &&
                food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn) == intox_after;
        };
        const auto rollback = [&](bool bag_written, const Vitals& after) {
            if (!prove(bag_written ? expected_bag.get() : backup_bag.get(), after)) return false;
            if (bag_written) bag->CopyCompleteValue(guest_rows, backup_bag.get());
            personal.map->CopyCompleteValue(guest_flags, backup_flags.get());
            health.food->SetPropertyValueInContainer(scope.guest, health.before.food);
            health.write_healing(scope.guest, health.before);
            food_functions.pawn_intox->SetPropertyValueInContainer(scope.pawn, pawn_before);
            return stock_unchanged() && health.read(scope.guest) == health.before && bag->Identical(guest_rows, backup_bag.get()) &&
                personal.map->Identical(guest_flags, backup_flags.get()) &&
                food_functions.pawn_intox->GetPropertyValueInContainer(scope.pawn) == pawn_before;
        };

        DuringMeal receipt{scope.pawn, delta};
        {
            ScopedMeal scope_call{receipt};
            double food = appetite;
            scope.pawn->ProcessEvent(food_functions.effect, &food);
        }

        auto only_food = health.before;
        only_food.food = expected.food;
        if (receipt.call_count != 1 || !receipt.applied || !prove(backup_bag.get(), only_food))
            return rollback(false, only_food) ? refuse("food_rolled_back") : unverified("food");
        health.write_healing(scope.guest, expected);
        if (!prove(backup_bag.get(), expected))
            return rollback(false, only_food) ? refuse("regen_rolled_back") : unverified("regen");
        if (dose)
        {
            // Keep the stock infection roll and update the expected copy used for the atomic readback.
            if (!silverfish::native_guest_sickness::food_infection(
                    scope.pawn, scope.guest, scope.stock, dose, sickness_after, true) ||
                (sickness_after != sickness_before &&
                    !personal.write(static_cast<Unreal::FScriptMap*>(expected_flags.get()), sickness, sickness_after)) ||
                !prove(backup_bag.get(), expected)) return unverified("infection");
        }
        if (profile.antibiotic &&
            (!personal.write(static_cast<Unreal::FScriptMap*>(expected_flags.get()), resistance, resistance_after) ||
             !personal.write(guest_flags, resistance, resistance_after) || !prove(backup_bag.get(), expected)))
            return unverified("antibiotic_resistance");
        if (profile.fatigue &&
            (!personal.write(static_cast<Unreal::FScriptMap*>(expected_flags.get()), fatigue, fatigue_after) ||
             !personal.write(guest_flags, fatigue, fatigue_after) || !prove(backup_bag.get(), expected)))
            return unverified("fatigue");
        bag->CopyCompleteValue(guest_rows, expected_bag.get());
        if (!prove(expected_bag.get(), expected))
            return rollback(true, expected) ? refuse("debit_rolled_back") : unverified("debit");

        result(lua, true, "used");
        lua.set_integer(inventory.units);
        lua.set_integer(remaining);
        lua.set_number(health.before.food);
        lua.set_number(expected.food);
        lua.set_number(health.before.regen);
        lua.set_number(expected.regen);
        lua.set_number(health.before.health);
        lua.set_number(health.max_health);
        lua.set_integer(intox_before);
        lua.set_integer(intox_after);
        lua.set_integer(host_intox);
        lua.set_bool(health.hemophilia);
        lua.set_integer(gourmand);
        lua.set_integer(healthy_eating);
        lua.set_integer(sickness_before);
        lua.set_integer(sickness_after);
        lua.set_integer(dose);
        if (profile.medicine)
        {
            lua.set_number(expected.health);
            lua.set_number(health.before.stim);
            lua.set_number(expected.stim);
            if (profile.antibiotic)
            {
                lua.set_integer(resistance_before);
                lua.set_integer(resistance_after);
                return 24;
            }
            return 22;
        }
        if (profile.fatigue)
        {
            lua.set_integer(fatigue_before);
            lua.set_integer(fatigue_after);
            lua.set_integer(fatigue_minimum);
            return 22;
        }
        return 19;
    }

}

std::optional<std::string> silverfish::native_guest_consumable::observed_timed_effects(
    Unreal::UObject* save, const void* before)
{
    return timed_effect_changes(save, before);
}

std::optional<std::string> silverfish::native_guest_consumable::remaining_timed_effects(
    Unreal::UObject* save, std::string_view visit, std::string_view changes)
{
    if (changes.empty()) return std::string{};
    const auto now = stock_time(save);
    std::vector<TimedEffect> values;
    if (!now || !parse_timed_effects(changes, values, max_timed_effect_changes)) return {};
    for (auto& effect : values)
        effect.expires = effect.expires < *now ? remove_timed_effect : effect.expires - *now;
    auto encoded = encode_timed_effects(values);
    if (encoded && guest_timed_clock.current(save, visit))
    {
        const auto local_elapsed = guest_timed_clock.unmatched_local +
            std::max<std::int64_t>(0, *now - guest_timed_clock.local_ticks);
        const auto available = std::numeric_limits<std::int64_t>::max() - guest_timed_clock.host_ticks;
        const auto origin = guest_timed_clock.host_ticks + std::min(local_elapsed, available);
        return std::format("{}@{}", origin, *encoded);
    }
    return encoded;
}

std::optional<std::string> silverfish::native_guest_consumable::capture_timed_effects(
    Unreal::UObject* save, Unreal::UObject* clock_save)
{
    TimedEffects effects;
    if (!live(save) || !effects.bind(save)) return {};
    auto current = effects.read(effects.data(save));
    const auto now = stock_time(clock_save);
    if (!current || !now) return {};
    std::erase_if(*current, [now](const auto& effect) { return effect.expires < *now; });
    if (current->empty()) return std::format("{}\t-", *now);
    for (auto& effect : *current) effect.expires -= *now;
    const auto encoded = encode_timed_effects(*current);
    return encoded ? std::optional{std::format("{}\t{}", *now, *encoded)} : std::nullopt;
}

bool silverfish::native_guest_consumable::stage_timed_effects(
    Unreal::UObject* save, std::string_view snapshot, void* destination)
{
    TimedEffects effects;
    if (!destination || !live(save) || !effects.bind(save)) return false;
    auto* map = static_cast<Unreal::FScriptMap*>(destination);
    if (map->Num()) return false;
    if (snapshot == "-") return true;
    const auto now = stock_time(save);
    std::vector<TimedEffect> values;
    if (!now || !parse_timed_effects(snapshot, values, max_inventory)) return false;
    for (const auto& effect : values)
    {
        const auto deadline = rebase_timed_effect(effect, *now);
        if (effect.expires < 0 || !deadline || !effects.write(map, *deadline, *now)) return false;
    }
    return static_cast<std::size_t>(map->Num()) == values.size();
}

void silverfish::native_guest_consumable::bind_timed_effect_clock(
    Unreal::UObject* save, std::string_view visit, std::int64_t host_ticks)
{
    if (!Unreal::IsInGameThreadRaw() || !live(save) || visit.empty() || host_ticks < 0) return;
    if (const auto local = stock_time(save))
        guest_timed_clock = {save, std::string{visit}, host_ticks, *local};
}

void silverfish::native_guest_consumable::project_timed_effect_clock(
    Unreal::UObject* save, std::string_view visit, std::int64_t host_ticks)
{
    auto& clock = guest_timed_clock;
    if (!Unreal::IsInGameThreadRaw() || !save || clock.save.Get() != save || visit.empty() ||
        host_ticks < clock.host_ticks ||
        silverfish::native_transport::resident_consumable_waiting()) return;
    // A verified new visit can retain the same stock save and its running effects.
    if (clock.visit != visit) clock.visit = visit;
    if (host_ticks == clock.host_ticks) return;
    const auto local = stock_time(save);
    if (!local || *local < clock.local_ticks) return;
    const auto host_elapsed = host_ticks - clock.host_ticks;
    const auto local_elapsed = clock.unmatched_local + (*local - clock.local_ticks);
    const auto missing = host_elapsed - local_elapsed;
    if (missing > 0)
    {
        TimedEffects effects;
        if (!effects.bind(save)) return;
        auto* live_rows = effects.data(save);
        if (live_rows->Num())
        {
            const auto original = effects.read(live_rows);
            if (!original) return;
            const auto staged = copy_value(effects.map, live_rows);
            if (!staged) return;
            auto* rows = static_cast<Unreal::FScriptMap*>(staged.get());
            for (auto effect : *original)
            {
                // The local save clock can stay frozen while the shared day advances.
                const auto remaining = effect.expires < *local ? 0 : effect.expires - *local;
                effect.expires = remaining <= missing ? remove_timed_effect : effect.expires - missing;
                if (!effects.write(rows, effect, *local)) return;
            }
            const auto previous = copy_value(effects.map, live_rows);
            if (!previous) return;
            effects.map->CopyCompleteValue(live_rows, rows);
            if (!effects.map->Identical(live_rows, rows))
            {
                effects.map->CopyCompleteValue(live_rows, previous.get());
                return;
            }
        }
    }
    clock.host_ticks = host_ticks;
    clock.local_ticks = *local;
    clock.unmatched_local = std::max<std::int64_t>(0, -missing);
}

void silverfish::native_guest_consumable::expire_detached_timed_effects(
    Unreal::UObject* guest, Unreal::UObject* host)
{
    if (!Unreal::IsInGameThreadRaw() || !live(guest) || !live(host) ||
        guest == host || guest->GetClassPrivate() != host->GetClassPrivate()) return;
    TimedEffects effects;
    if (!effects.bind(guest)) return;
    auto* data = effects.data(guest);
    if (!data->Num()) return;
    const auto now = stock_time(host);
    const auto current = effects.read(data);
    if (!now || !current) return;
    for (const auto& effect : *current)
        if (effect.expires < *now) effects.write(data, effect, *now);
}

bool silverfish::native_guest_consumable::qualifies_personal_consumable(Unreal::UClass* type)
{
    return Unreal::IsInGameThreadRaw() && personal_consumable_defaults(type);
}

bool silverfish::native_guest_consumable::qualifies_resident_personal_consumable(Unreal::UClass* type)
{
    return Unreal::IsInGameThreadRaw() && personal_consumable_defaults(type, true);
}

std::string silverfish::native_guest_consumable::apply_detached_personal_use(
    Unreal::UObject* pawn, Unreal::UObject* guest, Unreal::UObject* host, std::string_view body)
{
    if (!Unreal::IsInGameThreadRaw() || !pawn || !guest || !host || guest == host)
        return "native_personal_consumable_scope";
    Guid guid{};
    PersonalUse use;
    if (!parse_personal_use(body, guid, use)) return "native_personal_consumable_payload";
    Scope scope;
    if (!scope.bind_exact(pawn, address(guest), address(host))) return "native_personal_consumable_scope";
    const auto outcome = apply_personal_use(scope, guid, use, true);
    if (outcome.status == "used") return "applied";
    if (outcome.status.starts_with("mutation_unverified_")) return std::string{outcome.status};
    return std::string{"native_personal_consumable_refused_"}.append(outcome.status);
}

std::string silverfish::native_guest_consumable::apply_detached_mail_use(
    Unreal::UObject* pawn, Unreal::UObject* guest, Unreal::UObject* host, std::string_view body)
{
    std::array<std::string_view, 5> fields;
    Guid guid{};
    int count{};
    if (!Unreal::IsInGameThreadRaw() || !pawn || !guest || !host || guest == host ||
        !split_exact(body, '|', fields) || fields[0] != "mail" || fields[4] != "-" || !parse_guid(fields[1], guid) ||
        !parse_number(fields[3], count) || count < -1 || count > 1) return "native_personal_consumable_mail_payload";
    if (!silverfish::content_paths::item_class(fields[2], 512)) return "native_personal_consumable_mail_class";
    const auto item = RC::to_wstring(fields[2]);
    Scope scope;
    if (!scope.bind_exact(pawn, address(guest), address(host))) return "native_personal_consumable_mail_scope";
    const auto opened = open_stock_package(scope, guid, Package::mail, item, count);
    if (opened.status == "used") return "applied";
    if (opened.status.starts_with("mutation_unverified_")) return opened.status;
    return std::string{"native_personal_consumable_"}.append(opened.status);
}

silverfish::native_guest_consumable::SealedResult silverfish::native_guest_consumable::open_resident_sealed_package(
    Unreal::UObject* pawn, Unreal::UObject* recipient, Unreal::UObject* stock, std::string_view guid_text,
    int quantity, bool confirmed)
{
    Guid guid{};
    Scope scope;
    if (!Unreal::IsInGameThreadRaw() || !parse_guid(guid_text, guid) || quantity < -1 || quantity > 1 ||
        !scope.bind_exact(pawn, address(recipient), address(stock), recipient == stock))
        return {"guest_missing_contact_package_refused_scope"};
    SealedResult receipt;
    const auto opened = open_stock_package(scope, guid, Package::missing_contact, missing_contact_path, quantity,
        &receipt, confirmed);
    receipt.status = opened.status;
    if (opened.status == "used" && scope.local_host && scope.current())
    {
        auto* carry = find<Unreal::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"));
        if (carry && carry->GetOuterPrivate() == scope.instance->GetClassPrivate() &&
            carry->GetNumParms() == 0 && carry->GetParmsSize() == 0 && !carry->GetReturnProperty() &&
            !carry->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net))
            scope.instance->ProcessEvent(carry, nullptr);
    }
    return receipt;
}

std::optional<silverfish::native_guest_consumable::ResidentCookedMeal>
silverfish::native_guest_consumable::observe_resident_cooked_meal(
    const session_observation::Snapshot& guest, const native_guest_join::OrdinaryVisit& visit)
{
    if (!Unreal::IsInGameThreadRaw() || cooking_pre == Hook::ERROR_ID || cooking_post == Hook::ERROR_ID) return {};
    if (guest.pawns.empty() || !guest.world || !guest.driver || !guest.server_connection || !guest.controller ||
        visit.session.empty() || visit.map != guest.map || !visit.save ||
        guest.pawns.front().guest_slot != 0 || guest.pawns.front().controller != guest.controller)
    {
        retire_resident_cooked_meals();
        return {};
    }
    auto* pawn = guest.pawns.front().actor;
    if (local_cook.pawn.Get() != pawn || local_cook.save.Get() != visit.save ||
        local_cook.world.Get() != guest.world || local_cook.controller.Get() != guest.controller ||
        local_cook.driver.Get() != guest.driver || local_cook.server.Get() != guest.server_connection ||
        local_cook.session != visit.session || local_cook.visit != visit.visit ||
        local_cook.map != visit.map || local_cook.scope != visit.scope)
    {
        local_cook = {};
        if (!live(pawn) || !live(visit.save) || pawn->GetClassPrivate()->GetPathName() != pawn_path ||
            read_object(pawn, STR("Save")) != visit.save ||
            visit.save->GetClassPrivate()->GetPathName() != save_path ||
            !native_guest_join::ordinary_visit_matches(guest.world, visit.session, visit.visit, visit.map, visit.scope))
            return {};
        local_cook.pawn = pawn;
        local_cook.save = visit.save;
        local_cook.world = guest.world;
        local_cook.controller = guest.controller;
        local_cook.driver = guest.driver;
        local_cook.server = guest.server_connection;
        local_cook.session = visit.session;
        local_cook.visit = visit.visit;
        local_cook.map = visit.map;
        local_cook.scope = visit.scope;
        local_cook.armed = true;
    }
    if (local_cook.receipts.empty()) return {};
    const auto& [sequence, delta] = local_cook.receipts.front();
    return ResidentCookedMeal{sequence, std::format("{:.17g},{:.17g},{:.17g},{},{}",
        delta.food, delta.health, delta.regen, delta.fatigue, delta.intox)};
}

std::uint64_t silverfish::native_guest_consumable::resident_cooked_meal_sequence(
    std::string_view session, std::string_view visit)
{
    return Unreal::IsInGameThreadRaw() && !session.empty() && local_cook.session == session && local_cook.visit == visit
        ? local_cook.latest_meal : 0;
}

void silverfish::native_guest_consumable::consume_resident_cooked_meal(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && !local_cook.session.empty() && !local_cook.receipts.empty() &&
        local_cook.receipts.front().first == sequence) local_cook.receipts.pop_front();
}

void silverfish::native_guest_consumable::retire_resident_cooked_meals()
{
    if (Unreal::IsInGameThreadRaw() && !local_cook.session.empty()) local_cook = {};
}

silverfish::native_guest_consumable::CookedMealResult silverfish::native_guest_consumable::apply_detached_cooked_meal(
    Unreal::UObject* pawn, Unreal::UObject* guest, Unreal::UObject* host, std::string_view body)
{
    if (!Unreal::IsInGameThreadRaw() || !pawn || !guest || !host || guest == host) return {cooked_meal_refused};
    Scope scope;
    CookingEffect delta;
    if (!parse_cooking_effect(body, delta) || !scope.bind_exact(pawn, address(guest), address(host)))
        return {cooked_meal_refused};
    return apply_cooking_effect(scope, delta);
}

bool silverfish::native_guest_consumable::qualifies_mail_package(Unreal::UClass* type)
{
    if (!live(type)) return false;
    const auto path = type->GetPathName();
    return path == mail_path || path == small_mail_path || stock_mail_effects(type) != nullptr;
}

bool silverfish::native_guest_consumable::qualifies_missing_contact_package(Unreal::UClass* type)
{
    return live(type) && type->GetPathName() == missing_contact_path;
}

bool silverfish::native_guest_consumable::qualifies_stock_container(Unreal::UClass* type)
{
    return Unreal::IsInGameThreadRaw() && stock_container_defaults(type);
}

bool silverfish::native_guest_consumable::qualifies_starter_bag(Unreal::UClass* type)
{
    return Unreal::IsInGameThreadRaw() && stock_container_defaults(type, true);
}

void silverfish::native_guest_consumable::install_hooks()
{
    install_personal_time_shift();
    if (enabled() && cooking_pre == Hook::ERROR_ID && cooking_post == Hook::ERROR_ID)
    {
        constexpr auto owner = STR("SilverfishCoopNative");
        cooking_pre = Hook::RegisterProcessLocalScriptFunctionPreCallback(read_cooking_start,
            {false, false, owner, STR("Capture the local guest state before a stock meal")});
        cooking_post = Hook::RegisterProcessLocalScriptFunctionPostCallback(read_cooking_end,
            {false, false, owner, STR("Capture the completed stock meal's personal effects")});
        if (cooking_pre == Hook::ERROR_ID || cooking_post == Hook::ERROR_ID)
        {
            if (cooking_pre != Hook::ERROR_ID) Hook::UnregisterCallback(cooking_pre);
            if (cooking_post != Hook::ERROR_ID) Hook::UnregisterCallback(cooking_post);
            cooking_pre = cooking_post = Hook::ERROR_ID;
        }
    }
    if (!mre_enabled() || intox_hook != Hook::ERROR_ID) return;
    intox_hook = Hook::RegisterProcessLocalScriptFunctionPreCallback(redirect_guest_intox,
        {false, false, STR("SilverfishCoopNative"), STR("Keep stock guest MRE intoxication in its detached Save")});
}

void silverfish::native_guest_consumable::uninstall_hooks()
{
    if (auto* function = static_cast<Unreal::UFunction*>(time_dilation_function.Get());
        function && time_dilation_hook != Unreal::InvalidCallbackId) function->UnregisterHook(time_dilation_hook);
    time_dilation_function.Reset();
    time_dilation_hook = Unreal::InvalidCallbackId;
    if (cooking_pre != Hook::ERROR_ID) Hook::UnregisterCallback(cooking_pre);
    if (cooking_post != Hook::ERROR_ID) Hook::UnregisterCallback(cooking_post);
    cooking_pre = cooking_post = Hook::ERROR_ID;
    local_cook = {};
    if (intox_hook != Hook::ERROR_ID) Hook::UnregisterCallback(intox_hook);
    intox_hook = Hook::ERROR_ID;
    food_functions = {};
}

void silverfish::native_guest_consumable::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    if (enabled())
    {
        lua.register_function("SilverfishUseNativeGuestBandage", use);
        lua.register_function("SilverfishOpenNativeGuestStarterBag", open_starter_bag);
        lua.register_function("SilverfishOpenNativeGuestMailPackage", open_mail_package);
        lua.register_function("SilverfishOpenNativeGuestMissingContactPackage", open_missing_contact_package);
        lua.register_function("SilverfishOpenNativeGuestStockContainer", open_stock_container);
        lua.register_function("SilverfishSettleNativeGuestPersonalConsumable", settle_personal_consumable);
        lua.register_function("SilverfishPollNativeGuestCookedMeal", poll_cooking);
        lua.register_function("SilverfishSettleNativeGuestCookedMeal", settle_cooking);
    }
    if (mre_enabled())
    {
        lua.register_function("SilverfishPrepareNativeGuestMre", prepare_food);
        lua.register_function("SilverfishUseNativeGuestMeal", use_meal);
        if (opt_in("SILVERFISH_COOP_HEADLESS") && opt_in("SILVERFISH_COOP_NATIVE_FIXTURES"))
            lua.register_function("SilverfishSeedNativeGuestMreFixture", seed_mre_test);
    }
}
