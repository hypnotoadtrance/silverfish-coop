// Included only by the private stock zone build, after native_stock_host_prop.cpp.inc.
namespace
{
    constexpr auto guest_prop_proof_flag = L"SILVERFISH_COOP_NATIVE_STOCK_GUEST_PROP_PROOF";

    bool stock_guest_prop_fixture_enabled(unsigned action)
    {
        return zone_fixture_enabled() && (enabled(guest_prop_proof_flag) ||
            ((action == 97 || action == 100) && stock_host_prop_fixture_enabled()));
    }

    struct GuestPropStage
    {
        U::FWeakObjectPtr world, guest, actor;
        U::FVector original;
        U::FRotator facing;
        std::size_t next{};
    };
    GuestPropStage guest_prop_stage;

    struct GuestPropGrip
    {
        U::FWeakObjectPtr world, pawn, actor, handle, camera;
        FixtureVector control{}, aim{};
        U::FRotator facing;
        melee_fixture::StockCameraPose before;
    };
    GuestPropGrip guest_prop_grip;

    U::AActor* stock_guest_prop_remote(const Seat& seat, std::string_view name)
    {
        if (name.empty() || name == "local") return nullptr;
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        const auto roster = session::observe_host_roster(world, host_prop_map, seat.controller.Get(), local, 1);
        if (!roster.roster || roster.roster->guests.size() != 1) return nullptr;
        const auto& remote = roster.roster->guests.front();
        auto* detached = object_field(remote.pawn, STR("Save"));
        return remote.state == session::RosterMemberState::ready && remote.pawn_name == name &&
            stock_actor(remote.pawn, world, 3) && bool_field(remote.pawn, STR("Dead"), false) &&
            exact(detached, stock_merchant_save) && detached != object_field(local, STR("Save")) ? remote.pawn : nullptr;
    }

    bool stock_fixture_publish_guest_pose(const Seat& seat, U::AActor* pawn)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* driver = object_field(world, STR("NetDriver"));
        auto* controller = object_field(pawn, STR("Controller"));
        auto* connection = object_field(controller, STR("Player"));
        if (!world || !live(driver) || !live(controller) || !live(connection) ||
            connection == object_field(seat.controller.Get(), STR("Player")) ||
            object_field(driver, STR("World")) != world || object_field(driver, STR("ServerConnection")) ||
            object_field(connection, STR("Driver")) != driver ||
            object_field(connection, STR("PlayerController")) != controller ||
            object_field(controller, STR("Pawn")) != pawn || !stock_actor(pawn, world, 3)) return false;

        struct ClientPose { FixtureVector position, rotation; };
        constexpr auto flags = U::FUNC_Native | U::FUNC_Net | U::FUNC_NetReliable | U::FUNC_NetClient;
        auto* move = find<U::UFunction>(STR("/Script/Engine.Controller:ClientSetLocation"));
        auto* owner = move ? U::Cast<U::UClass>(move->GetOuterPrivate()) : nullptr;
        const auto parameter = [move](const U::TCHAR* name, std::size_t offset, const U::TCHAR* type) {
            auto* property = field<U::FStructProperty>(move, name);
            return property && property->GetOffset_Internal() == offset &&
                property->GetSize() == sizeof(FixtureVector) &&
                property->GetStruct().Get() == find<U::UScriptStruct>(type) &&
                property->HasAnyPropertyFlags(U::CPF_Parm) &&
                !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
        };
        if (!owner || !controller->IsA(owner) || !move->GetFunc() || !move->HasAllFunctionFlags(flags) ||
            move->HasAnyFunctionFlags(U::FUNC_Static | U::FUNC_NetServer | U::FUNC_NetMulticast) ||
            move->GetNumParms() != 2 || move->GetParmsSize() != sizeof(ClientPose) || move->GetReturnProperty() ||
            !parameter(STR("NewLocation"), offsetof(ClientPose, position), STR("/Script/CoreUObject.Vector")) ||
            !parameter(STR("NewRotation"), offsetof(ClientPose, rotation), STR("/Script/CoreUObject.Rotator")))
            return false;

