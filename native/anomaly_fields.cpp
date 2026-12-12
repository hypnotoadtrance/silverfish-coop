#include "anomaly_fields.hpp"

#include "content_paths.hpp"
#include "guest_drop_projection.hpp"
#include "guest_join.hpp"
#include "guest_lightning.hpp"
#include "guest_primary_input.hpp"
#include "guest_regen.hpp"
#include "host_resume.hpp"
#include "physics_body_velocity.hpp"
#include "resident_mushrooms.hpp"
#include "session_observation.hpp"
#include "stock_actor_reference.hpp"
#include "stock_enemy_drops.hpp"
#include "stock_explosion_cue.hpp"
#include "stock_power.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <cstdlib>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    using Iteration = H::TCallbackIterationData<void>;
    using Lua = RC::LuaMadeSimple::Lua;
    using Clock = std::chrono::steady_clock;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto field_class = STR("/Game/Classes/Actors/AnomalyField_BP.AnomalyField_BP_C");
    constexpr auto day_cycle_class = STR("/Game/Classes/Actors/DayCycle_SunControler_BP.DayCycle_SunControler_BP_C");
    constexpr auto rain_class = STR("/Game/Classes/Actors/Rain_BP.Rain_BP_C");
    constexpr auto mushroom_patch = STR("/Game/Assets/PCG_Brushes/MushroomPatch_BP.MushroomPatch_BP_C");
    constexpr auto trap_overlap = STR("BndEvt__Starburst_BP_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto glass_web_class = STR("/Game/Classes/Anomalies/GlassWeb_BP.GlassWeb_BP_C");
    constexpr auto glass_thread_class = STR("/Game/Classes/Anomalies/GlassThread_BP.GlassThread_BP_C");
    constexpr auto electrode_class = STR("/Game/Classes/Anomalies/Electrode_BP.Electrode_BP_C");
    constexpr auto starburst_class = STR("/Game/Classes/Anomalies/Starburst_BP.Starburst_BP_C");
    constexpr auto burner_class = STR("/Game/Classes/Anomalies/BurnerTrap_BP.BurnerTrap_BP_C");
    constexpr auto acid_pool_class = STR("/Game/Classes/Anomalies/AcidPool_BP.AcidPool_BP_C");
    constexpr auto player_pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto acid_dot_class = STR("/Game/Classes/Actors/StatusEffect_Actors/DotVolume.DotVolume_C");
    constexpr auto spinning_class = STR("/Game/Classes/Anomalies/SpinningBall_Anomaly.SpinningBall_Anomaly_C");
    constexpr auto radiation_class = STR("/Game/Classes/Anomalies/RadSource_BP.RadSource_BP_C");
    constexpr auto gravity_class = STR("/Game/Classes/Anomalies/GravityAnomaly_BP.GravityAnomaly_BP_C");
    constexpr auto pyrogeist_class = STR("/Game/Classes/Anomalies/Pyrogeist_BP.Pyrogeist_BP_C");
    constexpr auto directed_jet_class = STR("/Game/Classes/Anomalies/Fire_Jet_Directed_BP.Fire_Jet_Directed_BP_C");
    constexpr auto fire_class = STR("/Game/Classes/Anomalies/Fire_BP.Fire_BP_C");
    constexpr auto shadow_class = STR("/Game/Classes/Anomalies/ShadowSphere_BP.ShadowSphere_BP_C");
    constexpr auto angler_class = STR("/Game/Classes/Anomalies/AnglerLamp_BP.AnglerLamp_BP_C");
    constexpr auto observer_class = STR("/Game/Classes/Anomalies/Observers_BP.Observers_BP_C");
    constexpr auto item_class = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto crossroads_world = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P");
    constexpr auto vortex_class = STR("/Game/Classes/Anomalies/VortexTrap_BP.VortexTrap_BP_C");
    constexpr auto roaming_teleport_class = STR("/Game/Classes/Anomalies/Wandering_Teleport_BP.Wandering_Teleport_BP_C");
    constexpr auto lingering_class = STR("/Game/Classes/Anomalies/Lingering_Teleport_BP1.Lingering_Teleport_BP1_C");
    constexpr auto artifact_spawner_class = STR("/Game/Classes/Actors/Artifact_Spawner_BP.Artifact_Spawner_BP_C");
    constexpr auto lingering_overlap = STR("BndEvt__Lingering_Teleport_BP1_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto physics_prop = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto acid_bottle = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_AcidBottle.Prop_AcidBottle_C");
    constexpr auto scrap_wood_post = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_ScrapWood_Post.Prop_ScrapWood_Post_C");
    constexpr auto fixed_prop = STR("/Game/Assets/StaticMeshes/Destructable/Explosive_Prop_Master_BP.Explosive_Prop_Master_BP_C");
    constexpr auto standing_tank_class = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Standing_FuelTank.Prop_Standing_FuelTank_C");
    constexpr auto destructible = STR("/Game/Assets/StaticMeshes/Destructable/Static_DestructableObject_Master_BP.Static_DestructableObject_Master_BP_C");
    constexpr auto landmine_class = STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C");
    constexpr auto drum_fire_class = STR("/Game/Classes/Anomalies/Fire_Molotov.Fire_Molotov_C");
    constexpr std::array<std::wstring_view, 4> canister_classes{
        STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_PropaneTank_Small.Prop_PropaneTank_Small_C"),
        STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_PropaneTank_Tall.Prop_PropaneTank_Tall_C"),
        STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_FuelDrum.Prop_FuelDrum_C"),
        standing_tank_class,
    };
    constexpr std::array<std::wstring_view, 8> replicated_classes{
        starburst_class,
        burner_class,
        vortex_class,
        gravity_class,
        electrode_class,
        roaming_teleport_class,
        glass_web_class,
        spinning_class,
    };
    std::array<H::GlobalCallbackId, 5> hooks{H::ERROR_ID, H::ERROR_ID, H::ERROR_ID, H::ERROR_ID, H::ERROR_ID};
    U::FName spawn_field, overlap, electrode, roaming_teleport, fixed_prop_name, update_storm_track, rain_lightning_strike;
    U::FName starburst_name, vortex_name, burner_name;
    U::FName gravity, gravity_graph, gravity_add_actors;
    U::FName radiation_source, radiation_graph, radiation_damage;
    U::FName glass_web, glass_thread, glass_generate, glass_overlap, glass_break;
    U::FName pyrogeist, pyrogeist_graph, directed_jet, fire_graph, fire_damage;
    U::FName shadow, shadow_graph;
    U::FName angler;
    std::array<U::FName, 4> angler_events;
    U::FName observer, observer_check, observer_absorb, observer_catch;
    std::array<U::FName, 3> observer_events;
    bool shadow_replication{};
    bool angler_replication{};
    bool observer_enabled{};
    bool observer_fixture{};
    bool observer_reward_replication_fixture{};
    H::GlobalCallbackId stock_script_post = H::ERROR_ID, stock_internal_post = H::ERROR_ID;
    H::GlobalCallbackId stock_event_post = H::ERROR_ID, stock_actor_begin = H::ERROR_ID, throwable_actor_begin = H::ERROR_ID;
    H::GlobalCallbackId short_bolt_end = H::ERROR_ID;
    U::FName patch_name;
    std::array<U::FName, 3> patch_events;
    std::array<U::FName, 6> electrode_events;
    std::array<U::FName, 9> roaming_events;
    U::FName lingering_teleport, artifact_spawner, spawn_anomalies, teleport_fx, teleport_actor;
    std::array<U::FName, canister_classes.size()> canister_names;
    std::array<U::FName, 16> canister_events;
    U::FName fuel_drum, fuel_drum_graph, prop_broken, receive_tick, drum_fire_name, drum_explosion_name, standing_tank_name;
    U::FName stock_detonate, stock_spawn_explosion, stock_mine_graph;
    std::array<U::FName, 3> explosion_prop_graphs;
    U::FName user_construction_script, scrap_wood_post_name;
    std::array<U::FName, 5> fixed_prop_events;
    U::FName destructible_name, landmine_name, detonate_mine;
    U::FName acid_pool_name, acid_dot_name, acid_fizzle, acid_extinguish, acid_actor_damage, dot_damage, receive_begin;
    std::array<U::FName, 8> destructible_events;
    std::array<U::FName, 3> destructible_gib_events;
    thread_local bool guest_session{};
    thread_local U::FWeakObjectPtr projecting_acid_pool;
    thread_local U::FWeakObjectPtr observed_world;
    thread_local std::int64_t skipped{}, blocked_triggers{}, blocked_canister_calls{}, blocked_fixed_prop_calls{};
    thread_local U::FWeakObjectPtr patch_world;
    thread_local std::int64_t blocked_patches{};
    thread_local U::FWeakObjectPtr storm_world;
    thread_local std::int64_t blocked_storm_updates{};

    struct PendingLoad
    {
        U::FWeakObjectPtr driver, connection;
        U::FWorldContext* context{};
        std::wstring package;
    };
    thread_local PendingLoad loading;

    struct ObserverTarget
    {
        U::FWeakObjectPtr actor, pawn;
        Clock::time_point expires;
    };
    thread_local std::array<ObserverTarget, 32> observer_targets;

    struct ObserverCheck
    {
        U::FWeakObjectPtr actor, pawn, prior;
        U::FFrame* frame{};
    };
    thread_local ObserverCheck checking_observer;
    struct ObserverOffering
    {
        U::FFrame* frame{};
        U::FObjectProperty *deferred{}, *blast{};
        U::FWeakObjectPtr world, source, reward;
    };
    thread_local ObserverOffering observer_offering;
    thread_local std::array<U::FWeakObjectPtr, 32> observer_rewards;
    thread_local std::int64_t observer_offers{}, observer_reward_results{};

    bool installed()
    {
        for (const auto id : hooks) if (id == H::ERROR_ID) return false;
        return true;
    }

    bool opt_in(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 && size == value.size() && value[0] == '1';
    }

    template <typename T>
    T* property(U::UObject* owner, const U::TCHAR* name)
    {
        return owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* member = property<U::FObjectProperty>(owner, name);
        return member ? member->GetObjectPropertyValue(member->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool actual_observer(U::UObject* actor)
    {
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        return type && type->GetFName() == observer && type->GetPathName() == observer_class;
    }

    bool qualifies_observer_target(U::UObject* actor, U::UObject* pawn)
    {
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!actual_observer(actor) || !pawn || actor->HasAnyFlags(destroyed)) return false;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* canonical = object(instance, STR("SaveSlot_Ref"));
        if (!world ||
            !silverfish::native_guest_regen::qualifies_detached_guest(pawn, object(pawn, STR("Save")), canonical)) return false;
        auto* body = static_cast<U::AActor*>(pawn);
        if (body->GetWorld() != world) return false;
        const auto at = static_cast<U::AActor*>(actor)->K2_GetActorLocation();
        const auto point = body->K2_GetActorLocation();
        const auto x = at.X() - point.X(), y = at.Y() - point.Y(), z = at.Z() - point.Z();
        return x*x + y*y + z*z <= 2000.0 * 2000.0;
    }

    int set_observer_target(const Lua& lua)
    {
        bool accepted = false;
        if (observer_enabled && !guest_session && U::IsInGameThreadRaw() &&
            stock_script_post != H::ERROR_ID && stock_internal_post != H::ERROR_ID &&
            lua.get_stack_size() == 2 && lua.is_string(1) && lua.is_string(2))
        {
            const auto actor_path = RC::to_generic_string(lua.get_string());
            const auto pawn_path = RC::to_generic_string(lua.get_string());
            constexpr std::wstring_view persistent = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.");
            if (actor_path.size() <= 512 && pawn_path.size() <= 512 && actor_path.starts_with(persistent) &&
                (pawn_path.empty() || pawn_path.starts_with(persistent)))
            {
                auto* actor = U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr, actor_path.c_str());
                auto* pawn = pawn_path.empty() ? nullptr
                    : U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr, pawn_path.c_str());
                if (actual_observer(actor) && (pawn_path.empty() || qualifies_observer_target(actor, pawn)))
                {
                    const auto now = Clock::now();
                    auto found = std::ranges::find_if(observer_targets, [&](const ObserverTarget& entry) { return entry.actor.Get() == actor; });
                    if (found == observer_targets.end() && pawn)
                        found = std::ranges::find_if(observer_targets, [&](const ObserverTarget& entry) {
                            return !entry.actor.Get() || entry.expires <= now;
                        });
                    if (found != observer_targets.end())
                    {
                        *found = pawn ? ObserverTarget{actor, pawn, now + std::chrono::milliseconds(750)} : ObserverTarget{};
                        accepted = true;
                    }
                }
            }
        }
        lua.set_bool(accepted);
        return 1;
    }

    void begin_observer_check(Iteration& call, U::UObject* actor, U::FFrame& frame)
    {
        auto* method = frame.Node();
        if (!observer_enabled || guest_session || checking_observer.frame || !method ||
            method->GetFName() != observer_check || !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented() ||
            !actual_observer(actor) || method->GetOuterPrivate() != actor->GetClassPrivate()) return;
        const auto now = Clock::now();
        auto found = std::ranges::find_if(observer_targets, [&](const ObserverTarget& entry) {
            return entry.expires > now && entry.actor.Get() == actor;
        });
        if (found == observer_targets.end()) return;
        auto* pawn = found->pawn.Get();
        auto* member = property<U::FObjectProperty>(actor, STR("As Player FP"));
        if (!member || !qualifies_observer_target(actor, pawn)) return;
        auto* address = member->ContainerPtrToValuePtr<void>(actor);
        checking_observer = {actor, pawn, member->GetObjectPropertyValue(address), &frame};
        member->SetObjectPropertyValue(address, pawn);
    }

    void end_observer_check(Iteration&, U::UObject*, U::FFrame& frame, void*)
    {
        if (checking_observer.frame != &frame) return;
        auto* actor = checking_observer.actor.Get();
        auto* member = property<U::FObjectProperty>(actor, STR("As Player FP"));
        if (member)
        {
            auto* address = member->ContainerPtrToValuePtr<void>(actor);
            if (member->GetObjectPropertyValue(address) == checking_observer.pawn.Get())
                member->SetObjectPropertyValue(address, checking_observer.prior.Get());
        }
        checking_observer = {};
    }

    thread_local std::optional<U::FWeakObjectPtr> watched_observer_throw;
    thread_local bool stock_observer_attempted{};

    void observe_stock_observer_attempt(Iteration& call, U::UObject* actor, U::UFunction* method, const void* args)
    {
        if (!watched_observer_throw || stock_observer_attempted || !method || !args || call.OriginalFunctionCallPrevented() ||
            method->GetFName() != observer_catch || !actual_observer(actor) ||
            method->GetOuterPrivate() != actor->GetClassPrivate() || method->GetNumParms() != 2 ||
            method->GetReturnProperty() || method->GetParmsSize() < sizeof(void*)) return;
        auto* item = watched_observer_throw->Get();
        if (!item) return;
        auto* input = property<U::FObjectProperty>(method, STR("InputPin"));
        if (input && input->HasAnyPropertyFlags(U::CPF_Parm) && input->GetOffset_Internal() == 0 &&
            input->GetObjectPropertyValue(input->ContainerPtrToValuePtr<void>(args)) == item)
            stock_observer_attempted = true;
    }

    void begin_observer_offering(Iteration& call, U::UObject* actor, U::FFrame& frame)
    {
        auto* method = frame.Node();
        if (!observer_enabled || guest_session || observer_offering.frame || !method ||
            method->GetFName() != observer_absorb || frame.Object() != actor || call.OriginalFunctionCallPrevented() ||
            !U::IsInGameThreadRaw() || !actual_observer(actor) || method->GetOuterPrivate() != actor->GetClassPrivate() ||
            method->GetNumParms() != 1 || method->GetReturnProperty() || !frame.Locals()) return;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        auto* driver = object(world, STR("NetDriver"));
        if (!world || (!silverfish::native_host_resume::ordinary_active() && world->GetPathName() != crossroads_world) ||
            !driver || object(driver, STR("World")) != world ||
            !property<U::FObjectProperty>(driver, STR("ServerConnection")) || object(driver, STR("ServerConnection"))) return;
        ++observer_offers;

        // Follow only the stock artifact spawn. The unsuffixed local is the damaging burst.
        U::FObjectProperty *reward{}, *blast{};
        for (auto* member : U::TFieldRange<U::FProperty>(method, U::EFieldIterationFlags::None))
        {
            auto* deferred = U::CastField<U::FObjectProperty>(member);
            if (!deferred || deferred->GetArrayDim() != 1 ||
                deferred->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm)) continue;
            const auto name = member->GetFName().ToString();
            if (name == STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue_1")) reward = deferred;
            else if (name == STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue")) blast = deferred;
        }
        if (reward && blast) observer_offering = {&frame, reward, blast, world, actor, {}};
    }

    void capture_observer_reward(Iteration& call, U::AActor* actor)
    {
        if (!observer_offering.frame || call.OriginalFunctionCallPrevented() || !actor || !U::IsInGameThreadRaw()) return;
        const auto* member = observer_offering.deferred;
        auto* locals = observer_offering.frame->Locals();
        if (!locals || member->GetObjectPropertyValue(member->ContainerPtrToValuePtr<void>(locals)) != actor) return;
        if (actor->GetWorld() == observer_offering.world.Get()) observer_offering.reward = actor;
    }

    void end_observer_offering(Iteration& call, U::UObject* observer_actor, U::FFrame& frame)
    {
        if (observer_offering.frame != &frame) return;
        auto* item = observer_offering.reward.Get();
        auto* world = observer_offering.world.Get();
        observer_offering = {};
        if (call.OriginalFunctionCallPrevented()) return;
        auto* base = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, item_class);
        if (!item || !base || !item->IsA(base) || static_cast<U::AActor*>(item)->GetWorld() != world) return;
        if (!observer_reward_replication_fixture)
        {
            if (silverfish::stock_enemy_drops::track_observer_reward(observer_actor, item)) ++observer_reward_results;
            return;
        }
        ++observer_reward_results;
        if (std::ranges::any_of(observer_rewards, [&](const auto& entry) { return entry.Get() == item; })) return;
        auto slot = std::ranges::find_if(observer_rewards, [](const auto& entry) { return !entry.Get(); });
        if (slot != observer_rewards.end()) *slot = item;
    }

    int take_observer_reward(const Lua& lua)
    {
        if (!observer_reward_replication_fixture || guest_session || !U::IsInGameThreadRaw() ||
            lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer());
        for (auto& entry : observer_rewards)
        {
            auto* item = entry.Get();
            entry = U::FWeakObjectPtr{};
            if (!item || reinterpret_cast<std::uintptr_t>(static_cast<U::AActor*>(item)->GetWorld()) != world) continue;
            lua.set_string(RC::to_utf8_string(item->GetPathName()));
            return 1;
        }
        return 0;
    }

    bool trap_class(U::UObject* kind)
    {
        if (!kind) return false;
        const auto path = kind->GetPathName();
        return (shadow_replication && path == shadow_class) ||
            std::ranges::find(replicated_classes, std::wstring_view{path}) != replicated_classes.end();
    }

    template <typename ResultProperty>
    U::UFunction* stock_getter(U::UClass* type, const U::TCHAR* name, const U::TCHAR* owner_path, std::size_t size)
    {
        auto* method = type->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
        auto* result = method ? U::CastField<ResultProperty>(method->GetReturnProperty()) : nullptr;
        auto* declaring_type = method ? method->GetOuterPrivate() : nullptr;
        if (!declaring_type || declaring_type->GetPathName() != owner_path ||
            !method->HasAnyFunctionFlags(U::FUNC_Native) || method->GetNumParms() != 1 ||
            method->GetParmsSize() != size || !result || result->GetArrayDim() != 1 ||
            result->GetElementSize() != size || result->GetOffset_Internal() != 0) return nullptr;
        return method;
    }

    bool struct_return_type_is(U::UFunction* method, const U::TCHAR* expected)
    {
        auto* result = method ? U::CastField<U::FStructProperty>(method->GetReturnProperty()) : nullptr;
        auto* type = result ? result->GetStruct().Get() : nullptr;
        return type && type->GetPathName() == expected;
    }

    using ComponentLocation = std::array<double, 3>;
    struct ElectrodeSample
    {
        U::FWeakObjectPtr type;
        U::FBoolProperty* triggered{};
        U::FObjectProperty* sparks{};
        U::FObjectProperty* loop{};
        U::FObjectProperty* sphere{};
        U::UFunction* sparks_owner{};
        U::UFunction* loop_owner{};
        U::UFunction* is_active{};
        U::UFunction* location{};
    };
    thread_local ElectrodeSample electrode_sample;

    void bind_electrode_sample(U::AActor* actor)
    {
        auto* type = actor->GetClassPrivate();
        if (electrode_sample.type.Get() == type) return;
        electrode_sample = {};
        auto* triggered = property<U::FBoolProperty>(actor, STR("Triggered"));
        auto* sparks = property<U::FObjectProperty>(actor, STR("NI_Sparks"));
        auto* loop = property<U::FObjectProperty>(actor, STR("SparkLoop_Cue"));
        auto* sphere = property<U::FObjectProperty>(actor, STR("Sphere"));
        if (!triggered || triggered->GetArrayDim() != 1 || !sparks || sparks->GetArrayDim() != 1 ||
            !loop || loop->GetArrayDim() != 1 || !sphere || sphere->GetArrayDim() != 1) return;
        auto* sparks_type = sparks->GetPropertyClass().Get();
        auto* loop_type = loop->GetPropertyClass().Get();
        auto* sphere_type = sphere->GetPropertyClass().Get();
        if (!sparks_type || !loop_type || !sphere_type) return;
        auto* sparks_owner = stock_getter<U::FObjectProperty>(sparks_type, STR("GetOwner"),
            STR("/Script/Engine.ActorComponent"), sizeof(U::UObject*));
        auto* loop_owner = stock_getter<U::FObjectProperty>(loop_type, STR("GetOwner"),
            STR("/Script/Engine.ActorComponent"), sizeof(U::UObject*));
        auto* is_active = stock_getter<U::FBoolProperty>(sparks_type, STR("IsActive"),
            STR("/Script/Engine.ActorComponent"), sizeof(bool));
        auto* active_result = is_active ? U::CastField<U::FBoolProperty>(is_active->GetReturnProperty()) : nullptr;
        auto* location = stock_getter<U::FStructProperty>(sphere_type, STR("K2_GetComponentLocation"),
            STR("/Script/Engine.SceneComponent"), sizeof(ComponentLocation));
        if (!sparks_owner || !loop_owner || !active_result || !active_result->IsNativeBool() ||
            !struct_return_type_is(location, STR("/Script/CoreUObject.Vector"))) return;
        electrode_sample = {type, triggered, sparks, loop, sphere, sparks_owner, loop_owner, is_active, location};
    }

    struct AnomalySample
    {
        U::FWeakObjectPtr actor;
        U::FObjectProperty* root;
        U::FBoolProperty* destroying;
        bool electrode;
    };
    thread_local std::unordered_map<std::uintptr_t, AnomalySample> anomaly_samples;

    int remember_anomaly_sample(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_string(1) ||
            !lua.is_integer(2) || !lua.is_integer(3)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer(3));
        const auto address = static_cast<std::uintptr_t>(lua.get_integer(2));
        const auto path = RC::to_generic_string(lua.get_string(1));
        if (!world || !address || path.size() > 512 || !path.starts_with(STR("/"))) return 0;
        auto* actor = U::Cast<U::AActor>(U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr, path.c_str()));
        if (!actor || reinterpret_cast<std::uintptr_t>(actor) != address ||
            reinterpret_cast<std::uintptr_t>(actor->GetWorld()) != world) return 0;
        const auto type = actor->GetClassPrivate()->GetPathName();
        if (type != lingering_class && type != pyrogeist_class && type != angler_class && type != observer_class &&
            type != shadow_class && std::ranges::find(replicated_classes, std::wstring_view{type}) == replicated_classes.end()) return 0;
        auto* root = property<U::FObjectProperty>(actor, STR("RootComponent"));
        auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        if (!root || !destroying) return 0;
        constexpr std::size_t limit = 1024;
        if (anomaly_samples.size() >= limit)
            std::erase_if(anomaly_samples, [](const auto& entry) { return !entry.second.actor.Get(); });
        if (anomaly_samples.size() < limit)
        {
            const bool electrode_actor = type == electrode_class;
            if (electrode_actor) bind_electrode_sample(actor);
            anomaly_samples.insert_or_assign(address, AnomalySample{actor, root, destroying, electrode_actor});
        }
        return 0;
    }

    U::AActor* live_anomaly_sample(const AnomalySample& sample, std::uintptr_t world)
    {
        auto* actor = static_cast<U::AActor*>(sample.actor.Get());
        if (!actor || !world || reinterpret_cast<std::uintptr_t>(actor->GetWorld()) != world) return nullptr;
        auto* root = sample.root->GetObjectPropertyValue(sample.root->ContainerPtrToValuePtr<void>(actor));
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!root || root->HasAnyFlags(destroyed) || sample.destroying->GetPropertyValueInContainer(actor)) return nullptr;
        return actor;
    }

    int read_anomaly_sample(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer(2));
        const auto tracked = anomaly_samples.find(static_cast<std::uintptr_t>(lua.get_integer(1)));
        if (tracked == anomaly_samples.end()) return 0;
        auto* actor = live_anomaly_sample(tracked->second, world);
        if (!actor) return 0;
        const auto location = actor->K2_GetActorLocation();
        lua.set_number(location.X());
        lua.set_number(location.Y());
        lua.set_number(location.Z());
        lua.set_bool(actor->GetActorEnableCollision());
        return 4;
    }

    int read_electrode_sample(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 2 ||
            !lua_isinteger(stack, 1) || !lua_isinteger(stack, 2)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua_tointeger(stack, 2));
        const auto tracked = anomaly_samples.find(static_cast<std::uintptr_t>(lua_tointeger(stack, 1)));
        if (tracked == anomaly_samples.end() || !tracked->second.electrode) return 0;
        auto* actor = live_anomaly_sample(tracked->second, world);
        auto* type = electrode_sample.type.Get();
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!actor || !type || actor->GetClassPrivate() != type || actor->HasAnyFlags(destroyed)) return 0;
        const auto component = [&](U::FObjectProperty* member) -> U::UObject* {
            auto* value = member->GetObjectPropertyValue(member->ContainerPtrToValuePtr<void>(actor));
            return value && !value->IsUnreachable() && !value->HasAnyFlags(destroyed) &&
                value->GetClassPrivate() == member->GetPropertyClass().Get() ? value : nullptr;
        };
        auto* sparks = component(electrode_sample.sparks);
        auto* loop = component(electrode_sample.loop);
        auto* sphere = component(electrode_sample.sphere);
        if (!sparks || !loop || !sphere || sphere->GetOuterPrivate() != actor) return 0;
        U::UObject* sparks_owner{};
        U::UObject* loop_owner{};
        sparks->ProcessEvent(electrode_sample.sparks_owner, &sparks_owner);
        loop->ProcessEvent(electrode_sample.loop_owner, &loop_owner);
        if (sparks_owner != actor || loop_owner != actor) return 0;

        bool active{};
        ComponentLocation center{};
        sparks->ProcessEvent(electrode_sample.is_active, &active);
        sphere->ProcessEvent(electrode_sample.location, center.data());
        lua_pushboolean(stack, electrode_sample.triggered->GetPropertyValueInContainer(actor));
        lua_pushboolean(stack, active);
        for (auto axis : center) lua_pushnumber(stack, axis);
        return 5;
    }

    bool canister_class(U::UObject* type)
    {
        if (!type) return false;
        for (std::size_t index = 0; index < canister_names.size(); ++index)
            if (type->GetFName() == canister_names[index]) return type->GetPathName() == canister_classes[index];
        return false;
    }

    struct CanisterSchema
    {
        U::FWeakObjectPtr type;
        U::FNumericProperty* health{};
        U::FBoolProperty* burning{};
        U::FBoolProperty* destroying{};
        bool floating_health{};
    };

    struct PlacedProp
    {
        U::FWeakObjectPtr actor;
        std::size_t schema{};
    };

    constexpr std::array flame_fields{STR("OnFire"), STR("Fireing"), STR("Burning_0")};
    thread_local std::array<CanisterSchema, flame_fields.size()> canister_schemas;
    thread_local std::unordered_map<std::uintptr_t, PlacedProp> placed_canisters;

    void remember_canister(U::UObject* actor)
    {
        auto* type = actor->GetClassPrivate();
        const auto match = std::ranges::find(canister_names, type->GetFName());
        const auto index = static_cast<std::size_t>(match - canister_names.begin());
        if (index >= canister_schemas.size()) return;
        auto& schema = canister_schemas[index];
        if (schema.type.Get() != type)
        {
            auto* health = property<U::FNumericProperty>(actor, STR("Health"));
            auto* burning = property<U::FBoolProperty>(actor, flame_fields[index]);
            auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
            if (!health || health->GetArrayDim() != 1 || !burning || burning->GetArrayDim() != 1 ||
                !destroying || destroying->GetArrayDim() != 1 || (!health->IsFloatingPoint() && !health->IsInteger())) return;
            schema = {type, health, burning, destroying, health->IsFloatingPoint()};
        }
        constexpr std::size_t max_tracked = 1024;
        if (placed_canisters.size() >= max_tracked)
            std::erase_if(placed_canisters, [](const auto& entry) { return !entry.second.actor.Get(); });
        if (placed_canisters.size() < max_tracked)
            placed_canisters.insert_or_assign(reinterpret_cast<std::uintptr_t>(actor), PlacedProp{actor, index});
    }

    int read_placed_canister(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || lua.get_stack_size() != 5 || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_bool(3) || !lua.is_bool(4) || !lua.is_bool(5)) return 0;
        const bool sample_position = lua.get_bool(5);
        const bool projected_lit = lua.get_bool(4);
        const bool hosting = lua.get_bool(3);
        const auto world = static_cast<std::uintptr_t>(lua.get_integer(2));
        const auto address = static_cast<std::uintptr_t>(lua.get_integer(1));
        if (!world) return 0;
        const auto tracked = placed_canisters.find(address);
        if (tracked == placed_canisters.end()) return 0;
        auto* actor = tracked->second.actor.Get();
        if (!actor)
        {
            placed_canisters.erase(tracked);
            return 0;
        }
        const auto& schema = canister_schemas[tracked->second.schema];
        if (schema.type.Get() != actor->GetClassPrivate() ||
            reinterpret_cast<std::uintptr_t>(static_cast<U::AActor*>(actor)->GetWorld()) != world) return 0;
        if (schema.destroying->GetPropertyValueInContainer(actor))
        {
            lua.set_bool(false);
            return 1;
        }
        const bool burning = hosting ? schema.burning->GetPropertyValueInContainer(actor) : projected_lit;
        auto* stored = schema.health->ContainerPtrToValuePtr<void>(actor);
        const auto health = schema.floating_health ? schema.health->GetFloatingPointPropertyValue(stored)
            : static_cast<double>(schema.health->GetSignedIntPropertyValue(stored));
        lua.set_bool(true);
        lua.set_bool(burning);
        lua.set_number(health);
        if (!burning && !sample_position) return 3;
        const auto location = static_cast<U::AActor*>(actor)->K2_GetActorLocation();
        lua.set_number(location.X());
        lua.set_number(location.Y());
        lua.set_number(location.Z());
        return 6;
    }

    struct DrumFire
    {
        U::FWeakObjectPtr actor, world;
    };
    thread_local std::array<DrumFire, 4> drum_fires;
    thread_local std::array<DrumFire, 4> sampled_drum_fires;

    struct StockExplosion
    {
        std::array<double, 3> point;
        double scale, volume;
        const silverfish::stock_explosion_cue::Media* media{};
        std::optional<silverfish::stock_explosion_cue::GlassShape> glass;
        std::optional<silverfish::stock_explosion_cue::GrenadeMedia> grenade;
    };

    void queue_stock_explosion(U::UWorld* world, const StockExplosion& blast, std::string_view origin = {});

    struct DrumBreak
    {
        const Iteration* call{};
        U::FWeakObjectPtr source, world, child;
        std::optional<StockExplosion> blast;
    };
    thread_local std::array<DrumBreak, 4> drum_breaks;

    void begin_drum_break(Iteration& call, U::UObject* actor, U::UFunction* function)
    {
        if (!function || function->GetFName() != prop_broken || !U::IsInGameThreadRaw() || guest_session ||
            call.OriginalFunctionCallPrevented() || !actor) return;
        auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != fuel_drum || !canister_class(type) || function->GetOuterPrivate() != type ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || actor->IsUnreachable()) return;
        if (std::ranges::any_of(drum_breaks, [actor](const auto& active) { return active.source.Get() == actor; })) return;
        const auto slot = std::ranges::find_if(drum_breaks, [](const auto& active) { return !active.call; });
        if (slot == drum_breaks.end()) return;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        auto* driver = object(world, STR("NetDriver"));
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        if (!world || object(world, STR("PersistentLevel")) != actor->GetOuterPrivate() ||
            !driver || object(driver, STR("World")) != world || !property<U::FObjectProperty>(driver, STR("ServerConnection")) ||
            object(driver, STR("ServerConnection")) || !role || role->GetPropertyValueInContainer(actor) != 3) return;
        *slot = {&call, actor, world, {}};
    }

    void capture_drum_fire(Iteration& call, U::AActor* child)
    {
        if (!child || !U::IsInGameThreadRaw() || guest_session || call.OriginalFunctionCallPrevented() ||
            std::ranges::all_of(drum_breaks, [](const auto& active) { return !active.call; })) return;
        auto* child_type = child->GetClassPrivate();
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!child_type || child_type->GetFName() != drum_fire_name || child_type->GetPathName() != drum_fire_class ||
            child->HasAnyFlags(destroyed) || child->IsUnreachable()) return;
        auto* world = child->GetWorld();
        if (!world) return;
        auto* role = property<U::FByteProperty>(child, STR("Role"));
        auto* size = property<U::FDoubleProperty>(child, STR("Size"));
        auto* burn = property<U::FDoubleProperty>(child, STR("BurnTime"));
        if (!role || role->GetPropertyValueInContainer(child) != 3 || !size ||
            size->GetPropertyValueInContainer(child) != 8 || !burn) return;
        const double seconds = burn->GetPropertyValueInContainer(child);
        if (!(seconds >= 8 && seconds <= 13)) return;

        // FinishSpawning uses the drum's current location and calls BeginPlay synchronously.
        // A second drum may break inside the original explosion, so corroborate the source.
        const auto location = child->K2_GetActorLocation();
        for (auto current = drum_breaks.rbegin(); current != drum_breaks.rend(); ++current)
        {
            auto* source = static_cast<U::AActor*>(current->source.Get());
            if (!source || current->world.Get() != world || source->GetWorld() != world || current->child.Get()) continue;
            const auto origin = source->K2_GetActorLocation();
            const auto x = location.X() - origin.X(), y = location.Y() - origin.Y(), z = location.Z() - origin.Z();
            if (x * x + y * y + z * z <= 25.0 * 25.0)
            {
                current->child = child;
                return;
            }
        }
    }

    void end_drum_break(Iteration& call, U::UFunction* function)
    {
        if (!function || function->GetFName() != prop_broken || !U::IsInGameThreadRaw()) return;
        const auto ended = std::ranges::find_if(drum_breaks, [&call](const auto& active) { return active.call == &call; });
        if (ended == drum_breaks.end()) return;
        auto* child = ended->child.Get();
        auto* world = U::Cast<U::UWorld>(ended->world.Get());
        const auto blast = ended->blast;
        *ended = {};
        if (!world || call.OriginalFunctionCallPrevented()) return;
        if (blast) queue_stock_explosion(world, *blast);
        if (!child ||
            std::ranges::any_of(drum_fires, [child](const auto& slot) { return slot.actor.Get() == child; })) return;
        const auto slot = std::ranges::find_if(drum_fires, [world](const auto& fire) {
            return !fire.actor.Get() || fire.world.Get() != world;
        });
        if (slot == drum_fires.end()) return;
        *slot = {child, world};
    }

    int take_drum_fire(const Lua& lua)
    {
        if (guest_session || !U::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer());
        for (auto& slot : drum_fires)
        {
            auto* actor = slot.actor.Get();
            if (!actor || reinterpret_cast<std::uintptr_t>(slot.world.Get()) != world)
            {
                slot = {};
                continue;
            }
            lua.set_string(RC::to_utf8_string(actor->GetPathName()));
            const auto sample = std::ranges::find_if(sampled_drum_fires, [&](const auto& active) {
                return active.actor.Get() == actor || !active.actor.Get() || active.world.Get() != slot.world.Get();
            });
            if (sample != sampled_drum_fires.end()) *sample = slot;
            slot = {};
            return 1;
        }
        return 0;
    }

    struct DrumParticle
    {
        U::FWeakObjectPtr component;
        std::array<double, 9> transform;
    };

    std::optional<std::vector<DrumParticle>> sample_drum_particles(const DrumFire& fire)
    {
        auto* actor = U::Cast<U::AActor>(fire.actor.Get());
        if (!actor || !fire.world.Get()) return {};
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        auto* actor_type = actor->GetClassPrivate();
        auto* dying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        if (!actor_type || actor_type->GetFName() != drum_fire_name || actor_type->GetPathName() != drum_fire_class ||
            actor->GetWorld() != fire.world.Get() || actor->IsUnreachable() || actor->HasAnyFlags(destroyed) ||
            !dying || dying->GetPropertyValueInContainer(actor) || !role || role->GetPropertyValueInContainer(actor) != 3) return {};
        auto* particles = property<U::FArrayProperty>(actor, STR("Particles"));
        auto* element = particles ? U::CastField<U::FObjectProperty>(particles->GetInner()) : nullptr;
        auto* component_type = element ? element->GetPropertyClass().Get() : nullptr;
        if (!particles || particles->GetArrayDim() != 1 || !component_type ||
            component_type->GetPathName() != STR("/Script/Niagara.NiagaraComponent")) return {};

        U::FScriptArrayHelper components(particles, particles->ContainerPtrToValuePtr<void>(actor));
        constexpr int max_particles = 64;
        if (!components.Num() || components.Num() > max_particles) return std::vector<DrumParticle>{};
        auto* asset_property = property<U::FObjectProperty>(component_type, STR("Asset"));
        auto* asset = U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr,
            STR("/Game/Assets/PFX/NI_FireMolotov.NI_FireMolotov"));
        auto* asset_type = asset_property ? asset_property->GetPropertyClass().Get() : nullptr;
        if (!asset || asset->IsUnreachable() || asset->HasAnyFlags(destroyed) ||
            !asset_type || asset->GetClassPrivate() != asset_type ||
            asset_type->GetPathName() != STR("/Script/Niagara.NiagaraSystem")) return {};
        auto* owner_getter = stock_getter<U::FObjectProperty>(component_type, STR("GetOwner"),
            STR("/Script/Engine.ActorComponent"), sizeof(U::UObject*));
        auto* to_world = stock_getter<U::FStructProperty>(component_type, STR("K2_GetComponentToWorld"),
            STR("/Script/Engine.SceneComponent"), sizeof(U::FTransform_As500Plus));
        auto* get_rotation = stock_getter<U::FStructProperty>(component_type, STR("K2_GetComponentRotation"),
            STR("/Script/Engine.SceneComponent"), sizeof(U::FRotator::As500Plus));
        if (!owner_getter || !struct_return_type_is(to_world, STR("/Script/CoreUObject.Transform")) ||
            !struct_return_type_is(get_rotation, STR("/Script/CoreUObject.Rotator"))) return {};

        std::vector<DrumParticle> result;
        result.reserve(components.Num());
        for (int index = 0; index < components.Num(); ++index)
        {
            auto* component = element->GetObjectPropertyValue(components.GetRawPtr(index));
            if (!component || component->IsUnreachable() || component->HasAnyFlags(destroyed)) continue;
            if (component->GetClassPrivate() != component_type) return {};
            if (asset_property->GetObjectPropertyValue(asset_property->ContainerPtrToValuePtr<void>(component)) != asset)
                continue;
            U::UObject* component_owner = nullptr;
            component->ProcessEvent(owner_getter, &component_owner);
            if (component_owner != actor) continue;
            U::FTransform_As500Plus transform;
            U::FRotator::As500Plus rotation{0, 0, 0};
            component->ProcessEvent(to_world, &transform);
            component->ProcessEvent(get_rotation, &rotation);
            result.push_back({component, {transform.Translation.X, transform.Translation.Y, transform.Translation.Z,
                rotation.Pitch, rotation.Yaw, rotation.Roll, transform.Scale3D.X, transform.Scale3D.Y, transform.Scale3D.Z}});
        }
        return result;
    }

    int read_drum_fire_particles(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (guest_session || !U::IsInGameThreadRaw() || lua_gettop(stack) != 2 ||
            !lua_isinteger(stack, 1) || !lua_isinteger(stack, 2)) return 0;
        const auto actor_address = static_cast<std::uintptr_t>(lua_tointeger(stack, 1));
        const auto world_address = static_cast<std::uintptr_t>(lua_tointeger(stack, 2));
        if (!actor_address || !world_address) return 0;
        const auto slot = std::ranges::find_if(sampled_drum_fires, [&](const auto& current) {
            return reinterpret_cast<std::uintptr_t>(current.actor.Get()) == actor_address &&
                reinterpret_cast<std::uintptr_t>(current.world.Get()) == world_address;
        });
        if (slot == sampled_drum_fires.end()) return 0;
        const auto sampled = sample_drum_particles(*slot);
        if (!sampled) return 0;
        if (sampled->empty())
        {
            lua_pushboolean(stack, false);
            return 1;
        }
        lua_createtable(stack, static_cast<int>(sampled->size()) * 10, 0);
        int output = 0;
        for (const auto& particle : *sampled)
        {
            lua_pushinteger(stack, static_cast<lua_Integer>(reinterpret_cast<std::uintptr_t>(particle.component.Get())));
            lua_rawseti(stack, -2, ++output);
            for (auto number : particle.transform)
            {
                lua_pushnumber(stack, number);
                lua_rawseti(stack, -2, ++output);
            }
        }
        return 1;
    }

    U::UClass* stock_data_only_family(U::UClass* type, U::FName name, std::wstring_view path)
    {
        for (auto* current = type; current; current = current->GetSuperClass())
        {
            if (current->GetFName() == name && current->GetPathName() == path)
                return current;
            const U::TFieldRange<U::UFunction> functions(current, U::EFieldIterationFlags::None);
            if (!current->HasAnyClassFlags(U::CLASS_CompiledFromBlueprint) || begin(functions) != end(functions))
                break;
        }
        return nullptr;
    }

    U::UClass* standing_tank_family(U::UClass* type)
    {
        return stock_data_only_family(type, standing_tank_name, standing_tank_class);
    }

    U::UClass* resident_stock_trap_family(U::UClass* type, U::FName name, const U::TCHAR* path,
        U::FWeakObjectPtr& cached_family)
    {
        if (!type || !type->HasAnyClassFlags(U::CLASS_CompiledFromBlueprint)) return nullptr;
        if (type->GetFName() == name && type->GetPathName() == path) return type;
        auto* family = U::Cast<U::UClass>(cached_family.Get());
        if (!family) cached_family = family =
            U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, path);
        if (!family || !type->IsChildOf(family)) return nullptr;
        // The stock guest suppresses the inherited trigger graph, which is only
        // suitable when every intervening Blueprint adds data without a graph.
        return stock_data_only_family(type, name, path);
    }

    U::UClass* resident_electrode_family(U::UClass* type)
    {
        static thread_local U::FWeakObjectPtr family;
        return resident_stock_trap_family(type, electrode, electrode_class, family);
    }

    U::UClass* resident_starburst_family(U::UClass* type)
    {
        static thread_local U::FWeakObjectPtr family;
        return resident_stock_trap_family(type, starburst_name, starburst_class, family);
    }

    U::UClass* resident_vortex_family(U::UClass* type)
    {
        static thread_local U::FWeakObjectPtr family;
        return resident_stock_trap_family(type, vortex_name, vortex_class, family);
    }

    U::UClass* resident_burner_family(U::UClass* type)
    {
        static thread_local U::FWeakObjectPtr family;
        return resident_stock_trap_family(type, burner_name, burner_class, family);
    }

    U::UClass* resident_wandering_family(U::UClass* type)
    {
        static thread_local U::FWeakObjectPtr family;
        return resident_stock_trap_family(type, roaming_teleport, roaming_teleport_class, family);
    }

    bool inherited_resident_trap_event(U::UObject* actor, U::UClass* type, U::UFunction* function, U::FName name)
    {
        auto* owner = function->GetOuterPrivate();
        if (!owner || owner == type || actor->GetFunctionByNameInChain(name) != function) return false;
        const auto owner_name = owner->GetFName();
        if (owner_name == electrode) return resident_electrode_family(type) == owner;
        if (name != overlap || function->GetNumParms() != 6) return false;
        if (owner_name == vortex_name) return resident_vortex_family(type) == owner;
        if (owner_name == burner_name) return resident_burner_family(type) == owner;
        return owner_name == starburst_name && resident_starburst_family(type) == owner;
    }

    bool fixed_prop_class(U::UObject* type)
    {
        if (standing_tank_family(U::Cast<U::UClass>(type))) return true;
        auto* base = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, fixed_prop);
        return type && base && static_cast<U::UClass*>(type)->IsChildOf(base);
    }

    struct FixedPropSchema
    {
        U::FWeakObjectPtr type;
        U::FNumericProperty* health{};
        U::FBoolProperty* destroyed{};
        U::FBoolProperty* destroying{};
    };

    thread_local std::array<FixedPropSchema, 16> fixed_prop_schemas;
    thread_local std::unordered_map<std::uintptr_t, PlacedProp> placed_fixed_props;

    void remember_fixed_prop(U::UObject* actor)
    {
        auto* type = actor->GetClassPrivate();
        auto schema = std::ranges::find_if(fixed_prop_schemas, [type](const auto& entry) { return entry.type.Get() == type; });
        if (schema == fixed_prop_schemas.end())
        {
            schema = std::ranges::find_if(fixed_prop_schemas, [](const auto& entry) { return !entry.type.Get(); });
            if (schema == fixed_prop_schemas.end()) return;
            auto* health = property<U::FNumericProperty>(actor, STR("Health"));
            auto* destroyed = property<U::FBoolProperty>(actor, STR("Destroyed"));
            auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
            if (!health || health->GetArrayDim() != 1 || (!health->IsFloatingPoint() && !health->IsInteger()) ||
                !destroyed || destroyed->GetArrayDim() != 1 || !destroying || destroying->GetArrayDim() != 1) return;
            *schema = {type, health, destroyed, destroying};
        }
        constexpr std::size_t max_tracked = 1024;
        if (placed_fixed_props.size() >= max_tracked)
            std::erase_if(placed_fixed_props, [](const auto& entry) { return !entry.second.actor.Get(); });
        if (placed_fixed_props.size() < max_tracked)
            placed_fixed_props.insert_or_assign(reinterpret_cast<std::uintptr_t>(actor),
                PlacedProp{actor, static_cast<std::size_t>(schema - fixed_prop_schemas.begin())});
    }

    int read_placed_fixed_prop(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        const auto address = static_cast<std::uintptr_t>(lua.get_integer());
        const auto world = static_cast<std::uintptr_t>(lua.get_integer());
        const auto tracked = placed_fixed_props.find(address);
        if (!world || tracked == placed_fixed_props.end()) return 0;
        auto* actor = tracked->second.actor.Get();
        if (!actor)
        {
            placed_fixed_props.erase(tracked);
            return 0;
        }
        const auto& schema = fixed_prop_schemas[tracked->second.schema];
        if (schema.type.Get() != actor->GetClassPrivate() ||
            reinterpret_cast<std::uintptr_t>(static_cast<U::AActor*>(actor)->GetWorld()) != world) return 0;
        if (schema.destroying->GetPropertyValueInContainer(actor))
        {
            lua.set_bool(false);
            return 1;
        }
        auto* stored = schema.health->ContainerPtrToValuePtr<void>(actor);
        const auto health = schema.health->IsFloatingPoint() ? schema.health->GetFloatingPointPropertyValue(stored)
            : static_cast<double>(schema.health->GetSignedIntPropertyValue(stored));
        lua.set_bool(true);
        lua.set_bool(schema.destroyed->GetPropertyValueInContainer(actor));
        lua.set_number(health);
        return 3;
    }

    bool destructible_class(U::UObject* type)
    {
        auto* base = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, destructible);
        return type && base && static_cast<U::UClass*>(type)->IsChildOf(base);
    }

    bool placed_landmine_class(U::UObject* type)
    {
        return type && type->GetFName() == landmine_name && type->GetPathName() == landmine_class;
    }

    U::UWorld* destructible_world(U::AActor* actor)
    {
        auto* world = actor->GetWorld();
        auto* level = actor->GetLevel();
        auto* owner = U::Cast<U::UWorld>(object(level, STR("OwningWorld")));
        if (owner && owner != world)
            return silverfish::native_zone::visible_actor_level(actor, owner) ? owner : nullptr;
        return silverfish::native_zone::visible_actor_level(actor, world) ? world : nullptr;
    }

    bool replicated_field(U::UObject* field, U::UWorld* world)
    {
        auto* roster = property<U::FArrayProperty>(field, STR("Anomalies"));
        auto* entry = roster ? U::CastField<U::FClassProperty>(roster->GetInner()) : nullptr;
        if (!entry) return false;
        U::FScriptArrayHelper classes(roster, roster->ContainerPtrToValuePtr<void>(field));
        if (classes.Num() == 0) return false;
        // Only suppress a guest's roll if the host publishes every possible result.
        for (int index = 0; index < classes.Num(); ++index)
        {
            auto* type = entry->GetObjectPropertyValue(classes.GetRawPtr(index));
            if (trap_class(type)) continue;
            if (!type || !world || world->GetPathName() != crossroads_world) return false;
            const auto name = type->GetFName();
            if (name == pyrogeist && type->GetPathName() == pyrogeist_class) continue;
            if (angler_replication && name == angler && type->GetPathName() == angler_class) continue;
            if (observer_enabled && name == observer && type->GetPathName() == observer_class) continue;
            return false;
        }
        return true;
    }

    bool passive_directed_jet(U::UObject* actor, U::UObject* type, U::UObject* binding)
    {
        if (type->GetFName() != directed_jet || type->GetPathName() != directed_jet_class ||
            !binding || binding->GetPathName() != fire_class) return false;
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        if (!role || role->GetPropertyValueInContainer(actor) != 1) return false;
        auto* source = object(actor, STR("Instigator"));
        if (source) return silverfish::weather_reflection::exact(source, pyrogeist_class);
        // Preserve early suppression for the stock Crossroads jet before its Instigator resolves.
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        return world && world->GetPathName() == crossroads_world;
    }

    bool server_connection(U::UObject* driver, U::UObject* connection)
    {
        return driver && connection && object(connection, STR("Driver")) == driver;
    }

    bool guest_network_world(U::UWorld* world)
    {
        if (!world) return false;
        auto* driver = object(world, STR("NetDriver"));
        if (object(driver, STR("World")) == world && server_connection(driver, object(driver, STR("ServerConnection"))))
            return true;
        // A guest can enter stock BeginPlay before the new world's driver has been published.
        auto* pending = loading.driver.Get();
        if (!loading.context || (driver && driver != pending) || !server_connection(pending, loading.connection.Get()))
            return false;
        const auto path = world->GetPathName();
        return silverfish::world_path::object(std::wstring_view{path}) && path.substr(0, path.find('.')) == loading.package;
    }

    bool guest_world(U::UWorld* world)
    {
        return guest_session && guest_network_world(world);
    }

    constexpr std::size_t breakable_roster_count = 512;
    constexpr auto breakable_roster_bytes = silverfish::native_anomaly_fields::ordinary_breakable_roster_bytes;

    struct Breakable
    {
        U::FWeakObjectPtr actor, owning_level;
        std::string id, level;
        U::FBoolProperty* destroying{};
        bool present{true};
        bool hidden{}, collision{}, ticking{}, intact_seen{}, retired{};
    };

    struct BreakableView
    {
        U::FWeakObjectPtr world;
        std::vector<U::FWeakObjectPtr> levels;
        std::vector<Breakable> actors;
        std::vector<std::string> intact, retired_streamed;
        std::unordered_set<std::string> destroyed_streamed;
        std::string roster, retired_rows;
        Clock::time_point next_levels{}, next_pulse{};
        bool complete{}, dirty{true}, applied{};
    };

    thread_local BreakableView host_breakables, guest_breakables;
    thread_local U::FWeakObjectPtr ordinary_breakable_guest_world;

    struct BreakableGibSpawn
    {
        const Iteration* call{};
        U::FWeakObjectPtr source, world, gib_type;
    };

    thread_local std::array<BreakableGibSpawn, 4> breakable_gib_spawns;
    thread_local unsigned active_gib_spawns{};

    bool resident_listen_world(U::UWorld* world);

    void begin_breakable_gibs(Iteration& call, U::UObject* source, U::UFunction* function)
    {
        if (!function || !source || !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetFName();
        if (std::ranges::find(destructible_gib_events, name) == destructible_gib_events.end()) return;
        auto* type = source->GetClassPrivate();
        auto* binding = U::Cast<U::UClass>(function->GetOuterPrivate());
        if (!type || !binding || binding->GetFName() != destructible_name || binding->GetPathName() != destructible ||
            !type->IsChildOf(binding) || !source->HasAnyFlags(U::RF_WasLoaded) ||
            !silverfish::native_host_resume::ordinary_active()) return;
        auto* world = destructible_world(static_cast<U::AActor*>(source));
        if (!world || !resident_listen_world(world)) return;
        auto* prop = property<U::FClassProperty>(source, STR("GibClass"));
        auto* gib = prop ? U::Cast<U::UClass>(prop->GetObjectPropertyValue(prop->ContainerPtrToValuePtr<void>(source))) : nullptr;
        if (!gib || std::ranges::any_of(breakable_gib_spawns, [source](const auto& spawn) {
            return spawn.source.Get() == source;
        })) return;
        const auto slot = std::ranges::find_if(breakable_gib_spawns, [](const auto& spawn) { return !spawn.call; });
        if (slot == breakable_gib_spawns.end()) return;
        *slot = {&call, source, world, gib};
        ++active_gib_spawns;
    }

    void end_breakable_gibs(Iteration& call)
    {
        if (!active_gib_spawns) return;
        const auto slot = std::ranges::find(breakable_gib_spawns, &call, &BreakableGibSpawn::call);
        if (slot != breakable_gib_spawns.end())
        {
            *slot = {};
            --active_gib_spawns;
        }
    }

    void publish_breakable_gibs(U::AActor* gib)
    {
        if (!active_gib_spawns || !gib || !U::IsInGameThreadRaw() || gib->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* world = gib->GetWorld();
        if (std::ranges::none_of(breakable_gib_spawns, [&](const auto& spawn) {
            return spawn.call && spawn.world.Get() == world && spawn.gib_type.Get() == gib->GetClassPrivate();
        })) return;

        namespace props = silverfish::native_stock_prop_motion;
        namespace reflected = silverfish::weather_reflection;
        if (props::eligible_loot_body(world, gib)) props::observe_stock_loot_birth(world, gib);
        auto* component_type = reflected::find<U::UClass>(STR("/Script/Engine.ChildActorComponent"));
        if (!component_type) return;
        // The stock gib may hold interactive physics pieces as child actors. Publish those same bodies.
        const auto components = gib->K2_GetComponentsByClass(component_type);
        for (auto* component : components)
        {
            if (!reflected::live(component) || component->GetOuterPrivate() != gib) continue;
            auto* child = object(component, STR("ChildActor"));
            if (props::eligible_loot_body(world, child)) props::observe_stock_loot_birth(world, child);
        }
    }

    bool breakable_object(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(excluded);
    }

    bool breakable_alive(U::UObject* actor, U::FBoolProperty* destroying)
    {
        return breakable_object(actor) && destroying && !destroying->GetPropertyValueInContainer(actor);
    }

    constexpr bool placed_prop_name(std::string_view id)
    {
        return !id.empty() && id != "-" && id.size() <= 96 &&
            std::ranges::all_of(id, silverfish::content_paths::asset_token<char>);
    }

    bool placed_prop_identity(std::string_view id)
    {
        if (placed_prop_name(id)) return true;
        const auto path = silverfish::world_path::level_actor(id);
        return path && placed_prop_name(path->leaf);
    }

    bool breakable_level_id(std::string_view id)
    {
        constexpr std::string_view suffix = ":PersistentLevel";
        const auto dot = id.find('.');
        if (dot == id.npos || !id.ends_with(suffix) || id.size() > 384 || dot + 1 + suffix.size() >= id.size())
            return false;
        return silverfish::world_path::package(id.substr(0, dot)) &&
            std::ranges::all_of(id.substr(dot + 1, id.size() - dot - 1 - suffix.size()),
                silverfish::content_paths::asset_token<char>);
    }

    bool read_breakable_roster(std::string_view raw, std::vector<std::string>& intact)
    {
        if (raw == "-") return true;
        if (raw.empty() || raw.size() > breakable_roster_bytes) return false;
        while (!raw.empty())
        {
            const auto pipe = raw.find('|');
            const auto id = raw.substr(0, pipe);
            const auto dot = id.rfind('.');
            if (id.empty() || id.size() > 384 || intact.size() == breakable_roster_count ||
                (!intact.empty() && intact.back() >= id)) return false;
            if (!breakable_level_id(id) && !placed_prop_name(id) &&
                !(dot != id.npos && placed_prop_name(id.substr(dot + 1)) && breakable_level_id(id.substr(0, dot)) &&
                  std::ranges::binary_search(intact, id.substr(0, dot)))) return false;
            intact.emplace_back(id);
            if (pipe == raw.npos) return true;
            raw.remove_prefix(pipe + 1);
        }
        return false;
    }

    bool breakable_level_visible(U::UObject* level, U::UWorld* world)
    {
        if (!breakable_object(level)) return false;
        if (object(world, STR("PersistentLevel")) == level) return true;
        auto* visible = property<U::FBoolProperty>(level, STR("bIsVisible"));
        return visible && visible->GetPropertyValueInContainer(level) && object(level, STR("OwningWorld")) == world;
    }

    std::optional<std::vector<U::FWeakObjectPtr>> breakable_levels(U::UWorld* world)
    {
        auto* level = object(world, STR("PersistentLevel"));
        if (!breakable_object(level)) return {};
        std::vector<U::FWeakObjectPtr> result{level};
        auto* levels = property<U::FArrayProperty>(world, STR("Levels"));
        auto* entry = levels ? U::CastField<U::FObjectProperty>(levels->GetInner()) : nullptr;
        if (!entry) return result;
        U::FScriptArrayHelper rows(levels, levels->ContainerPtrToValuePtr<void>(world));
        if (rows.Num() > static_cast<int>(breakable_roster_count)) return {};
        for (int index = 0; index < rows.Num(); ++index)
        {
            auto* streamed = entry->GetObjectPropertyValue(rows.GetRawPtr(index));
            if (streamed != level && breakable_level_visible(streamed, world)) result.emplace_back(streamed);
        }
        std::ranges::sort(result.begin() + 1, result.end(), {}, [](const auto& candidate) { return candidate.Get(); });
        return result;
    }

    bool read_streamed_breakable_removals(std::string_view raw, std::vector<std::string>& retired)
    {
        if (raw.empty()) return true;
        if (raw.size() > breakable_roster_bytes) return false;
        while (!raw.empty())
        {
            const auto pipe = raw.find('|');
            const auto id = raw.substr(0, pipe);
            const auto dot = id.rfind('.');
            if (id.size() > 384 || dot == id.npos || !placed_prop_name(id.substr(dot + 1)) ||
                !breakable_level_id(id.substr(0, dot)) || retired.size() == breakable_roster_count ||
                (!retired.empty() && retired.back() >= id)) return false;
            retired.emplace_back(id);
            if (pipe == raw.npos) return true;
            raw.remove_prefix(pipe + 1);
        }
        return false;
    }

    void show_breakable(Breakable& entry, bool show)
    {
        auto* actor = static_cast<U::AActor*>(entry.actor.Get());
        if (!breakable_alive(actor, entry.destroying)) return;
        actor->SetActorHiddenInGame(!show || entry.hidden);
        if (!breakable_alive(entry.actor.Get(), entry.destroying)) return;
        actor->SetActorEnableCollision(show && entry.collision);
        if (!breakable_alive(entry.actor.Get(), entry.destroying)) return;
        actor->SetActorTickEnabled(show && entry.ticking);
        entry.retired = !show;
    }

    void clear_breakables(BreakableView& view)
    {
        auto* world = static_cast<U::UWorld*>(view.world.Get());
        if (breakable_object(world))
            for (auto& entry : view.actors)
                if (auto* actor = static_cast<U::AActor*>(entry.actor.Get()); entry.retired && breakable_alive(actor, entry.destroying) &&
                    breakable_level_visible(actor->GetLevel(), world)) show_breakable(entry, true);
        view = {};
    }

    void remember_streamed_break(BreakableView& view, const std::string& id)
    {
        const auto separator = view.retired_rows.empty() ? 0 : 1;
        if (view.retired_rows.size() + separator + id.size() > breakable_roster_bytes ||
            view.destroyed_streamed.size() == breakable_roster_count || !view.destroyed_streamed.insert(id).second) return;
        if (separator) view.retired_rows.push_back('|');
        view.retired_rows.append(id);
        view.dirty = true;
    }

    void record_destroyed_streamed_breakable(U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || !breakable_object(actor) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !silverfish::native_host_resume::ordinary_active()) return;
        const auto* level = actor->GetLevel();
        if (actor->GetOuterPrivate() != level) return;
        auto* type = actor->GetClassPrivate();
        if (!destructible_class(type) && !placed_landmine_class(type)) return;
        auto* world = destructible_world(actor);
        if (!breakable_object(world) || !resident_listen_world(world) ||
            object(world, STR("PersistentLevel")) == level) return;
        auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        if (!replicates || replicates->GetPropertyValueInContainer(actor) ||
            !role || role->GetPropertyValueInContainer(actor) != 3) return;
        auto scope = RC::to_utf8_string(level->GetPathName());
        const auto name = RC::to_utf8_string(actor->GetName());
        if (!breakable_level_id(scope) || !placed_prop_name(name) || scope.size() + 1 + name.size() > 384) return;

        // EndPlay can run before a streamed level's first complete census.
        auto& view = host_breakables;
        if (view.world.Get() != world)
        {
            view = {};
            view.world = world;
        }
        scope.push_back('.');
        scope.append(name);
        remember_streamed_break(view, scope);
        const auto entry = std::ranges::find(view.actors, scope, &Breakable::id);
        if (entry != view.actors.end() && entry->actor.Get() == actor)
        {
            entry->present = false;
            view.dirty = true;
        }
    }

    void sample_breakable_removals(BreakableView& view, U::UWorld* world)
    {
        for (auto& entry : view.actors)
        {
            if (!entry.present || breakable_alive(entry.actor.Get(), entry.destroying)) continue;
            // Only remember destruction in the same visible level occurrence.
            // Actor removal during stream-out does not count as destruction.
            if (!entry.level.empty() && breakable_level_visible(entry.owning_level.Get(), world))
                remember_streamed_break(view, entry.id);
            entry.present = false;
            view.dirty = true;
        }
    }

    void refresh_breakables(BreakableView& view, U::UWorld* world, bool guest)
    {
        if (view.world.Get() != world)
        {
            clear_breakables(view);
            view.world = world;
        }
        const auto now = Clock::now();
        if (now < view.next_levels) return;
        view.next_levels = now + std::chrono::milliseconds(250);
        auto levels = breakable_levels(world);
        if (!levels)
        {
            view.complete = false;
            return;
        }
        if (view.complete && std::ranges::equal(view.levels, *levels, [](const auto& before, const auto& after) {
            return before.Get() == after.Get();
        })) return;
        if (!guest) sample_breakable_removals(view, world);

        std::vector<Breakable> actors;
        const auto collect = [&](const U::TCHAR* path, bool exact) {
            auto* family = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, path);
            if (!family) return true;
            std::vector<U::AActor*> found;
            U::UGameplayStatics::GetAllActorsOfClass(world, family, found);
            for (auto* actor : found)
            {
                if (!breakable_object(actor) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
                    (exact && actor->GetClassPrivate() != family)) continue;
                auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
                if (!breakable_alive(actor, destroying)) continue;
                auto* level = actor->GetLevel();
                if (actor->GetOuterPrivate() != level || std::ranges::none_of(*levels,
                    [level](const auto& entry) { return entry.Get() == level; })) continue;
                auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
                auto* hidden = property<U::FBoolProperty>(actor, STR("bHidden"));
                auto* role = property<U::FByteProperty>(actor, STR("Role"));
                if (!replicates || replicates->GetPropertyValueInContainer(actor) || !hidden ||
                    (!guest && (!role || role->GetPropertyValueInContainer(actor) != 3))) continue;
                std::string scope;
                if (level != levels->front().Get())
                {
                    scope = RC::to_utf8_string(level->GetPathName());
                    if (!breakable_level_id(scope)) continue;
                }
                auto id = RC::to_utf8_string(actor->GetName());
                if (!placed_prop_name(id)) continue;
                if (!scope.empty()) id = scope + '.' + id;
                if (id.size() > 384 || actors.size() + levels->size() - 1 >= breakable_roster_count) return false;
                const auto old = std::ranges::find_if(view.actors,
                    [&](const auto& candidate) { return candidate.id == id && candidate.actor.Get() == actor; });
                if (old != view.actors.end()) actors.push_back(*old);
                else actors.push_back({actor, level, std::move(id), std::move(scope), destroying, true,
                    hidden->GetPropertyValueInContainer(actor), actor->GetActorEnableCollision(), actor->IsActorTickEnabled()});
            }
            return true;
        };

        if (!collect(destructible, false) || !collect(landmine_class, true))
        {
            view.complete = false;
            view.next_levels = now + std::chrono::seconds(2);
            return;
        }
        if (guest)
            for (auto& entry : view.actors)
                if (auto* actor = static_cast<U::AActor*>(entry.actor.Get()); entry.retired && breakable_alive(actor, entry.destroying) &&
                    breakable_level_visible(actor->GetLevel(), world) && std::ranges::none_of(actors,
                        [&](const auto& current) { return current.actor.Get() == actor; })) show_breakable(entry, true);
        if (!guest && !view.destroyed_streamed.empty())
            for (auto& entry : actors)
                if (entry.present && view.destroyed_streamed.contains(entry.id))
                {
                    show_breakable(entry, false);
                    entry.present = false;
                }

        view.levels = std::move(*levels);
        view.actors = std::move(actors);
        view.complete = true;
        view.dirty = true;
    }

    void play_breakable_sound(U::AActor* actor, U::UWorld* world)
    {
        auto* sound = object(actor, STR("Sound_Break"));
        auto* statics = U::UObjectGlobals::StaticFindObject<U::UObject*>(
            nullptr, nullptr, STR("/Script/Engine.Default__GameplayStatics"));
        auto* play = U::UObjectGlobals::StaticFindObject<U::UFunction*>(
            nullptr, nullptr, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"));
        auto* location = property<U::FStructProperty>(play, STR("Location"));
        auto* context = property<U::FObjectProperty>(play, STR("WorldContextObject"));
        auto* sample = property<U::FObjectProperty>(play, STR("Sound"));
        auto* volume = property<U::FFloatProperty>(play, STR("VolumeMultiplier"));
        auto* pitch = property<U::FFloatProperty>(play, STR("PitchMultiplier"));
        alignas(std::max_align_t) std::array<std::byte, 192> args{};
        if (!breakable_object(sound) || !statics || !play || play->GetOuterPrivate() != statics->GetClassPrivate() ||
            play->HasAnyFunctionFlags(U::FUNC_Net) || !play->HasAnyFunctionFlags(U::FUNC_Native) ||
            play->GetReturnProperty() || play->GetParmsSize() > args.size() || !context || !sample || !volume || !pitch ||
            !location || location->GetSize() != sizeof(double) * 3 || !sample->GetPropertyClass().Get() ||
            !sound->IsA(sample->GetPropertyClass().Get())) return;
        auto position = actor->K2_GetActorLocation();
        const std::array xyz{position.GetX(), position.GetY(), position.GetZ()};
        if (!std::ranges::all_of(xyz, [](double axis) { return std::isfinite(axis); })) return;
        std::memcpy(location->ContainerPtrToValuePtr<void>(args.data()), xyz.data(), sizeof(xyz));
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(args.data()), world);
        sample->SetObjectPropertyValue(sample->ContainerPtrToValuePtr<void>(args.data()), sound);
        volume->SetPropertyValueInContainer(args.data(), 1.0f);
        pitch->SetPropertyValueInContainer(args.data(), 1.0f);
        statics->ProcessEvent(play, args.data());
    }

    void present_breakables(BreakableView& view, U::UWorld* world)
    {
        if (!view.applied || !view.complete || !view.dirty) return;
        view.dirty = false;
        for (auto& entry : view.actors)
        {
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            if (!breakable_alive(actor, entry.destroying) || !breakable_level_visible(actor->GetLevel(), world)) continue;
            const bool covered = entry.level.empty() || std::ranges::binary_search(view.intact, entry.level);
            const bool intact = covered && std::ranges::binary_search(view.intact, entry.id);
            const bool destroyed = std::ranges::binary_search(view.retired_streamed, entry.id);
            const bool show = !destroyed && (!covered || intact);
            if (entry.retired == show)
            {
                show_breakable(entry, show);
                if (!show && entry.intact_seen && breakable_alive(entry.actor.Get(), entry.destroying)) play_breakable_sound(actor, world);
            }
            entry.intact_seen = intact && !destroyed;
        }
    }

    bool placed_day_controller(U::UObject* actor, U::UWorld* world)
    {
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        auto* instance = object(world, STR("OwningGameInstance"));
        return instance && actor && actor->HasAnyFlags(U::RF_WasLoaded) && !actor->HasAnyFlags(destroyed) &&
            !actor->IsUnreachable() && actor->GetOuterPrivate() == object(world, STR("PersistentLevel")) &&
            object(actor, STR("Game Instance")) == instance;
    }

    bool linked_stock_rain(U::UObject* rain, U::UWorld* world)
    {
        auto* replicates = property<U::FBoolProperty>(rain, STR("bReplicates"));
        if (rain->HasAnyFlags(U::RF_WasLoaded) || rain->GetOuterPrivate() != object(world, STR("PersistentLevel")) ||
            !replicates || replicates->GetPropertyValueInContainer(rain) ||
            !U::UnrealInitializer::ShouldUseHashTables()) return false;
        auto* day_type = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, day_cycle_class);
        if (!day_type) return false;
        // UpdateWeather spawns Rain_BP with no Actor Owner and stores it on the placed day controller.
        bool linked = false;
        U::FUObjectHashTables::Get().ForEachObjectOfClass(day_type, [&](U::UObjectBase* candidate) {
            auto* day = static_cast<U::UObject*>(candidate);
            linked = linked || (placed_day_controller(day, world) && object(day, STR("RainController")) == rain);
        });
        return linked;
    }

    void suppress_guest_weather(Iteration& call, U::UObject* actor, U::UFunction* function, const U::FName& name)
    {
        if (!U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented() || function->GetNumParms() ||
            function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        constexpr auto unusable = static_cast<U::EObjectFlags>(
            U::RF_BeginDestroyed | U::RF_FinishDestroyed | U::RF_ClassDefaultObject | U::RF_ArchetypeObject);
        const bool strike = name == rain_lightning_strike;
        auto* type = actor->GetClassPrivate();
        if (!type || function->GetOuterPrivate() != type || actor->IsUnreachable() || actor->HasAnyFlags(unusable) ||
            type->GetPathName() != (strike ? rain_class : day_cycle_class)) return;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        if (!guest_network_world(world) || !(strike ? linked_stock_rain(actor, world) : placed_day_controller(actor, world)))
            return;
        // Native guest joins can run the stock latent weather graph before the first host weather frame.
        call.PreventOriginalFunctionCall();
        if (!strike && call.OriginalFunctionCallPrevented())
        {
            if (storm_world.Get() != world)
            {
                storm_world = world;
                blocked_storm_updates = 0;
            }
            ++blocked_storm_updates;
        }
    }

    bool spinning_radiation(U::UObject* actor, U::UClass* type)
    {
        if (type->GetFName() != radiation_source || type->GetPathName() != radiation_class) return false;
        auto* parent = property<U::FWeakObjectProperty>(actor, STR("ParentComponent"));
        auto* mount = parent ? parent->GetPropertyValueInContainer(actor).Get() : nullptr;
        auto* owner = mount ? mount->GetOuterPrivate() : nullptr;
        return owner && owner->GetClassPrivate() && owner->GetClassPrivate()->GetPathName() == spinning_class &&
            object(owner, STR("RadSource_BP")) == mount;
    }

    U::UWorld* stock_acid_pool(U::UObject* actor)
    {
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        if (!type || type->GetFName() != acid_pool_name || type->GetPathName() != acid_pool_class ||
            actor->IsUnreachable()) return nullptr;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        auto* level = static_cast<U::AActor*>(actor)->GetLevel();
        auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
        auto* dot = object(actor, STR("DotVolume"));
        auto* dot_type = dot ? dot->GetClassPrivate() : nullptr;
        if (!world || !level || actor->GetOuterPrivate() != level ||
            (level != object(world, STR("PersistentLevel")) &&
             (!actor->HasAnyFlags(U::RF_WasLoaded) || !breakable_level_visible(level, world) ||
              !(silverfish::native_host_resume::ordinary_active() || silverfish::native_guest_join::ordinary_active()))) ||
            !replicates || replicates->GetPropertyValueInContainer(actor) || !dot_type ||
            dot_type->GetFName() != acid_dot_name || dot_type->GetPathName() != acid_dot_class ||
            dot->GetOuterPrivate() != actor) return nullptr;
        return world;
    }

    bool acid_guest_world(U::UWorld* world)
    {
        return (guest_session || silverfish::native_guest_join::ordinary_active()) && guest_network_world(world);
    }

    void suppress_acid_pool(Iteration& call, U::UObject* context, U::UFunction* function, const U::FName& name)
    {
        auto* type = context->GetClassPrivate();
        if (!type || function->GetOuterPrivate() != type || function->GetReturnProperty()) return;
        if (type->GetFName() == acid_pool_name &&
            (name == acid_fizzle || name == acid_extinguish || name == acid_actor_damage) &&
            function->GetNumParms() == (name == acid_fizzle ? 0 : 1) &&
            projecting_acid_pool.Get() != context && acid_guest_world(stock_acid_pool(context)))
        {
            call.PreventOriginalFunctionCall();
        }
        else if (type->GetFName() == acid_dot_name && type->GetPathName() == acid_dot_class &&
                 ((name == receive_begin && function->GetNumParms() == 0) ||
                  (name == dot_damage && function->GetNumParms() == 2)))
        {
            auto* owner = context->GetOuterPrivate();
            if (!acid_guest_world(stock_acid_pool(owner)) || object(owner, STR("DotVolume")) != context) return;
            call.PreventOriginalFunctionCall();
            if (name == receive_begin && call.OriginalFunctionCallPrevented())
                if (auto* active = property<U::FBoolProperty>(context, STR("DotActive")))
                    active->SetPropertyValueInContainer(context, false);
        }
    }

    constexpr std::size_t placed_acid_limit = 64;
    constexpr std::size_t dynamic_acid_limit = 128;
    using AcidActors = std::unordered_map<std::uintptr_t, U::FWeakObjectPtr>;

    struct AcidReader
    {
        U::FWeakObjectPtr world, pool_type, component_type, timeline_type;
        U::FBoolProperty* destroying{};
        U::FBoolProperty* fizzled_out{};
        U::FObjectProperty* component{};
        U::FStructProperty* timeline{};
        U::FBoolProperty* playing{};
        U::FDoubleProperty* size{};
        U::FObjectProperty* root{};
        AcidActors placed, dynamic;
    };

    thread_local AcidReader acid_reader;

    void remember_acid_pool(U::UObject* actor, U::UWorld* world)
    {
        auto& reader = acid_reader;
        auto* pool_type = actor->GetClassPrivate();
        if (reader.world.Get() != world || reader.pool_type.Get() != pool_type)
        {
            reader = {};
            auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
            auto* fizzled_out = property<U::FBoolProperty>(actor, STR("FizzledOut"));
            auto* component = property<U::FObjectProperty>(actor, STR("FizzleOut_Mat"));
            auto* component_type = component ? component->GetPropertyClass().Get() : nullptr;
            auto* timeline = property<U::FStructProperty>(component_type, STR("TheTimeline"));
            auto* timeline_type = timeline ? timeline->GetStruct().Get() : nullptr;
            auto* playing = property<U::FBoolProperty>(timeline_type, STR("bPlaying"));
            if (!destroying || destroying->GetArrayDim() != 1 || !fizzled_out || fizzled_out->GetArrayDim() != 1 ||
                !component || component->GetArrayDim() != 1 || !component_type ||
                component_type->GetPathName() != STR("/Script/Engine.TimelineComponent") ||
                !timeline || timeline->GetArrayDim() != 1 || !timeline_type ||
                timeline_type->GetPathName() != STR("/Script/Engine.Timeline") ||
                !playing || playing->GetArrayDim() != 1) return;
            auto* size = property<U::FDoubleProperty>(actor, STR("SizeScaler"));
            auto* root = property<U::FObjectProperty>(actor, STR("RootComponent"));
            reader = {world, pool_type, component_type, timeline_type, destroying, fizzled_out, component, timeline, playing,
                size && size->GetArrayDim() == 1 ? size : nullptr,
                root && root->GetArrayDim() == 1 ? root : nullptr, {}, {}};
        }
        const bool placed = actor->HasAnyFlags(U::RF_WasLoaded);
        if (!placed && (!reader.size || !reader.root)) return;
        auto& actors = placed ? reader.placed : reader.dynamic;
        const auto limit = placed ? placed_acid_limit : dynamic_acid_limit;
        const auto address = reinterpret_cast<std::uintptr_t>(actor);
        if (actors.size() >= limit)
            std::erase_if(actors, [](const auto& entry) { return !entry.second.Get(); });
        if (actors.size() < limit || actors.contains(address))
            actors.insert_or_assign(address, U::FWeakObjectPtr{actor});
    }

    U::UObject* acid_sample_world(std::uintptr_t address)
    {
        auto* world = acid_reader.world.Get();
        if (!world || reinterpret_cast<std::uintptr_t>(world) != address ||
            !acid_reader.pool_type.Get() || !acid_reader.component_type.Get() || !acid_reader.timeline_type.Get()) return nullptr;
        return world;
    }

    U::AActor* acid_sample_actor(const AcidActors& actors, std::uintptr_t address, U::UObject* world)
    {
        const auto entry = actors.find(address);
        auto* actor = entry == actors.end() ? nullptr : static_cast<U::AActor*>(entry->second.Get());
        return actor && actor->GetClassPrivate() == acid_reader.pool_type.Get() && actor->GetWorld() == world ? actor : nullptr;
    }

    char acid_sample_phase(const AcidReader& reader, U::AActor* actor)
    {
        if (!actor) return '?';
        if (reader.destroying->GetPropertyValueInContainer(actor)) return '-';
        if (reader.fizzled_out->GetPropertyValueInContainer(actor)) return 'e';
        auto* component = reader.component->GetObjectPropertyValue(reader.component->ContainerPtrToValuePtr<void>(actor));
        if (!component) return 'a';
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (component->GetClassPrivate() != reader.component_type.Get() || component->GetOuterPrivate() != actor ||
            component->IsUnreachable() || component->HasAnyFlags(destroyed)) return '?';
        const auto* timeline = reader.timeline->ContainerPtrToValuePtr<void>(component);
        return reader.playing->GetPropertyValueInContainer(timeline) ? 'f' : 'a';
    }

    int read_placed_acid_phases(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || guest_session || lua_gettop(stack) != 2 || !lua_isinteger(stack, 1) ||
            lua_type(stack, 2) != LUA_TTABLE) return 0;
        auto* world = acid_sample_world(static_cast<std::uintptr_t>(lua_tointeger(stack, 1)));
        if (!world) return 0;

        const auto count = lua_rawlen(stack, 2);
        if (!count || count > placed_acid_limit) return 0;
        std::array<char, placed_acid_limit> phases{};
        for (std::size_t index = 0; index < count; ++index)
        {
            lua_rawgeti(stack, 2, static_cast<lua_Integer>(index + 1));
            const auto address = lua_isinteger(stack, -1) ? static_cast<std::uintptr_t>(lua_tointeger(stack, -1)) : 0;
            lua_pop(stack, 1);
            phases[index] = acid_sample_phase(acid_reader, acid_sample_actor(acid_reader.placed, address, world));
        }
        lua_pushlstring(stack, phases.data(), count);
        return 1;
    }

    int read_dynamic_acid_sample(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || guest_session || lua.get_stack_size() != 2 ||
            !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        auto* world = acid_sample_world(static_cast<std::uintptr_t>(lua.get_integer(2)));
        if (!world) return 0;
        const auto& reader = acid_reader;
        auto* actor = acid_sample_actor(reader.dynamic, static_cast<std::uintptr_t>(lua.get_integer(1)), world);
        if (!actor || !reader.size || !reader.root) return 0;

        const auto size = reader.size->GetPropertyValueInContainer(actor);
        const auto phase = acid_sample_phase(reader, actor);
        // Match the Lua SizeScaler gate before reading the pose.
        if (!(size >= .001 && size <= 4) || phase == '-')
        {
            lua.set_bool(false);
            return 1;
        }
        if (phase == '?') return 0;
        auto* root = reader.root->GetObjectPropertyValue(reader.root->ContainerPtrToValuePtr<void>(actor));
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!root || root->IsUnreachable() || root->HasAnyFlags(destroyed)) return 0;

        const auto position = actor->K2_GetActorLocation();
        const auto angles = actor->K2_GetActorRotation();
        const auto scale = actor->GetActorScale3D();
        std::array<char, 256> pose{};
        const auto length = std::snprintf(pose.data(), pose.size(),
            "%.3f,%.3f,%.3f:%.3f,%.3f,%.3f:%.3f,%.3f,%.3f:%.3f",
            position.X(), position.Y(), position.Z(), angles.GetPitch(), angles.GetYaw(), angles.GetRoll(),
            scale.X(), scale.Y(), scale.Z(), size);
        if (length < 0 || static_cast<std::size_t>(length) >= pose.size()) return 0;
        auto* stack = lua.get_lua_state();
        lua_pushlstring(stack, &phase, 1);
        lua_pushlstring(stack, pose.data(), static_cast<std::size_t>(length));
        return 2;
    }

    bool apply_acid_phase(U::UObject* actor, char phase)
    {
        auto* type = actor->GetClassPrivate();
        auto* function = type->GetFunctionByNameInChain(phase == 'f' ? acid_fizzle : acid_extinguish);
        auto* chance = phase == 'e' ? property<U::FDoubleProperty>(function, STR("ExtinguishChance")) : nullptr;
        if (!function || function->GetOuterPrivate() != type || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            (phase == 'f' ? function->GetNumParms() != 0 || function->GetParmsSize() != 0 :
             !chance || function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(double) ||
             chance->GetOffset_Internal() != 0 || !chance->HasAnyPropertyFlags(U::CPF_Parm) ||
             chance->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm))) return false;
        double parameters = 1.0;
        struct Projection
        {
            U::FWeakObjectPtr prior;
            ~Projection() { projecting_acid_pool = prior; }
        } active{projecting_acid_pool};
        projecting_acid_pool = actor;
        actor->ProcessEvent(function, phase == 'f' ? nullptr : &parameters);
        return true;
    }

    int acid_pool_view(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        if (!U::IsInGameThreadRaw() || (count != 2 && count != 3) ||
            !lua.is_string(1) || !lua.is_integer(2) || (count == 3 && !lua.is_string(3))) return 0;
        // LuaMadeSimple removes each value as it is read.
        const auto path = RC::to_generic_string(lua.get_string());
        const auto address = static_cast<std::uintptr_t>(lua.get_integer());
        auto* actor = path.size() <= 512 && path.starts_with(STR("/Game/Classes/Maps/")) ?
            U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr, path.c_str()) : nullptr;
        auto* world = stock_acid_pool(actor);
        const bool accepted = world && reinterpret_cast<std::uintptr_t>(world) == address;
        const bool guest = accepted && guest_world(world);
        if (count == 2)
        {
            if (accepted && !guest) remember_acid_pool(actor, world);
            lua.set_bool(accepted);
            lua.set_bool(guest);
            return 2;
        }
        const auto phase = lua.get_string();
        if (!guest || (phase != "f" && phase != "e"))
        {
            lua.set_bool(false);
            return 1;
        }
        lua.set_bool(apply_acid_phase(actor, phase.front()));
        return 1;
    }

