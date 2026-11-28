#include "guest_regen.hpp"

#include "enemy_loot.hpp"
#include "guest_sickness.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string_view>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;

    constexpr int max_guests = 4;
    constexpr int max_effects = 256;
    constexpr double max_gap = 0.5;
    constexpr double max_step = 1.0 / 30.0;
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto regen_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:RegenHealth");
    constexpr auto radiation_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:RadDamage");

    bool opt_in(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 && size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE") && opt_in("SILVERFISH_COOP_NATIVE_GUEST_REGEN");
    }

    bool stock_input_fixture()
    {
        return opt_in("SILVERFISH_COOP_HEADLESS") && (opt_in("SILVERFISH_COOP_TITLE_FIXTURES") ||
            opt_in("SILVERFISH_COOP_NATIVE_FIXTURES"));
    }

    template <typename T>
    T* find(const U::TCHAR* path) { return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path); }

    U::UClass* find_hashed_class(const U::TCHAR* path)
    {
        return U::Cast<U::UClass>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    template <typename T>
    T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool is_false(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(owner, name);
        return property && !property->GetPropertyValueInContainer(owner);
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, U::UClass* type) { return type && live(object) && object->GetClassPrivate() == type; }
    Address address(U::UObject* object) { return reinterpret_cast<Address>(object); }

    U::FObjectProperty* object_inner(U::FArrayProperty* property)
    {
        return property ? U::CastField<U::FObjectProperty>(property->GetInner()) : nullptr;
    }

    struct RosterFields
    {
        struct Property
        {
            // All keys are static field-name literals. Separate call sites
            // can have distinct addresses for a name that spells the same.
            const U::TCHAR* name{};
            U::FProperty* field{};
        };

        struct ClassFields
        {
            U::FWeakObjectPtr lifetime;
            U::UClass* type{};
            std::array<Property, 8> properties{};
        };

        // One synchronous regeneration call can run several stock steps.
        // Reuse their reflected fields while the declaring classes stay live.
        std::array<ClassFields, 8> classes{};
        U::FWeakObjectPtr local_type, remote_type;

        explicit RosterFields(bool hash_only = false)
            : local_type{(hash_only ? find_hashed_class : find<U::UClass>)(STR("/Script/Engine.LocalPlayer"))},
              remote_type{(hash_only ? find_hashed_class : find<U::UClass>)(STR("/Script/Engine.NetConnection"))}
        {}

        void discard_unloaded_classes()
        {
            for (auto& fields : classes)
                if (fields.type && fields.lifetime.Get() != fields.type) fields = {};
        }

        template <typename T>
        T* get(U::UObject* owner, const U::TCHAR* name)
        {
            if (!owner) return nullptr;
            auto* type = owner->GetClassPrivate();
            ClassFields* available{};
            for (auto& fields : classes)
            {
                if (!fields.type)
                {
                    if (!available) available = &fields;
                    continue;
                }
                if (fields.type == type)
                {
                    available = &fields;
                    break;
                }
            }
            if (!available) return field<T>(owner, name);
            if (!available->type)
            {
                available->type = type;
                available->lifetime = type;
            }
            for (auto& candidate : available->properties)
            {
                if (candidate.name == name) return U::CastField<T>(candidate.field);
                if (!candidate.name)
                {
                    auto* property = field<T>(owner, name);
                    candidate = {name, property};
                    return property;
                }
            }
            return field<T>(owner, name);
        }

        U::UObject* object(U::UObject* owner, const U::TCHAR* name)
        {
            auto* property = get<U::FObjectProperty>(owner, name);
            return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
        }

        bool authority(U::UObject* actor, U::UWorld* world)
        {
            if (!live(actor)) return false;
            auto* role = get<U::FByteProperty>(actor, STR("Role"));
            auto* destroying = get<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
            return role && role->GetPropertyValueInContainer(actor) == 3 && destroying &&
                !destroying->GetPropertyValueInContainer(actor) && static_cast<U::AActor*>(actor)->GetWorld() == world;
        }
    };

    struct BindingIdentity
    {
        RC::StringType pawn_name, controller_name, connection_name;
        Address world{}, owner{}, host{}, host_controller{}, controller{}, driver{}, connection{};
    };

    struct Scope
    {
        U::FWeakObjectPtr pawn, save, stock, world, instance, controller, driver, connection;

        bool current(RosterFields& fields, const BindingIdentity* expected = nullptr) const
        {
            fields.discard_unloaded_classes();
            auto* player = pawn.Get();
            auto* detached = save.Get();
            auto* canonical = stock.Get();
            auto* current_world = U::Cast<U::UWorld>(world.Get());
            auto* game = instance.Get();
            auto* control = controller.Get();
            auto* net = driver.Get();
            auto* remote = connection.Get();
            if (!live(current_world) || !fields.authority(player, current_world) || !fields.authority(control, current_world) ||
                !live(detached) || !live(canonical) || detached == canonical || !live(game) || !live(net) || !live(remote) ||
                fields.object(player, STR("Save")) != detached || fields.object(player, STR("Controller")) != control ||
                fields.object(player, STR("As Game Instance FP")) != game || fields.object(control, STR("Pawn")) != player ||
                fields.object(control, STR("Player")) != remote || fields.object(current_world, STR("OwningGameInstance")) != game ||
                fields.object(game, STR("SaveSlot_Ref")) != canonical || fields.object(current_world, STR("NetDriver")) != net ||
                fields.object(net, STR("World")) != current_world || fields.object(remote, STR("Driver")) != net ||
                fields.object(remote, STR("OwningActor")) != control || fields.object(remote, STR("PlayerController")) != control)
                return false;

            auto* server = fields.get<U::FObjectProperty>(net, STR("ServerConnection"));
            if (!server || server->GetObjectPropertyValue(server->ContainerPtrToValuePtr<void>(net))) return false;

            auto* local = fields.get<U::FArrayProperty>(game, STR("LocalPlayers"));
            auto* clients = fields.get<U::FArrayProperty>(net, STR("ClientConnections"));
            auto* local_entry = object_inner(local);
            auto* client_entry = object_inner(clients);
            auto* local_class = static_cast<U::UClass*>(fields.local_type.Get());
            auto* remote_class = static_cast<U::UClass*>(fields.remote_type.Get());
            if (!local_entry || !client_entry || !local_class || !remote_class || !remote->IsA(remote_class))
                return false;

            U::FScriptArrayHelper locals(local, local->ContainerPtrToValuePtr<void>(game));
            if (locals.Num() != 1) return false;
            auto* local_player = local_entry->GetObjectPropertyValue(locals.GetRawPtr());
            if (!live(local_player) || !local_player->IsA(local_class)) return false;
            auto* host_controller = fields.object(local_player, STR("PlayerController"));
            if (!exact(host_controller, control->GetClassPrivate()) || !fields.authority(host_controller, current_world) ||
                fields.object(host_controller, STR("Player")) != local_player)
                return false;
            auto* host_pawn = fields.object(host_controller, STR("Pawn"));
            if (!exact(host_pawn, player->GetClassPrivate()) || !fields.authority(host_pawn, current_world) ||
                fields.object(host_pawn, STR("Controller")) != host_controller || fields.object(host_pawn, STR("Save")) != canonical)
                return false;

            if (expected)
            {
                if (address(current_world) != expected->world || address(game) != expected->owner ||
                    address(host_pawn) != expected->host || address(host_controller) != expected->host_controller ||
                    address(control) != expected->controller || address(net) != expected->driver ||
                    address(remote) != expected->connection || player->GetFullName() != expected->pawn_name ||
                    control->GetFullName() != expected->controller_name || remote->GetFullName() != expected->connection_name)
                    return false;
                if (auto* property = control->GetPropertyByNameInChain(STR("NetConnection")))
                {
                    auto* net_connection = U::CastField<U::FObjectProperty>(property);
                    if (!net_connection || net_connection->GetArrayDim() != 1) return false;
                    auto* controller_connection = net_connection->GetObjectPropertyValue(
                        net_connection->ContainerPtrToValuePtr<void>(control));
                    if (controller_connection && controller_connection != remote) return false;
                }
            }

            U::FScriptArrayHelper remotes(clients, clients->ContainerPtrToValuePtr<void>(net));
            if (remotes.Num() < 1 || remotes.Num() > max_guests) return false;
            std::array<U::UObject*, max_guests> seen{};
            bool found = false;
            for (int index = 0; index < remotes.Num(); ++index)
            {
                auto* client = client_entry->GetObjectPropertyValue(remotes.GetRawPtr(index));
                if (!live(client) || !client->IsA(remote_class) || std::ranges::find(seen, client) != seen.end())
                    return false;
                seen[static_cast<std::size_t>(index)] = client;
                if (client == remote)
                {
                    found = true;
                    continue;
                }
                if (expected && client->GetFullName() == expected->connection_name) return false;
                auto* other_controller = fields.object(client, STR("PlayerController"));
                if (!other_controller) continue;
                if (!live(other_controller)) return false;
                auto* other_pawn = fields.object(other_controller, STR("Pawn"));
                if (other_pawn && (!live(other_pawn) || fields.object(other_pawn, STR("Save")) == detached)) return false;
            }
            return found;
        }

        bool bind_player(U::UObject* player, Address detached, Address canonical, RosterFields& fields,
                         const BindingIdentity* expected = nullptr)
        {
            const auto find_class = expected ? find_hashed_class : find<U::UClass>;
            auto* save_class = find_class(save_path);
            auto* instance_class = find_class(instance_path);
            auto* controller_class = find_class(controller_path);
            if (!exact(player, find_class(pawn_path)) || !save_class || !instance_class || !controller_class) return false;
            auto* actual_world = static_cast<U::AActor*>(player)->GetWorld();
            auto* game = object(actual_world, STR("OwningGameInstance"));
            auto* control = object(player, STR("Controller"));
            auto* actual_save = object(player, STR("Save"));
            auto* canonical_save = object(game, STR("SaveSlot_Ref"));
            if (!exact(actual_save, save_class) || !exact(canonical_save, save_class) || !exact(game, instance_class) ||
                !exact(control, controller_class) || address(actual_save) != detached || address(canonical_save) != canonical)
                return false;
            pawn = player;
            save = actual_save;
            stock = canonical_save;
            world = actual_world;
            instance = game;
            controller = control;
            driver = object(actual_world, STR("NetDriver"));
            connection = object(control, STR("Player"));
            return current(fields, expected);
        }

        bool bind(Address requested, Address detached, Address canonical, RosterFields& fields)
        {
            U::UObject* player{};
            U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
                if (address(candidate) != requested) return RC::LoopAction::Continue;
                player = candidate;
                return RC::LoopAction::Break;
            });
            return bind_player(player, detached, canonical, fields);
        }
    };

    int certify_detached_save(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() || lua.get_stack_size() != 13)
            return 0;
        for (int index = 1; index <= 3; ++index)
            if (!lua.is_string(index)) return 0;
        for (int index = 4; index <= 13; ++index)
            if (!lua.is_integer(index)) return 0;

        constexpr std::string_view pawn_prefix = "Player_FP_C ";
        const auto pawn_name = lua.get_string();
        if (!pawn_name.starts_with(pawn_prefix) || !pawn_name.substr(pawn_prefix.size()).starts_with("/Game/") ||
            pawn_name.size() > 512 || pawn_name.find_first_of("\r\n\t\0", 0, 4) != std::string_view::npos) return 0;
        BindingIdentity expected;
        expected.pawn_name = RC::to_generic_string(pawn_name);
        expected.controller_name = RC::to_generic_string(lua.get_string());
        expected.connection_name = RC::to_generic_string(lua.get_string());
        const auto pawn = static_cast<Address>(lua.get_integer());
        const auto detached = static_cast<Address>(lua.get_integer());
        const auto stock = static_cast<Address>(lua.get_integer());
        for (auto* member : {&expected.world, &expected.owner, &expected.host, &expected.host_controller,
                             &expected.controller, &expected.driver, &expected.connection})
            *member = static_cast<Address>(lua.get_integer());

        // A travel-time miss falls back to the existing Lua checks. Do not walk the object array.
        auto* player = U::FUObjectHashTables::StaticFindObjectByPath(nullptr,
            expected.pawn_name.c_str() + pawn_prefix.size(), false, true);
        if (!player || address(player) != pawn) return 0;

        static RosterFields fields{true};
        if (!Scope{}.bind_player(player, detached, stock, fields, &expected)) return 0;
        lua.set_bool(true);
        return 1;
    }

    struct ClockParams
    {
        U::UObject* context;
        double result;
    };

    double world_seconds(U::UObject* world)
    {
        auto* function = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:GetTimeSeconds"));
        auto* defaults = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* input = field<U::FObjectProperty>(function, STR("WorldContextObject"));
        auto* output = function ? U::CastField<U::FDoubleProperty>(function->GetReturnProperty()) : nullptr;
        constexpr auto flags = static_cast<U::EFunctionFlags>(U::FUNC_Native | U::FUNC_Static);
        if (!defaults || !function || !input || !output || !function->HasAllFunctionFlags(flags) ||
            function->GetOuterPrivate() != defaults->GetClassPrivate() || function->GetNumParms() != 2 ||
            function->GetParmsSize() != sizeof(ClockParams) || input->GetOffset_Internal() != offsetof(ClockParams, context) ||
            output->GetOffset_Internal() != offsetof(ClockParams, result)) return -1.0;
        ClockParams params{world, -1.0};
        defaults->ProcessEvent(function, &params);
        return params.result;
    }

    struct Passives
    {
        U::FName regen{STR("RegenBoost"), U::FNAME_Find};
        U::FName hunger{STR("Hunger"), U::FNAME_Find};
        U::FName attuned{STR("AttunedMadness"), U::FNAME_Find};
        int regen_count{}, hunger_count{};
        bool attuned_present{};

        void add(const U::FName& name)
        {
            regen_count += name == regen;
            hunger_count += name == hunger;
            attuned_present |= name == attuned;
        }

        bool own_traits(U::UObject* save)
        {
            auto* type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct"));
            auto* character = field<U::FStructProperty>(save, STR("Character"));
            auto* effects = field<U::FArrayProperty>(type, STR("PermanentEffects_42_E298D351429CF6DCAE0911A4D1EEDB00"));
            auto* name = effects ? U::CastField<U::FNameProperty>(effects->GetInner()) : nullptr;
            if (!type || !character || character->GetStruct().Get() != type || !name ||
                name->GetArrayDim() != 1 || name->GetOffset_Internal() != 0 || regen.IsNone() || hunger.IsNone() || attuned.IsNone())
                return false;
            U::FScriptArrayHelper permanent(effects, effects->ContainerPtrToValuePtr<void>(character->ContainerPtrToValuePtr<void>(save)));
            if (permanent.Num() < 0 || permanent.Num() > max_effects) return false;
            for (int i = 0; i < permanent.Num(); ++i) add(name->GetPropertyValue(permanent.GetRawPtr(i)));

            auto* temporary = field<U::FMapProperty>(save, STR("PlayerTempEffects"));
            auto* key = temporary ? U::CastField<U::FNameProperty>(temporary->GetKeyProp()) : nullptr;
            auto* value = temporary ? U::CastField<U::FStructProperty>(temporary->GetValueProp()) : nullptr;
            auto* timespan = find<U::UScriptStruct>(STR("/Script/CoreUObject.Timespan"));
            if (!key || key->GetSize() != sizeof(U::FName) || key->GetOffset_Internal() != 0 ||
                !value || !timespan || value->GetStruct().Get() != timespan) return false;
            const auto layout = U::FScriptMap::GetScriptLayout(
                key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
            if (value->GetOffset_Internal() != layout.ValueOffset) return false;
            const auto* map = temporary->ContainerPtrToValuePtr<U::FScriptMap>(save);
            const int extent = map->GetMaxIndex();
            if (map->Num() < 0 || map->Num() > extent || extent > max_effects) return false;
            for (int i = 0; i < extent; ++i)
            {
                if (!map->IsValidIndex(i)) continue;
                const auto* entry = map->GetData(i, layout);
                if (!entry) return false;
                add(key->GetPropertyValue(entry));
            }
            return !attuned_present;
        }

        bool gear_has_no_relevant_effect(U::UObject* save) const
        {
            auto* type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct"));
            auto* base = find<U::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
            auto* cls = field<U::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
            if (!type || !base || !cls || cls->GetMetaClass().Get() != base) return false;
            const auto safe_row = [&](const void* row) {
                auto* entry = cls->GetObjectPropertyValue(cls->ContainerPtrToValuePtr<void>(row));
                if (!entry) return true;
                auto* item = U::Cast<U::UClass>(entry);
                if (!live(item) || !item->IsChildOf(base)) return false;
                auto* defaults = item->GetClassDefaultObject().Get();
                auto* property = field<U::FArrayProperty>(defaults, STR("PassiveEffects"));
                auto* effect = property ? U::CastField<U::FStrProperty>(property->GetInner()) : nullptr;
                if (!defaults || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) || defaults->GetClassPrivate() != item ||
                    !effect || effect->GetArrayDim() != 1 || effect->GetOffset_Internal() != 0) return false;
                U::FScriptArrayHelper names(property, property->ContainerPtrToValuePtr<void>(defaults));
                if (names.Num() < 0 || names.Num() > max_effects) return false;
                for (int i = 0; i < names.Num(); ++i)
                {
                    const auto& text = effect->GetPropertyValue(names.GetRawPtr(i));
                    if (text.Len() < 0 || text.Len() > 256) return false;
                    if (text.IsEmpty()) continue;
                    const U::FName name{*text, U::FNAME_Find};
                    if (name == regen || name == hunger || name == attuned) return false;
                }
                return true;
            };
            const auto exact_row = [&](U::FStructProperty* property) {
                return property && property->GetStruct().Get() == type;
            };
            // Inspect all four stores. Refusing matching CDO effects even in dormant Backpack rows avoids
            // assuming the stock backpack-category predicate for newly supported gear.
            for (auto* part : {STR("PlayerBackpack"), STR("PlayerEquipment")})
            {
                auto* property = field<U::FArrayProperty>(save, part);
                if (!property || !exact_row(U::CastField<U::FStructProperty>(property->GetInner()))) return false;
                U::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
                if (rows.Num() < 0 || rows.Num() > 4096) return false;
                for (int i = 0; i < rows.Num(); ++i) if (!safe_row(rows.GetRawPtr(i))) return false;
            }
            for (auto* part : {STR("PlayerArmor"), STR("PlayerHelmet")})
            {
                auto* property = field<U::FStructProperty>(save, part);
                if (!exact_row(property) || !safe_row(property->ContainerPtrToValuePtr<void>(save))) return false;
            }
            return true;
        }
    };

    struct Vitals
    {
        double hp{}, ceiling{}, food{}, stim{}, rads{};

        bool finite() const
        {
            return std::isfinite(hp) && std::isfinite(ceiling) && std::isfinite(food) &&
                std::isfinite(stim) && std::isfinite(rads);
        }

        bool operator==(const Vitals&) const = default;
    };

    struct Snapshot
    {
        Vitals vitals{};
        double delay{}, rate{};

        bool operator==(const Snapshot&) const = default;
    };

    struct Health
    {
        U::UObject* pawn{};
        U::UObject* save{};
        U::UObject* stock{};
        U::UFunction* function{};
        U::FDoubleProperty *hp{}, *ceiling{}, *food{}, *stim{}, *rads{}, *maximum{}, *delay{}, *rate{}, *delta{}, *boost{};
        U::FIntProperty* hunger{};
        U::FFloatProperty* dilation{};

        bool bind(const Scope& scope)
        {
            pawn = scope.pawn.Get();
            save = scope.save.Get();
            stock = scope.stock.Get();
            hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
            ceiling = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
            food = field<U::FDoubleProperty>(save, STR("PlayerFood"));
            stim = field<U::FDoubleProperty>(save, STR("PlayerStim"));
            rads = field<U::FDoubleProperty>(save, STR("PlayerRads"));
            maximum = field<U::FDoubleProperty>(pawn, STR("MaxHealth"));
            delay = field<U::FDoubleProperty>(pawn, STR("Regen_Delay"));
            rate = field<U::FDoubleProperty>(pawn, STR("RegenRate"));
            delta = field<U::FDoubleProperty>(pawn, STR("DeltaT"));
            boost = field<U::FDoubleProperty>(pawn, STR("Stimmed_RegenBoost"));
            hunger = field<U::FIntProperty>(pawn, STR("HungerStack"));
            dilation = field<U::FFloatProperty>(pawn, STR("CustomTimeDilation"));
            function = find<U::UFunction>(regen_path);
            return hp && ceiling && food && stim && rads && maximum && delay && rate && delta && boost && hunger && dilation &&
                function && function->GetOuterPrivate() == pawn->GetClassPrivate() && function->GetNumParms() == 0 &&
                function->GetParmsSize() == 0 && !function->GetReturnProperty() &&
                !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static);
        }

        Vitals read(U::UObject* owner) const
        {
            return {hp->GetPropertyValueInContainer(owner), ceiling->GetPropertyValueInContainer(owner),
                food->GetPropertyValueInContainer(owner), stim->GetPropertyValueInContainer(owner),
                rads->GetPropertyValueInContainer(owner)};
        }

        Snapshot snapshot() const { return {read(save), delay->GetPropertyValueInContainer(pawn), rate->GetPropertyValueInContainer(pawn)}; }

        void restore(const Snapshot& before) const
        {
            hp->SetPropertyValueInContainer(save, before.vitals.hp);
            food->SetPropertyValueInContainer(save, before.vitals.food);
            stim->SetPropertyValueInContainer(save, before.vitals.stim);
            delay->SetPropertyValueInContainer(pawn, before.delay);
            rate->SetPropertyValueInContainer(pawn, before.rate);
        }

        struct TemporaryInputs
        {
            const Health& health;
            U::FWeakObjectPtr pawn{health.pawn};
            double previous_delta = health.delta->GetPropertyValueInContainer(health.pawn);
            double previous_boost = health.boost->GetPropertyValueInContainer(health.pawn);
            int previous_hunger = health.hunger->GetPropertyValueInContainer(health.pawn);

            ~TemporaryInputs()
            {
                if (pawn.Get() != health.pawn) return;
                health.delta->SetPropertyValueInContainer(health.pawn, previous_delta);
                health.boost->SetPropertyValueInContainer(health.pawn, previous_boost);
                health.hunger->SetPropertyValueInContainer(health.pawn, previous_hunger);
            }
        };

        void step(double seconds, double regen_boost, int hunger_stack) const
        {
            // Both fields normally come from the canonical GI passive cache. Only the pawn's temporary
            // inputs are overridden with its detached Save's effects, and no callback or latent work is used.
            TemporaryInputs restore_inputs{*this};
            delta->SetPropertyValueInContainer(pawn, seconds);
            boost->SetPropertyValueInContainer(pawn, regen_boost);
            hunger->SetPropertyValueInContainer(pawn, hunger_stack);
            pawn->ProcessEvent(function, nullptr);
        }
    };

    bool approximately(double actual, double wanted)
    {
        return std::isfinite(actual) && std::abs(actual - wanted) <= 1e-7;
    }

    bool prove_step(const Snapshot& before, const Snapshot& after, double seconds, double boost)
    {
        const auto& start = before.vitals;
        const auto& end = after.vitals;
        if (!end.finite() || end.ceiling != start.ceiling || end.rads != start.rads ||
            !approximately(end.stim, std::max(0.0, start.stim - seconds * 0.1))) return false;
        if (before.delay > 0.0)
            return end.hp == start.hp && end.food == start.food && after.rate == before.rate &&
                approximately(after.delay, before.delay - seconds);

        const double rate = std::clamp(start.food / 100.0, 0.0, 1.0) * 2.0 + start.stim;
        const double next_hp = std::min(start.hp + seconds * (rate * boost), start.ceiling);
        return approximately(end.hp, next_hp) && approximately(after.rate, rate) && after.delay == before.delay &&
            end.food <= start.food && end.food >= std::max(0.0, start.food - 0.004) - 1e-7;
    }

    int sample_stock_inputs(const Lua& lua)
    {
        namespace census = silverfish::session_observation;
        namespace saves = silverfish::native_save_scope;
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || !stock_input_fixture() || lua_gettop(stack) != 2 ||
            !luaL_testudata(stack, 1, "UWorld") || !lua_isboolean(stack, 2)) return 0;
        const bool guest = lua_toboolean(stack, 2);
        lua_getfield(stack, 1, "IsValid");
        if (!lua_iscfunction(stack, -1)) return 0;
        lua_pushvalue(stack, 1);
        if (lua_pcall(stack, 1, 1, 0) != LUA_OK || !lua_toboolean(stack, -1)) return 0;
        lua_pop(stack, 1);
        auto* world = lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object();
        const auto id = saves::selected_id();
        if (id.empty()) return 0;
        const auto current = census::observe(world, guest ? census::Seat::guest : census::Seat::host,
            census::world_package(world), true);
        if (!current || current->pawns.empty()) return 0;
        const auto& local = current->pawns.front();
        auto* save = local.save;
        if (!save || object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != save ||
            (guest && !saves::prepared_guest_matches(world, id, save))) return 0;

        auto* boost = field<U::FDoubleProperty>(local.actor, STR("Stimmed_RegenBoost"));
        auto* hunger = field<U::FIntProperty>(local.actor, STR("HungerStack"));
        auto* delta = field<U::FDoubleProperty>(local.actor, STR("DeltaT"));
        if (!boost || !hunger || !delta) return 0;
        const auto stock_boost = boost->GetPropertyValueInContainer(local.actor);
        const auto stock_hunger = hunger->GetPropertyValueInContainer(local.actor);
        const auto stock_delta = delta->GetPropertyValueInContainer(local.actor);
        std::int32_t regen_count{}, hunger_count{}, attuned_count{}, amplification{};
        using silverfish::native_enemy_loot::count_save_passive;
        if (!std::isfinite(stock_boost) || !std::isfinite(stock_delta) ||
            !count_save_passive(save, U::FName{STR("RegenBoost"), U::FNAME_Find}, regen_count) ||
            !count_save_passive(save, U::FName{STR("Hunger"), U::FNAME_Find}, hunger_count) ||
            !count_save_passive(save, U::FName{STR("AttunedMadness"), U::FNAME_Find}, attuned_count) ||
            !silverfish::native_guest_sickness::read_passive_amplification(save, amplification)) return 0;

        lua_createtable(stack, 0, 8);
        lua.set_string(local.name);
        lua_setfield(stack, -2, "pawn");
        const auto number = [&](const char* key, double value) {
            lua_pushnumber(stack, value);
            lua_setfield(stack, -2, key);
        };
        const auto integer = [&](const char* key, int value) {
            lua_pushinteger(stack, value);
            lua_setfield(stack, -2, key);
        };
        number("boost", stock_boost);
        integer("hunger", stock_hunger);
        number("delta", stock_delta);
        integer("regen_count", regen_count);
        integer("hunger_count", hunger_count);
        integer("attuned_count", attuned_count);
        integer("amplification", amplification);
        return 1;
    }

    struct Entry
    {
        Address requested{};
        Scope scope;
        double last{-1.0}, total{}, radiation_due{-1.0};
        std::int64_t pulses{};
        bool blocked{};
    };

    std::array<Entry, max_guests> entries{};

    Entry* qualify(Address requested, Address save, Address canonical, RosterFields& fields)
    {
        Entry* available{};
        for (auto& entry : entries)
        {
            if (entry.requested == requested && address(entry.scope.pawn.Get()) == requested &&
                address(entry.scope.save.Get()) == save && address(entry.scope.stock.Get()) == canonical)
            {
                if (entry.scope.current(fields)) return &entry;
                entry.last = -1.0;
                return nullptr;
            }
            if (entry.requested == requested || !entry.scope.pawn.Get() || !entry.scope.world.Get())
            {
                entry = {};
                available = &entry;
            }
        }
        if (!available || !available->scope.bind(requested, save, canonical, fields)) return nullptr;
        available->requested = requested;
        return available;
    }

    int reply(const Lua& lua, std::string_view status)
    {
        lua.set_string(status);
        return 1;
    }

    int reply(const Lua& lua, std::string_view status, const Entry& entry, const Snapshot& before,
              const Snapshot& after, double seconds)
    {
        reply(lua, status);
        lua.set_integer(entry.pulses);
        lua.set_number(entry.total);
        lua.set_number(seconds);
        lua.set_number(before.vitals.hp);
        lua.set_number(after.vitals.hp);
        lua.set_number(after.vitals.ceiling);
        lua.set_number(before.delay);
        lua.set_number(after.delay);
        lua.set_number(before.vitals.food);
        lua.set_number(after.vitals.food);
        lua.set_number(before.vitals.stim);
        lua.set_number(after.vitals.stim);
        return 13;
    }

    void pulse_radiation(Entry& entry, U::UObject* pawn, double now)
    {
        auto* save = entry.scope.save.Get();
        auto* rads = field<U::FDoubleProperty>(save, STR("PlayerRads"));
        const auto dose = rads ? rads->GetPropertyValueInContainer(save) : 0.0;
        if (!std::isfinite(dose) || dose <= 0.0)
        {
            entry.radiation_due = -1.0;
            return;
        }
        // Stock schedules RadDamage after a one-second latent delay. The host's remote pawn has no tick.
        if (entry.radiation_due < 0.0 || entry.radiation_due > now + 1.0)
            entry.radiation_due = now + 1.0;
        if (now < entry.radiation_due) return;
        entry.radiation_due = now + 1.0;

        auto* damage = find<U::UFunction>(radiation_path);
        if (!damage || damage->GetOuterPrivate() != pawn->GetClassPrivate() || damage->GetNumParms() ||
            damage->GetReturnProperty() || damage->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        pawn->ProcessEvent(damage, nullptr);
    }

    int pulse(const Lua& lua)
    {
        if (!enabled() || !U::IsInGameThreadRaw() || lua.get_stack_size() != 3 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3))
            return reply(lua, "refused_scope");
        const auto requested = lua.get_integer();
        const auto save = lua.get_integer();
        const auto canonical = lua.get_integer();
        if (requested <= 0 || save <= 0 || canonical <= 0 || save == canonical) return reply(lua, "refused_identity");
        RosterFields fields;
        auto* entry = qualify(requested, save, canonical, fields);
        if (!entry) return reply(lua, "refused_exact_detached_save");
        if (entry->blocked) return reply(lua, "refused_unverified_prior_pulse");

        const auto now = world_seconds(entry->scope.world.Get());
        const auto prior = entry->last;
        entry->last = std::isfinite(now) && now >= 0.0 ? now : -1.0;
        if (entry->last < 0.0) return reply(lua, "refused_world_clock");

        auto* pawn = entry->scope.pawn.Get();
        if (!pawn || static_cast<U::AActor*>(pawn)->IsActorTickEnabled() || !is_false(pawn, STR("Dead")))
        {
            entry->last = -1.0;
            entry->radiation_due = -1.0;
            return reply(lua, "paused_pawn_gate");
        }
        pulse_radiation(*entry, pawn, now);
        if (entry->scope.pawn.Get() != pawn || !is_false(pawn, STR("Dead")) || !is_false(pawn, STR("IsWeaponBlocked")) ||
            !is_false(pawn, STR("UsingItem")))
        {
            entry->last = -1.0;
            return reply(lua, "paused_pawn_gate");
        }
        Health health;
        if (!health.bind(entry->scope)) return reply(lua, "refused_health_schema");
        const auto before = health.snapshot();
        const auto host = health.read(health.stock);
        const auto maximum = health.maximum->GetPropertyValueInContainer(pawn);
        const double dilation = health.dilation->GetPropertyValueInContainer(pawn);
        const auto& initial = before.vitals;
        if (!initial.finite() || !host.finite() || !std::isfinite(maximum) || !std::isfinite(before.delay) ||
            !std::isfinite(before.rate) || !std::isfinite(dilation) || dilation < 0.0 ||
            initial.hp <= 1.0 || initial.ceiling > maximum || initial.hp > initial.ceiling ||
            initial.food < 0.0 || initial.food > 200.0 || initial.stim < 0.0 || initial.rads < 0.0)
        {
            entry->last = -1.0;
            return reply(lua, "paused_vitals");
        }

        const double elapsed = now - prior;
        const double seconds = elapsed * dilation;
        Passives owned;
        if (!owned.own_traits(health.save) || !owned.gear_has_no_relevant_effect(health.save))
        {
            entry->last = -1.0;
            return reply(lua, "refused_unqualified_passives");
        }
        if (prior < 0.0 || elapsed < 0.0 || elapsed > max_gap || seconds > max_gap)
            return reply(lua, "anchored", *entry, before, before, 0.0);
        if (seconds <= 0.0) return reply(lua, "paused_game_clock", *entry, before, before, 0.0);

        const double boost = 1.0 + owned.regen_count * 0.3;
        const int steps = static_cast<int>(std::ceil(seconds / max_step));
        const double step = seconds / steps;
        auto previous = before;
        for (int i = 0; i < steps; ++i)
        {
            health.step(step, boost, owned.hunger_count);
            const bool exact_scope = entry->scope.current(fields);
            const bool host_unchanged = exact_scope && health.read(health.stock) == host;
            if (host_unchanged && health.maximum->GetPropertyValueInContainer(pawn) == maximum)
            {
                const auto after = health.snapshot();
                if (prove_step(previous, after, step, boost))
                {
                    previous = after;
                    continue;
                }
            }
            entry->blocked = true;
            if (exact_scope) health.restore(before);
            return reply(lua, host_unchanged && health.snapshot() == before
                ? "rolled_back_readback" : "mutation_unverified_readback");
        }

        entry->total += seconds;
        ++entry->pulses;
        return reply(lua, "applied", *entry, before, previous, seconds);
    }

    int clear(const Lua& lua)
    {
        if (!enabled() || !U::IsInGameThreadRaw() || lua.get_stack_size() > 1 ||
            (lua.get_stack_size() == 1 && !lua.is_integer(1))) return 0;
        if (lua.get_stack_size() == 0) entries = {};
        else
        {
            const auto requested = lua.get_integer();
            if (requested > 0)
            {
                for (auto& entry : entries)
                    if (entry.requested == static_cast<Address>(requested)) entry = {};
            }
        }
        return 0;
    }
}

bool silverfish::native_guest_regen::qualifies_detached_guest(RC::Unreal::UObject* pawn, RC::Unreal::UObject* detached,
                                                             RC::Unreal::UObject* stock)
{
    if (!U::IsInGameThreadRaw()) return false;
    RosterFields fields;
    return Scope{}.bind_player(pawn, address(detached), address(stock), fields);
}

void silverfish::native_guest_regen::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    if (opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE"))
        lua.register_function("SilverfishCertifyNativeDetachedSave", certify_detached_save);
    if (stock_input_fixture())
        lua.register_function("SilverfishReadStockRegenerationInputs", sample_stock_inputs);
    if (!enabled()) return;
    lua.register_function("SilverfishPulseNativeGuestRegen", pulse);
    lua.register_function("SilverfishClearNativeGuestRegen", clear);
}
