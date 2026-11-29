// Included in the isolated stock Pause translation unit for the private travel proof.
#include "guest_item.hpp"
#include "guest_primary_input.hpp"
#include "stock_power.hpp"
#include "host_guest_save.hpp"
#include "inventory_view.hpp"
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
namespace silverfish::stock_power_fixture
{
    std::string discover_tv(const native_stock_power::Seat&);
    std::string press(const native_stock_power::Seat&, std::string_view);
    std::string read(const native_stock_power::Seat&, std::string_view);
}
namespace silverfish::stock_door_fixture
{
    std::string_view select_stock_sidearm(RC::Unreal::UObject*);
    std::string_view press_stock_inventory_tab(RC::Unreal::UObject*);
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
    bool stock_inventory_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_PROOF");
    }

    std::string stock_sidearm_drag(const Seat& seat, U::UObject* screen, std::string_view identity)
    {
        using Guid = std::array<std::uint32_t, 4>;
        if (identity.size() != 32 || !std::ranges::all_of(identity, [](char value) {
                return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'F');
            })) return "stock_inventory_move_invalid_guid";
        Guid wanted{};
        for (std::size_t i = 0; i < wanted.size(); ++i)
        {
            const auto* digits = identity.data() + 8 * i;
            const auto [last, error] = std::from_chars(digits, digits + 8, wanted[i], 16);
            if (error != std::errc{} || last != digits + 8) return "stock_inventory_move_invalid_guid";
        }
        if (wanted == Guid{}) return "stock_inventory_move_invalid_guid";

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
        const auto locate = [&]() -> std::optional<Location> {
            if (!current()) return {};
            U::FScriptArrayHelper bag(pack_property, pack_property->ContainerPtrToValuePtr<void>(save));
            U::FScriptArrayHelper equipment(slots_property, slots_property->ContainerPtrToValuePtr<void>(save));
            if (bag.Num() < 0 || bag.Num() > 4096 || equipment.Num() < 8 || equipment.Num() > 64) return {};
            const auto* sidearm_row = equipment.GetRawPtr(sidearm);
            const bool in_sidearm = guid(sidearm_row) == wanted;
            if (!in_sidearm && (type(sidearm_row) || guid(sidearm_row) != Guid{})) return {};
            const void* found = in_sidearm ? sidearm_row : nullptr;
            for (int index = 0; index < equipment.Num(); ++index)
                if (index != sidearm && guid(equipment.GetRawPtr(index)) == wanted) return {};
            for (int index = 0; index < bag.Num(); ++index)
            {
                const auto* row = bag.GetRawPtr(index);
                if (guid(row) != wanted) continue;
                if (found) return {};
                found = row;
            }
            auto* row_type = found ? type(found) : nullptr;
            if (!live(row_type)) return {};
            return Location{row_type, item_ammo->GetPropertyValueInContainer(found), in_sidearm};
        };
        const auto before = locate();
        if (!before) return "stock_inventory_move_exact_item_missing";

        const auto matches_card = [&](U::UObject* card, U::UObject* panel) {
            if (!exact(card, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C")) ||
                object_field(card, STR("InventoryWidget")) != panel || object_field(card, STR("ItemManager")) != manager)
                return false;
            auto* card_item = field<U::FStructProperty>(card, STR("Item"));
            if (!card_item || card_item->GetStruct().Get() != item) return false;
            const auto* value = card_item->ContainerPtrToValuePtr<void>(card);
            return guid(value) == wanted && type(value) == before->item_class;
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
                if (!matches_card(candidate, origin)) continue;
                if (card) return "stock_inventory_move_duplicate_card";
                card = candidate;
            }
        }
        if (!matches_card(card, origin)) return "stock_inventory_move_exact_card_missing";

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
                guid(held->ContainerPtrToValuePtr<void>(manager)) == wanted;
        };
        if (!on_cursor())
        {
            if (current() && bool_field(manager, STR("HoldingItem"), false)) manager->ProcessEvent(cancel, nullptr);
            return "stock_inventory_move_exact_cursor_unavailable";
        }
        InsertArgs put{target, before->in_sidearm ? -1 : sidearm};
        manager->ProcessEvent(insert, &put);
        if (on_cursor())
        {
            InsertArgs restore{origin, before->in_sidearm ? sidearm : -1};
            manager->ProcessEvent(insert, &restore);
            return "stock_inventory_move_destination_declined";
        }
        const auto after = locate();
        if (!after || !bool_field(manager, STR("HoldingItem"), false) || after->in_sidearm == before->in_sidearm ||
            after->item_class != before->item_class || after->rounds != before->rounds)
            return "stock_inventory_move_readback_unverified";
        return std::format("stock-inventory-move\t{}\t{}\t{}",
            after->in_sidearm ? "sidearm" : "backpack", identity, after->rounds);
    }

    constexpr auto fixture_food_class = STR("/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches_C");
    constexpr auto fixture_blueprint_class = STR(
        "/Game/Classes/Items/Books_Items/BluePrint_HomeBrewMed.BluePrint_HomeBrewMed_C");
    constexpr auto fixture_kit_class = STR("/Game/Classes/Items/AmmoKit_9mm.AmmoKit_9mm_C");

    bool stock_personal_use_fixture_enabled()
    {
        return stock_inventory_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_PERSONAL_USE_PROOF");
    }

    std::string stock_context_use(const Seat& seat, U::UObject* screen, std::string_view identity, unsigned action)
    {
        using Guid = std::array<std::uint32_t, 4>;
        const bool blueprint = action == 31, kit = action == 33;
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
        auto* type = find<U::UClass>(kit ? fixture_kit_class : blueprint ? fixture_blueprint_class : fixture_food_class);
        auto* item = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct"));
        auto* item_guid = field<U::FStructProperty>(item, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* item_class = field<U::FClassProperty>(item, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* food = field<U::FDoubleProperty>(save, STR("PlayerFood"));
        auto* pack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = pack ? U::CastField<U::FStructProperty>(pack->GetInner()) : nullptr;
        if (!type || !item_guid || item_guid->GetSize() != sizeof(Guid) || !item_class || !food ||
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
        U::UObject* card{};
        ObjectArray cards(backpack, STR("Cards"));
        if (count() != 1 || cards.size() < 1 || cards.size() > 4096) return "stock_personal_use_card_unavailable";
        for (int i = 0; i < cards.size(); ++i)
        {
            auto* candidate = cards.at(i);
            if (!exact(candidate, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C")) ||
                object_field(candidate, STR("InventoryWidget")) != backpack ||
                object_field(candidate, STR("ItemManager")) != manager) continue;
            auto* value = field<U::FStructProperty>(candidate, STR("Item"));
            if (!value || value->GetStruct().Get() != item || !matches(value->ContainerPtrToValuePtr<void>(candidate)))
                continue;
            if (card) return "stock_personal_use_card_unavailable";
            card = candidate;
        }
        const auto script = [manager](const U::TCHAR* name, int parameters, int size) -> U::UFunction* {
            auto* function = manager->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
            return function && function->GetOuterPrivate() == manager->GetClassPrivate() &&
                function->GetNumParms() == parameters && function->GetParmsSize() == size &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
                ? function : nullptr;
        };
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
        const auto before = food->GetPropertyValueInContainer(save);
        if (blueprint || kit)
        {
            auto* read = menu->GetFunctionByNameInChain(U::FName{
                STR("BndEvt__ItemContextMenu_Button_Use_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"), U::FNAME_Find});
            if (!read || read->GetOuterPrivate() != menu->GetClassPrivate() || read->GetNumParms() || read->GetParmsSize())
                return "stock_blueprint_read_button_unavailable";
            menu->ProcessEvent(read, nullptr);
        }
        else manager->ProcessEvent(use, nullptr);
        // The stock action may close its menus before the invocation returns.
        if (!same_owner()) return "stock_personal_use_owner_changed";
        if (kit) return std::format("stock-ammo-kit-use\t{}", identity);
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
        return std::format("stock-personal-use\t{}\t{:.6f}\t{:.6f}\t{}", identity, before,
            food->GetPropertyValueInContainer(save), count());
    }

    std::string stock_inventory_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        if (role != Role::client ||
            (request.action != 21 && request.action != 24 && request.action != 31 && request.action != 33 &&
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
        if (request.action == 21 || request.action == 24 || request.action == 31 || request.action == 33)
        {
            if (!inventory) return "stock_inventory_fixture_menu_unqualified";
            return request.action == 21 ? stock_sidearm_drag(seat, inventory->screen, request.pawn)
                : stock_context_use(seat, inventory->screen, request.pawn, request.action);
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
        if (request.action == 22 || request.action == 23 || request.action == 30 || request.action == 32)
        {
            const bool meal = request.action == 23;
            const bool blueprint = request.action == 30;
            const bool kit = request.action == 32;
            const int units = meal || blueprint || kit ? 1 : 9;
            auto* pack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
            const auto round_path = kit ? fixture_kit_class : blueprint ? fixture_blueprint_class :
                meal ? fixture_food_class : STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C");
            auto* round = load_fixture_item_class(round_path, kit ?
                STR("/Game/Classes/Items/AmmoKit_9mm.AmmoKit_9mm") : blueprint ?
                STR("/Game/Classes/Items/Books_Items/BluePrint_HomeBrewMed.BluePrint_HomeBrewMed") : meal ?
                STR("/Game/Classes/Items/Item_CannedPeaches.Item_CannedPeaches") :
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
            if (!meal && !blueprint && !kit &&
                (!bool_field(defaults, STR("Stacks"), true) || count->GetPropertyValueInContainer(defaults) != units))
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
                (!meal && !blueprint && !kit && ammo->GetPropertyValueInContainer(staged.get()) != units))
                return "stock_reload_fixture_ammo_conversion_unavailable";
            std::memcpy(guid->ContainerPtrToValuePtr<void>(staged.get()), wanted.data(), sizeof(wanted));
            if (!blueprint && !kit) ammo->SetPropertyValueInContainer(staged.get(), units);
            value->SetPropertyValueInContainer(staged.get(), units * reserve_value);
            weight->SetPropertyValueInContainer(staged.get(), units * reserve_weight);
            auto* food = meal ? field<U::FDoubleProperty>(save, STR("PlayerFood")) : nullptr;
            if (meal && !food) return "stock_personal_use_fixture_food_schema_unavailable";
            // The stock reload uses the first matching stack. Other crate loot stays in the backpack.
            rows.InsertValues(0);
            row->CopyCompleteValue(rows.GetRawPtr(0), staged.get());
            if (!row->Identical(rows.GetRawPtr(0), staged.get())) return "stock_reload_fixture_ammo_readback_failed";
            if (food) food->SetPropertyValueInContainer(save, 60.0);
            if (blueprint) return "stock_blueprint_read_seeded";
            if (kit) return "stock_ammo_kit_seeded";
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

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE) || defined(SILVERFISH_PRIVATE_STOCK_DOOR)
    bool stock_power_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF");
    }

    std::string stock_power_fixture_run(const Seat& seat, const ZoneFixtureRequest& request)
    {
        namespace power = silverfish::stock_power_fixture;
        auto* pawn = seat.pawn.Get();
        const silverfish::native_stock_power::Seat live_seat{static_cast<U::UWorld*>(seat.world.Get()),
            seat.driver.Get(), seat.connection.Get(), seat.controller.Get(), pawn, object_field(pawn, STR("Save"))};
        if (request.action == 26) return power::discover_tv(live_seat);
        if (request.action == 27) return power::press(live_seat, request.pawn);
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
            if (request->action >= 26 && request->action <= 28 && stock_power_fixture_enabled())
                result = stock_power_fixture_run(native_scene->seat, *request);
            else if ((request->action == 29 || request->action == 34) && stock_primary_fixture_enabled() &&
                lease->role == Role::client)
                result = stock_primary_fixture_run(native_scene->seat, *request);
            else if (request->action == 35 && stock_primary_fixture_enabled() && lease->role == Role::host)
                result = stock_primary_fixture_target_state(native_scene->seat);
            else if ((request->action >= 18 && request->action <= 21 && stock_inventory_fixture_enabled()) ||
                ((request->action == 24 || request->action == 31 || request->action == 33) &&
                    stock_personal_use_fixture_enabled()))
                result = stock_inventory_fixture_run(native_scene->seat, *request, lease->role);
            else if ((request->action >= 15 && request->action <= 17 && quick_slot_fixture_enabled()) ||
                     (request->action == 22 && stock_reload_fixture_enabled()) ||
                     ((request->action == 23 || request->action == 30 || request->action == 32 ||
                        (request->action == 25 && lease->role == Role::host)) &&
                      stock_personal_use_fixture_enabled()))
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
    action_enabled |= action == 22 && stock_reload_fixture_enabled();
    action_enabled |= action >= 18 && action <= 21 && stock_inventory_fixture_enabled();
    action_enabled |= (action >= 23 && action <= 25) && stock_personal_use_fixture_enabled();
    action_enabled |= (action >= 26 && action <= 28) && stock_power_fixture_enabled();
    action_enabled |= (action == 29 || action == 34 || action == 35) && stock_primary_fixture_enabled();
    action_enabled |= (action == 30 || action == 31) && stock_personal_use_fixture_enabled();
    action_enabled |= (action == 32 || action == 33) && stock_personal_use_fixture_enabled();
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
