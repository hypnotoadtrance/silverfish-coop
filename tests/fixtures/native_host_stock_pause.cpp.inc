// Included only in the private headless validation build of session_exit_input.cpp.
namespace
{
    constexpr auto fixture_prompt =
        STR("BndEvt__Menu_Pause_Widget_Button_Continue_1_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
    constexpr auto fixture_confirm =
        STR("BndEvt__ConfirmationScreen_Button_Confirm_K2Node_ComponentBoundEvent_2_Pressed__DelegateSignature");
    constexpr auto fixture_cancel =
        STR("BndEvt__ConfirmationScreen_Button_Cancel_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");

    enum class PauseAction : unsigned { open = 1, running, prompt, cancel, confirm, save, retire_offer };

    struct PauseFixtureRequest
    {
        std::string token;
        PauseAction action;
        std::uint64_t serial;
    };

    std::mutex pause_fixture_mutex;
    std::optional<PauseFixtureRequest> pause_fixture_request;
    std::uint64_t pause_fixture_serial{}, pause_fixture_completed{};
    bool pause_fixture_busy{};
    const char* pause_fixture_result{};
    U::FWeakObjectPtr pause_fixture_menu, pause_fixture_dialog;
    std::uint64_t pause_fixture_scene{};

    bool pause_fixture_enabled()
    {
        static const bool permitted = enabled(L"SILVERFISH_COOP_HEADLESS") && enabled(L"SILVERFISH_COOP_TITLE_FIXTURES") &&
            ((enabled(L"SILVERFISH_COOP_NATIVE_HOST_STATUS") && enabled(L"SILVERFISH_COOP_NATIVE_DETACHED_SAVE_PROOF") &&
              enabled(L"SILVERFISH_COOP_NATIVE_HOST_PAUSE_PROOF")) ||
             (enabled(L"SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE") && enabled(L"SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE_PROOF")));
        return permitted;
    }

    const char* pause_fixture_open(const Seat& seat)
    {
        auto* controller = seat.controller.Get();
        auto* type = find<U::UClass>(pause_path);
        auto* widget = find<U::UClass>(STR("/Script/UMG.UserWidget"));
        auto* open = script(controller_path, STR("OpenMenu"));
        auto* input = field<U::FClassProperty>(open, STR("MenuClass"));
        auto* output = field<U::FObjectProperty>(open, STR("CreatedMenu"));
        if (!type || !widget || !type->IsChildOf(widget)) return "pause_class_unavailable";
        if (!open || !input || !output || open->GetNumParms() != 2 || open->GetReturnProperty() ||
            open->GetParmsSize() != 2 * sizeof(void*) ||
            input->GetOffset_Internal() != 0 || input->GetMetaClass().Get() != widget ||
            output->GetOffset_Internal() != sizeof(void*) || output->GetPropertyClass().Get() != widget ||
            !input->HasAllPropertyFlags(U::CPF_Parm) || input->HasAnyPropertyFlags(U::CPF_OutParm) ||
            !output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm))
            return "pause_open_schema_unavailable";
        struct { U::UClass* type; U::UObject* menu; } parameters{type, nullptr};
        controller->ProcessEvent(open, &parameters);
        ObjectArray stack(controller, STR("MenuStack"));
        auto* menu = parameters.menu;
        if (stack.size() != 1 || stack.at(0) != menu) return "pause_open_stack_mismatch";
        if (!exact(menu, pause_path) || !pause_belongs(menu, seat) ||
            object_field(menu, STR("As Game Instance FP")) != seat.instance.Get() || !mounted(menu))
            return "pause_open_ownership_mismatch";
        pause_fixture_menu = menu;
        pause_fixture_dialog.Reset();
        return "opened";
    }

    U::UObject* pause_fixture_confirmed_dialog(const Seat& seat, U::UObject* pause)
    {
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        auto* dialog = stack.size() == 2 && stack.at(0) == pause ? stack.at(1) : nullptr;
        return exact(dialog, confirm_path) && confirmation_context(dialog, seat) && mounted(dialog) &&
                bool_field(dialog, STR("Dismissed"), false) && confirm_binds(dialog, pause)
            ? dialog : nullptr;
    }

    bool pause_fixture_click(U::UObject* widget, const U::TCHAR* type,
        const U::TCHAR* button, const U::TCHAR* callback)
    {
        auto* control = object_field(widget, button);
        auto* function = script(type, callback);
        if (!live(control) || widget_status(control, STR("/Script/UMG.Widget:IsVisible")) != true ||
            !function || function->GetNumParms() != 0 || function->GetParmsSize() != 0 ||
            function->GetReturnProperty()) return false;
        widget->ProcessEvent(function, nullptr);
        return true;
    }

