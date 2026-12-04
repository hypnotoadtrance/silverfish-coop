    constexpr auto damage_struct = STR("/Game/Classes/Libraries/Structs/Damage_Struct.Damage_Struct");

    struct PayloadGraph
    {
        U::FFrame* frame{};
        U::FWeakObjectPtr source, world;
    };

    thread_local std::array<PayloadGraph, 8> projectile_payload_graphs;

    struct ProjectilePropSource
    {
        U::FWeakObjectPtr prop, shooter;
    };

    thread_local U::FWeakObjectPtr projectile_prop_world;
    thread_local std::unordered_map<U::UObject*, ProjectilePropSource> projectile_prop_sources;

    constexpr auto projectile_gas_prop = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_GasGren_40mm.Prop_GasGren_40mm_C");
    constexpr auto projectile_flare_prop = STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Flare_40mm.Prop_Flare_40mm_C");
    constexpr auto projectile_gas_cloud = STR("/Game/Classes/Anomalies/PoisonGass_Sphere_BP.PoisonGass_Sphere_BP_C");
    using ProjectilePropPhase = silverfish::native_stock_prop_motion::RuntimeEffectPhase;

    struct ProjectileEffectState
    {
        U::FWeakObjectPtr prop, marker;
        ProjectilePropPhase phase{ProjectilePropPhase::active};
        bool saw_cloud{};
    };

    using ProjectileEffects = std::array<ProjectileEffectState, 32>;
    thread_local ProjectileEffects host_projectile_effects, guest_projectile_effects;
    thread_local U::FWeakObjectPtr guest_projectile_effect_world;
    thread_local Clock::time_point next_host_projectile_effect{}, next_guest_projectile_effect{};

    bool stock_projectile_gas(U::AActor* actor)
    {
        static const U::FName name{STR("Prop_GasGren_40mm_C")};
        auto* cls = actor ? actor->GetClassPrivate() : nullptr;
        return cls && cls->GetFName() == name && cls->GetPathName() == projectile_gas_prop;
    }

    bool stock_projectile_flare(U::AActor* actor)
    {
        static const U::FName name{STR("Prop_Flare_40mm_C")};
        auto* cls = actor ? actor->GetClassPrivate() : nullptr;
        return cls && cls->GetFName() == name && cls->GetPathName() == projectile_flare_prop;
    }

    void track_projectile_effect(ProjectileEffects& states, U::AActor* actor)
    {
        if (std::ranges::any_of(states, [actor](const auto& state) { return state.prop.Get() == actor; })) return;
        const auto free = std::ranges::find_if(states, [](const auto& state) { return !reflected::live(state.prop.Get()); });
        if (free != states.end()) *free = {actor};
    }

    U::UObject* projectile_gas_mount(U::AActor* actor)
    {
        auto* mount = object(actor, STR("PoisonGass_Sphere_BP"));
        return reflected::exact(mount, STR("/Script/Engine.ChildActorComponent")) && mount->GetOuterPrivate() == actor
            ? mount : nullptr;
    }

    bool stop_projectile_presentation(U::AActor* actor, const U::TCHAR* emitter, U::UObject* mount = nullptr)
    {
        auto* jet = object(actor, emitter);
        auto* audio = object(actor, STR("Steam01"));
        if (!reflected::exact(jet, STR("/Script/Niagara.NiagaraComponent")) || jet->GetOuterPrivate() != actor ||
            !reflected::exact(audio, STR("/Script/Engine.AudioComponent")) || audio->GetOuterPrivate() != actor) return false;
        constexpr auto fade_path = STR("/Script/Engine.AudioComponent:FadeOut");
        const auto* fade_function = reflected::find<U::UFunction>(fade_path);
        const auto bytes = fade_function ? fade_function->GetParmsSize() : 0;
        if (bytes != 9 && bytes != 12) return false;
        reflected::Call deactivate{jet, STR("/Script/Engine.ActorComponent:Deactivate"), 0, 0};
        reflected::Call fade{audio, fade_path, 3, static_cast<std::size_t>(bytes)};
        auto* curve = fade.param<U::FEnumProperty>(STR("FadeCurve"), 8, 1);
        if (!deactivate.target || deactivate.target->GetReturnProperty() ||
            !fade.param<U::FFloatProperty>(STR("FadeOutDuration"), 0, 4) ||
            !fade.param<U::FFloatProperty>(STR("FadeVolumeLevel"), 4, 4) || !curve ||
            curve->GetEnum().Get() != reflected::find<U::UEnum>(STR("/Script/Engine.EAudioFaderCurve"))) return false;
        const U::FWeakObjectPtr parent{actor}, effect{jet}, loop{audio};
        if (auto* cloud = mount ? object(mount, STR("ChildActor")) : nullptr; reflected::live(cloud))
        {
            constexpr auto path = STR("/Game/Classes/Anomalies/PoisonGass_Sphere_BP.PoisonGass_Sphere_BP_C:Send_PowerSignal");
            auto* function = reflected::find<U::UFunction>(path);
            if (!reflected::exact(cloud, projectile_gas_cloud) || cloud->GetWorld() != actor->GetWorld() || !function ||
                function->GetOuterPrivate() != cloud->GetClassPrivate() || function->GetNumParms() != 2 ||
                function->GetParmsSize() != 16 || function->GetReturnProperty() ||
                function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static)) return false;
            auto* power = reflected::field<U::FBoolProperty>(function, STR("Powered"));
            auto* source = reflected::field<U::FObjectProperty>(function, STR("Instigator"));
            if (!power || power->GetOffset_Internal() != 0 || !power->HasAnyPropertyFlags(U::CPF_Parm) ||
                !source || source->GetOffset_Internal() != 8 || !source->HasAnyPropertyFlags(U::CPF_Parm) ||
                source->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor"))) return false;
            alignas(8) std::array<std::byte, 16> arguments{};
            power->SetPropertyValueInContainer(arguments.data(), false);
            cloud->ProcessEvent(function, arguments.data());
        }
        if (parent.Get() != actor || effect.Get() != jet || loop.Get() != audio) return false;
        deactivate.invoke(jet);
        fade.copy_at(0, 1.f);
        fade.invoke(audio);
        return true;
    }

    bool retire_projectile_gas_cloud(U::AActor* actor, U::UObject* mount)
    {
        if (!mount) return true;
        reflected::Call destroy{mount, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (!destroy.object(STR("Object"), 0, STR("/Script/CoreUObject.Object"))) return false;
        destroy.copy_at(0, actor);
        destroy.invoke(mount);
        return !projectile_gas_mount(actor) || !reflected::live(object(mount, STR("ChildActor")));
    }

    bool apply_projectile_landing(U::AActor* actor)
    {
        const auto landed = reflected::flag(actor, STR("HitGround"));
        if (landed == true) return true;
        auto* method = actor->GetFunctionByNameInChain(U::FName{STR("HitSurface"), U::FNAME_Find});
        if (!landed || !method || method->GetNumParms() || method->GetParmsSize() || method->GetReturnProperty() ||
            method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static)) return false;
        const U::FWeakObjectPtr identity{actor};
        actor->ProcessEvent(method, nullptr);
        return identity.Get() == actor && reflected::flag(actor, STR("HitGround")) == true;
    }

    U::UObject* projectile_flare_timeline(U::AActor* actor)
    {
        auto* timeline = object(actor, STR("FadeOut"));
        return reflected::exact(timeline, STR("/Script/Engine.TimelineComponent")) &&
            timeline->GetOuterPrivate() == actor ? timeline : nullptr;
    }

    bool flare_is_fading(ProjectilePropPhase phase)
    {
        return phase == ProjectilePropPhase::flare_fading || phase == ProjectilePropPhase::flare_landed_fading;
    }

    bool start_projectile_flare_fade(U::AActor* actor, U::UObject* timeline)
    {
        if (!timeline) return false;
        const auto playing = reflected::read_bool(timeline, STR("/Script/Engine.TimelineComponent:IsPlaying"));
        if (!playing || *playing) return playing == true;
        reflected::Call play{timeline, STR("/Script/Engine.TimelineComponent:PlayFromStart"), 0, 0};
        const U::FWeakObjectPtr track{timeline};
        if (!play.target || play.target->GetReturnProperty() ||
            !stop_projectile_presentation(actor, STR("NI_LighterFlame")) || track.Get() != timeline) return false;
        play.invoke(timeline);
        return true;
    }

    void maintain_projectile_flare(U::UWorld* world, U::UObject* connection, U::AActor* actor,
        ProjectileEffectState& record, bool host)
    {
        namespace props = silverfish::native_stock_prop_motion;
        if (host)
        {
            auto* timeline = projectile_flare_timeline(actor);
            const bool landed = reflected::flag(actor, STR("HitGround")) == true;
            const bool fading = flare_is_fading(record.phase) || (timeline &&
                reflected::read_bool(timeline, STR("/Script/Engine.TimelineComponent:IsPlaying")) == true);
            const auto phase = fading ? (landed ? ProjectilePropPhase::flare_landed_fading : ProjectilePropPhase::flare_fading)
                : (landed ? ProjectilePropPhase::landed : ProjectilePropPhase::active);
            if (phase != record.phase && props::publish_runtime_effect_phase(world, actor, phase)) record.phase = phase;
            return;
        }
        const auto phase = props::guest_runtime_effect_phase(world, connection, actor, record.marker);
        if (!phase || *phase == record.phase) return;
        // Until HitSurface runs, the stock replica applies an extra downward force on every tick.
        if ((*phase == ProjectilePropPhase::landed || *phase == ProjectilePropPhase::flare_landed_fading) &&
            !apply_projectile_landing(actor)) return;
        // BeginPlay starts a fresh countdown on the replica, even if this guest
        // opened the actor channel much later than the host did.
        if (flare_is_fading(*phase) && !flare_is_fading(record.phase) &&
            !start_projectile_flare_fade(actor, projectile_flare_timeline(actor))) return;
        record.phase = *phase;
    }

    void maintain_projectile_effects(U::UWorld* world, bool host)
    {
        namespace props = silverfish::native_stock_prop_motion;
        auto& next = host ? next_host_projectile_effect : next_guest_projectile_effect;
        const auto now = Clock::now();
        if (now < next) return;
        next = now + std::chrono::milliseconds{250};
        auto& records = host ? host_projectile_effects : guest_projectile_effects;
        auto* connection = host ? nullptr : object(object(world, STR("NetDriver")), STR("ServerConnection"));
        if (!host && guest_projectile_effect_world.Get() != world && reflected::live(connection))
        {
            guest_projectile_effect_world = world;
            for (const auto* path : {projectile_gas_prop, projectile_flare_prop})
                if (auto* type = reflected::find<U::UClass>(path))
                {
                    std::vector<U::AActor*> existing;
                    U::UGameplayStatics::GetAllActorsOfClass(world, type, existing);
                    for (auto* actor : existing)
                        if (reflected::live(actor) && actor->GetClassPrivate() == type &&
                            props::runtime_body(world, actor, false))
                            track_projectile_effect(records, actor);
                }
        }
        for (auto& record : records)
        {
            auto* actor = U::Cast<U::AActor>(record.prop.Get());
            if (!actor) continue;
            if (!reflected::live_actor(actor, world))
            {
                record = {};
                continue;
            }
            if (stock_projectile_flare(actor))
            {
                maintain_projectile_flare(world, connection, actor, record, host);
                continue;
            }
            auto* mount = projectile_gas_mount(actor);
            if (host)
            {
                auto* cloud = object(mount, STR("ChildActor"));
                const bool present = reflected::exact(cloud, projectile_gas_cloud);
                if (!present && reflected::live(cloud)) continue;
                const auto active = reflected::flag(cloud, STR("GasActive"));
                if (present && active == true) record.saw_cloud = true;
                if (!record.saw_cloud) continue;
                // The stock power-off stops the emitters immediately. GasActive
                // stays true until the cloud finishes its own shutdown delay.
                const bool stopping = active == false || reflected::flag(cloud, STR("Powered")) == false;
                const auto phase = !present ? ProjectilePropPhase::spent : stopping
                    ? ProjectilePropPhase::stopping : ProjectilePropPhase::active;
                if (phase > record.phase && props::publish_runtime_effect_phase(world, actor, phase))
                    record.phase = phase;
            }
            else if (const auto phase = props::guest_runtime_effect_phase(world, connection, actor, record.marker);
                phase && *phase <= ProjectilePropPhase::spent && *phase > record.phase)
            {
                if (record.phase == ProjectilePropPhase::active && stop_projectile_presentation(actor, STR("NI_PoisonGass_Jet"), mount))
                    record.phase = ProjectilePropPhase::stopping;
                if (record.phase == ProjectilePropPhase::stopping && *phase == ProjectilePropPhase::spent &&
                    retire_projectile_gas_cloud(actor, mount)) record.phase = ProjectilePropPhase::spent;
            }
            if (record.phase == ProjectilePropPhase::spent) record = {};
        }
    }

    void remember_projectile_prop(U::UWorld* world, U::AActor* prop, U::UObject* shooter)
    {
        if (stock_projectile_gas(prop) || stock_projectile_flare(prop)) track_projectile_effect(host_projectile_effects, prop);
        if (!explosion_authority(shooter, world)) return;
        if (projectile_prop_world.Get() != world)
        {
            projectile_prop_sources.clear();
            projectile_prop_world = world;
        }
        constexpr std::size_t limit = 256;
        if (projectile_prop_sources.size() >= limit)
            std::erase_if(projectile_prop_sources, [](const auto& entry) {
                return !entry.second.prop.Get() || !entry.second.shooter.Get();
            });
        if (projectile_prop_sources.size() < limit)
            projectile_prop_sources.insert_or_assign(prop, ProjectilePropSource{prop, shooter});
    }

    U::UObject* resolve_projectile_prop_shooter(U::UWorld* world, U::UObject* source)
    {
        if (!U::IsInGameThreadRaw() || projectile_prop_sources.empty() ||
            projectile_prop_world.Get() != world || !resident_listen_world(world)) return nullptr;
        // A deployed prop can hand damage to a mounted stock child actor.
        // Follow only live, reciprocal ChildActorComponent links.
        for (int depth = 0; depth < 4 && reflected::live(source); ++depth)
        {
            if (const auto found = projectile_prop_sources.find(source); found != projectile_prop_sources.end())
            {
                auto* shooter = found->second.shooter.Get();
                return found->second.prop.Get() == source && explosion_authority(source, world) &&
                    explosion_authority(shooter, world) ? shooter : nullptr;
            }
            auto* parent = property<U::FWeakObjectProperty>(source, STR("ParentComponent"));
            auto* mount = parent ? parent->GetPropertyValueInContainer(source).Get() : nullptr;
            if (!reflected::live(mount) || object(mount, STR("ChildActor")) != source) return nullptr;
            source = mount->GetOuterPrivate();
        }
        return nullptr;
    }

    bool deferred_projectile_child_local(U::FObjectProperty* property, U::UClass* actor_type)
    {
        if (!property || !actor_type || property->GetArrayDim() != 1 ||
            property->HasAnyPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReturnParm)) return false;
        auto* declared = property->GetPropertyClass().Get();
        if (!declared || !declared->IsChildOf(actor_type)) return false;

        constexpr std::wstring_view name = STR("CallFunc_BeginDeferredActorSpawnFromClass_ReturnValue");
        const auto local = property->GetFName().ToString();
        if (local == name) return true;
        if (!local.starts_with(name) || local.size() <= name.size() + 1 || local[name.size()] != '_') return false;
        return std::ranges::all_of(std::wstring_view{local}.substr(name.size() + 1),
            [](auto digit) { return digit >= '0' && digit <= '9'; });
    }

    void begin_projectile_payload(Iteration& call, U::UObject* context, U::FFrame& frame)
    {
        static const U::FName payload_graph{STR("ExecuteUbergraph_BP_ExlposivePayload")};
        auto* function = frame.Node();
        if (!function || !function->HasAnyFunctionFlags(U::FUNC_UbergraphFunction) ||
            !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented() ||
            frame.Object() != context || !frame.Locals() || function->GetNumParms() != 1 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) ||
            (!silverfish::native_guest_join::ordinary_active() && !silverfish::native_host_resume::ordinary_active()))
            return;

        auto* type = U::Cast<U::UClass>(function->GetOuterPrivate());
        if (!type || !reflected::live(context) || !context->IsA(type)) return;
        U::AActor* source{};
        if (function->GetFName() == payload_graph)
        {
            constexpr auto component_path = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/ProjectileComponents/"
                "BP_ExlposivePayload.BP_ExlposivePayload_C");
            if (type->GetPathName() != component_path) return;
            source = U::Cast<U::AActor>(reflected::owner(context));
            if (!reflected::live(source) || !firearm_projectile_type(source->GetClassPrivate())) return;
        }
        else
        {
            // A generated graph can have several deferred spawn results, including
            // numbered locals whose declared class is the spawned Blueprint class.
            if (!firearm_projectile_type(type)) return;
            auto* actor_type = reflected::find<U::UClass>(STR("/Script/Engine.Actor"));
            bool spawns_child = false;
            for (U::TFieldIterator<U::FProperty> member(function); member; ++member)
                if (deferred_projectile_child_local(U::CastField<U::FObjectProperty>(*member), actor_type))
                {
                    spawns_child = true;
                    break;
                }
            if (!spawns_child) return;
            source = static_cast<U::AActor*>(context);
        }
        auto* world = source->GetWorld();
        if (!explosion_authority(source, world) || (!resident_listen_world(world) && !guest_network_world(world))) return;
        if (std::ranges::any_of(projectile_payload_graphs, [&frame](const auto& graph) { return graph.frame == &frame; }))
            return;
        const auto slot = std::ranges::find_if(projectile_payload_graphs, [](const auto& graph) { return !graph.frame; });
        if (slot != projectile_payload_graphs.end()) *slot = {&frame, source, world};
    }

    void end_projectile_payload(U::FFrame& frame)
    {
        auto* function = frame.Node();
        if (!function || !function->HasAnyFunctionFlags(U::FUNC_UbergraphFunction) || !U::IsInGameThreadRaw()) return;
        const auto slot = std::ranges::find_if(projectile_payload_graphs, [&frame](const auto& graph) { return graph.frame == &frame; });
        if (slot != projectile_payload_graphs.end()) *slot = {};
    }

    U::AActor* projectile_child_source(U::AActor* child, U::UWorld* world)
    {
        // A graph can spawn more than one child. Bind the exact deferred actor
        // as it enters BeginPlay, while the spawning graph is still active.
        for (const auto& graph : projectile_payload_graphs)
        {
            if (!graph.frame || graph.world.Get() != world) continue;
            auto* locals = graph.frame->Locals();
            auto* source = U::Cast<U::AActor>(graph.source.Get());
            if (!locals || !explosion_authority(source, world)) continue;
            auto* actor_type = reflected::find<U::UClass>(STR("/Script/Engine.Actor"));
            if (!actor_type) return nullptr;
            for (U::TFieldIterator<U::FProperty> member(graph.frame->Node()); member; ++member)
            {
                auto* spawned = U::CastField<U::FObjectProperty>(*member);
                if (deferred_projectile_child_local(spawned, actor_type) &&
                    child->IsA(spawned->GetPropertyClass().Get()) &&
                    spawned->GetObjectPropertyValue(spawned->ContainerPtrToValuePtr<void>(locals)) == child)
                    return source;
            }
        }
        return nullptr;
    }

    void capture_projectile_prop(U::AActor* actor)
    {
        namespace props = silverfish::native_stock_prop_motion;
        if (!U::IsInGameThreadRaw() || !reflected::live(actor)) return;
        if (silverfish::native_guest_join::ordinary_active() &&
            (stock_projectile_gas(actor) || stock_projectile_flare(actor)) && guest_network_world(actor->GetWorld()))
            if (auto* role = property<U::FByteProperty>(actor, STR("Role")); role && role->GetPropertyValueInContainer(actor) == 1)
                track_projectile_effect(guest_projectile_effects, actor);
        if (std::ranges::none_of(projectile_payload_graphs, [](const auto& graph) { return graph.frame; })) return;
        auto* world = actor->GetWorld();
        if (!props::eligible_loot_body(world, actor)) return;
        auto* source = projectile_child_source(actor, world);
        if (!source) return;
        if (resident_listen_world(world))
        {
            // Publish after the spawning graph has had a chance to set the
            // child's original velocity. Its stock effect and lifetime stay on the actor.
            remember_projectile_prop(world, actor, object(source, STR("Instigator")));
            props::observe_stock_loot_birth(world, actor);
        }
        else if (guest_network_world(world))
            silverfish::native_guest_primary_input::observe_projectile_prop(source, actor);
    }

    U::AActor* projectile_explosion_source(U::AActor* explosion, U::UWorld* world)
    {
        if (auto* source = projectile_child_source(explosion, world)) return source;
        auto* source = single_explosion_source(explosion);
        return projectile_blast_source(explosion, source, world) ? source : nullptr;
    }

    struct ProjectileExplosion
    {
        StockExplosion cue{};
        // The stock Damage_Struct stores eleven consecutive doubles.
        std::array<double, 11> radius{}, maximum{};
        double impulse{}, panic{};
        unsigned flags{};
    };

    struct ProjectileExplosionFields
    {
        U::FStructProperty *radius{}, *maximum{};
        U::FObjectProperty *particle{}, *sound{}, *attenuation{};
        U::FDoubleProperty *scale{}, *volume{}, *impulse{}, *panic{};
        std::array<U::FBoolProperty*, 3> flags{};

        bool bind(U::UClass* type)
        {
            const auto* damage = reflected::find<U::UScriptStruct>(damage_struct);
            radius = reflected::field<U::FStructProperty>(type, STR("Dmg Radius"));
            maximum = reflected::field<U::FStructProperty>(type, STR("Dmg Max"));
            particle = reflected::field<U::FObjectProperty>(type, STR("PFX"));
            sound = reflected::field<U::FObjectProperty>(type, STR("SFX"));
            attenuation = reflected::field<U::FObjectProperty>(type, STR("Attenuation Settings"));
            scale = reflected::field<U::FDoubleProperty>(type, STR("PFX Scale"));
            volume = reflected::field<U::FDoubleProperty>(type, STR("SFX Vol"));
            impulse = reflected::field<U::FDoubleProperty>(type, STR("ImpulseStrength"));
            panic = reflected::field<U::FDoubleProperty>(type, STR("PanicChance"));
            flags = {reflected::field<U::FBoolProperty>(type, STR("Breach Dmg")),
                reflected::field<U::FBoolProperty>(type, STR("IgnoreCover")),
                reflected::field<U::FBoolProperty>(type, STR("Spawn_ScorchMark"))};
            const auto valid_damage = [damage](const auto* field) {
                return damage && field && field->GetSize() == sizeof(ProjectileExplosion::radius) &&
                    field->GetStruct().Get() == damage;
            };
            return valid_damage(radius) && valid_damage(maximum) && particle && sound && attenuation &&
                scale && volume && impulse && panic && std::ranges::all_of(flags, [](auto* flag) { return flag != nullptr; });
        }
    };

    bool valid_projectile_explosion(const ProjectileExplosion& payload)
    {
        const auto bounded_damage = [](double value) { return value >= 0 && value <= 100000; };
        return valid_stock_explosion(payload.cue) && payload.cue.media->kind.starts_with("projectile") &&
            std::ranges::all_of(payload.radius, bounded_damage) && std::ranges::all_of(payload.maximum, bounded_damage) &&
            payload.impulse >= 0 && payload.impulse <= 100000 && payload.panic >= 0 && payload.panic <= 100 && payload.flags <= 7;
    }

    template <std::size_t N>
    bool read_projectile_vector(std::string_view text, std::array<double, N>& values)
    {
        if (text.empty() || text.back() == ',') return false;
        for (auto& value : values)
            if (!parse_drum_number(drum_column(text, ','), value)) return false;
        return text.empty();
    }

    struct ProjectilePropPose
    {
        std::array<double, 3> point{}, rotation{}, scale{}, velocity{}, spin{};
        bool landed{};

        bool valid() const
        {
            const auto bounded = [](const auto& axes, double limit) {
                return std::ranges::all_of(axes, [limit](double value) { return std::abs(value) <= limit; });
            };
            return bounded(point, 1e7) && bounded(rotation, 360) && bounded(velocity, 24000) &&
                bounded(spin, 24000) && std::ranges::all_of(scale, [](double value) { return value >= .05 && value <= 8; });
        }
    };

    std::optional<std::array<double, 3>> projectile_prop_velocity(U::UObject* body, const U::TCHAR* method)
    {
        constexpr auto offset = sizeof(U::FName);
        std::array<double, 3> vector{};
        reflected::Call read{body, method, 2, offset + sizeof(vector)};
        auto* result = read.param<U::FStructProperty>(STR("ReturnValue"), offset, sizeof(vector), true);
        if (!result || result->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type) ||
            !read.param<U::FNameProperty>(STR("BoneName"), 0, offset)) return {};
        read.copy_at(0, U::FName{STR("None"), U::FNAME_Find});
        read.invoke(body);
        std::memcpy(vector.data(), read.data.data() + offset, sizeof(vector));
        return vector;
    }

    std::string read_projectile_prop(U::UWorld* world, U::AActor* actor)
    {
        if (!silverfish::native_stock_prop_motion::eligible_loot_body(world, actor)) return {};
        auto record = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        if (!silverfish::content_paths::item_class(std::string_view{record})) return {};
        auto* mesh = object(actor, STR("PropMesh"));
        if (!mesh || mesh != object(actor, STR("RootComponent"))) return {};
        const U::FWeakObjectPtr source{actor}, body{mesh};
        const auto linear = projectile_prop_velocity(mesh, STR("/Script/Engine.PrimitiveComponent:GetPhysicsLinearVelocity"));
        const auto angular = projectile_prop_velocity(body.Get(), STR("/Script/Engine.PrimitiveComponent:GetPhysicsAngularVelocityInDegrees"));
        if (!linear || !angular || source.Get() != actor || body.Get() != mesh) return {};
        const auto point = actor->K2_GetActorLocation();
        const auto rotation = actor->K2_GetActorRotation();
        const auto scale = actor->GetActorScale3D();
        const ProjectilePropPose pose{{point.X(), point.Y(), point.Z()},
            {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()}, {scale.X(), scale.Y(), scale.Z()},
            *linear, *angular, reflected::flag(actor, STR("HitGround")) == true};
        if (!pose.valid()) return {};
        for (const auto& axes : {pose.point, pose.rotation, pose.scale, pose.velocity, pose.spin})
            std::format_to(std::back_inserter(record), "|{:.4f},{:.4f},{:.4f}", axes[0], axes[1], axes[2]);
        record.append(pose.landed ? "|1" : "|0");
        return record;
    }

    unsigned adopt_projectile_prop(U::UWorld* world, U::AActor* shooter, std::string_view scope, std::string_view row)
    {
        namespace props = silverfish::native_stock_prop_motion;
        const auto path = drum_column(row, '|');
        ProjectilePropPose pose;
        if (!silverfish::content_paths::item_class(path) || !props::can_publish_adopted_loot(world, scope)) return 0;
        for (auto* axes : {&pose.point, &pose.rotation, &pose.scale, &pose.velocity, &pose.spin})
            if (!read_projectile_vector(drum_column(row, '|'), *axes)) return 0;
        if (row != "0" && row != "1") return 0;
        pose.landed = row == "1";
        if (!pose.valid()) return 0;

        const U::FWeakObjectPtr saved_world{world}, saved_shooter{shooter};
        const auto wide = RC::to_wstring(path);
        auto* type = reflected::find<U::UClass>(wide.c_str());
        if (!type) type = U::Cast<U::UClass>(U::FSoftObjectPath{U::FString{wide.c_str()}}.TryLoad());
        constexpr auto base_path = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
        auto* base = reflected::find<U::UClass>(base_path);
        if (!type || !base || type == base || !type->IsChildOf(base) || type->GetPathName() != wide ||
            saved_world.Get() != world || saved_shooter.Get() != shooter || !reflected::live_actor(shooter, world) ||
            !props::can_publish_adopted_loot(world, scope)) return 0;

        const auto& p = pose.point;
        const auto& r = pose.rotation;
        const auto& s = pose.scale;
        const U::FTransform transform{U::FRotator(r[0], r[1], r[2]).Quaternion(),
            U::FVector{p[0], p[1], p[2]}, U::FVector{s[0], s[1], s[2]}};
        auto* actor = silverfish::native_actor_spawn::stock_deferred(world, type, transform,
            [](U::AActor* child, const void* context) {
                auto* pawn = static_cast<const U::FWeakObjectPtr*>(context)->Get();
                auto* instigator = reflected::field<U::FObjectProperty>(child->GetClassPrivate(), STR("Instigator"));
                if (!reflected::live(pawn) || !instigator || !pawn->IsA(instigator->GetPropertyClass().Get())) return false;
                instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(child), pawn);
                child->SetFlags(U::RF_Transient);
                return true;
            }, &saved_shooter);
        if (!actor) return 0;
        const U::FWeakObjectPtr spawned{actor};
        auto* mesh = object(actor, STR("PropMesh"));
        const U::FWeakObjectPtr body{mesh};
        if (props::eligible_loot_body(world, actor) && mesh && mesh == object(actor, STR("RootComponent")) &&
            (!pose.landed || apply_projectile_landing(actor)) && spawned.Get() == actor && body.Get() == mesh)
        {
            silverfish::physics_body::VelocityWriter motion{mesh};
            if (motion.qualified() && motion.apply(pose.velocity, pose.spin) && spawned.Get() == actor &&
                saved_world.Get() == world)
                if (const auto reference = props::publish_runtime_prop(world, actor, scope))
                {
                    remember_projectile_prop(world, actor, saved_shooter.Get());
                    return reference;
                }
        }
        if (spawned.Get() == actor && saved_world.Get() == world && reflected::live_actor(actor, world)) actor->K2_DestroyActor();
        return 0;
    }

    std::optional<ProjectileExplosion> parse_projectile_explosion(std::string_view body)
    {
        if (body.empty() || body.back() == '|') return {};
        ProjectileExplosion payload;
        payload.cue.media = blast_media::find(drum_column(body, '|'));
        std::array<double, 4> presentation;
        if (!read_projectile_vector(drum_column(body, '|'), payload.cue.point) ||
            !read_projectile_vector(drum_column(body, '|'), presentation) ||
            !parse_drum_number(drum_column(body, '|'), payload.flags) ||
            !read_projectile_vector(drum_column(body, '|'), payload.radius) ||
            !read_projectile_vector(body, payload.maximum)) return {};
        payload.cue.scale = presentation[0];
        payload.cue.volume = presentation[1];
        payload.impulse = presentation[2];
        payload.panic = presentation[3];
        return valid_projectile_explosion(payload) ? std::optional{payload} : std::nullopt;
    }

    void capture_guest_projectile_blast(U::AActor* explosion, U::UWorld* world)
    {
        const auto trace = [](const auto* stage) {
            if (opt_in("SILVERFISH_COOP_HEADLESS") && opt_in("SILVERFISH_COOP_NATIVE_STOCK_DOCK_COMBAT_PROOF"))
                RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] Stock projectile blast fixture {}\n"), stage);
        };
        auto* source = projectile_explosion_source(explosion, world);
        if (!source) return trace(STR("source absent"));
        const auto cue = read_projectile_blast(explosion);
        if (!cue) return trace(STR("media unqualified"));

        ProjectileExplosionFields fields;
        if (!fields.bind(explosion->GetClassPrivate())) return trace(STR("fields unqualified"));
        ProjectileExplosion payload{*cue};
        std::memcpy(payload.radius.data(), fields.radius->ContainerPtrToValuePtr<void>(explosion), sizeof(payload.radius));
        std::memcpy(payload.maximum.data(), fields.maximum->ContainerPtrToValuePtr<void>(explosion), sizeof(payload.maximum));
        payload.impulse = fields.impulse->GetPropertyValueInContainer(explosion);
        payload.panic = fields.panic->GetPropertyValueInContainer(explosion);
        for (std::size_t i = 0; i < fields.flags.size(); ++i)
            if (fields.flags[i]->GetPropertyValueInContainer(explosion)) payload.flags |= 1u << i;
        if (!valid_projectile_explosion(payload)) return trace(STR("values unqualified"));

        trace(STR("captured"));
        const auto& point = cue->point;
        auto body = std::format("{}|{:.4f},{:.4f},{:.4f}|{:.4f},{:.4f},{:.4f},{:.4f}|{}",
            cue->media->kind, point[0], point[1], point[2], cue->scale, cue->volume, payload.impulse, payload.panic, payload.flags);
        for (const auto& group : {payload.radius, payload.maximum})
        {
            body.push_back('|');
            for (std::size_t i = 0; i < group.size(); ++i)
            {
                if (i) body.push_back(',');
                std::format_to(std::back_inserter(body), "{:.4f}", group[i]);
            }
        }
        silverfish::native_guest_primary_input::observe_projectile_detonation(source, body);
    }

    U::UObject* mounted_projectile_media(const U::TCHAR* path, const U::TCHAR* type)
    {
        if (auto* loaded = reflected::find(path); reflected::exact(loaded, type)) return loaded;
        auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!reflected::exact(object, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto* registry = static_cast<U::UAssetRegistry*>(object);
        auto record = registry->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
        auto* loaded = record.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(record);
        return reflected::exact(loaded, type) && loaded->GetPathName() == path ? loaded : nullptr;
    }

    std::string_view apply_projectile_explosion(U::UWorld* world, U::AActor* shooter, const ProjectileExplosion& payload)
    {
        const auto& cue = payload.cue;
        const U::FWeakObjectPtr current_world{world}, current_shooter{shooter};
        const U::FWeakObjectPtr particle_ref{mounted_projectile_media(cue.media->particle, drum_particle_type)};
        const U::FWeakObjectPtr sound_ref{mounted_projectile_media(cue.media->sound, cue.media->sound_class)};
        auto* attenuation = mounted_projectile_media(cue.media->falloff, STR("/Script/Engine.SoundAttenuation"));
        // Loading authored assets can run engine callbacks. Recheck the visit
        // before retaining any gameplay pointers or spawning into that world.
        if (current_world.Get() != world || current_shooter.Get() != shooter ||
            !reflected::live_actor(shooter, world) || !resident_listen_world(world))
            return "native_weapon_contact_explosion_shooter";

        auto* type = reflected::find<U::UClass>(explosion_class);
        ProjectileExplosionFields fields;
        auto* instigator = reflected::field<U::FObjectProperty>(type, STR("Instigator"));
        auto* ignored = reflected::field<U::FArrayProperty>(type, STR("Actors to Ignore"));
        auto* ignored_actor = ignored ? U::CastField<U::FObjectProperty>(ignored->GetInner()) : nullptr;
        constexpr auto actor_path = STR("/Script/Engine.Actor");
        auto* actor_type = reflected::find<U::UClass>(actor_path);
        if (!type || !actor_type || !instigator || !shooter->IsA(instigator->GetPropertyClass().Get()) ||
            !ignored_actor || ignored_actor->GetPropertyClass().Get() != actor_type || !fields.bind(type))
            return "native_weapon_contact_explosion_schema";

        auto* particle = particle_ref.Get();
        auto* sound = sound_ref.Get();
        if (!particle || !sound || !attenuation || !particle->IsA(fields.particle->GetPropertyClass().Get()) ||
            !sound->IsA(fields.sound->GetPropertyClass().Get()) || !attenuation->IsA(fields.attenuation->GetPropertyClass().Get()))
            return "native_weapon_contact_explosion_media";

        auto* statics = reflected::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflected::Call spawn{statics, STR("/Script/Engine.GameplayStatics:BeginDeferredActorSpawnFromClass"), 7, 0x90, true};
        reflected::Call finish{statics, STR("/Script/Engine.GameplayStatics:FinishSpawningActor"), 4, 0x80, true};
        auto* actor_class = spawn.param<U::FClassProperty>(STR("ActorClass"), 8, sizeof(void*));
        constexpr auto transform = STR("/Script/CoreUObject.Transform");
        constexpr auto object_path = STR("/Script/CoreUObject.Object");
        if (!actor_class || actor_class->GetMetaClass().Get() != actor_type ||
            !spawn.object(STR("WorldContextObject"), 0, object_path) ||
            !spawn.structure(STR("SpawnTransform"), 0x10, 0x60, transform) ||
            !spawn.param<U::FEnumProperty>(STR("CollisionHandlingOverride"), 0x70, 1) ||
            !spawn.object(STR("Owner"), 0x78, actor_path) ||
            !spawn.param<U::FEnumProperty>(STR("TransformScaleMethod"), 0x80, 1) ||
            !spawn.object(STR("ReturnValue"), 0x88, actor_path, true) ||
            !finish.object(STR("Actor"), 0, actor_path) ||
            !finish.structure(STR("SpawnTransform"), 0x10, 0x60, transform) ||
            !finish.param<U::FEnumProperty>(STR("TransformScaleMethod"), 0x70, 1) ||
            !finish.object(STR("ReturnValue"), 0x78, actor_path, true))
            return "native_weapon_contact_explosion_spawn_schema";

        const auto& point = cue.point;
        U::FTransform_As500Plus pose;
        pose = U::FTransform{U::FQuat(0, 0, 0, 1), U::FVector{point[0], point[1], point[2]}, U::FVector(1, 1, 1)};
        static_assert(sizeof(pose) == 0x60);
        spawn.copy_at(0, shooter);
        spawn.copy_at(8, type);
        spawn.copy_at(0x10, pose);
        spawn.copy_at(0x70, std::uint8_t{1}); // Always spawn at the reported blast point.
        spawn.copy_at(0x80, std::uint8_t{1});
        spawn.invoke(statics);

        auto* actor = U::Cast<U::AActor>(spawn.output(0x88));
        if (!actor) return "native_weapon_contact_explosion_spawn";
        if (!reflected::live_actor(actor, world) || actor->GetClassPrivate() != type ||
            reflected::flag(actor, STR("bReplicates")) != false || !explosion_authority(actor, world))
        {
            if (reflected::live_actor(actor, world)) actor->K2_DestroyActor();
            return "native_weapon_contact_explosion_spawn";
        }

        actor->SetFlags(U::RF_Transient);
        std::memcpy(fields.radius->ContainerPtrToValuePtr<void>(actor), payload.radius.data(), sizeof(payload.radius));
        std::memcpy(fields.maximum->ContainerPtrToValuePtr<void>(actor), payload.maximum.data(), sizeof(payload.maximum));
        fields.particle->SetObjectPropertyValue(fields.particle->ContainerPtrToValuePtr<void>(actor), particle);
        fields.sound->SetObjectPropertyValue(fields.sound->ContainerPtrToValuePtr<void>(actor), sound);
        fields.attenuation->SetObjectPropertyValue(fields.attenuation->ContainerPtrToValuePtr<void>(actor), attenuation);
        fields.scale->SetPropertyValueInContainer(actor, cue.scale);
        fields.volume->SetPropertyValueInContainer(actor, cue.volume);
        fields.impulse->SetPropertyValueInContainer(actor, payload.impulse);
        fields.panic->SetPropertyValueInContainer(actor, payload.panic);
        for (std::size_t i = 0; i < fields.flags.size(); ++i)
            fields.flags[i]->SetPropertyValueInContainer(actor, (payload.flags & (1u << i)) != 0);
        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), shooter);
        // The shooting client already ran this blast locally, including self damage.
        U::FScriptArrayHelper exclusions(ignored, ignored->ContainerPtrToValuePtr<void>(actor));
        ignored_actor->SetObjectPropertyValue(exclusions.GetRawPtr(exclusions.AddValue()), shooter);
        const auto origin = RC::to_utf8_string(shooter->GetFullName());

        finish.copy_at(0, actor);
        finish.copy_at(0x10, pose);
        finish.copy_at(0x70, std::uint8_t{1});
        finish.invoke(statics);
        if (finish.output(0x78) != actor) return "mutation_unverified_projectile_explosion";

        queue_stock_explosion(world, cue, origin);
        return "detonated";
    }

