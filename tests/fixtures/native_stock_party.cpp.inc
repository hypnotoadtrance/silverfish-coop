// Included only in the private stock party recovery verification translation unit.
#include "guest_melee.hpp"
#include "host_guest_save.hpp"
#include "resident_party_view.hpp"
#include "weather_reflection.hpp"

#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>

namespace
{
    namespace party_calls = silverfish::weather_reflection;
    namespace party_fixture = silverfish::native_resident_party_view;
    constexpr std::string_view stock_party_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_party_pawn = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto stock_party_save = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");

    bool stock_party_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_PARTY_RECOVERY_PROOF");
    }

    template <typename Property>
    Property* stock_party_input(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* property = field<Property>(function, name);
        return property && property->GetArrayDim() == 1 && property->GetOffset_Internal() == offset &&
            property->GetSize() == size && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ? property : nullptr;
    }

    U::UFunction* stock_party_script(U::UObject* pawn, const U::TCHAR* path, int count, int size)
    {
        auto* function = find<U::UFunction>(path);
        return live(pawn) && live(function) && function->GetOuterPrivate() == pawn->GetClassPrivate() &&
            pawn->GetFunctionByNameInChain(function->GetFName()) == function &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && !function->GetReturnProperty() &&
            function->GetNumParms() == count && function->GetParmsSize() == size ? function : nullptr;
    }

    double stock_party_distance(U::AActor* first, U::AActor* second)
    {
        const auto a = first->K2_GetActorLocation();
        const auto b = second->K2_GetActorLocation();
        return std::hypot(a.X() - b.X(), a.Y() - b.Y(), a.Z() - b.Z());
    }

    bool stock_party_approach(U::AActor* host, U::AActor* guest)
    {
        const auto initial_distance = stock_party_distance(host, guest);
        if (initial_distance >= 65. && initial_distance <= 185.) return true;
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        const auto center = guest->K2_GetActorLocation();
        const auto origin = host->K2_GetActorLocation();
        const auto facing = host->K2_GetActorRotation();
        auto* capsule = object_field(host, STR("CapsuleComponent"));
        party_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* half = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != host ||
            !half || !floor.qualified()) return false;
        height.invoke(capsule);
        const auto elevation = half->GetPropertyValueInContainer(height.data.data());
        if (!std::isfinite(elevation) || elevation < 20. || elevation > 120.) return false;
        constexpr std::array offsets{std::array{0., -115.}, std::array{115., 0.}, std::array{0., 115.},
            std::array{-115., 0.}, std::array{90., -90.}, std::array{90., 90.}, std::array{-90., 90.},
            std::array{-90., -90.}};
        for (const auto& offset : offsets)
        {
            const auto x = center.X() + offset[0], y = center.Y() + offset[1];
            const auto ground = floor.ground(host, guest, guest, x, y, center.Z() + 65., center.Z() - 200.);
            if (!ground) continue;
            const auto z = *ground + elevation + 2.;
            if (std::abs(z - center.Z()) <= 55. && host->K2_TeleportTo(U::FVector{x, y, z}, facing) &&
                stock_party_distance(host, guest) <= 185.) return true;
        }
        (void)host->K2_TeleportTo(origin, facing);
