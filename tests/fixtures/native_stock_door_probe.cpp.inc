// Included in the private stock zone translation unit after its fixture helpers.
#include "stock_door.hpp"

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
    std::string_view press_host(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
    std::string preview_sample(const native_stock_door::Seat&, std::string_view);
}

namespace
{
    constexpr std::string_view stock_door_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr std::string_view stock_door_actor =
        "Door_Metal_01_Window_BP_C /Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.Door_Metal_01_Window_BP_C_1";
    constexpr std::string_view sliding_door_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr std::string_view sliding_door_actor =
        "Door_Metal_Sliding_01_BP_C /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.Door_Metal_Sliding_01_BP_C_1";
    constexpr auto sliding_door_flag = "SILVERFISH_COOP_NATIVE_STOCK_OBSERVATORY_DOOR_PROOF";
    std::string stock_streamed_door_setup(const Seat&, std::string_view);
    U::UObject* stock_streamed_door_actor(const Seat&);
    bool stock_fixture_restore_guest_pose(const Seat&, U::AActor*, const U::FVector&, const U::FRotator&);

    bool stock_door_fixture_enabled()
    {
        static const bool allowed = enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF") ||
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_OBSERVATORY_DOOR_PROOF");
        return allowed;
    }

    struct DoorFixtureRay
    {
        FixtureVector start, end;
        U::FWeakObjectPtr world, pawn, panel;
        std::uint8_t channel{};
    };
    std::array<std::optional<DoorFixtureRay>, 3> stock_door_rays;

    struct StreamDoorApproach
    {
        U::FWeakObjectPtr world, pawn;
        U::FVector position;
        U::FRotator rotation;
    };
    std::array<StreamDoorApproach, 2> stream_door_approaches;

