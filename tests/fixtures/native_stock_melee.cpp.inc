// Included only in the private stock combat verification translation unit.
#include "guest_melee.hpp"
#include "campaign_npc.hpp"
#include "resident_party_view.hpp"
#include "weather_reflection.hpp"
#include "../tests/fixtures/native_stock_damage_witness.hpp"

namespace
{
    namespace melee_fixture = silverfish::native_guest_melee;
    namespace melee_items = silverfish::native_guest_item;
    namespace melee_calls = silverfish::weather_reflection;

    constexpr std::string_view melee_fixture_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr std::string_view melee_fixture_guid_text = "EBD502C901224172B283C30AF740991E";
    constexpr auto melee_fixture_save = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto melee_fixture_target = STR("/Game/Classes/Maps/Maps_OverWorld/"
        "Observitory_P.Observitory_P:PersistentLevel.Prop_ToolBox01_C_7");
    constexpr auto melee_fixture_prop = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_ToolBox01.Prop_ToolBox01_C");
    constexpr auto melee_fixture_pipe = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C");
    constexpr auto melee_fixture_asset = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe");
    constexpr auto melee_fixture_location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
    constexpr auto melee_fixture_rotator = STR("/Script/CoreUObject.Rotator");
    using MeleeGuid = std::array<std::uint32_t, 4>;
    constexpr MeleeGuid melee_fixture_guid{0xebd502c9, 0x01224172, 0xb283c30a, 0xf740991e};
    constexpr int melee_fixture_slot = 0;

