    constexpr auto trigger_type_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C");
    constexpr auto trigger_signal_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:Send_PowerSignal");
    constexpr auto trigger_rewards_path = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C:QuestRewards");
    constexpr auto trigger_xp_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:GivePlayer_XP");
    constexpr auto trigger_nullify_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Nullify_Quest");
    constexpr std::string_view runtime_trigger = "-";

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
        if (!live(actor) || !type || !actor->IsA(type) ||
            !silverfish::native_zone::visible_actor_level(actor, world)) return nullptr;
        auto* klass = actor->GetClassPrivate();
        auto* rewards = klass->GetFunctionByNameInChain(U::FName{STR("QuestRewards")});
        return quest_trigger_signal(klass->GetFunctionByNameInChain(U::FName{STR("Send_PowerSignal")})) &&
            rewards && rewards == find<U::UFunction>(trigger_rewards_path) && rewards->GetNumParms() == 0 &&
            rewards->GetParmsSize() == 0 && !rewards->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
            ? actor : nullptr;
    }

    U::AActor* placed_script_actor(U::UWorld* world, std::string_view path)
    {
        auto* actor = silverfish::native_zone::find_level_actor(world, path);
        return actor && actor->HasAnyFlags(U::RF_WasLoaded) ? actor : nullptr;
    }

    struct TriggerRewards
    {
        bool present{};
        std::vector<U::FName> flags;
        journal::DialogueEffects effects;
        std::vector<journal::DialogueReputation> advantages;
        FlagUpdate flag_update{FlagUpdate::settle};
    };

    std::optional<TriggerRewards> quest_trigger_rewards(U::AActor* actor, bool announce)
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
                const auto amount = points->GetPropertyValueInContainer(entry);
                if (announce && amount)
                {
                    auto& output = std::wstring_view{label} == STR("Rep_OnComplete") ?
                        result.effects.reputation : result.advantages;
                    if (output.size() >= journal::dialogue_effect_limit) return {};
                    output.push_back({faction->GetPropertyValue(entry), amount});
                }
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
            auto label = RC::to_utf8_string(name.ToString());
            if (name.IsNone() || !journal::valid_dialogue_flag(label)) return {};
            result.flags.push_back(name);
            if (announce)
            {
                if (result.effects.flags.size() >= journal::dialogue_effect_limit) return {};
                result.effects.flags.push_back({std::move(label), points->GetPropertyValueInContainer(entry)});
            }
        }
        if (!result.effects.flags.empty())
        {
            auto* overwrite = field<U::FBoolProperty>(actor, STR("Overwrite"));
            auto* decrease = field<U::FBoolProperty>(actor, STR("Force Decrease"));
            if (!overwrite || !decrease) return {};
            result.flag_update = !overwrite->GetPropertyValueInContainer(actor) ? FlagUpdate::add :
                decrease->GetPropertyValueInContainer(actor) ? FlagUpdate::replace : FlagUpdate::settle;
        }
        result.present |= !result.flags.empty();
        return result;
    }

    struct QuestTriggerRecipe
    {
        U::FName key;
        const void* definition;
        void* row;
        int required, increment, final;
        bool tracked{}, wrong_definition{};
        TriggerRewards rewards;
        std::optional<int> forced_xp;
        std::string table;
    };

    std::optional<QuestTriggerRecipe> quest_trigger_recipe(U::AActor* actor, U::UObject* save, QuestMap& journal,
        bool completing_nullification = false)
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
        auto* stock = stock_table(journal);
        auto* source = configured ? U::Cast<U::UDataTable>(configured) : stock;
        const auto* definition = source && live(source) && source->GetRowStruct().Get() == journal.type && !key.IsNone()
            ? source->FindRowUnchecked(key) : nullptr;
        if (!definition) return {};
        auto* row = journal.entries.find_value(journal.entries.data(save), key);
        const int final = journal.final->GetPropertyValueInContainer(definition);
        const int change = increment->GetPropertyValueInContainer(actor);
        const int starts = required->GetPropertyValueInContainer(actor);
        auto* forced = field<U::FBoolProperty>(actor, STR("ForceComplete"));
        auto* xp = field<U::FIntProperty>(actor, STR("XP_IfForced"));
        std::optional<int> forced_xp;
        if (forced && xp && forced->GetPropertyValueInContainer(actor))
            if (const int points = xp->GetPropertyValueInContainer(actor); points >= 0) forced_xp = points;
        const bool replacing_stock_terminal = completing_nullification && row && forced_xp &&
            journal.step->GetPropertyValueInContainer(row) == nullified_quest_step;
        if (final <= 0 || (!row && !forced_xp)) return {};
        const bool wrong_definition = row && !replacing_stock_terminal && !journal.same_definition(definition, row);
        auto table_path = source == stock ? std::string{} : RC::to_utf8_string(source->GetPathName());
        if (source != stock && !valid_table_path(table_path)) return {};
        auto rewards = quest_trigger_rewards(actor, !actor->HasAnyFlags(U::RF_WasLoaded) && !photo_guest.session.empty());
        if (!rewards) return {};
        return QuestTriggerRecipe{key, definition, row, starts, change, final,
            !journal.track->GetPropertyValueInContainer(definition).IsNone(), wrong_definition, std::move(*rewards), forced_xp,
            std::move(table_path)};
    }

    bool active_trigger_step(const QuestTriggerRecipe& recipe, int step)
    {
        return !recipe.tracked && step >= 1 && step < recipe.final && recipe.increment > 0 &&
            recipe.increment <= recipe.final - step && (recipe.required == -1 || recipe.required == step);
    }

    std::string encode_trigger_rewards(const TriggerRewards& rewards, std::optional<int> xp)
    {
        const auto& flags = rewards.effects.flags;
        if (!xp && flags.empty() && rewards.advantages.empty() && rewards.effects.reputation.empty()) return {};
        std::string body = xp ? std::to_string(*xp) : "-";
        const auto append_group = [&](const auto& rows, auto append) {
            body.push_back(';');
            if (rows.empty()) body.push_back('-');
            for (const auto& row : rows)
            {
                if (body.back() != ';') body.push_back(',');
                append(row);
            }
        };
        const auto faction = [&](const journal::DialogueReputation& row) {
            body.append(std::format("{}:{}", row.faction, row.adjustment));
        };
        append_group(rewards.effects.reputation, faction);
        append_group(rewards.advantages, faction);
        body.append(rewards.flag_update == FlagUpdate::add ? ";a" : rewards.flag_update == FlagUpdate::replace ? ";r" : ";m");
        append_group(flags, [&](const journal::DialogueFlag& row) {
            body.append(std::format("{}:{}", row.name, *row.points));
        });
        return body;
    }

    bool has_world_objective_handler(const U::FName& key, std::string_view table)
    {
        // These stock objectives already settle after physical proof from their world actor.
        if (!table.empty()) return false;
        const auto id = key.ToString();
        return id == STR("Sub_Valve") || id == STR("Jmr_FloodPlains") ||
            id == STR("Jmr_Lake") || id == STR("Jmr_CrossRoads");
    }

    bool observe_trigger_rewards(const DialogueFlagMap& flags, const PropertyValue& before,
        std::span<const U::FName> configured, bool include_removed = false)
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
        if (include_removed)
        {
            for (int index = 0; index < prior->GetMaxIndex(); ++index)
            {
                if (!prior->IsValidIndex(index)) continue;
                const auto* entry = prior->GetData(index, flags.flags.layout);
                if (!entry) return false;
                const auto key = flags.flags.key->GetPropertyValue(entry);
                if (flags.flags.find_value(flags.live, key)) continue;
                auto name = RC::to_utf8_string(key.ToString());
                if (journal::valid_dialogue_flag(name)) observed.push_back({std::move(name), std::nullopt});
            }
        }
        if (observed.empty()) return true;
        const auto replacement = flags.stage(observed, FlagUpdate::observe);
        return replacement && flags.commit(replacement);
    }

    void begin_quest_trigger(photo_hook::TCallbackIterationData<void>& call, U::UObject* object,
        U::UFunction* function, int channel)
    {
        if (!quest_trigger_signal(function)) return;
        const bool host = photo_guest.session.empty();
        auto& capture = host ? photo_host.trigger : photo_guest.trigger;
        if (capture) return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        auto* actor = quest_trigger_actor(object, world);
        if (!actor) return;
        QuestMap journal;
        auto* save = dialogue_save(world, host);
        auto recipe = quest_trigger_recipe(actor, save, journal);
        if (!recipe) return;
        const bool spawned = !actor->HasAnyFlags(U::RF_WasLoaded);
        if (recipe->wrong_definition)
        {
            call.PreventOriginalFunctionCall();
            return;
        }
        if (has_world_objective_handler(recipe->key, recipe->table) || (!host && !turnins_fit(1))) return;
        const bool forced = !recipe->row;
        const int before = forced ? 0 : journal.step->GetPropertyValueInContainer(recipe->row);
        if (!forced && !active_trigger_step(*recipe, before)) return;
        const auto path = spawned ? std::string{runtime_trigger} : RC::to_utf8_string(actor->GetPathName());
        const auto id = wire_id(recipe->key);
        if (path.size() > 384 || id.empty()) return;
        const int after = forced ? nullified_quest_step : before + recipe->increment;
        PropertyValue flags_before;
        if (host && recipe->rewards.present && !forced)
        {
            DialogueFlagMap flags;
            if (!flags.bind(save) || !(flags_before = flags.copy())) return;
        }
        auto report = std::format("{}|{}|{}|{}", path, id, before, after);
        const auto placed = !spawned && !host ? quest_trigger_rewards(actor, true) : std::nullopt;
        const auto xp = forced ? recipe->forced_xp : std::nullopt;
        const auto rewards = placed ? encode_trigger_rewards(*placed, xp) :
            spawned && !host ? encode_trigger_rewards(recipe->rewards, xp) : std::string{};
        if (!recipe->table.empty() || !rewards.empty() || placed) report.append("|").append(recipe->table);
        if (!rewards.empty() || placed) report.append("|").append(rewards);
        if (placed) report.append("|").append(std::to_string(recipe->required));
        capture = QuestTriggerCapture{actor, recipe->key, channel, after, recipe->final, std::move(report),
            recipe->rewards.present, forced, std::move(recipe->table), false,
            std::move(recipe->rewards.flags), std::move(flags_before)};
    }

    void remember_quest_trigger(std::string_view report)
    {
        auto& occurrences = photo_host.trigger_occurrences;
        if (std::ranges::find(occurrences, report) != occurrences.end()) return;
        occurrences.emplace_back(report);
        if (occurrences.size() > photo_receipt_limit) occurrences.pop_front();
    }

    std::string_view complete_forced_trigger(U::UWorld* world, U::AActor* actor, U::UObject* save,
        QuestMap& journal, QuestTriggerRecipe recipe, bool locally_created);

    void complete_mounted_nullification(U::UObject* target, U::UFunction* function, const void* args,
        U::FFrame* frame, bool ran)
    {
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.trigger : photo_guest.trigger;
        static const U::FName nullify{STR("Nullify_Quest")};
        if (!active || !active->forced || active->table.empty() || active->mounted_completion ||
            !ran || !function || function->GetFName() != nullify || function != find<U::UFunction>(trigger_nullify_path) ||
            function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(U::FName) ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
            return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        auto* save = dialogue_save(world, host);
        if (!save || target != object(world, STR("OwningGameInstance"))) return;
        U::FNameProperty* name{};
        for (auto* property : U::TFieldRange<U::FProperty>(function, U::EFieldIterationFlags::None))
        {
            if (!property->HasAnyPropertyFlags(U::CPF_Parm)) continue;
            name = U::CastField<U::FNameProperty>(property);
            break;
        }
        if (!name || name->GetArrayDim() != 1 || name->GetSize() != sizeof(U::FName) ||
            name->GetOffset_Internal() != 0) return;
        const void* address = args;
        if (frame)
        {
            for (auto [out, remaining] = std::pair{frame->OutParms(), 8}; out && remaining > 0;
                 out = out->NextOutParm, --remaining)
                if (out->Property == name && out->PropAddr) { address = out->PropAddr; break; }
        }
        if (!address || name->GetPropertyValue(address) != active->quest) return;
        auto* actor = quest_trigger_actor(active->actor.Get(), world);
        QuestMap quests;
        const auto recipe = actor ? quest_trigger_recipe(actor, save, quests, true) : std::nullopt;
        if (!recipe || recipe->wrong_definition || recipe->key != active->quest || recipe->table != active->table || recipe->final != active->final ||
            !recipe->forced_xp || (recipe->row && quests.step->GetPropertyValueInContainer(recipe->row) != nullified_quest_step))
            return;
        // Stock Nullify_Quest looks up an absent entry in the base table. Use
        // the exact definition on the trigger when the stock call finishes.
        auto* row = insert_quest(quests, quests.entries.data(save), recipe->key, recipe->definition, nullified_quest_step);
        active->mounted_completion = row && quests.step->GetPropertyValueInContainer(row) == nullified_quest_step;
    }

    void complete_quest_trigger(U::UObject* actor, U::UFunction* function, int channel, bool ran)
    {
        if (!quest_trigger_signal(function)) return;
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.trigger : photo_guest.trigger;
        if (!active || active->channel != channel || active->actor.Get() != actor) return;
        auto capture = std::exchange(active, std::nullopt);
        if (!ran || (capture->forced && !capture->table.empty() && !capture->mounted_completion)) return;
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
        if (capture->forced)
        {
            if (auto recipe = quest_trigger_recipe(U::Cast<U::AActor>(actor), save, journal); recipe && recipe->forced_xp)
                complete_forced_trigger(world, U::Cast<U::AActor>(actor), save, journal, std::move(*recipe), true);
            return;
        }
        remember_quest_trigger(capture->report);
        DialogueFlagMap flags;
        if (capture->rewards && flags.bind(save))
            observe_trigger_rewards(flags, capture->flags_before, capture->reward_flags);
    }

    bool defer_trigger_rewards(photo_hook::TCallbackIterationData<void>& call,
        U::UObject* actor, U::UFunction* function)
    {
        const bool host = photo_guest.session.empty();
        const auto& active = host ? photo_host.trigger : photo_guest.trigger;
        if (!active || !function) return false;
        static const U::FName rewards{STR("QuestRewards")};
        static const U::FName experience{STR("GivePlayer_XP")};
        const auto name = function->GetFName();
        auto* world = host ? photo_host.world.Get() : photo_guest.world.Get();
        const bool shared_rewards = (!host || active->forced) && active->rewards &&
            active->actor.Get() == actor && name == rewards && function == find<U::UFunction>(trigger_rewards_path);
        const bool forced_xp = active->forced && name == experience && function == find<U::UFunction>(trigger_xp_path) &&
            actor == object(world, STR("OwningGameInstance"));
        if (!shared_rewards && !forced_xp) return false;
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

    std::optional<std::vector<journal::DialogueFlag>> runtime_advantage_flags(U::AActor* pawn,
        std::span<const journal::DialogueReputation> effects)
    {
        std::vector<journal::DialogueFlag> result;
        if (effects.empty()) return result;
        auto* library = find<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Characters.Default__FL_Characters_C"));
        if (!live(pawn) || !silverfish::weather_reflection::valid(library) ||
            !library->HasAnyFlags(U::RF_ClassDefaultObject)) return {};
        auto* function = library->GetClassPrivate()->GetFunctionByNameInChain(
            U::FName{STR("Compose_FactionAdvantage_FlagName"), U::FNAME_Find});
        auto* faction = field<U::FByteProperty>(function, STR("Faction"));
        auto* world = field<U::FObjectProperty>(function, STR("__WorldContext"));
        auto* output = field<U::FNameProperty>(function, STR("Name"));
        auto* schema = find<U::UEnum>(STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum"));
        if (!function || function->GetOuterPrivate() != library->GetClassPrivate() || function->GetNumParms() != 3 ||
            function->GetParmsSize() != 16 + sizeof(U::FName) || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !schema || !faction ||
            faction->GetEnum().Get() != schema || faction->GetOffset_Internal() != 0 ||
            !faction->HasAnyPropertyFlags(U::CPF_Parm) || !world || world->GetOffset_Internal() != 8 ||
            !world->HasAnyPropertyFlags(U::CPF_Parm) || !output || output->GetOffset_Internal() != 16 ||
            !output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return {};
        for (const auto& effect : effects)
        {
            const auto authored = schema->GetNameByValue(effect.faction);
            if (authored.IsNone() || authored.ToString().ends_with(STR("_MAX"))) return {};
            alignas(8) std::array<std::byte, 16 + sizeof(U::FName)> args{};
            faction->SetPropertyValueInContainer(args.data(), static_cast<std::uint8_t>(effect.faction));
            world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(args.data()), pawn);
            library->ProcessEvent(function, args.data());
            auto name = RC::to_utf8_string(output->GetPropertyValueInContainer(args.data()).ToString());
            if (!name.starts_with("Adv_") || !journal::valid_dialogue_flag(name)) return {};
            result.push_back({std::move(name), effect.adjustment});
        }
        return result;
    }

    bool apply_runtime_trigger_rewards(U::UWorld* world, U::UObject* save, const TriggerRewards& rewards,
        const DialogueFlagMap& flags)
    {
        auto* pawn = U::Cast<U::AActor>(photo_host.pawn.Get());
        if (current_photo_host_save(world) != save || !live(pawn)) return false;
        const auto advantages = runtime_advantage_flags(pawn, rewards.advantages);
        if (!advantages) return false;
        if (!rewards.effects.reputation.empty() && !silverfish::stock_board_contract::apply_dialogue_reputation(
            world, pawn, save, rewards.effects.reputation)) return false;
        const auto commit = [&](const std::vector<journal::DialogueFlag>& rows, FlagUpdate update) {
            if (rows.empty()) return true;
            const auto replacement = flags.stage(rows, update);
            return replacement && flags.commit(replacement);
        };
        return commit(*advantages, FlagUpdate::add) && commit(rewards.effects.flags, rewards.flag_update);
    }

    std::string_view complete_forced_trigger(U::UWorld* world, U::AActor* actor, U::UObject* save,
        QuestMap& quests, QuestTriggerRecipe recipe, bool locally_created)
    {
        namespace resume = silverfish::native_host_resume;
        namespace guests = silverfish::native_host_guest_save;
        namespace contract = silverfish::stock_board_contract;
        constexpr std::string_view unavailable = "stock_dialogue_trigger_unavailable";
        constexpr std::string_view unverified = "stock_dialogue_trigger_unverified";
        struct Recipient
        {
            U::FWeakObjectPtr save;
            DialogueFlagMap flags;
            PropertyValue before;
        };
        DialogueFlagMap flags;
        PropertyValue before;
        std::vector<Recipient> recipients;
        auto* rows = quests.entries.data(save);
        const auto forget_row = [&] {
            if (!recipe.row) return true;
            const int index = rows->FindPairIndex(&recipe.key, quests.entries.layout, quests.entries.hash(),
                quests.entries.equal());
            if (index == U::INDEX_NONE || quests.entries.find_value(rows, recipe.key) != recipe.row ||
                quests.step->GetPropertyValueInContainer(recipe.row) != nullified_quest_step) return false;
            rows->RemoveAt(index, quests.entries.layout);
            return !quests.entries.find_value(rows, recipe.key);
        };
        const auto settle = [&]() -> bool {
            if (!recipe.forced_xp || current_photo_host_save(world) != save || !flags.bind(save) ||
                !(before = flags.copy())) return false;
            const int amount = *recipe.forced_xp;
            const U::FName xp{STR("Player_Xp"), U::FNAME_Add};
            const int start = flags.read(xp).value_or(0);
            if (xp.IsNone() || start < 0 || amount > std::numeric_limits<int>::max() - start) return false;
            if (amount > 0)
            {
                const auto owner = resume::observe_ordinary(world, std::nullopt);
                if (!owner || owner->phase != census::Phase::hosting || !owner->roster ||
                    !owner->connection || host_save(*owner->connection) != save) return false;
                for (const auto& guest : guests::live_guests(*owner->roster, save, owner->scope))
                {
                    auto& recipient = recipients.emplace_back(Recipient{guest.save});
                    if (!recipient.flags.bind(guest.save) || !(recipient.before = recipient.flags.copy())) return false;
                }
            }
            if (!locally_created)
                recipe.row = insert_quest(quests, rows, recipe.key, recipe.definition, nullified_quest_step);
            if (!recipe.row || quests.step->GetPropertyValueInContainer(recipe.row) != nullified_quest_step) return false;
            if (recipe.rewards.present && (actor ?
                apply_trigger_rewards(world, actor, save, recipe, quests, nullified_quest_step) != "applied" :
                !apply_runtime_trigger_rewards(world, save, recipe.rewards, flags))) return false;
            for (const auto& guest : recipients)
                if (!contract::grant_detached_quest_xp(guest.save.Get(), save, amount).applied) return false;
            if (amount > 0)
            {
                auto* value = flags.flags.find_value(flags.live, xp);
                if (!value && flags.live->GetMaxIndex() < flag_limit)
                    value = flags.flags.add(flags.live, xp, flags.value);
                if (!value) return false;
                flags.value->SetPropertyValue(value, start + amount);
                if (flags.read(xp) != start + amount) return false;
            }
            return true;
        };
        try { if (settle()) return "applied"; }
        catch (const std::exception&) {}
        if (current_photo_host_save(world) != save) return unverified;
        bool restored = !before || flags.restore(before);
        for (const auto& guest : recipients)
            if (guest.before) restored = (guest.save.Get() && guest.flags.restore(guest.before)) && restored;
        // Keep the terminal row when a reward could not be rolled back. It
        // prevents a second report with a new operation from paying again.
        return restored && forget_row() ? unavailable : unverified;
    }

    bool decode_runtime_trigger_rewards(std::string_view body, bool forced, TriggerRewards& rewards,
        std::optional<int>& xp)
    {
        if (body.empty()) return !forced;
        std::array<std::string_view, 5> groups{};
        std::size_t count{};
        for (const auto part : std::views::split(body, ';'))
        {
            if (count == groups.size()) return false;
            groups[count++] = {part.begin(), part.end()};
        }
        if (count != groups.size()) return false;
        const auto [amount, rep, adv, mode, flags] = groups;
        if (forced)
        {
            xp = number(amount);
            if (!xp || *xp < 0 || std::to_string(*xp) != amount) return false;
        }
        else if (amount != "-") return false;
        const auto read_factions = [&](std::string_view value, auto& rows) {
            if (value == "-") return true;
            FlagUpdate ignored{};
            auto decoded = read_dialogue_effects(std::string{"!rep|"}.append(value), ignored);
            if (!decoded) return false;
            rows = std::move(decoded->reputation);
            return true;
        };
        if (!read_factions(rep, rewards.effects.reputation) || !read_factions(adv, rewards.advantages)) return false;
        const auto kind = mode == "m" ? "!flags|" : mode == "a" ? "!flagadd|" : mode == "r" ? "!flagset|" : "";
        if (*kind == '\0') return false;
        if (flags != "-")
        {
            auto decoded = read_dialogue_effects(std::string{kind}.append(flags), rewards.flag_update);
            if (!decoded) return false;
            rewards.effects.flags = std::move(decoded->flags);
        }
        rewards.present = flags != "-" || adv != "-" || rep != "-";
        return forced || rewards.present;
    }

    struct StreamedTrigger
    {
        std::string_view actor;
        std::string_view occurrence;
        int required;
    };

    bool inactive_quest_level(U::UWorld* world, std::string_view path);

    std::string_view settle_reported_trigger(U::UWorld* world, U::UObject* save, std::string_view id, int before, int after,
        std::string_view table, std::string_view effects, std::optional<StreamedTrigger> streamed = {})
    {
        constexpr std::string_view unavailable = "stock_dialogue_trigger_unavailable";
        const bool forced = before == 0 && after == nullified_quest_step;
        TriggerRewards rewards;
        std::optional<int> xp;
        if (!decode_runtime_trigger_rewards(effects, forced, rewards, xp)) return "stock_dialogue_trigger_invalid";
        QuestMap journal;
        if (!journal.bind(save)) return unavailable;
        const void* definition{};
        if (!table.empty())
        {
            const auto status = resolve_reported_template(world, save, journal, id, table, definition);
            if (status == TemplateStatus::pending) return "stock_dialogue_template_pending";
            if (status == TemplateStatus::scope_changed) return "stock_dialogue_scope_unavailable";
            if (status != TemplateStatus::ready) return unavailable;
            if (streamed && !inactive_quest_level(world, streamed->actor)) return "stock_dialogue_template_pending";
        }
        const auto key = known_name(id);
        if (!key) return unavailable;
        if (table.empty())
            if (const auto* stock = stock_table(journal)) definition = stock->FindRowUnchecked(*key);
        auto* row = journal.entries.find_value(journal.entries.data(save), *key);
        if (!definition || (row && !journal.same_definition(row, definition)) || has_world_objective_handler(*key, table))
            return unavailable;
        const int final = journal.final->GetPropertyValueInContainer(definition);
        if (final <= 0) return unavailable;
        if (forced)
        {
            if (row) return "already-applied";
            return complete_forced_trigger(world, nullptr, save, journal,
                QuestTriggerRecipe{*key, definition, nullptr, 0, 0, final, false, false, std::move(rewards), xp,
                    std::string{table}}, false);
        }
        if (!row || !journal.track->GetPropertyValueInContainer(row).IsNone() || after > final) return unavailable;
        const int current = journal.step->GetPropertyValueInContainer(row);
        if (current < 1 || current >= final) return "already-applied";
        const int advance = after - before;
        if (streamed)
        {
            if (std::ranges::find(photo_host.trigger_occurrences, streamed->occurrence) != photo_host.trigger_occurrences.end() ||
                (current > before && streamed->required != -1)) return "already-applied";
            if (current < before || advance > final - current) return "stock_dialogue_trigger_out_of_order";
        }
        else
        {
            // A spawned trigger has no shared actor ID. Its reported step is absolute.
            if (current >= after) return "already-applied";
            if (current != before) return "stock_dialogue_trigger_out_of_order";
        }
        if (rewards.present)
        {
            const auto receipt = streamed ? std::format("trigger-reward-unverified|{}", streamed->occurrence) :
                std::format("runtime-reward-unverified|{}|{}|{}|{}", id, before, after, table);
            if (std::ranges::find(photo_host.trigger_occurrences, receipt) != photo_host.trigger_occurrences.end())
                return "stock_dialogue_trigger_unverified";
            DialogueFlagMap flags;
            if (!flags.bind(save)) return unavailable;
            const auto previous = flags.copy();
            if (!previous) return unavailable;
            bool applied = false;
            try { applied = apply_runtime_trigger_rewards(world, save, rewards, flags); }
            catch (const std::exception&) {}
            const bool still_bound = current_photo_host_save(world) == save;
            if (!applied || !still_bound || journal.entries.find_value(journal.entries.data(save), *key) != row)
            {
                if (still_bound && flags.restore(previous)) return unavailable;
                if (still_bound) remember_quest_trigger(streamed ? streamed->occurrence : std::string_view{receipt});
                return "stock_dialogue_trigger_unverified";
            }
        }
        journal.step->SetPropertyValueInContainer(row, current + advance);
        if (streamed) remember_quest_trigger(streamed->occurrence);
        return "applied";
    }

    bool inactive_quest_level(U::UWorld* world, std::string_view path)
    {
        constexpr std::string_view separator{":PersistentLevel."};
        const auto level = path.find(separator);
        if (level == path.npos) return false;
        const auto owner = path.substr(0, level);
        const auto actor = path.substr(level + separator.size());
        if (!silverfish::content_paths::object_path(owner, 384) || actor.empty() ||
            !std::ranges::all_of(actor, silverfish::content_paths::asset_token<char>)) return false;
        const auto package = owner.substr(0, owner.find('.'));
        const auto current = RC::to_utf8_string(world->GetPathName());
        return silverfish::world_path::package(package) && package != std::string_view{current}.substr(0, current.find('.')) &&
            !silverfish::native_zone::streamed_level_visible(world, package);
    }

    std::string_view settle_quest_trigger(U::UWorld* world, U::UObject* save, std::string_view body)
    {
        std::array<std::string_view, 7> fields{};
        std::size_t count{};
        for (const auto part : std::views::split(body, '|'))
        {
            if (count == fields.size()) return "stock_dialogue_trigger_invalid";
            fields[count++] = {part.begin(), part.end()};
        }
        const auto [path, id, old_step, new_step, table, rewards, required_text] = fields;
        const auto before = number(old_step), after = number(new_step);
        const bool forced = before == 0 && after == nullified_quest_step;
        if (count < 4 || (!table.empty() && !valid_table_path(table)) || (count == 5 && table.empty()) ||
            (count == 6 && (path != runtime_trigger || rewards.empty())) || (count == 7 && path == runtime_trigger) ||
            path.empty() || path.size() > 384 || !valid_id(id) ||
            !before || !after || (!forced && (*before < 1 || *after <= *before)) ||
            std::to_string(*before) != old_step || std::to_string(*after) != new_step)
            return "stock_dialogue_trigger_invalid";
        if (path == runtime_trigger)
            return settle_reported_trigger(world, save, id, *before, *after, table, rewards);
        const auto required = count == 7 ? number(required_text) : std::nullopt;
        if (count == 7 && (!required || std::to_string(*required) != required_text ||
                (!forced && *required != -1 && *required != *before)))
            return "stock_dialogue_trigger_invalid";
        // Use the same occurrence key for typed reports, old reports, and local stock signals.
        const auto suffix = required_text.size() + rewards.size() + (table.empty() ? 3 : 2);
        const auto occurrence = count == 7 ? body.substr(0, body.size() - suffix) : body;
        auto* actor = quest_trigger_actor(placed_script_actor(world, path), world);
        if (!actor)
        {
            if (required && inactive_quest_level(world, path))
                return settle_reported_trigger(world, save, id, *before, *after, table, rewards,
                    StreamedTrigger{path, occurrence, *required});
            return "stock_dialogue_trigger_unavailable";
        }
        QuestMap journal;
        const auto recipe = quest_trigger_recipe(actor, save, journal);
        if (!recipe || recipe->wrong_definition || has_world_objective_handler(recipe->key, recipe->table) ||
            wire_id(recipe->key) != id || recipe->table != table)
            return "stock_dialogue_trigger_unavailable";
        if (forced)
        {
            if (!recipe->forced_xp) return "stock_dialogue_trigger_unavailable";
            if (recipe->row) return "already-applied";
            return complete_forced_trigger(world, actor, save, journal, *recipe, false);
        }
        if (!recipe->row || !active_trigger_step(*recipe, *before) || *after - *before != recipe->increment ||
            (required && *required != recipe->required))
            return "stock_dialogue_trigger_unavailable";
        const int current = journal.step->GetPropertyValueInContainer(recipe->row);
        if (current < *before) return current < 1 ? "already-applied" : "stock_dialogue_trigger_out_of_order";
        if (std::ranges::find(photo_host.trigger_occurrences, occurrence) != photo_host.trigger_occurrences.end() ||
            current >= recipe->final) return "already-applied";

        // Wildcard steps can come from several distinct placed objectives. Apply each observed
        // occurrence once even when another trigger moved the journal ahead in the meantime.
        if (current != *before && recipe->required != -1) return "already-applied";
        if (recipe->increment > recipe->final - current) return "stock_dialogue_trigger_out_of_order";
        auto& occurrences = photo_host.trigger_occurrences;
        occurrences.emplace_back(occurrence);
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
