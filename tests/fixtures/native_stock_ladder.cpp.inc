// Included in the isolated stock zone fixture after the guest prop proof.
namespace
{
    constexpr auto stock_ladder_type = STR("/Game/Classes/Actors/Ladder_BP.Ladder_BP_C");
    constexpr auto stock_ladder_proof_flag = "SILVERFISH_COOP_NATIVE_STOCK_GUEST_PROP_PROOF";

    struct LadderFixture
    {
        U::FWeakObjectPtr world, peer, target;
        U::FVector original;
        U::FRotator facing;
        std::size_t next{};
    };
    LadderFixture ladder_fixture;

    bool stock_ladder_fixture_enabled()
    {
        return stock_guest_prop_fixture_enabled(96) && stock_crate_fixture_enabled();
    }

    U::AActor* stock_ladder_target(U::UWorld* world, std::string_view name)
    {
        const auto split = name.find(' ');
        if (split == name.npos || !name.starts_with("Ladder_BP_C ")) return nullptr;
        auto* actor = find<U::AActor>(RC::to_generic_string(name.substr(split + 1)).c_str());
        return exact(actor, stock_ladder_type) && actor->GetWorld() == world &&
            RC::to_utf8_string(actor->GetFullName()) == name ? actor : nullptr;
    }

    std::string stock_ladder_stage(const Seat& seat, U::UWorld* world, U::AActor* peer)
    {
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        auto* capsule = object_field(peer, STR("CapsuleComponent"));
        board_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* half_height = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        auto* type = find<U::UClass>(stock_ladder_type);
        CrateFixtureFloor floor;
        if (!peer || !type || !half_height || !floor.qualified()) return "stock_ladder_fixture_scope_unavailable";
        height.invoke(capsule);
        const auto half = half_height->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(half) || half < 20. || half > 150.) return "stock_ladder_fixture_capsule_unavailable";

