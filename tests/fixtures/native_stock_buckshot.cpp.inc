// Included only in the isolated stock zone verification translation unit.
namespace
{
    constexpr auto stock_buckshot_weapon = STR("/Game/Classes/Weapons/Wep_ShotGun_SemiAuto.Wep_ShotGun_SemiAuto_C");
    constexpr auto stock_buckshot_pellet = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/"
        "Projectile_ShotGun_Pellet.Projectile_ShotGun_Pellet_C");
    constexpr auto stock_hyperball_weapon = STR("/Game/Classes/Weapons/Wep_ShotGun_Cult.Wep_ShotGun_Cult_C");
    constexpr auto stock_hyperball_pellet = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/"
        "Projectile_SG_HyperBall.Projectile_SG_HyperBall_C");
    constexpr int stock_buckshot_slot = 0, stock_buckshot_sidearm = 1, stock_buckshot_shells = 2;

    struct StockBuckshotLoadout
    {
        U::FWeakObjectPtr world, pawn, save;
        MerchantGuid guid{}, sidearm{};
        bool hyperball{};
    } stock_buckshot_loadout;

    StockIdentityWitness stock_hyperball_target;

    U::AActor* bound_hyperball_target(U::UWorld* world, Role role)
    {
        const auto& witness = stock_hyperball_target;
        auto* actor = U::Cast<U::AActor>(witness.actor.Get());
        const auto number = stock_identity_number(witness.key);
        if (witness.world.Get() != world || !number || witness.retirement_requested ||
            !stock_identity_actor(actor, world, role == Role::host ? 3 : 1)) return nullptr;
        return npc_identity::resolve_resident_npc(world, witness.key) == actor ||
            npc_identity::resolve_resident_corpse(world, number) == actor ? actor : nullptr;
    }

    std::string hyperball_target_fixture(const Seat& seat, U::UWorld* world, Role role,
        U::AActor* original, std::string_view action, std::string_view key)
    {
        auto& witness = stock_hyperball_target;
        if (witness.world.Get() != world)
        {
            witness = {};
            witness.world = world;
        }
        const bool host = role == Role::host;
        auto* actor = U::Cast<U::AActor>(witness.actor.Get());
        if (action == "target-retire" && host && key.empty())
        {
            if (!witness.spawned) return "stock-hyperball-target-retired";
            if (!witness.retirement_requested)
            {
                if (actor == original || !stock_identity_actor(actor, world, 3) ||
                    (!witness.key.empty() && bound_hyperball_target(world, role) != actor))
                    return "stock_hyperball_target_retirement_scope";
                witness.retirement_requested = true;
                actor->K2_DestroyActor();
            }
        }
        else if (action == "target-observe-retired" && !host && !key.empty() && witness.key == key)
        {
            witness.retirement_requested = true;
        }
        else if (action == "target-ready" && host && key.empty() && !witness.retirement_requested)
        {
            if (!witness.spawned) return stock_identity_spawn(seat, world, witness);
        }
        else if (action == "target-observe" && !host && !key.empty() && !witness.retirement_requested)
        {
            if (!stock_identity_number(key) || key == stock_identity_witness.key ||
                (!witness.key.empty() && witness.key != key))
                return "stock_hyperball_target_identity_changed";
            actor = npc_identity::resolve_resident_npc(world, key);
            if (!actor) return "stock_hyperball_target_waiting_replica";
            if (witness.actor.Get() && witness.actor.Get() != actor) return "stock_hyperball_target_identity_changed";
        }
        else return "stock_hyperball_target_wrong_action";

        if (witness.retirement_requested)
        {
            const auto number = stock_identity_number(witness.key);
            const auto marker = number ? stock_identity_markers(world, number) : std::optional<StockIdentityMarkers>{};
            if ((number && (!marker || marker->count || npc_identity::resolve_resident_npc(world, witness.key) ||
                           npc_identity::resolve_resident_corpse(world, number))) ||
                stock_identity_actor(U::Cast<U::AActor>(witness.actor.Get()), world, host ? 3 : 1))
                return "stock_hyperball_target_waiting_retirement";
            return "stock-hyperball-target-retired";
        }

        if (actor == original || !stock_identity_actor(actor, world, host ? 3 : 1))
            return "stock_hyperball_target_actor_unavailable";
        const auto resolved_key = npc_identity::resident_npc_key(world, actor);
        const auto number = stock_identity_number(resolved_key);
        if (!number) return "stock_hyperball_target_waiting_marker";
        const auto marker = stock_identity_markers(world, number);
        if (!marker || !marker->count) return "stock_hyperball_target_waiting_marker";
        if (resolved_key == stock_identity_witness.key || (!key.empty() && resolved_key != key) ||
            (!witness.key.empty() && witness.key != resolved_key) ||
            marker->count != 1 || !stock_actor(marker->actor, world, host ? 3 : 1) ||
            object_field(marker->actor, STR("Owner")) != actor ||
            npc_identity::resolve_resident_npc(world, resolved_key) != actor)
            return "stock_hyperball_target_identity_changed";
        auto* health = field<U::FDoubleProperty>(actor, STR("Health"));
        auto* alive = field<U::FBoolProperty>(actor, STR("Alive"));
        if (!health || !alive) return "stock_hyperball_target_health_schema";
        const double hp = health->GetPropertyValueInContainer(actor);
        if (!std::isfinite(hp) || hp < 0.)
            return std::format("stock_hyperball_target_invalid_health\t{:.8f}", hp);
        if (!alive->GetPropertyValueInContainer(actor))
            return std::format("stock_hyperball_target_not_alive\t{:.8f}", hp);
        witness.actor = actor;
        witness.key = resolved_key;
        witness.spawned = true;
        // The native marker can appear before stock initialization sets Health.
        if (hp == 0.) return "stock_hyperball_target_waiting_health";
        return std::format("stock-hyperball-target\t{}\t{:.8f}", resolved_key, hp);
    }

    std::string stock_buckshot_fixture(const Seat& seat, Role role, U::AActor* target, std::string_view verb)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!live(target) || !stock_identity_actor(target, world, host ? 3 : 1) ||
            !stock_actor(local, world, host ? 3 : 2) || (role != Role::client && !host))
            return "stock_buckshot_fixture_wrong_seat";
        auto& loadout = stock_buckshot_loadout;
        const auto split = verb.find('|');
        auto action = verb.substr(0, split);
        constexpr std::string_view buckshot_prefix{"buckshot-"}, hyperball_prefix{"buckshot-hyperball-"};
        const bool hyperball = action.starts_with(hyperball_prefix);
        if (!action.starts_with(buckshot_prefix)) return "stock_buckshot_fixture_wrong_action";
        action.remove_prefix((hyperball ? hyperball_prefix : buckshot_prefix).size());
        const auto weapon = hyperball ? stock_hyperball_weapon : stock_buckshot_weapon;
        auto arguments = split == verb.npos ? std::string_view{} : verb.substr(split + 1);
        if (hyperball)
        {
            if (action.starts_with("target-"))
                return hyperball_target_fixture(seat, world, role, target, action, arguments);
            target = bound_hyperball_target(world, role);
            if (!target) return "stock_hyperball_target_binding_lost";
        }
        auto* pawn = local;
        if (host)
        {
            const auto roster = session::observe_host_roster(world, stock_identity_map, seat.controller.Get(), local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1 ||
                roster.roster->guests.front().state != session::RosterMemberState::ready)
                return "stock_buckshot_fixture_waiting_roster";
            const auto& peer = roster.roster->guests.front();
            pawn = peer.pawn;
            if (action == "seed")
            {
                const auto separator = arguments.find('|');
                if (separator == arguments.npos || arguments.substr(separator + 1) != peer.pawn_name)
                    return "stock_buckshot_fixture_owner_mismatch";
                arguments = arguments.substr(0, separator);
            }
        }
        auto* save = object_field(pawn, STR("Save"));
        if (!stock_actor(pawn, world, host ? 3 : 2) || !exact(save, stock_merchant_save) ||
            (host ? save == object_field(local, STR("Save")) : save != object_field(seat.instance.Get(), STR("SaveSlot_Ref"))))
            return "stock_buckshot_fixture_owner_mismatch";

        if (host && action == "health" && arguments.empty())
        {
            auto* health = field<U::FDoubleProperty>(target, STR("Health"));
            auto* alive = field<U::FBoolProperty>(target, STR("Alive"));
            if (!health || !alive) return "stock_buckshot_fixture_target_health_unavailable";
            const double current = health->GetPropertyValueInContainer(target);
            if (!std::isfinite(current)) return "stock_buckshot_fixture_target_health_unavailable";
            return std::format("stock-buckshot-health\t{:.8f}\t{}\t{}", current,
                alive->GetPropertyValueInContainer(target) ? 1 : 0,
                object_field(target, STR("LastDamagedMe")) == pawn ? 1 : 0);
        }

        const MerchantItems items;
        auto* equipment = items.array(save, STR("PlayerEquipment"));
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        const auto guid = stock_merchant_identity(arguments);
        if (!items.valid() || !row || !backpack || !selected || !guid) return "stock_buckshot_fixture_inventory_schema";
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64 || pack.Num() < 0 || pack.Num() > stock_merchant_row_limit)
            return "stock_buckshot_fixture_inventory_bounds";
        auto* slot = slots.GetRawPtr(stock_buckshot_slot);
        auto* pistol = slots.GetRawPtr(stock_buckshot_sidearm);
        const auto sidearm = items.identity(pistol);
        auto* pistol_class = items.type(pistol);
        if (!pistol_class || pistol_class->GetPathName() != quick_slot_pistol || sidearm == MerchantGuid{})
            return "stock_buckshot_fixture_original_sidearm_unavailable";
        const auto index = selected->GetPropertyValueInContainer(save);
        const auto staged_here = loadout.world.Get() == world && loadout.pawn.Get() == pawn && loadout.save.Get() == save &&
            loadout.guid == *guid && loadout.sidearm == sidearm && loadout.hyperball == hyperball;
        auto* held = object_field(pawn, STR("EquipedItem"));
        auto* gun = find<U::UClass>(weapon);
        if (action == "seed")
        {
            if (loadout.world.Get() && !staged_here) return "stock_buckshot_fixture_scope_changed";
            if (staged_here) return "stock_buckshot_fixture_already_staged";
            if (items.type(slot) || items.identity(slot) != MerchantGuid{} || index != stock_buckshot_sidearm)
                return "stock_buckshot_fixture_primary_slot_not_empty";
            for (auto* rows : {&pack, &slots})
                for (int i = 0; i < rows->Num(); ++i)
                    if (items.identity(rows->GetRawPtr(i)) == *guid) return "stock_buckshot_fixture_duplicate_guid";
            gun = load_fixture_item_class(weapon, hyperball
                ? STR("/Game/Classes/Weapons/Wep_ShotGun_Cult.Wep_ShotGun_Cult")
                : STR("/Game/Classes/Weapons/Wep_ShotGun_SemiAuto.Wep_ShotGun_SemiAuto"));
            auto* defaults = gun ? gun->GetClassDefaultObject().Get() : nullptr;
            const auto free_row = [row](void* data) { row->DestroyAndFreeValue(data); };
            const std::unique_ptr<void, decltype(free_row)> staged{row->AllocateAndInitializeValue(), free_row};
            auto* data = field<U::FStructProperty>(defaults, STR("DataStruct"));
            if (!defaults || defaults->IsUnreachable() || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
                defaults->GetClassPrivate() != gun || !data || data->GetStruct().Get() != items.payload->GetStruct().Get() ||
                !staged || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) ||
                items.type(staged.get()) != gun || !live(pawn) || object_field(pawn, STR("Save")) != save ||
                slots.GetRawPtr(stock_buckshot_slot) != slot || items.type(slot) || items.identity(slot) != MerchantGuid{})
                return "stock_buckshot_fixture_stock_conversion_unavailable";
            items.payload->CopyCompleteValue(items.payload->ContainerPtrToValuePtr<void>(staged.get()),
                data->ContainerPtrToValuePtr<void>(defaults));
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(staged.get()), guid->data(), sizeof(MerchantGuid));
            items.rounds->SetPropertyValueInContainer(staged.get(), stock_buckshot_shells);
            row->CopyCompleteValue(slot, staged.get());
            loadout = {world, pawn, save, *guid, sidearm, hyperball};
            return row->Identical(slot, staged.get()) ? "stock-buckshot-seeded" : "stock_buckshot_fixture_seed_unverified";
        }

        if (!staged_here)
            return action == "clear" && items.identity(slot) != *guid ? "stock-buckshot-empty" :
                "stock_buckshot_fixture_scope_changed";
        if (!gun || items.type(slot) != gun || items.identity(slot) != *guid)
            return "stock_buckshot_fixture_staged_row_changed";
        const auto rounds = items.rounds->GetPropertyValueInContainer(slot);
        const bool sidearm_ready = index == stock_buckshot_sidearm && (host ||
            (live(held) && held->GetClassPrivate() == pistol_class &&
             melee_items::local_equipped_identity(pawn, held) == stock_merchant_identity(sidearm)));
        if (action == "clear")
        {
            if (!sidearm_ready) return "stock_buckshot_fixture_waiting_sidearm";
            const auto free_row = [row](void* data) { row->DestroyAndFreeValue(data); };
            const std::unique_ptr<void, decltype(free_row)> empty{row->AllocateAndInitializeValue(), free_row};
            if (!empty) return "stock_buckshot_fixture_clear_storage";
            row->CopyCompleteValue(slot, empty.get());
            if (!row->Identical(slot, empty.get())) return "stock_buckshot_fixture_clear_unverified";
            loadout = {};
            return "stock-buckshot-cleared";
        }
        if (!host && (action == "equip" || action == "sidearm"))
        {
            const int next = action == "equip" ? stock_buckshot_slot : stock_buckshot_sidearm;
            if (index == next) return "stock-buckshot-selection-pending";
            return stock_melee_select(pawn, next) ? "stock-buckshot-selection-dispatched" :
                "stock_buckshot_fixture_stock_selection_unavailable";
        }
        if (host || (action == "read" && sidearm_ready))
            return action == "read" ? std::format("stock-buckshot-magazine\t{}\t{}\t-1", rounds, index) :
                "stock_buckshot_fixture_wrong_action";
        auto* ammo = field<U::FIntProperty>(held, STR("Ammo"));
        if (index != stock_buckshot_slot || !live(held) || held->GetClassPrivate() != gun || !ammo ||
            melee_items::local_equipped_identity(pawn, held) != arguments ||
            ammo->GetPropertyValueInContainer(held) != rounds) return "stock_buckshot_fixture_waiting_held";
        int expected_births{};
        bool direct_contact{};
        auto* pellet = silverfish::native_guest_item::stock_resident_projectile(held, expected_births, direct_contact);
        if (expected_births != (hyperball ? 3 : 9) || !direct_contact || !pellet ||
            pellet->GetPathName() != (hyperball ? stock_hyperball_pellet : stock_buckshot_pellet))
            return "stock_buckshot_fixture_loaded_stock_round_unavailable";
        if (action == "read") return std::format("stock-buckshot-magazine\t{}\t{}\t{}", rounds, index, rounds);
        if (action != "fire") return "stock_buckshot_fixture_wrong_action";
        if (rounds != stock_buckshot_shells) return std::format("stock_buckshot_fixture_fire_magazine\t{}", rounds);
        if (!bool_field(target, STR("Alive"), true))
        {
            auto* health = field<U::FDoubleProperty>(target, STR("Health"));
            return std::format("stock_buckshot_fixture_fire_target_not_alive\t{:.8f}",
                health ? health->GetPropertyValueInContainer(target) : 0.);
        }
        const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(
            pawn, save, arguments, target, hyperball);
        if (!shot.accepted) return std::string{shot.message};
        return std::format("stock-buckshot-fired\t{}\t{}\t{}\t{}", shot.sequence, shot.before, shot.after, shot.projectile_births);
    }
}
