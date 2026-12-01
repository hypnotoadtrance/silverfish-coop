    constexpr auto trigger_type_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C");
    constexpr auto trigger_signal_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:Send_PowerSignal");
    constexpr auto trigger_rewards_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:QuestRewards");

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
        auto* rewards = klass->GetFunctionByNameInChain(U::FName{STR("QuestRewards")});
        return quest_trigger_signal(klass->GetFunctionByNameInChain(U::FName{STR("Send_PowerSignal")})) &&
            rewards && rewards == find<U::UFunction>(trigger_rewards_path) && rewards->GetNumParms() == 0 &&
            rewards->GetParmsSize() == 0 && !rewards->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
            ? actor : nullptr;
    }

    struct TriggerRewards
    {
        bool present{};
        std::vector<U::FName> flags;
    };

    std::optional<TriggerRewards> quest_trigger_rewards(U::AActor* actor)
    {
        TriggerRewards result;
        for (const auto* label : {STR("Rep_OnComplete"), STR("Adv_OnComplete")})
        {
            auto* effects = field<U::FMapProperty>(actor, label);
            auto* faction = effects ? U::CastField<U::FByteProperty>(effects->GetKeyProp()) : nullptr;
            auto* points = effects ? U::CastField<U::FIntProperty>(effects->GetValueProp()) : nullptr;
            if (!faction || !points || faction->GetSize() != sizeof(std::uint8_t) ||
                faction->GetArrayDim() != 1 || faction->GetOffset_Internal() != 0 ||
                points->GetSize() != sizeof(int) || points->GetArrayDim() != 1) return {};
            const auto layout = U::FScriptMap::GetScriptLayout(faction->GetSize(), faction->GetMinAlignment(),
                points->GetSize(), points->GetMinAlignment());
            const auto* rows = effects->ContainerPtrToValuePtr<U::FScriptMap>(actor);
            if (!usable(rows, 256) || points->GetOffset_Internal() != layout.ValueOffset) return {};
            if (!rows->Num()) continue;
            auto* schema = find<U::UEnum>(STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum"));
            if (!schema || faction->GetEnum().Get() != schema) return {};
            for (int index = 0; index < rows->GetMaxIndex(); ++index)
            {
                if (!rows->IsValidIndex(index)) continue;
                const auto* entry = rows->GetData(index, layout);
                if (!entry) return {};
                const auto name = schema->GetNameByValue(faction->GetPropertyValue(entry));
                if (name.IsNone() || name.ToString().ends_with(STR("_MAX"))) return {};
            }
            result.present = true;
        }
        auto* flags = field<U::FMapProperty>(actor, STR("Set_SaveFlags"));
        auto* points = flags ? U::CastField<U::FIntProperty>(flags->GetValueProp()) : nullptr;
        NameMap names;
        if (!points || points->GetSize() != sizeof(int) ||
            !names.bind(actor, STR("Set_SaveFlags"), points, journal::dialogue_flag_limit)) return {};
        const auto* rows = names.data(actor);
        for (int index = 0; index < rows->GetMaxIndex(); ++index)
        {
            if (!rows->IsValidIndex(index)) continue;
            const auto* entry = rows->GetData(index, names.layout);
            if (!entry) return {};
            const auto name = names.key->GetPropertyValue(entry);
            if (name.IsNone() || !journal::valid_dialogue_flag(RC::to_utf8_string(name.ToString()))) return {};
            result.flags.push_back(name);
        }
        result.present |= !result.flags.empty();
        return result;
    }

    struct QuestTriggerRecipe
    {
        U::FName key;
        void* row;
        int required, increment, final;
        TriggerRewards rewards;
    };

    std::optional<QuestTriggerRecipe> quest_trigger_recipe(U::AActor* actor, U::UObject* save, QuestMap& journal)
    {
        auto* tracked = field<U::FStructProperty>(actor, STR("TrackedQuest"));
        auto* type = tracked ? tracked->GetStruct().Get() : nullptr;
        auto* name = field<U::FNameProperty>(type, STR("RowName"));
        auto* table = field<U::FObjectProperty>(type, STR("DataTable"));
        auto* required = field<U::FIntProperty>(actor, STR("Target_QuestStep"));
        auto* increment = field<U::FIntProperty>(actor, STR("Add_QuestStep"));
        if (type != find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle")) ||
            !tracked || !name || !table || !required || !increment ||
            !journal.bind(save)) return {};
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
        auto rewards = quest_trigger_rewards(actor);
        if (!rewards) return {};
        return QuestTriggerRecipe{key, row, starts, change, final, std::move(*rewards)};
    }

    bool has_world_objective_handler(const U::FName& key)
    {
        // These stock objectives already settle after physical proof from their world actor.
        const auto id = key.ToString();
        return id == STR("Sub_Valve") || id == STR("Jmr_FloodPlains") ||
            id == STR("Jmr_Lake") || id == STR("Jmr_CrossRoads");
    }

    bool observe_trigger_rewards(const DialogueFlagMap& flags, const PropertyValue& before,
        std::span<const U::FName> configured)
    {
        if (!before || !usable(flags.live, flag_limit)) return false;
        auto* prior = static_cast<U::FScriptMap*>(before.get());
        std::vector<journal::DialogueFlag> observed;
        for (int index = 0; index < flags.live->GetMaxIndex(); ++index)
        {
            if (!flags.live->IsValidIndex(index)) continue;
            const auto* entry = flags.live->GetData(index, flags.flags.layout);
            if (!entry) return false;
            const auto key = flags.flags.key->GetPropertyValue(entry);
            const int points = flags.value->GetPropertyValueInContainer(entry);
            const auto* old = flags.flags.find_value(prior, key);
            if (old && flags.value->GetPropertyValue(old) == points &&
                std::ranges::find(configured, key) == configured.end()) continue;
            auto name = RC::to_utf8_string(key.ToString());
            // Reputation already has its own projection. Authored flags and faction advantages
            // use the campaign flag projection, with the names written by the stock function.
            if (journal::valid_dialogue_flag(name)) observed.push_back({std::move(name), points});
        }
        if (observed.empty()) return true;
        const auto replacement = flags.stage(observed, FlagUpdate::observe);
        return replacement && flags.commit(replacement);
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
        auto* save = dialogue_save(world, host);
        auto recipe = quest_trigger_recipe(actor, save, journal);
        if (!recipe || has_world_objective_handler(recipe->key)) return;
        const int before = journal.step->GetPropertyValueInContainer(recipe->row);
        if (before < 1 || before >= recipe->final || recipe->increment > recipe->final - before ||
            (recipe->required != -1 && recipe->required != before)) return;
        const auto path = RC::to_utf8_string(actor->GetPathName());
        const auto id = wire_id(recipe->key);
        if (path.size() > 384 || id.empty()) return;
        const int after = before + recipe->increment;
        PropertyValue flags_before;
        if (host && recipe->rewards.present)
        {
            DialogueFlagMap flags;
            if (!flags.bind(save) || !(flags_before = flags.copy())) return;
        }
        capture = QuestTriggerCapture{actor, recipe->key, channel, after, recipe->final,
            std::format("{}|{}|{}|{}", path, id, before, after), recipe->rewards.present,
            std::move(recipe->rewards.flags), std::move(flags_before)};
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
        if (!host)
        {
            queue_dialogue_mutation("!step|" + capture->report);
            return;
        }
        remember_quest_trigger(capture->report);
        DialogueFlagMap flags;
        if (capture->rewards && flags.bind(save))
            observe_trigger_rewards(flags, capture->flags_before, capture->reward_flags);
    }

    bool defer_guest_trigger_rewards(photo_hook::TCallbackIterationData<void>& call,
        U::UObject* actor, U::UFunction* function)
    {
        const auto& active = photo_guest.trigger;
        static const U::FName rewards{STR("QuestRewards")};
        if (!active || !active->rewards || active->actor.Get() != actor || !function ||
            function->GetFName() != rewards || function != find<U::UFunction>(trigger_rewards_path)) return false;
        call.PreventOriginalFunctionCall();
        return true;
    }

    std::string_view apply_trigger_rewards(U::UWorld* world, U::AActor* actor, U::UObject* save,
        const QuestTriggerRecipe& recipe, QuestMap& journal, int current)
    {
        constexpr std::string_view unavailable = "stock_dialogue_trigger_unavailable";
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* context = field<U::FObjectProperty>(actor, STR("As Game Instance FP"));
        auto* rewards = find<U::UFunction>(trigger_rewards_path);
        DialogueFlagMap flags;
        if (current_photo_host_save(world) != save || !exact(instance, instance_path) || !context ||
            context->GetPropertyClass().Get() != instance->GetClassPrivate() || !rewards || !flags.bind(save))
            return unavailable;
        const auto before = flags.copy();
        if (!before) return unavailable;

        auto* address = context->ContainerPtrToValuePtr<void>(actor);
        const U::FWeakObjectPtr previous{context->GetObjectPropertyValue(address)};
        const U::FWeakObjectPtr target{actor};
        context->SetObjectPropertyValue(address, instance);
        bool applied = false;
        try
        {
            actor->ProcessEvent(rewards, nullptr);
            if (current_photo_host_save(world) == save && target.Get() &&
                journal.entries.find_value(journal.entries.data(save), recipe.key) == recipe.row &&
                journal.step->GetPropertyValueInContainer(recipe.row) == current)
                applied = observe_trigger_rewards(flags, before, recipe.rewards.flags);
        }
        catch (const std::exception&) {}
        if (target.Get()) context->SetObjectPropertyValue(address, previous.Get());
        if (applied) return "applied";
        return current_photo_host_save(world) == save && flags.restore(before) ?
            unavailable : "stock_dialogue_trigger_unverified";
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
        if (!recipe || has_world_objective_handler(recipe->key) || wire_id(recipe->key) != id ||
            *after > recipe->final || *after - *before != recipe->increment ||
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
        auto& occurrences = photo_host.trigger_occurrences;
        occurrences.emplace_back(body);
        if (recipe->rewards.present)
        {
            auto result = std::string_view{"stock_dialogue_trigger_unverified"};
            try { result = apply_trigger_rewards(world, actor, save, *recipe, journal, current); }
            catch (const std::exception&) {}
            if (result != "applied")
            {
                if (result != "stock_dialogue_trigger_unverified") occurrences.pop_back();
                else if (occurrences.size() > photo_receipt_limit) occurrences.pop_front();
                return result;
            }
        }
        journal.step->SetPropertyValueInContainer(recipe->row, current + recipe->increment);
        if (occurrences.size() > photo_receipt_limit) occurrences.pop_front();
        return "applied";
    }