    std::optional<bool> door_fixture_hit(const DoorFixtureRay& ray, U::UObject* panel)
    {
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* fn = find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !fn ||
            fn->GetOuterPrivate() != library->GetClassPrivate() || !fn->HasAnyFunctionFlags(U::FUNC_Native) ||
            fn->GetNumParms() != 13 || fn->GetParmsSize() > 512) return {};
        auto* context = field<U::FObjectProperty>(fn, STR("WorldContextObject"));
        auto* start = field<U::FStructProperty>(fn, STR("Start"));
        auto* end = field<U::FStructProperty>(fn, STR("End"));
        auto* channel = field<U::FByteProperty>(fn, STR("TraceChannel"));
        auto* complex = field<U::FBoolProperty>(fn, STR("bTraceComplex"));
        auto* ignore = field<U::FArrayProperty>(fn, STR("ActorsToIgnore"));
        auto* hit = field<U::FStructProperty>(fn, STR("OutHit"));
        auto* self = field<U::FBoolProperty>(fn, STR("bIgnoreSelf"));
        auto* result = U::CastField<U::FBoolProperty>(fn->GetReturnProperty());
        auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
        auto* hit_type = find<U::UScriptStruct>(STR("/Script/Engine.HitResult"));
        auto* component = field<U::FWeakObjectProperty>(hit_type, STR("Component"));
        if (!context || !start || !end || !channel || !complex || !ignore || !hit || !self || !result ||
            !component || !vector || !hit_type || hit->GetStruct().Get() != hit_type ||
            start->GetStruct().Get() != vector || end->GetStruct().Get() != vector ||
            start->GetSize() != sizeof(ray.start) || end->GetSize() != sizeof(ray.end)) return {};
        struct Parameters
        {
            alignas(16) std::array<std::byte, 512> storage{};
            U::FArrayProperty* ignore;
            U::FStructProperty* hit;
            ~Parameters()
            {
                hit->DestroyValue_InContainer(storage.data());
                ignore->DestroyValue_InContainer(storage.data());
            }
        } args{{}, ignore, hit};
        auto* data = args.storage.data();
        hit->InitializeValue_InContainer(data);
        ignore->InitializeValue_InContainer(data);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), ray.pawn.Get());
        std::memcpy(start->ContainerPtrToValuePtr<void>(data), ray.start.data(), sizeof(ray.start));
        std::memcpy(end->ContainerPtrToValuePtr<void>(data), ray.end.data(), sizeof(ray.end));
        channel->SetPropertyValueInContainer(data, ray.channel);
        complex->SetPropertyValueInContainer(data, true);
        self->SetPropertyValueInContainer(data, true);
        library->ProcessEvent(fn, data);
        return result->GetPropertyValueInContainer(data) &&
            component->GetPropertyValueInContainer(hit->ContainerPtrToValuePtr<void>(data)).Get() == panel;
    }

    std::optional<FixtureVector> door_fixture_normal(const silverfish::native_stock_door::Outcome& pose)
    {
        const double dx = pose.knob_location[0] - pose.panel_location[0];
        const double dy = pose.knob_location[1] - pose.panel_location[1];
        const double width = std::hypot(dx, dy);
        if (!std::isfinite(width) || width < 20 || width > 250) return {};
        return FixtureVector{-dy / width, dx / width, 0.};
    }

    std::string stock_door_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto argument = std::string_view{request.pawn};
        const bool sliding = argument.starts_with("slide|");
        if (sliding) argument.remove_prefix(6);
        const auto map = sliding ? sliding_door_map : stock_door_map;
        if (session::world_package(world) != map || !bool_field(pawn, STR("Dead"), false))
            return "door_fixture_wrong_stock_world";
        const silverfish::native_stock_door::Seat stock{
            world, seat.driver.Get(), seat.connection.Get(), seat.controller.Get(), pawn, object_field(pawn, STR("Save"))};
        const bool streamed = argument.starts_with("stream-");
        if (streamed && sliding) return "door_fixture_wrong_stock_world";
        if (streamed) argument.remove_prefix(7);
        if (streamed && request.action == 7 &&
            (argument == "load" || argument == "loaded" || argument == "show" || argument == "hide" || argument == "unload"))
            return stock_streamed_door_setup(seat, argument);
        if ((streamed || sliding) && argument == "restore")
        {
            if (role != Role::host) return "door_fixture_wrong_role";
            for (auto& saved : stream_door_approaches)
            {
                if (saved.world.Get() != world) continue;
                auto* moved = U::Cast<U::AActor>(saved.pawn.Get());
                if (!moved || moved->GetWorld() != world) return "door_fixture_stream_restore_owner_changed";
                if (moved == pawn ? !moved->K2_TeleportTo(saved.position, saved.rotation) :
                    !stock_fixture_restore_guest_pose(seat, moved, saved.position, saved.rotation))
                    return "door_fixture_stream_restore_failed";
                saved = {};
            }
            return "door_fixture_stream_restored";
        }
        auto* door = streamed ? stock_streamed_door_actor(seat) : find<U::UObject>(
            (world->GetPathName() + (sliding ? STR(":PersistentLevel.Door_Metal_Sliding_01_BP_C_1") :
                STR(":PersistentLevel.Door_Metal_01_Window_BP_C_1"))).c_str());
        if (!live(door)) return "door_fixture_placed_actor_absent";
        const auto full_name = RC::to_utf8_string(door->GetFullName());
        if (!streamed && full_name != (sliding ? sliding_door_actor : stock_door_actor))
            return "door_fixture_placed_actor_name:" + full_name;
        const auto identity = streamed ? "stream:" + full_name : full_name;
        std::string_view diagnostic;
        const auto pose = silverfish::native_stock_door::read(stock, identity, &diagnostic);
        if (!pose) return "door_fixture_native_read:" + std::string(diagnostic);
        if (pose->locked) return "door_fixture_stock_hinge_locked";
        if (pose->broken) return "door_fixture_stock_lock_broken";
        if (!pose->collision) return "door_fixture_stock_hinge_no_collision";
        auto* knob = object_field(door, STR("Box_Knob"));
        auto* panel = object_field(door, STR("DoorMesh"));
        if (!live(knob) || !live(panel) || knob->GetOuterPrivate() != door || panel->GetOuterPrivate() != door)
            return "door_fixture_exact_components_unavailable";
        const auto panel_normal = [&]() -> std::optional<FixtureVector> {
            if (!sliding) return door_fixture_normal(*pose);
            const auto bearing = static_cast<U::AActor*>(door)->K2_GetActorRotation().GetYaw() * std::numbers::pi / 180.;
            if (!std::isfinite(bearing)) return {};
            return FixtureVector{std::cos(bearing), std::sin(bearing), 0.};
        };
        if (request.action == 6)
        {
            if (argument == "close-baseline")
            {
                if (role != Role::host) return "door_fixture_wrong_role";
                if (!pose->open) return "stock_door_baseline_already_closed";
            }
            const auto press = role == Role::host ? silverfish::stock_door_fixture::press_host
                                                  : silverfish::stock_door_fixture::press;
            return std::string(press(pawn, knob, pose->knob_location,
                sliding ? sliding_door_flag : "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF"));
        }
        if ((request.action == 5 || request.action == 8) && role == Role::host)
        {
            if (streamed)
            {
                if (!argument.starts_with("approach|")) return "door_fixture_stream_approach_arguments";
                argument.remove_prefix(9);
            }
            auto* approaching = pawn;
            if (argument != RC::to_utf8_string(pawn->GetFullName()))
            {
                const auto roster = session::observe_host_roster(world, map, stock.controller, pawn, 1);
                if (!roster.roster || roster.roster->guests.size() != 1) return "door_fixture_roster_unavailable";
                const auto& peer = roster.roster->guests.front();
                approaching = peer.pawn;
                if (!approaching || peer.state != session::RosterMemberState::ready || peer.pawn_name != argument ||
                    !bool_field(approaching, STR("Dead"), false)) return "door_fixture_guest_not_exact";
            }
            const auto normal = panel_normal();
            if (!normal) return "door_fixture_hinge_axes_unavailable";
            const double distance = request.action == 5 ? 128. : -128.;
            const auto& point = pose->knob_location;
            const U::FVector where{point[0] + distance * (*normal)[0], point[1] + distance * (*normal)[1], point[2]};
            if (streamed || sliding)
            {
                auto& saved = stream_door_approaches[approaching == pawn ? 0 : 1];
                if (saved.world.Get() != world)
                    saved = {world, approaching, approaching->K2_GetActorLocation(), approaching->K2_GetActorRotation()};
                if (saved.pawn.Get() != approaching) return "door_fixture_stream_approach_owner_changed";
                if (approaching != pawn)
                    return stock_fixture_restore_guest_pose(seat, approaching, where, approaching->K2_GetActorRotation())
                        ? "stock_door_approach_positioned" : "door_fixture_stream_approach_failed";
            }
            if (!approaching->K2_TeleportTo(where, approaching->K2_GetActorRotation()))
                return "door_fixture_stock_teleport_failed";
            auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
            if (update && update->GetNumParms() == 0 && update->GetParmsSize() == 0 &&
                update->HasAnyFunctionFlags(U::FUNC_Native)) approaching->ProcessEvent(update, nullptr);
            return "stock_door_approach_positioned";
        }
        if (request.action != 7) return "door_fixture_wrong_role";
        auto& stock_door_ray = stock_door_rays[sliding ? 2 : (streamed ? 1 : 0)];
        if (stock_door_ray && stock_door_ray->panel.Get() != panel) stock_door_ray.reset();
        if (!stock_door_ray || stock_door_ray->world.Get() != world || stock_door_ray->pawn.Get() != pawn)
        {
            if (pose->open) return "stock_door_initially_open";
            stock_door_ray.reset();
            const auto& h = pose->panel_location;
            const auto& k = pose->knob_location;
            const auto normal = panel_normal();
            if (!normal)
                return std::format("door_fixture_closed_axis_unavailable\t{:.4f}\t{:.4f}",
                    k[0] - h[0], k[1] - h[1]);
            // A separate blocking component can cover part of the closed panel.
            // Choose a ray that hits the exact mesh before keeping it for the open check.
            for (const auto offset : {std::array{.5, -25.}, std::array{.5, 12.},
                                      std::array{.32, -42.}, std::array{.68, -42.}})
            {
                const FixtureVector center{std::lerp(h[0], k[0], offset[0]), std::lerp(h[1], k[1], offset[0]),
                                           k[2] + offset[1]};
                DoorFixtureRay ray{{}, {}, U::FWeakObjectPtr{world}, U::FWeakObjectPtr{pawn}, U::FWeakObjectPtr{panel}};
                for (const std::size_t axis : {0, 1, 2})
                {
                    ray.start[axis] = center[axis] + (*normal)[axis] * 60.;
                    ray.end[axis] = center[axis] - (*normal)[axis] * 60.;
                }
                for (const std::uint8_t channel : {1, 0, 2})
                {
                    ray.channel = channel;
                    if (door_fixture_hit(ray, panel) == true) { stock_door_ray = ray; break; }
                    std::swap(ray.start, ray.end);
                    if (door_fixture_hit(ray, panel) == true) { stock_door_ray = ray; break; }
                    std::swap(ray.start, ray.end);
                }
                if (stock_door_ray) break;
            }
            if (!stock_door_ray || stock_door_ray->world.Get() != world || stock_door_ray->pawn.Get() != pawn)
                return "door_fixture_closed_panel_did_not_block_ray";
        }
        const auto hit = door_fixture_hit(*stock_door_ray, panel);
        if (!hit) return "door_fixture_stock_trace_unavailable";
        auto result = std::format("door\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}",
            pose->open ? 1 : 0, *hit ? 1 : 0, pose->collision,
            pose->rotation[0], pose->rotation[1], pose->rotation[2],
            pose->knob_location[0], pose->knob_location[1], pose->knob_location[2]);
        if (sliding)
            result.append(std::format("\t{:.4f}\t{:.4f}\t{:.4f}",
                pose->panel_location[0], pose->panel_location[1], pose->panel_location[2]));
        if (role == Role::client && argument == "preview")
            result.append("\n").append(silverfish::stock_door_fixture::preview_sample(stock, identity));
        return result;
    }
}
