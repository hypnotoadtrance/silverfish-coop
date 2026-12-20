#include "shared_loot.hpp"
#include "content_paths.hpp"
#include "authored_pickup.hpp"
#include "authored_loot_registry.hpp"
#include "authored_loot_presentation.hpp"
#include "loot_crate_input.hpp"
#include "electronic_locker.hpp"
#include "enemy_loot.hpp"
#include "guest_join.hpp"
#include "host_resume.hpp"
#include "loot_escrow.hpp"
#include "resident_wallet.hpp"
#include "loaded_object.hpp"
#include "interaction_input.hpp"
#include "session_observation.hpp"
#include "stock_actor_reference.hpp"
#include "stock_door.hpp"
#include "stock_prop_motion.hpp"
#include "stock_temporary_activations.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace silverfish::shared_loot
{
    // A discovered identity includes the stock family, exact Blueprint class,
    // and the parent map plus streamed level or authored actor path.
    static constexpr std::size_t max_container_identity = 896;

    static const authored_loot::Profile* known_authored_profile(RC::Unreal::UObject* crate,
        std::basic_string_view<RC::Unreal::TCHAR> path);
    static RC::Unreal::UWorld* checked_crate_world(RC::Unreal::UObject* crate, const authored_loot::Profile* profile,
        RC::Unreal::UWorld* expected_world, std::string_view* failure = nullptr);
    static bool check_crate_settings(RC::Unreal::UObject* crate, const authored_loot::Profile* profile,
        std::string_view* reason = nullptr);
    static bool check_crate_spawners(RC::Unreal::UObject* crate, const authored_loot::Profile* profile,
        RC::Unreal::UObject* instance, ContainerActors& spawners, std::string_view* reason = nullptr);
    static std::string resident_container_name(RC::Unreal::UObject*, const authored_loot::Profile&);
    static void remember_resident_placement(RC::Unreal::UWorld*, RC::Unreal::AActor*,
        const authored_loot::Profile&, std::string_view name);
    static RC::Unreal::UObject* find_runtime_container(RC::Unreal::UWorld*, std::string_view);
    static const authored_loot::Profile* resident_runtime_profile(RC::Unreal::UObject*);
    static bool restore_detached_crate_roll(RC::Unreal::UWorld*, RC::Unreal::UObject*, std::string_view);
    namespace
    {
        RC::Unreal::UWorld* crate_level_world(RC::Unreal::AActor*);
        const authored_loot::StockClass* container_family(RC::Unreal::UClass* type, bool placed = false);
    }
    static RC::Unreal::UWorld* stock_prop_container_world(RC::Unreal::UObject* spawner,
        RC::Unreal::FFrame& graph);
}

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Address = std::uintptr_t;
    using silverfish::shared_loot::ContainerActors;
    using silverfish::shared_loot::max_container_slots;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto parent_class =
        STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C");
    constexpr auto child_class = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C");
    constexpr auto prop_class = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_class = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto weapon_class = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C");
    constexpr auto replenish_enum = STR("/Game/Classes/Libraries/Enums_Lib/RespawnSetting_Enum.RespawnSetting_Enum");
    constexpr auto karma_path =
        STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:AffectKarma");
    constexpr auto spawn_path = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C:SpawnLoot");
    constexpr auto spawn_object_path = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C:SpawnObject");
    constexpr auto roll_path = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C:RollKarma");
    constexpr auto decide_path = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C:DecideObject");
    constexpr auto table_path = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C:RollTable");
    constexpr auto passive_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:FindPassiveEffect");
    constexpr auto items_library = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.Default__FL_Items_C");
    constexpr auto find_key_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.FL_Items_C:FindItem_InBackPack");
    constexpr auto box_collision_path = STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled");
    constexpr auto character_type_path =
        STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct");
    constexpr auto permanent_effects_name = STR("PermanentEffects_42_E298D351429CF6DCAE0911A4D1EEDB00");
    constexpr int max_clients = 4;
    constexpr int max_effects = 256;

    using silverfish::loaded_objects::find;

    template <typename T>
    T* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* prop = object ? Unreal::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return prop && prop->GetArrayDim() == 1 ? prop : nullptr;
    }

    template <typename T>
    T* argument(Unreal::UFunction* fn, const Unreal::TCHAR* name, bool output, std::size_t offset)
    {
        auto* prop = field<T>(fn, name);
        return prop && prop->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
               prop->HasAnyPropertyFlags(Unreal::CPF_OutParm) == output &&
               !prop->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) &&
               prop->GetOffset_Internal() == static_cast<int>(offset) ? prop : nullptr;
    }

    Unreal::UObject* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* prop = field<Unreal::FObjectProperty>(object, name);
        return prop ? prop->GetObjectPropertyValue(prop->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool read_bool(Unreal::UObject* object, const Unreal::TCHAR* name, bool expected)
    {
        auto* prop = field<Unreal::FBoolProperty>(object, name);
        return prop && prop->GetPropertyValueInContainer(object) == expected;
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool authority(Unreal::UObject* object, Unreal::UWorld* world)
    {
        auto* role = field<Unreal::FByteProperty>(object, STR("Role"));
        return live(object) && role && role->GetPropertyValueInContainer(object) == 3 &&
               read_bool(object, STR("bActorIsBeingDestroyed"), false) &&
               static_cast<Unreal::AActor*>(object)->GetWorld() == world;
    }

    // Placed actors load with a simulated role on the guest, even when stock
    // marks them non-replicated. Only that local copy may run the guest roll.
    bool crate_on_seat(Unreal::UObject* crate, Unreal::UWorld* world, bool guest,
                       const silverfish::authored_loot::Profile* profile)
    {
        if (!live(crate) || !live(world) || !read_bool(crate, STR("bActorIsBeingDestroyed"), false)) return false;
        auto* actor = static_cast<Unreal::AActor*>(crate);
        if (actor->GetLevel() == object_field(world, STR("PersistentLevel")))
        {
            if (actor->GetWorld() != world) return false;
        }
        else if (!silverfish::native_zone::visible_actor_level(actor, world)) return false;
        auto* role = field<Unreal::FByteProperty>(crate, STR("Role"));
        if (guest)
        {
            if (profile && profile->runtime_id) return role && role->GetPropertyValueInContainer(crate) == 1;
            return read_bool(crate, STR("bReplicates"), false);
        }
        return role && role->GetPropertyValueInContainer(crate) == 3;
    }

    Address address(Unreal::UObject* object)
    {
        return reinterpret_cast<Address>(object);
    }

    bool env_flag(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
               size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return env_flag("SILVERFISH_COOP_NATIVE_LOOT");
    }

    bool seeded_fixture_enabled()
    {
        return env_flag("SILVERFISH_COOP_NATIVE_FIXTURES") && env_flag("SILVERFISH_COOP_HEADLESS");
    }

    struct ResidentOpen
    {
        Unreal::UWorld* world;
        Unreal::UObject* crate;
        Unreal::UObject* pawn;
        Unreal::UClass* type;
        const silverfish::authored_loot::Profile* profile;
        silverfish::shared_loot::ResidentOpenPhases* phases;
    };

    struct Context
    {
        Unreal::UWorld* world{};
        Unreal::UObject* crate{};
        Unreal::UObject* pawn{};
        Unreal::UObject* box{};
        Unreal::UObject* controller{};
        Unreal::UObject* player{};
        Unreal::UObject* save{};
        Unreal::UObject* stock{};
        Unreal::UObject* instance{};
        ContainerActors spawners{};
        const silverfish::authored_loot::Profile* profile{};
        bool lucky{};
        bool guarantee_spawn{};
        bool red_lockbox_empty{};
    };

    std::optional<int> crate_replenish_mode(Unreal::UObject* crate)
    {
        auto* mode = field<Unreal::FByteProperty>(crate, STR("Replenish_Mode"));
        auto* type = find<Unreal::UEnum>(replenish_enum);
        if (!mode || !type || mode->GetEnum().Get() != type) return {};
        return mode->GetPropertyValueInContainer(crate);
    }

    using silverfish::stock_activations::TemporaryActivations;

    std::wstring streamed_crate_activation_key(std::string_view map, std::wstring_view path)
    {
        if (!silverfish::world_path::package(map) || path.empty() || path.size() > 512 ||
            path.find_first_of(STR("|\t\r\n")) != path.npos) return {};
        return STR("SFCoopCrate|") + RC::to_wstring(map) + STR("|") + std::wstring{path};
    }

    std::wstring streamed_crate_activation_key(Unreal::UWorld* world, Unreal::AActor* crate)
    {
        if (!live(world) || !live(crate) || !crate->HasAnyFlags(Unreal::RF_WasLoaded)) return {};
        auto* level = crate->GetLevel();
        if (!live(level) || level == object_field(world, STR("PersistentLevel")) || crate->GetOuterPrivate() != level ||
            object_field(level, STR("OwningWorld")) != world) return {};
        return streamed_crate_activation_key(silverfish::session_observation::world_package(world), crate->GetPathName());
    }

    std::string crate_occurrence(const Unreal::FWeakObjectPtr& actor)
    {
        return std::format("{}.{}", actor.ObjectIndex, actor.ObjectSerialNumber);
    }

    struct GuestCrateActivation
    {
        const Context& context;
        Unreal::FWeakObjectPtr crate, world, instance, save, pawn, level;
        TemporaryActivations activations;
        std::wstring key;

        explicit GuestCrateActivation(const Context& open)
            : context(open), crate(open.crate), world(open.world), instance(open.instance),
              save(open.stock), pawn(open.pawn), level(static_cast<Unreal::AActor*>(open.crate)->GetLevel()),
              activations(field<Unreal::FArrayProperty>(open.stock, STR("TempActivations"))) {}

        bool current() const
        {
            return crate.Get() == context.crate && world.Get() == context.world && instance.Get() == context.instance &&
                save.Get() == context.stock && pawn.Get() == context.pawn && context.save == context.stock &&
                level.Get() && static_cast<Unreal::AActor*>(context.crate)->GetLevel() == level.Get() &&
                crate_on_seat(context.crate, context.world, true, context.profile) &&
                static_cast<Unreal::AActor*>(context.pawn)->GetWorld() == context.world &&
                object_field(context.world, STR("OwningGameInstance")) == context.instance &&
                object_field(context.crate, STR("As Game Instance FP")) == context.instance &&
                object_field(context.instance, STR("SaveSlot_Ref")) == context.stock &&
                object_field(context.pawn, STR("Save")) == context.stock;
        }

        std::string_view capture()
        {
            if (!activations || !current())
                return "stock_guest_crate_activation_scope_unavailable";
            key = silverfish::shared_loot::timed_crate_activation_key(context.world, context.crate);
            if (key.empty() || !current()) return "stock_guest_crate_activation_scope_unavailable";
            auto rows = activations.rows(context.stock);
            if (rows.Num() < 0 || rows.Num() >= TemporaryActivations::max_count)
                return "stock_guest_crate_activation_scope_unavailable";
            if (activations.find(rows, key) >= 0) return "stock_guest_crate_activation_already_present";
            return {};
        }

        bool remove_stock_write() const
        {
            if (!current()) return false;
            const TemporaryActivations observed{field<Unreal::FArrayProperty>(context.stock, STR("TempActivations"))};
            if (!observed || observed.array != activations.array || observed.item != activations.item) return false;
            auto rows = observed.rows(context.stock);
            const auto count = rows.Num();
            if (count < 0 || count > TemporaryActivations::max_count) return false;
            const auto index = observed.find(rows, key);
            if (index < 0) return true;
            if (observed.find(rows, key, index + 1) >= 0) return false;
            rows.RemoveValues(index, 1);
            return rows.Num() == count - 1;
        }
    };

    bool qualified_connection(const Context& context, Unreal::UObject* driver, Unreal::UClass* controller_type)
    {
        auto* players = field<Unreal::FArrayProperty>(context.instance, STR("LocalPlayers"));
        auto* local_entry = players ? Unreal::CastField<Unreal::FObjectProperty>(players->GetInner()) : nullptr;
        auto* local_type = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* net_type = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        if (!local_entry || !local_type || !net_type) return false;
        Unreal::FScriptArrayHelper locals(players, players->ContainerPtrToValuePtr<void>(context.instance));
        if (locals.Num() != 1) return false;
        auto* local = local_entry->GetObjectPropertyValue(locals.GetRawPtr(0));
        auto* local_controller = object_field(local, STR("PlayerController"));
        auto* host = object_field(local_controller, STR("Pawn"));
        if (!live(local) || !local->IsA(local_type) || !authority(local_controller, context.world) ||
            local_controller->GetClassPrivate() != controller_type ||
            object_field(local_controller, STR("Player")) != local || !authority(host, context.world) ||
            host->GetClassPrivate() != context.pawn->GetClassPrivate() ||
            object_field(host, STR("Controller")) != local_controller ||
            object_field(host, STR("Save")) != context.stock) return false;
        if (context.player == local)
        {
            return context.pawn == host && context.save == context.stock;
        }
        if (context.save == context.stock || !context.player->IsA(net_type) ||
            object_field(context.player, STR("Driver")) != driver ||
            object_field(context.player, STR("PlayerController")) != context.controller ||
            object_field(context.player, STR("OwningActor")) != context.controller) return false;

        auto* clients = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        auto* remote_entry = clients ? Unreal::CastField<Unreal::FObjectProperty>(clients->GetInner()) : nullptr;
        if (!remote_entry) return false;
        Unreal::FScriptArrayHelper remotes(clients, clients->ContainerPtrToValuePtr<void>(driver));
        if (remotes.Num() < 1 || remotes.Num() > max_clients) return false;
        std::array<Unreal::UObject*, max_clients> seen{};
        bool matched = false;
        for (int index = 0; index < remotes.Num(); ++index)
        {
            auto* connection = remote_entry->GetObjectPropertyValue(remotes.GetRawPtr(index));
            if (!live(connection) || !connection->IsA(net_type) ||
                std::ranges::find(seen, connection) != seen.end()) return false;
            seen[static_cast<std::size_t>(index)] = connection;
            if (connection == context.player)
            {
                matched = true;
                continue;
            }
            auto* controller = object_field(connection, STR("PlayerController"));
            auto* pawn = object_field(controller, STR("Pawn"));
            if (pawn && object_field(pawn, STR("Save")) == context.save) return false;
        }
        return matched;
    }

    bool query_collision_enabled(Unreal::UObject* box)
    {
        auto* function = find<Unreal::UFunction>(box_collision_path);
        auto* output = field<Unreal::FByteProperty>(function, STR("ReturnValue"));
        std::uint8_t mode{};
        if (!function || !output || output != function->GetReturnProperty() ||
            output->GetOffset_Internal() != 0 || function->GetNumParms() != 1 ||
            function->GetParmsSize() != sizeof(mode) || !function->HasAnyFunctionFlags(Unreal::FUNC_Native))
            return false;
        box->ProcessEvent(function, &mode);
        return mode == 1 || mode == 3;
    }

    Unreal::UObject* live_object_at(Address requested)
    {
        if (!requested) return nullptr;
        // Resolve an address through the engine registry once, then let its
        // weak serial reject destroyed objects and recycled addresses.
        constexpr std::size_t cache_size = 64;
        thread_local std::array<Unreal::FWeakObjectPtr, cache_size> objects{};
        auto& cached = objects[(requested >> 4) % cache_size];
        if (auto* object = cached.Get(); address(object) == requested && live(object)) return object;

        Unreal::UObject* found{};
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* candidate, int, int) {
            if (address(candidate) != requested) return RC::LoopAction::Continue;
            if (live(candidate)) found = candidate;
            return RC::LoopAction::Break;
        });
        if (found) cached = Unreal::FWeakObjectPtr(found);
        return found;
    }

    Unreal::UObject* matching_pawn(Unreal::UObject* player, Address requested)
    {
        if (!live(player)) return nullptr;
        auto* controller = object_field(player, STR("PlayerController"));
        auto* pawn = live(controller) ? object_field(controller, STR("Pawn")) : nullptr;
        return address(pawn) == requested && live(pawn) ? pawn : nullptr;
    }

    Unreal::UObject* connected_pawn(Address requested, Unreal::UObject* instance, Unreal::UObject* driver)
    {
        if (!requested || !live(instance)) return nullptr;
        auto* players = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* local_entry = players ? Unreal::CastField<Unreal::FObjectProperty>(players->GetInner()) : nullptr;
        if (!local_entry) return nullptr;
        Unreal::FScriptArrayHelper locals(players, players->ContainerPtrToValuePtr<void>(instance));
        if (locals.Num() != 1) return nullptr;
        if (auto* pawn = matching_pawn(local_entry->GetObjectPropertyValue(locals.GetRawPtr(0)), requested)) return pawn;

        if (!live(driver)) return nullptr;
        auto* clients = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        auto* remote_entry = clients ? Unreal::CastField<Unreal::FObjectProperty>(clients->GetInner()) : nullptr;
        if (!remote_entry) return nullptr;
        Unreal::FScriptArrayHelper remotes(clients, clients->ContainerPtrToValuePtr<void>(driver));
        if (remotes.Num() < 1 || remotes.Num() > max_clients) return nullptr;
        for (int index = 0; index < remotes.Num(); ++index)
        {
            auto* connection = remote_entry->GetObjectPropertyValue(remotes.GetRawPtr(index));
            if (auto* pawn = matching_pawn(connection, requested)) return pawn;
        }
        return nullptr;
    }

    std::string_view qualify_opener(Address pawn, Address save, Address stock, Context& context,
                                    bool capture_only = false)
    {
        auto* player_type = find<Unreal::UClass>(pawn_class);
        auto* save_type = find<Unreal::UClass>(save_class);
        if (!live(context.world) || !player_type || !save_type) return "stock_opener_world_or_class_unavailable";
        context.instance = object_field(context.world, STR("OwningGameInstance"));
        auto* driver = object_field(context.world, STR("NetDriver"));
        context.pawn = connected_pawn(pawn, context.instance, driver);
        if (!context.pawn || context.pawn->GetClassPrivate() != player_type ||
            !authority(context.pawn, context.world) || (!capture_only && !read_bool(context.pawn, STR("Dead"), false)))
            return "standing_stock_opener_unavailable";
        context.save = object_field(context.pawn, STR("Save"));
        context.stock = object_field(context.instance, STR("SaveSlot_Ref"));
        context.controller = object_field(context.pawn, STR("Controller"));
        context.player = object_field(context.controller, STR("Player"));
        auto* instance_type = find<Unreal::UClass>(instance_class);
        auto* controller_type = find<Unreal::UClass>(controller_class);
        auto* health = field<Unreal::FDoubleProperty>(context.save, STR("PlayerHealth"));
        const auto hp = health ? health->GetPropertyValueInContainer(context.save) : 0.0;
        if (!instance_type || !controller_type || !live(context.instance) ||
            context.instance->GetClassPrivate() != instance_type || !live(context.save) || !live(context.stock) ||
            context.save->GetClassPrivate() != save_type || context.stock->GetClassPrivate() != save_type ||
            address(context.save) != save || address(context.stock) != stock || !health || !std::isfinite(hp) ||
            (capture_only ? context.save != context.stock : hp <= 0.0) ||
            !authority(context.controller, context.world) || context.controller->GetClassPrivate() != controller_type ||
            object_field(context.controller, STR("Pawn")) != context.pawn || !live(context.player) ||
            !live(driver) || object_field(driver, STR("World")) != context.world ||
            !field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) ||
            object_field(driver, STR("ServerConnection")) || !qualified_connection(context, driver, controller_type))
            return "stock_opener_ownership_unavailable";
        return {};
    }

    bool qualify_authored_opener(Address pawn, Address save, Address stock, Context& context)
    {
        auto* player = live_object_at(pawn);
        if (!player || player->GetClassPrivate() != find<Unreal::UClass>(pawn_class)) return false;
        auto* world = static_cast<Unreal::AActor*>(player)->GetWorld();
        if (!live(world)) return false;
        // Looking up every authored map with StaticFindObject makes each unloaded map
        // miss fall back to a full Unreal object-table scan. Only this pawn's world matters.
        const auto path = world->GetPathName();
        if (std::ranges::none_of(silverfish::authored_loot::worlds,
                [&path](const auto* authored) { return path == authored; })) return false;
        context.world = world;
        return qualify_opener(pawn, save, stock, context).empty();
    }

    std::string_view qualify_guest_opener(Address pawn, Address save, Address stock, Context& context,
                                          Unreal::UObject* resident_pawn)
    {
        using silverfish::native_interaction_input::current_guest_pawn;
        context.pawn = resident_pawn ? resident_pawn : current_guest_pawn(pawn);
        if (!live(context.pawn) || address(context.pawn) != pawn ||
            context.pawn->GetClassPrivate() != find<Unreal::UClass>(pawn_class) ||
            static_cast<Unreal::AActor*>(context.pawn)->GetWorld() != context.world ||
            !read_bool(context.pawn, STR("Dead"), false)) return "standing_stock_opener_unavailable";
        context.instance = object_field(context.world, STR("OwningGameInstance"));
        context.save = object_field(context.pawn, STR("Save"));
        context.stock = object_field(context.instance, STR("SaveSlot_Ref"));
        auto* type = find<Unreal::UClass>(save_class);
        auto* health = field<Unreal::FDoubleProperty>(context.save, STR("PlayerHealth"));
        if (!type || !live(context.instance) || context.instance->GetClassPrivate() != find<Unreal::UClass>(instance_class) ||
            !live(context.save) || context.save->GetClassPrivate() != type || context.save != context.stock ||
            address(context.save) != save || address(context.stock) != stock || !health)
            return "stock_opener_ownership_unavailable";
        const auto hp = health->GetPropertyValueInContainer(context.save);
        return std::isfinite(hp) && hp > 0 ? std::string_view{} : "standing_stock_opener_unavailable";
    }

    std::string_view qualify(const Unreal::TCHAR* crate_path, Address crate, Address pawn, Address box,
                             Address save, Address stock, Context& context, bool guest,
                             const ResidentOpen* resident = nullptr)
    {
        using namespace silverfish::shared_loot;
        context.crate = resident ? resident->crate : find<Unreal::UObject>(crate_path);
        if (!live(context.crate) || address(context.crate) != crate ||
            (resident && context.crate->GetClassPrivate() != resident->type))
            return "exact_stock_crate_unavailable";
        context.profile = resident ? resident->profile : authored_profile(context.crate);
        context.world = checked_crate_world(context.crate, context.profile, resident ? resident->world : nullptr);
        if (!context.world || !crate_on_seat(context.crate, context.world, guest, context.profile))
            return "exact_stock_crate_unavailable";
        // An authored replica can run the ordinary stock roll on its own seat.
        // Replicated actors and authored external triggers retain the host route.
        if (guest && ((context.profile->stock_class->pry_entry &&
                        (!resident || (!is_resident_vehicle(*context.profile) &&
                            !read_bool(context.crate, STR("Locked"), false)))) ||
            silverfish::electronic_locker::is_electronic(*context.profile)))
            return "stock_guest_crate_requires_host";
        auto* value = field<Unreal::FIntProperty>(context.crate, STR("SpawnedValue"));
        if (!value || value->GetPropertyValueInContainer(context.crate) != 0 ||
            !read_bool(context.crate, STR("Looted"), false) ||
            !check_crate_settings(context.crate, context.profile)) return "stock_crate_not_ready";
        context.guarantee_spawn = read_bool(context.crate, STR("GuaranteeSpawn"), true);
        if (context.profile->stock_class == &silverfish::authored_loot::red_lockbox)
        {
            auto* empty = field<Unreal::FBoolProperty>(context.crate, STR("Empty"));
            auto* chance = field<Unreal::FDoubleProperty>(context.crate, STR("SpawnChance_Weapons"));
            if (!empty || !chance || chance->GetPropertyValueInContainer(context.crate) != 0.8 ||
                !read_bool(context.crate, STR("Seeded"), true) || !read_bool(context.crate, STR("ForceOverride_MapLootTables"), true))
                return "stock_red_lockbox_roll_schema_unavailable";
            context.red_lockbox_empty = empty->GetPropertyValueInContainer(context.crate);
        }

        if (const auto error = guest ? qualify_guest_opener(pawn, save, stock, context, resident ? resident->pawn : nullptr)
                                     : qualify_opener(pawn, save, stock, context); !error.empty()) return error;
        context.box = object_field(context.crate, STR("Box"));
        auto* component_type = find<Unreal::UClass>(STR("/Script/Engine.BoxComponent"));
        if (!component_type || !live(context.box) || address(context.box) != box ||
            context.box->GetClassPrivate() != component_type || context.box->GetOuterPrivate() != context.crate ||
            object_field(context.crate, STR("As Game Instance FP")) != context.instance)
            return "stock_crate_components_unavailable";
        if (!check_crate_spawners(context.crate, context.profile, context.instance, context.spawners))
            return "stock_crate_child_spawner_unavailable";
        if (!query_collision_enabled(context.box)) return "stock_crate_box_not_interactable";
        return {};
    }

    struct OpenParams
    {
        Unreal::UObject* player{};
        Unreal::UObject* hit{};
    };

    struct Schema
    {
        Unreal::UFunction* open{};
        Unreal::UFunction* script{};
        Unreal::UFunction* roll{};
        Unreal::UFunction* karma{};
        Unreal::UFunction* spawn{};
        Unreal::UFunction* passive{};
        Unreal::UFunction* find_key{};
        Unreal::UObject* key_library{};
        Unreal::UClass* key{};
        Unreal::FClassProperty* wanted_key{};
        Unreal::FObjectProperty* key_context{};
        Unreal::FObjectProperty* key_world{};
        Unreal::FBoolProperty* key_found{};
        Unreal::FObjectProperty* hit_component{};
        Unreal::FObjectProperty* opener{};
        Unreal::FObjectProperty* item{};
        Unreal::FBoolProperty* guaranteed{};
        Unreal::FNameProperty* effect{};
        Unreal::FBoolProperty* count{};
        Unreal::FBoolProperty* active{};
        Unreal::FIntProperty* instances{};
        Unreal::UClass* item_type{};
        Unreal::UClass* actor_type{};
        Unreal::UClass* weapon_type{};
    };

    bool blueprint(Unreal::UFunction* function, Unreal::UClass* owner_class, int parameters)
    {
        return function && owner_class && function->GetOuterPrivate() == owner_class &&
               function->GetNumParms() == parameters && !function->GetReturnProperty() &&
               !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net);
    }

    bool bind_schema(const Context& context, Schema& schema)
    {
        schema.open = find<Unreal::UFunction>(context.profile->stock_class->input);
        schema.script = find<Unreal::UFunction>(context.profile->stock_class->script);
        schema.karma = find<Unreal::UFunction>(karma_path);
        schema.spawn = find<Unreal::UFunction>(spawn_path);
        schema.roll = find<Unreal::UFunction>(roll_path);
        schema.passive = find<Unreal::UFunction>(passive_path);
        auto* stock_type = find<Unreal::UClass>(context.profile->stock_class->actor_class);
        auto* spawner_type = context.spawners.front()->GetClassPrivate();
        auto* container_type = find<Unreal::UClass>(parent_class);
        auto* scene_type = find<Unreal::UClass>(STR("/Script/Engine.SceneComponent"));
        schema.item_type = find<Unreal::UClass>(item_class);
        schema.actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        if (!blueprint(schema.open, stock_type, 2) || !blueprint(schema.script, stock_type, 1) ||
            context.crate->GetFunctionByNameInChain(schema.open->GetFName()) != schema.open ||
            context.crate->GetFunctionByNameInChain(schema.script->GetFName()) != schema.script ||
            !blueprint(schema.karma, container_type, 0) || !blueprint(schema.roll, spawner_type, 2) ||
            !blueprint(schema.spawn, spawner_type, 10) ||
            !blueprint(schema.passive, context.instance->GetClassPrivate(), 4) ||
            !scene_type || !schema.item_type || !schema.actor_type ||
            schema.open->GetParmsSize() != sizeof(OpenParams) ||
            schema.passive->GetParmsSize() != 16 || schema.spawn->GetParmsSize() != 0x70)
            return false;

        schema.opener = argument<Unreal::FObjectProperty>(schema.open, STR("Player"), false, offsetof(OpenParams, player));
        schema.hit_component =
            argument<Unreal::FObjectProperty>(schema.open, STR("HitComponent"), false, offsetof(OpenParams, hit));
        schema.item = argument<Unreal::FObjectProperty>(schema.spawn, STR("Object"), true, 0x68);
        schema.guaranteed = argument<Unreal::FBoolProperty>(schema.spawn, STR("GuaranteedLoot"), false, 0x60);
        if (context.profile->stock_class->weapon_first) schema.weapon_type = find<Unreal::UClass>(weapon_class);
        schema.effect = argument<Unreal::FNameProperty>(schema.passive, STR("EffectName"), false, 0);
        schema.count = argument<Unreal::FBoolProperty>(schema.passive, STR("CountInstances"), false, 8);
        schema.active = argument<Unreal::FBoolProperty>(schema.passive, STR("EffectActive"), true, 9);
        schema.instances = argument<Unreal::FIntProperty>(schema.passive, STR("Instances"), true, 0xc);
        return schema.opener && schema.opener->GetPropertyClass().Get() == context.pawn->GetClassPrivate() &&
               schema.hit_component && schema.hit_component->GetPropertyClass().Get() == scene_type &&
               schema.item && schema.item->GetPropertyClass().Get() == schema.actor_type &&
               schema.guaranteed && (!context.profile->stock_class->weapon_first || schema.weapon_type) &&
               schema.effect && schema.count && schema.active && schema.instances;
    }

    bool bind_key_lookup(Unreal::UClass* key, Schema& schema)
    {
        schema.key = key;
        schema.key_library = find<Unreal::UObject>(items_library);
        schema.find_key = find<Unreal::UFunction>(find_key_path);
        if (!schema.key_library || !blueprint(schema.find_key, schema.key_library->GetClassPrivate(), 7)) return false;
        schema.wanted_key = argument<Unreal::FClassProperty>(schema.find_key, STR("Item"), false, 0);
        schema.key_context = argument<Unreal::FObjectProperty>(schema.find_key, STR("WorldContextObject"), false, sizeof(void*));
        schema.key_world = argument<Unreal::FObjectProperty>(schema.find_key, STR("__WorldContext"), false, 2 * sizeof(void*));
        schema.key_found = argument<Unreal::FBoolProperty>(schema.find_key, STR("ItemFound"), true, 3 * sizeof(void*));
        return schema.wanted_key && schema.wanted_key->GetMetaClass().Get() == schema.item_type &&
               schema.key_context && schema.key_world && schema.key_found;
    }

    // Its first UE FRandomStream fraction is exactly zero. Check this on a
    // scratch copy with the actual engine before changing a fixture's stream.
    constexpr std::int32_t first_fraction_zero = -1768226079;

    struct SeedFixtureProfile
    {
        const Unreal::TCHAR* crate;
        std::array<std::int32_t, 2> child_salts;
    };
    constexpr std::array seed_fixture_profiles{
        SeedFixtureProfile{silverfish::authored_loot::profiles.front().actor, {-73835290, -28604056}},
        SeedFixtureProfile{
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P:PersistentLevel.LootCrate_Small_BP_C_3"),
            {-36556924, -94896472}},
    };

    struct SeedFixture
    {
        Unreal::UFunction* table{};
        Unreal::UFunction* decide{};
        Unreal::FStructProperty* stream{};
        Unreal::FIntProperty* initial{};
        Unreal::FIntProperty* current{};
        Unreal::FBoolProperty* seeded{};
        Unreal::FMapProperty* table_items{};
        Unreal::FClassProperty* roll_item{};
        std::array<Unreal::UClass*, 2> selected{};
        std::array<Unreal::FWeakObjectPtr, 2> children{};
        std::array<std::array<std::int32_t, 2>, 2> previous{};
        std::array<bool, 2> changed{};

        std::string_view first_weighted_item(Unreal::FMapProperty* property, const void* container,
                                             Unreal::UClass* item_base, Unreal::UClass*& selected_item) const
        {
            if (!property) return "stock_loot_fixture_map_property_unavailable";
            if (!container) return "stock_loot_fixture_map_storage_unavailable";
            auto* key = Unreal::CastField<Unreal::FClassProperty>(property->GetKeyProp());
            auto* numeric = property->GetValueProp();
            auto* double_weight = Unreal::CastField<Unreal::FDoubleProperty>(numeric);
            auto* float_weight = Unreal::CastField<Unreal::FFloatProperty>(numeric);
            if (!key || key->GetMetaClass().Get() != item_base || key->GetOffset_Internal() != 0 ||
                key->GetSize() != sizeof(void*)) return "stock_loot_fixture_map_class_key_unverified";
            if ((!double_weight && !float_weight) ||
                numeric->GetSize() != (double_weight ? sizeof(double) : sizeof(float)))
                return "stock_loot_fixture_map_weight_schema_unverified";
            const auto layout = Unreal::FScriptMap::GetScriptLayout(
                key->GetSize(), key->GetMinAlignment(), numeric->GetSize(), numeric->GetMinAlignment());
            const auto declared_offset = numeric->GetOffset_Internal();
            if (declared_offset != 0 && declared_offset != layout.ValueOffset)
                return "stock_loot_fixture_map_pair_layout_unverified";
            const auto* map = property->ContainerPtrToValuePtr<Unreal::FScriptMap>(container);
            const auto count = map->Num();
            const auto maximum = map->GetMaxIndex();
            if (count == 0 && maximum == 0) return "stock_loot_fixture_map_empty";
            if (count < 1 || maximum > 128 || count > maximum) return "stock_loot_fixture_map_extent_unverified";
            for (int index = 0; index < maximum; ++index)
            {
                if (!map->IsValidIndex(index)) continue;
                const auto* entry = static_cast<const std::byte*>(map->GetData(index, layout));
                if (!entry) return "stock_loot_fixture_map_entry_unavailable";
                const auto* value = entry + layout.ValueOffset;
                const double chance = double_weight ? double_weight->GetPropertyValue(value)
                                                    : float_weight->GetPropertyValue(value);
                // A zero roll uses <= in the stock selector, so preceding zero-weight
                // entries cannot be skipped. The authored fixture has positive weights.
                if (!std::isfinite(chance) || chance <= 0.0)
                    return "stock_loot_fixture_map_first_weight_unverified";
                auto* object = key->GetObjectPropertyValue(entry);
                if (!object) return "stock_loot_fixture_map_first_class_missing";
                auto* type = Unreal::Cast<Unreal::UClass>(object);
                if (!live(type) || !type->IsChildOf(item_base))
                    return "stock_loot_fixture_map_first_class_unverified";
                selected_item = type;
                return {};
            }
            return "stock_loot_fixture_map_sparse_entry_missing";
        }

        std::string_view bind(const Context& context, const Schema& schema)
        {
            const auto crate_path = context.crate->GetPathName();
            const auto profile = std::ranges::find_if(seed_fixture_profiles,
                [&](const SeedFixtureProfile& entry) { return crate_path == entry.crate; });
            if (profile == seed_fixture_profiles.end()) return "stock_loot_fixture_crate_unqualified";
            auto* type = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.RandomStream"));
            auto* child_type = context.spawners.front()->GetClassPrivate();
            table = find<Unreal::UFunction>(table_path);
            decide = find<Unreal::UFunction>(decide_path);
            stream = field<Unreal::FStructProperty>(context.spawners.front(), STR("Stream"));
            initial = field<Unreal::FIntProperty>(type, STR("InitialSeed"));
            current = field<Unreal::FIntProperty>(type, STR("Seed"));
            seeded = argument<Unreal::FBoolProperty>(table, STR("Seeded"), false, 0x50);
            table_items = field<Unreal::FMapProperty>(table, STR("Table"));
            roll_item = argument<Unreal::FClassProperty>(schema.roll, STR("Item"), false, 0);
            if (!type || !blueprint(table, child_type, 3) || !blueprint(decide, child_type, 5) ||
                !stream || stream->GetStruct().Get() != type || stream->GetSize() != 8 ||
                !initial || initial->GetOffset_Internal() != 0 || initial->GetSize() != 4 ||
                !current || current->GetOffset_Internal() != 4 || current->GetSize() != 4 ||
                !seeded || !table_items || !table_items->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
                table_items->GetOffset_Internal() != 0 || !roll_item)
                return "stock_loot_fixture_schema_unavailable";

            Unreal::UClass* authored_first{};
            if (const auto failure = first_weighted_item(
                field<Unreal::FMapProperty>(context.crate, STR("Loot Table_Items")), context.crate,
                schema.item_type, authored_first); !failure.empty()) return failure;
            auto* slot_value = field<Unreal::FDoubleProperty>(context.crate, STR("SpawnerExpectedValue"));
            const auto expected_value = slot_value ? slot_value->GetPropertyValueInContainer(context.crate) : 0.0;
            if (!std::isfinite(expected_value) || expected_value <= 0.0)
                return "stock_loot_fixture_slot_value_unverified";

            for (std::size_t index = 0; index < children.size(); ++index)
            {
                auto* child = context.spawners[index];
                auto* salt = field<Unreal::FIntProperty>(child, STR("SpawnerSalt"));
                if (!salt || salt->GetPropertyValueInContainer(child) != profile->child_salts[index])
                    return "stock_loot_fixture_authored_spawner_changed";
                children[index] = child;
            }

            auto* math = find<Unreal::UObject>(STR("/Script/Engine.Default__KismetMathLibrary"));
            auto* draw = find<Unreal::UFunction>(STR("/Script/Engine.KismetMathLibrary:RandomFloatFromStream"));
            auto* input = field<Unreal::FStructProperty>(draw, STR("Stream"));
            auto* output = field<Unreal::FFloatProperty>(draw, STR("ReturnValue"));
            struct Draw
            {
                std::int32_t initial_seed{first_fraction_zero};
                std::int32_t seed{first_fraction_zero};
                float fraction{-1.0f};
            } test;
            if (!math || !draw || draw->GetOuterPrivate() != math->GetClassPrivate() ||
                !draw->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
                draw->GetNumParms() != 2 || draw->GetParmsSize() != sizeof(test) ||
                !input || !input->HasAnyPropertyFlags(Unreal::CPF_Parm) || input->GetStruct().Get() != type ||
                input->GetOffset_Internal() != 0 || input->GetSize() != 8 ||
                !output || output != draw->GetReturnProperty() || output->GetOffset_Internal() != offsetof(Draw, fraction))
                return "stock_loot_fixture_random_schema_unavailable";
            math->ProcessEvent(draw, &test);
            return test.fraction == 0.0f ? std::string_view{} : "stock_loot_fixture_seed_unverified";
        }

        bool reset_draw(std::size_t index, Unreal::UObject* child)
        {
            if (!live(child) || children[index].Get() != child) return false;
            auto* value = stream->ContainerPtrToValuePtr<void>(child);
            if (!changed[index])
            {
                previous[index] = {initial->GetPropertyValueInContainer(value),
                                   current->GetPropertyValueInContainer(value)};
                changed[index] = true;
            }
            initial->SetPropertyValueInContainer(value, first_fraction_zero);
            current->SetPropertyValueInContainer(value, first_fraction_zero);
            return true;
        }

        bool restore()
        {
            bool complete = true;
            for (std::size_t index = 0; index < children.size(); ++index)
            {
                if (!changed[index]) continue;
                auto* child = children[index].Get();
                if (!live(child))
                {
                    complete = false;
                    continue;
                }
                auto* value = stream->ContainerPtrToValuePtr<void>(child);
                initial->SetPropertyValueInContainer(value, previous[index][0]);
                current->SetPropertyValueInContainer(value, previous[index][1]);
                if (initial->GetPropertyValueInContainer(value) != previous[index][0] ||
                    current->GetPropertyValueInContainer(value) != previous[index][1])
                    complete = false;
            }
            return complete;
        }
    };

    struct SpawnObservation
    {
        void* output{};
        std::int64_t timing_started{};
        bool guaranteed{};
        bool finished{};
        bool actor_returned{};
        bool weapon_returned{};
    };

    struct ArmorLockerRoll
    {
        Unreal::FStructProperty* stream{};
        std::array<std::int32_t, 2> final_seeds{};
        std::array<bool, 3> draws{true, false, false};

        bool predict(const Context& context)
        {
            auto* stream_type = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.RandomStream"));
            stream = field<Unreal::FStructProperty>(context.crate, STR("StreamSeed"));
            auto* initial = field<Unreal::FIntProperty>(stream_type, STR("InitialSeed"));
            auto* current = field<Unreal::FIntProperty>(stream_type, STR("Seed"));
            auto* math = find<Unreal::UObject>(STR("/Script/Engine.Default__KismetMathLibrary"));
            auto* draw = find<Unreal::UFunction>(STR("/Script/Engine.KismetMathLibrary:RandomBoolWithWeightFromStream"));
            struct Draw
            {
                std::array<std::int32_t, 2> seeds{};
                float weight{};
                std::uint8_t accepted{};
            } parameters;
            auto* input = field<Unreal::FStructProperty>(draw, STR("RandomStream"));
            auto* weight = argument<Unreal::FFloatProperty>(draw, STR("Weight"), false, offsetof(Draw, weight));
            auto* output = field<Unreal::FBoolProperty>(draw, STR("ReturnValue"));
            if (!stream_type || !stream || stream->GetStruct().Get() != stream_type || stream->GetSize() != sizeof(parameters.seeds) ||
                !initial || initial->GetOffset_Internal() != 0 || !current || current->GetOffset_Internal() != sizeof(std::int32_t) ||
                !math || !draw || draw->GetOuterPrivate() != math->GetClassPrivate() || !draw->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
                draw->GetNumParms() != 3 || draw->GetParmsSize() <= offsetof(Draw, accepted) || draw->GetParmsSize() > sizeof(Draw) ||
                !input || !input->HasAnyPropertyFlags(Unreal::CPF_Parm) || input->GetOffset_Internal() != 0 ||
                input->GetStruct().Get() != stream_type || input->GetSize() != sizeof(parameters.seeds) ||
                !weight || !output || output != draw->GetReturnProperty() || output->GetOffset_Internal() != offsetof(Draw, accepted))
                return false;

            const auto* stock = stream->ContainerPtrToValuePtr<std::array<std::int32_t, 2>>(context.crate);
            parameters.seeds = *stock;
            const auto initial_seed = parameters.seeds[0];
            // Use the engine on a copy. The stock ladder still owns and advances the live stream.
            constexpr std::array chances{0.66f, 0.33f};
            for (std::size_t index = 0; index < chances.size(); ++index)
            {
                const auto before = parameters.seeds[1];
                parameters.weight = chances[index];
                math->ProcessEvent(draw, &parameters);
                if (parameters.seeds[0] != initial_seed || parameters.seeds[1] == before) return false;
                draws[index + 1] = context.guarantee_spawn || output->GetPropertyValueInContainer(&parameters);
            }
            final_seeds = parameters.seeds;
            return true;
        }
    };

    struct OpenScope
    {
        const Context& context;
        const Schema& schema;
        silverfish::shared_loot::ResidentOpenPhases* phases{};
        std::array<Unreal::FWeakObjectPtr, max_container_slots> items{};
        std::array<bool, max_container_slots> produced{};
        std::array<std::string, max_container_slots> item_classes{};
        std::array<SpawnObservation, max_container_slots> spawns{};
        std::array<int, max_container_slots> rolls{};
        int accounts{};
        int key_checks{};
        std::string_view problem{};
        SeedFixture* fixture{};
        std::array<int, 2> table_draws{};
        std::array<int, 2> karma_draws{};
        ArmorLockerRoll armor{};
        bool capture_junk{};
        std::array<Unreal::FWeakObjectPtr, max_container_slots> junk{};
        Unreal::FWeakObjectPtr junk_world, junk_instance, junk_crate, junk_pawn, junk_save;
    };

    using Clock = std::chrono::steady_clock;

    struct ResidentJunkJob
    {
        Unreal::FWeakObjectPtr world, driver, save, crate, spawner, type;
        std::string scope;
        Clock::time_point expiry;
    };
    thread_local std::deque<ResidentJunkJob> resident_junk;

    struct GuestOpenTiming
    {
        std::int64_t sequence{};
        std::int64_t qualify_started{}, qualified{}, stock_started{}, stock_returned{}, verified{};
    };

    thread_local bool guest_open_timing_armed{};
    thread_local GuestOpenTiming guest_open_timing;

    std::int64_t timing_us()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
    }

    int arm_guest_open_timing(const Lua& lua)
    {
        const bool armed = Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0;
        if (armed)
        {
            guest_open_timing = {};
            guest_open_timing_armed = true;
        }
        lua.set_bool(armed);
        return 1;
    }

    int take_guest_open_timing(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !guest_open_timing.sequence ||
            lua.get_stack_size() != 1 || !lua.is_integer(1) || lua.get_integer() != guest_open_timing.sequence)
            return 0;
        const auto timing = guest_open_timing;
        guest_open_timing = {};
        lua.set_integer(timing.qualify_started);
        lua.set_integer(timing.qualified);
        lua.set_integer(timing.stock_started);
        lua.set_integer(timing.stock_returned);
        lua.set_integer(timing.verified);
        return 5;
    }

    struct VerifiedRoll
    {
        Unreal::FWeakObjectPtr resident_world{};
        Unreal::FWeakObjectPtr resident_type{};
        const silverfish::authored_loot::Profile* resident_profile{};
        Unreal::FWeakObjectPtr crate{};
        Unreal::FWeakObjectPtr pawn{};
        Unreal::FWeakObjectPtr save{};
        Unreal::FWeakObjectPtr stock{};
        std::array<Unreal::FWeakObjectPtr, max_container_slots> items{};
        std::array<bool, max_container_slots> produced{};
        Clock::time_point expires{};
        bool guest{};
    };

    thread_local OpenScope* opening = nullptr;
    thread_local VerifiedRoll latest_roll;
    std::atomic<bool> installed{};
    Hook::GlobalCallbackId callback = Hook::ERROR_ID;
    Hook::GlobalCallbackId spawn_callback = Hook::ERROR_ID;

    struct ActiveOpen
    {
        explicit ActiveOpen(OpenScope& scope) { opening = &scope; }
        ~ActiveOpen() { opening = nullptr; }
    };

    void* find_output(Unreal::FFrame& frame, Unreal::FProperty* property)
    {
        auto* out = frame.OutParms();
        void* address = nullptr;
        for (int remaining = frame.Node()->GetNumParms(); out && remaining > 0; --remaining, out = out->NextOutParm)
        {
            if (out->Property != property) continue;
            if (address) return nullptr;
            address = out->PropAddr;
        }
        return out ? nullptr : address;
    }

    int spawner_index(const Context& context, Unreal::UObject* component)
    {
        if (!component) return -1;
        const auto match = std::ranges::find(context.spawners, component);
        return match == context.spawners.end() ? -1 : static_cast<int>(match - context.spawners.begin());
    }

    void seed_fixture_draw(Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw() || !opening || !opening->fixture || !opening->problem.empty()) return;
        auto& scope = *opening;
        auto& fixture = *scope.fixture;
        const bool table = frame.Node() == fixture.table;
        if (!table && frame.Node() != scope.schema.roll) return;
        const auto index = spawner_index(scope.context, object);
        if (index < 0) return;
        const auto slot = static_cast<std::size_t>(index);
        auto* decide = frame.PreviousFrame();
        auto* spawn = decide ? decide->PreviousFrame() : nullptr;
        auto* script = spawn ? spawn->PreviousFrame() : nullptr;
        auto* locals = frame.Locals();
        if (frame.Object() != object || !locals || !decide || decide->Node() != fixture.decide ||
            decide->Object() != object || !spawn || spawn->Node() != scope.schema.spawn ||
            spawn->Object() != object || !script || script->Node() != scope.schema.script ||
            script->Object() != scope.context.crate || iteration.OriginalFunctionCallPrevented())
        {
            scope.problem = "stock_loot_fixture_draw_frame_unverified";
            return;
        }
        if (table)
        {
            auto* items = fixture.table_items->HasAnyPropertyFlags(Unreal::CPF_OutParm)
                ? find_output(frame, fixture.table_items) : locals;
            if (++scope.table_draws[slot] != 1 || fixture.seeded->GetPropertyValueInContainer(locals))
            {
                scope.problem = "stock_loot_fixture_stock_seed_branch_changed";
                return;
            }
            scope.problem = fixture.first_weighted_item(
                fixture.table_items, items, scope.schema.item_type, fixture.selected[slot]);
            if (!scope.problem.empty()) return;
            if (!fixture.reset_draw(slot, object))
            {
                scope.problem = "stock_loot_fixture_child_stream_unverified";
                return;
            }
            fixture.seeded->SetPropertyValueInContainer(locals, true);
        }
        else if (++scope.karma_draws[slot] != 1 || scope.table_draws[slot] != 1 ||
                 fixture.roll_item->GetObjectPropertyValue(fixture.roll_item->ContainerPtrToValuePtr<void>(locals)) !=
                     fixture.selected[slot] || !fixture.reset_draw(slot, object))
        {
            scope.problem = "stock_loot_fixture_karma_draw_unverified";
        }
    }

    void override_luck(OpenScope& scope, Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame)
    {
        auto* caller = frame.PreviousFrame();
        if (object != scope.context.instance || !caller) return;
        const auto index = spawner_index(scope.context, caller->Object());
        const bool account = caller->Object() == scope.context.crate && caller->Node() == scope.schema.karma;
        const bool roll = index >= 0 && caller->Node() == scope.schema.roll;
        if (!account && !roll) return;
        // AffectKarma uses the container's setting. Weapon-first crates can
        // independently select the gun draw's guarantee through the stock stream.
        if (scope.context.profile->stock_class->armor_first || (account ? scope.context.guarantee_spawn :
            !scope.spawns[index].output || scope.spawns[index].guaranteed || scope.spawns[index].finished))
        {
            scope.problem = "stock_loot_guaranteed_karma_branch_changed";
            return;
        }

        const auto& schema = scope.schema;
        const auto* locals = frame.Object() == object ? frame.Locals() : nullptr;
        auto* active = find_output(frame, schema.active);
        auto* instances = find_output(frame, schema.instances);
        if (!locals || schema.effect->GetPropertyValueInContainer(locals).ToString() != STR("LuckyLooter") ||
            schema.count->GetPropertyValueInContainer(locals) || !active || !instances || active == instances ||
            reinterpret_cast<Address>(instances) % alignof(std::int32_t) != 0 || iteration.OriginalFunctionCallPrevented())
        {
            scope.problem = "stock_loot_trait_frame_unverified";
            return;
        }
        int& hits = account ? scope.accounts : scope.rolls[static_cast<std::size_t>(index)];
        if (++hits != 1)
        {
            scope.problem = "stock_loot_trait_call_repeated";
            return;
        }

        // The exact output properties refer to the already-prepared caller
        // storage. Leave the canonical save and global passive cache intact.
        schema.active->SetPropertyValue(active, scope.context.lucky);
        schema.instances->SetPropertyValue(instances, scope.context.lucky ? 1 : 0);
    }

    void* stock_spawn_output(const OpenScope& scope, Iteration& iteration, Unreal::UObject* component, Unreal::FFrame& frame)
    {
        auto* caller = frame.PreviousFrame();
        auto* out = find_output(frame, scope.schema.item);
        return caller && caller->Object() == scope.context.crate && caller->Node() == scope.schema.script &&
               frame.Object() == component && out && reinterpret_cast<Address>(out) % alignof(void*) == 0 &&
               !iteration.OriginalFunctionCallPrevented() ? out : nullptr;
    }

    void prepare_spawn(Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame, void* result_value)
    {
        if (!opening || !object || !installed.load(std::memory_order_acquire)) return;
        auto& scope = *opening;
        if (frame.Node() != scope.schema.spawn)
        {
            seed_fixture_draw(iteration, object, frame, result_value);
            return;
        }
        const auto index = spawner_index(scope.context, object);
        if (index < 0) return;
        auto* out = stock_spawn_output(scope, iteration, object, frame);
        auto& prepared = scope.spawns[static_cast<std::size_t>(index)];
        const auto* locals = frame.Locals();
        if (!out || !locals || prepared.output)
        {
            scope.problem = "stock_loot_spawner_output_unverified";
            return;
        }
        // The Blueprint loop reuses the output variable. SpawnLoot leaves it
        // untouched when no class is selected, so clear it before each draw.
        scope.schema.item->SetObjectPropertyValue(out, nullptr);
        prepared.output = out;
        prepared.guaranteed = scope.schema.guaranteed->GetPropertyValueInContainer(locals);
        if (scope.phases) prepared.timing_started = timing_us();
    }

    void capture_item(OpenScope& scope, Iteration& iteration, Unreal::UObject* component, Unreal::FFrame& frame)
    {
        const auto timing_returned = scope.phases ? timing_us() : 0;
        const auto index = spawner_index(scope.context, component);
        if (index < 0) return;
        auto* out = stock_spawn_output(scope, iteration, component, frame);
        const auto slot = static_cast<std::size_t>(index);
        auto& spawn = scope.spawns[slot];
        if (!out || out != spawn.output || spawn.finished)
        {
            scope.problem = "stock_loot_spawner_frame_unverified";
            return;
        }
        spawn.finished = true;
        if (scope.phases)
        {
            scope.phases->spawn_us += timing_returned - spawn.timing_started;
            ++scope.phases->spawn_calls;
        }
        auto* actor = scope.schema.item->GetObjectPropertyValue(out);
        if (scope.junk[slot].Get() != actor) scope.junk[slot].Reset();
        if (!actor) return;
        if (!live(actor) || !actor->IsA(scope.schema.actor_type) || !authority(actor, scope.context.world))
        {
            scope.problem = "stock_loot_spawner_result_unverified";
            return;
        }
        spawn.actor_returned = true;
        spawn.weapon_returned = scope.schema.weapon_type && actor->IsA(scope.schema.weapon_type);
        if (actor->IsA(scope.schema.item_type))
        {
            scope.produced[slot] = true;
            scope.items[slot] = actor;
            scope.item_classes[slot] = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        }
        else if (scope.context.profile->pinned_furniture && scope.context.profile->stock_class == &silverfish::authored_loot::office_desk)
            scope.problem = "stock_office_desk_item_class_unverified";
    }

    bool verified_spawn_route(const OpenScope& scope)
    {
        const auto& stock = *scope.context.profile->stock_class;
        const bool guaranteed = scope.context.guarantee_spawn;
        if (&stock == &silverfish::authored_loot::red_lockbox)
        {
            const auto& gun = scope.spawns[3];
            const bool ammo = !scope.context.red_lockbox_empty && gun.weapon_returned;
            const bool fallback = !scope.context.red_lockbox_empty && !gun.finished;
            const std::array expected{ammo, fallback, ammo, !scope.context.red_lockbox_empty && gun.finished};
            for (std::size_t index = 0; index < expected.size(); ++index)
            {
                const auto& spawn = scope.spawns[index];
                if (spawn.finished != expected[index] || (spawn.finished && spawn.guaranteed != guaranteed)) return false;
            }
            return true;
        }
        if (stock.armor_first)
        {
            const auto& expected = scope.armor;
            if (!expected.stream ||
                *expected.stream->ContainerPtrToValuePtr<std::array<std::int32_t, 2>>(scope.context.crate) != expected.final_seeds)
                return false;
            for (std::size_t index = 0; index < expected.draws.size(); ++index)
            {
                const auto& spawn = scope.spawns[index];
                if (spawn.finished != expected.draws[index] || (spawn.finished && !spawn.guaranteed)) return false;
            }
            return true;
        }
        if (!stock.weapon_first)
        {
            return std::all_of(scope.spawns.begin(), scope.spawns.begin() + stock.slots, [guaranteed](const auto& spawn) {
                return spawn.finished && (!guaranteed || spawn.guaranteed);
            });
        }

        // Cooked gun crates always try the last slot first. A Weapon_Master
        // result runs the two ammo slots. An empty regular or Cult gun draw
        // runs all four item slots. A non-weapon result skips both loops.
        const auto& gun = scope.spawns[4];
        const bool gun_only = &stock == &silverfish::authored_loot::weapon_crate;
        if (!gun.finished || (gun_only && gun.guaranteed != guaranteed)) return false;
        const bool fallback = !gun_only && !gun.actor_returned;
        for (std::size_t index = 0; index < 4; ++index)
        {
            const bool ammo = gun.weapon_returned && (index == 0 || index == 3);
            const auto& slot = scope.spawns[index];
            if (slot.finished != (fallback || ammo) || (slot.finished && slot.guaranteed != (ammo || guaranteed)))
                return false;
        }
        return true;
    }

    bool junk_class_name(std::string_view name)
    {
        const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
        return name.size() >= 3 && name.size() <= 64 && name.ends_with("_C") && letter(name.front()) &&
            std::ranges::all_of(name, [&](char c) { return letter(c) || (c >= '0' && c <= '9'); });
    }

    std::size_t stock_junk_slots(const silverfish::authored_loot::StockClass* stock)
    {
        using namespace silverfish::authored_loot;
        // Only the cooked SpawnLoot branches with nonzero JunkChance and the
        // standard randomized, non-floating, collision-tested placement.
        constexpr std::array ordinary{&small_crate, &cult_crate, &loot_stash, &suitcase, &trunk, &toolbox, &dumpster,
            &cargo_crate, &small_cabinet, &fancy_cabinet, &low_table, &tool_cabinet, &medical_cabinet,
            &shelf_cabinet, &fridge, &car_01, &car_02};
        if (std::ranges::find(ordinary, stock) != ordinary.end()) return stock->slots;
        if (stock == &large_cabinet || stock == &large_crate || stock == &cult_large_crate) return 4;
        if (stock == &wardrobe || stock == &small_locker) return 3;
        return stock == &gun_wardrobe ? 2 : 0;
    }

    Unreal::UClass* container_junk_class(Unreal::UObject* crate, std::string_view name)
    {
        auto* array = field<Unreal::FArrayProperty>(crate, STR("JunkLoot"));
        auto* container = find<Unreal::UClass>(parent_class);
        auto* item = array ? Unreal::CastField<Unreal::FClassProperty>(array->GetInner()) : nullptr;
        auto* actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        auto* prop_type = find<Unreal::UClass>(prop_class);
        if (!junk_class_name(name) || !container || array != field<Unreal::FArrayProperty>(container, STR("JunkLoot")) ||
            !actor_type || !prop_type || !item ||
            item->GetMetaClass().Get() != actor_type || item->GetArrayDim() != 1 || item->GetOffset_Internal() != 0)
            return nullptr;
        Unreal::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(crate));
        if (rows.Num() <= 0 || rows.Num() > 64) return nullptr;
        Unreal::UClass* match{};
        for (int index = 0; index < rows.Num(); ++index)
        {
            auto* candidate = Unreal::Cast<Unreal::UClass>(item->GetObjectPropertyValue(rows.GetRawPtr(index)));
            if (!live(candidate) || !candidate->IsChildOf(prop_type) ||
                RC::to_utf8_string(candidate->GetName()) != name) continue;
            if (match && match != candidate) return nullptr;
            match = candidate;
        }
        return match;
    }

    struct JunkSpawnSchema
    {
        Unreal::UFunction* function{};
        Unreal::FClassProperty* type{};
        Unreal::FBoolProperty *random{}, *floating{}, *always{}, *success{};
        Unreal::FObjectProperty* object{};
    };

    JunkSpawnSchema junk_spawn_schema(Unreal::UFunction* function)
    {
        auto* spawner_type = find<Unreal::UClass>(child_class);
        auto* actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        if (!actor_type || function != find<Unreal::UFunction>(spawn_object_path) ||
            !blueprint(function, spawner_type, 6) || function->GetParmsSize() < 0x19 ||
            function->GetParmsSize() > 0x20) return {};
        JunkSpawnSchema schema{function,
            argument<Unreal::FClassProperty>(function, STR("Class"), false, 0),
            argument<Unreal::FBoolProperty>(function, STR("RandomSubPosition"), false, 8),
            argument<Unreal::FBoolProperty>(function, STR("Floating"), false, 9),
            argument<Unreal::FBoolProperty>(function, STR("AlwaysSpawn"), false, 0xa),
            argument<Unreal::FBoolProperty>(function, STR("Success"), true, 0x18),
            argument<Unreal::FObjectProperty>(function, STR("Object"), true, 0x10)};
        return schema.type && schema.type->GetMetaClass().Get() == actor_type && schema.random &&
            schema.floating && schema.always && schema.success &&
            schema.object && schema.object->GetPropertyClass().Get() == actor_type ? schema : JunkSpawnSchema{};
    }

    void capture_container_prop(Iteration& iteration, Unreal::UObject* spawner, Unreal::FFrame& frame, OpenScope* guest)
    {
        if (iteration.OriginalFunctionCallPrevented() || !live(spawner) || frame.Object() != spawner) return;
        auto* function = frame.Node();
        auto* spawner_type = find<Unreal::UClass>(child_class);
        auto* loot = frame.PreviousFrame();
        if (!spawner_type || spawner->GetClassPrivate() != spawner_type ||
            !blueprint(function, spawner_type, 6) || !loot || loot->Object() != spawner ||
            loot->Node() != find<Unreal::UFunction>(spawn_path) || !loot->PreviousFrame()) return;

        // SpawnLoot can leave a reused caller output untouched. Only SpawnObject
        // owns the actual newly spawned actor and an explicit success result.
        constexpr auto out_flags = static_cast<Unreal::EPropertyFlags>(Unreal::CPF_Parm | Unreal::CPF_OutParm);
        auto* returned = field<Unreal::FObjectProperty>(function, STR("Object"));
        auto* success = field<Unreal::FBoolProperty>(function, STR("Success"));
        auto* actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        if (!returned || !success || !actor_type || returned->GetPropertyClass().Get() != actor_type ||
            !returned->HasAllPropertyFlags(out_flags) || !success->HasAllPropertyFlags(out_flags)) return;
        auto* success_value = find_output(frame, success);
        auto* actor_value = find_output(frame, returned);
        if (!success_value || !actor_value || success_value == actor_value ||
            reinterpret_cast<Address>(actor_value) % alignof(void*) != 0 ||
            !success->GetPropertyValue(success_value)) return;
        auto* actor = returned->GetObjectPropertyValue(actor_value);
        auto* prop_type = find<Unreal::UClass>(prop_class);
        if (!live(actor) || !prop_type || !actor->IsA(prop_type) || actor->HasAnyFlags(Unreal::RF_WasLoaded)) return;

        if (guest)
        {
            const auto index = spawner_index(guest->context, spawner);
            auto* graph = loot->PreviousFrame();
            const auto schema = junk_spawn_schema(function);
            const auto* input = frame.Locals();
            auto* world = guest->context.world;
            if (index < 0 || static_cast<std::size_t>(index) >= stock_junk_slots(guest->context.profile->stock_class) ||
                guest->junk_crate.Get() != guest->context.crate || guest->junk_world.Get() != world ||
                graph->Object() != guest->context.crate || graph->Node() != guest->schema.script ||
                !input || !schema.function || !schema.random->GetPropertyValueInContainer(input) ||
                schema.floating->GetPropertyValueInContainer(input) || schema.always->GetPropertyValueInContainer(input) ||
                schema.type->GetObjectPropertyValue(schema.type->ContainerPtrToValuePtr<const void>(input)) != actor->GetClassPrivate() ||
                !silverfish::native_stock_prop_motion::eligible_loot_body(world, actor)) return;
            auto& output = guest->junk[static_cast<std::size_t>(index)];
            if (!output.Get() && container_junk_class(guest->context.crate, RC::to_utf8_string(actor->GetClassPrivate()->GetName())) ==
                actor->GetClassPrivate()) output = actor;
            return;
        }

        auto* world = silverfish::shared_loot::stock_prop_container_world(spawner, *loot->PreviousFrame());
        if (world && authority(actor, world) &&
            silverfish::native_zone::visible_actor_level(static_cast<Unreal::AActor*>(actor), world))
            silverfish::native_stock_prop_motion::observe_stock_loot_birth(world, actor);
    }

    std::optional<bool> replenish_enabled(Unreal::UObject* save)
    {
        auto* slot = field<Unreal::FStructProperty>(save, STR("GameRules"));
        auto* type = find<Unreal::UScriptStruct>(
            STR("/Game/Classes/Libraries/Structs/GameMode_Rules_Struct.GameMode_Rules_Struct"));
        auto* setting = type ? field<Unreal::FBoolProperty>(type,
            STR("ReplenishLoot_5_0542042A4D8D98E206019BA9B5A3E23F")) : nullptr;
        if (!slot || !type || slot->GetStruct().Get() != type || !setting) return {};
        return setting->GetPropertyValueInContainer(slot->ContainerPtrToValuePtr<void>(save));
    }

    void scope_stock_crate_activation(Iteration& iteration, Unreal::UObject* library, Unreal::FFrame& frame)
    {
        if (!Unreal::IsInGameThreadRaw() || iteration.OriginalFunctionCallPrevented() ||
            (!silverfish::native_host_resume::ordinary_active() && !silverfish::native_guest_join::ordinary_active())) return;
        auto* previous = frame.PreviousFrame();
        auto* caller = previous ? previous->Node() : nullptr;
        auto* function = frame.Node();
        const auto* lookup = find<Unreal::UFunction>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:Find_ActorOnTempActivations"));
        const auto* mark = find<Unreal::UFunction>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:AddActor_ToTempActivations"));
        if (!caller || (caller != lookup && caller != mark) || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            function != find<Unreal::UFunction>(
                STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:Calc_UniqueID")) ||
            function->GetOuterPrivate() != library->GetClassPrivate() || function->GetNumParms() != 3 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        auto* actor = argument<Unreal::FObjectProperty>(function, STR("Actor"), false, 0);
        auto* output = argument<Unreal::FStrProperty>(function, STR("ID"), true, 2 * sizeof(void*));
        if (!actor || !output || !frame.Locals() || output->GetSize() != sizeof(Unreal::FString)) return;
        auto* crate = Unreal::Cast<Unreal::AActor>(actor->GetObjectPropertyValue(
            actor->ContainerPtrToValuePtr<void>(frame.Locals())));
        auto* base = find<Unreal::UClass>(parent_class);
        if (!live(crate) || !base || !crate->IsA(base) || crate_replenish_mode(crate) != 1) return;
        auto* world = Unreal::Cast<Unreal::UWorld>(object_field(crate->GetLevel(), STR("OwningWorld")));
        auto* driver = object_field(world, STR("NetDriver"));
        if (!live(driver) || object_field(driver, STR("World")) != world) return;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* save = object_field(instance, STR("SaveSlot_Ref"));
        if (!live(save) || save->GetClassPrivate() != find<Unreal::UClass>(save_class)) return;
        const auto key = streamed_crate_activation_key(world, crate);
        if (key.empty()) return;
        auto* destination = find_output(frame, output);
        if (!destination) return;
        const auto expected = crate->GetName() + STR("-") + world->GetName() + STR("-");
        const auto& value = output->GetPropertyValue(destination);
        if (value.Len() == static_cast<int>(expected.size()) && expected == *value)
            output->SetPropertyValue(destination, Unreal::FString{key});
    }

    void capture(Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame, void*)
    {
        auto* function = frame.Node();
        if (!object || !function || !installed.load(std::memory_order_acquire)) return;
        static const Unreal::FName calculate_identity{STR("Calc_UniqueID"), Unreal::FNAME_Add};
        if (function->GetFName() == calculate_identity)
        {
            scope_stock_crate_activation(iteration, object, frame);
            return;
        }
        static const Unreal::FName spawn_object{STR("SpawnObject"), Unreal::FNAME_Add};
        if (function->GetFName() == spawn_object && Unreal::IsInGameThreadRaw())
        {
            if (opening && opening->capture_junk) capture_container_prop(iteration, object, frame, opening);
            else if (silverfish::native_host_resume::ordinary_active()) capture_container_prop(iteration, object, frame, nullptr);
        }
        if (!opening) return;
        if (function == opening->schema.passive)
        {
            override_luck(*opening, iteration, object, frame);
        }
        else if (function == opening->schema.spawn)
        {
            capture_item(*opening, iteration, object, frame);
        }
        else if (opening->schema.find_key && frame.Node() == opening->schema.find_key)
        {
            auto& scope = *opening;
            const auto& schema = scope.schema;
            auto* caller = frame.PreviousFrame();
            const auto* locals = frame.Locals();
            auto* found = find_output(frame, schema.key_found);
            if (!caller || caller->Node() != schema.script || caller->Object() != scope.context.crate ||
                object != schema.key_library || frame.Object() != object || !locals || !found ||
                schema.wanted_key->GetObjectPropertyValue(schema.wanted_key->ContainerPtrToValuePtr<void>(locals)) != schema.key ||
                schema.key_context->GetObjectPropertyValue(schema.key_context->ContainerPtrToValuePtr<void>(locals)) != scope.context.crate ||
                schema.key_world->GetObjectPropertyValue(schema.key_world->ContainerPtrToValuePtr<void>(locals)) != scope.context.crate ||
                ++scope.key_checks != 1 || iteration.OriginalFunctionCallPrevented())
            {
                scope.problem = "stock_container_key_lookup_unverified";
                return;
            }
            // This stock branch only consumes ItemFound. Resolve it against
            // the opener's verified backpack without rebinding the world save.
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented()) schema.key_found->SetPropertyValue(found, true);
            else scope.problem = "stock_container_key_lookup_unverified";
        }
    }

    int result(const Lua& lua, bool ok, std::string_view detail, bool looted = false,
               Address item1 = 0, Address item2 = 0, int trait_calls = 0, bool invoked = false,
               std::span<Unreal::UObject* const> extra_items = {})
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        lua.set_bool(looted);
        lua.set_integer(static_cast<std::int64_t>(item1));
        lua.set_integer(static_cast<std::int64_t>(item2));
        lua.set_integer(trait_calls);
        lua.set_bool(invoked);
        for (auto* item : extra_items) lua.set_integer(static_cast<std::int64_t>(address(item)));
        return static_cast<int>(7 + extra_items.size());
    }

    std::string materialization_failure(const OpenScope& scope, const ContainerActors& actors)
    {
        constexpr auto prefix = "stock_loot_open_spawned_item_unverified:";
        for (std::size_t i = 0; i < actors.size(); ++i)
        {
            auto* actor = actors[i];
            if (actor && std::find(actors.begin(), actors.begin() + i, actor) != actors.begin() + i)
                return std::string(prefix) + "duplicate_child_output:" + scope.item_classes[i];
            if (!scope.produced[i] || authority(actor, scope.context.world)) continue;
            auto* known = actor ? actor : scope.items[i].Get(true);
            const char* cause = "authority_changed";
            if (!known) cause = "stale_weak_object";
            else if (!actor) cause = "pending_kill";
            else if (!live(actor)) cause = "destroyed_or_unreachable";
            else if (!read_bool(actor, STR("bActorIsBeingDestroyed"), false)) cause = "actor_being_destroyed";
            else if (static_cast<Unreal::AActor*>(actor)->GetWorld() != scope.context.world) cause = "world_changed";
            return std::string(prefix) + std::to_string(i + 1) + ":" + cause + ":" + scope.item_classes[i];
        }
        return {};
    }

    template <std::size_t Count>
    bool read_addresses(const Lua& lua, std::array<Address, Count>& addresses)
    {
        for (auto& input_address : addresses)
        {
            if (!lua.is_integer(1)) return false;
            const auto value = lua.get_integer();
            if (value <= 0) return false;
            input_address = static_cast<Address>(value);
        }
        return true;
    }

    struct OpenReceipt
    {
        bool ok{}, looted{}, invoked{};
        std::string detail;
        ContainerActors items{};
        std::size_t slots{};
        int trait_calls{};
        silverfish::shared_loot::JunkSlots junk;
    };

    OpenReceipt open_receipt(bool ok, std::string_view detail, bool looted = false, ContainerActors items = {},
                             std::size_t slots = 0, int trait_calls = 0, bool invoked = false)
    {
        return {ok, looted, invoked, std::string{detail}, items, slots, trait_calls};
    }

    Unreal::UFunction* stock_destroy_actor()
    {
        auto* destroy = find<Unreal::UFunction>(STR("/Script/Engine.Actor:K2_DestroyActor"));
        auto* actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        return destroy && actor_type && destroy->GetOuterPrivate() == actor_type &&
            destroy->HasAnyFunctionFlags(Unreal::FUNC_Native) && !destroy->GetNumParms() &&
            !destroy->GetParmsSize() && !destroy->GetReturnProperty() ? destroy : nullptr;
    }

    void retire_guest_junk(const OpenScope& scope, OpenReceipt& receipt)
    {
        auto* destroy = stock_destroy_actor();
        if (!destroy) return;
        const auto& context = scope.context;
        for (std::size_t index = 0; index < scope.junk.size(); ++index)
        {
            auto* actor = scope.junk[index].Get();
            if (!actor) continue;
            if (scope.junk_world.Get() != context.world || scope.junk_instance.Get() != context.instance ||
                scope.junk_crate.Get() != context.crate || scope.junk_pawn.Get() != context.pawn ||
                scope.junk_save.Get() != context.stock ||
                object_field(context.world, STR("OwningGameInstance")) != context.instance ||
                object_field(context.instance, STR("SaveSlot_Ref")) != context.stock ||
                object_field(context.pawn, STR("Save")) != context.stock) break;
            if (!silverfish::native_stock_prop_motion::eligible_loot_body(context.world, actor)) continue;
            auto name = RC::to_utf8_string(actor->GetClassPrivate()->GetName());
            actor->ProcessEvent(destroy, nullptr);
            auto* remaining = scope.junk[index].Get();
            if (receipt.ok && (!live(remaining) || read_bool(remaining, STR("bActorIsBeingDestroyed"), true)))
                receipt.junk[index] = std::move(name);
        }
    }

    template <bool guest>
    OpenReceipt run_open(const Unreal::TCHAR* stock_path, const std::array<Address, 5>& addresses, bool lucky,
        std::int64_t guest_press, bool force_nonempty, bool pried, std::int64_t power_receipt,
        const ResidentOpen* resident = nullptr)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || opening)
            return open_receipt(false, "native_loot_scope_unavailable");
        latest_roll = {};
        Context context;
        context.lucky = lucky;
        const bool powered = power_receipt > 0;
        if (power_receipt < 0 || (powered && (force_nonempty || pried)))
            return open_receipt(false, "stock_electronic_power_receipt_unavailable");
        if (force_nonempty && pried) return open_receipt(false, "stock_loot_pry_fixture_scope_unavailable");
        if (force_nonempty && !seeded_fixture_enabled())
            return open_receipt(false, "stock_loot_fixture_seed_unavailable");
        auto* phases = resident ? resident->phases : nullptr;
        GuestOpenTiming native_timing;
        GuestOpenTiming* timing{};
        if constexpr (guest)
        {
            if (phases)
            {
                native_timing.qualify_started = timing_us();
                timing = &native_timing;
            }
            else if (guest_press && guest_open_timing_armed)
            {
                guest_open_timing_armed = false;
                guest_open_timing = {guest_press, timing_us()};
                timing = &guest_open_timing;
            }
        }
        if (const auto failure = qualify(stock_path, addresses[0], addresses[1], addresses[2],
                                         addresses[3], addresses[4], context, guest, resident); !failure.empty())
            return open_receipt(false, failure);
        if (timing)
        {
            timing->qualified = timing_us();
            if (phases) phases->qualify_us = timing->qualified - timing->qualify_started;
        }
        Unreal::UClass* key{};
        if (!pried && !powered && context.profile->stock_class->pry_entry && read_bool(context.crate, STR("Locked"), true))
        {
            auto* key_field = field<Unreal::FClassProperty>(context.crate, STR("KeyItem"));
            if (key_field) key = static_cast<Unreal::UClass*>(
                key_field->GetObjectPropertyValue(key_field->ContainerPtrToValuePtr<void>(context.crate)));
            if (!key || !silverfish::loot_escrow::backpack_has_class(context.save, key))
            {
                const bool played = silverfish::shared_loot::jiggle_container_lock(context.crate);
                return open_receipt(false, played ? "stock_vehicle_locked" : "stock_vehicle_lock_unavailable");
            }
        }

        Schema schema;
        if (!bind_schema(context, schema)) return open_receipt(false, "stock_loot_blueprint_schema_unavailable");
        if (key && !bind_key_lookup(key, schema)) return open_receipt(false, "stock_container_key_schema_unavailable");
        auto* opener = pried || powered ? field<Unreal::FObjectProperty>(context.crate, STR("Player")) : nullptr;
        if ((pried || powered) && (!opener || opener->GetPropertyClass().Get() != context.pawn->GetClassPrivate() ||
            schema.script->GetParmsSize() != sizeof(std::int32_t) ||
            !argument<Unreal::FIntProperty>(schema.script, STR("EntryPoint"), false, 0)))
            return open_receipt(false, "stock_loot_deferred_open_schema_unavailable");
        if (pried && (!context.profile->stock_class->pry_entry ||
            !(guest && resident
                ? silverfish::native_loot_crate_input::consume_guest_vehicle_pry(context.crate, context.pawn)
                : silverfish::native_loot_crate_input::consume_vehicle_pry(context.crate, context.pawn))))
            return open_receipt(false, "stock_loot_pry_receipt_unavailable");
        if (powered && (context.save != context.stock || !silverfish::electronic_locker::is_electronic(*context.profile) ||
            !silverfish::electronic_locker::consume_power_open(context.crate, *context.profile, power_receipt)))
            return open_receipt(false, "stock_electronic_power_receipt_unavailable");
        SeedFixture fixture;
        if (force_nonempty)
        {
            if (const auto failure = fixture.bind(context, schema); !failure.empty())
                return open_receipt(false, failure);
        }
        std::optional<GuestCrateActivation> guest_activation;
        if constexpr (guest)
        {
            if (resident && !context.profile->runtime_id && context.crate->HasAnyFlags(Unreal::RF_WasLoaded) &&
                crate_replenish_mode(context.crate) == 1)
            {
                guest_activation.emplace(context);
                if (const auto failure = guest_activation->capture(); !failure.empty())
                    return open_receipt(false, failure);
            }
        }
        if (resident && !silverfish::native_interaction_input::consume_resident_interaction(guest_press))
            return open_receipt(false, "stock_guest_crate_input_unavailable");
        if (!resident && guest_press && !silverfish::native_loot_crate_input::consume_guest_open(
                context.crate, context.pawn, static_cast<std::uint64_t>(guest_press)))
            return open_receipt(false, "stock_guest_crate_input_unavailable");
        OpenParams input;
        schema.opener->SetObjectPropertyValue(schema.opener->ContainerPtrToValuePtr<void>(&input), context.pawn);
        schema.hit_component->SetObjectPropertyValue(schema.hit_component->ContainerPtrToValuePtr<void>(&input), context.box);
        OpenScope scope{context, schema, phases};
        scope.capture_junk = guest && resident && stock_junk_slots(context.profile->stock_class);
        if (scope.capture_junk)
        {
            scope.junk_world = context.world;
            scope.junk_instance = context.instance;
            scope.junk_crate = context.crate;
            scope.junk_pawn = context.pawn;
            scope.junk_save = context.stock;
        }
        if (context.profile->stock_class->armor_first && !scope.armor.predict(context))
            return open_receipt(false, "stock_armor_locker_stream_unavailable");
        if (force_nonempty) scope.fixture = &fixture;
        bool restored = true;
        if (timing)
        {
            timing->stock_started = timing_us();
            if (phases) phases->bind_us = timing->stock_started - timing->qualified;
        }
        {
            ActiveOpen guard(scope);
            if (pried || powered)
            {
                // The delayed entry does not assign the opener the way Interact does.
                opener->SetObjectPropertyValue(opener->ContainerPtrToValuePtr<void>(context.crate), context.pawn);
                auto point = powered ? silverfish::electronic_locker::power_open_entry : context.profile->stock_class->pry_entry;
                context.crate->ProcessEvent(schema.script, &point);
            }
            else context.crate->ProcessEvent(schema.open, &input);
            if (force_nonempty) restored = fixture.restore();
        }
        if (timing)
        {
            timing->stock_returned = timing_us();
            if (phases) phases->stock_us = timing->stock_returned - timing->stock_started;
        }
        // The stock call marks the local SaveSlot. The host adopts the roll and
        // owns that key across visits, while the current guest actor stays looted.
        if constexpr (guest)
            if (guest_activation && !guest_activation->remove_stock_write())
                scope.problem = "stock_guest_crate_activation_cleanup_unverified";

        const bool looted = crate_on_seat(context.crate, context.world, guest, context.profile) &&
            read_bool(context.crate, STR("Looted"), true);
        const bool opener_unchanged = object_field(context.crate, STR("Player")) == context.pawn;
        const bool save_owner_unchanged = object_field(context.world, STR("OwningGameInstance")) == context.instance &&
            object_field(context.instance, STR("SaveSlot_Ref")) == context.stock &&
            object_field(context.pawn, STR("Save")) == context.save;
        const int traits = std::accumulate(scope.rolls.begin(), scope.rolls.end(), scope.accounts);
        if (key && context.profile->stock_class->key_unlock_only)
        {
            auto* spawned = field<Unreal::FIntProperty>(context.crate, STR("SpawnedValue"));
            const bool unlocked = scope.problem.empty() && scope.key_checks == 1 && opener_unchanged && save_owner_unchanged &&
                authority(context.crate, context.world) && read_bool(context.crate, STR("Locked"), false) &&
                read_bool(context.crate, STR("Looted"), false) && spawned && spawned->GetPropertyValueInContainer(context.crate) == 0 &&
                object_field(context.crate, STR("Box")) == context.box && query_collision_enabled(context.box) &&
                traits == 0 && std::ranges::none_of(scope.spawns, [](const auto& spawn) { return spawn.output || spawn.finished; });
            return open_receipt(unlocked, unlocked ? "unlocked" : "stock_secure_locker_unlock_unverified",
                          looted, {}, 0, traits, true);
        }
        ContainerActors items{};
        for (std::size_t index = 0; index < items.size(); ++index) items[index] = scope.items[index].Get();
        auto* first = items[0];
        auto* second = items[1];
        const auto slots = context.profile->stock_class->slots;
        std::string item_problem;
        if (scope.problem.empty())
        {
            if (!restored) scope.problem = "stock_loot_fixture_original_stream_unverified";
            else if (key && scope.key_checks != 1) scope.problem = "stock_container_key_lookup_missing";
            else if (!looted) scope.problem = "stock_loot_open_not_marked_looted";
            else if (pried && !read_bool(context.crate, STR("Locked"), false))
                scope.problem = "stock_loot_pry_lock_not_released";
            else if (!context.guarantee_spawn && !context.profile->stock_class->armor_first && scope.accounts != 1)
                scope.problem = "stock_loot_open_karma_query_unverified";
            else if (!verified_spawn_route(scope))
                scope.problem = "stock_loot_open_roll_calls_unverified";
            else if (!opener_unchanged)
                scope.problem = "stock_loot_open_opener_changed";
            else if (!save_owner_unchanged)
                scope.problem = "stock_loot_open_save_owner_changed";
            else if (item_problem = materialization_failure(scope, items); !item_problem.empty())
                scope.problem = item_problem;
            else if (force_nonempty)
            {
                if (scope.table_draws != std::array{1, 1} || scope.karma_draws != std::array{1, 1} ||
                    scope.rolls[0] != 1 || scope.rolls[1] != 1)
                    scope.problem = "stock_loot_fixture_seed_route_unverified";
                else if (!first && !second)
                    scope.problem = "stock_loot_fixture_no_stock_spawn";
                else if ((first && first->GetClassPrivate() != fixture.selected[0]) ||
                         (second && second->GetClassPrivate() != fixture.selected[1]))
                    scope.problem = "stock_loot_fixture_spawn_class_unverified";
            }
        }
        const bool ok = scope.problem.empty();
        if (ok)
        {
            latest_roll.crate = context.crate;
            latest_roll.pawn = context.pawn;
            latest_roll.save = context.save;
            latest_roll.stock = context.stock;
            latest_roll.items = scope.items;
            latest_roll.produced = scope.produced;
            latest_roll.expires = Clock::now() + std::chrono::seconds(2);
            latest_roll.guest = guest;
            if (resident)
            {
                latest_roll.resident_world = resident->world;
                latest_roll.resident_type = resident->type;
                latest_roll.resident_profile = resident->profile;
            }
        }
        if (timing)
        {
            timing->verified = timing_us();
            if (phases) phases->verify_us = timing->verified - timing->stock_returned;
        }
        const std::string_view detail = force_nonempty ? "opened_fixture_seeded" : "opened";
        auto receipt = open_receipt(ok, ok ? detail : scope.problem, looted, items, slots, traits, true);
        if (scope.capture_junk && std::ranges::any_of(scope.junk, [](const auto& actor) { return actor.Get() != nullptr; }))
            retire_guest_junk(scope, receipt);
        return receipt;
    }

    template <bool guest>
    int open_crate(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || opening)
            return result(lua, false, "native_loot_scope_unavailable");
        const auto argc = lua.get_stack_size();
        if constexpr (guest)
        {
            if ((argc != 8 || !lua.is_integer(8)) &&
                (argc != 7 || !env_flag("SILVERFISH_COOP_HEADLESS") || !env_flag("SILVERFISH_COOP_TITLE_FIXTURES")))
                return result(lua, false, "stock_guest_crate_input_unavailable");
        }
        if (argc < 7 || argc > 10 || !lua.is_string(1) || !lua.is_bool(7) || (!guest && argc >= 8 && !lua.is_bool(8)) ||
            (argc >= 9 && !lua.is_bool(9)) || (argc == 10 && !lua.is_integer(10)))
            return result(lua, false, "native_loot_exact_open_arguments_required");
        const auto crate_path = lua.get_string();
        std::array<Address, 5> addresses{};
        if (!crate_path.starts_with("/Game/") || crate_path.size() > 1024 || crate_path.find('\0') != std::string::npos ||
            !read_addresses(lua, addresses))
            return result(lua, false, "native_loot_exact_open_arguments_required");
        const bool lucky = lua.get_bool();
        const auto guest_press = guest && argc == 8 ? lua.get_integer() : 0;
        if (guest && argc == 8 && guest_press <= 0) return result(lua, false, "stock_guest_crate_input_unavailable");
        const bool force_nonempty = !guest && argc >= 8 && lua.get_bool();
        const bool pried = argc >= 9 && lua.get_bool();
        const std::int64_t power_receipt = argc == 10 ? lua.get_integer() : 0;
        if (argc == 10 && power_receipt <= 0)
            return result(lua, false, "stock_electronic_power_receipt_unavailable");
        const auto stock_path = RC::to_generic_string(crate_path);
        const auto opened = run_open<guest>(stock_path.c_str(), addresses, lucky, guest_press,
                                             force_nonempty, pried, power_receipt);
        const auto extra = opened.slots > 2 ? std::span<Unreal::UObject* const>{opened.items}.subspan(2, opened.slots - 2)
                                           : std::span<Unreal::UObject* const>{};
        return result(lua, opened.ok, opened.detail, opened.looted, address(opened.items[0]),
                      address(opened.items[1]), opened.trait_calls, opened.invoked, extra);
    }

    int describe_loot_roll(const Lua& lua)
    {
        using namespace silverfish::shared_loot;
        const auto argc = lua.get_stack_size();
        if (!Unreal::IsInGameThreadRaw() || argc < 2 || argc > max_container_slots + 1 || !lua.is_integer(1))
            return 0;
        const auto crate = lua.get_integer();
        if (crate <= 0) return 0;
        const auto slots = static_cast<std::size_t>(argc - 1);
        ContainerAddresses addresses{};
        for (auto& value : std::span{addresses}.first(slots))
        {
            if (!lua.is_integer(1)) return 0;
            const auto input = lua.get_integer();
            if (input < 0) return 0;
            value = static_cast<Address>(input);
        }
        EscrowOwner owner;
        ContainerActors actors{};
        auto* base = find<Unreal::UClass>(item_class);
        if (!base || !verified_escrow_roll(static_cast<Address>(crate), addresses, slots, owner, actors, false))
            return 0;

        struct Item
        {
            std::string name, class_path;
            std::array<double, 9> transform{};
            std::int32_t ammo{};
        };
        std::array<Item, max_container_slots> items;
        for (std::size_t i = 0; i < slots; ++i)
        {
            auto* object = actors[i];
            if (!object) continue;
            if (!authority(object, owner.world) || !object->IsA(base)) return 0;
            auto* actor = static_cast<Unreal::AActor*>(object);
            const auto location = actor->K2_GetActorLocation();
            const auto rotation = actor->K2_GetActorRotation();
            const auto scale = actor->GetActorScale3D();
            auto& item = items[i];
            item.transform = {location.X(), location.Y(), location.Z(), rotation.GetPitch(), rotation.GetYaw(),
                              rotation.GetRoll(), scale.X(), scale.Y(), scale.Z()};
            if (!std::ranges::all_of(item.transform, [](double value) { return std::isfinite(value); })) return 0;
            item.name = RC::to_utf8_string(actor->GetFullName());
            item.class_path = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
            if (!silverfish::content_paths::item_class(std::string_view{item.class_path})) return 0;
            if (auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo")))
                item.ammo = ammo->GetPropertyValueInContainer(actor);
        }

        auto* stack = lua.get_lua_state();
        lua_createtable(stack, static_cast<int>(slots), 0);
        for (std::size_t i = 0; i < slots; ++i)
        {
            if (!actors[i]) continue;
            const auto& item = items[i];
            lua_createtable(stack, 0, 4);
            lua.set_string(item.name);
            lua_setfield(stack, -2, "actor");
            lua.set_string(item.class_path);
            lua_setfield(stack, -2, "class_path");
            lua.set_integer(item.ammo);
            lua_setfield(stack, -2, "ammo");
            lua_createtable(stack, static_cast<int>(item.transform.size()), 0);
            for (std::size_t component = 0; component < item.transform.size(); ++component)
            {
                lua.set_number(item.transform[component]);
                lua_rawseti(stack, -2, static_cast<lua_Integer>(component + 1));
            }
            lua_setfield(stack, -2, "transform");
            lua_rawseti(stack, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    int seed_result(const Lua& lua, bool ok, std::string_view detail)
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        return 2;
    }

    int seed_lucky_looter(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || opening || !env_flag("SILVERFISH_COOP_NATIVE_FIXTURES"))
            return seed_result(lua, false, "native_loot_lucky_fixture_unavailable");
        std::array<Address, 3> addresses{};
        if (lua.get_stack_size() != 3 || !read_addresses(lua, addresses) || addresses[1] == addresses[2])
            return seed_result(lua, false, "native_loot_exact_detached_guest_required");

        Context context;
        if (!qualify_authored_opener(addresses[0], addresses[1], addresses[2], context))
            return seed_result(lua, false, "native_loot_exact_detached_guest_required");

        auto* character_type = find<Unreal::UScriptStruct>(character_type_path);
        auto* character = field<Unreal::FStructProperty>(context.save, STR("Character"));
        auto* effects = field<Unreal::FArrayProperty>(character_type, permanent_effects_name);
        auto* entry = effects ? Unreal::CastField<Unreal::FNameProperty>(effects->GetInner()) : nullptr;
        if (!character_type || !character || character->GetStruct().Get() != character_type || !entry ||
            character->GetOffset_Internal() != 0x210 || effects->GetOffset_Internal() != 0xb0 ||
            entry->GetArrayDim() != 1 || entry->GetOffset_Internal() != 0)
            return seed_result(lua, false, "native_loot_lucky_trait_schema_unavailable");

        const Unreal::FName lucky{STR("LuckyLooter"), Unreal::FNAME_Find};
        if (lucky.IsNone() || lucky.ToString() != STR("LuckyLooter"))
            return seed_result(lua, false, "native_loot_lucky_trait_name_unavailable");
        auto* guest_character = character->ContainerPtrToValuePtr<void>(context.save);
        auto* host_character = character->ContainerPtrToValuePtr<void>(context.stock);
        auto* guest_address = effects->ContainerPtrToValuePtr<void>(guest_character);
        auto* host_address = effects->ContainerPtrToValuePtr<void>(host_character);
        if (guest_address == host_address) return seed_result(lua, false, "native_loot_lucky_trait_save_alias");
        Unreal::FScriptArrayHelper guest(effects, guest_address);
        Unreal::FScriptArrayHelper host(effects, host_address);
        const auto guest_count = guest.Num();
        const auto host_count = host.Num();
        if (guest_count < 0 || guest_count > max_effects || host_count < 0 || host_count > max_effects ||
            (guest_count && host_count && guest.GetRawPtr(0) == host.GetRawPtr(0)))
            return seed_result(lua, false, "native_loot_lucky_trait_array_unavailable");

        std::array<Unreal::FName, max_effects> previous_guest{}, previous_host{};
        for (int index = 0; index < guest_count; ++index)
        {
            const auto value = entry->GetPropertyValue(guest.GetRawPtr(index));
            if (value == lucky) return seed_result(lua, true, "present");
            previous_guest[static_cast<std::size_t>(index)] = value;
        }
        if (guest_count == max_effects) return seed_result(lua, false, "native_loot_lucky_trait_array_full");
        for (int index = 0; index < host_count; ++index)
            previous_host[static_cast<std::size_t>(index)] = entry->GetPropertyValue(host.GetRawPtr(index));

        const auto appended = guest.AddValue();
        if (appended != guest_count || guest.Num() != guest_count + 1)
            return seed_result(lua, false, "mutation_unverified_native_loot_lucky_append");
        entry->SetPropertyValue(guest.GetRawPtr(appended), lucky);

        Context current;
        current.world = context.world;
        if (!qualify_opener(addresses[0], addresses[1], addresses[2], current).empty() ||
            current.instance != context.instance || current.controller != context.controller ||
            current.player != context.player || host.Num() != host_count || guest.Num() != guest_count + 1 ||
            entry->GetPropertyValue(guest.GetRawPtr(appended)) != lucky)
            return seed_result(lua, false, "mutation_unverified_native_loot_lucky_ownership_or_count");
        for (int index = 0; index < guest_count; ++index)
        {
            if (entry->GetPropertyValue(guest.GetRawPtr(index)) != previous_guest[static_cast<std::size_t>(index)])
                return seed_result(lua, false, "mutation_unverified_native_loot_lucky_guest_readback");
        }
        for (int index = 0; index < host_count; ++index)
        {
            if (entry->GetPropertyValue(host.GetRawPtr(index)) != previous_host[static_cast<std::size_t>(index)])
                return seed_result(lua, false, "mutation_unverified_native_loot_lucky_host_readback");
        }
        return seed_result(lua, true, "seeded");
    }
    using StockLootWeights = std::unordered_map<Unreal::UClass*, double>;

    bool read_loot_weights(Unreal::FMapProperty* property, const void* container, Unreal::UClass* item_base,
                           StockLootWeights& weights)
    {
        if (!property || !container || !item_base) return false;
        auto* key = Unreal::CastField<Unreal::FClassProperty>(property->GetKeyProp());
        auto* weight = Unreal::CastField<Unreal::FDoubleProperty>(property->GetValueProp());
        if (!key || key->GetMetaClass().Get() != item_base || key->GetOffset_Internal() != 0 ||
            key->GetSize() != sizeof(void*) || !weight || weight->GetSize() != sizeof(double)) return false;
        const auto layout = Unreal::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), weight->GetSize(), weight->GetMinAlignment());
        const auto offset = weight->GetOffset_Internal();
        if (offset != 0 && offset != layout.ValueOffset) return false;

        const auto* map = property->ContainerPtrToValuePtr<Unreal::FScriptMap>(container);
        const auto count = map->Num();
        const auto maximum = map->GetMaxIndex();
        if (count < 1 || count > maximum || maximum > 128) return false;
        for (int index = 0; index < maximum; ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* entry = static_cast<const std::byte*>(map->GetData(index, layout));
            if (!entry) return false;
            auto* type = Unreal::Cast<Unreal::UClass>(key->GetObjectPropertyValue(entry));
            const auto value = weight->GetPropertyValue(entry + layout.ValueOffset);
            if (!live(type) || !type->IsChildOf(item_base) || !std::isfinite(value) || value <= 0.0 ||
                !weights.emplace(type, value).second) return false;
        }
        return weights.size() == static_cast<std::size_t>(count);
    }

    Unreal::UDataTable* stock_loot_table(Unreal::FMapProperty*& weights)
    {
        constexpr auto loot_table_path = STR("/Game/Classes/Libraries/DataTables/LootTables_DT.LootTables_DT");
        auto* table_class = find<Unreal::UClass>(STR("/Script/Engine.DataTable"));
        auto* loot = find<Unreal::UDataTable>(loot_table_path);
        auto* row_type = find<Unreal::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/LootTable_Struct.LootTable_Struct"));
        weights = field<Unreal::FMapProperty>(row_type, STR("LootMap_11_CA9A8DCF42896A52267711B3383A0F7A"));
        return live(loot) && table_class && loot->GetClassPrivate() == table_class && row_type &&
               loot->GetRowStruct().Get() == row_type && weights ? loot : nullptr;
    }

    bool add_stock_item_weights(const StockLootWeights& source, double multiplier, StockLootWeights& expected)
    {
        for (const auto& [type, weight] : source)
        {
            auto* defaults = type->GetClassDefaultObject().Get();
            auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
            if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !category) return false;
            const auto value = category->GetPropertyValueInContainer(defaults);
            // The stock controller places weapons and body armor in separate maps.
            if (value != 4 && value != 7) expected.insert_or_assign(type, weight * multiplier);
        }
        return true;
    }

    std::string_view verify_lab_cabinet_loot(Unreal::UObject* cabinet, Unreal::FMapProperty* items)
    {
        constexpr auto controller_path = STR("/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P:PersistentLevel.DynaimicSpawnControler_BP_C_1");
        constexpr auto controller_type = STR("/Game/Classes/Actors/DynaimicSpawnControler_BP.DynaimicSpawnControler_BP_C");
        constexpr auto region_table_path = STR("/Game/Classes/Libraries/DataTables/Region_SpawnPool_DT.Region_SpawnPool_DT");
        auto* world = static_cast<Unreal::AActor*>(cabinet)->GetWorld();
        auto* controller = silverfish::native_zone::find_level_actor(world, RC::to_utf8_string(controller_path));
        auto* controller_class = find<Unreal::UClass>(controller_type);
        if (!live(controller) || !controller_class || controller->GetClassPrivate() != controller_class ||
            !live(world) || controller->GetWorld() != world || controller->GetLevel() != object_field(world, STR("PersistentLevel")))
            return "cabinet_lab_loot_controller";

        auto* handle_type = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* spawn_table = field<Unreal::FStructProperty>(controller, STR("SpawnTable"));
        auto* table_field = field<Unreal::FObjectProperty>(handle_type, STR("DataTable"));
        auto* row_field = field<Unreal::FNameProperty>(handle_type, STR("RowName"));
        auto* table_class = find<Unreal::UClass>(STR("/Script/Engine.DataTable"));
        auto* region = find<Unreal::UObject>(region_table_path);
        const Unreal::FName lab_row{STR("Lab_E206"), Unreal::FNAME_Find};
        if (!handle_type || !spawn_table || spawn_table->GetStruct().Get() != handle_type || !table_class ||
            !table_field || table_field->GetPropertyClass().Get() != table_class || !row_field || lab_row.IsNone() ||
            !live(region) || region->GetClassPrivate() != table_class)
            return "cabinet_lab_loot_source_schema";
        const void* handle = spawn_table->ContainerPtrToValuePtr<void>(controller);
        if (table_field->GetObjectPropertyValue(table_field->ContainerPtrToValuePtr<void>(handle)) != region ||
            row_field->GetPropertyValueInContainer(handle) != lab_row) return "cabinet_lab_loot_source_changed";

        auto* region_modifier = field<Unreal::FDoubleProperty>(cabinet, STR("RegionSpawnMod"));
        if (!read_bool(cabinet, STR("ForceOverride_MapLootTables"), false) || !region_modifier ||
            region_modifier->GetPropertyValueInContainer(cabinet) != 1.0) return "cabinet_lab_loot_mode_changed";
        Unreal::FMapProperty* loot_weights{};
        auto* table = stock_loot_table(loot_weights);
        auto* item_base = find<Unreal::UClass>(item_class);
        if (!table || !item_base) return "cabinet_lab_loot_table_schema";

        struct WeightedRow { const Unreal::TCHAR* name; double multiplier; std::size_t count; };
        constexpr std::array rows{WeightedRow{STR("Security_Basic"), 0.5, 12}, WeightedRow{STR("LabSupplies"), 1.0, 47}};
        StockLootWeights expected;
        // Stock Configure_LootTables overwrites duplicate class weights with the later region row.
        for (const auto& row : rows)
        {
            const Unreal::FName name{row.name, Unreal::FNAME_Find};
            const auto* data = name.IsNone() ? nullptr : table->FindRowUnchecked(name);
            StockLootWeights weights;
            if (!read_loot_weights(loot_weights, data, item_base, weights) || weights.size() != row.count)
                return "cabinet_lab_loot_table_row";
            if (!add_stock_item_weights(weights, row.multiplier, expected)) return "cabinet_lab_loot_item_category";
        }
        StockLootWeights active;
        if (!read_loot_weights(items, cabinet, item_base, active)) return "cabinet_lab_loot_items_schema";
        return active == expected ? std::string_view{} : "cabinet_lab_loot_items_changed";
    }

    std::string_view verify_office_desk_loot(Unreal::UObject* desk, Unreal::FMapProperty* items)
    {
        Unreal::FMapProperty* loot_weights{};
        auto* table = stock_loot_table(loot_weights);
        auto* item_base = find<Unreal::UClass>(item_class);
        if (!table || !item_base) return "desk_office_loot_schema";
        if (!read_bool(desk, STR("ForceOverride_MapLootTables"), false)) return "desk_office_loot_mode";
        const Unreal::FName row_name{STR("Office"), Unreal::FNAME_Find};
        const auto* row = row_name.IsNone() ? nullptr : table->FindRowUnchecked(row_name);
        StockLootWeights weights, expected, active;
        if (!read_loot_weights(loot_weights, row, item_base, weights) || weights.size() != 38 ||
            !add_stock_item_weights(weights, 1.0, expected)) return "desk_office_loot_row";
        if (!read_loot_weights(items, desk, item_base, active)) return "desk_office_loot_items_schema";
        return active == expected ? std::string_view{} : "desk_office_loot_items_changed";
    }

    bool verify_office_desk_scene(Unreal::UObject* desk)
    {
        auto* component_type = find<Unreal::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        auto* frame_mesh = find<Unreal::UObject>(STR("/Game/Assets/StaticMeshes/Mesh_Misc/SM_Loot_Desk.SM_Loot_Desk"));
        auto* door_mesh = find<Unreal::UObject>(STR("/Game/Assets/StaticMeshes/Mesh_Misc/SM_Loot_Desk_Door_L.SM_Loot_Desk_Door_L"));
        auto* frame = object_field(desk, STR("SM_Prop_Cabinet_Small_02"));
        auto* first = object_field(desk, STR("SM_Prop_Cabinet_Small_Door_01"));
        auto* second = object_field(desk, STR("SM_Prop_Cabinet_Small_Door_02"));
        const auto mesh = [&](Unreal::UObject* component, Unreal::UObject* stock) {
            return component_type && live(stock) && live(component) && component->GetClassPrivate() == component_type &&
                   component->GetOuterPrivate() == desk && object_field(component, STR("StaticMesh")) == stock;
        };
        if (frame == first || frame == second || first == second || !mesh(frame, frame_mesh) ||
            !mesh(first, door_mesh) || !mesh(second, door_mesh) ||
            object_field(first, STR("AttachParent")) != frame || object_field(second, STR("AttachParent")) != frame)
            return false;
        if (read_bool(desk, STR("Looted"), true)) return true;
        auto* box_type = find<Unreal::UClass>(STR("/Script/Engine.BoxComponent"));
        auto* box = object_field(desk, STR("Box"));
        return box_type && live(box) && box->GetClassPrivate() == box_type && box->GetOuterPrivate() == desk &&
               object_field(box, STR("AttachParent")) == frame;
    }
}

