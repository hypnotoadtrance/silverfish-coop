void journal::install_photo_hooks()
{
    namespace H = U::Hook;
    using Call = H::TCallbackIterationData<void>;
    if (photo_hooks.front() != H::ERROR_ID) return;
    constexpr auto mod = STR("SilverfishCoopNative");
    const auto begin = [](Call& call, U::UObject* component, U::UFunction* function,
        void* args, U::FFrame* frame, int channel) {
        if (!U::IsInGameThreadRaw() || (photo_guest.session.empty() && !photo_host.visit) ||
            call.OriginalFunctionCallPrevented()) return;
        try
        {
            begin_mission_document(component, function, channel);
            begin_narrative_note(component, function, channel);
            begin_dialogue_effects(component, function, channel);
            if (defer_trigger_rewards(call, component, function)) return;
            begin_scripted_dialogue(component, function, channel);
            begin_quest_trigger(call, component, function, channel);
            if (call.OriginalFunctionCallPrevented()) return;
            begin_scripted_aggression(component, function, channel);
            if (relay_dialogue_turnin(call, component, function) || !begin_photo(component, function, channel)) return;
            auto* visibility = field<U::FDoubleProperty>(function, STR("Visibility"));
            if (visibility && visibility->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) &&
                visibility->GetOffset_Internal() >= 0 &&
                visibility->GetOffset_Internal() + visibility->GetSize() <= function->GetParmsSize())
            {
                if (args) visibility->SetPropertyValueInContainer(args, 0.0);
                if (frame)
                    for (auto [out, remaining] = std::pair{frame->OutParms(), 8}; out && remaining > 0;
                         out = out->NextOutParm, --remaining)
                        if (out->Property == visibility && out->PropAddr)
                        {
                            visibility->SetPropertyValue(out->PropAddr, 0.0);
                            break;
                        }
            }
            call.PreventOriginalFunctionCall();
        }
        catch (const std::exception&) {}
    };
    const auto end = [](Call& call, U::UObject* component, U::UFunction* function, const void* parameters,
        U::FFrame* frame, int channel) {
        if (!U::IsInGameThreadRaw()) return;
        const bool ran = !call.OriginalFunctionCallPrevented();
        try
        {
            complete_mission_document(component, function, parameters, channel, ran);
            complete_narrative_note(component, function, parameters, channel, ran);
            complete_dialogue_effects(component, function, channel, ran);
            complete_scripted_dialogue(component, function, parameters, channel, ran);
            complete_mounted_nullification(component, function, parameters, frame, ran);
            complete_quest_trigger(component, function, channel, ran);
            complete_scripted_aggression(component, function, parameters, channel, ran);
            if (photo_guest.capture || photo_host.capture)
                complete_photo(component, function, channel, ran, script_mutation(function) == ScriptMutation::flag);
        }
        catch (const std::exception&)
        {
            photo_guest.capture.reset();
            photo_guest.document.reset();
            photo_host.capture.reset();
            photo_host.document.reset();
            photo_guest.effects = {};
            photo_guest.narrative_channel = -1;
            photo_host.effects = {};
            photo_guest.trigger.reset();
            photo_guest.aggression.reset();
            photo_host.trigger.reset();
        }
    };
    photo_hooks = {
        H::RegisterProcessEventPreCallback([begin](Call& c, U::UObject* o, U::UFunction* f, void* args) {
            begin(c, o, f, args, nullptr, 0);
        }, {false, false, mod, STR("Observe reflected camera objective input")}),
        H::RegisterProcessEventPostCallback([end](Call& c, U::UObject* o, U::UFunction* f, void* args) {
            end(c, o, f, args, nullptr, 0);
        }, {false, false, mod, STR("Read reflected camera objective progress")}),
        H::RegisterProcessLocalScriptFunctionPreCallback([begin](Call& c, U::UObject* o, U::FFrame& f, void*) {
            begin(c, o, f.Node(), nullptr, &f, 1);
        }, {false, false, mod, STR("Observe Blueprint camera objective input")}),
        H::RegisterProcessLocalScriptFunctionPostCallback([end](Call& c, U::UObject* o, U::FFrame& f, void*) {
            end(c, o, f.Node(), f.Locals(), &f, 1);
        }, {false, false, mod, STR("Read Blueprint camera objective progress")}),
        H::RegisterProcessInternalPreCallback([begin](Call& c, U::UObject* o, U::FFrame& f, void*) {
            begin(c, o, f.Node(), nullptr, &f, 2);
        }, {false, false, mod, STR("Observe stock camera target input")}),
        H::RegisterProcessInternalPostCallback([end](Call& c, U::UObject* o, U::FFrame& f, void*) {
            end(c, o, f.Node(), f.Locals(), &f, 2);
        }, {false, false, mod, STR("Read stock camera objective result")}),
    };
    if (std::ranges::any_of(photo_hooks, [](auto hook) { return hook == H::ERROR_ID; })) uninstall_photo_hooks();
}

