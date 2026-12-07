// Included only by the private two-seat verification package.
#include "authored_loot_registry.hpp"
#include "authored_pickup.hpp"
#include "shared_loot.hpp"
#include "guest_drop_projection.hpp"
#include "stock_temporary_activations.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"
#include "../tests/fixtures/native_stock_crate_dispatch_timing.hpp"

#include <numbers>

#ifdef SILVERFISH_PRIVATE_STREAMED_DROP_PROOF
namespace silverfish::stock_enemy_drops
{
    bool seed_streamed_drop_proof(RC::Unreal::UWorld*, RC::Unreal::UObject*, RC::Unreal::UObject*);
}
#endif

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
    std::string_view press_timed(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&,
        const char*, std::int64_t);
#endif
    std::string_view press_with_focus(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&,
        const char*, std::string&);
    std::string_view press_with_exact_focus(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&,
        const char*, std::array<std::string, 2>&);
    std::string_view focus_only(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&,
        const char*, std::string&);
}

namespace
{
    namespace crate_dispatch = silverfish::fixture::stock_crate_dispatch_timing;
    constexpr std::string_view stock_crate_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr std::string_view stock_crossroads_crate_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr auto runtime_cabinet_ammo_class = STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C");
    constexpr auto stock_crate_flag = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF";

    bool stock_fixture_publish_guest_pose(const Seat&, U::AActor*);
    bool stock_fixture_restore_guest_pose(const Seat&, U::AActor*, const U::FVector&, const U::FRotator&);
    std::string stock_board_approach(const Seat&, const ZoneFixtureRequest&, U::AActor*, const FixtureVector&,
        std::string_view, std::size_t*);
    U::AActor* stock_drop_actor(U::UWorld*, std::string_view);
    std::string stock_runtime_crate_nearby(const Seat&, U::UWorld*, std::string_view, std::string_view);

    struct CrossroadsCrateStage
    {
        U::FWeakObjectPtr world, driver, guest, connection;
        U::FVector original;
        U::FRotator facing;
    };
    CrossroadsCrateStage crossroads_crate_stage;

    bool stock_crate_fixture_enabled()
    {
        static const bool allowed = enabled(L"SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF");
        return allowed;
    }

    constexpr std::array crate_script_phases{
        STR("/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C:ExecuteUbergraph_LootCrate_Small_BP"),
        STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:Resolve_Respawn"),
        STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:AffectKarma"),
        STR("/Game/Classes/Actors/Lootables/LootContainer_Master_BP.LootContainer_Master_BP_C:Event_SignalOpened"),
        STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:AddActor_ToTempActivations"),
        STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:AddActor_ToSaveFlag"),
        STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:Calc_UniqueID"),
    };
    constexpr std::array crate_native_phases{
        STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"),
        STR("/Script/Engine.ActorComponent:K2_DestroyComponent"),
        STR("/Script/Engine.KismetSystemLibrary:MoveComponentTo"),
    };
    constexpr auto crate_script_count = crate_script_phases.size();
    constexpr auto crate_phase_count = crate_script_count + crate_native_phases.size();

    struct CrateOpenBreakdown
    {
        struct Phase
        {
            U::FWeakObjectPtr function;
            const void* invocation{};
            Clock::time_point started{};
            std::int64_t elapsed_ns{};
            unsigned source{}, calls{}, skipped{};
        };
        U::FWeakObjectPtr world, pawn, crate, box, lid;
        std::array<Phase, crate_phase_count> phases;
        std::array<Hooks::GlobalCallbackId, 6> observers{
            Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID, Hooks::ERROR_ID};
        bool started{}, finished{};
    };
    thread_local CrateOpenBreakdown crate_breakdown;

    void retire_crate_breakdown()
    {
        crate_dispatch::disarm();
        for (const auto hook : crate_breakdown.observers)
            if (hook != Hooks::ERROR_ID) Hooks::UnregisterCallback(hook);
        crate_breakdown = {};
    }

