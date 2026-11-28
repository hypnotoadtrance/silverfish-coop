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

    bool bound_inventory_event(U::UClass* owner, U::UFunction* function, U::UObject* action)
    {
        auto* binding = find<U::UObject>(STR(
            "/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:EnhancedInputActionDelegateBinding_0"));
        auto* type = find<U::UClass>(STR("/Script/EnhancedInput.EnhancedInputActionDelegateBinding"));
        auto* row_type = find<U::UScriptStruct>(STR("/Script/EnhancedInput.BlueprintEnhancedInputActionBinding"));
        auto* trigger_type = find<U::UEnum>(STR("/Script/EnhancedInput.ETriggerEvent"));
        if (!live(binding) || !type || binding->GetClassPrivate() != type || binding->GetOuterPrivate() != owner ||
            !row_type || !trigger_type) return false;
        auto* array = field<U::FArrayProperty>(binding, STR("InputActionDelegateBindings"));
        auto* inner = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        auto* source = field<U::FObjectProperty>(row_type, STR("InputAction"));
        auto* trigger = field<U::FEnumProperty>(row_type, STR("TriggerEvent"));
        auto* name = field<U::FNameProperty>(row_type, STR("FunctionNameToBind"));
        auto* number = trigger ? trigger->GetUnderlyingProperty() : nullptr;
        if (!inner || inner->GetStruct().Get() != row_type || !source || source->GetOffset_Internal() != 0 ||
            !trigger || trigger->GetEnum().Get() != trigger_type || trigger->GetOffset_Internal() != 8 ||
            !number || number->GetSize() != 1 || !name || name->GetOffset_Internal() != 0xc) return false;

        U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(binding));
        if (rows.Num() < 1 || rows.Num() > 128) return false;
        int matches{};
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            if (name->GetPropertyValueInContainer(row) != function->GetFName()) continue;
            const auto event = number->GetUnsignedIntPropertyValue(trigger->ContainerPtrToValuePtr<void>(row));
            if (source->GetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(row)) != action ||
                (event != 1 && event != 2)) return false; // Triggered and Started both represent the pressed edge.
            ++matches;
        }
        return matches == 1;
    }

    std::string_view press_stock_inventory_tab(U::UObject* pawn)
    {
        const auto& binding = resident.binding;
        const auto current = [&] {
            return available() && binding.pawn.Get() == pawn && live_scope(binding) && resident_visit_matches() &&
                standing(pawn) && Clock::now() < binding.expires && !event_depth;
        };
        if (!env_flag("SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_PROOF") || !fixture_enabled() || !current())
            return "stock_inventory_tab_owner_unavailable";

        auto* controller = binding.controller.Get();
        auto* action = find<U::UObject>(STR("/Game/Classes/Player/Player_Inputs/IA_Inventory.IA_Inventory"));
        auto* action_type = find<U::UClass>(STR("/Script/EnhancedInput.InputAction"));
        auto* function = find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:"
            "InpActEvt_IA_Inventory_K2Node_EnhancedInputActionEvent_0"));
        auto* value_type = find<U::UScriptStruct>(STR("/Script/EnhancedInput.InputActionValue"));
        if (!live(action) || !action_type || action->GetClassPrivate() != action_type || !value_type || !function ||
            function->GetOuterPrivate() != controller->GetClassPrivate() || function->GetNumParms() != 4 ||
            function->GetParmsSize() != 0x30 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !bound_inventory_event(controller->GetClassPrivate(), function, action))
            return "stock_inventory_tab_wrapper_unavailable";

        Wrapper wrapper;
        wrapper.value = input<U::FStructProperty>(function, STR("ActionValue"), 0);
        wrapper.elapsed = input<U::FFloatProperty>(function, STR("ElapsedTime"), 0x20);
        wrapper.triggered = input<U::FFloatProperty>(function, STR("TriggeredTime"), 0x24);
        wrapper.source = input<U::FObjectProperty>(function, STR("SourceAction"), 0x28);
        if (!wrapper.value || wrapper.value->GetSize() != 0x20 || wrapper.value->GetStruct().Get() != value_type ||
            !wrapper.elapsed || !wrapper.triggered || !wrapper.source ||
            wrapper.source->GetPropertyClass().Get() != action_type) return "stock_inventory_tab_schema_unavailable";
        wrapper.function = function;

        ValueFactory factory;
        if (!factory.bind(action, value_type)) return "stock_inventory_tab_value_unavailable";
        factory.dispatch(controller, action, wrapper, true);
        return current() ? "stock_inventory_tab_invoked" : "stock_inventory_tab_owner_changed";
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