void journal::uninstall_photo_hooks()
{
    for (auto& hook : photo_hooks)
    {
        if (hook != photo_hook::ERROR_ID) photo_hook::UnregisterCallback(hook);
        hook = photo_hook::ERROR_ID;
    }
}

void journal::observe_guest_photo(const census::Snapshot& guest)
{
    if (!U::IsInGameThreadRaw()) return;
    const auto visit = join::ordinary_visit(guest);
    if (!visit || guest.pawns.empty())
    {
        photo_guest = {};
        return;
    }
    const auto& pawn = guest.pawns.front().name;
    if (photo_guest.world.Get() != guest.world || photo_guest.save.Get() != visit->save ||
        photo_guest.session != visit->session || photo_guest.visit != visit->visit ||
        photo_guest.scope != visit->scope || photo_guest.map != visit->map || photo_guest.pawn != pawn)
    {
        photo_guest = {guest.world, visit->save, std::string{visit->session}, std::string{visit->visit},
            std::string{visit->scope}, std::string{visit->map}, pawn};
    }
    publish_dialogue_activations(guest.world, visit->save);
    while (!photo_guest.pending.empty() && silverfish::local_bridge::queue_input(photo_guest.pending.front()))
        photo_guest.pending.pop_front();
}

std::uint64_t journal::observe_host_photo(const census::Snapshot& host)
{
    if (!U::IsInGameThreadRaw()) return 0;
    auto* save = host_save(host);
    // An incomplete sample suspends settlement. Keep the receipts until a
    // qualified binding changes or the resident session clears the journal.
    if (!save) return 0;
    auto* pawn = host.pawns.front().actor;
    if (photo_host.world.Get() != host.world || photo_host.save.Get() != save ||
        photo_host.pawn.Get() != pawn || photo_host.controller.Get() != host.controller ||
        photo_host.driver.Get() != host.driver)
    {
        photo_host = {host.world, save, pawn, host.controller, host.driver};
        photo_host.visit = ++photo_host_visit;
    }
    return photo_host.visit;
}

