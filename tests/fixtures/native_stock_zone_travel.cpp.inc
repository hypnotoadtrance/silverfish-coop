// Included in the isolated stock Pause translation unit for the private travel proof.
#include "guest_item.hpp"
#include "enemy_loot.hpp"
#include "guest_join.hpp"
#include "datasilo_lift.hpp"
#include "guest_primary_input.hpp"
#include "stock_power.hpp"
#include "host_guest_save.hpp"
#include "host_travel.hpp"
#include "host_weather.hpp"
#include "inventory_view.hpp"
#include "loot_escrow.hpp"
#include "local_bridge.hpp"
#include "resident_avatar_view.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
#include "../tests/fixtures/native_stock_collection_witness.hpp"
#endif
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
#include "../tests/fixtures/native_stock_crate_input_timing.hpp"
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <numbers>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/Property/FSoftObjectProperty.hpp>
#include <Unreal/SoftObjectPtr.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
namespace silverfish::stock_power_fixture
{
    std::string discover_tv(const native_stock_power::Seat&);
    std::string press(const native_stock_power::Seat&, std::string_view);
    std::string read(const native_stock_power::Seat&, std::string_view);
    std::string toggle_host_gas_lamp(const native_stock_power::Seat&, std::string_view);
}
namespace silverfish::stock_door_fixture
{
    std::string_view select_stock_sidearm(RC::Unreal::UObject*);
    std::string_view press_stock_inventory_tab(RC::Unreal::UObject*);
    std::string_view hold_stock_reload(RC::Unreal::UObject*);
}
#endif

namespace
{
    namespace session = silverfish::session_observation;
    using FixtureVector = std::array<double, 3>;
    constexpr auto stock_exit_type = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C");
    constexpr auto stock_box_type = STR("/Script/Engine.BoxComponent");
    constexpr auto stock_bag_type = STR("/Game/Classes/Items/Random_GearBag_Starter.Random_GearBag_Starter_C");
    constexpr unsigned dock_wall_host_retreat = 206, dock_wall_guest_attempt = 207;
    constexpr unsigned dock_wall_guest_retreat = 208, dock_wall_host_attempt = 209, dock_wall_host_cross = 210;
    constexpr unsigned stock_jammer_action = 211;
    constexpr unsigned stock_discovered_door_action = 213;
    constexpr unsigned streamed_rest_first_action = 214, streamed_rest_load_action = 218;
    constexpr unsigned disable_stock_wall = 219, pass_disabled_stock_wall = 220, restore_stock_wall = 221;
    constexpr unsigned read_stock_wall_shape = 222;
    constexpr unsigned stage_runtime_exit = 223, read_runtime_exit_wall = 224, cross_runtime_exit = 225, remove_runtime_exit = 226;
    constexpr unsigned sweep_projected_exit_wall = 227, disable_runtime_exit = 228, enable_runtime_exit = 229;
    constexpr unsigned stock_lab_terminal_off = 240, stock_lab_terminal_read = 241, stock_lab_terminal_burst = 242;
    constexpr unsigned stock_guest_throw_stage = 243, stock_guest_throw_aim = 244, stock_guest_throw_input = 245;
    constexpr unsigned stock_guest_throw_read = 246, stock_guest_throw_restore = 247;
    constexpr unsigned stock_jump_traits_action = 248;

    struct ZoneFixtureRequest
    {
        std::string token, pawn;
        unsigned action;
        std::uint64_t serial;
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
        std::int64_t crate_submit_us{};
#endif
    };

    struct StockOverlap
    {
        std::string_view map;
        const U::TCHAR *actor, *spawn;
        const U::TCHAR *entrance{STR("Obsv_Etr")}, *spawn_tag{STR("Obsv_Etr")};
    };
    constexpr std::array stock_overlaps{
        StockOverlap{"/Game/Classes/Maps/Maps_OverWorld/Observitory_P", STR("Level_Exit_BP_C_1"),
                     STR("LevelExit_Spawn_BP_C_1")},
        StockOverlap{"/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", STR("Level_Exit_BP_C_2"),
                     STR("LevelExit_Spawn_BP_C_2")},
    };
#ifdef SILVERFISH_PRIVATE_STOCK_DOCK_COMBAT
    bool stock_dock_combat_fixture_enabled();
    std::string stock_dock_combat_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    constexpr std::array stock_dock_overlaps{
        StockOverlap{"/Game/Classes/Maps/Maps_OverWorld/Observitory_P", STR("Level_Exit_BP_C_213"),
                     STR("LevelExit_Spawn_BP_C_213"), STR("Obs_Dock"), STR("Obs_Docke")},
        StockOverlap{"/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P", STR("Level_Exit_BP_C_1"),
                     STR("LevelExit_Spawn_BP_C_1"), STR("Obs_Dock"), STR("Obs_Dock")},
    };
#endif
    std::mutex zone_fixture_mutex;
    std::optional<ZoneFixtureRequest> zone_fixture_request;
    std::uint64_t zone_fixture_serial{}, zone_fixture_completed{};
    bool zone_fixture_busy{};
    std::string zone_fixture_result;

    bool zone_fixture_enabled()
    {
        static const bool profile_only = enabled(L"SILVERFISH_COOP_HEADLESS") &&
            enabled(L"SILVERFISH_COOP_TITLE_FIXTURES") && enabled(L"SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE") &&
            enabled(L"SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF");
        static const bool permitted = (pause_fixture_enabled() || profile_only) &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_ZONE_TRAVEL_PROOF");
        return permitted;
    }

    std::string stock_jump_traits_fixture(const Seat& seat, std::string_view mode)
    {
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        if (!live(pawn) || pawn->GetWorld() != seat.world.Get() ||
            pawn->GetClassPrivate() != find<U::UClass>(STR("/Game/Classes/Player/Player_FP.Player_FP_C")) ||
            session::world_package(pawn->GetWorld()) != stock_overlaps[0].map)
            return "stock_jump_traits_pawn_unavailable";
        auto* save = object_field(pawn, STR("Save"));
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        auto* velocity = field<U::FFloatProperty>(movement, STR("JumpZVelocity"));
        auto* calculate = pawn->GetFunctionByNameInChain(U::FName{STR("Calc_JumpVelocity"), U::FNAME_Find});
        const U::FName effect{STR("DoubleJump"), U::FNAME_Find};
        std::int32_t stacks{};
        if (!velocity || !calculate || calculate->GetOuterPrivate() != pawn->GetClassPrivate() ||
            calculate->GetNumParms() != 0 || calculate->GetParmsSize() != 0 ||
            calculate->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || effect.IsNone() ||
            !silverfish::native_enemy_loot::count_save_passive(save, effect, stacks))
            return "stock_jump_traits_schema_unavailable";
        if (mode == "bootstrap")
        {
            auto* instance = seat.instance.Get();
            auto* binding = field<U::FObjectProperty>(pawn, STR("As Game Instance FP"));
            auto* food = field<U::FDoubleProperty>(save, STR("PlayerFood"));
            if (!seat.connection.Get() || !live(instance) || !binding || !food ||
                object_field(instance, STR("SaveSlot_Ref")) != save ||
                object_field(pawn, STR("As Game Instance FP")) != instance)
                return "stock_jump_traits_bootstrap_unavailable";

            using silverfish::native_guest_item::refresh_inventory_bootstrap_stats;
            auto* property = binding->ContainerPtrToValuePtr<void>(pawn);
            binding->SetObjectPropertyValue(property, nullptr);
            const auto pending = refresh_inventory_bootstrap_stats(pawn, save);
            binding->SetObjectPropertyValue(property, instance);
            if (pending != "guest_inventory_bootstrap_stats_not_ready") return "stock_jump_traits_accepted_early";
            const auto original_jump = velocity->GetPropertyValueInContainer(movement);
            velocity->SetPropertyValueInContainer(movement, 0.0f);
            const auto restored = refresh_inventory_bootstrap_stats(pawn, save);
            const auto refreshed_jump = velocity->GetPropertyValueInContainer(movement);
            if (!restored.empty() || !std::isfinite(refreshed_jump) || refreshed_jump <= 0.0f)
            {
                velocity->SetPropertyValueInContainer(movement, original_jump);
                return restored.empty() ? "stock_jump_traits_did_not_refresh" : std::string{restored};
            }

            const auto original_food = food->GetPropertyValueInContainer(save);
            food->SetPropertyValueInContainer(save, 100.);
            pawn->ProcessEvent(calculate, nullptr);
            const auto fed = velocity->GetPropertyValueInContainer(movement);
            food->SetPropertyValueInContainer(save, 0.);
            pawn->ProcessEvent(calculate, nullptr);
            const auto hungry = velocity->GetPropertyValueInContainer(movement);
            food->SetPropertyValueInContainer(save, original_food);
            pawn->ProcessEvent(calculate, nullptr);
            return std::format("stock-jump-bootstrap\t{}\t{:.3f}\t{:.3f}", stacks, fed, hungry);
        }
        if (!mode.empty() && mode != "read") return "stock_jump_traits_unknown_probe";
        if (mode.empty()) pawn->ProcessEvent(calculate, nullptr);
        const auto jump = velocity->GetPropertyValueInContainer(movement);
        return std::isfinite(jump) && jump > 0 ? std::format("stock-jump-traits\t{}\t{:.3f}", stacks, jump) :
            "stock_jump_traits_velocity_unavailable";
    }