namespace silverfish::shared_loot
{
    bool is_resident_vehicle(const authored_loot::Profile& profile)
    {
        return !profile.runtime_id &&
            (profile.stock_class == &authored_loot::car_01 || profile.stock_class == &authored_loot::car_02);
    }

    namespace
    {
        bool vehicle_roll_valid(const authored_loot::Profile& profile, double roll)
        {
            return is_resident_vehicle(profile) && std::isfinite(roll) &&
                roll >= 85. && roll <= (profile.stock_class == &authored_loot::car_01 ? 93. : 91.);
        }

        Unreal::UObject* vehicle_lid(Unreal::UObject* actor)
        {
            auto* value = object_field(actor, STR("SM_Prop_Cabinet_Small_Door_01"));
            return live(value) && value->GetOuterPrivate() == actor &&
                value->GetClassPrivate() == find<Unreal::UClass>(STR("/Script/Engine.StaticMeshComponent")) ? value : nullptr;
        }

        std::optional<Unreal::FRotator> vehicle_lid_rotation(Unreal::UObject* lid)
        {
            auto* rotation = field<Unreal::FStructProperty>(lid, STR("RelativeRotation"));
            if (!rotation || rotation->GetSize() != sizeof(Unreal::FRotator) ||
                rotation->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Rotator"))) return {};
            return *rotation->ContainerPtrToValuePtr<Unreal::FRotator>(lid);
        }

        std::optional<double> observed_vehicle_lid(Unreal::UObject* actor, const authored_loot::Profile& profile)
        {
            const auto rotation = vehicle_lid_rotation(vehicle_lid(actor));
            if (!rotation || !vehicle_roll_valid(profile, rotation->GetRoll()) ||
                std::abs(rotation->GetPitch()) >= .05 || std::abs(rotation->GetYaw()) >= .05) return {};
            return rotation->GetRoll();
        }

        struct HostVehicleLid
        {
            Unreal::FWeakObjectPtr world, actor;
            std::string name;
            Clock::time_point expires{};
        };
        HostVehicleLid host_vehicle_lid;

        struct GuestVehicleMotion
        {
            Unreal::FWeakObjectPtr actor;
            Clock::time_point started{};
            std::optional<double> target;
        };
        std::array<GuestVehicleMotion, 8> guest_vehicle_motions;

        void remember_guest_vehicle_motion(Unreal::UObject* actor, std::optional<double> target)
        {
            const auto slot = std::ranges::min_element(guest_vehicle_motions, {}, &GuestVehicleMotion::started);
            *slot = {actor, Clock::now(), target};
        }

        bool guest_vehicle_moving(Unreal::UObject* actor)
        {
            const auto active = std::ranges::find(guest_vehicle_motions, actor,
                [](const auto& row) { return row.actor.Get(); });
            if (active == guest_vehicle_motions.end()) return false;
            const auto elapsed = Clock::now() - active->started;
            if (!active->target) return elapsed < std::chrono::milliseconds{450};
            const auto position = vehicle_lid_rotation(vehicle_lid(actor));
            return elapsed < std::chrono::seconds{2} &&
                (!position || std::abs(position->GetRoll() - *active->target) >= .01);
        }

        struct VehicleLidTarget;
        thread_local VehicleLidTarget* active_vehicle_lid{};
        struct VehicleLidTarget
        {
            Unreal::FWeakObjectPtr actor, component;
            std::optional<double> roll;
            bool seen{};

            VehicleLidTarget(Unreal::UObject* crate, Unreal::UObject* lid) : actor(crate), component(lid)
            {
                active_vehicle_lid = this;
            }

            ~VehicleLidTarget() { active_vehicle_lid = nullptr; }
        };

        bool has_stock_clear(const authored_loot::StockClass* family)
        {
            // These ClearLoot graphs retire Box and animate the lid without rolling loot.
            static constexpr std::array families{
                &authored_loot::toolbox, &authored_loot::small_crate, &authored_loot::suitcase,
                &authored_loot::cargo_crate, &authored_loot::small_cabinet, &authored_loot::large_cabinet,
                &authored_loot::trunk, &authored_loot::fridge, &authored_loot::wardrobe, &authored_loot::gun_wardrobe,
                &authored_loot::artifact_chest, &authored_loot::large_crate, &authored_loot::cult_large_crate,
                &authored_loot::weapon_crate, &authored_loot::cult_crate, &authored_loot::loot_stash,
                &authored_loot::office_desk, &authored_loot::fancy_cabinet, &authored_loot::low_table,
                &authored_loot::tool_cabinet, &authored_loot::medical_cabinet, &authored_loot::shelf_cabinet,
                &authored_loot::armor_locker,
                &authored_loot::small_locker, &authored_loot::secure_locker, &authored_loot::dumpster,
            };
            return std::ranges::find(families, family) != families.end();
        }

        bool discoverable_container_family(const authored_loot::StockClass* stock, bool placed)
        {
            const auto* presentation = authored_loot::presentation_for(stock);
            const bool vehicle = stock == &authored_loot::car_01 || stock == &authored_loot::car_02;
            const bool supported_lock = placed && (stock == &authored_loot::small_locker || vehicle);
            // ClearLoot handles the observer's lid animation for supported containers.
            const bool needs_lid_projection = presentation && presentation->random_lid && !has_stock_clear(stock)
                && !(placed && vehicle);
            return (!stock->pry_entry || supported_lock) && !needs_lid_projection;
        }

        const authored_loot::Profile* resident_crate_profile(Unreal::UObject* actor, Unreal::UWorld* world,
            bool include_vehicle = false)
        {
            if (!live(actor)) return nullptr;
            const auto* profile = actor->HasAnyFlags(Unreal::RF_WasLoaded)
                ? authored_profile(actor) : resident_runtime_profile(actor);
            if (!profile) return nullptr;
            const auto* type = profile->stock_class;
            const bool ordinary_lock = type == &authored_loot::small_locker || type == &authored_loot::secure_locker ||
                type == &authored_loot::armor_locker;
            if ((type->pry_entry && !ordinary_lock && !(include_vehicle && is_resident_vehicle(*profile))) ||
                electronic_locker::is_electronic(*profile)) return nullptr;
            return checked_crate_world(actor, profile, world) ? profile : nullptr;
        }

        const authored_loot::Profile* resident_crate_at_box(Unreal::UWorld* world, Unreal::UObject* box,
            bool include_vehicle = false)
        {
            if (!live(box)) return nullptr;
            auto* actor = box->GetOuterPrivate();
            const auto* profile = resident_crate_profile(actor, world, include_vehicle);
            if (!profile || object_field(actor, STR("Box")) != box ||
                (profile->discovery_index && !profile->runtime_id && !check_crate_settings(actor, profile)) ||
                (profile->stock_class->pry_entry && !has_stock_clear(profile->stock_class) &&
                    !(include_vehicle && is_resident_vehicle(*profile)) &&
                    !read_bool(actor, STR("Locked"), false))) return nullptr;
            return profile;
        }
    }

