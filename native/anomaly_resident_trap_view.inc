    constexpr std::size_t resident_electrode_limit = 128;
    constexpr std::size_t resident_electrode_bytes = 24 * 1024;

    struct ElectrodePhase
    {
        std::string identity;
        ComponentLocation position{};
        char mode{};
    };

    struct TrapVisual
    {
        U::FWeakObjectPtr actor;
        std::string placed;
        std::optional<bool> armed;
        bool retired{};
    };

    struct TrapView
    {
        U::FWeakObjectPtr world;
        std::vector<TrapVisual> actors;
        std::vector<ElectrodePhase> phases;
        std::string frame;
        Clock::time_point next_sample{};
    };

    thread_local TrapView resident_electrodes, resident_guest_traps;

    bool resident_trap_replica(U::UObject* actor)
    {
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 1;
    }

    void scope_trap_view(TrapView& view, U::UWorld* world)
    {
        if (view.world.Get() != world) view = {world};
    }

    void remember_trap_view(TrapView& view, U::AActor* actor, U::UWorld* world)
    {
        scope_trap_view(view, world);
        if (std::ranges::any_of(view.actors, [actor](const TrapVisual& entry) { return entry.actor.Get() == actor; })) return;
        if (view.actors.size() >= resident_electrode_limit)
            std::erase_if(view.actors, [](const TrapVisual& entry) { return !entry.actor.Get(); });
        if (view.actors.size() < resident_electrode_limit)
            view.actors.push_back({actor, actor->HasAnyFlags(U::RF_WasLoaded) ?
                RC::to_string(actor->GetPathName()) : std::string{}});
    }

    bool electrode_position(std::string_view text, ComponentLocation& point)
    {
        if (text.empty() || text.back() == ',') return false;
        for (std::size_t index = 0; index < point.size(); ++index)
        {
            const auto axis = drum_column(text, ',');
            const auto decimal = axis.find('.');
            if (decimal == axis.npos || decimal < 1 || decimal > 9 || axis.size() - decimal != 4 ||
                !std::ranges::all_of(axis.substr(0, decimal), [](char c) { return c == '-' || (c >= '0' && c <= '9'); }) ||
                !std::ranges::all_of(axis.substr(decimal + 1), [](char c) { return c >= '0' && c <= '9'; }) ||
                !parse_drum_number(axis, point[index]) || std::abs(point[index]) > 1e7) return false;
        }
        return text.empty();
    }

    std::optional<ElectrodePhase> parse_electrode_phase(std::string_view row)
    {
        if (row.size() < 5 || row[row.size() - 2] != ':' || row.back() < '0' || row.back() > '2') return {};
        ElectrodePhase result{std::string{row.substr(0, row.size() - 2)}, {}, row.back()};
        const auto identity = std::string_view{result.identity}.substr(1);
        if (row.front() == 'p' && silverfish::world_path::level_actor(identity)) return result;
        if (row.front() == 'r' && result.mode != '2' && electrode_position(identity, result.position)) return result;
        return {};
    }

    std::string electrode_identity(U::AActor* actor)
    {
        if (actor->HasAnyFlags(U::RF_WasLoaded))
        {
            const auto path = RC::to_string(actor->GetPathName());
            return silverfish::world_path::level_actor(path) ? "p" + path : std::string{};
        }
        const auto point = actor->K2_GetActorLocation();
        const ComponentLocation position{point.X(), point.Y(), point.Z()};
        if (!std::ranges::all_of(position, [](double axis) { return std::abs(axis) <= 1e7; })) return {};
        char id[64]{};
        const auto length = std::snprintf(id, sizeof(id), "r%.3f,%.3f,%.3f", point.X(), point.Y(), point.Z());
        return length > 0 && length < sizeof(id) ? std::string{id, static_cast<std::size_t>(length)} : std::string{};
    }

    void retain_electrode_phase(std::vector<ElectrodePhase>& retained, std::string id, char mode)
    {
        const auto locate = [&] { return std::ranges::lower_bound(retained, id, {}, &ElectrodePhase::identity); };
        auto prior = locate();
        if (prior != retained.end() && prior->identity == id)
        {
            if (prior->mode != '2') prior->mode = mode;
            return;
        }
        if (retained.size() == resident_electrode_limit)
        {
            // Keep the existing destruction guarantees when many rooms have unloaded.
            if (mode != '2') return;
            const auto replace = std::ranges::find_if(retained, [](const ElectrodePhase& phase) { return phase.mode != '2'; });
            if (replace == retained.end()) return;
            retained.erase(replace);
            prior = locate();
        }
        retained.insert(prior, {std::move(id), {}, mode});
    }

    void record_resident_trap_end(U::AActor* actor, U::EEndPlayReason reason)
    {
        const bool destroyed = reason == U::EEndPlayReason::Destroyed;
        if ((!destroyed && reason != U::EEndPlayReason::RemovedFromWorld) || !U::IsInGameThreadRaw() || guest_session ||
            !silverfish::native_host_resume::ordinary_active() || !reflected::live(actor) ||
            !resident_electrode_family(actor->GetClassPrivate()) ||
            !actor->HasAnyFlags(U::RF_WasLoaded)) return;
        auto& view = resident_electrodes;
        auto* world = resident_anomaly_world(actor);
        // EndPlay can follow removal of the streaming registration. Only reuse
        // the world for this exact occurrence if it was already enrolled there.
        if (!world && std::ranges::any_of(view.actors,
            [actor](const TrapVisual& entry) { return entry.actor.Get() == actor; }))
            world = U::Cast<U::UWorld>(view.world.Get());
        if (!resident_listen_world(world) || !explosion_authority(actor, actor->GetWorld())) return;
        if (!destroyed && actor->GetLevel() == object(world, STR("PersistentLevel"))) return;
        scope_trap_view(view, world);
        auto id = electrode_identity(actor);
        if (id.empty()) return;
        if (destroyed) retain_electrode_phase(view.phases, std::move(id), '2');
        else if (const auto triggered = reflected::flag(actor, STR("Triggered")))
            retain_electrode_phase(view.phases, std::move(id), *triggered ? '0' : '1');
        std::erase_if(view.actors, [actor](const TrapVisual& entry) { return entry.actor.Get() == actor; });
        view.next_sample = {};
    }

    bool resume_electrode_phase(std::vector<ElectrodePhase>& retained, const std::string& id)
    {
        const auto remembered = std::ranges::lower_bound(retained, id, {}, &ElectrodePhase::identity);
        if (remembered == retained.end() || remembered->identity != id) return true;
        if (remembered->mode == '2') return false;
        // The exact reloaded host occurrence can now supply its stock phase.
        retained.erase(remembered);
        return true;
    }

    void append_retained_electrode_phases(std::vector<ElectrodePhase>& snapshot,
        const std::vector<ElectrodePhase>& retained)
    {
        for (const auto& phase : retained)
            if (phase.mode == '2') snapshot.push_back(phase);
        for (const auto& phase : retained)
        {
            if (snapshot.size() >= resident_electrode_limit) break;
            if (phase.mode != '2') snapshot.push_back(phase);
        }
    }

    const std::string& sample_resident_electrodes(U::UWorld* world)
    {
        auto& view = resident_electrodes;
        scope_trap_view(view, world);
        const auto now = Clock::now();
        if (now < view.next_sample) return view.frame;
        view.next_sample = now + std::chrono::milliseconds(125);
        std::erase_if(view.actors, [world](const TrapVisual& row) {
            return !live_resident_anomaly(U::Cast<U::AActor>(row.actor.Get()), world);
        });
        std::vector<ElectrodePhase> snapshot;
        snapshot.reserve(view.actors.size() + view.phases.size());
        for (const auto& row : view.actors)
        {
            auto* actor = static_cast<U::AActor*>(row.actor.Get());
            if (!silverfish::native_zone::visible_actor_level(actor, world)) continue;
            auto id = electrode_identity(actor);
            const auto triggered = reflected::flag(actor, STR("Triggered"));
            if (!id.empty() && triggered && resume_electrode_phase(view.phases, id))
                snapshot.push_back({std::move(id), {}, *triggered ? '0' : '1'});
        }
        append_retained_electrode_phases(snapshot, view.phases);
        std::ranges::sort(snapshot, {}, &ElectrodePhase::identity);
        view.frame.clear();
        for (std::size_t i = 0, published = 0; i < snapshot.size() && published < resident_electrode_limit; ++i)
        {
            const auto& phase = snapshot[i];
            if ((i && phase.identity == snapshot[i - 1].identity) ||
                (i + 1 < snapshot.size() && phase.identity == snapshot[i + 1].identity)) continue;
            if (view.frame.size() + phase.identity.size() + 3 > resident_electrode_bytes) break;
            if (published++) view.frame.push_back('|');
            view.frame.append(phase.identity).push_back(':');
            view.frame.push_back(phase.mode);
        }
        return view.frame;
    }

    bool electrode_presentation(U::AActor* actor, bool arm, bool initial)
    {
        auto* sparks = object(actor, STR("NI_Sparks"));
        auto* loop = object(actor, STR("SparkLoop_Cue"));
        if (!reflected::exact(sparks, STR("/Script/Niagara.NiagaraComponent")) ||
            !reflected::exact(loop, STR("/Script/Engine.AudioComponent")) ||
            reflected::owner(sparks) != actor || reflected::owner(loop) != actor) return false;
        if (!arm && initial)
            return reflected::invoke_empty(sparks, STR("/Script/Engine.ActorComponent:Deactivate")) &&
                reflected::invoke_empty(loop, STR("/Script/Engine.AudioComponent:Stop"));
        constexpr auto fade_in = STR("/Script/Engine.AudioComponent:FadeIn");
        constexpr auto fade_out = STR("/Script/Engine.AudioComponent:FadeOut");
        const auto* function = reflected::find<U::UFunction>(arm ? fade_in : fade_out);
        const std::size_t bytes = function ? function->GetParmsSize() : 0;
        const std::size_t curve_offset = arm ? 12 : 8;
        if (bytes != curve_offset + 1 && bytes != curve_offset + 4) return false;
        reflected::Call fade{loop, arm ? fade_in : fade_out, arm ? 4 : 3, bytes};
        auto* curve = fade.param<U::FEnumProperty>(STR("FadeCurve"), curve_offset, 1);
        if (!curve || curve->GetEnum().Get() != reflected::find<U::UEnum>(STR("/Script/Engine.EAudioFaderCurve")) ||
            !fade.param<U::FFloatProperty>(arm ? STR("FadeInDuration") : STR("FadeOutDuration"), 0, sizeof(float)) ||
            !fade.param<U::FFloatProperty>(STR("FadeVolumeLevel"), 4, sizeof(float)) ||
            (arm && !fade.param<U::FFloatProperty>(STR("StartTime"), 8, sizeof(float)))) return false;
        fade.copy_at(0, arm ? .5f : .2f);
        fade.copy_at(4, arm ? 1.f : 0.f);
        reflected::Call activate{sparks, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
        if (arm)
        {
            if (!activate.set_bool(STR("bReset"), 0, false)) return false;
            activate.invoke(sparks);
        }
        else if (!reflected::invoke_empty(sparks, STR("/Script/Engine.ActorComponent:Deactivate"))) return false;
        fade.invoke(loop);
        return true;
    }

    TrapVisual* find_passive_electrode(U::UClass* family, const ElectrodePhase& phase)
    {
        TrapVisual* match{};
        for (auto& entry : resident_guest_traps.actors)
        {
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            auto* type = actor ? actor->GetClassPrivate() : nullptr;
            // Trap view entries have already passed the stock family check.
            if (!type || !type->IsChildOf(family) || actor->GetActorEnableCollision()) continue;
            const bool placed = actor->HasAnyFlags(U::RF_WasLoaded);
            if (placed != (phase.identity.front() == 'p')) continue;
            if (placed)
            {
                if (entry.placed != std::string_view{phase.identity}.substr(1)) continue;
            }
            else
            {
                const auto position = actor->K2_GetActorLocation();
                if (!close_explosion_point({position.X(), position.Y(), position.Z()}, phase.position)) continue;
            }
            if (match) return nullptr;
            match = &entry;
        }
        return match;
    }

    void maintain_resident_trap_view(U::UWorld* world)
    {
        auto& view = resident_guest_traps;
        scope_trap_view(view, world);
        const auto now = Clock::now();
        if (now < view.next_sample) return;
        view.next_sample = now + std::chrono::milliseconds(125);
        std::erase_if(view.actors, [world](const TrapVisual& entry) {
            return !live_resident_anomaly(U::Cast<U::AActor>(entry.actor.Get()), world);
        });
        if (view.phases.empty()) return;
        auto* family = reflected::find<U::UClass>(electrode_class);
        if (!family) return;
        for (const auto& phase : view.phases)
        {
            auto* entry = find_passive_electrode(family, phase);
            if (!entry) continue;
            auto* actor = static_cast<U::AActor*>(entry->actor.Get());
            if (entry->retired || !silverfish::native_zone::visible_actor_level(actor, world)) continue;
            if (phase.mode == '2')
            {
                reflected::Call hide{actor, STR("/Script/Engine.Actor:SetActorHiddenInGame"), 1, 1};
                if (!hide.set_bool(STR("bNewHidden"), 0, true)) continue;
                electrode_presentation(actor, false, true);
                hide.invoke(actor);
                entry->retired = true;
            }
            else if (const bool armed = phase.mode == '1'; entry->armed != armed &&
                electrode_presentation(actor, armed, !entry->armed))
                entry->armed = armed;
        }
    }

    void animate_resident_vortex(U::UWorld* world, const ComponentLocation& center)
    {
        if (resident_guest_traps.world.Get() != world) return;
        U::UObject* timeline{};
        for (const auto& entry : resident_guest_traps.actors)
        {
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            if (!live_resident_anomaly(actor, world) || !silverfish::native_zone::visible_actor_level(actor, world) ||
                !resident_vortex_family(actor->GetClassPrivate()) ||
                actor->GetActorEnableCollision())
                continue;
            const auto point = owned_component_point(actor, STR("Sphere1"));
            auto* anim = object(actor, STR("Anim"));
            if (!point || !close_explosion_point(*point, center) ||
                !reflected::exact(anim, STR("/Script/Engine.TimelineComponent")) || reflected::owner(anim) != actor) continue;
            if (timeline) return;
            timeline = anim;
        }
        if (timeline) reflected::invoke_empty(timeline, STR("/Script/Engine.TimelineComponent:PlayFromStart"));
    }
