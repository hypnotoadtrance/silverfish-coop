#include "stock_prop_motion.hpp"

#include "anomaly_fields.hpp"
#include "campaign_npc.hpp"
#include "guest_drop_projection.hpp"

#include "host_resume.hpp"
#include "npc_barter.hpp"
#include "physics_body_velocity.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "stock_actor_reference.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <Unreal/FHitResult.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    namespace U = RC::Unreal;
    namespace engine = silverfish::weather_reflection;
    namespace session = silverfish::session_observation;
    using engine::exact;
    using engine::find;
    using engine::flag;
    using engine::live;
    using engine::member;
    using engine::object_field;

    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_type = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_type = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto prop_type = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto core_type = STR("/Game/Classes/Actors/MindCore_BP.MindCore_BP_C");
    constexpr auto item_type = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto maximum_frequency = 15.0f;
    constexpr auto marker_type = STR("/Script/Engine.TargetPoint");
    constexpr double runtime_reference_height = 393216.;
    constexpr double host_grip_reference_height = 524288.;
    constexpr double stock_drop_reference_height = 655360.;
    constexpr unsigned reference_limit = 65535;
    constexpr std::size_t runtime_capacity = 256;
    using Clock = std::chrono::steady_clock;

    struct Grip
    {
        U::FWeakObjectPtr world, driver, controller, pawn, save, actor, root, handle, marker;
        std::string scope;
        bool published{};

        bool matches(const session::Snapshot& snapshot, const session::Pawn& local, std::string_view current) const
        {
            return scope == current && world.Get() == snapshot.world && driver.Get() == snapshot.driver &&
                controller.Get() == snapshot.controller && pawn.Get() == local.actor && save.Get() == local.save;
        }
    };

    std::optional<Grip> held;
    U::FWeakObjectPtr loot_world;
    std::deque<U::FWeakObjectPtr> loot_births;
    constexpr std::size_t max_queued_loot = 64;
    constexpr std::size_t loot_per_observation = 4;
    constexpr std::size_t authored_per_observation = 4;
    struct AuthoredProps
    {
        U::FWeakObjectPtr world, driver;
        std::string scope;
        std::vector<U::FWeakObjectPtr> levels;
        std::deque<U::FWeakObjectPtr> pending;
        Clock::time_point next_levels{};
    } authored;

    using RigidPoint = silverfish::native_stock_prop_motion::Point;
    using RestingReplicaResult = silverfish::native_stock_prop_motion::RestingReplicaResult;
    struct RigidPose
    {
        RigidPoint position, rotation;
        bool operator==(const RigidPose&) const = default;
    };
    struct GuestPlacedProp
    {
        U::FWeakObjectPtr actor;
        std::optional<RigidPose> latest;
        Clock::time_point next_check{};
        unsigned retries{};
        bool clear_motion{};
    };
    struct GuestPlacedProps
    {
        AuthoredProps index;
        U::FWeakObjectPtr server, viewer;
        struct Impact
        {
            U::FWeakObjectPtr actor, body;
            RigidPoint position, force;
        };
        struct ImpactRetry
        {
            Impact hit;
            RigidPose host, local;
            Clock::time_point applied;
        };
        struct ImpactSleep
        {
            U::FWeakObjectPtr actor, body;
            RigidPose pose;
            Clock::time_point until;
            bool deferred{}, displaced{};
        };
        std::vector<Impact> impacts;
        std::vector<ImpactRetry> impact_retries;
        std::vector<ImpactSleep> impact_sleeps;
        std::deque<std::shared_ptr<GuestPlacedProp>> bodies;
        // The round-robin queue owns entries. The index only routes notifications.
        std::unordered_map<U::UObject*, std::weak_ptr<GuestPlacedProp>> by_actor;
    } guest_placed;
    struct GuestHostGrip
    {
        U::FWeakObjectPtr marker, actor, root;
        bool restore_gravity{};
        std::optional<RigidPoint> stationary_anchor;
        Clock::time_point stationary_since{}, next_check{};
    } guest_host_grip;
    U::FWeakObjectPtr pending_host_grip;
    unsigned latest_guest_grip{};
    constexpr std::size_t guest_placed_per_observation = 8;
    constexpr auto guest_impact_window = std::chrono::milliseconds{250};
    constexpr auto movement_notify = STR("/Script/Engine.Actor:OnRep_ReplicatedMovement");
    struct GuestRestWork
    {
        std::array<std::shared_ptr<GuestPlacedProp>, guest_placed_per_observation> bodies;
        std::size_t count{};
    };
    thread_local GuestRestWork guest_rest_work;
    constexpr unsigned resting_pose_retries = 4;
    constexpr auto resting_pose_retry_period = std::chrono::milliseconds{50};
    constexpr auto settled_pose_check_period = std::chrono::seconds{2};
    constexpr auto guest_placed_budget = std::chrono::microseconds{750};
    constexpr auto grip_check_period = std::chrono::milliseconds{50};
    constexpr auto grip_stationary_period = std::chrono::milliseconds{100};
    constexpr double grip_stationary_distance = 3.;
    constexpr double grip_correction_distance = 6.;

    struct RuntimeReferences
    {
        struct Entry { U::FWeakObjectPtr actor, marker; double height{}; };
        U::FWeakObjectPtr world, driver;
        std::string scope;
        std::unordered_map<unsigned, Entry> entries;
        Clock::time_point next_prune{};
    } references;
    U::FWeakObjectPtr reference_serial_world;
    unsigned reference_serial{};

