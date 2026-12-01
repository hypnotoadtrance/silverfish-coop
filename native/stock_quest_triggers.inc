    constexpr auto trigger_type_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C");
    constexpr auto trigger_signal_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:Send_PowerSignal");

    bool quest_trigger_signal(U::UFunction* function)
    {
        static const U::FName signal{STR("Send_PowerSignal")};
        return function && function->GetFName() == signal && function == find<U::UFunction>(trigger_signal_path);
    }

    U::AActor* quest_trigger_actor(U::UObject* object, U::UWorld* world)
    {
        if (!live(world)) return nullptr;
        auto* actor = U::Cast<U::AActor>(object);
        auto* type = find<U::UClass>(trigger_type_path);
        if (!live(actor) || !type || !actor->IsA(type) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !silverfish::native_zone::visible_actor_level(actor, world)) return nullptr;
        auto* klass = actor->GetClassPrivate();
        return quest_trigger_signal(klass->GetFunctionByNameInChain(U::FName{STR("Send_PowerSignal")})) &&
            klass->GetFunctionByNameInChain(U::FName{STR("QuestRewards")}) ==
                find<U::UFunction>(STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:QuestRewards"))
            ? actor : nullptr;
    }

    struct QuestTriggerRecipe
    {
        U::FName key;
        void* row;
        int required, increment, final;
    };

    std::optional<QuestTriggerRecipe> quest_trigger_recipe(U::AActor* actor, U::UObject* save, QuestMap& journal)
    {
        auto* tracked = field<U::FStructProperty>(actor, STR("TrackedQuest"));
        auto* type = tracked ? tracked->GetStruct().Get() : nullptr;
        auto* name = field<U::FNameProperty>(type, STR("RowName"));
        auto* table = field<U::FObjectProperty>(type, STR("DataTable"));
        auto* required = field<U::FIntProperty>(actor, STR("Target_QuestStep"));
        auto* increment = field<U::FIntProperty>(actor, STR("Add_QuestStep"));
        auto* forced = field<U::FBoolProperty>(actor, STR("ForceComplete"));
        if (type != find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle")) ||
            !name || !table || !required || !increment || !forced || forced->GetPropertyValueInContainer(actor) ||
            !journal.bind(save)) return {};
        for (const auto* label : {STR("Rep_OnComplete"), STR("Adv_OnComplete"), STR("Set_SaveFlags")})
        {
            auto* effects = field<U::FMapProperty>(actor, label);
            if (!effects || effects->ContainerPtrToValuePtr<U::FScriptMap>(actor)->Num() != 0) return {};
        }
        const auto* handle = tracked->ContainerPtrToValuePtr<void>(actor);
        const auto key = name->GetPropertyValueInContainer(handle);
        auto* configured = table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(handle));
        auto* source = configured ? U::Cast<U::UDataTable>(configured) : stock_table(journal);
        const auto* definition = source && live(source) && source->GetRowStruct().Get() == journal.type && !key.IsNone()
            ? source->FindRowUnchecked(key) : nullptr;
        auto* row = definition ? journal.entries.find_value(journal.entries.data(save), key) : nullptr;
        if (!row || !journal.track->GetPropertyValueInContainer(definition).IsNone()) return {};
        const int final = journal.final->GetPropertyValueInContainer(definition);
        const int change = increment->GetPropertyValueInContainer(actor);
        const int starts = required->GetPropertyValueInContainer(actor);
        if (final <= 1 || journal.final->GetPropertyValueInContainer(row) != final ||
            change <= 0 || (starts < 1 && starts != -1)) return {};
        return QuestTriggerRecipe{key, row, starts, change, final};
    }

    void begin_quest_trigger(U::UObject* object, U::UFunction* function, int channel)
    {
        if (!quest_trigger_signal(function)) return;
        const bool host = photo_guest.session.empty();
        auto& capture = host ? photo_host.trigger : photo_guest.trigger;
        if (capture || (!host && !turnins_fit(1))) return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        auto* actor = quest_trigger_actor(object, world);
        if (!actor) return;
        QuestMap journal;
        const auto recipe = quest_trigger_recipe(actor, dialogue_save(world, host), journal);
        if (!recipe) return;
        const int before = journal.step->GetPropertyValueInContainer(recipe->row);
        if (before < 1 || before >= recipe->final || recipe->increment > recipe->final - before ||
            (recipe->required != -1 && recipe->required != before)) return;
        const auto path = RC::to_utf8_string(actor->GetPathName());
        const auto id = wire_id(recipe->key);
        if (path.size() > 384 || id.empty()) return;
        const int after = before + recipe->increment;
        capture = QuestTriggerCapture{actor, recipe->key, channel, after, recipe->final,
            std::format("{}|{}|{}|{}", path, id, before, after)};
    }

    void remember_quest_trigger(std::string_view report)
    {
        auto& occurrences = photo_host.trigger_occurrences;
        if (std::ranges::find(occurrences, report) != occurrences.end()) return;
        occurrences.emplace_back(report);
        if (occurrences.size() > photo_receipt_limit) occurrences.pop_front();
    }

    void complete_quest_trigger(U::UObject* actor, U::UFunction* function, int channel, bool ran)
    {
        if (!quest_trigger_signal(function)) return;
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.trigger : photo_guest.trigger;
        if (!active || active->channel != channel || active->actor.Get() != actor) return;
        auto capture = std::exchange(active, std::nullopt);
        if (!ran) return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        QuestMap journal;
        auto* save = dialogue_save(world, host);
        if (!journal.bind(save)) return;
        const auto* row = journal.entries.find_value(journal.entries.data(save), capture->quest);
        if (!row || journal.step->GetPropertyValueInContainer(row) != capture->after ||
            journal.final->GetPropertyValueInContainer(row) != capture->final) return;
        if (host) remember_quest_trigger(capture->report);
        else queue_dialogue_mutation("!step|" + capture->report);
    }

    std::string_view settle_quest_trigger(U::UWorld* world, U::UObject* save, std::string_view body)
    {
        std::array<std::string_view, 4> fields{};
        std::size_t count{};
        for (const auto part : std::views::split(body, '|'))
        {
            if (count == fields.size()) return "stock_dialogue_trigger_invalid";
            fields[count++] = {part.begin(), part.end()};
        }
        const auto [path, id, old_step, new_step] = fields;
        const auto before = number(old_step), after = number(new_step);
        if (count != fields.size() || path.empty() || path.size() > 384 || !valid_id(id) ||
            !before || !after || *before < 1 || *after <= *before ||
            std::to_string(*before) != old_step || std::to_string(*after) != new_step)
            return "stock_dialogue_trigger_invalid";
        const auto prefix = RC::to_utf8_string(world->GetPathName()) + ":PersistentLevel.";
        auto* object = path.starts_with(prefix) ? find<U::AActor>(RC::to_wstring(path).c_str())
            : silverfish::native_zone::find_streamed_level_actor(world, path);
        auto* actor = quest_trigger_actor(object, world);
        if (!actor || RC::to_utf8_string(actor->GetPathName()) != path) return "stock_dialogue_trigger_unavailable";
        QuestMap journal;
        const auto recipe = quest_trigger_recipe(actor, save, journal);
        if (!recipe || wire_id(recipe->key) != id || *after > recipe->final || *after - *before != recipe->increment ||
            (recipe->required != -1 && recipe->required != *before))
            return "stock_dialogue_trigger_unavailable";
        const int current = journal.step->GetPropertyValueInContainer(recipe->row);
        if (current < *before) return current < 1 ? "already-applied" : "stock_dialogue_trigger_out_of_order";
        if (std::ranges::find(photo_host.trigger_occurrences, body) != photo_host.trigger_occurrences.end() ||
            current >= recipe->final) return "already-applied";

        // Wildcard steps can come from several distinct placed objectives. Apply each observed
        // occurrence once even when another trigger moved the journal ahead in the meantime.
        if (current != *before && recipe->required != -1) return "already-applied";
        if (recipe->increment > recipe->final - current) return "stock_dialogue_trigger_out_of_order";
        remember_quest_trigger(body);
        journal.step->SetPropertyValueInContainer(recipe->row, current + recipe->increment);
        return "applied";
    }
