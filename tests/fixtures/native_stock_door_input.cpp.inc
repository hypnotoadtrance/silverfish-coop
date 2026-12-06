// Compiled into the private interaction translation unit only.
#include <numbers>

namespace silverfish::stock_door_fixture
{
    namespace U = RC::Unreal;

    std::string_view select_stock_sidearm(U::UObject* pawn)
    {
        const auto& binding = resident.binding;
        if ((!env_flag("SILVERFISH_COOP_NATIVE_STOCK_QUICK_SLOT_PROOF") &&
             !env_flag("SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_DROP_PROOF")) || !fixture_enabled() || !available() ||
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

    std::string_view hold_stock_reload(U::UObject* pawn)
    {
        const auto& binding = resident.binding;
        const auto current = [&] {
            return available() && binding.pawn.Get() == pawn && live_scope(binding) && resident_visit_matches() &&
                standing(pawn) && Clock::now() < binding.expires && !event_depth;
        };
        if (!env_flag("SILVERFISH_COOP_NATIVE_STOCK_RELOAD_PROOF") || !fixture_enabled() || !current())
            return "stock_reload_hold_owner_unavailable";
        auto* action = find<U::UObject>(STR("/Game/Classes/Player/Player_Inputs/IA_Reload.IA_Reload"));
        auto* changing = field<U::FBoolProperty>(pawn, STR("IsChangingAmmo"));
        if (!live(action) || !changing || changing->GetPropertyValueInContainer(pawn))
            return "stock_reload_hold_input_unavailable";
        auto* pawn_type = pawn->GetClassPrivate();
        const auto started = bind_wrapper(pawn_type, action, STR(
            "/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Reload_K2Node_EnhancedInputActionEvent_31"), 2);
        const auto triggered = bind_wrapper(pawn_type, action, STR(
            "/Game/Classes/Player/Player_FP.Player_FP_C:InpActEvt_IA_Reload_K2Node_EnhancedInputActionEvent_30"), 1);
        ValueFactory factory;
        if (!started.function.Get() || !triggered.function.Get() || !factory.bind(action, started.value->GetStruct().Get()))
            return "stock_reload_hold_wrappers_unavailable";
        factory.dispatch(pawn, action, started, true);
        if (!current()) return "stock_reload_hold_owner_changed";

        alignas(std::max_align_t) std::array<std::byte, 0x40> input_value{};
        alignas(std::max_align_t) std::array<std::byte, 0x30> parameters{};
        StructParameter result(factory.output, input_value.data());
        StructParameter value(triggered.value, parameters.data());
        factory.make_value(input_value.data(), 1.0);
        triggered.value->CopyCompleteValue(triggered.value->ContainerPtrToValuePtr<void>(parameters.data()),
            factory.output->ContainerPtrToValuePtr<void>(input_value.data()));
        triggered.elapsed->SetPropertyValueInContainer(parameters.data(), 0.35f);
        triggered.triggered->SetPropertyValueInContainer(parameters.data(), 0.35f);
        triggered.source->SetObjectPropertyValue(triggered.source->ContainerPtrToValuePtr<void>(parameters.data()), action);
        pawn->ProcessEvent(static_cast<U::UFunction*>(triggered.function.Get()), parameters.data());
        return current() && changing->GetPropertyValueInContainer(pawn) ? "stock_reload_hold_opened"
            : "stock_reload_hold_did_not_open";
    }

    template <bool host, bool dispatch = true>
    static std::string_view press_stock(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                                        const char* private_flag, std::string* aimed_focus = nullptr,
                                        std::array<std::string, 2>* exact_focus = nullptr
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
                                        , fixture::stock_crate_input_timing::Sample* timing = nullptr
#endif
                                        , bool stage_focus = false
                                        )
    {
        const std::string_view flag{private_flag};
        const bool wipe = flag == "SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF";
        const bool detail = wipe || (host && (flag == "SILVERFISH_COOP_NATIVE_STOCK_DOOR_PROOF" ||
                                             flag == "SILVERFISH_COOP_NATIVE_STOCK_CRATE_PROOF"));
        const auto unready = [detail](std::string_view reason) -> std::string_view {
            return detail ? reason : "door_fixture_stock_input_not_ready";
        };
        if (!env_flag(private_flag) || !fixture_enabled()) return unready("door_fixture_stock_flag_unavailable");
        if (!available()) return unready("door_fixture_stock_hook_unavailable");
        if (!standing(pawn)) return unready("door_fixture_stock_pawn_not_standing");
        if (!live(knob)) return unready("door_fixture_stock_knob_unavailable");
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
        if (!current()) return host ? unready("door_fixture_stock_scope_changed") : "door_fixture_guest_input_not_ready";
        auto* action = binding.action.Get();
        auto* held = field<U::FBoolProperty>(pawn, STR("Holding_Interact"));
        ValueFactory factory;
        if constexpr (dispatch)
        {
            if constexpr (!host) prune_resident_presses(Clock::now());
            if (event_depth || (!host && (resident.count || resident_sequence == max_sequence)))
                return unready("door_fixture_stock_input_busy");
            if (!held) return unready("door_fixture_stock_held_field_unavailable");
            if (!binding.completed.function.Get()) return unready("door_fixture_stock_completed_wrapper_unavailable");
            if (!factory.bind(action, binding.started.value->GetStruct().Get()))
                return unready("door_fixture_stock_input_value_unavailable");
            // These isolated checks can inherit a held input from an earlier scripted press.
            if ((host || wipe) && held->GetPropertyValueInContainer(pawn))
            {
                factory.dispatch(pawn, action, binding.completed, false);
                if (!current()) return "door_fixture_input_owner_changed";
                held->SetPropertyValueInContainer(pawn, false);
            }
            if (held->GetPropertyValueInContainer(pawn)) return unready("door_fixture_stock_interact_held");
        }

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
        auto* component = pressed_focus(pawn, false).Get();
        if (stage_focus && component != knob)
        {
            // Lamps in the isolated duplicate room can be occluded by its geometry.
            // Set only the stock focus after checking the acting pawn's actual reach.
            auto* actor = knob->GetOuterPrivate();
            auto* target_component = field<U::FObjectProperty>(pawn, STR("InteractionTarget_Component"));
            auto* target_actor = field<U::FObjectProperty>(pawn, STR("ActorBeingLookedAt"));
            auto* can_interact = field<U::FBoolProperty>(pawn, STR("CanInteract"));
            if (target_component && target_actor && can_interact &&
                silverfish::native_interaction_input::guest_interaction_in_reach(pawn, actor, knob))
            {
                target_component->SetObjectPropertyValue(target_component->ContainerPtrToValuePtr<void>(pawn), knob);
                target_actor->SetObjectPropertyValue(target_actor->ContainerPtrToValuePtr<void>(pawn), actor);
                can_interact->SetPropertyValueInContainer(pawn, true);
                component = pressed_focus(pawn, false).Get();
            }
        }
        if (aimed_focus || exact_focus)
        {
            auto* actor = live(component) ? component->GetOuterPrivate() : object_field(pawn, STR("ActorBeingLookedAt"));
            if (aimed_focus)
            {
                *aimed_focus = live(actor) ? RC::to_utf8_string(actor->GetFName().ToString()).substr(0, 40) : "none";
                if (live(component)) aimed_focus->append(".").append(RC::to_utf8_string(component->GetFName().ToString()));
            }
            if (exact_focus)
            {
                auto* reported = object_field(pawn, STR("InteractionTarget_Component"));
                *exact_focus = {live(actor) ? RC::to_utf8_string(actor->GetFullName()) : "-",
                                live(reported) ? RC::to_utf8_string(reported->GetFullName()) : "-"};
            }
        }
        std::string_view result = "door_fixture_stock_focus_missed_exact_knob";
        if (component == knob)
        {
            if constexpr (!dispatch) result = "stock_focus_matched";
            else
            {
                std::optional<bool> latch_intent;
                if constexpr (!host)
                {
                    if (flag == "SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF" &&
                        knob->GetOuterPrivate()->GetClassPrivate()->GetPathName() ==
                            STR("/Game/Assets/StaticMeshes/Doors/DoorLatch_BP.DoorLatch_BP_C"))
                    {
                        const auto power_seat = resident_power_seat(pawn);
                        latch_intent = silverfish::native_stock_power::capture_press(power_seat, knob);
                        if (!latch_intent)
                        {
                            restore.set(camera, saved);
                            pawn->ProcessEvent(trace, nullptr);
                            return "stock_power_fixture_latch_press_not_captured";
                        }
                    }
                }
                const auto before = resident_sequence;
                factory.dispatch(pawn, action, binding.started, true
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
                    , timing ? &timing->dispatched_us : nullptr
#endif
                    );
                if (!current()) return "door_fixture_input_owner_changed";
                factory.dispatch(pawn, action, binding.completed, false);
                if (!current()) return "door_fixture_input_owner_changed";
                held->SetPropertyValueInContainer(pawn, false);
                result = (host || (resident_sequence == before + 1 && resident.count == 1 &&
                    resident.receipts[resident.first].focus.Get() == knob))
                    ? "stock_interact_pressed" : "door_fixture_exact_press_not_recorded";
                if (latch_intent && result == "stock_interact_pressed" &&
                    resident.receipts[resident.first].desired_power != latch_intent)
                    result = "stock_power_fixture_latch_intent_missing_from_input_queue";
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
                if constexpr (!host)
                    if (timing && result == "stock_interact_pressed") timing->sequence = resident_sequence;
#endif
            }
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

    std::string_view press_staged_lamp(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                                      const char* private_flag)
    {
        return press_stock<false>(pawn, knob, target, private_flag, nullptr, nullptr
#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
            , nullptr
#endif
            , true);
    }

#ifdef SILVERFISH_PRIVATE_CRATE_INPUT_TIMING
    std::string_view press_timed(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                                const char* private_flag, std::int64_t submitted_us)
    {
        auto& timing = fixture::stock_crate_input_timing::sample;
        timing = {.submitted_us = submitted_us};
        return press_stock<false>(pawn, knob, target, private_flag, nullptr, nullptr, &timing);
    }
#endif

    std::string_view press_with_focus(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                                     const char* private_flag, std::string& focus)
    {
        return press_stock<false>(pawn, knob, target, private_flag, &focus);
    }

    std::string_view focus_only(U::UObject* pawn, U::UObject* box, const std::array<double, 3>& target,
                                const char* private_flag, std::string& focus)
    {
        return press_stock<false, false>(pawn, box, target, private_flag, &focus);
    }

    std::string_view press_with_exact_focus(U::UObject* pawn, U::UObject* box, const std::array<double, 3>& target,
                                            const char* private_flag, std::array<std::string, 2>& focus)
    {
        return press_stock<false>(pawn, box, target, private_flag, nullptr, &focus);
    }

    std::string_view press_host(U::UObject* pawn, U::UObject* knob, const std::array<double, 3>& target,
                               const char* private_flag)
    {
        return press_stock<true>(pawn, knob, target, private_flag);
    }
}

namespace silverfish::stock_power_fixture
{
    namespace U = RC::Unreal;
    namespace power = native_stock_power;
    constexpr const char* power_proof = "SILVERFISH_COOP_NATIVE_STOCK_POWER_PROOF";
    constexpr std::string_view warehouse_circuit =
        "CircutBox_BP_C /Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.CircutBox_BP_C_1";
    constexpr std::string_view warehouse_latch =
        "DoorLatch_BP_C /Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.DoorLatch_BP_C_2";

    bool streamed_lever(std::string_view name)
    {
        return name.starts_with("Switch_Lever_Toggle_01_BP_C /Game/Classes/Maps/Maps_SafeZones/CoopForgeSwitches.") &&
            (name.ends_with(":PersistentLevel.Switch_Lever_Toggle_01_BP_C_3") ||
             name.ends_with(":PersistentLevel.Switch_Lever_Toggle_01_BP_C_4"));
    }

    bool perdition_power(std::string_view name)
    {
        const auto separator = name.find(' ');
        constexpr std::string_view level = "/Game/Classes/Maps/Maps_Dungeons/CoopPerditionPower.Perdition_01_P:PersistentLevel.";
        return separator != name.npos && name.substr(separator + 1).starts_with(level);
    }

    bool qualified(const power::Seat& seat, std::string_view name = {})
    {
        const auto* world = name == warehouse_latch ? STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P")
            : name == warehouse_circuit || name.starts_with("Prop_Radio01_C ") ? STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P")
            : STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P");
        return env_flag(power_proof) && fixture_enabled() && available() && native_stock_door::qualified_seat(seat) &&
            standing(seat.pawn) && seat.world->GetPathName() == world;
    }

    std::string discover_tv(const power::Seat& seat)
    {
        if (!qualified(seat)) return "stock_power_fixture_scope_unavailable";
        constexpr std::array types{
            STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_01.Prop_TV_01_C"),
            STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_02.Prop_TV_02_C"),
            STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_03.Prop_TV_03_C"),
        };
        std::string selected;
        for (const auto* path : types)
        {
            auto* type = find<U::UClass>(path);
            if (!type) continue;
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(seat.world, type, actors);
            for (auto* actor : actors)
            {
                auto* working = live(actor) ? field<U::FBoolProperty>(actor, STR("Working")) : nullptr;
                if (!working || !working->GetPropertyValueInContainer(actor) ||
                    actor->GetLevel() != object_field(seat.world, STR("PersistentLevel"))) continue;
                auto name = RC::to_utf8_string(actor->GetFullName());
                if ((selected.empty() || name < selected) && power::read(seat, name))
                    selected = std::move(name);
            }
        }
        return selected.empty() ? "stock_power_fixture_working_tv_unavailable" : selected;
    }

    struct LampGlassLayout
    {
        U::FWeakObjectPtr material;
        std::uint8_t collision{};
        bool actor_collision{};
        bool hidden{};
    };

    std::optional<LampGlassLayout> gas_lamp_layout(U::UObject* actor)
    {
        namespace reflection = silverfish::weather_reflection;
        if (!live(actor) || std::ranges::find(gas_lamp_classes, actor->GetClassPrivate()->GetPathName()) == gas_lamp_classes.end())
            return {};
        auto* mesh = object_field(actor, STR("PropMesh"));
        auto* sphere = object_field(actor, STR("Sphere"));
        if (!live(mesh) || !live(sphere) || mesh->GetOuterPrivate() != actor || sphere->GetOuterPrivate() != actor) return {};
        reflection::Call material{mesh, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2, 16};
        reflection::Call mode{sphere, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        if (!material.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !material.object(STR("ReturnValue"), 8, STR("/Script/Engine.MaterialInterface"), true) ||
            !mode.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true)) return {};
        material.copy_at(0, std::int32_t{1});
        material.invoke(mesh);
        mode.invoke(sphere);
        auto* glass = material.output(8);
        if (!live(glass)) return {};
        return LampGlassLayout{glass, std::to_integer<std::uint8_t>(mode.data[0]),
            static_cast<U::AActor*>(actor)->GetActorEnableCollision(), reflection::flag(actor, STR("bHidden")) == true};
    }

    struct LampRepairFixture
    {
        U::FWeakObjectPtr actor;
        LampGlassLayout original;
    };
    std::array<LampRepairFixture, gas_lamp_classes.size()> lamp_repair_fixtures;

    std::string repair_stock_gas_lamp(U::UObject* actor, power::State state, bool remember)
    {
        namespace reflection = silverfish::weather_reflection;
        const auto kind = std::ranges::find(gas_lamp_classes, actor->GetClassPrivate()->GetPathName());
        auto& fixture = lamp_repair_fixtures[kind - gas_lamp_classes.begin()];
        if (remember)
        {
            const auto layout = gas_lamp_layout(actor);
            if (!layout || state.lamp != power::LampCondition::intact) return "stock_gas_glass_baseline_unavailable";
            fixture = {actor, *layout};
            return "stock_gas_glass_remembered";
        }

        auto* mesh = object_field(actor, STR("PropMesh"));
        auto* sphere = object_field(actor, STR("Sphere"));
        auto* glass = fixture.original.material.Get();
        auto* broken = field<U::FBoolProperty>(actor, STR("Broken_0"));
        if (fixture.actor.Get() != actor || state.powered || state.lamp != power::LampCondition::broken ||
            !broken || !live(glass) || !live(mesh) || !live(sphere) ||
            mesh->GetOuterPrivate() != actor || sphere->GetOuterPrivate() != actor)
            return "stock_gas_glass_repair_unavailable";
        reflection::Call material{mesh, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2, 16};
        reflection::Call mode{sphere, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        if (!material.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !material.object(STR("Material"), 8, STR("/Script/Engine.MaterialInterface")) ||
            !mode.param<U::FByteProperty>(STR("NewType"), 0, 1)) return "stock_gas_glass_repair_schema";
        material.copy_at(0, std::int32_t{1});
        material.copy_at(8, glass);
        mode.copy_at(0, fixture.original.collision);
        material.invoke(mesh);
        static_cast<U::AActor*>(actor)->SetActorHiddenInGame(fixture.original.hidden);
        static_cast<U::AActor*>(actor)->SetActorEnableCollision(fixture.original.actor_collision);
        mode.invoke(sphere);
        broken->SetPropertyValueInContainer(actor, false);
        return "stock_gas_glass_restored";
    }

    std::string read(const power::Seat& seat, std::string_view name)
    {
        const bool sample_glass = name.starts_with("glass-layout@");
        if (sample_glass) name.remove_prefix(13);
        const bool sample_media = name.starts_with("sample-media@");
        if (sample_media) name.remove_prefix(13);
        const bool frame_lamp = name.starts_with("frame-lamp@");
        const bool sample_lamp = name.starts_with("sample-lamp@");
        if (frame_lamp) name.remove_prefix(11);
        if (sample_lamp) name.remove_prefix(12);
        if (!qualified(seat, name)) return "stock_power_fixture_scope_unavailable";
        if (frame_lamp || sample_lamp)
        {
            if (!seat.server || !name.ends_with(":PersistentLevel.Prop_GassLight_02_C_1"))
                return "stock_lamp_render_scope_unavailable";
            auto* lamp = native_zone::find_level_actor(seat.world, name.substr(name.find(' ') + 1));
            if (!live(lamp)) return sample_lamp ? "stock-lamp-absent" : "stock_lamp_render_actor_unavailable";
            if (RC::to_utf8_string(lamp->GetFullName()) != name ||
                lamp->GetLevel() != object_field(seat.world, STR("PersistentLevel")))
                return "stock_lamp_render_identity_unavailable";
            namespace reflection = silverfish::weather_reflection;
            if (frame_lamp)
            {
                auto* pawn = static_cast<U::AActor*>(seat.pawn);
                auto* controller = object_field(pawn, STR("Controller"));
                const auto target = lamp->K2_GetActorLocation();
                const auto origin = pawn->K2_GetActorLocation();
                constexpr double degrees = 180. / std::numbers::pi;
                constexpr std::array directions{std::array{0., 165.}, std::array{165., 0.},
                    std::array{0., -165.}, std::array{-165., 0.}};
                reflection::Call face{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, 24};
                if (!face.structure(STR("NewRotation"), 0, 24, STR("/Script/CoreUObject.Rotator")))
                    return "stock_lamp_render_camera_unavailable";
                auto ordered = directions;
                std::ranges::sort(ordered, [&](const auto& left, const auto& right) {
                    auto distance = [&](const auto& direction) {
                        return std::hypot(target.X() + direction[0] - origin.X(), target.Y() + direction[1] - origin.Y());
                    };
                    return distance(left) < distance(right);
                });
                for (const auto& direction : ordered)
                {
                    const U::FVector position{target.X() + direction[0], target.Y() + direction[1], target.Z() + 40.};
                    if (!pawn->K2_TeleportTo(position, pawn->K2_GetActorRotation())) continue;
                    const std::array rotation{std::atan2(-92., 165.) * degrees,
                                              std::atan2(-direction[1], -direction[0]) * degrees, 0.};
                    std::memcpy(face.data.data(), rotation.data(), sizeof(rotation));
                    face.invoke(controller);
                    return "stock-lamp-framed";
                }
                return "stock_lamp_render_position_unavailable";
            }
            auto* function = reflection::find<U::UFunction>(STR("/Script/Engine.Actor:WasRecentlyRendered"));
            const auto size = function ? function->GetParmsSize() : 0;
            reflection::Call rendered{lamp, STR("/Script/Engine.Actor:WasRecentlyRendered"), 2, static_cast<std::size_t>(size)};
            auto* recent = rendered.param<U::FBoolProperty>(STR("ReturnValue"), sizeof(float), 1, true);
            if (!recent || !rendered.param<U::FFloatProperty>(STR("Tolerance"), 0, sizeof(float)))
                return "stock_lamp_render_readback_unavailable";
            rendered.copy_at(0, .3f);
            rendered.invoke(lamp);
            return std::format("stock-lamp-render\t{}\t{}\t{}",
                recent->GetPropertyValueInContainer(rendered.data.data()),
                lamp->GetActorEnableCollision(), reflection::flag(lamp, STR("bActorIsBeingDestroyed")) == true);
        }
        std::string_view reason;
        const auto state = power::read(seat, name, &reason);
        if (!state) return std::string(reason);
        auto* actor = find<U::UObject>(RC::to_wstring(name.substr(name.find(' ') + 1)).c_str());
        if (sample_glass)
        {
            const auto layout = gas_lamp_layout(actor);
            if (!layout) return "stock_gas_glass_layout_unavailable";
            return std::format("stock-gas-glass|{}|{}|{}|{}", RC::to_utf8_string(layout->material.Get()->GetPathName()),
                layout->collision, layout->actor_collision, layout->hidden);
        }
        if (sample_media)
        {
            const bool radio = name.starts_with("Prop_Radio01_C ");
            auto* player = object_field(actor, radio ? STR("MediaPlayer") : STR("MediaPlayer_Ref"));
            auto playing = silverfish::weather_reflection::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:IsPlaying"));
            // The muted test still exposes the radio's actual opened file.
            if (!state->media.empty() && (radio || playing == true)) return "stock-media-file\t" + state->media;
            return "stock-media-not-ready";
        }
        if (name == warehouse_latch)
        {
            auto* door = object_field(actor, STR("Door"));
            if (!live(door) || door->GetPathName() != STR("/Game/Classes/Maps/Maps_OverWorld/"
                "CrossRoads_P.CrossRoads_P:PersistentLevel.Door_Metal_03_Window_BP_C_16"))
                return "stock_power_fixture_linked_warehouse_door_unavailable";
        }
        const bool branch = perdition_power(name) && name.starts_with("BasicBranch_BP_C ");
        if (name == warehouse_circuit || streamed_lever(name) || branch)
        {
            auto* linked = field<U::FArrayProperty>(actor, branch ? STR("Actors_ToPower") : STR("ActorsToPower"));
            auto* entry = linked ? U::CastField<U::FObjectProperty>(linked->GetInner()) : nullptr;
            if (!entry) return "stock_power_fixture_circuit_links_unavailable";
            U::FScriptArrayHelper targets(linked, linked->ContainerPtrToValuePtr<void>(actor));
            if (targets.Num() > 256) return "stock_power_fixture_circuit_links_unavailable";
            unsigned bulbs{}, visible{};
            for (int index = 0; index < targets.Num(); ++index)
            {
                auto* target = entry->GetObjectPropertyValue(targets.GetRawPtr(index));
                if (!live(target)) continue;
                auto* bulb = object_field(target, STR("PointLight"));
                if (!live(bulb)) bulb = object_field(target, STR("SpotLight"));
                auto* on = field<U::FBoolProperty>(bulb, STR("bVisible"));
                if (!on || bulb->GetOuterPrivate() != target) continue;
                ++bulbs;
                if (on->GetPropertyValueInContainer(bulb)) ++visible;
            }
            return std::format("circuit\t{}\t{}\t{}", state->powered ? 1 : 0, bulbs, visible);
        }
        if (perdition_power(name) && name.starts_with("GarageDoor_01_BP_C "))
        {
            auto* panel = object_field(actor, STR("Door_A"));
            auto* location = live(panel) ? field<U::FStructProperty>(panel, STR("RelativeLocation")) : nullptr;
            std::array<double, 3> xyz{};
            if (!location || panel->GetOuterPrivate() != actor || location->GetSize() != sizeof(xyz) ||
                location->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")))
                return "stock_power_fixture_door_position_unavailable";
            std::memcpy(xyz.data(), location->ContainerPtrToValuePtr<void>(panel), sizeof(xyz));
            return std::format("garage\t{}\t{:.3f}\t{:.3f}\t{:.3f}", state->powered ? 1 : 0, xyz[0], xyz[1], xyz[2]);
        }
        constexpr std::array lamps{"none", "intact", "broken", "removed"};
        auto result = std::string{state->powered ? "power\t1\t" : "power\t0\t"} +
            lamps.at(static_cast<std::size_t>(state->lamp));
        if (state->lamp == power::LampCondition::broken && live(actor) &&
            std::ranges::find(gas_lamp_classes, actor->GetClassPrivate()->GetPathName()) != gas_lamp_classes.end())
        {
            namespace reflected = silverfish::weather_reflection;
            auto* mesh = object_field(actor, STR("PropMesh"));
            reflected::Call material{mesh, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2, 16};
            if (!material.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
                !material.object(STR("ReturnValue"), 8, STR("/Script/Engine.MaterialInterface"), true))
                return "stock_gas_lamp_glass_unavailable";
            material.copy_at(0, std::int32_t{1});
            material.invoke(mesh);
            auto* glass = material.output(8);
            return result + (live(glass) && glass->GetPathName() ==
                STR("/Game/Assets/Materials/Mat_Misc/M_Invisible.M_Invisible") ? "\tglass\t0" : "\tglass\t1");
        }
        auto* light = object_field(actor, STR("PointLight"));
        if (!live(light)) light = object_field(actor, STR("SpotLight"));
        auto* visible = field<U::FBoolProperty>(light, STR("bVisible"));
        if (visible && light->GetOuterPrivate() == actor &&
            (field<U::FBoolProperty>(actor, STR("Lit")) || field<U::FBoolProperty>(actor, STR("Broken"))))
            result += visible->GetPropertyValueInContainer(light) ? "\tlight\t1" : "\tlight\t0";
        return result;
    }

    std::string toggle_host_gas_lamp(const power::Seat& seat, std::string_view name)
    {
        const bool remember = name.starts_with("remember-glass@");
        const bool restore = name.starts_with("restore-glass@");
        if (remember) name.remove_prefix(15);
        if (restore) name.remove_prefix(14);
        const bool break_lamp = name.starts_with("break@");
        const bool remove_lamp = name.starts_with("remove@");
        if (break_lamp) name.remove_prefix(6);
        if (remove_lamp) name.remove_prefix(7);
        const auto state = !seat.server && qualified(seat, name) ? power::read(seat, name) : std::nullopt;
        if (!state)
            return "stock_gas_lamp_scope_unavailable";
        auto* actor = find<U::UObject>(RC::to_wstring(name.substr(name.find(' ') + 1)).c_str());
        if (!live(actor) || RC::to_utf8_string(actor->GetFullName()) != name ||
            std::ranges::find(gas_lamp_classes, actor->GetClassPrivate()->GetPathName()) == gas_lamp_classes.end())
            return "stock_gas_lamp_actor_unavailable";
        if (remember || restore) return repair_stock_gas_lamp(actor, *state, remember);
        if (remove_lamp)
        {
            static_cast<U::AActor*>(actor)->K2_DestroyActor();
            return "stock_gas_lamp_removal_invoked";
        }
        if (break_lamp)
        {
            if (state->powered || state->lamp != power::LampCondition::intact) return "stock_gas_lamp_not_unlit";
            const U::FName entry{STR("PropBroken"), U::FNAME_Find};
            auto* method = actor->GetClassPrivate()->GetFunctionByNameInChain(entry);
            auto* location = input<U::FStructProperty>(method, STR("HitLoc"), 0);
            auto* instigator = input<U::FObjectProperty>(method, STR("Instigator"), 24);
            auto* instigator_type = instigator ? instigator->GetPropertyClass().Get() : nullptr;
            if (!location || location->GetSize() != 24 ||
                location->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
                !instigator_type || !seat.pawn->IsA(instigator_type) || method->GetNumParms() != 2 ||
                method->GetParmsSize() != 32 || method->GetReturnProperty() ||
                method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return "stock_gas_lamp_break_unavailable";
            alignas(8) std::array<std::byte, 32> args{};
            const auto point = static_cast<U::AActor*>(actor)->K2_GetActorLocation();
            const std::array coords{point.X(), point.Y(), point.Z()};
            std::memcpy(args.data(), coords.data(), 24);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), seat.pawn);
            actor->ProcessEvent(method, args.data());
            return "stock_gas_lamp_break_invoked";
        }
        auto* component = object_field(actor, STR("PropMesh"));
        const auto event = U::FName{STR("SendInteractionToActor"), U::FNAME_Find};
        auto* method = actor->GetClassPrivate()->GetFunctionByNameInChain(event);
        auto* player = input<U::FObjectProperty>(method, STR("Player"), 0);
        auto* hit = input<U::FObjectProperty>(method, STR("HitComponent"), sizeof(void*));
        auto* player_type = player ? player->GetPropertyClass().Get() : nullptr;
        auto* hit_type = hit ? hit->GetPropertyClass().Get() : nullptr;
        if (!live(component) || component->GetOuterPrivate() != actor || !player_type || !hit_type ||
            method->GetNumParms() != 2 || method->GetParmsSize() != 2 * sizeof(void*) ||
            method->GetReturnProperty() || method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !seat.pawn->IsA(player_type) || !component->IsA(hit_type))
            return "stock_gas_lamp_interaction_unavailable";
        alignas(void*) std::array<std::byte, 2 * sizeof(void*)> args{};
        player->SetObjectPropertyValue(player->ContainerPtrToValuePtr<void>(args.data()), seat.pawn);
        hit->SetObjectPropertyValue(hit->ContainerPtrToValuePtr<void>(args.data()), component);
        actor->ProcessEvent(method, args.data());
        return "stock_gas_lamp_interaction_invoked";
    }

    std::string press(const power::Seat& seat, std::string_view name)
    {
        if (!qualified(seat, name) || !power::read(seat, name)) return "stock_power_fixture_scope_unavailable";
        auto* actor = find<U::UObject>(RC::to_wstring(name.substr(name.find(' ') + 1)).c_str());
        if (!live(actor) || RC::to_utf8_string(actor->GetFullName()) != name) return "stock_power_fixture_actor_missing";
        const bool gas = std::ranges::find(gas_lamp_classes, actor->GetClassPrivate()->GetPathName()) != gas_lamp_classes.end();
        auto* box = object_field(actor, gas ? STR("PropMesh") : name == warehouse_latch ? STR("Box_Knob") : STR("Box"));
        auto* working = field<U::FBoolProperty>(actor, STR("Working"));
        auto* box_type = find<U::UClass>(gas ? STR("/Script/Engine.StaticMeshComponent") : STR("/Script/Engine.BoxComponent"));
        if (!live(box) || box->GetClassPrivate() != box_type || box->GetOuterPrivate() != actor ||
            (working && !working->GetPropertyValueInContainer(actor))) return "stock_power_fixture_device_unavailable";

        auto* location = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        auto* result = location ? U::CastField<U::FStructProperty>(location->GetReturnProperty()) : nullptr;
        std::array<double, 3> target{};
        if (!result || location->GetNumParms() != 1 || location->GetParmsSize() != sizeof(target) ||
            !location->HasAnyFunctionFlags(U::FUNC_Native) || result->GetOffset_Internal() ||
            result->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")))
            return "stock_power_fixture_position_unavailable";
        box->ProcessEvent(location, target.data());
        if (!std::ranges::all_of(target, [](double coordinate) { return std::isfinite(coordinate) && std::abs(coordinate) < 1e7; }))
            return "stock_power_fixture_position_unavailable";

        auto* pawn = static_cast<U::AActor*>(seat.pawn);
        auto invoke = seat.server ? stock_door_fixture::press : stock_door_fixture::press_host;
        if (seat.server && gas) invoke = stock_door_fixture::press_staged_lamp;
        const auto missed = [](std::string_view message) {
            return message == "door_fixture_guest_not_at_knob" || message == "door_fixture_stock_focus_missed_exact_knob";
        };
        auto outcome = invoke(pawn, box, target, power_proof);
        if (!missed(outcome)) return std::string(outcome);

        const auto original = pawn->K2_GetActorLocation();
        const auto facing = pawn->K2_GetActorRotation();
        // Choose a collision-safe local pose. The stock LookTrace must still
        // select the exact box before invoking the actual Interact wrapper.
        constexpr std::array<std::array<double, 2>, 8> sides{{
            {130., 0.}, {0., 130.}, {-130., 0.}, {0., -130.},
            {100., 100.}, {-100., 100.}, {-100., -100.}, {100., -100.},
        }};
        for (const auto& offset : sides)
        {
            const U::FVector candidate{target[0] + offset[0], target[1] + offset[1], target[2] + 35.};
            if (!pawn->K2_TeleportTo(candidate, facing)) continue;
            outcome = invoke(pawn, box, target, power_proof);
            if (!missed(outcome))
            {
                if (gas || name == warehouse_latch || streamed_lever(name) || perdition_power(name) ||
                    name.starts_with("Prop_Radio01_C "))
                    pawn->K2_TeleportTo(original, facing);
                return std::string(outcome);
            }
        }
        pawn->K2_TeleportTo(original, facing);
        return std::string(outcome);
    }
}