    bool stock_melee_fixture_enabled()
    {
        return zone_fixture_enabled() && (enabled(L"SILVERFISH_COOP_NATIVE_STOCK_MELEE_PROOF") ||
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_FIRE_PROOF"));
    }

    struct MeleeFixtureWitness
    {
        U::FWeakObjectPtr world, pawn, save, prop, camera;
        U::FVector original_pawn;
        U::FRotator original_facing;
        FixtureVector prop_origin{}, control_original{};
        melee_fixture::StockCameraPose original_camera;
        std::string old_held, player_target;
        double health{}, peak_speed{}, peak_displacement{};
        std::optional<double> original_health, original_regen;
        Clock::time_point next_cleanup_selection{};
        int selected{-1};
        int awake_before_tap{-1};
        std::size_t next_approach{};
        unsigned impact_fx{}, stowed_impact_fx{};
        unsigned impulses{}, movement_notifications{}, swept_moves{};
        bool changed_aim{}, tapped{}, awake_since_tap{};

        bool matches(U::UWorld* w, U::UObject* p, U::UObject* s) const
        {
            return world.Get() == w && pawn.Get() == p && save.Get() == s;
        }
    };
    MeleeFixtureWitness melee_witness;

    void stock_melee_fixture_sample();

    bool watch_stock_melee_impact()
    {
        static const auto hook = Hooks::RegisterProcessEventPostCallback(
            [](const Iteration& call, U::UObject* receiver, U::UFunction* function, void* arguments) {
                if (!U::IsInGameThreadRaw()) return;
                auto& witness = melee_witness;
                auto* pawn = witness.pawn.Get();
                auto* prop = witness.prop.Get();
                if (!pawn || !prop || !function || call.OriginalFunctionCallPrevented()) return;
                static const U::FName name{STR("MeleeHitFX")};
                static const U::FName impulse{STR("AddImpulseAtLocation")};
                static const U::FName move{STR("OnRep_ReplicatedMovement")};
                static const U::FName sweep{STR("K2_SetActorLocation")};
                if (function->GetFName() == impulse && receiver == object_field(prop, STR("PropMesh")) &&
                    function->GetPathName() == STR("/Script/Engine.PrimitiveComponent:AddImpulseAtLocation"))
                {
                    ++witness.impulses;
                    return;
                }
                if (witness.impulses && function->GetFName() == sweep && receiver == prop && arguments &&
                    function->GetPathName() == STR("/Script/Engine.Actor:K2_SetActorLocation"))
                {
                    auto* enabled = field<U::FBoolProperty>(function, STR("bSweep"));
                    if (enabled && enabled->GetPropertyValueInContainer(arguments)) ++witness.swept_moves;
                    return;
                }
                if (receiver == prop && witness.impulses && function->GetFName() == move &&
                    function->GetPathName() == STR("/Script/Engine.Actor:OnRep_ReplicatedMovement"))
                {
                    ++witness.movement_notifications;
                    return;
                }
                if (!arguments || function->GetFName() != name || function->GetPathName() !=
                        STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C:MeleeHitFX")) return;
                auto* source = field<U::FObjectProperty>(function, STR("Instigator"));
                auto* hit = field<U::FStructProperty>(function, STR("Hit"));
                auto* layout = hit ? hit->GetStruct().Get() : nullptr;
                auto* component = field<U::FWeakObjectProperty>(layout, STR("Component"));
                auto* mesh = object_field(prop, STR("PropMesh"));
                if (!source || !component || !mesh || source->GetObjectPropertyValue(
                        source->ContainerPtrToValuePtr<void>(arguments)) != pawn ||
                    component->GetPropertyValueInContainer(hit->ContainerPtrToValuePtr<void>(arguments)).Get() != mesh)
                    return;
                ++witness.impact_fx;
                if (melee_items::local_equipped_identity(pawn, object_field(pawn, STR("EquipedItem"))) != melee_fixture_guid_text)
                    ++witness.stowed_impact_fx;
            }, {false, true, STR("SilverfishPrivateMelee"), STR("Read stock melee impact on the selected prop")});
        static const auto motion = Hooks::RegisterEngineTickPostCallback(
            [](auto&, U::UEngine*, float, bool) {
                if (U::IsInGameThreadRaw() && melee_witness.prop.Get()) stock_melee_fixture_sample();
            }, {false, true, STR("SilverfishPrivateMelee"), STR("Measure prop motion on a physics frame")});
        return hook != Hooks::ERROR_ID && motion != Hooks::ERROR_ID;
    }

    struct MeleeFixtureSlots
    {
        U::FArrayProperty* equipment{};
        U::FStructProperty* row{};
        U::FClassProperty* item_class{};
        U::FStructProperty* identity{};
        U::FIntProperty* selected{};

        explicit MeleeFixtureSlots(U::UObject* save)
        {
            equipment = field<U::FArrayProperty>(save, STR("PlayerEquipment"));
            row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
            auto* layout = row ? row->GetStruct().Get() : nullptr;
            item_class = field<U::FClassProperty>(layout, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
            identity = field<U::FStructProperty>(layout, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
            selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        }

        bool qualified() const
        {
            return row && item_class && selected && identity && identity->GetSize() == sizeof(MeleeGuid) &&
                identity->GetStruct().Get() == find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
        }

        MeleeGuid guid(const void* item) const
        {
            MeleeGuid result{};
            std::memcpy(result.data(), identity->ContainerPtrToValuePtr<void>(item), sizeof(result));
            return result;
        }

        U::UObject* type(const void* item) const
        {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(item));
        }

        bool seed(U::UObject* pawn, U::UObject* save, U::UClass* item, U::FScriptArrayHelper& slots,
                  const MeleeGuid& item_guid = melee_fixture_guid) const
        {
            auto* slot = slots.GetRawPtr(melee_fixture_slot);
            auto* backpack = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
            auto* pack_row = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
            if (!pack_row || pack_row->GetStruct().Get() != row->GetStruct().Get() ||
                guid(slot) != MeleeGuid{} || type(slot)) return false;
            U::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
            if (pack.Num() < 0 || pack.Num() > 4096) return false;
            for (int index = 0; index < pack.Num(); ++index)
                if (guid(pack.GetRawPtr(index)) == item_guid) return false;
            const auto count = slots.Num();
            for (int index = 0; index < count; ++index)
                if (guid(slots.GetRawPtr(index)) == item_guid) return false;

            auto* defaults = item->GetClassDefaultObject().Get();
            const auto free_value = [row = row](void* value) { row->DestroyAndFreeValue(value); };
            std::unique_ptr<void, decltype(free_value)> staged{row->AllocateAndInitializeValue(), free_value};
            if (!defaults || defaults->GetClassPrivate() != item || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
                !staged || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) ||
                type(staged.get()) != item || !live(pawn) || !live(save) || object_field(pawn, STR("Save")) != save ||
                slots.Num() != count || slots.GetRawPtr(melee_fixture_slot) != slot ||
                guid(slot) != MeleeGuid{} || type(slot)) return false;
            std::memcpy(identity->ContainerPtrToValuePtr<void>(staged.get()), item_guid.data(), sizeof(MeleeGuid));
            row->CopyCompleteValue(slot, staged.get());
            return row->Identical(slot, staged.get());
        }
    };

    bool stock_melee_select(U::UObject* pawn, int slot)
    {
        if (slot < 0 || slot >= 8) return false;
        auto* action = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"));
        auto* index = field<U::FIntProperty>(action, STR("Index"));
        auto* prev = field<U::FBoolProperty>(action, STR("Prev"));
        struct { std::int32_t slot{}; bool previous{}; } arguments;
        if (!action || action->GetOuterPrivate() != pawn->GetClassPrivate() || action->GetNumParms() != 2 ||
            action->GetReturnProperty() || action->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            action->GetParmsSize() < 5 || action->GetParmsSize() > sizeof(arguments) || !index || !prev ||
            index->GetOffset_Internal() != 0 || prev->GetOffset_Internal() != 4 ||
            !index->HasAnyPropertyFlags(U::CPF_Parm) || !prev->HasAnyPropertyFlags(U::CPF_Parm) ||
            index->HasAnyPropertyFlags(U::CPF_OutParm) || prev->HasAnyPropertyFlags(U::CPF_OutParm)) return false;
        index->SetPropertyValueInContainer(&arguments, slot);
        prev->SetPropertyValueInContainer(&arguments, false);
        pawn->ProcessEvent(action, &arguments);
        return true;
    }

    bool stock_melee_retire_fixture_actor(U::AActor* pawn, U::UWorld* world, U::UObject* held)
    {
        auto* selected = field<U::FObjectProperty>(pawn, STR("EquipedItem"));
        if (!selected || object_field(pawn, STR("EquipedItem")) != held ||
            !exact(held, melee_fixture_pipe) || !stock_actor(held, world, 3) ||
            object_field(held, STR("Owner")) != pawn || object_field(held, STR("Instigator")) != pawn ||
            object_field(held, STR("User")) != pawn || !bool_field(held, STR("HeldByPlayer"), true) ||
            melee_items::local_equipped_identity(pawn, held) != melee_fixture_guid_text) return false;
        const U::FWeakObjectPtr owner{pawn}, seed{held};
        static_cast<U::AActor*>(held)->K2_DestroyActor();
        if (owner.Get() != pawn || pawn->GetWorld() != world ||
            (live(seed.Get()) && !bool_field(seed.Get(), STR("bActorIsBeingDestroyed"), true))) return false;
        if (object_field(pawn, STR("EquipedItem")) == held)
            selected->SetObjectPropertyValue(selected->ContainerPtrToValuePtr<void>(pawn), nullptr);
        return !object_field(pawn, STR("EquipedItem"));
    }

    bool stock_melee_control(U::UObject* controller, const FixtureVector& rotation)
    {
        melee_calls::Call set{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(rotation)};
        if (!set.structure(STR("NewRotation"), 0, sizeof(rotation), melee_fixture_rotator)) return false;
        set.copy_at(0, rotation);
        set.invoke(controller);
        return true;
    }

    std::optional<FixtureVector> stock_melee_control_rotation(U::UObject* controller)
    {
        melee_calls::Call read{controller, STR("/Script/Engine.Controller:GetControlRotation"), 1, sizeof(FixtureVector)};
        auto* result = read.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(FixtureVector), true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(melee_fixture_rotator)) return {};
        read.invoke(controller);
        FixtureVector rotation{};
        std::memcpy(rotation.data(), read.data.data(), sizeof(rotation));
        for (const double axis : rotation)
            if (!std::isfinite(axis) || std::abs(axis) > 3600.) return {};
        return rotation;
    }

    std::optional<FixtureVector> stock_melee_velocity(U::UObject* mesh)
    {
        constexpr auto vector = STR("/Script/CoreUObject.Vector");
        melee_calls::Call call{mesh, STR("/Script/Engine.PrimitiveComponent:GetPhysicsLinearVelocity"),
            2, sizeof(U::FName) + sizeof(FixtureVector)};
        auto* bone = call.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName));
        auto* result = call.param<U::FStructProperty>(STR("ReturnValue"), sizeof(U::FName), sizeof(FixtureVector), true);
        if (!bone || !result || result->GetStruct().Get() != find<U::UScriptStruct>(vector))
            return zone_fixture_vector(mesh, STR("/Script/Engine.SceneComponent:GetComponentVelocity"));
        bone->SetPropertyValueInContainer(call.data.data(), U::FName{});
        call.invoke(mesh);
        FixtureVector velocity{};
        std::memcpy(velocity.data(), result->ContainerPtrToValuePtr<void>(call.data.data()), sizeof(velocity));
        for (const double axis : velocity)
            if (!std::isfinite(axis) || std::abs(axis) > 1000000.) return {};
        return velocity;
    }

    void stock_melee_fixture_sample()
    {
        auto& witness = melee_witness;
        if (!witness.player_target.empty()) return;
        auto* prop = static_cast<U::AActor*>(witness.prop.Get());
        auto* world = static_cast<U::UWorld*>(witness.world.Get());
        if (witness.tapped)
        {
            if (!stock_actor(prop, world, 1)) return;
        }
        else
        {
            if (!witness.original_health || witness.health <= 0. || !stock_actor(prop, world, 3) ||
                !bool_field(prop, STR("BeingHeld"), false)) return;
            auto* health = field<U::FDoubleProperty>(prop, STR("Health"));
            if (!health || !(health->GetPropertyValueInContainer(prop) < witness.health)) return;
        }
        auto* mesh = object_field(prop, STR("PropMesh"));
        if (!live(mesh) || mesh->GetOuterPrivate() != prop) return;
        if (witness.tapped && !witness.awake_since_tap)
            witness.awake_since_tap = melee_calls::read_bool(mesh, STR("/Script/Engine.PrimitiveComponent:IsAnyRigidBodyAwake")) == true;
        if (const auto velocity = stock_melee_velocity(mesh))
            witness.peak_speed = std::max(witness.peak_speed, std::hypot((*velocity)[0], (*velocity)[1], (*velocity)[2]));
        if (const auto center = zone_fixture_vector(mesh, melee_fixture_location))
            witness.peak_displacement = std::max(witness.peak_displacement,
                std::hypot((*center)[0] - witness.prop_origin[0], (*center)[1] - witness.prop_origin[1],
                    (*center)[2] - witness.prop_origin[2]));
    }

    bool stock_melee_focus(U::UObject* pawn, U::UObject* toolbox)
    {
        auto* trace = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:LookTrace"));
        if (!trace || trace->GetOuterPrivate() != pawn->GetClassPrivate() || trace->GetNumParms() ||
            trace->GetReturnProperty() || trace->GetParmsSize() || trace->HasAnyFunctionFlags(U::FUNC_Net)) return false;
        pawn->ProcessEvent(trace, nullptr);
        return object_field(pawn, STR("ActorBeingLookedAt")) == toolbox;
    }

    std::optional<FixtureVector> melee_player_point(std::string_view text)
    {
        FixtureVector point{};
        for (std::size_t axis = 0; axis < point.size(); ++axis)
        {
            const auto split = text.find(',');
            if ((split == text.npos) != (axis + 1 == point.size())) return {};
            const auto part = text.substr(0, split);
            const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), point[axis]);
            if (error != std::errc{} || end != part.data() + part.size() ||
                !std::isfinite(point[axis]) || std::abs(point[axis]) > 1000000.) return {};
            if (split != text.npos) text.remove_prefix(split + 1);
        }
        return point;
    }

    std::string stock_melee_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        auto* controller = seat.controller.Get();
        const bool host = role == Role::host;
        if (!stock_melee_fixture_enabled() || session::world_package(world) != melee_fixture_map ||
            !stock_actor(local, world, host ? 3 : 2) || !exact(canonical, melee_fixture_save) ||
            object_field(local, STR("Save")) != canonical || !bool_field(local, STR("Dead"), false) ||
            ObjectArray(controller, STR("MenuStack")).size() != 0)
            return "stock_melee_fixture_scope_unavailable";

        auto* pawn = local;
        auto* save = canonical;
        auto owner = std::string_view{request.pawn};
        const bool impact_fx = request.action == 91 && owner.ends_with("|impact-fx");
        if (impact_fx) owner.remove_suffix(std::string_view{"|impact-fx"}.size());
        U::AActor* spawned_npc{};
        std::string npc_target;
