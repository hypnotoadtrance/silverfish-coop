    struct MobileCanister
    {
        U::FWeakObjectPtr actor, level, mesh, fire, audio;
        std::string id;
        U::FBoolProperty *burning{}, *destroying{};
        char phase{'0'};
        bool changed{}, hidden{}, colliding{};
    };

    struct CanisterView
    {
        U::FWeakObjectPtr world;
        std::vector<MobileCanister> props;
        std::vector<U::FWeakObjectPtr> levels;
        std::vector<std::pair<std::string, char>> desired;
        std::string roster;
        Clock::time_point next_sample{}, next_levels{};
        bool initialized{};
    };

    thread_local CanisterView host_canisters, guest_canisters;
    constexpr std::size_t resident_canister_limit = 256;
    constexpr std::size_t resident_canister_bytes = resident_canister_limit * 99;
    constexpr std::size_t resident_canister_tracking_limit = 4 * resident_canister_limit;

    std::optional<std::size_t> mobile_canister(U::UObject* type)
    {
        if (!type) return {};
        const auto name = type->GetFName();
        for (std::size_t index = 0; index < flame_fields.size(); ++index)
            if (name == canister_names[index] && type->GetPathName() == canister_classes[index])
                return index;
        return {};
    }

    bool placed_canister(U::AActor* actor, U::UWorld* world)
    {
        if (!breakable_object(actor) || !breakable_object(world) || !actor->HasAnyFlags(U::RF_WasLoaded)) return false;
        auto* level = actor->GetLevel();
        return actor->GetOuterPrivate() == level && breakable_level_visible(level, world);
    }

    bool suppress_resident_canister(Iteration& call, U::UObject* actor, U::UFunction* function, const U::FName& name)
    {
        if (name != receive_tick && std::ranges::find(canister_events, name) == canister_events.end()) return false;
        if (!breakable_object(actor) || call.OriginalFunctionCallPrevented() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return false;
        auto* type = actor->GetClassPrivate();
        auto* binding = function->GetOuterPrivate();
        const auto index = mobile_canister(type);
        if (!index || !binding || (name == receive_tick && (*index != 2 || binding != type)) ||
            (binding != type && binding->GetPathName() != physics_prop)) return false;
        auto* placed = static_cast<U::AActor*>(actor);
        auto* world = destructible_world(placed);
        auto* mesh = object(actor, STR("PropMesh"));
        if (!placed_canister(placed, world) || !guest_network_world(world) || !mesh ||
            mesh != object(actor, STR("RootComponent"))) return false;
        call.PreventOriginalFunctionCall();
        return true;
    }

    bool active_canister(const MobileCanister& entry, U::UWorld* world)
    {
        auto* actor = U::Cast<U::AActor>(entry.actor.Get());
        return placed_canister(actor, world) && breakable_alive(actor, entry.destroying) &&
            entry.mesh.Get() && object(actor, STR("RootComponent")) == entry.mesh.Get();
    }

    void track_canister(CanisterView& state, U::AActor* actor, U::UWorld* world)
    {
        const auto index = placed_canister(actor, world) ? mobile_canister(actor->GetClassPrivate()) : std::nullopt;
        if (!index || state.world.Get() != world) return;
        auto* level = actor->GetLevel();
        const bool streamed = level != object(world, STR("PersistentLevel"));
        auto id = RC::to_utf8_string(streamed ? actor->GetPathName() : actor->GetName());
        if (!placed_prop_identity(id) || streamed != id.starts_with('/')) return;
        auto* mesh = owned_fixed_component(actor, STR("PropMesh"), fixed_mesh_component);
        auto* fire = owned_fixed_component(actor, STR("NI_FireSmall"), fixed_fire_type);
        auto* audio = owned_fixed_component(actor, STR("Fire01_Cue"), fixed_audio_type);
        auto* burning = property<U::FBoolProperty>(actor, flame_fields[*index]);
        auto* destroying = property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        if (!mesh || mesh != object(actor, STR("RootComponent")) || !fire || !audio || !burning ||
            !breakable_alive(actor, destroying)) return;
        const auto current = std::ranges::lower_bound(state.props, id, {}, &MobileCanister::id);
        const bool same_identity = current != state.props.end() && current->id == id;
        if (same_identity && active_canister(*current, world)) return;
        MobileCanister entry{actor, level, mesh, fire, audio, std::move(id), burning, destroying};
        if (same_identity)
        {
            entry.changed = current->changed;
            *current = std::move(entry);
        }
        else if (state.props.size() < resident_canister_tracking_limit) state.props.insert(current, std::move(entry));
    }

    void initialize_canisters(CanisterView& state, U::UWorld* world, bool guest)
    {
        if (state.world.Get() != world)
        {
            state = {};
            state.world = world;
        }
        const auto now = Clock::now();
        if (now < state.next_levels) return;
        state.next_levels = now + std::chrono::milliseconds(250);
        auto levels = breakable_levels(world);
        if (!levels || (state.initialized && std::ranges::equal(state.levels, *levels, [](const auto& before, const auto& after) {
                return before.Get() == after.Get();
            }))) return;
        state.levels = std::move(*levels);
        state.initialized = true;
        std::erase_if(state.props, [&](const auto& entry) {
            return !breakable_level_visible(entry.level.Get(), world) && (guest ? !entry.actor.Get() : !entry.changed);
        });
        for (std::size_t index = 0; index < flame_fields.size(); ++index)
        {
            auto* type = reflected::find<U::UClass>(canister_classes[index].data());
            if (!type) continue;
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            for (auto* actor : actors) track_canister(state, actor, world);
        }
    }

    bool update_guest_canister(MobileCanister& entry, U::UWorld* world, char phase)
    {
        if (entry.phase == phase || !active_canister(entry, world)) return true;
        auto* actor = static_cast<U::AActor*>(entry.actor.Get());
        if (phase == '2')
        {
            const auto hidden = reflected::flag(actor, STR("bHidden"));
            if (!hidden) return false;
            entry.hidden = *hidden;
            entry.colliding = actor->GetActorEnableCollision();
        }
        const bool lit = phase == '1';
        if (!fixed_active(entry.fire.Get(), lit, false) || !fixed_active(entry.audio.Get(), lit, true)) return false;
        if (!active_canister(entry, world)) return false;
        if (phase == '2')
        {
            actor->SetActorEnableCollision(false);
            actor->SetActorHiddenInGame(true);
        }
        else if (entry.phase == '2')
        {
            actor->SetActorHiddenInGame(entry.hidden);
            actor->SetActorEnableCollision(entry.colliding);
        }
        entry.phase = phase;
        return true;
    }

    void capture_resident_canister(U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || !breakable_object(actor) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            (!host_canisters.initialized && !guest_canisters.initialized) || !mobile_canister(actor->GetClassPrivate())) return;
        auto* world = destructible_world(actor);
        if (host_canisters.world.Get() == world && resident_listen_world(world))
            track_canister(host_canisters, actor, world);
        else if (guest_canisters.world.Get() == world && guest_network_world(world))
            track_canister(guest_canisters, actor, world);
    }

    void maintain_guest_canisters(U::UWorld* world)
    {
        auto& state = guest_canisters;
        if (state.world.Get() != world || state.desired.empty()) return;
        initialize_canisters(state, world, true);
        const auto now = Clock::now();
        if (now < state.next_sample) return;
        state.next_sample = now + std::chrono::milliseconds(150);
        for (const auto& [id, phase] : state.desired)
            if (const auto entry = std::ranges::lower_bound(state.props, id, {}, &MobileCanister::id);
                entry != state.props.end() && entry->id == id)
                update_guest_canister(*entry, world, phase);
    }

    void clear_resident_canisters()
    {
        auto* world = U::Cast<U::UWorld>(guest_canisters.world.Get());
        for (auto& entry : guest_canisters.props)
            if (entry.phase != '0') update_guest_canister(entry, world, '0');
        guest_canisters = {};
        host_canisters = {};
    }

    const std::string& sample_resident_canisters(U::UWorld* world)
    {
        auto& state = host_canisters;
        initialize_canisters(state, world, false);
        const auto now = Clock::now();
        if (now < state.next_sample) return state.roster;
        state.next_sample = now + std::chrono::milliseconds(150);
        state.roster.clear();
        std::size_t published{};
        for (auto& entry : state.props)
        {
            auto* actor = entry.actor.Get();
            // A room leaving the visible level set is not a destroyed canister.
            if (breakable_level_visible(entry.level.Get(), world))
            {
                entry.phase = !active_canister(entry, world) ? '2' :
                    entry.burning->GetPropertyValueInContainer(actor) ? '1' : '0';
                entry.changed |= entry.phase != '0';
            }
            if (!entry.changed || published == resident_canister_limit ||
                state.roster.size() + entry.id.size() + 3 > resident_canister_bytes) continue;
            if (!state.roster.empty()) state.roster.push_back('|');
            state.roster.append(entry.id).push_back(':');
            state.roster.push_back(entry.phase);
            ++published;
        }
        return state.roster;
    }
