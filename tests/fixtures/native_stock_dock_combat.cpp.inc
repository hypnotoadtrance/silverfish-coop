// Appended to the isolated stock Pause translation unit when the Dock check is requested.
#include "campaign_npc.hpp"
#include "guest_reload_input.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"

namespace
{
    constexpr std::string_view dock_combat_map = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P";
    constexpr auto dock_combat_worker = STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:"
        "PersistentLevel.NPC_Survivor_Worker_C_2");
    constexpr auto dock_warehouse_plank = STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:"
        "PersistentLevel.Dest_WoodPlank_BP_C_1");
    constexpr char dock_combat_flag[] = "SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF";
    constexpr auto dock_shotgun_class = STR("/Game/Classes/Weapons/Wep_SawnOff_ShotGun.Wep_SawnOff_ShotGun_C");
    constexpr auto dock_shotgun_ammo = STR("/Game/Classes/Items/Ammo_ShotgunShells_BP.Ammo_ShotgunShells_BP_C");
    constexpr auto dock_flare_class = STR("/Game/Classes/Equipment/Eqp_Flare.Eqp_Flare_C");
    constexpr auto dock_flare_projectile = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/"
        "Flare_Projectile_BP.Flare_Projectile_BP_C");

    bool dock_shotgun_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_SHOTGUN_PROOF");
    }

    bool stock_dock_combat_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF");
    }

    bool dock_reconciliation_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_RECONCILIATION_PROOF");
    }

    constexpr double dock_guest_reconciliation_health = 1.;

    struct DockProjectileHealth
    {
        U::FWeakObjectPtr damage, die;
        U::FObjectProperty* instigator{};
        U::FDoubleProperty* health{};
        const Iteration* invocation{};
        const Iteration* die_invocation{};
        const void* parameters{};
        unsigned count{};
        double entering{}, before{}, after{}, die_entering{};
        bool alive_after{};
        std::optional<double> die_health;
    };

    struct DockCombatWatch
    {
        U::FWeakObjectPtr world, driver, host, canonical, guest, detached, worker;
        U::FWeakObjectPtr damage, spawn, item;
        U::FObjectProperty* instigator{};
        std::vector<U::FObjectProperty*> spawned_items;
        Clock::time_point expires;
        U::FFrame *damage_frame{}, *spawn_frame{};
        double worker_baseline{}, damage_before{}, hit_before{}, hit_after{};
        unsigned retaliations{}, host_hits{};
        std::vector<std::string> drops;
        DockProjectileHealth projectile;
        bool reconciliation_staged{};

        bool current() const
        {
            auto* remote = guest.Get();
            auto* owner = host.Get();
            auto* stock = worker.Get();
            auto* profile = detached.Get();
            auto* transport = driver.Get();
            return Clock::now() < expires && live(owner) && live(remote) && live(stock) && live(profile) && live(transport) &&
                owner->GetWorld() == world.Get() && remote->GetWorld() == world.Get() &&
                stock->GetWorld() == world.Get() && object_field(remote, STR("Save")) == profile &&
                live(canonical.Get()) && object_field(owner, STR("Save")) == canonical.Get() &&
                object_field(world.Get(), STR("NetDriver")) == transport;
        }
    } dock_combat_watch;

    std::optional<double> dock_player_health(U::UObject* pawn)
    {
        auto* save = object_field(pawn, STR("Save"));
        auto* hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        if (!hp) return {};
        const auto current = hp->GetPropertyValueInContainer(save);
        return std::isfinite(current) && current >= 0. && current <= 10000. ? std::optional{current} : std::nullopt;
    }

    std::pair<int, int> dock_stock_mesh_state(U::UObject* worker)
    {
        namespace reflection = silverfish::weather_reflection;
        auto* mesh = object_field(worker, STR("Mesh"));
        auto* skeletal = find<U::UClass>(STR("/Script/Engine.SkeletalMeshComponent"));
        if (!live(mesh) || !skeletal || !mesh->IsA(skeletal) || mesh->GetOuterPrivate() != worker)
            return {-1, -1};
        const auto simulating = reflection::read_bool(mesh, STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics"));
        reflection::Call collision{mesh, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        auto* mode = collision.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
        if (!mode) return {simulating ? static_cast<int>(*simulating) : -1, -1};
        collision.invoke(mesh);
        return {simulating ? static_cast<int>(*simulating) : -1, mode->GetPropertyValueInContainer(collision.data.data())};
    }

    void dock_combat_pre(Iteration& call, U::UObject* context, U::FFrame& frame, void*)
    {
        auto& watch = dock_combat_watch;
        auto* node = frame.Node();
        if (call.OriginalFunctionCallPrevented() || !node || !watch.world.Get()) return;
        if (node == watch.spawn.Get() && context == watch.worker.Get() && watch.current() && frame.Locals() &&
            !watch.spawn_frame && bool_field(context, STR("Alive"), false) &&
            object_field(context, STR("LastDamagedMe")) == watch.guest.Get())
        {
            watch.spawn_frame = &frame;
            return;
        }
        if (node != watch.damage.Get() || watch.damage_frame ||
            (context != watch.guest.Get() && context != watch.host.Get()) || !watch.current() || !frame.Locals()) return;
        auto* worker = watch.worker.Get();
        if (watch.instigator->GetObjectPropertyValue(watch.instigator->ContainerPtrToValuePtr<void>(
                frame.Locals())) != worker) return;
        const auto hp = dock_player_health(context);
        if (!hp || *hp <= 0.) return;
        if (context == watch.guest.Get())
        {
            auto* enemy_health = field<U::FDoubleProperty>(worker, STR("Health"));
            if (object_field(worker, STR("CombatTarget")) != context ||
                object_field(worker, STR("LastDamagedMe")) != context || !enemy_health ||
                enemy_health->GetPropertyValueInContainer(worker) >= watch.worker_baseline) return;
        }
        // Count any stock worker damage to the host, including an incidental hit
        // while the worker is targeting the guest.
        watch.damage_before = *hp;
        watch.damage_frame = &frame;
    }

    void dock_combat_post(Iteration& call, U::UObject* context, U::FFrame& frame, void*)
    {
        auto& watch = dock_combat_watch;
        if (watch.spawn_frame == &frame)
        {
            watch.spawn_frame = nullptr;
            return;
        }
        if (watch.damage_frame != &frame) return;
        watch.damage_frame = nullptr;
        const auto hp = dock_player_health(context);
        if (call.OriginalFunctionCallPrevented() || !watch.current() || !hp || *hp >= watch.damage_before) return;
        if (context == watch.guest.Get())
        {
            if (watch.retaliations++ == 0)
            {
                watch.hit_before = watch.damage_before;
                watch.hit_after = *hp;
            }
        }
        else if (context == watch.host.Get())
            ++watch.host_hits;
    }

    void dock_combat_drop_begin(Iteration& call, U::AActor* actor)
    {
        auto& watch = dock_combat_watch;
        auto* item = U::Cast<U::UClass>(watch.item.Get());
        if (!watch.spawn_frame || call.OriginalFunctionCallPrevented() || !live(actor) ||
            actor->HasAnyFlags(U::RF_WasLoaded) || actor->GetWorld() != watch.world.Get() || !item || !actor->IsA(item) ||
            watch.drops.size() >= 8 || !watch.current()) return;
        auto* locals = watch.spawn_frame->Locals();
        if (locals && std::ranges::any_of(watch.spawned_items, [=](auto* member) {
            return member->GetObjectPropertyValue(member->ContainerPtrToValuePtr<void>(locals)) == actor;
        }))
        {
            auto name = RC::to_utf8_string(actor->GetFullName());
            if (std::ranges::find(watch.drops, name) == watch.drops.end()) watch.drops.push_back(std::move(name));
        }
    }

    void dock_projectile_health(const Iteration& call, U::UObject* worker, U::UFunction* function,
                                void* parameters, bool ending)
    {
        auto& watch = dock_combat_watch;
        auto& sample = watch.projectile;
        if (!sample.health || !function || worker != watch.worker.Get() || !U::IsInGameThreadRaw()) return;
        if (function == sample.die.Get())
        {
            if (ending)
            {
                if (sample.die_invocation != &call) return;
                sample.die_invocation = nullptr;
                if (!call.OriginalFunctionCallPrevented() && watch.current()) sample.die_health = sample.die_entering;
                return;
            }
            // Observe the outer stock event. Its nested ResolveDeath can run through the Blueprint VM.
            if (sample.invocation || sample.die_invocation || sample.die_health || !sample.count ||
                !sample.alive_after || !(sample.before > sample.after && sample.after > 0.) || !watch.current() ||
                call.OriginalFunctionCallPrevented() || !bool_field(worker, STR("Alive"), true) ||
                object_field(worker, STR("LastDamagedMe")) != watch.guest.Get()) return;
            const auto health = sample.health->GetPropertyValueInContainer(worker);
            if (!std::isfinite(health)) return;
            sample.die_invocation = &call;
            sample.die_entering = health;
            return;
        }
        if (function != sample.damage.Get()) return;
        if (!ending)
        {
            if (sample.invocation || !parameters || call.OriginalFunctionCallPrevented() || !watch.current() ||
                !bool_field(worker, STR("Alive"), true) ||
                sample.instigator->GetObjectPropertyValue(sample.instigator->ContainerPtrToValuePtr<void>(parameters)) !=
                    watch.guest.Get()) return;
            const auto health = sample.health->GetPropertyValueInContainer(worker);
            if (!std::isfinite(health) || health <= 0.) return;
            sample.invocation = &call;
            sample.parameters = parameters;
            sample.entering = health;
            return;
        }
        if (sample.invocation != &call || sample.parameters != parameters) return;
        sample.invocation = nullptr;
        sample.parameters = nullptr;
        if (call.OriginalFunctionCallPrevented() || !watch.current()) return;
        const auto health = sample.health->GetPropertyValueInContainer(worker);
        if (!std::isfinite(health)) return;
        ++sample.count;
        sample.before = sample.entering;
        sample.after = health;
        sample.alive_after = bool_field(worker, STR("Alive"), true);
        sample.die_health.reset();
    }

    void dock_projectile_health_start(DockCombatWatch& watch, U::AActor* worker)
    {
        auto* damage = find<U::UFunction>(
            STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:DealDamage"));
        auto* die = find<U::UFunction>(
            STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:Die"));
        auto* source = field<U::FObjectProperty>(damage, STR("Instigator"));
        auto* health = field<U::FDoubleProperty>(worker, STR("Health"));
        if (!damage || !die || worker->GetFunctionByNameInChain(damage->GetFName()) != damage ||
            worker->GetFunctionByNameInChain(die->GetFName()) != die ||
            damage->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || damage->GetNumParms() != 7 ||
            damage->GetReturnProperty() || !source || source->GetOffset_Internal() != 0x150 ||
            !source->HasAnyPropertyFlags(U::CPF_Parm) || source->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ||
            die->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || die->GetNumParms() ||
            die->GetParmsSize() || die->GetReturnProperty() || !health) return;
        static const std::array callbacks{
            Hooks::RegisterProcessEventPreCallback(
                [](const Iteration& call, U::UObject* target, U::UFunction* function, void* parameters) {
                    dock_projectile_health(call, target, function, parameters, false);
                }, {false, true, STR("SilverfishPrivateDockCombat"), STR("Observe the exact worker hit and death entry")}),
            Hooks::RegisterProcessEventPostCallback(
                [](const Iteration& call, U::UObject* target, U::UFunction* function, void* parameters) {
                    dock_projectile_health(call, target, function, parameters, true);
                }, {false, true, STR("SilverfishPrivateDockCombat"), STR("Read worker health after stock damage")}),
        };
        if (std::ranges::find(callbacks, Hooks::ERROR_ID) != callbacks.end()) return;
        watch.projectile.damage = damage;
        watch.projectile.die = die;
        watch.projectile.instigator = source;
        watch.projectile.health = health;
    }

    bool dock_combat_watch_start(U::UWorld* world, U::AActor* host, U::AActor* guest, U::AActor* worker, double health)
    {
        auto* damage = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:DealDamage"));
        auto* spawn = find<U::UFunction>(STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:SpawnLoot"));
        auto* instigator = field<U::FObjectProperty>(damage, STR("Instigator"));
        auto* item = find<U::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
        auto* detached = object_field(guest, STR("Save"));
        if (!damage || damage->GetNumParms() != 7 || damage->GetReturnProperty() ||
            !instigator || !instigator->HasAnyPropertyFlags(U::CPF_Parm) || instigator->GetOffset_Internal() != 0x150 ||
            !spawn || spawn->GetNumParms() || spawn->GetReturnProperty() || spawn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !item || !exact(detached, stock_merchant_save) || detached == object_field(host, STR("Save"))) return false;

        std::vector<U::FObjectProperty*> members;
        constexpr std::wstring_view prefix = STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue");
        for (auto* property : U::TFieldRange<U::FProperty>(spawn, U::EFieldIterationFlags::None))
        {
            const auto name = property->GetFName().ToString();
            auto* candidate = U::CastField<U::FObjectProperty>(property);
            if (candidate && std::wstring_view{name}.starts_with(prefix) &&
                !property->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm))
                members.push_back(candidate);
        }
        if (members.empty() || members.size() > 8) return false;
        static const std::array callbacks{
            Hooks::RegisterProcessLocalScriptFunctionPreCallback(dock_combat_pre,
                {false, false, STR("SilverfishPrivateDockCombat"), STR("Qualify the exact Dock damage and loot source")}),
            Hooks::RegisterProcessLocalScriptFunctionPostCallback(dock_combat_post,
                {false, false, STR("SilverfishPrivateDockCombat"), STR("Observe the stock Dock damage result")}),
            Hooks::RegisterBeginPlayPostCallback(dock_combat_drop_begin,
                {false, false, STR("SilverfishPrivateDockCombat"), STR("Identify the worker's stock loot births")}),
        };
        if (std::ranges::find(callbacks, Hooks::ERROR_ID) != callbacks.end()) return false;
        DockCombatWatch next;
        next.world = world;
        next.driver = object_field(world, STR("NetDriver"));
        next.host = host;
        next.canonical = object_field(host, STR("Save"));
        next.guest = guest;
        next.worker = worker;
        next.detached = detached;
        next.damage = damage;
        next.spawn = spawn;
        next.item = item;
        next.instigator = instigator;
        next.spawned_items = std::move(members);
        next.worker_baseline = health;
        next.expires = Clock::now() + std::chrono::seconds{105};
        if (!next.current()) return false;
        dock_projectile_health_start(next, worker);
        dock_combat_watch = std::move(next);
        return true;
    }

    U::AActor* dock_combat_peer(const Seat& seat, std::string_view name)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const auto roster = session::observe_host_roster(world, dock_combat_map, seat.controller.Get(), pawn, 1);
        if (!roster.roster || roster.roster->guests.size() != 1) return nullptr;
        const auto& remote = roster.roster->guests.front();
        auto* peer = remote.pawn;
        auto* detached = object_field(peer, STR("Save"));
        return remote.state == session::RosterMemberState::ready && remote.pawn_name == name &&
            stock_actor(peer, world, 3) && bool_field(peer, STR("Dead"), false) &&
            exact(detached, stock_merchant_save) && detached != object_field(pawn, STR("Save")) ? peer : nullptr;
    }

    std::string dock_combat_loadout(U::AActor* pawn, std::string_view verb, std::string_view guid, bool host, bool flare = false)
    {
        if (!live(pawn)) return "dock_fixture_waiting_detached_guest";
        auto* save = object_field(pawn, STR("Save"));
        const MerchantItems items;
        auto* equipment = items.array(save, STR("PlayerEquipment"));
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* selection = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        const auto wanted = stock_merchant_identity(guid);
        const bool shotgun = !flare && dock_shotgun_fixture_enabled();
        const auto* weapon_class = flare ? dock_flare_class : shotgun ? dock_shotgun_class : quick_slot_pistol;
        auto* weapon = load_fixture_item_class(weapon_class, flare ? STR("/Game/Classes/Equipment/Eqp_Flare.Eqp_Flare") : shotgun ?
            STR("/Game/Classes/Weapons/Wep_SawnOff_ShotGun.Wep_SawnOff_ShotGun") :
            STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol"));
        if (!items.valid() || !row || !backpack || !selection || !wanted || !live(weapon) ||
            weapon->GetPathName() != weapon_class) return "dock_fixture_loadout_schema_unavailable";
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64 || pack.Num() < 0 || pack.Num() > stock_merchant_row_limit)
            return "dock_fixture_loadout_stock_layout_unavailable";

        const int weapon_slot = flare ? 4 : shotgun ? 0 : 1;
        auto* slot = slots.GetRawPtr(weapon_slot);
        auto* type = items.type(slot);
        auto actual = items.identity(slot);
        bool seeded = false;
        if (!type)
        {
            if (verb == "match-loadout") return "dock_fixture_waiting_loadout_projection";
            if (verb == "equip" || verb == "read-equipped" || actual != MerchantGuid{})
                return "dock_fixture_loadout_empty_sidearm";
            for (auto* rows : {&pack, &slots})
                for (int i = 0; i < rows->Num(); ++i)
                    if (items.identity(rows->GetRawPtr(i)) == *wanted) return "dock_fixture_loadout_duplicate_guid";
            auto reserve_guid = *wanted;
            reserve_guid.back() ^= 1;
            if (shotgun)
                for (auto* rows : {&pack, &slots})
                    for (int i = 0; i < rows->Num(); ++i)
                        if (items.identity(rows->GetRawPtr(i)) == reserve_guid) return "dock_fixture_loadout_duplicate_reserve";
            auto* defaults = weapon->GetClassDefaultObject().Get();
            const auto destroy = [row](void* data) { row->DestroyAndFreeValue(data); };
            std::unique_ptr<void, decltype(destroy)> staged{row->AllocateAndInitializeValue(), destroy};
            if (!staged || !merchant_calls::valid(defaults) || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
                defaults->GetClassPrivate() != weapon ||
                !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) ||
                items.type(staged.get()) != weapon || !live(pawn) || object_field(pawn, STR("Save")) != save ||
                slots.GetRawPtr(weapon_slot) != slot || items.type(slot) || items.identity(slot) != MerchantGuid{})
                return "dock_fixture_loadout_stock_conversion_unavailable";
            if (shotgun)
            {
                auto* shells = load_fixture_item_class(dock_shotgun_ammo,
                    STR("/Game/Classes/Items/Ammo_ShotgunShells_BP.Ammo_ShotgunShells_BP"));
                auto* stock_ammo = live(shells) ? shells->GetClassDefaultObject().Get() : nullptr;
                std::unique_ptr<void, decltype(destroy)> reserve{row->AllocateAndInitializeValue(), destroy};
                if (!stock_ammo || !reserve || pack.Num() >= stock_merchant_row_limit ||
                    !silverfish::loot_escrow::convert_stock_item(pawn, stock_ammo, reserve.get()) ||
                    items.type(reserve.get()) != shells || items.rounds->GetPropertyValueInContainer(reserve.get()) != 5)
                    return "dock_fixture_loadout_stock_reserve_unavailable";
                std::memcpy(items.guid->ContainerPtrToValuePtr<void>(reserve.get()), reserve_guid.data(), sizeof(MerchantGuid));
                pack.InsertValues(0);
                row->CopyCompleteValue(pack.GetRawPtr(0), reserve.get());
            }
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(staged.get()), wanted->data(), sizeof(MerchantGuid));
            items.rounds->SetPropertyValueInContainer(staged.get(), flare ? 2 : shotgun ? 1 : 7);
            row->CopyCompleteValue(slot, staged.get());
            if (!row->Identical(slot, staged.get())) return "dock_fixture_loadout_stock_conversion_unverified";
            type = items.type(slot);
            actual = items.identity(slot);
            seeded = true;
        }
        const auto rounds = items.rounds->GetPropertyValueInContainer(slot);
        if (type != weapon || actual == MerchantGuid{} || (!host && actual != *wanted) ||
            rounds < (flare || shotgun ? 1 : 4) || rounds > (flare || shotgun ? 2 : 8))
            return std::format("dock_fixture_loadout_unusable_weapon\t{}\t{}\t{}",
                type ? RC::to_utf8_string(type->GetPathName()) : "-", stock_merchant_identity(actual), rounds);

        if (verb == "equip" || verb == "read-equipped")
        {
            const auto current = selection->GetPropertyValueInContainer(save);
            auto* held = object_field(pawn, STR("EquipedItem"));
            const auto encoded = stock_merchant_identity(actual);
            if (current == weapon_slot && live(held) && held->GetClassPrivate() == weapon &&
                melee_items::local_equipped_identity(pawn, held) == encoded)
            {
                auto* ammo = field<U::FIntProperty>(held, STR("Ammo"));
                return ammo && ammo->GetPropertyValueInContainer(held) == rounds
                    ? std::format("stock-dock-equip-ready\t{}\t{}", encoded, rounds) : "dock_fixture_waiting_equipped_ammo";
            }
            if (verb == "read-equipped") return "dock_fixture_waiting_sidearm";
            if (current == weapon_slot && !live(held))
            {
                // A post-travel save may name the empty sidearm slot without a held actor.
                // Clear that stale test selection before the ordinary equip callback.
                selection->SetPropertyValueInContainer(save, -1);
            }
            return stock_melee_select(pawn, weapon_slot) ? "dock_fixture_equip_dispatched" : "dock_fixture_equip_unavailable";
        }
        return std::format("stock-dock-loadout\t{}\t{}\t{}", stock_merchant_identity(actual), rounds,
            seeded ? "seeded" : "reused");
    }

    std::string dock_flare_fixture(const Seat& seat, U::AActor* pawn, std::string_view verb, std::string_view argument, bool host)
    {
        if (verb == "flare-world")
        {
            auto* world = U::Cast<U::UWorld>(seat.world.Get());
            U::AActor* actor{};
            if (host)
            {
                actor = find<U::AActor>(RC::to_wstring(argument).c_str());
                if (!stock_actor(actor, world, 3) || !exact(actor, dock_flare_projectile) ||
                    RC::to_utf8_string(actor->GetPathName()) != argument) return "dock_fixture_waiting_flare_projectile";
            }
            else if (auto* type = find<U::UClass>(dock_flare_projectile))
            {
                // Replicated runtime actors can have different object names in
                // each process. This fixture throws one live flare in the map.
                std::vector<U::AActor*> flares;
                U::UGameplayStatics::GetAllActorsOfClass(world, type, flares);
                for (auto* candidate : flares)
                {
                    if (candidate && !candidate->HasAnyFlags(U::RF_WasLoaded) && stock_actor(candidate, world, 1))
                    {
                        if (actor) return "dock_fixture_flare_replica_ambiguous";
                        actor = candidate;
                    }
                }
            }
            if (!actor) return "dock_fixture_waiting_flare_projectile";
            auto* light = object_field(actor, STR("PointLight"));
            if (!live(light) || light->GetOuterPrivate() != actor) return "dock_fixture_flare_light_unavailable";
            const auto position = actor->K2_GetActorLocation();
            return std::format("stock-dock-flare\t{}\t{}\t{}\t{:.3f}\t{:.3f}\t{:.3f}",
                bool_field(actor, STR("Lit"), true), bool_field(light, STR("bVisible"), true),
                bool_field(actor, STR("bReplicates"), true),
                position.X(), position.Y(), position.Z());
        }
        if (verb == "flare-loadout")
        {
            const auto separator = argument.find('|');
            if (host != (separator != argument.npos)) return "dock_fixture_flare_arguments";
            return dock_combat_loadout(host ? dock_combat_peer(seat, argument.substr(separator + 1)) : pawn,
                host ? "loadout" : "seed-loadout", argument.substr(0, separator), host, true);
        }
        if (host) return "dock_fixture_flare_wrong_seat";
        if (verb == "flare-equip" || verb == "flare-read")
            return dock_combat_loadout(pawn, verb == "flare-equip" ? "equip" : "read-equipped", argument, false, true);
        if (verb != "flare-press" && verb != "flare-release") return "dock_fixture_flare_arguments";
        auto* flare = object_field(pawn, STR("EquipedItem"));
        auto* type = find<U::UClass>(STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C"));
        const U::FName name{STR("Use_Item_Primary"), U::FNAME_Find};
        auto* call = live(flare) ? flare->GetClassPrivate()->GetFunctionByNameInChain(name) : nullptr;
        auto* held = field<U::FBoolProperty>(call, STR("Held"));
        auto* variance = field<U::FDoubleProperty>(call, STR("VarianceScaler"));
        if (!exact(flare, dock_flare_class) || melee_items::local_equipped_identity(pawn, flare) != argument ||
            !type || !call || call->GetOuterPrivate() != type || call->GetNumParms() != 2 ||
            call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || call->GetReturnProperty() ||
            !held || !variance || held->GetOffset_Internal() != 0 || variance->GetOffset_Internal() != 8 ||
            call->GetParmsSize() != 16 || !held->HasAnyPropertyFlags(U::CPF_Parm) ||
            !variance->HasAnyPropertyFlags(U::CPF_Parm)) return "dock_fixture_flare_wrapper_unavailable";
        alignas(double) std::array<std::byte, 16> params{};
        held->SetPropertyValueInContainer(params.data(), verb == "flare-press");
        variance->SetPropertyValueInContainer(params.data(), 1.);
        flare->ProcessEvent(call, params.data());
        return "stock-dock-flare-input";
    }

    std::string dock_warehouse_debris(const Seat& seat, U::UWorld* world, std::string_view verb, bool host)
    {
        namespace props = silverfish::native_stock_prop_motion;
        static U::FWeakObjectPtr inspected_world, plank;
        static FixtureVector origin;
        if (inspected_world.Get() != world)
        {
            inspected_world = world;
            plank = find<U::AActor>(dock_warehouse_plank);
            auto* board = static_cast<U::AActor*>(plank.Get());
            if (!live(board) || !board->HasAnyFlags(U::RF_WasLoaded) || board->GetWorld() != world ||
                board->GetOuterPrivate() != object_field(world, STR("PersistentLevel")))
            {
                inspected_world.Reset();
                return "dock_fixture_waiting_plank";
            }
            const auto point = board->K2_GetActorLocation();
            origin = {point.X(), point.Y(), point.Z()};
        }
        auto* board = static_cast<U::AActor*>(plank.Get());
        const bool intact = live(board) && bool_field(board, STR("bActorIsBeingDestroyed"), false) &&
            bool_field(board, STR("bHidden"), false) && board->GetActorEnableCollision();
        if (verb == "plank-break")
        {
            if (!host || !intact) return "dock_fixture_plank_not_intact";
            auto* method = board->GetFunctionByNameInChain(STR("Damage_Feedback"));
            auto* flag = field<U::FBoolProperty>(method, STR("Broken"));
            auto* hit = field<U::FStructProperty>(method, STR("Hit"));
            auto* hit_type = hit ? hit->GetStruct().Get() : nullptr;
            auto* location = field<U::FStructProperty>(hit_type, STR("Location"));
            auto* impact = field<U::FStructProperty>(hit_type, STR("ImpactPoint"));
            auto* vector = find<U::UScriptStruct>(STR("/Script/Engine.Vector_NetQuantize"));
            alignas(std::max_align_t) std::array<std::byte, 512> parameters{};
            if (!method || method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || method->GetNumParms() != 2 ||
                method->GetParmsSize() > parameters.size() || !flag || !hit_type ||
                hit_type != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) || !vector || !location || !impact ||
                location->GetStruct().Get() != vector || impact->GetStruct().Get() != vector ||
                location->GetSize() != sizeof(origin) || impact->GetSize() != sizeof(origin))
                return "dock_fixture_plank_break_schema_unavailable";
            flag->SetPropertyValueInContainer(parameters.data(), true);
            hit->InitializeValue_InContainer(parameters.data());
            auto* value = hit->ContainerPtrToValuePtr<void>(parameters.data());
            std::memcpy(location->ContainerPtrToValuePtr<void>(value), origin.data(), sizeof(origin));
            std::memcpy(impact->ContainerPtrToValuePtr<void>(value), origin.data(), sizeof(origin));
            board->ProcessEvent(method, parameters.data());
            hit->DestroyValue_InContainer(parameters.data());
            return "stock-dock-plank-break";
        }

        auto* type = find<U::UClass>(STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_ScrapWood.Prop_ScrapWood_C"));
        if (!type) return "dock_fixture_waiting_plank_debris_class";
        std::vector<U::AActor*> candidates;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, candidates);
        unsigned local{}, replicated{};
        for (auto* piece : candidates)
        {
            if (!live(piece) || piece->HasAnyFlags(U::RF_WasLoaded) || !bool_field(piece, STR("bHidden"), false)) continue;
            const auto point = piece->K2_GetActorLocation();
            if (std::hypot(point.X() - origin[0], point.Y() - origin[1], point.Z() - origin[2]) > 500.) continue;
            ++local;
            if (props::runtime_body(world, piece, host) &&
                (host || props::guest_runtime_reference(world, seat.connection.Get(), piece))) ++replicated;
        }
        return std::format("stock-dock-plank\t{}\t{}\t{}", intact ? 1 : 0, local, replicated);
    }

    std::string stock_dock_combat_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* controller = seat.controller.Get();
        const bool host = role == Role::host;
        if (!stock_dock_combat_fixture_enabled() || !world || session::world_package(world) != dock_combat_map ||
            !stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            !exact(save, stock_merchant_save) || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save ||
            object_field(pawn, STR("Controller")) != controller || ObjectArray(controller, STR("MenuStack")).size() != 0)
            return "dock_fixture_wrong_seat";
        const auto request_text = std::string_view{request.pawn};
        const auto divider = request_text.find('|');
        const auto verb = request_text.substr(0, divider);
        const auto argument = divider == request_text.npos ? std::string_view{} : request_text.substr(divider + 1);
        if (request.action == 194 && verb.starts_with("flare-"))
            return dock_flare_fixture(seat, pawn, verb, argument, host);
        if (request.action == 194 && (verb == "plank-break" || verb == "plank-read"))
            return dock_warehouse_debris(seat, world, verb, host);
        if (request.action == 193 && (verb == "loadout" || verb == "match-loadout" || verb == "seed-loadout"))
        {
            const auto separator = argument.find('|');
            if (host ? verb != "loadout" || separator == argument.npos : verb == "loadout" || separator != argument.npos)
                return "dock_fixture_loadout_argument";
            return dock_combat_loadout(host ? dock_combat_peer(seat, argument.substr(separator + 1)) : pawn,
                verb, argument.substr(0, separator), host);
        }
        if (!host && request.action == 194 && (verb == "equip" || verb == "read-equipped"))
            return dock_combat_loadout(pawn, verb, argument, false);
        if (!host && request.action == 194 && verb == "reload" && dock_shotgun_fixture_enabled())
        {
            auto* held = object_field(pawn, STR("EquipedItem"));
            if (!exact(held, dock_shotgun_class) || melee_items::local_equipped_identity(pawn, held) != argument)
                return "dock_fixture_reload_wrong_weapon";
            const auto result = silverfish::native_guest_reload_input::probe_ordinary(world, RC::to_utf8_string(pawn->GetFullName()));
            return std::format("stock-dock-reload\t{}\t{}", result.accepted ? 1 : 0, result.message);
        }
        auto* worker = find<U::AActor>(dock_combat_worker);
        auto* base = find<U::UClass>(STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C"));
        auto* actor_role = field<U::FByteProperty>(worker, STR("Role"));
        auto* alive = field<U::FBoolProperty>(worker, STR("Alive"));
        auto* enemy_health = field<U::FDoubleProperty>(worker, STR("Health"));
        const bool exact_worker = live(worker) && worker->GetPathName() == dock_combat_worker &&
            worker->GetWorld() == world && worker->HasAnyFlags(U::RF_WasLoaded) && base && worker->IsA(base) &&
            actor_role && actor_role->GetPropertyValueInContainer(worker) == (host ? 3 : 1) &&
            bool_field(worker, STR("bActorIsBeingDestroyed"), false) && alive && enemy_health;
        if (request.action == 196 && (verb == "read" || verb == "press"))
        {
            auto* loot = stock_drop_actor(world, argument);
            if (!loot || !loot->GetActorEnableCollision() || !bool_field(loot, STR("bHidden"), false))
                return "dock_fixture_drop_absent";
            if (verb == "read") return "dock_fixture_drop_visible";
            auto* box = object_field(loot, STR("Box"));
            const auto point = zone_fixture_vector(box, host_prop_location);
            if (host || !point || box->GetOuterPrivate() != loot) return "dock_fixture_drop_focus_unavailable";
            const auto initial = pawn->K2_GetActorLocation();
            const auto facing = pawn->K2_GetActorRotation();
            std::size_t lane{};
            for (unsigned attempt = 0; attempt != 4; ++attempt)
            {
                if (!stock_merchant_approach(seat, pawn, loot, *point, attempt != 0, lane)) break;
                const auto result = silverfish::stock_door_fixture::press(pawn, box, *point, dock_combat_flag);
                if (result == "stock_interact_pressed") return std::string{result};
                if (result != "door_fixture_stock_focus_missed_exact_knob" && result != "door_fixture_guest_not_at_knob")
                {
                    pawn->K2_TeleportTo(initial, facing);
                    return std::string{result};
                }
            }
            pawn->K2_TeleportTo(initial, facing);
            return "dock_fixture_drop_focus_unavailable";
        }
        if (!exact_worker) return "dock_fixture_waiting_worker";
        const auto location = worker->K2_GetActorLocation();
        const auto health = enemy_health->GetPropertyValueInContainer(worker);
        if (!std::isfinite(health) || health < -10000. || health > 10000.) return "dock_fixture_worker_health_unavailable";
        const bool living = alive->GetPropertyValueInContainer(worker);
        if (request.action == 194 && verb == "replica")
        {
            auto* remote_role = field<U::FByteProperty>(worker, STR("RemoteRole"));
            auto* replicates = field<U::FBoolProperty>(worker, STR("bReplicates"));
            if (!remote_role || !replicates) return "dock_fixture_worker_replica_schema_unavailable";
            return std::format("stock-dock-replica\t{}\t{}\t{}", actor_role->GetPropertyValueInContainer(worker),
                remote_role->GetPropertyValueInContainer(worker), replicates->GetPropertyValueInContainer(worker) ? 1 : 0);
        }
        if (host && request.action == 194 && verb == "projectile-health")
        {
            const auto& watch = dock_combat_watch;
            const auto& sample = watch.projectile;
            if (!watch.current() || watch.worker.Get() != worker || !sample.count)
                return "dock_fixture_projectile_health_unavailable";
            return std::format("stock-dock-projectile-health\t{}\t{:.6f}\t{:.6f}\t{}\tdie\t{}",
                sample.count, sample.before, sample.after, sample.alive_after ? 1 : 0,
                sample.die_health ? std::format("{:.6f}", *sample.die_health) : "-");
        }
        if (request.action == 194 && verb == "sample")
        {
            auto& watch = dock_combat_watch;
            auto* peer = host ? watch.guest.Get() : pawn;
            auto* target = object_field(worker, STR("CombatTarget"));
            auto* credit = object_field(worker, STR("LastDamagedMe"));
            const auto local_health = dock_player_health(peer);
            const auto host_health = host ? dock_player_health(pawn) : std::optional{0.};
            if (!local_health || !host_health || (host && (!watch.current() || watch.worker.Get() != worker)))
                return "dock_fixture_waiting_watch";
            const auto label = [&](auto* actor) {
                return !actor ? "-" : actor == peer ? "guest" : actor == pawn && host ? "host" : "other";
            };
            const auto [simulating, collision] = dock_stock_mesh_state(worker);
            auto result = std::format("stock-dock-sample\t{}\t{}\t{}\t{:.6f}\t{}\t{}\t{:.6f}\t{:.6f}\t{}\t{}"
                "\t{:.6f}\t{:.6f}\t{:.4f}\t{:.4f}\t{:.4f}\t{}\t{}",
                RC::to_utf8_string(worker->GetPathName()), living ? 1 : 0,
                silverfish::campaign_npc::resident_corpse_number(world, worker), health, label(target), label(credit),
                *local_health, *host_health, host ? watch.retaliations : 0, host ? watch.host_hits : 0,
                host ? watch.hit_before : 0., host ? watch.hit_after : 0., location.X(), location.Y(), location.Z(),
                simulating, collision);
            if (host)
                for (const auto& drop : watch.drops) result.append("\t").append(drop);
            return result;
        }
        if (!living) return "dock_fixture_worker_already_dead";
        if (host && request.action == 194 && verb == "reconciliation-health")
        {
            auto& watch = dock_combat_watch;
            auto* peer = dock_combat_peer(seat, argument);
            auto* max_health = field<U::FDoubleProperty>(worker, STR("Max_Health"));
            if (!dock_reconciliation_fixture_enabled() || !peer || !max_health || !watch.current() ||
                watch.worker.Get() != worker || watch.guest.Get() != peer || watch.reconciliation_staged ||
                !watch.retaliations || watch.host_hits || watch.projectile.count != 1 ||
                !watch.projectile.alive_after || watch.projectile.after != health || health <= 0. ||
                object_field(worker, STR("LastDamagedMe")) != peer) return "dock_fixture_reconciliation_host_unqualified";
            const auto healthy = max_health->GetPropertyValueInContainer(worker);
            if (!std::isfinite(healthy) || healthy <= health || healthy > 10000.)
                return "dock_fixture_reconciliation_stock_max_unavailable";
            // Prepare a disposable test encounter and let the next real hit apply stock damage.
            enemy_health->SetPropertyValueInContainer(worker, healthy);
            if (enemy_health->GetPropertyValueInContainer(worker) != healthy || !alive->GetPropertyValueInContainer(worker))
                return "dock_fixture_reconciliation_host_health_unverified";
            watch.reconciliation_staged = true;
            return std::format("stock-dock-reconciliation-health\t{:.6f}\t{:.6f}", health, healthy);
        }
        if (!host && request.action == 195 && (verb == "fire" || verb == "fire-reconciliation"))
        {
            const bool reconciliation = verb == "fire-reconciliation";
            const auto worker_lifetime = U::FWeakObjectPtr{worker};
            if (reconciliation)
            {
                if (!dock_reconciliation_fixture_enabled() || health <= dock_guest_reconciliation_health ||
                    !bool_field(worker, STR("bReplicates"), true) || object_field(worker, STR("LastDamagedMe")) != pawn)
                    return "dock_fixture_reconciliation_guest_unqualified";
                enemy_health->SetPropertyValueInContainer(worker, dock_guest_reconciliation_health);
                if (enemy_health->GetPropertyValueInContainer(worker) != dock_guest_reconciliation_health ||
                    !alive->GetPropertyValueInContainer(worker))
                    return "dock_fixture_reconciliation_guest_health_unverified";
            }
            const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(pawn, save, argument, worker);
            if (!shot.accepted)
            {
                // Restore the staged value on a refused input only while the exact body remains at that value.
                if (reconciliation && worker_lifetime.Get() == worker && worker->GetWorld() == world &&
                    alive->GetPropertyValueInContainer(worker) &&
                    enemy_health->GetPropertyValueInContainer(worker) == dock_guest_reconciliation_health)
                    enemy_health->SetPropertyValueInContainer(worker, health);
                return std::string{shot.message};
            }
            auto reply = std::format("stock-dock-shot\t{}\t{}\t{}", shot.sequence, shot.before, shot.after);
            if (reconciliation) reply.append(std::format("\t{:.6f}\t{:.6f}", health, dock_guest_reconciliation_health));
            if (dock_shotgun_fixture_enabled()) reply.append(std::format("\t{}", shot.projectile_births));
            return reply;
        }
        if (!host || request.action != 193 || (verb != "stage" && verb != "retreat"))
            return "dock_fixture_action_unavailable";
        auto* peer = dock_combat_peer(seat, argument);
        if (!peer) return "dock_fixture_waiting_detached_guest";
        auto& watch = dock_combat_watch;
        const bool stage = verb == "stage";
        if (stage ? (watch.world.Get() == world || object_field(worker, STR("CombatTarget")) ||
                     !live(object_field(worker, STR("Controller"))))
                  : (!watch.current() || watch.guest.Get() != peer || watch.worker.Get() != worker))
            return "dock_fixture_worker_or_watch_busy";
        const auto host_point = pawn->K2_GetActorLocation();
        if (std::hypot(host_point.X() - location.X(), host_point.Y() - location.Y()) < 1500.)
            return "dock_fixture_host_too_close";
        auto* capsule = object_field(peer, STR("CapsuleComponent"));
        melee_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* half_size = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        if (!half_size || !floor.qualified()) return "dock_fixture_floor_schema_unavailable";
        height.invoke(capsule);
        const auto half = half_size->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(half) || half < 20.f || half > 150.f) return "dock_fixture_capsule_unavailable";
        const auto old = peer->K2_GetActorLocation();
        const auto rotation = peer->K2_GetActorRotation();
        for (unsigned index = 0; index < 12; ++index)
        {
            const auto angle = static_cast<double>(index) * std::numbers::pi / 6.;
            const auto x = location.X() + 350. * std::cos(angle), y = location.Y() + 350. * std::sin(angle);
            const auto z = floor.ground(peer, pawn, worker, x, y, location.Z() + 100., location.Z() - 175.);
            if (!z || (!stage && std::hypot(x - old.X(), y - old.Y()) < 100.) ||
                !peer->K2_TeleportTo({x, y, *z + half + 3.}, rotation)) continue;
            const auto actual = peer->K2_GetActorLocation();
            if (std::hypot(actual.X() - x, actual.Y() - y, actual.Z() - (*z + half + 3.)) <= 25. &&
                stock_fixture_publish_guest_pose(seat, peer) &&
                (!stage || dock_combat_watch_start(world, pawn, peer, worker, health)))
                return std::format("stock-dock-approach\t{:.6f}\t{:.6f}\t{:.6f}", actual.X(), actual.Y(), actual.Z());
            if (!stock_fixture_restore_guest_pose(seat, peer, old, rotation)) return "dock_fixture_stage_restore_failed";
        }
        return "dock_fixture_no_floor_lane";
    }
}