#ifdef SILVERFISH_PRIVATE_STOCK_MELEE_IDENTITY
        if (const auto split = owner.rfind("|npc:"); split != owner.npos)
        {
            const auto key = owner.substr(split + std::string_view{"|npc:"}.size());
            if (!enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SPAWNED_NPC_MELEE_PROOF"))
                return "stock_melee_fixture_npc_disabled";
            spawned_npc = silverfish::campaign_npc::resolve_resident_npc(world, key);
            if (!silverfish::campaign_npc::is_spawned_stock_npc(spawned_npc) ||
                !stock_actor(spawned_npc, world, host ? 3 : 1) || !bool_field(spawned_npc, STR("Alive"), true))
                return "stock_melee_fixture_npc_unavailable";
            npc_target = melee_items::shared_contact_identity(spawned_npc);
            if (!npc_target.starts_with("npc:")) return "stock_melee_fixture_npc_identity_unavailable";
            owner = owner.substr(0, split);
        }
#endif
        const bool stow = host && request.action == 91 && owner.ends_with("|stow");
        if (stow) owner.remove_suffix(std::string_view{"|stow"}.size());
        std::string player_target;
        std::optional<FixtureVector> player_point;
        if (host)
        {
            if (owner.ends_with("|player"))
            {
                owner.remove_suffix(std::string_view{"|player"}.size());
                player_target = melee_fixture::player_contact_identity(local);
                if (player_target.empty()) return "stock_melee_fixture_host_player_identity_unavailable";
                const auto position = local->K2_GetActorLocation();
                player_point = FixtureVector{position.X(), position.Y(), position.Z() + 25.};
            }
            const auto split = owner.find('|');
            const auto following = split == owner.npos ? owner.npos : owner.find('|', split + 1);
            if (following == owner.npos || owner.find('|', following + 1) != owner.npos)
                return "stock_melee_fixture_host_owner_unavailable";
            const auto name = owner.substr(following + 1);
            const auto roster = session::observe_host_roster(world, melee_fixture_map, controller, local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "stock_melee_fixture_guest_roster_unavailable";
            const auto& peer = roster.roster->guests.front();
            save = silverfish::native_host_guest_save::find_live(*roster.roster, canonical,
                owner.substr(0, split), owner.substr(split + 1, following - split - 1), name);
            pawn = peer.pawn;
            if (peer.pawn_name != name || peer.state != session::RosterMemberState::ready ||
                !stock_actor(pawn, world, 3) || !bool_field(pawn, STR("Dead"), false) ||
                save == canonical || !exact(save, melee_fixture_save) || object_field(pawn, STR("Save")) != save)
                return "stock_melee_fixture_detached_save_unavailable";
            owner = name;
        }
        else
        {
            if (owner.starts_with("local|player:"))
            {
                owner.remove_prefix(std::string_view{"local|"}.size());
                const auto split = owner.find('|');
                const auto identity = owner.substr(0, split);
                const auto id = identity.substr(std::string_view{"player:"}.size());
                int value{};
                const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), value);
                if (split == owner.npos || error != std::errc{} || end != id.data() + id.size() || value < 0 ||
                    !(player_point = melee_player_point(owner.substr(split + 1))))
                    return "stock_melee_fixture_guest_player_target_invalid";
                player_target = identity;
                owner = "local";
            }
            if (role != Role::client || owner != "local" || !melee_items::inventory_bootstrap_ready(save))
                return "stock_melee_fixture_admitted_guest_required";
        }

        const bool stage = request.action == (host ? 88u : 89u);
        const bool cleanup = request.action == 92;
        if (!stage && !cleanup && request.action != 91u && !(request.action == 90u && !host))
            return "stock_melee_fixture_action_unavailable";
        const bool player = !player_target.empty();
        const bool prop = !player && !spawned_npc;
        auto* toolbox = prop ? find<U::AActor>(melee_fixture_target) : nullptr;
        auto* target = player ? local : spawned_npc ? spawned_npc : toolbox;
        auto* mesh = object_field(toolbox, STR("PropMesh"));
        auto* health = player ? (host ? field<U::FDoubleProperty>(canonical, STR("PlayerHealth")) : nullptr)
                              : field<U::FDoubleProperty>(target, STR("Health"));
        auto* regen = player && host ? field<U::FDoubleProperty>(canonical, STR("PlayerRegen")) : nullptr;
        if (player && host && (!health || !regen || !bool_field(local, STR("Dead"), false)))
            return "stock_melee_fixture_player_vitals_unavailable";
        if (prop && !cleanup && (!exact(toolbox, melee_fixture_prop) || toolbox->GetWorld() != world ||
            !toolbox->HasAnyFlags(U::RF_WasLoaded) || !health || !live(mesh) || mesh->GetOuterPrivate() != toolbox ||
            !bool_field(toolbox, STR("BeingHeld"), false) ||
            (host && !stock_actor(toolbox, world, 3))))
            return "stock_melee_fixture_exact_toolbox_unavailable";

        MeleeFixtureSlots layout{save};
        auto* pipe = stage ? load_fixture_item_class(melee_fixture_pipe, melee_fixture_asset) : find<U::UClass>(melee_fixture_pipe);
        if (!layout.qualified() || !live(pipe) || pipe->GetPathName() != melee_fixture_pipe)
            return "stock_melee_fixture_pipe_schema_unavailable";
        U::FScriptArrayHelper slots(layout.equipment, layout.equipment->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64) return "stock_melee_fixture_slots_unavailable";
        const auto exact_slot = [&] {
            return layout.guid(slots.GetRawPtr(melee_fixture_slot)) == melee_fixture_guid &&
                layout.type(slots.GetRawPtr(melee_fixture_slot)) == pipe;
        };
        const auto held_matches = [&] {
            auto* held = object_field(pawn, STR("EquipedItem"));
            return exact(held, melee_fixture_pipe) && melee_fixture::ordinary_weapon(held) &&
                melee_items::local_equipped_identity(pawn, held) == melee_fixture_guid_text;
        };
        auto& witness = melee_witness;
        const auto label = player ? player_target : spawned_npc ? npc_target : RC::to_utf8_string(melee_fixture_target);
        if ((!stage || witness.matches(world, pawn, save)) &&
            (!witness.matches(world, pawn, save) || witness.player_target != player_target ||
                witness.prop.Get() != (player ? nullptr : target) || (!cleanup && !exact_slot())))
            return "stock_melee_fixture_exact_seed_unavailable";
        if (stage && !witness.matches(world, pawn, save))
        {
            if (prop && !watch_stock_melee_impact()) return "stock_melee_fixture_impact_watch_unavailable";
            const auto old_index = layout.selected->GetPropertyValueInContainer(save);
            auto* old_held = object_field(pawn, STR("EquipedItem"));
            const auto old_guid = live(old_held) ? melee_items::local_equipped_identity(pawn, old_held) : std::string{};
            if (old_index < 0 || old_index >= 8 || (live(old_held) && old_guid.empty()) ||
                !layout.seed(pawn, save, pipe, slots))
                return "stock_melee_fixture_exact_pipe_seed_failed";
            witness = {};
            witness.world = world;
            witness.pawn = pawn;
            witness.save = save;
            witness.prop = player ? nullptr : target;
            witness.player_target = player_target;
            witness.selected = old_index;
            witness.old_held = old_guid;
            witness.original_pawn = pawn->K2_GetActorLocation();
            witness.original_facing = pawn->K2_GetActorRotation();
        }
        if (impact_fx && prop)
            return std::format("stock-melee-impact-fx\t{}\t{}\t{}\t{}\t{}\t{}\t{}", melee_fixture_guid_text, label,
                witness.impact_fx, witness.stowed_impact_fx, witness.impulses, witness.movement_notifications,
                witness.swept_moves);
        if (cleanup)
        {
#ifdef SILVERFISH_PRIVATE_STOCK_MELEE_IDENTITY
            if (!host && spawned_npc) melee_fixture::release_fixture_npc_identity(spawned_npc, false);
#endif
            if (!host && witness.changed_aim)
            {
                if (!stock_melee_control(controller, witness.control_original) ||
                    !melee_fixture::restore_stock_camera_pose(witness.camera.Get(), witness.original_camera))
                    return "stock_melee_fixture_aim_restore_unverified";
                witness.changed_aim = false;
            }
            const auto fixture_row_empty = [&] {
                const auto* row = slots.GetRawPtr(melee_fixture_slot);
                return layout.guid(row) == MeleeGuid{} && !layout.type(row);
            };
            if (!exact_slot() && !fixture_row_empty()) return "stock_melee_fixture_cleanup_row_changed";
            const auto held = [&] { return object_field(pawn, STR("EquipedItem")); };
            if (witness.old_held.empty())
            {
                // The proof seeded the only held actor after Extract. Retire
                // that exact synthetic actor and restore the empty selection.
                if (held() && (!held_matches() || !stock_melee_retire_fixture_actor(pawn, world, held())))
                    return "stock_melee_fixture_seed_actor_retirement_unverified";
                if (object_field(pawn, STR("Save")) != save) return "stock_melee_fixture_cleanup_save_changed";
                layout.selected->SetPropertyValueInContainer(save, witness.selected);
                if (held() || layout.selected->GetPropertyValueInContainer(save) != witness.selected)
                    return "stock_melee_fixture_empty_selection_unverified";
            }
            else
            {
                const auto* previous = slots.GetRawPtr(witness.selected);
                const auto guid = layout.guid(previous);
                if (!layout.type(previous) || std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]) !=
                    witness.old_held) return "stock_melee_fixture_previous_row_changed";
                const auto restored = [&] {
                    return layout.selected->GetPropertyValueInContainer(save) == witness.selected &&
                        melee_items::local_equipped_identity(pawn, held()) == witness.old_held;
                };
                if (!restored() && Clock::now() >= witness.next_cleanup_selection)
                {
                    if (!stock_melee_select(pawn, witness.selected)) return "stock_melee_fixture_stock_select_unavailable";
                    witness.next_cleanup_selection = Clock::now() + std::chrono::milliseconds{250};
                }
                if (!restored()) return std::format("stock_melee_waiting_cleanup_selection\twanted={}\tcurrent={}",
                    witness.selected, layout.selected->GetPropertyValueInContainer(save));
            }

            auto* cell = slots.GetRawPtr(melee_fixture_slot);
            if (!fixture_row_empty())
            {
                if (layout.guid(cell) != melee_fixture_guid || layout.type(cell) != pipe)
                    return "stock_melee_fixture_cleanup_row_changed";
                const auto free_value = [row = layout.row](void* value) { row->DestroyAndFreeValue(value); };
                std::unique_ptr<void, decltype(free_value)> empty{layout.row->AllocateAndInitializeValue(), free_value};
                if (!empty) return "stock_melee_fixture_cleanup_storage_unavailable";
                layout.row->CopyCompleteValue(cell, empty.get());
                if (!layout.row->Identical(cell, empty.get())) return "stock_melee_fixture_cleanup_unverified";
            }
            if (host && witness.original_health)
            {
                auto* target_save = player ? canonical : static_cast<U::UObject*>(target);
                if (!health || (prop && !exact(toolbox, melee_fixture_prop)))
                    return "stock_melee_fixture_health_restore_unavailable";
                if (player && (!witness.original_regen || health->GetPropertyValueInContainer(canonical) <= 0.))
                    return "stock_melee_fixture_player_vitals_restore_unavailable";
                health->SetPropertyValueInContainer(target_save, *witness.original_health);
                if (player) regen->SetPropertyValueInContainer(target_save, *witness.original_regen);
                if (health->GetPropertyValueInContainer(target_save) != *witness.original_health ||
                    (player && regen->GetPropertyValueInContainer(target_save) != *witness.original_regen))
                    return "stock_melee_fixture_health_restore_unverified";
            }
            if (host)
            {
                const bool restored = pawn->K2_TeleportTo(witness.original_pawn, witness.original_facing);
                if (!restored && player)
                    return "stock_melee_fixture_player_position_restore_unverified";
                if (restored) melee_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
            witness = {};
            return std::format("stock-melee-clean\t{}", melee_fixture_guid_text);
        }

        auto center = player ? player_point : zone_fixture_vector(mesh, melee_fixture_location);
        if (spawned_npc)
        {
            const auto point = spawned_npc->K2_GetActorLocation();
            center = FixtureVector{point.X(), point.Y(), point.Z() + 20.};
        }
        const double hp = player ? (host ? health->GetPropertyValueInContainer(canonical) : 1.) :
            health ? health->GetPropertyValueInContainer(target) : 0.;
        if (!center || !std::isfinite(hp) || hp <= 0. || hp > 1000000.)
            return "stock_melee_fixture_toolbox_state_unavailable";
        if (host && stage)
        {
            const ZoneFixtureRequest approach{request.token, std::string{owner}, request.action, request.serial};
            const auto path = stock_board_approach(seat, approach, target, *center,
                "stock-melee-approach", &witness.next_approach);
            if (!path.starts_with("stock-melee-approach\t")) return path;
            if (player)
            {
                if (!witness.original_health)
                {
                    const auto amount = regen->GetPropertyValueInContainer(canonical);
                    auto* max_health = field<U::FDoubleProperty>(local, STR("MaxHealth"));
                    if (!max_health || !std::isfinite(amount) || amount < 0. ||
                        silverfish::native_resident_party_view::downed(world, local))
                        return "stock_melee_fixture_player_vitals_invalid";
                    const auto baseline = max_health->GetPropertyValueInContainer(local);
                    if (!std::isfinite(baseline) || baseline < 100. || baseline > 5000.)
                        return "stock_melee_fixture_player_maximum_invalid";
                    if (!silverfish::fixture::stock_damage::start(local)) return "stock_melee_fixture_damage_watch_unavailable";
                    witness.original_health = hp;
                    witness.original_regen = amount;
                    // Give each mode its own standing host baseline in the isolated fixture.
                    health->SetPropertyValueInContainer(canonical, baseline);
                    regen->SetPropertyValueInContainer(canonical, baseline);
                    if (health->GetPropertyValueInContainer(canonical) != baseline ||
                        regen->GetPropertyValueInContainer(canonical) != baseline)
                        return "stock_melee_fixture_player_vitals_stage_unverified";
                    witness.health = baseline;
                }
                return std::format("stock-melee-player-staged\t{}\t{}\t{:.8f}\t{:.8f}{}\t{:.4f}\t{:.4f}\t{:.4f}",
                    melee_fixture_guid_text, label, witness.health, witness.health,
                    std::string_view{path}.substr(std::string_view{"stock-melee-approach"}.size()),
                    (*center)[0], (*center)[1], (*center)[2]);
            }
            if (!witness.original_health) witness.original_health = hp;
            // Keep the target alive long enough to read the stock hit.
            const double baseline = std::max(hp, 1000.0);
            health->SetPropertyValueInContainer(target, baseline);
            if (health->GetPropertyValueInContainer(target) != baseline)
                return "stock_melee_fixture_health_stage_unverified";
            witness.health = baseline;
            witness.prop_origin = *center;
            return std::format("stock-melee-host-staged\t{}\t{}\t{:.8f}{}", melee_fixture_guid_text, label, baseline,
                std::string_view{path}.substr(std::string_view{"stock-melee-approach"}.size()));
        }
        if (host)
        {
            if (witness.health <= 0.) return "stock_melee_fixture_host_motion_unavailable";
            if (stow)
            {
                auto* held = object_field(pawn, STR("EquipedItem"));
                if (held_matches())
                {
                    if (witness.old_held.empty())
                    {
                        if (!stock_melee_retire_fixture_actor(pawn, world, held))
                            return "stock_melee_fixture_host_stow_unverified";
                        layout.selected->SetPropertyValueInContainer(save, witness.selected);
                    }
                    else if (!stock_melee_select(pawn, witness.selected))
                        return "stock_melee_fixture_host_stow_selection_unavailable";
                }
                if (held_matches()) return "stock_melee_waiting_host_stow";
                if (!exact_slot() || layout.selected->GetPropertyValueInContainer(save) != witness.selected ||
                    melee_items::local_equipped_identity(pawn, object_field(pawn, STR("EquipedItem"))) != witness.old_held)
                    return "stock_melee_fixture_host_stow_outcome_unverified";
                return std::format("stock-melee-host-stowed\t{}\t{}", melee_fixture_guid_text, label);
            }
            if (player)
            {
                const double amount = regen->GetPropertyValueInContainer(canonical);
                if (!std::isfinite(amount) || amount < 0.) return "stock_melee_fixture_player_vitals_invalid";
                const auto* damage = silverfish::fixture::stock_damage::find_seat(local);
                if (!damage) return "stock_melee_fixture_damage_watch_unavailable";
                return std::format("stock-melee-player-readback\t{}\t{}\t{:.8f}\t{:.8f}\t{}\t{}",
                    melee_fixture_guid_text, label, hp, amount, held_matches() ? 1 : 0,
                    silverfish::fixture::stock_damage::describe(*damage));
            }
            if (prop) stock_melee_fixture_sample();
            return std::format("stock-melee-host-readback\t{}\t{}\t{:.8f}\t{:.8f}\t{:.8f}\t{:.8f}\t{}",
                melee_fixture_guid_text, label, witness.health, hp, witness.peak_displacement, witness.peak_speed,
                held_matches() ? 1 : 0);
        }

        if (stage)
        {
            if (!held_matches())
            {
                if (!stock_melee_select(pawn, melee_fixture_slot)) return "stock_melee_fixture_stock_selection_unavailable";
                if (!held_matches()) return "stock_melee_waiting_guest_equipped";
            }
            return std::format("stock-melee-guest-staged\t{}\t{}", melee_fixture_guid_text, label);
        }
        if (request.action == 91)
        {
#ifdef SILVERFISH_PRIVATE_STOCK_MELEE_IDENTITY
            if (spawned_npc)
            {
                if (!melee_fixture::release_fixture_npc_identity(spawned_npc)) return "stock_melee_waiting_npc_contact";
                return std::format("stock-melee-npc-contact-deferred\t{}\t{}", melee_fixture_guid_text, label);
            }
#endif
            if (!witness.tapped || player) return "stock_melee_fixture_guest_motion_unavailable";
            stock_melee_fixture_sample();
            auto* role = field<U::FByteProperty>(toolbox, STR("Role"));
            return std::format("stock-melee-guest-motion\t{}\t{}\t{:.8f}\t{:.8f}\t{}\t{}\t{}", melee_fixture_guid_text, label,
                witness.peak_speed, witness.peak_displacement,
                role ? static_cast<int>(role->GetPropertyValueInContainer(toolbox)) : -1,
                witness.awake_before_tap, witness.awake_since_tap ? 1 : 0);
        }
        if (witness.tapped || witness.changed_aim || !held_matches())
            return "stock_melee_fixture_guest_tap_unavailable";
        auto* camera = object_field(pawn, STR("Camera"));
        const auto eye = zone_fixture_vector(camera, melee_fixture_location);
        if (!exact(camera, STR("/Script/Engine.CameraComponent")) || camera->GetOuterPrivate() != pawn || !eye)
            return "stock_melee_fixture_guest_eye_unavailable";
        const double x = (*center)[0] - (*eye)[0], y = (*center)[1] - (*eye)[1], z = (*center)[2] - (*eye)[2];
        const double horizontal = std::hypot(x, y), distance = std::hypot(horizontal, z);
        if (distance < 85. || distance > 215. || horizontal < 40.)
            return std::format("stock_melee_waiting_guest_approach {:.4f}", distance);
        const auto old_rotation = stock_melee_control_rotation(controller);
        constexpr double degrees = 180. / std::numbers::pi;
        const FixtureVector rotation{std::atan2(z, horizontal) * degrees, std::atan2(y, x) * degrees, 0.};
        if (!old_rotation || !stock_melee_control(controller, rotation)) return "stock_melee_fixture_control_rotation_unavailable";
        if (!melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{rotation, {}},
            witness.original_camera))
        {
            (void)stock_melee_control(controller, *old_rotation);
            return "stock_melee_fixture_camera_aim_unavailable";
        }
        witness.control_original = *old_rotation;
        witness.camera = camera;
        witness.changed_aim = true;
        const auto restore_aim = [&] {
            const bool control_restored = stock_melee_control(controller, *old_rotation);
            const bool camera_restored = melee_fixture::restore_stock_camera_pose(camera, witness.original_camera);
            witness.changed_aim = !(control_restored && camera_restored);
        };
        auto* weapon = object_field(pawn, STR("EquipedItem"));
        if (!held_matches())
        {
            restore_aim();
            return "stock_melee_fixture_stock_selection_changed";
        }
        // LookTrace can select the toolbox while the wider melee sweep hits an NPC beside it.
        auto* selected = melee_fixture::fixture_first_combo_contact(pawn, weapon);
        auto* actor = live(selected) ? selected->GetOuterPrivate() : nullptr;
        const bool exact_contact = player ? live(actor) && actor != pawn &&
            melee_fixture::player_contact_identity(actor) == player_target :
            spawned_npc ? actor == spawned_npc : stock_melee_focus(pawn, toolbox) && selected == mesh;
        if (!exact_contact)
        {
            restore_aim();
            if (witness.changed_aim) return "stock_melee_fixture_aim_restore_unverified";
            const auto actual = live(actor) ? RC::to_utf8_string(actor->GetPathName()) : "-";
            return std::format("stock-melee-guest-attempt\t{}\t{}\tblocked\t{}", melee_fixture_guid_text, label, actual);
        }
        if (prop)
        {
            const auto awake = melee_calls::read_bool(mesh, STR("/Script/Engine.PrimitiveComponent:IsAnyRigidBodyAwake"));
            witness.awake_before_tap = awake ? static_cast<int>(*awake) : -1;
        }
#ifdef SILVERFISH_PRIVATE_STOCK_MELEE_IDENTITY
        if (spawned_npc && !melee_fixture::hold_fixture_npc_identity(spawned_npc))
        {
            restore_aim();
            return "stock_melee_fixture_npc_identity_hold_unavailable";
        }
#endif
        const bool started = melee_fixture::present_local_input(pawn, weapon, true, melee_fixture_guid_text);
        if (!started)
        {
            restore_aim();
            return "stock_melee_fixture_stock_start_not_bound";
        }
        witness.prop_origin = *center;
        witness.tapped = true;
        if (!melee_fixture::present_local_input(pawn, weapon, false, melee_fixture_guid_text))
            return "stock_melee_fixture_stock_release_unverified";
        // Keep the verified stock aim until the AnimNotify runs and the other
        // seat proves the result. Cleanup restores the exact previous view.
        return std::format("stock-melee-guest-attempt\t{}\t{}\ttapped\t{:.8f}", melee_fixture_guid_text, label, distance);
    }
}