#include "resident_corpse_motion.inc"

    bool authority(U::UObject* actor)
    {
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 3; // ROLE_Authority
    }

    bool admitted_host(const session::Snapshot& snapshot, const session::Pawn& local, std::string_view scope)
    {
        auto* world = snapshot.world;
        auto* driver = snapshot.driver;
        auto* controller = snapshot.controller;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* player = object_field(controller, STR("Player"));
        auto* server = member<U::FObjectProperty>(driver, STR("ServerConnection"));
        auto* net_driver = find<U::UClass>(STR("/Script/Engine.NetDriver"));
        return silverfish::native_save_scope::selected_id() == scope && live(world) &&
            net_driver && live(driver) && driver->IsA(net_driver) &&
            object_field(world, STR("NetDriver")) == driver && object_field(driver, STR("World")) == world &&
            server && !server->GetObjectPropertyValue(server->ContainerPtrToValuePtr<void>(driver)) &&
            local.guest_slot == 0 && local.controller == controller &&
            exact(controller, controller_type) && controller->GetWorld() == world && authority(controller) &&
            exact(player, STR("/Script/Engine.LocalPlayer")) && object_field(player, STR("PlayerController")) == controller &&
            exact(local.actor, pawn_type) && local.actor->GetWorld() == world && authority(local.actor) &&
            object_field(controller, STR("Pawn")) == local.actor && object_field(local.actor, STR("Controller")) == controller &&
            exact(instance, instance_type) && exact(local.save, save_type) &&
            object_field(local.actor, STR("Save")) == local.save && object_field(instance, STR("SaveSlot_Ref")) == local.save;
    }

    U::UObject* prop_root(U::UObject* actor, U::UWorld* world, bool host = true)
    {
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        if (!live(actor) || !role || role->GetPropertyValueInContainer(actor) != (host ? 3 : 1) ||
            flag(actor, STR("bActorIsBeingDestroyed")) != false) return nullptr;
        auto* prop = find<U::UClass>(prop_type);
        auto* core = find<U::UClass>(core_type);
        auto* mesh = find<U::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        if (!silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(actor), world)) return nullptr;
        if (!prop || !actor->IsA(prop))
            return silverfish::native_anomaly_fields::ordinary_flare_capsule(world, actor, host);
        if ((core && actor->IsA(core)) || !mesh) return nullptr;
        auto* root = object_field(actor, STR("RootComponent"));
        return live(root) && root->IsA(mesh) && root->GetOuterPrivate() == actor &&
            object_field(actor, STR("PropMesh")) == root ? root : nullptr;
    }

    U::UObject* rigid_root(U::UObject* actor, U::UWorld* world)
    {
        if (!live(actor)) return nullptr;
        const bool eligible = actor->HasAnyFlags(U::RF_WasLoaded) ? flag(actor, STR("bNetLoadOnClient")) == true
            : flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true;
        if (!eligible) return nullptr;
        if (auto* box = silverfish::native_stock_prop_motion::authored_item_body(world, actor, true)) return box;
        if (references.world.Get() == world &&
            std::ranges::any_of(references.entries, [actor](const auto& item) {
                return item.second.height == stock_drop_reference_height && item.second.actor.Get() == actor;
            }))
            return silverfish::native_stock_prop_motion::carry_item_body(world, actor, true);
        return prop_root(actor, world);
    }

    bool simulating(U::UObject* root)
    {
        constexpr auto bone_size = sizeof(U::FName);
        engine::Call call{root, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, bone_size + 1};
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), bone_size, 1, true);
        if (!result || !call.param<U::FNameProperty>(STR("BoneName"), 0, bone_size)) return false;
        call.copy_at(0, U::FName{STR("None"), U::FNAME_Find});
        call.invoke(root);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    std::optional<RigidPose> read_replicated_pose(U::UObject* actor, bool require_sleep)
    {
        RigidPose pose{};
        auto* movement = member<U::FStructProperty>(actor, STR("ReplicatedMovement"));
        auto* type = movement ? movement->GetStruct().Get() : nullptr;
        if (!type || type != find<U::UScriptStruct>(STR("/Script/Engine.RepMovement"))) return {};
        auto* asleep = engine::field<U::FBoolProperty>(type, STR("bSimulatedPhysicSleep"));
        auto* physics = engine::field<U::FBoolProperty>(type, STR("bRepPhysics"));
        const auto* row = movement->ContainerPtrToValuePtr<void>(actor);
        if (!physics || !physics->GetPropertyValueInContainer(row) ||
            (require_sleep && (!asleep || !asleep->GetPropertyValueInContainer(row)))) return {};
        auto* location = engine::field<U::FStructProperty>(type, STR("Location"));
        auto* angles = engine::field<U::FStructProperty>(type, STR("Rotation"));
        constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
        if (!location || !angles || location->GetSize() != sizeof(pose.position) || angles->GetSize() != sizeof(pose.rotation) ||
            location->GetStruct().Get() != find<U::UScriptStruct>(vector_type) ||
            angles->GetStruct().Get() != find<U::UScriptStruct>(rotator_type)) return {};
        std::memcpy(pose.position.data(), location->ContainerPtrToValuePtr<void>(row), sizeof(pose.position));
        std::memcpy(pose.rotation.data(), angles->ContainerPtrToValuePtr<void>(row), sizeof(pose.rotation));
        if (!bounded(pose.position) || !std::ranges::all_of(pose.rotation, [](double angle) {
                return std::isfinite(angle) && std::abs(angle) <= 360.;
            })) return {};
        return pose;
    }

    bool localize_replicated_position(U::UObject* actor, RigidPoint& position)
    {
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        constexpr auto input = sizeof(void*);
        constexpr auto output = input + sizeof(position);
        engine::Call rebase{library, STR("/Script/Engine.GameplayStatics:RebaseZeroOriginOntoLocal"),
            3, output + sizeof(position), true};
        auto* local_position = rebase.param<U::FStructProperty>(STR("ReturnValue"), output, sizeof(position), true);
        if (!rebase.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !rebase.structure(STR("WorldLocation"), input, sizeof(position), vector_type) ||
            !local_position || local_position->GetStruct().Get() != find<U::UScriptStruct>(vector_type)) return false;
        rebase.copy_at(0, actor);
        rebase.copy_at(input, position);
        rebase.invoke(library);
        std::memcpy(position.data(), rebase.data.data() + output, sizeof(position));
        return bounded(position);
    }

    bool movable(U::UObject* root)
    {
        constexpr std::uint8_t mobility_movable = 2; // EComponentMobility::Movable
        if (auto* mobility = member<U::FByteProperty>(root, STR("Mobility")))
            return mobility->GetPropertyValueInContainer(root) == mobility_movable;
        auto* mobility = member<U::FEnumProperty>(root, STR("Mobility"));
        auto* byte = mobility ? U::CastField<U::FByteProperty>(mobility->GetUnderlyingProperty()) : nullptr;
        return byte && byte->GetPropertyValue(mobility->ContainerPtrToValuePtr<void>(root)) == mobility_movable;
    }

    bool publish_rigid_motion(U::UObject* actor)
    {
        engine::Call replicates{actor, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
        engine::Call movement{actor, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
        engine::Call update{actor, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        auto* flags = member<U::FBoolProperty>(actor, STR("bReplicates"));
        auto* moves = member<U::FBoolProperty>(actor, STR("bReplicateMovement"));
        auto* frequency = member<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!flags || !moves || !frequency || !replicates.set_bool(STR("bInReplicates"), 0, true) ||
            !movement.set_bool(STR("bInReplicateMovement"), 0, true) || !update.target || update.target->GetReturnProperty())
            return false;
        const auto stock = frequency->GetPropertyValueInContainer(actor);
        if (!std::isfinite(stock) || stock <= 0) return false;
        if (stock > maximum_frequency) frequency->SetPropertyValueInContainer(actor, maximum_frequency);
        if (!flags->GetPropertyValueInContainer(actor)) replicates.invoke(actor);
        if (!moves->GetPropertyValueInContainer(actor)) movement.invoke(actor);
        if (!flags->GetPropertyValueInContainer(actor) || !moves->GetPropertyValueInContainer(actor)) return false;
        update.invoke(actor);
        return true;
    }

    bool discover_authored_props(U::UWorld* world, AuthoredProps& index)
    {
        auto* persistent = object_field(world, STR("PersistentLevel"));
        if (!live(persistent)) return false;

        std::vector<U::FWeakObjectPtr> visible{persistent};
        auto* levels = member<U::FArrayProperty>(world, STR("Levels"));
        auto* entry = levels ? U::CastField<U::FObjectProperty>(levels->GetInner()) : nullptr;
        if (entry)
        {
            U::FScriptArrayHelper rows(levels, levels->ContainerPtrToValuePtr<void>(world));
            for (int index = 0; index < rows.Num(); ++index)
            {
                auto* level = entry->GetObjectPropertyValue(rows.GetRawPtr(index));
                if (level != persistent && live(level) && flag(level, STR("bIsVisible")) == true &&
                    object_field(level, STR("OwningWorld")) == world) visible.emplace_back(level);
            }
        }
        std::ranges::sort(visible, {}, [](const auto& level) { return level.Get(); });
        if (std::ranges::equal(index.levels, visible, [](const auto& before, const auto& after) {
            return before.Get() == after.Get();
        })) return false;

        const auto contains_level = [](const auto& levels, U::UObject* level) {
            return std::ranges::any_of(levels, [level](const auto& entry) { return entry.Get() == level; });
        };
        std::vector<U::FWeakObjectPtr> added;
        for (const auto& level : visible)
            if (!contains_level(index.levels, level.Get())) added.push_back(level);
        auto* family = added.empty() ? nullptr : find<U::UClass>(prop_type);
        if (!added.empty() && !family) return false;

        std::erase_if(index.pending, [&](const auto& weak) {
            auto* actor = static_cast<U::AActor*>(weak.Get());
            return !live(actor) || !contains_level(visible, actor->GetLevel());
        });
        index.levels = std::move(visible);
        if (!family) return true;

        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, family, actors);
        for (auto* actor : actors)
        {
            if (!live(actor) || !actor->HasAnyFlags(U::RF_WasLoaded)) continue;
            auto* level = actor->GetLevel();
            if (actor->GetOuterPrivate() == level && contains_level(added, level))
                index.pending.emplace_back(actor);
        }
        return true;
    }

    void publish_authored_props(U::UWorld* world, U::UObject* locally_held)
    {
        for (std::size_t index = 0; index < authored_per_observation && !authored.pending.empty(); ++index)
        {
            const auto identity = authored.pending.front();
            authored.pending.pop_front();
            auto* actor = identity.Get();
            if (!live(actor) || actor == locally_held || flag(actor, STR("bNetLoadOnClient")) != true ||
                flag(actor, STR("BeingHeld")) != false || object_field(actor, STR("Holding Actor")) ||
                (flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true)) continue;
            auto* root = prop_root(actor, world);
            if (!root) continue;
            const U::FWeakObjectPtr body{root};
            // A placed body can start moving or simulating after its level becomes visible.
            // Enroll movable roots once so later motion uses the same stock actor channel.
            if (engine::owner(root) == actor && body.Get() == root && movable(root) &&
                identity.Get() == actor && body.Get() == root && object_field(actor, STR("PropMesh")) == root)
                publish_rigid_motion(actor);
        }
    }

    unsigned marker_reference(U::UObject* marker, const U::UClass* type, U::UWorld* world,
                              U::UObject* owner, bool host, double height = runtime_reference_height)
    {
        if (!live(marker) || !type || marker->GetClassPrivate() != type || marker->HasAnyFlags(U::RF_WasLoaded) ||
            !live(owner) || marker->GetWorld() != world || object_field(marker, STR("Owner")) != owner ||
            (host && flag(marker, STR("bReplicates")) != true) ||
            flag(marker, STR("bActorIsBeingDestroyed")) != false) return 0;
        auto* role = member<U::FByteProperty>(marker, STR("Role"));
        if (!role || role->GetPropertyValueInContainer(marker) != (host ? 3 : 1)) return 0;
        const double offset = static_cast<U::AActor*>(marker)->K2_GetActorLocation().Z() - height;
        const auto rounded = std::round(offset);
        return std::isfinite(offset) && rounded >= 1. && rounded <= reference_limit && std::abs(offset - rounded) < .25
            ? static_cast<unsigned>(rounded) : 0;
    }

    bool reference_scope(U::UWorld* world)
    {
        auto* driver = references.driver.Get();
        return live(world) && references.world.Get() == world && live(driver) &&
            object_field(world, STR("NetDriver")) == driver && object_field(driver, STR("World")) == world &&
            !object_field(driver, STR("ServerConnection"));
    }

    void retire_marker(U::UObject* marker, U::UWorld* world)
    {
        if (reference_scope(world) && exact(marker, marker_type) && authority(marker) &&
            marker->GetWorld() == world && flag(marker, STR("bActorIsBeingDestroyed")) == false)
            static_cast<U::AActor*>(marker)->K2_DestroyActor();
    }

    void clear_references()
    {
        auto* world = static_cast<U::UWorld*>(references.world.Get());
        for (const auto& [number, entry] : references.entries) retire_marker(entry.marker.Get(), world);
        references = {};
    }

    unsigned publish_reference(U::UWorld* world, U::UObject* actor, double height = runtime_reference_height)
    {
        const auto existing = std::ranges::find_if(references.entries,
            [actor](const auto& item) { return item.second.actor.Get() == actor; });
        if (existing != references.entries.end()) return existing->second.height == height ? existing->first : 0;
        if (references.entries.size() >= runtime_capacity || reference_serial >= reference_limit) return 0;
        const auto reference = ++reference_serial;
        const U::FWeakObjectPtr source{actor};
        auto* marker = silverfish::native_stock_actor_reference::spawn(
            world, static_cast<U::AActor*>(actor), height + reference);
        if (!marker) return 0;
        if (source.Get() == actor && silverfish::native_stock_actor_reference::publish(marker) &&
            marker_reference(marker, find<U::UClass>(marker_type), world, actor, true, height) == reference)
        {
            references.entries.emplace(reference, RuntimeReferences::Entry{actor, marker, height});
            return reference;
        }
        retire_marker(marker, world);
        return 0;
    }

    unsigned grip_reference(U::UObject* marker, U::UWorld* world, bool host)
    {
        if (!exact(marker, marker_type)) return 0;
        return marker_reference(marker, find<U::UClass>(marker_type), world,
            object_field(marker, STR("Owner")), host, host_grip_reference_height);
    }

    void publish_host_grip(Grip& grip, U::UWorld* world)
    {
        if (!grip.published || reference_serial >= reference_limit) return;
        const auto reference = ++reference_serial;
        auto* marker = silverfish::native_stock_actor_reference::spawn(world,
            static_cast<U::AActor*>(grip.actor.Get()), host_grip_reference_height + reference);
        if (marker && silverfish::native_stock_actor_reference::publish(marker) &&
            grip_reference(marker, world, true) == reference) grip.marker = marker;
        else retire_marker(marker, world);
    }

    bool set_gravity(U::UObject* root, bool enabled)
    {
        engine::Call change{root, STR("/Script/Engine.PrimitiveComponent:SetEnableGravity"), 1, 1};
        if (!change.set_bool(STR("bGravityEnabled"), 0, enabled)) return false;
        change.invoke(root);
        return true;
    }

    void release_guest_host_grip()
    {
        const auto previous = std::exchange(guest_host_grip, {});
        auto* body = previous.root.Get();
        auto* actor = previous.actor.Get();
        if (previous.restore_gravity && live(actor) && live(body) &&
            object_field(actor, STR("RootComponent")) == body) set_gravity(body, true);
    }

    bool guest_holds_body(U::UObject* viewer, U::UObject* actor, U::UObject* root)
    {
        return object_field(viewer, STR("HeldObject")) == actor ||
            (root && object_field(object_field(viewer, STR("PhysicsHandle")), STR("GrabbedComponent")) == root);
    }

    void apply_guest_host_grip(U::UWorld* world, U::UObject* viewer)
    {
        auto* active = guest_host_grip.marker.Get();
        auto* candidate = pending_host_grip.Get();
        if (guest_host_grip.root.Get() && !grip_reference(active, world, false)) release_guest_host_grip();
        if (!candidate) return;
        const auto reference = grip_reference(candidate, world, false);
        if (!reference || reference < latest_guest_grip) return;
        auto* actor = object_field(candidate, STR("Owner"));
        auto* root = prop_root(actor, world, false);
        if (!root) root = silverfish::native_stock_prop_motion::carry_item_body(world, actor, false);
        const bool local_grip = guest_holds_body(viewer, actor, root);
        if (local_grip || (active == candidate && guest_host_grip.root.Get() != root)) release_guest_host_grip();
        if (!root || local_grip || !simulating(root)) return;
        if (guest_host_grip.marker.Get() == candidate) return;
        if (guest_host_grip.actor.Get() == actor && guest_host_grip.root.Get() == root)
        {
            // The new grab can arrive ahead of the previous marker's retirement.
            // Keep the body's original gravity setting across that handoff.
            guest_host_grip.marker = candidate;
            guest_host_grip.stationary_anchor.reset();
            latest_guest_grip = reference;
            return;
        }
        release_guest_host_grip();
        const auto gravity = engine::read_bool(root, STR("/Script/Engine.PrimitiveComponent:IsGravityEnabled"));
        if (!gravity) return;
        if (*gravity && !set_gravity(root, false)) return;
        guest_host_grip = {candidate, actor, root, *gravity};
        latest_guest_grip = reference;
        // Discard the fall accumulated before the stock owner reference arrived.
        // The actor channel continues to carry current movement while held.
        if (guest_host_grip.restore_gravity)
        {
            silverfish::physics_body::VelocityWriter velocity{root};
            if (velocity.qualified()) velocity.apply({}, {});
        }
    }

    bool guest_grip_check_due(Clock::time_point now)
    {
        return guest_host_grip.root.Get() && now >= guest_host_grip.next_check;
    }

    void steady_guest_host_grip(U::UWorld* world, U::UObject* viewer, Clock::time_point now)
    {
        auto& grip = guest_host_grip;
        grip.next_check = now + grip_check_period;
        auto* actor = U::Cast<U::AActor>(grip.actor.Get());
        auto* root = grip.root.Get();
        auto* marker = grip.marker.Get();
        if (!live(actor) || !live(root) || object_field(marker, STR("Owner")) != actor ||
            !grip_reference(marker, world, false) || object_field(actor, STR("RootComponent")) != root ||
            !silverfish::native_zone::visible_actor_level(actor, world) || guest_holds_body(viewer, actor, root))
        {
            release_guest_host_grip();
            return;
        }
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        auto pose = role && role->GetPropertyValueInContainer(actor) == 1 &&
            flag(actor, STR("bReplicateMovement")) == true ? read_replicated_pose(actor, false) : std::nullopt;
        if (!pose || !localize_replicated_position(actor, pose->position))
        {
            grip.stationary_anchor.reset();
            return;
        }
        const auto& [x, y, z] = pose->position;
        const auto& anchor = grip.stationary_anchor;
        if (!anchor || std::hypot(x - (*anchor)[0], y - (*anchor)[1], z - (*anchor)[2]) > grip_stationary_distance)
        {
            grip.stationary_anchor = pose->position;
            grip.stationary_since = now;
            return;
        }
        if (now - grip.stationary_since < grip_stationary_period) return;

        // Let stock replication follow a moving handle. A stationary handle
        // can leave residual motion in the observer's independent physics body.
        const auto position = actor->K2_GetActorLocation();
        if (std::hypot(x - position.X(), y - position.Y(), z - position.Z()) <= grip_correction_distance ||
            !simulating(root) || grip.actor.Get() != actor || grip.root.Get() != root) return;
        if (silverfish::native_actor_pose::set_location_rotation(actor, pose->position, pose->rotation) &&
            grip.actor.Get() == actor && grip.root.Get() == root)
        {
            silverfish::physics_body::VelocityWriter velocity{root};
            if (velocity.qualified()) velocity.apply({}, {});
        }
    }

    void publish_release(const Grip& grip, U::UWorld* world)
    {
        retire_marker(grip.marker.Get(), world);
        if (!grip.published) return;
        auto* actor = grip.actor.Get();
        auto* root = grip.root.Get();
        auto* pawn = grip.pawn.Get();
        auto* handle = grip.handle.Get();
        const bool uses_only_handle = root &&
            (silverfish::native_anomaly_fields::ordinary_flare_capsule(world, actor, true) == root ||
             silverfish::native_stock_prop_motion::carry_item_body(world, actor, true) == root);
        if (!root || rigid_root(actor, world) != root || !live(handle) || object_field(pawn, STR("PhysicsHandle")) != handle ||
            object_field(handle, STR("GrabbedComponent")) == root ||
            (!uses_only_handle && (flag(actor, STR("BeingHeld")) != false || object_field(actor, STR("Holding Actor")))) ||
            flag(actor, STR("bReplicates")) != true ||
            flag(actor, STR("bReplicateMovement")) != true) return;
        engine::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    void publish_stock_loot(U::UWorld* world)
    {
        if (loot_world.Get() != world)
        {
            loot_births.clear();
            loot_world.Reset();
            return;
        }
        for (std::size_t index = 0; index < loot_per_observation && !loot_births.empty(); ++index)
        {
            const auto retained = loot_births.front();
            loot_births.pop_front();
            auto* actor = retained.Get();
            if (!live(actor) || actor->HasAnyFlags(U::RF_WasLoaded) || !prop_root(actor, world)) continue;
            if ((flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true) ||
                publish_rigid_motion(actor))
                publish_reference(world, actor);
        }
    }
    bool unheld_replica(U::UObject* viewer, U::UObject* actor, U::UObject* root)
    {
        return root && guest_host_grip.actor.Get() != actor &&
            flag(actor, STR("BeingHeld")) == false && !object_field(actor, STR("Holding Actor")) &&
            object_field(viewer, STR("HeldObject")) != actor &&
            object_field(object_field(viewer, STR("PhysicsHandle")), STR("GrabbedComponent")) != root;
    }

    RigidPose body_pose(U::AActor* actor)
    {
        const auto point = actor->K2_GetActorLocation();
        const auto facing = actor->K2_GetActorRotation();
        return {{point.X(), point.Y(), point.Z()}, {facing.GetPitch(), facing.GetYaw(), facing.GetRoll()}};
    }

    bool stationary_body(U::UObject* body)
    {
        constexpr auto bone = sizeof(U::FName);
        engine::Call call{body, STR("/Script/Engine.PrimitiveComponent:GetPhysicsLinearVelocity"),
            2, bone + sizeof(RigidPoint)};
        auto* result = call.param<U::FStructProperty>(STR("ReturnValue"), bone, sizeof(RigidPoint), true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(vector_type) ||
            !call.param<U::FNameProperty>(STR("BoneName"), 0, bone)) return false;
        call.copy_at(0, U::FName{});
        call.invoke(body);
        RigidPoint current{};
        std::memcpy(current.data(), result->ContainerPtrToValuePtr<void>(call.data.data()), sizeof(current));
        return std::hypot(current[0], current[1], current[2]) <= .1;
    }

    bool displace_stationary_replica(U::AActor* actor, U::UObject* body, const RigidPoint& position,
                                     const RigidPoint& force, double seconds)
    {
        engine::Call mass{body, STR("/Script/Engine.PrimitiveComponent:GetMass"), 1, sizeof(float)};
        auto* result = mass.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!result) return false;
        mass.invoke(body);
        const auto kg = result->GetPropertyValueInContainer(mass.data.data());
        if (!std::isfinite(kg) || kg <= 0.f) return false;
        const auto magnitude = std::hypot(force[0], force[1], force[2]);
        if (!std::isfinite(magnitude) || magnitude <= 0. || !bounded(position)) return false;

        // Advance by at most one frame's impulse travel. Keep the sweep enabled
        // so the brief local prediction still respects solid geometry.
        const auto scale = std::min(std::min(seconds, 1. / 30.) / kg, 12. / magnitude);
        const U::FVector destination{position[0] + force[0] * scale, position[1] + force[1] * scale,
            position[2] + force[2] * scale};
        U::FHitResult obstruction{};
        return actor->K2_SetActorLocation(destination, true, obstruction, true);
    }

    RestingReplicaResult apply_resting_pose(U::UObject* actor, U::UObject* root, RigidPose pose, bool clear_motion)
    {
        const U::FWeakObjectPtr lifetime{actor}, body{root};
        auto& [position, rotation] = pose;
        if (!simulating(root) || lifetime.Get() != actor || body.Get() != root)
            return RestingReplicaResult::body_unavailable;
        if (!localize_replicated_position(actor, position)) return RestingReplicaResult::rebase_unavailable;
        if (lifetime.Get() != actor || body.Get() != root) return RestingReplicaResult::body_unavailable;

        auto* placed = static_cast<U::AActor*>(actor);
        const auto current = placed->K2_GetActorLocation();
        const auto facing = placed->K2_GetActorRotation();
        // The received position can be rounded to whole centimeters.
        const auto moved = std::hypot(position[0] - current.X(), position[1] - current.Y(), position[2] - current.Z()) > 2.;
        const auto turned = std::abs(std::remainder(rotation[0] - facing.GetPitch(), 360.)) > 1. ||
            std::abs(std::remainder(rotation[1] - facing.GetYaw(), 360.)) > 1. ||
            std::abs(std::remainder(rotation[2] - facing.GetRoll(), 360.)) > 1.;

        // The physics transform can wake the body after this game-thread call.
        // Request sleep on a subsequent observation of the aligned body.
        if (moved || turned)
            return silverfish::native_actor_pose::set_location_rotation(placed, position, rotation)
                ? RestingReplicaResult::pose_corrected : RestingReplicaResult::movement_failed;

        const auto awake = engine::read_bool(root, STR("/Script/Engine.PrimitiveComponent:IsAnyRigidBodyAwake"));
        if (awake != true)
            return awake.has_value() ? RestingReplicaResult::already_settled : RestingReplicaResult::sleep_unavailable;

        constexpr auto bone = sizeof(U::FName);
        engine::Call sleep{root, STR("/Script/Engine.PrimitiveComponent:PutRigidBodyToSleep"), 1, bone};
        if (!sleep.param<U::FNameProperty>(STR("BoneName"), 0, bone) || sleep.target->GetReturnProperty())
            return RestingReplicaResult::sleep_unavailable;
        // Try the engine's sleep request first. Clear residual motion only
        // if a later post-physics sample still finds the aligned body awake.
        if (clear_motion)
        {
            silverfish::physics_body::VelocityWriter velocity{root};
            if (!velocity.qualified()) return RestingReplicaResult::velocity_unavailable;
            if (!velocity.apply({}, {})) return RestingReplicaResult::body_unavailable;
        }
        if (lifetime.Get() != actor || body.Get() != root || object_field(actor, STR("RootComponent")) != root)
            return RestingReplicaResult::body_unavailable;
        sleep.copy_at(0, U::FName{});
        sleep.invoke(root);
        return RestingReplicaResult::sleep_requested;
    }

    void queue_guest_rest(const std::shared_ptr<GuestPlacedProp>& entry, std::optional<RigidPose> pose,
                          Clock::time_point now)
    {
        if (pose != entry->latest)
        {
            entry->latest = pose;
            entry->retries = 0;
            entry->clear_motion = false;
            entry->next_check = now;
        }
        auto& work = guest_rest_work;
        if (!pose || now < entry->next_check || work.count == work.bodies.size()) return;
        const auto pending = std::span{work.bodies.data(), work.count};
        if (std::ranges::find(pending, entry) == pending.end())
            work.bodies[work.count++] = entry;
    }
}

