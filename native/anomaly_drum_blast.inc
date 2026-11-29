    namespace drum_media = silverfish::stock_drum_blast;
    constexpr auto explosion_class = STR("/Game/Classes/Actors/ExplosionActor_BP.ExplosionActor_BP_C");
    constexpr std::size_t drum_blast_limit = 12;

    struct PublishedDrumBlast
    {
        U::FWeakObjectPtr world;
        std::uint32_t serial{};
        Clock::time_point expires;
        std::string row;
    };

    struct DrumBlastPlayback
    {
        U::FWeakObjectPtr world, pawn;
        std::string visit;
        std::array<std::uint32_t, drum_blast_limit * 4> played{};
        std::size_t next{};
    };

    thread_local std::array<PublishedDrumBlast, drum_blast_limit> drum_blasts;
    thread_local std::uint32_t drum_blast_serial{};
    thread_local DrumBlastPlayback guest_drum_blast;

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

    void capture_drum_blast(Iteration& call, U::AActor* actor)
    {
        if (!actor || !U::IsInGameThreadRaw() || guest_session || call.OriginalFunctionCallPrevented() ||
            std::ranges::none_of(drum_breaks, [](const auto& active) { return active.call; })) return;
        auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != drum_explosion_name || !reflected::exact(actor, explosion_class)) return;
        auto* world = actor->GetWorld();
        auto* role = property<U::FByteProperty>(actor, STR("Role"));
        auto* impulse = property<U::FDoubleProperty>(actor, STR("ImpulseStrength"));
        auto* authored_scale = property<U::FDoubleProperty>(actor, STR("PFX Scale"));
        auto* authored_volume = property<U::FDoubleProperty>(actor, STR("SFX Vol"));
        if (!role || role->GetPropertyValueInContainer(actor) != 3 || !impulse ||
            impulse->GetPropertyValueInContainer(actor) != 800 || !authored_scale || !authored_volume ||
            !resident_listen_world(world)) return;
        const auto matches = [actor](const U::TCHAR* field, const U::TCHAR* type, const U::TCHAR* asset) {
            auto* value = object(actor, field);
            return reflected::exact(value, type) && value->GetPathName() == asset;
        };
        if (!matches(STR("PFX"), drum_particle_type, drum_media::particle) ||
            !matches(STR("SFX"), drum_media::meta_sound, drum_media::sound) ||
            !matches(STR("Attenuation Settings"), STR("/Script/Engine.SoundAttenuation"), drum_media::attenuation))
            return;
        const auto position = actor->K2_GetActorLocation();
        const DrumBlast blast{{position.X(), position.Y(), position.Z()},
            authored_scale->GetPropertyValueInContainer(actor), authored_volume->GetPropertyValueInContainer(actor)};
        if (!(blast.scale > 0 && blast.scale <= 10 && blast.volume >= 0 && blast.volume <= 10) ||
            !std::ranges::all_of(blast.point, [](double axis) { return std::abs(axis) <= 1e7; })) return;
        DrumBreak* source{};
        for (auto& candidate : drum_breaks)
        {
            auto* origin = U::Cast<U::AActor>(candidate.source.Get());
            if (!candidate.call || candidate.blast || !origin || candidate.world.Get() != world ||
                origin->GetWorld() != world) continue;
            const auto center = drum_blast_center(origin);
            if (!center || !(std::hypot((*center)[0] - blast.point[0], (*center)[1] - blast.point[1],
                (*center)[2] - blast.point[2]) < 3)) continue;
            if (source) return;
            source = &candidate;
        }
        if (source) source->blast = blast;
    }

    void queue_drum_blast(U::UWorld* world, const DrumBlast& blast)
    {
        if (drum_blast_serial == drum_revision_limit || !resident_listen_world(world)) return;
        const auto now = Clock::now();
        auto slot = std::ranges::find_if(drum_blasts, [&](const auto& cue) { return cue.world.Get() != world || cue.expires <= now; });
        if (slot == drum_blasts.end()) slot = std::ranges::min_element(drum_blasts, {}, &PublishedDrumBlast::serial);
        const auto serial = ++drum_blast_serial;
        std::array<char, 160> row{};
        const auto size = std::snprintf(row.data(), row.size(), "native-anomaly-cue\t%u\tfueldrum\t%.3f\t%.3f\t%.3f\t%.5f\t%.5f\n",
            serial, blast.point[0], blast.point[1], blast.point[2], blast.scale, blast.volume);
        if (size > 0 && static_cast<std::size_t>(size) < row.size())
            *slot = {world, serial, now + std::chrono::milliseconds(1250), std::string{row.data(), static_cast<std::size_t>(size)}};
    }

    void clear_resident_drum_blasts()
    {
        drum_blasts = {};
        guest_drum_blast = {};
    }