#include "anomaly_acid.inc"

    bool live_resident_anomaly(U::AActor* actor, U::UWorld* world)
    {
        return silverfish::native_zone::loaded_actor_level(actor, world) &&
            silverfish::weather_reflection::flag(actor, STR("bActorIsBeingDestroyed")) == false;
    }

    U::UWorld* resident_anomaly_world(U::AActor* actor)
    {
        if (!silverfish::weather_reflection::live(actor)) return nullptr;
        auto* reported = actor->GetWorld();
        auto* owner = U::Cast<U::UWorld>(object(actor->GetLevel(), STR("OwningWorld")));
        if (owner && owner != reported)
            return silverfish::native_zone::loaded_actor_level(actor, owner) ? owner : nullptr;
        if ((resident_listen_world(reported) || guest_network_world(reported)) &&
            silverfish::native_zone::loaded_actor_level(actor, reported)) return reported;
        return silverfish::native_zone::gameplay_world_for_actor(actor);
    }

#include "anomaly_fixed_props.inc"
#include "anomaly_mobile_props.inc"
#include "anomaly_drum_fire.inc"
#include "anomaly_stock_explosion.inc"
#include "anomaly_throwable_projection.inc"
#include "anomaly_short_bolt.inc"
#include "anomaly_resident_trap_view.inc"
#include "anomaly_resident_fields.inc"
#include "anomaly_observer_view.inc"
#include "anomaly_resident_glass.inc"
#include "anomaly_resident_trap_contact.inc"
#include "anomaly_resident_pyrogeist.inc"
#include "anomaly_resident_angler.inc"
#include "anomaly_resident_shadow.inc"

    struct TravelSpawn
    {
        const Iteration* call{};
        U::FWeakObjectPtr source, child, world;
        bool resident{}, published{};
    };

    thread_local TravelSpawn travel_spawn;
    thread_local std::array<TravelSpawn, 64> lingering_spawns;
    thread_local U::FWeakObjectPtr resident_lingering_guest_world;
    std::atomic<bool> legacy_lingering_enabled{};

    std::optional<bool> lingering_travel_row(U::UObject* actor)
    {
        constexpr auto handle_type = STR("/Script/Engine.DataTableRowHandle");
        constexpr auto row_type = STR("/Game/Classes/Libraries/Structs/Artifact_SpawnData_Struct.Artifact_SpawnData_Struct");
        constexpr auto stock_table = STR("/Game/Classes/Libraries/DataTables/Artifact_SpawnPools_DT.Artifact_SpawnPools_DT");
        auto* pool = property<U::FStructProperty>(actor, STR("Pool"));
        auto* handle = pool ? pool->GetStruct().Get() : nullptr;
        if (!handle || handle->GetPathName() != handle_type) return {};
        auto* row = property<U::FNameProperty>(handle, STR("RowName"));
        auto* enabled = property<U::FBoolProperty>(actor, STR("Center_Amomally"));
        if (!row || !enabled || !enabled->GetPropertyValueInContainer(actor)) return {};
        const auto* entry = pool->ContainerPtrToValuePtr<void>(actor);
        // Inherited SpawnAnomalies reads its compiled table and takes only the row name from Pool.
        auto* source = reflected::find<U::UDataTable>(stock_table);
        auto* schema = reflected::live(source) ? source->GetRowStruct().Get() : nullptr;
        if (!schema || schema->GetPathName() != row_type) return {};
        auto* center = property<U::FClassProperty>(schema, STR("Center_Anomaly_8_EC11BEFA4DA529E1D3C530B05E1E5034"));
        auto* field = property<U::FClassProperty>(schema, STR("Anomally_Feild_10_05ACE1324650AE36C38ED482E464B6AB"));
        auto* physics = property<U::FBoolProperty>(schema, STR("Physics_19_29CCB91A4D3754C5B94C4C9BC97DE14B"));
        auto* type = reflected::find<U::UClass>(lingering_class);
        const auto* data = source->FindRowUnchecked(row->GetPropertyValueInContainer(entry));
        if (!type || !data || !center || !field || !physics ||
            center->GetObjectPropertyValue(center->ContainerPtrToValuePtr<void>(data)) != type ||
            field->GetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(data))) return {};
        return physics->GetPropertyValueInContainer(data);
    }

    void begin_travel_spawn(Iteration& call, U::UObject* actor, U::UFunction* function)
    {
        if (!function || function->GetFName() != spawn_anomalies || !actor || !U::IsInGameThreadRaw() ||
            call.OriginalFunctionCallPrevented()) return;
        const bool resident_host = silverfish::native_host_resume::ordinary_active();
        const bool resident_guest = silverfish::native_guest_join::ordinary_active();
        if (!resident_host && !resident_guest && !guest_session &&
            !legacy_lingering_enabled.load(std::memory_order_relaxed)) return;
        auto* type = U::Cast<U::UClass>(function->GetOuterPrivate());
        if (!type || type->GetFName() != artifact_spawner || type->GetPathName() != artifact_spawner_class ||
            !reflected::live(actor) || !actor->IsA(type) || function->GetNumParms() ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !actor->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* source = static_cast<U::AActor*>(actor);
        auto* world = resident_host || resident_guest ? resident_anomaly_world(source) : source->GetWorld();
        if (!world || !silverfish::native_zone::loaded_actor_level(source, world)) return;
        const auto package = silverfish::session_observation::world_package(world);
        if (package.empty() || package == "/Game/Classes/Maps/MainMenu_P") return;
        const auto physics_setting = lingering_travel_row(actor);
        if (!physics_setting) return;
        if (guest_world(world) || (resident_guest && guest_network_world(world)))
        {
            // Keep the authored physics setting for the separate stock artifact roll.
            auto* physics = property<U::FBoolProperty>(actor, STR("UsePhysics"));
            if (!physics) return;
            call.PreventOriginalFunctionCall();
            if (call.OriginalFunctionCallPrevented()) physics->SetPropertyValueInContainer(actor, *physics_setting);
        }
        else if (!resident_guest && !guest_session && !travel_spawn.call)
            travel_spawn = {&call, actor, {}, world, resident_host};
    }

    void capture_lingering(Iteration& call, U::AActor* child)
    {
        if (!travel_spawn.call || travel_spawn.child.Get() || call.OriginalFunctionCallPrevented() || !child) return;
        auto* type = child->GetClassPrivate();
        if (!type || type->GetFName() != lingering_teleport || type->GetPathName() != lingering_class ||
            child->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* source = static_cast<U::AActor*>(travel_spawn.source.Get());
        auto* world = U::Cast<U::UWorld>(travel_spawn.world.Get());
        if (!source || !world) return;
        if (travel_spawn.resident)
        {
            if (!live_resident_anomaly(source, world) || !live_resident_anomaly(child, world)) return;
        }
        else if (child->GetWorld() != world || source->GetWorld() != world) return;
        const auto first = source->K2_GetActorLocation(), second = child->K2_GetActorLocation();
        const auto x = first.X() - second.X(), y = first.Y() - second.Y(), z = first.Z() - second.Z();
        if (x*x + y*y + z*z <= 4.0) travel_spawn.child = child;
    }

    void end_travel_spawn(Iteration& call)
    {
        if (travel_spawn.call != &call) return;
        auto* child = travel_spawn.child.Get();
        auto* world = travel_spawn.world.Get();
        if (child && world && !call.OriginalFunctionCallPrevented())
        {
            const auto slot = std::ranges::find_if(lingering_spawns, [world](const auto& entry) {
                return !entry.child.Get() || entry.world.Get() != world;
            });
            if (slot != lingering_spawns.end()) *slot = travel_spawn;
        }
        travel_spawn = {};
    }

    int take_lingering_spawn(const Lua& lua)
    {
        if (guest_session || !U::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer());
        for (auto& entry : lingering_spawns)
        {
            auto* child = entry.child.Get();
            auto* source = entry.source.Get();
            if (entry.resident || !child || !source || reinterpret_cast<std::uintptr_t>(entry.world.Get()) != world) continue;
            lua.set_string(RC::to_utf8_string(child->GetPathName()));
            lua.set_string(RC::to_utf8_string(source->GetPathName()));
            entry = {};
            return 2;
        }
        return 0;
    }

    bool resident_lingering_replica(U::UWorld* world, U::AActor* actor)
    {
        return live_resident_anomaly(actor, world) && reflected::exact(actor, lingering_class) &&
            !actor->HasAnyFlags(U::RF_WasLoaded) && resident_trap_replica(actor);
    }

    void prepare_resident_lingering(U::AActor* actor)
    {
        if (!actor || guest_session || !U::IsInGameThreadRaw() ||
            !silverfish::native_guest_join::ordinary_active()) return;
        const auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != lingering_teleport) return;
        auto* world = resident_anomaly_world(actor);
        if (guest_network_world(world) && resident_lingering_replica(world, actor))
        {
            actor->SetActorEnableCollision(false);
            actor->SetActorTickEnabled(false);
        }
    }

    void suppress_resident_lingering(Iteration& call, U::UObject* actor, U::UFunction* function, U::FName name)
    {
        const auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != lingering_teleport ||
            std::ranges::find(roaming_events, name) == roaming_events.end() ||
            call.OriginalFunctionCallPrevented() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            function->GetOuterPrivate() != type || !reflected::exact(actor, lingering_class)) return;
        auto* replica = static_cast<U::AActor*>(actor);
        auto* world = resident_anomaly_world(replica);
        if (guest_network_world(world) && resident_lingering_replica(world, replica))
            call.PreventOriginalFunctionCall();
    }

    void maintain_resident_lingering(U::UWorld* world, bool host)
    {
        if (!U::IsInGameThreadRaw() || !world || guest_session) return;
        if (host)
        {
            if (!resident_listen_world(world)) return;
            for (auto& entry : lingering_spawns)
            {
                if (!entry.resident || entry.published || entry.world.Get() != world) continue;
                auto* actor = U::Cast<U::AActor>(entry.child.Get());
                auto* source = U::Cast<U::AActor>(entry.source.Get());
                if (!live_resident_anomaly(actor, world) || !live_resident_anomaly(source, world))
                {
                    entry = {};
                    continue;
                }
                if (!silverfish::native_zone::visible_actor_level(actor, world)) continue;
                publish_resident_trap(actor, world, lingering_class, false);
                entry.published = reflected::flag(actor, STR("bReplicates")) == true &&
                    reflected::flag(actor, STR("bReplicateMovement")) == true;
            }
            return;
        }
        if (!silverfish::native_guest_join::ordinary_active() || !guest_network_world(world) ||
            resident_lingering_guest_world.Get() == world) return;
        resident_lingering_guest_world = world;
        if (auto* type = reflected::find<U::UClass>(lingering_class))
        {
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            for (auto* actor : actors) prepare_resident_lingering(actor);
        }
    }

    constexpr std::array<std::wstring_view, 3> wood_debris_classes{
        STR("/Game/Assets/StaticMeshes/Destructable/ChairGib_Wood_01_BP.ChairGib_Wood_01_BP_C"),
        STR("/Game/Assets/StaticMeshes/Destructable/CrateGib_Wood_01_BP.CrateGib_Wood_01_BP_C"),
        STR("/Game/Assets/StaticMeshes/Destructable/PalleteGib_Wood_01_BP1.PalleteGib_Wood_01_BP1_C"),
    };

    struct PropBreak
    {
        const Iteration* call{};
        U::FWeakObjectPtr actor, world, acid_instigator;
        std::array<double, 3> point{};
        const blast_media::Media* media{};
    };

    struct SpatialCue
    {
        U::FWeakObjectPtr world;
        std::array<double, 3> point{};
        Clock::time_point expires{};
        std::string_view kind;
    };

    thread_local std::array<PropBreak, 4> prop_breaks;
    thread_local std::array<SpatialCue, 12> spatial_cues;

    enum class PropBreakGraph { unqualified, stock, acid };

    PropBreakGraph prop_break_graph(U::UClass* type, U::UFunction* function)
    {
        auto* binding = U::Cast<U::UClass>(function->GetOuterPrivate());
        if (!type || !binding || !type->IsChildOf(binding) ||
            type->GetFunctionByNameInChain(prop_broken) != function) return PropBreakGraph::unqualified;
        if (binding->GetPathName() == physics_prop) return PropBreakGraph::stock;
        const auto* parent = binding->GetSuperClass();
        if (binding->GetPathName() == acid_bottle && parent && parent->GetPathName() == physics_prop)
            return PropBreakGraph::acid;
        return PropBreakGraph::unqualified;
    }

    void begin_prop_break(Iteration& call, U::UObject* actor, U::UFunction* function, const void* locals)
    {
        if (!function || function->GetFName() != prop_broken || !actor || !locals ||
            !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
        if (actor->IsUnreachable() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            function->GetNumParms() != 2 || function->GetParmsSize() != 32 || function->GetReturnProperty()) return;
        const auto graph = prop_break_graph(actor->GetClassPrivate(), function);
        if (graph == PropBreakGraph::unqualified) return;
        const bool acid_override = graph == PropBreakGraph::acid;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        auto* driver = object(world, STR("NetDriver"));
        if (!world || !driver || object(driver, STR("World")) != world || !property<U::FObjectProperty>(driver, STR("ServerConnection")))
            return;
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        auto* destroys = property<U::FBoolProperty>(actor, STR("DestroyIfBroken"));
        auto* particle = object(actor, STR("Break_PFX"));
        auto* sound = object(actor, STR("Break_SFX"));
        auto* debris = object(actor, STR("Break_IntoActor"));
        if (!role || !destroys || !destroys->GetPropertyValueInContainer(actor) || !sound ||
            object(actor, STR("FireRef"))) return;
        if (debris && std::ranges::find(wood_debris_classes, debris->GetPathName()) == wood_debris_classes.end())
            return;
        const auto particle_path = particle ? particle->GetPathName() : std::wstring{};
        const auto sound_path = sound->GetPathName();
        const auto media = std::ranges::find_if(blast_media::prop_breaks, [&](const blast_media::Media& effect) {
            return effect.spawns_wood_debris == (debris != nullptr) && (effect.particle ? effect.particle : STR("")) == particle_path &&
                   effect.sound == sound_path;
        });
        if (media == blast_media::prop_breaks.end()) return;

        auto* server = object(driver, STR("ServerConnection"));
        const auto local_role = role->GetPropertyValueInContainer(actor);
        const bool resident_guest = server && silverfish::native_guest_join::ordinary_active() && guest_network_world(world);
        if (guest_session || resident_guest)
        {
            // The acid override spawns its own pool after the inherited glass break.
            // Stop the override before either side effect can run on a guest.
            if (server_connection(driver, server) && (local_role == 1 || local_role == 2 || acid_override))
                call.PreventOriginalFunctionCall();
            return;
        }
        auto* broken = property<U::FBoolProperty>(actor, STR("Broken"));
        auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
        if (server || local_role != 3 || !replicates || !replicates->GetPropertyValueInContainer(actor) ||
            !broken || broken->GetPropertyValueInContainer(actor)) return;
        if (std::ranges::any_of(prop_breaks, [actor](const auto& entry) { return entry.actor.Get() == actor; })) return;
        const auto slot = std::ranges::find_if(prop_breaks, [](const auto& entry) { return !entry.call; });
        if (slot == prop_breaks.end()) return;
        auto* hit = property<U::FStructProperty>(function, STR("HitLoc"));
        auto* instigator = property<U::FObjectProperty>(function, STR("Instigator"));
        auto* vector = hit ? hit->GetStruct().Get() : nullptr;
        std::array<double, 3> point{};
        if (!vector || vector->GetPathName() != STR("/Script/CoreUObject.Vector") ||
            hit->GetOffset_Internal() != 0 || hit->GetSize() != sizeof(point) ||
            !instigator || instigator->GetOffset_Internal() != sizeof(point)) return;
        std::memcpy(point.data(), locals, sizeof(point));
        if (!std::ranges::all_of(point, [](double value) { return std::isfinite(value) && std::abs(value) <= 1e7; }))
            return;
        U::UObject* acid_instigator = nullptr;
        if (acid_override)
        {
            auto* source = instigator->GetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(locals));
            if (!source) source = object(actor, STR("Instigator"));
            auto* source_type = source ? source->GetClassPrivate() : nullptr;
            auto* source_role = property<U::FByteProperty>(source, STR("Role"));
            if (source_type && source_type->GetPathName() == player_pawn_class && !source->IsUnreachable() &&
                source_role && source_role->GetPropertyValueInContainer(source) == 3 &&
                static_cast<U::AActor*>(source)->GetWorld() == world)
                acid_instigator = source;
        }
        *slot = {&call, actor, world, acid_instigator, point, &*media};
    }

    void capture_acid_instigator(Iteration& call, U::AActor* pool)
    {
        if (!pool || !U::IsInGameThreadRaw() || guest_session || call.OriginalFunctionCallPrevented() ||
            !pool->GetClassPrivate() || pool->GetClassPrivate()->GetFName() != acid_pool_name) return;
        auto* world = stock_acid_pool(pool);
        auto* role = property<U::FByteProperty>(pool, STR("Role"));
        auto* instigator = property<U::FObjectProperty>(pool, STR("Instigator"));
        if (!world || !role || role->GetPropertyValueInContainer(pool) != 3 || !instigator ||
            object(pool, STR("Instigator"))) return;

        // The stock bottle finishes spawning the pool synchronously at HitLoc.
        // DotVolume reads its owning pool's Instigator when it deals damage.
        const auto location = pool->K2_GetActorLocation();
        auto* source = static_cast<U::UObject*>(nullptr);
        for (const auto& active : prop_breaks)
        {
            auto* candidate = active.acid_instigator.Get();
            if (!active.call || !candidate || active.world.Get() != world) continue;
            const auto x = active.point[0] - location.X(), y = active.point[1] - location.Y(),
                       z = active.point[2] - location.Z();
            if (x * x + y * y + z * z > 4.0) continue;
            if (source && candidate != source) return;
            source = candidate;
        }
        if (source && static_cast<U::AActor*>(source)->GetWorld() == world)
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(pool), source);
    }

    void queue_spatial_cue(U::UObject* world, const std::array<double, 3>& point, std::string_view kind)
    {
        const auto now = Clock::now();
        auto pending = std::ranges::find_if(spatial_cues, [world, now](const auto& cue) {
            return cue.world.Get() != world || cue.expires <= now;
        });
        if (pending == spatial_cues.end()) pending = std::ranges::min_element(spatial_cues, {}, &SpatialCue::expires);
        *pending = {world, point, now + std::chrono::milliseconds(1250), kind};
    }

    void end_prop_break(Iteration& call, U::UFunction* function)
    {
        if (!function || function->GetFName() != prop_broken || !U::IsInGameThreadRaw()) return;
        const auto slot = std::ranges::find_if(prop_breaks, [&call](const auto& entry) { return entry.call == &call; });
        if (slot == prop_breaks.end()) return;
        const auto observed = *slot;
        *slot = {};
        auto* actor = observed.actor.Get(true);
        auto* world = U::Cast<U::UWorld>(observed.world.Get());
        auto* broken = property<U::FBoolProperty>(actor, STR("Broken"));
        if (!world || !broken || !broken->GetPropertyValueInContainer(actor) ||
            call.OriginalFunctionCallPrevented()) return;
        if (silverfish::native_host_resume::ordinary_active())
            queue_stock_explosion(world, {observed.point, 1, 1, observed.media});
        else queue_spatial_cue(world, observed.point, observed.media->kind);
    }

    void observe_teleport_fx(Iteration& call, U::UObject* actor, U::FFrame& frame)
    {
        auto* function = frame.Node();
        if (!function || function->GetFName() != teleport_fx || guest_session || !U::IsInGameThreadRaw() ||
            call.OriginalFunctionCallPrevented() || !actor || frame.Object() != actor || !frame.Locals()) return;
        auto* caller = frame.PreviousFrame();
        auto* type = actor->GetClassPrivate();
        auto* caller_function = caller && caller->Object() == actor ? caller->Node() : nullptr;
        if (!type || !caller_function || caller_function->GetFName() != teleport_actor || function->GetNumParms() != 1 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        const bool resident = silverfish::native_host_resume::ordinary_active();
        const bool lingering = type->GetFName() == lingering_teleport && type->GetPathName() == lingering_class;
        auto* family = resident && !lingering ? resident_wandering_family(type) : type;
        if (!family || (!lingering && (family->GetFName() != roaming_teleport || family->GetPathName() != roaming_teleport_class)) ||
            caller_function->GetOuterPrivate() != family || function->GetOuterPrivate() != family ||
            actor->GetFunctionByNameInChain(teleport_actor) != caller_function ||
            actor->GetFunctionByNameInChain(teleport_fx) != function) return;
        if (actor->IsUnreachable() || actor->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed))) return;
        auto* trap = static_cast<U::AActor*>(actor);
        auto* world = resident ? resident_anomaly_world(trap) : trap->GetWorld();
        auto* driver = object(world, STR("NetDriver"));
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
        if (!world || !driver || object(driver, STR("World")) != world || object(driver, STR("ServerConnection")) ||
            !role || role->GetPropertyValueInContainer(actor) != 3 ||
            !replicates || !replicates->GetPropertyValueInContainer(actor)) return;

        auto* input = property<U::FStructProperty>(function, STR("InputPin"));
        auto* vector = input ? input->GetStruct().Get() : nullptr;
        std::array<double, 3> point{};
        if (!vector || vector->GetPathName() != STR("/Script/CoreUObject.Vector") ||
            input->GetOffset_Internal() != 0 || input->GetSize() != sizeof(point) ||
            function->GetParmsSize() != sizeof(point)) return;
        std::memcpy(point.data(), frame.Locals(), sizeof(point));
        if (!std::ranges::all_of(point, [](double axis) { return std::isfinite(axis) && std::abs(axis) <= 1e7; })) return;
        if (resident)
        {
            if (lingering && std::ranges::none_of(lingering_spawns, [=](const auto& entry) {
                return entry.resident && entry.published && entry.world.Get() == world && entry.child.Get() == actor;
            })) return;
            queue_stock_explosion(world, {point, 1, .6, blast_media::find("wandering")});
        }
        else queue_spatial_cue(world, point, "wandering");
    }

    int take_spatial_cue(const Lua& lua)
    {
        if (guest_session || !U::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto world = static_cast<std::uintptr_t>(lua.get_integer());
        const auto now = Clock::now();
        auto next = spatial_cues.end();
        for (auto it = spatial_cues.begin(); it != spatial_cues.end(); ++it)
        {
            if (reinterpret_cast<std::uintptr_t>(it->world.Get()) != world || it->expires <= now)
                *it = {};
            else if (next == spatial_cues.end() || it->expires < next->expires)
                next = it;
        }
        if (next == spatial_cues.end()) return 0;
        lua.set_string(next->kind);
        for (const auto axis : next->point) lua.set_number(axis);
        *next = {};
        return 4;
    }

    bool stock_patch_event(U::UObject* actor, U::UFunction* function, const U::FName& name)
    {
        if (std::ranges::find(patch_events, name) == patch_events.end()) return false;
        auto* type = actor->GetClassPrivate();
        return type && type->GetFName() == patch_name && type == function->GetOuterPrivate() &&
            type->GetPathName() == mushroom_patch && function->GetNumParms() == 0 &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && actor->HasAnyFlags(U::RF_WasLoaded);
    }

    void intercept(Iteration& call, U::UObject* actor, U::UFunction* function)
    {
        if (!actor || !function) return;
        if (!guest_session)
        {
            if (!U::IsInGameThreadRaw()) return;
            if (!silverfish::native_guest_join::ordinary_active())
            {
                // Late-loaded stock patches enroll on the listen host's Blueprint path.
                if (silverfish::native_host_resume::ordinary_active() && !call.OriginalFunctionCallPrevented() &&
                    stock_patch_event(actor, function, function->GetFName()))
                    silverfish::resident_mushrooms::observe_patch(static_cast<U::AActor*>(actor));
                return;
            }
        }
        const auto name = function->GetFName();
        if (name == receive_tick)
        {
            // The resident standing tank guard also checks the inherited stock tick.
            if (guest_session && !U::IsInGameThreadRaw()) return;
            const auto* owner = function->GetOuterPrivate();
            if (!owner) return;
            const auto owner_name = owner->GetFName();
            if ((owner_name != fuel_drum && owner_name != standing_tank_name &&
                 owner_name != roaming_teleport && owner_name != lingering_teleport) ||
                (actor->GetClassPrivate() != owner && (guest_session ||
                    (owner_name != standing_tank_name && owner_name != roaming_teleport)))) return;
        }
        if (name == update_storm_track || name == rain_lightning_strike)
        {
            suppress_guest_weather(call, actor, function, name);
            return;
        }
        if ((name == acid_fizzle || name == acid_extinguish || name == acid_actor_damage ||
             name == receive_begin || name == dot_damage) && U::IsInGameThreadRaw() &&
            !call.OriginalFunctionCallPrevented() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
        {
            suppress_acid_pool(call, actor, function, name);
            if (call.OriginalFunctionCallPrevented()) return;
        }
        if (!guest_session && suppress_resident_fixed(call, actor, function, name)) return;
        if (!guest_session && suppress_resident_canister(call, actor, function, name)) return;
        if (!guest_session)
        {
            suppress_resident_lingering(call, actor, function, name);
            if (call.OriginalFunctionCallPrevented()) return;
        }
        if (name == user_construction_script)
        {
            auto* type = actor->GetClassPrivate();
            if (type && type == function->GetOuterPrivate() && type->GetFName() == scrap_wood_post_name &&
                type->GetPathName() == scrap_wood_post && !actor->IsUnreachable() &&
                !actor->HasAnyFlags(U::RF_WasLoaded) && U::IsInGameThreadRaw() && !function->GetNumParms() &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) &&
                !call.OriginalFunctionCallPrevented() &&
                guest_world(static_cast<U::AActor*>(actor)->GetWorld()))
            {
                // A host post using the default mesh sends no mesh delta. Preserve that
                // default on a guest instead of rerolling it during construction.
                if (auto* random = property<U::FBoolProperty>(actor, STR("Random")))
                    random->SetPropertyValueInContainer(actor, false);
            }
            return;
        }
        if (name == glass_generate || name == glass_overlap || name == glass_break)
        {
            auto* type = actor->GetClassPrivate();
            if (!U::IsInGameThreadRaw() || !type || type != function->GetOuterPrivate() || actor->IsUnreachable() ||
                function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                call.OriginalFunctionCallPrevented()) return;
            const bool generator = name == glass_generate && type->GetFName() == glass_web &&
                type->GetPathName() == glass_web_class && function->GetNumParms() == 0;
            const bool strand = (name == glass_overlap || name == glass_break) && type->GetFName() == glass_thread &&
                type->GetPathName() == glass_thread_class && function->GetNumParms() == (name == glass_break ? 0 : 6);
            if (generator || strand)
            {
                auto* trap = static_cast<U::AActor*>(actor);
                auto* world = trap->GetWorld();
                if (strand && name == glass_break) observe_resident_glass_break(trap, world);
                const bool resident = silverfish::native_guest_join::ordinary_active() && guest_network_world(world) &&
                    (generator || actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor));
                if (!guest_world(world) && !resident) return;
                call.PreventOriginalFunctionCall();
                if (!call.OriginalFunctionCallPrevented()) return;
                if (observed_world.Get() != world)
                {
                    observed_world = world;
                    skipped = 0;
                    blocked_triggers = 0;
                    blocked_canister_calls = 0;
                    blocked_fixed_prop_calls = 0;
                }
                ++blocked_triggers;
                return;
            }
        }
        if (suppress_resident_burner_damage(call, actor, function)) return;
        const bool field = name == spawn_field;
        const bool trap = name == overlap ||
            std::find(electrode_events.begin(), electrode_events.end(), name) != electrode_events.end();
        const bool roaming_event = std::ranges::find(roaming_events, name) != roaming_events.end();
        const bool gravity_event = name == gravity_graph || name == gravity_add_actors;
        const bool radiation_event = name == radiation_graph || name == radiation_damage;
        const bool pyrogeist_event = name == pyrogeist_graph;
        const bool fire_event = name == fire_graph || name == fire_damage;
        const bool shadow_event = (shadow_replication || !guest_session) && name == shadow_graph;
        const bool angler_event = (angler_replication || !guest_session) && std::ranges::find(angler_events, name) != angler_events.end();
        const bool observer_event = (observer_enabled || !guest_session) &&
            std::ranges::find(observer_events, name) != observer_events.end();
        const bool prop_event = name == receive_tick || std::ranges::find(canister_events, name) != canister_events.end();
        const bool fixed_event = !field && std::find(fixed_prop_events.begin(), fixed_prop_events.end(), name) != fixed_prop_events.end();
        const bool destructible_event = !field && std::ranges::find(destructible_events, name) != destructible_events.end();
        const bool mine_event = name == detonate_mine;
        const bool patch_event = std::ranges::find(patch_events, name) != patch_events.end();
        if ((!field && !trap && !roaming_event && !gravity_event && !pyrogeist_event && !fire_event &&
            !shadow_event && !angler_event && !observer_event && !prop_event && !fixed_event && !destructible_event &&
            !patch_event && !radiation_event && !mine_event) || !U::IsInGameThreadRaw() ||
            call.OriginalFunctionCallPrevented() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        auto* type = actor->GetClassPrivate();
        if (!type) return;
        const auto class_name = type->GetFName();
        if (patch_event && stock_patch_event(actor, function, name))
        {
            auto* patch = static_cast<U::AActor*>(actor);
            auto* world = patch->GetWorld();
            const bool ordinary = silverfish::native_guest_join::ordinary_active();
            if (ordinary && !guest_network_world(world))
                world = silverfish::native_zone::gameplay_world_for_actor(patch);
            const bool resident_guest = ordinary && guest_network_world(world) &&
                silverfish::native_zone::loaded_actor_level(patch, world);
            const bool legacy_guest = guest_world(world) && object(world, STR("PersistentLevel")) == actor->GetOuterPrivate();
            if (!legacy_guest && !resident_guest) return;
            if (patch_world.Get() != world)
            {
                patch_world = world;
                blocked_patches = 0;
            }
            ++blocked_patches;
            call.PreventOriginalFunctionCall();
            return;
        }
        const bool drum = class_name == fuel_drum;
        const bool standing_tank = class_name == standing_tank_name;
        const bool canister = prop_event && (name != receive_tick || drum || standing_tank) &&
            std::ranges::find(canister_names, class_name) != canister_names.end();
        auto* wandering = roaming_event && !guest_session ? resident_wandering_family(type) : nullptr;
        const bool roaming = wandering || (roaming_event &&
            ((guest_session && class_name == roaming_teleport && type->GetPathName() == roaming_teleport_class) ||
             (class_name == lingering_teleport && type->GetPathName() == lingering_class)));
        const bool gravity_well = gravity_event && class_name == gravity && type->GetPathName() == gravity_class;
        auto* binding = function->GetOuterPrivate();
        const bool ball_radiation = radiation_event && binding == type && function->GetNumParms() == 1 &&
            !function->GetReturnProperty() && spinning_radiation(actor, type);
        const bool stock_destructible = destructible_event && binding && binding->GetFName() == destructible_name &&
            binding->GetPathName() == destructible && type->IsChildOf(static_cast<U::UClass*>(binding));
        const bool stock_placed_mine = mine_event && binding == type && placed_landmine_class(type) &&
            function->GetNumParms() == 0 && !function->GetReturnProperty();
        if ((stock_destructible || stock_placed_mine) && actor->HasAnyFlags(U::RF_WasLoaded))
        {
            auto* replicates = property<U::FBoolProperty>(actor, STR("bReplicates"));
            auto* world = destructible_world(static_cast<U::AActor*>(actor));
            const bool resident_guest = ordinary_breakable_guest_world.Get() == world ||
                (stock_placed_mine && silverfish::native_guest_join::ordinary_active());
            if (replicates && !replicates->GetPropertyValueInContainer(actor) &&
                (guest_world(world) || (resident_guest && guest_network_world(world))))
                call.PreventOriginalFunctionCall();
            return;
        }
        const bool pyrogeist_body = pyrogeist_event && class_name == pyrogeist && type->GetPathName() == pyrogeist_class;
        const bool pyrogeist_jet = fire_event && passive_directed_jet(actor, type, binding);
        const bool shadow_sphere = shadow_event && class_name == shadow && type->GetPathName() == shadow_class;
        const bool angler_lamp = angler_event && class_name == angler && type->GetPathName() == angler_class;
        const bool observing = observer_event && class_name == observer && type->GetPathName() == observer_class;
        const bool special = pyrogeist_body || pyrogeist_jet || angler_lamp || observing;
        const bool fixed = fixed_event && binding && binding->GetFName() == fixed_prop_name &&
            binding->GetPathName() == fixed_prop && type->IsChildOf(static_cast<U::UClass*>(binding));
        if (!field && !trap && !roaming && !gravity_well && !pyrogeist_body && !pyrogeist_jet &&
            !shadow_sphere && !angler_lamp && !observing && !canister && !fixed && !ball_radiation) return;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        const bool ordinary_guest = silverfish::native_guest_join::ordinary_active();
        bool resident_guest = ordinary_guest && guest_network_world(world);
        if (!resident_guest && ordinary_guest && !guest_session &&
            (wandering || (trap && !resident_trap_path(type).empty())))
        {
            world = resident_anomaly_world(static_cast<U::AActor*>(actor));
            resident_guest = guest_network_world(world);
        }
        const bool inherited_trap = trap && !guest_session && resident_guest &&
            inherited_resident_trap_event(actor, type, function, name);
        const bool wandering_event = wandering && resident_guest && binding == wandering &&
            actor->GetFunctionByNameInChain(name) == function;
        if (canister)
        {
            if (!canister_class(type) || !binding || (binding != type && binding->GetPathName() != physics_prop)) return;
            if ((drum || standing_tank) && (!actor->HasAnyFlags(U::RF_WasLoaded) || !world ||
                object(world, STR("PersistentLevel")) != actor->GetOuterPrivate() || (name == receive_tick && binding != type))) return;
        }
        else if (!fixed && !pyrogeist_jet && !inherited_trap && !wandering_event && binding != type) return;
        if (field)
        {
            if (type->GetPathName() != field_class || function->GetNumParms() != 0 || !replicated_field(actor, world)) return;
        }
        else if (!canister && !fixed && (class_name == electrode || (inherited_trap && binding->GetFName() == electrode)))
        {
            // Keep arming, blast creation, and queued graph continuations on the host.
            if (!inherited_trap && type->GetPathName() != electrode_class) return;
        }
        else if (!special && !canister && !fixed && !roaming && !gravity_well && !shadow_sphere && !ball_radiation &&
                 (function->GetNumParms() != 6 || (!inherited_trap && !trap_class(type)))) return;
        if (special && !resident_guest && (!world || world->GetPathName() != crossroads_world)) return;
        const auto trap_path = !resident_guest ? std::wstring_view{} : wandering ? roaming_teleport_class : resident_trap_path(type);
        const bool resident_observer = observing && trap_path == observer_class &&
            (actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor));
        const bool resident_trap = (trap_path == electrode_class ||
            (name == overlap && (trap_path == vortex_class || trap_path == starburst_class || trap_path == burner_class)) ||
            (roaming_event && trap_path == roaming_teleport_class)) &&
            (actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor));
        const bool resident_special = resident_guest &&
            (pyrogeist_body || pyrogeist_jet || angler_lamp) &&
            (actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor));
        const bool resident_shadow = shadow_sphere && trap_path == shadow_class &&
            (actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor));
        if (!guest_world(world) && !resident_trap && !resident_observer && !resident_special && !resident_shadow) return;

        if (observed_world.Get() != world)
        {
            observed_world = world;
            skipped = 0;
            blocked_triggers = 0;
            blocked_canister_calls = 0;
            blocked_fixed_prop_calls = 0;
        }
        if (field) ++skipped;
        else if (canister) ++blocked_canister_calls;
        else if (fixed) ++blocked_fixed_prop_calls;
        else ++blocked_triggers;
        call.PreventOriginalFunctionCall();
    }

    int qualify_placed(const Lua& lua, bool (*matches)(U::UObject*), void (*remember)(U::UObject*) = nullptr)
    {
        U::UObject* placed{};
        if (U::IsInGameThreadRaw() && lua.get_stack_size() == 1 && lua.is_string(1))
        {
            const auto path = RC::to_generic_string(lua.get_string());
            if (path.size() <= 512 && path.starts_with(STR("/Game/Classes/Maps/")))
                placed = U::UObjectGlobals::StaticFindObject<U::UObject*>(nullptr, nullptr, path.c_str());
        }
        const bool qualified = placed && placed->HasAnyFlags(U::RF_WasLoaded) && !placed->IsUnreachable() &&
            matches(placed->GetClassPrivate());
        auto* world = qualified ? static_cast<U::AActor*>(placed)->GetWorld() : nullptr;
        if (world && remember) remember(placed);
        lua.set_bool(world != nullptr);
        lua.set_bool(guest_world(world));
        return 2;
    }

    int set_guest(const Lua& lua)
    {
        const bool valid = U::IsInGameThreadRaw() && installed() && lua.get_stack_size() == 1 && lua.is_bool(1);
        if (valid)
        {
            guest_session = lua.get_bool();
            if (!guest_session)
            {
                observed_world = U::FWeakObjectPtr{};
                skipped = 0;
                blocked_triggers = 0;
                blocked_canister_calls = 0;
                blocked_fixed_prop_calls = 0;
                patch_world = U::FWeakObjectPtr{};
                blocked_patches = 0;
                storm_world.Reset();
                blocked_storm_updates = 0;
                loading = {};
                drum_fires = {};
                sampled_drum_fires = {};
                drum_breaks = {};
                prop_breaks = {};
                spatial_cues = {};
            }
        }
        lua.set_bool(valid);
        return 1;
    }

    int count(const Lua& lua)
    {
        const bool current = U::IsInGameThreadRaw() && guest_session && lua.get_stack_size() == 1 && lua.is_integer(1) &&
            reinterpret_cast<std::uintptr_t>(observed_world.Get()) == static_cast<std::uintptr_t>(lua.get_integer());
        lua.set_integer(current ? skipped : 0);
        lua.set_integer(current ? blocked_triggers : 0);
        lua.set_integer(current ? blocked_canister_calls : 0);
        lua.set_integer(current ? blocked_fixed_prop_calls : 0);
        return 4;
    }
}

