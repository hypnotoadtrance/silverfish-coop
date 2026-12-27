    constexpr auto consumable_base = STR("/Game/Classes/Items/Consumable_Master_BP.Consumable_Master_BP_C");
    constexpr auto consumable_begin = STR("/Game/Classes/Items/Consumable_Master_BP.Consumable_Master_BP_C:Use_Item_Primary");
    constexpr std::string_view honey_egg = "/Game/Classes/Items/Item_HoneyEgg.Item_HoneyEgg_C";

    bool use_coordinates(const Vector& values, double limit)
    {
        return std::ranges::all_of(values, [limit](double value) {
            return std::isfinite(value) && std::abs(value) <= limit;
        });
    }

    U::UObject* consumable_defaults(U::UClass* type)
    {
        auto* base = reflect::find<U::UClass>(consumable_base);
        auto* generated = reflect::find<U::UClass>(STR("/Script/Engine.BlueprintGeneratedClass"));
        if (!type || !base || !generated || type == base || !type->IsChildOf(base) ||
            type->GetClassPrivate() != generated) return nullptr;
        auto* defaults = type->GetClassDefaultObject().Get();
        return reflect::valid(defaults) && defaults->GetClassPrivate() == type &&
            defaults->HasAnyFlags(U::RF_ClassDefaultObject) ? defaults : nullptr;
    }

    U::UObject* consumable_mesh(U::UClass* type, U::UObject* defaults)
    {
        auto* base = reflect::find<U::UClass>(consumable_base);
        if (!base) return nullptr;
        for (unsigned depth = 0; type && depth < 32; ++depth, type = type->GetSuperClass())
        {
            const auto path = type->GetPathName() + STR(":DisplayMesh_GEN_VARIABLE");
            auto* component = reflect::find(path.c_str());
            if (is_a(component, static_component) && component->GetOuterPrivate() == type) return component;
            if (!depth)
                if (auto* component = object(defaults, STR("DisplayMesh")); is_a(component, static_component))
                    return component;
            if (type == base) break;
        }
        return nullptr;
    }

    std::optional<Vector> stock_use_rotation(const U::FQuat::As500Plus& rotation)
    {
        constexpr auto path = STR("/Script/Engine.KismetMathLibrary:Quat_Rotator");
        constexpr auto quat = STR("/Script/CoreUObject.Quat");
        auto* library = reflect::find(STR("/Script/Engine.Default__KismetMathLibrary"));
        auto* function = reflect::find<U::UFunction>(path);
        reflect::Call call{library, path, 2, function ? static_cast<std::size_t>(function->GetParmsSize()) : 0, true};
        const auto* result = call.param<U::FStructProperty>(STR("ReturnValue"), sizeof(rotation), sizeof(Vector), true);
        if (!result || result->GetStruct().Get() != reflect::find<U::UScriptStruct>(rotator_struct) ||
            !call.structure(STR("Q"), 0, sizeof(rotation), quat)) return {};
        call.copy_at(0, rotation);
        call.invoke(library);
        return *result->ContainerPtrToValuePtr<Vector>(call.data.data());
    }

    std::optional<Pose> stock_use_pose(U::UObject* defaults)
    {
        auto* transform = property<U::FStructProperty>(defaults, STR("Anim_Trans"));
        if (!transform || transform->GetSize() != sizeof(Transform) ||
            transform->GetStruct().Get() != reflect::find<U::UScriptStruct>(transform_struct)) return {};
        const auto* data = transform->ContainerPtrToValuePtr<Transform>(defaults);
        const auto& t = data->Translation;
        const auto& s = data->Scale3D;
        const auto orientation = stock_use_rotation(data->Rotation);
        const Vector position{t.X, t.Y, t.Z}, scale{s.X, s.Y, s.Z};
        if (!orientation || !use_coordinates(position, 500.) || !use_coordinates(*orientation, 360.) ||
            !use_coordinates(scale, 50.) || std::ranges::any_of(scale, [](double v) { return std::abs(v) < .0001; }))
            return {};
        return Pose{position, *orientation, scale};
    }

    bool scale_honey_egg(U::UObject* component, U::UObject* display_mesh, Pose& pose)
    {
        struct Bounds { Vector origin, extent; double radius; };
        Call mesh_bounds{display_mesh, STR("/Script/Engine.StaticMesh:GetBounds"), 1};
        Call scale{component, STR("/Script/Engine.SceneComponent:K2_GetComponentScale"), 1};
        const auto bounds = mesh_bounds.structure_result<Bounds>(STR("/Script/CoreUObject.BoxSphereBounds"));
        const auto world_scale = scale.structure_result<Vector>(vector_struct);
        if (!bounds || !world_scale || !use_coordinates(bounds->extent, 1e5) || !use_coordinates(*world_scale, 1e3))
            return false;
        double largest = 0;
        for (std::size_t axis = 0; axis < 3; ++axis)
            largest = std::max(largest, 2 * std::abs(bounds->extent[axis] * (*world_scale)[axis]));
        if (largest < .01) return false;
        for (auto& axis : pose.scale) axis *= 10. / largest;
        return use_coordinates(pose.scale, 50.);
    }

    bool play_item_sound(U::UObject* listener, U::UObject* sound, const Vector& origin, U::UObject* attenuation = nullptr)
    {
        auto* statics = reflect::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflect::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!is_a(sound, STR("/Script/Engine.SoundBase")) ||
            !play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !play.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) ||
            !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_struct) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(Vector), rotator_struct) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float)) ||
            (attenuation && !play.object(STR("AttenuationSettings"), 0x50, STR("/Script/Engine.SoundAttenuation")))) return false;
        play.copy_at(0, listener);
        play.copy_at(8, sound);
        play.copy_at(0x10, origin);
        play.copy_at(0x40, 1.f);
        play.copy_at(0x44, 1.f);
        if (attenuation) play.copy_at(0x50, attenuation);
        play.invoke(statics);
        return true;
    }

    struct UseProp
    {
        U::FWeakObjectPtr world, pawn, body, prop;
        std::string visit;
        std::int32_t player_id{-1};
        Pose authored;
        double duration{};
        Clock::time_point start;
        std::vector<U::FWeakObjectPtr> hidden;
        U::FWeakObjectPtr hidden_mount;
        bool oral{}, unsupported{};
        ArmPose layer;
        arms::V mesh_center{};
    };

    thread_local std::array<UseProp, 4> consumables;
    thread_local UseProp local_consumable;
    thread_local U::FWeakObjectPtr local_use_sound;
    thread_local std::array<U::FWeakObjectPtr, 16> observed_consumables;
    thread_local std::size_t next_consumable{};

    void stop_use(UseProp& use)
    {
        auto* pawn = U::Cast<U::AActor>(use.pawn.Get());
        auto* world = U::Cast<U::UWorld>(use.world.Get());
        if (reflect::live(world) && reflect::live_actor(pawn, world))
        {
            release_pose(use.layer, pawn, use.body.Get());
            if (auto* prop = use.prop.Get()) retire_component(prop, pawn);
            for (auto& weak : use.hidden)
                if (auto* piece = weak.Get(); reflect::owner(piece) == pawn)
                    reflect::set_visible(piece, true);
        }
        use = {};
    }

    void hide_equipment(UseProp& use)
    {
        const auto held = views.find(use.player_id);
        if (held == views.end() || held->second.world.Get() != use.world.Get() ||
            held->second.visit != use.visit || held->second.pawn.Get() != use.pawn.Get() ||
            held->second.body.Get() != use.body.Get() || held->second.components.empty()) return;
        auto* mount = held->second.components.front().Get();
        if (!mount || use.hidden_mount.Get() == mount) return;
        use.hidden_mount = mount;
        std::erase_if(use.hidden, [](const auto& piece) { return !piece.Get(); });
        for (const auto& weak : held->second.components)
        {
            auto* piece = weak.Get();
            if (reflect::owner(piece) == use.pawn.Get() && reflect::flag(piece, STR("bVisible")) == true &&
                reflect::set_visible(piece, false) &&
                std::ranges::none_of(use.hidden, [piece](const auto& known) { return known.Get() == piece; }))
                use.hidden.push_back(weak);
        }
    }

    bool position_use(UseProp& use, double elapsed, U::UObject* head_pivot = nullptr)
    {
        // These are the three eased DisplayMesh moves in Consumable_Master_BP.
        const auto ease = [](double fraction) {
            fraction = std::clamp(fraction, 0., 1.);
            return fraction <= .5 ? 2 * fraction * fraction : 1 - 2 * (1 - fraction) * (1 - fraction);
        };
        auto pose = use.authored;
        // The remote socket follows the animated hand. Camera-relative
        // offsets (including the 100 cm hide move) belong to first person.
        if (use.player_id >= 0)
        {
            const auto lift = ease(elapsed / .3) * (1. - ease((elapsed - .3 - use.duration) / .5));
            auto* pawn = U::Cast<U::AActor>(use.pawn.Get());
            auto* body = use.body.Get();
            if (!pawn || !body || reflect::owner(body) != pawn) return false;
            if (use.oral && !use.unsupported && lift > .001)
            {
                if (!reflect::live(head_pivot) || reflect::owner(head_pivot) != pawn ||
                    object(head_pivot, STR("AttachParent")) != body) return false;
                Call origin{head_pivot, STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"), 1};
                const auto face = origin.structure_result<Transform>(transform_struct);
                // The stock gun-handling sequence moves both hands past the
                // eyes. Keep the walking pose and raise just the eating hand.
                if (face && guide_hands(use.layer, pawn, body, *face, lift, {19., 10., -18.}, {}))
                {
                    Call grip{body, STR("/Script/Engine.SceneComponent:GetSocketLocation"), 2};
                    if (!grip.fname(STR("InSocketName"), literal(STR("Weapon_Socket01")))) return false;
                    const auto hand = grip.structure_result<Vector>(vector_struct);
                    Call transform{use.prop.Get(), STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"), 1};
                    const auto prop = transform.structure_result<Transform>(transform_struct);
                    if (!hand || !prop || !use_coordinates(*hand, 1e7)) return false;
                    const auto& size = prop->Scale3D;
                    const auto& center = use.mesh_center;
                    const auto offset = arms::rotate(prop->Rotation, {size.X*center.X, size.Y*center.Y, size.Z*center.Z});
                    const auto mouth = arms::plus(face->Translation, arms::rotate(face->Rotation, {23., 4., -11.}));
                    const auto goal = arms::minus(mouth, offset);
                    const Vector target{goal.X, goal.Y, goal.Z};
                    if (!use_coordinates(target, 1e7) || std::hypot((*hand)[0]-goal.X, (*hand)[1]-goal.Y,
                        (*hand)[2]-goal.Z) >= 160.) return false;
                    Vector at{};
                    for (std::size_t i = 0; i < at.size(); ++i) at[i] = std::lerp((*hand)[i], target[i], lift);
                    Call move_to{use.prop.Get(), STR("/Script/Engine.SceneComponent:K2_SetWorldLocation"), 4};
                    return move_to.structure(STR("NewLocation"), vector_struct, at) &&
                        move_to.boolean(STR("bSweep"), false) && move_to.boolean(STR("bTeleport"), true) && move_to.run();
                }
                release_pose(use.layer, pawn, body);
                // A lowering pair of binoculars may still cover the body.
                use.unsupported = reflect::flag(body, STR("bVisible")) == true;
            }
            else if (use.layer.covered) release_pose(use.layer, pawn, body);
            pose.location = {0., 0., 4. * lift};
            pose.rotation[0] += 18. * lift;
        }
        else if (elapsed < .3)
        {
            const auto lift = ease(elapsed / .3);
            for (auto& axis : pose.location) axis *= lift;
            for (auto& angle : pose.rotation) angle *= lift;
        }
        else if (elapsed < .3 + use.duration)
            pose.location[2] += 10 * ease((elapsed - .3) / use.duration);
        else
        {
            const auto lower = ease((elapsed - .3 - use.duration) / .5);
            pose.location = {std::lerp(pose.location[0], 0., lower), std::lerp(pose.location[1], 0., lower),
                std::lerp(pose.location[2] + 10, -100., lower)};
        }
        auto* prop = use.prop.Get();
        Call placement{prop, STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation"), 5};
        return placement.structure(STR("NewLocation"), vector_struct, pose.location) &&
            placement.structure(STR("NewRotation"), rotator_struct, pose.rotation) &&
            placement.boolean(STR("bSweep"), false) && placement.boolean(STR("bTeleport"), true) && placement.run();
    }

    bool mount_use_prop(UseProp& slot, U::UWorld* world, U::AActor* pawn, U::UObject* parent, U::FName socket,
        std::string_view visit, std::int32_t id, U::UClass* type, U::UObject* defaults, std::string_view item,
        double maximum_duration)
    {
        auto* time = property<U::FNumericProperty>(defaults, STR("UseTime"));
        auto duration = time && time->IsFloatingPoint()
            ? time->GetFloatingPointPropertyValue(time->ContainerPtrToValuePtr<void>(defaults)) : 0.;
        if (id >= 0 && duration == 0.) duration = .5;
        auto pose = stock_use_pose(defaults);
        auto* authored = consumable_mesh(type, defaults);
        auto* display_mesh = object(authored, STR("StaticMesh"));
        if (!pose || !is_a(display_mesh, STR("/Script/Engine.StaticMesh")) ||
            !std::isfinite(duration) || duration <= 0 || duration > maximum_duration) return false;
        stop_use(slot);
        ComponentMount mount{pawn, parent};
        auto* prop = add_component(pawn, parent, socket, static_component, true);
        if (!prop) return false;
        mount.component = prop;
        slot = {world, pawn, parent, prop, std::string{visit}, id, *pose, duration, Clock::now()};
        const auto refuse = [&] {
            stop_use(slot);
            return false;
        };
        if (id >= 0)
            if (auto* sound = object(defaults, STR("UseSound")); reflect::live(sound))
            {
                const auto name = RC::to_utf8_string(sound->GetName());
                slot.oral = name.starts_with("Eat_") || name.starts_with("Drink_") ||
                    name.find("Swallow") != std::string::npos || name.find("Pill") != std::string::npos;
            }
        if (!mesh_asset(mount, authored, false) || !move(prop, Pose{{}, {}, pose->scale}, &mount)) return refuse();
        if (slot.oral)
        {
            // Some stock food meshes have their origin at the base or stem.
            struct Bounds { Vector center, extent; double radius; };
            Call query{display_mesh, STR("/Script/Engine.StaticMesh:GetBounds"), 1};
            if (const auto bounds = query.structure_result<Bounds>(STR("/Script/CoreUObject.BoxSphereBounds"));
                bounds && use_coordinates(bounds->center, 1e4))
                slot.mesh_center = {bounds->center[0], bounds->center[1], bounds->center[2]};
        }
        if (item == honey_egg && !scale_honey_egg(prop, display_mesh, slot.authored)) return refuse();
        // A remote non-food prop starts in its authored hand orientation.
        // Avoid one frame of identity rotation before its first use update.
        const auto rotation = id >= 0 && !slot.oral ? slot.authored.rotation : Vector{};
        if (!move(prop, Pose{{}, rotation, slot.authored.scale}, &mount) ||
            !reflect::set_visible(prop, true) || !mount.attached_current()) return refuse();
        return true;
    }

    bool start_use_prop(U::UWorld* world, std::string_view visit, std::int32_t id,
        U::UClass* type, U::UObject* defaults, std::string_view item)
    {
        const auto rig = silverfish::resident_avatar_view::components(world, id);
        const auto hand = literal(STR("Weapon_Socket01"));
        if (!rig || hand.IsNone() || reflect::owner(rig->body) != rig->pawn ||
            reflect::flag(rig->pawn, STR("Dead")) != false) return false;
        auto slot = std::ranges::find(consumables, id, &UseProp::player_id);
        if (slot == consumables.end())
            slot = std::ranges::find(consumables, -1, &UseProp::player_id);
        if (slot == consumables.end() ||
            !mount_use_prop(*slot, world, rig->pawn, rig->body, hand, visit, id, type, defaults, item, 30.))
            return false;
        slot->oral = slot->oral && rig->owns_body && rig->head_pivot;
        hide_equipment(*slot);
        return true;
    }

    Vector use_location(U::AActor* actor)
    {
        const auto position = actor->K2_GetActorLocation();
        return {position.X(), position.Y(), position.Z()};
    }

    bool relay_consumable(U::AActor* pawn, std::string_view item, const Vector& point, std::string_view map)
    {
        auto* player = object(pawn, STR("PlayerState"));
        auto* id = property<U::FIntProperty>(player, STR("PlayerId"));
        if (!id || !silverfish::content_paths::item_class(item) || !use_coordinates(point, 1e7)) return false;
        const auto number = id->GetPropertyValueInContainer(player);
        return number >= 0 && silverfish::native_guest_primary_input::publish_resident_weapon_cue(map,
            std::format("consume|{}|{:.3f}|{:.3f}|{:.3f}|{}", item, point[0], point[1], point[2], number));
    }

    void retain_consumables(U::UWorld* world, std::string_view visit, std::span<const appearance::Descriptor> peers)
    {
        const auto now = Clock::now();
        for (auto& use : consumables)
        {
            if (use.player_id < 0) continue;
            const auto rig = silverfish::resident_avatar_view::components(world, use.player_id);
            const bool present = std::ranges::any_of(peers, [&](const auto& peer) {
                return peer.player_id == use.player_id && peer.visit == visit;
            });
            const auto elapsed = std::chrono::duration<double>(now - use.start).count();
            if (!present || !rig || rig->pawn != use.pawn.Get() || rig->body != use.body.Get() || use.visit != visit ||
                use.world.Get() != world || !use.prop.Get() || reflect::flag(rig->pawn, STR("Dead")) != false ||
                elapsed >= use.duration + .8 || !position_use(use, elapsed, rig->head_pivot))
                stop_use(use);
            else hide_equipment(use);
        }
    }

    void clear_consumables()
    {
        for (auto& use : consumables) stop_use(use);
        observed_consumables = {};
        next_consumable = 0;
    }
