    using Vector = std::array<double, 3>;
    using Transform = U::FTransform_As500Plus;
    constexpr auto component_class = STR("/Script/Engine.ActorComponent");
    constexpr auto scene_class = STR("/Script/Engine.SceneComponent");
    constexpr auto static_component = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto skeletal_component = STR("/Script/Engine.SkeletalMeshComponent");
    constexpr auto material_class = STR("/Script/Engine.MaterialInterface");
    constexpr auto static_mesh = STR("/Script/Engine.StaticMesh");
    constexpr auto skeletal_mesh = STR("/Script/Engine.SkeletalMesh");
    constexpr auto texture = STR("/Script/Engine.Texture");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");

    // Native call layouts are bounded and the copied fields must match the
    // reflected stock parameter type and size before invoking the engine.
    class Call
    {
        U::UObject* target_{};
        U::UFunction* method_{};
        alignas(16) std::array<std::byte, 384> frame_{};

        template <typename Property>
        Property* property(const U::TCHAR* name, int bytes, bool output = false)
        {
            auto* value = reflect::field<Property>(method_, name);
            return value && (bytes == 0 || value->GetSize() == bytes) && value->GetSize() > 0 &&
                value->GetOffset_Internal() >= 0 && value->GetOffset_Internal() <= method_->GetParmsSize() - value->GetSize() &&
                value->HasAnyPropertyFlags(U::CPF_Parm) && value->HasAnyPropertyFlags(U::CPF_ReturnParm) == output &&
                (!output || value == method_->GetReturnProperty()) ? value : nullptr;
        }

        template <typename Value>
        void set(U::FProperty* property, const Value& value)
        {
            std::memcpy(frame_.data() + property->GetOffset_Internal(), &value, sizeof(Value));
        }

    public:
        Call(U::UObject* receiver, const U::TCHAR* path, int parameters) : target_(receiver)
        {
            auto* method = reflect::live(receiver) ? reflect::find<U::UFunction>(path) : nullptr;
            auto* owner = method ? U::Cast<U::UClass>(method->GetOuterPrivate()) : nullptr;
            if (owner && receiver->IsA(owner) && method->HasAnyFunctionFlags(U::FUNC_Native) &&
                !method->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) && method->GetNumParms() == parameters &&
                method->GetParmsSize() <= frame_.size()) method_ = method;
        }

        bool boolean(const U::TCHAR* name, bool value)
        {
            auto* arg = property<U::FBoolProperty>(name, 0);
            if (!arg) return false;
            arg->SetPropertyValueInContainer(frame_.data(), value);
            return true;
        }

        bool byte(const U::TCHAR* name, std::uint8_t value)
        {
            auto* arg = property<U::FProperty>(name, 1);
            if (!arg || (!U::CastField<U::FByteProperty>(arg) && !U::CastField<U::FEnumProperty>(arg))) return false;
            set(arg, value);
            return true;
        }

        bool integer(const U::TCHAR* name, std::int32_t value)
        {
            auto* arg = property<U::FIntProperty>(name, sizeof(value));
            if (!arg) return false;
            set(arg, value);
            return true;
        }

        bool name(const U::TCHAR* name, U::FName value)
        {
            auto* arg = property<U::FNameProperty>(name, sizeof(value));
            if (!arg) return false;
            set(arg, value);
            return true;
        }

        bool object(const U::TCHAR* name, U::UObject* value)
        {
            auto* arg = property<U::FObjectProperty>(name, sizeof(void*));
            auto* type = arg ? arg->GetPropertyClass().Get() : nullptr;
            if (!type || (value && !value->IsA(type))) return false;
            arg->SetObjectPropertyValue(arg->ContainerPtrToValuePtr<void>(frame_.data()), value);
            return true;
        }

        bool component_type(U::UClass* value)
        {
            auto* arg = property<U::FClassProperty>(STR("Class"), sizeof(void*));
            auto* base = arg ? arg->GetMetaClass().Get() : nullptr;
            if (!base || !value || !value->IsChildOf(base)) return false;
            arg->SetObjectPropertyValue(arg->ContainerPtrToValuePtr<void>(frame_.data()), value);
            return true;
        }

        template <typename Value>
        bool structure(const U::TCHAR* name, const U::TCHAR* type, const Value& value)
        {
            auto* arg = property<U::FStructProperty>(name, sizeof(Value));
            if (!arg || !arg->GetStruct().Get() || arg->GetStruct().Get() != reflect::find<U::UScriptStruct>(type)) return false;
            set(arg, value);
            return true;
        }

        bool run()
        {
            if (!method_) return false;
            target_->ProcessEvent(method_, frame_.data());
            return true;
        }

        U::UObject* object_result()
        {
            auto* output = property<U::FObjectProperty>(STR("ReturnValue"), sizeof(void*), true);
            return output && run() ? output->GetObjectPropertyValue(output->ContainerPtrToValuePtr<void>(frame_.data())) : nullptr;
        }

        bool bool_result()
        {
            auto* output = property<U::FBoolProperty>(STR("ReturnValue"), 0, true);
            return output && run() && output->GetPropertyValueInContainer(frame_.data());
        }

        int int_result()
        {
            auto* output = property<U::FIntProperty>(STR("ReturnValue"), sizeof(std::int32_t), true);
            return output && run() ? output->GetPropertyValueInContainer(frame_.data()) : -1;
        }

        U::FName name_result()
        {
            auto* output = property<U::FNameProperty>(STR("ReturnValue"), sizeof(U::FName), true);
            return output && run() ? output->GetPropertyValueInContainer(frame_.data()) : U::FName{};
        }

        template <typename Value>
        std::optional<Value> structure_result(const U::TCHAR* type)
        {
            auto* output = property<U::FStructProperty>(STR("ReturnValue"), sizeof(Value), true);
            if (!output || !output->GetStruct().Get() || output->GetStruct().Get() != reflect::find<U::UScriptStruct>(type) || !run())
                return {};
            return *output->ContainerPtrToValuePtr<Value>(frame_.data());
        }
    };

    U::UObject* owner(U::UObject* component)
    {
        return reflect::owner(component);
    }

    bool visibility(U::UObject* component, bool visible)
    {
        Call call{component, STR("/Script/Engine.SceneComponent:SetVisibility"), 2};
        return call.boolean(STR("bNewVisibility"), visible) && call.boolean(STR("bPropagateToChildren"), false) && call.run();
    }

    void destroy(U::FWeakObjectPtr& reference, U::AActor* pawn)
    {
        auto* value = reference.Get();
        reference = U::FWeakObjectPtr{};
        if (!reflect::live(value) || !reflect::live(pawn) ||
            reflect::flag(pawn, STR("bActorIsBeingDestroyed")) != false ||
            value->GetOuterPrivate() != pawn || owner(value) != pawn) return;
        visibility(value, false);
        Call call{value, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1};
        if (call.object(STR("Object"), pawn)) call.run();
    }

    bool has_socket(U::UObject* parent, U::FName name)
    {
        if (name.IsNone()) return true;
        Call call{parent, STR("/Script/Engine.SceneComponent:DoesSocketExist"), 2};
        return call.name(STR("InSocketName"), name) && call.bool_result();
    }

    U::UObject* bind_component(U::AActor* pawn, U::UObject* parent, const U::TCHAR* kind, U::FName socket)
    {
        auto* type = reflect::find<U::UClass>(kind);
        if (!type || !reflect::live(parent) || owner(parent) != pawn || !has_socket(parent, socket)) return nullptr;
        Call add{pawn, STR("/Script/Engine.Actor:AddComponentByClass"), 5};
        Call finish{pawn, STR("/Script/Engine.Actor:FinishAddComponent"), 3};
        Transform transform;
        transform = U::FTransform{};
        if (!add.component_type(type) || !add.boolean(STR("bManualAttachment"), true) ||
            !add.structure(STR("RelativeTransform"), transform_type, transform) ||
            !add.boolean(STR("bDeferredFinish"), true) || !finish.boolean(STR("bManualAttachment"), true) ||
            !finish.structure(STR("RelativeTransform"), transform_type, transform))
            return nullptr;
        auto* child = add.object_result();
        if (!reflect::live(child) || child->GetClassPrivate() != type || child->GetOuterPrivate() != pawn || owner(child) != pawn)
            return nullptr;
        const auto fail = [&]() -> U::UObject* { U::FWeakObjectPtr weak{child}; destroy(weak, pawn); return nullptr; };
        if (reflect::flag(child, STR("bReplicates")) != false) return fail();
        Call collision{child, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1};
        Call overlap{child, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1};
        Call mobility{child, STR("/Script/Engine.SceneComponent:SetMobility"), 1};
        if (kind != scene_class && (!collision.byte(STR("NewType"), 0) ||
                !overlap.boolean(STR("bInGenerateOverlapEvents"), false) || !collision.run() || !overlap.run()))
            return fail();
        if (!finish.object(STR("Component"), child) || !mobility.byte(STR("NewMobility"), 2) || !mobility.run() ||
            (kind != scene_class && !visibility(child, false)) || !finish.run())
            return fail();
        Call attach{child, STR("/Script/Engine.SceneComponent:K2_AttachToComponent"), 7};
        if (!attach.object(STR("Parent"), parent) || !attach.name(STR("SocketName"), socket) ||
            !attach.byte(STR("LocationRule"), 2) || !attach.byte(STR("RotationRule"), 2) ||
            !attach.byte(STR("ScaleRule"), 0) || !attach.boolean(STR("bWeldSimulatedBodies"), false) ||
            !attach.bool_result() || reflect::object_field(child, STR("AttachParent")) != parent)
            return fail();
        return child;
    }

    bool set_mesh(U::UObject* component, U::UObject* target, bool skeletal)
    {
        const auto* slot = skeletal ? STR("SkinnedAsset") : STR("StaticMesh");
        if (reflect::object_field(component, slot) == target) return true;
        if (skeletal)
        {
            Call call{component, STR("/Script/Engine.SkeletalMeshComponent:SetSkeletalMeshAsset"), 1};
            if (!call.object(STR("NewMesh"), target) || !call.run()) return false;
        }
        else
        {
            Call call{component, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2};
            if (!call.object(STR("NewMesh"), target) || !call.bool_result()) return false;
        }
        return reflect::object_field(component, slot) == target;
    }

    bool set_relative(U::UObject* component, const Vector& location, const Vector& rotation = {})
    {
        Call call{component, STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation"), 5};
        return call.structure(STR("NewLocation"), vector_type, location) &&
            call.structure(STR("NewRotation"), rotator_type, rotation) &&
            call.boolean(STR("bSweep"), false) && call.boolean(STR("bTeleport"), true) && call.run();
    }

    template <typename Value>
    const Value* native_structure(U::UObject* component, const U::TCHAR* property, const U::TCHAR* type)
    {
        auto* field = reflect::member<U::FStructProperty>(component, property);
        return field && field->GetSize() == sizeof(Value) && field->GetStruct().Get() &&
            field->GetStruct().Get() == reflect::find<U::UScriptStruct>(type) ? field->ContainerPtrToValuePtr<Value>(component) : nullptr;
    }

    Vector rotate_vector(const Vector& vector, const Vector& axis, double w)
    {
        const auto cross = [](const Vector& a, const Vector& b) {
            return Vector{a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]};
        };
        const auto t = cross(axis, vector);
        const auto u = cross(axis, t);
        return {vector[0] + 2*(w*t[0] + u[0]), vector[1] + 2*(w*t[1] + u[1]), vector[2] + 2*(w*t[2] + u[2])};
    }

    Vector rotate(const Vector& vector, const Vector& rotation, bool inverse = false)
    {
        const auto q = U::FRotator{rotation[0], rotation[1], rotation[2]}.Quaternion();
        const double sign = inverse ? -1. : 1.;
        return rotate_vector(vector, {q.GetX() * sign, q.GetY() * sign, q.GetZ() * sign}, q.GetW());
    }

    std::optional<Transform> socket_transform(U::UObject* component, U::FName socket, std::uint8_t space)
    {
        Call query{component, STR("/Script/Engine.SceneComponent:GetSocketTransform"), 3};
        if (!query.name(STR("InSocketName"), socket) || !query.byte(STR("TransformSpace"), space)) return {};
        return query.structure_result<Transform>(transform_type);
    }

    std::optional<Vector> head_mesh_offset(U::UObject* body, U::FName bone, U::FName helmet)
    {
        Call location{body, STR("/Script/Engine.SceneComponent:GetSocketLocation"), 2};
        if (!location.name(STR("InSocketName"), bone)) return {};
        const auto neck = location.structure_result<Vector>(vector_type);
        const auto origin = socket_transform(body, helmet, 0);
        if (!neck || !origin) return {};
        const Vector scale{origin->Scale3D.X, origin->Scale3D.Y, origin->Scale3D.Z};
        if (!std::ranges::all_of(scale, [](double value) { return std::isfinite(value) && std::abs(value) > .000001; }))
            return {};
        const Vector displacement{origin->Translation.X - (*neck)[0], origin->Translation.Y - (*neck)[1],
            origin->Translation.Z - (*neck)[2]};
        if (!std::ranges::all_of(displacement, [](double value) { return std::isfinite(value) && std::abs(value) < 50.; }))
            return {};
        const auto& q = origin->Rotation;
        auto offset = rotate_vector(displacement, {-q.X, -q.Y, -q.Z}, q.W);
        for (std::size_t i = 0; i < offset.size(); ++i) offset[i] /= scale[i];
        return std::ranges::all_of(offset, [](double value) { return std::isfinite(value) && std::abs(value) < 5000.; }) ?
            std::optional{offset} : std::nullopt;
    }

    bool center_body(U::AActor* pawn, U::UObject* anchor, U::UObject* body)
    {
        const auto* base = native_structure<Vector>(pawn, STR("BaseTranslationOffset"), vector_type);
        const auto* rotation = native_structure<Vector>(anchor, STR("RelativeRotation"), rotator_type);
        const auto* scale = native_structure<Vector>(anchor, STR("RelativeScale3D"), vector_type);
        if (!base || !rotation || !scale || !std::ranges::all_of(*scale, [](double axis) {
                return std::isfinite(axis) && std::abs(axis) > 0.01;
            })) return false;
        auto corrected = rotate({-(*base)[0], -(*base)[1], 0}, *rotation, true);
        for (std::size_t i = 0; i < corrected.size(); ++i) corrected[i] /= (*scale)[i];
        return std::ranges::all_of(corrected, [](double value) { return std::isfinite(value) && std::abs(value) < 250.; }) &&
            set_relative(body, corrected);
    }

    bool center_tail(U::UObject* tail)
    {
        auto bone = U::FName{STR("Tail_01"), U::FNAME_Find};
        Call index{tail, STR("/Script/Engine.SkinnedMeshComponent:GetBoneIndex"), 2};
        if (bone.IsNone() || !index.name(STR("BoneName"), bone) || index.int_result() < 0)
        {
            Call first{tail, STR("/Script/Engine.SkinnedMeshComponent:GetBoneName"), 2};
            if (!first.integer(STR("BoneIndex"), 0) || (bone = first.name_result()).IsNone()) return false;
        }
        const auto transform = socket_transform(tail, bone, 2);
        const auto* scale = native_structure<Vector>(tail, STR("RelativeScale3D"), vector_type);
        if (!transform || !scale) return false;
        const Vector rotation{0, -10, 0};
        const auto origin = rotate({transform->Translation.X * (*scale)[0],
            transform->Translation.Y * (*scale)[1], transform->Translation.Z * (*scale)[2]}, rotation);
        return std::ranges::all_of(origin, [](double axis) { return std::isfinite(axis) && std::abs(axis) < 250.; }) &&
            set_relative(tail, {-origin[0], -origin[1], -origin[2]}, rotation);
    }

    U::UObject* material_at(U::UObject* component, int index)
    {
        Call call{component, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2};
        return call.integer(STR("ElementIndex"), index) ? call.object_result() : nullptr;
    }

    bool set_material(U::UObject* component, int index, U::UObject* material)
    {
        Call call{component, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2};
        return call.integer(STR("ElementIndex"), index) && call.object(STR("Material"), material) && call.run();
    }

    U::UObject* dynamic_material(U::UObject* component, int index, U::UObject* material)
    {
        Call call{component, STR("/Script/Engine.PrimitiveComponent:CreateDynamicMaterialInstance"), 4};
        return call.integer(STR("ElementIndex"), index) && call.object(STR("SourceMaterial"), material) &&
            call.name(STR("OptionalName"), U::FName{}) ? call.object_result() : nullptr;
    }

    void tint_material(U::UObject* material, const U::TCHAR* parameter, const std::optional<appearance::Color>& color)
    {
        if (!color) return;
        Call call{material, STR("/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue"), 2};
        const U::FName name{parameter, U::FNAME_Find};
        if (!name.IsNone() && call.name(STR("ParameterName"), name) &&
            call.structure(STR("Value"), STR("/Script/CoreUObject.LinearColor"), *color))
            call.run();
    }

    void texture_material(U::UObject* material, const U::TCHAR* parameter, U::UObject* value)
    {
        if (!value) return;
        Call call{material, STR("/Script/Engine.MaterialInstanceDynamic:SetTextureParameterValue"), 2};
        const U::FName name{parameter, U::FNAME_Find};
        if (!name.IsNone() && call.name(STR("ParameterName"), name) && call.object(STR("Value"), value)) call.run();
    }

    U::FName base_material(U::UObject* material)
    {
        auto* base = Call{material, STR("/Script/Engine.MaterialInterface:GetBaseMaterial"), 1}.object_result();
        return reflect::live(base) ? base->GetFName() : U::FName{};
    }

    int material_count(U::UObject* component)
    {
        return std::clamp(Call{component, STR("/Script/Engine.PrimitiveComponent:GetNumMaterials"), 1}.int_result(), 0, 24);
    }