        const auto position = zone_fixture_vector(pawn, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        const auto rotation = stock_melee_control_rotation(controller);
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        const U::FWeakObjectPtr saved_pawn{pawn}, saved_controller{controller}, saved_connection{connection};
        if (!position || !rotation || !live(movement) || movement->GetOuterPrivate() != pawn ||
            !melee_calls::invoke_empty(movement, STR("/Script/Engine.MovementComponent:StopMovementImmediately")) ||
            saved_pawn.Get() != pawn ||
            !melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate")) ||
            saved_pawn.Get() != pawn || saved_controller.Get() != controller || saved_connection.Get() != connection ||
            pawn->GetWorld() != world || object_field(controller, STR("Pawn")) != pawn ||
            object_field(controller, STR("Player")) != connection) return false;
        // ForceNetUpdate alone cannot place the owning client's autonomous pawn.
        ClientPose pose{*position, *rotation};
        controller->ProcessEvent(move, &pose);
        return true;
    }

    bool stock_fixture_restore_guest_pose(const Seat& seat, U::AActor* pawn, const U::FVector& original,
                                          const U::FRotator& facing)
    {
        const U::FWeakObjectPtr retained{pawn};
        if (!live(pawn) || !pawn->K2_TeleportTo(original, facing) || retained.Get() != pawn) return false;
        const auto position = pawn->K2_GetActorLocation();
        return std::hypot(position.X() - original.X(), position.Y() - original.Y(), position.Z() - original.Z()) < 35.
            && stock_fixture_publish_guest_pose(seat, pawn);
    }

    bool stock_guest_prop_restore_view(U::AActor* pawn, U::UObject* controller, U::UObject* camera,
                                       const GuestPropGrip& grip)
    {
        const bool controlled = stock_melee_control(controller, grip.control);
        const bool viewed = melee_fixture::restore_stock_camera_pose(camera, grip.before);
        const bool faced = pawn->K2_SetActorRotation(grip.facing, false);
        return controlled && viewed && faced;
    }

    std::string stock_guest_prop_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        const bool host = role == Role::host;
        if (!stock_guest_prop_fixture_enabled(request.action) || !world || session::world_package(world) != host_prop_map ||
            !stock_actor(local, world, host ? 3 : 2) || !bool_field(local, STR("Dead"), false) ||
            ObjectArray(controller, STR("MenuStack")).size() != 0 ||
            object_field(local, STR("Controller")) != controller ||
            (!host && (request.pawn != "local" || !enabled(guest_prop_proof_flag))) ||
            (host && request.action != 96 && request.action != 97 && request.action != 100))
            return "stock_guest_prop_fixture_scope_unavailable";

        auto* pawn = host ? stock_guest_prop_remote(seat, request.pawn) : local;
        if (!pawn) return "stock_guest_prop_fixture_guest_not_enrolled";
        auto* actor = find<U::AActor>(host_prop_path);
        auto* base = find<U::UClass>(host_prop_base);
        auto* mesh = object_field(actor, STR("PropMesh"));
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        const auto label = RC::to_utf8_string(host_prop_path);
        if (!live(actor) || actor->GetWorld() != world || actor->GetPathName() != host_prop_path ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || actor->GetLevel() != object_field(world, STR("PersistentLevel")) ||
            !bool_field(actor, STR("bActorIsBeingDestroyed"), false) || !base || !actor->IsA(base) ||
            !exact(mesh, host_prop_mesh) || mesh->GetOuterPrivate() != actor || object_field(actor, STR("RootComponent")) != mesh ||
            !bool_field(mesh, STR("bHiddenInGame"), false) || !exact(handle, host_prop_handle) ||
            handle->GetOuterPrivate() != pawn || !field<U::FObjectProperty>(pawn, STR("HeldObject")))
            return "stock_guest_prop_fixture_exact_typewriter_unavailable";
        const auto center = zone_fixture_vector(mesh, host_prop_location);
        const auto held = melee_calls::flag(actor, STR("BeingHeld"));
        const auto gripped = stock_host_prop_gripped(handle);
        if (!center || !held || !gripped || !field<U::FObjectProperty>(actor, STR("Holding Actor")))
            return "stock_guest_prop_fixture_body_state_unavailable";
        auto* holder = object_field(actor, STR("Holding Actor"));
        auto* held_object = object_field(pawn, STR("HeldObject"));
        const bool exact_grip = *gripped == mesh && held_object == actor;
        const bool empty_grip = !*gripped && !held_object;