std::string_view journal::settle_photo(const census::Snapshot& host, std::uint64_t visit, std::string_view operation,
    std::string_view actor, std::string_view component, std::string_view claim)
{
    const auto separator = claim.find(';');
    const auto reference = claim.substr(0, separator);
    if (!U::IsInGameThreadRaw() || operation.size() != 32 || claim.size() > photo_reference_limit ||
        !valid_photo_reference(reference) || !photo_component_name(component) ||
        actor.empty() || actor.front() != '/' || actor.size() > 384)
        return "stock_photo_invalid_target";
    auto* save = host_save(host);
    if (!save || photo_host.visit != visit || current_photo_host_save(host.world) != save)
        return "stock_photo_scope_unavailable";
    for (const auto& receipt : photo_host.receipts)
        if (receipt.operation == operation)
            return receipt.actor == actor && receipt.component == component && receipt.reference == claim ?
                "already-applied" : "stock_photo_operation_conflict";

    DialogueFlagMap flags;
    if (!flags.bind(save)) return "stock_photo_scope_unavailable";
    const PhotoMarker marker{std::format("{}|{}|{}", actor, component, reference)};
    if (marker.spent(flags)) return "stock_photo_target_consumed";
    const auto path = RC::to_wstring(std::format("{}.{}", actor, component));
    auto* target = find<U::UObject>(path.c_str());
    if (!target)
        if (auto* streamed = silverfish::native_zone::find_streamed_level_actor(host.world, actor))
        {
            const auto name = RC::to_wstring(component);
            target = U::FUObjectHashTables::Get().StaticFindObjectFast(nullptr, streamed,
                U::FName{name.c_str(), U::FNAME_Find});
        }
    auto* owner = stock_photo_actor(target, host.world);
    const bool loaded = owner && RC::to_utf8_string(owner->GetPathName()) == actor;
    const auto report = separator == claim.npos ? std::nullopt : read_photo_report(claim.substr(separator + 1),
        reference == photo_flag_reference);
    if (separator != claim.npos && !report) return "stock_photo_invalid_target";
    if (!loaded && (!report || !inactive_quest_level(host.world, actor))) return "stock_photo_target_unavailable";

    QuestMap quests;
    if (!quests.bind(save)) return "stock_photo_scope_unavailable";
    const void* mounted_definition{};
    if (const auto source = reference.find('#'); !loaded && source != reference.npos)
    {
        const auto status = resolve_reported_template(host.world, save, quests, reference.substr(0, source),
            reference.substr(source + 1), mounted_definition);
        if (status == TemplateStatus::pending) return "stock_photo_template_pending";
        if (status == TemplateStatus::scope_changed) return "stock_photo_scope_unavailable";
        if (status != TemplateStatus::ready) return "stock_photo_objective_unavailable";
        if (!inactive_quest_level(host.world, actor)) return "stock_photo_template_pending";
        if (!flags.bind(save)) return "stock_photo_flags_unavailable";
        if (marker.spent(flags)) return "stock_photo_target_consumed";
    }
    const auto objective = loaded ? photo_objective(target, save, quests) :
        reported_photo(quests, save, reference, *report, mounted_definition);
    if (!objective || objective->reference != reference ||
        (!objective->flag_only() && !objective->can_advance()))
        return "stock_photo_objective_unavailable";
    const auto authored = loaded ? photo_flags(target) : std::optional{report->flags};
    if (!authored || (objective->flag_only() && authored->rewards.empty()) || !authored->expected(flags))
        return "stock_photo_flags_unavailable";
    if (loaded && report && (objective->increment != report->increment || objective->required_step != report->required ||
        objective->once != report->once || objective->step < report->before || *authored != report->flags))
        return "stock_photo_invalid_target";

    std::optional<reflected::Call> retire;
    if (loaded && objective->once)
    {
        retire.emplace(target, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*));
        if (!retire->object(STR("Object"), 0, STR("/Script/CoreUObject.Object")))
            return "stock_photo_retirement_unavailable";
    }
    PropertyValue staged{nullptr, {nullptr}};
    if (!authored->rewards.empty())
    {
        staged = flags.stage(authored->rewards, authored->update);
        if (!staged) return "stock_photo_flags_unavailable";
    }
    if (objective->once)
    {
        if (!staged) staged = flags.copy();
        if (!marker.mark(flags, static_cast<U::FScriptMap*>(staged.get())))
            return "stock_photo_marker_unavailable";
    }

    photo_host.receipts.push_back({std::string{operation}, std::string{actor}, std::string{component},
        std::string{claim}});
    const int next = objective->step + objective->increment;
    const auto rollback = [&] {
        if (!objective->flag_only()) quests.step->SetPropertyValueInContainer(objective->row, objective->step);
        photo_host.receipts.pop_back();
    };
    try
    {
        if (!objective->flag_only())
        {
            quests.step->SetPropertyValueInContainer(objective->row, next);
            if (quests.step->GetPropertyValueInContainer(objective->row) != next)
            {
                rollback();
                return "stock_photo_step_unavailable";
            }
        }
        if (staged && !flags.commit(staged))
        {
            rollback();
            return "stock_photo_flags_unavailable";
        }
    }
    catch (const std::exception&)
    {
        rollback();
        throw;
    }
    if (photo_host.receipts.size() > photo_receipt_limit) photo_host.receipts.pop_front();
    if (retire)
    {
        retire->copy_at(0, owner);
        retire->invoke(target);
    }
    return "applied";
}