        auto& state = ladder_fixture;
        if (state.world.Get() != world || state.peer.Get() != peer)
            state = {world, peer, {}, peer->K2_GetActorLocation(), peer->K2_GetActorRotation()};
        std::vector<U::AActor*> ladders;
        if (auto* target = U::Cast<U::AActor>(state.target.Get())) ladders.push_back(target);
        else U::UGameplayStatics::GetAllActorsOfClass(world, type, ladders);
        constexpr std::array offsets{
            std::array{0., -115.}, std::array{115., 0.}, std::array{0., 115.}, std::array{-115., 0.},
            std::array{82., -82.}, std::array{-82., 82.}, std::array{82., 82.}, std::array{-82., -82.},
        };
        for (auto* actor : ladders)
        {
            if (!exact(actor, stock_ladder_type) || actor->GetWorld() != world || !bool_field(actor, STR("Stick"), false)) continue;
            const auto base = zone_fixture_vector(object_field(actor, STR("Arrow_Bottom")), location);
            const auto center = zone_fixture_vector(object_field(actor, STR("Box")), location);
            if (!base || !center) continue;
            for (std::size_t step = 0; step < offsets.size(); ++step)
            {
                const auto index = (state.next + step) % offsets.size();
                const auto x = (*center)[0] + offsets[index][0], y = (*center)[1] + offsets[index][1];
                const auto ground = floor.ground(peer, local, actor, x, y, (*base)[2] + 80., (*base)[2] - 180.);
                if (!ground || !peer->K2_TeleportTo(U::FVector{x, y, *ground + half + 3.}, state.facing)) continue;
                state.target = actor;
                state.next = index + 1;
                if (!stock_fixture_publish_guest_pose(seat, peer))
                    return stock_fixture_restore_guest_pose(seat, peer, state.original, state.facing)
                        ? "stock_ladder_fixture_stage_publish_unavailable" : "stock_ladder_fixture_restore_unverified";
                const auto actual = peer->K2_GetActorLocation();
                return std::format("stock-ladder-staged\t{}\t{:.4f}\t{:.4f}\t{:.4f}",
                    RC::to_utf8_string(actor->GetFullName()), actual.X(), actual.Y(), actual.Z());
            }
        }
        return "stock_ladder_fixture_no_safe_approach";
#else
        return "stock_ladder_fixture_floor_probe_not_compiled";
#endif
    }

    std::string stock_ladder_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        if (!stock_ladder_fixture_enabled() || session::world_package(world) != host_prop_map || !pawn)
            return "stock_ladder_fixture_visit_unavailable";
        if (request.action == 125 && role == Role::host)
            return stock_ladder_stage(seat, world, stock_guest_prop_remote(seat, request.pawn));
        if (request.action == 129 && role == Role::host)
        {
            auto* guest = stock_guest_prop_remote(seat, request.pawn);
            if (!guest || ladder_fixture.world.Get() != world || ladder_fixture.peer.Get() != guest)
                return "stock_ladder_fixture_restore_unverified";
            if (!bool_field(guest, STR("OnLadder"), false))
                return "stock_ladder_fixture_guest_still_mounted";
            if (!stock_fixture_restore_guest_pose(seat, guest, ladder_fixture.original, ladder_fixture.facing))
                return "stock_ladder_fixture_restore_unverified";
            ladder_fixture = {};
            const auto actual = guest->K2_GetActorLocation();
            return std::format("stock-ladder-restored\t{:.4f}\t{:.4f}\t{:.4f}", actual.X(), actual.Y(), actual.Z());
        }

        auto* target = stock_ladder_target(world, request.pawn);
        if (!target) return "stock_ladder_fixture_source_unavailable";
        if (request.action == 126 && role == Role::client)
        {
            constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
            auto* box = object_field(target, STR("Box"));
            const auto position = zone_fixture_vector(box, location);
            const auto base = zone_fixture_vector(object_field(target, STR("Arrow_Bottom")), location);
            if (!position || !base || !exact(box, stock_box_type) || box->GetOuterPrivate() != target)
                return "stock_ladder_fixture_interact_box_unavailable";
            auto aim = *position;
            aim[2] = std::min(aim[2], (*base)[2] + 125.);
            const auto pressed = silverfish::stock_door_fixture::press(pawn, box, aim, stock_ladder_proof_flag);
            return pressed == "stock_interact_pressed" ? "stock-ladder-interact" : std::string(pressed);
        }
        if (role == Role::host)
        {
            pawn = U::Cast<U::AActor>(ladder_fixture.peer.Get());
            if (!pawn || ladder_fixture.world.Get() != world || ladder_fixture.target.Get() != target ||
                stock_guest_prop_remote(seat, RC::to_utf8_string(pawn->GetFullName())) != pawn)
                return "stock_ladder_fixture_guest_unavailable";
        }
        const bool mounted = bool_field(pawn, STR("OnLadder"), true) &&
            bool_field(target, STR("Stick"), true) && object_field(target, STR("PlayerRef")) == pawn;
        if (request.action == 127)
        {
            const bool released = bool_field(pawn, STR("OnLadder"), false) && bool_field(target, STR("Stick"), false);
            return mounted ? "stock-ladder-mounted" : released ? "stock-ladder-released" : "stock-ladder-pending";
        }
        if (request.action == 128 && role == Role::client && mounted)
        {
            const auto* can_dismount = field<U::FBoolProperty>(target, STR("CanDismount"));
            if (!can_dismount) return "stock_ladder_fixture_dismount_unavailable";
            if (!can_dismount->GetPropertyValueInContainer(target))
                return "stock_ladder_fixture_waiting_for_snap";
            auto* action = find<U::UFunction>(STR("/Game/Classes/Actors/Ladder_BP.Ladder_BP_C:Start/Stop_Climbing"));
            auto* start = field<U::FBoolProperty>(action, STR("Start"));
            if (!start || action->GetOuterPrivate() != target->GetClassPrivate() || action->GetNumParms() != 1 ||
                action->GetParmsSize() != 1 || action->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                action->GetReturnProperty() || start->GetOffset_Internal() != 0 ||
                !start->HasAnyPropertyFlags(U::CPF_Parm) || start->HasAnyPropertyFlags(U::CPF_OutParm))
                return "stock_ladder_fixture_dismount_unavailable";
            std::byte args{};
            start->SetPropertyValueInContainer(&args, false);
            target->ProcessEvent(action, &args);
            return "stock-ladder-dismount-dispatched";
        }
        return "stock_ladder_fixture_action_unavailable";
    }
}
