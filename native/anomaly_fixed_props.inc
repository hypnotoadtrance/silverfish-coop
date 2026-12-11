    namespace reflected = silverfish::weather_reflection;
    constexpr auto fixed_wreck = STR("/Game/Assets/StaticMeshes/Mesh_Misc/SM_FuelTank_Exploaded.SM_FuelTank_Exploaded");
    constexpr auto fixed_mesh_type = STR("/Script/Engine.StaticMesh");
    constexpr auto fixed_mesh_component = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto fixed_audio_type = STR("/Script/Engine.AudioComponent");
    constexpr auto fixed_fire_type = STR("/Script/Niagara.NiagaraComponent");
    constexpr std::size_t fixed_roster_limit = 256, fixed_roster_bytes = 28 * 1024;
    constexpr std::size_t fixed_tracking_limit = 4 * fixed_roster_limit;

    struct FixedState
    {
        bool destroyed{};
        char fire{'-'};
        bool operator==(const FixedState&) const = default;
    };

    struct FixedEntry
    {
        U::FWeakObjectPtr actor, mesh, intact, wreck, hum, fire, fire_audio;
        std::string id;
        U::FBoolProperty *destroyed{}, *burning{}, *destroying{};
        U::FNumericProperty* health{};
        bool standing{}, resume_hum{};
        std::optional<FixedState> applied;
    };

    struct FixedView
    {
        U::FWeakObjectPtr world;
        std::vector<FixedEntry> actors;
        std::vector<U::FWeakObjectPtr> levels;
        std::unordered_map<std::string, FixedState> desired;
        std::string rows;
        std::size_t sample_cursor{};
        Clock::time_point next_sample{}, next_levels{};
        bool initialized{};
    };

    thread_local FixedView host_fixed, guest_fixed;

    bool placed_prop_identity(std::string_view id)
    {
        if (id.size() <= 96 && breakable_token(id)) return true;
        const auto dot = id.rfind('.');
        return id.size() <= 384 && dot != id.npos && breakable_level_id(id.substr(0, dot)) &&
            id.size() - dot - 1 <= 96 && breakable_token(id.substr(dot + 1), true);
    }

    bool qualifying_fixed(U::UObject* object_actor, U::UWorld* world)
    {
        if (!breakable_object(object_actor) || !breakable_object(world) || !object_actor->HasAnyFlags(U::RF_WasLoaded))
            return false;
        auto* type = object_actor->GetClassPrivate();
        if (!type || !fixed_prop_class(type)) return false;
        auto* actor = static_cast<U::AActor*>(object_actor);
        auto* level = actor->GetLevel();
        return actor->GetOuterPrivate() == level && breakable_level_visible(level, world) &&
            breakable_alive(actor, property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed")));
    }

    bool suppress_resident_fixed(Iteration& call, U::UObject* actor, U::UFunction* function, const U::FName& name)
    {
        static const U::FName base_prop_name{STR("PhysicsProp_Master_BP_C"), U::FNAME_Add};
        auto* binding = function->GetOuterPrivate();
        if (!binding) return false;
        const auto binding_name = binding->GetFName();
        if (binding_name != fixed_prop_name && binding_name != standing_tank_name && binding_name != base_prop_name)
            return false;
        if (call.OriginalFunctionCallPrevented() || !breakable_object(actor)) return false;
        auto* type = actor->GetClassPrivate();
        if (!type) return false;
        const bool fixed_graph = binding_name == fixed_prop_name &&
            std::ranges::find(fixed_prop_events, name) != fixed_prop_events.end() && binding->GetPathName() == fixed_prop &&
            type->IsChildOf(static_cast<U::UClass*>(binding));
        const auto* tank = !fixed_graph ? standing_tank_family(type) : nullptr;
        const bool tank_graph = tank && (name == receive_tick || std::ranges::find(canister_events, name) != canister_events.end()) &&
            (binding == tank || (name != receive_tick && binding->GetPathName() == physics_prop)) &&
            actor->GetFunctionByNameInChain(name) == function;
        if (!fixed_graph && !tank_graph) return false;
        if (tank_graph)
        {
            auto* mesh = object(actor, STR("PropMesh"));
            if (!reflected::exact(mesh, fixed_mesh_component) || mesh->GetOuterPrivate() != actor ||
                mesh != object(actor, STR("RootComponent"))) return false;
        }
        auto* world = destructible_world(static_cast<U::AActor*>(actor));
        if (!guest_network_world(world) || !qualifying_fixed(actor, world)) return false;
        call.PreventOriginalFunctionCall();
        return true;
    }

    U::UObject* owned_fixed_component(U::UObject* actor, const U::TCHAR* key, const U::TCHAR* type)
    {
        auto* candidate = object(actor, key);
        return reflected::exact(candidate, type) && candidate->GetOuterPrivate() == actor ? candidate : nullptr;
    }

    U::UObject* fixed_mesh(U::UObject* mesh)
    {
        auto* asset = object(mesh, STR("StaticMesh"));
        return reflected::exact(asset, fixed_mesh_type) ? asset : nullptr;
    }

    U::UObject* fixed_stock_intact(U::UObject* actor)
    {
        auto* pool = property<U::FArrayProperty>(actor, STR("MeshPool"));
        auto* item = pool ? U::CastField<U::FObjectProperty>(pool->GetInner()) : nullptr;
        if (!item || item->GetPropertyClass().Get() != reflected::find<U::UClass>(fixed_mesh_type)) return nullptr;
        U::FScriptArrayHelper assets(pool, pool->ContainerPtrToValuePtr<void>(actor));
        if (assets.Num() < 1 || assets.Num() > 64) return nullptr;
        auto* asset = item->GetObjectPropertyValue(assets.GetRawPtr(0));
        return reflected::exact(asset, fixed_mesh_type) ? asset : nullptr;
    }

    void track_fixed(FixedView& view, U::AActor* actor, U::UWorld* world, bool guest)
    {
        if (view.world.Get() != world)
        {
            view = {};
            view.world = world;
        }
        if (std::ranges::any_of(view.actors, [actor](const auto& entry) {
            return entry.actor.Get() == actor;
        })) return;
        const bool streamed = actor->GetLevel() != object(world, STR("PersistentLevel"));
        auto id = RC::to_utf8_string(streamed ? actor->GetPathName() : actor->GetName());
        if (!placed_prop_identity(id) || streamed != id.starts_with('/')) return;
        const bool standing = standing_tank_family(actor->GetClassPrivate()) != nullptr;
        auto* mesh = owned_fixed_component(actor, standing ? STR("PropMesh") : STR("StaticMesh"), fixed_mesh_component);
        auto* destroyed = property<U::FBoolProperty>(actor, STR("Destroyed"));
        auto* health = property<U::FNumericProperty>(actor, STR("Health"));
        if (!mesh || mesh != object(actor, STR("RootComponent")) || !destroyed || !health ||
            (!health->IsFloatingPoint() && !health->IsInteger())) return;
        auto* current = fixed_mesh(mesh);
        auto* wreck = standing ? reflected::find(fixed_wreck) : object(actor, STR("DestroyedMesh"));
        if (!current || (!standing && !reflected::exact(wreck, fixed_mesh_type))) return;
        auto* intact = !destroyed->GetPropertyValueInContainer(actor) && current != wreck ? current :
            standing ? fixed_stock_intact(actor) : nullptr;
        auto* burning = standing ? property<U::FBoolProperty>(actor, STR("Burning_0")) : nullptr;
        auto* fire = burning ? owned_fixed_component(actor, STR("NI_FireSmall"), fixed_fire_type) : nullptr;
        auto* fire_audio = burning ? owned_fixed_component(actor, STR("Fire01_Cue"), fixed_audio_type) : nullptr;
        auto* hum = guest && !standing ? owned_fixed_component(actor, STR("Audio"), fixed_audio_type) : nullptr;
        std::erase_if(view.actors, [&](const auto& entry) { return entry.id == id; });
        if (view.actors.size() >= fixed_tracking_limit) return;
        view.actors.push_back({actor, mesh, intact, wreck, hum, fire, fire_audio, std::move(id), destroyed, burning,
            property<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed")), health, standing,
            reflected::read_bool(hum, STR("/Script/Engine.AudioComponent:IsPlaying")) == true, {}});
    }

    void capture_resident_fixed(U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || !breakable_object(actor) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            (!host_fixed.initialized && !guest_fixed.initialized)) return;
        auto* world = destructible_world(actor);
        if (!world) return;
        if (guest_fixed.world.Get() == world && silverfish::native_guest_join::ordinary_active() && guest_network_world(world) &&
            qualifying_fixed(actor, world))
            track_fixed(guest_fixed, actor, world, true);
        else if (host_fixed.world.Get() == world && resident_listen_world(world) && qualifying_fixed(actor, world))
            track_fixed(host_fixed, actor, world, false);
    }

    void initialize_fixed(FixedView& view, U::UWorld* world, bool guest)
    {
        if (view.world.Get() != world)
        {
            view = {};
            view.world = world;
        }
        const auto now = Clock::now();
        if (now < view.next_levels) return;
        view.next_levels = now + std::chrono::milliseconds(250);
        auto levels = breakable_levels(world);
        if (!levels) return;
        if (view.initialized && std::ranges::equal(view.levels, *levels, [](const auto& before, const auto& after) {
            return before.Get() == after.Get();
        })) return;
        view.levels = std::move(*levels);
        view.initialized = true;
        std::erase_if(view.actors, [&](const auto& entry) {
            return !qualifying_fixed(entry.actor.Get(), world);
        });
        for (const auto* path : {fixed_prop, standing_tank_class})
        {
            auto* type = reflected::find<U::UClass>(path);
            if (!type) continue;
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            for (auto* actor : actors)
                if (qualifying_fixed(actor, world)) track_fixed(view, actor, world, guest);
        }
    }

    U::UObject* fixed_wreck_asset()
    {
        if (auto* asset = reflected::find(fixed_wreck); reflected::exact(asset, fixed_mesh_type)) return asset;
        auto* manager = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!reflected::exact(manager, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto record = static_cast<U::UAssetRegistry*>(manager)->GetAssetByObjectPath(U::FName{fixed_wreck, U::FNAME_Add});
        auto* asset = record.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(record);
        return reflected::exact(asset, fixed_mesh_type) && asset->GetPathName() == fixed_wreck ? asset : nullptr;
    }

    bool fit_fixed_mesh(U::UObject* mesh, U::UObject* asset)
    {
        if (fixed_mesh(mesh) == asset) return true;
        reflected::Call change{mesh, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
        if (!change.object(STR("NewMesh"), 0, fixed_mesh_type) ||
            !change.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true)) return false;
        change.copy_at(0, asset);
        change.invoke(mesh);
        return fixed_mesh(mesh) == asset;
    }

    bool fixed_active(U::UObject* component, bool playing, bool audio)
    {
        if (!breakable_object(component)) return false;
        const auto state = reflected::read_bool(component, audio ? STR("/Script/Engine.AudioComponent:IsPlaying")
            : STR("/Script/Engine.ActorComponent:IsActive"));
        if (!state) return false;
        if (*state == playing) return true;
        if (playing)
        {
            reflected::Call activate{component, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
            if (!activate.set_bool(STR("bReset"), 0, false)) return false;
            activate.invoke(component);
            return true;
        }
        return reflected::invoke_empty(component, audio ? STR("/Script/Engine.AudioComponent:Stop")
            : STR("/Script/Engine.ActorComponent:Deactivate"));
    }

    bool update_fixed(FixedEntry& entry, U::UWorld* world, bool destroyed, char fire)
    {
        auto* actor = entry.actor.Get();
        auto* mesh = entry.mesh.Get();
        if (!breakable_alive(actor, entry.destroying) || !mesh || object(actor, STR("RootComponent")) != mesh) return true;
        auto* target = destroyed ? entry.wreck.Get() : entry.intact.Get();
        if (destroyed && !target && entry.standing)
        {
            target = fixed_wreck_asset();
            entry.wreck = target;
        }
        if (!reflected::exact(target, fixed_mesh_type) || !fit_fixed_mesh(mesh, target) ||
            entry.actor.Get() != actor || !qualifying_fixed(actor, world)) return false;
        const bool changed = entry.destroyed->GetPropertyValueInContainer(actor) != destroyed;
        entry.destroyed->SetPropertyValueInContainer(actor, destroyed);
        if (auto* hum = entry.hum.Get(); changed && hum && (destroyed || entry.resume_hum))
            fixed_active(hum, !destroyed, true);
        if (entry.burning && (fire != '-' || destroyed))
        {
            const bool lit = !destroyed && fire == '1';
            entry.burning->SetPropertyValueInContainer(actor, lit);
            return fixed_active(entry.fire.Get(), lit, false) && fixed_active(entry.fire_audio.Get(), lit, true);
        }
        return true;
    }

    bool refresh_fixed_guest(FixedView& view, U::UWorld* world)
    {
        initialize_fixed(view, world, true);
        bool accepted = true;
        for (auto& entry : view.actors)
        {
            const auto state = view.desired.find(entry.id);
            if (state == view.desired.end() || entry.applied == state->second ||
                !qualifying_fixed(entry.actor.Get(), world)) continue;
            if (update_fixed(entry, world, state->second.destroyed, state->second.fire)) entry.applied = state->second;
            else accepted = false;
        }
        return accepted;
    }
