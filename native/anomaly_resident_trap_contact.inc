    constexpr auto burner_jet_class = STR("/Game/Classes/Anomalies/Fire_Jet_BP.Fire_Jet_BP_C");
    U::FName burner_jet_name, burner_jet_overlap;

    bool stock_burner_jet(U::UObject* actor)
    {
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        return type && type->GetFName() == burner_jet_name && type->GetPathName() == burner_jet_class &&
            reflected::live(actor);
    }

    std::optional<double> starburst_radiation(U::UObject* actor)
    {
        auto* field = reflected::member<U::FNumericProperty>(actor, STR("Rads"));
        if (!field) return {};
        auto* value = field->ContainerPtrToValuePtr<void>(actor);
        if (field->IsFloatingPoint()) return field->GetFloatingPointPropertyValue(value);
        if (field->IsInteger()) return static_cast<double>(field->GetSignedIntPropertyValue(value));
        return {};
    }

    struct ResidentTrapContact
    {
        const Iteration* call{};
        U::FWeakObjectPtr source, world;
        bool burner{};
    };

    thread_local std::array<ResidentTrapContact, 8> resident_trap_contacts;

    void begin_resident_trap_contact(Iteration& call, U::UObject* actor, U::UFunction* fn)
    {
        if (!fn || fn->GetFName() != overlap || !U::IsInGameThreadRaw() || guest_session ||
            call.OriginalFunctionCallPrevented() || !silverfish::native_host_resume::ordinary_active() ||
            fn->GetNumParms() != 6 || fn->GetReturnProperty() || fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !reflected::live(actor)) return;
        auto* type = actor->GetClassPrivate();
        auto* binding = fn->GetOuterPrivate();
        if (!type || !binding || actor->GetFunctionByNameInChain(overlap) != fn) return;
        const auto path = resident_trap_path(type);
        const bool burner = path == burner_class && type == binding;
        const bool starburst = path == starburst_class && resident_starburst_family(type) == binding;
        if ((!burner && !starburst) ||
            (!actor->HasAnyFlags(U::RF_WasLoaded) && reflected::flag(actor, STR("bReplicates")) != true)) return;
        auto* trap = static_cast<U::AActor*>(actor);
        auto* world = resident_anomaly_world(trap);
        if (!resident_listen_world(world) || !resident_anomaly_authority(trap, world) ||
            std::ranges::any_of(resident_trap_contacts, [actor](const auto& slot) { return slot.source.Get() == actor; }))
            return;
        if (!burner && starburst_radiation(actor) != 50.) return;
        const auto slot = std::ranges::find_if(resident_trap_contacts, [](const auto& entry) { return !entry.call; });
        if (slot != resident_trap_contacts.end()) *slot = {&call, actor, world, burner};
    }

    void end_resident_trap_contact(Iteration& call, U::UFunction* fn)
    {
        if (!fn || fn->GetFName() != overlap || !U::IsInGameThreadRaw()) return;
        const auto slot = std::ranges::find_if(resident_trap_contacts, [&call](const auto& entry) { return entry.call == &call; });
        if (slot == resident_trap_contacts.end()) return;
        const auto contact = *slot;
        *slot = {};
        if (contact.burner || call.OriginalFunctionCallPrevented()) return;
        auto* actor = static_cast<U::AActor*>(contact.source.Get());
        auto* world = static_cast<U::UWorld*>(contact.world.Get());
        auto* emitter = object(actor, STR("Emmiter"));
        auto* system = object(emitter, STR("Asset"));
        const auto* media = blast_media::find("charge");
        if (!media || !resident_anomaly_authority(actor, world) || starburst_radiation(actor) != 2000. ||
            !reflected::exact(emitter, STR("/Script/Niagara.NiagaraComponent")) ||
            !reflected::exact(system, drum_particle_type) || system->GetPathName() != media->particle) return;
        const auto point = owned_component_point(actor, STR("Sphere"));
        const auto actual = component_point(emitter);
        if (point && actual && close_explosion_point(*point, *actual))
            queue_stock_explosion(world, {*point, 1, 1, media});
    }

    bool resident_burner_replica(U::AActor* jet, U::UWorld* world)
    {
        return !guest_session && silverfish::native_guest_join::ordinary_active() && guest_network_world(world) &&
            stock_burner_jet(jet) && resident_trap_replica(jet) && !jet->HasAnyFlags(U::RF_WasLoaded);
    }

    void prepare_resident_burner_jet(U::AActor* jet)
    {
        if (!U::IsInGameThreadRaw() || guest_session || !silverfish::native_guest_join::ordinary_active() ||
            !stock_burner_jet(jet) || !resident_burner_replica(jet, jet->GetWorld())) return;
        resident_trap_bool(jet, STR("/Script/Engine.Actor:SetActorEnableCollision"), STR("bNewActorEnableCollision"), false);
    }

    void capture_resident_burner_jet(Iteration& call, U::AActor* jet)
    {
        if (!U::IsInGameThreadRaw() || guest_session || call.OriginalFunctionCallPrevented() ||
            !silverfish::native_host_resume::ordinary_active() || !stock_burner_jet(jet) ||
            jet->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* world = jet->GetWorld();
        if (!resident_listen_world(world) || !explosion_authority(jet, world)) return;
        auto* burn_time = reflected::member<U::FDoubleProperty>(jet, STR("BurnTime"));
        auto* frequency = reflected::member<U::FFloatProperty>(jet, STR("NetUpdateFrequency"));
        if (!burn_time || !frequency) return;
        const auto duration = burn_time->GetPropertyValueInContainer(jet);
        if (!(duration > 0 && duration <= 30)) return;
        const auto point = jet->K2_GetActorLocation();
        U::AActor* source{};
        for (const auto& contact : resident_trap_contacts)
        {
            if (!contact.burner || contact.world.Get() != world) continue;
            auto* trap = static_cast<U::AActor*>(contact.source.Get());
            if (!explosion_authority(trap, world)) continue;
            auto* spawn = reflected::member<U::FStructProperty>(trap, STR("SpawnLocation"));
            ComponentLocation at{};
            if (!spawn || spawn->GetSize() != sizeof(at) ||
                spawn->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type)) continue;
            std::memcpy(at.data(), spawn->ContainerPtrToValuePtr<void>(trap), sizeof(at));
            if (!(std::hypot(at[0] - point.X(), at[1] - point.Y(), at[2] + 15.5 - point.Z()) <= .1)) continue;
            if (source) return;
            source = trap;
        }
        if (!source) return;
        if (frequency->GetPropertyValueInContainer(jet) > 5.f) frequency->SetPropertyValueInContainer(jet, 5.f);
        if (resident_trap_bool(jet, STR("/Script/Engine.Actor:SetReplicates"), STR("bInReplicates"), true) &&
            resident_trap_bool(jet, STR("/Script/Engine.Actor:SetReplicateMovement"), STR("bInReplicateMovement"), true))
            reflected::invoke_empty(jet, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    bool suppress_resident_burner_damage(Iteration& call, U::UObject* actor, U::UFunction* fn)
    {
        const auto name = fn->GetFName();
        if ((name != burner_jet_overlap && name != fire_damage) || !U::IsInGameThreadRaw() ||
            !silverfish::native_guest_join::ordinary_active() || call.OriginalFunctionCallPrevented() ||
            fn->GetNumParms() != (name == fire_damage ? 1 : 6) || fn->GetReturnProperty() ||
            fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !stock_burner_jet(actor) ||
            fn->GetOuterPrivate() != reflected::find<U::UClass>(fire_class)) return false;
        auto* jet = static_cast<U::AActor*>(actor);
        if (!resident_burner_replica(jet, jet->GetWorld())) return false;
        call.PreventOriginalFunctionCall();
        return call.OriginalFunctionCallPrevented();
    }