        if (request.action == 96)
        {
            const auto angles = stock_host_prop_angles(mesh);
            const auto velocity = stock_melee_velocity(mesh);
            const auto replicates = melee_calls::flag(actor, STR("bReplicates"));
            const auto movement = melee_calls::flag(actor, STR("bReplicateMovement"));
            auto* net_role = field<U::FByteProperty>(actor, STR("Role"));
            if (!angles || !velocity || !replicates || !movement || !net_role)
                return "stock_guest_prop_fixture_pose_unavailable";
            const auto holder_name = holder == pawn ? "guest" : holder ? "other" : "-";
            auto sample = std::format("stock-guest-prop-sample\t{}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}"
                "\t{:.6f}\t{:.6f}\t{:.6f}\t{}\t{}\t{}\t{}\t{}\t{}",
                label, (*center)[0], (*center)[1], (*center)[2], (*angles)[0], (*angles)[1], (*angles)[2],
                (*velocity)[0], (*velocity)[1], (*velocity)[2], *held ? 1 : 0, exact_grip ? 1 : 0, holder_name,
                *replicates ? 1 : 0, *movement ? 1 : 0, static_cast<int>(net_role->GetPropertyValueInContainer(actor)));
            if (exact_grip)
            {
                std::array<double, 6> target{};
                melee_calls::Call read{handle, STR("/Script/Engine.PhysicsHandleComponent:GetTargetLocationAndRotation"),
                    2, sizeof(target)};
                auto* location = read.structure(STR("TargetLocation"), 0, sizeof(FixtureVector),
                    STR("/Script/CoreUObject.Vector"));
                auto* rotation = read.structure(STR("TargetRotation"), sizeof(FixtureVector), sizeof(FixtureVector),
                    STR("/Script/CoreUObject.Rotator"));
                if (location && rotation && location->HasAnyPropertyFlags(U::CPF_OutParm) &&
                    rotation->HasAnyPropertyFlags(U::CPF_OutParm))
                {
                    read.invoke(handle);
                    std::memcpy(target.data(), read.data.data(), sizeof(target));
                    if (std::ranges::all_of(target, [](double axis) { return std::isfinite(axis); }))
                        for (const double axis : target) sample.append(std::format("\t{:.6f}", axis));
                }
            }
            if (empty_grip && !*held && !holder)
            {
                auto network = stock_host_prop_network_pose(actor, mesh);
                if (!network.empty()) sample += "\tnetwork" + network;
            }
            return sample;
        }

        if (host)
        {
            auto& witness = guest_prop_stage;
            if (witness.world.Get() != world) witness = {};
            if (request.action == 100 && !witness.guest.Get())
                return "stock-guest-prop-stage-restored\tno-stage";
            if (witness.guest.Get() && (witness.guest.Get() != pawn || witness.actor.Get() != actor))
                return "stock_guest_prop_fixture_stage_owner_changed";
            if (request.action == 100)
            {
                if (holder == pawn || !empty_grip) return "stock_guest_prop_fixture_stage_body_busy";
                if (!stock_fixture_restore_guest_pose(seat, pawn, witness.original, witness.facing))
                    return "stock_guest_prop_fixture_stage_restore_unverified";
                witness = {};
                return "stock-guest-prop-stage-restored\trestored";
            }
            if (*held || holder || !empty_grip) return "stock_guest_prop_fixture_stage_body_busy";

            const bool retry = witness.guest.Get() == pawn;
            if (!retry) witness = {world, pawn, actor, pawn->K2_GetActorLocation(), pawn->K2_GetActorRotation()};
            auto near_floor = *center;
            near_floor[2] -= 250.;
            if (!stock_merchant_approach(seat, pawn, actor, near_floor, retry, witness.next) &&
                !stock_merchant_approach(seat, pawn, actor, *center, retry, witness.next))
                return "stock_guest_prop_fixture_stage_floor_unavailable";
            if (!stock_fixture_publish_guest_pose(seat, pawn))
                return stock_fixture_restore_guest_pose(seat, pawn, witness.original, witness.facing)
                    ? "stock_guest_prop_fixture_stage_publish_unavailable"
                    : "stock_guest_prop_fixture_stage_restore_unverified";
            const auto where = pawn->K2_GetActorLocation();
            return std::format("stock-guest-prop-staged\t{}\t{:.6f}\t{:.6f}\t{:.6f}",
                label, where.X(), where.Y(), where.Z());
        }

        auto* camera = object_field(pawn, STR("Camera"));
        if (!exact(camera, STR("/Script/Engine.CameraComponent")) || camera->GetOuterPrivate() != pawn)
            return "stock_guest_prop_fixture_camera_unavailable";
        auto& witness = guest_prop_grip;
        if (witness.world.Get() != world) witness = {};
        const bool witnessed = witness.pawn.Get() == pawn && witness.actor.Get() == actor &&
            witness.handle.Get() == handle && witness.camera.Get() == camera;