    bool crate_breakdown_argument(U::UFunction* function, void* parameters, const U::TCHAR* name, U::UObject* expected)
    {
        const auto* argument = field<U::FObjectProperty>(function, name);
        return expected && parameters && argument && argument->GetOffset_Internal() == 0 &&
            argument->HasAnyPropertyFlags(U::CPF_Parm) && !argument->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) &&
            argument->GetObjectPropertyValue(argument->ContainerPtrToValuePtr<void>(parameters)) == expected;
    }

    void begin_crate_phase(CrateOpenBreakdown::Phase& phase, const void* invocation, unsigned source)
    {
        if (phase.invocation) return;
        phase.invocation = invocation;
        phase.source = source;
        phase.started = Clock::now();
    }

    bool finish_crate_phase(CrateOpenBreakdown::Phase& phase, const void* invocation, unsigned source, bool skipped)
    {
        if (phase.invocation != invocation || phase.source != source) return false;
        phase.invocation = nullptr;
        if (skipped) ++phase.skipped;
        else
        {
            phase.elapsed_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - phase.started).count();
            ++phase.calls;
        }
        return true;
    }

    void crate_script_phase(Iteration& call, U::UObject* owner, U::FFrame& frame, bool ending, unsigned source)
    {
        if (!U::IsInGameThreadRaw() || crate_breakdown.finished) return;
        if (!ending) crate_dispatch::observe_script_tail(source, call, owner, frame);
        auto* crate = crate_breakdown.crate.Get();
        auto* function = frame.Node();
        auto& graph = crate_breakdown.phases.front();
        if (!crate || !function) return;
        if (ending && finish_crate_phase(graph, &frame, source, call.OriginalFunctionCallPrevented()))
        {
            if (!call.OriginalFunctionCallPrevented()) crate_dispatch::observe_graph_boundary(true);
            crate_breakdown.finished = crate_breakdown.started;
            return;
        }
        if (!ending && !crate_breakdown.started && owner == crate && function == graph.function.Get())
        {
            auto* entry = field<U::FIntProperty>(function, STR("EntryPoint"));
            if (call.OriginalFunctionCallPrevented() || !entry || !entry->HasAnyPropertyFlags(U::CPF_Parm) ||
                entry->GetOffset_Internal() || !frame.Locals() || entry->GetPropertyValueInContainer(frame.Locals()) != 886)
                return;
            crate_breakdown.started = true;
            begin_crate_phase(graph, &frame, source);
            crate_dispatch::observe_graph_boundary(false);
            return;
        }
        if (!graph.invocation) return;
        for (std::size_t index = 1; index < crate_script_count; ++index)
        {
            auto& phase = crate_breakdown.phases[index];
            if (phase.function.Get() != function) continue;
            if (ending) finish_crate_phase(phase, &frame, source, call.OriginalFunctionCallPrevented());
            else if (index <= 3 ? owner == crate : crate_breakdown_argument(function, frame.Locals(), STR("Actor"), crate))
                begin_crate_phase(phase, &frame, source);
            return;
        }
    }

    void crate_native_phase(Iteration& call, U::UObject* owner, U::UFunction* function, void* parameters, bool ending)
    {
        if (!U::IsInGameThreadRaw() || !function || !crate_breakdown.phases.front().invocation) return;
        for (std::size_t index = 0; index < crate_native_phases.size(); ++index)
        {
            auto& phase = crate_breakdown.phases[crate_script_count + index];
            if (phase.function.Get() != function) continue;
            if (ending) finish_crate_phase(phase, &call, 2, call.OriginalFunctionCallPrevented());
            else
            {
                auto* crate = crate_breakdown.crate.Get();
                const bool matched = index == 0
                    ? crate_breakdown_argument(function, parameters, STR("WorldContextObject"), crate)
                    : index == 1
                        ? owner == crate_breakdown.box.Get() && crate_breakdown_argument(function, parameters, STR("Object"), crate)
                        : crate_breakdown_argument(function, parameters, STR("Component"), crate_breakdown.lid.Get());
                if (matched) begin_crate_phase(phase, &call, 2);
            }
            return;
        }
    }

    void arm_crate_breakdown(const Seat& seat, U::UObject* crate, U::UObject* box)
    {
        static const bool enabled = ::enabled(L"SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF");
        if (!enabled || crate_breakdown.crate.Get() == crate) return;
        retire_crate_breakdown();
        auto* lid = object_field(crate, STR("SM_Prop_Cabinet_Small_Door_01"));
        if (!exact(crate, STR("/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C")) ||
            !live(lid) || lid->GetOuterPrivate() != crate) return;
        crate_breakdown.world = seat.world;
        crate_breakdown.pawn = seat.pawn;
        crate_breakdown.crate = crate;
        crate_breakdown.box = box;
        crate_breakdown.lid = lid;
        for (std::size_t index = 0; index < crate_script_count; ++index)
        {
            auto* function = find<U::UFunction>(crate_script_phases[index]);
            if (function && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
                crate_breakdown.phases[index].function = function;
        }
        if (!crate_breakdown.phases.front().function.Get()) return;
        const auto label = Hooks::FCallbackOptions{false, true, STR("SilverfishCoopPrivate"), STR("Exact stock crate opening phases")};
        crate_breakdown.observers = {
            Hooks::RegisterProcessLocalScriptFunctionPreCallback(
                [](Iteration& call, U::UObject* owner, U::FFrame& frame, void*) { crate_script_phase(call, owner, frame, false, 0); }, label),
            Hooks::RegisterProcessLocalScriptFunctionPostCallback(
                [](Iteration& call, U::UObject* owner, U::FFrame& frame, void*) { crate_script_phase(call, owner, frame, true, 0); }, label),
            Hooks::RegisterProcessInternalPreCallback(
                [](Iteration& call, U::UObject* owner, U::FFrame& frame, void*) { crate_script_phase(call, owner, frame, false, 1); }, label),
            Hooks::RegisterProcessInternalPostCallback(
                [](Iteration& call, U::UObject* owner, U::FFrame& frame, void*) { crate_script_phase(call, owner, frame, true, 1); }, label),
            Hooks::RegisterProcessEventPreCallback(
                [](Iteration& call, U::UObject* owner, U::UFunction* function, void* parameters) {
                    crate_native_phase(call, owner, function, parameters, false);
                }, label),
            Hooks::RegisterProcessEventPostCallback(
                [](Iteration& call, U::UObject* owner, U::UFunction* function, void* parameters) {
                    crate_native_phase(call, owner, function, parameters, true);
                }, label),
        };
        // Blueprint VM calls can bypass ProcessEvent. Such phases report zero
        // observations without installing a replacement native function thunk.
        for (std::size_t index = 0; index < crate_native_phases.size(); ++index)
        {
            auto* function = find<U::UFunction>(crate_native_phases[index]);
            if (function && function->HasAnyFunctionFlags(U::FUNC_Native) &&
                !function->HasAnyFunctionFlags(U::FUNC_Net) && !function->GetReturnProperty())
                crate_breakdown.phases[crate_script_count + index].function = function;
        }
        auto* open = find<U::UFunction>(
            STR("/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C:SendInteractionToActor"));
        crate_dispatch::arm(crate, seat.pawn.Get(), box, open,
                            U::Cast<U::UFunction>(crate_breakdown.phases.front().function.Get()));
    }

    std::string take_crate_breakdown(const Seat& seat, U::UObject* crate)
    {
        if (crate_breakdown.world.Get() != seat.world.Get() || crate_breakdown.pawn.Get() != seat.pawn.Get() ||
            crate_breakdown.crate.Get() != crate) return "stock_crate_breakdown_scope_unavailable";
        auto result = std::format("stock-crate-open-breakdown\t{}", crate_breakdown.finished ? 1 : 0);
        for (const auto& phase : crate_breakdown.phases)
            result.append(std::format("\t{}\t{}\t{}", phase.calls, phase.skipped, phase.elapsed_ns));
        result.append(crate_dispatch::result());
        retire_crate_breakdown();
        return result;
    }

    struct CrateFixtureFloor
    {
        U::UObject* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        U::UFunction* trace = find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        U::FObjectProperty* context = field<U::FObjectProperty>(trace, STR("WorldContextObject"));
        U::FStructProperty* start = field<U::FStructProperty>(trace, STR("Start"));
        U::FStructProperty* end = field<U::FStructProperty>(trace, STR("End"));
        U::FArrayProperty* ignore = field<U::FArrayProperty>(trace, STR("ActorsToIgnore"));
        U::FObjectProperty* ignored = ignore ? U::CastField<U::FObjectProperty>(ignore->GetInner()) : nullptr;
        U::FStructProperty* hit = field<U::FStructProperty>(trace, STR("OutHit"));
        U::FBoolProperty* self = field<U::FBoolProperty>(trace, STR("bIgnoreSelf"));
        U::FBoolProperty* found = trace ? U::CastField<U::FBoolProperty>(trace->GetReturnProperty()) : nullptr;
        U::UScriptStruct* hit_type = find<U::UScriptStruct>(STR("/Script/Engine.HitResult"));
        U::FStructProperty* point = field<U::FStructProperty>(hit_type, STR("ImpactPoint"));
        U::FStructProperty* normal = field<U::FStructProperty>(hit_type, STR("ImpactNormal"));

        bool qualified() const
        {
            const auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
            return library && library->HasAnyFlags(U::RF_ClassDefaultObject) && trace &&
                trace->GetOuterPrivate() == library->GetClassPrivate() && trace->HasAnyFunctionFlags(U::FUNC_Native) &&
                trace->GetNumParms() == 13 && trace->GetParmsSize() <= 512 &&
                context && start && end && vector && start->GetStruct().Get() == vector &&
                end->GetStruct().Get() == vector && start->GetSize() == sizeof(FixtureVector) &&
                end->GetSize() == sizeof(FixtureVector) && ignored && hit && hit_type && hit->GetStruct().Get() == hit_type &&
                self && found && point && normal && point->GetSize() == sizeof(FixtureVector) &&
                normal->GetSize() == sizeof(FixtureVector);
        }

        std::optional<double> ground(U::AActor* guest, U::UObject* host, U::UObject* crate, double x, double y,
                                     double top, double bottom) const
        {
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
            ignore->InitializeValue_InContainer(data);
            hit->InitializeValue_InContainer(data);
            const FixtureVector above{x, y, top}, below{x, y, bottom};
            context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), guest);
            std::memcpy(start->ContainerPtrToValuePtr<void>(data), above.data(), sizeof(above));
            std::memcpy(end->ContainerPtrToValuePtr<void>(data), below.data(), sizeof(below));
            self->SetPropertyValueInContainer(data, true);
            U::FScriptArrayHelper actors(ignore, ignore->ContainerPtrToValuePtr<void>(data));
            for (auto* actor : {static_cast<U::UObject*>(guest), host, crate})
                ignored->SetObjectPropertyValue(actors.GetRawPtr(actors.AddValue()), actor);
            library->ProcessEvent(trace, data);
            if (!found->GetPropertyValueInContainer(data)) return {};
            const auto* surface = hit->ContainerPtrToValuePtr<void>(data);
            FixtureVector position{}, direction{};
            std::memcpy(position.data(), point->ContainerPtrToValuePtr<void>(surface), sizeof(position));
            std::memcpy(direction.data(), normal->ContainerPtrToValuePtr<void>(surface), sizeof(direction));
            if (!std::isfinite(position[2]) || !std::isfinite(direction[2]) || direction[2] < .7 ||
                position[2] < bottom || position[2] >= top - 1.) return {};
            return position[2];
        }
    };

    std::string stock_crate_approach(U::AActor* guest, U::UObject* host, U::UObject* crate, U::UObject* box,
                                    const FixtureVector& point, bool retry, std::optional<int> exact_turn = {},
                                    std::optional<int> cabinet_turn = {}, bool side_access = false)
    {
        constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        auto* capsule = object_field(guest, STR("CapsuleComponent"));
        auto* camera = object_field(guest, STR("Camera"));
        auto* half = find<U::UFunction>(STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"));
        auto* result = half ? U::CastField<U::FFloatProperty>(half->GetReturnProperty()) : nullptr;
        const auto extent = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        CrateFixtureFloor ground;
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != guest ||
            !live(camera) || camera->GetOuterPrivate() != guest || !result ||
            half->GetOuterPrivate() != capsule->GetClassPrivate() || half->GetNumParms() != 1 ||
            half->GetParmsSize() != sizeof(float) || result->GetOffset_Internal() ||
            !half->HasAnyFunctionFlags(U::FUNC_Native) || !ground.qualified() || !extent || (*extent)[2] <= 0)
            return "crate_fixture_floor_probe_schema_unavailable";
        float half_height{};
        capsule->ProcessEvent(half, &half_height);
        if (!std::isfinite(half_height) || half_height < 20.f || half_height > 150.f)
            return "crate_fixture_stock_capsule_unavailable";
        const auto facing = guest->K2_GetActorRotation();
        const auto original = guest->K2_GetActorLocation();
        const auto forward = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:GetForwardVector"));
        double bearing = forward ? std::atan2((*forward)[1], (*forward)[0]) : 0.;
        if (cabinet_turn)
        {
            auto* actor = U::Cast<U::AActor>(crate);
            if (!actor || !exact(actor, silverfish::authored_loot::small_cabinet.actor_class))
                return "runtime_crate_fixture_cabinet_approach_schema_unavailable";
            const auto rotation = actor->K2_GetActorRotation();
            if (!std::isfinite(rotation.GetYaw()) ||
                !(std::abs(rotation.GetPitch()) <= 1. && std::abs(rotation.GetRoll()) <= 1.))
                return "runtime_crate_fixture_cabinet_approach_schema_unavailable";
            // Both closed stock doors face +local Y. Box forward points across the cabinet.
            bearing = (rotation.GetYaw() + 90. + *cabinet_turn) * std::numbers::pi / 180.;
        }
        constexpr std::array turns{0, 45, -45, 90, -90, 135, -135, 180};
        constexpr std::array distances{125., 155., 195., 225.};
        constexpr std::array cabinet_distances{95., 125., 155., 195.};
        unsigned floor_count{}, moves{};
        auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
        const auto publish = [&] {
            if (update && update->GetNumParms() == 0 && update->GetParmsSize() == 0 &&
                update->HasAnyFunctionFlags(U::FUNC_Native)) guest->ProcessEvent(update, nullptr);
        };
        for (const double distance : cabinet_turn || side_access ? cabinet_distances : distances)
        {
            for (int turn : turns)
            {
                if (cabinet_turn && turn) continue;
                if (exact_turn && (turn != *exact_turn || (!side_access && distance != 125.))) continue;
                const double angle = bearing + turn * std::numbers::pi / 180.;
                const double x = point[0] + distance * std::cos(angle), y = point[1] + distance * std::sin(angle);
                if (retry && std::hypot(x - original.X(), y - original.Y()) < 65.) continue;
                const auto floor = ground.ground(guest, host, crate, x, y, point[2] + 135., point[2] - 235.);
                if (!floor) continue;
                ++floor_count;
                const double z = *floor + half_height + 2.;
                if (!guest->K2_TeleportTo(U::FVector{x, y, z}, facing)) continue;
                ++moves;
                const auto actual = guest->K2_GetActorLocation();
                const auto eye = zone_fixture_vector(camera, location);
                if (!eye || (!cabinet_turn && !side_access && (*eye)[2] <= point[2] + (*extent)[2] + 12.) ||
                    std::hypot(actual.X() - x, actual.Y() - y, actual.Z() - z) > 18. ||
                    std::hypot((*eye)[0] - point[0], (*eye)[1] - point[1], (*eye)[2] - point[2]) > 235. ||
                    ((cabinet_turn || side_access) && std::hypot((*eye)[0] - point[0], (*eye)[1] - point[1],
                                               (*eye)[2] - point[2]) < 40.)) continue;
                publish();
                return "stock_crate_approach_positioned";
            }
        }
        if (moves)
        {
            if (!guest->K2_TeleportTo(original, facing)) return "crate_fixture_stock_approach_rollback_failed";
            publish();
        }
        return std::format("crate_fixture_stock_approach_not_found:floor={},teleports={}", floor_count, moves);
    }

    struct StockTrunkApproach
    {
        U::FWeakObjectPtr world, driver, pawn, guest, connection;
        U::FVector position, guest_position;
        U::FRotator facing, guest_facing;
    };
    StockTrunkApproach stock_trunk_approach;

    std::string stock_container_probe(const Seat& seat, std::string_view request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const auto split = request.find('|');
        const auto verb = request.substr(0, split);
        const bool host = role == Role::host;
        if (!stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != object_field(pawn, STR("Save")))
            return "stock-trunk-seat-unavailable";
        const bool same_stage = stock_trunk_approach.world.Get() == world &&
            stock_trunk_approach.driver.Get() == seat.driver.Get() && stock_trunk_approach.pawn.Get() == pawn;
        if (verb == "trunk-restore" && split == request.npos && host)
        {
            if (!same_stage) return "stock-trunk-restore-scope-unavailable";
            const auto scope = stock_trunk_approach;
            const auto roster = session::observe_host_roster(world, stock_crossroads_crate_map, seat.controller.Get(), pawn, 1);
            if (!roster.roster || roster.roster->guests.size() != 1 || roster.roster->driver != scope.driver.Get())
                return "stock-trunk-restore-roster-unavailable";
            const auto& peer = roster.roster->guests.front();
            if (!peer.pawn || peer.state != session::RosterMemberState::ready ||
                peer.pawn != scope.guest.Get() || peer.connection != scope.connection.Get())
                return "stock-trunk-restore-guest-changed";
            if (!pawn->K2_TeleportTo(scope.position, scope.facing) ||
                !stock_fixture_restore_guest_pose(seat, peer.pawn, scope.guest_position, scope.guest_facing))
                return "stock-trunk-restore-unavailable";
            const auto actual = pawn->K2_GetActorLocation();
            const auto position = scope.position;
            if (std::hypot(actual.X() - position.X(), actual.Y() - position.Y(), actual.Z() - position.Z()) >= 35.)
                return "stock-trunk-restore-position-mismatch";
            const auto guest_position = peer.pawn->K2_GetActorLocation();
            stock_trunk_approach = {};
            return std::format("stock-trunk-restored\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}",
                actual.X(), actual.Y(), actual.Z(), guest_position.X(), guest_position.Y(), guest_position.Z());
        }
        if (split == request.npos) return "stock-trunk-argument";
        const auto target = request.substr(split + 1);
        const auto extra = target.find('|');
        const auto leaf = target.substr(0, extra);
        using namespace silverfish::authored_loot;
        const StockClass* type{};
        if (leaf == "StaticMeshActor_1937") type = &car_02;
        else if (leaf == "StaticMeshActor_488" || leaf == "Loot_Car_01_BP_C_1" ||
                 leaf == "Loot_Car_01_BP_C_3" || leaf == "Loot_Car_01_BP_C_5") type = &car_01;
        else if (leaf == "Loot_Dumpster_BP_C_1" || leaf == "Loot_Dumpster_BP_C_3") type = &dumpster;
        else if (leaf == "LootLocker_Small_BP_C_2" || leaf == "LootLocker_Small_BP_C_3") type = &small_locker;
        if (!type) return "stock-trunk-unknown-placement";
        const auto path = world->GetPathName() + STR(":PersistentLevel.") + RC::to_wstring(leaf).c_str();
        auto* crate = find<U::UObject>(path.c_str());
        const auto* profile = silverfish::shared_loot::authored_profile(crate);
        if (!profile || profile->stock_class != type || !exact(crate, type->actor_class) ||
            silverfish::shared_loot::authored_crate_world(crate) != world || crate->GetPathName() != path ||
            !crate->HasAnyFlags(U::RF_WasLoaded)) return "stock-trunk-exact-placement-unavailable";
        const auto name = RC::to_utf8_string(crate->GetFullName());
        auto* looted = field<U::FBoolProperty>(crate, STR("Looted"));
        auto* locked = field<U::FBoolProperty>(crate, STR("Locked"));
        auto* lid = object_field(crate, STR("SM_Prop_Cabinet_Small_Door_01"));
        auto* angles = field<U::FStructProperty>(lid, STR("RelativeRotation"));
        auto* box = object_field(crate, STR("Box"));
        if ((!locked && type != &dumpster) || !looted || !exact(lid, STR("/Script/Engine.StaticMeshComponent")) ||
            lid->GetOuterPrivate() != crate || !angles || angles->GetSize() != sizeof(U::FRotator) ||
            angles->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator")))
            return "stock-trunk-state-schema-unavailable";

        const bool opened = looted->GetPropertyValueInContainer(crate);
        const bool secured = locked && locked->GetPropertyValueInContainer(crate);
        if (verb == "trunk-prepare-unlocked" && extra == target.npos && type == &small_locker && !opened)
        {
            locked->SetPropertyValueInContainer(crate, false);
            return locked->GetPropertyValueInContainer(crate) ? "stock-locker-staging-unverified" : "stock-locker-staged-unlocked";
        }
        auto* box_type = find<U::UClass>(stock_box_type);
        if (!box_type) return "stock-trunk-box-schema-unavailable";
        const auto boxes = static_cast<U::AActor*>(crate)->K2_GetComponentsByClass(box_type);
        if (boxes.Num() < 0 || boxes.Num() > 16) return "stock-trunk-box-count-unavailable";
        const bool owned_box = exact(box, stock_box_type) && box->GetOuterPrivate() == crate &&
            std::ranges::find(boxes, box) != boxes.end();
        int collision = 0;
        if (owned_box)
        {
            namespace reflected = silverfish::weather_reflection;
            reflected::Call query{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
            auto* mode = query.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
            if (!mode) return "stock-trunk-collision-schema-unavailable";
            query.invoke(box);
            collision = mode->GetPropertyValueInContainer(query.data.data());
        }
        if (verb == "trunk-view" && extra == target.npos)
        {
            const auto pose = *angles->ContainerPtrToValuePtr<U::FRotator>(lid);
            return std::format("stock-trunk-view\t{}\t{}\t{}\t{}\t{:.6f}\t{:.6f}\t{:.6f}", name,
                secured ? 1 : 0, opened ? 1 : 0, collision, pose.GetPitch(), pose.GetYaw(), pose.GetRoll());
        }
        if (opened || secured || !owned_box || !collision)
            return "stock-trunk-press-unavailable";
        const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return "stock-trunk-location-unavailable";
        const bool side_access = type == &small_locker || type == &dumpster;
        if (!host && verb == "trunk-guest-press" && extra == target.npos && side_access)
            return std::string(silverfish::stock_door_fixture::press(pawn, box, *center, stock_crate_flag));
        if (!host || extra == target.npos) return "stock-trunk-press-unavailable";
        const auto argument = target.substr(extra + 1);
        if (verb == "trunk-stage")
        {
            const auto roster = session::observe_host_roster(world, stock_crossroads_crate_map, seat.controller.Get(), pawn, 1);
            if (same_stage || !roster.roster || roster.roster->guests.size() != 1 ||
                roster.roster->driver != seat.driver.Get()) return "stock-trunk-stage-roster-unavailable";
            const auto& peer = roster.roster->guests.front();
            if (!peer.pawn || peer.state != session::RosterMemberState::ready || peer.pawn_name != argument ||
                !bool_field(peer.pawn, STR("Dead"), false)) return "stock-trunk-stage-guest-unavailable";
            const auto grounded = [](U::AActor* actor) {
                auto* movement = object_field(actor, STR("CharacterMovement"));
                auto* mode = field<U::FByteProperty>(movement, STR("MovementMode"));
                return exact(movement, STR("/Script/Engine.CharacterMovementComponent")) &&
                    movement->GetOuterPrivate() == actor && mode &&
                    (mode->GetPropertyValueInContainer(movement) == 1 || mode->GetPropertyValueInContainer(movement) == 2);
            };
            if (!grounded(pawn) || !grounded(peer.pawn)) return "stock-trunk-original-pose-unavailable";
            stock_trunk_approach = {world, seat.driver, pawn, peer.pawn, peer.connection,
                pawn->K2_GetActorLocation(), peer.pawn->K2_GetActorLocation(),
                pawn->K2_GetActorRotation(), peer.pawn->K2_GetActorRotation()};
            const auto staged = stock_crate_approach(peer.pawn, pawn, crate, box, *center, false, {}, {}, side_access);
            if (staged != "stock_crate_approach_positioned") return staged;
            if (!stock_fixture_publish_guest_pose(seat, peer.pawn)) return "stock-trunk-guest-position-unavailable";
            const auto position = peer.pawn->K2_GetActorLocation();
            const auto origin = stock_trunk_approach.guest_position;
            return std::format("stock-trunk-staged\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}",
                position.X(), position.Y(), position.Z(), origin.X(), origin.Y(), origin.Z());
        }

        if (verb != "trunk-press" || !same_stage) return "stock-trunk-press-unavailable";
        constexpr std::array<std::string_view, 8> turns{"0", "45", "-45", "90", "-90", "135", "-135", "180"};
        constexpr std::array degrees{0, 45, -45, 90, -90, 135, -135, 180};
        const auto direction = std::ranges::find(turns, argument);
        if (direction == turns.end()) return "stock-trunk-approach-unavailable";
        const auto placed = stock_crate_approach(pawn, pawn, crate, box, *center, false, degrees[direction - turns.begin()], {}, side_access);
        if (placed != "stock_crate_approach_positioned") return placed;
        return std::string(silverfish::stock_door_fixture::press_host(pawn, box, *center, stock_crate_flag));
    }

    std::string stock_crate_pickup(const Seat& seat, std::string_view actor_name)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        const auto separator = actor_name.find(' ');
        const auto prefix = RC::to_utf8_string(world->GetPathName()) + ":PersistentLevel.";
        if (separator == actor_name.npos || !actor_name.substr(separator + 1).starts_with(prefix))
            return "crate_fixture_pickup_scope_unavailable";
        auto* item = find<U::UObject>(RC::to_wstring(actor_name.substr(separator + 1)).c_str());
        if (!live(item) || RC::to_utf8_string(item->GetFullName()) != actor_name ||
            !silverfish::native_guest_drop_projection::owns_actor(item))
            return "crate_fixture_pickup_replica_unavailable";
        auto* box = object_field(item, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != item)
            return "crate_fixture_pickup_box_unavailable";
        const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return "crate_fixture_pickup_center_unavailable";
        const auto point = pawn->K2_GetActorLocation();
        const double x = point.X() - (*center)[0], y = point.Y() - (*center)[1], length = std::hypot(x, y);
        if (!std::isfinite(length) || length > 380) return "crate_fixture_pickup_outside_exact_approach";
        // Keep the real approach's direction if the chosen stack landed outside reach.
        if (length > 125)
        {
            const U::FVector approach{(*center)[0] + x * 95. / length, (*center)[1] + y * 95. / length, point.Z()};
            if (!pawn->K2_TeleportTo(approach, pawn->K2_GetActorRotation()))
                return "crate_fixture_pickup_stock_approach_unavailable";
        }
        return std::string(silverfish::stock_door_fixture::press(pawn, box, *center, stock_crate_flag));
    }

    std::string stock_crate_inventory(const Seat& seat, std::string_view identity)
    {
        auto* save = object_field(seat.pawn.Get(), STR("Save"));
        if (!live(save) || save != object_field(seat.instance.Get(), STR("SaveSlot_Ref")) ||
            !silverfish::native_guest_item::inventory_bootstrap_ready(save))
            return "crate_fixture_pickup_stock_save_unavailable";
        auto* list = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = list ? U::CastField<U::FStructProperty>(list->GetInner()) : nullptr;
        auto* layout = row ? row->GetStruct().Get() : nullptr;
        auto* guid = field<U::FStructProperty>(layout, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        if (identity.size() != 32 || !guid || guid->GetSize() != 16 ||
            guid->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")))
            return "crate_fixture_pickup_stock_schema_unavailable";
        U::FScriptArrayHelper rows(list, list->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() > 4096) return "crate_fixture_pickup_stock_schema_unavailable";
        const void* match{};
        for (int i = 0; i < rows.Num(); ++i)
        {
            const auto* value = rows.GetRawPtr(i);
            std::array<std::uint32_t, 4> words{};
            std::memcpy(words.data(), guid->ContainerPtrToValuePtr<void>(value), sizeof(words));
            if (std::format("{:08X}{:08X}{:08X}{:08X}", words[0], words[1], words[2], words[3]) != identity) continue;
            if (match) return "crate_fixture_pickup_duplicate_stock_guid";
            match = value;
        }
        if (!match) return "crate_fixture_pickup_stock_guid_absent";
        U::FString text;
        row->ExportTextItem_Direct(text, match, nullptr, save, U::PPF_Delimited);
        if (text.Len() < 2 || text.Len() > 8192) return "crate_fixture_pickup_stock_export_unavailable";
        const auto bytes = RC::to_utf8_string(std::wstring_view{*text, static_cast<std::size_t>(text.Len())});
        if (bytes.size() > 8192 || bytes.find_first_of("\r\n\t") != std::string::npos)
            return "crate_fixture_pickup_stock_export_unavailable";
        return "inventory\t" + bytes;
    }

    bool stock_runtime_crate_fixture_enabled()
    {
        return stock_crate_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_RUNTIME_CRATE_PROOF");
    }

    struct RuntimeCrateFixture
    {
        U::FWeakObjectPtr world, crate, guest, level;
        U::FVector original;
        U::FRotator facing;
        std::optional<std::pair<U::FVector, U::FRotator>> open_approach;
        bool cabinet{};
    } runtime_crate_fixture;

    struct CabinetOpeningStance
    {
        U::FWeakObjectPtr world, pawn, save, driver, camera, level;
        std::string crate;
        U::FVector position;
        FixtureVector eye{};
        FixtureVector pickup_target{};
        bool focused{}, terminal{};
    } cabinet_opening_stance;

    constexpr double cabinet_pickup_stance_tolerance = 3.;

    std::string runtime_cabinet_ground(U::AActor* pawn)
    {
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        auto* mode = field<U::FByteProperty>(movement, STR("MovementMode"));
        if (!exact(movement, STR("/Script/Engine.CharacterMovementComponent")) ||
            movement->GetOuterPrivate() != pawn || !mode ||
            !bool_field(pawn, STR("Dead"), false))
            return "runtime_crate_fixture_cabinet_ground_schema_unavailable";
        const auto value = mode->GetPropertyValueInContainer(movement);
        if (value != 1 && value != 2) return "runtime_crate_fixture_cabinet_waiting_ground";
        const auto position = pawn->K2_GetActorLocation();
        if (!std::isfinite(position.X()) || !std::isfinite(position.Y()) || !std::isfinite(position.Z()))
            return "runtime_crate_fixture_cabinet_ground_schema_unavailable";
        return std::format("runtime-crate-cabinet-ground\t{}\t{}\t{:.6f}\t{:.6f}\t{:.6f}",
            RC::to_utf8_string(pawn->GetFullName()), value, position.X(), position.Y(), position.Z());
    }

    bool runtime_fixture_class(U::UObject* actor)
    {
        return exact(actor, silverfish::authored_loot::toolbox.actor_class) ||
            exact(actor, silverfish::authored_loot::small_cabinet.actor_class);
    }

    std::string stock_small_cabinet_roll_setup(U::UObject* crate, bool host)
    {
        constexpr auto item_base_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
        constexpr double prepared_value = 128.;
        auto* item_base = find<U::UClass>(item_base_path);
        auto* ammo = find<U::UClass>(runtime_cabinet_ammo_class);
        auto* ammo_defaults = ammo ? ammo->GetClassDefaultObject().Get() : nullptr;
        const auto item_value = field<U::FIntProperty>(ammo_defaults, STR("Value"));
        const auto item_units = field<U::FIntProperty>(ammo_defaults, STR("Ammo"));
        if (!item_base || !ammo || !ammo->IsChildOf(item_base) || !ammo_defaults ||
            !ammo_defaults->HasAnyFlags(U::RF_ClassDefaultObject) || ammo_defaults->GetClassPrivate() != ammo ||
            !item_value || !item_units ||
            !bool_field(ammo_defaults, STR("Stacks"), true) ||
            item_value->GetPropertyValueInContainer(ammo_defaults) != 3 ||
            item_units->GetPropertyValueInContainer(ammo_defaults) != 9)
            return "runtime_crate_fixture_cabinet_ammo_schema_unavailable";
        constexpr int item_expected_value = 3 * 9;
        static_assert(prepared_value * .25 > item_expected_value);

        constexpr auto spawner_class = STR("/Game/Classes/Actors/Lootables/Loot_Spawner.Loot_Spawner_C");
        constexpr std::array spawner_names{STR("Loot_Spawner"), STR("Loot_Spawner1"),
            STR("Loot_Spawner2"), STR("Loot_Spawner3")};
        auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
        for (const auto* name : spawner_names)
        {
            auto* child = object_field(crate, name);
            auto* size = field<U::FStructProperty>(child, STR("Size"));
            if (!exact(child, spawner_class) || child->GetOuterPrivate() != crate ||
                object_field(child, STR("Container")) != crate || !size ||
                !vector || size->GetStruct().Get() != vector || size->GetSize() != sizeof(FixtureVector))
                return "runtime_crate_fixture_cabinet_spawner_size_schema_unavailable";
            FixtureVector dimensions{};
            std::memcpy(dimensions.data(), size->ContainerPtrToValuePtr<void>(child), sizeof(dimensions));
            // The cooked pistol-ammo root Box has half extents 9.30203, 6, 3. Qualify a
            // generous fit in each live stock slot even when its authored transform rotates the item.
            if (!std::ranges::all_of(dimensions, [](double axis) { return 12. <= axis && axis <= 100.; }))
                return "runtime_crate_fixture_cabinet_ammo_fit_unverified";
        }

        auto* defaults = crate->GetClassPrivate()->GetClassDefaultObject().Get();
        auto* expected = field<U::FDoubleProperty>(crate, STR("SpawnerExpectedValue"));
        auto* spawned = field<U::FIntProperty>(crate, STR("SpawnedValue"));
        auto* table = field<U::FMapProperty>(crate, STR("Loot Table_Items"));
        auto* key = table ? U::CastField<U::FClassProperty>(table->GetKeyProp()) : nullptr;
        auto* weight = table ? U::CastField<U::FDoubleProperty>(table->GetValueProp()) : nullptr;
        if (!defaults || defaults == crate || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            defaults->GetClassPrivate() != crate->GetClassPrivate() ||
            !expected || expected->GetSize() != sizeof(double) ||
            !spawned || spawned->GetPropertyValueInContainer(crate) != 0 ||
            !table || table->GetSize() != sizeof(U::FScriptMap) ||
            !key || key->GetMetaClass().Get() != item_base || key->GetSize() != sizeof(void*) ||
            key->GetArrayDim() != 1 || key->GetOffset_Internal() != 0 ||
            !weight || weight->GetArrayDim() != 1 || weight->GetSize() != sizeof(double))
            return "runtime_crate_fixture_cabinet_table_schema_unavailable";
        const auto previous = expected->GetPropertyValueInContainer(crate);
        if (!std::isfinite(previous) || previous <= 0. || previous >= prepared_value)
            return "runtime_crate_fixture_cabinet_expected_value_preimage_changed";
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            weight->GetSize(), weight->GetMinAlignment());
        if (weight->GetOffset_Internal() != 0 && weight->GetOffset_Internal() != layout.ValueOffset)
            return "runtime_crate_fixture_cabinet_table_pair_layout_unavailable";
        auto* active = table->ContainerPtrToValuePtr<U::FScriptMap>(crate);
        const auto* default_table = table->ContainerPtrToValuePtr<U::FScriptMap>(defaults);
        const auto count = active->Num();
        const auto maximum = active->GetMaxIndex();
        if (active == default_table || count < 2 || count > maximum || maximum > 128)
            return "runtime_crate_fixture_cabinet_table_count_unavailable";

        int selected = -1;
        double selected_weight{};
        std::vector<int> other_rows;
        std::vector<std::pair<std::string, double>> preimage;
        for (int index = 0; index < maximum; ++index)
        {
            if (!active->IsValidIndex(index)) continue;
            const auto* entry = static_cast<const std::byte*>(active->GetData(index, layout));
            auto* cls = entry ? U::Cast<U::UClass>(key->GetObjectPropertyValue(entry)) : nullptr;
            if (!live(cls) || !cls->IsChildOf(item_base))
                return "runtime_crate_fixture_cabinet_table_item_unavailable";
            const auto row_weight = weight->GetPropertyValue(entry + layout.ValueOffset);
            if (!std::isfinite(row_weight) || row_weight < 0. || row_weight > 1024.)
                return "runtime_crate_fixture_cabinet_table_weight_unavailable";
            preimage.emplace_back(RC::to_utf8_string(cls->GetPathName()), row_weight);
            if (cls == ammo)
            {
                if (selected >= 0) return "runtime_crate_fixture_cabinet_ammo_duplicate";
                selected = index;
                selected_weight = row_weight;
            }
            else other_rows.push_back(index);
        }
        if (selected < 0 || selected_weight <= 0. || static_cast<int>(preimage.size()) != count)
            return "runtime_crate_fixture_cabinet_ammo_missing";
        std::ranges::sort(preimage);
        std::uint64_t table_signature = 14695981039346656037ull;
        for (const auto& [path, value] : preimage)
            for (const unsigned char byte : std::format("{}\t{:.17g}\n", path, value))
                table_signature = (table_signature ^ byte) * 1099511628211ull;

        if (!host)
        {
            // Scope the deterministic draw to this disposable guest instance. Preserve the original
            // positive stock row, and let the normal stock graph accept, position and spawn it.
            for (const auto index : other_rows) active->RemoveAt(index, layout);
            const auto* kept = active->IsValidIndex(selected)
                ? static_cast<const std::byte*>(active->GetData(selected, layout)) : nullptr;
            if (active->Num() != 1 || !kept || key->GetObjectPropertyValue(kept) != ammo ||
                weight->GetPropertyValue(kept + layout.ValueOffset) != selected_weight)
                return "runtime_crate_fixture_cabinet_table_readback_unverified";
            expected->SetPropertyValueInContainer(crate, prepared_value);
        }
        const auto current = expected->GetPropertyValueInContainer(crate);
        if (current != (host ? previous : prepared_value))
            return "runtime_crate_fixture_cabinet_expected_value_readback_unverified";
        return std::format("runtime-crate-cabinet-roll-setup\t{}\t{}\t{:.17g}\t{}\t{:.17g}\t{:.17g}\t{}\t{}\t{:016x}",
            host ? "host" : "guest", RC::to_utf8_string(runtime_cabinet_ammo_class), selected_weight, item_expected_value,
            previous, current, count, active->Num(), table_signature);
    }

    std::string stock_small_cabinet_doors(U::UObject* cabinet)
    {
        if (!exact(cabinet, silverfish::authored_loot::small_cabinet.actor_class))
            return "runtime_crate_fixture_cabinet_actor_unavailable";
        constexpr std::array door_names{
            STR("SM_Prop_Cabinet_Small_Door_01"), STR("SM_Prop_Cabinet_Small_Door_02")};
        auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
        auto* rotator = find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator"));
        const auto* pitch = field<U::FDoubleProperty>(rotator, STR("Pitch"));
        const auto* yaw = field<U::FDoubleProperty>(rotator, STR("Yaw"));
        const auto* roll = field<U::FDoubleProperty>(rotator, STR("Roll"));
        if (!pitch || pitch->GetOffset_Internal() != 0 || !yaw || yaw->GetOffset_Internal() != sizeof(double) ||
            !roll || roll->GetOffset_Internal() != 2 * sizeof(double))
            return "runtime_crate_fixture_cabinet_rotation_schema_unavailable";
        std::string report{"runtime-crate-cabinet-doors"};
        for (const auto* name : door_names)
        {
            auto* door = object_field(cabinet, name);
            auto* location = field<U::FStructProperty>(door, STR("RelativeLocation"));
            auto* rotation = field<U::FStructProperty>(door, STR("RelativeRotation"));
            FixtureVector offset{}, angles{};
            if (!exact(door, STR("/Script/Engine.StaticMeshComponent")) || door->GetOuterPrivate() != cabinet ||
                !location || !rotation || !vector || !rotator || location->GetStruct().Get() != vector ||
                rotation->GetStruct().Get() != rotator || location->GetSize() != sizeof(offset) ||
                rotation->GetSize() != sizeof(angles)) return "runtime_crate_fixture_cabinet_door_schema_unavailable";
            std::memcpy(offset.data(), location->ContainerPtrToValuePtr<void>(door), sizeof(offset));
            std::memcpy(angles.data(), rotation->ContainerPtrToValuePtr<void>(door), sizeof(angles));
            if (!std::ranges::all_of(offset, [](double value) { return std::isfinite(value); }) ||
                !std::ranges::all_of(angles, [](double value) { return std::isfinite(value); }))
                return "runtime_crate_fixture_cabinet_door_pose_unavailable";
            report.append(std::format("\t{:.3f},{:.3f},{:.3f}\t{:.3f},{:.3f},{:.3f}",
                offset[0], offset[1], offset[2], angles[0], angles[1], angles[2]));
        }
        return report;
    }

    std::string stock_runtime_crate_pickup(const Seat& seat, const ZoneFixtureRequest& request, U::UWorld* world,
        U::AActor* pawn, std::string_view verb, std::string_view name)
    {
        const bool cabinet_check = verb == "cabinet-pickup-check", cabinet_press = verb == "cabinet-pickup-press";
        const bool cabinet = cabinet_check || cabinet_press;
        auto& opening = cabinet_opening_stance;
        std::optional<FixtureVector> eye;
        if (cabinet)
        {
            auto* camera = object_field(pawn, STR("Camera"));
            if (opening.world.Get() != world || opening.pawn.Get() != pawn ||
                !live(opening.save.Get()) || opening.save.Get() != object_field(pawn, STR("Save")) ||
                !live(opening.driver.Get()) || opening.driver.Get() != seat.driver.Get() ||
                !live(camera) || camera->GetOuterPrivate() != pawn || opening.camera.Get() != camera ||
                opening.terminal || (cabinet_press && !opening.focused))
                return "runtime_crate_fixture_cabinet_pickup_stance_unavailable";
            auto* crate = U::Cast<U::AActor>(silverfish::shared_loot::find_resident_crate(world, opening.crate));
            if (!live(crate) || !bool_field(crate, STR("Looted"), true))
                return "runtime_crate_fixture_cabinet_pickup_owner_waiting";
            if (!exact(crate, silverfish::authored_loot::small_cabinet.actor_class) ||
                crate->GetLevel() != opening.level.Get() || !stock_fixture_stream_actor(crate, world, 1))
                return "runtime_crate_fixture_cabinet_pickup_stance_unavailable";
            eye = zone_fixture_vector(camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            const auto position = pawn->K2_GetActorLocation();
            const auto& expected = opening.position;
            if (!eye || !(std::hypot(position.X() - expected.X(), position.Y() - expected.Y(), position.Z() - expected.Z())
                          <= cabinet_pickup_stance_tolerance) ||
                !(std::hypot((*eye)[0] - opening.eye[0], (*eye)[1] - opening.eye[1], (*eye)[2] - opening.eye[2])
                  <= cabinet_pickup_stance_tolerance))
                return std::format("runtime_crate_fixture_cabinet_pickup_stance_waiting\t{:.6f},{:.6f},{:.6f}\t{}",
                    position.X(), position.Y(), position.Z(), eye
                        ? std::format("{:.6f},{:.6f},{:.6f}", (*eye)[0], (*eye)[1], (*eye)[2]) : "-");
        }
        if (verb == "nearby-close" && name.empty()) return stock_runtime_crate_nearby(seat, world, "close", {});
        auto* item = stock_drop_actor(world, name);
        if (!item || !silverfish::native_guest_drop_projection::owns_actor(item))
            return "runtime_crate_fixture_pickup_projection_unavailable";
        if (cabinet && !exact(item, runtime_cabinet_ammo_class))
            return "runtime_crate_fixture_cabinet_pickup_item_unavailable";
        if (verb == "nearby-open") return stock_runtime_crate_nearby(seat, world, "open", name);
        if (verb == "nearby-pickup") return stock_runtime_crate_nearby(seat, world, "pickup", name);

        auto* box = object_field(item, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != item)
            return "runtime_crate_fixture_pickup_box_unavailable";
        const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return "runtime_crate_fixture_pickup_center_unavailable";
        if (cabinet_press && !(std::hypot((*center)[0] - opening.pickup_target[0],
            (*center)[1] - opening.pickup_target[1], (*center)[2] - opening.pickup_target[2]) <= .5))
            return std::format("runtime_crate_fixture_cabinet_pickup_target_changed\t{:.6f},{:.6f},{:.6f}",
                (*center)[0], (*center)[1], (*center)[2]);
        const bool focus_only = cabinet_check || verb.starts_with("pickup-check-");
        const bool exact_approach = !cabinet && (focus_only || verb.starts_with("pickup-press-"));
        if (exact_approach && session::world_package(world) != stock_crossroads_crate_map)
            return "runtime_crate_fixture_pickup_focus_scope_unavailable";
        const bool approach_only = verb.starts_with("pickup-approach-");
        const auto side = approach_only ? verb.substr(16) : verb.starts_with("pickup-focus-") ? verb.substr(13) : "";
        std::string placement = "current";
        if (exact_approach)
        {
            constexpr std::array turns{0, 45, -45, 90, -90, 135, -135, 180};
            const auto angle = verb.substr(std::string_view{"pickup-check-"}.size());
            if (angle.size() != 1 || angle.front() < '0' || angle.front() > '7')
                return "runtime_crate_fixture_pickup_verb_unavailable";
            placement = stock_crate_approach(pawn, pawn, item, box, *center, false,
                                            turns[static_cast<std::size_t>(angle.front() - '0')]);
            if (placement != "stock_crate_approach_positioned") return placement;
        }
        else if (side.size() == 1 && side.front() >= '0' && side.front() <= '3')
        {
            std::size_t next = static_cast<std::size_t>(side.front() - '0');
            ZoneFixtureRequest local{request.token, "local", request.action, request.serial};
            placement = stock_board_approach(seat, local, item, *center, "runtime-crate-pickup-positioned", &next);
            if (approach_only || !placement.starts_with("runtime-crate-pickup-positioned\t")) return placement;
        }
        else if (!cabinet && verb != "pickup-focus") return "runtime_crate_fixture_pickup_verb_unavailable";

        const auto location = pawn->K2_GetActorLocation();
        std::string hit = "none";
        const auto result = focus_only ? silverfish::stock_door_fixture::focus_only(pawn, box, *center, stock_crate_flag, hit)
            : silverfish::stock_door_fixture::press_with_focus(pawn, box, *center, stock_crate_flag, hit);
        if (cabinet)
        {
            if (cabinet_check && result == "stock_focus_matched")
            {
                opening.pickup_target = *center;
                opening.focused = true;
            }
            if (cabinet_press && (result == "stock_interact_pressed" || result == "door_fixture_input_owner_changed" ||
                result == "door_fixture_exact_press_not_recorded")) opening.terminal = true;
            return std::format("runtime-crate-cabinet-pickup-focus\t{}\t{}\t{:.6f},{:.6f},{:.6f}\t"
                "{:.6f},{:.6f},{:.6f}\t{:.6f},{:.6f},{:.6f}", result, hit,
                location.X(), location.Y(), location.Z(), (*center)[0], (*center)[1], (*center)[2],
                (*eye)[0], (*eye)[1], (*eye)[2]);
        }
        return std::format("runtime-crate-pickup-focus\t{}\t{}\t{:.1f},{:.1f},{:.1f}\t{:.1f},{:.1f},{:.1f}",
            result, hit, location.X(), location.Y(), location.Z(), (*center)[0], (*center)[1], (*center)[2]);
    }

    std::string spawn_runtime_crate_fixture(const Seat& seat, U::UWorld* world, U::AActor* pawn,
        std::string_view map, bool streamed, bool cabinet)
    {
        const auto path = world->GetPathName() + STR(":PersistentLevel.LootCrate_Small_BP_C_1");
        auto* anchor = !streamed ? U::Cast<U::AActor>(find<U::UObject>(path.c_str())) : nullptr;
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
        if (streamed) anchor = U::Cast<U::AActor>(stock_streamed_door_actor(seat));
#endif
        if (!live(anchor) || !anchor->HasAnyFlags(U::RF_WasLoaded)) return "runtime_crate_fixture_authored_anchor_unavailable";
        if (streamed)
        {
            if (!stock_fixture_stream_level(anchor, world)) return "runtime_crate_fixture_anchor_stream_level_unavailable";
            auto* role = field<U::FByteProperty>(anchor, STR("Role"));
            if (!role || role->GetPropertyValueInContainer(anchor) != 3)
                return "runtime_crate_fixture_anchor_stream_authority_unavailable";
        }
        else if (!stock_actor(anchor, world, 3) || anchor->GetPathName() != path ||
            silverfish::shared_loot::authored_crate_world(anchor) != world)
            return "runtime_crate_fixture_anchor_persistent_scope_unavailable";
        // The placed crate's stock ClearLoot removes its interaction box. Stage around
        // the surviving actor root so this check can follow the ordinary crate claim.
        auto* reference = object_field(anchor, streamed ? STR("Box_Knob") : STR("RootComponent"));
        if (!live(reference) || reference->GetOuterPrivate() != anchor ||
            (streamed && !exact(reference, stock_box_type)))
            return "runtime_crate_fixture_anchor_component_unavailable";
        const auto center = zone_fixture_vector(reference, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return "runtime_crate_fixture_anchor_center_unavailable";
        double bearing{};
        double radius{205.};
        if (streamed)
        {
            const auto forward = zone_fixture_vector(reference, STR("/Script/Engine.SceneComponent:GetForwardVector"));
            const auto extent = zone_fixture_vector(reference, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
            if (!forward || !extent || std::hypot((*forward)[0], (*forward)[1]) < .9 ||
                (*extent)[0] <= 0 || (*extent)[1] <= 0)
                return "runtime_crate_fixture_anchor_geometry_unavailable";
            bearing = std::atan2((*forward)[1], (*forward)[0]);
            radius = std::clamp(std::max((*extent)[0], (*extent)[1]) + 145., 185., 235.);
        }
        const auto roster = session::observe_host_roster(world, map, seat.controller.Get(), pawn, 1);
        if (!roster.roster || roster.roster->guests.size() != 1 ||
            roster.roster->guests.front().state != session::RosterMemberState::ready)
            return "runtime_crate_fixture_spawn_roster_unavailable";
        auto* peer = roster.roster->guests.front().pawn;
        if (!stock_actor(peer, world, 3)) return "runtime_crate_fixture_spawn_guest_unavailable";

        const auto& family = cabinet ? silverfish::authored_loot::small_cabinet : silverfish::authored_loot::toolbox;
        auto* type = load_fixture_item_class(family.actor_class, cabinet
            ? STR("/Game/Classes/Actors/Lootables/LootCabnet_Small_BP.LootCabnet_Small_BP")
            : STR("/Game/Classes/Actors/Lootables/Loot_ToolBox_BP.Loot_ToolBox_BP"));
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        if (!defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !field<U::FBoolProperty>(defaults, STR("GuaranteeSpawn")))
            return "runtime_crate_fixture_stock_container_defaults_unavailable";
        const bool guarantee = bool_field(defaults, STR("GuaranteeSpawn"), true);
        if (!cabinet && !guarantee) return "runtime_crate_fixture_stock_toolbox_defaults_unavailable";

        CrateFixtureFloor floor;
        if (!floor.qualified()) return "runtime_crate_fixture_spawn_floor_schema_unavailable";
        constexpr std::array turns{0, 45, -45, 90, -90, 135, -135, 180};
        // ESpawnActorCollisionHandlingMethod::AdjustIfPossibleButDontSpawnIfColliding.
        constexpr std::uint8_t safe_spawn = 3;
        unsigned floors{}, spawns{};
        std::string_view spawn_failure = "none";
        for (const auto turn : turns)
        {
            const auto angle = bearing + turn * std::numbers::pi / 180.;
            const auto x = (*center)[0] + radius * std::cos(angle), y = (*center)[1] + radius * std::sin(angle);
            const auto support = floor.ground(peer, pawn, anchor, x, y, (*center)[2] + 30., (*center)[2] - (streamed ? 220. : 110.));
            if (!support) continue;
            ++floors;
            const double z = *support + 2.;
            auto* crate = stock_weather_spawn(world, pawn, type, U::FVector{x, y, z}, safe_spawn,
                [guarantee](U::AActor* pending) { return bool_field(pending, STR("GuaranteeSpawn"), guarantee); },
                streamed ? anchor : nullptr, &spawn_failure);
            if (streamed && !crate && spawn_failure != "stock_deferred_spawn_no_actor")
                return "runtime_crate_fixture_stream_spawn:" + std::string{spawn_failure};
            if (!live(crate)) continue;
            ++spawns;
            if (streamed && (crate->GetLevel() != anchor->GetLevel() || crate->GetOuterPrivate() != anchor->GetLevel() ||
                object_field(crate, STR("Owner")) != anchor))
            {
                crate->K2_DestroyActor();
                return "runtime_crate_fixture_spawn_not_in_exact_stream";
            }
            const auto actual = crate->K2_GetActorLocation();
            auto* spawned_box = object_field(crate, STR("Box"));
            const bool scope = streamed ? stock_fixture_stream_actor(crate, world, 3) : stock_actor(crate, world, 3);
            if (streamed && !scope)
            {
                crate->K2_DestroyActor();
                return "runtime_crate_fixture_spawn_stream_authority_unavailable";
            }
            if (scope && crate->GetClassPrivate() == type && crate->GetLevel() == anchor->GetLevel() &&
                !crate->HasAnyFlags(U::RF_WasLoaded) && bool_field(crate, STR("Looted"), false) &&
                exact(spawned_box, stock_box_type) && spawned_box->GetOuterPrivate() == crate &&
                std::hypot(actual.X() - x, actual.Y() - y, actual.Z() - z) <= 28.)
            {
                runtime_crate_fixture.world = world;
                runtime_crate_fixture.crate = crate;
                runtime_crate_fixture.level = crate->GetLevel();
                runtime_crate_fixture.cabinet = cabinet;
                return std::format("runtime-crate-spawned\t{}\t{:.6f}\t{:.6f}\t{:.6f}",
                    RC::to_utf8_string(crate->GetFullName()), actual.X(), actual.Y(), actual.Z());
            }
            if (scope && crate->GetClassPrivate() == type) crate->K2_DestroyActor();
        }
        return std::format("runtime_crate_fixture_spawn_unverified:floor={},spawns={},last={}", floors, spawns, spawn_failure);
    }

    std::string readback_streamed_runtime_crate(const Seat& seat, U::UWorld* world, std::string_view crate)
    {
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
        auto* anchor = U::Cast<U::AActor>(stock_streamed_door_actor(seat));
        if (!anchor || !stock_fixture_stream_level(anchor, world)) return "runtime-crate-stream-observation\tlevel-absent";
        const auto divider = crate.find('|');
        auto* level = anchor->GetLevel();
        const auto level_path = RC::to_utf8_string(level->GetPathName());
        if (divider == crate.npos || crate.substr(divider + 1) != level_path)
            return std::format("runtime-crate-stream-observation\tlevel-mismatch\t{}", level_path);
        const auto id_source = crate.substr(0, divider);
        const auto serial = id_source.substr(id_source.rfind(':') + 1);
        unsigned id{};
        const auto number = std::from_chars(serial.data(), serial.data() + serial.size(), id);
        if (!id || id > 65535 || number.ec != std::errc{} || number.ptr != serial.data() + serial.size())
            return "runtime-crate-stream-observation\tidentity-unavailable";
        const auto full_name = [](U::UObject* value) {
            return live(value) ? RC::to_utf8_string(value->GetFullName()).substr(0, 350) : std::string{"-"};
        };
        const auto role_value = [](U::UObject* value) -> int {
            auto* role = field<U::FByteProperty>(value, STR("Role"));
            return role ? role->GetPropertyValueInContainer(value) : -1;
        };
        auto* resolved = silverfish::shared_loot::find_resident_crate(world, crate);
        auto report = std::format("runtime-crate-stream-observation\t{}\tresolved={}", level_path, full_name(resolved));
        if (exact(resolved, silverfish::authored_loot::small_cabinet.actor_class))
            report.append("\n").append(stock_small_cabinet_doors(resolved));
        std::vector<U::AActor*> actors;
        if (auto* type = find<U::UClass>(silverfish::authored_loot::toolbox.actor_class))
        {
            U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            unsigned observed{};
            for (auto* actor : actors)
            {
                if (!live(actor) || actor->GetLevel() != level || actor->HasAnyFlags(U::RF_WasLoaded)) continue;
                if (++observed > 3) break;
                auto* spawned = field<U::FIntProperty>(actor, STR("SpawnedValue"));
                auto* box = object_field(actor, STR("Box"));
                auto* lid = object_field(actor, STR("SM_Prop_Cabinet_Small_Door_01"));
                auto* rotation = field<U::FStructProperty>(lid, STR("RelativeRotation"));
                auto* rotator = find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator"));
                std::string lid_rotation = "-";
                std::array<double, 3> axes{};
                if (exact(lid, STR("/Script/Engine.StaticMeshComponent")) && lid->GetOuterPrivate() == actor &&
                    rotation && rotator && rotation->GetStruct().Get() == rotator && rotation->GetSize() == sizeof(axes))
                {
                    std::memcpy(axes.data(), rotation->ContainerPtrToValuePtr<void>(lid), sizeof(axes));
                    if (std::ranges::all_of(axes, [](double axis) { return std::isfinite(axis); }))
                        lid_rotation = std::format("{:.2f},{:.2f},{:.2f}", axes[0], axes[1], axes[2]);
                }
                report.append(std::format("\ntoolbox\t{}\trole={}\tlooted={}\tspawned={}\tbox={}\tlid_rotation={}", full_name(actor),
                    role_value(actor), bool_field(actor, STR("Looted"), true),
                    spawned ? spawned->GetPropertyValueInContainer(actor) : -1,
                    exact(box, stock_box_type) && box->GetOuterPrivate() == actor, lid_rotation));
            }
        }
        if (auto* type = find<U::UClass>(STR("/Script/Engine.TargetPoint")))
        {
            actors.clear();
            U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            // Match only the current runtime crate's marker ordinal for this read-only proof.
            constexpr double crate_marker_height = 458752.;
            unsigned observed{};
            for (auto* marker : actors)
            {
                if (!live(marker) || marker->GetClassPrivate() != type || marker->HasAnyFlags(U::RF_WasLoaded)) continue;
                const auto delta = marker->K2_GetActorLocation().Z() - crate_marker_height - id;
                if (!std::isfinite(delta) || std::abs(delta) >= .25) continue;
                if (++observed > 3) break;
                report.append(std::format("\nmarker\t{}\trole={}\towner={}",
                    full_name(marker), role_value(marker), full_name(object_field(marker, STR("Owner")))));
            }
        }
        return report;
#else
        return "runtime-crate-stream-observation\tfixture-unavailable";
#endif
    }

#if defined(SILVERFISH_PRIVATE_STREAMED_DROP_PROOF) && defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    std::string stock_streamed_drop_proof(const Seat& seat, U::UWorld* world, U::AActor* pawn, std::string_view verb)
    {
        if (!enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STREAMED_DOOR_PROOF")) return "streamed-drop-proof-disabled";
        if (verb == "stream-drop-collect")
        {
            auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
            silverfish::weather_reflection::Call request{
                library, STR("/Script/Engine.KismetSystemLibrary:CollectGarbage"), 0, 0, true};
            if (!request.target || request.target->GetReturnProperty()) return "streamed-drop-collection-unavailable";
            request.invoke(library);
            return "streamed-drop-collection-requested";
        }
        auto* anchor = U::Cast<U::AActor>(stock_streamed_door_actor(seat));
        const auto roster = session::observe_host_roster(world, stock_crossroads_crate_map, seat.controller.Get(), pawn, 1);
        if (!stock_fixture_stream_actor(anchor, world, 3) || !roster.roster || roster.roster->guests.size() != 1)
            return "streamed-drop-seed-scope-unavailable";
        auto* guest = roster.roster->guests.front().pawn;
        if (!stock_actor(guest, world, 3)) return "streamed-drop-seed-guest-unavailable";
        auto* type = load_fixture_item_class(STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C"),
                                            STR("/Game/Classes/Items/Item_Bandage.Item_Bandage"));
        if (!type) return "streamed-drop-bandage-class-unavailable";
        std::string_view error;
        const auto point = guest->K2_GetActorLocation();
        auto* item = stock_weather_spawn(world, pawn, type, U::FVector{point.X() + 120., point.Y(), point.Z() + 35.},
            1, [](U::AActor* actor) {
                auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
                if (!mode || !bool_field(actor, STR("bReplicates"), false)) return false;
                mode->SetPropertyValueInContainer(actor, 0);
                return true;
            }, anchor, &error);
        if (!item) return "streamed-drop-seed-unavailable:" + std::string{error};
        if (!silverfish::stock_enemy_drops::seed_streamed_drop_proof(world, anchor, item))
        {
            item->K2_DestroyActor();
            return "streamed-drop-capture-unavailable";
        }
        return "streamed-drop-staged\t" + RC::to_utf8_string(item->GetFullName());
    }
#endif

#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    std::string timed_crate_prepare_pickup(U::UObject* crate)
    {
        auto* base = find<U::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
        auto* bandage = find<U::UClass>(STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C"));
        auto* rate = field<U::FDoubleProperty>(crate, STR("SpawnChance_Item"));
        auto* table = field<U::FMapProperty>(crate, STR("Loot Table_Items"));
        auto* key = table ? U::CastField<U::FClassProperty>(table->GetKeyProp()) : nullptr;
        auto* weight = table ? U::CastField<U::FDoubleProperty>(table->GetValueProp()) : nullptr;
        auto* defaults = crate->GetClassPrivate()->GetClassDefaultObject().Get();
        if (!live(base) || !live(bandage) || !bandage->IsChildOf(base) || !rate ||
            !table || table->GetSize() != sizeof(U::FScriptMap) ||
            !key || key->GetMetaClass().Get() != base || key->GetSize() != sizeof(void*) ||
            key->GetArrayDim() != 1 || key->GetOffset_Internal() != 0 ||
            !weight || weight->GetSize() != sizeof(double) || weight->GetArrayDim() != 1 ||
            !defaults || defaults == crate || !defaults->HasAnyFlags(U::RF_ClassDefaultObject))
            return "timed-crate-pickup-loot-schema-unavailable";
        const auto previous = rate->GetPropertyValueInContainer(crate);
        auto* rows = table->ContainerPtrToValuePtr<U::FScriptMap>(crate);
        const auto maximum = rows->GetMaxIndex();
        if (rows == table->ContainerPtrToValuePtr<U::FScriptMap>(defaults) ||
            rows->Num() < 1 || maximum > 128 || !std::isfinite(previous) || previous < 0. || previous > 1.)
            return "timed-crate-pickup-loot-preimage-unavailable";
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            weight->GetSize(), weight->GetMinAlignment());
        if (weight->GetOffset_Internal() != 0 && weight->GetOffset_Internal() != layout.ValueOffset)
            return "timed-crate-pickup-loot-layout-unavailable";

        // Change only this disposable instance's draw inputs. The game still
        // selects, spawns and positions the bandage on normal Interact.
        for (int index = 0; index < maximum; ++index)
            if (rows->IsValidIndex(index)) rows->RemoveAt(index, layout);
        const auto selected = rows->AddUninitialized(layout);
        auto* pair = static_cast<std::byte*>(rows->GetData(selected, layout));
        key->InitializeValue(pair);
        key->SetObjectPropertyValue(pair, bandage);
        weight->SetPropertyValue(pair + layout.ValueOffset, 1.);
        rows->Rehash(layout, [&](const void* value) { return key->GetValueTypeHash(value); });
        rate->SetPropertyValueInContainer(crate, 1.);
        if (rows->Num() != 1 || key->GetObjectPropertyValue(pair) != bandage ||
            weight->GetPropertyValue(pair + layout.ValueOffset) != 1. ||
            rate->GetPropertyValueInContainer(crate) != 1.)
            return "timed-crate-pickup-loot-readback-unverified";
        return "timed-crate-pickup-loot-prepared";
    }

    std::string timed_stream_crate(const Seat& seat, U::UWorld* world, U::AActor* pawn, bool host,
        std::string_view verb, std::string_view argument)
    {
        // This Cistern placement inherits the stock timed mode. The Dock proof crate is permanent.
        constexpr auto package = STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P");
        constexpr auto alias = STR("Coop-Timed-Crate-Room");
        constexpr auto crate_class = STR("/Game/Classes/Actors/Lootables/LootCrate_Small_BP.LootCrate_Small_BP_C");
        static U::FWeakObjectPtr owning_world, stream_ref;
        static U::FWeakObjectPtr last_crate;
        static std::optional<U::FVector> approach;
        static U::FRotator approach_facing;
        static std::wstring activation;
        static bool unloading{};
        if (owning_world.Get() != world)
        {
            owning_world = world;
            stream_ref.Reset();
            last_crate.Reset();
            approach.reset();
            activation.clear();
            unloading = false;
        }
        auto* save = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        if (!exact(save, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C")) ||
            object_field(pawn, STR("Save")) != save) return "timed-crate-save-unavailable";
        auto* stream = stream_ref.Get();
        if (verb == "timed-load" && !stream)
        {
            stream = load_proof_level(world, package, alias);
            if (!stream) return "timed-crate-load-unavailable";
            stream_ref = stream;
            unloading = false;
            return "timed-crate-loading";
        }
        if (verb == "timed-observe" && !stream && unloading) return "timed-crate-unloaded";
        if (!exact(stream, dock_stream_class) || stream->GetOuterPrivate() != world)
            return "timed-crate-stream-scope-unavailable";
        const auto current = read_dock_door_stream(stream);
        if (!current) return "timed-crate-stream-read-unavailable";
        if (verb == "timed-restage" && host && approach && unloading && !current->loaded &&
            !current->visible && !current->level)
        {
            const auto roster = session::observe_host_roster(world, stock_crossroads_crate_map, seat.controller.Get(), pawn, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "timed-crate-roster-unavailable";
            const auto& peer = roster.roster->guests.front();
            auto* guest = peer.pawn;
            if (!stock_actor(guest, world, 3) || peer.pawn_name != argument ||
                peer.state != session::RosterMemberState::ready) return "timed-crate-guest-scope-unavailable";
            auto& staged = crossroads_crate_stage;
            if (staged.world.Get() != world || staged.driver.Get() != roster.roster->driver ||
                staged.guest.Get() != guest || staged.connection.Get() != peer.connection)
                return "timed-crate-restage-owner-changed";
            if (!stock_fixture_restore_guest_pose(seat, guest, *approach, approach_facing))
                return "timed-crate-restage-unverified";
            return std::format("timed-crate-stage\t{:.4f}\t{:.4f}\t{:.4f}", approach->X(), approach->Y(), approach->Z());
        }
        if (verb == "timed-unload" || (verb == "timed-load" && unloading))
        {
            const bool load = verb == "timed-load";
            if (load && (current->loaded || current->visible || current->level)) return "timed-crate-waiting";
            stream_fields::Call loading{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            stream_fields::Call visibility{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            if (!loading.set_bool(STR("bInShouldBeLoaded"), 0, load) ||
                !visibility.set_bool(STR("bInShouldBeVisible"), 0, load)) return "timed-crate-stream-setter-unavailable";
            if (load) loading.invoke(stream);
            visibility.invoke(stream);
            if (!load) loading.invoke(stream);
            unloading = !load;
            return load ? "timed-crate-loading" : "timed-crate-unloading";
        }
        if (unloading || !current->loaded || !current->visible || !current->level)
            return unloading && !current->loaded && !current->visible && !current->level
                ? "timed-crate-unloaded" : "timed-crate-waiting";
        const auto path = current->level->GetPathName() + STR(".LootCrate_Small_BP_C_1");
        auto* crate = silverfish::native_zone::find_streamed_level_actor(world, RC::to_utf8_string(path));
        const bool current_crate = host ? stock_fixture_stream_actor(crate, world, 3) : stock_fixture_stream_level(crate, world);
        if (!exact(crate, crate_class) || !current_crate ||
            crate->GetLevel() != current->level || !crate->HasAnyFlags(U::RF_WasLoaded) ||
            object_field(crate, STR("As Game Instance FP")) != seat.instance.Get()) return "timed-crate-not-ready";
        auto* mode = field<U::FByteProperty>(crate, STR("Replenish_Mode"));
        auto* looted = field<U::FBoolProperty>(crate, STR("Looted"));
        if (!mode || mode->GetSize() != 1 || mode->GetPropertyValueInContainer(crate) != 1 || !looted)
            return "timed-crate-mode-unavailable";
        const bool exhausted = looted->GetPropertyValueInContainer(crate);
        const silverfish::stock_activations::TemporaryActivations active{field<U::FArrayProperty>(save, STR("TempActivations"))};
        if (!active) return "timed-crate-activations-unavailable";
        auto rows = active.rows(save);
        if (rows.Num() < 0 || rows.Num() > active.max_count) return "timed-crate-activation-bound";
        const U::FWeakObjectPtr checked_crate{crate}, checked_save{save};
        const auto key = silverfish::shared_loot::timed_crate_activation_key(world, crate);
        if (key.empty() || checked_crate.Get() != crate || checked_save.Get() != save ||
            object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save || (!activation.empty() && key != activation))
            return "timed-crate-activation-scope-changed";
        const auto raw_key = silverfish::native_authored_pickup::pickup_flag(crate, world);
        if (raw_key.empty() || checked_crate.Get() != crate || checked_save.Get() != save)
            return "timed-crate-legacy-key-unavailable";
        const auto persistent_key = RC::to_wstring(raw_key);
        activation = key;
        rows = active.rows(save);
        if (rows.Num() < 0 || rows.Num() > active.max_count) return "timed-crate-activation-bound";
        const auto marked = [&] { return active.find(rows, key) >= 0; };
        if (verb == "timed-control" && host && !exhausted && !marked() && rows.Num() < active.max_count)
        {
            const auto control_path = world->GetPathName() + STR(":PersistentLevel.LootCrate_Small_BP_C_1");
            auto* control = silverfish::native_zone::find_level_actor(world, RC::to_utf8_string(control_path));
            if (!exact(control, crate_class) || !stock_actor(control, world, 3) ||
                silverfish::shared_loot::timed_crate_activation_key(world, control) != persistent_key ||
                key == persistent_key || active.find(rows, persistent_key) >= 0) return "timed-crate-control-unavailable";
            const auto control_row = rows.AddValue();
            active.item->SetPropertyValue(rows.GetRawPtr(control_row), U::FString{persistent_key});
            return !marked() && active.find(rows, persistent_key) == control_row
                ? "timed-crate-control-registered" : "timed-crate-control-unverified";
        }
        if (verb == "timed-observe")
        {
            const auto replaced = last_crate.Get() != crate;
            last_crate = checked_crate;
            return std::format("timed-crate-observed\t{}\t{}\t{}\t{}\t{}\t{}", RC::to_utf8_string(path),
                exhausted, marked(), replaced, rows.Num(), active.find(rows, persistent_key) >= 0);
        }
        if (!host && !exhausted && !marked() && verb == "timed-prepare-item")
            return timed_crate_prepare_pickup(crate);
        if (!exhausted && (verb == "timed-stage" || verb == "timed-press"))
        {
            auto* box = object_field(crate, STR("Box"));
            if (!exact(box, stock_box_type) || box->GetOuterPrivate() != crate) return "timed-crate-box-unavailable";
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) return "timed-crate-box-center-unavailable";
            if (!host && verb == "timed-press" && argument.empty())
                return std::string(silverfish::stock_door_fixture::press(pawn, box, *point, stock_crate_flag));
            if (host && verb == "timed-stage" && !argument.empty())
            {
                const auto roster = session::observe_host_roster(world, stock_crossroads_crate_map, seat.controller.Get(), pawn, 1);
                if (!roster.roster || roster.roster->guests.size() != 1) return "timed-crate-roster-unavailable";
                const auto& peer = roster.roster->guests.front();
                auto* guest = peer.pawn;
                if (!stock_actor(guest, world, 3) || peer.pawn_name != argument ||
                    peer.state != session::RosterMemberState::ready) return "timed-crate-guest-scope-unavailable";
                auto& staged = crossroads_crate_stage;
                if (staged.world.Get() != world) staged = {};
                const bool restage = staged.world.Get() == world;
                if (restage && (staged.guest.Get() != guest || staged.driver.Get() != roster.roster->driver ||
                    staged.connection.Get() != peer.connection)) return "timed-crate-stage-owner-changed";
                if (!restage)
                    staged = {world, roster.roster->driver, guest, peer.connection, guest->K2_GetActorLocation(), guest->K2_GetActorRotation()};
                const auto status = stock_crate_approach(guest, pawn, crate, box, *point, restage);
                if (status != "stock_crate_approach_positioned") return status;
                const auto actual = guest->K2_GetActorLocation();
                approach = actual;
                approach_facing = guest->K2_GetActorRotation();
                return std::format("timed-crate-stage\t{:.4f}\t{:.4f}\t{:.4f}", actual.X(), actual.Y(), actual.Z());
            }
        }
        if (verb == "timed-day" && host && exhausted && marked() && rows.Num() <= 32)
        {
            constexpr auto day_type = STR("/Game/Classes/Actors/DayCycle_SunControler_BP.DayCycle_SunControler_BP_C");
            auto* day = find<U::AActor>((world->GetPathName() + STR(":PersistentLevel.DayCycle_SunControler_BP_C_1")).c_str());
            auto* update = find<U::UFunction>(STR("/Game/Classes/Actors/DayCycle_SunControler_BP."
                "DayCycle_SunControler_BP_C:Daily_Update"));
            if (!stock_actor(day, world, 3) || !exact(day, day_type) || !day->HasAnyFlags(U::RF_WasLoaded) ||
                object_field(day, STR("Game Instance")) != seat.instance.Get() || !update ||
                update->GetOuterPrivate() != day->GetClassPrivate() || update->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                update->GetNumParms() || update->GetParmsSize() || update->GetReturnProperty())
                return "timed-crate-stock-day-unavailable";
            // Stock Daily_Update cannot expire anything with fewer than three activations.
            // Pad the private fixture's live array for the duration of the stock call only.
            constexpr std::array controls{STR("SFCoopFixture_TimedA"), STR("SFCoopFixture_TimedB"),
                STR("SFCoopFixture_TimedC"), STR("SFCoopFixture_TimedD"), STR("SFCoopFixture_TimedE")};
            if (std::ranges::any_of(controls, [&](const auto* value) { return active.find(rows, value) >= 0; }))
                return "timed-crate-fixture-control-conflict";
            for (std::size_t index = 0; rows.Num() < 6 && index < controls.size(); ++index)
                active.item->SetPropertyValue(rows.GetRawPtr(rows.AddValue()), U::FString{controls[index]});
            const auto before = rows.Num();
            day->ProcessEvent(update, nullptr);
            if (checked_save.Get() != save || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save)
                return "timed-crate-stock-day-save-changed";
            rows = active.rows(save);
            if (rows.Num() < 0 || rows.Num() > active.max_count) return "timed-crate-activation-bound";
            const auto after = rows.Num();
            for (const auto* control : controls)
                if (const auto index = active.find(rows, control); index >= 0) rows.RemoveValues(index, 1);
            if (checked_crate.Get() != crate || !looted->GetPropertyValueInContainer(crate))
                return "timed-crate-stock-day-scope-changed";
            if (after != before - (before + 1) / 4) return "timed-crate-stock-day-unverified";
            return std::format("timed-crate-day\t{}\t{}", marked(), rows.Num());
        }
        return "timed-crate-action-unavailable";
    }
#endif

    std::string stock_runtime_crate_probe(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        auto& staged = runtime_crate_fixture;
        const auto map = session::world_package(world);
        if (map != stock_crate_map && map != stock_crossroads_crate_map) return "runtime_crate_fixture_wrong_map";
        if (!stock_actor(pawn, world, host ? 3 : 2)) return "runtime_crate_fixture_wrong_pawn";
        if (!bool_field(pawn, STR("Dead"), false)) return "runtime_crate_fixture_pawn_not_alive";
        const std::string_view input{request.pawn};
        const auto divider = input.find('|');
        const auto verb = input.substr(0, divider);
        auto argument = divider == input.npos ? std::string_view{} : input.substr(divider + 1);
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
        if (map == stock_crossroads_crate_map && verb.starts_with("timed-") &&
            (argument.empty() || verb == "timed-stage" || verb == "timed-restage"))
            return timed_stream_crate(seat, world, pawn, host, verb, argument);
#endif
#if defined(SILVERFISH_PRIVATE_STREAMED_DROP_PROOF) && defined(SILVERFISH_PRIVATE_STOCK_DOOR)
        if (host && map == stock_crossroads_crate_map && (verb == "stream-drop-seed" || verb == "stream-drop-collect"))
            return stock_streamed_drop_proof(seat, world, pawn, verb);
#endif
        if (staged.world.Get() != world) staged = {};
        if (cabinet_opening_stance.world.Get() != world) cabinet_opening_stance = {};
        if (!host && map == stock_crossroads_crate_map && verb == "cabinet-ground" && argument == "local")
            return runtime_cabinet_ground(pawn);
        if (!host && map == stock_crossroads_crate_map && verb == "stream-observe")
            return readback_streamed_runtime_crate(seat, world, argument);
        if (!host && (verb.starts_with("pickup-") || verb.starts_with("nearby-") ||
            (map == stock_crossroads_crate_map && (verb == "cabinet-pickup-check" || verb == "cabinet-pickup-press"))))
            return stock_runtime_crate_pickup(seat, request, world, pawn, verb, argument);
        const bool cabinet = argument == "stream-small-cabinet";
        if (verb == "spawn" && host && !staged.world.Get() &&
            (map == stock_crate_map ? argument.empty() : argument == "stream" || cabinet))
            return spawn_runtime_crate_fixture(seat, world, pawn, map, map == stock_crossroads_crate_map, cabinet);
        if (verb == "destroy" && host && argument.empty())
        {
            auto* crate = U::Cast<U::AActor>(staged.crate.Get());
            if (!live(crate)) return "runtime-crate-already-absent";
            const bool scope = map == stock_crossroads_crate_map ? stock_fixture_stream_actor(crate, world, 3)
                                                               : stock_actor(crate, world, 3);
            if (!scope || crate->HasAnyFlags(U::RF_WasLoaded)) return "runtime_crate_fixture_destroy_scope_unavailable";
            crate->K2_DestroyActor();
            staged.crate.Reset();
            return "runtime-crate-destroyed";
        }
        std::optional<int> cabinet_turn;
        if (host && verb == "cabinet-stage" && map == stock_crossroads_crate_map)
        {
            constexpr std::array turns{0, 30, -30, 55, -55};
            const auto split = argument.find('|');
            if (split != 1 || argument.front() < '0' || argument.front() > '4' || !staged.cabinet)
                return "runtime_crate_fixture_cabinet_stage_scope_unavailable";
            cabinet_turn = turns[argument.front() - '0'];
            argument.remove_prefix(split + 1);
        }
        if (host && (verb == "stage" || verb == "stage-alternate" || verb == "stage-claim" ||
                     verb == "restore" || verb == "restore-stream" || cabinet_turn ||
                     (map == stock_crossroads_crate_map && (verb == "cabinet-ground" || verb == "restore-cabinet"))))
        {
            const auto roster = session::observe_host_roster(world, map, seat.controller.Get(), pawn, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "runtime_crate_fixture_roster_unavailable";
            const auto& peer = roster.roster->guests.front();
            auto* guest = peer.pawn;
            if (!stock_actor(guest, world, 3) || peer.state != session::RosterMemberState::ready || peer.pawn_name != argument)
                return "runtime_crate_fixture_owner_changed";
            if (verb == "cabinet-ground") return runtime_cabinet_ground(guest);
            if (verb == "restore" || verb == "restore-stream" || verb == "restore-cabinet")
            {
                const bool finish = verb != "restore-stream";
                if (verb == "restore-cabinet" && staged.world.Get() && !staged.cabinet)
                    return "runtime_crate_fixture_cabinet_restore_scope_unavailable";
                if (!staged.guest.Get())
                {
                    if (finish && !live(staged.crate.Get())) staged = {};
                    return "runtime-crate-not-staged";
                }
                if (staged.guest.Get() != guest || !stock_fixture_restore_guest_pose(seat, guest, staged.original, staged.facing))
                    return "runtime_crate_fixture_restore_unverified";
                const auto actual = guest->K2_GetActorLocation();
                if (finish && !live(staged.crate.Get())) staged = {};
                return verb == "restore" ? "runtime-crate-restored" :
                    std::format("runtime-crate-restored\t{:.6f}\t{:.6f}\t{:.6f}", actual.X(), actual.Y(), actual.Z());
            }
            auto* crate = U::Cast<U::AActor>(staged.crate.Get());
            auto* box = object_field(crate, STR("Box"));
            if (verb == "stage-claim")
            {
                if (map != stock_crossroads_crate_map || !staged.open_approach || staged.guest.Get() != guest ||
                    !stock_fixture_stream_actor(crate, world, 3) || crate->GetLevel() != staged.level.Get() ||
                    crate->HasAnyFlags(U::RF_WasLoaded) || !runtime_fixture_class(crate) ||
                    !bool_field(crate, STR("Looted"), true)) return "runtime_crate_fixture_claim_stage_scope_unavailable";
                if (live(box))
                {
                    // A destroyed component can remain referenced until collection; it must no longer collide.
                    namespace reflection = silverfish::weather_reflection;
                    reflection::Call collision{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
                    auto* mode = collision.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
                    if (!exact(box, stock_box_type) || box->GetOuterPrivate() != crate || !mode)
                        return "runtime_crate_fixture_claim_stage_trigger_unavailable";
                    collision.invoke(box);
                    if (mode->GetPropertyValueInContainer(collision.data.data()) != 0)
                        return "runtime_crate_fixture_claim_stage_trigger_still_active";
                }
                const auto& [approach, facing] = *staged.open_approach;
                if (!stock_fixture_restore_guest_pose(seat, guest, approach, facing))
                    return "runtime_crate_fixture_claim_stage_pose_unverified";
                const auto actual = guest->K2_GetActorLocation();
                return std::format("runtime-crate-staged\t{:.6f}\t{:.6f}\t{:.6f}", actual.X(), actual.Y(), actual.Z());
            }
            if (!live(crate) || !exact(box, stock_box_type) || box->GetOuterPrivate() != crate)
                return "runtime_crate_fixture_stock_box_unavailable";
            if (cabinet_turn && (!stock_fixture_stream_actor(crate, world, 3) ||
                crate->GetLevel() != staged.level.Get() || crate->HasAnyFlags(U::RF_WasLoaded) ||
                !bool_field(crate, STR("Looted"), false)))
                return "runtime_crate_fixture_cabinet_stage_scope_unavailable";
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) return "runtime_crate_fixture_stock_center_unavailable";
            if (!staged.guest.Get())
            {
                if (cabinet_turn && !runtime_cabinet_ground(guest).starts_with("runtime-crate-cabinet-ground\t"))
                    return "runtime_crate_fixture_cabinet_initial_ground_unverified";
                staged.guest = guest;
                staged.original = guest->K2_GetActorLocation();
                staged.facing = guest->K2_GetActorRotation();
            }
            if (staged.guest.Get() != guest) return "runtime_crate_fixture_owner_changed";
            const auto result = stock_crate_approach(guest, pawn, crate, box, *point, verb == "stage-alternate",
                {}, cabinet_turn);
            if (result != "stock_crate_approach_positioned") return result;
            if (!stock_fixture_publish_guest_pose(seat, guest)) return "runtime_crate_fixture_pose_unavailable";
            const auto actual = guest->K2_GetActorLocation();
            if (map == stock_crossroads_crate_map && bool_field(crate, STR("Looted"), false))
                staged.open_approach.emplace(actual, guest->K2_GetActorRotation());
            return std::format("runtime-crate-staged\t{:.6f}\t{:.6f}\t{:.6f}", actual.X(), actual.Y(), actual.Z());
        }
        auto* crate = silverfish::shared_loot::find_resident_crate(world, argument);
        if (verb == "identify" && host)
            return crate && staged.crate.Get() == crate ? "runtime-crate-identified" : "runtime-crate-unidentified";
        auto* actor = U::Cast<U::AActor>(crate);
        const bool scope = map == stock_crossroads_crate_map ? stock_fixture_stream_actor(actor, world, host ? 3 : 1)
                                                           : stock_actor(actor, world, host ? 3 : 1);
        if (!scope || crate->HasAnyFlags(U::RF_WasLoaded))
            return "runtime-crate-unidentified";
        if (verb == "cabinet-doors") return stock_small_cabinet_doors(crate);
        if (verb == "cabinet-roll-setup")
        {
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
            auto* anchor = U::Cast<U::AActor>(stock_streamed_door_actor(seat));
            if (map != stock_crossroads_crate_map || !exact(crate, silverfish::authored_loot::small_cabinet.actor_class) ||
                (host && crate != staged.crate.Get()) || !stock_fixture_stream_level(anchor, world) ||
                actor->GetLevel() != anchor->GetLevel() || !bool_field(crate, STR("Looted"), false))
                return "runtime_crate_fixture_cabinet_roll_scope_unavailable";
            return stock_small_cabinet_roll_setup(crate, host);
#else
            return "runtime_crate_fixture_cabinet_roll_scope_unavailable";
#endif
        }
        if (verb == "observe")
            return bool_field(crate, STR("Looted"), true) ? "runtime-crate-exhausted" : "runtime-crate-ready";
        const bool cabinet_press = verb == "cabinet-press" && map == stock_crossroads_crate_map &&
            exact(crate, silverfish::authored_loot::small_cabinet.actor_class);
        if ((verb != "press" && !cabinet_press) || host || !bool_field(crate, STR("Looted"), false))
            return "runtime_crate_fixture_wrong_action";
        auto* box = object_field(crate, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != crate) return "runtime_crate_fixture_stock_box_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (cabinet_press && point)
        {
            const auto position = pawn->K2_GetActorLocation();
            const auto rotation = pawn->K2_GetActorRotation();
            auto* camera = object_field(pawn, STR("Camera"));
            auto* save = object_field(pawn, STR("Save"));
            const auto eye = zone_fixture_vector(camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!eye || camera->GetOuterPrivate() != pawn || !live(save) || !live(seat.driver.Get()))
                return "runtime_crate_fixture_cabinet_camera_unavailable";
            const U::FWeakObjectPtr opened_level{actor->GetLevel()};
            std::array<std::string, 2> focus{"-", "-"};
            const auto result = silverfish::stock_door_fixture::press_with_exact_focus(pawn, box, *point,
                stock_crate_flag, focus);
            if (result == "stock_interact_pressed")
                cabinet_opening_stance = {world, pawn, save, seat.driver, camera, opened_level, std::string{argument},
                    position, *eye};
            return std::format("runtime-crate-cabinet-press\t{}\t{}\t{}\t"
                "{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}",
                result, focus[0], focus[1], position.X(), position.Y(), position.Z(),
                rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll(),
                (*eye)[0], (*eye)[1], (*eye)[2], (*point)[0], (*point)[1], (*point)[2]);
        }
        return point ? std::string(silverfish::stock_door_fixture::press(pawn, box, *point, stock_crate_flag))
                     : "runtime_crate_fixture_stock_center_unavailable";
    }

    std::string stock_crate_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        if (request.action == 197) return stock_runtime_crate_probe(seat, request, role);
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        const auto map = session::world_package(world);
        const bool crossroads = map == stock_crossroads_crate_map;
        std::string_view argument{request.pawn};
        const bool streamed_placed = crossroads && argument.starts_with("placed-stream|");
        if (streamed_placed) argument.remove_prefix(std::string_view{"placed-stream|"}.size());
        const bool observatory_cabinet = map == stock_crate_map &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_OBSERVATORY_CABINET_PROOF");
        const bool lab_cabinet = map == "/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P" &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF");
        const bool cabinet = observatory_cabinet || lab_cabinet;
        const bool discovered = crossroads && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_OBSERVATORY_CABINET_PROOF") &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF");
        if ((!crossroads && !lab_cabinet && map != stock_crate_map) || !bool_field(pawn, STR("Dead"), false))
            return "crate_fixture_wrong_stock_world";
        if (crossroads && request.action == 9 && argument.starts_with("trunk-"))
            return stock_container_probe(seat, argument, role);
        if (role == Role::client && !crossroads && request.action == 13) return stock_crate_pickup(seat, argument);
        if (role == Role::client && request.action == 14) return stock_crate_inventory(seat, argument);

        auto& staged = crossroads_crate_stage;
        const bool restore = request.action == 187;
        if (restore && (!crossroads || role != Role::host)) return "crate_fixture_wrong_role";
        U::AActor* guest{};
        U::UObject* peer_connection{};
        U::UObject* driver{};
        if (role == Role::host && (request.action == 10 || request.action == 11 || restore))
        {
            const auto roster = session::observe_host_roster(world, map, seat.controller.Get(), pawn, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "crate_fixture_roster_unavailable";
            const auto& peer = roster.roster->guests.front();
            guest = peer.pawn;
            peer_connection = peer.connection;
            driver = roster.roster->driver;
            if (!guest || peer.state != session::RosterMemberState::ready || peer.pawn_name != argument ||
                !bool_field(guest, STR("Dead"), false)) return "crate_fixture_guest_not_exact";
            if (crossroads)
            {
                if (staged.world.Get() != world) staged = {};
                if (staged.world.Get() && (staged.driver.Get() != driver || staged.guest.Get() != guest ||
                    staged.connection.Get() != peer_connection)) return "crate_fixture_stage_owner_changed";
                if (restore)
                {
                    if (!staged.world.Get()) return "stock-crate-stage-restored\tno-stage";
                    if (!stock_fixture_restore_guest_pose(seat, guest, staged.original, staged.facing))
                        return "crate_fixture_stage_restore_unverified";
                    const auto position = staged.original;
                    staged = {};
                    return std::format("stock-crate-stage-restored\t{:.6f}\t{:.6f}\t{:.6f}",
                        position.X(), position.Y(), position.Z());
                }
            }
        }
        const auto* suffix = discovered ? STR(":PersistentLevel.LootCrate_Small_BP_C_8") :
            crossroads ? STR(":PersistentLevel.LootCrate_Small_BP_C_3") :
            lab_cabinet ? STR(":PersistentLevel.LootCabnet_Small_BP_C_5") :
            observatory_cabinet ? STR(":PersistentLevel.LootCabnet_Small_BP_C_3") : STR(":PersistentLevel.LootCrate_Small_BP_C_1");
        auto path = world->GetPathName() + suffix;
        U::AActor* crate{};
        if (streamed_placed)
        {
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
            auto* anchor = U::Cast<U::AActor>(stock_streamed_door_actor(seat));
            if (!stock_fixture_stream_level(anchor, world)) return "crate_fixture_stream_scope_unavailable";
            path = anchor->GetLevel()->GetPathName() + STR(".LootCrate_Small_BP_C_0");
            crate = silverfish::native_zone::find_streamed_level_actor(world, RC::to_utf8_string(path));
#endif
        }
        else crate = silverfish::native_zone::find_level_actor(world, RC::to_utf8_string(path));
        if (!live(crate) || silverfish::shared_loot::authored_crate_world(crate) != world ||
            !silverfish::shared_loot::authored_profile(crate) ||
            crate->GetPathName() != path || !crate->HasAnyFlags(U::RF_WasLoaded))
            return "crate_fixture_stock_actor_unavailable";
        if (request.action == 9)
        {
            if (role == Role::client && argument == "open-breakdown") return take_crate_breakdown(seat, crate);
            if (cabinet && argument == "cabinet-doors") return stock_small_cabinet_doors(crate);
            if (cabinet && role == Role::host && argument == "cabinet-observer")
            {
                auto* box = object_field(crate, STR("Box"));
                const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
                if (!center || !exact(box, stock_box_type) || box->GetOuterPrivate() != crate)
                    return "crate_fixture_cabinet_observer_center_unavailable";
                for (int turn : {75, -75, 55, -55})
                {
                    const auto staged = stock_crate_approach(pawn, pawn, crate, box, *center, false, {}, turn);
                    if (!staged.starts_with("crate_fixture_stock_approach_not_found")) return staged;
                }
                return "crate_fixture_cabinet_observer_approach_unavailable";
            }
            if (crossroads && role == Role::client && argument == "lid-pose")
            {
                auto* lid = object_field(crate, STR("SM_Prop_Cabinet_Small_Door_01"));
                auto* rotation = field<U::FStructProperty>(lid, STR("RelativeRotation"));
                std::array<double, 3> angles{};
                if (!exact(lid, STR("/Script/Engine.StaticMeshComponent")) || lid->GetOuterPrivate() != crate ||
                    !rotation || rotation->GetSize() != sizeof(angles) ||
                    rotation->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator")))
                    return "crate_fixture_lid_pose_unavailable";
                std::memcpy(angles.data(), rotation->ContainerPtrToValuePtr<void>(lid), sizeof(angles));
                if (!std::ranges::all_of(angles, [](double angle) { return std::isfinite(angle); }))
                    return "crate_fixture_lid_pose_unavailable";
                return std::format("crate-lid-pose\t{:.6f}\t{:.6f}\t{:.6f}", angles[0], angles[1], angles[2]);
            }
            auto* looted = field<U::FBoolProperty>(crate, STR("Looted"));
            auto* value = field<U::FIntProperty>(crate, STR("SpawnedValue"));
            if (!looted || !value) return "crate_fixture_stock_state_unavailable";
            return std::format("crate\t{}\t{}", looted->GetPropertyValueInContainer(crate) ? 1 : 0,
                               value->GetPropertyValueInContainer(crate));
        }
        auto* box = object_field(crate, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != crate || !bool_field(crate, STR("Looted"), false))
            return "crate_fixture_stock_box_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "crate_fixture_stock_center_unavailable";
        if (request.action == 12 && role == Role::client)
        {
            arm_crate_breakdown(seat, crate, box);
            if (cabinet)
            {
                std::array<std::string, 2> focus{"-", "-"};
                const auto result = silverfish::stock_door_fixture::press_with_exact_focus(
                    pawn, box, *point, stock_crate_flag, focus);
                const auto pending = silverfish::native_interaction_input::peek_resident_interaction();
                const auto sequence = pending && pending->pawn == pawn && pending->component == box ? pending->sequence : 0;
                return std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}", result, focus[0], focus[1], sequence,
                    silverfish::shared_loot::is_known_resident_crate_press(world, box, true),
                    silverfish::native_guest_item::inventory_bootstrap_ready(object_field(pawn, STR("Save"))),
                    bool_field(crate, STR("Looted"), true));
            }
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
            if (crossroads && request.crate_submit_us)
                return std::string(silverfish::stock_door_fixture::press_timed(
                    pawn, box, *point, stock_crate_flag, request.crate_submit_us));
#endif
            return std::string(silverfish::stock_door_fixture::press(pawn, box, *point, stock_crate_flag));
        }
        if (!guest) return "crate_fixture_wrong_role";
        if (crossroads && !staged.world.Get())
            staged = {world, driver, guest, peer_connection, guest->K2_GetActorLocation(), guest->K2_GetActorRotation()};
        const auto cabinet_turn = cabinet ? std::optional{request.action == 11 ? -30 : 0} : std::nullopt;
        const auto result = stock_crate_approach(guest, pawn, crate, box, *point, request.action == 11, {}, cabinet_turn);
        if ((!crossroads && !cabinet) || result != "stock_crate_approach_positioned") return result;
        if (!stock_fixture_publish_guest_pose(seat, guest)) return "crate_fixture_stage_publish_unavailable";
        const auto position = guest->K2_GetActorLocation();
        return std::format("stock_crate_approach_positioned\t{:.6f}\t{:.6f}\t{:.6f}",
            position.X(), position.Y(), position.Z());
    }
}
