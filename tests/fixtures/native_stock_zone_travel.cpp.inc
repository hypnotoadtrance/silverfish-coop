// Included in the isolated stock Pause translation unit for the private travel proof.
#include "guest_item.hpp"
#include "session_observation.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>

namespace
{
    namespace session = silverfish::session_observation;
    using FixtureVector = std::array<double, 3>;
    constexpr auto stock_exit_type = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C");
    constexpr auto stock_box_type = STR("/Script/Engine.BoxComponent");
    constexpr auto stock_bag_type = STR("/Game/Classes/Items/Random_GearBag_Starter.Random_GearBag_Starter_C");

    struct ZoneFixtureRequest
    {
        std::string token, pawn;
        unsigned action;
        std::uint64_t serial;
    };

    struct StockOverlap
    {
        std::string_view map;
        const U::TCHAR *actor, *spawn;
    };
    constexpr std::array stock_overlaps{
        StockOverlap{"/Game/Classes/Maps/Maps_OverWorld/Observitory_P", STR("Level_Exit_BP_C_1"),
                     STR("LevelExit_Spawn_BP_C_1")},
        StockOverlap{"/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", STR("Level_Exit_BP_C_2"),
                     STR("LevelExit_Spawn_BP_C_2")},
    };
    std::mutex zone_fixture_mutex;
    std::optional<ZoneFixtureRequest> zone_fixture_request;
    std::uint64_t zone_fixture_serial{}, zone_fixture_completed{};
    bool zone_fixture_busy{};
    std::string zone_fixture_result;

    bool zone_fixture_enabled()
    {
        static const bool permitted = pause_fixture_enabled() &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_ZONE_TRAVEL_PROOF");
        return permitted;
    }

    std::optional<FixtureVector> zone_fixture_vector(U::UObject* component, const U::TCHAR* path)
    {
        auto* function = find<U::UFunction>(path);
        auto* output = function ? U::CastField<U::FStructProperty>(function->GetReturnProperty()) : nullptr;
        if (!live(component) || !output || output->GetOffset_Internal() ||
            output->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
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

    std::string zone_fixture_cross(const Seat& seat, const ZoneFixtureRequest& request)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto map = session::world_package(world);
        const StockOverlap* route{};
        for (const auto& candidate : stock_overlaps)
            if (candidate.map == map) route = &candidate;
        if (!route) return "zone_fixture_wrong_stock_map";
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        const auto roster = session::observe_host_roster(world, map, seat.controller.Get(), local, 1);
        if (!roster.roster || roster.roster->guests.size() != 1) return "zone_fixture_roster_unavailable";
        const auto& peer = roster.roster->guests.front();
        auto* guest = peer.pawn;
        if (!guest || peer.state != session::RosterMemberState::ready || peer.pawn_name != request.pawn ||
            !bool_field(local, STR("Dead"), false) || !bool_field(guest, STR("Dead"), false))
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
        auto* tag = field<U::FStrProperty>(exit, STR("Entrance Tag"));
        auto* marker_tag = field<U::FStrProperty>(marker, STR("EntranceTag"));
        if (!tag || !marker_tag) return "zone_fixture_stock_tag_schema";
        const auto& exit_entrance = tag->GetPropertyValueInContainer(exit);
        const auto& spawn_entrance = marker_tag->GetPropertyValueInContainer(marker);
        if (std::wstring_view{*exit_entrance} != STR("Obsv_Etr")) return "zone_fixture_stock_exit_tag_mismatch";
        if (std::wstring_view{*spawn_entrance} != STR("Obsv_Etr")) return "zone_fixture_stock_spawn_tag_mismatch";
        auto* box = object_field(exit, STR("Box"));
        auto* arrow = object_field(marker, STR("Arrow"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != exit ||
            !live(arrow) || arrow->GetOuterPrivate() != marker || !bool_field(box, STR("bGenerateOverlapEvents"), true))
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
        auto* pawn = request.action == 2 ? guest : local;
        auto original = pawn->K2_GetActorLocation();
        const auto facing = pawn->K2_GetActorRotation();
        if (request.action == 4)
        {
            const auto target = point(std::max(0., depth - 135.), lateral, original.GetZ());
            // Use the same stock teleport as the approach fixture. Its real component
            // overlap calls the normal authored exit guard and publishes the request.
            if (!local->K2_TeleportTo(target, facing) || zone_fixture_overlap(box, local) != true)
                return "zone_fixture_stock_overlap_not_entered";
            force_update(local);
            return "stock_overlap_entered";
        }
        const double preferred = request.action == 2 ? -220. : 0.;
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
#endif

    void zone_fixture_tick()
    {
        if (!zone_fixture_enabled() || !U::IsInGameThreadRaw()) return;
        std::optional<ZoneFixtureRequest> request;
        {
            std::lock_guard lock(zone_fixture_mutex);
            request = std::exchange(zone_fixture_request, std::nullopt);
            if (request) zone_fixture_busy = true;
        }
        if (!request) return;
        std::string result = "zone_fixture_pause_lease_unavailable";
        const auto lease = read_lease();
        if (native_scene && lease && lease->native_scene && lease->token == request->token &&
            native_scene->identity.role == lease->role && native_scene->seat.current(*lease))
        {
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
            if (request->action >= 9 && stock_crate_fixture_enabled())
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
            else if (lease->role == Role::host && request->action > 1)
                result = zone_fixture_cross(native_scene->seat, *request);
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
    bool action_enabled = action >= 1 && action <= 4;
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    action_enabled |= action >= 5 && action <= 8 && stock_door_fixture_enabled();
#endif
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    action_enabled |= action >= 9 && action <= 14 && stock_crate_fixture_enabled();
#endif
    if (!zone_fixture_enabled() || !action_enabled || !installed.load(std::memory_order_acquire) || !token ||
        strnlen_s(token, 33) != 32 || !exact_token(std::string_view{token, 32}) || !pawn ||
        strnlen_s(pawn, 513) > 512 || ((action >= 2 && action <= 5 || action == 8 || action == 10 || action == 11) &&
            !std::string_view{pawn}.starts_with("Player_FP_C ")))
        return 0;
    std::lock_guard lock(zone_fixture_mutex);
    if (zone_fixture_request || zone_fixture_busy) return 0;
    const auto serial = ++zone_fixture_serial;
    zone_fixture_request.emplace(ZoneFixtureRequest{std::string(token, 32), pawn, action, serial});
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
