    using CorpsePoint = silverfish::native_stock_prop_motion::Point;
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr int anchor_limit = 120;

    bool bounded(const CorpsePoint& point)
    {
        return std::ranges::all_of(point, [](double axis) { return std::isfinite(axis) && std::abs(axis) <= 1e7; });
    }

    U::UObject* skeletal_npc_mesh(U::UObject* actor, U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || (!silverfish::campaign_npc::is_spawned_stock_npc(actor) &&
                !silverfish::campaign_npc::is_authored_stock_character_npc(actor)) ||
            !silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(actor), world) ||
            flag(actor, STR("bActorIsBeingDestroyed")) != false) return nullptr;
        auto* mesh = object_field(actor, STR("Mesh"));
        auto* type = find<U::UClass>(STR("/Script/Engine.SkeletalMeshComponent"));
        return live(mesh) && type && mesh->IsA(type) && mesh->GetOuterPrivate() == actor ? mesh : nullptr;
    }

    std::optional<U::FName> corpse_bone_name(U::UObject* mesh, int index)
    {
        if (index < 0 || index >= anchor_limit) return {};
        engine::Call get{mesh, STR("/Script/Engine.SkinnedMeshComponent:GetBoneName"), 2,
            sizeof(int) + sizeof(U::FName)};
        auto* result = get.param<U::FNameProperty>(STR("ReturnValue"), sizeof(int), sizeof(U::FName), true);
        if (!result || !get.param<U::FIntProperty>(STR("BoneIndex"), 0, sizeof(int))) return {};
        get.copy_at(0, index);
        get.invoke(mesh);
        const auto name = result->GetPropertyValueInContainer(get.data.data());
        return name.IsNone() ? std::nullopt : std::optional{name};
    }

    int corpse_bone_index(U::UObject* mesh, const U::FName& name)
    {
        if (name.IsNone()) return -1;
        engine::Call get{mesh, STR("/Script/Engine.SkinnedMeshComponent:GetBoneIndex"), 2,
            sizeof(U::FName) + sizeof(int)};
        auto* result = get.param<U::FIntProperty>(STR("ReturnValue"), sizeof(U::FName), sizeof(int), true);
        if (!result || !get.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName))) return -1;
        get.copy_at(0, name);
        get.invoke(mesh);
        return result->GetPropertyValueInContainer(get.data.data());
    }

    bool any_simulating(U::UObject* mesh)
    {
        engine::Call query{mesh, STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics"), 1, 1};
        auto* result = query.param<U::FBoolProperty>(STR("ReturnValue"), 0, 1, true);
        if (!result) return false;
        query.invoke(mesh);
        return result->GetPropertyValueInContainer(query.data.data());
    }

    bool enum_byte(const engine::Call& call, const U::TCHAR* name, std::size_t offset, bool result = false)
    {
        auto* property = call.param<U::FEnumProperty>(name, offset, 1, result);
        return call.param<U::FByteProperty>(name, offset, 1, result) ||
               (property && U::CastField<U::FByteProperty>(property->GetUnderlyingProperty()));
    }

    void disable_primitive_collision(U::UObject* component)
    {
        engine::Call read{component, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        if (!enum_byte(read, STR("ReturnValue"), 0, true)) return;
        const U::FWeakObjectPtr body{component};
        read.invoke(component);
        if (read.data[0] == std::byte{} || body.Get() != component) return;
        engine::Call write{component, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        if (enum_byte(write, STR("NewType"), 0) && !write.target->GetReturnProperty()) write.invoke(component);
    }

    void disable_corpse_capsule(U::UObject* actor)
    {
        auto* capsule = object_field(actor, STR("CapsuleComponent"));
        if (exact(capsule, STR("/Script/Engine.CapsuleComponent")) && capsule->GetOuterPrivate() == actor)
            disable_primitive_collision(capsule);
    }

    void disable_corpse_barter(U::UObject* actor, U::UWorld* world)
    {
        auto* trader = object_field(actor, STR("BarterRef"));
        if (!trader || flag(actor, STR("Alive")) != false ||
            silverfish::npc_barter::linked_npc(trader, world, false) != actor ||
            flag(trader, STR("bActorIsBeingDestroyed")) != false) return;
        // A guest can reconstruct the ragdoll before the separate barter actor retires.
        auto* box = object_field(trader, STR("Box"));
        if (exact(box, STR("/Script/Engine.BoxComponent")) && box->GetOuterPrivate() == trader)
            disable_primitive_collision(box);
    }

    bool activate_corpse(U::UObject* actor, U::UObject* mesh)
    {
        auto* movement = object_field(actor, STR("CharacterMovement"));
        auto* capsule = object_field(actor, STR("CapsuleComponent"));
        constexpr auto collision_mode = STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled");
        engine::Call stop{movement, STR("/Script/Engine.CharacterMovementComponent:SetMovementMode"), 2, 2};
        engine::Call disable_capsule{capsule, collision_mode, 1, 1};
        engine::Call detach{mesh, STR("/Script/Engine.SceneComponent:K2_DetachFromComponent"), 4, 4};
        engine::Call profile{mesh, STR("/Script/Engine.PrimitiveComponent:SetCollisionProfileName"), 2,
            sizeof(U::FName) + 1};
        engine::Call collision{mesh, collision_mode, 1, 1};
        engine::Call visibility{mesh, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
        engine::Call animate{mesh, STR("/Script/Engine.SkeletalMeshComponent:SetAnimationMode"), 2, 2};
        engine::Call simulate{mesh, STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"), 1, 1};
        auto* alive = member<U::FBoolProperty>(actor, STR("Alive"));
        auto* dead_tag_array = member<U::FArrayProperty>(actor, STR("Tags"));
        auto* dead_tag_type = dead_tag_array ? U::CastField<U::FNameProperty>(dead_tag_array->GetInner()) : nullptr;
        const U::FName ragdoll{STR("Ragdoll"), U::FNAME_Find};
        const U::FName dead{STR("Dead"), U::FNAME_Find};
        if (!movement || !capsule || movement->GetOuterPrivate() != actor || capsule->GetOuterPrivate() != actor ||
            !alive || !dead_tag_type || ragdoll.IsNone() || dead.IsNone() ||
            !enum_byte(stop, STR("NewMovementMode"), 0) ||
            !stop.param<U::FByteProperty>(STR("NewCustomMode"), 1, 1) ||
            !enum_byte(disable_capsule, STR("NewType"), 0) || !enum_byte(collision, STR("NewType"), 0) ||
            !enum_byte(detach, STR("LocationRule"), 0) || !enum_byte(detach, STR("RotationRule"), 1) ||
            !enum_byte(detach, STR("ScaleRule"), 2) || !detach.set_bool(STR("bCallModify"), 3, false) ||
            !profile.param<U::FNameProperty>(STR("InCollisionProfileName"), 0, sizeof(U::FName)) ||
            !profile.set_bool(STR("bUpdateOverlaps"), sizeof(U::FName), true) ||
            !enum_byte(visibility, STR("Channel"), 0) || !enum_byte(visibility, STR("NewResponse"), 1) ||
            !enum_byte(animate, STR("InAnimationMode"), 0) ||
            !animate.set_bool(STR("bForceInitAnimScriptInstance"), 1, true) ||
            !simulate.set_bool(STR("bSimulate"), 0, true)) return false;

        // Keep the same stock mesh and Chaos bodies. Never rotate the NPC capsule to align a ragdoll.
        const U::FWeakObjectPtr lifetime{actor}, body{mesh};
        stop.invoke(movement);
        if (lifetime.Get() != actor || body.Get() != mesh) return false;
        disable_capsule.invoke(capsule);
        detach.copy_at(0, std::array<std::uint8_t, 3>{1, 1, 1}); // KeepWorld.
        detach.invoke(mesh);
        if (lifetime.Get() != actor || body.Get() != mesh) return false;
        profile.copy_at(0, ragdoll);
        profile.invoke(mesh);
        collision.copy_at(0, std::uint8_t{3}); // QueryAndPhysics.
        collision.invoke(mesh);
        visibility.copy_at(0, std::array<std::uint8_t, 2>{3, 2}); // Visibility / Block.
        visibility.invoke(mesh);
        simulate.invoke(mesh);
        animate.copy_at(0, std::uint8_t{2}); // AnimationCustomMode.
        animate.invoke(mesh);
        if (lifetime.Get() != actor || body.Get() != mesh || !any_simulating(mesh)) return false;

        alive->SetPropertyValueInContainer(actor, false);
        if (auto* agro = member<U::FBoolProperty>(actor, STR("Agro"))) agro->SetPropertyValueInContainer(actor, false);
        if (auto* health = member<U::FDoubleProperty>(actor, STR("Health"))) health->SetPropertyValueInContainer(actor, 0.);
        else if (auto* health = member<U::FFloatProperty>(actor, STR("Health"))) health->SetPropertyValueInContainer(actor, 0.f);
        U::FScriptArrayHelper tags{dead_tag_array, dead_tag_array->ContainerPtrToValuePtr<void>(actor)};
        for (int index = 0; index < tags.Num(); ++index)
            if (dead_tag_type->GetPropertyValue(tags.GetRawPtr(index)) == dead) return true;
        dead_tag_type->SetPropertyValue(tags.GetRawPtr(tags.AddValue()), dead);
        return true;
    }

    bool offset_corpse_mesh(U::UObject* mesh, const CorpsePoint& delta)
    {
        auto* scene = find<U::UClass>(STR("/Script/Engine.SceneComponent"));
        auto* move = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_AddWorldOffset"));
        auto* vector = engine::field<U::FStructProperty>(move, STR("DeltaLocation"));
        auto* sweep = engine::field<U::FBoolProperty>(move, STR("bSweep"));
        auto* hit = engine::field<U::FStructProperty>(move, STR("SweepHitResult"));
        auto* teleport = engine::field<U::FBoolProperty>(move, STR("bTeleport"));
        alignas(16) std::array<std::byte, 0x140> args{};
        if (!scene || !mesh->IsA(scene) || !move || move->GetOuterPrivate() != scene ||
            !move->HasAnyFunctionFlags(U::FUNC_Native) || move->HasAnyFunctionFlags(U::FUNC_Net) ||
            move->GetNumParms() != 4 || move->GetReturnProperty() || move->GetParmsSize() > args.size() ||
            !vector || vector->GetOffset_Internal() != 0 || vector->GetSize() != sizeof(delta) ||
            vector->GetStruct().Get() != find<U::UScriptStruct>(vector_type) ||
            !sweep || sweep->GetOffset_Internal() != sizeof(delta) || sweep->GetSize() != 1 ||
            !hit || hit->GetOffset_Internal() != 0x20 || hit->GetSize() != 0xf8 ||
            hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !hit->HasAnyPropertyFlags(U::CPF_OutParm) || !teleport || teleport->GetOffset_Internal() != 0x118 ||
            teleport->GetSize() != 1 || move->GetParmsSize() != 0x119) return false;
        hit->InitializeValue_InContainer(args.data());
        const auto destroy = [hit](std::byte* bytes) { hit->DestroyValue_InContainer(bytes); };
        const std::unique_ptr<std::byte, decltype(destroy)> cleanup{args.data(), destroy};
        std::memcpy(args.data(), delta.data(), sizeof(delta));
        teleport->SetPropertyValueInContainer(args.data(), true);
        mesh->ProcessEvent(move, args.data());
        return true;
    }