    bool is_known_resident_crate_press(Unreal::UWorld* world, Unreal::UObject* box, bool host)
    {
        return Unreal::IsInGameThreadRaw() && world && resident_crate_at_box(world, box, host);
    }

    std::string resident_crate_press_name(Unreal::UWorld* world, Unreal::UObject* box, bool host)
    {
        if (!Unreal::IsInGameThreadRaw() || !world) return {};
        const auto* profile = resident_crate_at_box(world, box, host);
        return profile ? resident_container_name(box->GetOuterPrivate(), *profile) : std::string{};
    }

    std::string resident_crate_identity(Unreal::UWorld* world, Unreal::UObject* crate)
    {
        const auto* profile = world ? resident_crate_profile(crate, world, true) : nullptr;
        return profile ? resident_container_name(crate, *profile) : std::string{};
    }

    std::size_t resident_crate_capacity(Unreal::UWorld* world, Unreal::UObject* crate, std::optional<double> vehicle_roll)
    {
        if (!Unreal::IsInGameThreadRaw() || !world) return 0;
        const auto* profile = resident_crate_profile(crate, world, vehicle_roll.has_value());
        if (!profile || !crate_on_seat(crate, world, false, profile) ||
            (vehicle_roll && !vehicle_roll_valid(*profile, *vehicle_roll)) || !check_crate_settings(crate, profile))
            return 0;
        return profile->stock_class->slots;
    }

