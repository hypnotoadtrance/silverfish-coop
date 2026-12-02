    enum class ScriptMutation { none, flag, reputation };

    bool dialogue_events(U::UFunction* function)
    {
        static const U::FName name{STR("Events")};
        return function && function->GetFName() == name && function == find<U::UFunction>(STR(
            "/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C:Events"));
    }

    ScriptMutation script_mutation(U::UFunction* function)
    {
        if (!function) return ScriptMutation::none;
        static const U::FName flag{STR("Add_PointTo_SaveFlag")};
        static const U::FName reputation{STR("AddPlayerRep")};
        const auto name = function->GetFName();
        if (name == flag && function == find<U::UFunction>(STR(
            "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Add_PointTo_SaveFlag")))
            return ScriptMutation::flag;
        if (name == reputation && function == find<U::UFunction>(STR(
            "/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:AddPlayerRep")))
            return ScriptMutation::reputation;
        return ScriptMutation::none;
    }

    template <class T>
    T* mutation_parameter(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* member = field<T>(function, name);
        return member && member->GetSize() == size && member->GetOffset_Internal() == offset &&
            member->HasAnyPropertyFlags(U::CPF_Parm) && !member->HasAnyPropertyFlags(U::CPF_OutParm) ? member : nullptr;
    }

    void begin_scripted_dialogue(U::UObject* target, U::UFunction* function, int channel)
    {
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.effects : photo_guest.effects;
        if (!active.effects.scripted) return;
        if (active.script_channel < 0)
        {
            if (target == active.card.Get() && dialogue_events(function) &&
                active.expires > std::chrono::steady_clock::now())
                active.script_channel = channel;
            return;
        }
        if (active.mutation_channel >= 0) return;
        const auto kind = script_mutation(function);
        if (kind == ScriptMutation::none || (host && kind == ScriptMutation::reputation)) return;
        if (!host && kind == ScriptMutation::reputation && photo_guest.aggression) return;
        const auto& trigger = host ? photo_host.trigger : photo_guest.trigger;
        if (trigger && trigger->rewards) return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        if (target == object(world, STR("OwningGameInstance")) && dialogue_save(world, host))
            active.mutation_channel = channel;
    }

    void complete_scripted_dialogue(U::UObject* target, U::UFunction* function, const void* args, int channel, bool ran)
    {
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.effects : photo_guest.effects;
        if (active.script_channel < 0) return;
        if (active.script_channel == channel && target == active.card.Get() && dialogue_events(function))
        {
            active = {};
            return;
        }
        if (active.mutation_channel != channel) return;
        const auto kind = script_mutation(function);
        if (kind == ScriptMutation::none) return;
        active.mutation_channel = -1;
        if (!ran || !args || function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net))
            return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        auto* save = dialogue_save(world, host);
        if (!save || target != object(world, STR("OwningGameInstance")) ||
            function->GetOuterPrivate() != target->GetClassPrivate()) return;

        if (kind == ScriptMutation::reputation)
        {
            if (function->GetNumParms() != 2 || function->GetParmsSize() != 8) return;
            auto* faction = mutation_parameter<U::FByteProperty>(function, STR("Faction"), 0, 1);
            auto* amount = mutation_parameter<U::FIntProperty>(function, STR("RepDifference"), 4, 4);
            auto* factions = find<U::UEnum>(STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum"));
            if (!faction || !amount || !factions || faction->GetEnum().Get() != factions) return;
            const auto index = faction->GetPropertyValueInContainer(args);
            const auto name = factions->GetNameByValue(index);
            const int delta = amount->GetPropertyValueInContainer(args);
            if (delta && !name.IsNone() && !name.ToString().ends_with(STR("_MAX")))
                queue_dialogue_mutation(std::format("!rep|{}:{}", index, delta));
            return;
        }

        if (function->GetNumParms() != 4 || function->GetParmsSize() < 14 ||
            function->GetParmsSize() > 16) return;
        auto* key = mutation_parameter<U::FNameProperty>(function, STR("KeyID"), 0, sizeof(U::FName));
        auto* amount = mutation_parameter<U::FIntProperty>(function, STR("Value"), 8, 4);
        auto* overwrite = mutation_parameter<U::FBoolProperty>(function, STR("Overwrite"), 12, 1);
        auto* decrease = mutation_parameter<U::FBoolProperty>(function, STR("Force_Decrease"), 13, 1);
        if (!key || !amount || !overwrite || !decrease) return;
        const auto flag = key->GetPropertyValueInContainer(args);
        auto name = RC::to_utf8_string(flag.ToString());
        if (flag.IsNone() || !journal::valid_dialogue_flag(name)) return;
        DialogueFlagMap flags;
        if (!flags.bind(save)) return;
        const auto written = flags.read(flag);
        const auto delta = amount->GetPropertyValueInContainer(args);
        const bool replace = overwrite->GetPropertyValueInContainer(args);
        const bool force = decrease->GetPropertyValueInContainer(args);
        if ((replace && force && written != delta) || (replace && !force && written.value_or(0) < delta) ||
            (!replace && !written)) return;
        if (host)
        {
            const std::array rows{journal::DialogueFlag{std::move(name), written.value_or(0)}};
            if (const auto staged = flags.stage(rows, FlagUpdate::observe)) flags.commit(staged);
            return;
        }
        const auto kind_label = !replace ? "!flagadd" : force ? "!flagset" : "!flags";
        queue_dialogue_mutation(std::format("{}|{}:{}", kind_label, name, delta));
    }
