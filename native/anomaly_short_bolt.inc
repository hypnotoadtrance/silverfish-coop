    using BoltVector = std::array<double, 3>;

    struct BoltBirth
    {
        U::FWeakObjectPtr actor, world;
        BoltVector origin{}, angles{};
        Clock::time_point started;
        bool replica{}, observed{};
    };

    struct BoltVisual
    {
        U::FWeakObjectPtr pawn, component, world;
        BoltVector start{}, end{}, angles{};
        Clock::time_point born;
    };

    thread_local std::array<BoltBirth, 32> bolt_births;
    thread_local std::array<BoltVisual, 12> bolt_visuals;

    BoltVector bolt_position(U::AActor* actor)
    {
        auto point = actor->K2_GetActorLocation();
        return {point.X(), point.Y(), point.Z()};
    }

    double bolt_distance(const BoltVector& a, const BoltVector& b)
    {
        return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
    }

    bool valid_bolt_point(const BoltVector& at)
    {
        return std::ranges::all_of(at, [](double value) { return std::isfinite(value) && std::abs(value) <= 1e7; });
    }

    void record_short_bolt(U::AActor* actor)
    {
        static const U::FName leaf{STR("Bolt_Projectile_BP_C")};
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        if (!type || type->GetFName() != leaf || !stock_throwable_actor(actor) ||
            type->GetPathName() != thrown_bolt_class) return;
        const bool replica = replicated_guest_throwable(actor);
        if (!replica && !authoritative_throwable(actor)) return;
        const auto at = bolt_position(actor);
        if (!valid_bolt_point(at)) return;
        const auto now = Clock::now();
        const auto row = std::ranges::find_if(bolt_births, [&](const auto& known) {
            return !known.world.Get() || now - known.started > std::chrono::milliseconds{750};
        });
        if (row == bolt_births.end()) return;
        auto rotation = actor->K2_GetActorRotation();
        *row = {actor, actor->GetWorld(), at, {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()}, now, replica};
    }

    void end_short_bolt(U::AActor* actor, U::EEndPlayReason reason)
    {
        static const U::FName leaf{STR("Bolt_Projectile_BP_C")};
        auto* type = actor ? actor->GetClassPrivate() : nullptr;
        if (!type || type->GetFName() != leaf) return;
        const auto row = std::ranges::find_if(bolt_births, [actor](const auto& value) {
            return value.actor.Get(true) == actor && !value.replica;
        });
        if (row == bolt_births.end()) return;
        const auto began = std::exchange(*row, {});
        auto* world = actor->GetWorld();
        if (reason != U::EEndPlayReason::Destroyed || began.world.Get() != world ||
            Clock::now() - began.started > std::chrono::milliseconds{150} ||
            !resident_listen_world(world)) return;
        const auto impact = bolt_position(actor);
        if (!valid_bolt_point(impact) || bolt_distance(began.origin, impact) > 600) return;
        const auto& [a, b, c] = began.origin;
        const auto& [x, y, z] = impact;
        const auto& [p, q, r] = began.angles;
        const auto cue = std::format("bolt-flight|{:.3f}|{:.3f}|{:.3f}|{:.3f}|{:.3f}|{:.3f}|{:.3f}|{:.3f}|{:.3f}",
            a, b, c, x, y, z, p, q, r);
        silverfish::native_guest_primary_input::publish_resident_weapon_cue(
            silverfish::session_observation::world_package(world), cue);
    }

    constexpr auto bolt_component = STR("/Script/Engine.StaticMeshComponent");

    void remove_flight_mesh(U::UObject* pawn, U::UObject* component)
    {
        if (reflected::exact(component, bolt_component) && reflected::owner(component) == pawn &&
            reflected::live(pawn) && component->GetOuterPrivate() == pawn)
        {
            reflected::Call destroy{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
            if (destroy.param<U::FObjectProperty>(STR("Object"), 0, sizeof(void*)))
            {
                destroy.copy_at(0, pawn);
                destroy.invoke(component);
            }
        }
    }

    void clear_bolt_component(BoltVisual& visual)
    {
        remove_flight_mesh(visual.pawn.Get(), visual.component.Get());
        visual = {};
    }

    bool place_bolt_visual(U::UObject* component, const BoltVector& point, const BoltVector& angles)
    {
        auto* place = reflected::find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation"));
        auto* location = reflected::field<U::FStructProperty>(place, STR("NewLocation"));
        auto* rotation = reflected::field<U::FStructProperty>(place, STR("NewRotation"));
        auto* hit = reflected::field<U::FStructProperty>(place, STR("SweepHitResult"));
        auto* sweep = reflected::field<U::FBoolProperty>(place, STR("bSweep"));
        auto* teleport = reflected::field<U::FBoolProperty>(place, STR("bTeleport"));
        if (!place || place->GetOuterPrivate() != reflected::find<U::UClass>(STR("/Script/Engine.SceneComponent")) ||
            place->GetNumParms() != 5 || place->GetParmsSize() != 0x131 ||
            !place->HasAnyFunctionFlags(U::FUNC_Native) || place->HasAnyFunctionFlags(U::FUNC_Net) ||
            !location || location->GetOffset_Internal() || location->GetSize() != sizeof(point) ||
            location->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type) ||
            !rotation || rotation->GetOffset_Internal() != 0x18 || rotation->GetSize() != sizeof(angles) ||
            rotation->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_rotation_type) ||
            !hit || hit->GetOffset_Internal() != 0x38 || hit->GetSize() != 0xf8 ||
            hit->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !hit->HasAnyPropertyFlags(U::CPF_OutParm) || !sweep || sweep->GetOffset_Internal() != 0x30 ||
            !teleport || teleport->GetOffset_Internal() != 0x130) return false;
        alignas(16) std::array<std::byte, 0x140> args{};
        hit->InitializeValue_InContainer(args.data());
        std::memcpy(args.data(), point.data(), sizeof(point));
        std::memcpy(args.data() + 0x18, angles.data(), sizeof(angles));
        sweep->SetPropertyValueInContainer(args.data(), false);
        teleport->SetPropertyValueInContainer(args.data(), true);
        component->ProcessEvent(place, args.data());
        hit->DestroyValue_InContainer(args.data());
        return true;
    }

    bool attach_flight_mesh(U::FWeakObjectPtr& part, U::AActor* pawn, U::UObject* mesh,
                            const BoltVector& point, const BoltVector& angles)
    {
        auto* type = reflected::find<U::UClass>(bolt_component);
        constexpr auto component_class = STR("/Script/Engine.ActorComponent");
        constexpr auto transform = STR("/Script/CoreUObject.Transform");
        reflected::Call add{pawn, STR("/Script/Engine.Actor:AddComponentByClass"), 5, 0x80};
        reflected::Call finish{pawn, STR("/Script/Engine.Actor:FinishAddComponent"), 3, 0x70};
        auto* klass = add.param<U::FClassProperty>(STR("Class"), 0, sizeof(void*));
        if (!type || !reflected::exact(mesh, STR("/Script/Engine.StaticMesh")) || !klass ||
            klass->GetMetaClass().Get() != reflected::find<U::UClass>(component_class) ||
            !add.object(STR("ReturnValue"), 0x78, component_class, true) ||
            !add.set_bool(STR("bManualAttachment"), 8, true) || !add.set_bool(STR("bDeferredFinish"), 0x70, true) ||
            !add.structure(STR("RelativeTransform"), 0x10, 0x60, transform) ||
            !finish.object(STR("Component"), 0, component_class) || !finish.set_bool(STR("bManualAttachment"), 8, true) ||
            !finish.structure(STR("RelativeTransform"), 0x10, 0x60, transform)) return false;
        U::FTransform_As500Plus pose{};
        pose = U::FTransform{U::FQuat{0, 0, 0, 1}, U::FVector{point[0], point[1], point[2]}, U::FVector{1, 1, 1}};
        add.copy_at(0, type);
        add.copy_at(0x10, pose);
        add.invoke(pawn);
        auto* component = add.output(0x78);
        if (!reflected::exact(component, bolt_component) || component->GetOuterPrivate() != pawn ||
            reflected::owner(component) != pawn) return false;
        part = component;
        reflected::Call absolute{component, STR("/Script/Engine.SceneComponent:SetAbsolute"), 3, 3};
        reflected::Call collision{component, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        reflected::Call overlap{component, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        reflected::Call mobility{component, STR("/Script/Engine.SceneComponent:SetMobility"), 1, 1};
        reflected::Call set_mesh{component, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
        if (!absolute.set_bool(STR("bNewAbsoluteLocation"), 0, true) ||
            !absolute.set_bool(STR("bNewAbsoluteRotation"), 1, true) ||
            !absolute.set_bool(STR("bNewAbsoluteScale"), 2, true) ||
            !collision.param<U::FByteProperty>(STR("NewType"), 0, 1) ||
            !overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, false) ||
            !mobility.param<U::FByteProperty>(STR("NewMobility"), 0, 1) ||
            !set_mesh.object(STR("NewMesh"), 0, STR("/Script/Engine.StaticMesh")) ||
            !set_mesh.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true)) return false;
        absolute.invoke(component);
        collision.invoke(component);
        overlap.invoke(component);
        mobility.copy_at(0, std::uint8_t{2});
        mobility.invoke(component);
        finish.copy_at(0, component);
        finish.copy_at(0x10, pose);
        finish.invoke(pawn);
        set_mesh.copy_at(0, mesh);
        set_mesh.invoke(component);
        return object(component, STR("StaticMesh")) == mesh && place_bolt_visual(component, point, angles);
    }

    bool attach_bolt_visual(BoltVisual& row, U::AActor* pawn, const BoltVector& point, const BoltVector& angles)
    {
        constexpr auto mesh_path = STR("/Game/Assets/StaticMeshes/Mesh_Misc/SM_Bolt.SM_Bolt");
        auto* mesh = reflected::find(mesh_path);
        if (!mesh)
        {
            const auto registry = U::UAssetRegistryHelpers::GetAssetRegistry();
            auto* object = registry.ObjectPointer;
            if (!reflected::exact(object, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return false;
            auto asset = static_cast<U::UAssetRegistry*>(object)->GetAssetByObjectPath(U::FName{mesh_path, U::FNAME_Add});
            if (!asset.PackageName().IsNone()) mesh = U::UAssetRegistryHelpers::GetAsset(asset);
        }
        return attach_flight_mesh(row.component, pawn, mesh, point, angles);
    }

    struct ThrowablePreview
    {
        U::FWeakObjectPtr world, pawn, projectile_class, mesh;
        std::array<U::FWeakObjectPtr, 4> incoming;
        BoltVector origin, velocity, rotation;
        double seconds{};
        Clock::time_point start;
    };
    thread_local ThrowablePreview throw_preview;

    void clear_throw_preview()
    {
        auto old = std::exchange(throw_preview, {});
        remove_flight_mesh(old.pawn.Get(), old.mesh.Get());
    }

    void note_throw_preview_arrival(U::AActor* actor)
    {
        if (!throw_preview.mesh.Get() || !reflected::live(actor) ||
            actor->GetClassPrivate() != throw_preview.projectile_class.Get() ||
            actor->GetWorld() != throw_preview.world.Get() || actor->HasAnyFlags(U::RF_WasLoaded) ||
            !replicated_guest_throwable(actor) || bolt_distance(throw_preview.origin, bolt_position(actor)) > 160.)
            return;
        const auto free = std::ranges::find_if(throw_preview.incoming, [](const auto& row) { return !row.Get(); });
        if (free != throw_preview.incoming.end()) *free = actor;
    }

    void maintain_short_bolts(U::UWorld* world, U::UObject* pawn)
    {
        const auto now = Clock::now();
        for (auto& entry : bolt_births)
        {
            if (!entry.replica || entry.world.Get() != world || entry.observed) continue;
            auto* actor = U::Cast<U::AActor>(entry.actor.Get());
            if (!reflected::live(actor) || now - entry.started < std::chrono::milliseconds{40} ||
                now - entry.started > std::chrono::milliseconds{750}) continue;
            auto* mesh = object(actor, STR("DisplayMesh"));
            entry.observed = reflected::exact(mesh, bolt_component) && reflected::flag(mesh, STR("bVisible")) == true &&
                reflected::flag(mesh, STR("bHiddenInGame")) == false &&
                reflected::live(object(mesh, STR("StaticMesh"))) && bolt_distance(entry.origin, bolt_position(actor)) > 8.;
        }
        for (auto& visual : bolt_visuals)
        {
            auto* component = visual.component.Get();
            if (!component) continue;
            const double progress = std::chrono::duration<double>(now - visual.born).count() / .16;
            if (visual.pawn.Get() != pawn || visual.world.Get() != world || progress >= 1.)
                clear_bolt_component(visual);
            else
            {
                BoltVector point{};
                for (std::size_t axis = 0; axis < point.size(); ++axis)
                    point[axis] = std::lerp(visual.start[axis], visual.end[axis], progress);
                if (!place_bolt_visual(component, point, visual.angles)) clear_bolt_component(visual);
            }
        }
    }