    std::optional<double> settled_resident_guest_vehicle_lid(Unreal::UWorld* world, Unreal::UObject* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !actor || guest_vehicle_moving(actor)) return {};
        const auto* profile = resident_crate_profile(actor, world, true);
        if (!profile || !is_resident_vehicle(*profile) || !crate_on_seat(actor, world, true, profile) ||
            !read_bool(actor, STR("Looted"), true) || !read_bool(actor, STR("Locked"), false)) return {};
        return observed_vehicle_lid(actor, *profile);
    }

    Unreal::UObject* find_resident_crate(Unreal::UWorld* world, std::string_view name, bool include_vehicle)
    {
        const auto space = name.find(' ');
        if (!Unreal::IsInGameThreadRaw() || !world || space == name.npos || name.size() > max_container_identity ||
            name.find_first_of("\t\r\n") != name.npos) return nullptr;
        auto source = name.substr(name.rfind(' ') + 1);
        if (source.starts_with("runtime:")) return find_runtime_container(world, name);
        auto* actor = [&]() -> Unreal::AActor* {
            const auto separator = source.find('|');
            if (separator == source.npos) return native_zone::find_level_actor(world, source);
            if (source.substr(0, separator) != session_observation::world_package(world)) return nullptr;
            return native_zone::find_streamed_level_actor(world, source.substr(separator + 1));
        }();
        const auto* profile = resident_crate_profile(actor, world, include_vehicle);
        if (!profile || resident_container_name(actor, *profile) != name) return nullptr;
        remember_resident_placement(world, actor, *profile, name);
        return actor;
    }

