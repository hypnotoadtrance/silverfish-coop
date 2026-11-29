    struct SealedConfirmation
    {
        Unreal::FWeakObjectPtr manager, screen, modal;
        Unreal::UFunction* function{};
        const Unreal::FFrame* frame{};
        StockCall call{};
        Guid guid{};
        int quantity{};
        Clock::time_point expires;
    };

    thread_local std::optional<SealedConfirmation> sealed_confirmation;
    thread_local std::optional<ResidentUseRecord> sealed_request;
    thread_local std::uint64_t sealed_sequence{};

    void capture_sealed_pre(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame = nullptr)
    {
        if (resident_transport.scope.empty() || !entries || !function || !context ||
            iteration.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetFName();
        const bool confirmed = name == entries->confirm_use;
        if ((!confirmed && name != entries->use_held) || !exact_class(context, manager_path) ||
            stock_no_args(context, name) != function || !active_scope()) return;
        auto* screen = object_field(context, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        if (!exact_drop_screen(context, screen, panel, !confirmed)) return;
        auto* save = canonical_host_save();
        if (!save || save != resident_transport.save.Get()) return;
        const auto held = inventory_item(context, STR("HeldItem"));
        auto* type = Unreal::Cast<Unreal::UClass>(
            object_value(field<Unreal::FClassProperty>(held.structure, item_class_name), held.value));
        if (!silverfish::native_guest_consumable::qualifies_missing_contact_package(type)) return;
        auto* holding = field<Unreal::FBoolProperty>(context, STR("HoldingItem"));
        auto* count = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
        const GuidFields guid_fields(held.structure);
        const auto guid = guid_fields.valid() ? guid_fields.read(held.value) : Guid{};
        const auto raw = count ? count->GetPropertyValueInContainer(held.value) : -2;
        const auto owner = guid != Guid{} ? resident_use_row(save, held.structure, type, guid) : std::nullopt;
        static const Unreal::FName abort_name{STR("AbortUseItem")};
        auto* abort = stock_no_args(context, abort_name);
        if (!holding || object_field(context, STR("ActiveReturnLocation")) != panel || !owner || !abort || raw < -1 || raw > 1 ||
            (owner->ammo && (*owner->ammo != raw || !holding->GetPropertyValueInContainer(context))))
        {
            iteration.PreventOriginalFunctionCall();
            if (abort && iteration.OriginalFunctionCallPrevented()) context->ProcessEvent(abort, nullptr);
            return;
        }
        const auto now = Clock::now();
        if (confirmed)
        {
            auto* modal = sealed_confirmation ? sealed_confirmation->modal.Get() : nullptr;
            auto* dismissed = field<Unreal::FBoolProperty>(modal, STR("Dismissed"));
            if (!sealed_confirmation || sealed_confirmation->manager.Get() != context ||
                sealed_confirmation->screen.Get() != screen || sealed_confirmation->guid != guid ||
                sealed_confirmation->quantity != raw || now >= sealed_confirmation->expires ||
                !exact_class(modal, confirmation_path) || modal != top_stock_menu() || !dismissed ||
                !dismissed->GetPropertyValueInContainer(modal))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented()) context->ProcessEvent(abort, nullptr);
                return;
            }
        }
        else
        {
            auto* defaults = type->GetClassDefaultObject().Get();
            auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
            auto* important = field<Unreal::FBoolProperty>(defaults, STR("Important"));
            const auto objective = stock_use_is_quest_objective(save, field<Unreal::FMapProperty>(save, STR("ActiveQuests")), type);
            if (!objective || !category || category->GetPropertyValueInContainer(defaults) != 1 ||
                !important || !important->GetPropertyValueInContainer(defaults))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented()) context->ProcessEvent(abort, nullptr);
                return;
            }
            if (*objective)
            {
                // Keep the stock warning and its own Confirmed delegate.
                if (!sealed_confirmation || sealed_confirmation->manager.Get() != context ||
                    sealed_confirmation->guid != guid || now >= sealed_confirmation->expires)
                    sealed_confirmation = SealedConfirmation{context, screen, {}, function, frame, call, guid, raw,
                        now + std::chrono::seconds{60}};
                return;
            }
        }
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        sealed_confirmation.reset();
        const Unreal::FWeakObjectPtr manager{context};
        context->ProcessEvent(abort, nullptr);
        const auto restored = active_scope() && canonical_host_save() == save && manager.Get() == context ?
            resident_use_row(save, held.structure, type, guid) : std::nullopt;
        if (!restored || restored->ammo != raw || sealed_request ||
            sealed_sequence >= static_cast<std::uint64_t>(max_drop_sequence)) return;
        const auto identity = format_guid(guid);
        sealed_request.emplace(ResidentUseRecord{++sealed_sequence,
            std::format("{}|{}|{}", std::string_view{identity.data(), identity.size()}, raw, confirmed ? 1 : 0)});
    }

    void capture_sealed_post(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame = nullptr)
    {
        if (!sealed_confirmation || sealed_confirmation->modal.Get() || function != sealed_confirmation->function ||
            call != sealed_confirmation->call || frame != sealed_confirmation->frame || context != sealed_confirmation->manager.Get())
            return;
        auto* modal = top_stock_menu();
        if (!iteration.OriginalFunctionCallPrevented() && exact_class(modal, confirmation_path) &&
            modal->GetWorld() == scope.world.Get())
            sealed_confirmation->modal = modal;
        else sealed_confirmation.reset();
    }
