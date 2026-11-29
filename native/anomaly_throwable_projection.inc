    constexpr auto thrown_bolt_class =
        STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/Bolt_Projectile_BP.Bolt_Projectile_BP_C");

    struct BurningFlare
    {
        U::FWeakObjectPtr actor;
        bool carry_ready{};
    };

    thread_local std::array<BurningFlare, 32> resident_burning_flares{};
    thread_local std::array<BurningFlare, 32> resident_flare_replicas{};
    thread_local Clock::time_point next_flare_retirement{};
    thread_local Clock::time_point next_flare_replica{};

    bool stock_throwable_actor(U::AActor* actor)
    {
        // The generated superclass is present when a matching child begins play.
        // Inspect loaded parents before any object lookup or Blueprint reflection.
        static const U::FName base_name{STR("GrenadeProjectile_Master_BP_C")};
        if (!actor || (!silverfish::native_guest_join::ordinary_active() &&
                       !silverfish::native_host_resume::ordinary_active())) return false;
        auto* type = actor->GetClassPrivate();
        for (auto* parent = type ? type->GetSuperClass() : nullptr; parent; parent = parent->GetSuperClass())
            if (parent->GetFName() == base_name && parent->GetPathName() == grenade_projectile_class)
                return reflected::live(actor) && !actor->HasAnyFlags(U::RF_WasLoaded) &&
                    reflected::flag(actor, STR("bActorIsBeingDestroyed")) == false;
        return false;
    }

    bool stock_lit_flare(U::AActor* actor)
    {
        auto* light = object(actor, STR("PointLight"));
        return reflected::field<U::FBoolProperty>(actor->GetClassPrivate(), STR("Lit")) &&
            reflected::owner(light) == actor && reflected::exact(light, STR("/Script/Engine.PointLightComponent"));
    }

    bool authoritative_throwable(U::AActor* actor)
    {
        return resident_listen_world(actor->GetWorld()) && explosion_authority(actor, actor->GetWorld());
    }

    bool replicated_guest_throwable(U::AActor* actor)
    {
        auto* role = reflected::member<U::FByteProperty>(actor, STR("Role"));
        return silverfish::native_guest_join::ordinary_active() && guest_network_world(actor->GetWorld()) &&
            role && role->GetPropertyValueInContainer(actor) == 1;
    }

    U::UObject* flare_capsule(U::AActor* actor)
    {
        auto* capsule = object(actor, STR("Capsule"));
        return reflected::exact(capsule, STR("/Script/Engine.CapsuleComponent")) &&
            capsule->GetOuterPrivate() == actor && object(actor, STR("RootComponent")) == capsule &&
            stock_lit_flare(actor) ? capsule : nullptr;
    }

    bool simulating_flare(U::UObject* capsule)
    {
        return reflected::read_bool(capsule, STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics")) == true;
    }

    bool landed_flare_replica(U::AActor* actor, U::UWorld* world)
    {
        auto* prop = reflected::member<U::FStructProperty>(actor, STR("ReplicatedMovement"));
        auto* type = prop ? prop->GetStruct().Get() : nullptr;
        if (type && type == reflected::find<U::UScriptStruct>(STR("/Script/Engine.RepMovement")))
            if (auto* physics = reflected::field<U::FBoolProperty>(type, STR("bRepPhysics")))
                return physics->GetPropertyValueInContainer(prop->ContainerPtrToValuePtr<void>(actor));
        // The exact server reference is published only once its stock capsule simulates.
        auto* connection = object(object(world, STR("NetDriver")), STR("ServerConnection"));
        return silverfish::native_stock_prop_motion::guest_runtime_reference(world, connection, actor) != 0;
    }

    void throwable_collision_off(U::AActor* actor)
    {
        reflected::Call collision{actor, STR("/Script/Engine.Actor:SetActorEnableCollision"), 1, 1};
        if (collision.set_bool(STR("bNewActorEnableCollision"), 0, false)) collision.invoke(actor);
    }

    bool enable_replica_flare_grip(U::AActor* actor, U::UObject* root)
    {
        auto* primitive = reflected::find<U::UClass>(STR("/Script/Engine.PrimitiveComponent"));
        if (!primitive) return false;
        const auto pieces = actor->K2_GetComponentsByClass(primitive);
        if (pieces.Num() < 3 || pieces.Num() > 12) return false;
        reflected::Call actor_collision{actor, STR("/Script/Engine.Actor:SetActorEnableCollision"), 1, 1};
        reflected::Call channels{root, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToAllChannels"), 1, 1};
        reflected::Call set_response{root, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
        reflected::Call overlap{root, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        reflected::Call notify{root, STR("/Script/Engine.PrimitiveComponent:SetNotifyRigidBodyCollision"), 1, 1};
        reflected::Call gravity{root, STR("/Script/Engine.PrimitiveComponent:SetEnableGravity"), 1, 1};
        reflected::Call enabled{root, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        reflected::Call read_enabled{root, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        reflected::Call simulate{root, STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"), 1, 1};
        auto* mode = read_enabled.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
        if (!actor_collision.set_bool(STR("bNewActorEnableCollision"), 0, true) ||
            !channels.param<U::FByteProperty>(STR("NewResponse"), 0, 1) ||
            !set_response.param<U::FByteProperty>(STR("Channel"), 0, 1) ||
            !set_response.param<U::FByteProperty>(STR("NewResponse"), 1, 1) ||
            !overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, false) ||
            !notify.set_bool(STR("bNewNotifyRigidBodyCollision"), 0, false) ||
            !gravity.set_bool(STR("bGravityEnabled"), 0, false) ||
            !enabled.param<U::FByteProperty>(STR("NewType"), 0, 1) || !mode ||
            !simulate.set_bool(STR("bSimulate"), 0, true)) return false;
        bool found_root = false;
        for (auto* piece : pieces)
        {
            if (!reflected::live(piece) || piece->GetOuterPrivate() != actor || reflected::owner(piece) != actor)
                return false;
            found_root |= piece == root;
        }
        if (!found_root) return false;
        throwable_collision_off(actor);
        for (auto* piece : pieces)
        {
            overlap.invoke(piece);
            notify.invoke(piece);
            channels.invoke(piece);
            if (piece != root) enabled.invoke(piece);
        }
        // The stock Camera trace sets ActorBeingLookedAt for Grab_Release_Object.
        // Leave every physics/overlap response inert so only the host handles ignition.
        set_response.copy_at(0, std::uint8_t{4}); // ECC_Camera
        set_response.copy_at(1, std::uint8_t{2}); // ECR_Block
        set_response.invoke(root);
        gravity.invoke(root);
        enabled.copy_at(0, std::uint8_t{3}); // QueryAndPhysics
        enabled.invoke(root);
        actor_collision.invoke(actor);
        if (!simulating_flare(root)) simulate.invoke(root);
        read_enabled.invoke(root);
        return simulating_flare(root) && mode->GetPropertyValueInContainer(read_enabled.data.data()) == 3;
    }

    void track_flare(std::array<BurningFlare, 32>& flares, U::AActor* actor)
    {
        const auto unused = std::ranges::find_if(flares, [actor](const auto& item) {
            return !item.actor.Get() || item.actor.Get() == actor;
        });
        if (unused != flares.end()) *unused = {actor};
    }

    void maintain_replica_flares(U::UWorld* world)
    {
        const auto now = Clock::now();
        if (world && now < next_flare_replica) return;
        next_flare_replica = now + std::chrono::milliseconds{250};
        for (auto& tracked : resident_flare_replicas)
        {
            auto* actor = U::Cast<U::AActor>(tracked.actor.Get());
            if (!reflected::live(actor)) tracked = {};
            else if (actor->GetWorld() != world || !replicated_guest_throwable(actor))
            {
                if (tracked.carry_ready) throwable_collision_off(actor);
                tracked = {};
            }
            else if (!tracked.carry_ready && reflected::flag(actor, STR("Lit")) == true)
            {
                auto* root = flare_capsule(actor);
                if (root && landed_flare_replica(actor, world))
                {
                    if (enable_replica_flare_grip(actor, root)) tracked.carry_ready = true;
                    else
                    {
                        throwable_collision_off(actor);
                        tracked = {};
                    }
                }
            }
        }
    }

    void publish_throwable_actor(U::AActor* actor)
    {
        reflected::Call replicate{actor, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
        reflected::Call movement{actor, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
        auto* frequency = reflected::member<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!replicate.set_bool(STR("bInReplicates"), 0, true) ||
            !movement.set_bool(STR("bInReplicateMovement"), 0, true) || !frequency) return;
        if (reflected::flag(actor, STR("bReplicates")) == false) replicate.invoke(actor);
        if (reflected::flag(actor, STR("bReplicateMovement")) == false) movement.invoke(actor);
        frequency->SetPropertyValueInContainer(actor, 20.f);
        reflected::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    void prepare_throwable(U::AActor* actor)
    {
        if (!stock_throwable_actor(actor)) return;
        if (authoritative_throwable(actor)) publish_throwable_actor(actor);
        else if (replicated_guest_throwable(actor))
        {
            throwable_collision_off(actor);
            if (auto* fuse = reflected::member<U::FFloatProperty>(actor, STR("FuseTime"));
                fuse && actor->GetClassPrivate()->GetPathName() != thrown_bolt_class)
                fuse->SetPropertyValueInContainer(actor, 86400.f);
        }
    }

    void finish_throwable(U::AActor* actor)
    {
        if (!stock_throwable_actor(actor)) return;
        if (authoritative_throwable(actor))
        {
            publish_throwable_actor(actor);
            if (flare_capsule(actor)) track_flare(resident_burning_flares, actor);
        }
        else if (replicated_guest_throwable(actor))
        {
            throwable_collision_off(actor);
            for (const auto field : {STR("ProjectileMovement"), STR("RotatingMovement")})
            {
                auto* component = object(actor, field);
                if (reflected::owner(component) == actor)
                    reflected::invoke_empty(component, STR("/Script/Engine.ActorComponent:Deactivate"));
            }
            if (flare_capsule(actor)) track_flare(resident_flare_replicas, actor);
            if (actor->GetClassPrivate()->GetPathName() == thrown_bolt_class)
            {
                auto* mesh = object(actor, STR("DisplayMesh"));
                if (reflected::owner(mesh) != actor) return;
                reflected::Call owner{mesh, STR("/Script/Engine.PrimitiveComponent:SetOnlyOwnerSee"), 1, 1};
                reflected::Call other{mesh, STR("/Script/Engine.PrimitiveComponent:SetOwnerNoSee"), 1, 1};
                reflected::Call hidden{mesh, STR("/Script/Engine.SceneComponent:SetHiddenInGame"), 2, 2};
                if (owner.set_bool(STR("bNewOnlyOwnerSee"), 0, false)) owner.invoke(mesh);
                if (other.set_bool(STR("bNewOwnerNoSee"), 0, false)) other.invoke(mesh);
                if (hidden.set_bool(STR("NewHidden"), 0, false) &&
                    hidden.set_bool(STR("bPropagateToChildren"), 1, false)) hidden.invoke(mesh);
                reflected::set_visible(mesh, true);
            }
        }
    }

    void retire_finished_flares(U::UWorld* world)
    {
        const auto now = Clock::now();
        if (now < next_flare_retirement) return;
        next_flare_retirement = now + std::chrono::milliseconds{250};
        const auto faded = [](U::AActor* actor, const U::TCHAR* field) {
            auto* light = object(actor, field);
            if (!reflected::owner(light)) return true;
            auto* intensity = reflected::member<U::FFloatProperty>(light, STR("Intensity"));
            return reflected::owner(light) == actor && intensity && intensity->GetPropertyValueInContainer(light) <= .001f;
        };
        for (auto& tracked : resident_burning_flares)
        {
            auto* actor = U::Cast<U::AActor>(tracked.actor.Get());
            if (!reflected::live(actor) || actor->GetWorld() != world) tracked = {};
            else if (!tracked.carry_ready && reflected::flag(actor, STR("Lit")) == true &&
                     simulating_flare(flare_capsule(actor)))
            {
                tracked.carry_ready = true;
                silverfish::native_stock_prop_motion::observe_stock_loot_birth(world, actor);
            }
            else if (reflected::flag(actor, STR("Lit")) == false &&
                     faded(actor, STR("PointLight")) && faded(actor, STR("PointLight1")))
            {
                tracked = {};
                if (authoritative_throwable(actor)) actor->K2_DestroyActor();
            }
        }
    }
