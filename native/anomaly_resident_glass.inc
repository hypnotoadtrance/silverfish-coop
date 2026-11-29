    constexpr auto glass_component = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto glass_mesh_type = STR("/Script/Engine.StaticMesh");
    constexpr auto glass_main_mesh = STR("/Game/Assets/StaticMeshes/Mesh_Misc/Thread.Thread");
    constexpr auto glass_branch_mesh = STR("/Game/Assets/StaticMeshes/Mesh_Misc/Thread2.Thread2");
    constexpr std::size_t glass_strand_limit = 1024;

    struct GlassStrand
    {
        U::FWeakObjectPtr actor;
        bool breaking{};
    };

    struct GlassStrands
    {
        U::FWeakObjectPtr world;
        std::unordered_map<U::AActor*, GlassStrand> actors;
        std::deque<U::FWeakObjectPtr> pending;
    };

    thread_local GlassStrands resident_glass;

    bool exact_glass_strand(U::AActor* actor)
    {
        auto* type = actor && reflected::live(actor) ? actor->GetClassPrivate() : nullptr;
        return type && type->GetFName() == glass_thread && type->GetPathName() == glass_thread_class;
    }

    GlassStrand* record_glass_strand(U::AActor* actor, U::UWorld* world)
    {
        if (resident_glass.world.Get() != world) resident_glass = {world};
        if (const auto old = resident_glass.actors.find(actor);
            old != resident_glass.actors.end() && old->second.actor.Get() == actor) return &old->second;
        if (resident_glass.actors.size() >= glass_strand_limit)
            std::erase_if(resident_glass.actors, [](const auto& entry) { return !entry.second.actor.Get(); });
        if (resident_glass.actors.size() >= glass_strand_limit) return nullptr;
        return &resident_glass.actors.insert_or_assign(actor, GlassStrand{actor}).first->second;
    }

    void observe_resident_glass(U::AActor* actor, bool before)
    {
        if (!U::IsInGameThreadRaw() || guest_session || !exact_glass_strand(actor)) return;
        auto* world = actor->GetWorld();
        if (!world) return;
        if (silverfish::native_guest_join::ordinary_active() && guest_network_world(world))
        {
            if (actor->HasAnyFlags(U::RF_WasLoaded) || resident_trap_replica(actor))
                resident_trap_bool(actor, STR("/Script/Engine.Actor:SetActorEnableCollision"),
                    STR("bNewActorEnableCollision"), false);
            return;
        }
        if (before || !silverfish::native_host_resume::ordinary_active() || !explosion_authority(actor, world)) return;
        if (record_glass_strand(actor, world) && resident_glass.pending.size() < glass_strand_limit)
            resident_glass.pending.emplace_back(actor);
    }

    template <typename T>
    std::optional<T> glass_structure(U::UObject* target, const U::TCHAR* name, const U::TCHAR* type)
    {
        auto* property = reflected::member<U::FStructProperty>(target, name);
        if (!property || property->GetStruct().Get() != reflected::find<U::UScriptStruct>(type) ||
            property->GetSize() != sizeof(T)) return {};
        T result{};
        std::memcpy(&result, property->ContainerPtrToValuePtr<void>(target), sizeof(T));
        return result;
    }

    void retire_glass_component(U::UObject* component, U::AActor* actor)
    {
        if (!reflected::exact(component, glass_component) || reflected::owner(component) != actor) return;
        reflected::Call call{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (!call.object(STR("Object"), 0, STR("/Script/CoreUObject.Object"))) return;
        call.copy_at(0, actor);
        call.invoke(component);
    }

    bool replace_glass_branch(U::AActor* actor, U::UObject* root, U::UObject* original, U::UClass* mesh_type)
    {
        constexpr auto component_class = STR("/Script/Engine.ActorComponent");
        constexpr auto transform = STR("/Script/CoreUObject.Transform");
        auto* mesh = object(original, STR("StaticMesh"));
        if (!reflected::exact(mesh, glass_mesh_type) || mesh->GetPathName() != glass_branch_mesh ||
            object(original, STR("AttachParent")) != root || reflected::owner(original) != actor) return false;
        reflected::Call collision{original, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        auto* enabled = collision.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
        if (!enabled) return false;
        collision.invoke(original);
        if (enabled->GetPropertyValueInContainer(collision.data.data()) != 0) return false;
        const auto location = glass_structure<ComponentLocation>(original, STR("RelativeLocation"), drum_vector_type);
        const auto rotation = glass_structure<ComponentLocation>(original, STR("RelativeRotation"), STR("/Script/CoreUObject.Rotator"));
        const auto scale = glass_structure<ComponentLocation>(original, STR("RelativeScale3D"), drum_vector_type);
        if (!location || !rotation || !scale ||
            !std::ranges::all_of(*location, [](double axis) { return std::abs(axis) <= 1e7; }) ||
            !std::ranges::all_of(*rotation, [](double axis) { return std::abs(axis) <= 360; }) ||
            !std::ranges::all_of(*scale, [](double axis) { return axis > 0 && axis <= 100; })) return false;
        U::FTransform_As500Plus pose{};
        pose = U::FTransform{U::FRotator{(*rotation)[0], (*rotation)[1], (*rotation)[2]}.Quaternion(),
            U::FVector{(*location)[0], (*location)[1], (*location)[2]},
            U::FVector{(*scale)[0], (*scale)[1], (*scale)[2]}};

        reflected::Call add{actor, STR("/Script/Engine.Actor:AddComponentByClass"), 5, 0x80};
        reflected::Call finish{actor, STR("/Script/Engine.Actor:FinishAddComponent"), 3, 0x70};
        auto* klass = add.param<U::FClassProperty>(STR("Class"), 0, sizeof(void*));
        if (!klass || klass->GetMetaClass().Get() != reflected::find<U::UClass>(component_class) ||
            !add.object(STR("ReturnValue"), 0x78, component_class, true) ||
            !add.set_bool(STR("bManualAttachment"), 8, false) || !add.set_bool(STR("bDeferredFinish"), 0x70, true) ||
            !add.structure(STR("RelativeTransform"), 0x10, 0x60, transform) ||
            !finish.object(STR("Component"), 0, component_class) || !finish.set_bool(STR("bManualAttachment"), 8, false) ||
            !finish.structure(STR("RelativeTransform"), 0x10, 0x60, transform)) return false;
        const U::FWeakObjectPtr source{original}, source_root{root}, actor_ref{actor};
        add.copy_at(0, mesh_type);
        add.copy_at(0x10, pose);
        add.invoke(actor);
        auto* component = add.output(0x78);
        if (!reflected::exact(component, glass_component) || component->GetOuterPrivate() != actor ||
            reflected::owner(component) != actor) return false;
        const auto abandon = [&]() {
            retire_glass_component(component, actor);
            return false;
        };
        reflected::Call disable{component, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        reflected::Call overlap{component, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        reflected::Call mobility{component, STR("/Script/Engine.SceneComponent:SetMobility"), 1, 1};
        reflected::Call set_mesh{component, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
        if (!disable.param<U::FByteProperty>(STR("NewType"), 0, 1) ||
            !overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, false) ||
            !mobility.param<U::FByteProperty>(STR("NewMobility"), 0, 1) ||
            !set_mesh.object(STR("NewMesh"), 0, glass_mesh_type) ||
            !set_mesh.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true)) return abandon();
        disable.invoke(component);
        overlap.invoke(component);
        mobility.copy_at(0, std::uint8_t{2});
        mobility.invoke(component);
        set_mesh.copy_at(0, mesh);
        set_mesh.invoke(component);
        finish.copy_at(0, component);
        finish.copy_at(0x10, pose);
        finish.invoke(actor);
        if (actor_ref.Get() != actor || source_root.Get() != root || source.Get() != original ||
            object(component, STR("AttachParent")) != root || object(component, STR("StaticMesh")) != mesh ||
            !resident_trap_bool(component, STR("/Script/Engine.ActorComponent:SetIsReplicated"), STR("ShouldReplicate"), true) ||
            reflected::flag(component, STR("bReplicates")) != true)
            return abandon();
        retire_glass_component(original, actor);
        return true;
    }

    void publish_glass_strand(U::AActor* actor, U::UWorld* world)
    {
        auto* mesh_type = reflected::find<U::UClass>(glass_component);
        auto* main = object(actor, STR("StaticMesh"));
        auto* root = object(actor, STR("RootComponent"));
        auto* asset = object(main, STR("StaticMesh"));
        auto* frequency = property<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!mesh_type || !reflected::exact(main, glass_component) || reflected::owner(main) != actor ||
            !reflected::live(root) || reflected::owner(root) != actor ||
            !reflected::exact(asset, glass_mesh_type) || asset->GetPathName() != glass_main_mesh ||
            !frequency || !silverfish::native_zone::visible_actor_level(actor, world)) return;
        const auto meshes = actor->K2_GetComponentsByClass(mesh_type);
        if (meshes.Num() < 1 || meshes.Num() > 7 || std::ranges::find(meshes, main) == meshes.end()) return;
        if (frequency->GetPropertyValueInContainer(actor) > 5.f)
            frequency->SetPropertyValueInContainer(actor, 5.f);
        if (!resident_trap_bool(actor, STR("/Script/Engine.Actor:SetReplicates"), STR("bInReplicates"), true) ||
            !resident_trap_bool(main, STR("/Script/Engine.ActorComponent:SetIsReplicated"), STR("ShouldReplicate"), true)) return;
        for (auto* mesh : meshes)
            if (mesh != main && reflected::exact(mesh, glass_component)) replace_glass_branch(actor, root, mesh, mesh_type);
        if (resident_trap_bool(actor, STR("/Script/Engine.Actor:SetReplicateMovement"), STR("bInReplicateMovement"), true))
            reflected::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    void maintain_resident_glass(U::UWorld* world)
    {
        if (resident_glass.world.Get() != world || !resident_listen_world(world) || guest_session) return;
        const auto until = Clock::now() + std::chrono::milliseconds{2};
        for (int budget = 8; budget > 0 && !resident_glass.pending.empty(); --budget)
        {
            auto* actor = static_cast<U::AActor*>(resident_glass.pending.front().Get());
            resident_glass.pending.pop_front();
            if (exact_glass_strand(actor) && reflected::live_actor(actor, world) && explosion_authority(actor, world))
                publish_glass_strand(actor, world);
            if (Clock::now() >= until) break;
        }
    }

    void observe_resident_glass_break(U::AActor* actor, U::UWorld* world)
    {
        if (guest_session || !silverfish::native_host_resume::ordinary_active() || !resident_listen_world(world) ||
            !explosion_authority(actor, world)) return;
        if (auto* strand = record_glass_strand(actor, world)) strand->breaking = true;
    }

    void end_resident_glass(U::AActor* actor, U::EEndPlayReason reason)
    {
        if (!U::IsInGameThreadRaw() || guest_session || !exact_glass_strand(actor)) return;
        auto* world = actor->GetWorld();
        if (resident_glass.world.Get() != world) return;
        const auto found = resident_glass.actors.find(actor);
        if (found == resident_glass.actors.end() || found->second.actor.Get() != actor) return;
        const bool broken = found->second.breaking && reason == U::EEndPlayReason::Destroyed;
        resident_glass.actors.erase(found);
        if (!broken || !resident_listen_world(world) || !explosion_authority(actor, world)) return;
        const auto point = actor->K2_GetActorLocation();
        const auto angles = actor->K2_GetActorRotation();
        auto* length = reflected::member<U::FDoubleProperty>(actor, STR("Length"));
        const auto hit = glass_structure<ComponentLocation>(actor, STR("BreakLocation"), drum_vector_type);
        if (!length || !hit) return;
        queue_stock_explosion(world, {{point.X(), point.Y(), point.Z()}, 1, 1, blast_media::find("glassthread"),
            blast_media::GlassShape{{angles.GetPitch(), angles.GetYaw(), angles.GetRoll()},
                length->GetPropertyValueInContainer(actor), *hit}});
    }
