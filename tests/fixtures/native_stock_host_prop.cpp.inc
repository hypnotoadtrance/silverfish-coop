// Included after the private stock merchant and melee fixtures.
#include "guest_melee.hpp"
#include "guest_drop_projection.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"

namespace
{
    constexpr std::string_view host_prop_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr auto host_prop_path = STR("/Game/Classes/Maps/Maps_OverWorld/"
        "CrossRoads_P.CrossRoads_P:PersistentLevel.Prop_TypeWriter_C_3");
    constexpr auto host_prop_base = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto host_prop_handle = STR("/Script/Engine.PhysicsHandleComponent");
    constexpr auto host_prop_mesh = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto host_prop_location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
    constexpr unsigned stock_host_prop_impulse_action = 189;
    constexpr FixtureVector host_prop_authored_site{-5115., -4817., 747.};

    bool stock_host_prop_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_HOST_PROP_PROOF");
    }

    struct HostPropWitness
    {
        U::FWeakObjectPtr world, holder, actor, grip;
        U::FVector location;
        U::FRotator facing;
        FixtureVector control{};
        melee_fixture::StockCameraPose camera_pose;
    };
    HostPropWitness host_prop_witness;

    std::optional<U::UObject*> stock_host_prop_gripped(U::UObject* handle)
    {
        melee_calls::Call get{handle, STR("/Script/Engine.PhysicsHandleComponent:GetGrabbedComponent"), 1, sizeof(void*)};
        if (!get.param<U::FObjectProperty>(STR("ReturnValue"), 0, sizeof(void*), true)) return {};
        get.invoke(handle);
        return get.output(0);
    }

    bool stock_host_prop_grab(U::UObject* pawn, bool dropping, bool pickup_items = true, bool toss = false)
    {
        auto* grab = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Grab_Release_Object"));
        auto* drop = field<U::FBoolProperty>(grab, STR("Drop"));
        auto* throwing = field<U::FBoolProperty>(grab, STR("Throw"));
        auto* pickup = field<U::FBoolProperty>(grab, STR("PickUp_Items"));
        const auto parameter = [](U::FBoolProperty* value, int offset) {
            return value && value->GetOffset_Internal() == offset && value->HasAnyPropertyFlags(U::CPF_Parm) &&
                !value->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
        };
        if (!grab || grab->GetOuterPrivate() != pawn->GetClassPrivate() || grab->GetNumParms() != 3 ||
            grab->GetReturnProperty() || grab->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            grab->GetParmsSize() < 3 || grab->GetParmsSize() > 4 || !parameter(throwing, 0) ||
            !parameter(drop, 1) || !parameter(pickup, 2)) return false;
        std::array<std::byte, 4> arguments{};
        throwing->SetPropertyValueInContainer(arguments.data(), toss);
        drop->SetPropertyValueInContainer(arguments.data(), dropping);
        pickup->SetPropertyValueInContainer(arguments.data(), !dropping && pickup_items);
        pawn->ProcessEvent(grab, arguments.data());
        return true;
    }

    HostPropWitness stock_corpse_grip;

    std::string stock_npc_corpse_drag(const Seat& seat, U::AActor* actor, bool release)
    {
        namespace motion = silverfish::native_stock_prop_motion;
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* camera = object_field(pawn, STR("Camera"));
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        auto* mesh = motion::corpse_mesh(actor, world);
        if (!mesh || !stock_actor(pawn, world, 3) || !bool_field(pawn, STR("Dead"), false) ||
            !exact(camera, STR("/Script/Engine.CameraComponent")) || camera->GetOuterPrivate() != pawn ||
            !exact(handle, host_prop_handle) || handle->GetOuterPrivate() != pawn ||
            object_field(pawn, STR("Controller")) != controller ||
            ObjectArray(controller, STR("MenuStack")).size() != 0)
            return "stock_npc_corpse_grip_unavailable";

        auto& witness = stock_corpse_grip;
        const auto restore = [&](const HostPropWitness& saved, bool camera_changed) {
            const bool moved = pawn->K2_TeleportTo(saved.location, saved.facing);
            if (moved) melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
            const bool controlled = stock_melee_control(controller, saved.control);
            const bool viewed = !camera_changed || melee_fixture::restore_stock_camera_pose(camera, saved.camera_pose);
            return moved && controlled && viewed;
        };
        if (release)
        {
            if (witness.world.Get() != world || witness.holder.Get() != pawn || witness.actor.Get() != actor ||
                witness.grip.Get() != handle || object_field(pawn, STR("HeldObject")) != actor ||
                stock_host_prop_gripped(handle) != mesh)
                return "stock_npc_corpse_grip_lost";
            if (!stock_host_prop_grab(pawn, true) || object_field(pawn, STR("HeldObject")) ||
                stock_host_prop_gripped(handle) != static_cast<U::UObject*>(nullptr))
                return "stock_npc_corpse_release_unverified";
            return restore(std::exchange(witness, {}), true) ?
                "stock-npc-corpse-released" : "stock_npc_corpse_release_restore_failed";
        }

        const auto original = stock_melee_control_rotation(controller);
        auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        auto* distance = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        auto* hit_bone = field<U::FNameProperty>(pawn, STR("Hit Bone Name"));
        const auto reach = range ? range->GetPropertyValueInContainer(pawn) : 0.;
        if (witness.world.Get() == world || !original || !distance || !hit_bone ||
            !std::isfinite(reach) || reach <= 0. || reach > 1000. ||
            object_field(pawn, STR("HeldObject")) || stock_host_prop_gripped(handle) != static_cast<U::UObject*>(nullptr))
            return "stock_npc_corpse_grip_not_ready";

        int scan{};
        const auto anchor = motion::corpse_anchor(mesh, -1, scan);
        if (!anchor) return "stock_npc_corpse_waiting_ragdoll";
        HostPropWitness saved{world, pawn, actor, handle, pawn->K2_GetActorLocation(), pawn->K2_GetActorRotation(),
            *original, {}};
        std::size_t next{};
        std::string attempts;
        constexpr double degrees = 180. / std::numbers::pi;
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            // A tall trace can hit a roof or an upper floor instead of the surface under the corpse.
            if (!stock_merchant_approach(seat, pawn, actor, anchor->position, attempt != 0, next, 85.))
            {
                attempts += " no_approach";
                break;
            }
            const auto eye = zone_fixture_vector(camera, host_prop_location);
            if (!eye)
            {
                attempts += " no_camera_origin";
                break;
            }
            const auto& [x, y, z] = anchor->position;
            const auto dx = x - (*eye)[0], dy = y - (*eye)[1], dz = z - (*eye)[2];
            const auto yaw = std::atan2(dy, dx) * degrees;
            const FixtureVector aim{std::atan2(dz, std::hypot(dx, dy)) * degrees, yaw, 0.};
            auto facing = saved.facing;
            facing.SetPitch(0.);
            facing.SetYaw(yaw);
            facing.SetRoll(0.);
            if (!pawn->K2_SetActorRotation(facing, false) || !stock_melee_control(controller, aim) ||
                !melee_fixture::apply_stock_camera_pose(camera, controller,
                    melee_fixture::StockCameraPose{aim, {}}, saved.camera_pose))
            {
                attempts += " no_stock_aim";
                break;
            }
            const bool focused = stock_melee_focus(pawn, actor);
            const auto hit_distance = distance->GetPropertyValueInContainer(pawn);
            if (focused && hit_distance > 0. && hit_distance < reach &&
                motion::corpse_bone_location(mesh, hit_bone->GetPropertyValueInContainer(pawn)) &&
                stock_host_prop_grab(pawn, false, false) && object_field(pawn, STR("HeldObject")) == actor &&
                stock_host_prop_gripped(handle) == mesh)
            {
                const FixtureVector turn{12., std::remainder(yaw + 75., 360.), 0.};
                melee_fixture::StockCameraPose previous;
                if (stock_melee_control(controller, turn) &&
                    melee_fixture::apply_stock_camera_pose(camera, controller,
                        melee_fixture::StockCameraPose{turn, {}}, previous))
                {
                    witness = saved;
                    return "stock-npc-corpse-grabbed";
                }
                attempts += " carry_view";
            }
            attempts += std::format(" focus={}/distance={:.1f}", focused, hit_distance);
            if (object_field(pawn, STR("HeldObject")) == actor) (void)stock_host_prop_grab(pawn, true);
            if (!melee_fixture::restore_stock_camera_pose(camera, saved.camera_pose))
                return "stock_npc_corpse_grip_restore_failed";
            saved.camera_pose = {};
        }
        const bool restored = restore(saved, false);
        return std::string{restored ? "stock_npc_corpse_grip_unverified" : "stock_npc_corpse_grip_restore_failed"} + attempts;
    }

    std::optional<FixtureVector> stock_host_prop_angles(U::UObject* component)
    {
        melee_calls::Call get{component, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), 1, sizeof(FixtureVector)};
        auto* output = get.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(FixtureVector), true);
        if (!output || output->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator"))) return {};
        get.invoke(component);
        FixtureVector angles{};
        std::memcpy(angles.data(), get.data.data(), sizeof(angles));
        for (const auto angle : angles)
            if (!std::isfinite(angle) || std::abs(angle) > 3600.) return {};
        return angles;
    }

    bool stock_host_prop_impulse(U::UObject* mesh)
    {
        constexpr auto bone = sizeof(FixtureVector);
        constexpr auto change = bone + sizeof(U::FName);
        melee_calls::Call play{mesh, STR("/Script/Engine.PrimitiveComponent:AddImpulse"), 3, change + 1};
        auto* bone_name = play.param<U::FNameProperty>(STR("BoneName"), bone, sizeof(U::FName));
        if (!bone_name || play.target->GetReturnProperty() ||
            !play.structure(STR("Impulse"), 0, bone, STR("/Script/CoreUObject.Vector")) ||
            !play.set_bool(STR("bVelChange"), change, true)) return false;
        // Nudge toward the open side of the table so the same prop remains usable for the carry checks.
        play.copy_at(0, FixtureVector{0., -145., 185.});
        play.copy_at(bone, U::FName{});
        play.invoke(mesh);
        return true;
    }

    std::string stock_host_prop_network_pose(U::AActor* actor, U::UObject* mesh)
    {
        auto* movement = field<U::FStructProperty>(actor, STR("ReplicatedMovement"));
        auto* type = movement ? movement->GetStruct().Get() : nullptr;
        if (!type || type != find<U::UScriptStruct>(STR("/Script/Engine.RepMovement"))) return {};
        auto* location = U::CastField<U::FStructProperty>(type->GetPropertyByNameInChain(STR("Location")));
        auto* rotation = U::CastField<U::FStructProperty>(type->GetPropertyByNameInChain(STR("Rotation")));
        auto* sleeping = U::CastField<U::FBoolProperty>(type->GetPropertyByNameInChain(STR("bSimulatedPhysicSleep")));
        auto* physical = U::CastField<U::FBoolProperty>(type->GetPropertyByNameInChain(STR("bRepPhysics")));
        auto* dormancy = field<U::FByteProperty>(actor, STR("NetDormancy"));
        if (!location || !rotation || !sleeping || !physical ||
            location->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            rotation->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator")) ||
            location->GetSize() != sizeof(FixtureVector) || rotation->GetSize() != sizeof(FixtureVector)) return {};
        const auto* row = movement->ContainerPtrToValuePtr<void>(actor);
        FixtureVector p{}, r{};
        std::memcpy(p.data(), location->ContainerPtrToValuePtr<void>(row), sizeof(p));
        std::memcpy(r.data(), rotation->ContainerPtrToValuePtr<void>(row), sizeof(r));
        const auto awake = silverfish::weather_reflection::read_bool(mesh,
            STR("/Script/Engine.PrimitiveComponent:IsAnyRigidBodyAwake"));
        return std::format("\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{}\t{}\t{}\t{}",
            p[0], p[1], p[2], r[0], r[1], r[2], sleeping->GetPropertyValueInContainer(row) ? 1 : 0,
            physical->GetPropertyValueInContainer(row) ? 1 : 0,
            dormancy ? int(dormancy->GetPropertyValueInContainer(actor)) : -1,
            awake ? (*awake ? 1 : 0) : -1);
    }

    struct HostPropRestNotice
    {
        U::FWeakObjectPtr world, actor, function;
        Clock::time_point expires{};
        unsigned sleeping_updates{};
    } host_prop_rest_notice;

    std::string stock_host_prop_rest_probe(U::UWorld* world, U::AActor* actor, bool arm)
    {
        auto& probe = host_prop_rest_notice;
        if (!arm)
        {
            if (probe.world.Get() != world || probe.actor.Get() != actor) return "stock_host_prop_fixture_rest_scope";
            const auto count = probe.sleeping_updates;
            probe = {};
            return std::format("stock-host-prop-rest-observed\t{}", count);
        }
        auto* function = find<U::UFunction>(STR("/Script/Engine.Actor:OnRep_ReplicatedMovement"));
        if (!function) return "stock_host_prop_fixture_rest_notify";
        static const auto hook = Hooks::RegisterProcessEventPreCallback(
            [](Iteration& iteration, U::UObject* context, U::UFunction* callee, void*) {
                auto& trial = host_prop_rest_notice;
                if (Clock::now() >= trial.expires || trial.actor.Get() != context || trial.function.Get() != callee ||
                    !live(context) || context->GetWorld() != trial.world.Get() || iteration.OriginalFunctionCallPrevented())
                    return;
                auto* movement = field<U::FStructProperty>(context, STR("ReplicatedMovement"));
                auto* type = movement ? movement->GetStruct().Get() : nullptr;
                auto* asleep = type ? U::CastField<U::FBoolProperty>(
                    type->GetPropertyByNameInChain(STR("bSimulatedPhysicSleep"))) : nullptr;
                if (!asleep || !asleep->GetPropertyValueInContainer(movement->ContainerPtrToValuePtr<void>(context))) return;
                ++trial.sleeping_updates;
            }, {false, false, STR("SilverfishCoopPrivate"), STR("Observe stock placed prop sleep notifications")});
        if (hook == Hooks::ERROR_ID) return "stock_host_prop_fixture_rest_hook";
        probe = {world, actor, function, Clock::now() + std::chrono::seconds{25}};
        return "stock-host-prop-rest-armed";
    }

    std::string stock_host_prop_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        const bool host = role == Role::host;
        const bool rest_probe = !host && request.action == 94 &&
            (request.pawn == "rest-arm" || request.pawn == "rest-observe");
        const bool diagnose_clear = !host && request.action == 94 && request.pawn == "rest-diagnose-clear";
        const bool diagnose = diagnose_clear || (!host && request.action == 94 && request.pawn == "rest-diagnose");
        const bool wake = !host && request.action == 94 && request.pawn == "rest-wake";
        const bool held_offset = !host && request.action == 94 && request.pawn == "held-offset";
        const bool pawn_collision = !host && request.action == 94 &&
            (request.pawn == "rest-pawn-read" || request.pawn == "rest-pawn-ignore" || request.pawn == "rest-pawn-block");
        if (!stock_host_prop_fixture_enabled() ||
            (!rest_probe && !diagnose && !wake && !held_offset && !pawn_collision && request.pawn != "local") ||
            session::world_package(world) != host_prop_map ||
            !stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            ObjectArray(controller, STR("MenuStack")).size() != 0 || (request.action != 94 && !host))
            return "stock_host_prop_fixture_scope_unavailable";
        auto* actor = find<U::AActor>(host_prop_path);
        auto* base = find<U::UClass>(host_prop_base);
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        auto* mesh = object_field(actor, STR("PropMesh"));
        if (!live(actor) || actor->GetWorld() != world || !bool_field(actor, STR("bActorIsBeingDestroyed"), false) ||
            !base || !actor->IsA(base) || actor->GetPathName() != host_prop_path ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || actor->GetLevel() != object_field(world, STR("PersistentLevel")) ||
            !exact(mesh, host_prop_mesh) || mesh->GetOuterPrivate() != actor || object_field(actor, STR("RootComponent")) != mesh ||
            !exact(handle, host_prop_handle) || handle->GetOuterPrivate() != pawn ||
            !field<U::FObjectProperty>(pawn, STR("HeldObject")) || !bool_field(mesh, STR("bHiddenInGame"), false))
            return "stock_host_prop_fixture_exact_typewriter_unavailable";
        auto* local_role = field<U::FByteProperty>(actor, STR("Role"));
        const auto held_flag = melee_calls::flag(actor, STR("BeingHeld"));
        const auto replicates = melee_calls::flag(actor, STR("bReplicates"));
        const auto movement = melee_calls::flag(actor, STR("bReplicateMovement"));
        const auto gripped = stock_host_prop_gripped(handle);
        const auto center = zone_fixture_vector(mesh, host_prop_location);
        if (!local_role || !held_flag || !replicates || !movement || !gripped || !center ||
            (host && local_role->GetPropertyValueInContainer(actor) != 3))
            return "stock_host_prop_fixture_stock_body_state_unavailable";
        const bool held_here = object_field(pawn, STR("HeldObject")) == actor && *gripped == mesh;
        auto* other_holder = field<U::FObjectProperty>(actor, STR("Holding Actor"));
        if (!other_holder) return "stock_host_prop_fixture_stock_body_owner_unavailable";
        const bool owned = object_field(actor, STR("Holding Actor")) != nullptr;
        const auto label = RC::to_utf8_string(host_prop_path);
        if (rest_probe) return stock_host_prop_rest_probe(world, actor, request.pawn == "rest-arm");
        if (held_offset)
        {
            if (*held_flag || owned || held_here || local_role->GetPropertyValueInContainer(actor) != 1 || !*movement)
                return "stock_host_prop_fixture_held_offset_unavailable";
            constexpr auto gravity = STR("/Script/Engine.PrimitiveComponent:IsGravityEnabled");
            if (silverfish::weather_reflection::read_bool(mesh, gravity) != false)
                return "stock_host_prop_fixture_host_grip_not_observed";
            const auto angles = stock_host_prop_angles(mesh);
            const FixtureVector target{(*center)[0], (*center)[1], (*center)[2] + 25.};
            if (!angles || !silverfish::native_actor_pose::set_location_rotation(actor, target, *angles))
                return "stock_host_prop_fixture_held_offset_failed";
            const auto displaced = zone_fixture_vector(mesh, host_prop_location);
            return displaced && (*displaced)[2] >= (*center)[2] + 24.
                ? "stock-host-prop-offset-applied" : "stock_host_prop_fixture_held_offset_failed";
        }
        if (pawn_collision)
        {
            if (*held_flag || owned || held_here || local_role->GetPropertyValueInContainer(actor) != 1 || !*movement)
                return "stock_host_prop_fixture_collision_scope_unavailable";
            melee_calls::Call read{mesh, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2};
            auto* response = read.param<U::FByteProperty>(STR("ReturnValue"), 1, 1, true);
            if (!response || !read.param<U::FByteProperty>(STR("Channel"), 0, 1))
                return "stock_host_prop_fixture_collision_schema_unavailable";
            constexpr std::uint8_t pawn_channel = 2; // ECC_Pawn
            read.copy_at(0, pawn_channel);
            if (request.pawn != "rest-pawn-read")
            {
                melee_calls::Call set{mesh, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
                if (set.target && set.target->GetReturnProperty()) return "stock_host_prop_fixture_collision_schema_unavailable";
                if (!set.param<U::FByteProperty>(STR("Channel"), 0, 1) ||
                    !set.param<U::FByteProperty>(STR("NewResponse"), 1, 1))
                    return "stock_host_prop_fixture_collision_schema_unavailable";
                set.copy_at(0, pawn_channel);
                set.copy_at(1, request.pawn == "rest-pawn-ignore" ? std::uint8_t{0} : std::uint8_t{2});
                set.invoke(mesh);
            }
            read.invoke(mesh);
            const auto ignore_when_asleep = melee_calls::flag(actor, STR("IgnorePawn_WhenAsleep"));
            const auto viewer = pawn->K2_GetActorLocation();
            return std::format("stock-host-prop-pawn-response\t{}\t{}\t{:.3f}\t{:.3f}\t{:.3f}",
                response->GetPropertyValueInContainer(read.data.data()),
                ignore_when_asleep ? static_cast<int>(*ignore_when_asleep) : -1, viewer.X(), viewer.Y(), viewer.Z());
        }
        if (wake)
        {
            namespace physics = silverfish::weather_reflection;
            constexpr auto bone = sizeof(U::FName);
            constexpr auto awake = STR("/Script/Engine.PrimitiveComponent:IsAnyRigidBodyAwake");
            physics::Call method{mesh, STR("/Script/Engine.PrimitiveComponent:WakeRigidBody"), 1, bone};
            if (*held_flag || owned || held_here || local_role->GetPropertyValueInContainer(actor) != 1 ||
                !*movement || physics::read_bool(mesh, awake) != false ||
                !method.param<U::FNameProperty>(STR("BoneName"), 0, bone) || method.target->GetReturnProperty())
                return "stock_host_prop_fixture_wake_unavailable";
            method.copy_at(0, U::FName{});
            method.invoke(mesh);
            return physics::read_bool(mesh, awake) == true ? "stock-host-prop-woke" : "stock_host_prop_fixture_wake_unverified";
        }
        if (diagnose)
        {
            using silverfish::native_stock_prop_motion::RestingReplicaResult;
            const auto result = silverfish::native_stock_prop_motion::settle_placed_replica(world, pawn, actor, diagnose_clear);
            switch (result)
            {
            case RestingReplicaResult::ineligible: return "ineligible";
            case RestingReplicaResult::no_sleeping_pose: return "no-sleeping-pose";
            case RestingReplicaResult::body_unavailable: return "body-unavailable";
            case RestingReplicaResult::rebase_unavailable: return "rebase-unavailable";
            case RestingReplicaResult::sleep_unavailable: return "sleep-unavailable";
            case RestingReplicaResult::velocity_unavailable: return "velocity-unavailable";
            case RestingReplicaResult::movement_failed: return "movement-failed";
            case RestingReplicaResult::already_settled: return "already-settled";
            case RestingReplicaResult::pose_corrected: return "pose-corrected";
            case RestingReplicaResult::sleep_requested: return "sleep-requested";
            }
            return "unexpected-result";
        }
        if (request.action == 94)
        {
            const auto angles = stock_host_prop_angles(mesh);
            const auto velocity = stock_melee_velocity(mesh);
            if (!angles || !velocity) return "stock_host_prop_fixture_stock_body_motion_unavailable";
            return std::format("stock-host-prop-sample\t{}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}"
                "\t{}\t{}\t{}\t{}\t{}\t{}\t{:.6f}\t{:.6f}\t{:.6f}",
                label, (*center)[0], (*center)[1], (*center)[2], (*angles)[0], (*angles)[1], (*angles)[2],
                *held_flag ? 1 : 0, *replicates ? 1 : 0, *movement ? 1 : 0, held_here ? 1 : 0,
                local_role->GetPropertyValueInContainer(actor), owned ? 1 : 0,
                (*velocity)[0], (*velocity)[1], (*velocity)[2]) + stock_host_prop_network_pose(actor, mesh);
        }

        const auto roster = session::observe_host_roster(world, host_prop_map, controller, pawn, 1);
        if (!roster.roster || roster.roster->guests.size() != 1 ||
            roster.roster->guests.front().state != session::RosterMemberState::ready)
            return "stock_host_prop_fixture_exact_host_party_required";
        if (request.action == stock_host_prop_impulse_action)
        {
            const auto& guest = roster.roster->guests.front();
            const auto speed = stock_melee_velocity(mesh);
            const auto site_gap = std::hypot((*center)[0] - host_prop_authored_site[0],
                (*center)[1] - host_prop_authored_site[1], (*center)[2] - host_prop_authored_site[2]);
            if (site_gap > 175.) return "stock_host_prop_fixture_impulse_outside_authored_site";
            if (!*replicates || !*movement) return "stock_host_prop_fixture_impulse_unpublished_body";
            if (*held_flag || owned || *gripped || object_field(pawn, STR("HeldObject")) ||
                !live(guest.pawn) || object_field(guest.pawn, STR("HeldObject")) ||
                !speed || std::hypot((*speed)[0], (*speed)[1], (*speed)[2]) >= 12.)
                return "stock_host_prop_fixture_impulse_body_busy";
            const auto bone = sizeof(U::FName);
            melee_calls::Call simulating{mesh, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, bone + 1};
            auto* result = simulating.param<U::FBoolProperty>(STR("ReturnValue"), bone, 1, true);
            if (!result || !simulating.param<U::FNameProperty>(STR("BoneName"), 0, bone))
                return "stock_host_prop_fixture_impulse_simulation_unavailable";
            simulating.copy_at(0, U::FName{});
            simulating.invoke(mesh);
            if (!result->GetPropertyValueInContainer(simulating.data.data()) || !stock_host_prop_impulse(mesh))
                return "stock_host_prop_fixture_impulse_unavailable";
            return std::format("stock-host-prop-impulsed\t{}", label);
        }
        auto* camera = object_field(pawn, STR("Camera"));
        if (!exact(camera, STR("/Script/Engine.CameraComponent")) || camera->GetOuterPrivate() != pawn ||
            object_field(pawn, STR("Controller")) != controller)
            return "stock_host_prop_fixture_stock_host_camera_unavailable";
        auto& witness = host_prop_witness;
        const auto cleanup = [&](const HostPropWitness& state) {
            const bool moved = pawn->K2_TeleportTo(state.location, state.facing);
            if (moved) melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
            const bool controlled = stock_melee_control(controller, state.control);
            const bool viewed = melee_fixture::restore_stock_camera_pose(camera, state.camera_pose);
            return moved && controlled && viewed;
        };
        if (request.action == 95)
        {
            if (witness.world.Get() != world || witness.holder.Get() != pawn || witness.actor.Get() != actor ||
                witness.grip.Get() != handle || !held_here) return "stock_host_prop_fixture_exact_grip_unavailable";
            if (!stock_host_prop_grab(pawn, true) || object_field(pawn, STR("HeldObject")) ||
                stock_host_prop_gripped(handle) != static_cast<U::UObject*>(nullptr))
                return "stock_host_prop_fixture_stock_release_unverified";
            const auto original = std::exchange(witness, {});
            if (!cleanup(original)) return "stock_host_prop_fixture_released_view_restore_unverified";
            return std::format("stock-host-prop-released\t{}", label);
        }

        const auto original = stock_melee_control_rotation(controller);
        if (request.action != 93 || witness.world.Get() == world || !original || *held_flag || *gripped ||
            object_field(pawn, STR("HeldObject")))
            return "stock_host_prop_fixture_stock_grab_unavailable";
        auto* range_field = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        auto* distance_field = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        const auto stock_reach = range_field ? range_field->GetPropertyValueInContainer(pawn) : 0.;
        if (!distance_field || !std::isfinite(stock_reach) || stock_reach <= 0. || stock_reach > 1000.)
            return "stock_host_prop_fixture_stock_reach_unavailable";
        HostPropWitness trial{world, pawn, actor, handle, pawn->K2_GetActorLocation(), pawn->K2_GetActorRotation(), *original, {}};
        std::string attempts = std::format(" stock_reach={:.1f}", stock_reach);
        auto floor_hint = *center;
        // Prefer the floor near the typewriter. The shared probe starts 300 cm
        // above the hint and can otherwise choose the roof above the placed prop.
        floor_hint[2] -= 250.;
        std::size_t next = 0;
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            if (attempt == 4)
            {
                floor_hint = *center;
                next = 0;
            }
            if (!stock_merchant_approach(seat, pawn, actor, floor_hint, attempt % 4 != 0, next))
            {
                attempts += attempt < 4 ? " no_near_floor" : " no_floor";
                if (attempt >= 4) break;
                attempt = 3;
                continue;
            }
            const auto eye = zone_fixture_vector(camera, host_prop_location);
            if (!eye)
            {
                attempts += " no_eye";
                break;
            }
            const double x = (*center)[0] - (*eye)[0], y = (*center)[1] - (*eye)[1], z = (*center)[2] - (*eye)[2];
            const double horizontal = std::hypot(x, y);
            const double reach = std::hypot(horizontal, z);
            if (horizontal < 1.)
            {
                attempts += " no_bearing";
                continue;
            }
            constexpr double degrees = 180. / std::numbers::pi;
            const double yaw = std::atan2(y, x) * degrees;
            auto facing = trial.facing;
            facing.SetPitch(0.);
            facing.SetYaw(yaw);
            facing.SetRoll(0.);
            if (!pawn->K2_SetActorRotation(facing, false))
            {
                attempts += " pawn_yaw";
                continue;
            }
            bool focused = false;
            FixtureVector aim{};
            for (const double height : {15., 0.})
            {
                // The mesh pivot can sit flush with the table. Try the visible housing first.
                const auto actual_eye = zone_fixture_vector(camera, host_prop_location);
                if (!actual_eye) break;
                const double dx = (*center)[0] - (*actual_eye)[0], dy = (*center)[1] - (*actual_eye)[1];
                const double dz = (*center)[2] + height - (*actual_eye)[2];
                aim = {std::atan2(dz, std::hypot(dx, dy)) * degrees, std::atan2(dy, dx) * degrees, 0.};
                // The previously verified stock fixture aligns both rotation sources before LookTrace.
                if (!stock_melee_control(controller, aim) ||
                    !melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{aim, {}},
                        trial.camera_pose))
                {
                    attempts += " view";
                    break;
                }
                const bool exact_focus = stock_melee_focus(pawn, actor);
                const auto hit_distance = distance_field->GetPropertyValueInContainer(pawn);
                // Match the strict stock Grab_Release_Object range check using
                // the hit distance. The mesh origin can be farther than the surface.
                if (exact_focus && std::isfinite(hit_distance) && hit_distance > 0. && hit_distance < stock_reach)
                {
                    focused = true;
                    break;
                }
                auto* hit = object_field(pawn, STR("ActorBeingLookedAt"));
                const auto name = live(hit) ? RC::to_utf8_string(hit->GetFName().ToString()) : std::string{"none"};
                attempts += std::format(" {:.0f}/{:+.0f}/{:.0f}={}:{:.0f}", reach, z, height,
                    name.substr(0, 24), hit_distance);
                if (!melee_fixture::restore_stock_camera_pose(camera, trial.camera_pose))
                    return "stock_host_prop_fixture_failed_focus_view_restore";
            }
            if (!focused)
            {
                if (!stock_melee_control(controller, trial.control) || !pawn->K2_SetActorRotation(trial.facing, false))
                    return "stock_host_prop_fixture_failed_focus_facing_restore";
                continue;
            }
            if (!stock_host_prop_grab(pawn, false) || object_field(pawn, STR("HeldObject")) != actor ||
                stock_host_prop_gripped(handle) != mesh)
            {
                if (object_field(pawn, STR("HeldObject")) == actor) (void)stock_host_prop_grab(pawn, true);
                (void)cleanup(trial);
                return "stock_host_prop_fixture_stock_grab_unverified";
            }
            witness = trial;
            // Leave the carry simulation and observer up to the stock game and the
            // resident network route. A small view change lifts and turns the prop.
            const FixtureVector turn{std::max(aim[0] + 22., -12.), std::remainder(aim[1] + 25., 360.), 0.};
            melee_fixture::StockCameraPose prior;
            if (!stock_melee_control(controller, turn) ||
                !melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{turn, {}}, prior))
            {
                if (stock_host_prop_grab(pawn, true) && !object_field(pawn, STR("HeldObject")) &&
                    stock_host_prop_gripped(handle) == static_cast<U::UObject*>(nullptr))
                {
                    (void)cleanup(trial);
                    witness = {};
                }
                return "stock_host_prop_fixture_grabbed_turn_unverified";
            }
            return std::format("stock-host-prop-grabbed\t{}", label);
        }
        if (pawn->K2_TeleportTo(trial.location, trial.facing))
            melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
        return "stock_host_prop_fixture_exact_focus_unavailable" + attempts;
    }
}
