// Appended to the isolated stock Pause translation unit when the Dock check is requested.
#include "campaign_npc.hpp"
#include "guest_drop_projection.hpp"
#include "guest_reload_input.hpp"
#include "guest_weapon_registry.hpp"
#include "resident_wallet.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"
#include "../tests/fixtures/native_stock_damage_witness.hpp"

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
    constexpr auto dock_he_grenade_class = STR("/Game/Classes/Equipment/Gren_HE.Gren_HE_C");
    constexpr auto dock_flashbang_class = STR("/Game/Classes/Equipment/Gren_FlashBang.Gren_FlashBang_C");
    constexpr auto dock_flare_projectile = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/"
        "Flare_Projectile_BP.Flare_Projectile_BP_C");

    bool dock_shotgun_fixture_enabled()
    {
        return enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_SHOTGUN_PROOF");
    }

    bool stock_dock_combat_fixture_enabled()
    {
        return zone_fixture_enabled() && (enabled(L"SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF") ||
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_ACID_REJOIN_PROOF"));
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
        U::FWeakObjectPtr spawn, item;
        std::string worker_path;
        std::vector<U::FObjectProperty*> spawned_items;
        Clock::time_point expires;
        U::FFrame* spawn_frame{};
        double hit_before{}, hit_after{};
        unsigned retaliations{}, host_hits{};
        std::vector<std::string> drops;
        DockProjectileHealth projectile;
        bool reconciliation_staged{};

        void update_hits()
        {
            using silverfish::fixture::stock_damage::find_seat;
            host_hits = retaliations = 0;
            if (const auto* seat = find_seat(host.Get()))
                host_hits = static_cast<unsigned>(std::ranges::count(seat->hits, worker_path,
                    &silverfish::fixture::stock_damage::Hit::source));
            if (const auto* seat = find_seat(guest.Get()))
            {
                for (const auto& hit : seat->hits)
                {
                    if (hit.source != worker_path) continue;
                    if (retaliations++ == 0)
                    {
                        hit_before = hit.before;
                        hit_after = hit.after;
                    }
                }
            }
        }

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
            watch.spawn_frame = &frame;
    }

    void dock_combat_post(Iteration&, U::UObject*, U::FFrame& frame, void*)
    {
        auto& watch = dock_combat_watch;
        if (watch.spawn_frame == &frame) watch.spawn_frame = nullptr;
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

    bool dock_combat_watch_start(U::UWorld* world, U::AActor* host, U::AActor* guest, U::AActor* worker)
    {
        auto* spawn = find<U::UFunction>(STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:SpawnLoot"));
        auto* item = find<U::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
        auto* detached = object_field(guest, STR("Save"));
        if (!spawn || spawn->GetNumParms() || spawn->GetReturnProperty() || spawn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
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
        next.spawn = spawn;
        next.item = item;
        next.worker_path = RC::to_utf8_string(worker->GetPathName());
        next.spawned_items = std::move(members);
        next.expires = Clock::now() + std::chrono::seconds{105};
        if (!next.current() || !silverfish::fixture::stock_damage::start(host, guest)) return false;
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

    std::string dock_combat_loadout(U::AActor* pawn, std::string_view verb, std::string_view guid, bool host,
        const U::TCHAR* throwable = nullptr, int utility_slot = 4)
    {
        if (!live(pawn)) return "dock_fixture_waiting_detached_guest";
        auto* save = object_field(pawn, STR("Save"));
        const MerchantItems items;
        auto* equipment = items.array(save, STR("PlayerEquipment"));
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* selection = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        const auto wanted = stock_merchant_identity(guid);
        const bool shotgun = !throwable && dock_shotgun_fixture_enabled();
        const auto* weapon_class = throwable ? throwable : shotgun ? dock_shotgun_class : quick_slot_pistol;
        const std::wstring_view class_path{weapon_class};
        const std::wstring asset{class_path.substr(0, class_path.size() - 2)};
        auto* weapon = load_fixture_item_class(weapon_class, asset.c_str());
        if (!items.valid() || !row || !backpack || !selection || !wanted || !live(weapon) ||
            weapon->GetPathName() != weapon_class) return "dock_fixture_loadout_schema_unavailable";
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64 || pack.Num() < 0 || pack.Num() > stock_merchant_row_limit)
            return "dock_fixture_loadout_stock_layout_unavailable";

        const int weapon_slot = throwable ? utility_slot : shotgun ? 0 : 1;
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
            items.rounds->SetPropertyValueInContainer(staged.get(), throwable ? 2 : shotgun ? 1 : 7);
            row->CopyCompleteValue(slot, staged.get());
            if (!row->Identical(slot, staged.get())) return "dock_fixture_loadout_stock_conversion_unverified";
            type = items.type(slot);
            actual = items.identity(slot);
            seeded = true;
        }
        const auto rounds = items.rounds->GetPropertyValueInContainer(slot);
        if (type != weapon || actual == MerchantGuid{} || (!host && actual != *wanted) ||
            rounds < (throwable || shotgun ? 1 : 4) || rounds > (throwable || shotgun ? 2 : 8))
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

    std::string dock_reload_family(U::AActor* pawn, std::string_view verb, std::string_view kind, std::string_view guid)
    {
        namespace profiles = silverfish::guest_weapon_profiles;
        const profiles::StockAmmo* alternate = kind == "grenade-launcher-buckshot" ? &profiles::forty_mm_buckshot :
            kind == "grenade-launcher-thermo" ? &profiles::forty_mm_thermo :
            kind == "grenade-launcher-flare" ? &profiles::forty_mm_flare :
            kind == "grenade-launcher-gas" ? &profiles::forty_mm_gas : nullptr;
        const auto* unlisted = kind == "stock-pdw900" ? STR("/Game/Classes/Weapons/Wep_PDW900.Wep_PDW900_C") :
            kind == "stock-338-pistol" ? STR("/Game/Classes/Weapons/Wep_338Pistol.Wep_338Pistol_C") : nullptr;
        if (alternate) kind = "grenade-launcher";
        if (kind != "anti-materiel-rifle" && kind != "break-action-50" && kind != "mp28" &&
            kind != "grenade-launcher" && !unlisted)
            return "dock_reload_family_unknown_weapon";
        const auto family = std::ranges::find(profiles::firearms, kind, &profiles::Profile::kind);
        const auto identity = stock_merchant_identity(guid);
        if ((!unlisted && (family == profiles::firearms.end() || !family->ammo)) || !identity || !live(pawn))
            return "dock_reload_family_scope";
        const auto* path = unlisted ? unlisted : family->path;
        const auto* ammunition = unlisted ? nullptr : alternate ? alternate : family->ammo;
        int capacity = unlisted ? 0 : family->capacity;
        if (unlisted)
        {
            const std::wstring_view class_path{path};
            const std::wstring asset{class_path.substr(0, class_path.size() - 2)};
            auto* type = load_fixture_item_class(path, asset.c_str());
            auto* defaults = live(type) ? type->GetClassDefaultObject().Get() : nullptr;
            auto* cap = field<U::FIntProperty>(defaults, STR("MagSize"));
            auto* payload = field<U::FStructProperty>(defaults, STR("AmmoType"));
            auto* ammo_class = payload ? field<U::FClassProperty>(payload->GetStruct().Get(),
                STR("Ammo_Item_9_DC1291D94AB26C3244B369B14FA38582")) : nullptr;
            if (!cap || !ammo_class) return "dock_reload_family_unlisted_defaults";
            capacity = cap->GetPropertyValueInContainer(defaults);
            auto* ammo = ammo_class->GetObjectPropertyValue(ammo_class->ContainerPtrToValuePtr<void>(
                payload->ContainerPtrToValuePtr<void>(defaults)));
            if (!live(ammo) || capacity < 1 || capacity > 4096) return "dock_reload_family_unlisted_ammo";
            const auto ammo_path = ammo->GetPathName();
            const auto stock = std::ranges::find_if(profiles::stock_ammo, [&](const auto* round) {
                return ammo_path == round->item;
            });
            if (stock == profiles::stock_ammo.end()) return "dock_reload_family_unlisted_ammo";
            ammunition = *stock;
        }
        auto reserve_identity = *identity;
        reserve_identity.back() ^= 1;
        auto* save = object_field(pawn, STR("Save"));
        const MerchantItems items;
        auto* equipment = items.array(save, STR("PlayerEquipment"));
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        if (!items.valid() || !row || !backpack || backpack->GetInner() == nullptr)
            return "dock_reload_family_save_schema";
        auto* pack_row = U::CastField<U::FStructProperty>(backpack->GetInner());
        if (!pack_row || pack_row->GetStruct().Get() != row->GetStruct().Get())
            return "dock_reload_family_save_schema";
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper bag(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64 || bag.Num() < 0 || bag.Num() >= stock_merchant_row_limit)
            return "dock_reload_family_save_layout";
        auto* slot = slots.GetRawPtr(0);
        const auto matches = [&] {
            auto* type = items.type(slot);
            return type && type->GetPathName() == path && items.identity(slot) == *identity;
        };
        if (verb == "reload-family-seed")
        {
            if (items.type(slot) || items.identity(slot) != MerchantGuid{}) return "dock_reload_family_primary_occupied";
            for (auto* scan : {&slots, &bag})
                for (int i = 0; i < scan->Num(); ++i)
                    if (const auto existing = items.identity(scan->GetRawPtr(i)); existing == *identity || existing == reserve_identity)
                        return "dock_reload_family_guid_in_use";
            const auto from_stock = [&](const U::TCHAR* path, void* target) {
                const std::wstring_view class_path{path};
                const std::wstring asset{class_path.substr(0, class_path.size() - 2)};
                auto* cls = load_fixture_item_class(path, asset.c_str());
                auto* defaults = live(cls) ? cls->GetClassDefaultObject().Get() : nullptr;
                return defaults && defaults->GetClassPrivate() == cls && defaults->HasAnyFlags(U::RF_ClassDefaultObject) &&
                    silverfish::loot_escrow::convert_stock_item(pawn, defaults, target) && items.type(target) == cls;
            };
            const auto clear = [row](void* data) { row->DestroyAndFreeValue(data); };
            std::unique_ptr<void, decltype(clear)> weapon{row->AllocateAndInitializeValue(), clear};
            std::unique_ptr<void, decltype(clear)> reserve{row->AllocateAndInitializeValue(), clear};
            if (!weapon || !reserve || !from_stock(path, weapon.get()) ||
                !from_stock(ammunition->item, reserve.get()) || object_field(pawn, STR("Save")) != save ||
                items.type(slot) || items.identity(slot) != MerchantGuid{})
                return "dock_reload_family_stock_conversion";
            const int initial = std::max(0, capacity - (unlisted ? 1 : 2));
            const int authored_spare = items.rounds->GetPropertyValueInContainer(reserve.get());
            if (authored_spare < capacity - initial) return "dock_reload_family_stock_reserve";
            const int spare = std::max(authored_spare, capacity - initial + 1);
            auto* ammo_type = U::Cast<U::UClass>(items.type(reserve.get()));
            auto* ammo_defaults = ammo_type ? ammo_type->GetClassDefaultObject().Get() : nullptr;
            if (alternate)
            {
                struct WeaponPayload { U::UScriptStruct* type; void* data; };
                WeaponPayload payload{};
                if (items.payload->GetSize() != sizeof(payload)) return "dock_reload_family_ammo_payload";
                std::memcpy(&payload, items.payload->ContainerPtrToValuePtr<void>(weapon.get()), sizeof(payload));
                auto* weapon_data = find<U::UScriptStruct>(
                    STR("/Game/Classes/Libraries/Structs/WeaponData_Struct.WeaponData_Struct"));
                if (!weapon_data || payload.type != weapon_data || !payload.data)
                    return "dock_reload_family_ammo_payload";
                auto* selected = field<U::FStructProperty>(weapon_data, STR("AmmoType_2_039B4A454BFB079ACA16C3836A743543"));
                auto* definition = field<U::FStructProperty>(ammo_defaults, STR("AmmoType"));
                auto* row_handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
                if (!row_handle || !selected || !definition ||
                    selected->GetStruct().Get() != row_handle || definition->GetStruct().Get() != row_handle)
                    return "dock_reload_family_ammo_payload";
                selected->CopyCompleteValue(selected->ContainerPtrToValuePtr<void>(payload.data),
                    definition->ContainerPtrToValuePtr<void>(ammo_defaults));
            }
            auto* unit_value = field<U::FIntProperty>(ammo_defaults, STR("Value"));
            auto* unit_weight = field<U::FDoubleProperty>(ammo_defaults, STR("Weight"));
            auto* weight = field<U::FDoubleProperty>(row->GetStruct().Get(), STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
            if (!unit_value || !unit_weight || !weight) return "dock_reload_family_reserve_schema";
            const auto price = unit_value->GetPropertyValueInContainer(ammo_defaults);
            const auto mass = unit_weight->GetPropertyValueInContainer(ammo_defaults);
            if (price < 0 || price > INT32_MAX / spare || !std::isfinite(mass * spare) || mass < 0.)
                return "dock_reload_family_reserve_totals";
            items.value->SetPropertyValueInContainer(reserve.get(), spare * price);
            weight->SetPropertyValueInContainer(reserve.get(), spare * mass);
            items.rounds->SetPropertyValueInContainer(reserve.get(), spare);
            items.rounds->SetPropertyValueInContainer(weapon.get(), initial);
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(weapon.get()), identity->data(), sizeof(*identity));
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(reserve.get()), reserve_identity.data(), sizeof(reserve_identity));
            row->CopyCompleteValue(slot, weapon.get());
            bag.InsertValues(0);
            row->CopyCompleteValue(bag.GetRawPtr(0), reserve.get());
            return std::format("stock-dock-reload-family-seeded\t{}\t{}\t{}\t{}\t{}",
                RC::to_utf8_string(path), RC::to_utf8_string(ammunition->item), initial, spare,
                stock_merchant_identity(reserve_identity));
        }
        if (!matches()) return "dock_reload_family_row_unavailable";
        if (verb == "reload-family-state")
        {
            for (int i = 0; i < bag.Num(); ++i)
            {
                auto* entry = bag.GetRawPtr(i);
                if (items.identity(entry) != reserve_identity) continue;
                auto* type = items.type(entry);
                if (!type || type->GetPathName() != ammunition->item) return "dock_reload_family_reserve_changed";
                return std::format("stock-dock-reload-family-state\t{}\t{}",
                    items.rounds->GetPropertyValueInContainer(slot), items.rounds->GetPropertyValueInContainer(entry));
            }
            return "dock_reload_family_reserve_absent";
        }
        auto* held = object_field(pawn, STR("EquipedItem"));
        const bool primary_held = live(held) && held->GetClassPrivate()->GetPathName() == path &&
            melee_items::local_equipped_identity(pawn, held) == guid;
        if (verb == "reload-family-clear")
        {
            if (primary_held) return "dock_reload_family_waiting_previous_slot";
            const auto clear = [row](void* data) { row->DestroyAndFreeValue(data); };
            std::unique_ptr<void, decltype(clear)> empty{row->AllocateAndInitializeValue(), clear};
            if (!empty) return "dock_reload_family_cleanup_storage";
            for (int i = 0; i < bag.Num(); ++i)
                if (items.identity(bag.GetRawPtr(i)) == reserve_identity)
                {
                    auto* type = items.type(bag.GetRawPtr(i));
                    if (!type || type->GetPathName() != ammunition->item) return "dock_reload_family_reserve_changed";
                    bag.RemoveValues(i, 1);
                    break;
                }
            row->CopyCompleteValue(slot, empty.get());
            return "stock-dock-reload-family-cleared";
        }
        if (verb == "reload-family-hold")
            return stock_melee_select(pawn, 0) ? "stock-dock-reload-family-selected" : "dock_reload_family_select_failed";
        if (verb == "reload-family-restore")
        {
            if (!bool_field(pawn, STR("Reloading"), false) || (primary_held && !bool_field(held, STR("Reloading"), false)))
                return "dock_reload_family_waiting_restore";
            return stock_melee_select(pawn, 1) ? "stock-dock-reload-family-selected" : "dock_reload_family_select_failed";
        }
        if (verb == "reload-family-sidearm")
        {
            auto* sidearm = slots.GetRawPtr(1);
            auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
            if (selected && selected->GetPropertyValueInContainer(save) == 1 && live(held) &&
                items.type(sidearm) == held->GetClassPrivate() &&
                melee_items::local_equipped_identity(pawn, held) == stock_merchant_identity(items.identity(sidearm)))
                return "stock-dock-reload-family-restored";
            return "dock_reload_family_waiting_restore";
        }
        if (!primary_held) return "dock_reload_family_waiting_primary";
        if (verb == "reload-family-read")
        {
            auto* ammo = field<U::FIntProperty>(held, STR("Ammo"));
            const auto rounds = items.rounds->GetPropertyValueInContainer(slot);
            return ammo && ammo->GetPropertyValueInContainer(held) == rounds
                ? std::format("stock-dock-reload-family-held\t{}", rounds) : "dock_reload_family_waiting_ammo";
        }
        if (verb == "reload-family-fire" && (kind == "grenade-launcher" || unlisted))
        {
            const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(pawn, save, guid);
            return shot.accepted ? std::format("stock-dock-reload-family-fired\t{}\t{}\t{}\t{}",
                shot.sequence, shot.before, shot.after, shot.projectile_births) : std::string{shot.message};
        }
        if (verb != "reload-family-press") return "dock_reload_family_bad_request";
        for (const auto* block : {STR("IsWeaponBlocked"), STR("UsingItem"), STR("Reloading"), STR("HeadUnderWater"),
                                  STR("IsChangingAmmo"), STR("Wep_HeldAside")})
            if (!bool_field(pawn, block, false))
                return std::format("dock_reload_family_waiting_stock_readiness\t{}", RC::to_utf8_string(block));
        const auto input = silverfish::native_guest_reload_input::probe_ordinary(pawn->GetWorld(), RC::to_utf8_string(pawn->GetFullName()));
        return std::format("stock-dock-reload-family-input\t{}\t{}", input.accepted ? 1 : 0, input.message);
    }

    std::string dock_throwable_input(U::AActor* pawn, const U::TCHAR* type_path, std::string_view guid, bool press)
    {
        auto* item = object_field(pawn, STR("EquipedItem"));
        auto* type = find<U::UClass>(STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C"));
        const U::FName name{STR("Use_Item_Primary"), U::FNAME_Find};
        auto* call = live(item) ? item->GetClassPrivate()->GetFunctionByNameInChain(name) : nullptr;
        auto* held = field<U::FBoolProperty>(call, STR("Held"));
        auto* variance = field<U::FDoubleProperty>(call, STR("VarianceScaler"));
        if (!exact(item, type_path) || melee_items::local_equipped_identity(pawn, item) != guid ||
            !type || !call || call->GetOuterPrivate() != type || call->GetNumParms() != 2 ||
            call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || call->GetReturnProperty() ||
            !held || !variance || held->GetOffset_Internal() != 0 || variance->GetOffset_Internal() != 8 ||
            call->GetParmsSize() != 16 || !held->HasAnyPropertyFlags(U::CPF_Parm) ||
            !variance->HasAnyPropertyFlags(U::CPF_Parm)) return "dock_fixture_flare_wrapper_unavailable";
        alignas(double) std::array<std::byte, 16> params{};
        held->SetPropertyValueInContainer(params.data(), press);
        variance->SetPropertyValueInContainer(params.data(), 1.);
        item->ProcessEvent(call, params.data());
        return "stock-dock-flare-input";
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
                host ? "loadout" : "seed-loadout", argument.substr(0, separator), host, dock_flare_class);
        }
        if (host) return "dock_fixture_flare_wrong_seat";
        if (verb == "flare-equip" || verb == "flare-read")
            return dock_combat_loadout(pawn, verb == "flare-equip" ? "equip" : "read-equipped", argument, false, dock_flare_class);
        if (verb != "flare-press" && verb != "flare-release") return "dock_fixture_flare_arguments";
        return dock_throwable_input(pawn, dock_flare_class, argument, verb == "flare-press");
    }

    std::string dock_equipped_grenade(const Seat& seat, U::AActor* pawn, std::string_view verb, std::string_view argument, bool host)
    {
        const auto suffix = argument.find('|');
        if (suffix == argument.npos) return "dock_fixture_grenade_arguments";
        const auto kind = argument.substr(0, suffix);
        const auto* type = kind == "grenadehe" ? dock_he_grenade_class : kind == "flashbang" ? dock_flashbang_class : nullptr;
        if (!type) return "dock_fixture_grenade_type";
        const auto rest = argument.substr(suffix + 1);
        const auto owner = rest.find('|');
        const auto guid = rest.substr(0, owner);
        if (host != (owner != rest.npos)) return "dock_fixture_grenade_owner";
        const int slot = kind == "grenadehe" ? 4 : 5;
        if (verb == "grenade-loadout")
            return dock_combat_loadout(host ? dock_combat_peer(seat, rest.substr(owner + 1)) : pawn,
                host ? "loadout" : "seed-loadout", guid, host, type, slot);
        if (host) return "dock_fixture_grenade_wrong_seat";
        if (verb == "grenade-equip" || verb == "grenade-read")
            return dock_combat_loadout(pawn, verb == "grenade-equip" ? "equip" : "read-equipped", guid, false, type, slot);
        if (verb != "grenade-press" && verb != "grenade-release") return "dock_fixture_grenade_arguments";
        return dock_throwable_input(pawn, type, guid, verb == "grenade-press");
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

    struct DockBottleWitness
    {
        U::FWeakObjectPtr world, actor, pawn, sound;
        FixtureVector impact;
        unsigned audio{}, particles{};
    };
    DockBottleWitness dock_bottle;

    std::string dock_bottle_fixture(const Seat& seat, U::AActor* pawn, U::UWorld* world,
                                    std::string_view verb, std::string_view kind, bool host)
    {
        namespace calls = silverfish::weather_reflection;
        constexpr auto acid = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_AcidBottle.Prop_AcidBottle");
        constexpr auto booze = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Bottle_Booze01.Prop_Bottle_Booze01");
        constexpr auto light = STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics");
        if (kind != "acid" && kind != "booze") return "dock_bottle_fixture_bad_kind";
        const auto asset = kind == "acid" ? acid : booze;
        const auto type_path = std::wstring{asset} + STR("_C");
        auto* type = host ? load_fixture_item_class(type_path.c_str(), asset) : find<U::UClass>(type_path.c_str());
        if (!type) return "dock_fixture_waiting_bottle_class";
        if (verb == "bottle-stage" && host)
        {
            const auto roster = session::observe_host_roster(world, dock_combat_map, seat.controller.Get(), pawn, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "dock_fixture_waiting_bottle_guest";
            auto* guest = roster.roster->guests.front().pawn;
            if (!live(guest)) return "dock_fixture_waiting_bottle_guest";
            const auto listener = guest->K2_GetActorLocation(), host_position = pawn->K2_GetActorLocation();
            CrateFixtureFloor floor;
            if (!floor.qualified()) return "dock_bottle_fixture_no_floor_trace";
            for (unsigned step = 0; step < 8; ++step)
            {
                const auto angle = step * std::numbers::pi / 4;
                // The entry route can leave the two seats over 80 metres apart.
                const auto x = listener.X() + 650 * std::cos(angle), y = listener.Y() + 650 * std::sin(angle);
                if (std::hypot(x - host_position.X(), y - host_position.Y()) < 400) continue;
                const auto ground = floor.ground(pawn, guest, nullptr, x, y, listener.Z() + 80, listener.Z() - 350);
                if (!ground) continue;
                auto* bottle = stock_weather_spawn(world, pawn, type, U::FVector{x, y, *ground + 120}, 3,
                                                 [](U::AActor*) { return true; });
                if (!bottle) continue;
                auto* mesh = object_field(bottle, STR("PropMesh"));
                calls::Call simulate{mesh, light, 1, 1};
                calls::Call replicate{bottle, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
                calls::Call movement{bottle, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
                if (!exact(mesh, STR("/Script/Engine.StaticMeshComponent")) || mesh->GetOuterPrivate() != bottle ||
                    !bool_field(bottle, STR("DestroyIfBroken"), true) || !simulate.set_bool(STR("bSimulate"), 0, false) ||
                    !replicate.set_bool(STR("bInReplicates"), 0, true) ||
                    !movement.set_bool(STR("bInReplicateMovement"), 0, true))
                {
                    bottle->K2_DestroyActor();
                    return "dock_bottle_fixture_not_breakable";
                }
                simulate.invoke(mesh);
                replicate.invoke(bottle);
                movement.invoke(bottle);
                calls::invoke_empty(bottle, STR("/Script/Engine.Actor:ForceNetUpdate"));
                dock_bottle = {world, bottle, pawn, object_field(bottle, STR("Break_SFX")), {x, y, *ground}};
                const auto staged = bottle->K2_GetActorLocation();
                return std::format("stock-dock-bottle-ready\t{:.4f}\t{:.4f}\t{:.4f}", staged.X(), staged.Y(), staged.Z());
            }
            return "dock_bottle_fixture_no_floor_site";
        }
        if (verb == "bottle-watch" && !host)
        {
            std::vector<U::AActor*> candidates;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, candidates);
            U::AActor* bottle{};
            for (auto* actor : candidates)
            {
                if (!stock_actor(actor, world, 1) || actor->HasAnyFlags(U::RF_WasLoaded) ||
                    !bool_field(actor, STR("Broken"), false)) continue;
                if (bottle) return "dock_bottle_fixture_ambiguous_replica";
                bottle = actor;
            }
            if (!bottle) return "dock_fixture_waiting_bottle_replica";
            auto* sound = object_field(bottle, STR("Break_SFX"));
            if (!live(sound)) return "dock_bottle_fixture_no_stock_sound";
            const auto point = bottle->K2_GetActorLocation();
            const auto listener = pawn->K2_GetActorLocation();
            if (std::hypot(point.X() - listener.X(), point.Y() - listener.Y()) > 2500)
                return "dock_bottle_fixture_outside_listening_range";
            constexpr auto play_sound = STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation");
            constexpr auto spawn_particle = STR("/Script/Niagara.NiagaraFunctionLibrary:SpawnSystemAtLocation");
            static const auto hook = Hooks::RegisterProcessEventPostCallback(
                [](Iteration& call, U::UObject*, U::UFunction* function, void* args) {
                    if (!U::IsInGameThreadRaw() || !dock_bottle.world.Get() || !args ||
                        call.OriginalFunctionCallPrevented() || !function) return;
                    const bool sound_call = function == find<U::UFunction>(play_sound);
                    if (!sound_call && function != find<U::UFunction>(spawn_particle)) return;
                    const auto object_arg = [&](const U::TCHAR* field_name) {
                        auto* argument = field<U::FObjectProperty>(function, field_name);
                        return argument ? argument->GetObjectPropertyValue(argument->ContainerPtrToValuePtr<void>(args)) : nullptr;
                    };
                    auto* location = field<U::FStructProperty>(function, STR("Location"));
                    if (!location || location->GetSize() != sizeof(FixtureVector) ||
                        object_arg(STR("WorldContextObject")) != dock_bottle.pawn.Get() ||
                        (!sound_call && !live(object_arg(STR("ReturnValue"))))) return;
                    FixtureVector point{};
                    std::memcpy(point.data(), location->ContainerPtrToValuePtr<void>(args), sizeof(point));
                    const auto& expected = dock_bottle.impact;
                    if (std::hypot(point[0] - expected[0], point[1] - expected[1], point[2] - expected[2]) >= 100) return;
                    if (sound_call)
                    {
                        auto* sound = object_arg(STR("Sound"));
                        if (sound && sound == dock_bottle.sound.Get()) ++dock_bottle.audio;
                    }
                    else
                    {
                        const auto* system = object_arg(STR("SystemTemplate"));
                        if (system && system->GetPathName() == STR("/Game/Assets/PFX/NI_BrokenBottle_WtLiquid.NI_BrokenBottle_WtLiquid"))
                            ++dock_bottle.particles;
                    }
                }, {false, false, STR("SilverfishCoopPrivate"), STR("Observe stock bottle sound and particles")});
            if (hook == Hooks::ERROR_ID) return "dock_bottle_fixture_audio_hook_unavailable";
            dock_bottle = {world, bottle, pawn, sound, {point.X(), point.Y(), point.Z() - 120}};
            return std::format("stock-dock-bottle-ready\t{:.4f}\t{:.4f}\t{:.4f}", point.X(), point.Y(), point.Z());
        }
        if (dock_bottle.world.Get() != world || dock_bottle.pawn.Get() != pawn) return "dock_bottle_fixture_stale_witness";
        auto* actor = static_cast<U::AActor*>(dock_bottle.actor.Get());
        const bool intact = stock_actor(actor, world, host ? 3 : 1) && actor->GetClassPrivate() == type &&
            bool_field(actor, STR("Broken"), false);
        if (verb == "bottle-local-break" && !host && intact)
        {
            auto* method = actor->GetFunctionByNameInChain(STR("PropBroken"));
            auto* location = field<U::FStructProperty>(method, STR("HitLoc"));
            auto* source = field<U::FObjectProperty>(method, STR("Instigator"));
            const auto position = actor->K2_GetActorLocation();
            struct Args { FixtureVector position; U::AActor* instigator; } args{{position.X(), position.Y(), position.Z()}, pawn};
            if (!method || method->GetNumParms() != 2 || method->GetParmsSize() != sizeof(args) || method->GetReturnProperty() ||
                !location || location->GetOffset_Internal() != 0 || location->GetSize() != sizeof(FixtureVector) ||
                !source || source->GetOffset_Internal() != sizeof(FixtureVector)) return "dock_bottle_fixture_break_schema_unavailable";
            actor->ProcessEvent(method, &args);
            return stock_actor(actor, world, 1) && bool_field(actor, STR("Broken"), false)
                ? "stock-dock-bottle-guest-intact" : "dock_bottle_fixture_guest_broke_prop";
        }
        if (verb == "bottle-impact" && host && intact)
        {
            auto* mesh = object_field(actor, STR("PropMesh"));
            calls::Call simulate{mesh, light, 1, 1};
            constexpr auto bone = sizeof(FixtureVector);
            calls::Call impulse{mesh, STR("/Script/Engine.PrimitiveComponent:AddImpulse"), 3, bone + sizeof(U::FName) + 1};
            if (!simulate.set_bool(STR("bSimulate"), 0, true) ||
                !impulse.structure(STR("Impulse"), 0, bone, STR("/Script/CoreUObject.Vector")) ||
                !impulse.param<U::FNameProperty>(STR("BoneName"), bone, sizeof(U::FName)) ||
                !impulse.set_bool(STR("bVelChange"), bone + sizeof(U::FName), true)) return "dock_bottle_fixture_impact_unavailable";
            simulate.invoke(mesh);
            impulse.copy_at(0, FixtureVector{0, 0, -1800});
            impulse.copy_at(bone, U::FName{});
            impulse.invoke(mesh);
            return "stock-dock-bottle-released";
        }
        if (verb != "bottle-read") return "dock_bottle_fixture_wrong_action";
        unsigned pools{};
        if (auto* pool_type = find<U::UClass>(STR("/Game/Classes/Anomalies/AcidPool_BP.AcidPool_BP_C")); kind == "acid" && pool_type)
        {
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, pool_type, actors);
            for (auto* pool : actors)
            {
                if ((!stock_actor(pool, world, 3) && (host || !stock_actor(pool, world, 1))) ||
                    pool->GetActorEnableCollision() != host || bool_field(pool, STR("FizzledOut"), true)) continue;
                const auto point = pool->K2_GetActorLocation();
                const auto& p = dock_bottle.impact;
                if (std::hypot(point.X() - p[0], point.Y() - p[1], point.Z() - p[2]) < 100) ++pools;
            }
        }
        return std::format("stock-dock-bottle-state\t{}\t{}\t{}\t{}", intact, dock_bottle.audio, dock_bottle.particles, pools);
    }

    struct DockBlastWitness
    {
        U::FWeakObjectPtr world, shooter, worker, toolbox;
        FixtureVector rest{};
    };

    DockBlastWitness dock_blast;

    std::string dock_blast_fixture(const Seat& seat, U::UWorld* world, U::AActor* local, std::string_view verb,
        std::string_view argument)
    {
        namespace reflection = silverfish::weather_reflection;
        auto& witness = dock_blast;
        if (witness.world.Get() != world)
        {
            witness = {};
            witness.world = world;
        }
        if (verb == "blast-clear")
        {
            for (const auto& weak : {witness.worker, witness.toolbox})
                if (auto* actor = U::Cast<U::AActor>(weak.Get()); stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            witness = {world};
            return "stock-dock-blast-cleared";
        }
        if (verb == "blast-stage" || verb == "blast-stage-close" || verb == "blast-stage-gas")
        {
            const auto separator = argument.find('|');
            if (separator == argument.npos || witness.worker.Get() || witness.toolbox.Get())
                return "dock_blast_fixture_invalid_stage";
            const auto impact = melee_player_point(argument.substr(0, separator));
            auto* guest = dock_combat_peer(seat, argument.substr(separator + 1));
            auto* source = find<U::AActor>(dock_combat_worker);
            const std::wstring_view toolbox_path{melee_fixture_prop};
            const std::wstring toolbox_asset{toolbox_path.substr(0, toolbox_path.size() - 2)};
            auto* toolbox_type = load_fixture_item_class(melee_fixture_prop, toolbox_asset.c_str());
            CrateFixtureFloor floor;
            if (!impact || !stock_actor(guest, world, 3) || !source || source->GetWorld() != world ||
                !toolbox_type || !floor.qualified()) return "dock_blast_fixture_stage_unavailable";
            const auto& point = *impact;
            const double worker_distance = verb == "blast-stage-gas" ? 770 : verb == "blast-stage-close" ? 115 : 190;
            const double prop_distance = verb == "blast-stage-close" ? 105 : 130;

            constexpr std::array directions{std::array{1., 0.}, std::array{-1., 0.},
                std::array{0., 1.}, std::array{0., -1.}};
            for (const auto& direction : directions)
            {
                const auto wx = point[0] + worker_distance * direction[0], wy = point[1] + worker_distance * direction[1];
                const auto px = point[0] - prop_distance * direction[0], py = point[1] - prop_distance * direction[1];
                const auto worker_ground = floor.ground(local, guest, nullptr, wx, wy, point[2] + 140, point[2] - 180);
                const auto prop_ground = floor.ground(local, guest, nullptr, px, py, point[2] + 100, point[2] - 120);
                if (!worker_ground || !prop_ground || std::abs(*worker_ground - point[2]) > 50 ||
                    std::abs(*prop_ground - point[2]) > 50) continue;

                const auto transient = [](U::AActor* actor) { actor->SetFlags(U::RF_Transient); return true; };
                auto* worker = stock_weather_spawn(world, local, source->GetClassPrivate(),
                    U::FVector{wx, wy, *worker_ground + 95}, 3, transient);
                if (!worker) continue;
                auto* movement = object_field(worker, STR("CharacterMovement"));
                if (!reflection::invoke_empty(movement, STR("/Script/Engine.CharacterMovementComponent:DisableMovement")))
                {
                    worker->K2_DestroyActor();
                    return "dock_blast_fixture_npc_movement_unavailable";
                }
                auto* prop = stock_weather_spawn(world, local, toolbox_type,
                    U::FVector{px, py, *prop_ground + 35}, 3, transient);
                if (!prop)
                {
                    worker->K2_DestroyActor();
                    continue;
                }
                auto* mesh = object_field(prop, STR("PropMesh"));
                reflection::Call simulate{mesh, STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"), 1, 1};
                if (!exact(mesh, STR("/Script/Engine.StaticMeshComponent")) || mesh->GetOuterPrivate() != prop ||
                    !simulate.set_bool(STR("bSimulate"), 0, true))
                {
                    prop->K2_DestroyActor();
                    worker->K2_DestroyActor();
                    return "dock_blast_fixture_prop_physics_unavailable";
                }
                simulate.invoke(mesh);
                witness = {world, guest, worker, prop};
                return "stock-dock-blast-staged";
            }
            return "dock_blast_fixture_no_floor_near_impact";
        }

        auto* worker = U::Cast<U::AActor>(witness.worker.Get());
        auto* prop = U::Cast<U::AActor>(witness.toolbox.Get());
        auto* health = field<U::FDoubleProperty>(worker, STR("Health"));
        if (!stock_actor(worker, world, 3) || !stock_actor(prop, world, 3) || !health ||
            !stock_actor(U::Cast<U::AActor>(witness.shooter.Get()), world, 3)) return "dock_blast_fixture_no_targets";
        if (verb == "blast-enter-gas")
        {
            const auto center = melee_player_point(argument);
            CrateFixtureFloor floor;
            auto* capsule = object_field(worker, STR("CapsuleComponent"));
            reflection::Call height{capsule,
                STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, sizeof(float)};
            auto* half = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
            if (!center || !half || !floor.qualified()) return "dock_blast_fixture_invalid_gas_entry";
            height.invoke(capsule);
            const auto capsule_half = half->GetPropertyValueInContainer(height.data.data());
            const auto [cx, cy, cz] = *center;
            for (const auto y : {cy + 130., cy - 130.})
            {
                const auto ground = floor.ground(local, worker, nullptr, cx, y, cz + 150., cz - 220.);
                if (ground && worker->K2_TeleportTo({cx, y, *ground + capsule_half + 3.}, worker->K2_GetActorRotation()))
                    return "stock-dock-gas-worker-entered";
            }
            return "dock_blast_fixture_gas_entry_no_floor";
        }
        auto* mesh = object_field(prop, STR("PropMesh"));
        const auto position = zone_fixture_vector(mesh, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        const auto velocity = stock_melee_velocity(mesh);
        if (!position || !velocity) return "dock_blast_fixture_no_prop_sample";
        const auto speed = std::hypot((*velocity)[0], (*velocity)[1], (*velocity)[2]);
        const auto value = health->GetPropertyValueInContainer(worker);
        if (verb == "blast-ready")
        {
            if (speed > 3) return "dock_blast_fixture_waiting_prop_rest";
            if (!std::isfinite(value) || value <= 0 || !bool_field(worker, STR("Alive"), true))
                return "dock_blast_fixture_npc_not_healthy";
            witness.rest = *position;
            return std::format("stock-dock-blast-ready\t{:.5f}", value);
        }
        if (verb != "blast-result") return "dock_blast_fixture_invalid_command";
        const auto displacement = std::hypot((*position)[0] - witness.rest[0], (*position)[1] - witness.rest[1]);
        const bool attributed = object_field(worker, STR("LastDamagedMe")) == witness.shooter.Get();
        return std::format("stock-dock-blast-result\t{:.5f}\t{}\t{}\t{:.5f}\t{:.5f}",
            value, bool_field(worker, STR("Alive"), true) ? 1 : 0, attributed ? 1 : 0, speed, displacement);
    }

    std::optional<bool> dock_gas_overlap(U::UObject* sphere, U::AActor* worker)
    {
        namespace reflection = silverfish::weather_reflection;
        auto* character = find<U::UClass>(STR("/Script/Engine.Character"));
        reflection::Call read{sphere, STR("/Script/Engine.PrimitiveComponent:GetOverlappingActors"), 2, 0x18};
        auto* out = read.param<U::FArrayProperty>(STR("OverlappingActors"), 0, 0x10);
        auto* inner = out ? U::CastField<U::FObjectProperty>(out->GetInner()) : nullptr;
        auto* filter = read.param<U::FClassProperty>(STR("ClassFilter"), 0x10, sizeof(void*));
        if (!character || !inner || !filter || !out->HasAnyPropertyFlags(U::CPF_OutParm) ||
            inner->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor"))) return {};
        out->InitializeValue_InContainer(read.data.data());
        filter->SetObjectPropertyValue(filter->ContainerPtrToValuePtr<void>(read.data.data()), character);
        read.invoke(sphere);
        U::FScriptArrayHelper hits(out, out->ContainerPtrToValuePtr<void>(read.data.data()));
        bool found{};
        for (int i = 0; i < hits.Num(); ++i)
            if (inner->GetObjectPropertyValue(hits.GetRawPtr(i)) == worker)
            {
                found = true;
                break;
            }
        out->DestroyValue_InContainer(read.data.data());
        return found;
    }

    std::string dock_launcher_payload(const Seat& seat, U::AActor* pawn, std::string_view verb,
        std::string_view kind, bool host)
    {
        namespace profiles = silverfish::guest_weapon_profiles;
        namespace props = silverfish::native_stock_prop_motion;
        const auto split = kind.find('|');
        unsigned reference{};
        if (split != kind.npos)
        {
            const auto encoded = kind.substr(split + 1);
            const auto [end, error] = std::from_chars(encoded.data(), encoded.data() + encoded.size(), reference);
            if (error != std::errc{} || end != encoded.data() + encoded.size() || !reference)
                return "dock_payload_fixture_bad_reference";
            kind = kind.substr(0, split);
        }
        if (!stock_reload_fixture_enabled() || (kind != "flare" && kind != "gas"))
            return "dock_payload_fixture_scope";
        const bool flare = kind == "flare";
        const auto* body_class = flare
            ? STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Flare_40mm.Prop_Flare_40mm_C")
            : STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_GasGren_40mm.Prop_GasGren_40mm_C");
        auto* world = pawn->GetWorld();
        static U::FWeakObjectPtr active_world;
        struct PayloadLaunch
        {
            U::FWeakObjectPtr source;
            bool staged{};
        };
        static std::array<PayloadLaunch, 2> launches;
        auto& launch = launches[flare ? 0 : 1];
        struct GasExposure
        {
            U::FWeakObjectPtr player, save;
            U::FVector origin{};
            U::FRotator facing{};
            double health{}, regen{};
        };
        static GasExposure exposure;
        if (active_world.Get() != world)
        {
            active_world = world;
            launches = {};
            exposure = {};
        }
        if (verb == "payload-launch" && host)
        {
            if (launch.source.Get() || launch.staged) return "dock_payload_fixture_active";
            const auto* projectile = flare ? profiles::forty_mm_flare.projectile : profiles::forty_mm_gas.projectile;
            const std::wstring_view class_path{projectile};
            const std::wstring asset{class_path.substr(0, class_path.size() - 2)};
            auto* type = load_fixture_item_class(projectile, asset.c_str());
            CrateFixtureFloor floor;
            if (!type || !floor.qualified()) return "dock_payload_fixture_launch_schema";
            const auto origin = pawn->K2_GetActorLocation();
            const bool rejoin = session::world_package(world) != dock_combat_map;
            const double distance = rejoin ? (flare ? -3200. : 3200.) : 900.;
            constexpr std::array directions{std::array{1., 0.}, std::array{-1., 0.},
                std::array{0., 1.}, std::array{0., -1.}};
            for (const auto& direction : directions)
            {
                const auto x = origin.X() + distance * direction[0], y = origin.Y() + distance * direction[1];
                const auto lower = rejoin ? 1100. : 460.;
                const auto height = floor.ground(pawn, nullptr, nullptr, x, y, origin.Z() + 280, origin.Z() - lower);
                if (!height) continue;
                auto* shot = stock_weather_spawn(world, pawn, type, U::FVector{x, y, *height + 250}, 1,
                    [pawn](U::AActor* actor) {
                        auto* velocity = field<U::FStructProperty>(actor, STR("Velocity"));
                        auto* instigator = field<U::FObjectProperty>(actor, STR("Instigator"));
                        if (!velocity || velocity->GetSize() != sizeof(FixtureVector) ||
                            velocity->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
                            !instigator || !pawn->IsA(instigator->GetPropertyClass().Get())) return false;
                        const FixtureVector down{0, 0, -1800};
                        std::memcpy(velocity->ContainerPtrToValuePtr<void>(actor), down.data(), sizeof(down));
                        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), pawn);
                        actor->SetFlags(U::RF_Transient);
                        return true;
                    });
                if (!shot) return "dock_payload_fixture_spawn_failed";
                launch = {shot, true};
                return "stock-dock-payload-launched";
            }
            return "dock_payload_fixture_floor_unavailable";
        }

        auto* type = find<U::UClass>(body_class);
        std::vector<U::AActor*> actors;
        if (type) U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        U::AActor* child{};
        unsigned predicted{};
        for (auto* actor : actors)
        {
            if (!live(actor) || actor->GetClassPrivate() != type || actor->HasAnyFlags(U::RF_WasLoaded)) continue;
            if (!host && stock_actor(actor, world, 3)) ++predicted;
            if (!stock_actor(actor, world, host ? 3 : 1)) continue;
            if (child) return "dock_payload_fixture_duplicate";
            child = actor;
        }
        if (verb == "payload-local")
            return !host && predicted == 1 && !child ? "stock-dock-payload-local" : "dock_payload_fixture_waiting_prediction";
        if (verb == "payload-absent")
            return !child && !predicted ? "stock-dock-payload-absent" : "dock_payload_fixture_unexpected_actor";
        if (flare && host && verb == "payload-rest")
        {
            if (!launch.staged) return "dock_payload_fixture_wrong_launch";
            if (!child || !bool_field(child, STR("HitGround"), true)) return "dock_payload_fixture_waiting_flare_contact";
            auto* mesh = object_field(child, STR("PropMesh"));
            namespace reflection = silverfish::weather_reflection;
            reflection::Call simulate{mesh, STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"), 1, 1};
            if (!live(mesh) || mesh->GetOuterPrivate() != child || object_field(child, STR("RootComponent")) != mesh ||
                !simulate.set_bool(STR("bSimulate"), 0, false)) return "dock_payload_fixture_flare_rest_unavailable";
            // Keep this trial in the stock effect graph long enough to observe
            // its fade. A canister falling out of the level is a separate case.
            simulate.invoke(mesh);
            return reflection::read_bool(mesh, STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics")) == false
                ? "stock-dock-flare-resting" : "dock_payload_fixture_flare_rest_unavailable";
        }
        if (flare && verb == "payload-phase")
        {
            if (!child) return "stock-dock-payload-gone";
            std::array<float, 2> levels{};
            std::size_t index = 0;
            for (const auto name : {STR("PointLight"), STR("PointLight1")})
            {
                auto* light = object_field(child, name);
                auto* intensity = field<U::FFloatProperty>(light, STR("Intensity"));
                if (!exact(light, STR("/Script/Engine.PointLightComponent")) || light->GetOuterPrivate() != child || !intensity)
                    return "dock_payload_fixture_flare_light";
                levels[index++] = intensity->GetPropertyValueInContainer(light);
            }
            if (!std::ranges::all_of(levels, [](float level) { return std::isfinite(level) && level >= 0.f; }))
                return "dock_payload_fixture_flare_phase";
            const auto point = child->K2_GetActorLocation();
            return std::format("stock-dock-flare-phase\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{}",
                levels[0], levels[1], point.X(), point.Y(), point.Z(), bool_field(child, STR("HitGround"), true));
        }
        if (!flare && verb == "payload-phase")
        {
            if (!child) return "dock_payload_fixture_waiting_child";
            auto* mount = object_field(child, STR("PoisonGass_Sphere_BP"));
            auto* cloud = object_field(mount, STR("ChildActor"));
            if (!live(mount) || !live(cloud)) return "stock-dock-gas-retired";
            return bool_field(cloud, STR("GasActive"), true) ? "stock-dock-gas-active" : "stock-dock-gas-inactive";
        }
        if (!flare && host && verb == "payload-gas-anchor")
        {
            auto* adopted = props::resolve_runtime_reference(world, silverfish::native_save_scope::selected_id(), reference);
            if (!child || adopted != child) return "dock_payload_fixture_wrong_adoption";
            auto* mesh = object_field(child, STR("PropMesh"));
            silverfish::weather_reflection::Call simulate{mesh,
                STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"), 1, 1};
            if (!live(mesh) || mesh->GetOuterPrivate() != child || !simulate.set_bool(STR("bSimulate"), 0, false))
                return "dock_payload_fixture_anchor_unavailable";
            simulate.invoke(mesh);
            const auto point = child->K2_GetActorLocation();
            return std::format("stock-dock-gas-anchor\t{:.4f},{:.4f},{:.4f}", point.X(), point.Y(), point.Z());
        }
        if (!flare && host && verb == "payload-gas-worker")
        {
            auto* adopted = props::resolve_runtime_reference(world, silverfish::native_save_scope::selected_id(), reference);
            auto* worker = U::Cast<U::AActor>(dock_blast.worker.Get());
            auto* cloud = object_field(object_field(child, STR("PoisonGass_Sphere_BP")), STR("ChildActor"));
            auto* sphere = object_field(cloud, STR("Sphere"));
            auto* health = field<U::FDoubleProperty>(worker, STR("Health"));
            const auto center = zone_fixture_vector(sphere, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!child || adopted != child || dock_blast.world.Get() != world || !stock_actor(worker, world, 3) ||
                !cloud || !health || !center) return "dock_payload_fixture_worker_sample_unavailable";
            const auto overlap = dock_gas_overlap(sphere, worker);
            const auto at = worker->K2_GetActorLocation();
            const auto& [x, y, z] = *center;
            auto* attacker = object_field(worker, STR("LastDamagedMe"));
            return std::format("stock-dock-gas-worker\t{:.6f}\t{}\t{}\t{}\t{:.4f}\t{}",
                health->GetPropertyValueInContainer(worker), bool_field(worker, STR("Alive"), true),
                attacker == dock_blast.shooter.Get(), overlap ? (*overlap ? "overlap" : "outside") : "schema-unavailable",
                std::hypot(at.X() - x, at.Y() - y, at.Z() - z),
                live(attacker) ? RC::to_utf8_string(attacker->GetPathName()) : "-");
        }
        if (!flare && host && verb == "payload-expose")
        {
            auto* adopted = props::resolve_runtime_reference(world, silverfish::native_save_scope::selected_id(), reference);
            auto* cloud = object_field(object_field(child, STR("PoisonGass_Sphere_BP")), STR("ChildActor"));
            auto* sphere = object_field(cloud, STR("Sphere"));
            auto* save = object_field(pawn, STR("Save"));
            auto* regen = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
            const auto center = zone_fixture_vector(sphere, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            const auto health = dock_player_health(pawn);
            auto* capsule = object_field(pawn, STR("CapsuleComponent"));
            silverfish::weather_reflection::Call height{capsule,
                STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, sizeof(float)};
            auto* half = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
            CrateFixtureFloor floor;
            if (!child || adopted != child || exposure.player.Get() || !regen || !center ||
                !health || *health < 40 || !half || !floor.qualified()) return "dock_payload_fixture_exposure_unavailable";
            height.invoke(capsule);
            const auto capsule_half = half->GetPropertyValueInContainer(height.data.data());
            const auto [cx, cy, cz] = *center;
            const auto x = cx + 55;
            const auto z = floor.ground(pawn, nullptr, child, x, cy, cz + 150, cz - 220);
            if (!z) return "dock_payload_fixture_exposure_no_ground";
            if (!silverfish::fixture::stock_damage::start(pawn))
                return "dock_payload_fixture_exposure_damage_witness";
            const auto original = pawn->K2_GetActorLocation();
            const auto facing = pawn->K2_GetActorRotation();
            if (!pawn->K2_TeleportTo({x, cy, *z + capsule_half + 3.}, facing)) return "dock_payload_fixture_exposure_position";
            exposure = {pawn, save, original, facing, *health, regen->GetPropertyValueInContainer(save)};
            return "stock-dock-gas-exposed";
        }
        if (!flare && host && (verb == "payload-vitals" || verb == "payload-restore"))
        {
            auto* save = exposure.save.Get();
            auto* hp = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
            auto* regen = field<U::FDoubleProperty>(save, STR("PlayerRegen"));
            const auto* witness = silverfish::fixture::stock_damage::find_seat(pawn);
            if (exposure.player.Get() != pawn || object_field(pawn, STR("Save")) != save || !hp || !regen || !witness)
                return "dock_payload_fixture_exposure_unbound";
            if (verb == "payload-vitals")
                return std::format("stock-dock-gas-vitals\t{:.6f}\t{:.6f}\t{}",
                    hp->GetPropertyValueInContainer(save), regen->GetPropertyValueInContainer(save),
                    silverfish::fixture::stock_damage::describe(*witness));
            if (!pawn->K2_TeleportTo(exposure.origin, exposure.facing))
                return "dock_payload_fixture_exposure_restore_position";
            hp->SetPropertyValueInContainer(save, exposure.health);
            regen->SetPropertyValueInContainer(save, exposure.regen);
            exposure = {};
            return "stock-dock-gas-restored";
        }
        if (verb == "payload-clear-adopted" && host)
        {
            auto* adopted = props::resolve_runtime_reference(world, silverfish::native_save_scope::selected_id(), reference);
            if (!child || adopted != child) return "dock_payload_fixture_wrong_adoption";
            child->K2_DestroyActor();
            return "stock-dock-payload-cleared";
        }
        if (verb == "payload-clear" && host)
        {
            if (!launch.staged) return "dock_payload_fixture_wrong_launch";
            if (stock_actor(child, world, 3)) child->K2_DestroyActor();
            if (auto* source = U::Cast<U::AActor>(launch.source.Get()); stock_actor(source, world, 3)) source->K2_DestroyActor();
            launch = {};
            return "stock-dock-payload-cleared";
        }
        if (verb == "payload-gone") return child ? "dock_payload_fixture_waiting_retirement" : "stock-dock-payload-gone";
        if (verb != "payload-read" && verb != "payload-handoff") return "dock_payload_fixture_unknown_action";
        if (!child) return "dock_payload_fixture_waiting_child";
        if (!props::runtime_body(world, child, host))
            return std::format("dock_payload_fixture_waiting_channel\t{}\t{}\t{}",
                RC::to_utf8_string(child->GetPathName()),
                bool_field(child, STR("bReplicates"), true), bool_field(child, STR("bReplicateMovement"), true));
        const auto id = host ? 0 : props::guest_runtime_reference(world, seat.connection.Get(), child);
        if (!host && !id) return "dock_payload_fixture_waiting_reference";
        if (verb == "payload-handoff" && (host || predicted || reference != id))
            return "dock_payload_fixture_waiting_handoff";
        auto* effect = object_field(child, flare ? STR("PointLight") : STR("NI_PoisonGass_Jet"));
        if (!live(effect) || effect->GetOuterPrivate() != child) return "dock_payload_fixture_effect_missing";
        const auto location = child->K2_GetActorLocation();
        return std::format("stock-dock-payload\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}", kind, id,
            location.X(), location.Y(), location.Z());
    }

    std::string dock_throwable_blast_fixture(U::UWorld* world, U::AActor* pawn, std::string_view kind)
    {
        constexpr auto he = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/"
            "HE_Nade_Projectile_BP.HE_Nade_Projectile_BP_C");
        constexpr auto flash = STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/"
            "FlashBang_Projectile_BP.FlashBang_Projectile_BP_C");
        const bool custom = kind == "grenadeauthored";
        if (kind != "grenadehe" && kind != "flashbang" && !custom) return "dock_throwable_blast_unknown_kind";
        const auto* path = kind == "flashbang" ? flash : he;
        const std::wstring_view class_path{path};
        const std::wstring asset{class_path.substr(0, class_path.size() - 2)};
        auto* type = load_fixture_item_class(path, asset.c_str());
        CrateFixtureFloor floor;
        if (!type || !floor.qualified()) return "dock_throwable_blast_schema";
        const auto origin = pawn->K2_GetActorLocation();
        constexpr std::array directions{std::array{1., 0.}, std::array{-1., 0.},
            std::array{0., 1.}, std::array{0., -1.}};
        for (const auto& direction : directions)
        {
            const auto x = origin.X() + 2700 * direction[0], y = origin.Y() + 2700 * direction[1];
            const auto height = floor.ground(pawn, nullptr, nullptr, x, y, origin.Z() + 210, origin.Z() - 700);
            if (!height) continue;
            const auto point = U::FVector{x, y, *height + 25};
            auto* grenade = stock_weather_spawn(world, pawn, type, point, 1, [pawn, custom](U::AActor* actor) {
                auto* fuse = field<U::FFloatProperty>(actor, STR("FuseTime"));
                auto* instigator = field<U::FObjectProperty>(actor, STR("Instigator"));
                if (!fuse || !instigator || !pawn->IsA(instigator->GetPropertyClass().Get())) return false;
                fuse->SetPropertyValueInContainer(actor, 1.25f);
                instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), pawn);
                if (custom)
                {
                    // An unlisted combination of installed assets exercises the mounted-content path.
                    auto* sound = find<U::UObject>(STR("/Game/Assets/Sounds/MetaSounds/MS_Grenade01.MS_Grenade01"));
                    auto* sound_field = field<U::FObjectProperty>(actor, STR("SFX"));
                    if (!sound || !sound_field || !sound->IsA(sound_field->GetPropertyClass().Get())) return false;
                    sound_field->SetObjectPropertyValue(sound_field->ContainerPtrToValuePtr<void>(actor), sound);
                }
                actor->SetFlags(U::RF_Transient);
                return true;
            });
            if (!grenade) return "dock_throwable_blast_spawn_failed";
            return std::format("stock-dock-throwable-blast\t{}\t{:.3f}\t{:.3f}\t{:.3f}",
                RC::to_utf8_string(grenade->GetPathName()), point.X(), point.Y(), point.Z());
        }
        return "dock_throwable_blast_no_floor";
    }


    U::FWeakObjectPtr stock_acid_rejoin_pool;

    std::string stock_acid_rejoin_fixture(U::UWorld* world, U::AActor* pawn, bool host,
                                         std::string_view verb, std::string_view argument)
    {
        namespace reflection = silverfish::weather_reflection;
        constexpr auto path = STR("/Game/Classes/Anomalies/AcidPool_BP.AcidPool_BP_C");
        constexpr auto asset = STR("/Game/Classes/Anomalies/AcidPool_BP.AcidPool_BP");
        if (verb == "acid-stage" && host)
        {
            if (stock_acid_rejoin_pool.Get()) return "acid_fixture_pool_already_staged";
            auto* type = load_fixture_item_class(path, asset);
            auto* fizzle = type ? type->GetFunctionByNameInChain(U::FName{STR("FizzleOut"), U::FNAME_Find}) : nullptr;
            CrateFixtureFloor ground;
            if (!type || !fizzle || fizzle->GetOuterPrivate() != type ||
                fizzle->GetNumParms() || fizzle->GetParmsSize() || fizzle->GetReturnProperty() ||
                fizzle->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !ground.qualified())
                return "acid_fixture_stage_unavailable";
            const auto origin = pawn->K2_GetActorLocation();
            for (unsigned direction = 0; direction < 8; ++direction)
            {
                const double angle = direction * std::numbers::pi / 4.;
                const double x = origin.X() + 680. * std::cos(angle), y = origin.Y() + 680. * std::sin(angle);
                const auto floor = ground.ground(pawn, nullptr, nullptr, x, y, origin.Z() + 50., origin.Z() - 360.);
                if (!floor) continue;
                auto* actor = stock_weather_spawn(world, pawn, type, U::FVector{x, y, *floor + 4.}, 3,
                    [](U::AActor* pending) { pending->SetFlags(U::RF_Transient); return true; });
                if (!actor) continue;
                stock_acid_rejoin_pool = actor;
                actor->ProcessEvent(fizzle, nullptr);
                if (stock_acid_rejoin_pool.Get() != actor) return "acid_fixture_stock_pool_destroyed";
                const auto point = actor->K2_GetActorLocation();
                return std::format("stock-acid-staged\tspawned_{}\t{:.3f},{:.3f},{:.3f}",
                    RC::to_utf8_string(actor->GetFName().ToString()), point.X(), point.Y(), point.Z());
            }
            return "acid_fixture_no_floor";
        }
        if (verb == "acid-clear" && host)
        {
            auto* actor = U::Cast<U::AActor>(stock_acid_rejoin_pool.Get());
            if (live(actor) && actor->GetWorld() == world && exact(actor, path)) actor->K2_DestroyActor();
            stock_acid_rejoin_pool.Reset();
            return "stock-acid-cleared";
        }
        if (verb != "acid-read") return "acid_fixture_invalid_verb";
        const auto point = melee_player_point(argument);
        auto* type = find<U::UClass>(path);
        if (!point) return "acid_fixture_invalid_position";
        if (!type) return "stock-acid-pool-absent";
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        U::AActor* matched{};
        for (auto* actor : actors)
        {
            if (!live(actor) || actor->GetClassPrivate() != type || actor->GetWorld() != world ||
                bool_field(actor, STR("bActorIsBeingDestroyed"), true) ||
                actor->HasAnyFlags(U::RF_WasLoaded)) continue;
            const auto location = actor->K2_GetActorLocation();
            if (std::hypot(location.X() - (*point)[0], location.Y() - (*point)[1], location.Z() - (*point)[2]) > 1.)
                continue;
            if (matched) return "acid_fixture_duplicate_pool";
            matched = actor;
        }
        if (!matched) return "stock-acid-pool-absent";
        if (host && matched != stock_acid_rejoin_pool.Get()) return "acid_fixture_wrong_host_pool";
        auto* dot = object_field(matched, STR("DotVolume"));
        const auto active = melee_calls::flag(dot, STR("DotActive"));
        const auto extinguished = melee_calls::flag(matched, STR("FizzledOut"));
        const auto hidden = melee_calls::flag(matched, STR("bHidden"));
        const auto sizzle = reflection::read_bool(object_field(matched, STR("Sizzle_SFX")), STR("/Script/Engine.AudioComponent:IsPlaying"));
        if (!active || !extinguished || !hidden || !sizzle) return "acid_fixture_pool_schema_unavailable";
        return std::format("stock-acid-pool\t{}\t{}\t{}\t{}\t{}", *extinguished, *active, *hidden,
            matched->GetActorEnableCollision(), *sizzle);
    }

    U::FWeakObjectPtr dock_machine;
    U::FWeakObjectPtr dock_machine_guest;
    struct DockGaragePose
    {
        U::FWeakObjectPtr actor, mesh, target;
        FixtureVector position, rotation;
        std::uint8_t mobility{};
        bool target_collision{};
    } dock_garage;

    bool dock_garage_mobility(U::UObject* mesh, std::uint8_t value)
    {
        melee_calls::Call change{mesh, STR("/Script/Engine.SceneComponent:SetMobility"), 1, 1};
        if (!change.param<U::FByteProperty>(STR("NewMobility"), 0, 1)) return false;
        change.copy_at(0, value);
        change.invoke(mesh);
        return true;
    }

    bool restore_dock_garage(U::UWorld* world)
    {
        auto* actor = U::Cast<U::AActor>(dock_garage.actor.Get());
        auto* mesh = dock_garage.mesh.Get();
        auto* target = U::Cast<U::AActor>(dock_garage.target.Get());
        if (stock_actor(target, world, 3)) target->SetActorEnableCollision(dock_garage.target_collision);
        if (!stock_actor(actor, world, 3) || !live(mesh) || mesh->GetOuterPrivate() != actor) return false;
        if (!silverfish::native_actor_pose::set_location_rotation(actor, dock_garage.position, dock_garage.rotation) ||
            !dock_garage_mobility(mesh, dock_garage.mobility)) return false;
        dock_garage = {};
        return true;
    }

    U::UObject* dock_trace_projectile(U::AActor* pawn, const FixtureVector& start, const FixtureVector& end)
    {
        const CrateFixtureFloor schema;
        auto* channel = field<U::FByteProperty>(schema.trace, STR("TraceChannel"));
        auto* complex = field<U::FBoolProperty>(schema.trace, STR("bTraceComplex"));
        auto* component = field<U::FWeakObjectProperty>(schema.hit_type, STR("Component"));
        if (!schema.qualified() || !channel || !complex || !component) return nullptr;
        alignas(16) std::array<std::byte, 512> args{};
        schema.hit->InitializeValue_InContainer(args.data());
        schema.ignore->InitializeValue_InContainer(args.data());
        schema.context->SetObjectPropertyValue(schema.context->ContainerPtrToValuePtr<void>(args.data()), pawn);
        std::memcpy(schema.start->ContainerPtrToValuePtr<void>(args.data()), start.data(), sizeof(start));
        std::memcpy(schema.end->ContainerPtrToValuePtr<void>(args.data()), end.data(), sizeof(end));
        channel->SetPropertyValueInContainer(args.data(), 2);
        complex->SetPropertyValueInContainer(args.data(), true);
        schema.self->SetPropertyValueInContainer(args.data(), true);
        schema.library->ProcessEvent(schema.trace, args.data());
        auto* result = schema.found->GetPropertyValueInContainer(args.data())
            ? component->GetPropertyValueInContainer(schema.hit->ContainerPtrToValuePtr<void>(args.data())).Get() : nullptr;
        schema.ignore->DestroyValue_InContainer(args.data());
        schema.hit->DestroyValue_InContainer(args.data());
        return result;
    }

    std::string block_dock_projectile(U::UWorld* world, U::AActor* pawn, U::AActor* target, std::string_view argument)
    {
        const auto divider = argument.find('|');
        const auto start = melee_player_point(argument.substr(0, divider));
        const auto impact = divider == argument.npos ? std::nullopt : melee_player_point(argument.substr(divider + 1));
        if (!start || !impact || !stock_actor(target, world, 3) || dock_garage.actor.Get())
            return "dock_garage_fixture_invalid_ray";
        const auto size = std::hypot((*impact)[0] - (*start)[0], (*impact)[1] - (*start)[1], (*impact)[2] - (*start)[2]);
        if (size < 125. || size > 600.) return "dock_garage_fixture_ray_length";
        auto* actor = find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.StaticMeshActor_347"));
        auto* mesh = object_field(actor, STR("StaticMeshComponent"));
        auto* model = object_field(mesh, STR("StaticMesh"));
        auto* mobility = field<U::FByteProperty>(mesh, STR("Mobility"));
        if (!stock_actor(actor, world, 3) || !actor->HasAnyFlags(U::RF_WasLoaded) || !live(mesh) ||
            mesh->GetOuterPrivate() != actor || !live(model) || model->GetFName() != U::FName{STR("SM_Bld_Door_Garage_02")} || !mobility)
            return "dock_garage_fixture_panel_unavailable";

        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        constexpr auto bounds_path = STR("/Script/Engine.KismetSystemLibrary:GetComponentBounds");
        auto* method = find<U::UFunction>(bounds_path);
        if (!method) return "dock_garage_fixture_bounds_unavailable";
        melee_calls::Call bounds{library, bounds_path, 4, method->GetParmsSize(), true};
        constexpr auto vector = STR("/Script/CoreUObject.Vector");
        auto* component = bounds.param<U::FObjectProperty>(STR("Component"), 0, sizeof(void*));
        const auto* component_type = component ? component->GetPropertyClass().Get() : nullptr;
        auto* origin = bounds.structure(STR("Origin"), 8, sizeof(FixtureVector), vector);
        if (!component_type || !mesh->IsA(component_type) || !origin || !origin->HasAnyPropertyFlags(U::CPF_OutParm))
            return std::format("dock_garage_fixture_bounds_unavailable\t{}\t{}\t{}", method->GetNumParms(),
                method->GetParmsSize(), component_type != nullptr);
        bounds.copy_at(0, mesh);
        bounds.invoke(library);
        FixtureVector center{};
        std::memcpy(center.data(), bounds.data.data() + 8, sizeof(center));
        const auto original = actor->K2_GetActorLocation();
        const auto rotation = actor->K2_GetActorRotation();
        dock_garage = {actor, mesh, target, {original.X(), original.Y(), original.Z()},
            {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()}, mobility->GetPropertyValueInContainer(mesh),
            target->GetActorEnableCollision()};
        if (!dock_garage_mobility(mesh, 2))
        {
            dock_garage = {};
            return "dock_garage_fixture_mobility_unavailable";
        }
        FixtureVector direction{};
        for (std::size_t axis = 0; axis < direction.size(); ++axis)
            direction[axis] = ((*impact)[axis] - (*start)[axis]) / size;
        const auto along = [&direction](FixtureVector point, double offset) {
            for (std::size_t axis = 0; axis < point.size(); ++axis) point[axis] += direction[axis] * offset;
            return point;
        };
        const auto target_location = target->K2_GetActorLocation();
        const FixtureVector target_center{target_location.X(), target_location.Y(), target_location.Z()};
        auto shifted_center = target_center;
        shifted_center[2] += std::clamp((*impact)[2] - target_center[2], -70., 70.);
        const auto misses_target = [&](const FixtureVector& point, double radius) {
            auto* hit = dock_trace_projectile(pawn, along(point, -radius), along(point, radius));
            return !hit || hit->GetOuterPrivate() != target;
        };
        auto moved = along(*impact, -.6 * size);
        for (std::size_t axis = 0; axis < moved.size(); ++axis)
            moved[axis] += dock_garage.position[axis] - center[axis];
        if (silverfish::native_actor_pose::set_location_rotation(actor, moved, dock_garage.rotation) &&
            dock_trace_projectile(pawn, *start, *impact) == mesh)
        {
            // The stock shot has already hit on the guest. Remove the host
            // hit shape during receipt to force the contact fallback as well.
            target->SetActorEnableCollision(false);
            if (!target->GetActorEnableCollision() && misses_target(*impact, 12.) && misses_target(*impact, 60.) &&
                misses_target(shifted_center, 120.) && misses_target(target_center, 120.))
                return "stock-dock-garage-contact-blocked";
        }
        return restore_dock_garage(world) ? "dock_garage_fixture_panel_did_not_block" : "dock_garage_fixture_restore_failed";
    }

    std::string dock_machine_fixture(U::UWorld* world, U::AActor* pawn, U::UObject* save, bool host,
        std::string_view verb, std::string_view argument)
    {
        namespace npcs = silverfish::campaign_npc;
        auto* actor = U::Cast<U::AActor>(dock_machine.Get());
        if (host && verb == "machine-garage-block") return block_dock_projectile(world, pawn, actor, argument);
        if (host && verb == "machine-garage-restore")
            return restore_dock_garage(world) ? "stock-dock-garage-restored" : "dock_garage_fixture_restore_failed";
        if (host && verb == "machine-clear")
        {
            if (stock_actor(actor, world, 3)) actor->K2_DestroyActor();
            dock_machine.Reset();
            return "stock-dock-machine-cleared";
        }
        if (host && verb == "machine-stage")
        {
            const auto* path = argument == "drone" ? STR("/Game/Classes/NPCs/NPC_Drones/NPC_Drone.NPC_Drone_C")
                : argument == "turret" ? STR("/Game/Classes/NPCs/Turret_MechGun_01_BP.Turret_MechGun_01_BP_C") : nullptr;
            if (!path) return "dock_machine_fixture_unknown_class";
            if (!stock_actor(actor, world, 3))
            {
                auto* type = load_simmi_script_class(path);
                actor = stock_weather_spawn(world, pawn, type, U::FVector{2130., -5091., argument == "drone" ? 1225. : 1135.},
                    1, [](U::AActor* staged) {
                        staged->SetFlags(U::RF_Transient);
                        auto* relevant = field<U::FBoolProperty>(staged, STR("bAlwaysRelevant"));
                        if (!relevant) return false;
                        relevant->SetPropertyValueInContainer(staged, true);
                        return true;
                    });
                if (!stock_actor(actor, world, 3) || !npcs::is_spawned_stock_npc(actor))
                    return "dock_machine_fixture_spawn_failed";
                dock_machine = actor;
                actor->SetActorTickEnabled(false);
                silverfish::weather_reflection::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
            if (actor->GetClassPrivate()->GetPathName() != path) return "dock_machine_fixture_wrong_class";
            const auto key = npcs::resident_npc_key(world, actor);
            if (key.empty()) return "dock_machine_fixture_waiting_identity";
            auto* health = field<U::FDoubleProperty>(actor, STR("Health"));
            if (!health || !bool_field(actor, STR("Alive"), true)) return "dock_machine_fixture_not_alive";
            return std::format("stock-dock-machine-staged\t{}\t{:.6f}", key, health->GetPropertyValueInContainer(actor));
        }
        if ((host && verb == "machine-health") || (!host && verb == "machine-guest-health"))
        {
            if (!host) actor = U::Cast<U::AActor>(dock_machine_guest.Get());
            if (!stock_actor(actor, world, host ? 3 : 1)) return "dock_machine_fixture_health_actor_unavailable";
            auto* health = field<U::FDoubleProperty>(actor, STR("Health"));
            if (!health) return "dock_machine_fixture_health_unavailable";
            return std::format("stock-dock-machine-health\t{:.6f}\t{}", health->GetPropertyValueInContainer(actor),
                bool_field(actor, STR("Alive"), true));
        }
        if (!host && (verb == "machine-fire" || verb == "machine-fire-defeat"))
        {
            const auto split = argument.find('|');
            if (split == argument.npos) return "dock_machine_fixture_bad_argument";
            auto* target = npcs::resolve_resident_npc(world, argument.substr(0, split));
            if (!stock_actor(target, world, 1)) return "dock_machine_fixture_waiting_replica";
            if (verb == "machine-fire-defeat" && !silverfish::native_guest_primary_input::arm_spawned_defeat_fixture(target, false))
                return "dock_machine_fixture_defeat_not_armed";
            dock_machine_guest = target;
            const auto shot = silverfish::native_guest_primary_input::press_ordinary_fixture(pawn, save,
                argument.substr(split + 1), target, true);
            if (!shot.accepted)
            {
                if (shot.message != "native_resident_shot_fixture_debit_unverified") return std::string{shot.message};
                return std::format("{}\t{}\t{}", shot.message, shot.before, shot.after);
            }
            return std::format("stock-dock-machine-fired\t{}\t{}\t{}\t{}", shot.sequence, shot.before, shot.after,
                RC::to_utf8_string(target->GetPathName()));
        }
        return "dock_machine_fixture_action_unavailable";
    }

    std::string stock_dock_combat_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* controller = seat.controller.Get();
        const bool host = role == Role::host;
        const auto request_text = std::string_view{request.pawn};
        const auto divider = request_text.find('|');
        const auto verb = request_text.substr(0, divider);
        const auto argument = divider == request_text.npos ? std::string_view{} : request_text.substr(divider + 1);
        const auto map = world ? session::world_package(world) : std::string{};
        const bool payload = request.action == 194 && verb.starts_with("payload-");
        const bool saved_guest_payload = payload && (argument == "gas" || argument == "flare") &&
            map == "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
        const bool acid_rejoin = request.action == 194 && verb.starts_with("acid-") &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_ACID_REJOIN_PROOF") &&
            map == "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
        if (!stock_dock_combat_fixture_enabled() || !world || (map != dock_combat_map && !saved_guest_payload && !acid_rejoin) ||
            !stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            !exact(save, stock_merchant_save) || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save ||
            object_field(pawn, STR("Controller")) != controller || ObjectArray(controller, STR("MenuStack")).size() != 0)
            return "dock_fixture_wrong_seat";
        if (acid_rejoin) return stock_acid_rejoin_fixture(world, pawn, host, verb, argument);
        if (request.action == 194 && verb.starts_with("machine-"))
            return dock_machine_fixture(world, pawn, save, host, verb, argument);
        if (request.action == 194 && (verb == "wallet-debt-read" || verb == "wallet-debt-edit"))
        {
            namespace wallet = silverfish::resident_wallet;
            const auto balance = wallet::Wallet::read_balances(save);
            if (!balance) return "dock_fixture_wallet_missing";
            if (verb == "wallet-debt-read")
                return std::format("stock-dock-wallet\t{}\t{}", balance->cash, balance->debt);
            const int delta = host ? -15003 : -737;
            wallet::detail::Flags flags;
            if (balance->debt < -delta || !flags.bind(save) ||
                !flags.write(wallet::detail::debt_name(), balance->debt + delta))
                return "dock_fixture_debt_edit_unavailable";
            return std::format("stock-dock-debt-edit\t{}\t{}", balance->debt, balance->debt + delta);
        }
        if (request.action == 194 && host && verb == "throwable-blast")
            return dock_throwable_blast_fixture(world, pawn, argument);
        if (request.action == 194 && host && verb.starts_with("blast-"))
            return dock_blast_fixture(seat, world, pawn, verb, argument);
        if (payload)
            return dock_launcher_payload(seat, pawn, verb, argument, host);
        if (request.action == 194 && verb.starts_with("reload-family-") && stock_reload_fixture_enabled())
        {
            const auto separator = argument.find('|');
            if (separator == argument.npos ||
                (host && verb != "reload-family-seed" && verb != "reload-family-clear" && verb != "reload-family-state"))
                return "dock_reload_family_bad_request";
            const auto rest = argument.substr(separator + 1);
            const auto owner = rest.find('|');
            if (host != (owner != rest.npos)) return "dock_reload_family_bad_owner";
            return dock_reload_family(host ? dock_combat_peer(seat, rest.substr(owner + 1)) : pawn,
                verb, argument.substr(0, separator), rest.substr(0, owner));
        }
        if (request.action == 194 && verb.starts_with("flare-"))
            return dock_flare_fixture(seat, pawn, verb, argument, host);
        if (request.action == 194 && verb.starts_with("grenade-"))
            return dock_equipped_grenade(seat, pawn, verb, argument, host);
        if (request.action == 194 && (verb == "plank-break" || verb == "plank-read"))
            return dock_warehouse_debris(seat, world, verb, host);
        if (request.action == 194 && verb.starts_with("bottle-"))
            return dock_bottle_fixture(seat, pawn, world, verb, argument, host);
        if (request.action == 194 && verb == "combat-baseline" &&
            enabled(L"SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF"))
        {
            auto* fighter = host ? dock_combat_peer(seat, argument) : pawn;
            if (!live(fighter) || RC::to_utf8_string(fighter->GetFullName()) != argument ||
                !bool_field(fighter, STR("Dead"), false) ||
                silverfish::native_resident_party_view::downed(world, fighter))
                return "dock_fixture_combat_baseline_requires_standing_guest";
            auto* profile = object_field(fighter, STR("Save"));
            auto* hp = field<U::FDoubleProperty>(profile, STR("PlayerHealth"));
            auto* regen = field<U::FDoubleProperty>(profile, STR("PlayerRegen"));
            auto* maximum = field<U::FDoubleProperty>(fighter, STR("MaxHealth"));
            const auto before = dock_player_health(fighter);
            if (!hp || !regen || !maximum || !before || *before <= 0.)
                return "dock_fixture_combat_baseline_vitals_unavailable";
            const auto ceiling = maximum->GetPropertyValueInContainer(fighter);
            if (!std::isfinite(ceiling) || ceiling < 120. || ceiling > 5000.)
                return "dock_fixture_combat_baseline_invalid_maximum";
            // Start this independent combat trial after the prior fall and revive
            // checks. Seed only the isolated guest's stock health before combat.
            regen->SetPropertyValueInContainer(profile, ceiling);
            hp->SetPropertyValueInContainer(profile, ceiling);
            return std::format("stock-dock-combat-baseline\t{:.6f}\t{:.6f}", *before, ceiling);
        }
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
        if (!host && request.action == 194 && verb == "flight")
        {
            if (argument.empty()) return "dock_fixture_invalid_shot_sequence";
            std::uint64_t sequence{};
            const auto [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), sequence);
            if (error != std::errc{} || end != argument.data() + argument.size() || !sequence)
                return "dock_fixture_invalid_shot_sequence";
            return silverfish::native_guest_primary_input::read_projectile_fixture_flight(sequence);
        }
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
            if (host || !point || box->GetOuterPrivate() != loot ||
                !silverfish::native_guest_drop_projection::owns_actor(loot)) return "dock_fixture_drop_focus_schema";
            const auto initial = pawn->K2_GetActorLocation();
            const auto facing = pawn->K2_GetActorRotation();
            const bool started_in_reach = silverfish::native_interaction_input::resident_interaction_in_reach(pawn, loot, box);
            std::size_t lane{};
            std::string result = "no_floor_lane";
            for (unsigned attempt = 0; attempt != 8; ++attempt)
            {
                if (!stock_merchant_approach(seat, pawn, loot, *point, attempt != 0, lane)) break;
                if (!silverfish::native_interaction_input::resident_interaction_in_reach(pawn, loot, box))
                {
                    result = "dock_fixture_drop_outside_resident_reach";
                    continue;
                }
                result = stock_pickup_press(seat, loot, box, dock_combat_flag);
                if (result == "stock_interact_pressed")
                {
                    // Restore the exact stock position before the game tick can drain the input.
                    // If that position was out of reach, the recorded press must still settle.
                    if (started_in_reach) return result;
                    if (!pawn->K2_TeleportTo(initial, facing) ||
                        silverfish::native_interaction_input::resident_interaction_in_reach(pawn, loot, box))
                        return "dock_fixture_drop_retreat_unverified";
                    return "stock_interact_pressed_then_retreated";
                }
                if (!result.starts_with("stock_placed_waiting_interact\tdoor_fixture_stock_focus_missed_exact_knob") &&
                    !result.starts_with("stock_placed_waiting_interact\tdoor_fixture_guest_not_at_knob")) break;
            }
            pawn->K2_TeleportTo(initial, facing);
            return std::format("dock_fixture_drop_focus_unavailable\t{}", result);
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
            if (host) watch.update_hits();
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
        if (host && request.action == 194 && verb == "damage-sources")
        {
            namespace damage = silverfish::fixture::stock_damage;
            auto& watch = dock_combat_watch;
            const auto* local = damage::find_seat(pawn);
            const auto* guest = damage::find_seat(watch.guest.Get());
            if (!watch.current() || !local || !guest) return "dock_fixture_damage_watch_unavailable";
            return std::format("stock-dock-damage-sources\t{}\t{}", damage::describe(*local), damage::describe(*guest));
        }
        if (!living) return "dock_fixture_worker_already_dead";
        if (host && request.action == 194 && verb == "reconciliation-health")
        {
            auto& watch = dock_combat_watch;
            auto* peer = dock_combat_peer(seat, argument);
            auto* max_health = field<U::FDoubleProperty>(worker, STR("Max_Health"));
            if (!dock_reconciliation_fixture_enabled() || !peer || !max_health || !watch.current() ||
                watch.worker.Get() != worker || watch.guest.Get() != peer || watch.reconciliation_staged ||
                watch.host_hits || watch.projectile.count != 1 ||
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
                std::string reply{shot.message};
                if (shot.message == "native_resident_shot_fixture_input_busy")
                {
                    // Record the stock input state without clearing it to force a shot.
                    if (!bool_field(controller, STR("Loading"), false)) reply.append("\tLoading");
                    for (const auto* name : {STR("Dead"), STR("IsWeaponBlocked"), STR("UsingItem"), STR("Reloading"),
                                             STR("IsChangingAmmo"), STR("Speaking"), STR("HeadUnderWater"),
                                             STR("Wep_HeldAside"), STR("OnLadder")})
                        if (!bool_field(pawn, name, false)) reply.append("\t").append(RC::to_utf8_string(name));
                }
                return reply;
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
        CrateFixtureFloor floor;
        if (!floor.qualified()) return "dock_fixture_floor_schema_unavailable";
        const auto capsule_height = [](U::AActor* actor) -> std::optional<float> {
            auto* capsule = object_field(actor, STR("CapsuleComponent"));
            melee_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
            auto* result = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
            if (!result) return {};
            height.invoke(capsule);
            const auto half = result->GetPropertyValueInContainer(height.data.data());
            return std::isfinite(half) && half >= 20.f && half <= 150.f ? std::optional{half} : std::nullopt;
        };
        if (stage)
        {
            // The worker can patrol behind a partition. Start this exact fight on the open aisle
            // used by the successful stock retaliation check.
            constexpr double x = 2130., y = -5091., z = 1190.;
            const auto height = capsule_height(worker);
            const auto ground = floor.ground(worker, pawn, peer, x, y, z + 100., z - 175.);
            if (!height || !ground) return "dock_fixture_worker_lane_unavailable";
            const auto rotation = worker->K2_GetActorRotation();
            if (!worker->K2_TeleportTo({x, y, *ground + *height + 3.}, rotation))
                return "dock_fixture_worker_lane_blocked";
            const auto staged = worker->K2_GetActorLocation();
            if (std::hypot(staged.X() - x, staged.Y() - y) > 25.)
                return "dock_fixture_worker_lane_displaced";
            silverfish::weather_reflection::invoke_empty(worker, STR("/Script/Engine.Actor:ForceNetUpdate"));
        }
        const auto worker_point = worker->K2_GetActorLocation();
        const auto half_height = capsule_height(peer);
        if (!half_height) return "dock_fixture_capsule_unavailable";
        const auto half = *half_height;
        const auto host_point = pawn->K2_GetActorLocation();
        if (std::hypot(host_point.X() - worker_point.X(), host_point.Y() - worker_point.Y()) < 1500.)
        {
            if (!stage) return "dock_fixture_host_too_close";
            const auto host_height = capsule_height(pawn);
            if (!host_height) return "dock_fixture_host_capsule_unavailable";
            const auto rotation = pawn->K2_GetActorRotation();
            bool positioned = false;
            for (unsigned index = 0; index < 12; ++index)
            {
                const auto angle = static_cast<double>(index) * std::numbers::pi / 6.;
                const auto x = worker_point.X() + 1900. * std::cos(angle), y = worker_point.Y() + 1900. * std::sin(angle);
                const auto z = floor.ground(pawn, peer, worker, x, y, worker_point.Z() + 350., worker_point.Z() - 400.);
                if (!z || !pawn->K2_TeleportTo({x, y, *z + *host_height + 3.}, rotation)) continue;
                const auto actual = pawn->K2_GetActorLocation();
                if (std::hypot(actual.X() - worker_point.X(), actual.Y() - worker_point.Y()) >= 1500.)
                {
                    positioned = true;
                    break;
                }
                if (!pawn->K2_TeleportTo(host_point, rotation)) return "dock_fixture_host_pose_restore_failed";
            }
            if (!positioned) return "dock_fixture_host_too_close";
        }
        const auto old = peer->K2_GetActorLocation();
        const auto rotation = peer->K2_GetActorRotation();
        for (unsigned index = 0; index < 12; ++index)
        {
            const auto angle = static_cast<double>(index) * std::numbers::pi / 6.;
            const auto x = worker_point.X() + 350. * std::cos(angle), y = worker_point.Y() + 350. * std::sin(angle);
            const auto z = floor.ground(peer, pawn, worker, x, y, worker_point.Z() + 100., worker_point.Z() - 175.);
            if (!z || (!stage && std::hypot(x - old.X(), y - old.Y()) < 100.) ||
                !peer->K2_TeleportTo({x, y, *z + half + 3.}, rotation)) continue;
            const auto actual = peer->K2_GetActorLocation();
            if (std::hypot(actual.X() - x, actual.Y() - y, actual.Z() - (*z + half + 3.)) <= 25. &&
                stock_fixture_publish_guest_pose(seat, peer) &&
                (!stage || dock_combat_watch_start(world, pawn, peer, worker)))
                return std::format("stock-dock-approach\t{:.6f}\t{:.6f}\t{:.6f}", actual.X(), actual.Y(), actual.Z());
            if (!stock_fixture_restore_guest_pose(seat, peer, old, rotation)) return "dock_fixture_stage_restore_failed";
        }
        return "dock_fixture_no_floor_lane";
    }
}