#endif
        return false;
    }

    bool stock_party_damage(U::AActor* pawn, U::AActor* host, double amount)
    {
        auto* function = stock_party_script(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage"), 4, 0x21);
        auto* damage = stock_party_input<U::FDoubleProperty>(function, STR("Damage"), 0, 8);
        auto* instigator = stock_party_input<U::FObjectProperty>(function, STR("Instagator"), 8, 8);
        auto* message = stock_party_input<U::FTextProperty>(function, STR("BackUp_DeathMessage"), 0x10, 0x10);
        auto* cancel = stock_party_input<U::FBoolProperty>(function, STR("ForceScopeCancel"), 0x20, 1);
        if (!damage || !instigator || !message || !cancel ||
            instigator->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor"))) return false;

        alignas(16) std::array<std::byte, 0x28> arguments{};
        message->InitializeValue_InContainer(arguments.data());
        const auto release = [message](std::byte* storage) { message->DestroyValue_InContainer(storage); };
        const std::unique_ptr<std::byte, decltype(release)> message_lifetime{arguments.data(), release};
        damage->SetPropertyValueInContainer(arguments.data(), amount);
        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(arguments.data()), host);
        pawn->ProcessEvent(function, arguments.data());
        return true;
    }

    bool stock_party_interact(U::AActor* pawn)
    {
        constexpr auto input_type = STR("/Script/EnhancedInput.InputActionValue");
        auto* input = find<U::UObject>(STR("/Game/Classes/Player/Player_Inputs/IA_Interact.IA_Interact"));
        auto* input_class = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        auto* library = find<U::UObject>(STR("/Script/EnhancedInput.Default__EnhancedInputLibrary"));
        party_calls::Call make{library, STR("/Script/EnhancedInput.EnhancedInputLibrary:MakeInputActionValueOfType"),
            5, 0x40, true};
        auto* x = make.param<U::FDoubleProperty>(STR("X"), 0, 8);
        auto* value_type = make.param<U::FEnumProperty>(STR("ValueType"), 0x18, 1);
        auto* value = make.param<U::FStructProperty>(STR("ReturnValue"), 0x20, 0x20, true);
        auto* action_type = field<U::FEnumProperty>(input, STR("ValueType"));
        auto* action_enum = action_type ? action_type->GetUnderlyingProperty() : nullptr;
        if (!live(input) || !input_class || input->GetClassPrivate() != input_class || !x || !value_type ||
            !value || value->GetStruct().Get() != find<U::UScriptStruct>(input_type) || !action_enum ||
            action_type->GetEnum().Get() != value_type->GetEnum().Get() || action_enum->GetSize() != 1 ||
            action_enum->GetUnsignedIntPropertyValue(action_type->ContainerPtrToValuePtr<void>(input)) != 0) return false;

        struct Event { U::UFunction* function; U::FStructProperty* value; U::FObjectProperty* source; };
        const auto bind = [&](const U::TCHAR* path) -> std::optional<Event> {
            auto* function = stock_party_script(pawn, path, 4, 0x30);
            auto* data = stock_party_input<U::FStructProperty>(function, STR("ActionValue"), 0, 0x20);
            auto* source = stock_party_input<U::FObjectProperty>(function, STR("SourceAction"), 0x28, 8);
            if (!data || data->GetStruct().Get() != value->GetStruct().Get() || !source ||
                source->GetPropertyClass().Get() != input_class ||
                !stock_party_input<U::FFloatProperty>(function, STR("ElapsedTime"), 0x20, 4) ||
                !stock_party_input<U::FFloatProperty>(function, STR("TriggeredTime"), 0x24, 4)) return {};
            return Event{function, data, source};
        };
        auto started = bind(STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Interact_K2Node_EnhancedInputActionEvent_19"));
        auto completed = bind(STR("/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Interact_K2Node_EnhancedInputActionEvent_21"));
        if (!started || !completed) return false;
        const U::FWeakObjectPtr lifetime{pawn};
        for (const auto& event : {*started, *completed})
        {
            alignas(16) std::array<std::byte, 0x30> args{};
            value->InitializeValue_InContainer(make.data.data());
            event.value->InitializeValue_InContainer(args.data());
            x->SetPropertyValueInContainer(make.data.data(), event.function == started->function ? 1. : 0.);
            make.invoke(library);
            event.value->CopyCompleteValue(args.data(), value->ContainerPtrToValuePtr<void>(make.data.data()));
            event.source->SetObjectPropertyValue(event.source->ContainerPtrToValuePtr<void>(args.data()), input);
            pawn->ProcessEvent(event.function, args.data());
            event.value->DestroyValue_InContainer(args.data());
            value->DestroyValue_InContainer(make.data.data());
            if (lifetime.Get() != pawn) return false;
        }
        return true;
    }

    std::string stock_party_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        const bool host = role == Role::host;
        if (!stock_party_fixture_enabled() || session::world_package(world) != stock_party_map ||
            !exact(local, stock_party_pawn) || !stock_actor(local, world, host ? 3 : 2) ||
            !exact(canonical, stock_party_save) || object_field(local, STR("Save")) != canonical)
            return "stock_party_fixture_scope_unavailable";

        auto* pawn = local;
        auto* save = canonical;
        if (host && request.pawn != "local")
        {
            const auto roster = session::observe_host_roster(world, stock_party_map, controller, local);
            if (!roster.roster) return "stock_party_fixture_roster_unavailable";
            const auto owners = silverfish::native_host_guest_save::live_guests(
                *roster.roster, canonical, silverfish::native_save_scope::selected_id());
            const auto peer = std::ranges::find(owners, request.pawn, &silverfish::native_host_guest_save::LiveGuest::pawn_name);
            if (peer == owners.end() || !exact(peer->pawn, stock_party_pawn) || !stock_actor(peer->pawn, world, 3) ||
                peer->save == canonical || !exact(peer->save, stock_party_save) ||
                object_field(peer->pawn, STR("Save")) != peer->save) return "stock_party_fixture_guest_save_unavailable";
            if (request.action == 103 && std::ranges::any_of(owners, [&](const auto& other) {
                return other.pawn != peer->pawn && stock_party_distance(local, other.pawn) <= 250.;
            })) return "stock_party_fixture_revive_target_ambiguous";
            pawn = peer->pawn;
            save = peer->save;
        }
        else if (request.pawn != "local") return "stock_party_fixture_local_only";

        auto* health = field<U::FDoubleProperty>(save, STR("PlayerHealth"));
        auto* dead = field<U::FBoolProperty>(pawn, STR("Dead"));
        if (!health || !dead) return "stock_party_fixture_health_schema";
        const auto before = health->GetPropertyValueInContainer(save);
        if (!std::isfinite(before)) return "stock_party_fixture_health_invalid";
        const auto name = RC::to_utf8_string(pawn->GetFullName());
        if (request.action == 102)
        {
            auto* crouch = field<U::FBoolProperty>(pawn, STR("bIsCrouched"));
            auto* weapon = field<U::FBoolProperty>(pawn, STR("IsWeaponBlocked"));
            auto* jump = field<U::FIntProperty>(pawn, STR("JumpMaxCount"));
            if (!crouch || !weapon || !jump) return "stock_party_fixture_posture_schema";
            return std::format("stock-party-posture\t{}\t{}\t{}\t{}\t{}\t{}", name, before,
                dead->GetPropertyValueInContainer(pawn) ? 1 : 0, crouch->GetPropertyValueInContainer(pawn) ? 1 : 0,
                weapon->GetPropertyValueInContainer(pawn) ? 1 : 0, jump->GetPropertyValueInContainer(pawn));
        }

        if (!host || pawn == local || dead->GetPropertyValueInContainer(pawn) ||
            ObjectArray(controller, STR("MenuStack")).size() != 0 || live(object_field(local, STR("HeldObject"))))
            return "stock_party_fixture_host_action_unavailable";
        if (request.action == 101)
        {
            const auto host_hp = health->GetPropertyValueInContainer(canonical);
            if (!std::isfinite(host_hp) || before <= 0. || before > 5000. ||
                party_fixture::downed(world, pawn) || !stock_party_approach(local, pawn))
                return "stock_party_fixture_lethal_setup_unavailable";
            const U::FWeakObjectPtr pawn_identity{pawn}, save_identity{save}, host_identity{canonical};
            if (!stock_party_damage(pawn, local, before + 1.)) return "stock_party_fixture_lethal_schema";
            if (pawn_identity.Get() != pawn || save_identity.Get() != save || host_identity.Get() != canonical ||
                object_field(pawn, STR("Save")) != save || object_field(local, STR("Save")) != canonical ||
                health->GetPropertyValueInContainer(canonical) != host_hp)
                return "stock_party_fixture_lethal_ownership_changed";
            return std::format("stock-party-fatal-fired\t{}\t{}\t{}\t{}", name, before,
                health->GetPropertyValueInContainer(save), dead->GetPropertyValueInContainer(pawn) ? 1 : 0);
        }

        if (request.action != 103 || !party_fixture::downed(world, pawn) || !(stock_party_distance(local, pawn) <= 225.))
            return "stock_party_fixture_revive_target_unavailable";
        auto* camera = object_field(local, STR("Camera"));
        const auto eye = zone_fixture_vector(camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        const auto original = stock_melee_control_rotation(controller);
        if (!eye || !original || camera->GetOuterPrivate() != local) return "stock_party_fixture_revive_view_unavailable";
        const auto center = pawn->K2_GetActorLocation();
        const double dx = center.X() - (*eye)[0], dy = center.Y() - (*eye)[1], dz = center.Z() - (*eye)[2];
        constexpr double degrees = 180. / std::numbers::pi;
        bool invoked = false;
        for (const auto height : {18., 0., 35., 75.})
        {
            const FixtureVector aim{std::atan2(dz + height, std::hypot(dx, dy)) * degrees,
                std::atan2(dy, dx) * degrees, 0.};
            melee_fixture::StockCameraPose previous;
            if (!stock_melee_control(controller, aim)) return "stock_party_fixture_revive_view_unavailable";
            if (!melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{aim, {}}, previous))
            {
                (void)stock_melee_control(controller, *original);
                return "stock_party_fixture_revive_view_unavailable";
            }
            const bool exact_focus = stock_melee_focus(local, pawn);
            auto* component = object_field(local, STR("InteractionTarget_Component"));
            auto* looked = object_field(local, STR("ActorBeingLookedAt"));
            const bool clear_focus = !live(component) && !live(looked);
            if (clear_focus || (exact_focus && (!live(component) || party_calls::owner(component) == pawn)))
                invoked = stock_party_interact(local);
            const bool control_restored = stock_melee_control(controller, *original);
            if (!melee_fixture::restore_stock_camera_pose(camera, previous) || !control_restored)
                return "stock_party_fixture_revive_view_restore_unverified";
            (void)stock_melee_focus(local, pawn);
            if (invoked) return "stock-party-revive-interact\t" + name;
        }
        return "stock_party_fixture_revive_focus_unavailable";
    }
}
