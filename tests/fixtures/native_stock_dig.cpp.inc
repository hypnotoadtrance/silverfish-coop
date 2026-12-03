// Included after the private crate and melee fixtures.
#ifdef SILVERFISH_PRIVATE_STOCK_DIG
namespace
{
    constexpr auto dig_fixture_class = STR("/Game/Classes/Equipment/MeleeWep_Spade.MeleeWep_Spade_C");
    constexpr auto dig_fixture_asset = STR("/Game/Classes/Equipment/MeleeWep_Spade.MeleeWep_Spade");
    constexpr auto dig_fixture_hole = STR("/Game/Assets/StaticMeshes/Mesh_Misc/DigHole_BP.DigHole_BP_C");
    constexpr std::string_view dig_fixture_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
    constexpr std::string_view dig_fixture_id = "EBD502C901224172B283C30AF740991D";
    constexpr MeleeGuid dig_fixture_guid{0xebd502c9, 0x01224172, 0xb283c30a, 0xf740991d};
    // The ordinary hole is outside the authored buried package's trigger radius.
    constexpr FixtureVector dig_fixture_site{2265.2143, 5811.3060, 339.1511};

    constexpr FixtureVector farmhouse_site{1665.2143, 5811.3060, 339.1511};
    constexpr auto farmhouse_source = STR("/Game/Classes/Maps/Maps_OverWorld/"
        "CrossRoads_P.CrossRoads_P:PersistentLevel.BurriedItem_BP_C_1");
    constexpr auto farmhouse_class = STR("/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C");

