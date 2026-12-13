    namespace blast_media = silverfish::stock_explosion_cue;
    constexpr auto explosion_class = STR("/Game/Classes/Actors/ExplosionActor_BP.ExplosionActor_BP_C");
    constexpr auto grenade_projectile_class =
        STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/GrenadeProjectile_Master_BP.GrenadeProjectile_Master_BP_C");
    constexpr auto game_effects_class = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C");
    constexpr std::size_t stock_explosion_limit = 12;

    enum class ExplosionSource { grenade, placed_mine, propane, standing_tank, fixed_library };

    struct ExplosionCall
    {
        const Iteration* call{};
        U::FWeakObjectPtr source, world;
        const blast_media::Media* expected{};
        std::optional<StockExplosion> blast;
        ExplosionSource kind{};
    };

    thread_local std::array<ExplosionCall, 8> explosion_calls;

    struct PublishedExplosion
    {
        U::FWeakObjectPtr world;
        std::uint32_t serial{};
        Clock::time_point expires;
        std::string row;
    };

    struct StockExplosionReceipt
    {
        std::uint32_t serial{};
        unsigned effects{};
        bool complete{};
    };

    struct StockExplosionPlayback
    {
        U::FWeakObjectPtr world, pawn;
        std::string visit;
        std::array<StockExplosionReceipt, stock_explosion_limit * 4> played{};
        std::size_t next{};
    };

    thread_local std::array<PublishedExplosion, stock_explosion_limit> stock_explosions;
    thread_local std::uint32_t stock_explosion_serial{};
    thread_local StockExplosionPlayback guest_stock_explosion;

    bool explosion_authority(U::UObject* actor, U::UWorld* world)
    {
        auto* source = U::Cast<U::AActor>(actor);
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        // A detonation can queue stock destruction before its spawned effect begins play.
        return world && reflected::live(source) && source->GetWorld() == world &&
            role && role->GetPropertyValueInContainer(actor) == 3;
    }

    bool resident_anomaly_authority(U::AActor* actor, U::UWorld* world)
    {
        return silverfish::native_zone::loaded_actor_level(actor, world) &&
            explosion_authority(actor, actor->GetWorld());
    }

    bool close_explosion_point(const std::array<double, 3>& a, const std::array<double, 3>& b)
    {
        return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]) < 3;
    }

    std::optional<std::array<double, 3>> component_point(U::UObject* component)
    {
        std::array<double, 3> point{};
        reflected::Call location{component, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(point)};
        const auto* result = location.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(point), true);
        if (!result || result->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type)) return {};
        location.invoke(component);
        std::memcpy(point.data(), location.data.data(), sizeof(point));
        return point;
    }

    std::optional<std::array<double, 3>> owned_component_point(U::AActor* actor, const U::TCHAR* field)
    {
        auto* component = object(actor, field);
        return reflected::owner(component) == actor ? component_point(component) : std::nullopt;
    }

    std::optional<std::array<double, 3>> drum_blast_center(U::AActor* source)
    {
        auto* body = owned_fixed_component(source, STR("PropMesh"), fixed_mesh_component);
        if (!body || body != object(source, STR("RootComponent"))) return {};
        constexpr auto point_offset = sizeof(U::FName);
        std::array<double, 3> point{};
        reflected::Call center{body, STR("/Script/Engine.PrimitiveComponent:GetCenterOfMass"), 2,
            point_offset + sizeof(point)};
        if (!center.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName)) ||
            !center.structure(STR("ReturnValue"), point_offset, sizeof(point), drum_vector_type)) return {};
        center.copy_at(0, U::FName{STR("None"), U::FNAME_Find});
        center.invoke(body);
        std::memcpy(point.data(), center.data.data() + point_offset, sizeof(point));
        return point;
    }

    bool valid_grenade_media(const blast_media::GrenadeMedia& media)
    {
        const auto path = [](std::string_view value) {
            return value == "-" || (!value.starts_with("/Script/") && silverfish::content_paths::asset(value));
        };
        return (media.particle != "-" || media.sound != "-") &&
            (media.sound == "-" ? media.sound_type == "-" && media.falloff == "-" :
                blast_media::grenade_sound_class(media.sound_type) != nullptr) &&
            path(media.particle) && path(media.sound) && path(media.falloff);
    }

    bool valid_stock_explosion(const StockExplosion& cue)
    {
        if (!cue.media || (cue.media->kind == "glassthread") != cue.glass.has_value() ||
            (cue.media == &blast_media::authored_grenade) != cue.grenade.has_value() ||
            !(cue.scale > 0 && cue.scale <= 10 && cue.volume >= 0 && cue.volume <= 10) ||
            !std::ranges::all_of(cue.point, [](double axis) { return std::abs(axis) <= 1e7; })) return false;
        if (cue.grenade) return valid_grenade_media(*cue.grenade);
        if (cue.media->kind == "charge" || cue.media->prop_break) return cue.scale == 1 && cue.volume == 1;
        if (cue.media->kind == "wandering") return cue.scale == 1 && cue.volume == .6;
        if (cue.media->kind.starts_with("observer")) return cue.scale == 2;
        if (!cue.glass) return true;
        const auto& shape = *cue.glass;
        return cue.scale == 1 && cue.volume == 1 && shape.length > 0 && shape.length <= 4096 &&
            std::ranges::all_of(shape.rotation, [](double angle) { return std::abs(angle) <= 360; }) &&
            std::ranges::all_of(shape.break_point, [](double axis) { return std::abs(axis) <= 1e7; }) &&
            std::hypot(shape.break_point[0] - cue.point[0], shape.break_point[1] - cue.point[1],
                shape.break_point[2] - cue.point[2]) <= shape.length + 2;
    }

    bool matching_explosion_media(const blast_media::Media& media, U::UObject* particle, U::UObject* sound,
        U::UObject* attenuation)
    {
        return reflected::exact(particle, drum_particle_type) && particle->GetPathName() == media.particle &&
            reflected::exact(sound, media.sound_class) && sound->GetPathName() == media.sound &&
            reflected::exact(attenuation, STR("/Script/Engine.SoundAttenuation")) &&
            attenuation->GetPathName() == media.falloff;
    }

    std::optional<StockExplosion> read_explosion_values(U::AActor* actor, const blast_media::Media* media,
        std::optional<blast_media::GrenadeMedia> grenade = {})
    {
        auto* authored_scale = property<U::FDoubleProperty>(actor, STR("PFX Scale"));
        auto* authored_volume = property<U::FDoubleProperty>(actor, STR("SFX Vol"));
        if (!authored_scale || !authored_volume) return {};
        const auto position = actor->K2_GetActorLocation();
        StockExplosion result{{position.X(), position.Y(), position.Z()},
            authored_scale->GetPropertyValueInContainer(actor), authored_volume->GetPropertyValueInContainer(actor),
            media, {}, std::move(grenade)};
        return valid_stock_explosion(result) ? std::optional{result} : std::nullopt;
    }

    std::optional<StockExplosion> read_explosion(U::AActor* actor, const blast_media::Media* media)
    {
        if (!media || !matching_explosion_media(*media, object(actor, STR("PFX")), object(actor, STR("SFX")),
            object(actor, STR("Attenuation Settings")))) return {};
        return read_explosion_values(actor, media);
    }

    bool capture_fuel_drum_blast(U::AActor* actor, U::UWorld* world)
    {
        auto* impulse = property<U::FDoubleProperty>(actor, STR("ImpulseStrength"));
        if (!impulse || impulse->GetPropertyValueInContainer(actor) != 800) return false;
        const auto blast = read_explosion(actor, blast_media::find("fueldrum"));
        if (!blast) return false;
        DrumBreak* source{};
        for (auto& candidate : drum_breaks)
        {
            auto* origin = U::Cast<U::AActor>(candidate.source.Get());
            if (!candidate.call || candidate.blast || !origin || candidate.world.Get() != world ||
                origin->GetWorld() != world) continue;
            const auto center = drum_blast_center(origin);
            if (!center || !close_explosion_point(*center, blast->point)) continue;
            if (source) return false;
            source = &candidate;
        }
        if (source) source->blast = blast;
        return source != nullptr;
    }

    bool ignored_stock_source(U::AActor* explosion, U::AActor* source)
    {
        auto* ignored = property<U::FArrayProperty>(explosion, STR("Actors to Ignore"));
        auto* element = ignored ? U::CastField<U::FObjectProperty>(ignored->GetInner()) : nullptr;
        if (!element || element->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor")))
            return false;
        U::FScriptArrayHelper sources(ignored, ignored->ContainerPtrToValuePtr<void>(explosion));
        if (sources.Num() < 1 || sources.Num() > 8) return false;
        for (int i = 0; i < sources.Num(); ++i)
            if (element->GetObjectPropertyValue(sources.GetRawPtr(i)) == source) return true;
        return false;
    }

    bool detonated_explosion_source(U::AActor* explosion, U::AActor* source, U::UWorld* world,
        const std::array<double, 3>& location)
    {
        if (!ignored_stock_source(explosion, source)) return false;
        auto* instigator = object(source, STR("Instigator"));
        auto* blast_instigator = object(explosion, STR("Instigator"));
        if ((instigator && !explosion_authority(instigator, world)) ||
            (blast_instigator && !explosion_authority(blast_instigator, world)) ||
            (instigator && blast_instigator && instigator != blast_instigator)) return false;
        const auto point = source->K2_GetActorLocation();
        return close_explosion_point({point.X(), point.Y(), point.Z()}, location);
    }

    bool firearm_projectile_type(U::UClass* type)
    {
        constexpr auto projectile_class = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/"
            "Wep_Projectile_Master_BP.Wep_Projectile_Master_BP_C");
        static const U::FName base_name{STR("Wep_Projectile_Master_BP_C")};
        for (auto* parent = type; parent; parent = parent->GetSuperClass())
            if (parent->GetFName() == base_name) return parent->GetPathName() == projectile_class;
        return false;
    }

    bool projectile_blast_source(U::AActor* explosion, U::AActor* source, U::UWorld* world)
    {
        return explosion_authority(source, world) && !source->HasAnyFlags(U::RF_WasLoaded) &&
            firearm_projectile_type(source->GetClassPrivate()) &&
            object(source, STR("Instigator")) == object(explosion, STR("Instigator"));
    }

    std::optional<StockExplosion> read_projectile_blast(U::AActor* explosion)
    {

        // Match the actor's authored cue. Its impact can be offset from the
        // projectile's current root, including on directly scripted rounds.
        auto* particle = object(explosion, STR("PFX"));
        auto* sound = object(explosion, STR("SFX"));
        auto* attenuation = object(explosion, STR("Attenuation Settings"));
        const auto media = std::ranges::find_if(blast_media::projectile_profiles, [&](const auto& profile) {
            return matching_explosion_media(profile, particle, sound, attenuation);
        });
        return media != blast_media::projectile_profiles.end() ? read_explosion(explosion, &*media) : std::nullopt;
    }

    std::optional<StockExplosion> read_grenade_blast(U::AActor* explosion)
    {
        for (const auto kind : {"pipebomb", "flashbang", "grenadehe", "powerbox"})
            if (auto blast = read_explosion(explosion, blast_media::find(kind))) return blast;
        if (auto blast = read_projectile_blast(explosion)) return blast;

        const auto path = [](U::UObject* asset, const U::TCHAR* expected) {
            if (!asset) return std::string{"-"};
            return reflected::exact(asset, expected) ? RC::to_utf8_string(asset->GetPathName()) : std::string{};
        };
        auto* sound = object(explosion, STR("SFX"));
        auto* falloff = object(explosion, STR("Attenuation Settings"));
        const auto* sound_type = !sound ? "-" : reflected::exact(sound, blast_media::meta_sound) ? "meta" :
            reflected::exact(sound, blast_media::sound_cue) ? "cue" :
            reflected::exact(sound, blast_media::sound_wave) ? "wave" : nullptr;
        if (!sound_type) return {};
        return read_explosion_values(explosion, &blast_media::authored_grenade, blast_media::GrenadeMedia{
            path(object(explosion, STR("PFX")), drum_particle_type),
            sound ? RC::to_utf8_string(sound->GetPathName()) : "-", sound_type,
            path(sound ? falloff : nullptr, STR("/Script/Engine.SoundAttenuation"))});
    }

    U::AActor* single_explosion_source(U::AActor* explosion)
    {
        auto* ignored = property<U::FArrayProperty>(explosion, STR("Actors to Ignore"));
        auto* entry = ignored ? U::CastField<U::FObjectProperty>(ignored->GetInner()) : nullptr;
        if (!entry || entry->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor"))) return nullptr;
        U::FScriptArrayHelper sources(ignored, ignored->ContainerPtrToValuePtr<void>(explosion));
        return sources.Num() == 1 ? U::Cast<U::AActor>(entry->GetObjectPropertyValue(sources.GetRawPtr(0))) : nullptr;
    }

#include "anomaly_projectile_explosion.inc"

    bool capture_resident_sourced_blast(U::AActor* explosion, U::UWorld* world)
    {
        if (projectile_explosion_source(explosion, world))
            if (const auto blast = read_projectile_blast(explosion))
            {
                queue_stock_explosion(world, *blast);
                return true;
            }
        auto* source = single_explosion_source(explosion);
        if (!resident_anomaly_authority(source, world)) return false;
        if (!source->HasAnyFlags(U::RF_WasLoaded) && reflected::flag(source, STR("bReplicates")) != true) return false;
        auto* type = source->GetClassPrivate();
        const auto vortex = resident_vortex_family(type) != nullptr;
        const auto* media = vortex ? blast_media::find("vortex") :
            resident_starburst_family(type) ? blast_media::find("blast") :
            resident_electrode_family(type) ? blast_media::find("electrode") : nullptr;
        if (!media) return false;
        const auto blast = read_explosion(explosion, media);
        const auto center = owned_component_point(source, vortex ? STR("Sphere1") : STR("Sphere"));
        if (!blast || !center || !close_explosion_point(*center, blast->point)) return false;
        queue_stock_explosion(world, *blast);
        return true;
    }

    bool capture_resident_observer_blast(U::AActor* blast, U::UWorld* world)
    {
        const auto& offering = observer_offering;
        auto* locals = offering.frame ? offering.frame->Locals() : nullptr;
        auto* source = U::Cast<U::AActor>(offering.source.Get());
        if (!locals || !offering.blast || offering.world.Get() != world || !actual_observer(source) ||
            !explosion_authority(source, world) ||
            offering.blast->GetObjectPropertyValue(offering.blast->ContainerPtrToValuePtr<void>(locals)) != blast ||
            !ignored_stock_source(blast, source)) return false;
        constexpr std::array colors{"observersparks", "observerred", "observergreen",
            "observerblue", "observerpurple", "observergold"};
        auto* index = property<U::FIntProperty>(source, STR("ResultIndex"));
        const auto result = index ? index->GetPropertyValueInContainer(source) : -1;
        if (result < 0 || static_cast<std::size_t>(result) >= colors.size()) return false;
        const auto effect = read_explosion(blast, blast_media::find(colors[result]));
        if (!effect) return false;
        queue_stock_explosion(world, *effect);
        return true;
    }

    void capture_stock_explosion(Iteration& call, U::AActor* actor)
    {
        if (!actor || !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
        auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != drum_explosion_name || !reflected::exact(actor, explosion_class)) return;
        auto* world = actor->GetWorld();
        if (!explosion_authority(actor, world)) return;
        if (silverfish::native_guest_join::ordinary_active() && guest_network_world(world))
        {
            capture_guest_projectile_blast(actor, world);
            return;
        }
        if (guest_session || !resident_listen_world(world)) return;
        if (capture_resident_observer_blast(actor, world)) return;
        if (capture_resident_sourced_blast(actor, world)) return;
        ExplosionCall* source{};
        std::optional<StockExplosion> blast;
        for (auto& candidate : explosion_calls)
        {
            auto* origin = U::Cast<U::AActor>(candidate.source.Get());
            if (!candidate.call || candidate.blast || !origin || candidate.world.Get() != world) continue;
            const bool placed_mine = candidate.kind == ExplosionSource::placed_mine;
            const bool scoped_placement = placed_mine || candidate.kind == ExplosionSource::standing_tank;
            if (!explosion_authority(origin, scoped_placement ? origin->GetWorld() : world) ||
                (scoped_placement && destructible_world(origin) != world)) continue;
            auto sampled = candidate.kind == ExplosionSource::grenade
                ? read_grenade_blast(actor) : read_explosion(actor, candidate.expected);
            if (!sampled) continue;
            if (candidate.kind == ExplosionSource::grenade || placed_mine)
            {
                if (!detonated_explosion_source(actor, origin, world, sampled->point)) continue;
            }
            else
            {
                const auto center = candidate.kind == ExplosionSource::standing_tank
                    ? owned_component_point(origin, STR("Arrow")) : drum_blast_center(origin);
                if (!center || !close_explosion_point(*center, sampled->point)) continue;
            }
            if (source) return;
            source = &candidate;
            blast = *sampled;
        }
        if (source) source->blast = blast;
        else if (!capture_fuel_drum_blast(actor, world))
        {
            // A moving prop may already be destroyed or its physics centre may
            // differ from the effect location. The stock canister has a distinct
            // particle/sound pair. Relay that exact host effect at its own point,
            // without replaying damage or inferring a blast from a despawn.
            if (auto cue = read_explosion(actor, blast_media::find("canister")))
                queue_stock_explosion(world, *cue);
        }
    }

    void remember_explosion_call(Iteration& call, U::AActor* source, U::UWorld* world,
        const blast_media::Media* media, ExplosionSource kind, std::optional<StockExplosion> blast = {})
    {
        if (std::ranges::any_of(explosion_calls, [source](const auto& pending) { return pending.source.Get() == source; }))
            return;
        const auto slot = std::ranges::find_if(explosion_calls, [](const auto& pending) { return !pending.call; });
        if (slot != explosion_calls.end()) *slot = {&call, source, world, media, blast, kind};
    }

    void begin_explosion_actor(Iteration& call, U::UObject* actor, U::UFunction* function, void* arguments)
    {
        if (!function) return;
        const auto name = function->GetFName();
        const auto graph = std::ranges::find(explosion_prop_graphs, name);
        const bool mine_graph = name == stock_mine_graph;
        if ((name != stock_detonate && name != prop_broken && !mine_graph && graph == explosion_prop_graphs.end()) ||
            !U::IsInGameThreadRaw() || guest_session || call.OriginalFunctionCallPrevented() ||
            !breakable_object(actor) || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            function->GetReturnProperty()) return;
        auto* type = actor->GetClassPrivate();
        const auto owner = function->GetOuterPrivate();
        if (!type || !owner || actor->GetFunctionByNameInChain(name) != function) return;
        const blast_media::Media* media{};
        ExplosionSource kind{};
        if (mine_graph)
        {
            // Detonate returns at the fuse delay. The stock latent continuation spawns the blast.
            constexpr std::int32_t mine_blast_entry = 0xA6;
            auto* entry = reflected::field<U::FIntProperty>(function, STR("EntryPoint"));
            if (owner != type || !placed_landmine_class(type) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
                reflected::flag(actor, STR("bReplicates")) != false || !arguments ||
                function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(mine_blast_entry) ||
                !entry || entry->GetOffset_Internal() != 0 || !entry->HasAnyPropertyFlags(U::CPF_Parm) ||
                entry->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ||
                entry->GetPropertyValueInContainer(arguments) != mine_blast_entry) return;
            media = blast_media::find("blast");
            kind = ExplosionSource::placed_mine;
        }
        else if (name == stock_detonate)
        {
            if (function->GetNumParms() || function->GetParmsSize() ||
                actor->HasAnyFlags(U::RF_WasLoaded) || function->HasAnyFunctionFlags(U::FUNC_Static)) return;
            auto* base = reflected::find<U::UClass>(grenade_projectile_class);
            auto* declaring_class = U::Cast<U::UClass>(owner);
            // A mounted variant can inherit Detonate from another cooked grenade.
            // Bind the exact graph and sample the stock media its explosion uses.
            if (!base || !declaring_class || type == base || !declaring_class->IsChildOf(base) ||
                !type->IsChildOf(declaring_class)) return;
            kind = ExplosionSource::grenade;
        }
        else
        {
            const auto* tank = standing_tank_family(type);
            if (owner != (tank ? tank : type) || !actor->HasAnyFlags(U::RF_WasLoaded)) return;
            const auto expected_graph = graph != explosion_prop_graphs.end()
                ? std::optional{static_cast<std::size_t>(graph - explosion_prop_graphs.begin())} : std::nullopt;
            if (expected_graph)
            {
                auto* entry = reflected::field<U::FIntProperty>(function, STR("EntryPoint"));
                if (function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(std::int32_t) || !entry ||
                    entry->GetOffset_Internal() != 0 || !entry->HasAnyPropertyFlags(U::CPF_Parm)) return;
                // The authored fuse can resume in the same graph after PropBroken has returned.
                // The graph is evidence only when it actually produces the qualified child.
            }
            if (const auto canister = mobile_canister(type); canister && *canister < 2)
            {
                if (expected_graph && *expected_graph != *canister) return;
                media = blast_media::find("canister");
                kind = ExplosionSource::propane;
            }
            else if (tank)
            {
                if (expected_graph && *expected_graph != 2) return;
                media = blast_media::find("fixedtank");
                kind = ExplosionSource::standing_tank;
            }
            else return;
        }
        auto* source = static_cast<U::AActor*>(actor);
        auto* actor_world = source->GetWorld();
        const bool standing = kind == ExplosionSource::standing_tank;
        auto* world = kind == ExplosionSource::placed_mine || standing ? destructible_world(source) : actor_world;
        if (!resident_listen_world(world) || !explosion_authority(source, actor_world) ||
            (kind == ExplosionSource::propane && !placed_canister(source, world)) ||
            (standing && source->GetOuterPrivate() != source->GetLevel())) return;
        remember_explosion_call(call, source, world, media, kind);
    }

    template <typename T>
    T* explosion_input(U::UFunction* function, const U::TCHAR* name, int offset)
    {
        auto* field = reflected::field<T>(function, name);
        return field && field->GetOffset_Internal() == offset && field->HasAnyPropertyFlags(U::CPF_Parm) &&
            !field->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ? field : nullptr;
    }

    void begin_fixed_explosion(Iteration& call, U::UObject* receiver, U::UFunction* function, void* arguments,
        U::FFrame* frame = nullptr)
    {
        if (!function || function->GetFName() != stock_spawn_explosion || !U::IsInGameThreadRaw() ||
            guest_session || call.OriginalFunctionCallPrevented() || !receiver || !arguments || function->GetNumParms() != 14 ||
            function->GetParmsSize() != 0x128 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        auto* type = receiver->GetClassPrivate();
        if (!type || type->GetPathName() != game_effects_class || function->GetOuterPrivate() != type ||
            type->GetClassDefaultObject().Get() != receiver) return;
        auto* location = explosion_input<U::FStructProperty>(function, STR("Location"), 0);
        auto* pfx = explosion_input<U::FObjectProperty>(function, STR("PFX"), 0xc8);
        auto* scale = explosion_input<U::FDoubleProperty>(function, STR("PFX_Scale"), 0xd0);
        auto* sfx = explosion_input<U::FObjectProperty>(function, STR("SFX"), 0xd8);
        auto* volume = explosion_input<U::FDoubleProperty>(function, STR("SFX_Vol"), 0xe0);
        auto* ignored = reflected::field<U::FArrayProperty>(function, STR("ActorsToIgnore"));
        auto* element = ignored ? U::CastField<U::FObjectProperty>(ignored->GetInner()) : nullptr;
        auto* attenuation = explosion_input<U::FObjectProperty>(function, STR("AttenuationSettings"), 0x118);
        auto* context = explosion_input<U::FObjectProperty>(function, STR("__WorldContext"), 0x120);
        if (!location || location->GetSize() != sizeof(std::array<double, 3>) ||
            location->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type) || !pfx || !scale ||
            !sfx || !volume || !element || ignored->GetOffset_Internal() != 0xe8 ||
            !ignored->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm | U::CPF_ReferenceParm) ||
            element->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor")) ||
            !attenuation || !context) return;
        const auto value = [arguments](U::FObjectProperty* field) {
            return field->GetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(arguments));
        };
        auto* origin = U::Cast<U::AActor>(value(context));
        if (!reflected::live(origin)) return;
        void* ignored_arguments = frame ? nullptr : ignored->ContainerPtrToValuePtr<void>(arguments);
        if (frame)
        {
            int slots = function->GetNumParms();
            for (auto* out = frame->OutParms(); out && slots > 0; --slots, out = out->NextOutParm)
            {
                if (out->Property != ignored) continue;
                ignored_arguments = out->PropAddr;
                break;
            }
        }
        if (!ignored_arguments) return;
        U::FScriptArrayHelper actors(ignored, ignored_arguments);
        if (actors.Num() != 1 || element->GetObjectPropertyValue(actors.GetRawPtr(0)) != origin) return;
        auto* world = origin->GetWorld();
        if (!resident_listen_world(world) || !explosion_authority(origin, world) || !qualifying_fixed(origin, world) ||
            standing_tank_family(origin->GetClassPrivate())) return;
        auto* mesh = owned_fixed_component(origin, STR("StaticMesh"), fixed_mesh_component);
        if (!mesh || mesh != object(origin, STR("RootComponent"))) return;
        const auto center = owned_component_point(origin, STR("FX_Center"));
        StockExplosion blast{{}, scale->GetPropertyValueInContainer(arguments), volume->GetPropertyValueInContainer(arguments)};
        std::memcpy(blast.point.data(), location->ContainerPtrToValuePtr<void>(arguments), sizeof(blast.point));
        if (!center || !close_explosion_point(*center, blast.point)) return;
        for (const auto kind : {"powerbox", "fixedfire", "fixedtank"})
        {
            blast.media = blast_media::find(kind);
            if (!valid_stock_explosion(blast) || !matching_explosion_media(*blast.media, value(pfx), value(sfx), value(attenuation)))
                continue;
            remember_explosion_call(call, origin, world, blast.media, ExplosionSource::fixed_library, blast);
            break;
        }
    }

    void queue_stock_explosion(U::UWorld* world, const StockExplosion& blast, std::string_view origin)
    {
        if (!valid_stock_explosion(blast) || stock_explosion_serial == drum_revision_limit || !resident_listen_world(world))
            return;
        const auto now = Clock::now();
        auto slot = std::ranges::find_if(stock_explosions, [&](const auto& cue) {
            return cue.world.Get() != world || cue.expires <= now;
        });
        if (slot == stock_explosions.end()) slot = std::ranges::min_element(stock_explosions, {}, &PublishedExplosion::serial);
        const auto serial = ++stock_explosion_serial;
        std::array<char, 192> row{};
        const auto size = std::snprintf(row.data(), row.size(), "native-anomaly-cue\t%u\t%.*s\t%.3f\t%.3f\t%.3f\t%.5f\t%.5f",
            serial, static_cast<int>(blast.media->kind.size()), blast.media->kind.data(),
            blast.point[0], blast.point[1], blast.point[2], blast.scale, blast.volume);
        if (size <= 0 || static_cast<std::size_t>(size) >= row.size()) return;
        std::string payload{row.data(), static_cast<std::size_t>(size)};
        if (blast.glass)
        {
            const auto& s = *blast.glass;
            const auto tail = std::snprintf(row.data(), row.size(), "\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f",
                s.rotation[0], s.rotation[1], s.rotation[2], s.length, s.break_point[0], s.break_point[1], s.break_point[2]);
            if (tail <= 0 || static_cast<std::size_t>(tail) >= row.size()) return;
            payload.append(row.data(), static_cast<std::size_t>(tail));
        }
        if (blast.grenade)
        {
            const auto& media = *blast.grenade;
            payload.append("\t").append(media.particle).append("\t").append(media.sound)
                .append("\t").append(media.sound_type).append("\t").append(media.falloff);
        }
        if (!origin.empty()) payload.append("\t").append(origin);
        payload.push_back('\n');
        *slot = {world, serial, now + std::chrono::milliseconds(1250), std::move(payload)};
    }

    void end_stock_explosion(Iteration& call, U::UFunction* function)
    {
        if (!function) return;
        const auto name = function->GetFName();
        if ((name != stock_detonate && name != prop_broken && name != stock_spawn_explosion && name != stock_mine_graph &&
            std::ranges::find(explosion_prop_graphs, name) == explosion_prop_graphs.end()) || !U::IsInGameThreadRaw())
            return;
        const auto slot = std::ranges::find_if(explosion_calls, [&call](const auto& pending) { return pending.call == &call; });
        if (slot == explosion_calls.end()) return;
        const auto observed = *slot;
        *slot = {};
        if (!call.OriginalFunctionCallPrevented() && observed.blast)
            if (auto* world = U::Cast<U::UWorld>(observed.world.Get())) queue_stock_explosion(world, *observed.blast);
    }

    void clear_resident_stock_explosions()
    {
        stock_explosions = {};
        explosion_calls = {};
        projectile_payload_graphs = {};
        guest_stock_explosion = {};
    }
