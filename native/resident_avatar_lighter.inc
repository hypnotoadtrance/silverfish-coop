    namespace lighter = silverfish::resident_lighter;
    constexpr auto lighter_type = STR("/Game/Classes/Equipment/Eqp_Lighter.Eqp_Lighter_C");
    constexpr auto lighter_body = STR("SM_Item_Lighter_Flip_01");
    constexpr auto lighter_lid = STR("SM_Item_Lighter_Flip_Lid_01");
    constexpr auto lighter_flame = STR("FX_CandleFlame_01_Converted");
    constexpr auto lighter_light = STR("PointLight");
    constexpr auto niagara_component = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto point_light = STR("/Script/Engine.PointLightComponent");
    constexpr auto flame_asset = STR("/Game/Assets/PFX/NI_LighterFlame.NI_LighterFlame");
    constexpr auto body_mesh = STR("/Game/Assets/StaticMeshes/Mesh_Props/PropActor_Meshes/SM_Item_Lighter_Flip_01.SM_Item_Lighter_Flip_01");
    constexpr auto lid_mesh = STR("/Game/Assets/StaticMeshes/Mesh_Props/PropActor_Meshes/SM_Item_Lighter_Flip_Lid_01.SM_Item_Lighter_Flip_Lid_01");

    bool exact_asset(U::UObject* object, const U::TCHAR* path)
    {
        return reflect::live(object) && object == reflect::find(path) && object->GetPathName() == path;
    }

    lighter::Mode local_lighter(U::UWorld* world, U::UObject* pawn, U::UObject* actor)
    {
        using Mode = lighter::Mode;
        if (!reflect::exact(actor, lighter_type) || !reflect::live_actor(actor, world) ||
            reflect::object_field(pawn, STR("EquipedItem")) != actor ||
            reflect::object_field(actor, STR("User")) != pawn ||
            Call{actor, STR("/Script/Engine.Actor:GetAttachParentActor"), 1}.object_result() != pawn) return Mode::none;
        auto* body = object(actor, lighter_body);
        auto* lid = object(actor, lighter_lid);
        auto* flame = object(actor, lighter_flame);
        auto* light = object(actor, lighter_light);
        if (reflect::owner(body) != actor || reflect::owner(lid) != actor || object(lid, STR("AttachParent")) != body ||
            !exact_asset(object(body, STR("StaticMesh")), body_mesh) || !exact_asset(object(lid, STR("StaticMesh")), lid_mesh) ||
            !reflect::exact(flame, niagara_component) || !reflect::exact(light, point_light) ||
            reflect::owner(flame) != actor || reflect::owner(light) != actor ||
            !exact_asset(object(flame, STR("Asset")), flame_asset)) return Mode::none;
        const auto open = reflect::flag(actor, STR("Open"));
        if (open == false) return Mode::closed;
        if (!open) return Mode::none;
        return reflect::flag(flame, STR("bVisible")) == true && reflect::flag(light, STR("bVisible")) == true
            ? Mode::lit : Mode::open;
    }

    struct LighterRig
    {
        U::FWeakObjectPtr body, lid, flame_template, light_template, flame, light;
        Pose lid_pose;
        lighter::Mode mode{};
        double lid_yaw{}, starting_yaw{};
        Clock::time_point animation{};
    };

    LighterRig bind_lighter(const Nodes& nodes, std::span<U::UObject* const> mounted)
    {
        const auto body = std::ranges::find(nodes, literal(lighter_body), &Node::variable);
        const auto lid = std::ranges::find(nodes, literal(lighter_lid), &Node::variable);
        const auto flame = std::ranges::find(nodes, literal(lighter_flame), &Node::variable);
        const auto light = std::ranges::find(nodes, literal(lighter_light), &Node::variable);
        if (body == nodes.end() || lid == nodes.end() || flame == nodes.end() || light == nodes.end() ||
            lid->parent != body->variable || flame->parent != body->variable || light->parent != body->variable ||
            !exact_asset(object(body->component, STR("StaticMesh")), body_mesh) ||
            !exact_asset(object(lid->component, STR("StaticMesh")), lid_mesh) ||
            !exact_asset(object(flame->component, STR("Asset")), flame_asset) ||
            !is_a(light->component, point_light)) return {};
        const auto pose = template_pose(lid->component);
        auto* visible_body = mounted[static_cast<std::size_t>(body - nodes.begin())];
        auto* visible_lid = mounted[static_cast<std::size_t>(lid - nodes.begin())];
        if (!pose || !visible_body || !visible_lid || object(visible_lid, STR("AttachParent")) != visible_body) return {};
        return {visible_body, visible_lid, flame->component, light->component, {}, {}, *pose};
    }

    void extinguish(U::AActor* pawn, LighterRig& rig)
    {
        if (auto* flame = rig.flame.Get())
        {
            if (reflect::owner(flame) == pawn) reflect::invoke_empty(flame, STR("/Script/Engine.ActorComponent:Deactivate"));
            retire_component(flame, pawn);
        }
        if (auto* light = rig.light.Get()) retire_component(light, pawn);
        rig.flame.Reset();
        rig.light.Reset();
    }

    bool copy_lighter_light(U::UObject* target, U::UObject* authored)
    {
        auto* intensity = property<U::FFloatProperty>(authored, STR("Intensity"));
        auto* radius = property<U::FFloatProperty>(authored, STR("AttenuationRadius"));
        auto* color = property<U::FStructProperty>(authored, STR("LightColor"));
        if (!intensity || !radius || !color || color->GetSize() != 4 ||
            !color->GetStruct().Get() ||
            color->GetStruct().Get() != reflect::find<U::UScriptStruct>(STR("/Script/CoreUObject.Color"))) return false;
        const float strength = intensity->GetPropertyValueInContainer(authored);
        const float reach = radius->GetPropertyValueInContainer(authored);
        if (!(strength > 0 && strength <= 100000.f && reach > 0 && reach <= 20000.f)) return false;
        const auto& bgra = *color->ContainerPtrToValuePtr<std::array<std::uint8_t, 4>>(authored);
        const std::array rgba{bgra[2] / 255.f, bgra[1] / 255.f, bgra[0] / 255.f, 1.f};
        Call tint{target, STR("/Script/Engine.LightComponent:SetLightColor"), 2};
        if (!reflect::set_float(target, STR("/Script/Engine.LightComponent:SetIntensity"), STR("NewIntensity"), strength) ||
            !reflect::set_float(target, STR("/Script/Engine.LocalLightComponent:SetAttenuationRadius"), STR("NewRadius"), reach) ||
            !tint.structure(STR("NewLightColor"), STR("/Script/CoreUObject.LinearColor"), rgba) ||
            !tint.boolean(STR("bSRGB"), false) || !tint.run()) return false;
        if (auto* material = object(authored, STR("LightFunctionMaterial")); reflect::valid(material))
        {
            Call effect{target, STR("/Script/Engine.LightComponent:SetLightFunctionMaterial"), 1};
            if (!effect.reference(STR("NewLightFunctionMaterial"), material) || !effect.run()) return false;
        }
        return true;
    }

    bool ignite_lighter(U::AActor* pawn, LighterRig& rig)
    {
        auto* authored_flame = rig.flame_template.Get();
        auto* authored_light = rig.light_template.Get();
        auto* body = rig.body.Get();
        auto* system = object(authored_flame, STR("Asset"));
        const auto flame_pose = template_pose(authored_flame);
        const auto light_pose = template_pose(authored_light);
        if (!flame_pose || !light_pose || !exact_asset(system, flame_asset)) return false;
        auto* flame = add_component(pawn, body, {}, niagara_component, true);
        if (!flame) return false;
        rig.flame = flame;
        Call asset{flame, STR("/Script/Niagara.NiagaraComponent:SetAsset"), 2};
        Call tick{flame, STR("/Script/Engine.ActorComponent:SetComponentTickEnabled"), 1};
        Call activate{flame, STR("/Script/Engine.ActorComponent:Activate"), 1};
        if (!asset.reference(STR("InAsset"), system) || !asset.boolean(STR("bResetExistingOverrideParameters"), true) ||
            !tick.boolean(STR("bEnabled"), true) || !activate.boolean(STR("bReset"), true) ||
            !move(flame, *flame_pose) || !asset.run() || object(flame, STR("Asset")) != system) return false;
        auto* light = add_component(pawn, body, {}, point_light, false);
        if (!light) return false;
        rig.light = light;
        return reflect::set_visible(light, false) && move(light, *light_pose) && copy_lighter_light(light, authored_light) &&
            reflect::set_visible(flame, true) && tick.run() && activate.run() && reflect::set_visible(light, true);
    }

    void equipment_sound(U::AActor* pawn, U::UObject* body, const U::TCHAR* cue)
    {
        auto* sound = reflect::find(cue);
        auto* statics = reflect::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflect::Call origin{body, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(Vector)};
        const auto* parameter = origin.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(Vector), true);
        reflect::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!reflect::exact(sound, STR("/Script/Engine.SoundCue")) || !parameter ||
            parameter->GetStruct().Get() != reflect::find<U::UScriptStruct>(vector_struct) ||
            !play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !play.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) ||
            !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_struct) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(Vector), rotator_struct) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float))) return;
        origin.invoke(body);
        Vector position{};
        std::memcpy(position.data(), origin.data.data(), sizeof(position));
        if (!std::ranges::all_of(position, [](double v) { return std::isfinite(v) && std::abs(v) <= 1e7; })) return;
        play.copy_at(0, pawn);
        play.copy_at(8, sound);
        play.copy_at(0x10, position);
        play.copy_at(0x40, 1.0f);
        play.copy_at(0x44, 1.0f);
        play.invoke(statics);
    }

    void update_lighter(U::AActor* pawn, LighterRig& rig, lighter::Mode mode, Clock::time_point now)
    {
        using Mode = lighter::Mode;
        auto* body = rig.body.Get();
        auto* lid = rig.lid.Get();
        if (!reflect::live(pawn) || !body || !lid) return;
        if (mode == Mode::none) mode = Mode::closed;
        const bool opened = mode != Mode::closed;
        if (mode != rig.mode)
        {
            if (rig.mode != Mode::none && (rig.mode != Mode::closed) != opened)
            {
                rig.starting_yaw = rig.lid_yaw;
                rig.animation = now;
                equipment_sound(pawn, body, opened
                    ? STR("/Game/Assets/Sounds/CUEs/Equipment_Cues/Lighter_Open_Cue.Lighter_Open_Cue")
                    : STR("/Game/Assets/Sounds/CUEs/Equipment_Cues/Lighter_Close_Cue.Lighter_Close_Cue"));
            }
            else if (rig.mode == Mode::none)
            {
                rig.lid_yaw = opened ? 0. : -135.;
                auto pose = rig.lid_pose;
                pose.rotation = {0., rig.lid_yaw, 0.};
                move(lid, pose);
            }
            if (mode == Mode::lit)
            {
                if (!ignite_lighter(pawn, rig)) extinguish(pawn, rig);
            }
            else if (rig.mode == Mode::lit) extinguish(pawn, rig);
            rig.mode = mode;
        }
        if (rig.animation == Clock::time_point{}) return;
        const double alpha = std::clamp(std::chrono::duration<double>(now - rig.animation).count() / .2, 0., 1.);
        // Stock MoveComponentTo eases in over 0.2 seconds in the lid's local frame.
        rig.lid_yaw = std::lerp(rig.starting_yaw, opened ? 0. : -135., alpha * alpha);
        auto pose = rig.lid_pose;
        pose.rotation = {0., rig.lid_yaw, 0.};
        move(lid, pose);
        if (alpha == 1.) rig.animation = {};
    }
