// Compiled into the private interaction translation unit only.
#include <numbers>

namespace silverfish::stock_door_fixture
{
    namespace U = RC::Unreal;

    std::string_view select_stock_sidearm(U::UObject* pawn)
    {
        const auto& binding = resident.binding;
        if (!env_flag("SILVERFISH_COOP_NATIVE_STOCK_QUICK_SLOT_PROOF") || !fixture_enabled() || !available() ||
            binding.pawn.Get() != pawn || !live_scope(binding) || !resident_visit_matches() || !standing(pawn) ||
            Clock::now() >= binding.expires || event_depth)
            return "stock_quick_slot_input_owner_unavailable";
        auto* action = find<U::UObject>(STR("/Game/Classes/Player/Player_Inputs/IA_Slot_SideArm.IA_Slot_SideArm"));
        const auto wrapper = live(action) ? bind_wrapper(pawn->GetClassPrivate(), action, STR(
            "/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Slot_SideArm_K2Node_EnhancedInputActionEvent_26"), 2)
            : Wrapper{};
        ValueFactory factory;
        if (!wrapper.function.Get() || !factory.bind(action, wrapper.value->GetStruct().Get()))
            return "stock_quick_slot_started_wrapper_unavailable";
        factory.dispatch(pawn, action, wrapper, true);
        return binding.pawn.Get() == pawn && live_scope(binding) && resident_visit_matches()
            ? "stock_sidearm_started" : "stock_quick_slot_input_owner_changed";
    }

    template <bool host>
    static std::string_view press_stock(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                                        const char* private_flag)
    {
        if (!env_flag(private_flag) || !fixture_enabled() || !available() || !standing(pawn) || !live(knob))
            return "door_fixture_stock_input_not_ready";
        Scope local;
        if constexpr (host)
        {
            if (const auto failure = bind_scope(local, address(pawn), true, pawn); !failure.empty()) return failure;
        }
        const auto& binding = host ? local : resident.binding;
        const auto current = [&] {
            if (binding.pawn.Get() != pawn || !live_scope(binding)) return false;
            return host || (Clock::now() < binding.expires && resident_visit_matches());
        };
        if (!current()) return host ? "door_fixture_stock_input_not_ready" : "door_fixture_guest_input_not_ready";
        if constexpr (!host) prune_resident_presses(Clock::now());
        auto* action = binding.action.Get();
        auto* held = field<U::FBoolProperty>(pawn, STR("Holding_Interact"));
        ValueFactory factory;
        if (event_depth || (!host && (resident.count || resident_sequence == max_sequence)) ||
            !held || held->GetPropertyValueInContainer(pawn) || !binding.completed.function.Get() ||
            !factory.bind(action, binding.started.value->GetStruct().Get()))
            return "door_fixture_stock_input_not_ready";

        auto* camera = object_field(pawn, STR("Camera"));
        auto* trace = find<U::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:LookTrace"));
        auto* eye = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        auto* vector = find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"));
        auto* eye_result = eye ? U::CastField<U::FStructProperty>(eye->GetReturnProperty()) : nullptr;
        auto* rotator = find<U::UScriptStruct>(STR("/Script/CoreUObject.Rotator"));
        auto* relative = live(camera) ? field<U::FStructProperty>(camera, STR("RelativeRotation")) : nullptr;
        if (!trace || trace->GetNumParms() || trace->GetParmsSize() || trace->HasAnyFunctionFlags(U::FUNC_Net) ||
            trace->GetOuterPrivate() != pawn->GetClassPrivate() ||
            !live(camera) || camera->GetOuterPrivate() != pawn || !eye_result || !vector || !rotator ||
            eye->GetNumParms() != 1 || eye->GetParmsSize() != sizeof(target) ||
            !eye->HasAnyFunctionFlags(U::FUNC_Native) || eye_result->GetOffset_Internal() ||
            eye_result->GetStruct().Get() != vector || !relative || relative->GetSize() != sizeof(target) ||
            relative->GetStruct().Get() != rotator)
            return "door_fixture_stock_look_trace_unavailable";

        struct Rotate
        {
            U::UFunction* fn;
            U::FStructProperty *rotation, *hit;
            U::FBoolProperty* teleport;

            Rotate(const U::TCHAR* path, U::UScriptStruct* type) :
                fn(find<U::UFunction>(path)), rotation(input<U::FStructProperty>(fn, STR("NewRotation"), 0)),
                hit(field<U::FStructProperty>(fn, STR("SweepHitResult"))),
                teleport(input<U::FBoolProperty>(fn, STR("bTeleport"), 0x118))
            {
                if (!fn || !fn->HasAnyFunctionFlags(U::FUNC_Native) || fn->GetNumParms() != 4 ||
                    fn->GetReturnProperty() || fn->GetParmsSize() > 512 || !rotation || !hit || !teleport ||
                    !input<U::FBoolProperty>(fn, STR("bSweep"), 0x18) || rotation->GetSize() != 24 ||
                    rotation->GetStruct().Get() != type || hit->GetOffset_Internal() != 0x20 ||
                    hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult"))) fn = nullptr;
            }

            void set(U::UObject* camera, const std::array<double, 3>& value) const
            {
                alignas(16) std::array<std::byte, 512> arguments{};
                StructParameter output(hit, arguments.data());
                std::memcpy(rotation->ContainerPtrToValuePtr<void>(arguments.data()), value.data(), sizeof(value));
                teleport->SetPropertyValueInContainer(arguments.data(), true);
                camera->ProcessEvent(fn, arguments.data());
            }
        };
        Rotate aim(STR("/Script/Engine.SceneComponent:K2_SetWorldRotation"), rotator);
        Rotate restore(STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation"), rotator);
        if (!aim.fn || !restore.fn) return "door_fixture_camera_rotation_unavailable";
        std::array<double, 3> saved{}, origin{};
        std::memcpy(saved.data(), relative->ContainerPtrToValuePtr<void>(camera), sizeof(saved));
        camera->ProcessEvent(eye, origin.data());
        const double dx = target[0] - origin[0], dy = target[1] - origin[1], dz = target[2] - origin[2];
        const double horizontal = std::hypot(dx, dy), distance = std::hypot(horizontal, dz);
        if (!std::isfinite(distance) || distance < 40 || distance > 235)
            return "door_fixture_guest_not_at_knob";
        constexpr double degrees = 180. / std::numbers::pi;
        aim.set(camera, {std::atan2(dz, horizontal) * degrees, std::atan2(dy, dx) * degrees, 0.});
        pawn->ProcessEvent(trace, nullptr);
        std::string_view result = "door_fixture_stock_focus_missed_exact_knob";
        if (pressed_focus(pawn, false).Get() == knob)
        {
            const auto before = resident_sequence;
            factory.dispatch(pawn, action, binding.started, true);
            if (!current()) return "door_fixture_input_owner_changed";
            factory.dispatch(pawn, action, binding.completed, false);
            if (!current()) return "door_fixture_input_owner_changed";
            held->SetPropertyValueInContainer(pawn, false);
            result = (host || (resident_sequence == before + 1 && resident.count == 1 &&
                resident.receipts[resident.first].focus.Get() == knob))
                ? "stock_interact_pressed" : "door_fixture_exact_press_not_recorded";
        }
        restore.set(camera, saved);
        pawn->ProcessEvent(trace, nullptr);
        return result;
    }

    std::string_view press(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                          const char* private_flag)
    {
        return press_stock<false>(pawn, knob, target, private_flag);
    }

    std::string_view press_host(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                               const char* private_flag)
    {
        return press_stock<true>(pawn, knob, target, private_flag);
    }
}