namespace silverfish::native_stock_prop_motion
{
    RestingReplicaResult settle_placed_replica(U::UWorld* world, U::UObject* viewer, U::UObject* actor, bool clear_motion)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || !live(viewer) || !live(actor) ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || flag(actor, STR("bReplicateMovement")) != true)
            return RestingReplicaResult::ineligible;
        auto* root = prop_root(actor, world, false);
        if (!unheld_replica(viewer, actor, root)) return RestingReplicaResult::ineligible;
        const auto pose = read_replicated_pose(actor, true);
        return pose ? apply_resting_pose(actor, root, *pose, clear_motion) : RestingReplicaResult::no_sleeping_pose;
    }

    void apply_prop_impulse(U::UObject* actor, U::UObject* body, const Point& position, const Point& force)
    {
        if (!live(actor) || !live(body) || body->GetOuterPrivate() != actor ||
            object_field(actor, STR("PropMesh")) != body) return;
        constexpr auto bone = 2 * sizeof(Point);
        engine::Call impulse{body, STR("/Script/Engine.PrimitiveComponent:AddImpulseAtLocation"),
            3, bone + sizeof(U::FName)};
        if (!impulse.structure(STR("Impulse"), 0, sizeof(Point), vector_type) ||
            !impulse.structure(STR("Location"), sizeof(Point), sizeof(Point), vector_type) ||
            !impulse.param<U::FNameProperty>(STR("BoneName"), bone, sizeof(U::FName)) ||
            impulse.target->GetReturnProperty()) return;
        impulse.copy_at(0, force);
        impulse.copy_at(sizeof(Point), position);
        impulse.copy_at(bone, U::FName{});
        impulse.invoke(body);
    }

    void predict_guest_prop_impact(U::UObject* viewer, U::UObject* actor, U::UObject* root,
        const Point& position, const Point& force)
    {
        if (!U::IsInGameThreadRaw()) return;
        auto* world = static_cast<U::UWorld*>(guest_placed.index.world.Get());
        if (!live(world) || guest_placed.viewer.Get() != viewer || !live(viewer) || !root ||
            prop_root(actor, world, false) != root || !unheld_replica(viewer, actor, root) ||
            guest_placed.impacts.size() >= guest_placed_per_observation) return;
        // Hold only the specific sleeping pose that predates the strike. A new
        // host pose can immediately take over, even while the hit is in flight.
        if (const auto pose = read_replicated_pose(actor, true))
        {
            auto& sleepers = guest_placed.impact_sleeps;
            const auto previous = std::ranges::find_if(sleepers, [actor](const auto& entry) {
                return entry.actor.Get() == actor;
            });
            if (previous == sleepers.end())
            {
                if (sleepers.size() < guest_placed_per_observation)
                    sleepers.push_back({actor, root, *pose, Clock::now() + guest_impact_window});
            }
            else if (previous->body.Get() == root && previous->pose == *pose)
                previous->until = Clock::now() + guest_impact_window;
        }
        guest_placed.impacts.push_back({actor, root, position, force});
    }

    bool guest_impacts_pending()
    {
        return !guest_placed.impacts.empty();
    }

    bool defer_guest_impact_sleep(U::UObject* actor, U::UFunction* notify)
    {
        auto& sleepers = guest_placed.impact_sleeps;
        const auto entry = std::ranges::find_if(sleepers, [actor](const auto& current) {
            return current.actor.Get() == actor;
        });
        if (entry == sleepers.end() || !live(actor) || notify != find<U::UFunction>(movement_notify)) return false;
        auto* world = static_cast<U::UWorld*>(guest_placed.index.world.Get());
        auto* viewer = guest_placed.viewer.Get();
        auto* root = entry->body.Get();
        auto* driver = guest_placed.index.driver.Get();
        auto* server = guest_placed.server.Get();
        if (Clock::now() < entry->until && live(world) && live(viewer) && root &&
            driver && server && object_field(world, STR("NetDriver")) == driver &&
            object_field(driver, STR("ServerConnection")) == server &&
            prop_root(actor, world, false) == root && unheld_replica(viewer, actor, root) &&
            read_replicated_pose(actor, true) == entry->pose)
        {
            entry->deferred = true;
            return true;
        }
        sleepers.erase(entry);
        return false;
    }

    void observe_ordinary_guest(const session::Snapshot& snapshot, std::string_view visit)
    {
        if (!U::IsInGameThreadRaw() || visit.empty() || !snapshot.world || !snapshot.driver ||
            !live(snapshot.server_connection) || snapshot.pawns.empty() || !live(snapshot.pawns.front().actor)) return;
        auto& index = guest_placed.index;
        if (index.world.Get() != snapshot.world || index.driver.Get() != snapshot.driver || index.scope != visit ||
            guest_placed.server.Get() != snapshot.server_connection)
        {
            clear_ordinary_guest();
            index.world = snapshot.world;
            index.driver = snapshot.driver;
            index.scope = visit;
            guest_placed.server = snapshot.server_connection;
            if (auto* type = find<U::UClass>(marker_type))
            {
                std::vector<U::AActor*> markers;
                U::UGameplayStatics::GetAllActorsOfClass(snapshot.world, type, markers);
                for (auto* marker : markers) note_guest_host_grip_marker(marker);
            }
        }
        guest_placed.viewer = snapshot.pawns.front().actor;
        apply_guest_host_grip(snapshot.world, snapshot.pawns.front().actor);
        const auto now = Clock::now();
        if (now >= index.next_levels)
        {
            index.next_levels = now + std::chrono::milliseconds{250};
            if (discover_authored_props(snapshot.world, index))
            {
                const auto departed = [&](U::UObject* object) {
                    auto* actor = static_cast<U::AActor*>(object);
                    return !live(actor) || std::ranges::none_of(index.levels, [&](const auto& level) {
                        return actor->GetLevel() == level.Get();
                    });
                };
                std::erase_if(guest_placed.bodies, [&](const auto& entry) {
                    return departed(entry->actor.Get());
                });
                std::erase_if(guest_placed.by_actor, [&](const auto& entry) {
                    const auto body = entry.second.lock();
                    auto* actor = body ? body->actor.Get() : nullptr;
                    return actor != entry.first || departed(actor);
                });
            }
        }
        const auto cutoff = Clock::now() + guest_placed_budget;
        for (std::size_t i = 0; i < guest_placed_per_observation && !index.pending.empty(); ++i)
        {
            const auto candidate = index.pending.front();
            index.pending.pop_front();
            // Loaded actors can gain their replica role after the host opens
            // their channels. Requalify the role and root before any correction.
            if (auto* actor = candidate.Get(); live(actor))
            {
                const auto found = guest_placed.by_actor.find(actor);
                const auto previous = found == guest_placed.by_actor.end() ? nullptr : found->second.lock();
                if (!previous || previous->actor.Get() != actor)
                {
                    auto entry = std::make_shared<GuestPlacedProp>(candidate);
                    guest_placed.by_actor.insert_or_assign(actor, entry);
                    guest_placed.bodies.push_back(std::move(entry));
                }
            }
            if (Clock::now() >= cutoff) break;
        }
        const auto count = std::min(guest_placed.bodies.size(), guest_placed_per_observation);
        for (std::size_t i = 0; i < count && Clock::now() < cutoff; ++i)
        {
            auto entry = std::move(guest_placed.bodies.front());
            guest_placed.bodies.pop_front();
            auto* actor = static_cast<U::AActor*>(entry->actor.Get());
            if (!live(actor)) continue;
            queue_guest_rest(entry,
                flag(actor, STR("bReplicateMovement")) == true ? read_replicated_pose(actor, true) : std::nullopt, now);
            guest_placed.bodies.push_back(std::move(entry));
        }
    }

    void note_guest_host_grip_marker(U::UObject* marker)
    {
        if (!U::IsInGameThreadRaw()) return;
        auto* world = static_cast<U::UWorld*>(guest_placed.index.world.Get());
        if (!live(world)) return;
        const auto reference = grip_reference(marker, world, false);
        if (reference && reference > latest_guest_grip &&
            reference > grip_reference(pending_host_grip.Get(), world, false)) pending_host_grip = marker;
    }

    void note_guest_prop_movement(U::UWorld* world, U::UObject* viewer, U::UObject* actor)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || !live(viewer) || !live(actor) ||
            guest_placed.index.world.Get() != world || guest_placed.viewer.Get() != viewer ||
            guest_rest_work.count == guest_rest_work.bodies.size()) return;
        const auto found = guest_placed.by_actor.find(actor);
        const auto entry = found == guest_placed.by_actor.end() ? nullptr : found->second.lock();
        // An actor address can be reused before the next level census.
        if (!entry || entry->actor.Get() != actor ||
            flag(actor, STR("bReplicateMovement")) != true) return;
        const auto pose = read_replicated_pose(actor, true);
        if (!pose) return;
        const auto now = Clock::now();
        // A new stock sleep notification can report the same quantized pose
        // after motion. Give it a check without waiting for the periodic scan.
        // If a correction is already retrying, keep its physics cadence.
        if (!entry->retries) entry->next_check = now;
        queue_guest_rest(entry, pose, now);
    }

    bool guest_rests_pending()
    {
        return guest_rest_work.count != 0 || guest_impacts_pending() || !guest_placed.impact_sleeps.empty() ||
            !guest_placed.impact_retries.empty() || guest_grip_check_due(Clock::now());
    }

    void settle_guest_after_physics(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !guest_rests_pending()) return;
        const auto work = std::exchange(guest_rest_work, {});
        const auto impacts = std::exchange(guest_placed.impacts, {});
        const auto retries = std::exchange(guest_placed.impact_retries, {});
        const auto& index = guest_placed.index;
        auto* viewer = static_cast<U::AActor*>(guest_placed.viewer.Get());
        auto* driver = index.driver.Get();
        if (!live(world) || index.world.Get() != world || !live(viewer) || viewer->GetWorld() != world ||
            !driver || object_field(world, STR("NetDriver")) != driver || !guest_placed.server.Get() ||
            object_field(driver, STR("ServerConnection")) != guest_placed.server.Get()) return;

        // The engine advances Chaos after the bridge captures the replicated
        // pose. Apply the bounded batch at the end of the frame, after those
        // physics updates and any changes in custody have been processed.
        const auto cutoff = Clock::now() + guest_placed_budget;
        const auto now = Clock::now();
        if (guest_grip_check_due(now)) steady_guest_host_grip(world, viewer, now);
        auto& sleepers = guest_placed.impact_sleeps;
        std::array<GuestPlacedProps::ImpactSleep, guest_placed_per_observation> expired;
        std::size_t expired_count = 0;
        std::erase_if(sleepers, [&](const auto& entry) {
            if (!entry.actor.Get() || !entry.body.Get()) return true;
            if (now < entry.until) return false;
            if (entry.deferred || entry.displaced) expired[expired_count++] = entry;
            return true;
        });
        for (const auto& entry : std::span{expired.data(), expired_count})
        {
            auto* actor = entry.actor.Get();
            auto* body = entry.body.Get();
            if (body && prop_root(actor, world, false) == body && unheld_replica(viewer, actor, body) &&
                read_replicated_pose(actor, true) == entry.pose)
            {
                if (entry.displaced) (void)apply_resting_pose(actor, body, entry.pose, true);
                engine::invoke_empty(actor, movement_notify);
            }
        }
        for (const auto& retry : retries)
        {
            auto* actor = U::Cast<U::AActor>(retry.hit.actor.Get());
            auto* body = retry.hit.body.Get();
            if (!body || prop_root(actor, world, false) != body || !unheld_replica(viewer, actor, body) ||
                read_replicated_pose(actor, true) != retry.host || body_pose(actor) != retry.local ||
                !simulating(body) || !stationary_body(body)) continue;
            const auto sleeping = std::ranges::find_if(sleepers, [&](const auto& entry) {
                return entry.actor.Get() == actor && entry.body.Get() == body && entry.pose == retry.host && now < entry.until;
            });
            if (sleeping == sleepers.end()) continue;
            // An acknowledged hit or a new host pose takes over through ordinary replication.
            if (!displace_stationary_replica(actor, body, retry.local.position, retry.hit.force,
                    std::chrono::duration<double>(now - retry.applied).count())) continue;
            const auto current = std::ranges::find_if(sleepers, [&](const auto& entry) {
                return entry.actor.Get() == actor && entry.body.Get() == body && entry.pose == retry.host;
            });
            if (current != sleepers.end()) current->displaced = true;
        }
        for (const auto& impact : impacts)
        {
            auto* actor = impact.actor.Get();
            auto* body = impact.body.Get();
            if (!body || prop_root(actor, world, false) != body || !unheld_replica(viewer, actor, body) ||
                !simulating(body)) continue;
            if (!actor->HasAnyFlags(U::RF_WasLoaded) && stationary_body(body))
            {
                // Some spawned replicas wake without integrating their impulse.
                // Check once after the next physics frame if the host pose is unchanged.
                if (const auto pose = read_replicated_pose(actor, true))
                    guest_placed.impact_retries.push_back({impact, *pose, body_pose(static_cast<U::AActor*>(actor)), now});
            }
            constexpr auto bone = sizeof(U::FName);
            engine::Call wake{body, STR("/Script/Engine.PrimitiveComponent:WakeRigidBody"), 1, bone};
            if (wake.param<U::FNameProperty>(STR("BoneName"), 0, bone) && !wake.target->GetReturnProperty())
            {
                wake.copy_at(0, U::FName{});
                wake.invoke(body);
            }
            if (impact.actor.Get() == actor && impact.body.Get() == body)
                apply_prop_impulse(actor, body, impact.position, impact.force);
        }
        for (std::size_t i = 0; i < work.count && Clock::now() < cutoff; ++i)
        {
            auto& entry = *work.bodies[i];
            auto* actor = entry.actor.Get();
            const auto prediction = std::ranges::find_if(sleepers, [actor](const auto& candidate) {
                return candidate.actor.Get() == actor;
            });
            if (prediction != sleepers.end() && entry.latest == prediction->pose)
            {
                entry.next_check = prediction->until;
                continue;
            }
            const auto result = settle_placed_replica(world, viewer, actor, entry.clear_motion);
            const bool pending = result == RestingReplicaResult::pose_corrected || result == RestingReplicaResult::sleep_requested;
            // Keep the fallback armed while this host pose still needs a
            // correction or a later retry.
            entry.clear_motion = pending && (entry.clear_motion || result == RestingReplicaResult::sleep_requested);
            if (pending && entry.retries < resting_pose_retries)
            {
                ++entry.retries;
                entry.next_check = Clock::now() + resting_pose_retry_period;
            }
            else
            {
                entry.retries = 0;
                entry.next_check = Clock::now() + settled_pose_check_period;
            }
        }
    }

    void clear_ordinary_guest()
    {
        if (!U::IsInGameThreadRaw()) return;
        release_guest_host_grip();
        pending_host_grip.Reset();
        latest_guest_grip = 0;
        guest_rest_work = {};
        guest_placed = {};
    }

    U::UObject* carry_item_body(U::UWorld* world, U::UObject* actor, bool host)
    {
        if (!U::IsInGameThreadRaw() || !live(world) || !live(actor) || flag(actor, STR("bActorIsBeingDestroyed")) != false ||
            flag(actor, STR("Physics")) != true) return nullptr;
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        auto* base = find<U::UClass>(item_type);
        if (!role || !base || !actor->IsA(base)) return nullptr;
        const int net_role = role->GetPropertyValueInContainer(actor);
        const bool placed = actor->HasAnyFlags(U::RF_WasLoaded);
        // A guest's loaded level instance may be local until the host first publishes it.
        if ((host ? net_role != 3 : net_role != 1 && !(placed && (net_role == 0 || net_role == 3))) ||
            (placed && flag(actor, STR("bNetLoadOnClient")) != true) ||
            !native_zone::visible_actor_level(static_cast<U::AActor*>(actor), world)) return nullptr;
        auto* box = object_field(actor, STR("Box"));
        return exact(box, STR("/Script/Engine.BoxComponent")) && box->GetOuterPrivate() == actor &&
            object_field(actor, STR("RootComponent")) == box && engine::owner(box) == actor ? box : nullptr;
    }

    U::UObject* authored_item_body(U::UWorld* world, U::UObject* actor, bool host)
    {
        return live(actor) && actor->HasAnyFlags(U::RF_WasLoaded) ? carry_item_body(world, actor, host) : nullptr;
    }

    U::UObject* runtime_body(U::UWorld* world, U::UObject* actor, bool host)
    {
        return U::IsInGameThreadRaw() && live(actor) && !actor->HasAnyFlags(U::RF_WasLoaded) &&
            (!host || flag(actor, STR("bReplicates")) == true) && flag(actor, STR("bReplicateMovement")) == true
            ? prop_root(actor, world, host) : nullptr;
    }

    U::UObject* projectile_body(U::UWorld* world, U::UObject* actor, bool host)
    {
        if (!U::IsInGameThreadRaw() || !live(actor) || flag(actor, STR("BeingHeld")) != false ||
            object_field(actor, STR("Holding Actor"))) return nullptr;
        const bool placed = actor->HasAnyFlags(U::RF_WasLoaded);
        if (placed && flag(actor, STR("bNetLoadOnClient")) != true) return nullptr;
        auto* body = placed ? prop_root(actor, world, host) : runtime_body(world, actor, host);
        return body && object_field(actor, STR("PropMesh")) == body ? body : nullptr;
    }

    std::pair<unsigned, U::AActor*> find_guest_runtime(U::UWorld* world, U::UObject* connection,
        U::UObject* actor, unsigned wanted, U::UObject** matched_marker = nullptr,
        double height = runtime_reference_height)
    {
        auto* driver = object_field(world, STR("NetDriver"));
        if (!live(connection) || !live(driver) ||
            object_field(driver, STR("ServerConnection")) != connection ||
            object_field(connection, STR("Driver")) != driver) return {};
        auto* channels = member<U::FArrayProperty>(connection, STR("OpenChannels"));
        auto* channel = channels ? U::CastField<U::FObjectProperty>(channels->GetInner()) : nullptr;
        auto* channel_class = find<U::UClass>(STR("/Script/Engine.Channel"));
        auto* actor_channel = find<U::UClass>(STR("/Script/Engine.ActorChannel"));
        auto* type = find<U::UClass>(marker_type);
        if (!type || !actor_channel || !channel_class || !channel || channel->GetArrayDim() != 1 ||
            channel->GetPropertyClass().Get() != channel_class) return {};
        U::FScriptArrayHelper rows(channels, channels->ContainerPtrToValuePtr<void>(connection));
        if (rows.Num() < 0 || rows.Num() > 8192) return {};
        std::pair<unsigned, U::AActor*> match{};
        U::UObject* matched{};
        for (int index = 0; index < rows.Num(); ++index)
        {
            auto* entry = channel->GetObjectPropertyValue(rows.GetRawPtr(index));
            if (!live(entry) || entry->GetClassPrivate() != actor_channel ||
                object_field(entry, STR("Connection")) != connection) continue;
            auto* marker = object_field(entry, STR("Actor"));
            if (!live(marker) || marker->GetClassPrivate() != type) continue;
            auto* owner = actor ? actor : object_field(marker, STR("Owner"));
            const auto reference = marker_reference(marker, type, world, owner, false, height);
            if (!reference || (wanted && wanted != reference)) continue;
            if (match.first && (match.first != reference || match.second != owner || (matched_marker && matched != marker))) return {};
            match = {reference, U::Cast<U::AActor>(owner)};
            matched = marker;
        }
        if (matched_marker) *matched_marker = matched;
        return match;
    }

    unsigned guest_runtime_reference(U::UWorld* world, U::UObject* connection, U::UObject* actor)
    {
        return runtime_body(world, actor, false) ? find_guest_runtime(world, connection, actor, 0).first : 0;
    }

    unsigned guest_stock_drop_reference(U::UWorld* world, U::UObject* connection, U::UObject* actor)
    {
        if (!carry_item_body(world, actor, false) || actor->HasAnyFlags(U::RF_WasLoaded) ||
            flag(actor, STR("bReplicateMovement")) != true) return 0;
        return find_guest_runtime(world, connection, actor, 0, nullptr, stock_drop_reference_height).first;
    }

    U::AActor* resolve_guest_stock_drop_body(U::UWorld* world, U::UObject* connection, unsigned reference)
    {
        if (!U::IsInGameThreadRaw() || !reference || reference > reference_limit) return nullptr;
        auto [id, actor] = find_guest_runtime(world, connection, nullptr, reference, nullptr, stock_drop_reference_height);
        return id == reference && carry_item_body(world, actor, false) &&
            !actor->HasAnyFlags(U::RF_WasLoaded) && flag(actor, STR("bReplicateMovement")) == true ? actor : nullptr;
    }

    U::AActor* resolve_stock_drop_body(U::UWorld* world, std::string_view scope, unsigned reference)
    {
        if (!U::IsInGameThreadRaw() || !reference || references.scope != scope || !reference_scope(world)) return nullptr;
        const auto found = references.entries.find(reference);
        if (found == references.entries.end() || found->second.height != stock_drop_reference_height) return nullptr;
        auto* actor = found->second.actor.Get();
        return carry_item_body(world, actor, true) && !actor->HasAnyFlags(U::RF_WasLoaded) &&
            flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true &&
            marker_reference(found->second.marker.Get(), find<U::UClass>(marker_type), world, actor, true,
                             stock_drop_reference_height) == reference ? static_cast<U::AActor*>(actor) : nullptr;
    }

    bool publish_runtime_effect_phase(U::UWorld* world, U::UObject* actor, RuntimeEffectPhase phase)
    {
        if (!reference_scope(world) || !runtime_body(world, actor, true)) return false;
        const auto entry = std::ranges::find_if(references.entries, [actor](const auto& item) {
            return item.second.actor.Get() == actor;
        });
        if (entry == references.entries.end()) return false;
        auto* marker = U::Cast<U::AActor>(entry->second.marker.Get());
        if (marker_reference(marker, find<U::UClass>(marker_type), world, actor, true) != entry->first) return false;
        const auto point = marker->K2_GetActorLocation();
        // The marker's Z coordinate retains its runtime reference. Replicated yaw
        // carries the phase even when a guest first opens the actor channel late.
        const double yaw = static_cast<int>(phase) * 45.;
        if (!silverfish::native_actor_pose::set_location_rotation(marker, {point.X(), point.Y(), point.Z()}, {0., yaw, 0.}))
            return false;
        engine::invoke_empty(marker, STR("/Script/Engine.Actor:ForceNetUpdate"));
        return true;
    }

    std::optional<RuntimeEffectPhase> guest_runtime_effect_phase(U::UWorld* world, U::UObject* connection,
        U::UObject* actor, U::FWeakObjectPtr& cached)
    {
        if (!runtime_body(world, actor, false)) return {};
        auto* driver = object_field(world, STR("NetDriver"));
        if (!live(connection) || object_field(driver, STR("ServerConnection")) != connection ||
            object_field(connection, STR("Driver")) != driver) return {};
        auto* marker = cached.Get();
        if (!marker_reference(marker, find<U::UClass>(marker_type), world, actor, false))
        {
            marker = nullptr;
            if (!find_guest_runtime(world, connection, actor, 0, &marker).first) return {};
            cached = marker;
        }
        const auto rotation = static_cast<U::AActor*>(marker)->K2_GetActorRotation();
        for (const auto phase : {RuntimeEffectPhase::active, RuntimeEffectPhase::stopping,
                                RuntimeEffectPhase::spent, RuntimeEffectPhase::landed,
                                RuntimeEffectPhase::flare_fading, RuntimeEffectPhase::flare_landed_fading})
            if (std::abs(std::remainder(rotation.GetYaw() - static_cast<int>(phase) * 45., 360.)) < .25)
                return phase;
        return {};
    }

    U::AActor* resolve_guest_runtime_reference(U::UWorld* world, U::UObject* connection, unsigned reference)
    {
        if (!U::IsInGameThreadRaw() || !reference || reference > reference_limit) return nullptr;
        auto [id, actor] = find_guest_runtime(world, connection, nullptr, reference);
        return id == reference && runtime_body(world, actor, false) ? actor : nullptr;
    }

    U::AActor* resolve_runtime_reference(U::UWorld* world, std::string_view scope, unsigned reference)
    {
        if (!U::IsInGameThreadRaw() || !reference || references.scope != scope || !reference_scope(world)) return nullptr;
        const auto found = references.entries.find(reference);
        if (found == references.entries.end()) return nullptr;
        auto* actor = found->second.actor.Get();
        return runtime_body(world, actor, true) &&
            marker_reference(found->second.marker.Get(), find<U::UClass>(marker_type), world, actor, true) == reference
            ? static_cast<U::AActor*>(actor) : nullptr;
    }

    U::UObject* corpse_mesh(U::UObject* actor, U::UWorld* world)
    {
        return flag(actor, STR("Alive")) == false ? skeletal_npc_mesh(actor, world) : nullptr;
    }

    std::optional<Point> corpse_bone_location(U::UObject* mesh, const U::FName& bone)
    {
        using Ref = engine::Call;
        if (bone.IsNone()) return {};
        Ref query{mesh, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, sizeof(U::FName) + 1};
        auto* result = query.param<U::FBoolProperty>(STR("ReturnValue"), sizeof(U::FName), 1, true);
        if (!result || !query.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName))) return {};
        query.copy_at(0, bone);
        query.invoke(mesh);
        if (!result->GetPropertyValueInContainer(query.data.data())) return {};
        Ref location{mesh, STR("/Script/Engine.SceneComponent:GetSocketLocation"), 2, sizeof(U::FName) + sizeof(Point)};
        auto* value = location.param<U::FStructProperty>(STR("ReturnValue"), sizeof(U::FName), sizeof(Point), true);
        if (!value || value->GetStruct().Get() != find<U::UScriptStruct>(vector_type) ||
            !location.param<U::FNameProperty>(STR("InSocketName"), 0, sizeof(U::FName))) return {};
        location.copy_at(0, bone);
        location.invoke(mesh);
        Point position{};
        std::memcpy(position.data(), location.data.data() + sizeof(U::FName), sizeof(position));
        return bounded(position) ? std::optional{position} : std::nullopt;
    }

    std::optional<CorpseAnchor> corpse_anchor(U::UObject* mesh, int preferred, int& scan)
    {
        const auto anchor = [mesh](int index) -> std::optional<CorpseAnchor> {
            if (index < 0 || index >= anchor_limit) return {};
            const auto name = corpse_bone_name(mesh, index);
            const auto point = name ? corpse_bone_location(mesh, *name) : std::nullopt;
            return point ? std::optional{CorpseAnchor{index, *point}} : std::nullopt;
        };
        if (auto sampled = anchor(preferred)) return sampled;
        if (auto sampled = anchor(corpse_bone_index(mesh, U::FName{STR("pelvis"), U::FNAME_Find}))) return sampled;
        engine::Call count{mesh, STR("/Script/Engine.SkinnedMeshComponent:GetNumBones"), 1, sizeof(int)};
        auto* result = count.param<U::FIntProperty>(STR("ReturnValue"), 0, sizeof(int), true);
        if (!result) return {};
        count.invoke(mesh);
        const auto bones = std::min(anchor_limit, result->GetPropertyValueInContainer(count.data.data()));
        if (bones <= 0) return {};
        const auto first = scan % bones;
        const auto count_this_tick = std::min(bones, 12);
        scan = (first + count_this_tick) % bones;
        for (int index = 0; index < count_this_tick; ++index)
            if (auto sampled = anchor((first + index) % bones)) return sampled;
        return {};
    }

    bool present_corpse_anchor(U::UObject* actor, U::UWorld* world, U::UObject* viewer, const CorpseAnchor& anchor)
    {
        auto* mesh = skeletal_npc_mesh(actor, world);
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        if (!mesh || !role || role->GetPropertyValueInContainer(actor) != 1 || !bounded(anchor.position)) return false;
        if (flag(actor, STR("Alive")) != false || !any_simulating(mesh))
        {
            if (!activate_corpse(actor, mesh)) return false;
        }
        else disable_corpse_capsule(actor);
        disable_corpse_barter(actor, world);
        if (object_field(viewer, STR("HeldObject")) == actor &&
            object_field(object_field(viewer, STR("PhysicsHandle")), STR("GrabbedComponent")) == mesh) return true;
        const auto name = corpse_bone_name(mesh, anchor.bone);
        const auto current = name ? corpse_bone_location(mesh, *name) : std::nullopt;
        if (!current) return false;
        Point offset{};
        for (std::size_t index = 0; index < offset.size(); ++index)
            offset[index] = anchor.position[index] - (*current)[index];
        if (std::hypot(offset[0], offset[1]) <= 15. && std::abs(offset[2]) <= 35.) return true;
        const auto gap = std::hypot(offset[0], offset[1], offset[2]);
        const auto factor = gap > 450. ? 1. : 0.55;
        for (auto& axis : offset) axis *= factor;
        return offset_corpse_mesh(mesh, offset);
    }

    void observe_stock_loot_birth(U::UWorld* world, U::UObject* actor)
    {
        if (!U::IsInGameThreadRaw() || !native_host_resume::ordinary_active() || !live(world) || !live(actor) ||
            actor->HasAnyFlags(U::RF_WasLoaded)) return;
        if (loot_world.Get() != world)
        {
            loot_births.clear();
            loot_world = world;
        }
        if (loot_births.size() < max_queued_loot && !std::ranges::any_of(loot_births, [actor](const auto& entry) {
                return entry.Get() == actor;
            })) loot_births.emplace_back(actor);
    }

    bool eligible_loot_body(U::UWorld* world, U::UObject* actor)
    {
        return U::IsInGameThreadRaw() && live(world) && live(actor) &&
            !actor->HasAnyFlags(U::RF_WasLoaded) && prop_root(actor, world);
    }

    bool can_publish_adopted_loot(U::UWorld* world, std::string_view scope)
    {
        return U::IsInGameThreadRaw() && !scope.empty() && references.scope == scope && reference_scope(world) &&
            references.entries.size() < runtime_capacity && reference_serial < reference_limit;
    }

    unsigned publish_runtime_prop(U::UWorld* world, U::UObject* actor, std::string_view scope)
    {
        if (can_publish_adopted_loot(world, scope) && eligible_loot_body(world, actor) &&
            ((flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true) ||
             publish_rigid_motion(actor))) return publish_reference(world, actor);
        return 0;
    }

    unsigned publish_stock_drop_body(U::UWorld* world, U::AActor* actor, std::string_view scope)
    {
        if (!can_publish_adopted_loot(world, scope) || !carry_item_body(world, actor, true) ||
            actor->HasAnyFlags(U::RF_WasLoaded)) return 0;
        const auto reference = publish_reference(world, actor, stock_drop_reference_height);
        if (!reference || publish_rigid_motion(actor)) return reference;
        const auto found = references.entries.find(reference);
        retire_marker(found->second.marker.Get(), world);
        references.entries.erase(found);
        return 0;
    }

    bool registered_stock_drop_body(U::UWorld* world, U::UObject* actor)
    {
        return U::IsInGameThreadRaw() && live(actor) && references.world.Get() == world &&
            std::ranges::any_of(references.entries, [actor](const auto& item) {
                return item.second.height == stock_drop_reference_height && item.second.actor.Get() == actor;
            });
    }

    bool publish_adopted_loot(U::UWorld* world, U::UObject* actor, std::string_view scope)
    {
        return publish_runtime_prop(world, actor, scope) != 0;
    }

    bool ordinary_host_holds_item(U::UWorld* world, U::UObject* actor, U::UObject* save)
    {
        if (!U::IsInGameThreadRaw() || !held || held->world.Get() != world || held->actor.Get() != actor ||
            held->save.Get() != save || native_save_scope::selected_id() != held->scope) return false;
        auto* box = carry_item_body(world, actor, true);
        auto* pawn = held->pawn.Get();
        auto* handle = held->handle.Get();
        return box && box == held->root.Get() && live(pawn) && object_field(pawn, STR("Save")) == save &&
            live(handle) && object_field(pawn, STR("PhysicsHandle")) == handle &&
            object_field(pawn, STR("HeldObject")) == actor && object_field(handle, STR("GrabbedComponent")) == box;
    }

    void observe_ordinary_host(const session_observation::Snapshot& snapshot, std::string_view scope)
    {
        if (!U::IsInGameThreadRaw()) return;
        if (scope.empty() || !native_host_resume::ordinary_active() || !snapshot.world || !snapshot.driver ||
            snapshot.server_connection || snapshot.pawns.empty())
        {
            clear_ordinary_host();
            return;
        }

        const auto& local = snapshot.pawns.front();
        auto* actor = object_field(local.actor, STR("HeldObject"));
        const auto now = Clock::now();
        if (authored.world.Get() != snapshot.world || authored.driver.Get() != snapshot.driver || authored.scope != scope)
            authored = {};
        const bool discover_due = snapshot.clients > 0 && now >= authored.next_levels;
        const bool authored_work = discover_due || (snapshot.clients > 0 && !authored.pending.empty());
        const bool prune_due = !references.entries.empty() &&
            (now >= references.next_prune || references.world.Get() != snapshot.world || references.scope != scope);
        if (!actor && !held && loot_births.empty() && !prune_due && !authored_work) return;
        bool same_seat = held && held->matches(snapshot, local, scope);
        if (same_seat && actor && held->actor.Get() == actor && loot_births.empty() && !prune_due && !authored_work) return;
        if (!admitted_host(snapshot, local, scope))
        {
            if (held) retire_marker(held->marker.Get(), snapshot.world);
            held.reset();
            return;
        }
        if (!reference_scope(snapshot.world) || references.scope != scope)
        {
            if (held) retire_marker(held->marker.Get(), static_cast<U::UWorld*>(held->world.Get()));
            held.reset();
            same_seat = false;
            clear_references();
            references.world = snapshot.world;
            references.driver = snapshot.driver;
            references.scope = scope;
        }
        if (reference_serial_world.Get() != snapshot.world)
        {
            reference_serial_world = snapshot.world;
            reference_serial = 0;
        }
        if (!references.entries.empty() && now >= references.next_prune)
        {
            references.next_prune = now + std::chrono::seconds{1};
            std::erase_if(references.entries, [&](const auto& entry) {
                if (live(entry.second.actor.Get()) && live(entry.second.marker.Get())) return false;
                retire_marker(entry.second.marker.Get(), snapshot.world);
                return true;
            });
        }
        if (!loot_births.empty()) publish_stock_loot(snapshot.world);
        if (discover_due)
        {
            authored.world = snapshot.world;
            authored.driver = snapshot.driver;
            authored.scope = scope;
            authored.next_levels = now + std::chrono::milliseconds{250};
            discover_authored_props(snapshot.world, authored);
        }
        if (authored_work) publish_authored_props(snapshot.world, actor);
        if (same_seat && actor && held->actor.Get() == actor) return;
        if (same_seat) publish_release(*held, snapshot.world);
        else if (held) retire_marker(held->marker.Get(), static_cast<U::UWorld*>(held->world.Get()));
        held.reset();
        if (!actor || flag(local.actor, STR("Dead")) != false || flag(snapshot.controller, STR("Loading")) != false) return;

        auto* root = rigid_root(actor, snapshot.world);
        auto* handle = object_field(local.actor, STR("PhysicsHandle"));
        const bool uses_only_handle = root &&
            (silverfish::native_anomaly_fields::ordinary_flare_capsule(snapshot.world, actor, true) == root ||
             carry_item_body(snapshot.world, actor, true) == root);
        if (!root || !exact(handle, STR("/Script/Engine.PhysicsHandleComponent")) || handle->GetOuterPrivate() != local.actor ||
            object_field(handle, STR("GrabbedComponent")) != root ||
            (!uses_only_handle && (flag(actor, STR("BeingHeld")) != true || object_field(actor, STR("Holding Actor")) != local.actor)) ||
            !simulating(root)) return;
        held.emplace(Grip{snapshot.world, snapshot.driver, snapshot.controller, local.actor, local.save,
            actor, root, handle, {}, std::string{scope}, publish_rigid_motion(actor)});
        publish_host_grip(*held, snapshot.world);
    }

    void clear_ordinary_host()
    {
        if (!U::IsInGameThreadRaw()) return;
        if (held) retire_marker(held->marker.Get(), static_cast<U::UWorld*>(held->world.Get()));
        held.reset();
        authored = {};
        loot_births.clear();
        loot_world.Reset();
        clear_references();
    }
}