    const char* pause_fixture_run(const PauseFixtureRequest& request)
    {
        const auto lease = read_lease();
        if (!lease || !native_scene || lease->token != request.token || !lease->native_scene ||
            native_scene->identity.role != lease->role || !native_scene->seat.current(*lease) || pending)
            return "pause_lease_unavailable";
        const auto seat = native_scene->seat;
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        if (request.action == PauseAction::retire_offer)
        {
            if (stack.size() != 0) return "pause_retire_stack_not_empty";
            clear_native_scene(lease->role);
            std::lock_guard lock(offer_mutex);
            return retired_offer_token == lease->token ? "offer_retired" : "pause_offer_not_retired";
        }
        if (request.action == PauseAction::open)
        {
            if (stack.size() != 0) return "pause_open_stack_not_empty";
            const auto result = pause_fixture_open(seat);
            pause_fixture_scene = lease->native_scene;
            return result;
        }

        auto* menu = pause_fixture_menu.Get();
        if (pause_fixture_scene != lease->native_scene || !exact(menu, pause_path) ||
            !pause_belongs(menu, seat) || stack.at(0) != menu)
            return "pause_menu_unavailable";
        auto* world = seat.world.Get();
        if (request.action == PauseAction::running)
            return stack.size() == 1 && mounted(menu) && host_unpaused(world) ? "running" : "pause_world_not_running";
        if (request.action == PauseAction::prompt)
        {
            if (stack.size() != 1 || !mounted(menu) ||
                !pause_fixture_click(menu, pause_path, STR("Button_Continue_1"), fixture_prompt))
                return "pause_quit_button_unavailable";
            auto* dialog = pause_fixture_confirmed_dialog(seat, menu);
            if (!dialog) return "pause_confirmation_ownership_mismatch";
            pause_fixture_dialog = dialog;
            return "prompted";
        }
        if (request.action == PauseAction::save)
        {
            if (lease->role != Role::host) return "pause_save_requires_host";
            auto* function = script(pause_path, STR("Get_Button_SaveAndQuit_bIsEnabled"));
            auto* result = bool_result(function, 0);
            if (stack.size() != 1 || !mounted(menu) || !result ||
                function->GetNumParms() != 1 || function->GetParmsSize() != 1)
                return "pause_save_button_unavailable";
            std::uint8_t parameters{};
            menu->ProcessEvent(function, &parameters);
            if (!result->GetPropertyValueInContainer(&parameters) ||
                !pause_fixture_click(menu, pause_path, STR("Button_SaveAndQuit"), save_name))
                return "pause_save_button_disabled";
            return pending && pending->lease == *lease && pending->intent == Intent::save_and_quit
                ? "save_pressed" : "pause_save_not_routed";
        }

        auto* dialog = pause_fixture_confirmed_dialog(seat, menu);
        if (!dialog || dialog != pause_fixture_dialog.Get()) return "pause_confirmation_unavailable";
        if (request.action == PauseAction::cancel)
        {
            if (!pause_fixture_click(dialog, confirm_path, STR("Button_Cancel"), fixture_cancel))
                return "pause_cancel_button_unavailable";
            pause_fixture_dialog.Reset();
            ObjectArray remaining(seat.controller.Get(), STR("MenuStack"));
            return remaining.size() == 1 && remaining.at(0) == menu && mounted(menu) && !pending
                ? "cancelled" : "pause_cancel_did_not_return";
        }
        if (!pause_fixture_click(dialog, confirm_path, STR("Button_Confirm"), fixture_confirm))
            return "pause_confirm_button_unavailable";
        pause_fixture_dialog.Reset();
        return pending && pending->lease == *lease && pending->intent == Intent::quit_to_menu
            ? "quit_confirmed" : "pause_confirm_not_routed";
    }

    void pause_fixture_tick()
    {
        if (!pause_fixture_enabled() || !U::IsInGameThreadRaw()) return;
        std::optional<PauseFixtureRequest> request;
        {
            std::lock_guard lock(pause_fixture_mutex);
            request = std::exchange(pause_fixture_request, std::nullopt);
            if (request) pause_fixture_busy = true;
        }
        if (!request) return;
        const auto result = pause_fixture_run(*request);
        std::lock_guard lock(pause_fixture_mutex);
        pause_fixture_completed = request->serial;
        pause_fixture_result = result;
        pause_fixture_busy = false;
    }
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishHostPauseFixtureSubmitV1(
    const char* token, unsigned action)
{
    if (!pause_fixture_enabled() || !installed.load(std::memory_order_acquire) || !token ||
        strnlen_s(token, 33) != 32 || !exact_token(std::string_view{token, 32}) ||
        action < static_cast<unsigned>(PauseAction::open) || action > static_cast<unsigned>(PauseAction::retire_offer))
        return 0;
    std::lock_guard lock(pause_fixture_mutex);
    if (pause_fixture_request || pause_fixture_busy) return 0;
    const auto serial = ++pause_fixture_serial;
    pause_fixture_request.emplace(PauseFixtureRequest{std::string(token, 32), static_cast<PauseAction>(action), serial});
    return serial;
}

extern "C" __declspec(dllexport) const char* SilverfishHostPauseFixtureResultV1(std::uint64_t serial)
{
    std::lock_guard lock(pause_fixture_mutex);
    return serial && pause_fixture_completed == serial ? pause_fixture_result : nullptr;
}