        if (request.action == 100)
        {
            if (!witness.pawn.Get())
                return empty_grip ? "stock-guest-prop-released\tno-grip" : "stock_guest_prop_fixture_release_unowned_grip";
            if (!witnessed || (!exact_grip && !empty_grip)) return "stock_guest_prop_fixture_release_scope_changed";
            if (exact_grip && (!stock_host_prop_grab(pawn, true) || object_field(pawn, STR("HeldObject")) ||
                stock_host_prop_gripped(handle) != static_cast<U::UObject*>(nullptr)))
                return "stock_guest_prop_fixture_stock_release_unverified";
            const auto original = std::exchange(witness, {});
            if (!stock_guest_prop_restore_view(pawn, controller, camera, original))
                return "stock_guest_prop_fixture_release_view_restore_unverified";
            return exact_grip ? "stock-guest-prop-released\tstock-drop" : "stock-guest-prop-released\talready-released";
        }

        if (request.action == 99)
        {
            if (!witnessed || !exact_grip) return "stock_guest_prop_fixture_turn_grip_unavailable";
            const FixtureVector turn{std::clamp(witness.aim[0] + 32., -12., 75.),
                std::remainder(witness.aim[1] + 34., 360.), 0.};
            melee_fixture::StockCameraPose prior;
            if (!stock_melee_control(controller, turn) ||
                !melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{turn, {}}, prior))
                return "stock_guest_prop_fixture_turn_unverified";
            return std::format("stock-guest-prop-turned\t{}", label);
        }

        if (request.action != 98 || witness.pawn.Get() || *held || holder || !empty_grip)
            return "stock_guest_prop_fixture_grab_context_unavailable";
        const auto control = stock_melee_control_rotation(controller);
        auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        auto* hit_distance = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        const double reach = range ? range->GetPropertyValueInContainer(pawn) : 0.;
        if (!control || !hit_distance || !std::isfinite(reach) || reach < 65. || reach > 1000.)
            return "stock_guest_prop_fixture_grab_schema_unavailable";
        GuestPropGrip trial{world, pawn, actor, handle, camera, *control, {}, pawn->K2_GetActorRotation()};
        std::string trace;
        for (const double height : {15., 0., 28.})
        {
            const auto eye = zone_fixture_vector(camera, host_prop_location);
            if (!eye) return "stock_guest_prop_fixture_eye_unavailable";
            const double x = (*center)[0] - (*eye)[0], y = (*center)[1] - (*eye)[1], z = (*center)[2] + height - (*eye)[2];
            const auto horizontal = std::hypot(x, y);
            if (horizontal < 1. || std::hypot(horizontal, z) > reach + 40.) break;
            constexpr double degrees = 180. / std::numbers::pi;
            trial.aim = {std::atan2(z, horizontal) * degrees, std::atan2(y, x) * degrees, 0.};

            auto facing = trial.facing;
            facing.SetPitch(0.);
            facing.SetYaw(trial.aim[1]);
            facing.SetRoll(0.);
            const bool faced = pawn->K2_SetActorRotation(facing, false);
            const bool controlled = faced && stock_melee_control(controller, trial.aim);
            if (!controlled || !melee_fixture::apply_stock_camera_pose(
                camera, controller, melee_fixture::StockCameraPose{trial.aim, {}}, trial.before))
            {
                (void)stock_melee_control(controller, trial.control);
                (void)pawn->K2_SetActorRotation(trial.facing, false);
                return "stock_guest_prop_fixture_aim_unavailable";
            }
            const bool focused = stock_melee_focus(pawn, actor);
            const auto distance = hit_distance->GetPropertyValueInContainer(pawn);
            if (focused && std::isfinite(distance) && distance > 0. && distance < reach)
            {
                witness = trial;
                if (!stock_host_prop_grab(pawn, false))
                    return "stock_guest_prop_fixture_stock_grab_callback_unavailable";
                return std::format("stock-guest-prop-grab-dispatched\t{}", label);
            }

            auto* other = object_field(pawn, STR("ActorBeingLookedAt"));
            const auto other_name = live(other) ? RC::to_utf8_string(other->GetFName().ToString()) : std::string{"none"};
            trace += std::format(" {}:{:.0f}/{:.0f}", other_name.substr(0, 32), distance, reach);
            if (!stock_guest_prop_restore_view(pawn, controller, camera, trial))
                return "stock_guest_prop_fixture_focus_view_restore_unverified";
        }
        return "stock_guest_prop_fixture_focus_missed" + trace;
    }
}
