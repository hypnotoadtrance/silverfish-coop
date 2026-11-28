// Included in the isolated stock Pause translation unit for the private travel proof.
#include "guest_item.hpp"
#include "host_guest_save.hpp"
#include "loot_escrow.hpp"
#include "session_observation.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
namespace silverfish::stock_door_fixture
{
    std::string_view select_stock_sidearm(RC::Unreal::UObject*);
}
#endif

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

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    constexpr auto quick_slot_pistol = STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C");

    bool quick_slot_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_QUICK_SLOT_PROOF");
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
        auto* pistol = find<U::UClass>(quick_slot_pistol);
        if (!pistol && request.action == 15)
        {
            const auto registry = U::UAssetRegistryHelpers::GetAssetRegistry();
            auto* object = registry.ObjectPointer;
            if (!object || object->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
                return "quick_slot_fixture_stock_asset_registry_unavailable";
            auto asset = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{
                STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol"), U::FNAME_Add});
            if (!asset.PackageName().IsNone()) U::UAssetRegistryHelpers::GetAsset(asset);
            pistol = find<U::UClass>(quick_slot_pistol);
        }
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
        if (item_type(slot) != pistol || identity_of(slot) != wanted || ammo->GetPropertyValueInContainer(slot) != 7)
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
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
            if (request->action >= 15 && request->action <= 17 && quick_slot_fixture_enabled())
                result = quick_slot_fixture_run(native_scene->seat, *request, lease->role);
            else
#endif
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
            if (request->action >= 9 && request->action <= 14 && stock_crate_fixture_enabled())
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
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    action_enabled |= action >= 15 && action <= 17 && quick_slot_fixture_enabled();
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