    bool stock_dig_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DIG_PROOF");
    }

    struct DigFixtureSeat
    {
        U::FWeakObjectPtr world, pawn, save;
        U::FVector origin{}, host_origin{};
        U::FRotator facing{}, host_facing{};
        FixtureVector control{};
        melee_fixture::StockCameraPose camera_pose;
        std::string previous;
        int slot{-1};
        bool aimed{}, moved{}, farmhouse{};
    };
    DigFixtureSeat dig_witness;

    std::string stock_dig_holes(U::UWorld* world, bool host)
    {
        const auto* type = find<U::UClass>(dig_fixture_hole);
        unsigned shared{}, preview{};
        std::string poses;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (!type || !live(candidate) || candidate->GetClassPrivate() != type ||
                candidate->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject)) ||
                bool_field(candidate, STR("bActorIsBeingDestroyed"), true)) return RC::LoopAction::Continue;
            auto* hole = static_cast<U::AActor*>(candidate);
            if (hole->GetWorld() != world) return RC::LoopAction::Continue;
            const auto point = hole->K2_GetActorLocation();
            if (std::hypot(point.X() - dig_fixture_site[0], point.Y() - dig_fixture_site[1]) > 60.)
                return RC::LoopAction::Continue;
            if (stock_actor(hole, world, host ? 3 : 1))
            {
                ++shared;
                if (shared == 1) poses = std::format("\t{:.4f}\t{:.4f}\t{:.4f}", point.X(), point.Y(), point.Z());
            }
            else if (!host && stock_actor(hole, world, 3)) ++preview;
            return RC::LoopAction::Continue;
        });
        return std::format("stock-dig-holes\t{}\t{}{}", shared, preview, poses);
    }

    std::string stock_farmhouse_products(U::UWorld* world, bool host)
    {
        const auto* type = find<U::UClass>(farmhouse_class);
        unsigned products{};
        std::string actor;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (!type || !live(candidate) || candidate->GetClassPrivate() != type ||
                candidate->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject)) ||
                !bool_field(candidate, STR("bHidden"), false) ||
                !bool_field(candidate, STR("bActorIsBeingDestroyed"), false)) return RC::LoopAction::Continue;
            auto* item = static_cast<U::AActor*>(candidate);
            if (item->GetWorld() != world || !item->GetActorEnableCollision()) return RC::LoopAction::Continue;
            const auto point = item->K2_GetActorLocation();
            if (std::hypot(point.X() - farmhouse_site[0], point.Y() - farmhouse_site[1]) > 180.)
                return RC::LoopAction::Continue;
            ++products;
            if (products == 1) actor = RC::to_utf8_string(item->GetFullName());
            return RC::LoopAction::Continue;
        });
        const bool source = host && stock_actor(find<U::AActor>(farmhouse_source), world, 3);
        return std::format("stock-farmhouse-products\t{}\t{}\t{}", products, source ? 1 : 0, actor);
    }

    bool move_stock_digger(U::AActor* pawn, U::AActor* other, const FixtureVector& site, double offset)
    {
        CrateFixtureFloor ground;
        auto* capsule = object_field(pawn, STR("CapsuleComponent"));
        auto* half = find<U::UFunction>(STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"));
        auto* result = half ? U::CastField<U::FFloatProperty>(half->GetReturnProperty()) : nullptr;
        if (!ground.qualified() || !live(capsule) || !result || half->GetNumParms() != 1 ||
            half->GetParmsSize() != sizeof(float) || result->GetOffset_Internal() != 0) return false;
        float height{};
        capsule->ProcessEvent(half, &height);
        if (!std::isfinite(height) || height < 20.f || height > 150.f) return false;
        const auto x = site[0] + offset, y = site[1];
        const auto base = site[2];
        const auto floor = ground.ground(pawn, other, object_field(pawn, STR("EquipedItem")), x, y, base + 230., base - 400.);
        if (!floor || !pawn->K2_TeleportTo(U::FVector{x, y, *floor + height + 2.}, pawn->K2_GetActorRotation())) return false;
        melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
        return true;
    }

    std::string stock_dig_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        const bool host = role == Role::host;
        if (session::world_package(world) != dig_fixture_map || !stock_actor(local, world, host ? 3 : 2) ||
            !exact(canonical, melee_fixture_save) || object_field(local, STR("Save")) != canonical ||
            !bool_field(local, STR("Dead"), false) || ObjectArray(controller, STR("MenuStack")).size() != 0)
            return "stock_dig_fixture_scope_unavailable";
        std::string_view owner = request.pawn;
        constexpr std::string_view farmhouse_prefix = "farmhouse|";
        const bool farmhouse = owner.starts_with(farmhouse_prefix);
        if (farmhouse) owner.remove_prefix(farmhouse_prefix.size());
        const auto& site = farmhouse ? farmhouse_site : dig_fixture_site;
        const double guest_offset = farmhouse ? 75. : -35.;
        if (request.action == 235) return farmhouse ? stock_farmhouse_products(world, host) : stock_dig_holes(world, host);
        if (request.action == 238)
        {
            if (host || !farmhouse) return "stock_farmhouse_fixture_guest_required";
            auto* item = stock_drop_actor(world, owner);
            auto* box = object_field(item, STR("Box"));
            if (!exact(item, farmhouse_class) || !silverfish::native_guest_drop_projection::owns_actor(item) ||
                !live(box) || box->GetOuterPrivate() != item) return "stock-farmhouse-waiting-for-projection";
            return stock_pickup_press(seat, item, box, "SILVERFISH_COOP_NATIVE_STOCK_DIG_PROOF");
        }
        auto* pawn = local;
        auto* save = canonical;
        if (host)
        {
            const auto split = owner.find('|');
            const auto following = split == owner.npos ? owner.npos : owner.find('|', split + 1);
            if (following == owner.npos || owner.find('|', following + 1) != owner.npos)
                return "stock_dig_fixture_owner_unavailable";
            const auto roster = session::observe_host_roster(world, dig_fixture_map, controller, local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "stock_dig_fixture_roster_unavailable";
            const auto& peer = roster.roster->guests.front();
            const auto name = owner.substr(following + 1);
            pawn = peer.pawn;
            save = silverfish::native_host_guest_save::find_live(*roster.roster, canonical,
                owner.substr(0, split), owner.substr(split + 1, following - split - 1), name);
            if (peer.pawn_name != name || peer.state != session::RosterMemberState::ready ||
                !stock_actor(pawn, world, 3) || !exact(save, melee_fixture_save) || save == canonical ||
                object_field(pawn, STR("Save")) != save || !bool_field(pawn, STR("Dead"), false))
                return "stock_dig_fixture_detached_save_unavailable";
        }
        else if (role != Role::client || owner != "local" || !melee_items::inventory_bootstrap_ready(save))
            return "stock_dig_fixture_guest_unavailable";

        auto& witness = dig_witness;
        const bool staged = witness.world.Get() == world && witness.pawn.Get() == pawn &&
            witness.save.Get() == save && witness.farmhouse == farmhouse;
        auto* type = request.action == 233 ? load_fixture_item_class(dig_fixture_class, dig_fixture_asset)
                                          : find<U::UClass>(dig_fixture_class);
        MeleeFixtureSlots layout{save};
        if (!layout.qualified() || !live(type) || type->GetPathName() != dig_fixture_class)
            return "stock_dig_fixture_spade_schema_unavailable";
        U::FScriptArrayHelper slots(layout.equipment, layout.equipment->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64) return "stock_dig_fixture_slots_unavailable";
        auto* row = slots.GetRawPtr(melee_fixture_slot);
        auto* held = object_field(pawn, STR("EquipedItem"));
        const auto selection = layout.selected->GetPropertyValueInContainer(save);
        const bool exact_row = layout.type(row) == type && layout.guid(row) == dig_fixture_guid;
        const auto held_guid = live(held) ? melee_items::local_equipped_identity(pawn, held) : std::string{};
        const bool selected = exact_row && selection == melee_fixture_slot &&
            exact(held, dig_fixture_class) && held_guid == dig_fixture_id;
        if (request.action == 233)
        {
            if (!staged)
            {
                if (witness.world.Get() || selection <= melee_fixture_slot || selection >= 8 ||
                    held_guid.empty() || !layout.seed(pawn, save, type, slots, dig_fixture_guid))
                    return "stock_dig_fixture_seed_unavailable";
                witness = {world, pawn, save, pawn->K2_GetActorLocation(), local->K2_GetActorLocation(),
                    pawn->K2_GetActorRotation(), local->K2_GetActorRotation(), {}, {}, held_guid, selection,
                    false, false, farmhouse};
            }
            if (host && !witness.moved)
            {
                if (!move_stock_digger(local, pawn, site, farmhouse ? -190. : 220.)) return "stock_dig_fixture_host_approach_unavailable";
                if (!move_stock_digger(pawn, local, site, guest_offset))
                {
                    local->K2_TeleportTo(witness.host_origin, witness.host_facing);
                    return "stock_dig_fixture_guest_approach_unavailable";
                }
                witness.moved = true;
            }
            if (!host && !selected)
            {
                if (!stock_melee_select(pawn, melee_fixture_slot)) return "stock_dig_fixture_stock_selection_unavailable";
                return "stock-dig-waiting-for-spade";
            }
            return std::format("stock-dig-staged\t{}", dig_fixture_id);
        }
        if (!staged || !exact_row) return "stock_dig_fixture_seed_changed";
        if (request.action == 234) return selected ? "stock-dig-held" : "stock-dig-waiting-for-spade";
        if (request.action == 237)
        {
            if (witness.aimed)
            {
                if (!stock_melee_control(controller, witness.control) ||
                    !melee_fixture::restore_stock_camera_pose(object_field(pawn, STR("Camera")), witness.camera_pose))
                    return "stock_dig_fixture_restore_aim_failed";
                witness.aimed = false;
            }
            if (selection != witness.slot || held_guid != witness.previous)
            {
                if (!host && selected && !stock_melee_select(pawn, witness.slot))
                    return "stock_dig_fixture_restore_selection_failed";
                return "stock-dig-waiting-for-original-item";
            }
            const auto destroy = [layout](void* value) { layout.row->DestroyAndFreeValue(value); };
            std::unique_ptr<void, decltype(destroy)> empty{layout.row->AllocateAndInitializeValue(), destroy};
            if (!empty) return "stock_dig_fixture_empty_row_unavailable";
            layout.row->CopyCompleteValue(row, empty.get());
            if (!layout.row->Identical(row, empty.get())) return "stock_dig_fixture_restore_slot_failed";
            if (witness.moved &&
                (!pawn->K2_TeleportTo(witness.origin, witness.facing) ||
                 !local->K2_TeleportTo(witness.host_origin, witness.host_facing)))
                return "stock_dig_fixture_restore_position_failed";
            if (witness.moved)
            {
                melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
                melee_calls::invoke_empty(local, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
            witness = {};
            return "stock-dig-restored";
        }
        if (request.action != 236 || host || !selected || witness.aimed) return "stock_dig_fixture_input_unavailable";
        const auto position = pawn->K2_GetActorLocation();
        if (std::hypot(position.X() - site[0] - guest_offset, position.Y() - site[1]) > 22.)
            return "stock-dig-waiting-for-position";
        auto* camera = object_field(pawn, STR("Camera"));
        const auto eye = zone_fixture_vector(camera, melee_fixture_location);
        const auto control = stock_melee_control_rotation(controller);
        CrateFixtureFloor ground;
        const auto base = site[2];
        const auto floor = ground.qualified() ? ground.ground(pawn, nullptr, held, site[0], site[1],
            base + 230., base - 400.) : std::nullopt;
        if (!eye || !control || !floor) return "stock_dig_fixture_aim_geometry_unavailable";
        const auto x = site[0] - (*eye)[0], y = site[1] - (*eye)[1], z = *floor - (*eye)[2];
        const auto horizontal = std::hypot(x, y);
        if (std::hypot(horizontal, z) > 260. || z >= -25.) return "stock_dig_fixture_out_of_range";
        constexpr auto degrees = 180. / std::numbers::pi;
        const FixtureVector rotation{std::atan2(z, horizontal) * degrees, std::atan2(y, x) * degrees, 0.};
        if (!stock_melee_control(controller, rotation)) return "stock_dig_fixture_control_unavailable";
        if (!melee_fixture::apply_stock_camera_pose(camera, controller,
                melee_fixture::StockCameraPose{rotation, {}}, witness.camera_pose))
        {
            stock_melee_control(controller, *control);
            return "stock_dig_fixture_camera_unavailable";
        }
        witness.control = *control;
        witness.aimed = true;
        namespace primary = silverfish::native_guest_primary_input;
        if (!primary::dispatch_crossroads_spade_fixture(pawn, held, true) ||
            !primary::dispatch_crossroads_spade_fixture(pawn, held, false))
            return "stock_dig_fixture_stock_input_unavailable";
        return "stock-dig-pressed";
    }
}
#endif
