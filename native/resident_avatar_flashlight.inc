    namespace flashlight = silverfish::resident_flashlight;
    constexpr auto flashlight_slot = STR("FlashLight_Source_BP");
    constexpr auto flashlight_type = STR("/Game/Classes/Equipment/Equipment_Assets/FlashLight_Source_BP.FlashLight_Source_BP_C");
    constexpr auto flashlight_template = STR("/Game/Classes/Equipment/Equipment_Assets/FlashLight_Source_BP.FlashLight_Source_BP_C:SpotLight_GEN_VARIABLE");
    constexpr auto flashlight_cookie = STR("/Game/Assets/Materials/Mat_Misc/M_LightCookie.M_LightCookie");
    constexpr auto regular_flashlight = STR("/Game/Classes/Equipment/Eqp_Flashlight.Eqp_Flashlight_C");
    constexpr auto helmet_type = STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C");
    constexpr auto flashlight_mesh = STR("/Game/Assets/StaticMeshes/Mesh_Props/PropActor_Meshes/SM_Prop_Flashlight_01.SM_Prop_Flashlight_01");
    constexpr auto spot_class = STR("/Script/Engine.SpotLightComponent");
    constexpr auto flashlight_table = STR("/Game/Classes/Libraries/DataTables/FlashLightTypes_DT.FlashLightTypes_DT");
    constexpr auto flashlight_row = STR("/Game/Classes/Libraries/Structs/FlashLightType_Struct.FlashLightType_Struct");
    constexpr auto linear_color = STR("/Script/CoreUObject.LinearColor");

    std::optional<std::uint8_t> flashlight_byte(U::UObject* source, const U::TCHAR* field)
    {
        auto* value = property<U::FProperty>(source, field);
        if (auto* enumeration = U::CastField<U::FEnumProperty>(value))
        {
            auto* number = enumeration->GetUnderlyingProperty();
            if (value->GetSize() == 1 && number && number->GetSize() == 1)
                return static_cast<std::uint8_t>(number->GetUnsignedIntPropertyValue(
                    value->ContainerPtrToValuePtr<void>(source)));
        }
        if (auto* byte = U::CastField<U::FByteProperty>(value))
            return byte->GetPropertyValueInContainer(source);
        return {};
    }

    bool is_flashlight_mount(U::UObject* mount)
    {
        auto* type = reflect::find<U::UClass>(flashlight_type);
        return type && is_a(mount, child_actor_component) &&
            read_object(property<U::FClassProperty>(mount, STR("ChildActorClass")), mount) == type;
    }

    struct StockSpot
    {
        U::UObject* light{};
        std::uint8_t token{};
    };

    StockSpot stock_spot(U::UWorld* world, U::UObject* owner, bool worn = false)
    {
        auto* mount = object(owner, flashlight_slot);
        if (!mount || reflect::owner(mount) != owner || !is_flashlight_mount(mount)) return {};
        auto* source = object(mount, STR("ChildActor"));
        if (!reflect::exact(source, flashlight_type) || !reflect::live_actor(source, world) ||
            Call{source, STR("/Script/Engine.Actor:GetParentActor"), 1}.object_result() != owner ||
            (!worn && reflect::flag(source, STR("bReplicates")) != false)) return {};
        auto* spot = object(source, STR("SpotLight"));
        if (!reflect::exact(spot, spot_class) || reflect::owner(spot) != source ||
            !exact_asset(object(spot, STR("LightFunctionMaterial")), flashlight_cookie)) return {};
        const auto type = flashlight_byte(source, STR("Type"));
        const auto power = reflect::flag(source, STR("Powered"));
        if (!type || *type < 1 || *type > 5 || !power || reflect::flag(spot, STR("bVisible")) != power) return {};
        const bool visible = *power && reflect::flag(source, STR("bHidden")) == false &&
            reflect::flag(spot, STR("bHiddenInGame")) == false;
        return {spot, static_cast<std::uint8_t>(2 * *type - (visible ? 0 : 1))};
    }

    bool equipped_light_item(U::UWorld* world, U::UObject* pawn, U::UObject* equipment)
    {
        return reflect::live_actor(equipment, world) && object(equipment, STR("User")) == pawn &&
            Call{equipment, STR("/Script/Engine.Actor:GetAttachParentActor"), 1}.object_result() == pawn;
    }

    U::UObject* visor_defaults(U::UClass* type)
    {
        if (!type) return nullptr;
        auto* base = reflect::find<U::UClass>(helmet_type);
        return base && type != base && type->IsChildOf(base) ? type->GetClassDefaultObject().Get() : nullptr;
    }

    bool visor_light_matches(U::UObject* defaults, std::uint8_t token)
    {
        const auto kind = flashlight_byte(defaults, STR("FlashLightType"));
        return kind && token && *kind == (token + 1) / 2;
    }

    std::optional<Pose> visor_pose(U::UObject* defaults)
    {
        auto* origin = property<U::FStructProperty>(defaults, STR("FlashlightLocation"));
        if (!origin || origin->GetSize() != sizeof(Vector) ||
            origin->GetStruct().Get() != reflect::find<U::UScriptStruct>(vector_struct)) return {};
        const auto& location = *origin->ContainerPtrToValuePtr<Vector>(defaults);
        if (!std::ranges::all_of(location, [](double v) { return std::isfinite(v) && std::abs(v) <= 250.; })) return {};
        // The stock helmet stores its light location in the full pawn rig.
        // The projected helmet follows the head origin at the stock 162 cm.
        return Pose{{location[0], location[1], location[2] - 162.}};
    }

    flashlight::State local_flashlight(U::UWorld* world, U::UObject* pawn, U::UObject* save, U::UObject* held,
        U::UClass* helmet)
    {
        if ((!held && !helmet) || !reflect::live(save) || !reflect::live_actor(pawn, world) ||
            object(pawn, STR("Save")) != save) return {};
        flashlight::State result;
        if (auto* defaults = visor_defaults(helmet))
        {
            const auto visor = stock_spot(world, pawn, true).token;
            if (visor_light_matches(defaults, visor)) result.visor = visor;
        }
        if (!held || object(pawn, STR("EquipedItem")) != held) return result;
        if (object(held, flashlight_slot) && equipped_light_item(world, pawn, held))
            result.held = stock_spot(world, held).token;
        if (reflect::flag(save, STR("PlayerOffhandingFlashlight")) != true) return result;
        auto* offhand = object(pawn, STR("OffhandEquipment"));
        auto* camera = object(pawn, STR("Camera"));
        auto* box = object(offhand, STR("Box"));
        if (offhand == held || !reflect::exact(offhand, regular_flashlight) || !reflect::live_actor(offhand, world) ||
            reflect::flag(offhand, STR("bReplicates")) != false || object(offhand, STR("User")) != pawn ||
            !camera || reflect::owner(camera) != pawn || reflect::owner(box) != offhand ||
            object(box, STR("AttachParent")) != camera) return result;
        const auto beam = stock_spot(world, offhand).token;
        if (beam == flashlight::regular_off || beam == flashlight::regular_on) result.offhand = beam;
        return result;
    }

    bool stock_flashlight_profile(U::UObject* target, unsigned profile)
    {
        static constexpr std::array rows{STR("TL_S"), STR("TL_L"), STR("TR_S"), STR("TR_L"), STR("FL")};
        auto* table = reflect::find<U::UDataTable>(flashlight_table);
        auto* row_type = reflect::find<U::UScriptStruct>(flashlight_row);
        if (profile >= rows.size() || !reflect::exact(table, STR("/Script/Engine.DataTable")) || !row_type ||
            table->GetRowStruct().Get() != row_type || table->GetRowMap().Num() > 32) return false;
        const auto* data = table->FindRowUnchecked(literal(rows[profile]));
        if (!data) return false;
        const auto row_value = [row_type, data](const U::TCHAR* key, double upper)
        {
            auto* value = reflect::field<U::FDoubleProperty>(row_type, key);
            const auto number = value && value->GetSize() == sizeof(double) ?
                value->GetPropertyValueInContainer(data) : 0.0;
            return number > 0 && number <= upper ? static_cast<float>(number) : 0.0f;
        };
        const auto inner = row_value(STR("InnerAngle_7_7059BDEB40BB6E90A93A52944A363EA7"), 89);
        const auto outer = row_value(STR("OuterAngle_8_372F6BF2479227A2FC9D16A0B5138C92"), 89);
        const auto intensity = row_value(STR("Intensity_9_2E1F606C4E62103EE9FBC283EDE67B29"), 100000);
        const auto radius = row_value(STR("AttenuationRadius_11_B328A2314883C2D88DD49FA54B9817D0"), 20000);
        auto* color_field = reflect::field<U::FStructProperty>(row_type, STR("Color_2_5852F1694FAC855784A19BA37F5F8095"));
        auto* cookie = read_object(reflect::field<U::FObjectProperty>(row_type,
            STR("LightCookie_14_19417D2A4A588356BFA80EBE312E3F9E")), data);
        if (!inner || inner >= outer || !intensity || !radius || !color_field ||
            color_field->GetSize() != sizeof(appearance::Color) ||
            color_field->GetStruct().Get() != reflect::find<U::UScriptStruct>(linear_color) ||
            !exact_asset(cookie, flashlight_cookie)) return false;
        const auto& color = *color_field->ContainerPtrToValuePtr<appearance::Color>(data);
        if (!std::ranges::all_of(color, [](float channel) { return channel >= 0 && channel <= 1; })) return false;
        Call tint{target, STR("/Script/Engine.LightComponent:SetLightColor"), 2};
        Call function{target, STR("/Script/Engine.LightComponent:SetLightFunctionMaterial"), 1};
        return tint.structure(STR("NewLightColor"), linear_color, color) && tint.boolean(STR("bSRGB"), true) &&
            function.reference(STR("NewLightFunctionMaterial"), cookie) && tint.run() && function.run() &&
            reflect::set_float(target, STR("/Script/Engine.LightComponent:SetIntensity"), STR("NewIntensity"), intensity) &&
            reflect::set_float(target, STR("/Script/Engine.LocalLightComponent:SetAttenuationRadius"), STR("NewRadius"), radius) &&
            reflect::set_float(target, STR("/Script/Engine.SpotLightComponent:SetOuterConeAngle"), STR("NewOuterConeAngle"), outer) &&
            reflect::set_float(target, STR("/Script/Engine.SpotLightComponent:SetInnerConeAngle"), STR("NewInnerConeAngle"), inner);
    }

    struct FlashlightView
    {
        U::FWeakObjectPtr spot;
        std::uint8_t token{};
        bool visible{};
    };

    void retire_flashlight(U::AActor* pawn, FlashlightView& view)
    {
        if (auto* spot = view.spot.Get()) retire_component(spot, pawn);
        view = {};
    }

    void update_flashlight(U::AActor* pawn, U::UObject* mount, const Pose& pose, FlashlightView& view,
        std::uint8_t token, const StockSpot& stock, U::FName socket = {})
    {
        if (!token || !mount)
        {
            retire_flashlight(pawn, view);
            return;
        }
        const bool on = token % 2 == 0;
        const bool borrow_stock = stock.light && stock.token == token && on;
        auto* spot = view.spot.Get();
        const auto profile = (token - 1) / 2;
        const auto old = view.token;
        if (spot && profile != (old - 1) / 2)
        {
            retire_flashlight(pawn, view);
            spot = nullptr;
        }
        view.token = token;
        if (on && !borrow_stock && !spot)
        {
            auto* emitter = reflect::find(flashlight_template);
            if (!is_a(emitter, spot_class)) return;
            spot = add_component(pawn, mount, socket, spot_class, false);
            if (!spot) return;
            view.spot = spot;
            auto* falloff = property<U::FBoolProperty>(emitter, STR("bUseInverseSquaredFalloff"));
            const auto units = flashlight_byte(emitter, STR("IntensityUnits"));
            auto* exponent = property<U::FFloatProperty>(emitter, STR("LightFalloffExponent"));
            Call falloff_mode{spot, STR("/Script/Engine.PointLightComponent:SetUseInverseSquaredFalloff"), 1};
            Call intensity_units{spot, STR("/Script/Engine.LocalLightComponent:SetIntensityUnits"), 1};
            if (!reflect::set_visible(spot, false) || !move(spot, pose) || !falloff || !units || !exponent ||
                !falloff_mode.boolean(STR("bNewValue"), falloff->GetPropertyValueInContainer(emitter)) || !falloff_mode.run() ||
                !intensity_units.byte(STR("NewIntensityUnits"), *units) || !intensity_units.run() ||
                !reflect::set_float(spot, STR("/Script/Engine.PointLightComponent:SetLightFalloffExponent"),
                    STR("NewLightFalloffExponent"), exponent->GetPropertyValueInContainer(emitter)) ||
                !stock_flashlight_profile(spot, profile))
            {
                retire_flashlight(pawn, view);
                view.token = token;
                return;
            }
        }
        const bool display = on && !borrow_stock;
        if (spot && view.visible != display && reflect::set_visible(spot, display)) view.visible = display;
        if (old && old != token && profile == (old - 1) / 2 && !borrow_stock)
            equipment_sound(pawn, mount, STR("/Game/Assets/Sounds/CUEs/Mechanical_Cues/Switch_Reset_Cue.Switch_Reset_Cue"));
    }

    U::UObject* mount_offhand_flashlight(U::AActor* pawn, U::UObject* body)
    {
        const auto hand = literal(STR("LeftHand"));
        const auto joint = [body](U::FName socket) -> std::optional<Vector>
        {
            Call location{body, STR("/Script/Engine.SceneComponent:GetSocketLocation"), 2};
            if (socket.IsNone() || !has_socket(body, socket) || !location.fname(STR("InSocketName"), socket)) return {};
            auto point = location.structure_result<Vector>(vector_struct);
            return point && std::ranges::all_of(*point, [](double v) { return std::isfinite(v) && std::abs(v) <= 1e7; })
                ? point : std::nullopt;
        };
        const auto wrist = joint(hand);
        const auto index = joint(literal(STR("LeftHandIndex1")));
        const auto ring = joint(literal(STR("LeftHandRing1")));
        auto* mesh = reflect::find(flashlight_mesh);
        if (!wrist || !index || !ring || !reflect::exact(mesh, STR("/Script/Engine.StaticMesh"))) return nullptr;
        Vector center{}, x{}, y{};
        const auto normalize = [](Vector& direction)
        {
            const double length = std::hypot(direction[0], direction[1], direction[2]);
            if (length < .001 || length > 100.) return false;
            for (auto& axis : direction) axis /= length;
            return true;
        };
        for (std::size_t axis = 0; axis < x.size(); ++axis)
        {
            center[axis] = ((*index)[axis] + (*ring)[axis] + 2 * (*wrist)[axis]) / 4;
            x[axis] = (*index)[axis] - (*ring)[axis];
            y[axis] = center[axis] - (*wrist)[axis];
        }
        if (!normalize(x)) return nullptr;
        const auto projection = x[0] * y[0] + x[1] * y[1] + x[2] * y[2];
        for (std::size_t axis = 0; axis < x.size(); ++axis) y[axis] -= projection * x[axis];
        if (!normalize(y)) return nullptr;
        const Vector z{x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
        const auto in_palm = [&](double across, double forward, double up)
        {
            return Vector{across * x[0] + forward * y[0] + up * z[0], across * x[1] + forward * y[1] + up * z[1],
                across * x[2] + forward * y[2] + up * z[2]};
        };
        // The stock left-hand rig mirrors the torch grip in its palm basis.
        auto position = in_palm(10.406804, 3.259001, 3.000433);
        for (std::size_t axis = 0; axis < x.size(); ++axis) position[axis] += center[axis];
        auto* math = reflect::find(STR("/Script/Engine.Default__KismetMathLibrary"));
        reflect::Call basis{math, STR("/Script/Engine.KismetMathLibrary:MakeRotFromXY"), 3, 72, true};
        auto* angles = basis.param<U::FStructProperty>(STR("ReturnValue"), 48, sizeof(Vector), true);
        if (!basis.structure(STR("X"), 0, sizeof(Vector), vector_struct) ||
            !basis.structure(STR("Y"), 24, sizeof(Vector), vector_struct) ||
            !angles || angles->GetStruct().Get() != reflect::find<U::UScriptStruct>(rotator_struct)) return nullptr;
        basis.copy_at(0, in_palm(.09869143, -.05460232, -.99361893));
        basis.copy_at(24, in_palm(.61628099, .78732183, .01794657));
        basis.invoke(math);
        Vector rotation{};
        std::memcpy(rotation.data(), basis.data.data() + 48, sizeof(rotation));
        auto* mount = add_component(pawn, body, hand, static_component, true);
        if (!mount) return nullptr;
        Call set{mount, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2};
        Call place{mount, STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation"), 5};
        if (set.reference(STR("NewMesh"), mesh) && set.bool_result() &&
            place.structure(STR("NewLocation"), vector_struct, position) &&
            place.structure(STR("NewRotation"), rotator_struct, rotation) &&
            place.boolean(STR("bSweep"), false) && place.boolean(STR("bTeleport"), true) && place.run() &&
            reflect::set_visible(mount, true)) return mount;
        retire_component(mount, pawn);
        return nullptr;
    }
