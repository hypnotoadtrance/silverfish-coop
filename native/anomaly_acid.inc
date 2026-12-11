    struct AcidPose
    {
        std::array<double, 3> position, rotation, scale;
        std::optional<double> size;
        bool operator==(const AcidPose&) const = default;
    };

    struct AcidState
    {
        std::string id;
        char phase{};
        std::optional<AcidPose> pose;
    };

    struct AcidActor
    {
        std::string id;
        U::FWeakObjectPtr actor;
        std::optional<AcidPose> pose;
        bool retired{}, hidden{}, collision{}, playing{};
        bool awaiting_extinguished{};
        U::FWeakObjectPtr level;
        char streamed_phase{};
    };

    struct AcidView
    {
        U::FWeakObjectPtr world;
        std::vector<AcidActor> placed, spawned;
        std::vector<U::FWeakObjectPtr> levels;
        std::unordered_map<std::string, char> streamed_desired;
        Clock::time_point next_sample{}, next_levels{}, next_projection{};
        bool initialized{}, overflow{};
        std::string roster;
    };

    thread_local AcidView resident_host_acid, resident_guest_acid;
    thread_local U::FWeakObjectPtr spawning_acid;

    bool resident_listen_world(U::UWorld* world)
    {
        auto* driver = object(world, STR("NetDriver"));
        return silverfish::native_host_resume::ordinary_active() && driver && property<U::FObjectProperty>(driver, STR("ServerConnection")) &&
            object(driver, STR("World")) == world && !object(driver, STR("ServerConnection"));
    }

    U::AActor* acid_actor(const U::FWeakObjectPtr& entry, U::UWorld* world)
    {
        auto* actor = U::Cast<U::AActor>(entry.Get());
        return breakable_object(actor) && stock_acid_pool(actor) == world &&
            breakable_alive(actor, property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"))) ? actor : nullptr;
    }

    U::UObject* acid_sizzle(U::AActor* actor)
    {
        auto* audio = object(actor, STR("Sizzle_SFX"));
        return breakable_object(audio) && audio->GetOuterPrivate() == actor &&
            audio->GetClassPrivate()->GetPathName() == STR("/Script/Engine.AudioComponent") ? audio : nullptr;
    }

    bool quiet_acid(U::AActor* actor)
    {
        auto* audio = acid_sizzle(actor);
        if (!audio) return false;
        auto* playing = stock_getter<U::FBoolProperty>(audio->GetClassPrivate(), STR("IsPlaying"),
                                                      STR("/Script/Engine.AudioComponent"), 1);
        auto* stop = audio->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("Stop"), U::FNAME_Find});
        bool prior{};
        if (playing) audio->ProcessEvent(playing, &prior);
        if (stop && stop->GetOuterPrivate() == audio->GetClassPrivate() &&
            stop->HasAnyFunctionFlags(U::FUNC_Native) && stop->GetNumParms() == 0 && stop->GetParmsSize() == 0)
            audio->ProcessEvent(stop, nullptr);
        return prior;
    }

    void restore_acid(AcidActor& entry, U::UWorld* world)
    {
        if (!entry.retired) return;
        auto* actor = acid_actor(entry.actor, world);
        if (!actor) return;
        actor->SetActorHiddenInGame(entry.hidden);
        actor->SetActorEnableCollision(entry.collision);
        entry.retired = false;
        auto* audio = entry.playing ? acid_sizzle(actor) : nullptr;
        auto* play = audio ? audio->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("Play"), U::FNAME_Find}) : nullptr;
        auto* start = property<U::FFloatProperty>(play, STR("StartTime"));
        if (start && play->GetOuterPrivate() == audio->GetClassPrivate() && play->HasAnyFunctionFlags(U::FUNC_Native) &&
            play->GetNumParms() == 1 && play->GetParmsSize() == sizeof(float) && start->GetOffset_Internal() == 0 &&
            start->HasAnyPropertyFlags(U::CPF_Parm) && !start->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm))
        {
            float at = 0;
            audio->ProcessEvent(play, &at);
        }
    }

    bool conceal_acid(U::AActor* actor)
    {
        auto* hidden = property<U::FBoolProperty>(actor, STR("bHidden"));
        if (!hidden) return false;
        actor->SetActorEnableCollision(false);
        actor->SetActorHiddenInGame(true);
        return hidden->GetPropertyValueInContainer(actor) && !actor->GetActorEnableCollision();
    }

    bool retire_acid(AcidActor& entry, U::AActor* actor)
    {
        if (entry.retired) return true;
        auto* hidden = property<U::FBoolProperty>(actor, STR("bHidden"));
        if (!hidden) return false;
        entry.hidden = hidden->GetPropertyValueInContainer(actor);
        entry.collision = actor->GetActorEnableCollision();
        entry.playing = quiet_acid(actor);
        entry.retired = true;
        return conceal_acid(actor);
    }

    void release_resident_acid()
    {
        auto& view = resident_guest_acid;
        if (auto* world = U::Cast<U::UWorld>(view.world.Get()))
        {
            for (auto& entry : view.placed) restore_acid(entry, world);
            for (const auto& entry : view.spawned)
                if (auto* actor = acid_actor(entry.actor, world)) actor->K2_DestroyActor();
        }
        view = {};
    }

    void track_resident_acid(AcidView& view, U::AActor* actor, U::UWorld* world, bool guest)
    {
        if (view.world.Get() != world)
        {
            if (guest) release_resident_acid();
            else view = {};
            view.world = world;
        }
        const auto placed = actor->HasAnyFlags(U::RF_WasLoaded);
        if (guest && !placed)
        {
            if (spawning_acid.Get() == actor ||
                std::ranges::any_of(view.spawned, [actor](const AcidActor& row) { return row.actor.Get() == actor; }))
                return;
            quiet_acid(actor);
            conceal_acid(actor);
            return;
        }
        auto& actors = placed ? view.placed : view.spawned;
        std::erase_if(actors, [guest](const AcidActor& row) {
            auto* tracked = row.actor.Get();
            return !breakable_alive(tracked, property<U::FBoolProperty>(tracked, STR("bActorIsBeingDestroyed"))) &&
                (guest || !row.streamed_phase);
        });
        if (std::ranges::any_of(actors, [actor](const AcidActor& row) { return row.actor.Get() == actor; })) return;
        auto* level = actor->GetLevel();
        const bool streamed = placed && level != object(world, STR("PersistentLevel"));
        auto id = streamed ? RC::to_utf8_string(actor->GetPathName()) :
            (placed ? std::string{} : "spawned_") + RC::to_utf8_string(actor->GetFName().ToString());
        if (streamed)
        {
            if (id.size() > 382 || !id.starts_with('/') || !placed_prop_identity(id)) return;
            // Keep the first wire colon as the phase separator for sparse snapshots.
            id[id.find(':')] = '@';
        }
        else if (!placed_prop_name(id) || id.starts_with("spawned_") == placed) return;
        auto previous = std::ranges::find(actors, id, &AcidActor::id);
        if (previous != actors.end())
        {
            if (acid_actor(previous->actor, world)) return;
            const char confirmed = previous->streamed_phase;
            *previous = AcidActor{std::move(id), actor};
            previous->level = level;
            previous->streamed_phase = guest ? 0 : confirmed;
        }
        else
        {
            const auto limit = placed ? placed_acid_limit : dynamic_acid_limit;
            if (actors.size() == limit)
            {
                const auto unloaded = std::ranges::find_if(actors, [&](const AcidActor& row) {
                    return !guest && row.streamed_phase && !breakable_level_visible(row.level.Get(), world);
                });
                if (unloaded == actors.end())
                {
                    view.overflow = true;
                    return;
                }
                actors.erase(unloaded);
            }
            auto& entry = actors.emplace_back(AcidActor{std::move(id), actor});
            entry.level = level;
        }
        remember_acid_pool(actor, world);
    }

    void capture_resident_acid(Iteration& call, U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || !actor || call.OriginalFunctionCallPrevented() || !actor->GetClassPrivate() ||
            actor->GetClassPrivate()->GetFName() != acid_pool_name) return;
        auto* world = stock_acid_pool(actor);
        if (!world || !breakable_alive(actor, property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed")))) return;
        if (silverfish::native_guest_join::ordinary_active() && guest_network_world(world))
            track_resident_acid(resident_guest_acid, actor, world, true);
        else if (resident_listen_world(world))
            track_resident_acid(resident_host_acid, actor, world, false);
    }

    void acid_census(AcidView& view, U::UWorld* world, bool guest)
    {
        if (view.world.Get() != world)
        {
            if (guest) release_resident_acid();
            else view = {};
            view.world = world;
        }
        const auto now = Clock::now();
        if (now < view.next_levels) return;
        view.next_levels = now + std::chrono::milliseconds{250};
        auto levels = breakable_levels(world);
        if (!levels || (view.initialized && !view.overflow &&
            std::ranges::equal(view.levels, *levels, [](const auto& before, const auto& after) {
                return before.Get() == after.Get();
            }))) return;
        auto* type = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, acid_pool_class);
        if (!type) return;
        view.levels = std::move(*levels);
        view.initialized = true;
        view.overflow = false;
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
        for (auto* actor : actors)
            if (breakable_alive(actor, property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"))) &&
                stock_acid_pool(actor) == world) track_resident_acid(view, actor, world, guest);
    }

    bool acid_pose_valid(const AcidPose& pose)
    {
        const auto within = [](const auto& row, double low, double high) {
            return std::ranges::all_of(row, [=](double value) { return std::isfinite(value) && value >= low && value <= high; });
        };
        return within(pose.position, -1e7, 1e7) && within(pose.rotation, -360., 360.) && within(pose.scale, .001, 100.) &&
            (!pose.size || (std::isfinite(*pose.size) && *pose.size >= .001 && *pose.size <= 4.));
    }

    std::optional<AcidPose> read_acid_pose(U::AActor* actor)
    {
        auto* size = property<U::FDoubleProperty>(actor, STR("SizeScaler"));
        auto* root = object(actor, STR("RootComponent"));
        if (!size || !breakable_object(root)) return {};
        const auto position = actor->K2_GetActorLocation();
        const auto rotation = actor->K2_GetActorRotation();
        const auto scale = actor->GetActorScale3D();
        const AcidPose pose{{position.X(), position.Y(), position.Z()}, {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()},
            {scale.X(), scale.Y(), scale.Z()}, size->GetPropertyValueInContainer(actor)};
        return acid_pose_valid(pose) ? std::optional{pose} : std::nullopt;
    }

    bool read_acid_roster(std::string_view raw, std::vector<AcidState>& result)
    {
        if (raw == "-") return true;
        if (raw.empty() || raw.size() > 28 * 1024) return false;
        while (!raw.empty())
        {
            const auto end = raw.find('|');
            const auto row = raw.substr(0, end);
            const bool streamed = row.starts_with('/');
            const auto colon = row.find(':');
            if (colon == row.npos || colon + 1 >= row.size() ||
                result.size() == placed_acid_limit) return false;
            const auto id = row.substr(0, colon);
            const auto phase = row[colon + 1];
            if ((!result.empty() && result.back().id >= id) ||
                (phase != 'a' && phase != 'f' && phase != 'e' && !(streamed && phase == 'r'))) return false;
            if (streamed)
            {
                const auto separator = id.find('@');
                if (row.size() > 384 || separator == id.npos) return false;
                auto path = std::string{id};
                path[separator] = ':';
                if (!placed_prop_identity(path)) return false;
            }
            else if (!placed_prop_name(id)) return false;
            AcidState state{std::string{id}, phase};
            if (id.starts_with("spawned_"))
            {
                if (colon + 3 >= row.size() || row[colon + 2] != ':') return false;
                auto values = row.substr(colon + 3);
                std::array<double, 10> numbers{};
                bool has_size = false;
                for (std::size_t index = 0; index < numbers.size(); ++index)
                {
                    const auto part_end = values.find_first_of(",:");
                    const auto part = values.substr(0, part_end);
                    const auto [after, status] = std::from_chars(part.data(), part.data() + part.size(), numbers[index],
                                                                 std::chars_format::fixed);
                    if (status != std::errc{} || after != part.data() + part.size()) return false;
                    if (index == 8 || index == 9)
                    {
                        if (part_end == values.npos) { has_size = index == 9; break; }
                        if (index == 9 || values[part_end] != ':') return false;
                    }
                    else if (part_end == values.npos || values[part_end] != (index % 3 == 2 ? ':' : ','))
                        return false;
                    values.remove_prefix(part_end + 1);
                }
                state.pose = AcidPose{{numbers[0], numbers[1], numbers[2]}, {numbers[3], numbers[4], numbers[5]},
                    {numbers[6], numbers[7], numbers[8]}, has_size ? std::optional{numbers[9]} : std::nullopt};
                if (!acid_pose_valid(*state.pose)) return false;
            }
            else if (colon + 2 != row.size()) return false;
            result.push_back(std::move(state));
            if (end == raw.npos) break;
            raw.remove_prefix(end + 1);
            if (raw.empty()) return false;
        }
        return true;
    }

    bool set_acid_burn_timer(U::AActor* actor)
    {
        if (auto* duration = property<U::FDoubleProperty>(actor, STR("BurnTime")))
        {
            duration->SetPropertyValueInContainer(actor, 0.);
            return duration->GetPropertyValueInContainer(actor) == 0.;
        }
        if (auto* duration = property<U::FFloatProperty>(actor, STR("BurnTime")))
        {
            duration->SetPropertyValueInContainer(actor, 0.f);
            return duration->GetPropertyValueInContainer(actor) == 0.f;
        }
        if (auto* duration = property<U::FIntProperty>(actor, STR("BurnTime")))
        {
            duration->SetPropertyValueInContainer(actor, 0);
            return duration->GetPropertyValueInContainer(actor) == 0;
        }
        return false;
    }

    U::AActor* spawn_resident_acid(U::UWorld* world, const AcidPose& pose)
    {
        auto* type = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, acid_pool_class);
        if (!type)
        {
            (void)U::FSoftObjectPath{U::FString{acid_pool_class}}.TryLoad();
            type = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr, acid_pool_class);
        }
        const auto& [x, y, z] = pose.position;
        const auto& [pitch, yaw, roll] = pose.rotation;
        const auto& [sx, sy, sz] = pose.scale;
        const U::FTransform transform{U::FRotator(pitch, yaw, roll).Quaternion(), U::FVector(x, y, z), U::FVector(sx, sy, sz)};
        struct Reset
        {
            ~Reset() { spawning_acid.Reset(); }
        } reset;
        auto* actor = silverfish::native_actor_spawn::stock_deferred(world, type, transform,
            [](U::AActor* pending, const void* data) {
                const auto& state = *static_cast<const AcidPose*>(data);
                if (!set_acid_burn_timer(pending)) return false;
                auto* size = property<U::FDoubleProperty>(pending, STR("SizeScaler"));
                if (state.size)
                {
                    if (!size) return false;
                    size->SetPropertyValueInContainer(pending, *state.size);
                    if (size->GetPropertyValueInContainer(pending) != *state.size) return false;
                }
                spawning_acid = pending;
                pending->SetFlags(U::RF_Transient);
                pending->SetActorEnableCollision(false);
                return true;
            }, &pose);
        if (!actor) return nullptr;
        auto* dot = object(actor, STR("DotVolume"));
        auto* active = property<U::FBoolProperty>(dot, STR("DotActive"));
        if (stock_acid_pool(actor) != world || !guest_network_world(world) ||
            !active || active->GetPropertyValueInContainer(dot))
        {
            actor->K2_DestroyActor();
            return nullptr;
        }
        actor->SetActorEnableCollision(false);
        actor->SetActorScale3D(U::FVector(sx, sy, sz));
        return actor;
    }

    bool advance_acid(U::AActor* actor, U::UWorld* world, char phase)
    {
        if (phase == 'a') return true;
        const U::FWeakObjectPtr binding{actor};
        remember_acid_pool(actor, world);
        if (acid_reader.world.Get() != world || !acid_reader.destroying) return false;
        const auto current = acid_sample_phase(acid_reader, actor);
        if (current == 'e' || (current == 'f' && phase == 'f')) return true;
        if (current != 'a' && current != 'f') return false;
        if (!apply_acid_phase(actor, phase)) return false;
        if (!acid_actor(binding, world)) return true;
        const auto after = acid_sample_phase(acid_reader, actor);
        return after == phase || after == 'e';
    }

    void project_streamed_acid(AcidView& view, U::UWorld* world)
    {
        const auto now = Clock::now();
        if (view.streamed_desired.empty() || now < view.next_projection) return;
        view.next_projection = now + std::chrono::milliseconds{100};
        for (auto& entry : view.placed)
        {
            if (!entry.id.starts_with('/')) continue;
            const auto desired = view.streamed_desired.find(entry.id);
            if (desired == view.streamed_desired.end() || desired->second == entry.streamed_phase) continue;
            auto* actor = acid_actor(entry.actor, world);
            if (!actor) continue;
            const auto phase = desired->second;
            if (phase == 'r')
            {
                if (retire_acid(entry, actor)) entry.streamed_phase = phase;
                continue;
            }
            restore_acid(entry, world);
            if (acid_actor(entry.actor, world) == actor && advance_acid(actor, world, phase))
                entry.streamed_phase = phase;
        }
    }
