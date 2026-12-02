    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");
    constexpr auto static_mesh_component = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto object_type = STR("/Script/CoreUObject.Object");

    struct GuestPreview
    {
        U::FWeakObjectPtr world, driver, pawn, save, actor, panel, pivot, visual;
        Clock::time_point completes{}, expires{};
        std::string name;
        std::uint64_t sequence{};
        bool open{}, hidden{}, cue{};

        bool in_seat(const Door::Seat& seat) const
        {
            return seat.server && world.Get() == seat.world && driver.Get() == seat.driver &&
                pawn.Get() == seat.pawn && save.Get() == seat.save;
        }
    };
    thread_local std::array<GuestPreview, 4> previews;
    thread_local std::string_view preview_attempt;
    thread_local std::array<Motion, 8> guest_motions;

    void destroy_preview_component(U::UObject* actor, U::UObject* component)
    {
        if (!live(actor) || reflected::flag(actor, STR("bActorIsBeingDestroyed")) != false ||
            !live(component) || component->GetOuterPrivate() != actor || reflected::owner(component) != actor) return;
        reflected::Call destroy{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (!destroy.object(STR("Object"), 0, object_type)) return;
        destroy.copy_at(0, actor);
        destroy.invoke(component);
    }

    void retire_preview(GuestPreview& preview)
    {
        const auto retiring = std::exchange(preview, {});
        auto* actor = retiring.actor.Get();
        if (!live(actor) || reflected::flag(actor, STR("bActorIsBeingDestroyed")) != false) return;
        auto* panel = retiring.panel.Get();
        if (retiring.hidden && live(panel) && object(actor, STR("DoorMesh")) == panel &&
            panel->GetOuterPrivate() == actor) reflected::set_visible(panel, true);
        destroy_preview_component(retiring.actor.Get(), retiring.visual.Get());
        destroy_preview_component(retiring.actor.Get(), retiring.pivot.Get());
    }

    bool copy_door_materials(U::UObject* source, U::UObject* visual)
    {
        constexpr auto material = STR("/Script/Engine.MaterialInterface");
        reflected::Call count{source, STR("/Script/Engine.PrimitiveComponent:GetNumMaterials"), 1, sizeof(int)};
        reflected::Call read{source, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2, 16};
        reflected::Call set{visual, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2, 16};
        auto* size = count.param<U::FIntProperty>(STR("ReturnValue"), 0, sizeof(int), true);
        if (!size || !read.param<U::FIntProperty>(STR("ElementIndex"), 0, sizeof(int)) ||
            !read.object(STR("ReturnValue"), 8, material, true) ||
            !set.param<U::FIntProperty>(STR("ElementIndex"), 0, sizeof(int)) ||
            !set.object(STR("Material"), 8, material)) return false;
        count.invoke(source);
        const auto slots = size->GetPropertyValueInContainer(count.data.data());
        if (slots < 0 || slots > 16) return false;
        for (int index = 0; index < slots; ++index)
        {
            read.copy_at(0, index);
            read.invoke(source);
            auto* value = read.output(8);
            if (!value) continue;
            set.copy_at(0, index);
            set.copy_at(8, value);
            set.invoke(visual);
        }
        return true;
    }

    U::UObject* clone_door_component(U::UObject* actor, U::UObject* parent, U::UObject* source, bool mesh,
        std::string_view& stage)
    {
        constexpr auto component_type = STR("/Script/Engine.ActorComponent");
        constexpr auto mesh_type = STR("/Script/Engine.StaticMesh");
        constexpr auto rules_type = STR("/Script/Engine.EAttachmentRule");
        auto* cls = find<U::UClass>(mesh ? static_mesh_component : scene_path);
        auto* asset = mesh ? object(source, STR("StaticMesh")) : nullptr;
        auto* location = field<U::FStructProperty>(source, STR("RelativeLocation"));
        auto* rotation = field<U::FStructProperty>(source, STR("RelativeRotation"));
        auto* size = field<U::FStructProperty>(source, STR("RelativeScale3D"));
        stage = mesh ? "visual_source" : "pivot_source";
        if (!cls || !structure(location, vector_path, sizeof(Vector)) ||
            !structure(rotation, rotator_path, sizeof(Vector)) || !structure(size, vector_path, sizeof(Vector)) ||
            (mesh && !exact(asset, mesh_type))) return nullptr;
        Door::Outcome pose{};
        pose.location = vector(location, source);
        pose.rotation = vector(rotation, source);
        for (auto& axis : pose.rotation)
        {
            if (!std::isfinite(axis)) return nullptr;
            axis = std::remainder(axis, 360.);
        }
        const auto scale = vector(size, source);
        if (!bounded(pose.location, 10000) || !bounded(scale, 100) ||
            std::ranges::any_of(scale, [](double axis) { return std::abs(axis) < .0001; })) return nullptr;

        reflected::Call add{actor, STR("/Script/Engine.Actor:AddComponentByClass"), 5, 0x80};
        reflected::Call finish{actor, STR("/Script/Engine.Actor:FinishAddComponent"), 3, 0x70};
        auto* class_parameter = add.param<U::FClassProperty>(STR("Class"), 0, sizeof(void*));
        stage = mesh ? "visual_creation_schema" : "pivot_creation_schema";
        if (!class_parameter || class_parameter->GetMetaClass().Get() != find<U::UClass>(component_type) ||
            !add.object(STR("ReturnValue"), 0x78, component_type, true) ||
            !add.set_bool(STR("bManualAttachment"), 8, true) || !add.set_bool(STR("bDeferredFinish"), 0x70, true) ||
            !add.structure(STR("RelativeTransform"), 0x10, sizeof(U::FTransform_As500Plus), transform_type) ||
            !finish.object(STR("Component"), 0, component_type) || !finish.set_bool(STR("bManualAttachment"), 8, true) ||
            !finish.structure(STR("RelativeTransform"), 0x10, sizeof(U::FTransform_As500Plus), transform_type)) return nullptr;
        U::FTransform_As500Plus transform{};
        transform = U::FTransform{};
        add.copy_at(0, cls);
        add.copy_at(0x10, transform);
        add.invoke(actor);
        auto* child = add.output(0x78);
        stage = mesh ? "visual_creation" : "pivot_creation";
        if (!live(child) || child->GetClassPrivate() != cls || child->GetOuterPrivate() != actor ||
            reflected::owner(child) != actor) return nullptr;
        const auto fail = [&]() -> U::UObject* { destroy_preview_component(actor, child); return nullptr; };
        if (reflected::flag(child, STR("bReplicates")) != false) return fail();
        reflected::Call mobility{child, STR("/Script/Engine.SceneComponent:SetMobility"), 1, 1};
        if (!mobility.param<U::FByteProperty>(STR("NewMobility"), 0, 1)) return fail();
        mobility.copy_at(0, std::uint8_t{2}); // Movable
        mobility.invoke(child);
        if (mesh)
        {
            stage = "visual_mesh_or_material";
            reflected::Call collision{child, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
            reflected::Call overlap{child, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
            reflected::Call set{child, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2, 9};
            if (!collision.param<U::FByteProperty>(STR("NewType"), 0, 1) ||
                !overlap.set_bool(STR("bInGenerateOverlapEvents"), 0, false) ||
                !set.object(STR("NewMesh"), 0, mesh_type) ||
                !set.param<U::FBoolProperty>(STR("ReturnValue"), 8, 1, true) || !reflected::set_visible(child, false))
                return fail();
            collision.invoke(child);
            overlap.invoke(child);
            set.copy_at(0, asset);
            set.invoke(child);
            if (object(child, STR("StaticMesh")) != asset || !copy_door_materials(source, child)) return fail();
        }
        finish.copy_at(0, child);
        finish.copy_at(0x10, transform);
        finish.invoke(actor);

        reflected::Call attach{child, STR("/Script/Engine.SceneComponent:K2_AttachToComponent"), 7, 0x15};
        auto* attached = attach.param<U::FBoolProperty>(STR("ReturnValue"), 0x14, 1, true);
        stage = mesh ? "visual_attachment_schema" : "pivot_attachment_schema";
        if (!attached || !attach.object(STR("Parent"), 0, scene_path) ||
            !attach.param<U::FNameProperty>(STR("SocketName"), 8, sizeof(U::FName)) ||
            !byte_enum(attach.param<U::FProperty>(STR("LocationRule"), 0x10, 1), rules_type) ||
            !byte_enum(attach.param<U::FProperty>(STR("RotationRule"), 0x11, 1), rules_type) ||
            !byte_enum(attach.param<U::FProperty>(STR("ScaleRule"), 0x12, 1), rules_type) ||
            !attach.set_bool(STR("bWeldSimulatedBodies"), 0x13, false)) return fail();
        attach.copy_at(0, parent);
        attach.invoke(child); // KeepRelative with no socket.
        reflected::Call resize{child, STR("/Script/Engine.SceneComponent:SetRelativeScale3D"), 1, sizeof(Vector)};
        stage = mesh ? "visual_attachment" : "pivot_attachment";
        if (!attached->GetPropertyValueInContainer(attach.data.data()) || object(child, STR("AttachParent")) != parent ||
            !resize.structure(STR("NewScale3D"), 0, sizeof(scale), vector_path) || !set_relative(child, pose)) return fail();
        resize.copy_at(0, scale);
        resize.invoke(child);
        return child;
    }

    bool move_guest_hinge(U::UObject* hinge, const Door::Outcome& goal, float seconds, bool stop = false)
    {
        auto* statics = reflected::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        reflected::Call move{statics, STR("/Script/Engine.KismetSystemLibrary:MoveComponentTo"), 9, 0x60, true};
        auto* latent = move.structure(STR("LatentInfo"), 0x48, 24, STR("/Script/Engine.LatentActionInfo"));
        auto* layout = latent ? latent->GetStruct().Get() : nullptr;
        auto* link = reflected::field<U::FIntProperty>(layout, STR("Linkage"));
        auto* id = reflected::field<U::FIntProperty>(layout, STR("UUID"));
        auto* continuation = reflected::field<U::FNameProperty>(layout, STR("ExecutionFunction"));
        auto* target = reflected::field<U::FObjectProperty>(layout, STR("CallbackTarget"));
        if (!move.object(STR("Component"), 0, scene_path) ||
            !move.structure(STR("TargetRelativeLocation"), 8, sizeof(Vector), vector_path) ||
            !move.structure(STR("TargetRelativeRotation"), 0x20, sizeof(Vector), rotator_path) ||
            !move.set_bool(STR("bEaseOut"), 0x38, goal.open) || !move.set_bool(STR("bEaseIn"), 0x39, true) ||
            !move.param<U::FFloatProperty>(STR("OverTime"), 0x3c, sizeof(float)) ||
            !move.set_bool(STR("bForceShortestRotationPath"), 0x40, true) ||
            !byte_enum(move.param<U::FProperty>(STR("MoveAction"), 0x41, 1), STR("/Script/Engine.EMoveComponentAction")) ||
            !link || link->GetOffset_Internal() != 0 || link->GetSize() != 4 ||
            !id || id->GetOffset_Internal() != 4 || id->GetSize() != 4 ||
            !continuation || continuation->GetOffset_Internal() != 8 || continuation->GetSize() != sizeof(U::FName) ||
            !target || target->GetOffset_Internal() != 16 || target->GetSize() != sizeof(void*) ||
            target->GetPropertyClass().Get() != find<U::UClass>(object_type)) return false;
        move.copy_at(0, hinge);
        move.copy_at(8, goal.location);
        move.copy_at(0x20, goal.rotation);
        move.copy_at(0x3c, seconds);
        if (stop) move.copy_at(0x41, std::uint8_t{1});
        // The component owns its own latent action without calling a stock Blueprint continuation.
        move.copy_at(0x48, std::int32_t{-1});
        move.copy_at(0x58, hinge);
        move.invoke(statics);
        return true;
    }

    std::optional<Door::Outcome> component_goal(const U::FTransform_As500Plus& goal, bool opens)
    {
        constexpr auto math_path = STR("/Script/Engine.KismetMathLibrary:Quat_Rotator");
        auto* math = reflected::find(STR("/Script/Engine.Default__KismetMathLibrary"));
        auto* convert = reflected::find<U::UFunction>(math_path);
        reflected::Call rotator{math, math_path, 2, convert ? static_cast<std::size_t>(convert->GetParmsSize()) : 0, true};
        auto* rotation = rotator.param<U::FStructProperty>(STR("ReturnValue"), sizeof(goal.Rotation), sizeof(Vector), true);
        if (!rotation || rotation->GetStruct().Get() != find<U::UScriptStruct>(rotator_path) ||
            !rotator.structure(STR("Q"), 0, sizeof(goal.Rotation), STR("/Script/CoreUObject.Quat"))) return {};
        rotator.copy_at(0, goal.Rotation);
        rotator.invoke(math);
        const auto angles = vector(rotation, rotator.data.data());
        return bounded(angles, 360) ? std::optional{Door::Outcome{false, false, opens, angles, position(goal)}} : std::nullopt;
    }

    bool animate_preview(U::UObject* pivot, const U::FTransform_As500Plus& goal, float seconds, bool opens)
    {
        const auto target = component_goal(goal, opens);
        return target && move_guest_hinge(pivot, *target, seconds);
    }

    bool play_preview_sound(const Hinge& door, bool opens)
    {
        constexpr auto sound_type = STR("/Script/Engine.SoundBase");
        auto* sound = object(door.actor, opens ? STR("Sound_Open") : STR("Sound_Close"));
        auto* type = find<U::UClass>(sound_type);
        auto* library = reflected::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflected::Call play{library, STR("/Script/Engine.GameplayStatics:SpawnSoundAttached"), 14, 0x78, true};
        if (!live(sound) || !type || !sound->IsA(type) ||
            !play.object(STR("Sound"), 0, sound_type) || !play.object(STR("AttachToComponent"), 8, scene_path) ||
            !play.structure(STR("Location"), 0x18, sizeof(Vector), vector_path) ||
            !play.structure(STR("Rotation"), 0x30, sizeof(Vector), rotator_path) ||
            !play.param<U::FByteProperty>(STR("LocationType"), 0x48, 1) ||
            !play.set_bool(STR("bStopWhenAttachedToDestroyed"), 0x49, false) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x4c, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x50, sizeof(float)) ||
            !play.set_bool(STR("bAutoDestroy"), 0x68, true) ||
            !play.object(STR("ReturnValue"), 0x70, STR("/Script/Engine.AudioComponent"), true)) return false;
        const auto point = static_cast<U::AActor*>(door.actor)->K2_GetActorLocation();
        play.copy_at(0, sound);
        play.copy_at(8, door.panel);
        play.copy_at(0x18, Vector{point.X(), point.Y(), point.Z()});
        play.copy_at(0x48, std::uint8_t{2}); // Stock door attachment mode.
        play.copy_at(0x4c, 1.f);
        play.copy_at(0x50, 1.f);
        play.invoke(library);
        return true;
    }

    void begin_guest_preview(const Door::Seat& seat, const Hinge& door, const Door::Intent& intent, std::uint64_t sequence)
    {
        preview_attempt = "stock_presentation";
        // Sliding doors can move secondary meshes attached to the stock arrow.
        if (!position_matches(door.closed, door.opened)) return;
        const auto current = pose(door);
        auto* root = object(door.actor, STR("RootComponent"));
        auto* duration = field<U::FFloatProperty>(door.actor, STR("Over Time"));
        const auto* goal = door_transform(door.actor, intent.open ? STR("OpenTransform") : STR("CloseTransform"));
        if (!current || current->locked || current->open == intent.open || !live(root) || !duration || !goal ||
            reflected::flag(door.panel, STR("bHiddenInGame")) != false ||
            reflected::read_bool(door.panel, STR("/Script/Engine.SceneComponent:IsVisible")) != true) return;
        const auto time = duration->GetPropertyValueInContainer(door.actor);
        if (!(time >= .06 && time <= 3)) return;
        GuestPreview* slot{};
        for (auto& entry : previews)
        {
            if (entry.sequence && entry.actor.Get() == door.actor) return; // One local cue per unsettled motion.
            if (!entry.sequence && !slot) slot = &entry;
        }
        if (!slot) return;
        const auto completes = Clock::now() +
            std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>{time});
        *slot = {seat.world, seat.driver, seat.pawn, seat.save, door.actor, door.panel, {}, {}, completes,
            completes + std::chrono::milliseconds{700}, intent.actor, sequence, intent.open};
        auto* pivot = clone_door_component(door.actor, root, door.arrow, false, preview_attempt);
        slot->pivot = pivot;
        auto* visual = pivot ? clone_door_component(door.actor, pivot, door.panel, true, preview_attempt) : nullptr;
        slot->visual = visual;
        if (!visual)
        {
            retire_preview(*slot);
            return;
        }
        preview_attempt = "visual_motion";
        if (!animate_preview(pivot, *goal, time, intent.open) || !reflected::set_visible(visual, true))
        {
            retire_preview(*slot);
            return;
        }
        preview_attempt = "panel_visibility";
        slot->hidden = reflected::set_visible(door.panel, false);
        if (!slot->hidden)
        {
            retire_preview(*slot);
            return;
        }
        slot->cue = play_preview_sound(door, intent.open);
        preview_attempt = "active";
    }

    bool confirm_guest_preview(const Door::Seat& seat, const Hinge& door, bool open)
    {
        for (auto& preview : previews)
        {
            if (!preview.sequence || preview.actor.Get() != door.actor || !preview.in_seat(seat)) continue;
            const bool matches = preview.open == open;
            if (matches && Clock::now() < preview.completes) preview.expires = preview.completes;
            else retire_preview(preview);
            return matches;
        }
        return false;
    }
