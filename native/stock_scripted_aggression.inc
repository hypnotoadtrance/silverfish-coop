    constexpr auto aggression_npc = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C");
    constexpr auto set_aggression_path = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:Set Agro on Target");

    struct AggressionProfile
    {
        const U::TCHAR *signal, *subjects, *target;
        bool selects_player;
    };

    constexpr std::array aggression_profiles{
        AggressionProfile{STR("/Game/Classes/ScriptingActors/NPC_AgroTrigger_BP.NPC_AgroTrigger_BP_C:Send_PowerSignal"),
            STR("Subject_NPCs"), STR("Aggro_Target"), true},
        AggressionProfile{STR("/Game/Classes/ScriptingActors/NPC_AggroTrigger_BP.NPC_AggroTrigger_BP_C:Send_PowerSignal"),
            STR("NPCs_ToAgro"), STR("Agro_Target"), false}
    };

    const AggressionProfile* aggression_profile(U::AActor* actor, U::UFunction* function)
    {
        static const U::FName signal{STR("Send_PowerSignal")};
        if (!function || function->GetFName() != signal || !live(actor) ||
            actor->GetClassPrivate()->GetFunctionByNameInChain(signal) != function) return nullptr;
        for (const auto& profile : aggression_profiles)
            if (function == find<U::UFunction>(profile.signal)) return &profile;
        return nullptr;
    }

    void begin_scripted_aggression(U::UObject* object, U::UFunction* function, int channel)
    {
        if (photo_guest.session.empty() || photo_guest.aggression || !turnins_fit(1)) return;
        static const U::FName signal{STR("Send_PowerSignal")};
        if (!function || function->GetFName() != signal) return;
        auto* actor = U::Cast<U::AActor>(object);
        auto* world = U::Cast<U::UWorld>(photo_guest.world.Get());
        if (aggression_profile(actor, function) && actor->HasAnyFlags(U::RF_WasLoaded) &&
            silverfish::native_zone::visible_actor_level(actor, world) && dialogue_save(world, false))
            photo_guest.aggression = PhotoGuest::AggressionCapture{actor, channel};
    }

    void complete_scripted_aggression(U::UObject* object, U::UFunction* function, const void* args, int channel, bool ran)
    {
        const auto& active = photo_guest.aggression;
        if (!active || active->channel != channel || active->trigger.Get() != object) return;
        auto* actor = U::Cast<U::AActor>(object);
        if (!aggression_profile(actor, function)) return;
        photo_guest.aggression.reset();
        auto* powered = mutation_parameter<U::FBoolProperty>(function, STR("Powered"), 0, 1);
        if (!ran || !args || !powered || function->GetNumParms() != 2 || function->GetParmsSize() != 16 ||
            !powered->GetPropertyValueInContainer(args)) return;
        auto path = RC::to_utf8_string(actor->GetPathName());
        if (path.size() <= 384) queue_dialogue_mutation("!aggro|" + path);
    }

    std::string_view settle_scripted_aggression(U::UWorld* world, U::AActor* initiator, std::string_view path)
    {
        constexpr std::string_view unavailable = "stock_dialogue_aggression_unavailable";
        auto* trigger = placed_script_actor(world, path);
        auto* signal = trigger ? trigger->GetFunctionByNameInChain(U::FName{STR("Send_PowerSignal")}) : nullptr;
        const auto* profile = aggression_profile(trigger, signal);
        if (!profile || !live(initiator) || initiator->GetWorld() != world) return unavailable;

        auto* subject_list = field<U::FArrayProperty>(trigger, profile->subjects);
        auto* subject_property = subject_list ? U::CastField<U::FObjectProperty>(subject_list->GetInner()) : nullptr;
        auto* npc_type = find<U::UClass>(aggression_npc);
        auto* set = find<U::UFunction>(set_aggression_path);
        auto* target_property = mutation_parameter<U::FObjectProperty>(set, STR("AgroSource"), 0, sizeof(void*));
        auto* priority_property = mutation_parameter<U::FBoolProperty>(set, STR("Priority"), 8, 1);
        auto* faction = mutation_parameter<U::FBoolProperty>(set, STR("FactionIdentified"), 9, 1);
        auto* squad = mutation_parameter<U::FBoolProperty>(set, STR("From_SquadLeader"), 10, 1);
        auto* level_property = mutation_parameter<U::FIntProperty>(set, STR("Aggro_Level"), 12, sizeof(int));
        auto* target_type = target_property ? target_property->GetPropertyClass().Get() : nullptr;
        if (!npc_type || !subject_property || !target_type || !priority_property || !faction || !squad || !level_property ||
            set->GetOuterPrivate() != npc_type || set->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            set->GetNumParms() != 5 || set->GetParmsSize() != 16 || set->GetReturnProperty()) return unavailable;
        auto* target = U::Cast<U::AActor>(object(trigger, profile->target));
        bool priority = true;
        int level = 2;
        if (profile->selects_player)
        {
            auto* player = field<U::FBoolProperty>(trigger, STR("Agro_onPlayer"));
            auto* configured_priority = field<U::FBoolProperty>(trigger, STR("Priority"));
            auto* configured_level = field<U::FIntProperty>(trigger, STR("Aggro Level"));
            if (!player || !configured_priority || !configured_level) return unavailable;
            if (player->GetPropertyValueInContainer(trigger)) target = initiator;
            priority = configured_priority->GetPropertyValueInContainer(trigger);
            level = configured_level->GetPropertyValueInContainer(trigger);
        }
        else if (!live(target)) target = initiator;
        if (!live(target) || !target->IsA(target_type) || target->GetWorld() != world || level < 0 || level > 9)
            return unavailable;

        U::FScriptArrayHelper subjects(subject_list, subject_list->ContainerPtrToValuePtr<void>(trigger));
        if (subjects.Num() <= 0 || subjects.Num() > 64) return unavailable;
        alignas(8) std::array<std::byte, 16> args{};
        target_property->SetObjectPropertyValue(args.data(), target);
        priority_property->SetPropertyValueInContainer(args.data(), priority);
        faction->SetPropertyValueInContainer(args.data(), true);
        squad->SetPropertyValueInContainer(args.data(), true);
        level_property->SetPropertyValueInContainer(args.data(), level);

        // The host owns the real NPCs. Use each authored subject and point any
        // player-targeted reaction at the admitted player who triggered it.
        bool applied{};
        for (int index = 0; index < subjects.Num(); ++index)
        {
            auto* subject = U::Cast<U::AActor>(subject_property->GetObjectPropertyValue(subjects.GetRawPtr(index)));
            if (!live(subject) || !subject->IsA(npc_type) || !silverfish::native_zone::visible_actor_level(subject, world))
                continue;
            auto* role = field<U::FByteProperty>(subject, STR("Role"));
            auto* alive = field<U::FBoolProperty>(subject, STR("Alive"));
            auto* current_level = field<U::FIntProperty>(subject, STR("Aggro_Level"));
            if (!role || role->GetPropertyValueInContainer(subject) != 3 || !alive ||
                !alive->GetPropertyValueInContainer(subject) || !current_level ||
                subject->GetFunctionByNameInChain(set->GetFName()) != set ||
                (object(subject, STR("CombatTarget")) == target && current_level->GetPropertyValueInContainer(subject) >= level))
                continue;
            subject->ProcessEvent(set, args.data());
            applied |= live(subject) && object(subject, STR("CombatTarget")) == target;
        }
        return applied ? "applied" : "already-applied";
    }