    std::optional<FixtureVector> zone_fixture_vector(U::UObject* component, const U::TCHAR* path,
        const U::TCHAR* type = STR("/Script/CoreUObject.Vector"))
    {
        auto* function = find<U::UFunction>(path);
        auto* output = function ? U::CastField<U::FStructProperty>(function->GetReturnProperty()) : nullptr;
        if (!live(component) || !output || output->GetOffset_Internal() ||
            output->GetStruct().Get() != find<U::UScriptStruct>(type) ||
            function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(FixtureVector) ||
            !function->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        FixtureVector point{};
        component->ProcessEvent(function, point.data());
        for (const auto value : point)
            if (!std::isfinite(value) || std::abs(value) > 2000000) return {};
        return point;
    }

    std::optional<bool> zone_fixture_overlap(U::UObject* box, U::AActor* pawn)
    {
        auto* function = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:IsOverlappingActor"));
        auto* other = field<U::FObjectProperty>(function, STR("Other"));
        auto* result = bool_result(function, sizeof(void*));
        struct { U::AActor* actor; std::uint8_t inside; } arguments{pawn, 0};
        if (!other || other->GetOffset_Internal() != 0 || !result ||
            function->GetNumParms() != 2 || function->GetParmsSize() < sizeof(void*) + 1 ||
            function->GetParmsSize() > sizeof(arguments) || !function->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        box->ProcessEvent(function, &arguments);
        return result->GetPropertyValueInContainer(&arguments);
    }

    double zone_fixture_side(const FixtureVector& point, const FixtureVector& origin, const FixtureVector& axis)
    {
        return (point[0] - origin[0]) * axis[0] + (point[1] - origin[1]) * axis[1] +
               (point[2] - origin[2]) * axis[2];
    }

    std::optional<U::UObject*> zone_fixture_sweep(U::AActor* pawn, const U::FVector& target)
    {
        namespace reflect = silverfish::weather_reflection;
        constexpr auto path = STR("/Script/Engine.Actor:K2_SetActorLocation");
        constexpr auto hit_path = STR("/Script/Engine.HitResult");
        auto* function = find<U::UFunction>(path);
        auto* hit_type = find<U::UScriptStruct>(hit_path);
        auto* hit = field<U::FStructProperty>(function, STR("SweepHitResult"));
        auto* component = field<U::FWeakObjectProperty>(hit_type, STR("Component"));
        auto* blocking = field<U::FBoolProperty>(hit_type, STR("bBlockingHit"));
        auto* teleport = field<U::FBoolProperty>(function, STR("bTeleport"));
        if (!function || !hit || !component || !blocking || !teleport ||
            !hit->HasAnyPropertyFlags(U::CPF_OutParm)) return {};
        reflect::Call call{pawn, path, 5, function->GetParmsSize()};
        constexpr auto vector_path = STR("/Script/CoreUObject.Vector");
        if (!call.structure(STR("NewLocation"), 0, sizeof(FixtureVector), vector_path) ||
            !call.set_bool(STR("bSweep"), sizeof(FixtureVector), true) ||
            !call.structure(STR("SweepHitResult"), hit->GetOffset_Internal(), hit->GetSize(), hit_path) ||
            !call.set_bool(STR("bTeleport"), teleport->GetOffset_Internal(), false)) return {};
        const FixtureVector at{target.X(), target.Y(), target.Z()};
        call.copy_at(0, at);
        call.invoke(pawn);
        auto* result = hit->ContainerPtrToValuePtr<void>(call.data.data());
        if (!blocking->GetPropertyValueInContainer(result)) return static_cast<U::UObject*>(nullptr);
        return reflect::owner(component->GetPropertyValueInContainer(result).Get());
    }

    struct WallFixtureState
    {
        U::FWeakObjectPtr source, box;
        std::string disabled;
        std::uint8_t collision{};
        FixtureVector extent{};
    };
    WallFixtureState wall_fixture_state;

    std::string wall_fixture_toggle(U::AActor* source, U::UObject* box, std::string_view disable)
    {
        namespace reflect = silverfish::weather_reflection;
        using Byte = U::FByteProperty;
        constexpr auto query_path = STR("/Script/Engine.PrimitiveComponent:K2_IsQueryCollisionEnabled");
        reflect::Call read{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        reflect::Call collision{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        reflect::Call overlap{box, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        reflect::Call resize{box, STR("/Script/Engine.BoxComponent:SetBoxExtent"), 2, 25};
        auto* mode = read.param<Byte>(STR("ReturnValue"), 0, 1, true);
        if (!mode || !collision.param<Byte>(STR("NewType"), 0, 1) ||
            !overlap.param<U::FBoolProperty>(STR("bInGenerateOverlapEvents"), 0, 1) ||
            !resize.structure(STR("InBoxExtent"), 0, sizeof(FixtureVector), STR("/Script/CoreUObject.Vector")) ||
            !resize.set_bool(STR("bUpdateOverlaps"), sizeof(FixtureVector), true)) return "stock_wall_fixture_schema";
        const auto set_extent = [&](const FixtureVector& extent) {
            resize.copy_at(0, extent);
            resize.invoke(box);
        };

        auto& state = wall_fixture_state;
        if (!disable.empty())
        {
            if (state.source.Get() || !source->GetActorEnableCollision() ||
                reflect::flag(box, STR("bGenerateOverlapEvents")) != true ||
                reflect::read_bool(box, query_path) != true ||
                (disable != "actor" && disable != "overlap" && disable != "query" && disable != "resize"))
                return "stock_wall_fixture_not_active";
            read.invoke(box);
            const WallFixtureState saved{source, box, std::string{disable},
                mode->GetPropertyValueInContainer(read.data.data())};
            if (disable == "resize")
            {
                const auto extent = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetUnscaledBoxExtent"));
                const auto scaled = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
                if (!extent || !scaled || (*scaled)[0] < 1. || (*scaled)[1] < 1.) return "stock_wall_fixture_extent";
                state = saved;
                state.extent = *extent;
                auto wider = *extent;
                for (std::size_t dimension = 0; dimension < 2; ++dimension)
                    wider[dimension] *= 1. + (60. / (*scaled)[dimension]);
                set_extent(wider);
                return "stock-wall-source-resized";
            }
            state = saved;
            if (disable == "actor") source->SetActorEnableCollision(false);
            if (disable == "overlap")
            {
                overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, false);
                overlap.invoke(box);
            }
            if (disable == "query")
            {
                constexpr std::uint8_t no_collision = 0;
                collision.copy_at(0, no_collision);
                collision.invoke(box);
            }
            const bool disabled = !source->GetActorEnableCollision() || reflect::flag(box, STR("bGenerateOverlapEvents")) == false ||
                reflect::read_bool(box, query_path) == false;
            return disabled ? "stock-wall-source-disabled	" + std::string{disable} : "stock_wall_fixture_disable_failed";
        }
        if (state.source.Get() != source || state.box.Get() != box) return "stock_wall_fixture_restore_scope";
        if (state.disabled == "resize") set_extent(state.extent);
        if (state.disabled == "actor") source->SetActorEnableCollision(true);
        if (state.disabled == "overlap")
        {
            overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, true);
            overlap.invoke(box);
        }
        if (state.disabled == "query")
        {
            collision.copy_at(0, state.collision);
            collision.invoke(box);
        }
        if (!source->GetActorEnableCollision() || reflect::flag(box, STR("bGenerateOverlapEvents")) != true ||
            reflect::read_bool(box, query_path) != true) return "stock_wall_fixture_restore_failed";
        state = {};
        return "stock-wall-source-restored";
    }

    U::FWeakObjectPtr runtime_exit_fixture;
    std::string stage_runtime_exit_fixture(U::UWorld*, U::AActor*, U::AActor*, U::UObject*);

    std::string zone_fixture_cross(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto map = session::world_package(world);
        const StockOverlap* route{};
        unsigned step = request.action;
        const bool runtime_source = step == read_runtime_exit_wall || step == cross_runtime_exit ||
            step == disable_runtime_exit || step == enable_runtime_exit;
        if (step == read_runtime_exit_wall) step = read_stock_wall_shape;
        if (step == cross_runtime_exit) step = 200;
        auto pawn_name = std::string_view{request.pawn};
        std::string_view disable;
        if (step == disable_stock_wall)
        {
            const auto separator = pawn_name.find('|');
            if (separator == pawn_name.npos) return "stock_wall_fixture_request";
            disable = pawn_name.substr(0, separator);
            pawn_name.remove_prefix(separator + 1);
            if (disable.empty()) return "stock_wall_fixture_request";
        }
        std::span<const StockOverlap> candidates{stock_overlaps};
#ifdef SILVERFISH_PRIVATE_STOCK_DOCK_COMBAT
        if (((step >= 190 && step <= 192) || (step >= dock_wall_host_retreat && step <= dock_wall_host_cross)) &&
            stock_dock_combat_fixture_enabled())
        {
            candidates = stock_dock_overlaps;
            if (step <= 192) step -= 188;
        }
#endif
        for (const auto& candidate : candidates)
            if (candidate.map == map) route = &candidate;
        if (!route) return "zone_fixture_wrong_stock_map";
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        U::AActor* remote{};
        if (role == Role::host)
        {
            const auto roster = session::observe_host_roster(world, map, seat.controller.Get(), local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "zone_fixture_roster_unavailable";
            const auto& peer = roster.roster->guests.front();
            if (peer.state == session::RosterMemberState::ready && peer.pawn_name == pawn_name) remote = peer.pawn;
        }
        else if ((step == dock_wall_guest_attempt || step == sweep_projected_exit_wall) &&
                 RC::to_utf8_string(local->GetFullName()) == request.pawn)
        {
            const auto snapshot = session::observe(world, session::Seat::guest, map, false);
            if (snapshot && snapshot->pawns.size() == 2 && snapshot->pawns.front().actor == local)
                remote = snapshot->pawns.back().actor;
        }
        if (!remote || !bool_field(local, STR("Dead"), false) || !bool_field(remote, STR("Dead"), false))
            return "zone_fixture_exact_live_party_required";

        const auto placed = [&](const U::TCHAR* name) {
            const auto path = world->GetPathName() + STR(":PersistentLevel.") + name;
            return find<U::UObject>(path.c_str());
        };
        auto* exit = placed(route->actor);
        auto* marker = placed(route->spawn);
        if (!exact(exit, stock_exit_type) || static_cast<U::AActor*>(exit)->GetWorld() != world ||
            !exit->HasAnyFlags(U::RF_WasLoaded) || !live(marker) || static_cast<U::AActor*>(marker)->GetWorld() != world)
            return "zone_fixture_stock_exit_unavailable";
        if (step == remove_runtime_exit)
        {
            auto* spawned = U::Cast<U::AActor>(runtime_exit_fixture.Get());
            if (!live(spawned) || spawned->GetWorld() != world) return "zone_fixture_runtime_exit_missing";
            spawned->SetActorEnableCollision(false);
            spawned->K2_DestroyActor();
            runtime_exit_fixture.Reset();
            static_cast<U::AActor*>(exit)->SetActorEnableCollision(true);
            return "stock-runtime-exit-removed";
        }
        if (runtime_source)
        {
            exit = runtime_exit_fixture.Get();
            if (!exact(exit, stock_exit_type) || exit->HasAnyFlags(U::RF_WasLoaded) ||
                static_cast<U::AActor*>(exit)->GetWorld() != world) return "zone_fixture_runtime_exit_missing";
            if (step == disable_runtime_exit || step == enable_runtime_exit)
            {
                auto* actor = static_cast<U::AActor*>(exit);
                const bool enable = step == enable_runtime_exit;
                actor->SetActorEnableCollision(enable);
                if (actor->GetActorEnableCollision() != enable) return "zone_fixture_runtime_exit_toggle_failed";
                return enable ? "stock-runtime-exit-enabled" : "stock-runtime-exit-disabled";
            }
        }
        auto* tag = field<U::FStrProperty>(exit, STR("Entrance Tag"));
        auto* marker_tag = field<U::FStrProperty>(marker, STR("EntranceTag"));
        if (!tag || !marker_tag) return "zone_fixture_stock_tag_schema";
        const auto& exit_entrance = tag->GetPropertyValueInContainer(exit);
        const auto& spawn_entrance = marker_tag->GetPropertyValueInContainer(marker);
        if (std::wstring_view{*exit_entrance} != route->entrance) return "zone_fixture_stock_exit_tag_mismatch";
        if (std::wstring_view{*spawn_entrance} != route->spawn_tag) return "zone_fixture_stock_spawn_tag_mismatch";
        auto* box = object_field(exit, STR("Box"));
        auto* arrow = object_field(marker, STR("Arrow"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != exit ||
            !live(arrow) || arrow->GetOuterPrivate() != marker)
            return "zone_fixture_stock_components_unavailable";
        if (step == stage_runtime_exit)
            return stage_runtime_exit_fixture(world, local, static_cast<U::AActor*>(exit), box);
        if (step == disable_stock_wall || step == restore_stock_wall)
            return wall_fixture_toggle(static_cast<U::AActor*>(exit), box, disable);
        if (step == pass_disabled_stock_wall)
        {
            if (wall_fixture_state.source.Get() != exit || wall_fixture_state.box.Get() != box)
                return "stock_wall_fixture_disabled_scope";
        }
        else if (!bool_field(box, STR("bGenerateOverlapEvents"), true))
            return "zone_fixture_stock_components_unavailable";
        const auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        const auto center = zone_fixture_vector(box, location), anchor = zone_fixture_vector(arrow, location);
        const auto extent = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        const auto forward = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:GetForwardVector"));
        const auto right = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:GetRightVector"));
        if (!center || !anchor || !extent || !forward || !right ||
            (*extent)[0] < 1 || (*extent)[1] < 1 || (*extent)[2] < 35 || (*extent)[2] > 50000)
            return "zone_fixture_stock_geometry_unavailable";
        if (zone_fixture_overlap(box, local) != false)
            return "zone_fixture_host_already_overlapping";

        const bool along_forward = (*extent)[0] <= (*extent)[1];
        const auto& normal = along_forward ? *forward : *right;
        const auto& tangent = along_forward ? *right : *forward;
        const double depth = (*extent)[along_forward ? 0 : 1];
        const double width = (*extent)[along_forward ? 1 : 0];
        const double direction = zone_fixture_side(*anchor, *center, normal) >= 0 ? 1 : -1;
        if (depth > 40000 || width > 40000 || std::abs(normal[2]) > .3 || std::abs(tangent[2]) > .3)
            return "zone_fixture_stock_axes_unavailable";
        const double interior = std::max(0., width - 50.);
        const double approach = std::max(0., width - 25.);
        const double lateral = std::clamp(zone_fixture_side(*anchor, *center, tangent), -interior, interior);
        const double z = std::clamp((*anchor)[2], (*center)[2] - (*extent)[2] + 30,
                                   (*center)[2] + (*extent)[2] - 30);
        auto point = [&](double outward, double lane, double height) {
            return U::FVector{(*center)[0] + direction * normal[0] * outward + tangent[0] * lane,
                              (*center)[1] + direction * normal[1] * outward + tangent[1] * lane, height};
        };
        const auto force_net = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
        const auto force_update = [&](U::AActor* pawn) {
            if (force_net && force_net->GetNumParms() == 0 && force_net->GetParmsSize() == 0 &&
                force_net->HasAnyFunctionFlags(U::FUNC_Native))
                pawn->ProcessEvent(force_net, nullptr);
        };
        auto* pawn = step == 2 ? remote : local;
        auto original = pawn->K2_GetActorLocation();
        const auto facing = pawn->K2_GetActorRotation();
        const auto wall_square = [](U::FVector first, U::FVector second) {
            const auto dx = first.X() - second.X(), dy = first.Y() - second.Y(), dz = first.Z() - second.Z();
            return dx * dx + dy * dy + dz * dz;
        };
        if (step == 198 || step == dock_wall_host_retreat || step == dock_wall_guest_retreat)
        {
            auto* retreating = step == dock_wall_host_retreat ? local : remote;
            auto* waiting = retreating == local ? remote : local;
            const auto retreat = point(depth + 2250., lateral, retreating->K2_GetActorLocation().Z());
            if (!retreating->K2_TeleportTo(retreat, retreating->K2_GetActorRotation()))
                return "zone_fixture_wall_retreat_unavailable";
            if (wall_square(retreating->K2_GetActorLocation(), waiting->K2_GetActorLocation()) <= 1500. * 1500.)
                return "zone_fixture_wall_party_not_separated";
            force_update(retreating);
            return "stock_wall_party_separated";
        }
        if (step == sweep_projected_exit_wall)
        {
            const FixtureVector origin{original.X(), original.Y(), original.Z()};
            const auto lane = std::clamp(zone_fixture_side(origin, *center, tangent), -interior, interior);
            const auto target = point(std::max(0., depth - 135.), lane, original.GetZ());
            const auto hit = zone_fixture_sweep(local, target);
            if (!local->K2_TeleportTo(original, facing)) return "zone_fixture_projected_exit_restore_failed";
            if (!hit || !exact(*hit, STR("/Script/Engine.TriggerBox")) || (*hit)->HasAnyFlags(U::RF_WasLoaded))
                return "zone_fixture_projected_exit_no_blocker";
            const auto shape = zone_fixture_vector(object_field(*hit, STR("RootComponent")),
                STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
            if (!shape) return "zone_fixture_projected_exit_extent";
            return std::format("stock-projected-exit-wall\t{:.2f}\t{:.2f}", (*shape)[0], (*shape)[1]);
        }
        if (step == pass_disabled_stock_wall)
        {
            if (wall_square(remote->K2_GetActorLocation(), original) <= 1500. * 1500.)
                return "zone_fixture_wall_party_distance_mismatch";
            const FixtureVector origin{original.X(), original.Y(), original.Z()};
            const auto lane = std::clamp(zone_fixture_side(origin, *center, tangent), -interior, interior);
            const auto target = point(std::max(0., depth - 135.), lane, original.GetZ());
            const auto hit = zone_fixture_sweep(local, target);
            const auto gap = wall_square(local->K2_GetActorLocation(), target);
            const bool inside = zone_fixture_overlap(box, local) == true;
            if (!local->K2_TeleportTo(original, facing))
                return "zone_fixture_wall_approach_restore_failed";
            if (!hit || inside) return "stock_wall_fixture_disabled_sweep_failed";
            if (*hit && exact(*hit, STR("/Script/Engine.TriggerBox")) && !(*hit)->HasAnyFlags(U::RF_WasLoaded))
                return "stock-wall-fixture-waiting-for-removal";
            return !*hit && gap < 1. ? "stock-wall-disabled-pawn-passed" : "stock_wall_fixture_disabled_still_blocked";
        }
        if (step == 199 || step == 200 || step == read_stock_wall_shape || step == dock_wall_guest_attempt ||
            step == dock_wall_host_attempt || step == dock_wall_host_cross)
        {
            const bool expect_block = step != 200 && step != dock_wall_host_cross;
            const auto distance = wall_square(remote->K2_GetActorLocation(), original);
            if ((distance > 1500. * 1500.) != expect_block)
                return "zone_fixture_wall_party_distance_mismatch";
            const FixtureVector origin{original.X(), original.Y(), original.Z()};
            const auto lane = std::clamp(zone_fixture_side(origin, *center, tangent), -interior, interior);
            const auto target = point(std::max(0., depth - 135.), lane, original.GetZ());
            const auto hit = zone_fixture_sweep(local, target);
            if (!hit) return "zone_fixture_wall_sweep_schema";
            const bool inside = zone_fixture_overlap(box, local) == true;
            const auto gap = wall_square(local->K2_GetActorLocation(), target);
            if (!expect_block && inside) return "stock_overlap_entered";
            if (!local->K2_TeleportTo(original, facing) || zone_fixture_overlap(box, local) != false)
                return "zone_fixture_wall_approach_restore_failed";
            if (expect_block && (inside || gap < 1.))
                return "zone_fixture_wall_separated_pawn_crossed";
            if (!exact(*hit, STR("/Script/Engine.TriggerBox")) || (*hit)->HasAnyFlags(U::RF_WasLoaded))
                return *hit ? "zone_fixture_wall_hit_wrong_actor:" + RC::to_utf8_string((*hit)->GetFullName())
                            : "zone_fixture_wall_no_blocker_hit";
            if (!expect_block) return "zone_fixture_wall_waiting_for_regroup";
            if (step == read_stock_wall_shape)
            {
                const auto* extent_path = STR("/Script/Engine.BoxComponent:GetScaledBoxExtent");
                const auto hit_extent = zone_fixture_vector(object_field(*hit, STR("RootComponent")), extent_path);
                if (!hit_extent) return "stock_wall_fixture_blocker_extent";
                if (std::abs((*hit_extent)[0] - (*extent)[0]) >= .1 ||
                    std::abs((*hit_extent)[1] - (*extent)[1]) >= .1)
                    return "stock-wall-fixture-waiting-for-resize";
                return std::format("stock-wall-fixture-sized\t{:.2f}\t{:.2f}", (*hit_extent)[0], (*hit_extent)[1]);
            }
            return role == Role::host ? "stock_wall_blocked_separated_host" : "stock_wall_blocked_separated_guest";
        }
        if (step == 4)
        {
            const auto target = point(std::max(0., depth - 135.), lateral, original.GetZ());
            // Use the same stock teleport as the approach fixture. Its real component
            // overlap calls the normal authored exit guard and publishes the request.
            if (!local->K2_TeleportTo(target, facing) || zone_fixture_overlap(box, local) != true)
                return "zone_fixture_stock_overlap_not_entered";
            force_update(local);
            return "stock_overlap_entered";
        }
        const double preferred = step == 2 ? -220. : 0.;
        for (const double offset : {preferred, preferred + 125., preferred - 125.})
        {
            const auto target = point(depth + 210., std::clamp(lateral + offset, -approach, approach), z);
            if (pawn->K2_TeleportTo(target, facing) && zone_fixture_overlap(box, pawn) == false)
            {
                force_update(pawn);
                return "stock_approach_positioned";
            }
        }
        pawn->K2_TeleportTo(original, facing);
        return "zone_fixture_stock_approach_unavailable";
    }

    std::string zone_fixture_inventory(const Seat& seat)
    {
        auto* save = object_field(seat.pawn.Get(), STR("Save"));
        if (!exact(save, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C")) ||
            save != object_field(seat.instance.Get(), STR("SaveSlot_Ref")) ||
            !silverfish::native_guest_item::inventory_bootstrap_ready(save))
            return "zone_fixture_guest_save_not_ready";
        auto* backpack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
        auto* row_type = row ? row->GetStruct().Get() : nullptr;
        auto* item = field<U::FClassProperty>(row_type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* guid = field<U::FStructProperty>(row_type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* character = field<U::FStructProperty>(save, STR("Character"));
        if (!item || !guid || !character || guid->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")) ||
            guid->GetSize() != 16 ||
            character->GetStruct().Get() != find<U::UScriptStruct>(
                STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct")))
            return "zone_fixture_guest_inventory_schema";
        auto* bag = find<U::UClass>(stock_bag_type);
        if (!bag) return "zone_fixture_guest_starter_class_unavailable";
        std::array<std::uint32_t, 4> identity{};
        U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() > 256) return "zone_fixture_guest_inventory_bounds";
        for (int i = 0; i < rows.Num(); ++i)
        {
            auto* value = rows.GetRawPtr(i);
            auto* type = item->GetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(value));
            if (type != bag) continue;
            if (identity != std::array<std::uint32_t, 4>{}) return "zone_fixture_guest_starter_conflict";
            std::memcpy(identity.data(), guid->ContainerPtrToValuePtr<void>(value), sizeof(identity));
        }
        if (identity == std::array<std::uint32_t, 4>{}) return "zone_fixture_guest_starter_absent";
        U::FString profile;
        character->ExportTextItem_Direct(profile, character->ContainerPtrToValuePtr<void>(save), nullptr, save, U::PPF_Delimited);
        if (profile.Len() < 2 || profile.Len() > 8192) return "zone_fixture_guest_character_unavailable";
        const auto bytes = RC::to_utf8_string(std::wstring_view{*profile, static_cast<std::size_t>(profile.Len())});
        if (bytes.size() > 8192 || bytes.find_first_of("\r\n\t") != std::string::npos)
            return "zone_fixture_guest_character_unavailable";
        return std::format("inventory\t{:08X}{:08X}{:08X}{:08X}\t{}",
            identity[0], identity[1], identity[2], identity[3], bytes);
    }

#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    bool stock_door_fixture_enabled();
    std::string stock_door_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
#endif

#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    bool stock_crate_fixture_enabled();
    std::string stock_crate_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_runtime_crate_fixture_enabled();
#endif

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    bool stock_inventory_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_PROOF");
    }

    std::string stock_inventory_drag(const Seat& seat, U::UObject* screen, std::string_view identity)
    {
        using Guid = std::array<std::uint32_t, 4>;
        const auto parse = [](std::string_view encoded) -> std::optional<Guid> {
            if (encoded.size() != 32 || !std::ranges::all_of(encoded, [](char value) {
                    return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'F');
                })) return {};
            Guid result{};
            for (std::size_t i = 0; i < result.size(); ++i)
            {
                const auto* digits = encoded.data() + 8 * i;
                const auto [last, error] = std::from_chars(digits, digits + 8, result[i], 16);
                if (error != std::errc{} || last != digits + 8) return {};
            }
            return result == Guid{} ? std::nullopt : std::optional{result};
        };
        const auto separator = identity.find('|');
        const auto source = identity.substr(0, separator);
        const auto wanted = parse(source);
        const bool merging = separator != std::string_view::npos;
        const auto receiving = merging ? parse(identity.substr(separator + 1)) : std::nullopt;
        if (!wanted || (merging && (!receiving || receiving == wanted))) return "stock_inventory_move_invalid_guid";

        auto* pawn = seat.pawn.Get();
        auto* save = object_field(pawn, STR("Save"));
        auto* manager = object_field(screen, STR("ItemManager"));
        auto* backpack = object_field(screen, STR("BackpackPanel"));
        constexpr int sidearm = 1;
        auto* slot = ObjectArray(manager, STR("EquipSlots")).at(sidearm);
        auto* slot_index = field<U::FIntProperty>(slot, STR("ItemIndex"));
        auto* slot_inventory = field<U::FIntProperty>(slot, STR("InventoryIndex"));
        auto* hover = field<U::FObjectProperty>(manager, STR("HoveredCard"));
        if (!live(save) || !exact(slot, STR("/Game/Classes/GUI/New/Components/ItemSlot.ItemSlot_C")) ||
            object_field(slot, STR("Target")) != pawn || object_field(slot, STR("ItemManager")) != manager ||
            !slot_index || slot_index->GetPropertyValueInContainer(slot) != sidearm ||
            !slot_inventory || slot_inventory->GetPropertyValueInContainer(slot) != 0 || !hover ||
            !bool_field(manager, STR("HoldingItem"), false) || !bool_field(manager, STR("IsTakingItem"), false))
            return "stock_inventory_move_ui_unavailable";

        auto* pack_property = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* slots_property = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* pack_row = pack_property ? U::CastField<U::FStructProperty>(pack_property->GetInner()) : nullptr;
        auto* slot_row = slots_property ? U::CastField<U::FStructProperty>(slots_property->GetInner()) : nullptr;
        auto* item = pack_row ? pack_row->GetStruct().Get() : nullptr;
        auto* item_guid = field<U::FStructProperty>(item, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* item_class = field<U::FClassProperty>(item, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* item_ammo = field<U::FIntProperty>(item, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        auto* held = field<U::FStructProperty>(manager, STR("HeldItem"));
        if (!item || !slot_row || slot_row->GetStruct().Get() != item || !item_class || !item_ammo || !item_guid ||
            item_guid->GetSize() != sizeof(Guid) || item_guid->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")) ||
            !held || held->GetStruct().Get() != item) return "stock_inventory_move_item_schema_unavailable";

        const auto guid = [&](const void* row) {
            Guid value{};
            std::memcpy(value.data(), item_guid->ContainerPtrToValuePtr<void>(row), sizeof(value));
            return value;
        };
        const auto type = [&](const void* row) {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(row));
        };
        const auto current = [&] {
            ObjectArray menus(seat.controller.Get(), STR("MenuStack"));
            return seat.pawn.Get() == pawn && live(pawn) && live(save) && live(screen) && live(manager) &&
                   menus.size() == 1 && menus.at(0) == screen && object_field(screen, STR("ItemManager")) == manager &&
                   object_field(pawn, STR("Save")) == save && object_field(seat.instance.Get(), STR("SaveSlot_Ref")) == save;
        };
        struct Location { U::UObject* item_class; int rounds; bool in_sidearm; };
        const auto locate = [&](const Guid& key) -> std::optional<Location> {
            if (!current()) return {};
            U::FScriptArrayHelper bag(pack_property, pack_property->ContainerPtrToValuePtr<void>(save));
            U::FScriptArrayHelper equipment(slots_property, slots_property->ContainerPtrToValuePtr<void>(save));
            if (bag.Num() < 0 || bag.Num() > 4096 || equipment.Num() < 8 || equipment.Num() > 64) return {};
            const auto* sidearm_row = equipment.GetRawPtr(sidearm);
            const bool in_sidearm = guid(sidearm_row) == key;
            if (!merging && !in_sidearm && (type(sidearm_row) || guid(sidearm_row) != Guid{})) return {};
            const void* found = in_sidearm ? sidearm_row : nullptr;
            for (int index = 0; index < equipment.Num(); ++index)
                if (index != sidearm && guid(equipment.GetRawPtr(index)) == key) return {};
            for (int index = 0; index < bag.Num(); ++index)
            {
                const auto* row = bag.GetRawPtr(index);
                if (guid(row) != key) continue;
                if (found) return {};
                found = row;
            }
            auto* row_type = found ? type(found) : nullptr;
            if (!live(row_type)) return {};
            return Location{row_type, item_ammo->GetPropertyValueInContainer(found), in_sidearm};
        };
        const auto before = locate(*wanted);
        if (!before) return "stock_inventory_move_exact_item_missing";
        const auto receiver_before = merging ? locate(*receiving) : std::nullopt;
        if (merging && (!receiver_before || before->in_sidearm || receiver_before->in_sidearm ||
            receiver_before->item_class != before->item_class || before->rounds <= 0 ||
            receiver_before->rounds <= 0 || receiver_before->rounds > INT32_MAX - before->rounds))
            return "stock_inventory_merge_preimage_unavailable";

        const auto matches_card = [&](U::UObject* card, U::UObject* panel, const Guid& key) {
            if (!exact(card, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C")) ||
                object_field(card, STR("InventoryWidget")) != panel || object_field(card, STR("ItemManager")) != manager)
                return false;
            auto* card_item = field<U::FStructProperty>(card, STR("Item"));
            if (!card_item || card_item->GetStruct().Get() != item) return false;
            const auto* value = card_item->ContainerPtrToValuePtr<void>(card);
            return guid(value) == key && type(value) == before->item_class;
        };
        auto* card = before->in_sidearm ? object_field(slot, STR("ItemCard")) : nullptr;
        auto* origin = before->in_sidearm ? slot : backpack;
        auto* target = before->in_sidearm ? backpack : slot;
        if (!before->in_sidearm)
        {
            ObjectArray cards(backpack, STR("Cards"));
            if (cards.size() < 1 || cards.size() > 4096) return "stock_inventory_move_backpack_cards_unavailable";
            for (int index = 0; index < cards.size(); ++index)
            {
                auto* candidate = cards.at(index);
                if (!matches_card(candidate, origin, *wanted)) continue;
                if (card) return "stock_inventory_move_duplicate_card";
                card = candidate;
            }
        }
        if (!matches_card(card, origin, *wanted)) return "stock_inventory_move_exact_card_missing";
        if (merging) target = backpack;

        const auto no_arguments = [&](const U::TCHAR* name) -> U::UFunction* {
            auto* fn = manager->GetFunctionByNameInChain(U::FName{name});
            return fn && fn->GetOuterPrivate() == manager->GetClassPrivate() && !fn->GetNumParms() && !fn->GetParmsSize() &&
                !fn->GetReturnProperty() && !fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? fn : nullptr;
        };
        auto* begin = no_arguments(STR("InitiateItemTake"));
        auto* finish = no_arguments(STR("FinalTakeItem"));
        auto* cancel = no_arguments(STR("CancelTakeItem"));
        auto* insert = manager->GetFunctionByNameInChain(U::FName{STR("InsertItem")});
        auto* destination = field<U::FObjectProperty>(insert, STR("InventoryWidget"));
        auto* index = field<U::FIntProperty>(insert, STR("Index"));
        struct InsertArgs { U::UObject* panel; std::int32_t index; };
        if (!begin || !finish || !cancel || !insert || insert->GetOuterPrivate() != manager->GetClassPrivate() ||
            insert->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || insert->GetReturnProperty() ||
            insert->GetNumParms() != 2 || insert->GetParmsSize() < sizeof(void*) + sizeof(std::int32_t) ||
            insert->GetParmsSize() > sizeof(InsertArgs) || !destination || !index ||
            destination->GetOffset_Internal() != 0 || index->GetOffset_Internal() != sizeof(void*) ||
            !destination->HasAnyPropertyFlags(U::CPF_Parm) || !index->HasAnyPropertyFlags(U::CPF_Parm) ||
            !destination->GetPropertyClass().Get() || !target->IsA(destination->GetPropertyClass().Get()) ||
            !origin->IsA(destination->GetPropertyClass().Get())) return "stock_inventory_move_stock_wrappers_unavailable";

        hover->SetObjectPropertyValue(hover->ContainerPtrToValuePtr<void>(manager), card);
        manager->ProcessEvent(begin, nullptr);
        if (!current()) return "stock_inventory_move_owner_changed";
        manager->ProcessEvent(finish, nullptr);
        const auto on_cursor = [&] {
            return current() && bool_field(manager, STR("HoldingItem"), true) &&
                guid(held->ContainerPtrToValuePtr<void>(manager)) == *wanted;
        };
        if (!on_cursor())
        {
            if (current() && bool_field(manager, STR("HoldingItem"), false)) manager->ProcessEvent(cancel, nullptr);
            return "stock_inventory_move_exact_cursor_unavailable";
        }
        InsertArgs put{target, before->in_sidearm ? -1 : sidearm};
        if (merging)
        {
            // FinalTakeItem can rebuild the list. Find the destination card after the source is held.
            ObjectArray cards(backpack, STR("Cards"));
            put.index = -1;
            for (int i = 0; i < cards.size() && i < 4096; ++i)
                if (auto* candidate = cards.at(i); matches_card(candidate, backpack, *receiving))
                {
                    hover->SetObjectPropertyValue(hover->ContainerPtrToValuePtr<void>(manager), candidate);
                    put.index = i;
                    break;
                }
            if (put.index < 0)
            {
                if (auto* restore = no_arguments(STR("ReturnItem"))) manager->ProcessEvent(restore, nullptr);
                return "stock_inventory_merge_destination_unavailable";
            }
        }
        manager->ProcessEvent(insert, &put);
        if (on_cursor())
        {
            if (merging)
            {
                if (auto* restore = no_arguments(STR("ReturnItem"))) manager->ProcessEvent(restore, nullptr);
            }
            else
            {
                InsertArgs restore{origin, before->in_sidearm ? sidearm : -1};
                manager->ProcessEvent(insert, &restore);
            }
            return "stock_inventory_move_destination_declined";
        }
        const auto after = locate(*wanted);
        if (merging)
        {
            const auto receiver_after = locate(*receiving);
            if (after || !receiver_after || receiver_after->in_sidearm ||
                !bool_field(manager, STR("HoldingItem"), false) ||
                receiver_after->item_class != before->item_class ||
                receiver_after->rounds != before->rounds + receiver_before->rounds)
                return "stock_inventory_merge_readback_unverified";
            return std::format("stock-inventory-merge\t{}\t{}", identity.substr(separator + 1), receiver_after->rounds);
        }
        if (!after || !bool_field(manager, STR("HoldingItem"), false) || after->in_sidearm == before->in_sidearm ||
            after->item_class != before->item_class || after->rounds != before->rounds)
            return "stock_inventory_move_readback_unverified";
        return std::format("stock-inventory-move\t{}\t{}\t{}",
            after->in_sidearm ? "sidearm" : "backpack", source, after->rounds);
    }

    constexpr auto fixture_food_class = STR("/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches_C");
    constexpr auto fixture_bandage_class = STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C");
    constexpr unsigned seed_bandage = 201, use_bandage = 202, read_regen = 203;
    constexpr auto fixture_blueprint_class = STR(
        "/Game/Classes/Items/Books_Items/BluePrint_HomeBrewMed.BluePrint_HomeBrewMed_C");
    constexpr auto fixture_kit_class = STR("/Game/Classes/Items/AmmoKit_9mm.AmmoKit_9mm_C");

    constexpr const U::TCHAR* fixture_package_class(unsigned action)
    {
        switch (action)
        {
        case 137: case 138: return STR("/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C");
        case 139: case 140: return STR("/Game/Classes/Items/Package_Mail.Package_Mail_C");
        case 141: case 142: return STR("/Game/Classes/Items/Package_Mail_Small.Package_Mail_Small_C");
        case 231: case 232: return STR("/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C");
        default: return nullptr;
        }
    }

    bool package_seed_action(unsigned action) { return fixture_package_class(action) && action % 2 == 1; }
    bool package_use_action(unsigned action) { return fixture_package_class(action) && action % 2 == 0; }

    bool stock_personal_use_fixture_enabled()
    {
        return stock_inventory_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_PERSONAL_USE_PROOF");
    }

    std::string stock_inventory_use(const Seat& seat, U::UObject* screen, std::string_view identity, unsigned action)
    {
        using Guid = std::array<std::uint32_t, 4>;
        const bool blueprint = action == 31, kit = action == 33, bandage = action == use_bandage;
        const auto* package = fixture_package_class(action);
        auto* pawn = seat.pawn.Get();
        auto* save = object_field(pawn, STR("Save"));
        auto* manager = object_field(screen, STR("ItemManager"));
        auto* backpack = object_field(screen, STR("BackpackPanel"));
        auto* menu = object_field(manager, STR("ItemContextMenu"));
        const auto same_owner = [&] {
            return live(pawn) && live(save) && seat.pawn.Get() == pawn &&
                object_field(seat.controller.Get(), STR("Pawn")) == pawn &&
                object_field(pawn, STR("Save")) == save && object_field(seat.instance.Get(), STR("SaveSlot_Ref")) == save;
        };
        const auto current = [&] {
            return same_owner() && live(manager) && live(menu) && live(backpack) &&
                ObjectArray(seat.controller.Get(), STR("MenuStack")).at(0) == screen;
        };
        if (identity.size() != 32 || !current()) return "stock_personal_use_owner_unavailable";
        Guid wanted{};
        for (std::size_t i = 0; i < wanted.size(); ++i)
        {
            const auto* digits = identity.data() + 8 * i;
            const auto [last, error] = std::from_chars(digits, digits + 8, wanted[i], 16);
            if (error != std::errc{} || last != digits + 8) return "stock_personal_use_guid_invalid";
        }
        if (wanted == Guid{}) return "stock_personal_use_guid_invalid";
        auto* type = find<U::UClass>(package ? package : kit ? fixture_kit_class :
            blueprint ? fixture_blueprint_class : bandage ? fixture_bandage_class : fixture_food_class);
        auto* item = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct"));
        auto* item_guid = field<U::FStructProperty>(item, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* item_class = field<U::FClassProperty>(item, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* vital = field<U::FDoubleProperty>(save, bandage ? STR("PlayerRegen") : STR("PlayerFood"));
        auto* pack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = pack ? U::CastField<U::FStructProperty>(pack->GetInner()) : nullptr;
        if (!type || !item_guid || item_guid->GetSize() != sizeof(Guid) || !item_class || !vital ||
            !row || row->GetStruct().Get() != item) return "stock_personal_use_item_schema_unavailable";
        const auto matches = [&](const void* value) {
            return !std::memcmp(item_guid->ContainerPtrToValuePtr<void>(value), wanted.data(), sizeof(wanted)) &&
                item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(value)) == type;
        };
        const auto count = [&] {
            U::FScriptArrayHelper items(pack, pack->ContainerPtrToValuePtr<void>(save));
            if (items.Num() < 0 || items.Num() > 4096) return -1;
            int found{};
            for (int i = 0; i < items.Num(); ++i) found += matches(items.GetRawPtr(i));
            return found;
        };
        const auto find_card = [&]() -> U::UObject* {
            ObjectArray cards(backpack, STR("Cards"));
            if (count() != 1 || cards.size() < 1 || cards.size() > 4096) return nullptr;
            U::UObject* card{};
            for (int i = 0; i < cards.size(); ++i)
            {
                auto* candidate = cards.at(i);
                if (!exact(candidate, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C")) ||
                    object_field(candidate, STR("InventoryWidget")) != backpack ||
                    object_field(candidate, STR("ItemManager")) != manager) continue;
                auto* value = field<U::FStructProperty>(candidate, STR("Item"));
                if (!value || value->GetStruct().Get() != item ||
                    !matches(value->ContainerPtrToValuePtr<void>(candidate))) continue;
                if (card) return nullptr;
                card = candidate;
            }
            return card;
        };
        const auto script = [manager](const U::TCHAR* name, int parameters, int size) -> U::UFunction* {
            auto* function = manager->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
            return function && function->GetOuterPrivate() == manager->GetClassPrivate() &&
                function->GetNumParms() == parameters && function->GetParmsSize() == size &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
                ? function : nullptr;
        };
        const auto before = vital->GetPropertyValueInContainer(save);
        if (action == 24 || blueprint)
        {
            auto* begin = script(STR("InitiateItemTake"), 0, 0);
            auto* take = script(STR("FinalTakeItem"), 0, 0);
            auto* insert = script(STR("InsertItem"), 2, 16);
            if (!insert) insert = script(STR("InsertItem"), 2, 12);
            auto* avatar = object_field(screen, STR("PlayerCard"));
            auto* destination = field<U::FObjectProperty>(insert, STR("InventoryWidget"));
            auto* index = field<U::FIntProperty>(insert, STR("Index"));
            auto* hover = field<U::FObjectProperty>(manager, STR("HoveredCard"));
            auto* held = field<U::FStructProperty>(manager, STR("HeldItem"));
            if (!begin || !take || !live(avatar) || !destination || !index || !hover ||
                !held || held->GetStruct().Get() != item || destination->GetOffset_Internal() != 0 ||
                !destination->GetPropertyClass().Get() || !avatar->IsA(destination->GetPropertyClass().Get()) ||
                !backpack->IsA(destination->GetPropertyClass().Get()) ||
                index->GetOffset_Internal() != sizeof(void*)) return "stock_personal_use_drag_wrappers_unavailable";
            const auto drag = [&] {
                auto* card = find_card();
                if (!card || !current()) return false;
                hover->SetObjectPropertyValue(hover->ContainerPtrToValuePtr<void>(manager), card);
                manager->ProcessEvent(begin, nullptr);
                if (!current()) return false;
                manager->ProcessEvent(take, nullptr);
                return current() && bool_field(manager, STR("HoldingItem"), true) &&
                    matches(held->ContainerPtrToValuePtr<void>(manager));
            };
            if (!drag()) return "stock_personal_use_drag_unavailable";
            struct InsertArgs { U::UObject* panel; std::int32_t index; };
            if (!blueprint)
            {
                InsertArgs cancel{backpack, -1};
                manager->ProcessEvent(insert, &cancel);
                if (!current() || !bool_field(manager, STR("HoldingItem"), false) || count() != 1 ||
                    vital->GetPropertyValueInContainer(save) != before) return "stock_personal_use_cancel_changed_item";
                if (!drag()) return "stock_personal_use_drag_unavailable";
            }
            InsertArgs put{avatar, -1};
            manager->ProcessEvent(insert, &put);
            if (!same_owner()) return "stock_personal_use_owner_changed";
            ObjectArray menus(seat.controller.Get(), STR("MenuStack"));
            auto* modal = menus.at(menus.size() - 1);
            if (exact(modal, STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C")))
            {
                auto* confirm = modal->GetFunctionByNameInChain(U::FName{
                    STR("BndEvt__ConfirmationScreen_Button_Confirm_K2Node_ComponentBoundEvent_2_Pressed__DelegateSignature"),
                    U::FNAME_Find});
                if (!confirm || confirm->GetOuterPrivate() != modal->GetClassPrivate() || confirm->GetNumParms() ||
                    confirm->GetParmsSize() || confirm->GetReturnProperty() ||
                    confirm->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
                    return "stock_personal_use_drag_confirmation_unavailable";
                modal->ProcessEvent(confirm, nullptr);
            }
            if (!blueprint && vital->GetPropertyValueInContainer(save) <= before)
                return std::format("stock_personal_use_drag_no_effect\t{}\t{}",
                    live(modal) ? RC::to_utf8_string(modal->GetClassPrivate()->GetPathName()) : "-",
                    bool_field(manager, STR("HoldingItem"), true));
        }
        else
        {
            auto* card = find_card();
            auto* open = script(STR("OpenContextMenu"), 1, sizeof(void*));
            auto* use = script(STR("ActionUse"), 0, 0);
            if (!card || !open || !use) return "stock_personal_use_wrappers_unavailable";
            U::FObjectProperty* argument{};
            for (auto* property : U::TFieldRange<U::FProperty>(open, U::EFieldIterationFlags::None))
                if (property->HasAnyPropertyFlags(U::CPF_Parm)) argument = U::CastField<U::FObjectProperty>(property);
            if (!argument || argument->GetOffset_Internal() != 0 || argument->GetArrayDim() != 1 ||
                argument->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ||
                !argument->GetPropertyClass().Get() || !card->IsA(argument->GetPropertyClass().Get()))
                return "stock_personal_use_wrappers_unavailable";
            manager->ProcessEvent(open, &card);
            if (!current() || object_field(menu, STR("Item Card")) != card) return "stock_personal_use_menu_unavailable";
            if (kit || package)
            {
                auto* read = menu->GetFunctionByNameInChain(U::FName{
                    STR("BndEvt__ItemContextMenu_Button_Use_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"), U::FNAME_Find});
                if (!read || read->GetOuterPrivate() != menu->GetClassPrivate() || read->GetNumParms() || read->GetParmsSize())
                    return "stock_blueprint_read_button_unavailable";
                menu->ProcessEvent(read, nullptr);
            }
            else manager->ProcessEvent(use, nullptr);
        }
        // The stock action may close its menus before the invocation returns.
        if (!same_owner()) return "stock_personal_use_owner_changed";
        if (kit) return std::format("stock-ammo-kit-use\t{}", identity);
        if (package) return std::format("stock-package-use\t{}", identity);
        if (blueprint)
        {
            ObjectArray menus(seat.controller.Get(), STR("MenuStack"));
            auto* page = menus.at(menus.size() - 1);
            if (!exact(page, STR("/Game/Classes/GUI/BluePrint_Widget.BluePrint_Widget_C")) || count() != 1)
                return "stock_blueprint_recipe_not_displayed";
            auto* defaults = type->GetClassDefaultObject().Get();
            auto* expected = field<U::FIntProperty>(defaults, STR("Crafting Index"));
            auto* displayed = field<U::FIntProperty>(page, STR("CraftingIndex"));
            if (!expected || !displayed) return "stock_blueprint_recipe_schema_unavailable";
            const int index = expected->GetPropertyValueInContainer(defaults);
            if (index < 0 || displayed->GetPropertyValueInContainer(page) != index)
                return "stock_blueprint_recipe_mismatch";
            auto* close = page->GetFunctionByNameInChain(U::FName{STR("RemoveSelf"), U::FNAME_Find});
            if (!close || close->GetOuterPrivate() != page->GetClassPrivate() || close->GetNumParms() ||
                close->GetParmsSize() || close->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
                return "stock_blueprint_close_unavailable";
            page->ProcessEvent(close, nullptr);
            if (!current() || count() != 1) return "stock_blueprint_did_not_return_to_backpack";
            return std::format("stock-blueprint-read\t{}\t{}", identity, index);
        }
        return std::format("{}\t{}\t{:.6f}\t{:.6f}\t{}", bandage ? "stock-bandage-use" : "stock-personal-use",
            identity, before, vital->GetPropertyValueInContainer(save), count());
    }

    std::string stock_inventory_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        if (role != Role::client ||
            (request.action != 21 && request.action != 24 && request.action != 31 && request.action != 33 &&
                request.action != use_bandage && !package_use_action(request.action) &&
                !request.pawn.empty()))
            return "stock_inventory_fixture_guest_required";
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* controller = seat.controller.Get();
        auto* pawn = seat.pawn.Get();
        const auto scene = session::observe(world, session::Seat::guest, session::world_package(world), false);
        if (!scene || scene->pawns.empty() || scene->controller != controller || scene->driver != seat.driver.Get() ||
            scene->server_connection != seat.connection.Get() || scene->pawns.front().actor != pawn)
            return "stock_inventory_fixture_scope_unavailable";
        const ObjectArray menus(controller, STR("MenuStack"));
        const int count = menus.size();
        const auto inventory = silverfish::native_inventory_view::observe_ordinary(*scene);
        if (request.action == 21 || request.action == 24 || request.action == 31 || request.action == 33 ||
            request.action == use_bandage || package_use_action(request.action))
        {
            if (!inventory) return "stock_inventory_fixture_menu_unqualified";
            return request.action == 21 ? stock_inventory_drag(seat, inventory->screen, request.pawn)
                : stock_inventory_use(seat, inventory->screen, request.pawn, request.action);
        }
        if (request.action == 20)
        {
            if (inventory) return std::format("stock-inventory\topen\t{}", inventory->backpack_cards);
            return count == 0 ? "stock-inventory\tclosed\t0" : "stock_inventory_fixture_menu_unqualified";
        }
        if ((request.action == 18 && count != 0) || (request.action == 19 && !inventory))
            return "stock_inventory_fixture_unexpected_menu_state";
        return std::string(silverfish::stock_door_fixture::press_stock_inventory_tab(pawn));
    }

    constexpr auto quick_slot_pistol = STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C");

    bool quick_slot_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_QUICK_SLOT_PROOF");
    }

    bool stock_reload_fixture_enabled()
    {
        return quick_slot_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_RELOAD_PROOF");
    }

    bool stock_board_fixture_enabled();

    bool stock_reserve_fixture_enabled()
    {
        // The board turn-in consumes a specific ammo stack from the guest's backpack.
        return stock_board_fixture_enabled() || stock_reload_fixture_enabled();
    }

    bool stock_inventory_read_fixture_enabled()
    {
#ifdef SILVERFISH_PRIVATE_STOCK_DOCK_COMBAT
        if (stock_dock_combat_fixture_enabled()) return true;
#endif
        return stock_reserve_fixture_enabled();
    }

    U::UClass* load_fixture_item_class(const U::TCHAR* path, const U::TCHAR* asset_path)
    {
        if (auto* type = find<U::UClass>(path)) return type;
        const auto registry = U::UAssetRegistryHelpers::GetAssetRegistry();
        auto* object = registry.ObjectPointer;
        if (!object || object->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
            return nullptr;
        auto asset = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{asset_path, U::FNAME_Add});
        if (!asset.PackageName().IsNone()) U::UAssetRegistryHelpers::GetAsset(asset);
        return find<U::UClass>(path);
    }

    std::string select_stock_reload_ammo(const Seat& seat, const ZoneFixtureRequest& request)
    {
        auto* pawn = seat.pawn.Get();
        auto* weapon = object_field(pawn, STR("EquipedItem"));
        const auto separator = request.pawn.find('|');
        if (!live(weapon) || weapon->GetClassPrivate() != find<U::UClass>(quick_slot_pistol) || separator != 32 ||
            silverfish::native_guest_item::local_equipped_identity(pawn, weapon) != request.pawn.substr(0, separator))
            return "stock_reload_selector_weapon_unavailable";
        const auto path = RC::to_wstring(std::string_view(request.pawn).substr(separator + 1));
        auto* wanted = find<U::UClass>(path.c_str());
        auto* ammo_base = find<U::UClass>(STR("/Game/Classes/Items/Ammo_Master_BP.Ammo_Master_BP_C"));
        auto* rounds = field<U::FIntProperty>(weapon, STR("Ammo"));
        auto* widget_type = find<U::UClass>(STR("/Script/UMG.Widget"));
        auto* viewport = find<U::UFunction>(STR("/Script/UMG.Widget:IsInViewport"));
        auto* visible = viewport ? U::CastField<U::FBoolProperty>(viewport->GetReturnProperty()) : nullptr;
        if (!wanted || !ammo_base || wanted == ammo_base || !wanted->IsChildOf(ammo_base) || !rounds ||
            !widget_type || !visible || viewport->GetOuterPrivate() != widget_type ||
            !viewport->HasAnyFunctionFlags(U::FUNC_Native) || visible->GetOffset_Internal() ||
            viewport->GetNumParms() != 1 || viewport->GetParmsSize() != 1)
            return "stock_reload_selector_schema_unavailable";
        const auto before = rounds->GetPropertyValueInContainer(weapon);
        if (before <= 0) return "stock_reload_selector_loaded_weapon_required";
        if (const auto held = silverfish::stock_door_fixture::hold_stock_reload(pawn); held != "stock_reload_hold_opened")
            return std::string(held);

        const auto in_viewport = [&](U::UObject* widget) {
            if (!live(widget) || !widget->IsA(widget_type)) return false;
            std::byte parameter{};
            widget->ProcessEvent(viewport, &parameter);
            return visible->GetPropertyValueInContainer(&parameter);
        };
        auto* type = find<U::UClass>(STR("/Game/Classes/GUI/New/AmmoTypeSelect.AmmoTypeSelect_C"));
        U::UObject* selector{};
        bool duplicate{};
        U::UObjectGlobals::ForEachUObject([&](U::UObject* object, int, int) {
            if (!type || !live(object) || object->GetClassPrivate() != type ||
                object_field(object, STR("As Player FP")) != pawn || object_field(object, STR("Weapon")) != weapon ||
                !bool_field(object, STR("Medical"), false) || !in_viewport(object)) return RC::LoopAction::Continue;
            if (selector) duplicate = true;
            selector = object;
            return duplicate ? RC::LoopAction::Break : RC::LoopAction::Continue;
        });
        auto* close = selector ? selector->GetFunctionByNameInChain(U::FName{STR("Close")}) : nullptr;
        auto* buttons = field<U::FArrayProperty>(selector, STR("Buttons"));
        auto* entry = buttons ? U::CastField<U::FObjectProperty>(buttons->GetInner()) : nullptr;
        auto* highlighted = field<U::FObjectProperty>(selector, STR("HighlightedButton"));
        if (!selector || duplicate || !close || close->GetOuterPrivate() != type || close->GetNumParms() ||
            close->GetParmsSize() || close->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) || !entry || !highlighted)
            return "stock_reload_selector_widget_unavailable";
        U::FScriptArrayHelper items(buttons, buttons->ContainerPtrToValuePtr<void>(selector));
        if (items.Num() < 2 || items.Num() > 256) return "stock_reload_selector_no_alternate_items";
        U::UObject* match{};
        for (int index = 1; index < items.Num(); ++index)
        {
            auto* button = entry->GetObjectPropertyValue(items.GetRawPtr(index));
            if (!live(button)) continue;
            auto* item = field<U::FStructProperty>(button, STR("Item"));
            auto* item_class = item ? field<U::FClassProperty>(item->GetStruct().Get(),
                STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81")) : nullptr;
            if (!item_class || item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(
                    item->ContainerPtrToValuePtr<void>(button))) != wanted) continue;
            if (!match) match = button;
        }
        if (match) highlighted->SetObjectPropertyValue(highlighted->ContainerPtrToValuePtr<void>(selector), match);
        const U::FWeakObjectPtr widget{selector}, receiver{weapon};
        selector->ProcessEvent(close, nullptr);
        if (!match) return "stock_reload_selector_ammo_not_listed";
        if (!live(pawn) || receiver.Get() != weapon || object_field(pawn, STR("EquipedItem")) != weapon ||
            !bool_field(pawn, STR("IsChangingAmmo"), false) || in_viewport(widget.Get()))
            return "stock_reload_selector_close_unverified";
        return std::format("stock-reload-ammo-choice\t{}\t{}\t{}", request.pawn.substr(0, separator),
            RC::to_utf8_string(wanted->GetPathName()), before);
    }

    std::string quick_slot_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        using Guid = std::array<std::uint32_t, 4>;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto map = session::world_package(world);
        auto* pawn = seat.pawn.Get();
        auto* save = object_field(pawn, STR("Save"));
        auto identity = std::string_view(request.pawn);
        if (role == Role::host)
        {
            // Authenticate the exact fixture-controlled detached member again on the game thread.
            std::array<std::string_view, 3> owner;
            for (auto& field : owner)
            {
                const auto delimiter = identity.find('|');
                if (delimiter == identity.npos) return "quick_slot_fixture_invalid_host_owner";
                field = identity.substr(0, delimiter);
                identity.remove_prefix(delimiter + 1);
            }
            const auto roster = session::observe_host_roster(world, map, seat.controller.Get(),
                static_cast<U::AActor*>(pawn), 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "quick_slot_fixture_host_roster_unavailable";
            const auto& guest = roster.roster->guests.front();
            save = silverfish::native_host_guest_save::find_live(*roster.roster, save, owner[0], owner[1], owner[2]);
            if (!save || !guest.pawn || guest.pawn_name != owner[2] ||
                guest.state != session::RosterMemberState::ready || request.action == 16)
                return "quick_slot_fixture_host_detached_save_unavailable";
            pawn = guest.pawn;
        }
        else if (save != object_field(seat.instance.Get(), STR("SaveSlot_Ref")) ||
                 !silverfish::native_guest_item::inventory_bootstrap_ready(save))
            return "quick_slot_fixture_private_local_save_unavailable";

        const auto current = [&] {
            return live(pawn) && live(save) && static_cast<U::AActor*>(pawn)->GetWorld() == world &&
                object_field(pawn, STR("Save")) == save && !bool_field(pawn, STR("Dead"), true);
        };
        if (!current() || identity.size() != 32) return "quick_slot_fixture_exact_owner_unavailable";
        Guid wanted{};
        for (std::size_t i = 0; i < wanted.size(); ++i)
        {
            const auto first = identity.data() + 8 * i;
            const auto [last, error] = std::from_chars(first, first + 8, wanted[i], 16);
            if (error != std::errc{} || last != first + 8) return "quick_slot_fixture_invalid_guid";
        }
        if (wanted == Guid{}) return "quick_slot_fixture_invalid_guid";
        auto* equipment = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        auto* layout = row ? row->GetStruct().Get() : nullptr;
        auto* type = field<U::FClassProperty>(layout, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* guid = field<U::FStructProperty>(layout, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* ammo = field<U::FIntProperty>(layout, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        if (!selected || !type || !ammo || !guid || guid->GetSize() != sizeof(Guid) ||
            guid->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")))
            return "quick_slot_fixture_stock_schema_unavailable";
        if (request.action == 25)
        {
            auto* food = field<U::FDoubleProperty>(save, STR("PlayerFood"));
            return food ? std::format("stock-personal-vitals\t{:.6f}", food->GetPropertyValueInContainer(save))
                : "stock_personal_use_fixture_food_schema_unavailable";
        }
        if (request.action == read_regen)
        {
            auto* health = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
            auto* regen = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
            return health && regen ? std::format("stock-bandage-vitals\t{:.6f}\t{:.6f}",
                health->GetPropertyValueInContainer(save), regen->GetPropertyValueInContainer(save))
                : "stock_bandage_vitals_unavailable";
        }
        if (request.action == 133)
        {
            if (role != Role::client) return "stock_reload_fixture_local_read_required";
            auto* pack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
            auto* pack_row = pack ? U::CastField<U::FStructProperty>(pack->GetInner()) : nullptr;
            if (!pack_row || pack_row->GetStruct().Get() != layout) return "stock_reload_fixture_ammo_schema_unavailable";
            U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(save));
            U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
            std::optional<silverfish::loot_escrow::StockRow> exported;
            for (auto* values : {&rows, &slots})
                for (int index = 0; index < values->Num(); ++index)
                {
                    const auto* entry = values->GetRawPtr(index);
                    if (std::memcmp(guid->ContainerPtrToValuePtr<void>(entry), wanted.data(), sizeof(wanted))) continue;
                    if (exported) return "stock_reload_fixture_duplicate_guid";
                    exported = silverfish::loot_escrow::export_stock_inventory_row(save, row, entry);
                    if (!exported) return "stock_reload_fixture_row_unavailable";
                }
            return exported ? std::format("stock-reload-row\t{}\t{}\t{}", exported->guid, exported->class_path, exported->text)
                : "stock_reload_fixture_row_missing";
        }
        if (request.action == 22 || request.action == 23 || request.action == 30 || request.action == 32 ||
            request.action == 131 || request.action == seed_bandage || package_seed_action(request.action))
        {
            const bool alternate = request.action == 131;
            const bool meal = request.action == 23;
            const bool blueprint = request.action == 30;
            const bool kit = request.action == 32;
            const bool bandage = request.action == seed_bandage;
            const auto* package = fixture_package_class(request.action);
            const bool personal = meal || bandage || blueprint || kit || package;
            const int units = personal ? 1 : 9;
            auto* pack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
            const auto round_path = package ? package : kit ? fixture_kit_class : blueprint ? fixture_blueprint_class :
                meal ? fixture_food_class : bandage ? fixture_bandage_class :
                alternate ? STR("/Game/Classes/Items/Ammo_9mm_AP_BP.Ammo_9mm_AP_BP_C")
                                                     : STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C");
            const auto package_asset = package ? std::wstring_view{package}.substr(0, std::wstring_view{package}.size() - 2) :
                std::wstring_view{};
            auto* round = load_fixture_item_class(round_path, package ? std::wstring{package_asset}.c_str() : kit ?
                STR("/Game/Classes/Items/AmmoKit_9mm.AmmoKit_9mm") : blueprint ?
                STR("/Game/Classes/Items/Books_Items/BluePrint_HomeBrewMed.BluePrint_HomeBrewMed") : meal ?
                STR("/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches") : bandage ?
                STR("/Game/Classes/Items/Item_Bandage.Item_Bandage") : alternate ?
                STR("/Game/Classes/Items/Ammo_9mm_AP_BP.Ammo_9mm_AP_BP") :
                STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP"));
            auto* defaults = round ? round->GetClassDefaultObject().Get() : nullptr;
            if (!live(round) || round->GetPathName() != round_path || !defaults || defaults->IsUnreachable() ||
                defaults->GetClassPrivate() != round || !defaults->HasAnyFlags(U::RF_ClassDefaultObject))
                return "stock_reload_fixture_ammo_class_unavailable";
            auto* count = field<U::FIntProperty>(defaults, STR("Ammo"));
            auto* unit_value = field<U::FIntProperty>(defaults, STR("Value"));
            auto* unit_weight = field<U::FDoubleProperty>(defaults, STR("Weight"));
            auto* value = field<U::FIntProperty>(layout, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
            auto* weight = field<U::FDoubleProperty>(layout, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
            if (!pack || !count || !unit_value || !unit_weight || !value || !weight)
                return "stock_reload_fixture_ammo_schema_unavailable";
            if (!personal &&
                (!bool_field(defaults, STR("Stacks"), true) || count->GetPropertyValueInContainer(defaults) <= 0 ||
                    (!alternate && count->GetPropertyValueInContainer(defaults) != units)))
                return "stock_reload_fixture_ammo_quantity_unavailable";
            auto* pack_row = U::CastField<U::FStructProperty>(pack->GetInner());
            if (!pack_row || pack_row->GetStruct().Get() != layout) return "stock_reload_fixture_ammo_schema_unavailable";
            const auto reserve_value = unit_value->GetPropertyValueInContainer(defaults);
            const auto reserve_weight = unit_weight->GetPropertyValueInContainer(defaults);
            if (reserve_value < 0 || reserve_value > INT32_MAX / units || reserve_weight < 0 ||
                !std::isfinite(reserve_weight * units)) return "stock_reload_fixture_ammo_totals_unavailable";
            U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() < 0 || rows.Num() >= 4096) return "stock_reload_fixture_backpack_unavailable";
            for (int index = 0; index < rows.Num(); ++index)
                if (!std::memcmp(guid->ContainerPtrToValuePtr<void>(rows.GetRawPtr(index)), wanted.data(), sizeof(wanted)))
                    return "stock_reload_fixture_ammo_guid_exists";
            const auto destroy = [row](void* data) { row->DestroyAndFreeValue(data); };
            std::unique_ptr<void, decltype(destroy)> staged{row->AllocateAndInitializeValue(), destroy};
            if (!staged || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) || !current() ||
                type->GetObjectPropertyValue(type->ContainerPtrToValuePtr<void>(staged.get())) != round ||
                (!personal && !alternate && ammo->GetPropertyValueInContainer(staged.get()) != units))
                return "stock_reload_fixture_ammo_conversion_unavailable";
            std::memcpy(guid->ContainerPtrToValuePtr<void>(staged.get()), wanted.data(), sizeof(wanted));
            if (!blueprint && !kit && !package) ammo->SetPropertyValueInContainer(staged.get(), units);
            value->SetPropertyValueInContainer(staged.get(), units * reserve_value);
            weight->SetPropertyValueInContainer(staged.get(), units * reserve_weight);
            auto* food = meal ? field<U::FDoubleProperty>(save, STR("PlayerFood")) : nullptr;
            if (meal && !food) return "stock_personal_use_fixture_food_schema_unavailable";
            auto* health = bandage ? field<U::FDoubleProperty>(save, STR("PlayerHealth")) : nullptr;
            auto* regen = bandage ? field<U::FDoubleProperty>(save, STR("PlayerRegen")) : nullptr;
            auto* max_health = bandage ? field<U::FDoubleProperty>(pawn, STR("MaxHealth")) : nullptr;
            const auto capacity = max_health ? max_health->GetPropertyValueInContainer(pawn) : 0.;
            if (bandage && (!health || !regen || !std::isfinite(capacity) || capacity < 50))
                return "stock_bandage_vitals_unavailable";
            // The stock reload uses the first matching stack. Other crate loot stays in the backpack.
            rows.InsertValues(0);
            row->CopyCompleteValue(rows.GetRawPtr(0), staged.get());
            if (!row->Identical(rows.GetRawPtr(0), staged.get())) return "stock_reload_fixture_ammo_readback_failed";
            if (food) food->SetPropertyValueInContainer(save, 60.0);
            if (bandage)
            {
                health->SetPropertyValueInContainer(save, capacity * .4);
                regen->SetPropertyValueInContainer(save, capacity * .4);
                return "stock_bandage_seeded";
            }
            if (package) return "stock_package_seeded";
            if (blueprint) return "stock_blueprint_read_seeded";
            if (kit) return "stock_ammo_kit_seeded";
            if (alternate) return "stock_reload_alternate_reserve_seeded";
            return meal ? "stock_personal_use_seeded" : "stock_reload_reserve_seeded";
        }
        auto* pistol = request.action == 15
            ? load_fixture_item_class(quick_slot_pistol, STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol"))
            : find<U::UClass>(quick_slot_pistol);
        if (!live(pistol) || pistol->GetPathName() != quick_slot_pistol || !current())
            return "quick_slot_fixture_stock_rusty_pistol_unavailable";
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        const int slot_count = slots.Num();
        if (slot_count < 8 || slot_count > 64) return "quick_slot_fixture_stock_layout_unavailable";
        auto identity_of = [&](const void* value) {
            Guid result{};
            std::memcpy(result.data(), guid->ContainerPtrToValuePtr<void>(value), sizeof(result));
            return result;
        };
        auto item_type = [&](const void* value) {
            return type->GetObjectPropertyValue(type->ContainerPtrToValuePtr<void>(value));
        };
        constexpr int sidearm_index = 1;
        auto* slot = slots.GetRawPtr(sidearm_index);
        if (request.action == 15)
        {
            auto* defaults = pistol->GetClassDefaultObject().Get();
            if (item_type(slot) || identity_of(slot) != Guid{} ||
                selected->GetPropertyValueInContainer(save) == sidearm_index || live(object_field(pawn, STR("EquipedItem"))) ||
                !defaults || defaults->GetClassPrivate() != pistol || !defaults->HasAnyFlags(U::RF_ClassDefaultObject))
                return "quick_slot_fixture_seed_slot_not_empty";
            const auto destroy = [row](void* value) { row->DestroyAndFreeValue(value); };
            std::unique_ptr<void, decltype(destroy)> staged{row->AllocateAndInitializeValue(), destroy};
            if (!staged || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) ||
                item_type(staged.get()) != pistol || !current() || slots.Num() != slot_count ||
                slots.GetRawPtr(sidearm_index) != slot || item_type(slot))
                return "quick_slot_fixture_stock_conversion_unavailable";
            std::memcpy(guid->ContainerPtrToValuePtr<void>(staged.get()), wanted.data(), sizeof(wanted));
            ammo->SetPropertyValueInContainer(staged.get(), 7);
            row->CopyCompleteValue(slot, staged.get());
            if (!row->Identical(slot, staged.get())) return "quick_slot_fixture_seed_readback_failed";
        }
        const auto rounds = ammo->GetPropertyValueInContainer(slot);
        if (item_type(slot) != pistol || identity_of(slot) != wanted || rounds < 0 ||
            (request.action != 17 && rounds != 7))
            return "quick_slot_fixture_exact_stock_row_missing";
        const auto index = selected->GetPropertyValueInContainer(save);
        if (request.action == 16)
        {
            if (index == sidearm_index || live(object_field(pawn, STR("EquipedItem"))))
                return "quick_slot_fixture_sidearm_already_selected";
            return std::string(silverfish::stock_door_fixture::select_stock_sidearm(pawn));
        }
        auto* held = object_field(pawn, STR("EquipedItem"));
        const auto actor = live(held) && held->GetClassPrivate() == pistol
            ? RC::to_utf8_string(held->GetFullName()) : std::string{"-"};
        return std::format("quick-slot\t{}\t{}\t{}\t{}", identity, sidearm_index, index, actor);
    }
#endif

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    bool stock_power_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF");
    }

    constexpr unsigned host_gas_lamp_action = 204;
    constexpr unsigned remote_avatar_read_action = 205;

    bool stock_gas_lamp_fixture_enabled()
    {
        return stock_power_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_GAS_LAMP_PROOF");
    }

    bool stock_avatar_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_AVATAR_PROOF");
    }

    std::string stock_avatar_fixture_read(const Seat& seat, std::string_view player)
    {
        const bool detach = player.starts_with("detach@");
        const bool reveal_stock = player.starts_with("show-stock@");
        if (detach) player.remove_prefix(7);
        if (reveal_stock) player.remove_prefix(11);
        std::int32_t id{};
        const auto parsed = std::from_chars(player.data(), player.data() + player.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != player.data() + player.size() || id < 0)
            return "stock_avatar_player_id_unavailable";
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto view = silverfish::resident_avatar_view::components(world, id);
        if (!view) return "stock_avatar_view_pending";
        if (view->pawn == seat.pawn.Get() || view->pawn->GetWorld() != world)
            return "stock_avatar_observer_mismatch";
        const bool pawn_visible = bool_field(view->pawn, STR("bHidden"), false);
        const auto visible = [](U::UObject* component) {
            return live(component) && bool_field(component, STR("bVisible"), true) &&
                bool_field(component, STR("bHiddenInGame"), false) && bool_field(component, STR("bOnlyOwnerSee"), false);
        };
        auto* stock_body = object_field(view->pawn, STR("Mesh"));
        if (reveal_stock)
        {
            namespace reflection = silverfish::weather_reflection;
            if (!view->owns_body || stock_body == view->body || !live(stock_body) ||
                stock_body->GetOuterPrivate() != view->pawn) return "stock_avatar_replica_unavailable";
            reflection::Call owner_only{stock_body, STR("/Script/Engine.PrimitiveComponent:SetOnlyOwnerSee"), 1, 1};
            reflection::Call owner_hidden{stock_body, STR("/Script/Engine.PrimitiveComponent:SetOwnerNoSee"), 1, 1};
            reflection::Call hidden{stock_body, STR("/Script/Engine.SceneComponent:SetHiddenInGame"), 2, 2};
            reflection::Call show{stock_body, STR("/Script/Engine.SceneComponent:SetVisibility"), 2, 2};
            if (!owner_only.set_bool(STR("bNewOnlyOwnerSee"), 0, false) ||
                !owner_hidden.set_bool(STR("bNewOwnerNoSee"), 0, false) ||
                !hidden.set_bool(STR("NewHidden"), 0, false) || !hidden.set_bool(STR("bPropagateToChildren"), 1, false) ||
                !show.set_bool(STR("bNewVisibility"), 0, true) || !show.set_bool(STR("bPropagateToChildren"), 1, false))
                return "stock_avatar_replica_visibility_unavailable";
            owner_only.invoke(stock_body);
            owner_hidden.invoke(stock_body);
            hidden.invoke(stock_body);
            show.invoke(stock_body);
            return visible(stock_body) ? "stock-avatar-replica-revealed" : "stock_avatar_replica_not_visible";
        }
        auto* socket = field<U::FNameProperty>(view->head_pivot, STR("AttachSocketName"));
        const bool attached = socket && object_field(view->head, STR("AttachParent")) == view->head_pivot &&
            object_field(view->head_pivot, STR("AttachParent")) == view->body &&
            socket->GetPropertyValueInContainer(view->head_pivot) == U::FName{STR("Head"), U::FNAME_Find};
        U::UObject* tail{};
        if (view->owns_body)
        {
            auto* type = find<U::UClass>(STR("/Script/Engine.SceneComponent"));
            if (!type) return "stock_avatar_component_type_unavailable";
            const auto children = view->pawn->K2_GetComponentsByClass(type);
            if (children.Num() > 128) return "stock_avatar_component_limit";
            const U::FName hips{STR("Hips"), U::FNAME_Find}, tail_socket{STR("TailSocket_01"), U::FNAME_Find};
            for (auto* component : children)
            {
                if (!visible(component) || component->GetOuterPrivate() != view->pawn ||
                    object_field(component, STR("AttachParent")) != view->body) continue;
                auto* mount = field<U::FNameProperty>(component, STR("AttachSocketName"));
                if (!mount) continue;
                const auto name = mount->GetPropertyValueInContainer(component);
                if (!name.IsNone() && (name == hips || name == tail_socket)) tail = component;
            }
        }
        if (detach)
        {
            if (!view->owns_body || !attached || !visible(view->head) || view->head->GetOuterPrivate() != view->pawn)
                return "stock_avatar_owned_attachment_unavailable";
            const auto detach_part = [](U::UObject* component) {
                namespace reflection = silverfish::weather_reflection;
                reflection::Call call{component, STR("/Script/Engine.SceneComponent:K2_DetachFromComponent"), 4, 4};
                const std::array<const U::TCHAR*, 3> rules{STR("LocationRule"), STR("RotationRule"), STR("ScaleRule")};
                for (std::size_t index = 0; index < rules.size(); ++index)
                {
                    auto* rule = call.param<U::FEnumProperty>(rules[index], index, 1);
                    if (!rule || !rule->GetEnum() || rule->GetEnum()->GetPathName() !=
                        STR("/Script/Engine.EDetachmentRule")) return false;
                    call.copy_at(index, std::uint8_t{1}); // KeepWorld.
                }
                if (!call.set_bool(STR("bCallModify"), 3, false)) return false;
                call.invoke(component);
                return !object_field(component, STR("AttachParent"));
            };
            if (!detach_part(view->head) || (tail && !detach_part(tail)))
                return "stock_avatar_fixture_detach_unavailable";
            return tail ? "stock-avatar-head-and-tail-detached" : "stock-avatar-head-detached";
        }
        const auto* get_location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        const auto head = silverfish::resident_avatar_view::head_bounds(view->head);
        const auto neck = zone_fixture_vector(view->head_pivot, get_location);
        const double distance = head && neck ? std::hypot(head->center[0] - (*neck)[0],
            head->center[1] - (*neck)[1], head->center[2] - (*neck)[2]) : -1.;
        return std::format("avatar\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.3f}\t{:.3f}\t{}\t{}", id,
            RC::to_utf8_string(view->pawn->GetFullName()), pawn_visible,
            visible(view->body) && live(object_field(view->body, STR("SkinnedAsset"))), view->owns_body,
            visible(view->head) && live(object_field(view->head, STR("StaticMesh"))), attached, distance,
            head ? head->radius : -1.f, tail != nullptr, visible(stock_body));
    }

    bool stock_jammer_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_JAMMER_PROOF");
    }

    bool stock_jammer_fixture_components_hidden(U::AActor* actor)
    {
        auto* primitive = find<U::UClass>(STR("/Script/Engine.PrimitiveComponent"));
        auto* collision = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"));
        if (!primitive || !collision || collision->GetParmsSize() != 1 ||
            !U::CastField<U::FByteProperty>(collision->GetReturnProperty())) return false;
        const auto components = actor->K2_GetComponentsByClass(primitive);
        if (components.Num() < 0 || components.Num() > 32) return false;
        for (auto* component : components)
        {
            if (!live(component)) continue;
            if (component->GetOuterPrivate() != actor || !bool_field(component, STR("bVisible"), false)) return false;
            std::uint8_t enabled{255};
            component->ProcessEvent(collision, &enabled);
            if (enabled != 0) return false;
        }
        return true;
    }

    std::string stock_jammer_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        constexpr std::string_view crossroads = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        if (session::world_package(world) != crossroads || !stock_actor(pawn, world, role == Role::host ? 3 : 2))
            return "stock-jammer-seat-unavailable";
        constexpr auto path = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.SignalJammer_BP_C_1");
        auto* actor = find<U::UObject>(path);
        if (!live(actor) && request.pawn == "view") return "stock-jammer-absent";
        if (!exact(actor, STR("/Game/Classes/ScriptingActors/Quest_Objectives/SignalJammer_BP.SignalJammer_BP_C")) ||
            static_cast<U::AActor*>(actor)->GetWorld() != world ||
            (role == Role::host && !stock_actor(actor, world, 3)) ||
            !actor->HasAnyFlags(U::RF_WasLoaded)) return "stock-jammer-exact-placement-unavailable";
        auto* health = field<U::FDoubleProperty>(actor, STR("Health"));
        auto* jammer = static_cast<U::AActor*>(actor);
        if (!health) return "stock-jammer-health-unavailable";
        if (request.pawn == "view")
        {
            if ((bool_field(actor, STR("bHidden"), true) && !jammer->GetActorEnableCollision()) ||
                (bool_field(actor, STR("bActorIsBeingDestroyed"), true) && stock_jammer_fixture_components_hidden(jammer)))
                return "stock-jammer-hidden";
            if (health->GetPropertyValueInContainer(actor) > 0 && jammer->GetActorEnableCollision() &&
                bool_field(actor, STR("bHidden"), false)) return "stock-jammer-intact";
            return "stock-jammer-transition";
        }
        if (role == Role::client && request.pawn.starts_with("fire|"))
        {
            const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(
                pawn, object_field(pawn, STR("Save")), std::string_view{request.pawn}.substr(5), jammer);
            if (!shot.accepted) return std::string{shot.message};
            return std::format("stock-jammer-shot\t{}\t{}\t{}", shot.sequence, shot.before, shot.after);
        }
        if (request.pawn != "break" || role != Role::host || health->GetPropertyValueInContainer(actor) <= 0)
            return "stock-jammer-break-unavailable";
        auto* deal = find<U::UFunction>(
            STR("/Game/Classes/ScriptingActors/Simple_DestroyTarget_BP.Simple_DestroyTarget_BP_C:DealDamage"));
        auto* damage = field<U::FStructProperty>(deal, STR("Damage"));
        auto* hit = field<U::FStructProperty>(deal, STR("Hit"));
        auto* instigator = field<U::FObjectProperty>(deal, STR("Instigator"));
        auto* lethal = field<U::FBoolProperty>(deal, STR("IsLethal"));
        auto* damage_type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/Damage_Struct.Damage_Struct"));
        auto* blunt = field<U::FDoubleProperty>(damage_type, STR("BluntForce_6_6923B3964740DE281BD773BCCAAC2772"));
        const auto fits = [deal](U::FProperty* value) {
            return value && value->HasAnyPropertyFlags(U::CPF_Parm) && value->GetOffset_Internal() >= 0 &&
                value->GetOffset_Internal() + value->GetSize() <= deal->GetParmsSize();
        };
        if (!deal || deal->GetNumParms() != 7 || deal->GetParmsSize() > 512 ||
            actor->GetFunctionByNameInChain(deal->GetFName()) != deal ||
            !fits(damage) || !damage_type || damage->GetStruct().Get() != damage_type || !blunt ||
            !fits(hit) || hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !fits(instigator) || !instigator->GetPropertyClass().Get() || !pawn->IsA(instigator->GetPropertyClass().Get()) ||
            !fits(lethal) || !lethal->HasAnyPropertyFlags(U::CPF_OutParm))
            return "stock-jammer-damage-schema-unavailable";
        alignas(16) std::array<std::byte, 512> args{};
        damage->InitializeValue_InContainer(args.data());
        hit->InitializeValue_InContainer(args.data());
        blunt->SetPropertyValueInContainer(damage->ContainerPtrToValuePtr<void>(args.data()), 2000.);
        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), pawn);
        actor->ProcessEvent(deal, args.data());
        const bool destroyed = lethal->GetPropertyValueInContainer(args.data());
        hit->DestroyValue_InContainer(args.data());
        damage->DestroyValue_InContainer(args.data());
        return destroyed ? "stock-jammer-destroyed" : "stock-jammer-damage-did-not-break";
    }

    std::string stock_lab_terminal_fixture_run(const Seat& seat, unsigned action, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        auto* controller = seat.controller.Get();
        constexpr auto lab = STR("/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P");
        constexpr auto terminal_path = STR(
            "/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P:PersistentLevel.Terminal_BP_C_1");
        constexpr auto terminal_type = STR("/Game/Classes/Actors/Terminal_BP.Terminal_BP_C");
        constexpr auto widget_type = STR("/Game/Classes/GUI/Menu_Terminal_Widget.Menu_Terminal_Widget_C");
        if (!live(world) || world->GetPathName() != lab || !live(pawn) || !live(controller))
            return "stock_lab_terminal_fixture_scope_unavailable";
        if (action == stock_lab_terminal_read)
        {
            const auto power = silverfish::native_datasilo_lift::lab_terminal_power(world);
            return power ? std::format("stock-lab-terminal-power\t{}", int(*power))
                         : "stock_lab_terminal_power_unobserved";
        }
        if (role != Role::client || !live(seat.connection.Get())) return "stock_lab_terminal_fixture_guest_required";
        ObjectArray menus(controller, STR("MenuStack"));
        if (menus.size() != 0) return "stock_lab_terminal_fixture_menu_busy";
        auto* terminal = find<U::UObject>(terminal_path);
        auto* box = object_field(terminal, STR("Box"));
        auto* saved = field<U::FTextProperty>(terminal, STR("SavedText"));
        const int text_size = U::FText::StaticSize();
        if (!exact(terminal, terminal_type) || terminal->GetWorld() != world || !exact(box, stock_box_type) ||
            box->GetOuterPrivate() != terminal || !saved || text_size <= 0 || text_size > U::FText::MaxStorageSize ||
            saved->GetSize() != text_size) return "stock_lab_terminal_fixture_actor_unavailable";

        const auto stock_script = [](U::UObject* receiver, const U::TCHAR* name, int parameters, int bytes) {
            auto* function = receiver->GetClassPrivate()->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
            return function && function->GetOuterPrivate() == receiver->GetClassPrivate() &&
                function->GetNumParms() == parameters && function->GetParmsSize() == bytes &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
                ? function : nullptr;
        };
        auto* interact = stock_script(terminal, STR("SendInteractionToActor"), 2, 2 * sizeof(void*));
        auto* player = field<U::FObjectProperty>(interact, STR("Player"));
        auto* hit = field<U::FObjectProperty>(interact, STR("HitComponent"));
        if (!player || !hit || !player->HasAnyPropertyFlags(U::CPF_Parm) || !hit->HasAnyPropertyFlags(U::CPF_Parm) ||
            player->GetOffset_Internal() != 0 || hit->GetOffset_Internal() != sizeof(void*))
            return "stock_lab_terminal_fixture_interact_schema";
        std::array args{pawn, box};
        terminal->ProcessEvent(interact, args.data());
        auto* widget = menus.at(menus.size() - 1);
        if (!exact(widget, widget_type) || object_field(widget, STR("TerminalRef")) != terminal)
            return "stock_lab_terminal_fixture_widget_unavailable";

        constexpr auto commit_name = STR(
            "BndEvt__Menu_Terminal_Widget_EditableTextBox_0_K2Node_ComponentBoundEvent_1_OnEditableTextBoxCommittedEvent__DelegateSignature");
        auto* commit = widget->GetClassPrivate()->GetFunctionByNameInChain(U::FName{commit_name, U::FNAME_Find});
        auto* text = field<U::FTextProperty>(commit, STR("Text"));
        auto* method = field<U::FProperty>(commit, STR("CommitMethod"));
        constexpr int max_commit_size = 64;
        if (!commit || commit->GetOuterPrivate() != widget->GetClassPrivate() || commit->GetNumParms() != 2 ||
            commit->GetReturnProperty() || commit->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            commit->GetParmsSize() > max_commit_size || !text || text->GetOffset_Internal() != 0 ||
            text->GetSize() != text_size || !text->HasAnyPropertyFlags(U::CPF_Parm) ||
            !method || !method->HasAnyPropertyFlags(U::CPF_Parm) || method->GetSize() != 1 ||
            method->GetOffset_Internal() < text->GetSize() || method->GetOffset_Internal() >= commit->GetParmsSize())
            return "stock_lab_terminal_fixture_commit_schema";

        const auto saved_text = [&] {
            alignas(std::max_align_t) std::array<std::byte, U::FText::MaxStorageSize> copy{};
            saved->InitializeValue(copy.data());
            saved->CopyCompleteValue(copy.data(), saved->ContainerPtrToValuePtr<void>(terminal));
            return U::FText::StealFromBuffer(copy.data()).ToFString();
        };
        const U::FWeakObjectPtr retained{terminal}, retained_widget{widget};
        const auto submit = [&](const U::TCHAR* value) {
            const auto before = saved_text().Len();
            const U::FText command{value};
            if (!command.GetTextData()) return false;
            alignas(std::max_align_t) std::array<std::byte, U::FText::MaxStorageSize> borrowed{};
            command.CopyBorrowedTo(borrowed.data());
            alignas(std::max_align_t) std::array<std::byte, max_commit_size> parameters{};
            text->InitializeValue(parameters.data());
            text->CopyCompleteValue(parameters.data(), borrowed.data());
            *static_cast<std::uint8_t*>(method->ContainerPtrToValuePtr<void>(parameters.data())) = 1; // OnEnter
            widget->ProcessEvent(commit, parameters.data());
            text->DestroyValue(parameters.data());
            if (retained.Get() != terminal || retained_widget.Get() != widget || widget->GetWorld() != world)
                return false;
            const auto after = saved_text();
            return after.Len() > before &&
                RC::StringViewType{*after}.substr(before).find(STR("DOOR-CTRL")) != RC::StringViewType::npos;
        };
        if (!submit(STR("DOOR-CTRL OFF")) ||
            (action == stock_lab_terminal_burst && !submit(STR("DOOR-CTRL"))))
            return "stock_lab_terminal_fixture_command_unacknowledged";
        const auto pending = silverfish::native_datasilo_lift::pending_lab_terminal_power();
        if (!pending || pending->powered != (action == stock_lab_terminal_burst))
            return "stock_lab_terminal_fixture_latest_command_unpublished";
        if (action == stock_lab_terminal_burst && silverfish::native_datasilo_lift::apply_lab_terminal_power(world, false, true))
            return "stock_lab_terminal_fixture_stale_power_applied";
        auto* close = stock_script(widget, STR("RemoveSelf"), 0, 0);
        if (!close) return "stock_lab_terminal_fixture_close_unavailable";
        widget->ProcessEvent(close, nullptr);
        if (menus.size() != 0) return "stock_lab_terminal_fixture_menu_not_closed";
        return "stock_lab_terminal_fixture_command_acknowledged";
    }

    std::string stock_power_fixture_run(const Seat& seat, const ZoneFixtureRequest& request)
    {
        namespace power = silverfish::stock_power_fixture;
        auto* pawn = seat.pawn.Get();
        const silverfish::native_stock_power::Seat live_seat{static_cast<U::UWorld*>(seat.world.Get()),
            seat.driver.Get(), seat.connection.Get(), seat.controller.Get(), pawn, object_field(pawn, STR("Save"))};
        if (request.action == 26) return power::discover_tv(live_seat);
        if (request.action == 27) return power::press(live_seat, request.pawn);
        if (request.action == host_gas_lamp_action) return power::toggle_host_gas_lamp(live_seat, request.pawn);
        return power::read(live_seat, request.pawn);
    }

    bool stock_primary_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_FIRE_PROOF");
    }

    constexpr auto stock_contact_npc_path = STR(
        "/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.NPC_Castaway_C_1");

    U::AActor* stock_primary_fixture_target(const Seat& seat)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* actor = find<U::UObject>(stock_contact_npc_path);
        auto* target = live(actor) ? U::Cast<U::AActor>(actor) : nullptr;
        if (session::world_package(world) != "/Game/Classes/Maps/Maps_OverWorld/Observitory_P" ||
            !target || !target->HasAnyFlags(U::RF_WasLoaded) || target->GetPathName() != stock_contact_npc_path ||
            target->GetWorld() != world) return nullptr;
        return target;
    }

    std::string stock_primary_fixture_target_state(const Seat& seat)
    {
        auto* target = stock_primary_fixture_target(seat);
        auto* health = field<U::FDoubleProperty>(target, STR("Health"));
        auto* alive = field<U::FBoolProperty>(target, STR("Alive"));
        if (!health || !alive) return "stock_resident_shot_fixture_target_state_unavailable";
        const double value = health->GetPropertyValueInContainer(target);
        if (!std::isfinite(value)) return "stock_resident_shot_fixture_target_health_unavailable";
        return std::format("stock-resident-shot-npc\t{}\t{:.8f}\t{}",
            RC::to_utf8_string(target->GetPathName()), value, alive->GetPropertyValueInContainer(target) ? 1 : 0);
    }

    std::optional<session::HostRoster> stock_weather_probe_roster(const Seat& seat)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        constexpr std::string_view crossroads{"/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P"};
        if (session::world_package(world) != crossroads) return {};
        auto result = session::observe_host_roster(world, crossroads, seat.controller.Get(),
            static_cast<U::AActor*>(seat.pawn.Get()), 1);
        if (!result.roster || result.roster->guests.size() != 1 ||
            result.roster->guests.front().state != session::RosterMemberState::ready ||
            !bool_field(result.roster->pawn, STR("Dead"), false) ||
            !bool_field(result.roster->guests.front().pawn, STR("Dead"), false)) return {};
        return std::move(result.roster);
    }

    std::string stock_weather_siren_probe(const Seat& seat)
    {
        const auto roster = stock_weather_probe_roster(seat);
        if (!roster) return "stock_weather_fixture_crossroads_host_required";
        constexpr auto siren_path = STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP_C");
        constexpr auto cue_path = STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_03_Cue.StormSiren_03_Cue");
        constexpr auto idle_path = STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/Alarm_Base_Loop_01_Cue.Alarm_Base_Loop_01_Cue");
        auto* type = load_fixture_item_class(siren_path, STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP"));
        auto* sound = find<U::UObject>(cue_path);
        if (!live(sound))
        {
            auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            if (object && object->GetClassPrivate() == find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
            {
                auto cue = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{cue_path, U::FNAME_Add});
                if (!cue.PackageName().IsNone()) sound = U::UAssetRegistryHelpers::GetAsset(cue);
            }
        }
        if (!type || !exact(sound, STR("/Script/Engine.SoundCue")) || sound->GetPathName() != cue_path)
            return "stock_weather_fixture_siren_asset_unavailable";

        auto* call = find<U::UFunction>(
            STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP_C:StormSiren"));
        auto* input_sound = field<U::FObjectProperty>(call, STR("NewSound"));
        auto* duration = field<U::FDoubleProperty>(call, STR("Time"));
        if (!call || call->GetOuterPrivate() != type || call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            call->GetNumParms() != 2 || call->GetParmsSize() != 16 || call->GetReturnProperty() ||
            !input_sound || input_sound->GetOffset_Internal() != 0 ||
            input_sound->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.SoundBase")) ||
            !duration || duration->GetOffset_Internal() != 8)
            return "stock_weather_fixture_siren_schema_unavailable";
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(roster->world, type, actors);
        U::AActor* horn{};
        for (auto* actor : actors)
        {
            if (!exact(actor, siren_path) || actor->GetWorld() != roster->world ||
                !actor->HasAnyFlags(U::RF_WasLoaded) || !bool_field(actor, STR("bReplicates"), false) ||
                !bool_field(actor, STR("bActorIsBeingDestroyed"), false)) continue;
            auto* audio = object_field(actor, STR("Audio"));
            auto* assigned = object_field(audio, STR("Sound"));
            if (!exact(audio, STR("/Script/Engine.AudioComponent")) ||
                audio->GetOuterPrivate() != actor || (live(assigned) && assigned->GetPathName() != idle_path)) continue;
            if (!horn || actor->GetPathName() < horn->GetPathName()) horn = actor;
        }
        if (!horn || !stock_weather_probe_roster(seat)) return "stock_weather_fixture_siren_unavailable";
        struct Inputs { U::UObject* sound; double seconds; } args{sound, 15.0};
        static_assert(sizeof(Inputs) == 16);
        const U::FWeakObjectPtr pending{horn};
        horn->ProcessEvent(call, &args);
        if (pending.Get() != horn || object_field(object_field(horn, STR("Audio")), STR("Sound")) != sound)
            return "stock_weather_fixture_siren_ignored";
        return std::format("stock-weather-siren\t{}\t3", RC::to_utf8_string(horn->GetPathName()));
    }

    bool stock_fixture_stream_level(U::AActor* actor, U::UWorld* world)
    {
        if (!live(actor) || !bool_field(actor, STR("bActorIsBeingDestroyed"), false)) return false;
        auto* level = actor->GetLevel();
        return live(level) && actor->GetOuterPrivate() == level && level != object_field(world, STR("PersistentLevel")) &&
            silverfish::native_zone::visible_actor_level(actor, world);
    }

    bool stock_fixture_stream_actor(U::AActor* actor, U::UWorld* world, int expected_role)
    {
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == expected_role && stock_fixture_stream_level(actor, world);
    }

    U::AActor* stock_weather_spawn(U::UWorld* world, U::AActor* context, U::UClass* type,
        const U::FVector& location, std::uint8_t collision, auto initialize, U::AActor* owner = nullptr,
        std::string_view* diagnostic = nullptr)
    {
        const auto refused = [&](std::string_view reason) -> U::AActor* {
            if (diagnostic) *diagnostic = reason;
            return nullptr;
        };
        auto* statics = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* begin = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass"));
        auto* finish = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:FinishSpawningActor"));
        auto* actor_class = find<U::UClass>(STR("/Script/Engine.Actor"));
        auto* transform = find<U::UScriptStruct>(STR("/Script/CoreUObject.Transform"));
        const auto verified_spawn = [&](U::UFunction* call, int count, int size, int offset) {
            auto* position = field<U::FStructProperty>(call, STR("SpawnTransform"));
            auto* result = field<U::FObjectProperty>(call, STR("ReturnValue"));
            return statics && actor_class && transform && call && call->GetOuterPrivate() == statics->GetClassPrivate() &&
                call->HasAnyFunctionFlags(U::FUNC_Native) && call->GetNumParms() == count && call->GetParmsSize() == size &&
                position && position->GetStruct().Get() == transform && position->GetOffset_Internal() == 0x10 &&
                position->GetSize() == 0x60 && result && result == call->GetReturnProperty() &&
                result->GetOffset_Internal() == offset && result->GetPropertyClass().Get() == actor_class;
        };
        const auto* spawn_type = field<U::FClassProperty>(begin, STR("ActorClass"));
        if (!live(context) || context->GetWorld() != world || !type || !actor_class || !type->IsChildOf(actor_class) ||
            !verified_spawn(begin, 7, 0x90, 0x88) || !verified_spawn(finish, 4, 0x80, 0x78) ||
            !spawn_type || spawn_type->GetOffset_Internal() != 8 || spawn_type->GetMetaClass().Get() != actor_class)
            return refused("stock_deferred_spawn_schema_unavailable");
        U::FWeakObjectPtr owner_level;
        if (owner)
        {
            auto* spawn_owner = field<U::FObjectProperty>(begin, STR("Owner"));
            if (!stock_fixture_stream_actor(owner, world, 3)) return refused("stock_deferred_spawn_owner_scope_unavailable");
            if (!spawn_owner || spawn_owner->GetOffset_Internal() != 0x78 || spawn_owner->GetPropertyClass().Get() != actor_class)
                return refused("stock_deferred_spawn_owner_parameter_unavailable");
            owner_level = owner->GetLevel();
        }
        struct Spawn
        {
            U::UObject* context;
            U::UClass* type;
            U::FTransform_As500Plus transform;
            std::uint8_t collision;
            U::UObject* owner{};
            std::uint8_t scale{1};
            U::AActor* actor{};
        } spawn{context, type, {}, collision, owner};
        spawn.transform = U::FTransform{U::FQuat(0, 0, 0, 1), location, U::FVector(1, 1, 1)};
        struct Finish
        {
            U::AActor* actor;
            U::FTransform_As500Plus transform;
            std::uint8_t scale{1};
            U::AActor* result{};
        };
        static_assert(offsetof(Spawn, actor) == 0x88 && offsetof(Finish, result) == 0x78);
        statics->ProcessEvent(begin, &spawn);
        if (!live(spawn.actor) || spawn.actor->GetClassPrivate() != type) return refused("stock_deferred_spawn_no_actor");
        const auto same_level = [&] {
            return owner ? spawn.actor->GetLevel() == owner_level.Get() && stock_fixture_stream_level(spawn.actor, world)
                         : spawn.actor->GetWorld() == world;
        };
        if (!same_level())
        {
            if (owner && (stock_actor(spawn.actor, world, 3) || stock_fixture_stream_actor(spawn.actor, world, 3)))
                spawn.actor->K2_DestroyActor();
            return refused("stock_deferred_spawn_wrong_level");
        }
        const U::FWeakObjectPtr pending{spawn.actor};
        Finish end{spawn.actor, spawn.transform};
        if (initialize(spawn.actor)) statics->ProcessEvent(finish, &end);
        if (end.result == spawn.actor) return end.result;
        if (pending.Get() == spawn.actor && same_level()) spawn.actor->K2_DestroyActor();
        return refused("stock_deferred_spawn_finish_unavailable");
    }

#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    std::string stock_board_approach(const Seat&, const ZoneFixtureRequest&, U::AActor*,
        const FixtureVector&, std::string_view, std::size_t*);
    bool stock_party_approach(U::AActor* actor, U::AActor* anchor, bool reposition);
    bool stock_fixture_publish_guest_pose(const Seat&, U::AActor* pawn);
#endif

    std::string stage_runtime_exit_fixture(U::UWorld* world, U::AActor* pawn, U::AActor* source, U::UObject* source_box)
    {
        namespace reflect = silverfish::weather_reflection;
        constexpr auto vector = STR("/Script/CoreUObject.Vector");
        constexpr auto scaled_path = STR("/Script/Engine.BoxComponent:GetScaledBoxExtent");
        constexpr auto unscaled_path = STR("/Script/Engine.BoxComponent:GetUnscaledBoxExtent");
        constexpr auto location_path = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        constexpr auto rotation_path = STR("/Script/Engine.SceneComponent:K2_GetComponentRotation");
        auto* level = field<U::FSoftObjectProperty>(source, STR("NextLevel"));
        auto* entrance = field<U::FStrProperty>(source, STR("Entrance Tag"));
        auto* time = field<U::FDoubleProperty>(source, STR("Travel_TimeStep"));
        const auto extent = zone_fixture_vector(source_box, scaled_path);
        const auto center = zone_fixture_vector(source_box, location_path);
        const auto facing = zone_fixture_vector(source_box, rotation_path, STR("/Script/CoreUObject.Rotator"));
        if (live(runtime_exit_fixture.Get()) || !source->GetActorEnableCollision() ||
            !level || !entrance || !time || !extent || !center || !facing)
            return "zone_fixture_runtime_exit_setup";

        const auto at = source->K2_GetActorLocation();
        const auto rotation = source->K2_GetActorRotation();
        auto* spawned = stock_weather_spawn(world, pawn, source->GetClassPrivate(), at, 1, [&](U::AActor* actor) {
            actor->SetActorEnableCollision(false);
            return true;
        });
        if (!live(spawned)) return "zone_fixture_runtime_exit_spawn";
        const auto fail = [&](const char* reason) {
            spawned->SetActorEnableCollision(false);
            spawned->K2_DestroyActor();
            return reason;
        };
        spawned->SetActorEnableCollision(false);
        if (reflect::flag(spawned, STR("bReplicates")) != false)
            return fail("zone_fixture_runtime_exit_must_be_host_only");
        if (!spawned->K2_TeleportTo(at, rotation) || spawned->HasAnyFlags(U::RF_WasLoaded) ||
            !silverfish::native_zone::visible_actor_level(spawned, world))
            return fail("zone_fixture_runtime_exit_transform");
        auto* target = level->ContainerPtrToValuePtr<void>(spawned);
        level->CopyCompleteValue(target, level->ContainerPtrToValuePtr<void>(source));
        entrance->SetPropertyValueInContainer(spawned, entrance->GetPropertyValueInContainer(source));
        time->SetPropertyValueInContainer(spawned, 7.);

        auto* box = object_field(spawned, STR("Box"));
        reflect::Call pose{box, STR("/Script/Engine.SceneComponent:K2_SetWorldRotation"), 4, 0x119};
        auto* hit = pose.structure(STR("SweepHitResult"), 0x20, 0xf8, STR("/Script/Engine.HitResult"));
        if (!pose.structure(STR("NewRotation"), 0, sizeof(FixtureVector), STR("/Script/CoreUObject.Rotator")) ||
            !pose.set_bool(STR("bSweep"), 0x18, false) || !pose.set_bool(STR("bTeleport"), 0x118, true) ||
            !hit || !hit->HasAnyPropertyFlags(U::CPF_OutParm)) return fail("zone_fixture_runtime_exit_box_pose");
        pose.copy_at(0, *facing);
        hit->InitializeValue_InContainer(pose.data.data());
        pose.invoke(box);
        hit->DestroyValue_InContainer(pose.data.data());

        reflect::Call query{source_box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        reflect::Call box_collision{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        reflect::Call read_pawn{source_box, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2};
        reflect::Call set_pawn{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
        reflect::Call overlaps{box, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        auto* mode = query.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
        auto* response = read_pawn.param<U::FByteProperty>(STR("ReturnValue"), 1, 1, true);
        if (!mode || !box_collision.param<U::FByteProperty>(STR("NewType"), 0, 1) || !response ||
            !read_pawn.param<U::FByteProperty>(STR("Channel"), 0, 1) || !set_pawn.param<U::FByteProperty>(STR("Channel"), 0, 1) ||
            !set_pawn.param<U::FByteProperty>(STR("NewResponse"), 1, 1) ||
            !overlaps.set_bool(STR("bInGenerateOverlapEvents"), 0, true)) return fail("zone_fixture_runtime_exit_box_collision");
        query.invoke(source_box);
        constexpr std::uint8_t pawn_channel = 2;
        read_pawn.copy_at(0, pawn_channel);
        read_pawn.invoke(source_box);
        box_collision.copy_at(0, mode->GetPropertyValueInContainer(query.data.data()));
        set_pawn.copy_at(0, pawn_channel);
        set_pawn.copy_at(1, response->GetPropertyValueInContainer(read_pawn.data.data()));
        box_collision.invoke(box);
        set_pawn.invoke(box);
        overlaps.invoke(box);
        const auto current_center = zone_fixture_vector(box, location_path);
        const auto scaled = zone_fixture_vector(box, scaled_path);
        auto unscaled = zone_fixture_vector(box, unscaled_path);
        if (!current_center || !scaled || !unscaled ||
            std::min({(*scaled)[0], (*scaled)[1], (*scaled)[2]}) < 1.)
            return fail("zone_fixture_runtime_exit_extent");
        for (std::size_t dimension = 0; dimension < 3; ++dimension)
        {
            if (std::abs((*current_center)[dimension] - (*center)[dimension]) >= 1.)
                return fail("zone_fixture_runtime_exit_center");
            // A different width lets the sweep distinguish this blocker from the placed one.
            const double target = (*extent)[dimension] + (dimension < 2 ? 60. : 0.);
            (*unscaled)[dimension] *= target / (*scaled)[dimension];
        }

        reflect::Call resize{box, STR("/Script/Engine.BoxComponent:SetBoxExtent"), 2, 25};
        if (!resize.structure(STR("InBoxExtent"), 0, sizeof(FixtureVector), vector) ||
            !resize.set_bool(STR("bUpdateOverlaps"), sizeof(FixtureVector), false))
            return fail("zone_fixture_runtime_exit_resize");
        resize.copy_at(0, *unscaled);
        resize.invoke(box);
        source->SetActorEnableCollision(false);
        spawned->SetActorEnableCollision(true);
        runtime_exit_fixture = spawned;
        return "stock-runtime-exit-staged\t" + RC::to_utf8_string(spawned->GetName());
    }

    std::string stock_arrival_marker_fixture(const session::HostRoster& roster)
    {
        constexpr std::string_view tag{"CoopFixtureArrivalMarker"};
        constexpr auto marker_path = STR("/Game/Classes/ScriptingActors/LevelExit_Spawn_BP.LevelExit_Spawn_BP_C");
        constexpr auto door_path = STR("/Game/Classes/Actors/Dungeon_TransitionDoor_BP.Dungeon_TransitionDoor_BP_C");
        auto* marker_type = U::Cast<U::UClass>(U::FSoftObjectPath{U::FString{marker_path}}.TryLoad());
        auto* door_type = U::Cast<U::UClass>(U::FSoftObjectPath{U::FString{door_path}}.TryLoad());
        if (!marker_type || !door_type) return "stock_arrival_marker_class_unavailable";

        std::vector<U::FWeakObjectPtr> spawned;
        const auto cleanup = [&](void*) {
            for (const auto& reference : spawned)
                if (auto* actor = U::Cast<U::AActor>(reference.Get()); stock_actor(actor, roster.world, 3))
                    actor->K2_DestroyActor();
        };
        const std::unique_ptr<void, decltype(cleanup)> scoped{roster.world, cleanup};
        const auto position = roster.pawn->K2_GetActorLocation();
        const auto spawn = [&](U::UClass* type, double offset) {
            auto* actor = stock_weather_spawn(roster.world, roster.pawn, type,
                U::FVector{position.X() + offset, position.Y(), position.Z() + 300.}, 1, [](U::AActor*) { return true; });
            if (actor) spawned.emplace_back(actor);
            return actor;
        };
        const auto set_tag = [](U::UObject* actor) {
            auto* field_tag = field<U::FStrProperty>(actor, STR("EntranceTag"));
            if (!live(actor) || !field_tag || field_tag->GetArrayDim() != 1) return false;
            field_tag->SetPropertyValueInContainer(actor, U::FString{STR("CoopFixtureArrivalMarker")});
            return true;
        };
        auto* door = spawn(door_type, 280.);
        auto* component = object_field(door, STR("LevelExit_Spawn_BP"));
        auto* child = object_field(component, STR("ChildActor"));
        if (!live(child) || child->GetClassPrivate() != marker_type || !set_tag(child))
            return "stock_arrival_marker_door_child_unavailable";

        using silverfish::native_host_travel::warp_entrance_party;
        std::string_view diagnostic;
        if (warp_entrance_party(roster, tag, true, diagnostic))
            return "stock_arrival_marker_attached_selected";
        auto* standalone = spawn(marker_type, 380.);
        if (!set_tag(standalone)) return "stock_arrival_marker_standalone_unavailable";
        const auto expected_name = RC::to_utf8_string(standalone->GetFullName());
        const auto selected = [&] {
            auto result = warp_entrance_party(roster, tag, true, diagnostic);
            return result && result->actor == expected_name && result->placement == "arrow";
        };
        if (!selected()) return "stock_arrival_marker_standalone_rejected	" + std::string{diagnostic};

        auto* second = spawn(marker_type, 480.);
        auto* arrow_property = field<U::FObjectProperty>(second, STR("Arrow"));
        auto* second_arrow = object_field(second, STR("Arrow"));
        auto* foreign_arrow = object_field(standalone, STR("Arrow"));
        if (!set_tag(second) || !arrow_property || !live(second_arrow) || !live(foreign_arrow))
            return "stock_arrival_marker_second_unavailable";
        auto* arrow_value = arrow_property->ContainerPtrToValuePtr<void>(second);
        arrow_property->SetObjectPropertyValue(arrow_value, foreign_arrow);
        const bool rejected_foreign_arrow = selected();
        arrow_property->SetObjectPropertyValue(arrow_value, second_arrow);
        if (!rejected_foreign_arrow) return "stock_arrival_marker_foreign_arrow_counted";
        if (warp_entrance_party(roster, tag, true, diagnostic))
            return "stock_arrival_marker_duplicate_selected";
        return "stock-arrival-marker-qualified	" + expected_name;
    }

    std::string stock_discovered_door_fixture(const Seat& seat, const ZoneFixtureRequest& request)
    {
        constexpr std::string_view observatory = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
        constexpr std::string_view shop = "/Game/Classes/Maps/Maps_SafeZones/Shop_Default";
        constexpr auto cistern = "/Game/Classes/Maps/Maps_Dungeons/Cistern_P";
        constexpr auto source = STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P.Cistern_P:"
            "PersistentLevel.Dungeon_TransitionDoor_BP_C_1");
        constexpr auto door_class = STR("/Game/Classes/Actors/Dungeon_TransitionDoor_BP.Dungeon_TransitionDoor_BP_C");
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const auto area = session::world_package(world);
        std::string_view guest = request.pawn;
        const bool outbound = guest.starts_with("shop|");
        const bool returning = guest.starts_with("return|");
        constexpr std::string_view marker_probe{"marker|"};
        const bool check_marker = guest.starts_with(marker_probe);
        if (check_marker) guest.remove_prefix(marker_probe.size());
        const bool round_trip = outbound || returning;
        if (round_trip)
            guest.remove_prefix(outbound ? sizeof("shop|") - 1 : sizeof("return|") - 1);
        if (area != (outbound || check_marker ? observatory : returning ? shop : cistern) || !stock_actor(pawn, world, 3))
            return "stock_discovered_door_fixture_wrong_world";
        const auto roster = session::observe_host_roster(world, area, seat.controller.Get(), pawn, 1);
        if (!roster.roster || roster.roster->guests.size() != 1 || !roster.roster->guests.front().pawn ||
            roster.roster->guests.front().pawn_name != guest)
            return "stock_discovered_door_fixture_roster_missing";
        if (check_marker) return stock_arrival_marker_fixture(*roster.roster);
        U::UObject* stock = round_trip ? nullptr : find<U::UObject>(source);
        auto* source_child = stock ? object_field(stock, STR("As Level Exit BP")) : nullptr;
        auto* type = stock ? stock->GetClassPrivate() : find<U::UClass>(door_class);
        if (!type && round_trip)
            type = U::Cast<U::UClass>(U::FSoftObjectPath{U::FString{door_class}}.TryLoad());
        auto* interact = type ? type->GetFunctionByNameInChain(U::FName(STR("SendInteractionToActor"), U::FNAME_Find)) : nullptr;
        auto* input = field<U::FObjectProperty>(interact, STR("Player"));
        auto* hit = field<U::FObjectProperty>(interact, STR("HitComponent"));
        if ((!round_trip && (!stock || !source_child)) || !interact || !input || !hit ||
            input->GetOffset_Internal() != 0 || hit->GetOffset_Internal() != sizeof(void*) ||
            interact->GetNumParms() != 2 || interact->GetParmsSize() != 2 * sizeof(void*) ||
            interact->GetOuterPrivate() != type)
            return "stock_discovered_door_fixture_input_unavailable";

        if (!round_trip)
        {
            auto* placed = U::Cast<U::AActor>(stock);
            auto* peer = roster.roster->guests.front().pawn;
            if (!stock_actor(placed, world, 3) || !bool_field(pawn, STR("Dead"), false) ||
                !bool_field(peer, STR("Dead"), false)) return "stock_discovered_door_fixture_party_unavailable";
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
            // Start the door check at the authored exit, away from PlayerStart.
            const auto at = placed->K2_GetActorLocation();
            const ZoneFixtureRequest local{request.token, "local", request.action, request.serial};
            std::size_t side{};
            const auto approach = stock_board_approach(seat, local, placed, {at.X(), at.Y(), at.Z()},
                "stock-discovered-door-approach", &side);
            if (!approach.starts_with("stock-discovered-door-approach\t")) return approach;
            if (!stock_party_approach(peer, pawn, true) || !stock_fixture_publish_guest_pose(seat, peer))
                return "stock_discovered_door_fixture_guest_approach_unavailable";
#endif
        }

        const auto position = pawn->K2_GetActorLocation();
        auto* door = stock_weather_spawn(world, pawn, type,
            U::FVector{position.X() + 165., position.Y(), position.Z()}, 1, [](U::AActor*) { return true; });
        if (!door) return "stock_discovered_door_fixture_spawn_failed";
        const auto fail = [&](const char* reason) {
            if (stock_actor(door, world, 3)) door->K2_DestroyActor();
            return reason;
        };
        auto* child = object_field(door, STR("As Level Exit BP"));
        auto* box = object_field(door, STR("Box"));
        auto* locked = field<U::FBoolProperty>(door, STR("Locked"));
        auto* time = field<U::FDoubleProperty>(child, STR("Travel_TimeStep"));
        const auto copy_target = [](U::UObject* from, U::UObject* to, const U::TCHAR* level_name) {
            auto* level = field<U::FSoftObjectProperty>(from, level_name);
            auto* tag = field<U::FStrProperty>(from, STR("Entrance Tag"));
            if (!live(from) || !live(to) || from->GetClassPrivate() != to->GetClassPrivate() || !level || !tag) return false;
            level->CopyCompleteValue(level->ContainerPtrToValuePtr<void>(to), level->ContainerPtrToValuePtr<void>(from));
            tag->SetPropertyValueInContainer(to, tag->GetPropertyValueInContainer(from));
            return true;
        };
        const auto assign_target = [&](U::UObject* actor, const U::TCHAR* level_name) {
            auto* level = field<U::FSoftObjectProperty>(actor, level_name);
            auto* tag = field<U::FStrProperty>(actor, STR("Entrance Tag"));
            if (!live(actor) || !level || !tag || level->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.World")) ||
                level->GetSize() != U::FSoftObjectPtr::StaticSize()) return false;
            const U::FSoftObjectPath asset{U::FString{outbound
                ? STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Default.Shop_Default")
                : STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P")}};
            *level->ContainerPtrToValuePtr<U::FSoftObjectPtr>(actor) = asset;
            tag->SetPropertyValueInContainer(actor, U::FString{outbound ? STR("CoopFixtureShop") : STR("Obsv_Etr")});
            return true;
        };
        if (!stock_actor(door, world, 3) || !live(box) || box->GetOuterPrivate() != door || !locked || !time)
            return fail("stock_discovered_door_fixture_setup_failed");
        if (round_trip
                ? !assign_target(door, STR("Next Level")) || !assign_target(child, STR("NextLevel"))
                : !copy_target(stock, door, STR("Next Level")) || !copy_target(source_child, child, STR("NextLevel")))
            return fail("stock_discovered_door_fixture_destination_unavailable");
        locked->SetPropertyValueInContainer(door, false);
        time->SetPropertyValueInContainer(child, 7.);
        const auto name = RC::to_utf8_string(door->GetName());
        alignas(void*) std::array<std::byte, 2 * sizeof(void*)> args{};
        input->SetObjectPropertyValue(input->ContainerPtrToValuePtr<void>(args.data()), pawn);
        hit->SetObjectPropertyValue(hit->ContainerPtrToValuePtr<void>(args.data()), box);
        door->ProcessEvent(interact, args.data());
        return "stock-discovered-door-interacted\t" + name;
    }

    std::optional<FixtureVector> stock_weather_fixture_impact(U::AActor* local, U::AActor* peer)
    {
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* trace = find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        auto* context = field<U::FObjectProperty>(trace, STR("WorldContextObject"));
        auto* start = field<U::FStructProperty>(trace, STR("Start"));
        auto* end = field<U::FStructProperty>(trace, STR("End"));
        auto* channel = field<U::FByteProperty>(trace, STR("TraceChannel"));
        auto* ignored = field<U::FArrayProperty>(trace, STR("ActorsToIgnore"));
        auto* member = ignored ? U::CastField<U::FObjectProperty>(ignored->GetInner()) : nullptr;
        auto* hit = field<U::FStructProperty>(trace, STR("OutHit"));
        auto* self = field<U::FBoolProperty>(trace, STR("bIgnoreSelf"));
        auto* found = bool_result(trace, 0x178);
        auto* hit_type = find<U::UScriptStruct>(STR("/Script/Engine.HitResult"));
        auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
        auto* impact = field<U::FStructProperty>(hit_type, STR("ImpactPoint"));
        auto* normal = field<U::FStructProperty>(hit_type, STR("ImpactNormal"));
        auto* component = field<U::FWeakObjectProperty>(hit_type, STR("Component"));
        auto* query_type = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:GetCollisionObjectType"));
        auto* object_type = query_type ? U::CastField<U::FByteProperty>(query_type->GetReturnProperty()) : nullptr;
        auto* primitive = find<U::UClass>(STR("/Script/Engine.PrimitiveComponent"));
        if (!library || !trace || trace->GetOuterPrivate() != library->GetClassPrivate() ||
            !trace->HasAnyFunctionFlags(U::FUNC_Native) || trace->GetNumParms() != 13 ||
            trace->GetParmsSize() < 0x179 || trace->GetParmsSize() > 512 || !context || !start || !end ||
            !vector || start->GetStruct().Get() != vector || end->GetStruct().Get() != vector ||
            start->GetSize() != sizeof(FixtureVector) || end->GetSize() != sizeof(FixtureVector) ||
            !channel || !member || member->GetOffset_Internal() != 0 || !hit || !hit_type ||
            hit->GetStruct().Get() != hit_type || !self || !found || !impact || !normal ||
            impact->GetSize() != sizeof(FixtureVector) || normal->GetSize() != sizeof(FixtureVector) ||
            !component || !primitive || !query_type || query_type->GetOuterPrivate() != primitive ||
            !query_type->HasAnyFunctionFlags(U::FUNC_Native) || query_type->GetNumParms() != 1 ||
            query_type->GetParmsSize() != 1 || !object_type || object_type->GetOffset_Internal() != 0) return {};

        auto center = local->K2_GetActorLocation();
        auto other = peer->K2_GetActorLocation();
        const auto safe_vector = [](const auto& point) {
            return std::ranges::all_of(point, [](double value) { return std::isfinite(value) && std::abs(value) <= 2000000.; });
        };
        if (!safe_vector(FixtureVector{center.GetX(), center.GetY(), center.GetZ()}) ||
            !safe_vector(FixtureVector{other.GetX(), other.GetY(), other.GetZ()})) return {};
        for (int index = 0; index < 8; ++index)
        {
            const double angle = index * std::numbers::pi / 4;
            const double x = center.GetX() + 1800 * std::cos(angle), y = center.GetY() + 1800 * std::sin(angle);
            if (std::hypot(x - other.GetX(), y - other.GetY()) < 1000.) continue;
            struct HitParameters
            {
                alignas(16) std::array<std::byte, 512> data{};
                U::FArrayProperty* ignored;
                U::FStructProperty* hit;
                ~HitParameters()
                {
                    hit->DestroyValue_InContainer(data.data());
                    ignored->DestroyValue_InContainer(data.data());
                }
            } args{{}, ignored, hit};
            auto* data = args.data.data();
            ignored->InitializeValue_InContainer(data);
            hit->InitializeValue_InContainer(data);
            const FixtureVector top{x, y, center.GetZ() + 10000}, bottom{x, y, center.GetZ() - 10000};
            context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), local);
            std::memcpy(start->ContainerPtrToValuePtr<void>(data), top.data(), sizeof(top));
            std::memcpy(end->ContainerPtrToValuePtr<void>(data), bottom.data(), sizeof(bottom));
            channel->SetPropertyValueInContainer(data, 2);
            self->SetPropertyValueInContainer(data, true);
            U::FScriptArrayHelper exclusions(ignored, ignored->ContainerPtrToValuePtr<void>(data));
            for (auto* pawn : {local, peer})
                member->SetObjectPropertyValue(exclusions.GetRawPtr(exclusions.AddValue()), pawn);
            library->ProcessEvent(trace, data);
            if (!found->GetPropertyValueInContainer(data)) continue;
            const auto* value = hit->ContainerPtrToValuePtr<void>(data);
            auto* floor = component->GetPropertyValueInContainer(value).Get();
            if (!live(floor) || !floor->IsA(primitive)) continue;
            std::uint8_t collision_type{255};
            floor->ProcessEvent(query_type, &collision_type);
            if (object_type->GetPropertyValueInContainer(&collision_type) != 0) continue;
            FixtureVector point{}, direction{};
            std::memcpy(point.data(), impact->ContainerPtrToValuePtr<void>(value), sizeof(point));
            std::memcpy(direction.data(), normal->ContainerPtrToValuePtr<void>(value), sizeof(direction));
            if (safe_vector(point) && safe_vector(direction) && direction[2] > .7 &&
                std::hypot(point[0] - other.GetX(), point[1] - other.GetY()) >= 1000. &&
                std::hypot(point[0] - center.GetX(), point[1] - center.GetY()) >= 1000. &&
                point[2] >= bottom[2] && point[2] + 80. < top[2]) return point;
        }
        return {};
    }

    std::string stock_weather_bolt_probe(const Seat& seat)
    {
        const auto roster = stock_weather_probe_roster(seat);
        if (!roster) return "stock_weather_fixture_crossroads_host_required";
        auto* local = roster->pawn;
        auto* peer = roster->guests.front().pawn;
        constexpr auto bolt = STR("/Game/Classes/Actors/LightningBolt_BP.LightningBolt_BP_C");
        auto* type = load_fixture_item_class(bolt, STR("/Game/Classes/Actors/LightningBolt_BP.LightningBolt_BP"));
        const auto current = stock_weather_probe_roster(seat);
        if (!type || !current || current->world != roster->world || current->pawn != local ||
            current->guests.front().pawn != peer) return "stock_weather_fixture_bolt_owner_changed";
        const auto impact = stock_weather_fixture_impact(local, peer);
        if (!impact) return "stock_weather_fixture_clear_impact_unavailable";
        const U::FVector spawn_point{(*impact)[0], (*impact)[1], (*impact)[2] + 80};
        // Match Rain_BP's deferred bolt. The stock BeginPlay traces the impact
        // and supplies its authored burst. Both admitted players are clear of it.
        std::string_view spawn_failure;
        auto* spawned = stock_weather_spawn(roster->world, local, type, spawn_point, 2, [](U::AActor*) { return true; },
                                            nullptr, &spawn_failure);
        if (!spawned) return std::format("stock_weather_fixture_bolt_spawning_unverified\t{}", spawn_failure);
        return std::format("stock-weather-bolt\t{:.7f}\t{:.7f}\t{:.7f}", (*impact)[0], (*impact)[1], (*impact)[2]);
    }

    std::string stock_primary_fixture_run(const Seat& seat, const ZoneFixtureRequest& request)
    {
        auto* pawn = seat.pawn.Get();
        auto* save = object_field(pawn, STR("Save"));
        auto* target = request.action == 34 ? stock_primary_fixture_target(seat) : nullptr;
        if (request.action == 34 && !target) return "stock_resident_shot_fixture_placed_target_unavailable";
        const auto result = silverfish::native_guest_primary_input::press_ordinary_fixture(pawn, save, request.pawn, target);
        if (!result.accepted) return std::string{result.message};
        return std::format("stock-resident-shot\t{}\t{}\t{}\t{}", request.pawn, result.before, result.after, result.sequence);
    }

    bool stock_weather_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_WEATHER_PROOF");
    }

    struct WeatherFixtureBaseline
    {
        U::FWeakObjectPtr world, day, light;
        bool realtime{};
        float intensity{};
    };
    WeatherFixtureBaseline stock_weather_baseline;

    std::string stock_weather_siren_probe(const Seat& seat);
    std::string stock_weather_bolt_probe(const Seat& seat);

    struct WeatherFixtureRain
    {
        U::FWeakObjectPtr world, day, actor;
        bool realtime{}, spawned{};
        double previous{};
    };
    WeatherFixtureRain stock_weather_rain;

    std::string stock_weather_rain_probe(const Seat& seat, U::UWorld* world, U::UObject* day, unsigned action)
    {
        constexpr auto path = STR("/Game/Classes/Actors/Rain_BP.Rain_BP_C");
        auto* type = load_fixture_item_class(path, STR("/Game/Classes/Actors/Rain_BP.Rain_BP"));
        auto* realtime = field<U::FBoolProperty>(day, STR("UpdateInRealTime"));
        auto* controller = field<U::FObjectProperty>(day, STR("RainController"));
        if (!type || !realtime || !controller || controller->GetPropertyClass().Get() != type)
            return "stock_weather_rain_fixture_schema_unavailable";
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* rain = object_field(day, STR("RainController"));
        const auto change = [&](U::UObject* actor, double intensity) {
            auto* method = type->GetFunctionByNameInChain(U::FName{STR("UpdateIntensity"), U::FNAME_Find});
            auto* amount = field<U::FDoubleProperty>(method, STR("Intensity"));
            auto* rod = field<U::FBoolProperty>(method, STR("LightningRod"));
            alignas(8) std::array<std::uint8_t, 16> args{};
            if (!live(actor) || actor->GetClassPrivate() != type || static_cast<U::AActor*>(actor)->GetWorld() != world ||
                !method || method->GetOuterPrivate() != type || method->GetNumParms() != 2 || method->GetReturnProperty() ||
                method->GetParmsSize() < 9 || method->GetParmsSize() > args.size() || !amount || !rod ||
                amount->GetOffset_Internal() || rod->GetOffset_Internal() != sizeof(double)) return false;
            amount->SetPropertyValueInContainer(args.data(), intensity);
            rod->SetPropertyValueInContainer(args.data(), false);
            actor->ProcessEvent(method, args.data());
            return live(actor) && object_field(day, STR("RainController")) == actor;
        };
        if (action != 41)
        {
            if (stock_weather_rain.world.Get() != world || stock_weather_rain.day.Get() != day ||
                stock_weather_rain.actor.Get() != rain || !live(rain)) return "stock_weather_rain_fixture_scope_unavailable";
            if (action == 42) return change(rain, 0.) ? "stock-weather-rain-dry" : "stock_weather_rain_fixture_dry_failed";
            const auto original = std::exchange(stock_weather_rain, {});
            if (original.spawned)
            {
                auto* kill = type->GetFunctionByNameInChain(U::FName{STR("KillRain"), U::FNAME_Find});
                if (kill && kill->GetOuterPrivate() == type && !kill->GetNumParms() && !kill->GetParmsSize())
                    rain->ProcessEvent(kill, nullptr);
                controller->SetObjectPropertyValue(controller->ContainerPtrToValuePtr<void>(day), nullptr);
            }
            else if (!change(rain, original.previous)) return "stock_weather_rain_fixture_restore_failed";
            realtime->SetPropertyValueInContainer(day, original.realtime);
            return "stock-weather-rain-restored";
        }
        if (stock_weather_rain.world.Get() == world) return "stock_weather_rain_fixture_already_changed";
        const auto initial_update = realtime->GetPropertyValueInContainer(day);
        double previous{};
        bool spawned{};
        if (live(rain))
        {
            auto* amount = field<U::FDoubleProperty>(rain, STR("Intensity"));
            if (!amount || rain->GetClassPrivate() != type) return "stock_weather_rain_fixture_actor_unavailable";
            previous = amount->GetPropertyValueInContainer(rain);
        }
        else
        {
            rain = stock_weather_spawn(world, pawn, type, pawn->K2_GetActorLocation(), 1, [](U::AActor* created) {
                constexpr std::array names{STR("Intensity"), STR("Rain_Mod"), STR("Max_LightningChance"), STR("LightningMod")};
                constexpr std::array values{.55, 1., 0., 0.};
                for (std::size_t index = 0; index < names.size(); ++index)
                {
                    auto* field_value = field<U::FDoubleProperty>(created, names[index]);
                    if (!field_value) return false;
                    field_value->SetPropertyValueInContainer(created, values[index]);
                }
                return true;
            });
            if (!rain) return "stock_weather_rain_fixture_spawn_failed";
            controller->SetObjectPropertyValue(controller->ContainerPtrToValuePtr<void>(day), rain);
            spawned = true;
        }
        stock_weather_rain = {world, day, rain, initial_update, spawned, previous};
        realtime->SetPropertyValueInContainer(day, false);
        return change(rain, .55) ? "stock-weather-rain-wet" : "stock_weather_rain_fixture_wet_failed";
    }

    bool stock_storm_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STORM_PROOF");
    }

    struct StockStormFixture
    {
        U::FWeakObjectPtr world, day, actor;
        bool realtime{};
    };
    StockStormFixture stock_storm;

    std::string stock_storm_fixture_run(const Seat& seat, unsigned action, Role role)
    {
        namespace weather = silverfish::native_host_weather;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto area = session::world_package(world);
        const auto* profile = weather::profile(area);
        if (!profile || area != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P")
            return "stock_storm_fixture_crossroads_required";
        const auto scene = weather::resolve_targets(world, seat.instance.Get(), *profile);
        if (!scene) return "stock_storm_fixture_day_cycle_unavailable";
        auto* day = scene->day;
        auto* controller = field<U::FObjectProperty>(day, STR("LocalStorm"));
        auto* realtime = field<U::FBoolProperty>(day, STR("UpdateInRealTime"));
        if (!controller || !realtime) return "stock_storm_fixture_fields_unavailable";
        auto* previous = object_field(day, STR("LocalStorm"));
        if (role == Role::client)
        {
            if (action != 47) return "stock_storm_fixture_host_required";
            return live(previous) ? "stock_storm_fixture_guest_spawned_actor" : "stock-storm-guest-clear";
        }
        const auto roster = stock_weather_probe_roster(seat);
        if (!roster) return "stock_storm_fixture_host_required";
        const bool current = stock_storm.world.Get() == world && stock_storm.day.Get() == day;
        const bool owned = current && live(previous) && stock_storm.actor.Get() == previous &&
            object_field(previous, STR("DayControler_Ref")) == day;
        const auto set_actor = [controller, day](U::UObject* actor) {
            controller->SetObjectPropertyValue(controller->ContainerPtrToValuePtr<void>(day), actor);
        };
        if (action == 48)
        {
            if (!current || (live(previous) && !owned)) return "stock_storm_fixture_restore_scope_unavailable";
            if (owned) static_cast<U::AActor*>(previous)->K2_DestroyActor();
            set_actor(nullptr);
            realtime->SetPropertyValueInContainer(day, stock_storm.realtime);
            stock_storm = {};
            return "stock-storm-host-restored";
        }
        if (action == 46)
        {
            auto* fading = field<U::FBoolProperty>(previous, STR("Fading"));
            auto* call = owned ? previous->GetClassPrivate()->GetFunctionByNameInChain(
                U::FName{STR("Start_Stop"), U::FNAME_Find}) : nullptr;
            auto* start = field<U::FBoolProperty>(call, STR("Start"));
            if (!call || !fading || !start || start->GetOffset_Internal() || call->GetNumParms() != 1 ||
                call->GetParmsSize() != 1 || call->GetReturnProperty() ||
                call->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native))
                return "stock_storm_fixture_stop_unavailable";
            std::uint8_t args{};
            start->SetPropertyValueInContainer(&args, false);
            previous->ProcessEvent(call, &args);
            return owned && stock_storm.actor.Get() == previous && fading->GetPropertyValueInContainer(previous)
                ? "stock-storm-fading" : "stock_storm_fixture_stop_unverified";
        }
        if (action != 44 && action != 45) return "stock_storm_fixture_action_unavailable";
        if (live(previous) && !owned) return "stock_storm_fixture_active_stock_actor";
        constexpr auto lightning = STR("/Game/Classes/Weather/Storms/LightningStorm_BP.LightningStorm_BP");
        constexpr auto pestilence = STR("/Game/Classes/Weather/Storms/PestilenceStorm_BP.PestilenceStorm_BP");
        auto* type = action == 44 ? load_fixture_item_class(
            STR("/Game/Classes/Weather/Storms/LightningStorm_BP.LightningStorm_BP_C"), lightning)
            : load_fixture_item_class(
                STR("/Game/Classes/Weather/Storms/PestilenceStorm_BP.PestilenceStorm_BP_C"), pestilence);
        auto* base = controller->GetPropertyClass().Get();
        if (!type || !base || !type->IsChildOf(base) || !stock_weather_probe_roster(seat))
            return "stock_storm_fixture_variant_unavailable";
        if (!current) stock_storm = {world, day, {}, realtime->GetPropertyValueInContainer(day)};
        if (owned) static_cast<U::AActor*>(previous)->K2_DestroyActor();
        set_actor(nullptr);
        realtime->SetPropertyValueInContainer(day, false);
        auto* spawned = stock_weather_spawn(world, roster->pawn, type, U::FVector{0, 0, 0}, 1, [](U::AActor* actor) {
            auto* first = field<U::FBoolProperty>(actor, STR("FirstActivation"));
            auto* level = field<U::FByteProperty>(actor, STR("StormLevel"));
            if (!first || !level) return false;
            level->SetPropertyValueInContainer(actor, 1);
            // Stock level 1 runs the inherited atmospheric effects without spawning danger.
            first->SetPropertyValueInContainer(actor, false);
            return true;
        });
        if (!spawned || object_field(spawned, STR("DayControler_Ref")) != day)
        {
            if (spawned) spawned->K2_DestroyActor();
            return "stock_storm_fixture_spawn_unverified";
        }
        set_actor(spawned);
        stock_storm.actor = spawned;
        return std::format("stock-storm-active\t{}", RC::to_utf8_string(type->GetPathName()));
    }

    std::string stock_weather_fixture_run(const Seat& seat, unsigned action, Role role)
    {
        namespace weather = silverfish::native_host_weather;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto map = session::world_package(world);
        if (map != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P" || (role == Role::client && action != 36))
            return "stock_weather_fixture_scope_unavailable";
        if (action == 39) return stock_weather_siren_probe(seat);
        if (action == 40) return stock_weather_bolt_probe(seat);
        constexpr std::string_view day_actor = "DayCycle_SunControler_BP_C "
            "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.DayCycle_SunControler_BP_C_1";
        const auto profile = weather::profile_for_actor(map, day_actor);
        const auto targets = profile ? weather::resolve_targets(world, seat.instance.Get(), *profile) : std::nullopt;
        auto* save = object_field(seat.pawn.Get(), STR("Save"));
        const auto sample = targets ? weather::read_view(world, save, *profile, *targets) : std::nullopt;
        if (!sample) return "stock_weather_fixture_sample_unavailable";
        if (action >= 41) return stock_weather_rain_probe(seat, world, targets->day, action);
        if (action == 36) return std::format("stock-world-sample\t{:.9f}\t{:.6f}\t{}",
            sample->intensity, sample->seconds, sample->visible ? 1 : 0);

        auto* realtime = field<U::FBoolProperty>(targets->day, STR("UpdateInRealTime"));
        auto* intensity = field<U::FFloatProperty>(targets->light, STR("Intensity"));
        auto* setter = find<U::UFunction>(STR("/Script/Engine.LightComponent:SetIntensity"));
        auto* value = field<U::FFloatProperty>(setter, STR("NewIntensity"));
        if (!realtime || !intensity || !setter || !value || !value->HasAnyPropertyFlags(U::CPF_Parm) ||
            !setter->HasAnyFunctionFlags(U::FUNC_Native) || setter->GetNumParms() != 1 ||
            setter->GetParmsSize() != sizeof(float) || value->GetOffset_Internal())
            return "stock_weather_fixture_setter_unavailable";
        if (action == 38)
        {
            const auto original = std::exchange(stock_weather_baseline, {});
            if (original.world.Get() != world || original.day.Get() != targets->day ||
                original.light.Get() != targets->light) return "stock_weather_fixture_original_unavailable";
            auto restored = original.intensity;
            targets->light->ProcessEvent(setter, &restored);
            realtime->SetPropertyValueInContainer(targets->day, original.realtime);
            return "stock-weather-restored";
        }
        if (stock_weather_baseline.world.Get() == world) return "stock_weather_fixture_already_changed";
        const auto original = intensity->GetPropertyValueInContainer(targets->light);
        stock_weather_baseline = {world, targets->day, targets->light, realtime->GetPropertyValueInContainer(targets->day), original};
        realtime->SetPropertyValueInContainer(targets->day, false);
        float updated = original < 6.f ? 11.5f : 4.25f;
        targets->light->ProcessEvent(setter, &updated);
        if (intensity->GetPropertyValueInContainer(targets->light) != updated)
            return "stock_weather_fixture_intensity_unverified";
        return std::format("stock-weather-changed\t{}", updated);
    }
#endif

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    std::string stock_board_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_board_turnin_fixture_enabled();
    std::string stock_board_turnin_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_cooked_meal_fixture_enabled();
    std::string stock_cooked_meal_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_npc_identity_fixture_enabled();
    std::string stock_npc_identity_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_npc_barter_fixture_enabled();
    std::string stock_npc_barter_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_rest_fixture_enabled();
    std::string stock_rest_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_melee_fixture_enabled();
#ifdef SILVERFISH_PRIVATE_STOCK_DIG
    bool stock_dig_fixture_enabled();
    std::string stock_dig_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
#endif
    void stock_melee_fixture_sample();
    std::string stock_melee_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_host_prop_fixture_enabled();
    extern const unsigned stock_host_prop_impulse_action;
    std::string stock_host_prop_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_guest_prop_fixture_enabled(unsigned action);
    std::string stock_guest_prop_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_party_fixture_enabled();
    std::string stock_party_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_placed_pickup_fixture_enabled();
    std::string stock_placed_pickup_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_inventory_drop_fixture_enabled();
    std::string stock_inventory_drop_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_scripted_travel_fixture_enabled();
    std::string stock_scripted_travel_fixture_run(const Seat&, const ZoneFixtureRequest&);

    struct WipeFixtureLease
    {
        Lease scene;
        Seat seat;
        U::FWeakObjectPtr save;
        Clock::time_point expires;
    };

    // The active wipe deliberately revokes the real Pause offer and its native
    // scene binding. Retain the fixture's own weak seat for chooser actions.
    std::optional<WipeFixtureLease> wipe_fixture_lease;

    std::optional<std::string> run_seeded_wipe_fixture(const ZoneFixtureRequest& request)
    {
        constexpr std::string_view resumed = "resume-wipe|";
        if (request.action >= 106 && request.action <= 108 && request.pawn.starts_with(resumed) &&
            enabled(L"SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF"))
        {
            auto text = std::string_view{request.pawn}.substr(resumed.size());
            std::array<std::string_view, 5> parts;
            for (auto& field : std::span{parts}.first<4>())
            {
                const auto split = text.find('|');
                if (split == text.npos) return "stock_party_wipe_resume_arguments";
                field = text.substr(0, split);
                text.remove_prefix(split + 1);
            }
            parts.back() = text;
            namespace guest = silverfish::native_guest_join;
            const auto map = parts[2];
            const auto* path = map == stock_overlaps[0].map
                ? STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P")
                : map == stock_overlaps[1].map ? STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P") : nullptr;
            auto* world = path ? find<U::UWorld>(path) : nullptr;
            if (!exact_token(parts[0]) || !exact_token(parts[1]) ||
                !guest::ordinary_visit_matches(world, parts[0], request.token, map, parts[1]))
                return "stock_party_wipe_resume_visit";
            const auto guest_seat = guest::clock_seat(world, request.token, map);
            if (!guest_seat || !live(guest_seat->pawn) || !live(guest_seat->save) ||
                RC::to_utf8_string(guest_seat->pawn->GetFullName()) != parts[3])
                return "stock_party_wipe_resume_pawn";
            Seat seat;
            Lease scope{request.token, Role::client, address(world),
                        address(guest_seat->controller), address(guest_seat->pawn), 1};
            if (!seat.bind(world, scope) || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != guest_seat->save)
                return "stock_party_wipe_resume_save";
            auto input = request;
            input.pawn = parts.back();
            return stock_party_fixture_run(seat, input, Role::client);
        }
        if (((request.action < 106 || request.action > 108) && request.action != 188) ||
            !enabled(L"SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF") || !wipe_fixture_lease ||
            request.token != wipe_fixture_lease->scene.token) return {};
        const auto& held = *wipe_fixture_lease;
        if (Clock::now() >= held.expires) return "stock_party_wipe_fixture_lease_expired";
        if (native_scene && (native_scene->identity.role != held.scene.role ||
            native_scene->seat.world.Get() != held.seat.world.Get() ||
            native_scene->seat.driver.Get() != held.seat.driver.Get() ||
            native_scene->seat.connection.Get() != held.seat.connection.Get() ||
            native_scene->seat.controller.Get() != held.seat.controller.Get() ||
            native_scene->seat.pawn.Get() != held.seat.pawn.Get()))
            return "stock_party_wipe_fixture_scene_changed";
        if (!held.seat.current(held.scene)) return "stock_party_wipe_fixture_seat_changed";
        auto* save = held.save.Get();
        if (!save || object_field(held.seat.pawn.Get(), STR("Save")) != save ||
            object_field(held.seat.instance.Get(), STR("SaveSlot_Ref")) != save)
            return "stock_party_wipe_fixture_save_changed";
        return stock_party_fixture_run(held.seat, request, held.scene.role);
    }
    bool stock_merchant_fixture_enabled();
    std::string stock_merchant_fixture_action(const Seat&, const ZoneFixtureRequest&);
    bool stock_workbench_fixture_enabled();
    std::string stock_workbench_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    std::string stock_dialogue_shop_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_lockpick_fixture_enabled();
    std::string stock_lockpick_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_mushroom_fixture_enabled();
    std::string stock_mushroom_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_ladder_fixture_enabled();
    std::string stock_ladder_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);
    bool stock_stash_fixture_enabled();
    std::string stock_stash_fixture_run(const Seat&, const ZoneFixtureRequest&, Role);

    std::string stock_personal_time_shift(const Seat& seat)
    {
        auto* instance = seat.instance.Get();
        auto* pawn = seat.pawn.Get();
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* owner = find<U::UClass>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"));
        auto* method = owner ? owner->GetFunctionByNameInChain(U::FName{STR("TimeShift_Global"), U::FNAME_Find}) : nullptr;
        auto* shifted = field<U::FBoolProperty>(instance, STR("Time Shifted"));
        auto* motion = object_field(pawn, STR("CharacterMovement"));
        auto* acceleration = field<U::FFloatProperty>(motion, STR("MaxAcceleration"));
        if (!live(world) || session::world_package(world) != stock_overlaps[0].map ||
            !live(instance) || !owner || instance->GetClassPrivate() != owner ||
            object_field(instance, STR("As Player FP")) != pawn || !live(pawn) ||
            !shifted || !acceleration || shifted->GetPropertyValueInContainer(instance))
            return "stock_time_shift_fixture_scope_unavailable";
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* library_class = find<U::UClass>(STR("/Script/Engine.GameplayStatics"));
        auto* read = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:GetGlobalTimeDilation"));
        auto* context = field<U::FObjectProperty>(read, STR("WorldContextObject"));
        auto* dilation = read ? U::CastField<U::FFloatProperty>(read->GetReturnProperty()) : nullptr;
        struct DilationArgs { U::UObject* context; float dilation{}; };
        static_assert(offsetof(DilationArgs, dilation) == 8);
        if (!library || !library_class || library->IsUnreachable() ||
            library_class->GetClassDefaultObject().Get() != library ||
            !library->HasAnyFlags(U::RF_ClassDefaultObject) || library->GetClassPrivate() != library_class ||
            !read || read->GetOuterPrivate() != library_class ||
            !read->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) ||
            read->GetNumParms() != 2 || read->GetParmsSize() < 12 || read->GetParmsSize() > sizeof(DilationArgs) ||
            !context || context->GetOffset_Internal() != 0 || context->GetSize() != sizeof(void*) ||
            !dilation || dilation->GetOffset_Internal() != 8 || dilation->GetSize() != sizeof(float))
            return "stock_time_shift_fixture_reader_unavailable";
        const auto value = [&]() {
            DilationArgs args{pawn};
            library->ProcessEvent(read, &args);
            return args.dilation;
        };
        const auto before = value();
        auto* apply_flag = field<U::FBoolProperty>(method, STR("TimeShifted"));
        auto* scale = field<U::FDoubleProperty>(method, STR("Scale"));
        auto* duration = field<U::FDoubleProperty>(method, STR("Time"));
        if (!method || method->GetOuterPrivate() != owner || method->GetReturnProperty() ||
            method->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) || method->GetNumParms() != 3 ||
            method->GetParmsSize() != 24 || !apply_flag || apply_flag->GetOffset_Internal() != 0 ||
            !scale || scale->GetOffset_Internal() != 8 || !duration || duration->GetOffset_Internal() != 16 ||
            std::abs(before - 1.f) > .001f) return "stock_time_shift_fixture_stock_method_unavailable";
        const auto activate = [&](bool on) {
            alignas(8) std::array<std::byte, 24> args{};
            apply_flag->SetPropertyValueInContainer(args.data(), on);
            scale->SetPropertyValueInContainer(args.data(), on ? .25 : 1.);
            duration->SetPropertyValueInContainer(args.data(), 3.);
            instance->ProcessEvent(method, args.data());
        };
        const auto previous_acceleration = acceleration->GetPropertyValueInContainer(motion);
        activate(true);
        const bool active = shifted->GetPropertyValueInContainer(instance);
        const auto during = value();
        const auto boost = acceleration->GetPropertyValueInContainer(motion);
        activate(false);
        const auto after = value();
        const auto reset = acceleration->GetPropertyValueInContainer(motion);
        const bool still_shifted = shifted->GetPropertyValueInContainer(instance);
        // Stock TimeShift_Global applies dynamic stats and then sets inactive acceleration to 4000.
        if (!active || still_shifted || std::abs(during - 1.f) > .001f ||
            std::abs(after - 1.f) > .001f || boost <= previous_acceleration || std::abs(reset - 4000.) > .01)
            return std::format("stock_time_shift_fixture_guard_unverified:{},{},{},{},{},{},{},{}",
                active, still_shifted, before, during, after, previous_acceleration, boost, reset);
        return std::format("stock-time-shift\t{:.6f}\t{:.6f}\t{:.2f}\t{:.2f}\t{:.2f}",
            during, after, previous_acceleration, boost, reset);
    }
#endif

    bool crossroads_frame_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF");
    }

    std::string finish_frame_sample(std::string_view label)
    {
        if (const auto sample = silverfish::local_bridge::finish_isolated_tick_sample())
        {
            auto row = std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                label, sample->intervals, sample->p50_us, sample->p99_us, sample->max_us,
                sample->max_pre_us, sample->max_engine_us, sample->viewport_frames,
                sample->longest_frame_engine_us, sample->longest_frame_between_us,
                sample->max_resident_us, sample->max_dispatch_us,
                sample->max_crate_roll_us, sample->max_crate_receipt_us);
            if (label == "stock-crate-frame-sample")
            {
                const auto& phases = sample->crate_open;
                row += std::format("\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", phases.sequence,
                    phases.admission_us, phases.trait_us, phases.qualify_us, phases.bind_us,
                    phases.stock_us, phases.spawn_us, phases.spawn_calls, phases.verify_us,
                    sample->crate_roll_dispatched_early ? 1 : 0);
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
                const auto timing = std::exchange(silverfish::fixture::stock_crate_input_timing::sample, {});
                if (timing.sequence)
                    row += std::format("\tcrate-input-v1\t{}\t{}\t{}\t{}", timing.sequence, timing.submitted_us,
                        timing.dispatched_us, timing.enqueued_us);
#endif
            }
            if (label == "stock-crossroads-frame-sample")
            {
                row += std::format("\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                    sample->pid, sample->game_thread_tid, sample->first_frame_begin_us, sample->last_frame_end_us,
                    sample->longest_frame_sequence, sample->longest_frame_begin_us, sample->longest_frame_end_us,
                    sample->longest_frame_viewport_calls, sample->longest_frame_viewport_us,
                    sample->longest_frame_cycles, sample->longest_frame_pre_cycles, sample->longest_frame_engine_cycles,
                    sample->longest_frame_between_cycles, sample->longest_frame_viewport_cycles,
                    sample->longest_frame_title_engine_us, sample->longest_frame_title_between_us,
                    sample->longest_frame_title_engine_cycles, sample->longest_frame_title_between_cycles);
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
                if (const auto& collection = sample->natural_collection; collection)
                    row += std::format("\tstock-gc\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", collection->observed_frames,
                        collection->last_live_us, collection->first_stale_us, collection->frame_sequence,
                        collection->frame_begin_us, collection->engine_begin_us, collection->engine_end_us,
                        collection->frame_end_us);
#endif
                if (const auto& dispatch = sample->script_dispatch; dispatch)
                {
                    row += std::format("\tscript-dispatch\t{}\t{}\t{}\t{}\t{}\t{}\t{}", dispatch->complete_frames,
                        dispatch->unpaired_frames, dispatch->calls, dispatch->interaction_ticks,
                        dispatch->pre_callbacks_ns, dispatch->dispatch_body_ns, dispatch->post_callbacks_ns);
                    for (const auto* peak : {&dispatch->longest_frame, &dispatch->longest_engine_frame})
                    {
                        const auto frame = peak->value_or(silverfish::local_bridge::IsolatedScriptFrame{});
                        row += std::format("\t{}\t{}\t{}\t{}\t{}\t{}\t{}", frame.sequence, frame.engine_us,
                            frame.calls, frame.prevented_calls, frame.pre_callbacks_ns, frame.dispatch_body_ns,
                            frame.post_callbacks_ns);
                    }
                }
            }
            return row;
        }
        return "stock_frame_sample_empty";
    }

    struct CrossroadsFrameSample
    {
        Seat seat;
        Lease lease;
        Clock::time_point start, expires;
        bool walk{};
        U::UFunction* add_movement{};
        U::FBoolProperty* force{};
        FixtureVector origin{};
        double max_walk_cm{};
        unsigned walk_input_ticks{};
    };
    std::optional<CrossroadsFrameSample> crossroads_frame_sample;

#ifdef SILVERFISH_PRIVATE_NATURAL_GC
    struct CrossroadsCollectionControl
    {
        Seat seat;
        Lease lease;
        U::FWeakObjectPtr sentinel;
        Clock::time_point expires;
    };
    std::optional<CrossroadsCollectionControl> crossroads_collection_control;

    std::string crossroads_collection_control_action(const Seat& seat, const Lease& lease, bool read)
    {
        if (crossroads_frame_sample) return "stock_crossroads_gc_control_sample_active";
        if (auto& active = crossroads_collection_control; active &&
            (Clock::now() >= active->expires || active->lease.role != lease.role ||
             active->lease.native_scene != lease.native_scene || !active->seat.current(lease))) active.reset();
        if (read)
        {
            if (!crossroads_collection_control) return "stock_crossroads_gc_control_inactive";
            if (!crossroads_collection_control->sentinel.IsStale(false, false))
                return "stock-crossroads-gc-control-waiting";
            crossroads_collection_control.reset();
            return "stock-crossroads-gc-control-collected";
        }
        if (crossroads_collection_control) return "stock_crossroads_gc_control_already_armed";
        namespace collection = silverfish::fixture::stock_collection_witness;
        collection::QualifiedCollection collect;
        U::FWeakObjectPtr sentinel;
        if (!collect || collection::make_sentinel(sentinel) != collection::SentinelResult::ready ||
            sentinel.IsStale(false, false)) return "stock_crossroads_gc_control_unavailable";
        crossroads_collection_control.emplace(CrossroadsCollectionControl{
            seat, lease, sentinel, Clock::now() + std::chrono::seconds{8}});
        collect.request();
        return "stock-crossroads-gc-control-queued";
    }
#endif

    void drive_crossroads_walk(CrossroadsFrameSample& sample, Clock::time_point now)
    {
        if (!sample.add_movement || now < sample.start) return;
        auto* pawn = U::Cast<U::AActor>(sample.seat.pawn.Get());
        auto* controller = sample.seat.controller.Get();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - sample.start).count();
        if (!stock_actor(pawn, sample.seat.world.Get(), 2) || !live(controller) ||
            object_field(controller, STR("Pawn")) != pawn || !bool_field(pawn, STR("MoveInputs_Enabled"), true) ||
            !bool_field(pawn, STR("Dead"), false) || elapsed >= 6000)
        {
            sample.add_movement = nullptr;
            return;
        }
        const auto position = pawn->K2_GetActorLocation();
        const auto distance = std::hypot(position.X() - sample.origin[0], position.Y() - sample.origin[1]);
        if (!std::isfinite(distance) || !std::isfinite(position.Z()) ||
            distance > 450. || std::abs(position.Z() - sample.origin[2]) > 75.)
        {
            sample.add_movement = nullptr;
            return;
        }
        sample.max_walk_cm = std::max(sample.max_walk_cm, distance);
        constexpr std::array<FixtureVector, 4> steps{{{0., 1., 0.}, {0., -1., 0.}, {1., 0., 0.}, {-1., 0., 0.}}};
        const auto& direction = steps[(elapsed / 500) % steps.size()];
        struct { FixtureVector world_direction; float scale; std::uint8_t force; } args{direction, .6f, 0};
        sample.force->SetPropertyValueInContainer(&args, false);
        pawn->ProcessEvent(sample.add_movement, &args);
        ++sample.walk_input_ticks;
    }

    std::string start_crossroads_frame_fixture(const Seat& seat, const Lease& lease, const ZoneFixtureRequest& request)
    {
        constexpr std::string_view depot{"/Game/Classes/Maps/Maps_OverWorld/RailYard_P"};
        const bool depot_walk = request.pawn == "depot-walk";
        const auto expected_map = depot_walk ? depot : stock_overlaps[1].map;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        if (!world || session::world_package(world) != expected_map)
            return "stock_crossroads_frame_sample_wrong_world";
        bool walk = depot_walk || request.pawn == "walk";
        using TickMode = silverfish::local_bridge::IsolatedTickMode;
        auto mode = TickMode::frame;
        if (request.pawn == "blueprint") mode = TickMode::script_dispatch;
        else if (request.pawn == "blueprint-unfiltered") mode = TickMode::script_dispatch_unfiltered;
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        else if (request.pawn == "gc-control-arm" || request.pawn == "gc-control-read")
            return crossroads_collection_control_action(seat, lease, request.pawn == "gc-control-read");
        else if (request.pawn == "gc" || request.pawn == "walk-gc")
        {
            mode = TickMode::natural_collection;
            walk = request.pawn == "walk-gc";
        }
#endif
        else if (!request.pawn.empty() && !walk) return "stock_crossroads_frame_sample_invalid_mode";
#ifdef SILVERFISH_PRIVATE_NATURAL_GC
        if (crossroads_collection_control && Clock::now() < crossroads_collection_control->expires)
            return "stock_crossroads_frame_sample_gc_control_active";
#endif
        const auto now = Clock::now();
        CrossroadsFrameSample sample{seat, lease, now + std::chrono::milliseconds{300}, now + std::chrono::seconds{12}, walk};
        if (walk && lease.role == Role::client)
        {
            auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
            auto* call = find<U::UFunction>(STR("/Script/Engine.Pawn:AddMovementInput"));
            auto* direction = field<U::FStructProperty>(call, STR("WorldDirection"));
            auto* scale = field<U::FFloatProperty>(call, STR("ScaleValue"));
            auto* force = field<U::FBoolProperty>(call, STR("bForce"));
            if (!direction || !scale || !force || call->GetNumParms() != 3 || call->GetReturnProperty() ||
                call->GetParmsSize() < 29 || call->GetParmsSize() > 32 ||
                call->GetOuterPrivate() != find<U::UClass>(STR("/Script/Engine.Pawn")) ||
                !call->HasAnyFunctionFlags(U::FUNC_Native) || call->HasAnyFunctionFlags(U::FUNC_Net) ||
                direction->GetOffset_Internal() != 0 || direction->GetSize() != sizeof(FixtureVector) ||
                direction->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
                scale->GetOffset_Internal() != 24 || force->GetOffset_Internal() != 28 ||
                !bool_field(pawn, STR("MoveInputs_Enabled"), true) || !bool_field(pawn, STR("Dead"), false))
                return "stock_crossroads_walk_input_unavailable";
            const auto position = pawn->K2_GetActorLocation();
            sample.origin = {position.X(), position.Y(), position.Z()};
            if (!std::ranges::all_of(sample.origin, [](double v) { return std::isfinite(v); }))
                return "stock_crossroads_walk_invalid_origin";
            sample.add_movement = call;
            sample.force = force;
        }
        if (!silverfish::local_bridge::start_isolated_tick_sample(mode))
            return "stock_crossroads_frame_sample_unavailable";
        crossroads_frame_sample = std::move(sample);
        return "stock-crossroads-frame-sample-started";
    }

    std::string stop_crossroads_frame_fixture(const ZoneFixtureRequest& request)
    {
        if (!crossroads_frame_sample || request.token != crossroads_frame_sample->lease.token)
            return "stock_crossroads_frame_sample_not_owned";
        const auto sample = std::exchange(crossroads_frame_sample, std::nullopt);
        if (!sample->seat.current(sample->lease))
        {
            silverfish::local_bridge::finish_isolated_tick_sample();
            return "stock_crossroads_frame_sample_scene_changed";
        }
        auto row = finish_frame_sample("stock-crossroads-frame-sample");
        if (sample->walk && row.starts_with("stock-crossroads-frame-sample\t"))
            row += std::format("\t{:.3f}\t{}", sample->max_walk_cm, sample->walk_input_ticks);
        return row;
    }

#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    std::string stock_crate_frame_fixture(const Seat& seat, unsigned action)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto map = session::world_package(world);
        if (map != stock_overlaps[0].map && map != stock_overlaps[1].map)
            return "stock_crate_frame_sample_wrong_world";
        if (action == 178)
        {
            if (!silverfish::local_bridge::start_isolated_tick_sample()) return "stock_crate_frame_sample_unavailable";
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
            silverfish::fixture::stock_crate_input_timing::sample = {};
#endif
            return "stock-crate-frame-sample-started";
        }
        return finish_frame_sample("stock-crate-frame-sample");
    }
#endif

    std::string stock_placed_mine_fixture(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        constexpr std::string_view lake{"/Game/Classes/Maps/Maps_OverWorld/Lake_01_P"};
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        auto* type = find<U::UClass>(STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C"));
        if (!live(local) || !type || session::world_package(world) != lake || local->GetWorld() != world)
            return "stock_mine_fixture_scope_unavailable";
        const bool detonate = request.action == 186;
        const bool choose = request.pawn.empty();
        std::optional<session::HostRoster> roster;
        if (detonate || choose)
        {
            if (role != Role::host || (detonate && choose)) return "stock_mine_fixture_host_required";
            roster = session::observe_host_roster(world, lake, seat.controller.Get(), local, 1).roster;
            if (!roster || roster->guests.size() != 1 || roster->guests.front().state != session::RosterMemberState::ready)
                return "stock_mine_fixture_roster_unavailable";
        }

        std::vector<U::AActor*> mines;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, mines);
        auto* level = object_field(world, STR("PersistentLevel"));
        const auto distance = [](U::AActor* from, const U::FVector& point) {
            const auto origin = from->K2_GetActorLocation();
            return std::hypot(origin.X() - point.X(), origin.Y() - point.Y(), origin.Z() - point.Z());
        };
        U::AActor* selected{};
        std::string id;
        bool visible{};
        double nearest = 1e7;
        for (auto* mine : mines)
        {
            if (!live(mine) || mine->GetClassPrivate() != type || !mine->HasAnyFlags(U::RF_WasLoaded) ||
                mine->GetWorld() != world || mine->GetOuterPrivate() != level ||
                !bool_field(mine, STR("bReplicates"), false) || !bool_field(mine, STR("bActorIsBeingDestroyed"), false))
                continue;
            auto name = RC::to_utf8_string(mine->GetName());
            if (!choose && name != request.pawn) continue;
            const bool armed = bool_field(mine, STR("bHidden"), false) && mine->GetActorEnableCollision();
            if (roster)
            {
                auto* guest = roster->guests.front().pawn;
                const auto position = mine->K2_GetActorLocation();
                if (!armed || !live(guest) || distance(guest, position) < 2000.) continue;
                const auto range = distance(local, position);
                if (range < 2000. || range > nearest || (range == nearest && name >= id)) continue;
                nearest = range;
            }
            selected = mine;
            id = std::move(name);
            visible = armed;
            if (!choose) break;
        }
        if (!selected) return choose || detonate ? "stock_mine_fixture_safe_source_unavailable" : "stock-mine-absent";

        if (detonate)
        {
            auto* method = find<U::UFunction>(STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C:Detonate"));
            if (!method || method->GetOuterPrivate() != type ||
                type->GetFunctionByNameInChain(method->GetFName()) != method || method->GetNumParms() ||
                method->GetParmsSize() || method->GetReturnProperty() || method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
                return "stock_mine_fixture_detonate_unavailable";
            selected->ProcessEvent(method, nullptr);
            return "stock-mine-detonated";
        }

        const auto position = selected->K2_GetActorLocation();
        const bool retired = bool_field(selected, STR("bHidden"), true) &&
            !selected->GetActorEnableCollision() && !selected->IsActorTickEnabled();
        return std::format("stock-mine\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}", id,
            visible ? "intact" : retired ? "retired" : "pending", position.X(), position.Y(), position.Z());
    }

    void zone_fixture_tick()
    {
        if (!zone_fixture_enabled() || !U::IsInGameThreadRaw()) return;
        if (crossroads_frame_sample)
        {
            const auto now = Clock::now();
            if (now >= crossroads_frame_sample->expires)
            {
                crossroads_frame_sample.reset();
                silverfish::local_bridge::finish_isolated_tick_sample();
            }
            else drive_crossroads_walk(*crossroads_frame_sample, now);
        }
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
        stock_melee_fixture_sample();
#endif
        std::optional<ZoneFixtureRequest> request;
        {
            std::lock_guard lock(zone_fixture_mutex);
            request = std::exchange(zone_fixture_request, std::nullopt);
            if (request) zone_fixture_busy = true;
        }
        if (!request) return;
        std::string result = "zone_fixture_pause_lease_unavailable";
        try
        {
            if (request->action == 153 && crossroads_frame_fixture_enabled())
                result = stop_crossroads_frame_fixture(*request);
            else
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
            if (auto seeded = run_seeded_wipe_fixture(*request)) result = std::move(*seeded);
            else
#endif
            if (const auto lease = read_lease(); native_scene && lease && native_scene->identity.native_scene == lease->native_scene &&
                lease->token == request->token && native_scene->identity.role == lease->role &&
                native_scene->seat.current(*lease))
            {
                if (request->action == stock_jump_traits_action)
                    result = stock_jump_traits_fixture(native_scene->seat, request->pawn);
                else
#ifdef SILVERFISH_PRIVATE_STOCK_DOCK_COMBAT
                if (request->action >= 193 && request->action <= 196 && stock_dock_combat_fixture_enabled())
                    result = stock_dock_combat_fixture_run(native_scene->seat, *request, lease->role);
                else
#endif
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
                if ((request->action >= 26 && request->action <= 28 && stock_power_fixture_enabled()) ||
                    (request->action == host_gas_lamp_action && stock_gas_lamp_fixture_enabled()))
                    result = stock_power_fixture_run(native_scene->seat, *request);
                else if (request->action >= stock_lab_terminal_off && request->action <= stock_lab_terminal_burst &&
                         stock_scripted_travel_fixture_enabled())
                    result = stock_lab_terminal_fixture_run(native_scene->seat, request->action, lease->role);
                else if (request->action == remote_avatar_read_action && stock_avatar_fixture_enabled())
                    result = stock_avatar_fixture_read(native_scene->seat, request->pawn);
                else if (request->action == stock_jammer_action && stock_jammer_fixture_enabled())
                    result = stock_jammer_fixture_run(native_scene->seat, *request, lease->role);
                else if ((request->action == 29 || request->action == 34) && stock_primary_fixture_enabled() &&
                    lease->role == Role::client)
                    result = stock_primary_fixture_run(native_scene->seat, *request);
                else if (request->action == 35 && stock_primary_fixture_enabled() && lease->role == Role::host)
                    result = stock_primary_fixture_target_state(native_scene->seat);
                else if (request->action >= 36 && request->action <= 43 && stock_weather_fixture_enabled())
                    result = stock_weather_fixture_run(native_scene->seat, request->action, lease->role);
                else if (request->action >= 44 && request->action <= 48 && stock_storm_fixture_enabled())
                    result = stock_storm_fixture_run(native_scene->seat, request->action, lease->role);
                else if (((request->action >= 49 && request->action <= 53) ||
                          (request->action >= 66 && request->action <= 69) || request->action == 73 || request->action == 212) &&
                         stock_board_fixture_enabled())
                    result = stock_board_fixture_run(native_scene->seat, *request, lease->role);
                else if (((request->action >= 70 && request->action <= 72) || request->action == 74) &&
                         stock_board_turnin_fixture_enabled())
                    result = stock_board_turnin_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 54 && request->action <= 56 && stock_cooked_meal_fixture_enabled())
                    result = stock_cooked_meal_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 75 && request->action <= 78 && stock_npc_identity_fixture_enabled())
                    result = stock_npc_identity_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 79 && request->action <= 83 && stock_npc_barter_fixture_enabled())
                    result = stock_npc_barter_fixture_run(native_scene->seat, *request, lease->role);
                else if (((request->action >= 84 && request->action <= 87) ||
                          (request->action >= streamed_rest_first_action && request->action <= streamed_rest_load_action)) &&
                         stock_rest_fixture_enabled())
                    result = stock_rest_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 88 && request->action <= 92 && stock_melee_fixture_enabled())
                    result = stock_melee_fixture_run(native_scene->seat, *request, lease->role);
#ifdef SILVERFISH_PRIVATE_STOCK_DIG
                else if (request->action >= 233 && request->action <= 238 && stock_dig_fixture_enabled())
                    result = stock_dig_fixture_run(native_scene->seat, *request, lease->role);
#endif
                else if (((request->action >= 93 && request->action <= 95) ||
                    request->action == stock_host_prop_impulse_action) && stock_host_prop_fixture_enabled())
                    result = stock_host_prop_fixture_run(native_scene->seat, *request, lease->role);
                else if (((request->action >= 96 && request->action <= 100) ||
                          (request->action >= stock_guest_throw_stage && request->action <= stock_guest_throw_restore)) &&
                         stock_guest_prop_fixture_enabled(request->action))
                    result = stock_guest_prop_fixture_run(native_scene->seat, *request, lease->role);
                else if (((request->action >= 101 && request->action <= 109) || request->action == 130 || request->action == 188 ||
                    (request->action >= 175 && request->action <= 177)) && stock_party_fixture_enabled())
                {
                    result = stock_party_fixture_run(native_scene->seat, *request, lease->role);
                    if (request->action == 104 && native_scene && native_scene->identity.native_scene == lease->native_scene)
                    {
                        if (result.starts_with("stock-party-wipe-staged\t") ||
                            result.starts_with("stock-party-wipe-travel-staged\t") ||
                            result == "stock-party-wipe-guest-seeded")
                            wipe_fixture_lease = WipeFixtureLease{*lease, native_scene->seat,
                                object_field(native_scene->seat.pawn.Get(), STR("Save")), Clock::now() + std::chrono::seconds{60}};
                        else if (result == "stock-party-wipe-rules-restored")
                            wipe_fixture_lease.reset();
                    }
                }
                else if (request->action >= 110 && request->action <= 113 && stock_placed_pickup_fixture_enabled())
                    result = stock_placed_pickup_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 114 && request->action <= 119 && stock_inventory_drop_fixture_enabled())
                    result = stock_inventory_drop_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action == stock_discovered_door_action && lease->role == Role::host)
                    result = stock_discovered_door_fixture(native_scene->seat, *request);
                else if (((request->action >= 134 && request->action <= 136) || request->action == 184) &&
                         stock_scripted_travel_fixture_enabled() &&
                         lease->role == Role::host)
                    result = stock_scripted_travel_fixture_run(native_scene->seat, *request);
                else if ((request->action == 185 || request->action == 186) && stock_scripted_travel_fixture_enabled())
                    result = stock_placed_mine_fixture(native_scene->seat, *request, lease->role);
                else if (request->action >= 57 && request->action <= 65 && stock_merchant_fixture_enabled())
                    result = stock_merchant_fixture_action(native_scene->seat, *request);
                else if (request->action >= 120 && request->action <= 124 && stock_merchant_fixture_enabled())
                    result = stock_dialogue_shop_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 146 && request->action <= 151 && stock_lockpick_fixture_enabled())
                    result = stock_lockpick_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 143 && request->action <= 145 && stock_mushroom_fixture_enabled())
                    result = stock_mushroom_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 125 && request->action <= 129 && stock_ladder_fixture_enabled())
                    result = stock_ladder_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 180 && request->action <= 183 && stock_workbench_fixture_enabled())
                    result = stock_workbench_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action >= 170 && request->action <= 173 && stock_stash_fixture_enabled())
                    result = stock_stash_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action == 174 && stock_personal_use_fixture_enabled())
                    result = stock_personal_time_shift(native_scene->seat);
                else if ((request->action >= 18 && request->action <= 21 && stock_inventory_fixture_enabled()) ||
                    ((request->action == 24 || request->action == 31 || request->action == 33 ||
                        request->action == use_bandage || package_use_action(request->action)) &&
                        stock_personal_use_fixture_enabled()))
                    result = stock_inventory_fixture_run(native_scene->seat, *request, lease->role);
                else if (request->action == 132 && lease->role == Role::client && stock_reload_fixture_enabled())
                    result = select_stock_reload_ammo(native_scene->seat, *request);
                else if ((request->action >= 15 && request->action <= 17 && quick_slot_fixture_enabled()) ||
                         (request->action == 22 && stock_reserve_fixture_enabled()) ||
                         (request->action == 131 && stock_reload_fixture_enabled()) ||
                         (request->action == 133 && lease->role == Role::client && stock_inventory_read_fixture_enabled()) ||
                         ((request->action == 23 || request->action == 30 || request->action == 32 ||
                            request->action == seed_bandage || request->action == read_regen || package_seed_action(request->action) ||
                            (request->action == 25 && lease->role == Role::host)) &&
                          stock_personal_use_fixture_enabled()))
                    result = quick_slot_fixture_run(native_scene->seat, *request, lease->role);
                else
