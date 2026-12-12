    constexpr std::array<std::wstring_view, 12> resident_trap_classes{
        replicated_classes[0], replicated_classes[1], vortex_class, gravity_class, roaming_teleport_class, spinning_class,
        electrode_class, glass_web_class, pyrogeist_class, angler_class, observer_class, shadow_class,
    };
    std::array<U::FName, resident_trap_classes.size()> resident_trap_names;
    U::FName resident_anomaly_tag;

    struct ResidentFieldSpawn
    {
        const Iteration* call{};
        U::FWeakObjectPtr world;
        std::vector<U::FWeakObjectPtr> children;
    };

    struct PendingResidentTrap
    {
        U::FWeakObjectPtr actor;
        Clock::time_point retry{};
    };

    thread_local ResidentFieldSpawn resident_field_spawn;
    thread_local U::FWeakObjectPtr resident_trap_world;
    thread_local std::deque<PendingResidentTrap> resident_pending_traps;
    thread_local std::size_t resident_recover_trap{};

    void queue_resident_trap(U::UObject* actor)
    {
        if (!actor || std::ranges::any_of(resident_pending_traps,
            [actor](const PendingResidentTrap& pending) { return pending.actor.Get() == actor; })) return;
        resident_pending_traps.push_back({actor});
    }

    std::wstring_view resident_trap_path(U::UClass* type)
    {
        if (!type) return {};
        const auto name = std::ranges::find(resident_trap_names, type->GetFName());
        if (name != resident_trap_names.end())
        {
            const auto expected = resident_trap_classes[name - resident_trap_names.begin()];
            if (type->GetPathName() == expected) return expected;
        }
        if (resident_electrode_family(type)) return electrode_class;
        if (resident_vortex_family(type)) return vortex_class;
        if (resident_starburst_family(type)) return starburst_class;
        if (resident_burner_family(type)) return burner_class;
        if (resident_wandering_family(type)) return roaming_teleport_class;
        return {};
    }

    bool resident_placed_trap(std::wstring_view path)
    {
        return path == gravity_class || path == spinning_class || path == vortex_class || path == electrode_class ||
            path == starburst_class || path == burner_class || path == roaming_teleport_class ||
            path == pyrogeist_class || path == angler_class || path == observer_class || path == shadow_class;
    }

    void remember_resident_angler(U::AActor* actor, U::UWorld* world, bool host);
    void remember_resident_observer(U::AActor* actor, U::UWorld* world, bool host);
    void remember_resident_shadow(U::AActor* actor, U::UWorld* world);

    bool resident_field_child(U::AActor* actor)
    {
        auto* tags = property<U::FArrayProperty>(actor, STR("Tags"));
        auto* tag = tags ? U::CastField<U::FNameProperty>(tags->GetInner()) : nullptr;
        if (!tag) return false;
        U::FScriptArrayHelper values(tags, tags->ContainerPtrToValuePtr<void>(actor));
        for (int index = 0; index < values.Num(); ++index)
            if (tag->GetPropertyValue(values.GetRawPtr(index)) == resident_anomaly_tag) return true;
        return false;
    }

    bool resident_trap_bool(U::UObject* actor, const U::TCHAR* path, const U::TCHAR* parameter, bool value)
    {
        reflected::Call call{actor, path, 1, 1};
        if (!call.set_bool(parameter, 0, value)) return false;
        call.invoke(actor);
        return true;
    }

    U::UObject* resident_trap_sphere(U::UObject* actor, const U::TCHAR* name)
    {
        auto* sphere = object(actor, name);
        return reflected::exact(sphere, STR("/Script/Engine.SphereComponent")) && reflected::owner(sphere) == actor
            ? sphere : nullptr;
    }

    void suppress_resident_trap(U::AActor* actor, std::wstring_view path)
    {
        if (path == spinning_class)
        {
            auto* mount = object(actor, STR("RadSource_BP"));
            auto* source = object(mount, STR("ChildActor"));
            auto* radiation = reflected::live(source) && spinning_radiation(source, source->GetClassPrivate())
                ? resident_trap_sphere(source, STR("Sphere")) : nullptr;
            for (auto* sphere : {resident_trap_sphere(actor, STR("Sphere")), radiation})
                if (sphere) resident_trap_bool(sphere, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"),
                    STR("bInGenerateOverlapEvents"), false);
            return;
        }
        resident_trap_bool(actor, STR("/Script/Engine.Actor:SetActorEnableCollision"), STR("bNewActorEnableCollision"), false);
        if (path == observer_class) actor->SetActorTickEnabled(false);
        if (path == gravity_class || path == pyrogeist_class || path == angler_class) actor->SetActorTickEnabled(false);
    }

    void prepare_passive_trap(U::AActor* actor, U::UWorld* world, std::wstring_view path, bool before)
    {
        suppress_resident_trap(actor, path);
        if (!before && path == observer_class) remember_resident_observer(actor, world, false);
        if (!before && path == angler_class) remember_resident_angler(actor, world, false);
        if (!before && path == shadow_class) remember_resident_shadow(actor, world);
        if (before || (path != electrode_class && path != vortex_class)) return;
        scope_trap_view(resident_guest_traps, world);
        if (path == electrode_class && std::ranges::none_of(resident_guest_traps.actors,
            [actor](const TrapVisual& entry) { return entry.actor.Get() == actor; }))
            electrode_presentation(actor, false, true);
        remember_trap_view(resident_guest_traps, actor, world);
    }

    void publish_resident_trap(U::AActor* actor, U::UWorld* world, std::wstring_view path, bool placed)
    {
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        auto* frequency = property<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!role || role->GetPropertyValueInContainer(actor) != 3 || !frequency) return;
        reflected::Call replicate{actor, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
        reflected::Call movement{actor, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
        const bool moving = path != spinning_class || !placed;
        if (!replicate.set_bool(STR("bInReplicates"), 0, true) ||
            !movement.set_bool(STR("bInReplicateMovement"), 0, moving)) return;
        if (frequency->GetPropertyValueInContainer(actor) > 5.f)
            frequency->SetPropertyValueInContainer(actor, 5.f);
        if (reflected::flag(actor, STR("bReplicates")) == false) replicate.invoke(actor);
        if (reflected::flag(actor, STR("bReplicateMovement")) != moving) movement.invoke(actor);
        if (path == vortex_class || path == pyrogeist_class)
            if (auto* sphere = resident_trap_sphere(actor, path == vortex_class ? STR("Sphere_Hit") : STR("Sphere")))
                resident_trap_bool(sphere, STR("/Script/Engine.ActorComponent:SetIsReplicated"), STR("ShouldReplicate"), true);
        reflected::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
        if (reflected::flag(actor, STR("bReplicates")) == true)
        {
            if (path == electrode_class) remember_trap_view(resident_electrodes, actor, world);
            if (path == observer_class) remember_resident_observer(actor, world, true);
            if (path == angler_class) remember_resident_angler(actor, world, true);
        }
    }

    void begin_resident_field(Iteration& call, U::UObject* actor, U::UFunction* function)
    {
        if (!actor || !function || function->GetFName() != spawn_field || guest_session ||
            !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented() ||
            function->GetNumParms() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        const bool host = silverfish::native_host_resume::ordinary_active();
        const bool guest = silverfish::native_guest_join::ordinary_active();
        if (host == guest) return;
        auto* stock_field = reflected::find<U::UClass>(field_class);
        auto* type = reflected::live(actor) ? actor->GetClassPrivate() : nullptr;
        if (!stock_field || !type || function->GetOuterPrivate() != stock_field ||
            !type->IsChildOf(stock_field)) return;
        auto* world = resident_anomaly_world(static_cast<U::AActor*>(actor));
        if (!world || (guest && !guest_network_world(world))) return;
        auto* roster = property<U::FArrayProperty>(actor, STR("Anomalies"));
        auto* entry = roster ? U::CastField<U::FClassProperty>(roster->GetInner()) : nullptr;
        if (!entry) return;
        U::FScriptArrayHelper classes(roster, roster->ContainerPtrToValuePtr<void>(actor));
        if (classes.Num() == 0) return;
        // A guest skips a stock roll only when every configured result can be published.
        for (int index = 0; index < classes.Num(); ++index)
            if (resident_trap_path(U::Cast<U::UClass>(entry->GetObjectPropertyValue(classes.GetRawPtr(index)))).empty()) return;
        if (guest) call.PreventOriginalFunctionCall();
        else if (!resident_field_spawn.call) resident_field_spawn = {&call, world, {}};
    }

    void end_resident_field(Iteration& call)
    {
        if (resident_field_spawn.call != &call) return;
        auto* world = resident_field_spawn.world.Get();
        if (world && !call.OriginalFunctionCallPrevented())
        {
            if (resident_trap_world.Get() != world)
            {
                resident_trap_world = world;
                resident_pending_traps.clear();
                resident_recover_trap = 0;
            }
            for (const auto& actor : resident_field_spawn.children) queue_resident_trap(actor.Get());
        }
        resident_field_spawn = {};
    }

    void observe_resident_trap(U::AActor* actor, bool before)
    {
        if (!actor || guest_session || !U::IsInGameThreadRaw() ||
            (!resident_field_spawn.call && !silverfish::native_guest_join::ordinary_active() &&
             !silverfish::native_host_resume::ordinary_active())) return;
        const auto path = resident_trap_path(actor->GetClassPrivate());
        if (path.empty() || !reflected::live(actor)) return;
        auto* world = resident_anomaly_world(actor);
        if (!world) return;
        const bool placed = actor->HasAnyFlags(U::RF_WasLoaded) && resident_placed_trap(path);
        if (silverfish::native_guest_join::ordinary_active() && guest_network_world(world))
        {
            if (placed || resident_trap_replica(actor)) prepare_passive_trap(actor, world, path, before);
        }
        else if (!before && resident_field_spawn.call && resident_field_spawn.world.Get() == world &&
                 !actor->HasAnyFlags(U::RF_WasLoaded))
            resident_field_spawn.children.emplace_back(actor);
        else if (!before && placed && silverfish::native_host_resume::ordinary_active())
        {
            if (resident_trap_world.Get() != world)
            {
                resident_trap_world = world;
                resident_pending_traps.clear();
                resident_recover_trap = 0;
            }
            queue_resident_trap(actor);
        }
    }

    void maintain_resident_traps(U::UWorld* world, bool host)
    {
        if (!U::IsInGameThreadRaw() || guest_session || !world) return;
        if (host)
        {
            auto* driver = object(world, STR("NetDriver"));
            if (!silverfish::native_host_resume::ordinary_active() || object(driver, STR("World")) != world ||
                !property<U::FObjectProperty>(driver, STR("ServerConnection")) || object(driver, STR("ServerConnection"))) return;
        }
        else if (!silverfish::native_guest_join::ordinary_active() || !guest_network_world(world)) return;
        if (resident_trap_world.Get() != world)
        {
            resident_trap_world = world;
            resident_pending_traps.clear();
            resident_recover_trap = 0;
        }
        // Recover actors whose BeginPlay preceded driver publication or seat admission.
        constexpr std::array recovery{gravity_class, vortex_class, spinning_class, electrode_class,
            starburst_class, burner_class, roaming_teleport_class, pyrogeist_class, angler_class, observer_class, shadow_class};
        if (resident_recover_trap < recovery.size())
        {
            const auto family_path = recovery[resident_recover_trap++];
            if (auto* family = reflected::find<U::UClass>(family_path))
            {
                std::vector<U::AActor*> actors;
                U::UGameplayStatics::GetAllActorsOfClass(world, family, actors);
                for (auto* actor : actors)
                    if (actor && resident_trap_path(actor->GetClassPrivate()) == family_path &&
                        (actor->HasAnyFlags(U::RF_WasLoaded) ||
                            (!host && resident_trap_replica(actor)) ||
                            (host && (family_path == observer_class || family_path == shadow_class) &&
                                resident_field_child(actor)) ||
                            (host && family_path == electrode_class && reflected::flag(actor, STR("bReplicates")) == true &&
                                resident_field_child(actor))))
                        queue_resident_trap(actor);
            }
        }
        const auto now = Clock::now();
        const auto attempts = std::min(resident_pending_traps.size(), std::size_t{12});
        for (std::size_t index = 0; index < attempts; ++index)
        {
            auto pending = resident_pending_traps.front();
            resident_pending_traps.pop_front();
            auto* actor = U::Cast<U::AActor>(pending.actor.Get());
            if (!live_resident_anomaly(actor, world)) continue;
            if (pending.retry > now)
            {
                resident_pending_traps.push_back(std::move(pending));
                continue;
            }
            const auto path = resident_trap_path(actor->GetClassPrivate());
            if (path.empty()) continue;
            // BeginPlay or the admission scan can see the actor before its
            // level becomes visible. Keep the same weak occurrence for reveal.
            if (!silverfish::native_zone::visible_actor_level(actor, world))
            {
                pending.retry = now + std::chrono::milliseconds{250};
                resident_pending_traps.push_back(std::move(pending));
                continue;
            }
            const bool placed = actor->HasAnyFlags(U::RF_WasLoaded) && resident_placed_trap(path);
            if (host && (placed || resident_field_child(actor))) publish_resident_trap(actor, world, path, placed);
            else if (!host && (placed || resident_trap_replica(actor)))
                prepare_passive_trap(actor, world, path, false);
        }
        if (!host) maintain_resident_trap_view(world);
    }
