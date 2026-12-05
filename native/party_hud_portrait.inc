    namespace portrait_reflect = silverfish::weather_reflection;
    constexpr auto portrait_target = STR("/Script/Engine.TextureRenderTarget2D");
    constexpr auto portrait_capture = STR("/Script/Engine.SceneCaptureComponent2D");
    constexpr auto portrait_camera = STR("/Script/Engine.SceneCapture2D");

    struct PartyPortraitCamera
    {
        U::FWeakObjectPtr world, actor;
        std::chrono::steady_clock::time_point next{};
    };
    PartyPortraitCamera party_camera;

    void clear_party_portrait_camera()
    {
        auto* world = U::Cast<U::UWorld>(party_camera.world.Get());
        auto* camera = U::Cast<U::AActor>(party_camera.actor.Get());
        if (world && portrait_reflect::live_actor(camera, world)) camera->K2_DestroyActor();
        party_camera = {};
    }

    U::UObject* party_capture_component(U::UWorld* world)
    {
        if (party_camera.world.Get() != world) clear_party_portrait_camera();
        if (auto* camera = party_camera.actor.Get(); portrait_reflect::live_actor(camera, world))
            return object(camera, STR("CaptureComponent2D"));
        auto* type = find<U::UClass>(portrait_camera);
        if (!type) return nullptr;
        const U::FVector at{0., 0., 0.};
        const U::FRotator facing{0., 0., 0.};
        auto* actor = world->SpawnActor(type, &at, &facing);
        if (!portrait_reflect::live_actor(actor, world)) return nullptr;
        auto* capture = object(actor, STR("CaptureComponent2D"));
        auto* mode = field<U::FEnumProperty>(capture, STR("PrimitiveRenderMode"));
        auto* source = field<U::FByteProperty>(capture, STR("CaptureSource"));
        auto* fov = field<U::FFloatProperty>(capture, STR("FOVAngle"));
        if (!exact(actor, portrait_camera) || portrait_reflect::flag(actor, STR("bReplicates")) != false ||
            !exact(capture, portrait_capture) || portrait_reflect::owner(capture) != actor || !source || !fov ||
            !byte_enum(mode, STR("/Script/Engine.ESceneCapturePrimitiveRenderMode")) ||
            !portrait_reflect::write_flag(capture, STR("bCaptureEveryFrame"), false) ||
            !portrait_reflect::write_flag(capture, STR("bCaptureOnMovement"), false))
        {
            actor->K2_DestroyActor();
            return nullptr;
        }
        // The stock final-color capture provides opaque pixels for a Slate image.
        *mode->ContainerPtrToValuePtr<std::uint8_t>(capture) = 2;
        source->SetPropertyValueInContainer(capture, 2);
        fov->SetPropertyValueInContainer(capture, 34.f);
        actor->SetActorEnableCollision(false);
        party_camera.world = world;
        party_camera.actor = actor;
        return capture;
    }

    U::UObject* make_party_portrait(U::UWorld* world)
    {
        auto* library = find(STR("/Script/Engine.Default__KismetRenderingLibrary"));
        portrait_reflect::Call make{library, STR("/Script/Engine.KismetRenderingLibrary:CreateRenderTarget2D"), 8, 48, true};
        if (!make.object(STR("WorldContextObject"), 0, object_class) ||
            !make.param<U::FIntProperty>(STR("Width"), 8, 4) || !make.param<U::FIntProperty>(STR("Height"), 12, 4) ||
            !make.param<U::FByteProperty>(STR("Format"), 16, 1) ||
            !make.structure(STR("ClearColor"), 20, sizeof(Color), linear_color) ||
            !make.set_bool(STR("bAutoGenerateMipMaps"), 36, false) || !make.set_bool(STR("bSupportUAVs"), 37, false) ||
            !make.object(STR("ReturnValue"), 40, portrait_target, true)) return nullptr;
        make.copy_at(0, world);
        make.copy_at(8, std::int32_t{96});
        make.copy_at(12, std::int32_t{96});
        make.copy_at(16, std::uint8_t{2});
        make.copy_at(20, Color{.01f, .006f, .003f, 1.f});
        make.invoke(library);
        auto* target = make.output(40);
        return exact(target, portrait_target) ? target : nullptr;
    }

    bool include_portrait_part(U::UObject* capture, U::UObject* part)
    {
        auto* type = find<U::UClass>(STR("/Script/Engine.PrimitiveComponent"));
        portrait_reflect::Call show_part{capture, STR("/Script/Engine.SceneCaptureComponent:ShowOnlyComponent"), 1, 8};
        if (!live(part) || !type || !part->IsA(type) || !show_part.object(STR("InComponent"), 0,
                STR("/Script/Engine.PrimitiveComponent"))) return false;
        show_part.copy_at(0, part);
        show_part.invoke(capture);
        return true;
    }

    std::optional<std::pair<U::FVector, float>> portrait_head_bounds(U::UObject* component)
    {
        auto* library = find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        constexpr auto vector = STR("/Script/CoreUObject.Vector");
        portrait_reflect::Call query{library, STR("/Script/Engine.KismetSystemLibrary:GetComponentBounds"), 4, 60, true};
        if (!query.object(STR("Component"), 0, STR("/Script/Engine.SceneComponent")) ||
            !query.structure(STR("Origin"), 8, sizeof(U::FVector), vector) ||
            !query.structure(STR("BoxExtent"), 32, sizeof(U::FVector), vector) ||
            !query.param<U::FFloatProperty>(STR("SphereRadius"), 56, 4)) return {};
        query.copy_at(0, component);
        query.invoke(library);
        std::array<double, 3> origin{};
        float radius{};
        std::memcpy(origin.data(), query.data.data() + 8, sizeof(origin));
        std::memcpy(&radius, query.data.data() + 56, sizeof(radius));
        if (!std::ranges::all_of(origin, [](double v) { return std::isfinite(v) && std::abs(v) < 1e7; }) ||
            !std::isfinite(radius) || radius < 1 || radius > 75) return {};
        return std::pair{U::FVector{origin[0], origin[1], origin[2]}, radius};
    }

    bool rotate_party_camera(U::AActor* actor, double pitch, double yaw)
    {
        // The shipping Rotator contains doubles. The UE4SS actor helper writes float fields.
        const std::array<double, 3> rotation{pitch, yaw, 0.};
        portrait_reflect::Call set{actor, STR("/Script/Engine.Actor:K2_SetActorRotation"), 3, 26};
        auto* result = set.param<U::FBoolProperty>(STR("ReturnValue"), 25, 1, true);
        if (!set.structure(STR("NewRotation"), 0, sizeof(rotation), STR("/Script/CoreUObject.Rotator")) ||
            !set.set_bool(STR("bTeleportPhysics"), 24, true) || !result) return false;
        set.copy_at(0, rotation);
        set.invoke(actor);
        return result->GetPropertyValueInContainer(set.data.data());
    }

    bool refresh_party_portrait(U::UWorld* world, const surface::PartyRow& player, U::UObject* target)
    {
        auto* head = player.head;
        if (!portrait_reflect::live_actor(player.pawn, world) || !live(head) ||
            portrait_reflect::owner(head) != player.pawn) return false;
        const auto bounds = portrait_head_bounds(head);
        if (!bounds) return false;
        const auto& [center, radius] = *bounds;
        const auto origin = player.pawn->K2_GetActorLocation();
        if (std::hypot(center.X() - origin.X(), center.Y() - origin.Y(), center.Z() - origin.Z()) > 240.) return false;
        auto* capture = party_capture_component(world);
        auto* actor = U::Cast<U::AActor>(party_camera.actor.Get());
        auto* texture = field<U::FObjectProperty>(capture, STR("TextureTarget"));
        if (!actor || !texture || texture->GetPropertyClass().Get() != find<U::UClass>(portrait_target) ||
            !portrait_reflect::invoke_empty(capture, STR("/Script/Engine.SceneCaptureComponent:ClearShowOnlyComponents")) ||
            !include_portrait_part(capture, head)) return false;
        if (live(player.plumage) && portrait_reflect::owner(player.plumage) == player.pawn)
            include_portrait_part(capture, player.plumage);
        const double yaw = player.pawn->K2_GetActorRotation().GetYaw() + 18.;
        if (!std::isfinite(yaw)) return false;
        constexpr double to_radians = .0174532925199433;
        const double distance = std::clamp(static_cast<double>(radius) * 3.6, 52., 160.);
        const U::FVector position{center.X() + std::cos(yaw * to_radians) * distance,
            center.Y() + std::sin(yaw * to_radians) * distance, center.Z() + distance * .10};
        U::FHitResult hit{};
        if (!actor->K2_SetActorLocation(position, false, hit, true) ||
            !rotate_party_camera(actor, -5.7, yaw + 180.)) return false;
        texture->SetObjectPropertyValue(texture->ContainerPtrToValuePtr<void>(capture), target);
        return portrait_reflect::invoke_empty(capture, STR("/Script/Engine.SceneCaptureComponent2D:CaptureScene"));
    }

    bool set_party_portrait(U::UObject* image, U::UObject* target)
    {
        portrait_reflect::Call assign{image, STR("/Script/UMG.Image:SetBrushResourceObject"), 1, 8};
        if (!assign.object(STR("ResourceObject"), 0, object_class)) return false;
        assign.copy_at(0, target);
        assign.invoke(image);
        return true;
    }