#endif
                if (request->action == 152 && crossroads_frame_fixture_enabled())
                    result = start_crossroads_frame_fixture(native_scene->seat, *lease, *request);
                else
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
                if (request->action >= 178 && request->action <= 179 && lease->role == Role::client &&
                    stock_crate_fixture_enabled() && crossroads_frame_fixture_enabled())
                    result = stock_crate_frame_fixture(native_scene->seat, request->action);
                else if ((((request->action >= 9 && request->action <= 14) || request->action == 187) &&
                    stock_crate_fixture_enabled()) || (request->action == 197 && stock_runtime_crate_fixture_enabled()))
                    result = stock_crate_fixture_run(native_scene->seat, *request, lease->role);
                else
#endif
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
                if (request->action > 4 && request->action < 9 && stock_door_fixture_enabled())
                    result = stock_door_fixture_run(native_scene->seat, *request, lease->role);
                else
#endif
                if (lease->role == Role::client && request->action == 1)
                    result = zone_fixture_inventory(native_scene->seat);
                else if ((lease->role == Role::host && request->action > 1) ||
                         (lease->role == Role::client &&
                           (request->action == dock_wall_guest_attempt || request->action == sweep_projected_exit_wall)))
                    result = zone_fixture_cross(native_scene->seat, *request, lease->role);
            }
        }
        catch (const std::exception& error)
        {
            result = "zone_fixture_exception:";
            result.append(std::string_view{error.what()}.substr(0, 256));
        }
        std::lock_guard lock(zone_fixture_mutex);
        zone_fixture_result = std::move(result);
        zone_fixture_completed = request->serial;
        zone_fixture_busy = false;
    }
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishZoneTravelFixtureSubmitV1(
    const char* token, unsigned action, const char* pawn)
{
    bool action_enabled = (action >= 1 && action <= 4) || action == stock_jump_traits_action;
    action_enabled |= action >= 198 && action <= 200;
    action_enabled |= action >= disable_stock_wall && action <= enable_runtime_exit;
#ifdef SILVERFISH_PRIVATE_STOCK_DOCK_COMBAT
    action_enabled |= action >= 190 && action <= 196 && stock_dock_combat_fixture_enabled();
    action_enabled |= action >= dock_wall_host_retreat && action <= dock_wall_host_cross &&
        stock_dock_combat_fixture_enabled();
#endif
    action_enabled |= action >= 152 && action <= 153 && crossroads_frame_fixture_enabled();
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    action_enabled |= action >= 5 && action <= 8 && stock_door_fixture_enabled();
#endif
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    action_enabled |= ((action >= 9 && action <= 14) || action == 187) && stock_crate_fixture_enabled();
    action_enabled |= action == 197 && stock_runtime_crate_fixture_enabled();
    action_enabled |= action >= 178 && action <= 179 && stock_crate_fixture_enabled() && crossroads_frame_fixture_enabled();
#endif
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    action_enabled |= action >= 15 && action <= 17 && quick_slot_fixture_enabled();
    action_enabled |= action == 22 && stock_reserve_fixture_enabled();
    action_enabled |= (action >= 131 && action <= 132) && stock_reload_fixture_enabled();
    action_enabled |= action == 133 && stock_inventory_read_fixture_enabled();
    action_enabled |= action >= 170 && action <= 173 && stock_stash_fixture_enabled();
    action_enabled |= action == 174 && stock_personal_use_fixture_enabled();
    action_enabled |= action >= 18 && action <= 21 && stock_inventory_fixture_enabled();
    action_enabled |= (action >= 23 && action <= 25) && stock_personal_use_fixture_enabled();
    action_enabled |= (action >= seed_bandage && action <= read_regen) && stock_personal_use_fixture_enabled();
    action_enabled |= action >= 26 && action <= 28 && stock_power_fixture_enabled();
    action_enabled |= action == host_gas_lamp_action && stock_gas_lamp_fixture_enabled();
    action_enabled |= action == remote_avatar_read_action && stock_avatar_fixture_enabled();
    action_enabled |= action == stock_jammer_action && stock_jammer_fixture_enabled();
    action_enabled |= action == stock_discovered_door_action;
    action_enabled |= (action == 29 || action == 34 || action == 35) && stock_primary_fixture_enabled();
    action_enabled |= (action == 30 || action == 31) && stock_personal_use_fixture_enabled();
    action_enabled |= (action == 32 || action == 33) && stock_personal_use_fixture_enabled();
    action_enabled |= fixture_package_class(action) && stock_personal_use_fixture_enabled();
    action_enabled |= (action >= 36 && action <= 43) && stock_weather_fixture_enabled();
    action_enabled |= (action >= 44 && action <= 48) && stock_storm_fixture_enabled();
    action_enabled |= ((action >= 49 && action <= 53) || (action >= 66 && action <= 69) || action == 73 || action == 212) &&
        stock_board_fixture_enabled();
    action_enabled |= ((action >= 70 && action <= 72) || action == 74) && stock_board_turnin_fixture_enabled();
    action_enabled |= (action >= 54 && action <= 56) && stock_cooked_meal_fixture_enabled();
    action_enabled |= ((action >= 57 && action <= 65) || (action >= 120 && action <= 124)) && stock_merchant_fixture_enabled();
    action_enabled |= (action >= 180 && action <= 183) && stock_workbench_fixture_enabled();
    action_enabled |= (action >= 75 && action <= 78) && stock_npc_identity_fixture_enabled();
    action_enabled |= (action >= 79 && action <= 83) && stock_npc_barter_fixture_enabled();
    action_enabled |= ((action >= 84 && action <= 87) ||
        (action >= streamed_rest_first_action && action <= streamed_rest_load_action)) && stock_rest_fixture_enabled();
    action_enabled |= (action >= 88 && action <= 92) && stock_melee_fixture_enabled();
#ifdef SILVERFISH_PRIVATE_STOCK_DIG
    action_enabled |= action >= 233 && action <= 238 && stock_dig_fixture_enabled();
#endif
    action_enabled |= ((action >= 93 && action <= 95) || action == stock_host_prop_impulse_action) &&
        stock_host_prop_fixture_enabled();
    action_enabled |= ((action >= 96 && action <= 100) ||
                       (action >= stock_guest_throw_stage && action <= stock_guest_throw_restore)) &&
                      stock_guest_prop_fixture_enabled(action);
    action_enabled |= (action >= 125 && action <= 129) && stock_ladder_fixture_enabled();
    action_enabled |= ((action >= 101 && action <= 109) || action == 130 || action == 188 ||
        (action >= 175 && action <= 177)) && stock_party_fixture_enabled();
    action_enabled |= (action >= 110 && action <= 113) && stock_placed_pickup_fixture_enabled();
    action_enabled |= (action >= 146 && action <= 151) && stock_lockpick_fixture_enabled();
    action_enabled |= (action >= 143 && action <= 145) && stock_mushroom_fixture_enabled();
    action_enabled |= (action >= 114 && action <= 119) && stock_inventory_drop_fixture_enabled();
    action_enabled |= ((action >= 134 && action <= 136) || (action >= 184 && action <= 186)) &&
        stock_scripted_travel_fixture_enabled();
    action_enabled |= action >= stock_lab_terminal_off && action <= stock_lab_terminal_burst &&
        stock_scripted_travel_fixture_enabled();
#endif
    if (!zone_fixture_enabled() || !action_enabled || (!pause_fixture_enabled() && (action < 152 || action > 153)) ||
        !installed.load(std::memory_order_acquire) || !token ||
        strnlen_s(token, 33) != 32 || !exact_token(std::string_view{token, 32}) || !pawn ||
        strnlen_s(pawn, 513) > 512)
        return 0;
    auto pawn_name = std::string_view{pawn};
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    constexpr std::string_view streamed_approach = "stream-approach|";
    if ((action == 5 || action == 8) && pawn_name.starts_with(streamed_approach) &&
        enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STREAMED_DOOR_PROOF"))
        pawn_name.remove_prefix(streamed_approach.size());
#endif
#if defined(SILVERFISH_PRIVATE_STOCK_DOOR) && defined(SILVERFISH_PRIVATE_STOCK_CRATE)
    constexpr std::string_view placed_stream = "placed-stream|";
    if ((action == 10 || action == 11 || action == 187) && pawn_name.starts_with(placed_stream) &&
        enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF") &&
        enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STREAMED_DOOR_PROOF"))
        pawn_name.remove_prefix(placed_stream.size());
#endif
    if (((action >= 2 && action <= 5) || action == 8 || action == 10 || action == 11 || action == 187 ||
          (action >= 198 && action <= 200) || (action >= dock_wall_host_retreat && action <= dock_wall_host_cross)) &&
        !pawn_name.starts_with("Player_FP_C "))
        return 0;
    std::lock_guard lock(zone_fixture_mutex);
    if (zone_fixture_request || zone_fixture_busy) return 0;
    const auto serial = ++zone_fixture_serial;
    zone_fixture_request.emplace(ZoneFixtureRequest{std::string(token, 32), pawn, action, serial});
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
    if (action == 12 && pawn_name == "input-timing" && crossroads_frame_fixture_enabled())
        zone_fixture_request->crate_submit_us = silverfish::fixture::stock_crate_input_timing::now_us();
#endif
    return serial;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishZoneTravelFixtureCopyV1(
    std::uint64_t serial, char* buffer, std::uint32_t size)
{
    std::lock_guard lock(zone_fixture_mutex);
    if (!serial || zone_fixture_completed != serial || !buffer || zone_fixture_result.size() > size) return 0;
    std::memcpy(buffer, zone_fixture_result.data(), zone_fixture_result.size());
    return static_cast<std::uint32_t>(zone_fixture_result.size());
}
