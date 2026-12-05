    struct PyrogeistJet
    {
        U::FWeakObjectPtr actor;
        Clock::time_point expires;
        bool completed{};
    };

    struct PyrogeistJets
    {
        U::FWeakObjectPtr world;
        std::vector<PyrogeistJet> jets;
        bool recovered{};
    };

    thread_local PyrogeistJets resident_pyro_jets;

    bool stock_pyro_jet(U::AActor* actor)
    {
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        return type && type->GetFName() == directed_jet && type->GetPathName() == directed_jet_class &&
            reflected::live(actor) && !actor->HasAnyFlags(U::RF_WasLoaded);
    }

    U::AActor* resident_pyro_parent(U::AActor* jet, U::UWorld* world)
    {
        auto* body = U::Cast<U::AActor>(object(jet, STR("Instigator")));
        if (!reflected::exact(body, pyrogeist_class) || !reflected::live_actor(body, world)) return nullptr;
        auto* sphere = resident_trap_sphere(body, STR("Sphere"));
        auto* root = object(jet, STR("RootComponent"));
        return sphere && reflected::owner(root) == jet && object(root, STR("AttachParent")) == sphere ? body : nullptr;
    }

    void observe_resident_pyro_jet(U::AActor* actor, bool before)
    {
        if (!U::IsInGameThreadRaw() || guest_session || !stock_pyro_jet(actor)) return;
        auto* world = actor->GetWorld();
        if (!world) return;
        auto* instigator = object(actor, STR("Instigator"));
        if (instigator && !reflected::exact(instigator, pyrogeist_class)) return;
        const bool guest = silverfish::native_guest_join::ordinary_active() && guest_network_world(world);
        if (guest)
        {
            if (!resident_trap_replica(actor)) return;
            if (instigator || world->GetPathName() == crossroads_world)
            {
                resident_trap_bool(actor, STR("/Script/Engine.Actor:SetActorEnableCollision"),
                    STR("bNewActorEnableCollision"), false);
                actor->SetActorTickEnabled(false);
            }
        }
        else if (!silverfish::native_host_resume::ordinary_active() || !explosion_authority(actor, world) ||
            !instigator) return;
        if (before) return;
        auto& view = resident_pyro_jets;
        if (view.world.Get() != world) view = {world};
        if (std::ranges::any_of(view.jets, [actor](const PyrogeistJet& jet) { return jet.actor.Get() == actor; })) return;
        if (view.jets.size() < 32) view.jets.push_back({actor, Clock::now() + std::chrono::seconds{2}});
    }

    bool activate_resident_pyro_jet(U::AActor* jet)
    {
        auto* particles = object(jet, STR("NI_FireMassive"));
        auto* asset = object(particles, STR("Asset"));
        if (!reflected::exact(particles, STR("/Script/Niagara.NiagaraComponent")) || reflected::owner(particles) != jet ||
            !reflected::exact(asset, drum_particle_type) ||
            asset->GetPathName() != STR("/Game/Assets/PFX/NI_FireJet_Continuous_2.NI_FireJet_Continuous_2") ||
            !resident_trap_bool(particles, STR("/Script/Engine.ActorComponent:Activate"), STR("bReset"), false))
            return false;
        auto* emitter = object(jet, STR("Fireplace_Low_02_Loop"));
        if (!reflected::exact(emitter, STR("/Script/Engine.AudioComponent")) || reflected::owner(emitter) != jet ||
            reflected::read_bool(emitter, STR("/Script/Engine.AudioComponent:IsPlaying")) != false) return true;
        reflected::Call play{emitter, STR("/Script/Engine.AudioComponent:Play"), 1, sizeof(float)};
        if (play.param<U::FFloatProperty>(STR("StartTime"), 0, sizeof(float))) play.invoke(emitter);
        return true;
    }

    void maintain_resident_pyro_jets(U::UWorld* world, bool host)
    {
        auto& view = resident_pyro_jets;
        if (view.world.Get() != world) view = {world};
        if (!world || guest_session ||
            (host ? !resident_listen_world(world) : !guest_network_world(world))) return;
        if (!host && !view.recovered)
        {
            view.recovered = true;
            if (auto* family = reflected::find<U::UClass>(directed_jet_class))
            {
                std::vector<U::AActor*> actors;
                U::UGameplayStatics::GetAllActorsOfClass(world, family, actors);
                for (auto* actor : actors) observe_resident_pyro_jet(actor, false);
            }
        }
        const auto now = Clock::now();
        std::erase_if(view.jets, [world, now](const PyrogeistJet& entry) {
            return !reflected::live_actor(entry.actor.Get(), world) || (!entry.completed && entry.expires <= now);
        });
        for (auto& entry : view.jets)
        {
            if (entry.completed) continue;
            auto* jet = static_cast<U::AActor*>(entry.actor.Get());
            auto* body = resident_pyro_parent(jet, world);
            if (!body) continue;
            if (host)
            {
                if (!explosion_authority(jet, world) || !explosion_authority(body, world) ||
                    reflected::flag(body, STR("bReplicates")) != true) continue;
                auto* hz = reflected::member<U::FFloatProperty>(jet, STR("NetUpdateFrequency"));
                if (!hz) continue;
                if (hz->GetPropertyValueInContainer(jet) > 5.f) hz->SetPropertyValueInContainer(jet, 5.f);
                if (resident_trap_bool(jet, STR("/Script/Engine.Actor:SetReplicates"), STR("bInReplicates"), true) &&
                    resident_trap_bool(jet, STR("/Script/Engine.Actor:SetReplicateMovement"), STR("bInReplicateMovement"), true))
                    entry.completed = reflected::invoke_empty(jet, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
            else if (resident_trap_replica(jet) && resident_trap_replica(body))
            {
                resident_trap_bool(jet, STR("/Script/Engine.Actor:SetActorEnableCollision"),
                    STR("bNewActorEnableCollision"), false);
                jet->SetActorTickEnabled(false);
                entry.completed = activate_resident_pyro_jet(jet);
            }
        }
    }
