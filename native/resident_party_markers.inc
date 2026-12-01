    using MarkerClock = std::chrono::steady_clock;
    constexpr auto marker_actor_class = STR("/Script/Engine.StaticMeshActor");
    constexpr std::array marker_height{128., 104.}, marker_scale{.27, .09};

    struct Marker
    {
        U::FWeakObjectPtr pawn;
        std::uint64_t injury{};
        std::array<U::FWeakObjectPtr, marker_height.size()> parts{};
        MarkerClock::time_point retry{};
    };

    struct GuestMarkers
    {
        U::FWeakObjectPtr world, pawn, driver;
        std::array<party::Casualty, party::marker_limit> players{};
        std::size_t count{};
        MarkerClock::time_point expires{};
        std::string visit;
    };

    GuestMarkers guest_markers;
    U::FWeakObjectPtr marker_world, marker_viewer;
    std::array<Marker, party::marker_limit> markers;
    struct ReviveProgress
    {
        U::FWeakObjectPtr world, viewer, target, alert, bar;
    };
    ReviveProgress revive_progress;

    void remove_marker_parts(Marker& marker)
    {
        auto* world = U::Cast<U::UWorld>(marker_world.Get());
        for (auto& part : marker.parts)
        {
            if (auto* actor = U::Cast<U::AActor>(part.Get()); actor_here(actor, world))
                actor->K2_DestroyActor();
            part.Reset();
        }
    }

    void clear_markers()
    {
        for (auto& marker : markers) remove_marker_parts(marker);
        markers = {};
        marker_world.Reset();
        marker_viewer.Reset();
    }

    U::UObject* loaded_marker_asset(const U::TCHAR* path, const U::TCHAR* type)
    {
        auto* asset = engine::find(path);
        if (!asset)
        {
            auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            if (!engine::exact(object, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
            auto entry = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
            if (!entry.PackageName().IsNone()) asset = U::UAssetRegistryHelpers::GetAsset(entry);
        }
        auto* expected = engine::find<U::UClass>(type);
        return engine::live(asset) && expected && asset->IsA(expected) ? asset : nullptr;
    }

    U::AActor* spawn_marker(U::UWorld* world, const U::FVector& at, U::UObject* mesh, U::UObject* material,
        const U::FVector& scale)
    {
        auto* type = engine::find<U::UClass>(marker_actor_class);
        if (!type) return nullptr;
        const U::FRotator rotation{0., 0., 0.};
        auto* actor = world->SpawnActor(type, &at, &rotation);
        if (!actor_here(actor, world)) return nullptr;
        actor->SetActorEnableCollision(false);
        actor->SetActorHiddenInGame(true);
        auto* part = object_field(actor, STR("StaticMeshComponent"));
        engine::Call mobility{part, STR("/Script/Engine.SceneComponent:SetMobility"), 1, 1};
        engine::Call assign{part, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
        if (actor->GetClassPrivate() != type || flag(actor, STR("bReplicates")) != false ||
            !read_role(actor, authority) || !engine::write_flag(actor, STR("bCanBeDamaged"), false) ||
            !engine::exact(part, STR("/Script/Engine.StaticMeshComponent")) || engine::owner(part) != actor ||
            !mobility.param<U::FByteProperty>(STR("NewMobility"), 0, 1) ||
            !assign.object(STR("NewMesh"), 0, STR("/Script/Engine.StaticMesh")) ||
            !assign.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true))
        {
            actor->K2_DestroyActor();
            return nullptr;
        }
        mobility.copy_at(0, Byte{2});
        mobility.invoke(part);
        assign.copy_at(0, mesh);
        assign.invoke(part);
        if (object_field(part, STR("StaticMesh")) != mesh)
        {
            actor->K2_DestroyActor();
            return nullptr;
        }
        actor->SetActorScale3D(scale);
        if (material)
        {
            engine::Call tint{part, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2, 16};
            if (tint.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) &&
                tint.object(STR("Material"), 8, STR("/Script/Engine.MaterialInterface")))
            {
                tint.copy_at(8, material);
                tint.invoke(part);
            }
        }
        return actor;
    }

    void update_marker(Marker& marker, U::UWorld* world, U::AActor* pawn, MarkerClock::time_point now)
    {
        const auto point = pawn->K2_GetActorLocation();
        if (!std::isfinite(point.X()) || !std::isfinite(point.Y()) || !std::isfinite(point.Z()))
        {
            remove_marker_parts(marker);
            return;
        }
        bool complete = true;
        for (std::size_t index = 0; index < marker.parts.size(); ++index)
        {
            auto* part = U::Cast<U::AActor>(marker.parts[index].Get());
            if (!actor_here(part, world)) { complete = false; break; }
            const U::FVector target{point.X(), point.Y(), point.Z() + marker_height[index]};
            const auto before = part->K2_GetActorLocation();
            if (std::abs(target.X() - before.X()) + std::abs(target.Y() - before.Y()) +
                std::abs(target.Z() - before.Z()) < .5) continue;
            U::FHitResult hit{};
            if (!part->K2_SetActorLocation(target, false, hit, true)) { complete = false; break; }
        }
        if (complete) return;
        remove_marker_parts(marker);
        if (now < marker.retry) return;
        marker.retry = now + std::chrono::seconds{1};
        auto* mesh = loaded_marker_asset(STR("/Engine/BasicShapes/Cube.Cube"), STR("/Script/Engine.StaticMesh"));
        if (!mesh) return;
        auto* material = loaded_marker_asset(STR("/Game/Assets/Materials/M_Light_Yellow.M_Light_Yellow"),
            STR("/Script/Engine.MaterialInterface"));
        for (std::size_t index = 0; index < marker.parts.size(); ++index)
        {
            auto* actor = spawn_marker(world, {point.X(), point.Y(), point.Z() + marker_height[index]},
                mesh, material, {.09, .09, marker_scale[index]});
            if (!actor)
            {
                remove_marker_parts(marker);
                return;
            }
            marker.parts[index] = actor;
        }
        for (auto& part : marker.parts)
            if (auto* actor = U::Cast<U::AActor>(part.Get())) actor->SetActorHiddenInGame(false);
    }