namespace silverfish::native_anomaly_fields
{
    void maintain_ordinary_traps(U::UWorld* world, bool host)
    {
        maintain_resident_traps(world, host);
        maintain_resident_lingering(world, host);
        if (host)
        {
            maintain_resident_glass(world);
            if (U::IsInGameThreadRaw() && resident_listen_world(world)) maintain_projectile_effects(world, true);
        }
        maintain_resident_pyro_jets(world, host);
    }

    const std::string& ordinary_angler_rows(U::UWorld* world)
    {
        static const std::string empty;
        return U::IsInGameThreadRaw() && resident_listen_world(world) ? sample_angler_colors(world) : empty;
    }

    bool apply_ordinary_angler(U::UWorld* world, std::string_view frame)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() ||
            !guest_network_world(world) || frame.empty() || frame.size() > 4096 || frame.back() == '|') return false;
        std::vector<AnglerColorRow> rows;
        while (!frame.empty())
        {
            auto fields = drum_column(frame, '|');
            if (rows.size() >= 32 || fields.empty() || fields.back() == ',') return false;
            AnglerColorRow row;
            for (auto& axis : row.point)
                if (!parse_drum_number(drum_column(fields, ','), axis) || !(std::abs(axis) <= 1e6)) return false;
            for (auto& channel : row.channels)
                if (!parse_drum_number(drum_column(fields, ','), channel) || !(channel >= 0 && channel <= 1)) return false;
            if (!fields.empty()) return false;
            rows.push_back(row);
        }
        auto& view = angler_scope(world, false);
        view.colors = std::move(rows);
        view.wanted = view.colors;
        project_angler_colors(view);
        return true;
    }

    const std::string& ordinary_electrode_roster(U::UWorld* world)
    {
        static const std::string empty;
        return U::IsInGameThreadRaw() && resident_listen_world(world) &&
            silverfish::native_host_resume::ordinary_active() ? sample_resident_electrodes(world) : empty;
    }

    bool apply_ordinary_electrodes(U::UWorld* world, std::string_view frame)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() ||
            !guest_network_world(world) || frame.empty() || frame.size() > resident_electrode_bytes || frame.back() == '|') return false;
        std::vector<ElectrodePhase> phases;
        while (!frame.empty())
        {
            const auto row = parse_electrode_phase(drum_column(frame, '|'));
            if (!row || phases.size() >= resident_electrode_limit ||
                (!phases.empty() && row->identity <= phases.back().identity)) return false;
            phases.push_back(*row);
        }
        scope_trap_view(resident_guest_traps, world);
        resident_guest_traps.phases = std::move(phases);
        resident_guest_traps.next_sample = {};
        maintain_resident_trap_view(world);
        return true;
    }

    void clear_ordinary_traps()
    {
        if (!U::IsInGameThreadRaw()) return;
        resident_guest_traps = {};
        clear_angler_screen(guest_anglers);
        guest_anglers = {};
        resident_lingering_guest_world.Reset();
        resident_recover_trap = 0;
    }

    std::optional<BreakableRoster> ordinary_breakable_roster(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !breakable_object(world)) return {};
        auto& view = host_breakables;
        refresh_breakables(view, world, false);
        if (!view.complete) return {};
        const auto now = Clock::now();
        if (now >= view.next_pulse)
        {
            view.next_pulse = now + std::chrono::milliseconds(50);
            sample_breakable_removals(view, world);
        }
        if (!view.dirty)
        {
            if (view.roster.empty()) return {};
            return BreakableRoster{view.roster, view.retired_rows};
        }
        view.dirty = false;
        std::vector<std::string_view> ids;
        std::vector<std::string> markers;
        markers.reserve(view.levels.size());
        for (std::size_t index = 1; index < view.levels.size(); ++index)
        {
            auto* level = view.levels[index].Get();
            if (!breakable_level_visible(level, world)) continue;
            auto id = RC::to_utf8_string(level->GetPathName());
            if (breakable_level_id(id)) markers.push_back(std::move(id));
        }
        for (const auto& marker : markers) ids.push_back(marker);
        for (const auto& entry : view.actors)
            if (entry.present && (entry.level.empty() || std::ranges::find(markers, entry.level) != markers.end()))
                ids.push_back(entry.id);
        std::ranges::sort(ids);
        view.roster.clear();
        if (std::ranges::adjacent_find(ids) != ids.end()) return {};
        for (const auto id : ids)
        {
            if (view.roster.size() + id.size() + 1 > breakable_roster_bytes)
            {
                view.roster.clear();
                return {};
            }
            if (!view.roster.empty()) view.roster.push_back('|');
            view.roster.append(id);
        }
        if (view.roster.empty()) view.roster = "-";
        return BreakableRoster{view.roster, view.retired_rows};
    }

    bool apply_ordinary_breakables(U::UWorld* world, std::string_view roster,
        std::string_view overflow, std::string_view retired_streamed)
    {
        if (!U::IsInGameThreadRaw() || !guest_network_world(world)) return false;
        std::vector<std::string> intact;
        if (!read_breakable_roster(roster, intact)) return false;
        if (!overflow.empty())
        {
            std::vector<std::string> rooms;
            if (!read_breakable_roster(overflow, rooms) || rooms.empty() ||
                std::ranges::any_of(rooms, [](const auto& id) { return !id.starts_with('/'); })) return false;
            intact.reserve(intact.size() + rooms.size());
            for (auto& id : rooms) intact.push_back(std::move(id));
            std::ranges::sort(intact);
            if (std::ranges::adjacent_find(intact) != intact.end()) return false;
        }
        std::vector<std::string> retired;
        if (!read_streamed_breakable_removals(retired_streamed, retired) ||
            std::ranges::any_of(retired, [&](const auto& id) { return std::ranges::binary_search(intact, id); })) return false;
        auto& view = guest_breakables;
        refresh_breakables(view, world, true);
        if (!view.complete) return false;
        view.intact = std::move(intact);
        view.retired_streamed = std::move(retired);
        view.applied = view.dirty = true;
        present_breakables(view, world);
        return true;
    }

    void maintain_ordinary_breakables(U::UWorld* world)
    {
        ordinary_breakable_guest_world = world;
        if (!guest_breakables.applied) return;
        refresh_breakables(guest_breakables, world, true);
        present_breakables(guest_breakables, world);
    }

    void clear_ordinary_breakables()
    {
        ordinary_breakable_guest_world.Reset();
        clear_breakables(guest_breakables);
        clear_breakables(host_breakables);
    }

    std::optional<std::string_view> ordinary_acid_roster(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !breakable_object(world) || !resident_listen_world(world)) return {};
        auto& view = resident_host_acid;
        acid_census(view, world, false);
        if (view.overflow) return {};
        const auto now = Clock::now();
        if (now < view.next_sample) return view.roster.empty() ? std::nullopt : std::optional<std::string_view>{view.roster};
        view.next_sample = now + std::chrono::milliseconds(100);

        const auto sample = [world](U::AActor* actor) {
            if (acid_reader.world.Get() != world || !acid_reader.destroying) remember_acid_pool(actor, world);
            return acid_reader.world.Get() == world && acid_reader.destroying ? acid_sample_phase(acid_reader, actor) : '?';
        };
        std::vector<AcidState> states;
        for (const auto* actors : {&view.placed, &view.spawned})
            for (const auto& entry : *actors)
            {
                if (entry.id.starts_with('/')) continue;
                auto* actor = acid_actor(entry.actor, world);
                if (!actor) continue;
                const auto phase = sample(actor);
                if (phase == '-') continue;
                if (phase == '?') return {};
                auto pose = actors == &view.spawned ? read_acid_pose(actor) : std::nullopt;
                if (actors == &view.spawned && !pose) continue;
                if (states.size() == placed_acid_limit) return {};
                states.push_back({entry.id, phase, std::move(pose)});
            }
        for (auto& entry : view.placed)
        {
            if (!entry.id.starts_with('/')) continue;
            if (auto* actor = acid_actor(entry.actor, world))
            {
                const auto phase = sample(actor);
                if (phase != '?') entry.streamed_phase = phase == '-' ? 'r' : phase;
            }
            else if (entry.streamed_phase && breakable_level_visible(entry.level.Get(), world)) entry.streamed_phase = 'r';
            if (entry.streamed_phase && states.size() < placed_acid_limit)
                states.push_back({entry.id, entry.streamed_phase});
        }
        std::ranges::sort(states, {}, &AcidState::id);
        std::string fresh;
        for (const auto& row : states)
        {
            if (!fresh.empty()) fresh.push_back('|');
            fresh.append(row.id).push_back(':');
            fresh.push_back(row.phase);
            if (!row.pose) continue;
            const auto& [position, rotation, scale, size] = *row.pose;
            if (!size) return {};
            std::array<char, 180> fields{};
            const int length = std::snprintf(fields.data(), fields.size(),
                ":%.3f,%.3f,%.3f:%.3f,%.3f,%.3f:%.3f,%.3f,%.3f:%.3f",
                position[0], position[1], position[2], rotation[0], rotation[1], rotation[2],
                scale[0], scale[1], scale[2], *size);
            if (length <= 0 || static_cast<std::size_t>(length) >= fields.size()) return {};
            fresh.append(fields.data(), static_cast<std::size_t>(length));
        }
        if (fresh.empty())
        {
            if (view.roster.empty()) return {};
            fresh = "-";
        }
        view.roster = std::move(fresh);
        return view.roster;
    }

    void maintain_ordinary_acid(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world)) return;
        auto& view = resident_guest_acid;
        acid_census(view, world, true);
        project_streamed_acid(view, world);
    }

    bool apply_ordinary_acid(U::UWorld* world, std::string_view roster)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world))
            return false;
        std::vector<AcidState> states;
        if (!read_acid_roster(roster, states)) return false;
        auto& view = resident_guest_acid;
        acid_census(view, world, true);
        if (view.overflow) return false;
        view.streamed_desired.clear();
        for (const auto& desired : states)
            if (desired.id.starts_with('/')) view.streamed_desired.emplace(desired.id, desired.phase);
        view.next_projection = {};
        project_streamed_acid(view, world);
        for (auto& entry : view.placed)
        {
            if (entry.id.starts_with('/')) continue;
            auto* actor = acid_actor(entry.actor, world);
            if (!actor) continue;
            const auto desired = std::ranges::find(states, entry.id, &AcidState::id);
            if (desired == states.end())
            {
                if (!retire_acid(entry, actor)) return false;
            }
            else
            {
                restore_acid(entry, world);
                if (!advance_acid(actor, world, desired->phase)) return false;
            }
        }
        std::erase_if(view.spawned, [&](const AcidActor& entry) {
            auto* actor = acid_actor(entry.actor, world);
            const auto desired = std::ranges::find(states, entry.id, &AcidState::id);
            if (actor && desired != states.end() && entry.pose->size == desired->pose->size) return false;
            if (actor) actor->K2_DestroyActor();
            return true;
        });
        for (const auto& desired : states)
        {
            if (!desired.pose) continue;
            auto entry = std::ranges::find(view.spawned, desired.id, &AcidActor::id);
            U::AActor* actor{};
            if (entry == view.spawned.end())
            {
                actor = spawn_resident_acid(world, *desired.pose);
                if (!actor) return false;
                entry = view.spawned.emplace(view.spawned.end(), AcidActor{desired.id, actor, desired.pose});
                if (desired.phase == 'e')
                {
                    // Let the stock fizzle finish before showing the expired
                    // pool. Keep it alive across retries so its timeline runs.
                    entry->awaiting_extinguished = true;
                    quiet_acid(actor);
                    if (!acid_actor(entry->actor, world) || !conceal_acid(actor)) return false;
                }
            }
            else
            {
                actor = acid_actor(entry->actor, world);
                if (!actor) return false;
                if (entry->pose != desired.pose)
                {
                    const auto& [position, rotation, scale, size] = *desired.pose;
                    if (!silverfish::native_actor_pose::set_location_rotation(actor, position, rotation)) return false;
                    if (!acid_actor(entry->actor, world)) return false;
                    actor->SetActorScale3D(U::FVector(scale[0], scale[1], scale[2]));
                    entry->pose = desired.pose;
                }
            }
            if (entry->awaiting_extinguished)
            {
                remember_acid_pool(actor, world);
                if (acid_reader.world.Get() != world || !acid_reader.destroying) return false;
                const auto phase = acid_sample_phase(acid_reader, actor);
                if (phase != 'e')
                {
                    if (phase == 'a') (void)apply_acid_phase(actor, 'f');
                    return false;
                }
                actor->SetActorHiddenInGame(false);
                entry->awaiting_extinguished = false;
            }
            if (!advance_acid(actor, world, desired.phase)) return false;
        }
        return true;
    }

    void clear_ordinary_acid()
    {
        if (U::IsInGameThreadRaw()) release_resident_acid();
        resident_host_acid = {};
    }

    const std::string& ordinary_fixed_rows(U::UWorld* world)
    {
        static const std::string empty;
        if (!U::IsInGameThreadRaw() || !breakable_object(world) || !resident_listen_world(world)) return empty;
        auto& view = host_fixed;
        initialize_fixed(view, world, false);
        const auto now = Clock::now();
        if (now < view.next_sample) return view.rows;
        view.next_sample = now + std::chrono::milliseconds(200);
        view.rows.clear();
        const auto count = view.actors.size();
        const auto sample_count = std::min(count, fixed_roster_limit);
        // The bridge can carry one census slice. Leave the rest for the next sample.
        auto index = count > sample_count && view.sample_cursor < count ? view.sample_cursor : 0;
        for (std::size_t offset = 0; offset < sample_count; ++offset)
        {
            const auto& entry = view.actors[index];
            if (++index == count) index = 0;
            auto* actor = entry.actor.Get();
            auto* mesh = entry.mesh.Get();
            if (!qualifying_fixed(actor, world) || !mesh || object(actor, STR("RootComponent")) != mesh) continue;
            auto* current = fixed_mesh(mesh);
            if (!current) continue;
            const bool destroyed = entry.destroyed->GetPropertyValueInContainer(actor);
            const bool damaged = entry.standing ? current->GetPathName() == fixed_wreck : current == entry.wreck.Get();
            auto* stored = entry.health->ContainerPtrToValuePtr<void>(actor);
            const double health = entry.health->IsFloatingPoint() ? entry.health->GetFloatingPointPropertyValue(stored)
                : static_cast<double>(entry.health->GetSignedIntPropertyValue(stored));
            if (!std::isfinite(health)) continue;
            view.rows.append("native-resident-fixed-explosive\t");
            if (!entry.id.starts_with('/')) view.rows.push_back('@');
            view.rows.append(entry.id);
            view.rows.append(destroyed ? "\t1" : "\t0").append(damaged ? "\t1\t" : "\t0\t");
            view.rows.append(RC::to_utf8_string(current->GetPathName())).push_back('\t');
            view.rows.append(std::to_string(health)).push_back('\t');
            view.rows.push_back(!entry.burning ? '-' : !destroyed && entry.burning->GetPropertyValueInContainer(actor) ? '1' : '0');
            view.rows.push_back('\n');
        }
        view.sample_cursor = index;
        return view.rows;
    }

    bool apply_ordinary_fixed(U::UWorld* world, std::string_view roster)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world) ||
            roster.empty() || roster.size() > fixed_roster_bytes) return false;
        std::unordered_map<std::string, FixedState> updates;
        std::string_view previous;
        while (!roster.empty())
        {
            const auto pipe = roster.find('|');
            const auto row = roster.substr(0, pipe);
            if (row.size() <= 4 || updates.size() == fixed_roster_limit) return false;
            const auto colon = row.size() - 4;
            if (row[colon] != ':' || row[colon + 2] != ':' || !placed_prop_identity(row.substr(0, colon))) return false;
            const auto id = row.substr(0, colon);
            const char state = row[colon + 1], fire = row.back();
            if ((state != '0' && state != '1') || (fire != '-' && fire != '0' && fire != '1') ||
                (state == '1' && fire == '1') || (!previous.empty() && previous >= id)) return false;
            updates.emplace(id, FixedState{state == '1', fire});
            previous = id;
            if (pipe == roster.npos) break;
            if (pipe + 1 == roster.size()) return false;
            roster.remove_prefix(pipe + 1);
        }
        auto& view = guest_fixed;
        initialize_fixed(view, world, true);
        view.desired = std::move(updates);
        return refresh_fixed_guest(view, world);
    }

    void maintain_ordinary_fixed(U::UWorld* world)
    {
        auto& view = guest_fixed;
        if (view.world.Get() == world && !view.desired.empty() && Clock::now() >= view.next_sample)
        {
            view.next_sample = Clock::now() + std::chrono::milliseconds(200);
            (void)refresh_fixed_guest(view, world);
        }
    }

    void clear_ordinary_fixed()
    {
        if (!U::IsInGameThreadRaw()) return;
        host_fixed = {};
        guest_fixed = {};
    }

    const std::string& ordinary_mobile_canisters(U::UWorld* world)
    {
        static const std::string empty;
        if (!U::IsInGameThreadRaw() || !breakable_object(world) || !resident_listen_world(world)) return empty;
        return sample_resident_canisters(world);
    }

    bool apply_ordinary_mobile_canisters(U::UWorld* world, std::string_view roster)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world) ||
            roster.empty() || roster.size() > resident_canister_bytes || roster.back() == '|') return false;
        std::vector<std::pair<std::string, char>> desired;
        while (!roster.empty())
        {
            const auto entry = drum_column(roster, '|');
            const auto colon = entry.rfind(':');
            if (colon == entry.npos || colon + 2 != entry.size() ||
                !placed_prop_identity(entry.substr(0, colon)) || desired.size() == resident_canister_limit ||
                entry.back() < '0' || entry.back() > '2' ||
                (!desired.empty() && entry.substr(0, colon) <= desired.back().first)) return false;
            desired.emplace_back(entry.substr(0, colon), entry.back());
        }
        auto& state = guest_canisters;
        initialize_canisters(state, world, true);
        state.desired = std::move(desired);
        state.next_sample = {};
        maintain_guest_canisters(world);
        return true;
    }

    const std::string& ordinary_drum_fire_rows(U::UWorld* world)
    {
        static const std::string empty;
        if (!U::IsInGameThreadRaw() || !breakable_object(world) || !resident_listen_world(world)) return empty;
        return sample_resident_drum_fire(world);
    }

    std::string ordinary_stock_explosion_rows(U::UWorld* world)
    {
        if (U::IsInGameThreadRaw()) retire_finished_flares(world);
        if (!U::IsInGameThreadRaw() || !resident_listen_world(world)) return {};
        std::string rows;
        const auto now = Clock::now();
        for (const auto& cue : stock_explosions)
            if (cue.world.Get() == world && now < cue.expires) rows.append(cue.row);
        return rows;
    }

    std::string_view settle_projectile_detonation(U::UWorld* world, U::UObject* pawn, U::UClass* projectile,
        std::string_view body)
    {
        if (!U::IsInGameThreadRaw() || !resident_listen_world(world) || !reflected::live_actor(pawn, world) ||
            !explosion_authority(pawn, world) || !firearm_projectile_type(projectile))
            return "native_weapon_contact_payload";

        const auto payload = parse_projectile_explosion(body);
        if (!payload) return "native_weapon_contact_payload";
        return apply_projectile_explosion(world, static_cast<U::AActor*>(pawn), *payload);
    }

    std::string sample_projectile_prop(U::UWorld* world, U::AActor* actor)
    {
        return U::IsInGameThreadRaw() && guest_network_world(world) ? read_projectile_prop(world, actor) : std::string{};
    }

    unsigned settle_projectile_prop(U::UWorld* world, U::UObject* pawn, U::UClass* projectile,
        std::string_view scope, std::string_view payload)
    {
        if (!U::IsInGameThreadRaw() || !resident_listen_world(world) || !reflected::live_actor(pawn, world) ||
            !explosion_authority(pawn, world) || !firearm_projectile_type(projectile)) return 0;
        return adopt_projectile_prop(world, static_cast<U::AActor*>(pawn), scope, payload);
    }

    U::UObject* projectile_prop_shooter(U::UWorld* world, U::UObject* source)
    {
        return resolve_projectile_prop_shooter(world, source);
    }

    bool apply_ordinary_stock_explosion(U::UWorld* world, U::UObject* pawn, std::string_view visit, std::string_view frame)
    {
        auto* actor = U::Cast<U::AActor>(pawn);
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() ||
            !guest_network_world(world) || !reflected::live_actor(actor, world) || frame.empty() || frame.back() == '|')
            return false;
        std::uint32_t serial{};
        StockExplosion cue{};
        if (!parse_drum_number(drum_column(frame, '|'), serial) || !serial || serial > drum_revision_limit) return false;
        const auto kind = drum_column(frame, '|');
        cue.media = kind == blast_media::authored_grenade.kind ? &blast_media::authored_grenade : blast_media::find(kind);
        for (auto& axis : cue.point)
            if (!parse_drum_number(drum_column(frame, '|'), axis) || std::abs(axis) > 1e7) return false;
        if (!parse_drum_number(drum_column(frame, '|'), cue.scale) ||
            !parse_drum_number(drum_column(frame, '|'), cue.volume)) return false;
        if (cue.media && cue.media->kind == "glassthread")
        {
            auto& shape = cue.glass.emplace();
            for (auto& angle : shape.rotation)
                if (!parse_drum_number(drum_column(frame, '|'), angle)) return false;
            if (!parse_drum_number(drum_column(frame, '|'), shape.length)) return false;
            for (auto& axis : shape.break_point)
                if (!parse_drum_number(drum_column(frame, '|'), axis)) return false;
        }
        if (cue.media == &blast_media::authored_grenade)
        {
            auto& media = cue.grenade.emplace();
            media.particle = drum_column(frame, '|');
            media.sound = drum_column(frame, '|');
            media.sound_type = drum_column(frame, '|');
            media.falloff = drum_column(frame, '|');
        }
        if (!frame.empty() || !valid_stock_explosion(cue)) return false;
        auto& state = guest_stock_explosion;
        if (state.world.Get() != world || state.pawn.Get() != pawn || state.visit != visit)
            state = {world, pawn, std::string{visit}};
        auto receipt = std::ranges::find(state.played, serial, &StockExplosionReceipt::serial);
        if (receipt != state.played.end() && receipt->complete) return true;
        unsigned effects = receipt != state.played.end() ? receipt->effects : 0;
        bool complete = true;
        const auto origin = actor->K2_GetActorLocation();
        if (std::hypot(cue.point[0] - origin.X(), cue.point[1] - origin.Y(), cue.point[2] - origin.Z()) <= cue.media->range)
        {
            const auto played = cue.grenade ? blast_media::play_grenade(actor, *cue.grenade, cue.point, cue.scale, cue.volume)
                : cue.glass ? blast_media::play_glass(actor, *cue.media, cue.point, *cue.glass)
                : blast_media::play(actor, *cue.media, cue.point, cue.scale, cue.volume, false, effects);
            effects |= played;
            if (!effects || state.world.Get() != world || state.pawn.Get() != pawn || state.visit != visit)
                return false;
            if (cue.media->prop_break)
            {
                using silverfish::native_weapon_cues::Effect;
                const unsigned expected = (cue.media->particle ? Effect::particles : 0u) |
                    (cue.media->sound && cue.volume > 0 ? Effect::audio : 0u);
                complete = (effects & expected) == expected;
            }
            if (cue.media->kind == "vortex") animate_resident_vortex(world, cue.point);
        }
        if (receipt == state.played.end()) receipt = state.played.begin() + state.next++ % state.played.size();
        *receipt = {serial, effects, complete};
        return complete;
    }

    bool apply_ordinary_drum_fire(U::UWorld* world, U::UObject* pawn, std::string_view visit, std::string_view frame)
    {
        if (!U::IsInGameThreadRaw() || !silverfish::native_guest_join::ordinary_active() ||
            !guest_network_world(world) || !reflected::live_actor(pawn, world)) return false;
        std::uint32_t revision{};
        if (!parse_drum_number(drum_column(frame, ':'), revision) || !revision || revision > drum_revision_limit)
            return false;
        auto& state = guest_ground_fire;
        const bool same_visit = state.world.Get() == world && state.pawn.Get() == pawn && state.visit == visit;
        if (same_visit && revision <= state.revision) return true;
        std::vector<DrumParticleView> wanted;
        if (!parse_resident_drum_fire(frame, wanted)) return false;
        if (!same_visit)
        {
            clear_guest_drum_fire();
            state.world = world;
            state.pawn = pawn;
            state.visit = visit;
        }
        state.revision = revision;
        state.wanted = std::move(wanted);
        state.expires = Clock::now() + std::chrono::seconds(18);
        state.next_render = {};
        state.settled = false;
        return true;
    }

    bool begin_ordinary_throw_preview(U::UWorld* world, U::AActor* pawn, U::UClass* projectile,
        U::UObject* model, const BoltVector& origin, const BoltVector& velocity, const BoltVector& rotation, double seconds)
    {
        if (!U::IsInGameThreadRaw() || throw_preview.mesh.Get() || !reflected::live_actor(pawn, world) ||
            !reflected::live(projectile) || !reflected::exact(model, STR("/Script/Engine.StaticMesh")) ||
            !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world) ||
            !valid_bolt_point(origin) || !valid_bolt_point(velocity) || !valid_bolt_point(rotation) ||
            !(seconds > 0 && seconds <= .3)) return false;
        throw_preview = {world, pawn, projectile, {}, {}, origin, velocity, rotation, seconds, Clock::now()};
        if (attach_flight_mesh(throw_preview.mesh, pawn, model, origin, rotation)) return true;
        clear_throw_preview();
        return false;
    }

    bool ordinary_throw_preview_pending()
    {
        return U::IsInGameThreadRaw() && throw_preview.mesh.Get();
    }

    void advance_ordinary_throw_preview(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw()) return;
        auto* mesh = throw_preview.mesh.Get();
        auto* pawn = throw_preview.pawn.Get();
        const double elapsed = std::chrono::duration<double>(Clock::now() - throw_preview.start).count();
        if (!mesh || throw_preview.world.Get() != world || !reflected::live_actor(pawn, world) ||
            elapsed >= throw_preview.seconds || !silverfish::native_guest_join::ordinary_active())
        {
            clear_throw_preview();
            return;
        }
        for (const auto& row : throw_preview.incoming)
        {
            auto* actor = row.Get();
            if (!actor) continue;
            auto* owner = object(actor, STR("Owner"));
            if (owner == pawn || (!owner && object(actor, STR("Instigator")) == pawn))
            {
                clear_throw_preview();
                return;
            }
        }
        auto point = throw_preview.origin;
        for (std::size_t axis = 0; axis < point.size(); ++axis) point[axis] += elapsed * throw_preview.velocity[axis];
        point[2] -= 490. * elapsed * elapsed;
        if (!place_bolt_visual(mesh, point, throw_preview.rotation)) clear_throw_preview();
    }

    bool play_ordinary_short_bolt(U::UWorld* world, U::UObject* pawn, const BoltVector& origin, const BoltVector& impact,
                                  const BoltVector& rotation)
    {
        auto* viewer = U::Cast<U::AActor>(pawn);
        if (!U::IsInGameThreadRaw() || !reflected::live(viewer) || viewer->GetWorld() != world ||
            !silverfish::native_guest_join::ordinary_active() || !guest_network_world(world) ||
            !valid_bolt_point(origin) || !valid_bolt_point(impact) || bolt_distance(origin, impact) > 600. ||
            bolt_distance(bolt_position(viewer), origin) > 5000. ||
            !std::ranges::all_of(rotation, [](double angle) { return std::abs(angle) <= 180.; })) return false;
        if (auto* predicted = throw_preview.projectile_class.Get();
            throw_preview.mesh.Get() && throw_preview.world.Get() == world && throw_preview.pawn.Get() == pawn &&
            predicted && predicted->GetPathName() == thrown_bolt_class && bolt_distance(throw_preview.origin, origin) <= 35.)
            clear_throw_preview();
        const auto now = Clock::now();
        const auto replicated = std::ranges::find_if(bolt_births, [&](const auto& entry) {
                return entry.replica && entry.observed && entry.world.Get() == world &&
                    now - entry.started <= std::chrono::milliseconds{750} &&
                    std::min(bolt_distance(origin, entry.origin), bolt_distance(impact, entry.origin)) <= 35.;
            });
        if (replicated != bolt_births.end())
        {
            *replicated = {};
            return false;
        }
        const auto visual = std::ranges::find_if(bolt_visuals, [](const auto& row) { return !row.component.Get(); });
        if (visual == bolt_visuals.end()) return false;
        *visual = {viewer, {}, world, origin, impact, rotation, now};
        if (attach_bolt_visual(*visual, viewer, origin, rotation)) return true;
        clear_bolt_component(*visual);
        return false;
    }

    U::UObject* ordinary_flare_capsule(U::UWorld* world, U::UObject* actor, bool host)
    {
        if (!U::IsInGameThreadRaw() || !world) return nullptr;
        auto* value = U::Cast<U::AActor>(actor);
        if (!value || value->GetWorld() != world || !stock_throwable_actor(value)) return nullptr;
        return (host ? authoritative_throwable(value) : replicated_guest_throwable(value))
            ? flare_capsule(value) : nullptr;
    }

    std::string maintain_ordinary_mobile_effects(U::UWorld* world, U::UObject* pawn)
    {
        if (!U::IsInGameThreadRaw()) return {};
        maintain_short_bolts(world, pawn);
        maintain_replica_flares(world);
        if (guest_network_world(world)) maintain_projectile_effects(world, false);
        maintain_resident_observer_guest(world);
        maintain_guest_canisters(world);
        maintain_guest_drum_fire(world, pawn);
        blast_media::maintain_charges(world);
        maintain_angler_view(world, pawn);
        maintain_shadow_view(world, pawn);
        const auto& state = guest_ground_fire;
        if (!state.revision) return {};
        return "native-drum-fire-view\t" + state.visit + "\t" + std::to_string(state.revision) + "\t" +
            std::to_string(state.wanted.size()) + "\t" + std::to_string(state.rendered.size()) + "\n";
    }

    void observe_ordinary_observer_host(const session_observation::Snapshot& snapshot)
    {
        auto* world = snapshot.world;
        if (!U::IsInGameThreadRaw() || !snapshot.clients || snapshot.server_connection || snapshot.pawns.empty() ||
            snapshot.pawns.front().guest_slot != 0 || snapshot.pawns.front().controller != snapshot.controller ||
            snapshot.driver != object(world, STR("NetDriver")) || !resident_observer_world(world, true) ||
            stock_script_post == H::ERROR_ID || stock_internal_post == H::ERROR_ID) return;
        qualify_observer_scope(world, true);
        const auto now = Clock::now();
        if (now < resident_observers.sampled) return;
        resident_observers.sampled = now + std::chrono::milliseconds{250};
        auto* local = snapshot.pawns.front().actor;
        for (auto& entry : resident_observers.actors)
        {
            auto* actor = U::Cast<U::AActor>(entry.actor.Get());
            if (!reflected::live_actor(actor, world) || !explosion_authority(actor, world))
            {
                if (entry.marker.Get()) retire_observer(entry);
                continue;
            }
            publish_observer_opacity(entry, actor, world);
            const auto at = actor->K2_GetActorLocation();
            const ObserverPoint point{at.X(), at.Y(), at.Z()};
            auto nearest = observer_gaze(actor, local, world, point, 2001.).value_or(2001.);
            U::AActor* selected{};
            for (const auto& member : std::span{snapshot.pawns}.subspan(1))
                if (member.guest_slot > 0 && qualifies_observer_target(actor, member.actor))
                    if (const auto distance = observer_gaze(actor, member.actor, world, point, nearest))
                    {
                        nearest = *distance;
                        selected = member.actor;
                    }
            auto target = std::ranges::find_if(observer_targets,
                [actor](const auto& known) { return known.actor.Get() == actor; });
            if (target == observer_targets.end() && selected)
                target = std::ranges::find_if(observer_targets,
                    [now](const auto& known) { return !known.actor.Get() || known.expires <= now; });
            if (target != observer_targets.end())
                *target = selected ? ObserverTarget{actor, selected, now + std::chrono::milliseconds{750}} : ObserverTarget{};
        }
    }

    void watch_ordinary_observer_throw(U::UObject* item)
    {
        if (!U::IsInGameThreadRaw()) return;
        watched_observer_throw.emplace(item);
        stock_observer_attempted = false;
    }

    bool take_ordinary_observer_throw()
    {
        if (!U::IsInGameThreadRaw()) return false;
        watched_observer_throw.reset();
        return std::exchange(stock_observer_attempted, false);
    }

    void offer_ordinary_observer(U::UWorld* world, U::UObject* pawn, U::UObject* item, double pitch, double yaw)
    {
        if (!U::IsInGameThreadRaw() || resident_observers.world.Get() != world || !resident_observers.host ||
            !resident_observer_world(world, true) || !std::isfinite(pitch) || !std::isfinite(yaw)) return;
        auto* canonical = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        if (!native_guest_regen::qualifies_detached_guest(pawn, object(pawn, STR("Save")), canonical) ||
            pawn->GetWorld() != world || object(pawn, STR("HeldObject")) == item) return;
        auto* box = native_stock_prop_motion::authored_item_body(world, item, true);
        if (!box && native_stock_prop_motion::registered_stock_drop_body(world, item))
            box = native_stock_prop_motion::carry_item_body(world, item, true);
        if (!box || object(object(pawn, STR("PhysicsHandle")), STR("GrabbedComponent")) == box) return;

        constexpr auto radians = std::numbers::pi / 180.;
        const auto p = pitch * radians, y = yaw * radians;
        const ObserverPoint direction{std::cos(p) * std::cos(y), std::cos(p) * std::sin(y), std::sin(p)};
        offer_to_resident_observer(world, pawn, static_cast<U::AActor*>(item), box, direction);
    }

    bool ordinary_observer_holds_item(U::UWorld* world, U::UObject* box)
    {
        return U::IsInGameThreadRaw() && resident_observers.world.Get() == world && resident_observers.host &&
            resident_observer_world(world, true) && reflected::live(box) &&
            std::ranges::any_of(resident_observers.actors, [world, box](const auto& entry) {
                auto* observer = entry.actor.Get();
                return reflected::live_actor(observer, world) && object(observer, STR("GrabbedComponent")) == box;
            });
    }

    void clear_ordinary_mobile_effects()
    {
        if (U::IsInGameThreadRaw())
        {
            maintain_replica_flares(nullptr);
            maintain_short_bolts(nullptr, nullptr);
            clear_throw_preview();
            bolt_births = {};
            resident_burning_flares = {};
            host_projectile_effects = {};
            guest_projectile_effects = {};
            guest_projectile_effect_world.Reset();
            next_host_projectile_effect = {};
            next_guest_projectile_effect = {};
        }
        if (!U::IsInGameThreadRaw()) return;
        clear_resident_observer_state();
        clear_shadow_view();
        clear_guest_drum_fire();
        clear_resident_canisters();
        clear_resident_stock_explosions();
        blast_media::maintain_charges(nullptr);
        host_ground_fire = {};
        drum_fires = {};
    }

    bool exact_observer_gaze(U::UObject* actor, U::UObject* pawn)
    {
        return observer_enabled && checking_observer.frame && checking_observer.actor.Get() == actor &&
            checking_observer.pawn.Get() == pawn && object(actor, STR("As Player FP")) == pawn;
    }

    void install_hooks()
    {
        if (installed()) return;
        spawn_field = U::FName{STR("SpawnField"), U::FNAME_Add};
        resident_anomaly_tag = U::FName{STR("Anomaly"), U::FNAME_Add};
        for (std::size_t index = 0; index < resident_trap_classes.size(); ++index)
        {
            const auto path = resident_trap_classes[index];
            resident_trap_names[index] = U::FName{path.data() + path.rfind(L'.') + 1, U::FNAME_Add};
        }
        update_storm_track = U::FName{STR("UpdateStormTrack"), U::FNAME_Add};
        rain_lightning_strike = U::FName{STR("Lightning Strike"), U::FNAME_Add};
        glass_web = U::FName{STR("GlassWeb_BP_C"), U::FNAME_Add};
        glass_thread = U::FName{STR("GlassThread_BP_C"), U::FNAME_Add};
        glass_generate = U::FName{STR("GenerateWeb"), U::FNAME_Add};
        glass_overlap = U::FName{STR("BndEvt__GlassThread_BP_StaticMesh_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature"), U::FNAME_Add};
        glass_break = U::FName{STR("Break"), U::FNAME_Add};
        gravity = U::FName{STR("GravityAnomaly_BP_C"), U::FNAME_Add};
        gravity_graph = U::FName{STR("ExecuteUbergraph_GravityAnomaly_BP"), U::FNAME_Add};
        gravity_add_actors = U::FName{STR("AddActors"), U::FNAME_Add};
        pyrogeist = U::FName{STR("Pyrogeist_BP_C"), U::FNAME_Add};
        pyrogeist_graph = U::FName{STR("ExecuteUbergraph_Pyrogeist_BP"), U::FNAME_Add};
        directed_jet = U::FName{STR("Fire_Jet_Directed_BP_C"), U::FNAME_Add};
        fire_graph = U::FName{STR("ExecuteUbergraph_Fire_BP"), U::FNAME_Add};
        fire_damage = U::FName{STR("FireDmg_Actor"), U::FNAME_Add};
        const bool shadow_fixture = opt_in("SILVERFISH_COOP_HEADLESS") && opt_in("SILVERFISH_COOP_SHADOW_SPHERE_FIXTURE");
        shadow_replication = opt_in("SILVERFISH_COOP_NATIVE_ZONE") &&
            (opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE") || shadow_fixture);
        shadow = U::FName{STR("ShadowSphere_BP_C"), U::FNAME_Add};
        shadow_graph = U::FName{STR("ExecuteUbergraph_ShadowSphere_BP"), U::FNAME_Add};
        const bool angler_fixture = opt_in("SILVERFISH_COOP_HEADLESS") && opt_in("SILVERFISH_COOP_ANGLER_LAMP_FIXTURE");
        angler_replication = opt_in("SILVERFISH_COOP_NATIVE_ZONE") &&
            (opt_in("SILVERFISH_COOP_NATIVE_GUEST_SAVE") || angler_fixture);
        angler = U::FName{STR("AnglerLamp_BP_C"), U::FNAME_Add};
        angler_events = {
            U::FName{STR("ExecuteUbergraph_AnglerLamp_BP"), U::FNAME_Add},
            U::FName{STR("Attract_NPCs"), U::FNAME_Add},
            U::FName{STR("AddLook"), U::FNAME_Add},
            U::FName{STR("SubtractLook"), U::FNAME_Add},
        };
        observer_enabled = opt_in("SILVERFISH_COOP_NATIVE_ZONE");
        observer_fixture = observer_enabled && opt_in("SILVERFISH_COOP_HEADLESS") && opt_in("SILVERFISH_COOP_OBSERVER_FIXTURE");
        observer_reward_replication_fixture = observer_fixture && opt_in("SILVERFISH_COOP_OBSERVER_REWARD_REPLICATION_FIXTURE");
        observer = U::FName{STR("Observers_BP_C"), U::FNAME_Add};
        observer_check = U::FName{STR("CheckPlayerLooking"), U::FNAME_Add};
        observer_absorb = U::FName{STR("AbsorbItem"), U::FNAME_Add};
        observer_catch = U::FName{STR("TryCatchItem"), U::FNAME_Add};
        observer_events = {
            U::FName{STR("ExecuteUbergraph_Observers_BP"), U::FNAME_Add},
            observer_catch,
            observer_absorb,
        };
        patch_name = U::FName{STR("MushroomPatch_BP_C"), U::FNAME_Add};
        patch_events = {
            U::FName{STR("ReceiveBeginPlay"), U::FNAME_Add},
            U::FName{STR("GrowMushrooms"), U::FNAME_Add},
            U::FName{STR("LoadMushrooms"), U::FNAME_Add},
        };
        overlap = U::FName{trap_overlap, U::FNAME_Add};
        radiation_source = U::FName{STR("RadSource_BP_C"), U::FNAME_Add};
        radiation_graph = U::FName{STR("ExecuteUbergraph_RadSource_BP"), U::FNAME_Add};
        radiation_damage = U::FName{STR("FireDmg_Actor"), U::FNAME_Add};
        electrode = U::FName{STR("Electrode_BP_C"), U::FNAME_Add};
        starburst_name = U::FName{STR("Starburst_BP_C"), U::FNAME_Add};
        burner_name = U::FName{STR("BurnerTrap_BP_C"), U::FNAME_Add};
        vortex_name = U::FName{STR("VortexTrap_BP_C"), U::FNAME_Add};
        burner_jet_name = U::FName{STR("Fire_Jet_BP_C"), U::FNAME_Add};
        burner_jet_overlap = U::FName{STR(
            "BndEvt__Fire_BP_Capsule_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature"), U::FNAME_Add};
        roaming_teleport = U::FName{STR("Wandering_Teleport_BP_C"), U::FNAME_Add};
        lingering_teleport = U::FName{STR("Lingering_Teleport_BP1_C"), U::FNAME_Add};
        artifact_spawner = U::FName{STR("Artifact_Spawner_BP_C"), U::FNAME_Add};
        spawn_anomalies = U::FName{STR("SpawnAnomalies"), U::FNAME_Add};
        electrode_events = {
            U::FName{STR("BndEvt__Electrode_BP_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature"), U::FNAME_Add},
            U::FName{STR("ReceiveBeginPlay"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Electrode_BP"), U::FNAME_Add},
            U::FName{STR("Burst"), U::FNAME_Add},
            U::FName{STR("EMP"), U::FNAME_Add},
            U::FName{STR("Shock"), U::FNAME_Add},
        };
        roaming_events = {
            U::FName{STR("ReceiveTick"), U::FNAME_Add},
            U::FName{STR("Wander"), U::FNAME_Add},
            U::FName{STR("ForceMove"), U::FNAME_Add},
            U::FName{STR("Authenticate_Target"), U::FNAME_Add},
            U::FName{STR("Teleport_Actor"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Wandering_Teleport_BP"), U::FNAME_Add},
            U::FName{STR("BndEvt__Wandering_Teleport_BP_Capsule_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Lingering_Teleport_BP1"), U::FNAME_Add},
            U::FName{lingering_overlap, U::FNAME_Add},
        };
        fuel_drum = U::FName{STR("Prop_FuelDrum_C"), U::FNAME_Add};
        standing_tank_name = U::FName{STR("Prop_Standing_FuelTank_C"), U::FNAME_Add};
        fuel_drum_graph = U::FName{STR("ExecuteUbergraph_Prop_FuelDrum"), U::FNAME_Add};
        prop_broken = U::FName{STR("PropBroken"), U::FNAME_Add};
        teleport_fx = U::FName{STR("Tele_FX"), U::FNAME_Add};
        teleport_actor = U::FName{STR("Teleport_Actor"), U::FNAME_Add};
        user_construction_script = U::FName{STR("UserConstructionScript"), U::FNAME_Add};
        scrap_wood_post_name = U::FName{STR("Prop_ScrapWood_Post_C"), U::FNAME_Add};
        drum_fire_name = U::FName{STR("Fire_Molotov_C"), U::FNAME_Add};
        drum_explosion_name = U::FName{STR("ExplosionActor_BP_C"), U::FNAME_Add};
        stock_detonate = U::FName{STR("Detonate"), U::FNAME_Add};
        stock_mine_graph = U::FName{STR("ExecuteUbergraph_Eqp_LandMine"), U::FNAME_Add};
        stock_spawn_explosion = U::FName{STR("SpawnExplosion"), U::FNAME_Add};
        explosion_prop_graphs = {
            U::FName{STR("ExecuteUbergraph_Prop_PropaneTank_Small"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Prop_PropaneTank_Tall"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Prop_Standing_FuelTank"), U::FNAME_Add},
        };
        receive_tick = U::FName{STR("ReceiveTick"), U::FNAME_Add};
        receive_begin = U::FName{STR("ReceiveBeginPlay"), U::FNAME_Add};
        acid_pool_name = U::FName{STR("AcidPool_BP_C"), U::FNAME_Add};
        acid_dot_name = U::FName{STR("DotVolume_C"), U::FNAME_Add};
        acid_fizzle = U::FName{STR("FizzleOut"), U::FNAME_Add};
        acid_extinguish = U::FName{STR("Extinguish"), U::FNAME_Add};
        acid_actor_damage = U::FName{STR("FireDmg_Actor"), U::FNAME_Add};
        dot_damage = U::FName{STR("DamageActor"), U::FNAME_Add};
        canister_names = {
            U::FName{STR("Prop_PropaneTank_Small_C"), U::FNAME_Add},
            U::FName{STR("Prop_PropaneTank_Tall_C"), U::FNAME_Add},
            fuel_drum,
            standing_tank_name,
        };
        canister_events = {
            U::FName{STR("DealDamage"), U::FNAME_Add},
            U::FName{STR("InstantKill"), U::FNAME_Add},
            U::FName{STR("PersistantDeath"), U::FNAME_Add},
            prop_broken,
            U::FName{STR("SetOnFire"), U::FNAME_Add},
            U::FName{STR("Extinguish"), U::FNAME_Add},
            U::FName{STR("Ignite"), U::FNAME_Add},
            U::FName{STR("Shock"), U::FNAME_Add},
            U::FName{STR("EMP"), U::FNAME_Add},
            U::FName{STR("Start_Jet"), U::FNAME_Add},
            U::FName{STR("AlightThruster"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Prop_PropaneTank_Small"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Prop_PropaneTank_Tall"), U::FNAME_Add},
            U::FName{STR("IgniteOnFire"), U::FNAME_Add},
            fuel_drum_graph,
            U::FName{STR("BndEvt__PhysicsProp_Master_BP_PropMesh_K2Node_ComponentBoundEvent_0_ComponentHitSignature__DelegateSignature"), U::FNAME_Add},
        };
        fixed_prop_name = U::FName{STR("Explosive_Prop_Master_BP_C"), U::FNAME_Add};
        fixed_prop_events = {
            U::FName{STR("DealDamage"), U::FNAME_Add},
            U::FName{STR("Hit_Dmg_Feedback"), U::FNAME_Add},
            U::FName{STR("IgniteOnFire"), U::FNAME_Add},
            U::FName{STR("ReceiveBeginPlay"), U::FNAME_Add},
            U::FName{STR("ExecuteUbergraph_Explosive_Prop_Master_BP"), U::FNAME_Add},
        };
        destructible_name = U::FName{STR("Static_DestructableObject_Master_BP_C"), U::FNAME_Add};
        landmine_name = U::FName{STR("Eqp_LandMine_C"), U::FNAME_Add};
        detonate_mine = U::FName{STR("Detonate"), U::FNAME_Add};
        destructible_events = {
            U::FName{STR("DealDamage"), U::FNAME_Add},
            U::FName{STR("Damage_Feedback"), U::FNAME_Add},
            U::FName{STR("PryOpen"), U::FNAME_Add},
            U::FName{STR("Ignite"), U::FNAME_Add},
            U::FName{STR("SetOnFire"), U::FNAME_Add},
            U::FName{STR("PersistantDeath"), U::FNAME_Add},
            U::FName{STR("ReceiveBeginPlay"), U::FNAME_Add},
            U::FName{STR("InstantKill"), U::FNAME_Add},
        };
        destructible_gib_events = {
            U::FName{STR("Damage_Feedback"), U::FNAME_Add},
            U::FName{STR("PryOpen"), U::FNAME_Add},
            U::FName{STR("InstantKill"), U::FNAME_Add},
        };
        const auto script = [](Iteration& call, U::UObject* actor, U::FFrame& frame, void*) {
            intercept(call, actor, frame.Node());
            observe_stock_observer_attempt(call, actor, frame.Node(), frame.Locals());
            begin_observer_check(call, actor, frame);
            begin_observer_offering(call, actor, frame);
            begin_projectile_payload(call, actor, frame);
        };
        hooks[0] = H::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* actor, U::UFunction* function, void* locals) {
                if (stock_actor_begin != H::ERROR_ID && stock_event_post != H::ERROR_ID)
                {
                    begin_travel_spawn(call, actor, function);
                    begin_resident_field(call, actor, function);
                }
                intercept(call, actor, function);
                observe_stock_observer_attempt(call, actor, function, locals);
                if (stock_actor_begin != H::ERROR_ID && stock_event_post != H::ERROR_ID)
                {
                    begin_resident_trap_contact(call, actor, function);
                    begin_drum_break(call, actor, function);
                    begin_explosion_actor(call, actor, function, locals);
                    begin_fixed_explosion(call, actor, function, locals);
                }
                if (stock_event_post != H::ERROR_ID)
                {
                    begin_breakable_gibs(call, actor, function);
                    begin_prop_break(call, actor, function, locals);
                }
            },
            {false, false, owner, STR("Suppress independent guest trap field generation")});
        hooks[1] = H::RegisterProcessLocalScriptFunctionPreCallback(
            [script](Iteration& call, U::UObject* actor, U::FFrame& frame, void* result) {
                if (stock_actor_begin != H::ERROR_ID && stock_script_post != H::ERROR_ID)
                {
                    begin_travel_spawn(call, actor, frame.Node());
                    begin_resident_field(call, actor, frame.Node());
                }
                script(call, actor, frame, result);
                if (stock_actor_begin != H::ERROR_ID && stock_script_post != H::ERROR_ID)
                {
                    begin_resident_trap_contact(call, actor, frame.Node());
                    begin_drum_break(call, actor, frame.Node());
                    begin_explosion_actor(call, actor, frame.Node(), frame.Locals());
                    begin_fixed_explosion(call, actor, frame.Node(), frame.Locals(), &frame);
                }
                if (stock_script_post != H::ERROR_ID)
                {
                    begin_breakable_gibs(call, actor, frame.Node());
                    begin_prop_break(call, actor, frame.Node(), frame.Locals());
                }
            },
            {false, false, owner, STR("Suppress guest trap field Blueprint calls")});
        hooks[2] = H::RegisterProcessInternalPreCallback(
            [script](Iteration& call, U::UObject* actor, U::FFrame& frame, void* result) {
                if (stock_actor_begin != H::ERROR_ID && stock_internal_post != H::ERROR_ID)
                {
                    begin_travel_spawn(call, actor, frame.Node());
                    begin_resident_field(call, actor, frame.Node());
                }
                script(call, actor, frame, result);
                if (stock_actor_begin != H::ERROR_ID && stock_internal_post != H::ERROR_ID)
                {
                    begin_resident_trap_contact(call, actor, frame.Node());
                    begin_drum_break(call, actor, frame.Node());
                    begin_explosion_actor(call, actor, frame.Node(), frame.Locals());
                    begin_fixed_explosion(call, actor, frame.Node(), frame.Locals(), &frame);
                }
                if (stock_internal_post != H::ERROR_ID)
                {
                    begin_breakable_gibs(call, actor, frame.Node());
                    begin_prop_break(call, actor, frame.Node(), frame.Locals());
                }
            },
            {false, false, owner, STR("Suppress guest trap field reflected calls")});
        hooks[3] = H::RegisterLoadMapPreCallback(
            [](H::TCallbackIterationData<bool>&, U::UEngine*, U::FWorldContext& context,
               U::FURL url, U::UPendingNetGame* pending, U::FString&) {
                if (!U::IsInGameThreadRaw()) return;
                loading = {};
                if (!guest_session && !silverfish::native_guest_join::ordinary_active()) return;
                if (!pending || url.Map.IsEmpty()) return;
                const std::wstring_view map{*url.Map};
                if (!silverfish::world_path::package(map) || map == STR("/Game/Classes/Maps/MainMenu_P")) return;
                auto* object_pending = reinterpret_cast<U::UObject*>(pending);
                if (object_pending->GetClassPrivate()->GetPathName() != STR("/Script/Engine.PendingNetGame")) return;
                auto* driver = object(object_pending, STR("NetDriver"));
                auto* connection = object(driver, STR("ServerConnection"));
                if (server_connection(driver, connection)) loading = {driver, connection, &context, std::wstring{map}};
            }, {false, true, owner, STR("Keep placed traps passive during guest map loading")});
        hooks[4] = H::RegisterLoadMapPostCallback(
            [](H::TCallbackIterationData<bool>&, U::UEngine*, U::FWorldContext& context,
               U::FURL, U::UPendingNetGame*, U::FString&) {
                if (loading.context == &context) loading = {};
            }, {false, true, owner, STR("Release the guest trap map loading scope")});
        const auto stock_result = [](Iteration& call, U::UObject* actor, U::FFrame& frame, void* result) {
            end_breakable_gibs(call);
            end_travel_spawn(call);
            end_resident_field(call);
            end_resident_trap_contact(call, frame.Node());
            end_drum_break(call, frame.Node());
            end_stock_explosion(call, frame.Node());
            end_projectile_payload(frame);
            end_prop_break(call, frame.Node());
            if (observer_enabled)
            {
                end_observer_check(call, actor, frame, result);
                end_observer_offering(call, actor, frame);
            }
        };
        stock_script_post = H::RegisterProcessLocalScriptFunctionPostCallback(
            [stock_result](Iteration& call, U::UObject* actor, U::FFrame& frame, void* result) {
                stock_result(call, actor, frame, result);
                observe_teleport_fx(call, actor, frame);
            }, {false, false, owner, STR("Read stock anomaly and prop results")});
        stock_internal_post = H::RegisterProcessInternalPostCallback(
            stock_result, {false, false, owner, STR("Read reflected anomaly and prop results")});
        stock_event_post = H::RegisterProcessEventPostCallback(
            [](Iteration& call, U::UObject*, U::UFunction* function, void*) {
                end_breakable_gibs(call);
                end_travel_spawn(call);
                end_resident_field(call);
                end_resident_trap_contact(call, function);
                end_drum_break(call, function);
                end_stock_explosion(call, function);
                end_prop_break(call, function);
            }, {false, false, owner, STR("Read stock prop break results")});
        throwable_actor_begin = H::RegisterBeginPlayPreCallback(
            [](Iteration&, U::AActor* actor) {
                prepare_throwable(actor);
                observe_resident_trap(actor, true);
                prepare_resident_lingering(actor);
                observe_resident_glass(actor, true);
                prepare_resident_burner_jet(actor);
                observe_resident_pyro_jet(actor, true);
            },
            {false, false, owner, STR("Scope stock thrown projectile replication")});
        short_bolt_end = H::RegisterEndPlayPreCallback(
            [](Iteration&, U::AActor* actor, U::EEndPlayReason reason) {
                if (U::IsInGameThreadRaw()) projectile_prop_sources.erase(actor);
                end_short_bolt(actor, reason);
                record_resident_trap_end(actor, reason);
                end_resident_glass(actor, reason);
                if (reason == U::EEndPlayReason::Destroyed)
                {
                    record_destroyed_streamed_breakable(actor);
                    silverfish::native_stock_power::record_destroyed_lamp(actor);
                }
            }, {false, false, owner, STR("Record stock projectile, trap, and breakable retirement")});
        stock_actor_begin = H::RegisterBeginPlayPostCallback(
            [](Iteration& call, U::AActor* actor) {
                finish_throwable(actor);
                note_throw_preview_arrival(actor);
                record_short_bolt(actor);
                remember_resident_observer_marker(actor);
                if (!call.OriginalFunctionCallPrevented())
                {
                    observe_resident_trap(actor, false);
                    prepare_resident_lingering(actor);
                    observe_resident_glass(actor, false);
                    observe_resident_pyro_jet(actor, false);
                    capture_projectile_prop(actor);
                }
                capture_lingering(call, actor);
                capture_drum_fire(call, actor);
                capture_stock_explosion(call, actor);
                capture_resident_burner_jet(call, actor);
                capture_acid_instigator(call, actor);
                capture_resident_acid(call, actor);
                capture_resident_fixed(actor);
                capture_resident_canister(actor);
                if (!call.OriginalFunctionCallPrevented()) publish_breakable_gibs(actor);
                if (observer_enabled) capture_observer_reward(call, actor);
            }, {false, false, owner, STR("Track actual stock anomaly and prop child actors")});
        if (!installed()) uninstall_hooks();
    }

    void uninstall_hooks()
    {
        projectile_prop_sources.clear();
        projectile_prop_world.Reset();
        clear_ordinary_acid();
        clear_ordinary_fixed();
        clear_ordinary_mobile_effects();
        breakable_gib_spawns = {};
        active_gib_spawns = 0;
        anomaly_samples.clear();
        electrode_sample = {};
        travel_spawn = {};
        resident_field_spawn = {};
        resident_electrodes = {};
        resident_glass = {};
        resident_trap_contacts = {};
        resident_pyro_jets = {};
        host_anglers = {};
        resident_trap_world.Reset();
        resident_pending_traps.clear();
        clear_ordinary_traps();
        lingering_spawns = {};
        drum_fires = {};
        sampled_drum_fires = {};
        drum_breaks = {};
        prop_breaks = {};
        spatial_cues = {};
        resident_burning_flares = {};
        for (auto* post : {&stock_script_post, &stock_internal_post, &stock_event_post, &stock_actor_begin,
                           &throwable_actor_begin, &short_bolt_end})
        {
            if (*post != H::ERROR_ID) H::UnregisterCallback(*post);
            *post = H::ERROR_ID;
        }
        for (auto& id : hooks)
        {
            if (id != H::ERROR_ID) H::UnregisterCallback(id);
            id = H::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        lua.register_function("SilverfishSetNativeAnomalyGuest", set_guest);
        lua.register_function("SilverfishTakeNativeAnomalySpatialCue", take_spatial_cue);
        lua.register_function("SilverfishReadNativeAnomalySkips", count);
        lua.register_function("SilverfishRememberNativeAnomalySample", remember_anomaly_sample);
        lua.register_function("SilverfishReadNativeAnomalySample", read_anomaly_sample);
        lua.register_function("SilverfishReadNativeElectrodeSample", read_electrode_sample);
        lua.register_function("SilverfishReadNativeGuestStormGuard", [](const Lua& current) {
            if (!U::IsInGameThreadRaw() || !guest_session || current.get_stack_size() != 0) return 0;
            auto* world = storm_world.Get();
            if (!world) return 0;
            current.set_integer(reinterpret_cast<std::uintptr_t>(world));
            current.set_integer(blocked_storm_updates);
            return 2;
        });
        if (stock_actor_begin != H::ERROR_ID &&
            (stock_event_post != H::ERROR_ID || stock_script_post != H::ERROR_ID || stock_internal_post != H::ERROR_ID))
        {
            lua.register_function("SilverfishTakeNativeDrumFire", take_drum_fire);
            lua.register_function("SilverfishReadNativeDrumFireParticles", read_drum_fire_particles);
            lua.register_function("SilverfishTakeNativeLingeringTeleport", take_lingering_spawn);
            legacy_lingering_enabled.store(true, std::memory_order_relaxed);
        }
        if (observer_enabled) lua.register_function("SilverfishSetNativeObserverTarget", set_observer_target);
        if (observer_reward_replication_fixture)
            lua.register_function("SilverfishTakeNativeObserverReward", take_observer_reward);
        if (observer_fixture)
        {
            lua.register_function("SilverfishReadObserverOfferingFixture", [](const Lua& access) {
                access.set_integer(observer_offers);
                access.set_integer(observer_reward_results);
                return 2;
            });
        }
        lua.register_function("SilverfishReadNativeMushroomSkips", [](const Lua& current) {
            const bool match = U::IsInGameThreadRaw() && guest_session && current.get_stack_size() == 1 &&
                current.is_integer(1) && reinterpret_cast<std::uintptr_t>(patch_world.Get()) ==
                    static_cast<std::uintptr_t>(current.get_integer());
            current.set_integer(match ? blocked_patches : 0);
            return 1;
        });
        lua.register_function("SilverfishQualifyNativePlacedTrap",
            [](const Lua& current) { return qualify_placed(current, trap_class); });
        lua.register_function("SilverfishNativeAcidPool", acid_pool_view);
        lua.register_function("SilverfishReadNativePlacedAcidPhases", read_placed_acid_phases);
        lua.register_function("SilverfishReadNativeDynamicAcidSample", read_dynamic_acid_sample);
        lua.register_function("SilverfishQualifyNativePlacedCanister",
            [](const Lua& current) { return qualify_placed(current, canister_class, remember_canister); });
        lua.register_function("SilverfishReadNativePlacedCanister", read_placed_canister);
        lua.register_function("SilverfishQualifyNativePlacedFixedExplosive",
            [](const Lua& current) { return qualify_placed(current, fixed_prop_class, remember_fixed_prop); });
        lua.register_function("SilverfishReadNativePlacedFixedExplosive", read_placed_fixed_prop);
        lua.register_function("SilverfishQualifyNativePlacedDestructible",
            [](const Lua& current) {
                if (!U::IsInGameThreadRaw() || current.get_stack_size() != 2 ||
                    !current.is_string(1) || !current.is_integer(2)) return 0;
                const auto path = RC::to_generic_string(current.get_string());
                const auto address = static_cast<std::uintptr_t>(current.get_integer());
                const auto dot = path.find('.');
                auto* actor = dot != path.npos && path.size() <= 384 &&
                    silverfish::world_path::package(RC::StringViewType{path}.substr(0, dot))
                    ? U::UObjectGlobals::StaticFindObject<U::AActor*>(nullptr, nullptr, path.c_str()) : nullptr;
                auto* type = actor && !actor->IsUnreachable() && actor->HasAnyFlags(U::RF_WasLoaded)
                    ? actor->GetClassPrivate() : nullptr;
                const bool breakable = type && destructible_class(type);
                auto* world = breakable || placed_landmine_class(type) ? destructible_world(actor) : nullptr;
                const bool scoped = address && reinterpret_cast<std::uintptr_t>(world) == address;
                current.set_bool(scoped);
                current.set_bool(scoped && guest_world(world));
                current.set_bool(scoped && breakable && property<U::FObjectProperty>(actor, STR("Sound_Break")));
                return 3;
            });
    }
}
