#include "stock_enemy_drops.hpp"
#include "authored_pickup.hpp"
#include "content_paths.hpp"
#include "enemy_loot.hpp"
#include "guest_drop_projection.hpp"
#include "guest_consumable.hpp"
#include "host_dig.hpp"
#include "host_resume.hpp"
#include "interaction_input.hpp"
#include "loot_escrow.hpp"
#include "loaded_object.hpp"
#include "resident_wallet.hpp"
#include "shared_loot.hpp"
#include "stock_cash.hpp"
#include "stock_prop_motion.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <DynamicOutput/DynamicOutput.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = H::TCallbackIterationData<void>;
    using Address = std::uintptr_t;
    using Clock = std::chrono::steady_clock;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto npc_path = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C");
    constexpr auto stock_spawn = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:SpawnLoot");
    constexpr auto stock_graph = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:ExecuteUbergraph_NPC_Master_BP");
    constexpr auto spawn_item = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:SpawnItemActor");
    constexpr auto item_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto actor_path = STR("/Script/Engine.Actor");
    constexpr auto prop_path = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto mail_graph = STR("/Game/Classes/Items/Package_Mail.Package_Mail_C:ExecuteUbergraph_Package_Mail");
    constexpr auto small_mail_graph = STR("/Game/Classes/Items/Package_Mail_Small.Package_Mail_Small_C:ExecuteUbergraph_Package_Mail_Small");
    constexpr auto package_contents_graph = STR("/Game/Classes/Items/Container_Item_Master.Container_Item_Master_C:ExecuteUbergraph_Container_Item_Master");
    constexpr auto hole_path = STR("/Game/Assets/StaticMeshes/Mesh_Misc/DigHole_BP.DigHole_BP_C");
    constexpr auto hole_graph = STR("/Game/Assets/StaticMeshes/Mesh_Misc/DigHole_BP.DigHole_BP_C:ExecuteUbergraph_DigHole_BP");
    constexpr auto hole_begin = STR("/Game/Assets/StaticMeshes/Mesh_Misc/DigHole_BP.DigHole_BP_C:ReceiveBeginPlay");
    constexpr auto buried_path = STR("/Game/Classes/Actors/BurriedItem_BP.BurriedItem_BP_C");
    constexpr auto buried_graph = STR("/Game/Classes/Actors/BurriedItem_BP.BurriedItem_BP_C:ExecuteUbergraph_BurriedItem_BP");
    constexpr auto buried_dig = STR("/Game/Classes/Actors/BurriedItem_BP.BurriedItem_BP_C:DigForItem");
    constexpr auto farmhouse_source_flag = STR("BurriedItem_BP_C_1-CrossRoads_P-");
    constexpr auto bolt_path = STR("/Game/Classes/Equipment/Eqp_Bolt.Eqp_Bolt_C");
    constexpr auto bolt_projectile = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/Bolt_Projectile_BP.Bolt_Projectile_BP_C");
    constexpr auto bolt_graph = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/Bolt_Projectile_BP.Bolt_Projectile_BP_C:ExecuteUbergraph_Bolt_Projectile_BP");
    constexpr std::size_t max_roll = 48;
    constexpr std::size_t max_recent_drops = 128;
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;

    struct Observation
    {
        U::FFrame* frame{};
        U::FWeakObjectPtr npc, world, killer_pawn, killer_save;
        std::array<U::FObjectProperty*, 5> deferred{};
        std::vector<U::FWeakObjectPtr> items;
        std::string killer;
        bool overflow{};
    };

    using OrdinaryOrigin = silverfish::stock_enemy_drops::OrdinaryOrigin;

    struct Drop
    {
        U::FWeakObjectPtr actor;
        std::uint64_t sequence{}, roll{};
        std::string npc, killer, actor_name, class_path;
        bool physics_prop{};
        std::optional<OrdinaryOrigin> ordinary;
    };

    Observation observing;
    struct BuriedObservation
    {
        U::FFrame* frame{};
        U::FWeakObjectPtr world, product_class;
        std::string source;
        bool managed{}, farmhouse{};
    } buried;
    struct DeferredSpawnObservation
    {
        U::FFrame* frame{};
        U::FWeakObjectPtr source, world;
        U::FObjectProperty* deferred{};
    } bolt_observing, mail_contents;
    U::FWeakObjectPtr reported_world;
    std::deque<Drop> recent;
    struct PendingDrop { std::uint64_t sequence; OrdinaryOrigin origin; std::string body; };
    struct FarmhouseBirth
    {
        U::FWeakObjectPtr world, source, save;
        std::optional<Drop> candidate;
        std::optional<PendingDrop> report;
        std::string guid, pickup_flag;
        Clock::time_point diagnose_after, retry_after;
        bool queued{}, warned{}, adopted{};
    } farmhouse;
    struct OrdinaryScope
    {
        struct Actor
        {
            U::FWeakObjectPtr object, streamed_level;
            std::string class_path, pickup_flag;
            bool from_stream{}, claimed{};
        };
        U::FWeakObjectPtr world, pawn, save;
        std::map<std::string, Actor, std::less<>> actors;
        std::optional<PendingDrop> pending;
    } ordinary;
    std::uint64_t sequence{}, roll{};
    std::atomic<bool> installed{};
    std::array<H::GlobalCallbackId, 3> hooks{H::ERROR_ID, H::ERROR_ID, H::ERROR_ID};

    struct DigRollFixture
    {
        U::FWeakObjectPtr world;
        U::FFrame* frame{};
        std::uint8_t* operand{};
    } dig_fixture;

    bool dig_fixture_enabled()
    {
        for (const auto* name : {"SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES"})
        {
            std::array<char, 2> value{};
            std::size_t length{};
            if (getenv_s(&length, value.data(), value.size(), name) || length != value.size() || value[0] != '1')
                return false;
        }
        return true;
    }

    bool enabled()
    {
        std::array<char, 2> value{};
        std::size_t length{};
        return getenv_s(&length, value.data(), value.size(), "SILVERFISH_COOP_NATIVE_LOOT") == 0 &&
            length == value.size() && value[0] == '1';
    }

    bool available() { return installed.load(std::memory_order_acquire) && U::IsInGameThreadRaw(); }
    Address address(const U::UObject* object) { return reinterpret_cast<Address>(object); }

    using silverfish::loaded_objects::find;

    template <class T> T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* value = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    U::UObject* object(U::UObject* receiver, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(receiver, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(receiver)) : nullptr;
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(excluded);
    }

    bool authority_in_level(U::AActor* actor, U::UWorld* world)
    {
        if (!live(actor) || !live(world)) return false;
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        auto* destroying = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        if (!role || role->GetPropertyValueInContainer(actor) != 3 ||
            !destroying || destroying->GetPropertyValueInContainer(actor)) return false;
        if (actor->GetLevel() == object(world, STR("PersistentLevel"))) return actor->GetWorld() == world;
        return silverfish::native_zone::visible_actor_level(actor, world);
    }

    U::UObject* listen_instance(U::UWorld* world)
    {
        if (!live(world)) return nullptr;
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* driver = object(world, STR("NetDriver"));
        return live(instance) && instance->GetClassPrivate() == find<U::UClass>(instance_path) &&
            live(driver) && object(driver, STR("World")) == world &&
            field<U::FObjectProperty>(driver, STR("ServerConnection")) && !object(driver, STR("ServerConnection")) ?
            instance : nullptr;
    }

    U::UWorld* source_world(U::AActor* actor)
    {
        auto* world = actor->GetWorld();
        if (listen_instance(world) && authority_in_level(actor, world)) return world;
        // A streamed actor can report its asset world. Resolve it against the
        // active listen scope and verify that this exact level is visible there.
        auto* listen_world = silverfish::native_interaction_input::current_listen_world();
        return world != listen_world && listen_instance(listen_world) && authority_in_level(actor, listen_world)
            ? listen_world : nullptr;
    }

    bool item_in_world(U::UObject* value, U::UWorld* world)
    {
        auto* item = find<U::UClass>(item_path);
        return live(value) && item && value->IsA(item) && authority_in_level(static_cast<U::AActor*>(value), world);
    }

    OrdinaryScope::Actor stock_drop_registration(U::UObject* actor, U::UWorld* world,
                                                  std::string_view class_path, std::string_view pickup_flag)
    {
        auto* level = static_cast<U::AActor*>(actor)->GetLevel();
        const bool streamed = level != object(world, STR("PersistentLevel"));
        return {actor, streamed ? level : nullptr, std::string{class_path}, std::string{pickup_flag}, streamed};
    }

    bool retire_claimed_actor(U::UWorld* world, U::FWeakObjectPtr original)
    {
        if (original.IsStale(false, true)) return true;
        auto* actor = static_cast<U::AActor*>(original.Get());
        if (!live(actor) || !silverfish::native_zone::loaded_actor_level(actor, world)) return false;
        auto* destroying = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        if (!destroying) return false;
        if (destroying->GetPropertyValueInContainer(actor)) return true;
        actor->SetActorEnableCollision(false);
        if (original.Get() == actor) actor->SetActorHiddenInGame(true);
        if (original.Get() == actor) actor->K2_DestroyActor();
        return original.Get() != actor || destroying->GetPropertyValueInContainer(actor);
    }

    void maintain_ordinary_drops(U::UWorld* world)
    {
        std::vector<std::string> retire;
        for (const auto& [guid, item] : ordinary.actors)
            if (item.claimed) retire.push_back(guid);
        for (const auto& guid : retire)
            if (const auto found = ordinary.actors.find(guid); found != ordinary.actors.end() &&
                retire_claimed_actor(world, found->second.object)) ordinary.actors.erase(guid);
        std::erase_if(ordinary.actors, [](const auto& entry) {
            const auto& item = entry.second;
            return !item.from_stream && item.object.IsStale(false, true);
        });
    }

    bool stock_dig_frame(U::UObject* receiver, U::FFrame& frame)
    {
        auto* caller = frame.PreviousFrame();
        return live(receiver) && receiver->GetClassPrivate() == find<U::UClass>(hole_path) &&
            frame.Object() == receiver && frame.Node() == find<U::UFunction>(hole_graph) && caller &&
            caller->Object() == receiver && caller->Node() == find<U::UFunction>(hole_begin);
    }

    int arm_dig_fixture(const Lua& lua)
    {
        if (!available() || !dig_fixture_enabled() || dig_fixture.frame || lua.get_stack_size() != 1 || !lua.is_integer(1))
            return 0;
        auto* world = find<U::UWorld>(STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"));
        const bool ready = world && address(world) == static_cast<Address>(lua.get_integer()) && listen_instance(world);
        if (ready) dig_fixture.world = world;
        lua.set_bool(ready);
        return 1;
    }

    void force_fixture_roll(U::UObject* receiver, U::FFrame& frame)
    {
        auto* world = static_cast<U::UWorld*>(dig_fixture.world.Get());
        if (!world || dig_fixture.frame || !stock_dig_frame(receiver, frame) ||
            !authority_in_level(static_cast<U::AActor*>(receiver), world) || !listen_instance(world)) return;
        auto& script = frame.Node()->GetScript();
        if (script.Num() < 195) return;
        constexpr std::array<std::uint8_t, 6> stock{0x1e, 0xcd, 0xcc, 0x4c, 0x3d, 0x16};
        auto* end = script.GetData() + 195;
        auto* match = std::search(script.GetData() + 170, end, stock.begin(), stock.end());
        if (match == end) return;
        // Test one real stock roll without waiting for the normal five-percent chance.
        constexpr float always = 1.0f;
        std::memcpy(match + 1, &always, sizeof(always));
        dig_fixture.frame = &frame;
        dig_fixture.operand = match + 1;
    }

    void restore_fixture_roll(U::FFrame& frame)
    {
        if (dig_fixture.frame != &frame) return;
        constexpr float stock_chance = 0.05f;
        std::memcpy(dig_fixture.operand, &stock_chance, sizeof(stock_chance));
        dig_fixture = {};
    }

    bool begin_roll(U::UWorld* world)
    {
        if (sequence > max_sequence - max_roll || roll >= max_sequence) return false;
        if (reported_world.Get() != world)
        {
            recent.clear();
            reported_world = world;
        }
        ++roll;
        return true;
    }

    void record_drop(U::UObject* actor, const std::string& source, const std::string& killer,
                     bool physics_prop = false, std::optional<OrdinaryOrigin> native = {})
    {
        if (recent.size() == max_recent_drops) recent.pop_front();
        recent.push_back({actor, ++sequence, roll, source, killer, RC::to_utf8_string(actor->GetFullName()),
            RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()), physics_prop, native});
        if (physics_prop)
            silverfish::native_stock_prop_motion::observe_stock_loot_birth(static_cast<U::UWorld*>(reported_world.Get()), actor);
    }

    U::UObject* finished_stock_spawn(U::FFrame& frame)
    {
        auto* function = frame.Node();
        if (!function || !frame.Locals()) return nullptr;
        const auto spawn_local = [&](const U::TCHAR* name) -> U::UObject* {
            auto* local = field<U::FObjectProperty>(function, name);
            if (!local || local->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm)) return nullptr;
            return local->GetObjectPropertyValue(local->ContainerPtrToValuePtr<void>(frame.Locals()));
        };
        auto* actor = spawn_local(STR("CallFunc_FinishSpawningActor_ReturnValue"));
        if (!live(actor) || actor != spawn_local(STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue")) ||
            actor->HasAnyFlags(U::RF_WasLoaded)) return nullptr;
        return actor;
    }

    bool already_observed(U::UWorld* world, U::UObject* actor)
    {
        return reported_world.Get() == world &&
            std::ranges::any_of(recent, [actor](const auto& row) { return row.actor.Get() == actor; });
    }

    void record_excavated_reward(U::UWorld* world, U::UObject* actor, const std::string& source)
    {
        auto* prop = find<U::UClass>(prop_path);
        const bool physics_prop = prop && actor->IsA(prop);
        if (physics_prop ? !authority_in_level(static_cast<U::AActor*>(actor), world) : !item_in_world(actor, world)) return;
        if (already_observed(world, actor) || !begin_roll(world)) return;
        const auto origin = physics_prop ? std::nullopt : std::optional{OrdinaryOrigin::buried};
        record_drop(actor, source, {}, physics_prop, origin);
    }

    void record_unearthed(U::UObject* receiver, U::FFrame& frame)
    {
        if (!stock_dig_frame(receiver, frame)) return;
        auto* world = source_world(static_cast<U::AActor*>(receiver));
        if (!world) return;

        auto* actor = finished_stock_spawn(frame);
        if (!actor) return;
        record_excavated_reward(world, actor, RC::to_utf8_string(receiver->GetFullName()));
    }

    void record_mail_prop(U::UObject* receiver, U::FFrame& frame, const U::TCHAR* graph_path)
    {
        auto* graph = find<U::UFunction>(graph_path);
        auto* owner = graph ? U::Cast<U::UClass>(graph->GetOuterPrivate()) : nullptr;
        if (!owner || !live(receiver) || frame.Object() != receiver || frame.Node() != graph ||
            !receiver->IsA(owner) ||
            !silverfish::native_guest_consumable::qualifies_mail_package(receiver->GetClassPrivate())) return;
        auto* package = static_cast<U::AActor*>(receiver);
        auto* world = source_world(package);
        auto* prop = find<U::UClass>(prop_path);
        if (!prop || !world) return;

        // The stock package graph can resume from a latent action. Its two
        // spawn locals identify the finished actor without scanning the level.
        auto* actor = finished_stock_spawn(frame);
        if (!actor || !actor->IsA(prop) || !authority_in_level(static_cast<U::AActor*>(actor), world) ||
            already_observed(world, actor) || !begin_roll(world)) return;
        record_drop(actor, RC::to_utf8_string(package->GetFullName()), {}, true);
    }

    void observe_mail_contents(U::UObject* receiver, U::FFrame& frame)
    {
        if (mail_contents.frame || !frame.Locals() || !live(receiver) || frame.Object() != receiver ||
            frame.Node() != find<U::UFunction>(package_contents_graph) ||
            !silverfish::native_guest_consumable::qualifies_mail_package(receiver->GetClassPrivate())) return;
        auto* package = static_cast<U::AActor*>(receiver);
        auto* world = source_world(package);
        auto* deferred = field<U::FObjectProperty>(frame.Node(), STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue"));
        auto* to_inventory = field<U::FBoolProperty>(receiver, STR("AddToInventory"));
        if (deferred && !deferred->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm) &&
            to_inventory && !to_inventory->GetPropertyValueInContainer(receiver) &&
            world)
            mail_contents = {&frame, package, world, deferred};
    }

    void record_mail_item(U::AActor* actor)
    {
        const auto& scope = mail_contents;
        auto* package = scope.source.Get();
        auto* world = static_cast<U::UWorld*>(scope.world.Get());
        auto* locals = scope.frame->Locals();
        if (!live(package) || !item_in_world(actor, world) || actor->HasAnyFlags(U::RF_WasLoaded) || !locals ||
            scope.deferred->GetObjectPropertyValue(scope.deferred->ContainerPtrToValuePtr<void>(locals)) != actor ||
            already_observed(world, actor) || !begin_roll(world)) return;
        record_drop(actor, RC::to_utf8_string(package->GetFullName()), {}, false, OrdinaryOrigin::enemy);
    }

    void observe_buried_spawn(U::UObject* receiver, U::FFrame& frame)
    {
        auto* base = find<U::UClass>(buried_path);
        auto* caller = frame.PreviousFrame();
        if (buried.frame || !base || !live(receiver) || !receiver->IsA(base) || frame.Object() != receiver ||
            frame.Node() != find<U::UFunction>(buried_graph) || !caller || caller->Object() != receiver ||
            caller->Node() != find<U::UFunction>(buried_dig)) return;
        auto* source = static_cast<U::AActor*>(receiver);
        auto* world = source_world(source);
        auto* reward = field<U::FClassProperty>(source, STR("BurriedActor"));
        auto* type = reward ? reward->GetObjectPropertyValue(reward->ContainerPtrToValuePtr<void>(source)) : nullptr;
        if (!live(type) || !world) return;
        buried = {&frame, world, type, RC::to_utf8_string(source->GetFullName()),
            silverfish::native_host_dig::manages_buried_source(receiver),
            farmhouse.world.Get() == world && farmhouse.source.Get() == receiver};
    }

    void record_buried_spawn(Iteration& call, U::FFrame& frame)
    {
        if (buried.frame != &frame) return;
        auto scope = std::exchange(buried, {});
        auto* world = static_cast<U::UWorld*>(scope.world.Get());
        auto* actor = call.OriginalFunctionCallPrevented() ? nullptr : finished_stock_spawn(frame);
        auto* instance = listen_instance(world);
        if (scope.farmhouse)
        {
            auto* save = farmhouse.save.Get();
            silverfish::resident_wallet::detail::Flags flags;
            if (object(instance, STR("SaveSlot_Ref")) != save || !flags.bind(save)) return;
            const auto source_flag = flags.read(U::FName{farmhouse_source_flag});
            const bool product_matches = actor && actor->GetClassPrivate() == scope.product_class.Get() &&
                item_in_world(actor, world);
            if (!product_matches && !source_flag &&
                authority_in_level(static_cast<U::AActor*>(farmhouse.source.Get()), world)) farmhouse = {};
            if (!product_matches || source_flag != 1 || !begin_roll(world)) return;
            farmhouse.candidate.emplace(Drop{actor, ++sequence, roll, scope.source, {},
                RC::to_utf8_string(actor->GetFullName()), RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()),
                false, OrdinaryOrigin::buried});
            return;
        }
        if (!actor || actor->GetClassPrivate() != scope.product_class.Get() || !instance) return;
        if (scope.managed)
        {
            silverfish::native_host_dig::record_buried_product(actor);
            return;
        }
        record_excavated_reward(world, actor, scope.source);
    }

    void observe_landing_bolt(U::UObject* receiver, U::FFrame& frame)
    {
        if (bolt_observing.frame || !frame.Locals() || !live(receiver) ||
            receiver->GetClassPrivate() != find<U::UClass>(bolt_projectile) ||
            frame.Object() != receiver || frame.Node() != find<U::UFunction>(bolt_graph)) return;
        auto* projectile = static_cast<U::AActor*>(receiver);
        auto* world = source_world(projectile);
        auto* deferred = field<U::FObjectProperty>(frame.Node(), STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue"));
        if (deferred && !deferred->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm)
            && world)
            bolt_observing = {&frame, projectile, world, deferred};
    }

    void record_landed_bolt(U::AActor* actor)
    {
        const auto& scope = bolt_observing;
        auto* projectile = scope.source.Get();
        auto* world = static_cast<U::UWorld*>(scope.world.Get());
        if (!scope.frame || !live(projectile) || !live(actor) || actor->GetClassPrivate() != find<U::UClass>(bolt_path) ||
            actor->HasAnyFlags(U::RF_WasLoaded) || !item_in_world(actor, world)) return;
        auto* locals = scope.frame->Locals();
        if (!locals || scope.deferred->GetObjectPropertyValue(scope.deferred->ContainerPtrToValuePtr<void>(locals)) != actor)
            return;
        auto* held = field<U::FBoolProperty>(actor, STR("HeldByPlayer"));
        auto* respawn = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        if (!held || held->GetPropertyValueInContainer(actor) || !respawn || respawn->GetPropertyValueInContainer(actor) != 0)
            return;
        if (!already_observed(world, actor) && begin_roll(world))
            record_drop(actor, RC::to_utf8_string(projectile->GetFullName()), {});
    }

    void collect(U::UObject* value)
    {
        if (!observing.frame || !item_in_world(value, static_cast<U::UWorld*>(observing.world.Get())) ||
            std::ranges::any_of(observing.items, [value](const auto& entry) { return entry.Get() == value; })) return;
        if (observing.items.size() == max_roll) observing.overflow = true;
        else observing.items.emplace_back(value);
    }

    void capture_begin(Iteration& call, U::AActor* actor)
    {
        if (!available() || call.OriginalFunctionCallPrevented()) return;
        if (bolt_observing.frame) record_landed_bolt(actor);
        if (mail_contents.frame) record_mail_item(actor);
        if (!observing.frame) return;
        auto* locals = observing.frame->Locals();
        if (locals && std::ranges::any_of(observing.deferred, [=](auto* property) {
                return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(locals)) == actor;
            })) collect(actor);
    }

    void before_spawn(Iteration& call, U::UObject* receiver, U::FFrame& frame, void*)
    {
        static const U::FName spawn_name{STR("SpawnLoot")};
        static const U::FName dig_graph{STR("ExecuteUbergraph_DigHole_BP")};
        static const U::FName thrown_bolt_graph{STR("ExecuteUbergraph_Bolt_Projectile_BP")};
        static const U::FName buried_item_graph{STR("ExecuteUbergraph_BurriedItem_BP")};
        static const U::FName contents_graph{STR("ExecuteUbergraph_Container_Item_Master")};
        auto* function = frame.Node();
        if (!available() || !function || call.OriginalFunctionCallPrevented()) return;
        if (function->GetFName() == dig_graph) force_fixture_roll(receiver, frame);
        if (function->GetFName() == thrown_bolt_graph) observe_landing_bolt(receiver, frame);
        if (function->GetFName() == buried_item_graph) observe_buried_spawn(receiver, frame);
        if (function->GetFName() == contents_graph) observe_mail_contents(receiver, frame);
        if (observing.frame || function->GetFName() != spawn_name || frame.Object() != receiver || !live(receiver)) return;
        auto* base = find<U::UClass>(npc_path);
        auto* caller = frame.PreviousFrame();
        if (!base || !receiver->IsA(base) || function != find<U::UFunction>(stock_spawn) || function->GetOuterPrivate() != base ||
            function->GetNumParms() != 0 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !caller || caller->Object() != receiver || caller->Node() != find<U::UFunction>(stock_graph)) return;

        auto* npc = static_cast<U::AActor*>(receiver);
        auto* world = source_world(npc);
        auto* instance = listen_instance(world);
        auto* alive = field<U::FBoolProperty>(npc, STR("Alive"));
        if (!instance || !alive || alive->GetPropertyValueInContainer(npc)) return;
        auto* actor = find<U::UClass>(actor_path);
        if (!actor || !frame.Locals()) return;

        // Each deferred result is live while FinishSpawningActor runs BeginPlay.
        // Reading this local at function return would lose every earlier loop item.
        constexpr auto root = STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue");
        Observation next;
        for (auto* prop : U::TFieldRange<U::FProperty>(function, U::EFieldIterationFlags::None))
        {
            const auto name = prop->GetFName().ToString();
            const std::basic_string_view<U::TCHAR> text{name};
            const std::basic_string_view<U::TCHAR> prefix{root};
            if (!text.starts_with(prefix)) continue;
            const auto suffix = text.substr(prefix.size());
            const int slot = suffix.empty() ? 0 : suffix.size() == 2 && suffix[0] == '_' &&
                suffix[1] >= '1' && suffix[1] <= '4' ? suffix[1] - '0' : -1;
            auto* local = U::CastField<U::FObjectProperty>(prop);
            auto* property_class = local ? local->GetPropertyClass().Get() : nullptr;
            if (slot < 0 || next.deferred[slot] || !property_class || local->GetArrayDim() != 1 ||
                !property_class->IsChildOf(actor) ||
                local->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm)) return;
            next.deferred[slot] = local;
        }
        if (std::ranges::any_of(next.deferred, [](auto* prop) { return prop == nullptr; })) return;
        auto* killer = object(npc, STR("LastDamagedMe"));
        auto* stock = object(instance, STR("SaveSlot_Ref"));
        silverfish::shared_loot::EscrowOwner participant{};
        if (live(killer) && killer->GetClassPrivate() == find<U::UClass>(pawn_path) &&
            silverfish::shared_loot::qualify_escrow_owner_in_world(world, address(killer),
                address(object(killer, STR("Save"))), address(stock), participant))
        {
            next.killer = RC::to_utf8_string(killer->GetFullName());
            if (participant.save != participant.stock)
            {
                next.killer_pawn = participant.pawn;
                next.killer_save = participant.save;
            }
        }
        next.frame = &frame;
        next.npc = npc;
        next.world = world;
        observing = std::move(next);
    }

    void after_spawn(Iteration& call, U::UObject* receiver, U::FFrame& frame, void*)
    {
        if (!available()) return;
        if (&frame == bolt_observing.frame) bolt_observing = {};
        if (&frame == mail_contents.frame) mail_contents = {};
        restore_fixture_roll(frame);
        if (buried.frame == &frame) record_buried_spawn(call, frame);
        static const U::FName dig_graph{STR("ExecuteUbergraph_DigHole_BP")};
        static const U::FName mail_name{STR("ExecuteUbergraph_Package_Mail")};
        static const U::FName small_mail_name{STR("ExecuteUbergraph_Package_Mail_Small")};
        if (frame.Node() && !call.OriginalFunctionCallPrevented())
        {
            const auto name = frame.Node()->GetFName();
            if (name == dig_graph) record_unearthed(receiver, frame);
            else if (name == mail_name) record_mail_prop(receiver, frame, mail_graph);
            else if (name == small_mail_name) record_mail_prop(receiver, frame, small_mail_graph);
        }
        if (!observing.frame) return;
        if (&frame != observing.frame)
        {
            static const U::FName passive_name{STR("FindPassiveEffect")};
            auto* killer = observing.killer_pawn.Get();
            if (killer && frame.Node() && frame.Node()->GetFName() == passive_name &&
                frame.PreviousFrame() && frame.PreviousFrame()->PreviousFrame() == observing.frame &&
                !call.OriginalFunctionCallPrevented())
            {
                auto* world = static_cast<U::UWorld*>(observing.world.Get());
                auto* instance = listen_instance(world);
                silverfish::shared_loot::EscrowOwner participant{};
                if (instance && receiver == instance && silverfish::shared_loot::qualify_escrow_owner_in_world(
                        world, address(killer), address(observing.killer_save.Get()),
                        address(object(instance, STR("SaveSlot_Ref"))), participant))
                    silverfish::native_enemy_loot::apply_stock_guest_bounty(frame, *observing.frame,
                        observing.npc.Get(), instance, participant);
                return;
            }
            if (!call.OriginalFunctionCallPrevented() && frame.PreviousFrame() == observing.frame &&
                frame.Node() == find<U::UFunction>(spawn_item) &&
                receiver == listen_instance(static_cast<U::UWorld*>(observing.world.Get())))
            {
                auto* result = field<U::FObjectProperty>(frame.Node(), STR("Actor"));
                if (!result || !result->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return;
                int remaining = frame.Node()->GetNumParms();
                for (auto* out = frame.OutParms(); out && remaining > 0; --remaining, out = out->NextOutParm)
                {
                    if (out->Property != result || !out->PropAddr) continue;
                    collect(result->GetObjectPropertyValue(out->PropAddr));
                    return;
                }
            }
            return;
        }
        auto finished = std::exchange(observing, {});
        auto* world = static_cast<U::UWorld*>(finished.world.Get());
        if (call.OriginalFunctionCallPrevented() || finished.overflow || finished.npc.Get() != receiver ||
            !listen_instance(world) || finished.items.empty() || !begin_roll(world))
            return;
        const auto source = RC::to_utf8_string(receiver->GetFullName());
        for (const auto& item : finished.items)
        {
            auto* actor = item.Get();
            if (item_in_world(actor, world))
                record_drop(actor, source, finished.killer, false, OrdinaryOrigin::enemy);
        }
    }

    int read_drop(const Lua& lua, bool physics_prop)
    {
        if (!available() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        const auto host = static_cast<Address>(lua.get_integer());
        const auto last = static_cast<std::uint64_t>(lua.get_integer());
        auto* world = static_cast<U::UWorld*>(reported_world.Get());
        auto* instance = listen_instance(world);
        auto* pawn = object(instance, STR("As Player FP"));
        if (!host || address(pawn) != host || !authority_in_level(static_cast<U::AActor*>(pawn), world) ||
            static_cast<U::AActor*>(pawn)->GetLevel() != object(world, STR("PersistentLevel"))) return 0;
        for (const auto& drop : recent)
        {
            if (drop.sequence <= last || drop.physics_prop != physics_prop) continue;
            if (physics_prop)
            {
                auto* actor = static_cast<U::AActor*>(drop.actor.Get());
                if (!authority_in_level(actor, world)) continue;
                lua.set_integer(static_cast<std::int64_t>(drop.sequence));
                lua.set_string(drop.actor_name);
                lua.set_string(drop.class_path);
                return 3;
            }
            lua.set_integer(static_cast<std::int64_t>(drop.sequence));
            lua.set_integer(static_cast<std::int64_t>(drop.roll));
            lua.set_string(drop.npc);
            lua.set_string(drop.killer.empty() ? "-" : drop.killer);
            lua.set_string(drop.actor_name);
            lua.set_string(drop.class_path);
            lua.set_bool(item_in_world(drop.actor.Get(), world));
            return 7;
        }
        return 0;
    }

    int read(const Lua& lua) { return read_drop(lua, false); }
    int read_spawned_prop(const Lua& lua) { return read_drop(lua, true); }
}

namespace silverfish::stock_enemy_drops
{
    std::optional<OrdinaryDrop> observe_ordinary_drop(U::UWorld* world, U::UObject* pawn, U::UObject* canonical)
    {
        if (!available() || !live(pawn) || !live(canonical)) return {};
        auto* instance = listen_instance(world);
        if (object(instance, STR("As Player FP")) != pawn || object(instance, STR("SaveSlot_Ref")) != canonical ||
            object(pawn, STR("Save")) != canonical) return {};
        if (farmhouse.world.Get() != world || farmhouse.save.Get() != canonical ||
            (farmhouse.adopted && (!farmhouse.candidate || !live(farmhouse.candidate->actor.Get())))) farmhouse = {};
        if (ordinary.world.Get() != world || ordinary.pawn.Get() != pawn || ordinary.save.Get() != canonical)
        {
            ordinary = {};
            ordinary.world = world;
            ordinary.pawn = pawn;
            ordinary.save = canonical;
            farmhouse.queued = false;
        }
        maintain_ordinary_drops(world);
        if (ordinary.world.Get() != world || ordinary.pawn.Get() != pawn || ordinary.save.Get() != canonical) return {};
        if (farmhouse.candidate && (farmhouse.report || farmhouse.adopted) && !farmhouse.queued)
        {
            const auto& drop = *farmhouse.candidate;
            if (auto* actor = drop.actor.Get(); item_in_world(actor, world))
            {
                ordinary.actors.try_emplace(farmhouse.guid,
                    stock_drop_registration(actor, world, drop.class_path, farmhouse.pickup_flag));
                if (farmhouse.report)
                    return OrdinaryDrop{farmhouse.report->sequence, farmhouse.report->origin, farmhouse.report->body};
                farmhouse.queued = true;
            }
        }
        if (ordinary.pending) return OrdinaryDrop{ordinary.pending->sequence, ordinary.pending->origin, ordinary.pending->body};
        if (reported_world.Get() != world) return {};
        const auto now = Clock::now();
        const bool protected_birth = farmhouse.candidate && !farmhouse.report && !farmhouse.adopted &&
            now >= farmhouse.retry_after;
        // A stream can hide between stock spawn and publication. Keep the
        // observation while that same level remains loaded, and let ready drops
        // in other rooms publish without waiting for this room to become visible.
        auto found = recent.end();
        if (!protected_birth)
        {
            found = std::find_if(recent.begin(), recent.end(), [world](Drop& row) {
                if (!row.ordinary) return false;
                auto* actor = static_cast<U::AActor*>(row.actor.Get());
                if (item_in_world(actor, world)) return true;
                if (!silverfish::native_zone::loaded_actor_level(actor, world)) row.ordinary.reset();
                return false;
            });
        }
        if (!protected_birth && found == recent.end()) return {};
        auto& drop = protected_birth ? *farmhouse.candidate : *found;
        const auto origin = *drop.ordinary;
        if (protected_birth) farmhouse.retry_after = now + std::chrono::milliseconds(250);
        else drop.ordinary.reset();
        auto* actor = drop.actor.Get();
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        auto* stacks = field<U::FBoolProperty>(actor, STR("Stacks"));
        const auto respawn = mode ? mode->GetPropertyValueInContainer(actor) : -1;
        const bool marks_pickup = origin == OrdinaryOrigin::buried && respawn == 2;
        if (!item_in_world(actor, world) ||
            !native_guest_drop_projection::qualifies_resident_original(static_cast<U::AActor*>(actor), world) ||
            (protected_birth ? !marks_pickup : respawn != 0 && !marks_pickup) ||
            !stacks ||
            stock_cash::is_family(actor->GetClassPrivate())) return {};
        const std::string_view class_path{drop.class_path};
        if (!content_paths::item_class(class_path)) return {};
        const auto object_class = class_path.substr(class_path.find('.') + 1);
        const auto* level = static_cast<U::AActor*>(actor)->GetLevel();
        const auto prefix = std::format("{} {}.{}_", object_class,
            RC::to_utf8_string(level->GetPathName()), object_class);
        const std::string_view name{drop.actor_name};
        if (!name.starts_with(prefix)) return {};
        const auto instance_number = name.substr(prefix.size());
        if (instance_number.empty() || instance_number.size() > 10 ||
            !std::ranges::all_of(instance_number, [](char digit) { return digit >= '0' && digit <= '9'; })) return {};
        const bool stackable = stacks->GetPropertyValueInContainer(actor);
        if (ordinary.actors.size() >= max_recent_drops + (protected_birth ? 1 : 0) ||
            std::ranges::any_of(ordinary.actors, [actor](const auto& entry) { return entry.second.object.Get() == actor; }))
            return {};
        const auto captured_sequence = drop.sequence;
        const auto actor_ref = drop.actor;
        const auto actor_name = drop.actor_name;
        const auto item_class = drop.class_path;
        const auto row = loot_escrow::export_stock_actor_drop(pawn, canonical, actor);
        if (!row || actor_ref.Get() != actor || !item_in_world(actor, world) ||
            row->actor_name != actor_name || row->row.class_path != item_class ||
            ordinary.world.Get() != world || ordinary.pawn.Get() != pawn || ordinary.save.Get() != canonical)
            return {};
        const auto pickup_flag = marks_pickup ? native_authored_pickup::pickup_flag(actor, world) : std::string{};
        if (marks_pickup && (pickup_flag.empty() || actor_ref.Get() != actor)) return {};
        const int count = stackable ? row->ammo : 1;
        if (count < 1) return {};
        constexpr std::array limits{1e7, 1e7, 1e7, 360., 360., 360., 100., 100., 100.};
        for (std::size_t axis = 0; axis < row->transform.size(); ++axis)
            if (!std::isfinite(row->transform[axis]) || std::abs(row->transform[axis]) > limits[axis] ||
                (axis >= 6 && row->transform[axis] == 0)) return {};
        auto body = std::format("{}\t{}\t{}\t{}\t{}", row->actor_name, row->row.guid, row->row.class_path, count, row->ammo);
        for (const auto value : row->transform) body.append(std::format("\t{:.17g}", value));
        body.append("\t").append(row->row.text);
        if (!pickup_flag.empty()) body.append("\t").append(pickup_flag);
        if (!ordinary.actors.try_emplace(row->row.guid, stock_drop_registration(actor, world, item_class, pickup_flag)).second)
            return {};
        if (protected_birth)
        {
            farmhouse.guid = row->row.guid;
            farmhouse.pickup_flag = pickup_flag;
            farmhouse.report.emplace(PendingDrop{captured_sequence, origin, std::move(body)});
            return OrdinaryDrop{captured_sequence, origin, farmhouse.report->body};
        }
        ordinary.pending = PendingDrop{captured_sequence, origin, std::move(body)};
        return OrdinaryDrop{captured_sequence, origin, ordinary.pending->body};
    }

    void consume_ordinary_drop(std::uint64_t sequence)
    {
        if (!available()) return;
        if (farmhouse.report && farmhouse.report->sequence == sequence) farmhouse.queued = true;
        else if (ordinary.pending && ordinary.pending->sequence == sequence)
            ordinary.pending.reset();
    }

    OrdinaryProjection project_ordinary_drop(U::UWorld* world, U::UObject* pawn,
                                             std::string_view guid, std::string_view class_path)
    {
        if (!available() || !world || !pawn || ordinary.world.Get() != world || ordinary.pawn.Get() != pawn) return {};
        const auto found = ordinary.actors.find(guid);
        if (found == ordinary.actors.end() || found->second.claimed || found->second.class_path != class_path) return {};
        const auto& item = found->second;
        auto* actor = item.object.Get();
        if (item_in_world(actor, world)) return {actor, false};
        // A hidden but loaded level can return with its original actor intact.
        const bool retired_by_streaming = item.from_stream && item.object.IsStale(false, true) &&
            item.streamed_level.IsStale(false, true);
        return {nullptr, retired_by_streaming};
    }

    bool release_ordinary_drop(U::UWorld* world, U::UObject* pawn, std::string_view guid)
    {
        if (!available() || !world || !pawn || ordinary.world.Get() != world || ordinary.pawn.Get() != pawn) return false;
        const auto found = ordinary.actors.find(guid);
        if (found == ordinary.actors.end()) return true;
        if (found->second.claimed || (guid == farmhouse.guid && pending_farmhouse_birth(world))) return false;
        if (auto* actor = found->second.object.Get(); actor && native_guest_drop_projection::owns_actor(actor)) return false;
        ordinary.actors.erase(found);
        return true;
    }

    void retire_claimed_ordinary_drop(U::UWorld* world, U::UObject* pawn, std::string_view guid)
    {
        if (!available() || !world || !pawn || ordinary.world.Get() != world || ordinary.pawn.Get() != pawn) return;
        if (const auto found = ordinary.actors.find(guid); found != ordinary.actors.end()) found->second.claimed = true;
    }

    bool has_ordinary_drops()
    {
        return available() && (farmhouse.world.Get() || (ordinary.world.Get() && (!ordinary.actors.empty() || !recent.empty())));
    }

    bool waiting_for_ordinary_adoption(U::UObject* actor)
    {
        if (!has_ordinary_drops() || !actor) return false;
        if (farmhouse.candidate && farmhouse.candidate->actor.Get() == actor) return true;
        if (std::ranges::any_of(ordinary.actors, [actor](const auto& entry) { return entry.second.object.Get() == actor; }))
            return true;
        return ordinary.world.Get() == reported_world.Get() && std::ranges::any_of(recent, [actor](const auto& row) {
            return row.ordinary.has_value() && row.actor.Get() == actor;
        });
    }

    bool reserve_farmhouse_birth(U::UWorld* world, U::UObject* source, U::UObject* canonical)
    {
        if (!available() || !world || !source || !canonical || pending_farmhouse_birth(world) ||
            ordinary.world.Get() != world || ordinary.save.Get() != canonical ||
            object(listen_instance(world), STR("SaveSlot_Ref")) != canonical) return false;
        farmhouse = {world, source, canonical};
        farmhouse.diagnose_after = Clock::now() + std::chrono::seconds(2);
        return true;
    }

    bool pending_farmhouse_birth(U::UWorld* world)
    {
        if (!available() || !world || farmhouse.world.Get() != world || farmhouse.adopted) return false;
        auto* saved = farmhouse.save.Get();
        if (!saved || object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != saved) return false;
        if (!farmhouse.warned && Clock::now() >= farmhouse.diagnose_after)
        {
            farmhouse.warned = true;
            if (!farmhouse.candidate || !live(farmhouse.candidate->actor.Get()))
                RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] The farmhouse dig has no verified stock package. Checkpoint deferred.\n"));
            else if (!farmhouse.report)
                RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] The farmhouse package could not be captured as a typed drop. Checkpoint deferred.\n"));
            else
                RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] The farmhouse package escrow has not been accepted. Checkpoint deferred.\n"));
        }
        return true;
    }

    bool match_buried_pickup(U::UWorld* world, U::UObject* pawn,
        std::string_view guid, std::string_view class_path, std::string_view pickup_flag)
    {
        if (!available() || ordinary.world.Get() != world || ordinary.pawn.Get() != pawn || pickup_flag.empty()) return false;
        const auto found = ordinary.actors.find(guid);
        return found != ordinary.actors.end() && !found->second.claimed && found->second.class_path == class_path &&
            found->second.pickup_flag == pickup_flag;
    }

    void confirm_buried_pickup(U::UWorld* world, std::string_view guid, std::string_view pickup_flag)
    {
        if (pending_farmhouse_birth(world) && !pickup_flag.empty() && farmhouse.guid == guid &&
            farmhouse.pickup_flag == pickup_flag)
        {
            farmhouse.adopted = true;
            farmhouse.report.reset();
        }
    }

    void clear_ordinary_drops()
    {
        ordinary = {};
        farmhouse.queued = false;
    }

    bool track_observer_reward(U::UObject* observer, U::UObject* reward)
    {
        const auto* type = live(observer) ? observer->GetClassPrivate() : nullptr;
        if (!available() || !type || type->GetPathName() != STR("/Game/Classes/Anomalies/Observers_BP.Observers_BP_C"))
            return false;
        auto* world = source_world(static_cast<U::AActor*>(observer));
        if (!world || !item_in_world(reward, world)) return false;
        if (already_observed(world, reward)) return true;
        if (!begin_roll(world)) return false;
        const auto origin = native_host_resume::ordinary_active() ? std::optional{OrdinaryOrigin::reward} : std::nullopt;
        record_drop(reward, RC::to_utf8_string(observer->GetFullName()), {}, false, origin);
        return true;
    }

    bool verify_live_drop(Address host, Address actor, std::uint64_t requested,
                          shared_loot::EscrowOwner& context, U::UObject*& drop)
    {
        if (!available() || !host || !actor || !requested) return false;
        auto* world = static_cast<U::UWorld*>(reported_world.Get());
        auto* instance = listen_instance(world);
        auto* pawn = object(instance, STR("As Player FP"));
        auto* stock = object(instance, STR("SaveSlot_Ref"));
        if (address(pawn) != host ||
            !shared_loot::qualify_stock_drop_capture(world, host, address(stock), context)) return false;
        const auto found = std::ranges::find_if(recent, [requested](const auto& row) { return row.sequence == requested; });
        if (found == recent.end() || found->physics_prop) return false;
        auto* candidate = found->actor.Get();
        if (address(candidate) != actor || !item_in_world(candidate, world)) return false;
        drop = candidate;
        return true;
    }

    void install_hooks()
    {
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        hooks[0] = H::RegisterProcessLocalScriptFunctionPreCallback(before_spawn,
            {false, false, owner, STR("Observe the stock NPC loot frame")});
        hooks[1] = H::RegisterProcessLocalScriptFunctionPostCallback(after_spawn,
            {false, false, owner, STR("Record stock NPC drop actors")});
        hooks[2] = H::RegisterBeginPlayPostCallback(capture_begin,
            {false, false, owner, STR("Observe stock deferred item spawns")});
        if (std::ranges::find(hooks, H::ERROR_ID) != hooks.end()) uninstall_hooks();
        else installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        observing = {};
        dig_fixture = {};
        recent.clear();
        clear_ordinary_drops();
        farmhouse = {};
        reported_world = U::FWeakObjectPtr{};
        buried = {};
        mail_contents = {};
        for (auto& hook : hooks)
        {
            if (hook != H::ERROR_ID) H::UnregisterCallback(hook);
            hook = H::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishReadStockEnemyDrop", read);
        lua.register_function("SilverfishReadStockSpawnedProp", read_spawned_prop);
        if (dig_fixture_enabled()) lua.register_function("SilverfishArmStockDigRollFixture", arm_dig_fixture);
    }
}