    std::wstring timed_crate_activation_key(Unreal::UWorld* world, Unreal::UObject* crate)
    {
        auto* actor = Unreal::Cast<Unreal::AActor>(crate);
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(actor)) return {};
        if (actor->GetLevel() != object_field(world, STR("PersistentLevel")))
            return streamed_crate_activation_key(world, actor);
        return RC::to_wstring(native_authored_pickup::pickup_flag(actor, world));
    }

    CrateReplenishment resident_crate_replenishment(Unreal::UWorld* world, Unreal::UObject* save, std::string_view name)
    {
        using Result = CrateReplenishment;
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(save) ||
            save->GetClassPrivate() != find<Unreal::UClass>(save_class)) return Result::unavailable;
        if (restore_detached_crate_roll(world, save, name)) return Result::retained;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* crate = Unreal::Cast<Unreal::AActor>(find_resident_crate(world, name, true));
        if (!live(instance) || object_field(instance, STR("SaveSlot_Ref")) != save ||
            !crate_on_seat(crate, world, false, nullptr) || !crate->HasAnyFlags(Unreal::RF_WasLoaded) ||
            crate_level_world(crate) != world || object_field(crate, STR("As Game Instance FP")) != instance)
            return Result::unavailable;
        const auto mode = crate_replenish_mode(crate);
        auto* looted = field<Unreal::FBoolProperty>(crate, STR("Looted"));
        const auto enabled = replenish_enabled(save);
        if (!mode || *mode > 2 || !looted || !enabled) return Result::unavailable;
        if (*mode != 1 || !*enabled || looted->GetPropertyValueInContainer(crate)) return Result::retained;
        auto* value = field<Unreal::FIntProperty>(crate, STR("SpawnedValue"));
        auto* box = object_field(crate, STR("Box"));
        if (!value || value->GetPropertyValueInContainer(crate) != 0 || !live(box) ||
            box->GetOuterPrivate() != crate || box->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.BoxComponent")) ||
            !query_collision_enabled(box)) return Result::unavailable;
        const TemporaryActivations activations{field<Unreal::FArrayProperty>(save, STR("TempActivations"))};
        if (!activations) return Result::unavailable;
        const Unreal::FWeakObjectPtr crate_ref{crate}, world_ref{world}, instance_ref{instance}, save_ref{save};
        const auto id = timed_crate_activation_key(world, crate);
        if (id.empty() || crate_ref.Get() != crate || world_ref.Get() != world || instance_ref.Get() != instance ||
            save_ref.Get() != save || crate_level_world(crate) != world || object_field(instance, STR("SaveSlot_Ref")) != save)
            return Result::unavailable;
        auto rows = activations.rows(save);
        if (rows.Num() < 0 || rows.Num() > TemporaryActivations::max_count) return Result::unavailable;
        return activations.find(rows, id) < 0 ? Result::replenished : Result::retained;
    }

    static std::wstring named_crate_activation(std::string_view area, std::string_view name)
    {
        const auto space = name.rfind(' ');
        if (space == name.npos || name.size() > max_container_identity) return {};
        const auto source = name.substr(space + 1);
        const auto separator = source.find('|');
        if (separator == source.npos || source.substr(0, separator) != area) return {};
        return streamed_crate_activation_key(area, RC::to_wstring(source.substr(separator + 1)));
    }

    static CrateReplenishment read_streamed_crate_roll(Unreal::UWorld* world, Unreal::UObject* save, std::wstring_view key)
    {
        using Result = CrateReplenishment;
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(save) || key.empty() ||
            save->GetClassPrivate() != find<Unreal::UClass>(save_class)) return Result::unavailable;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        if (!live(instance) || object_field(instance, STR("SaveSlot_Ref")) != save) return Result::unavailable;
        const auto enabled = replenish_enabled(save);
        if (!enabled) return Result::unavailable;
        if (!*enabled) return Result::retained;
        const TemporaryActivations activations{field<Unreal::FArrayProperty>(save, STR("TempActivations"))};
        if (!activations) return Result::unavailable;
        auto rows = activations.rows(save);
        if (rows.Num() < 0 || rows.Num() > TemporaryActivations::max_count) return Result::unavailable;
        return activations.find(rows, key) >= 0 ? Result::retained : Result::expired;
    }

    bool capturing_resident_vehicle_lid()
    {
        return active_vehicle_lid && opening;
    }

    void capture_resident_vehicle_lid(Unreal::UObject* actor, Unreal::UObject* component,
        const std::array<double, 3>& location, const std::array<double, 3>& rotation, float seconds)
    {
        if (!capturing_resident_vehicle_lid() || !actor || !component) return;
        auto& target = *active_vehicle_lid;
        const auto& context = opening->context;
        if (target.actor.Get() != actor || target.component.Get() != component || context.crate != actor ||
            object_field(actor, STR("SM_Prop_Cabinet_Small_Door_01")) != component ||
            component->GetOuterPrivate() != actor || std::abs(seconds - .3f) >= .002f ||
            !vehicle_roll_valid(*context.profile, rotation[2]) ||
            std::abs(rotation[0]) >= .05 || std::abs(rotation[1]) >= .05) return;
        auto* relative = field<Unreal::FStructProperty>(component, STR("RelativeLocation"));
        if (!relative || relative->GetSize() != sizeof(Unreal::FVector) ||
            relative->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Vector"))) return;
        const auto& actual = *relative->ContainerPtrToValuePtr<Unreal::FVector>(component);
        if (!(std::hypot(actual.X() - location[0], actual.Y() - location[1], actual.Z() - location[2]) < .05))
            return;
        // Both cooked trunk classes dispatch one stock move for the exact lid.
        if (target.seen) target.roll.reset();
        else target.roll = rotation[2];
        target.seen = true;
    }

    template <bool guest>
    static std::optional<ResidentRoll> open_resident_crate_on_seat(Unreal::UWorld* world,
        const native_interaction_input::ResidentPress& press, Unreal::UObject* save, ResidentOpenPhases* phases)
    {
        const auto admission_started = phases ? timing_us() : 0;
        if (phases) *phases = {};
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            opening || !world || !live(press.component) || !live(press.pawn)) return {};
        auto* actor = press.component->GetOuterPrivate();
        const auto* profile = resident_crate_at_box(world, press.component, true);
        if (!profile) return {};
        const auto current = native_interaction_input::peek_resident_interaction();
        if (!current || current->sequence != press.sequence || current->component != press.component ||
            current->pawn != press.pawn) return {};
        if constexpr (!guest)
            if (!current->host_crate || !current->host_crate_published) return {};
        ResidentRoll report{actor, resident_container_name(actor, *profile)};
        if (report.name.empty() || report.name.size() > max_container_identity) return {};
        remember_resident_placement(world, static_cast<Unreal::AActor*>(actor), *profile, report.name);
        report.vehicle = is_resident_vehicle(*profile);
        const auto trait_started = phases ? timing_us() : 0;
        if (phases)
        {
            phases->sequence = press.sequence;
            phases->admission_us = trait_started - admission_started;
        }
        static const Unreal::FName lucky{STR("LuckyLooter"), Unreal::FNAME_Add};
        report.trait = native_enemy_loot::save_passive_source(save, lucky);
        if (phases) phases->trait_us = timing_us() - trait_started;
        if (report.trait.empty())
        {
            report.error = "native_loot_trait_schema_unavailable";
            return report;
        }
        const bool vehicle_pry = report.vehicle && (guest ? current->guest_vehicle_pry : current->host_vehicle_pry);
        const ResidentOpen resident{world, actor, press.pawn, actor->GetClassPrivate(), profile, phases};
        std::optional<VehicleLidTarget> target;
        if (report.vehicle)
            if (auto* component = vehicle_lid(actor); component && native_stock_door::observe_component_motion())
                target.emplace(actor, component);
        auto result = run_open<guest>(nullptr,
            {address(actor), address(press.pawn), address(press.component), address(save), address(save)},
            report.trait != "none", static_cast<std::int64_t>(press.sequence), false, vehicle_pry, 0, &resident);
        report.items = result.items;
        report.slots = result.slots;
        report.trait_calls = result.trait_calls;
        report.invoked = result.invoked;
        report.looted = result.looted;
        report.junk = std::move(result.junk);
        if (!result.ok) report.error = result.detail;
        if (result.ok && report.vehicle)
        {
            if (target) report.lid_roll = target->roll;
            if constexpr (guest) remember_guest_vehicle_motion(actor, report.lid_roll);
            else if (!report.lid_roll && !profile->discovery_index)
                host_vehicle_lid = {world, actor, report.name, Clock::now() + std::chrono::seconds{6}};
        }
        return report;
    }

    std::optional<ResidentRoll> open_resident_crate(Unreal::UWorld* world,
        const native_interaction_input::ResidentPress& press, Unreal::UObject* save, ResidentOpenPhases* phases)
    {
        return open_resident_crate_on_seat<true>(world, press, save, phases);
    }

    std::optional<ResidentRoll> open_resident_host_crate(Unreal::UWorld* world,
        const native_interaction_input::ResidentPress& press, Unreal::UObject* save)
    {
        return open_resident_crate_on_seat<false>(world, press, save, nullptr);
    }

    std::optional<JunkSlots> parse_resident_junk(std::string_view selection, std::size_t slots, std::size_t typed_rows)
    {
        if (selection.empty() || selection.size() > max_container_slots * 67 ||
            slots > max_container_slots || typed_rows >= slots) return {};
        JunkSlots result{};
        int previous = -1;
        std::size_t count{};
        for (;;)
        {
            const auto end = selection.find(';');
            const auto row = selection.substr(0, end);
            if (row.size() < 3 || row[0] < '0' || row[0] > '6' || row[1] != ':' || !junk_class_name(row.substr(2)))
                return {};
            const auto slot = row[0] - '0';
            if (slot <= previous || static_cast<std::size_t>(slot) >= slots || ++count > slots - typed_rows) return {};
            result[static_cast<std::size_t>(slot)] = row.substr(2);
            previous = slot;
            if (end == std::string_view::npos) break;
            selection.remove_prefix(end + 1);
        }
        return result;
    }

    void queue_resident_junk(Unreal::UWorld* world, Unreal::UObject* driver, Unreal::UObject* canonical,
        Unreal::UObject* crate, std::string_view scope, const JunkSlots& selection)
    {
        constexpr std::size_t limit = 32;
        if (!Unreal::IsInGameThreadRaw() || opening || !native_host_resume::ordinary_active() || scope.empty() ||
            !live(world) || !live(driver) || !live(canonical) || resident_junk.size() >= limit) return;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        const auto* profile = resident_crate_profile(crate, world, true);
        ContainerActors spawners{};
        if (!profile || !crate_on_seat(crate, world, false, profile) || !read_bool(crate, STR("Looted"), true) ||
            !live(instance) || object_field(instance, STR("SaveSlot_Ref")) != canonical ||
            object_field(world, STR("NetDriver")) != driver || object_field(driver, STR("World")) != world ||
            !field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) ||
            object_field(driver, STR("ServerConnection")) ||
            !check_crate_spawners(crate, profile, instance, spawners)) return;
        const auto expiry = Clock::now() + std::chrono::seconds{4};
        const auto slots = stock_junk_slots(profile->stock_class);
        for (std::size_t index = 0; index < slots && resident_junk.size() < limit; ++index)
            if (spawners[index] && !selection[index].empty())
                if (auto* type = container_junk_class(crate, selection[index]))
                    resident_junk.push_back({world, driver, canonical, crate, spawners[index], type, std::string{scope}, expiry});
    }

    void publish_resident_junk(const session_observation::Snapshot& snapshot, std::string_view scope)
    {
        if (resident_junk.empty() || opening) return;
        namespace props = native_stock_prop_motion;
        auto* world = snapshot.world;
        if (scope.empty() || snapshot.server_connection || snapshot.pawns.empty())
        {
            resident_junk.clear();
            return;
        }
        const auto now = Clock::now();
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* canonical = object_field(instance, STR("SaveSlot_Ref"));
        std::erase_if(resident_junk, [&](const auto& job) {
            return job.world.Get() != world || job.driver.Get() != snapshot.driver || job.scope != scope ||
                job.expiry <= now || !live(canonical) || job.save.Get() != canonical ||
                snapshot.pawns.front().save != canonical;
        });
        if (resident_junk.empty() || snapshot.clients < 1 || !props::can_publish_adopted_loot(world, scope)) return;

        // Consume before calling stock code. A failed placement never retries the spawn.
        auto job = std::move(resident_junk.front());
        resident_junk.pop_front();
        auto* crate = job.crate.Get();
        auto* spawner = job.spawner.Get();
        auto* type = Unreal::Cast<Unreal::UClass>(job.type.Get());
        const auto* profile = resident_crate_profile(crate, world, true);
        const auto schema = junk_spawn_schema(find<Unreal::UFunction>(spawn_object_path));
        if (!profile || !crate_on_seat(crate, world, false, profile) || !read_bool(crate, STR("Looted"), true) ||
            !live(spawner) || spawner->GetOuterPrivate() != crate || object_field(spawner, STR("Container")) != crate ||
            spawner->GetClassPrivate() != find<Unreal::UClass>(child_class) ||
            object_field(spawner, STR("As Game Instance FP")) != instance || !live(type) ||
            container_junk_class(crate, RC::to_utf8_string(type->GetName())) != type || !schema.function) return;

        alignas(void*) std::array<std::byte, 0x20> parameters{};
        schema.type->SetObjectPropertyValue(schema.type->ContainerPtrToValuePtr<void>(parameters.data()), type);
        schema.random->SetPropertyValueInContainer(parameters.data(), true);
        schema.floating->SetPropertyValueInContainer(parameters.data(), false);
        schema.always->SetPropertyValueInContainer(parameters.data(), false);
        spawner->ProcessEvent(schema.function, parameters.data());
        auto* actor = schema.object->GetObjectPropertyValue(schema.object->ContainerPtrToValuePtr<void>(parameters.data()));
        if (!schema.success->GetPropertyValueInContainer(parameters.data()) ||
            !props::eligible_loot_body(world, actor) || actor->GetClassPrivate() != type) return;
        const bool same_scope = job.world.Get() == world && job.driver.Get() == snapshot.driver &&
            job.save.Get() == canonical && job.crate.Get() == crate && job.spawner.Get() == spawner &&
            object_field(world, STR("OwningGameInstance")) == instance &&
            object_field(instance, STR("SaveSlot_Ref")) == canonical && object_field(world, STR("NetDriver")) == snapshot.driver;
        const Unreal::FWeakObjectPtr birth{actor};
        if (same_scope && props::publish_adopted_loot(world, actor, scope)) return;
        if (birth.Get() == actor && props::eligible_loot_body(world, actor))
            if (auto* destroy = stock_destroy_actor()) actor->ProcessEvent(destroy, nullptr);
    }

    void clear_resident_junk()
    {
        resident_junk.clear();
    }

    void append_resident_host_vehicle_lid(std::string& frame, Unreal::UWorld* world)
    {
        auto* actor = host_vehicle_lid.actor.Get();
        if (!actor || host_vehicle_lid.world.Get() != world || Clock::now() >= host_vehicle_lid.expires)
        {
            host_vehicle_lid = {};
            return;
        }
        const auto* profile = resident_crate_profile(actor, world, true);
        if (!profile || !is_resident_vehicle(*profile) || !authority(actor, world) ||
            !read_bool(actor, STR("Looted"), true) || !read_bool(actor, STR("Locked"), false)) return;
        if (const auto roll = observed_vehicle_lid(actor, *profile))
            frame.append("native-loot-crate-state\t").append(host_vehicle_lid.name).append(
                std::format("\texhausted\t0\t0\t{:.6f}\n", *roll));
    }

    bool retire_resident_roll(Unreal::UWorld* world, const ResidentRoll& roll)
    {
        if (!Unreal::IsInGameThreadRaw() || !world || !roll.crate) return false;
        auto* destroy = stock_destroy_actor();
        auto* actor_type = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        if (!destroy || !actor_type) return false;
        bool retired = true;
        for (auto* item : roll.items)
        {
            if (!live(item)) continue;
            if (!item->IsA(actor_type) || !authority(item, world))
            {
                retired = false;
                continue;
            }
            const Unreal::FWeakObjectPtr owned{item};
            item->ProcessEvent(destroy, nullptr);
            if (auto* remaining = owned.Get(); live(remaining))
                retired &= !read_bool(remaining, STR("bActorIsBeingDestroyed"), false);
        }
        return retired;
    }

    static std::optional<bool> owns_container_box(Unreal::UObject* actor, Unreal::UClass* type,
        Unreal::UObject* box)
    {
        const auto owned = static_cast<Unreal::AActor*>(actor)->K2_GetComponentsByClass(type);
        if (owned.Num() < 0 || owned.Num() > 16) return std::nullopt;
        for (int index = 0; index < owned.Num(); ++index)
            if (owned[index] == box) return true;
        return false;
    }

    static std::string_view exhaust_resident_crate(Unreal::UWorld* world, Unreal::UObject* actor,
        Unreal::UObject* pawn, bool guest)
    {
        if (!Unreal::IsInGameThreadRaw() || !world) return "native_loot_outcome_scope_unavailable";
        const auto* profile = resident_crate_profile(actor, world);
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* stock = object_field(instance, STR("SaveSlot_Ref"));
        const bool placed = profile && !profile->runtime_id && actor->HasAnyFlags(Unreal::RF_WasLoaded);
        if (!profile || !crate_on_seat(actor, world, guest, profile) || !live(pawn) ||
            (guest ? (!profile->runtime_id && !placed) || !native_interaction_input::is_resident_pawn(pawn, false)
                   : !authority(pawn, world)) ||
            !live(stock) ||
            object_field(pawn, STR("Save")) != stock || object_field(actor, STR("As Game Instance FP")) != instance ||
            !check_crate_settings(actor, profile) ||
            (profile->stock_class->pry_entry && !has_stock_clear(profile->stock_class) &&
                !read_bool(actor, STR("Locked"), false)))
            return "native_loot_outcome_scope_unavailable";
        auto* looted = field<Unreal::FBoolProperty>(actor, STR("Looted"));
        auto* spawned = field<Unreal::FIntProperty>(actor, STR("SpawnedValue"));
        auto* box = object_field(actor, STR("Box"));
        auto* box_type = find<Unreal::UClass>(STR("/Script/Engine.BoxComponent"));
        auto* collision = find<Unreal::UFunction>(STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"));
        auto* mode = field<Unreal::FByteProperty>(collision, STR("NewType"));
        auto* respawn = find<Unreal::UFunction>(
            STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:Resolve_Respawn"));
        if (!looted || !spawned || spawned->GetPropertyValueInContainer(actor) != 0)
            return "native_loot_outcome_actor_schema_unavailable";
        const bool already_looted = looted->GetPropertyValueInContainer(actor);

        Unreal::UFunction* clear{};
        const auto* family = profile->stock_class;
        if (has_stock_clear(family))
        {
            auto* stock_type = find<Unreal::UClass>(family->actor_class);
            auto* mesh_type = find<Unreal::UClass>(STR("/Script/Engine.StaticMeshComponent"));
            auto* lid = object_field(actor, STR("SM_Prop_Cabinet_Small_Door_01"));
            auto* box_property = field<Unreal::FObjectProperty>(actor, STR("Box"));
            static const Unreal::FName clear_name{STR("ClearLoot"), Unreal::FNAME_Add};
            clear = stock_type ? stock_type->GetFunctionByNameInChain(clear_name) : nullptr;
            if (!blueprint(clear, stock_type, 0) || clear->GetParmsSize() ||
                actor->GetFunctionByNameInChain(clear->GetFName()) != clear || !mesh_type ||
                !live(lid) || !lid->IsA(mesh_type) || lid->GetOuterPrivate() != actor ||
                !box_type || !box_property || box_property->GetPropertyClass().Get() != box_type)
                return "native_loot_outcome_presentation_unavailable";
            if (family->paired_doors)
            {
                auto* second = object_field(actor, STR("SM_Prop_Cabinet_Small_Door_02"));
                if (!live(second) || second == lid || !second->IsA(mesh_type) || second->GetOuterPrivate() != actor)
                    return "native_loot_outcome_presentation_unavailable";
            }
            if (guest && already_looted && (!live(box) || Unreal::FWeakObjectPtr{box}.Get(false) != box)) return {};
        }

        if (!live(box) || box->GetClassPrivate() != box_type || box->GetOuterPrivate() != actor ||
            !collision || !mode || mode->GetSize() != 1 || mode->GetOffset_Internal() != 0 ||
            !collision->HasAnyFunctionFlags(Unreal::FUNC_Native) || collision->GetNumParms() != 1 ||
            collision->GetParmsSize() != 1 || collision->GetReturnProperty() || !respawn ||
            respawn->GetNumParms() || respawn->GetParmsSize() || respawn->GetReturnProperty())
            return "native_loot_outcome_actor_schema_unavailable";

        if (clear)
        {
            const auto owned = owns_container_box(actor, box_type, box);
            if (owned != true)
                return guest && already_looted && owned == false ? std::string_view{} :
                    "native_loot_outcome_presentation_unavailable";
        }
        if (already_looted && (!guest || !clear))
            return guest && !query_collision_enabled(box) ? std::string_view{} : "native_loot_outcome_crate_already_open";
        const Unreal::FWeakObjectPtr actor_ref{actor}, box_ref{box};
        std::uint8_t disabled{};
        box->ProcessEvent(collision, &disabled);
        if (actor_ref.Get() != actor || box_ref.Get() != box || query_collision_enabled(box))
            return "mutation_unverified_native_loot_outcome_collision";
        // Keep the guest row ready until the stock trigger is actually retired.
        if (!guest || !clear) looted->SetPropertyValueInContainer(actor, true);
        if (!guest) actor->ProcessEvent(respawn, nullptr);
        if (actor_ref.Get() != actor || ((!guest || !clear) && !looted->GetPropertyValueInContainer(actor)) ||
            object_field(instance, STR("SaveSlot_Ref")) != stock)
            return "mutation_unverified_native_loot_outcome_respawn";
        if (clear)
        {
            actor->ProcessEvent(clear, nullptr);
            if (actor_ref.Get() != actor || object_field(instance, STR("SaveSlot_Ref")) != stock)
                return "mutation_unverified_native_loot_outcome_presentation";
            auto* current_box = object_field(actor, STR("Box"));
            if ((current_box && current_box != box) ||
                (box_ref.Get(false) == box && owns_container_box(actor, box_type, box) != false))
                return "mutation_unverified_native_loot_outcome_presentation";
            if (guest) looted->SetPropertyValueInContainer(actor, true);
            if (!looted->GetPropertyValueInContainer(actor)) return "mutation_unverified_native_loot_outcome_presentation";
        }
        return {};
    }

    enum class VehicleProjection { refused, unverified, applied };

    static VehicleProjection project_vehicle_lid(Unreal::UWorld* world, Unreal::UObject* actor, Unreal::UObject* pawn,
        double roll, bool guest)
    {
        auto* save = object_field(object_field(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        const auto* profile = resident_crate_profile(actor, world, true);
        if (!profile || !vehicle_roll_valid(*profile, roll) || !crate_on_seat(actor, world, guest, profile) ||
            !(guest ? native_interaction_input::is_resident_pawn(pawn, false) : authority(pawn, world)) || !live(save) ||
            object_field(pawn, STR("Save")) != save || !check_crate_settings(actor, profile))
            return VehicleProjection::refused;

        auto* lid = vehicle_lid(actor);
        auto* locked = field<Unreal::FBoolProperty>(actor, STR("Locked"));
        auto* looted = field<Unreal::FBoolProperty>(actor, STR("Looted"));
        auto* box = object_field(actor, STR("Box"));
        auto* box_type = find<Unreal::UClass>(STR("/Script/Engine.BoxComponent"));
        const bool box_live = live(box) && box_type && box->GetOuterPrivate() == actor &&
            box->GetClassPrivate() == box_type && owns_container_box(actor, box_type, box) == true;

        namespace reflected = silverfish::weather_reflection;
        reflected::Call rotate{lid, STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation"), 4, 0x119};
        const auto desired = Unreal::FRotator{0., 0., roll};
        auto* hit = rotate.structure(STR("SweepHitResult"), 0x20, 0xf8, STR("/Script/Engine.HitResult"));
        reflected::Call disable{box_live ? box : nullptr, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        auto* mode = disable.param<Unreal::FByteProperty>(STR("NewType"), 0, 1);
        const auto matches = [roll](const auto& rotation) {
            return rotation && std::abs(rotation->GetRoll() - roll) < .05 &&
                std::abs(rotation->GetPitch()) < .05 && std::abs(rotation->GetYaw()) < .05;
        };
        if (!locked || !looted || !vehicle_lid_rotation(lid) ||
            (!box_live && !looted->GetPropertyValueInContainer(actor)) || (box_live && !mode) ||
            !rotate.structure(STR("NewRotation"), 0, sizeof(desired), STR("/Script/CoreUObject.Rotator")) ||
            !hit || !hit->HasAnyPropertyFlags(Unreal::CPF_OutParm) || !rotate.set_bool(STR("bSweep"), 0x18, false) ||
            !rotate.set_bool(STR("bTeleport"), 0x118, false)) return VehicleProjection::refused;
        if (!locked->GetPropertyValueInContainer(actor) && looted->GetPropertyValueInContainer(actor) &&
            (!box_live || !query_collision_enabled(box)) && matches(vehicle_lid_rotation(lid)))
            return VehicleProjection::applied;
        if (guest && guest_vehicle_moving(actor)) return VehicleProjection::refused;

        const Unreal::FWeakObjectPtr retained{actor}, retained_lid{lid}, retained_box{box};
        hit->InitializeValue_InContainer(rotate.data.data());
        rotate.copy_at(0, desired);
        rotate.invoke(lid);
        hit->DestroyValue_InContainer(rotate.data.data());
        if (retained.Get() != actor || retained_lid.Get() != lid || !matches(vehicle_lid_rotation(lid)))
            return VehicleProjection::unverified;
        if (box_live)
        {
            if (retained_box.Get() != box) return VehicleProjection::unverified;
            mode->SetPropertyValueInContainer(disable.data.data(), 0);
            disable.invoke(box);
            if (retained.Get() != actor || retained_box.Get() != box || query_collision_enabled(box))
                return VehicleProjection::unverified;
        }
        locked->SetPropertyValueInContainer(actor, false);
        looted->SetPropertyValueInContainer(actor, true);
        return read_bool(actor, STR("Looted"), true) && read_bool(actor, STR("Locked"), false)
            ? VehicleProjection::applied : VehicleProjection::unverified;
    }

    std::string_view adopt_resident_crate(Unreal::UWorld* world, Unreal::UObject* actor, Unreal::UObject* pawn,
        std::optional<double> vehicle_roll)
    {
        if (!vehicle_roll) return exhaust_resident_crate(world, actor, pawn, false);
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* stock = object_field(instance, STR("SaveSlot_Ref"));
        auto* respawn = find<Unreal::UFunction>(
            STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:Resolve_Respawn"));
        auto* value = field<Unreal::FIntProperty>(actor, STR("SpawnedValue"));
        if (!respawn || respawn->GetNumParms() || respawn->GetParmsSize() || respawn->GetReturnProperty() ||
            !value || value->GetPropertyValueInContainer(actor) != 0 ||
            !read_bool(actor, STR("Looted"), false) || object_field(actor, STR("As Game Instance FP")) != instance)
            return "native_loot_outcome_vehicle_unavailable";
        const Unreal::FWeakObjectPtr held_actor{actor}, held_stock{stock};
        const auto projected = project_vehicle_lid(world, actor, pawn, *vehicle_roll, false);
        if (projected == VehicleProjection::refused) return "native_loot_outcome_vehicle_projection_unavailable";
        if (projected == VehicleProjection::unverified)
            return "mutation_unverified_native_loot_outcome_vehicle";
        actor->ProcessEvent(respawn, nullptr);
        if (held_actor.Get() != actor || held_stock.Get() != stock ||
            object_field(instance, STR("SaveSlot_Ref")) != stock || !read_bool(actor, STR("Looted"), true))
            return "mutation_unverified_native_loot_outcome_respawn";
        return {};
    }

    bool project_resident_crate(Unreal::UWorld* world, Unreal::UObject* pawn, std::string_view name,
        std::optional<double> vehicle_roll, std::string_view occurrence)
    {
        auto* crate = find_resident_crate(world, name, vehicle_roll.has_value());
        if (!crate) return false;
        if (!read_bool(crate, STR("Looted"), true) && crate_replenish_mode(crate) == 1 &&
            !streamed_crate_activation_key(world, static_cast<Unreal::AActor*>(crate)).empty() &&
            occurrence != crate_occurrence(Unreal::FWeakObjectPtr{crate})) return false;
        if (vehicle_roll) return project_vehicle_lid(world, crate, pawn, *vehicle_roll, true) == VehicleProjection::applied;
        if (!exhaust_resident_crate(world, crate, pawn, true).empty()) return false;
        // A confirmed opening also settles the lock on a freshly loaded guest copy.
        // Reuse the observer path so this does not replay PickLock or its save effects.
        native_loot_crate_input::project_opened_crate_unlock(world, crate);
        return true;
    }

    namespace
    {
        using Path = std::basic_string<Unreal::TCHAR>;
        struct DiscoveredContainer
        {
            Path world, path, class_path;
            Unreal::FWeakObjectPtr type, runtime_actor;
            authored_loot::Profile profile;
        };

        std::deque<DiscoveredContainer> discovered;
        std::unordered_map<Path, std::size_t> discovery_index;
        std::unordered_map<Unreal::UObject*, std::size_t> runtime_index;

        const authored_loot::Profile* runtime_profile(Unreal::UObject* crate)
        {
            const auto match = runtime_index.find(crate);
            if (match != runtime_index.end())
            {
                const auto& known = discovered[match->second];
                if (known.runtime_actor.Get() == crate && known.type.Get() == crate->GetClassPrivate())
                    return &known.profile;
            }
            return nullptr;
        }

        const authored_loot::StockClass* container_family(Unreal::UClass* type, bool placed)
        {
            static const auto families = [] {
                std::unordered_map<std::basic_string_view<Unreal::TCHAR>, const authored_loot::StockClass*> result;
                for (const auto* stock : authored_loot::stock_classes) result.emplace(stock->actor_class, stock);
                return result;
            }();
            for (auto* current = type; live(current); current = current->GetSuperClass())
            {
                if (const auto family = families.find(current->GetPathName()); family != families.end())
                    return discoverable_container_family(family->second, placed) ? family->second : nullptr;
                // A data-only child can change defaults and meshes while retaining the stock graph.
                const Unreal::TFieldRange<Unreal::UFunction> functions(current, Unreal::EFieldIterationFlags::None);
                if (!current->HasAnyClassFlags(Unreal::CLASS_CompiledFromBlueprint) ||
                    begin(functions) != end(functions)) return nullptr;
            }
            return nullptr;
        }

        Unreal::UWorld* crate_level_world(Unreal::AActor* actor)
        {
            auto* level = actor->GetLevel();
            if (!live(level)) return nullptr;
            if (auto* owner = Unreal::Cast<Unreal::UWorld>(object_field(level, STR("OwningWorld")))) return owner;
            auto* world = actor->GetWorld();
            return live(world) && level == object_field(world, STR("PersistentLevel")) ? world : nullptr;
        }
    }

    static Unreal::UWorld* stock_prop_container_world(Unreal::UObject* spawner, Unreal::FFrame& graph)
    {
        auto* crate = object_field(spawner, STR("Container"));
        if (!live(crate) || graph.Object() != crate || spawner->GetOuterPrivate() != crate) return nullptr;
        const auto* stock = container_family(crate->GetClassPrivate());
        if (stock && graph.Node() != find<Unreal::UFunction>(stock->script)) return nullptr;
        auto* actor = Unreal::Cast<Unreal::AActor>(crate);
        auto* world = actor ? crate_level_world(actor) : nullptr;
        if (!crate_on_seat(crate, world, false, nullptr)) return nullptr;
        if (!stock)
        {
            // Registered stock trunks use the same SpawnLoot/SpawnObject pair
            // after ordinary Interact and after the stock pry continuation.
            const auto* vehicle = resident_crate_profile(crate, world, true);
            if (!vehicle || !is_resident_vehicle(*vehicle) ||
                graph.Node() != find<Unreal::UFunction>(vehicle->stock_class->script) ||
                !std::ranges::any_of(vehicle->stock_class->spawner_names, [crate, spawner](const auto* name) {
                    return object_field(crate, name) == spawner;
                })) return nullptr;
        }
        auto* driver = object_field(world, STR("NetDriver"));
        return live(driver) && object_field(driver, STR("World")) == world &&
            field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) &&
            !object_field(driver, STR("ServerConnection")) ? world : nullptr;
    }

    static const authored_loot::Profile* known_authored_profile(Unreal::UObject* crate,
        std::basic_string_view<Unreal::TCHAR> path)
    {
        static const auto profiles_by_path = [] {
            std::unordered_map<std::basic_string_view<Unreal::TCHAR>, const authored_loot::Profile*> index;
            index.reserve(authored_loot::profiles.size());
            for (const auto& profile : authored_loot::profiles) index.emplace(profile.actor, &profile);
            return index;
        }();
        const auto match = profiles_by_path.find(path);
        if (match != profiles_by_path.end() &&
            crate->GetClassPrivate() == find<Unreal::UClass>(match->second->stock_class->actor_class))
        {
            auto* actor = static_cast<Unreal::AActor*>(crate);
            auto* world = crate_level_world(actor);
            if (world && actor->GetLevel() == object_field(world, STR("PersistentLevel"))) return match->second;
        }
        return nullptr;
    }

    const authored_loot::Profile* authored_profile(Unreal::UObject* crate)
    {
        if (!live(crate)) return nullptr;
        auto path = crate->GetPathName();
        if (const auto* profile = known_authored_profile(crate, path)) return profile;
        if (!Unreal::IsInGameThreadRaw()) return nullptr;
        if (!crate->HasAnyFlags(Unreal::RF_WasLoaded)) return runtime_profile(crate);
        auto* type = crate->GetClassPrivate();
        const auto* family = container_family(type, true);
        if (!family) return nullptr;
        auto* actor = Unreal::Cast<Unreal::AActor>(crate);
        auto* world = actor ? crate_level_world(actor) : nullptr;
        auto* salt = field<Unreal::FIntProperty>(crate, STR("SpawnSalt"));
        if (!live(world) || !salt || !read_bool(crate, STR("bActorIsBeingDestroyed"), false) ||
            !read_bool(crate, STR("bReplicates"), false)) return nullptr;
        auto world_path = world->GetPathName();
        auto key = world_path + STR("|") + path;
        auto* guarantee = field<Unreal::FBoolProperty>(crate, STR("GuaranteeSpawn"));
        if (!guarantee) return nullptr;
        bool extra_open_ping{};
        if (family->pry_entry)
        {
            auto* key = field<Unreal::FClassProperty>(crate, STR("KeyItem"));
            auto* ping = field<Unreal::FBoolProperty>(crate, STR("Ping_IfOpened"));
            // A container with an assigned key must qualify for its key-specific path.
            if (!key || !ping || key->GetObjectPropertyValue(key->ContainerPtrToValuePtr<void>(crate))) return nullptr;
            extra_open_ping = ping->GetPropertyValueInContainer(crate);
        }
        if (const auto cached = discovery_index.find(key); cached != discovery_index.end())
        {
            auto& known = discovered[cached->second];
            if (known.type.Get() == type) return &known.profile;
            if (known.class_path != type->GetPathName() ||
                known.profile.stock_class != family) return nullptr;
            known.type = Unreal::FWeakObjectPtr(type);
            return &known.profile;
        }
        auto class_path = type->GetPathName();
        if (!content_paths::item_class(std::basic_string_view<Unreal::TCHAR>(class_path))) return nullptr;
        if (!native_zone::visible_actor_level(actor, world)) return nullptr;
        const auto index = discovered.size();
        auto& placed = discovered.emplace_back(DiscoveredContainer{
            std::move(world_path), path, std::move(class_path), Unreal::FWeakObjectPtr(type), {}, {}});
        placed.profile = {placed.world.c_str(), placed.path.c_str(), salt->GetPropertyValueInContainer(crate)};
        placed.profile.stock_class = family;
        placed.profile.guarantee_spawn = guarantee->GetPropertyValueInContainer(crate);
        placed.profile.extra_open_ping = extra_open_ping;
        placed.profile.discovery_index = index + 1;
        discovery_index.emplace(std::move(key), index);
        return &placed.profile;
    }

    const authored_loot::Profile* bind_runtime_crate(Unreal::UObject* crate, Unreal::UWorld* world, std::uint16_t id)
    {
        if (!id || !live(crate) || !live(world) || !Unreal::IsInGameThreadRaw() ||
            crate->HasAnyFlags(Unreal::RF_WasLoaded) || !read_bool(crate, STR("bActorIsBeingDestroyed"), false))
            return nullptr;
        auto* actor = Unreal::Cast<Unreal::AActor>(crate);
        if (!actor || crate_level_world(actor) != world || !native_zone::visible_actor_level(actor, world))
            return nullptr;
        if (const auto* profile = runtime_profile(crate)) return profile->runtime_id == id ? profile : nullptr;
        auto* type = crate->GetClassPrivate();
        const auto* family = container_family(type);
        auto* salt = field<Unreal::FIntProperty>(crate, STR("SpawnSalt"));
        auto* guarantee = field<Unreal::FBoolProperty>(crate, STR("GuaranteeSpawn"));
        auto class_path = type->GetPathName();
        if (!family || !salt || !guarantee ||
            !content_paths::item_class(std::basic_string_view<Unreal::TCHAR>(class_path))) return nullptr;
        const auto index = discovered.size();
        auto& placed = discovered.emplace_back(DiscoveredContainer{world->GetPathName(), crate->GetPathName(),
            std::move(class_path), Unreal::FWeakObjectPtr(type), Unreal::FWeakObjectPtr(crate), {}});
        placed.profile = {placed.world.c_str(), placed.path.c_str(), salt->GetPropertyValueInContainer(crate)};
        placed.profile.stock_class = family;
        placed.profile.guarantee_spawn = guarantee->GetPropertyValueInContainer(crate);
        placed.profile.discovery_index = index + 1;
        placed.profile.runtime_id = id;
        runtime_index.insert_or_assign(crate, index);
        return &placed.profile;
    }

#include "shared_loot_runtime.inc"

    std::size_t profile_index(const authored_loot::Profile& profile)
    {
        if (profile.discovery_index) return authored_loot::profiles.size() + profile.discovery_index - 1;
        return static_cast<std::size_t>(&profile - authored_loot::profiles.data());
    }

    const authored_loot::Profile* profile_at(std::size_t index)
    {
        if (index < authored_loot::profiles.size()) return &authored_loot::profiles[index];
        index -= authored_loot::profiles.size();
        return index < discovered.size() ? &discovered[index].profile : nullptr;
    }

    static Unreal::UWorld* checked_crate_world(Unreal::UObject* crate, const authored_loot::Profile* profile,
        Unreal::UWorld* expected_world, std::string_view* failure)
    {
        const auto refuse = [&](std::string_view reason) -> Unreal::UWorld* {
            if (failure) *failure = reason;
            return nullptr;
        };
        if (!live(crate)) return refuse("crate_missing");
        if (!profile) return refuse("crate_identity");
        auto* actor = static_cast<Unreal::AActor*>(crate);
        auto* world = crate_level_world(actor);
        if (!live(world) || world->GetPathName() != profile->world ||
            world != (expected_world ? expected_world : find<Unreal::UWorld>(profile->world)))
            return refuse("world_identity");
        if (!read_bool(crate, STR("bActorIsBeingDestroyed"), false)) return refuse("crate_destroying");
        auto* level = object_field(world, STR("PersistentLevel"));
        if (!level || (actor->GetLevel() != level &&
            (!profile->discovery_index || !native_zone::visible_actor_level(actor, world)))) return refuse("crate_level");
        auto* salt = field<Unreal::FIntProperty>(crate, STR("SpawnSalt"));
        if (!salt || salt->GetPropertyValueInContainer(crate) != profile->salt) return refuse("crate_salt");
        return world;
    }

    Unreal::UWorld* authored_crate_world(Unreal::UObject* crate, std::string_view* failure)
    {
        return checked_crate_world(crate, authored_profile(crate), nullptr, failure);
    }

    static bool check_crate_settings(Unreal::UObject* crate, const authored_loot::Profile* profile,
        std::string_view* reason)
    {
        const auto refuse = [&](std::string_view detail) {
            if (reason) *reason = detail;
            return false;
        };
        if (!profile) return refuse("crate_settings_profile");
        if (profile->discovery_index && !profile->runtime_id &&
            !read_bool(crate, STR("bReplicates"), false)) return refuse("crate_settings_replication");
        if (!read_bool(crate, STR("GuaranteeSpawn"), profile->guarantee_spawn)) return refuse("crate_settings_guarantee");
        if (!read_bool(crate, STR("IgnoreKarma"), profile->stock_class->armor_first)) return refuse("crate_settings_ignore_karma");
        if (profile->stock_class->armor_first && !read_bool(crate, STR("Seeded"), true)) return refuse("crate_settings_seeded");
        if (profile->stock_class->pry_entry)
        {
            auto* key_field = field<Unreal::FClassProperty>(crate, STR("KeyItem"));
            if (!field<Unreal::FBoolProperty>(crate, STR("Locked")) || !key_field)
                return refuse("stock_container_lock_schema_unqualified");
            auto* key = static_cast<Unreal::UClass*>(key_field->GetObjectPropertyValue(key_field->ContainerPtrToValuePtr<void>(crate)));
            auto* base = find<Unreal::UClass>(item_class);
            if (profile->key_class_name ? !live(key) || !base || !key->IsChildOf(base) ||
                key->GetName() != profile->key_class_name : key != nullptr)
                return refuse("stock_container_key_unqualified");
        }
        auto* defaults = crate->GetClassPrivate()->GetClassDefaultObject().Get();
        if (!defaults || defaults->GetClassPrivate() != crate->GetClassPrivate()) return refuse("crate_settings_defaults");
        if (!read_bool(crate, STR("Ping_IfOpened"), profile->stock_class->stock_ping || profile->extra_open_ping))
            return refuse("crate_settings_ping");
        auto* opened = field<Unreal::FMulticastInlineDelegateProperty>(crate, STR("On_Opened"));
        if (profile->stock_class != &authored_loot::small_crate ||
            (opened && crate->GetClassPrivate() != find<Unreal::UClass>(profile->stock_class->actor_class)))
        {
            if (!opened || opened->GetSize() != sizeof(Unreal::FMulticastScriptDelegate))
                return refuse("container_opened_delegate_schema");
            if (opened->ContainerPtrToValuePtr<Unreal::FMulticastScriptDelegate>(crate)->IsBound())
                return refuse("container_opened_delegate_bound");
        }
        if (profile->pinned_furniture)
        {
            auto* items = field<Unreal::FMapProperty>(crate, STR("Loot Table_Items"));
            auto* rate = field<Unreal::FDoubleProperty>(crate, STR("SpawnChance_Item"));
            if (!items) return refuse("cabinet_default_items_schema");
            const bool desk = profile->stock_class == &authored_loot::office_desk;
            const auto failure = desk
                ? verify_office_desk_loot(crate, items) : verify_lab_cabinet_loot(crate, items);
            if (!failure.empty()) return refuse(failure);
            if (desk && !verify_office_desk_scene(crate)) return refuse("desk_office_scene_changed");
            if (!rate) return refuse("cabinet_default_chance_schema");
            if (rate->GetPropertyValueInContainer(defaults) != 0.2 ||
                rate->GetPropertyValueInContainer(crate) != rate->GetPropertyValueInContainer(defaults))
                return refuse("cabinet_default_chance_changed");
            if (!read_bool(crate, STR("bReplicates"), false)) return refuse("cabinet_replication");
        }

        auto* replenish = crate->GetPropertyByNameInChain(STR("Replenish_Mode"));
        auto* handle = field<Unreal::FStructProperty>(crate, STR("Loot_Override"));
        if (!replenish || replenish->GetArrayDim() != 1 || !handle) return refuse("crate_settings_replenish_handle");
        const bool placed_discovery = profile->discovery_index && !profile->runtime_id;
        if (placed_discovery)
        {
            const auto mode = crate_replenish_mode(crate);
            if (!mode || *mode < 0 || *mode > 2) return refuse("crate_settings_replenish_schema");
        }
        else if (profile->replenish_override)
        {
            auto* mode = Unreal::CastField<Unreal::FByteProperty>(replenish);
            auto* stock_enum = find<Unreal::UEnum>(replenish_enum);
            if (!mode || mode->GetSize() != 1 || !stock_enum || mode->GetEnum().Get() != stock_enum)
                return refuse("crate_settings_replenish_schema");
            if (mode->GetPropertyValueInContainer(crate) != profile->replenish_override)
                return refuse("crate_settings_replenish_override");
        }
        else if (!replenish->Identical(replenish->ContainerPtrToValuePtr<void>(crate),
                                       replenish->ContainerPtrToValuePtr<void>(defaults))) return refuse("crate_settings_replenish_default");
        auto* live_handle = handle->ContainerPtrToValuePtr<void>(crate);
        if (!profile->loot_override)
        {
            if (handle->Identical(live_handle, handle->ContainerPtrToValuePtr<void>(defaults))) return true;
            if (!placed_discovery) return refuse("crate_settings_loot_override_default");
        }

        auto* type = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table_class = find<Unreal::UClass>(STR("/Script/Engine.DataTable"));
        auto* stock_table = find<Unreal::UObject>(
            STR("/Game/Classes/Libraries/DataTables/LootTables_DT.LootTables_DT"));
        auto* table = field<Unreal::FObjectProperty>(type, STR("DataTable"));
        auto* row = field<Unreal::FNameProperty>(type, STR("RowName"));
        if (!type || handle->GetStruct().Get() != type || !table_class || !live(stock_table) ||
            stock_table->GetClassPrivate() != table_class || !table || table->GetPropertyClass().Get() != table_class ||
            table->GetOffset_Internal() != 0 || !row || row->GetOffset_Internal() != sizeof(void*))
            return refuse("crate_settings_loot_override_schema");

        // A discovered placement can use its authored stock-schema table.
        // An empty table pointer tells the stock graph to use LootTables_DT.
        auto* assigned = table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(live_handle));
        const auto row_name = row->GetPropertyValueInContainer(live_handle);
        if (placed_discovery)
        {
            auto* selected = assigned ? Unreal::Cast<Unreal::UDataTable>(assigned) :
                                        static_cast<Unreal::UDataTable*>(stock_table);
            auto* stock_rows = static_cast<Unreal::UDataTable*>(stock_table)->GetRowStruct().Get();
            return live(selected) && live(stock_rows) && selected->GetRowStruct().Get() == stock_rows &&
                (row_name.IsNone() || selected->FindRowUnchecked(row_name)) ? true :
                refuse("crate_settings_loot_override_row");
        }
        if ((assigned && assigned != stock_table) || row_name.ToString() != profile->loot_override)
            return refuse("crate_settings_loot_override_row");
        return true;
    }

    bool qualified_crate_settings(Unreal::UObject* crate, std::string_view* reason)
    {
        return check_crate_settings(crate, authored_profile(crate), reason);
    }

    bool jiggle_container_lock(Unreal::UObject* crate)
    {
        const auto* profile = authored_profile(crate);
        if (!profile || !profile->stock_class->pry_entry || !read_bool(crate, STR("Locked"), true) ||
            !read_bool(crate, STR("Looted"), false)) return false;
        auto* jiggle = crate->GetFunctionByNameInChain(Unreal::FName{profile->stock_class->jiggle_function});
        if (!blueprint(jiggle, crate->GetClassPrivate(), 0) || jiggle->GetParmsSize() != 0) return false;
        crate->ProcessEvent(jiggle, nullptr);
        return true;
    }

    static bool check_crate_spawners(Unreal::UObject* crate, const authored_loot::Profile* profile,
        Unreal::UObject* instance, ContainerActors& spawners, std::string_view* reason)
    {
        const auto refuse = [&](std::string_view detail) {
            if (reason) *reason = detail;
            return false;
        };
        auto* type = find<Unreal::UClass>(child_class);
        if (!profile || !type || !instance) return refuse("crate_children_context");
        constexpr std::array regular{STR("Loot_Spawner"), STR("Loot_Spawner1"), STR("Loot_Spawner2"), STR("Loot_Spawner3"),
                                     STR("Loot_Spawner4"), STR("Loot_Spawner5"), STR("Loot_Spawner6")};
        const auto& stock = *profile->stock_class;
        if (!stock.slots || stock.slots > regular.size()) return refuse("crate_children_capacity");
        const auto fields = stock.spawner_names.empty() ? std::span<const Unreal::TCHAR* const>{regular}.first(stock.slots)
                                                        : stock.spawner_names;
        if (fields.size() != stock.slots || fields.size() > spawners.size()) return refuse("crate_children_fields");
        spawners = {};
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            auto* child = object_field(crate, fields[index]);
            if (!live(child) || child->GetClassPrivate() != type) return refuse("crate_child_class");
            if (child->GetOuterPrivate() != crate || object_field(child, STR("Container")) != crate)
                return refuse("crate_child_owner");
            if (object_field(child, STR("As Game Instance FP")) != instance) return refuse("crate_child_instance");
            if (std::find(spawners.begin(), spawners.begin() + index, child) != spawners.begin() + index)
                return refuse("crate_child_duplicate");
            if (profile->pinned_furniture)
            {
                auto* salt = field<Unreal::FIntProperty>(child, STR("SpawnerSalt"));
                if (!salt || salt->GetPropertyValueInContainer(child) != profile->child_salts[index])
                    return refuse("cabinet_child_salt");
            }
            spawners[index] = child;
        }
        if (&stock != &authored_loot::small_crate ||
            crate->GetClassPrivate() != find<Unreal::UClass>(stock.actor_class))
        {
            const auto children = static_cast<Unreal::AActor*>(crate)->K2_GetComponentsByClass(type);
            if (children.Num() != stock.slots) return refuse("crate_children_count");
            for (int index = 0; index < children.Num(); ++index)
                if (!children[index] || std::ranges::find(spawners, children[index]) == spawners.end())
                    return refuse("crate_children_membership");
        }
        return true;
    }

    bool read_spawners(Unreal::UObject* crate, Unreal::UObject* instance, ContainerActors& spawners,
        std::string_view* reason)
    {
        return check_crate_spawners(crate, authored_profile(crate), instance, spawners, reason);
    }

    int qualified_container_capacity(Address address_value, Unreal::UWorld* expected_world)
    {
        if (!address_value || !Unreal::IsInGameThreadRaw() || opening) return 0;
        auto* crate = live_object_at(address_value);
        const auto* profile = authored_profile(crate);
        auto* world = authored_crate_world(crate);
        if (!profile || !world || (expected_world && expected_world != world) ||
            !crate_on_seat(crate, world, false, profile) ||
            !qualified_crate_settings(crate) || !read_bool(crate, STR("Looted"), true)) return 0;
        return profile->stock_class->slots;
    }

    bool qualify_escrow_owner(Address pawn, Address save, Address stock, EscrowOwner& owner)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || opening) return false;
        Context context;
        if (!qualify_authored_opener(pawn, save, stock, context)) return false;
        owner = {context.world, context.pawn, context.save, context.stock};
        return true;
    }

    bool qualify_escrow_owner_in_world(Unreal::UWorld* world, Address pawn, Address save, Address stock, EscrowOwner& owner)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || opening) return false;
        Context context;
        context.world = world;
        if (!qualify_opener(pawn, save, stock, context).empty()) return false;
        owner = {context.world, context.pawn, context.save, context.stock};
        return true;
    }

    bool qualify_stock_drop_capture(Unreal::UWorld* world, Address pawn, Address stock, EscrowOwner& owner)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || opening) return false;
        Context context;
        context.world = world;
        if (!qualify_opener(pawn, stock, stock, context, true).empty()) return false;
        owner = {context.world, context.pawn, context.save, context.stock};
        return true;
    }

    bool verified_escrow_roll(Address crate, const ContainerAddresses& addresses, std::size_t slots,
                              EscrowOwner& owner, ContainerActors& actors, bool consume)
    {
        auto* expected = latest_roll.crate.Get();
        if (!crate || !live(expected) || crate != address(expected) || Clock::now() >= latest_roll.expires) return false;
        const auto* profile = latest_roll.resident_profile;
        Unreal::UWorld* resident_world{};
        if (profile)
        {
            auto* saved_world = latest_roll.resident_world.Get();
            if (!live(saved_world) || expected->GetClassPrivate() != latest_roll.resident_type.Get() ||
                expected->GetPathName() != profile->actor) return false;
            resident_world = static_cast<Unreal::UWorld*>(saved_world);
        }
        else profile = authored_profile(expected);
        auto* world = checked_crate_world(expected, profile, resident_world);
        if (!world || slots != profile->stock_class->slots) return false;
        const auto pawn = address(latest_roll.pawn.Get());
        const auto save = address(latest_roll.save.Get());
        const auto stock = address(latest_roll.stock.Get());
        if (latest_roll.guest)
        {
            Context context;
            context.world = world;
            if (!qualify_guest_opener(pawn, save, stock, context,
                    resident_world ? latest_roll.pawn.Get() : nullptr).empty()) return false;
            owner = {world, context.pawn, context.save, context.stock};
        }
        else if (!qualify_escrow_owner_in_world(world, pawn, save, stock, owner)) return false;
        if (!crate_on_seat(expected, owner.world, latest_roll.guest, profile) || !read_bool(expected, STR("Looted"), true) ||
            object_field(expected, STR("Player")) != owner.pawn) return false;

        for (std::size_t index = 0; index < actors.size(); ++index)
        {
            auto* item = latest_roll.items[index].Get();
            if (addresses[index] != address(item) || (latest_roll.produced[index] && !authority(item, owner.world)))
                return false;
            actors[index] = item;
        }
        if (consume) latest_roll = {};
        return true;
    }

    bool permits_stock_interaction(Unreal::UObject* crate, Unreal::UObject* pawn,
                                   Unreal::UObject* hit, Unreal::UFunction* function)
    {
        return opening && crate == opening->context.crate && pawn == opening->context.pawn &&
            hit == opening->context.box && function == opening->schema.open;
    }

    bool permits_stock_interaction(Unreal::UObject* crate, Unreal::UFunction* function, const void* args)
    {
        if (!opening || crate != opening->context.crate || function != opening->schema.open ||
            !args || reinterpret_cast<Address>(args) % alignof(OpenParams) != 0 || !live(crate))
            return false;

        // These fields belong to the schema bound before the synchronous stock call.
        const auto& schema = opening->schema;
        if (!schema.opener || !schema.hit_component) return false;
        auto* pawn = schema.opener->GetObjectPropertyValue(schema.opener->ContainerPtrToValuePtr<void>(args));
        auto* hit = schema.hit_component->GetObjectPropertyValue(schema.hit_component->ContainerPtrToValuePtr<void>(args));
        return permits_stock_interaction(crate, pawn, hit, function);
    }

    bool permits_stock_script(Unreal::UObject* crate, Unreal::UFunction* function)
    {
        return opening && crate == opening->context.crate && function == opening->schema.script;
    }

    void install_hooks()
    {
        if (!enabled() || callback != Hook::ERROR_ID) return;
        callback = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            capture, {false, false, owner, STR("Observe exact stock crate loot")});
        spawn_callback = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            prepare_spawn, {false, false, owner, STR("Prepare exact stock crate spawn outputs")});
        if (callback == Hook::ERROR_ID || spawn_callback == Hook::ERROR_ID) uninstall_hooks();
        else
        {
            install_runtime_crate_hooks();
            installed.store(true, std::memory_order_release);
        }
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
        if (spawn_callback != Hook::ERROR_ID) Hook::UnregisterCallback(spawn_callback);
        for (auto& callback : runtime_crate_hooks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
        reset_resident_runtime_crates();
        callback = Hook::ERROR_ID;
        spawn_callback = Hook::ERROR_ID;
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishOpenNativeLootCrate", open_crate<false>);
        lua.register_function("SilverfishOpenNativeGuestLootCrate", open_crate<true>);
        lua.register_function("SilverfishDescribeNativeLootRoll", describe_loot_roll);
        if (env_flag("SILVERFISH_COOP_HEADLESS") && env_flag("SILVERFISH_COOP_TITLE_FIXTURES"))
        {
            lua.register_function("SilverfishArmNativeGuestLootOpenTiming", arm_guest_open_timing);
            lua.register_function("SilverfishTakeNativeGuestLootOpenTiming", take_guest_open_timing);
        }
        if (env_flag("SILVERFISH_COOP_NATIVE_FIXTURES"))
            lua.register_function("SilverfishSeedNativeLootLuckyLooter", seed_lucky_looter);
    }
}
