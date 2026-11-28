// Included only by the private two-seat verification package.
#include "shared_loot.hpp"
#include "guest_drop_projection.hpp"

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
}

namespace
{
    constexpr std::string_view stock_crate_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_crate_flag = "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF";

    bool stock_crate_fixture_enabled()
    {
        static const bool allowed = enabled(L"SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF");
        return allowed;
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

    std::string stock_crate_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        if (session::world_package(world) != stock_crate_map || !bool_field(pawn, STR("Dead"), false))
            return "crate_fixture_wrong_stock_world";
        if (role == Role::client && request.action == 13) return stock_crate_pickup(seat, request.pawn);
        if (role == Role::client && request.action == 14) return stock_crate_inventory(seat, request.pawn);
        const auto path = world->GetPathName() + STR(":PersistentLevel.LootCrate_Small_BP_C_1");
        auto* crate = find<U::UObject>(path.c_str());
        if (!live(crate) || silverfish::shared_loot::authored_crate_world(crate) != world ||
            !silverfish::shared_loot::authored_profile(crate) ||
            crate->GetPathName() != path || !crate->HasAnyFlags(U::RF_WasLoaded))
            return "crate_fixture_stock_actor_unavailable";
        if (request.action == 9)
        {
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
            return std::string(silverfish::stock_door_fixture::press(pawn, box, *point, stock_crate_flag));
        if (role != Role::host || (request.action != 10 && request.action != 11))
            return "crate_fixture_wrong_role";
        const auto roster = session::observe_host_roster(world, stock_crate_map, seat.controller.Get(), pawn, 1);
        if (!roster.roster || roster.roster->guests.size() != 1) return "crate_fixture_roster_unavailable";
        const auto& peer = roster.roster->guests.front();
        auto* guest = peer.pawn;
        if (!guest || peer.state != session::RosterMemberState::ready || peer.pawn_name != request.pawn ||
            !bool_field(guest, STR("Dead"), false)) return "crate_fixture_guest_not_exact";
        const auto forward = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:GetForwardVector"));
        if (!forward || std::abs((*forward)[2]) > .35) return "crate_fixture_stock_box_axes_unavailable";
        const double distance = request.action == 10 ? 120. : -120.;
        const U::FVector where{(*point)[0] + distance * (*forward)[0], (*point)[1] + distance * (*forward)[1],
                              (*point)[2] + 45.};
        if (!guest->K2_TeleportTo(where, guest->K2_GetActorRotation())) return "crate_fixture_stock_teleport_failed";
        auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
        if (update && update->GetNumParms() == 0 && update->GetParmsSize() == 0 &&
            update->HasAnyFunctionFlags(U::FUNC_Native)) guest->ProcessEvent(update, nullptr);
        return "stock_crate_approach_positioned";
    }
}
