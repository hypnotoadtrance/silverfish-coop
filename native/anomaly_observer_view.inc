    constexpr auto observer_material = STR("/Game/Assets/Materials/Mat_Observer.Mat_Observer");
    constexpr auto observer_mid_type = STR("/Script/Engine.MaterialInstanceDynamic");
    constexpr auto observer_target_point = STR("/Script/Engine.TargetPoint");
    constexpr double observer_reference_height = 524288.;
    constexpr int observer_opacity_levels = 65;
    constexpr int observer_reference_limit = observer_opacity_levels * observer_opacity_levels;
    constexpr std::size_t observer_view_limit = 32;
    using ObserverPoint = std::array<double, 3>;

    struct ResidentObserver
    {
        U::FWeakObjectPtr actor, marker, material, previous;
        std::array<U::FWeakObjectPtr, 3> source_materials;
        std::array<U::FWeakObjectPtr, 3> components;
        int last_sample{};
        double opacity{}, target{};
    };

    struct ResidentObserverState
    {
        U::FWeakObjectPtr world;
        bool host{}, recovered{};
        std::array<ResidentObserver, observer_view_limit> actors;
        std::array<U::FWeakObjectPtr, observer_view_limit> markers;
        Clock::time_point sampled, visual;
    };
    thread_local ResidentObserverState resident_observers;

    bool resident_observer_world(U::UWorld* world, bool host)
    {
        return observer_enabled && world &&
            (host ? resident_listen_world(world) : silverfish::native_guest_join::ordinary_active() && guest_network_world(world));
    }

    std::array<U::UObject*, 3> observer_meshes(U::AActor* actor)
    {
        std::array parts{object(actor, STR("Sphere1")), object(actor, STR("Sphere2")), object(actor, STR("Sphere3"))};
        if (std::ranges::any_of(parts, [actor](auto* part) {
                return !reflected::exact(part, STR("/Script/Engine.StaticMeshComponent")) ||
                    part->GetOuterPrivate() != actor || reflected::owner(part) != actor;
            })) return {};
        return parts;
    }

    U::UObject* observer_mesh_material(U::UObject* part)
    {
        reflected::Call get{part, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2, 0x10};
        if (!get.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !get.object(STR("ReturnValue"), 8, STR("/Script/Engine.MaterialInterface"), true)) return nullptr;
        get.invoke(part);
        return get.output(8);
    }

    bool observer_set_mesh_material(U::UObject* part, U::UObject* material)
    {
        reflected::Call set{part, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2, 0x10};
        if (!set.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !set.object(STR("Material"), 8, STR("/Script/Engine.MaterialInterface"))) return false;
        set.copy_at(8, material);
        set.invoke(part);
        return observer_mesh_material(part) == material;
    }

    void retire_observer(ResidentObserver& entry)
    {
        auto* actor = U::Cast<U::AActor>(entry.actor.Get());
        auto* world = U::Cast<U::UWorld>(resident_observers.world.Get());
        if (auto* marker = U::Cast<U::AActor>(entry.marker.Get());
            resident_observers.host && reflected::live_actor(marker, world) &&
            reflected::exact(marker, observer_target_point) && explosion_authority(marker, world))
            marker->K2_DestroyActor();
        auto* instance = entry.material.Get();
        if (reflected::live_actor(actor, world) && instance && object(actor, STR("DynamicMat")) == instance)
        {
            auto* field = property<U::FObjectProperty>(actor, STR("DynamicMat"));
            for (std::size_t i = 0; i < entry.components.size(); ++i)
            {
                auto* part = entry.components[i].Get();
                if (reflected::owner(part) == actor && observer_mesh_material(part) == instance)
                    observer_set_mesh_material(part, entry.source_materials[i].Get());
            }
            field->SetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(actor), entry.previous.Get());
        }
        if (actor)
            for (auto& target : observer_targets)
                if (target.actor.Get() == actor) target = {};
        entry = {};
    }

    void clear_resident_observer_state()
    {
        for (auto& entry : resident_observers.actors) retire_observer(entry);
        resident_observers = {};
    }

    void qualify_observer_scope(U::UWorld* world, bool host)
    {
        if (resident_observers.world.Get() == world && resident_observers.host == host) return;
        clear_resident_observer_state();
        resident_observers.world = world;
        resident_observers.host = host;
    }

    void remember_resident_observer(U::AActor* actor, U::UWorld* world, bool host)
    {
        if (!actual_observer(actor) || !resident_observer_world(world, host) ||
            !reflected::live_actor(actor, world) || !silverfish::native_zone::visible_actor_level(actor, world) ||
            (host ? !explosion_authority(actor, world) : !resident_trap_replica(actor))) return;
        qualify_observer_scope(world, host);
        if (std::ranges::any_of(resident_observers.actors, [actor](const auto& entry) { return entry.actor.Get() == actor; }))
            return;
        const auto slot = std::ranges::find_if(resident_observers.actors,
            [](const auto& entry) { return !entry.actor.Get(); });
        if (slot == resident_observers.actors.end()) return;
        retire_observer(*slot);
        slot->actor = actor;
    }

    int observer_marker_sample(U::AActor* marker)
    {
        if (!reflected::exact(marker, observer_target_point) || marker->HasAnyFlags(U::RF_WasLoaded)) return 0;
        const auto offset = marker->K2_GetActorLocation().Z() - observer_reference_height;
        const auto sample = std::round(offset);
        if (!std::isfinite(offset) || sample < 1 || sample > observer_reference_limit ||
            std::abs(sample - offset) >= .25) return 0;
        return static_cast<int>(sample);
    }

    void remember_resident_observer_marker(U::AActor* marker)
    {
        static const U::FName leaf{STR("TargetPoint"), U::FNAME_Add};
        auto* type = marker ? marker->GetClassPrivate() : nullptr;
        if (!type || type->GetFName() != leaf || !silverfish::native_guest_join::ordinary_active() ||
            !observer_marker_sample(marker)) return;
        auto* world = marker->GetWorld();
        if (!resident_observer_world(world, false) || !resident_trap_replica(marker)) return;
        qualify_observer_scope(world, false);
        const auto found = std::ranges::find_if(resident_observers.markers, [marker](const auto& prior) {
            return prior.Get() == marker || !prior.Get();
        });
        if (found != resident_observers.markers.end()) *found = marker;
    }

    std::optional<float> observer_opacity(U::UObject* material)
    {
        const U::FName name{STR("Opacity"), U::FNAME_Find};
        reflected::Call get{material, STR("/Script/Engine.MaterialInstanceDynamic:K2_GetScalarParameterValue"), 2, 12};
        auto* value = get.param<U::FFloatProperty>(STR("ReturnValue"), 8, sizeof(float), true);
        if (name.IsNone() || !value || !get.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName))) return {};
        get.copy_at(0, name);
        get.invoke(material);
        const auto amount = value->GetPropertyValueInContainer(get.data.data());
        return amount >= 0.f && amount <= 1.f ? std::optional{amount} : std::nullopt;
    }

    bool set_observer_opacity(U::UObject* material, double value)
    {
        const U::FName name{STR("Opacity"), U::FNAME_Find};
        reflected::Call set{material, STR("/Script/Engine.MaterialInstanceDynamic:SetScalarParameterValue"), 2, 12};
        if (name.IsNone() || !set.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !set.param<U::FFloatProperty>(STR("Value"), 8, sizeof(float))) return false;
        set.copy_at(0, name);
        set.copy_at(8, static_cast<float>(value));
        set.invoke(material);
        return true;
    }

    bool create_observer_view(ResidentObserver& entry, U::AActor* actor)
    {
        const auto parts = observer_meshes(actor);
        auto* slot = property<U::FObjectProperty>(actor, STR("DynamicMat"));
        auto* parent = reflected::find(observer_material);
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetMaterialLibrary"));
        reflected::Call create{library, STR("/Script/Engine.KismetMaterialLibrary:CreateDynamicMaterialInstance"),
            5, 0x28, true};
        const auto* flags = create.param<U::FEnumProperty>(STR("CreationFlags"), 0x18, 1);
        if (!parts.front() || !slot || slot->GetPropertyClass().Get() != reflected::find<U::UClass>(observer_mid_type) ||
            !reflected::exact(parent, STR("/Script/Engine.Material")) ||
            !create.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !create.object(STR("Parent"), 8, STR("/Script/Engine.MaterialInterface")) ||
            !create.param<U::FNameProperty>(STR("OptionalName"), 0x10, sizeof(U::FName)) ||
            !flags || flags->GetEnum().Get() != reflected::find<U::UEnum>(STR("/Script/Engine.EMIDCreationFlags")) ||
            !create.object(STR("ReturnValue"), 0x20, observer_mid_type, true)) return false;
        create.copy_at(0, actor);
        create.copy_at(8, parent);
        create.copy_at(0x10, U::FName{});
        create.copy_at(0x18, std::uint8_t{1});
        create.invoke(library);
        auto* material = create.output(0x20);
        if (!reflected::exact(material, observer_mid_type) || object(material, STR("Parent")) != parent) return false;
        entry.previous = object(actor, STR("DynamicMat"));
        entry.material = material;
        slot->SetObjectPropertyValue(slot->ContainerPtrToValuePtr<void>(actor), material);
        for (std::size_t i = 0; i < parts.size(); ++i)
        {
            entry.components[i] = parts[i];
            entry.source_materials[i] = observer_mesh_material(parts[i]);
            if (!observer_set_mesh_material(parts[i], material))
            {
                retire_observer(entry);
                entry.actor = actor;
                return false;
            }
        }
        return true;
    }

    void publish_observer_opacity(ResidentObserver& entry, U::AActor* actor, U::UWorld* world)
    {
        auto* instance = object(actor, STR("DynamicMat"));
        if (!reflected::exact(instance, observer_mid_type) || !reflected::exact(object(instance, STR("Parent")),
                STR("/Script/Engine.Material")) || object(instance, STR("Parent"))->GetPathName() != observer_material)
            return;
        const auto opacity = observer_opacity(instance);
        auto* target = property<U::FDoubleProperty>(actor, STR("OpacityTarget"));
        const double wanted = target ? target->GetPropertyValueInContainer(actor) : -1.;
        if (!opacity || !(wanted >= 0. && wanted <= 1.)) return;
        const auto levels = observer_opacity_levels - 1;
        const auto sample = 1 + static_cast<int>(std::lround(*opacity * levels)) * observer_opacity_levels +
            static_cast<int>(std::lround(wanted * levels));
        auto* marker = U::Cast<U::AActor>(entry.marker.Get());
        if (!reflected::live_actor(marker, world))
        {
            marker = silverfish::native_stock_actor_reference::spawn(world, actor, observer_reference_height + sample);
            if (!marker) return;
            if (auto* frequency = property<U::FFloatProperty>(marker, STR("NetUpdateFrequency")))
                frequency->SetPropertyValueInContainer(marker, 5.f);
            if (!silverfish::native_stock_actor_reference::publish(marker))
            {
                marker->K2_DestroyActor();
                return;
            }
            entry.marker = marker;
            entry.last_sample = sample;
        }
        else if (entry.last_sample != sample && object(marker, STR("Owner")) == actor && observer_marker_sample(marker))
        {
            const auto point = marker->K2_GetActorLocation();
            if (silverfish::native_actor_pose::set_location_rotation(
                    marker, {point.X(), point.Y(), observer_reference_height + sample}, {0., 0., 0.}))
            {
                entry.last_sample = sample;
                reflected::invoke_empty(marker, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
        }
    }

    bool clear_observer_sight(U::AActor* actor, U::AActor* pawn, const ObserverPoint& eye, const ObserverPoint& point)
    {
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* method = reflected::find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        auto* context = reflected::field<U::FObjectProperty>(method, STR("WorldContextObject"));
        auto* start = reflected::field<U::FStructProperty>(method, STR("Start"));
        auto* end = reflected::field<U::FStructProperty>(method, STR("End"));
        auto* channel = reflected::field<U::FByteProperty>(method, STR("TraceChannel"));
        auto* complex = reflected::field<U::FBoolProperty>(method, STR("bTraceComplex"));
        auto* self = reflected::field<U::FBoolProperty>(method, STR("bIgnoreSelf"));
        auto* ignore = reflected::field<U::FArrayProperty>(method, STR("ActorsToIgnore"));
        auto* member = ignore ? U::CastField<U::FObjectProperty>(ignore->GetInner()) : nullptr;
        auto* hit = reflected::field<U::FStructProperty>(method, STR("OutHit"));
        auto* result = reflected::field<U::FBoolProperty>(method, STR("ReturnValue"));
        auto* vector = reflected::find<U::UScriptStruct>(drum_vector_type);
        alignas(16) std::array<std::byte, 512> data{};
        if (!reflected::valid(library) || !method || method->GetOuterPrivate() != library->GetClassPrivate() ||
            !method->HasAnyFunctionFlags(U::FUNC_Native) || !method->HasAnyFunctionFlags(U::FUNC_Static) ||
            method->GetNumParms() != 13 || method->GetParmsSize() > data.size() || !context || !channel || !complex ||
            !self || !member || member->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor")) ||
            !hit || hit->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !result || result != method->GetReturnProperty() || !vector || !start || !end ||
            start->GetStruct().Get() != vector || end->GetStruct().Get() != vector ||
            start->GetSize() != sizeof(eye) || end->GetSize() != sizeof(point)) return false;
        ignore->InitializeValue_InContainer(data.data());
        hit->InitializeValue_InContainer(data.data());
        U::FScriptArrayHelper ignored(ignore, ignore->ContainerPtrToValuePtr<void>(data.data()));
        member->SetObjectPropertyValue(ignored.GetRawPtr(ignored.AddValue()), pawn);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data.data()), actor);
        channel->SetPropertyValueInContainer(data.data(), 0);
        complex->SetPropertyValueInContainer(data.data(), true);
        self->SetPropertyValueInContainer(data.data(), true);
        std::memcpy(start->ContainerPtrToValuePtr<void>(data.data()), eye.data(), sizeof(eye));
        std::memcpy(end->ContainerPtrToValuePtr<void>(data.data()), point.data(), sizeof(point));
        library->ProcessEvent(method, data.data());
        const bool clear = !result->GetPropertyValueInContainer(data.data());
        hit->DestroyValue_InContainer(data.data());
        ignore->DestroyValue_InContainer(data.data());
        return clear;
    }

    std::optional<double> observer_gaze(U::AActor* actor, U::AActor* pawn, U::UWorld* world,
        const ObserverPoint& point, double maximum)
    {
        if (!reflected::live_actor(pawn, world) || reflected::flag(pawn, STR("Dead")) != false) return {};
        const auto body = pawn->K2_GetActorLocation();
        const double distance = std::hypot(point[0] - body.X(), point[1] - body.Y(), point[2] - body.Z());
        if (!(distance < maximum && distance <= 2000.)) return {};
        auto* camera = object(pawn, STR("Camera"));
        if (!reflected::exact(camera, STR("/Script/Engine.CameraComponent")) || reflected::owner(camera) != pawn) return {};
        const auto eye = component_point(camera);
        ObserverPoint forward{};
        reflected::Call facing{camera, STR("/Script/Engine.SceneComponent:GetForwardVector"), 1, sizeof(forward)};
        const auto* value = facing.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(forward), true);
        if (!eye || !value || value->GetStruct().Get() != reflected::find<U::UScriptStruct>(drum_vector_type)) return {};
        facing.invoke(camera);
        std::memcpy(forward.data(), facing.data.data(), sizeof(forward));
        const ObserverPoint ray{point[0] - (*eye)[0], point[1] - (*eye)[1], point[2] - (*eye)[2]};
        const auto length = std::hypot(ray[0], ray[1], ray[2]);
        const auto dot = forward[0] * ray[0] + forward[1] * ray[1] + forward[2] * ray[2];
        if (!(length > 1. && dot / length > distance / std::hypot(distance, 2500.)) ||
            !clear_observer_sight(actor, pawn, *eye, point)) return {};
        return distance;
    }

    void offer_to_resident_observer(U::UWorld* world, U::UObject* thrower, U::AActor* item, U::UObject* box,
                                    const ObserverPoint& direction)
    {
        auto* stock = reflected::find<U::UFunction>(
            STR("/Game/Classes/Anomalies/Observers_BP.Observers_BP_C:TryCatchItem"));
        auto* input = reflected::field<U::FObjectProperty>(stock, STR("InputPin"));
        auto* aim = reflected::field<U::FStructProperty>(stock, STR("InputPin2"));
        constexpr auto parameter_size = sizeof(void*) + sizeof(ObserverPoint);
        const auto parameter = [](const U::FProperty* field, int offset, int size) {
            return field && field->GetOffset_Internal() == offset && field->GetSize() == size &&
                field->HasAnyPropertyFlags(U::CPF_Parm) && !field->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
        };
        if (!reflected::live(stock) || stock->GetReturnProperty() || stock->GetNumParms() != 2 ||
            stock->GetParmsSize() != parameter_size || stock->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !parameter(input, 0, sizeof(void*)) || !parameter(aim, sizeof(void*), sizeof(direction)) ||
            input->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor")) ||
            aim->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector"))) return;

        const auto point = item->K2_GetActorLocation();
        const U::FWeakObjectPtr source{item};
        for (auto& entry : resident_observers.actors)
        {
            auto* observer = U::Cast<U::AActor>(entry.actor.Get());
            if (!reflected::live_actor(observer, world) || !actual_observer(observer) ||
                !explosion_authority(observer, world) || stock->GetOuterPrivate() != observer->GetClassPrivate() ||
                reflected::live(object(observer, STR("GrabbedComponent")))) continue;

            const auto at = observer->K2_GetActorLocation();
            const auto x = at.X() - point.X(), y = at.Y() - point.Y(), z = at.Z() - point.Z();
            if (!(x * x + y * y + z * z < 8000. * 8000.)) continue;
            auto* player = property<U::FObjectProperty>(observer, STR("As Player FP"));
            auto* player_type = player ? player->GetPropertyClass().Get() : nullptr;
            if (!player_type || player->GetArrayDim() != 1 || !thrower->IsA(player_type)) continue;
            alignas(16) std::array<std::byte, parameter_size> args{};
            auto* packed = args.data();
            input->SetObjectPropertyValue(input->ContainerPtrToValuePtr<void>(packed), item);
            std::memcpy(aim->ContainerPtrToValuePtr<void>(packed), direction.data(), sizeof(direction));
            {
                // Stock ignores this pawn during its catch sweep. Use the admitted thrower for the replay.
                const U::FWeakObjectPtr prior{object(observer, STR("As Player FP"))};
                const auto restore = [lifetime = U::FWeakObjectPtr{observer}, player, prior, thrower](U::AActor* current) {
                    if (lifetime.Get() == current && object(current, STR("As Player FP")) == thrower)
                        player->SetObjectPropertyValue(player->ContainerPtrToValuePtr<void>(current), prior.Get());
                };
                const std::unique_ptr<U::AActor, decltype(restore)> scope{observer, restore};
                player->SetObjectPropertyValue(player->ContainerPtrToValuePtr<void>(observer), thrower);
                observer->ProcessEvent(stock, packed);
            }
            if (source.Get() != item ||
                (entry.actor.Get() == observer && object(observer, STR("GrabbedComponent")) == box)) break;
        }
    }

    void maintain_resident_observer_guest(U::UWorld* world)
    {
        if (!resident_observer_world(world, false)) return;
        qualify_observer_scope(world, false);
        const auto now = Clock::now();
        if (!resident_observers.recovered)
        {
            if (auto* type = reflected::find<U::UClass>(observer_target_point))
            {
                std::vector<U::AActor*> existing;
                U::UGameplayStatics::GetAllActorsOfClass(world, type, existing);
                for (auto* marker : existing) remember_resident_observer_marker(marker);
            }
            resident_observers.recovered = true;
        }
        for (auto& candidate : resident_observers.markers)
        {
            auto* marker = U::Cast<U::AActor>(candidate.Get());
            if (!marker) continue;
            auto* actor = U::Cast<U::AActor>(object(marker, STR("Owner")));
            if (!actor) continue;
            candidate.Reset();
            if (!actual_observer(actor) || actor->GetWorld() != world || !resident_trap_replica(actor)) continue;
            remember_resident_observer(actor, world, false);
            const auto found = std::ranges::find_if(resident_observers.actors, [actor](const auto& entry) {
                return entry.actor.Get() == actor;
            });
            if (found != resident_observers.actors.end() && !found->marker.Get()) found->marker = marker;
        }
        const auto dt = std::chrono::duration<double>(now - resident_observers.visual).count();
        resident_observers.visual = now;
        for (auto& entry : resident_observers.actors)
        {
            auto* actor = U::Cast<U::AActor>(entry.actor.Get());
            if (!reflected::live_actor(actor, world))
            {
                if (entry.marker.Get() || entry.material.Get()) retire_observer(entry);
                continue;
            }
            auto* marker = U::Cast<U::AActor>(entry.marker.Get());
            const auto sample = object(marker, STR("Owner")) == actor ? observer_marker_sample(marker) : 0;
            if (!sample) continue;
            if (!entry.material.Get() && !create_observer_view(entry, actor)) continue;
            const auto before = entry.opacity;
            if (entry.last_sample != sample)
            {
                entry.last_sample = sample;
                entry.opacity = static_cast<double>((sample - 1) / observer_opacity_levels) / (observer_opacity_levels - 1);
                entry.target = static_cast<double>((sample - 1) % observer_opacity_levels) / (observer_opacity_levels - 1);
                set_observer_opacity(entry.material.Get(), entry.opacity);
            }
            else if (std::abs(before - entry.target) > .001)
            {
                entry.opacity = std::lerp(before, entry.target, std::clamp(dt * 5., 0., 1.));
                set_observer_opacity(entry.material.Get(), entry.opacity);
            }
        }
    }
