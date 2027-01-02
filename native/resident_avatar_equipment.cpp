#include "resident_avatar_equipment.hpp"
#include "resident_avatar_view.hpp"
#include "stock_recoil.hpp"
#include "resident_avatar_motion.hpp"
#include "content_paths.hpp"
#include "guest_primary_input.hpp"
#include "interaction_input.hpp"
#include "weather_reflection.hpp"

#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <ranges>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    namespace U = RC::Unreal;
    namespace reflect = silverfish::weather_reflection;
    namespace equipment = silverfish::resident_avatar_equipment;
    using silverfish::resident_avatar_view::retire_component;
    using silverfish::resident_avatar_view::ComponentMount;
    namespace appearance = silverfish::resident_avatar_appearance;
    using Vector = std::array<double, 3>;
    using Transform = U::FTransform_As500Plus;
    using Clock = std::chrono::steady_clock;
    constexpr auto scene_class = STR("/Script/Engine.SceneComponent");
    constexpr auto static_component = STR("/Script/Engine.StaticMeshComponent");
    constexpr auto skeletal_component = STR("/Script/Engine.SkeletalMeshComponent");
    constexpr auto child_actor_component = STR("/Script/Engine.ChildActorComponent");
    constexpr auto vector_struct = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_struct = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_struct = STR("/Script/CoreUObject.Transform");
    constexpr auto equipment_class = STR("/Game/Classes/Equipment/Equipment_Master_BP.Equipment_Master_BP_C");
    constexpr auto scope_class = STR("/Game/Classes/Weapons/Wep_Assets/Wep_Scopes/Scope_Master_BP.Scope_Master_BP_C");
    constexpr int max_nodes = 96;

    template<typename T> T* property(U::UObject* object, const U::TCHAR* name)
    {
        return reflect::valid(object) ? reflect::field<T>(object->GetClassPrivate(), name) : nullptr;
    }

    U::UObject* read_object(U::FObjectProperty* field, const void* value)
    {
        return field && field->GetSize() == sizeof(void*) && value
            ? field->GetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(value)) : nullptr;
    }

    U::UObject* object(U::UObject* source, const U::TCHAR* name)
    {
        return read_object(property<U::FObjectProperty>(source, name), source);
    }

    U::FName read_name(U::FNameProperty* field, const void* source)
    {
        return field && field->GetSize() == sizeof(U::FName)
            ? *field->ContainerPtrToValuePtr<U::FName>(source) : U::FName{};
    }

    U::FName name(U::UObject* source, const U::TCHAR* field)
    {
        return read_name(property<U::FNameProperty>(source, field), source);
    }

    U::FName literal(const U::TCHAR* value) { return U::FName{value, U::FNAME_Find}; }

    bool is_a(U::UObject* source, const U::TCHAR* path)
    {
        auto* type = reflect::find<U::UClass>(path);
        return reflect::valid(source) && type && source->IsA(type);
    }

    template<typename Visit> bool each_object(U::UObject* source, const U::TCHAR* name, int limit, Visit visit)
    {
        auto* field = property<U::FArrayProperty>(source, name);
        auto* inner = field ? U::CastField<U::FObjectProperty>(field->GetInner()) : nullptr;
        if (!inner || inner->GetSize() != sizeof(void*)) return false;
        U::FScriptArrayHelper values(field, field->ContainerPtrToValuePtr<void>(source));
        if (values.Num() < 0 || values.Num() > limit) return false;
        for (int index = 0; index < values.Num(); ++index)
            visit(inner->GetObjectPropertyValue(values.GetRawPtr(index)), index);
        return true;
    }

    class Call
    {
        U::UObject* receiver_{};
        U::UFunction* function_{};
        alignas(16) std::array<std::byte, 336> frame_{};

        template<typename T> T* parameter(const U::TCHAR* name, int size, bool result = false)
        {
            auto* arg = reflect::field<T>(function_, name);
            if (!arg || (size && arg->GetSize() != size) || arg->GetSize() <= 0 || arg->GetOffset_Internal() < 0 ||
                arg->GetOffset_Internal() + arg->GetSize() > function_->GetParmsSize() ||
                !arg->HasAnyPropertyFlags(U::CPF_Parm) || arg->HasAnyPropertyFlags(U::CPF_ReturnParm) != result ||
                (result && arg != function_->GetReturnProperty())) return nullptr;
            return arg;
        }

        template<typename T> void write(U::FProperty* field, const T& value)
        {
            std::memcpy(frame_.data() + field->GetOffset_Internal(), &value, sizeof(value));
        }

    public:
        Call(U::UObject* receiver, const U::TCHAR* path, int arity) : receiver_(receiver)
        {
            auto* function = reflect::live(receiver) ? reflect::find<U::UFunction>(path) : nullptr;
            auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
            if (owner && receiver->IsA(owner) && function->HasAnyFunctionFlags(U::FUNC_Native) &&
                !function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) && function->GetNumParms() == arity &&
                function->GetParmsSize() <= frame_.size()) function_ = function;
        }

        bool boolean(const U::TCHAR* key, bool value)
        {
            auto* arg = parameter<U::FBoolProperty>(key, 1);
            if (!arg) return false;
            arg->SetPropertyValueInContainer(frame_.data(), value);
            return true;
        }

        bool byte(const U::TCHAR* key, std::uint8_t value)
        {
            auto* arg = parameter<U::FProperty>(key, 1);
            if (!arg || (!U::CastField<U::FByteProperty>(arg) && !U::CastField<U::FEnumProperty>(arg))) return false;
            write(arg, value);
            return true;
        }

        bool integer(const U::TCHAR* key, std::int32_t value)
        {
            auto* arg = parameter<U::FIntProperty>(key, sizeof(value));
            if (!arg) return false;
            write(arg, value);
            return true;
        }

        bool fname(const U::TCHAR* key, U::FName value)
        {
            auto* arg = parameter<U::FNameProperty>(key, sizeof(value));
            if (!arg) return false;
            write(arg, value);
            return true;
        }

        bool reference(const U::TCHAR* key, U::UObject* value)
        {
            auto* arg = parameter<U::FObjectProperty>(key, sizeof(void*));
            auto* expected = arg ? arg->GetPropertyClass().Get() : nullptr;
            if (!expected || !reflect::valid(value) || !value->IsA(expected)) return false;
            arg->SetObjectPropertyValue(arg->ContainerPtrToValuePtr<void>(frame_.data()), value);
            return true;
        }

        bool component_type(U::UClass* type)
        {
            auto* arg = parameter<U::FClassProperty>(STR("Class"), sizeof(void*));
            auto* expected = arg ? arg->GetMetaClass().Get() : nullptr;
            if (!expected || !type || !type->IsChildOf(expected)) return false;
            arg->SetObjectPropertyValue(arg->ContainerPtrToValuePtr<void>(frame_.data()), type);
            return true;
        }

        template<typename T> bool structure(const U::TCHAR* key, const U::TCHAR* type, const T& value)
        {
            auto* arg = parameter<U::FStructProperty>(key, sizeof(value));
            if (!arg || !arg->GetStruct().Get() || arg->GetStruct().Get() != reflect::find<U::UScriptStruct>(type)) return false;
            write(arg, value);
            return true;
        }

        bool run()
        {
            if (!function_) return false;
            receiver_->ProcessEvent(function_, frame_.data());
            return true;
        }

        U::UObject* object_result()
        {
            auto* arg = parameter<U::FObjectProperty>(STR("ReturnValue"), sizeof(void*), true);
            return arg && run() ? read_object(arg, frame_.data()) : nullptr;
        }

        bool bool_result()
        {
            auto* arg = parameter<U::FBoolProperty>(STR("ReturnValue"), 1, true);
            return arg && run() && arg->GetPropertyValueInContainer(frame_.data());
        }

        template<typename Visit> void attached_actors(Visit visit)
        {
            auto* output = parameter<U::FArrayProperty>(STR("OutActors"), sizeof(void*) + 8);
            auto* inner = output ? U::CastField<U::FObjectProperty>(output->GetInner()) : nullptr;
            if (!inner || inner->GetSize() != sizeof(void*) || !output->HasAnyPropertyFlags(U::CPF_OutParm) ||
                !boolean(STR("bResetArray"), true) || !boolean(STR("bRecursivelyIncludeAttachedActors"), false))
                return;
            output->InitializeValue_InContainer(frame_.data());
            if (run())
            {
                U::FScriptArrayHelper values(output, output->ContainerPtrToValuePtr<void>(frame_.data()));
                if (values.Num() > 0 && values.Num() <= 24)
                    for (int i = 0; i < values.Num(); ++i) visit(inner->GetObjectPropertyValue(values.GetRawPtr(i)));
            }
            output->DestroyValue_InContainer(frame_.data());
        }

        template<typename T> std::optional<T> structure_result(const U::TCHAR* type)
        {
            auto* arg = parameter<U::FStructProperty>(STR("ReturnValue"), sizeof(T), true);
            if (!arg || !arg->GetStruct().Get() || arg->GetStruct().Get() != reflect::find<U::UScriptStruct>(type) || !run())
                return {};
            return *arg->ContainerPtrToValuePtr<T>(frame_.data());
        }
    };

    struct Pose
    {
        Vector location{}, rotation{}, scale{1, 1, 1};
    };

    std::optional<Pose> template_pose(U::UObject* source)
    {
        const auto read = [&](const U::TCHAR* key, const U::TCHAR* type, double limit) -> std::optional<Vector>
        {
            auto* value = property<U::FStructProperty>(source, key);
            if (!value || value->GetSize() != sizeof(Vector) || !value->GetStruct().Get() ||
                value->GetStruct().Get() != reflect::find<U::UScriptStruct>(type)) return {};
            const auto& vector = *value->ContainerPtrToValuePtr<Vector>(source);
            return std::ranges::all_of(vector, [limit](double v) { return std::isfinite(v) && std::abs(v) <= limit; })
                ? std::optional{vector} : std::nullopt;
        };
        auto location = read(STR("RelativeLocation"), vector_struct, 1000);
        auto rotation = read(STR("RelativeRotation"), rotator_struct, 10000);
        auto scale = read(STR("RelativeScale3D"), vector_struct, 50);
        if (!location || !rotation || !scale || std::ranges::any_of(*scale, [](double v) { return std::abs(v) < 0.0001; }))
            return {};
        return Pose{*location, *rotation, *scale};
    }

    bool move(U::UObject* component, const Pose& pose, const ComponentMount* mount = nullptr)
    {
        const auto current = [&] { return !mount || mount->attached_current(); };
        if (!current()) return false;
        Call placement{component, STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation"), 5};
        Call scale{component, STR("/Script/Engine.SceneComponent:SetRelativeScale3D"), 1};
        return placement.structure(STR("NewLocation"), vector_struct, pose.location) &&
            placement.structure(STR("NewRotation"), rotator_struct, pose.rotation) &&
            placement.boolean(STR("bSweep"), false) && placement.boolean(STR("bTeleport"), true) &&
            scale.structure(STR("NewScale3D"), vector_struct, pose.scale) &&
            placement.run() && current() && scale.run() && current();
    }

    bool rotate_component(U::UObject* component, const Vector& rotation, bool world)
    {
        // Both setters include an output SweepHitResult even with sweep disabled.
        Call set{component, world ? STR("/Script/Engine.SceneComponent:K2_SetWorldRotation") :
            STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation"), 4};
        return set.structure(STR("NewRotation"), rotator_struct, rotation) &&
            set.boolean(STR("bSweep"), false) && set.boolean(STR("bTeleport"), true) && set.run();
    }

    bool has_socket(U::UObject* parent, U::FName socket)
    {
        if (socket.IsNone()) return true;
        Call query{parent, STR("/Script/Engine.SceneComponent:DoesSocketExist"), 2};
        return query.fname(STR("InSocketName"), socket) && query.bool_result();
    }

    bool center_grip(U::UObject* rig, Pose& pose)
    {
        const auto grip = literal(STR("Wep_Root"));
        if (grip.IsNone() || !has_socket(rig, grip)) return false;
        Call query{rig, STR("/Script/Engine.SceneComponent:GetSocketTransform"), 3};
        if (!query.fname(STR("InSocketName"), grip) || !query.byte(STR("TransformSpace"), 2)) return false;
        const auto transform = query.structure_result<Transform>(transform_struct);
        if (!transform) return false;
        const auto& origin = transform->Translation;
        const Vector point{origin.X * pose.scale[0], origin.Y * pose.scale[1], origin.Z * pose.scale[2]};
        if (!std::ranges::all_of(point, [](double v) { return std::isfinite(v) && std::abs(v) <= 200; })) return false;
        const auto rotation = U::FRotator{pose.rotation[0], pose.rotation[1], pose.rotation[2]}.Quaternion();
        const Vector axis{rotation.GetX(), rotation.GetY(), rotation.GetZ()};
        const auto cross = [](const Vector& a, const Vector& b) {
            return Vector{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        };
        const auto once = cross(axis, point);
        const auto twice = cross(axis, once);
        for (std::size_t i = 0; i < point.size(); ++i)
            pose.location[i] = -(point[i] + 2 * (rotation.GetW() * once[i] + twice[i]));
        return true;
    }

    U::UObject* add_component(U::AActor* pawn, U::UObject* parent, U::FName socket,
        const U::TCHAR* type, bool mesh)
    {
        auto* component_class = reflect::find<U::UClass>(type);
        silverfish::resident_avatar_view::ComponentMount mount{pawn, parent};
        if (!component_class || !mount.parent_current() || !has_socket(parent, socket) || !mount.parent_current())
            return nullptr;
        Transform identity;
        identity = U::FTransform{};
        Call begin{pawn, STR("/Script/Engine.Actor:AddComponentByClass"), 5};
        Call finish{pawn, STR("/Script/Engine.Actor:FinishAddComponent"), 3};
        if (!begin.component_type(component_class) || !begin.boolean(STR("bManualAttachment"), true) ||
            !begin.structure(STR("RelativeTransform"), transform_struct, identity) ||
            !begin.boolean(STR("bDeferredFinish"), true) || !finish.boolean(STR("bManualAttachment"), true) ||
            !finish.structure(STR("RelativeTransform"), transform_struct, identity)) return nullptr;
        auto* component = begin.object_result();
        if (!reflect::live(component) || component->GetClassPrivate() != component_class) return nullptr;
        mount.component = component;
        const auto fail = [&]() -> U::UObject* { mount.retire(); return nullptr; };
        if (!mount.current()) return fail();
        Call mobility{component, STR("/Script/Engine.SceneComponent:SetMobility"), 1};
        if (!mobility.byte(STR("NewMobility"), 2) || !mobility.run() || !mount.current()) return fail();
        if (mesh)
        {
            Call collision{component, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1};
            Call overlap{component, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1};
            if (!collision.byte(STR("NewType"), 0) || !collision.run() || !mount.current() ||
                !overlap.boolean(STR("bInGenerateOverlapEvents"), false) || !overlap.run() || !mount.current() ||
                !reflect::set_visible(component, false) || !mount.current()) return fail();
        }
        if (!finish.reference(STR("Component"), component) || !finish.run() || !mount.current()) return fail();
        Call tick{component, STR("/Script/Engine.ActorComponent:SetComponentTickEnabled"), 1};
        Call attach{component, STR("/Script/Engine.SceneComponent:K2_AttachToComponent"), 7};
        if (!tick.boolean(STR("bEnabled"), false) || !tick.run() || !mount.current() ||
            !attach.reference(STR("Parent"), parent) || !attach.fname(STR("SocketName"), socket) ||
            !attach.byte(STR("LocationRule"), 2) || !attach.byte(STR("RotationRule"), 2) ||
            !attach.byte(STR("ScaleRule"), 0) || !attach.boolean(STR("bWeldSimulatedBodies"), false) ||
            !attach.bool_result() || !mount.current() || object(component, STR("AttachParent")) != parent)
            return fail();
        return component;
    }

    bool mesh_asset(const ComponentMount& mount, U::UObject* template_mesh, bool skeletal, bool poseable = false)
    {
        if (!mount.attached_current()) return false;
        auto* component = mount.component.Get();
        const auto* field = skeletal ? STR("SkinnedAsset") : STR("StaticMesh");
        auto* asset = object(template_mesh, field);
        if (!reflect::live(asset)) return false;
        const U::FWeakObjectPtr expected_asset{asset};
        const auto asset_current = [&] {
            return mount.attached_current() && expected_asset.Get() == asset && object(component, field) == asset;
        };
        // Copy the stock overrides before the mesh setter calls back into Unreal.
        // A callback can invalidate either the source array or the display mount.
        std::vector<std::pair<int, U::FWeakObjectPtr>> materials;
        each_object(template_mesh, STR("OverrideMaterials"), 32, [&](U::UObject* material, int index)
        {
            if (material) materials.emplace_back(index, material);
        });
        if (poseable)
        {
            Call set{component, STR("/Script/Engine.SkinnedMeshComponent:SetSkinnedAssetAndUpdate"), 2};
            if (!set.reference(STR("NewMesh"), asset) || !set.boolean(STR("bReinitPose"), true) ||
                !set.run() || !asset_current()) return false;
        }
        else if (skeletal)
        {
            Call set{component, STR("/Script/Engine.SkeletalMeshComponent:SetSkeletalMeshAsset"), 1};
            if (!set.reference(STR("NewMesh"), asset) || !set.run() || !asset_current() ||
                !silverfish::resident_avatar_view::keep_animation_updates_on_game_thread(
                    component, U::Cast<U::AActor>(reflect::owner(component)))) return false;
        }
        else
        {
            Call set{component, STR("/Script/Engine.StaticMeshComponent:SetStaticMesh"), 2};
            if (!set.reference(STR("NewMesh"), asset) || !set.bool_result() || !asset_current()) return false;
        }
        for (const auto& [index, handle] : materials)
        {
            auto* material = handle.Get();
            Call set{component, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2};
            if (!reflect::live(material) || !set.integer(STR("ElementIndex"), index) ||
                !set.reference(STR("Material"), material) || !set.run() || !asset_current()) return false;
        }
        return true;
    }

    using Guid = std::array<std::uint32_t, 4>;
    struct Node
    {
        U::UObject* component{};
        U::FName variable{}, parent{}, socket{};
        U::UStruct* defining_class{};
        Guid id{};
        bool visible{}, skeletal{}, needed{};
        U::UClass* optics_type{};
        U::UObject* optics_exterior{};
    };

    using Nodes = std::vector<Node>;

    Guid guid(U::FStructProperty* field, const void* source)
    {
        return field && field->GetSize() == sizeof(Guid) &&
            field->GetStruct().Get() == reflect::find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"))
            ? *field->ContainerPtrToValuePtr<Guid>(source) : Guid{};
    }

    void apply_overrides(U::UStruct* type, Nodes& nodes)
    {
        auto* handler = object(type, STR("InheritableComponentHandler"));
        auto* field = property<U::FArrayProperty>(handler, STR("Records"));
        auto* inner = field ? U::CastField<U::FStructProperty>(field->GetInner()) : nullptr;
        auto* record = inner ? inner->GetStruct().Get() : nullptr;
        if (!record || record != reflect::find<U::UScriptStruct>(STR("/Script/Engine.ComponentOverrideRecord"))) return;
        auto* entry_key = reflect::field<U::FStructProperty>(record, STR("ComponentKey"));
        auto* entry_template = reflect::field<U::FObjectProperty>(record, STR("ComponentTemplate"));
        auto* key = entry_key ? entry_key->GetStruct().Get() : nullptr;
        if (!entry_template || !key || key != reflect::find<U::UScriptStruct>(STR("/Script/Engine.ComponentKey"))) return;
        auto* owner = reflect::field<U::FClassProperty>(key, STR("OwnerClass"));
        auto* variable = reflect::field<U::FNameProperty>(key, STR("SCSVariableName"));
        auto* identity = reflect::field<U::FStructProperty>(key, STR("AssociatedGuid"));
        if (!owner || !variable || !identity) return;
        U::FScriptArrayHelper values(field, field->ContainerPtrToValuePtr<void>(handler));
        if (values.Num() < 0 || values.Num() > max_nodes) return;
        for (int i = 0; i < values.Num(); ++i)
        {
            auto* entry = values.GetRawPtr(i);
            auto* component = read_object(entry_template, entry);
            auto* key_value = entry_key->ContainerPtrToValuePtr<void>(entry);
            auto* origin = read_object(owner, key_value);
            const auto alias = read_name(variable, key_value);
            const auto id = guid(identity, key_value);
            if (!is_a(component, scene_class) || id == Guid{}) continue;
            const auto node = std::ranges::find_if(nodes, [&](const Node& row) {
                return row.defining_class == origin && row.variable == alias && row.id == id;
            });
            if (node != nodes.end()) node->component = component;
        }
    }

    bool add_nodes(U::UObject* scs, U::UStruct* type, Nodes& nodes)
    {
        std::vector<U::UObject*> script_nodes;
        if (!each_object(scs, STR("AllNodes"), max_nodes, [&](U::UObject* node, int) { script_nodes.push_back(node); }))
            return false;
        std::vector<std::pair<U::UObject*, U::FName>> parents;
        for (auto* node : script_nodes)
        {
            if (!is_a(node, STR("/Script/Engine.SCS_Node"))) return false;
            const auto alias = name(node, STR("InternalVariableName"));
            if (alias.IsNone() || !each_object(node, STR("ChildNodes"), max_nodes,
                [&](U::UObject* child, int) { parents.emplace_back(child, alias); })) return false;
        }
        for (auto* node : script_nodes)
        {
            auto* component = object(node, STR("ComponentTemplate"));
            if (!is_a(component, scene_class)) continue;
            auto alias = name(node, STR("InternalVariableName"));
            auto parent = name(node, STR("ParentComponentOrVariableName"));
            auto edge = std::ranges::find(parents, node, &std::pair<U::UObject*, U::FName>::first);
            if (parent.IsNone() && edge != parents.end()) parent = edge->second;
            if (alias == literal(STR("DefaultSceneRoot"))) continue;
            if (nodes.size() >= max_nodes || std::ranges::find(nodes, alias, &Node::variable) != nodes.end()) return false;
            nodes.push_back({component, alias, parent, name(node, STR("AttachToName")),
                type, guid(property<U::FStructProperty>(node, STR("VariableGuid")), node)});
        }
        return true;
    }

    Nodes authored_nodes(U::UClass* type, U::UClass* base)
    {
        if (!base || !type || !type->IsChildOf(base)) return {};
        std::vector<U::UStruct*> hierarchy;
        for (U::UStruct* inherited = type; inherited && hierarchy.size() < 32; inherited = inherited->GetSuperStruct())
        {
            hierarchy.push_back(inherited);
            if (inherited == base) break;
        }
        if (hierarchy.empty() || hierarchy.back() != base) return {};
        Nodes nodes;
        for (auto* layer : hierarchy | std::views::reverse)
        {
            apply_overrides(layer, nodes);
            auto* scs = object(layer, STR("SimpleConstructionScript"));
            if (scs && !add_nodes(scs, layer, nodes)) return {};
        }
        return nodes;
    }

    U::UClass* scope_type(U::UObject* mount)
    {
        if (!is_a(mount, child_actor_component)) return nullptr;
        auto* scope = U::Cast<U::UClass>(read_object(property<U::FClassProperty>(mount, STR("ChildActorClass")), mount));
        auto* base = reflect::find<U::UClass>(scope_class);
        return scope && base && scope->IsChildOf(base) ? scope : nullptr;
    }

    U::UObject* scope_exterior(U::UObject* mount, U::UClass* type)
    {
        auto* instance = object(mount, STR("ChildActorTemplate"));
        if (reflect::valid(instance) && instance->GetClassPrivate() == type && instance->GetOuterPrivate() == mount)
        {
            auto* body = object(instance, STR("Scope_Mesh"));
            auto* root = object(instance, STR("RootComponent"));
            if (is_a(body, static_component) && body->GetOuterPrivate() == instance && is_a(root, scene_class) &&
                root->GetOuterPrivate() == instance && object(body, STR("AttachParent")) == root &&
                reflect::valid(object(body, STR("StaticMesh")))) return body;
        }
        // Cooked attachment templates can leave their actor fields unbound.
        // The exterior then comes from the exact inherited scope SCS node.
        auto nodes = authored_nodes(type, reflect::find<U::UClass>(scope_class));
        const auto exterior = std::ranges::find(nodes, literal(STR("Scope_Mesh")), &Node::variable);
        if (exterior == nodes.end() || exterior->parent != literal(STR("DefaultSceneRoot")) || !exterior->socket.IsNone() ||
            !is_a(exterior->component, static_component) || !reflect::valid(object(exterior->component, STR("StaticMesh"))))
            return nullptr;
        return exterior->component;
    }

    Nodes authored_model(U::UClass* type, bool binoculars)
    {
        auto nodes = authored_nodes(type, reflect::find<U::UClass>(equipment_class));
        const auto rig_name = literal(STR("Wep_Skeli"));
        const auto melee_socket = literal(STR("Melee_Socket"));
        const auto rig = std::ranges::find(nodes, rig_name, &Node::variable);
        if (rig == nodes.end() || !is_a(rig->component, skeletal_component)) return {};
        for (auto& node : nodes) node.skeletal = is_a(node.component, skeletal_component);
        const auto held_branch = [&](Node& node)
        {
            std::vector<Node*> ancestry;
            auto* branch = &node;
            // Only keep the stock held mesh branch. Inventory displays, effects,
            // first-person-only actors and collision components stay uncreated.
            while (branch->variable != rig_name && ancestry.size() < nodes.size())
            {
                ancestry.push_back(branch);
                auto next = std::ranges::find(nodes, branch->parent, &Node::variable);
                if (next == nodes.end()) break;
                branch = &*next;
            }
            if (branch->variable != rig_name) ancestry.clear();
            return ancestry;
        };
        for (auto& node : nodes)
        {
            if (node.variable == rig_name || (!node.skeletal && !is_a(node.component, static_component)) ||
                !reflect::valid(object(node.component, node.skeletal ? STR("SkinnedAsset") : STR("StaticMesh")))) continue;
            auto ancestry = held_branch(node);
            if (ancestry.empty()) continue;
            auto* hidden = property<U::FBoolProperty>(node.component, STR("bHiddenInGame"));
            auto* visible = property<U::FBoolProperty>(node.component, STR("bVisible"));
            if (binoculars)
            {
                // The first-person viewport can hide this mesh while zoomed.
                auto* asset = !node.skeletal ? object(node.component, STR("StaticMesh")) : nullptr;
                if (!asset || asset->GetFName() != literal(STR("SM_Item_Binoculars_01"))) continue;
            }
            else if (!hidden || !visible || !visible->GetPropertyValueInContainer(node.component) ||
                (hidden->GetPropertyValueInContainer(node.component) && node.socket != melee_socket)) continue;
            node.visible = true;
            for (auto* ancestor : ancestry) ancestor->needed = true;
            rig->needed = true;
        }
        // An authored skeletal body can also carry visible sights or other
        // child meshes. Only the inherited linear rig is always a helper.
        auto* skin = object(rig->component, STR("SkinnedAsset"));
        auto* hidden = property<U::FBoolProperty>(rig->component, STR("bHiddenInGame"));
        auto* visible = property<U::FBoolProperty>(rig->component, STR("bVisible"));
        rig->visible = reflect::valid(skin) && skin->GetFName() != literal(STR("SK_Wep_Liniar_01")) &&
            visible && visible->GetPropertyValueInContainer(rig->component) &&
            hidden && !hidden->GetPropertyValueInContainer(rig->component);
        if (!rig->needed && !rig->visible) return {};
        for (auto& node : nodes)
        {
            auto* type = scope_type(node.component);
            if (!type || held_branch(node).empty()) continue;
            if (auto* exterior = scope_exterior(node.component, type))
            {
                node.optics_type = type;
                node.optics_exterior = exterior;
            }
        }
        return nodes;
    }

    U::UClass* resolve_class(std::string_view input, bool allow_load)
    {
        const auto slash = input.rfind('/');
        const auto dot = input.find('.');
        if (input.size() > 256 || !input.starts_with('/') || input.contains("//") || slash == input.npos ||
            dot == input.npos || dot <= slash + 1 || !input.ends_with("_C") ||
            input.substr(slash + 1, dot - slash - 1) != input.substr(dot + 1, input.size() - dot - 3) ||
            !std::ranges::all_of(input.substr(0, dot), [](char ch) {
                return ch == '/' || ch == '_' || ch == '-' || (ch >= '0' && ch <= '9') ||
                    (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
            })) return nullptr;
        const RC::StringType path(input.begin(), input.end());
        if (auto* type = reflect::find<U::UClass>(path.c_str())) return type;
        if (!allow_load) return nullptr;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!reflect::exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        const auto blueprint = path.substr(0, path.size() - 2);
        auto asset = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(U::FName{blueprint.c_str(), U::FNAME_Add});
        if (!asset.PackageName().IsNone()) U::UAssetRegistryHelpers::GetAsset(asset);
        return reflect::find<U::UClass>(path.c_str());
    }

    #include "resident_avatar_lighter.inc"
    #include "resident_avatar_flashlight.inc"

    struct StockMask
    {
        U::FWeakObjectPtr component, owner, stock;
    };

    struct ScopeMount
    {
        U::FName field{};
        U::FWeakObjectPtr type;
    };

    #include "resident_avatar_weapon_cycle.inc"

    // Only ever placed over an owned remote display mesh. The underlying
    // character keeps evaluating its normal gait and stance throughout.
    struct ArmPose
    {
        U::FWeakObjectPtr pose;
        bool covered{};
    };

    namespace arms
    {
        using V = U::FVector::As500Plus;
        struct CarryGrip { V right{}, left{}; };
    }

    struct View
    {
        U::FWeakObjectPtr world, pawn, body, stock_actor, weapon_rig;
        WeaponCycle cycle;
        struct Recoil
        {
            Pose start, peak;
            Clock::time_point fired;
            double recovery{};
        } recoil;
        struct Lenses : ArmPose
        {
            U::FWeakObjectPtr mesh, grip;
            U::FName socket{};
            Pose rest{}, origin{};
            arms::CarryGrip carry;
            Clock::time_point start{};
            double grip_origin{}, grip_weight{};
            bool raised{}, unsupported{};
        } lenses;
        Pose weapon_rest, sight_origin;
        std::optional<Vector> sight;
        Clock::time_point sight_start{};
        struct BeamAim
        {
            U::FWeakObjectPtr spot;
            Clock::time_point start{};
            Vector origin{};
            bool aimed{};
        } beam_aim;
        Clock::time_point drawing{}, holstering{};
        std::string session, visit, held;
        std::vector<U::FWeakObjectPtr> components;
        std::vector<StockMask> masks;
        std::vector<U::FName> mesh_fields;
        std::vector<ScopeMount> optics;
        LighterRig lighter;
        U::FWeakObjectPtr held_light_mount, offhand_light_mount;
        FlashlightView held_light, offhand_light;
        flashlight::State flashlight_state;
        Pose held_light_pose;
        appearance::Held stance{};
        Clock::time_point next_check{};
        bool tried_load{}, tried_offhand_load{};
    };
    std::unordered_map<std::int32_t, View> views;

    struct VisorView
    {
        U::FWeakObjectPtr world, pawn, helmet;
        std::string session, visit;
        FlashlightView beam;
        Clock::time_point next_check{};
    };
    std::unordered_map<std::int32_t, VisorView> visors;

    bool current_weapon_body(U::UWorld* world, std::int32_t player, const View& view)
    {
        const auto avatar = silverfish::resident_avatar_view::components(world, player);
        return avatar && avatar->pawn == view.pawn.Get() && avatar->body == view.body.Get();
    }

    bool weapon_mounted(const View& view, U::UObject* rig, U::UObject* pawn)
    {
        if (!reflect::live(rig) || rig->GetOuterPrivate() != pawn || reflect::owner(rig) != pawn ||
            object(rig, STR("AttachParent")) != view.body.Get() || !reflect::live(object(rig, STR("SkinnedAsset"))))
            return false;
        const auto hand = literal(STR("Weapon_Socket01"));
        auto* socket = property<U::FNameProperty>(rig, STR("AttachSocketName"));
        return !hand.IsNone() && socket && socket->GetPropertyValueInContainer(rig) == hand;
    }

    double eased_progress(Clock::time_point start, Clock::time_point now, double seconds)
    {
        const double t = std::clamp(std::chrono::duration<double>(now - start).count() / seconds, 0., 1.);
        return t * t * (3. - 2. * t);
    }

    Vector blend_angles(const Vector& from, const Vector& to, double amount)
    {
        Vector result{};
        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = from[i] + amount * std::remainder(to[i] - from[i], 360.);
        return result;
    }

    // Compose lowering with the draw arc. Starting a holster in ADS used to
    // overwrite the return to the wrist with an immediate jump to hip fire.
    Pose sight_pose(View& view, Clock::time_point now)
    {
        auto pose = view.weapon_rest;
        if (view.sight_start == Clock::time_point{}) return pose;
        const double blend = eased_progress(view.sight_start, now, .15);
        pose.rotation = blend_angles(view.sight_origin.rotation, pose.rotation, blend);
        for (std::size_t i = 0; i < pose.location.size(); ++i)
            pose.location[i] = std::lerp(view.sight_origin.location[i], pose.location[i], blend);
        if (blend >= 1.) view.sight_start = {};
        return pose;
    }

    // NPC poses animate the wrist. The stock NPC aim graph normally corrects
    // the barrel afterward. Keep the display gun on its socket and apply the
    // observer's smoothed sight line only to its rotation during ADS.
    bool track_sights(View& view, U::UObject* pawn, const std::optional<Vector>& sight,
        Clock::time_point now, bool stowing = false)
    {
        const bool cancel_recoil = stowing && view.recoil.recovery > 0.;
        if (view.sight == sight && view.sight_start == Clock::time_point{} && !cancel_recoil) return true;
        auto* rig = view.weapon_rig.Get();
        if (!weapon_mounted(view, rig, pawn)) return false;
        const bool transition = bool(view.sight) != bool(sight);
        if (transition)
        {
            Call orientation{rig, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), 1};
            const auto before = orientation.structure_result<Vector>(rotator_struct);
            Call mode{rig, STR("/Script/Engine.SceneComponent:SetAbsolute"), 3};
            if (!mode.boolean(STR("bNewAbsoluteLocation"), false) ||
                !mode.boolean(STR("bNewAbsoluteRotation"), bool(sight)) ||
                !mode.boolean(STR("bNewAbsoluteScale"), false) || !mode.run()) return false;
            view.sight_start = {};
            // Start from the actual rendered barrel, including a reversed
            // transition. Lowering returns to the animated hand's frame.
            if (before)
            {
                if (!sight && !rotate_component(rig, *before, true)) return false;
                const auto relative = template_pose(rig);
                view.sight_origin = relative.value_or(view.weapon_rest);
                if (sight) view.sight_origin.rotation = *before;
                else if (!relative) view.sight_origin.rotation = {0., -90., 0.};
                view.sight_start = now;
            }
            // Recoil keyframes in the old reference frame cannot interpolate
            // across this boundary.
            view.recoil = {};
        }
        else if (cancel_recoil)
        {
            view.sight_origin = template_pose(rig).value_or(view.weapon_rest);
            view.sight_start = now;
            view.recoil = {};
        }
        view.sight = sight;
        // The barrel points along rig +Y. Swapping pitch and roll is only
        // exact on a single axis. When leaning and aiming vertically, rotate
        // the mount into the full sight frame instead of adding Euler angles.
        constexpr Vector mount{0., -90., 0.};
        auto& rotation = view.weapon_rest.rotation;
        rotation = mount;
        if (sight)
        {
            const auto [pitch, yaw, roll] = *sight;
            rotation = {roll, yaw - 90., -pitch};
            if (pitch != 0. && roll != 0.)
                rotation = silverfish::stock_recoil::compose(mount, *sight).value_or(rotation);
        }
        if (view.recoil.recovery > 0.) { view.sight_start = {}; return true; }
        return stowing || move(rig, sight_pose(view, now));
    }

    // The wrist and the sight line are different reference frames. Capture
    // the actual beam in the destination frame, even on a mid-aim reversal.
    void track_offhand_beam(View& view, Clock::time_point now)
    {
        auto& aim = view.beam_aim;
        auto* beam = view.offhand_light.spot.Get();
        if (!beam || !view.offhand_light.visible) { aim = {}; return; }
        const bool aiming = view.sight.has_value();
        if (aim.spot.Get() != beam || aim.aimed != aiming)
        {
            aim = {beam, {}, {}, aiming};
            if (aiming)
            {
                Call orientation{beam, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), 1};
                if (const auto before = orientation.structure_result<Vector>(rotator_struct))
                    aim = {beam, now, *before, true};
            }
            else if (const auto before = template_pose(beam))
                aim = {beam, now, before->rotation, false};
        }
        else if (!aiming && aim.start == Clock::time_point{}) return;
        auto target = view.sight.value_or(Vector{0., 90., 0.});
        if (aim.start != Clock::time_point{})
        {
            const double blend = eased_progress(aim.start, now, .15);
            target = blend_angles(aim.origin, target, blend);
            if (blend >= 1.) aim.start = {};
        }
        rotate_component(beam, target, aiming);
    }

    // Repose only a private visual copy of the current animation. The live
    // skeletal mesh remains the animation source, including for gait and sockets.
    void release_pose(ArmPose& layer, U::AActor* pawn, U::UObject* body)
    {
        if (layer.covered && reflect::live(body) && reflect::owner(body) == pawn)
            reflect::set_visible(body, true);
        layer.covered = false;
        if (auto* copy = layer.pose.Get()) retire_component(copy, pawn);
        layer.pose.Reset();
    }

    void release_grip(View& view)
    {
        release_pose(view.lenses, U::Cast<U::AActor>(view.pawn.Get()), view.body.Get());
    }

    namespace arms
    {
        using Q = U::FQuat::As500Plus;
        V plus(V a, V b) { return {a.X+b.X,a.Y+b.Y,a.Z+b.Z}; }
        V minus(V a, V b) { return {a.X-b.X,a.Y-b.Y,a.Z-b.Z}; }
        V scale(V a, double k) { return {a.X*k,a.Y*k,a.Z*k}; }
        double dot(V a, V b) { return a.X*b.X+a.Y*b.Y+a.Z*b.Z; }
        double length(V v) { return std::sqrt(dot(v,v)); }
        V cross(V a, V b) { return {a.Y*b.Z-a.Z*b.Y,a.Z*b.X-a.X*b.Z,a.X*b.Y-a.Y*b.X}; }
        V rotate(Q q, V v)
        {
            V xyz{q.X,q.Y,q.Z};
            return plus(v,scale(cross(xyz,plus(cross(xyz,v),scale(v,q.W))),2.));
        }

        bool point(Q& q, V a, V b)
        {
            // Swing the bone's authored axis onto the new segment, preserving twist.
            const auto axis = cross(a,b);
            const auto w = length(a)*length(b) + dot(a,b);
            const double norm = std::sqrt(dot(axis,axis)+w*w);
            if (!(norm > 1.e-6 && norm < 1.e5)) return false;
            const V old{q.X,q.Y,q.Z};
            const auto xyz = scale(plus(plus(scale(old,w),scale(axis,q.W)),cross(axis,old)),1./norm);
            q = Q{xyz.X,xyz.Y,xyz.Z,(w*q.W-dot(axis,old))/norm};
            return true;
        }

        std::optional<Transform> world_bone(U::UObject* body, U::FName bone)
        {
            Call get{body, STR("/Script/Engine.SceneComponent:GetSocketTransform"), 3};
            if (bone.IsNone() || !get.fname(STR("InSocketName"), bone) || !get.byte(STR("TransformSpace"), 0)) return {};
            return get.structure_result<Transform>(transform_struct);
        }

        std::optional<Transform> world_frame(U::UObject* component)
        {
            Call get{component, STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"), 1};
            return get.structure_result<Transform>(transform_struct);
        }

        bool solve(U::UObject* body, U::UObject* copy, const Transform& face, bool left, double blend, V offset,
            const V* carry)
        {
            const auto upper = literal(left ? STR("LeftArm") : STR("RightArm"));
            const auto lower = literal(left ? STR("LeftForeArm") : STR("RightForeArm"));
            const auto wrist = literal(left ? STR("LeftHand") : STR("RightHand"));
            auto a = world_bone(body,upper), b = world_bone(body,lower), c = world_bone(body,wrist);
            if (!a || !b || !c) return false;
            const auto arm = minus(b->Translation,a->Translation);
            const auto forearm = minus(c->Translation,b->Translation);
            const double u = length(arm), v = length(forearm);
            if (!(u > 8 && u < 60 && v > 8 && v < 60)) return false;
            const double side = left ? -1. : 1.;
            const auto handle = plus(face.Translation, rotate(face.Rotation,offset));
            const auto start = carry ? plus(face.Translation, rotate(face.Rotation,*carry)) : c->Translation;
            const auto target = plus(start,scale(minus(handle,start),blend));
            const auto reach = minus(target,a->Translation);
            const double d = length(reach);
            if (!(d > .01 && d < 150.)) return false;
            const auto direction = scale(reach,1./d);
            const double radius = std::clamp(d,std::abs(u-v)+.05,u+v-.05);
            // Bend outward and down, avoiding an elbow flip as the gaze passes level.
            const auto pole = plus(scale(arm,1.-blend),scale(rotate(face.Rotation,{0.,side*.8,-1.}),u*blend));
            const auto bend = minus(pole,scale(direction,dot(direction,pole)));
            if (length(bend) < .01) return false;
            const double along = (u*u-v*v+radius*radius)/(2.*radius);
            const auto elbow = plus(scale(direction,along),scale(bend,std::sqrt(std::max(0.,u*u-along*along))/length(bend)));
            if (!point(a->Rotation,arm,elbow) || !point(b->Rotation,forearm,minus(scale(direction,radius),elbow))) return false;
            b->Translation = plus(a->Translation,elbow);
            auto set = [&](U::FName name, const Transform& bone) {
                Call write{copy, STR("/Script/Engine.PoseableMeshComponent:SetBoneTransformByName"), 3};
                return write.fname(STR("BoneName"), name) && write.structure(STR("InTransform"),transform_struct,bone) &&
                    write.byte(STR("BoneSpace"),0) && write.run();
            };
            return set(upper,*a) && set(lower,*b);
        }
    }

    bool guide_hands(ArmPose& layer, U::AActor* pawn, U::UObject* body, const Transform& face,
        double blend, arms::V right, std::optional<arms::V> left, const arms::CarryGrip* carry = nullptr)
    {
        ComponentMount mount{pawn,body};
        auto* copy = layer.pose.Get();
        if (!copy)
        {
            if (reflect::flag(body, STR("bVisible")) != true) return false;
            copy = add_component(pawn,body,{},STR("/Script/Engine.PoseableMeshComponent"),true);
            if (!copy) return false;
            layer.pose = copy;
            mount.component = copy;
            Call tick{copy,STR("/Script/Engine.ActorComponent:SetComponentTickEnabled"),1};
            if (!mesh_asset(mount,body,true,true) || !tick.boolean(STR("bEnabled"),true) || !tick.run()) return false;
        }
        mount.component = copy;
        if (!mount.attached_current() || object(copy,STR("SkinnedAsset")) != object(body,STR("SkinnedAsset"))) return false;
        Call pose{copy,STR("/Script/Engine.PoseableMeshComponent:CopyPoseFromSkeletalComponent"),1};
        if (!pose.reference(STR("InComponentToCopy"),body) || !pose.run() ||
            (left && !arms::solve(body,copy,face,true,blend,*left,carry ? &carry->left : nullptr)) ||
            !arms::solve(body,copy,face,false,blend,right,carry ? &carry->right : nullptr)) return false;
        if (!layer.covered)
        {
            if (!reflect::set_visible(copy,true) || !reflect::set_visible(body,false)) return false;
            layer.covered = true;
        }
        return true;
    }

    constexpr double lens_reach = 29.;

    bool grip_lenses(View& view, U::AActor* pawn, U::UObject* head)
    {
        auto& lens = view.lenses;
        auto* body = view.body.Get();
        if (!reflect::live(body) || !reflect::live(head)) return false;
        const double blend = lens.grip_weight;
        if (!lens.raised && blend <= .001) return false;
        auto face = arms::world_frame(head);
        if (!face) return false;
        if (blend < 1.)
        {
            // The stock rifle clip can already have both wrists at eye level
            // while the lenses are still at the belt. Follow the moving mesh,
            // keeping the elbow plane in the head frame as the lenses rotate.
            Call at{lens.mesh.Get(),STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"),1};
            const auto point = at.structure_result<Vector>(vector_struct);
            if (!point) return false;
            face->Translation = arms::minus({(*point)[0],(*point)[1],(*point)[2]},
                arms::rotate(face->Rotation, {lens_reach,0.,0.}));
            if (blend == 0.)
            {
                // Capture once at the start of a full lift. A partial reversal
                // keeps the same two endpoints and the current grip weight.
                const auto right = arms::world_bone(body, literal(STR("RightHand")));
                const auto left = arms::world_bone(body, literal(STR("LeftHand")));
                if (!right || !left) return false;
                const auto& q = face->Rotation;
                const arms::Q inverse{-q.X,-q.Y,-q.Z,q.W};
                lens.carry = {arms::rotate(inverse, arms::minus(right->Translation,face->Translation)),
                              arms::rotate(inverse, arms::minus(left->Translation,face->Translation))};
                return true;
            }
        }
        return guide_hands(lens, pawn, body, *face, blend, {23.,11.,-4.}, arms::V{23.,-11.,-4.},
            blend < 1. ? &lens.carry : nullptr);
    }

    std::optional<Vector> stock_use_rotation(const U::FQuat::As500Plus& rotation);

    // Evaluate the authored carry socket in the same frame as the posed arms.
    // During a crouch-to-stand clip change, the stock wrist can jump *after*
    // the copy has been posed. Only follow that wrist directly once at rest.
    std::optional<Pose> carry_target(const View::Lenses& lens, U::UObject* body)
    {
        const auto root = arms::world_frame(body);
        const auto grip = lens.socket.IsNone() ? arms::world_frame(lens.grip.Get()) :
            arms::world_bone(lens.grip.Get(), lens.socket);
        if (!root || !grip) return {};
        const auto& r = root->Rotation;
        const arms::Q inverse{-r.X,-r.Y,-r.Z,r.W};
        const auto& g = grip->Rotation;
        const auto& l = lens.rest.location;
        const auto& s = grip->Scale3D;
        const auto& b = root->Scale3D;
        const auto offset = arms::rotate(g, {l[0]*s.X,l[1]*s.Y,l[2]*s.Z});
        const auto local = arms::rotate(inverse, arms::plus(offset, arms::minus(grip->Translation, root->Translation)));
        if (!(std::abs(b.X) > .0001 && std::abs(b.Y) > .0001 && std::abs(b.Z) > .0001)) return {};
        const Vector location{local.X/b.X,local.Y/b.Y,local.Z/b.Z};
        if (!std::ranges::all_of(location, [](double x) { return std::isfinite(x) && std::abs(x) < 1000.; })) return {};
        const arms::V a{inverse.X,inverse.Y,inverse.Z}, v{g.X,g.Y,g.Z};
        const auto xyz = arms::plus(arms::cross(a,v), arms::plus(arms::scale(a,g.W), arms::scale(v,inverse.W)));
        const auto frame = stock_use_rotation({xyz.X,xyz.Y,xyz.Z,inverse.W*g.W - arms::dot(a,v)});
        if (!frame) return {};
        const auto rotation = silverfish::stock_recoil::compose(lens.rest.rotation, *frame);
        if (!rotation) return {};
        return Pose{location, *rotation, lens.rest.scale};
    }

    // Transfer only the observer's display mesh. Keep its world pose across
    // a parent change, including if aim reverses partway through the arc.
    bool look_through(View& view, U::AActor* pawn, U::UObject* head, bool raise, Clock::time_point now)
    {
        auto& lens = view.lenses;
        auto* mesh = lens.mesh.Get();
        auto* grip = lens.grip.Get();
        if (!reflect::live(mesh) || !reflect::live(grip) || reflect::owner(mesh) != pawn) return false;
        raise = raise && reflect::live(head) && reflect::owner(head) == pawn;
        const bool lowering = !raise && (lens.raised || lens.start != Clock::time_point{});
        auto* parent = raise ? head : lowering ? view.body.Get() : grip;
        ComponentMount mount{pawn, parent};
        mount.component = mesh;
        const auto attach = [&](ComponentMount& destination, U::UObject* target, U::FName socket)
        {
            Call link{mesh, STR("/Script/Engine.SceneComponent:K2_AttachToComponent"), 7};
            return destination.current() && link.reference(STR("Parent"), target) && link.fname(STR("SocketName"), socket) &&
                link.byte(STR("LocationRule"), 1) && link.byte(STR("RotationRule"), 1) &&
                link.byte(STR("ScaleRule"), 0) && link.boolean(STR("bWeldSimulatedBodies"), false) &&
                link.bool_result() && destination.attached_current();
        };
        if (raise != lens.raised || !mount.attached_current())
        {
            if (!attach(mount, parent, parent == grip ? lens.socket : U::FName{})) return false;
            if (parent == grip) return move(mesh, lens.rest, &mount);
            const auto relative = template_pose(mesh);
            if (!relative) return false;
            lens.origin = *relative;
            // The lenses retain their rendered pose on reparenting. Keep the
            // same fraction of arm reach if the player changes their mind.
            lens.grip_origin = lens.grip_weight;
            lens.raised = raise;
            lens.unsupported = false;
            lens.start = now;
        }
        if (lens.start == Clock::time_point{}) return true;
        const double blend = eased_progress(lens.start, now, raise ? .30 : .24);
        const auto previous = lens.grip_weight;
        lens.grip_weight = std::lerp(lens.grip_origin, raise ? 1. : 0., blend);
        if (!raise && lens.grip_weight <= .001)
        {
            ComponentMount rest{pawn,grip};
            rest.component = mesh;
            lens.start = {};
            lens.grip_weight = 0.;
            return attach(rest, grip, lens.socket) && move(mesh, lens.rest, &rest);
        }
        Pose target{{lens_reach, 0., 0.}, {}, lens.rest.scale};
        double fraction = blend;
        if (!raise)
        {
            const auto carry = carry_target(lens, parent);
            if (!carry) return false;
            target = *carry;
            // Ease the remaining distance to the live destination, instead
            // of replaying the whole arc against each new wrist position.
            fraction = 1. - lens.grip_weight / previous;
        }
        for (std::size_t i = 0; i < 3; ++i)
            target.location[i] = std::lerp(lens.origin.location[i], target.location[i], fraction);
        target.rotation = blend_angles(lens.origin.rotation, target.rotation, fraction);
        if (!raise) lens.origin = target;
        if (blend >= 1.) lens.start = {};
        return move(mesh, target, &mount);
    }

    // A short hand-space arc for guns with no third-person equip sequence.
    // Never move the stock actor or its collision. The last draw frame is the
    // exact authored socket transform, even after a long frame.
    bool carry_arc(View& view, U::UObject* pawn, Clock::time_point now, bool lowering)
    {
        auto* rig = view.weapon_rig.Get();
        if ((view.stance != appearance::Held::handgun && view.stance != appearance::Held::long_gun) ||
            !weapon_mounted(view, rig, pawn) || reflect::flag(pawn, STR("Dead")) != false) return false;
        auto& start = lowering ? view.holstering : view.drawing;
        if (start == Clock::time_point{})
        {
            // Reversing an unfinished draw starts at its current arc position.
            auto& previous = lowering ? view.drawing : view.holstering;
            const double reversed = previous == Clock::time_point{} ? 0. :
                std::clamp(1. - std::chrono::duration<double>(now - previous).count() / (lowering ? .21 : .16), 0., 1.);
            start = now - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>{
                reversed * (lowering ? .16 : .21)});
            previous = {};
        }
        const double ease = eased_progress(start, now, lowering ? .16 : .21);
        const double amount = lowering ? ease : 1. - ease;
        auto pose = sight_pose(view, now);
        pose.rotation[0] -= 32. * amount;
        pose.rotation[2] += 12. * amount;
        pose.location[2] -= 3. * amount;
        if (!move(rig, pose)) return false;
        if (ease >= 1.) start = {};
        return ease < 1.;
    }

    bool only_owner(U::UObject* component, bool value)
    {
        Call call{component, STR("/Script/Engine.PrimitiveComponent:SetOnlyOwnerSee"), 1};
        return call.boolean(STR("bNewOnlyOwnerSee"), value) && call.run();
    }

    // The attachment and the held-item descriptor travel independently. Keep
    // masking an old stock model until it actually leaves this remote pawn.
    void release_masks(View& view, bool switching)
    {
        auto* world = U::Cast<U::UWorld>(view.world.Get());
        auto* pawn = view.pawn.Get();
        std::erase_if(view.masks, [&](const StockMask& mask) {
            auto* component = mask.component.Get();
            auto* stock = mask.stock.Get();
            if (!component || !world || !reflect::live_actor(mask.owner.Get(), world) ||
                reflect::owner(component) != mask.owner.Get()) return true;
            if (switching && pawn && reflect::live_actor(stock, world) &&
                (object(stock, STR("User")) == pawn || object(stock, STR("Owner")) == pawn ||
                 Call{stock, STR("/Script/Engine.Actor:GetAttachParentActor"), 1}.object_result() == pawn))
                return false;
            only_owner(component, false);
            return true;
        });
        view.stock_actor.Reset();
    }

    void retire(View& view, bool switching = false)
    {
        auto* pawn = U::Cast<U::AActor>(view.pawn.Get());
        auto* world = U::Cast<U::UWorld>(view.world.Get());
        if (reflect::live(world) && reflect::live_actor(pawn, world))
        {
            auto* rig = view.weapon_rig.Get();
            if (reflect::live(rig) && rig->GetOuterPrivate() == pawn && reflect::owner(rig) == pawn)
                stop_weapon_cycle(rig, view.cycle);
            release_grip(view);
            release_masks(view, switching);
            extinguish(pawn, view.lighter);
            retire_flashlight(pawn, view.held_light);
            retire_flashlight(pawn, view.offhand_light);
            if (auto* mount = view.offhand_light_mount.Get()) retire_component(mount, pawn);
            for (auto& weak : view.components | std::views::reverse)
                if (auto* component = weak.Get()) retire_component(component, pawn);
        }
        // Actor teardown owns its components. Drop our state without
        // restoring visibility or changing animation ticks on that pawn.
        view.cycle = {};
        view.weapon_rig.Reset();
        view.lenses = {};
        view.sight.reset();
        view.sight_start = {};
        view.recoil = {};
        view.drawing = view.holstering = {};
        if (!switching) view.masks.clear();
        view.stock_actor.Reset();
        view.components.clear();
        view.mesh_fields.clear();
        view.optics.clear();
        view.lighter = {};
        view.held_light_mount.Reset();
        view.offhand_light_mount.Reset();
        view.held_light = {};
        view.offhand_light = {};
        view.beam_aim = {};
    }

    U::UObject* equipped(const View& view, U::UClass* type)
    {
        auto* pawn = view.pawn.Get();
        auto* world = U::Cast<U::UWorld>(view.world.Get());
        if (!reflect::live_actor(pawn, world)) return nullptr;
        const auto matches = [&](U::UObject* actor) {
            return reflect::live_actor(actor, world) && actor->GetClassPrivate() == type &&
                (object(actor, STR("User")) == pawn || object(actor, STR("Owner")) == pawn) &&
                Call{actor, STR("/Script/Engine.Actor:GetAttachParentActor"), 1}.object_result() == pawn;
        };
        if (auto* actor = object(pawn, STR("EquipedItem")); matches(actor)) return actor;
        // The equipment actor can replicate its attachment before the pawn
        // receives EquipedItem. Ambiguous witnesses leave the stock view alone.
        U::UObject* result{};
        bool ambiguous{};
        Call{pawn, STR("/Script/Engine.Actor:GetAttachedActors"), 3}.attached_actors([&](U::UObject* actor)
        {
            if (!matches(actor)) return;
            if (result && result != actor) ambiguous = true;
            result = actor;
        });
        return ambiguous ? nullptr : result;
    }

    void mask_stock(View& view, U::UClass* type)
    {
        auto* stock = equipped(view, type);
        if (stock != view.stock_actor.Get() || !view.masks.empty()) release_masks(view, true);
        if (!stock) return;
        view.stock_actor = stock;
        const auto mask = [&](U::UObject* component, U::UObject* owner)
        {
            if (reflect::owner(component) != owner || reflect::flag(component, STR("bOnlyOwnerSee")) != false) return;
            if (only_owner(component, true) && std::ranges::none_of(view.masks,
                [&](const auto& row) { return row.component.Get() == component; }))
                view.masks.push_back({component, owner, stock});
        };
        for (const auto field : view.mesh_fields)
        {
            const auto key = field.ToString();
            mask(object(stock, key.c_str()), stock);
        }
        auto* world = U::Cast<U::UWorld>(view.world.Get());
        for (const auto& optics : view.optics)
        {
            auto* expected = optics.type.Get();
            const auto key = optics.field.ToString();
            auto* mount = object(stock, key.c_str());
            if (!expected || reflect::owner(mount) != stock || scope_type(mount) != expected) continue;
            auto* child = object(mount, STR("ChildActor"));
            if (!reflect::live_actor(child, world) || child->GetClassPrivate() != expected) continue;
            auto* root = object(child, STR("RootComponent"));
            if (reflect::owner(root) != child || object(root, STR("AttachParent")) != mount) continue;
            mask(object(child, STR("Scope_Mesh")), child);
        }
    }

    bool mount(View& view, U::UClass* type)
    {
        auto* pawn = U::Cast<U::AActor>(view.pawn.Get());
        auto* body = view.body.Get();
        const bool binoculars = view.stance == appearance::Held::optic &&
            view.held == silverfish::resident_avatar_motion::binoculars;
        auto nodes = authored_model(type, binoculars);
        if (nodes.empty()) return false;
        const auto rig_name = literal(STR("Wep_Skeli"));
        const auto melee_socket = literal(STR("Melee_Socket"));
        const auto melee = std::ranges::any_of(nodes, [&](const auto& node) {
            return node.visible && !melee_socket.IsNone() && node.socket == melee_socket;
        });
        const auto hand = literal(STR("Weapon_Socket01"));
        if (hand.IsNone() || !has_socket(body, hand)) return false;
        std::vector<U::UObject*> mounted(nodes.size());
        std::vector<ComponentMount> visible;
        const auto attach_node = [&](auto&& self, std::size_t index) -> U::UObject*
        {
            if (mounted[index]) return mounted[index];
            const auto& node = nodes[index];
            const bool rig = node.variable == rig_name;
            auto* parent = body;
            if (!rig)
            {
                const auto found = std::ranges::find(nodes, node.parent, &Node::variable);
                if (found == nodes.end()) return nullptr;
                parent = self(self, static_cast<std::size_t>(found - nodes.begin()));
            }
            if (!parent) return nullptr;
            auto pose = template_pose(node.component);
            if (!pose) return nullptr;
            if (rig && (view.stance == appearance::Held::handgun || view.stance == appearance::Held::long_gun))
            {
                pose->location = {};
                pose->rotation = {0, -90, 0};
            }
            const bool mesh = node.visible || node.skeletal;
            const auto* kind = node.skeletal ? skeletal_component : mesh ? static_component : scene_class;
            ComponentMount model_mount{pawn, parent};
            auto* component = add_component(pawn, parent, rig ? hand : node.socket, kind, mesh);
            if (!component) return nullptr;
            model_mount.component = component;
            view.components.emplace_back(component);
            if ((mesh && !mesh_asset(model_mount, node.component, node.skeletal)) ||
                (rig && melee && !center_grip(component, *pose)) || !move(component, *pose, &model_mount)) return nullptr;
            if (mesh) view.mesh_fields.push_back(node.variable);
            if (rig && node.skeletal)
            {
                view.weapon_rig = component;
                view.weapon_rest = *pose;
            }
            if (node.visible && binoculars && !node.skeletal)
            {
                view.lenses.mesh = component;
                view.lenses.grip = parent;
                view.lenses.socket = node.socket;
                view.lenses.rest = *pose;
            }
            if (node.visible) visible.push_back(model_mount);
            return mounted[index] = component;
        };

        for (std::size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].visible && !attach_node(attach_node, i)) return false;
        if (visible.empty()) return false;
        if (view.held == lighter::item) view.lighter = bind_lighter(nodes, mounted);

        for (std::size_t i = 0; i < nodes.size(); ++i)
        {
            const auto& node = nodes[i];
            if (!node.optics_exterior || view.optics.size() >= 4) continue;
            const auto pose = template_pose(node.optics_exterior);
            if (!pose) continue;
            const auto before = view.components.size();
            const auto field_count = view.mesh_fields.size();
            auto* pivot = attach_node(attach_node, i);
            ComponentMount optic_mount{pawn, pivot};
            auto* exterior = pivot ? add_component(pawn, pivot, {}, static_component, true) : nullptr;
            if (exterior) view.components.emplace_back(exterior);
            optic_mount.component = exterior;
            if (exterior && mesh_asset(optic_mount, node.optics_exterior, false) && move(exterior, *pose, &optic_mount))
            {
                view.optics.push_back({node.variable, node.optics_type});
                visible.push_back(optic_mount);
                continue;
            }
            // An unsupported mount must not remove the main held item or
            // leave an orphaned pivot behind on the remote avatar.
            while (view.components.size() > before)
            {
                auto* component = view.components.back().Get();
                view.components.pop_back();
                if (!component) continue;
                if (auto found = std::ranges::find(mounted, component); found != mounted.end()) *found = nullptr;
                retire_component(component, pawn);
            }
            view.mesh_fields.resize(field_count);
        }
        const auto light = std::ranges::find(nodes, literal(flashlight_slot), &Node::variable);
        if (light != nodes.end() && is_flashlight_mount(light->component))
        {
            if (const auto pose = template_pose(reflect::find(flashlight_template)))
            {
                // The exact SCS parent and socket carry the emitter along with
                // the stock held model. The mount remains a scene component.
                const auto parent = std::ranges::find(nodes, light->parent, &Node::variable);
                if (parent != nodes.end() && mounted[static_cast<std::size_t>(parent - nodes.begin())])
                {
                    view.held_light_mount = attach_node(attach_node, static_cast<std::size_t>(light - nodes.begin()));
                    view.held_light_pose = *pose;
                }
            }
        }
        mask_stock(view, type);
        return std::ranges::all_of(visible, [](const ComponentMount& mount) {
            return mount.attached_current() && reflect::set_visible(mount.component.Get(), true) && mount.attached_current();
        });
    }

    void project_flashlights(View& view, flashlight::State state)
    {
        view.flashlight_state = state;
        auto* pawn = U::Cast<U::AActor>(view.pawn.Get());
        auto* world = U::Cast<U::UWorld>(view.world.Get());
        if (auto* held = view.held_light_mount.Get())
        {
            auto* equipped = view.stock_actor.Get();
            const auto stock = state.held && equipped ? stock_spot(world, equipped) : StockSpot{};
            update_flashlight(pawn, held, view.held_light_pose, view.held_light, state.held, stock);
        }
        auto* offhand = view.offhand_light_mount.Get();
        if (!state.offhand)
        {
            retire_flashlight(pawn, view.offhand_light);
            if (offhand) retire_component(offhand, pawn);
            view.offhand_light_mount.Reset();
            return;
        }
        if (!offhand)
        {
            if (!reflect::find(flashlight_mesh) && !view.tried_offhand_load)
            {
                view.tried_offhand_load = true;
                resolve_class("/Game/Classes/Equipment/Eqp_Flashlight.Eqp_Flashlight_C", true);
            }
            offhand = mount_offhand_flashlight(pawn, view.body.Get());
            if (!offhand) return;
            view.offhand_light_mount = offhand;
        }
        constexpr Pose stock_offhand_pose{{0, 21.66062, 0}, {0, 90, 0}};
        update_flashlight(pawn, offhand, stock_offhand_pose, view.offhand_light, state.offhand, {});
    }

    void retire(VisorView& visor)
    {
        auto* pawn = U::Cast<U::AActor>(visor.pawn.Get());
        if (reflect::live(pawn)) retire_flashlight(pawn, visor.beam);
    }

    void project_visor(U::UWorld* world, const appearance::Descriptor& descriptor,
        const silverfish::resident_avatar_view::Components& avatar)
    {
        const auto token = descriptor.look.flashlight.visor;
        auto* mount = avatar.helmet ? avatar.helmet : avatar.body;
        const auto socket = avatar.helmet ? U::FName{} : literal(STR("HelmetSocket"));
        if (!token || (!avatar.helmet && socket.IsNone()) ||
            (avatar.helmet && reflect::owner(mount) != avatar.pawn))
        {
            if (auto old = visors.find(descriptor.player_id); old != visors.end())
            {
                retire(old->second);
                visors.erase(old);
            }
            return;
        }
        auto& visor = visors[descriptor.player_id];
        if (visor.world.Get() != world || visor.pawn.Get() != avatar.pawn || visor.helmet.Get() != mount ||
            visor.session != descriptor.session || visor.visit != descriptor.visit)
        {
            retire(visor);
            visor = {world, avatar.pawn, mount, descriptor.session, descriptor.visit};
        }
        const auto now = Clock::now();
        if (now < visor.next_check && visor.beam.token == token) return;
        visor.next_check = now + std::chrono::milliseconds(500);
        auto* defaults = visor_defaults(resolve_class(descriptor.look.helmet, false));
        if (const auto pose = visor_light_matches(defaults, token) ? visor_pose(defaults) : std::nullopt)
            update_flashlight(avatar.pawn, mount, *pose, visor.beam, token, stock_spot(world, avatar.pawn, true), socket);
        else
        {
            retire_flashlight(avatar.pawn, visor.beam);
            visor.beam.token = token;
        }
    }
    #include "resident_avatar_consumable.inc"
}

silverfish::resident_lighter::Mode silverfish::resident_lighter::capture(U::UWorld* world, U::UObject* pawn, U::UObject* equipment)
{
    return local_lighter(world, pawn, equipment);
}

silverfish::resident_flashlight::State silverfish::resident_flashlight::capture(U::UWorld* world, U::UObject* pawn,
    U::UObject* save, U::UObject* equipment, U::UClass* helmet)
{
    return local_flashlight(world, pawn, save, equipment, helmet);
}

void equipment::sync(U::UWorld* world, const appearance::Descriptor& descriptor,
    const resident_avatar_view::Components& avatar, bool between_samples)
{
    if (!reflect::live(world) || !reflect::live_actor(avatar.pawn, world) || !reflect::live(avatar.body) ||
        reflect::owner(avatar.body) != avatar.pawn || descriptor.player_id < 0 || descriptor.visit.empty()) return;
    if (!between_samples) project_visor(world, descriptor, avatar);
    else if (!views.contains(descriptor.player_id)) return;
    const auto empty = descriptor.look.held_class.empty() || descriptor.look.held_kind == appearance::Held::none ||
        silverfish::resident_avatar_motion::stowed(world, descriptor.visit, descriptor.player_id);
    if (empty && !views.contains(descriptor.player_id)) return;
    auto& view = views[descriptor.player_id];
    const bool same_peer = view.world.Get() == world && view.pawn.Get() == avatar.pawn &&
        view.body.Get() == avatar.body && view.session == descriptor.session && view.visit == descriptor.visit;
    if (between_samples && (!same_peer || view.held.empty() ||
        (empty && view.holstering == Clock::time_point{}) ||
        (!empty && (view.held != descriptor.look.held_class || view.stance != descriptor.look.held_kind)))) return;
    if (empty)
    {
        const auto now = Clock::now();
        if (same_peer && !view.held.empty() && track_sights(view, avatar.pawn, {}, now, true) &&
            carry_arc(view, avatar.pawn, now, true))
        {
            track_offhand_beam(view, now);
            return;
        }
        if (!view.held.empty() || !same_peer) retire(view, same_peer);
        else if (Clock::now() >= view.next_check) release_masks(view, true);
        view.held.clear();
        if (view.masks.empty()) views.erase(descriptor.player_id);
        else if (Clock::now() >= view.next_check) view.next_check = Clock::now() + std::chrono::milliseconds(500);
        return;
    }
    if (!same_peer || view.held != descriptor.look.held_class || view.stance != descriptor.look.held_kind)
    {
        retire(view, same_peer);
        auto masks = std::move(view.masks);
        view = {};
        view.masks = std::move(masks);
        view.world = world;
        view.pawn = avatar.pawn;
        view.body = avatar.body;
        view.session = descriptor.session;
        view.visit = descriptor.visit;
        view.held = descriptor.look.held_class;
        view.stance = descriptor.look.held_kind;
    }
    const auto now = Clock::now();
    if (view.lenses.mesh.Get() && !look_through(view, avatar.pawn, avatar.head_pivot,
        silverfish::resident_avatar_motion::sight_line(world, descriptor.visit, descriptor.player_id).has_value(), now))
    {
        retire(view);
        view.next_check = now + std::chrono::milliseconds(500);
        return;
    }
    auto& lens = view.lenses;
    if (lens.mesh.Get() && avatar.owns_body && !lens.unsupported && (lens.raised || lens.covered) &&
        !grip_lenses(view, avatar.pawn, avatar.head_pivot))
    {
        lens.unsupported = lens.raised && now != lens.start;
        release_grip(view);
    }
    // A live component can lose its mount before the periodic equipment check.
    if ((view.cycle.length || view.recoil.recovery > 0.) &&
        !weapon_mounted(view, view.weapon_rig.Get(), avatar.pawn))
    {
        retire(view);
        view.next_check = {};
    }
    advance_weapon_cycle(world, avatar.pawn, view.weapon_rig.Get(), view.cycle, now);
    if ((view.drawing != Clock::time_point{} || view.holstering != Clock::time_point{}) &&
        (view.recoil.recovery > 0. || !carry_arc(view, avatar.pawn, now, false))) view.drawing = view.holstering = {};
    if (view.recoil.recovery > 0.)
    {
        auto* rig = view.weapon_rig.Get();
        if (!reflect::live(rig) || rig->GetOuterPrivate() != avatar.pawn)
            view.recoil = {};
        else
        {
            constexpr double rise = .05;
            const double elapsed = std::chrono::duration<double>(now - view.recoil.fired).count();
            const auto& first = elapsed < rise ? view.recoil.start : view.recoil.peak;
            const auto& last = elapsed < rise ? view.recoil.peak : view.weapon_rest;
            const double t = std::clamp(elapsed < rise ? elapsed / rise : (elapsed - rise) / view.recoil.recovery, 0., 1.);
            const double blend = t * t * (3. - 2. * t);
            Vector translation{}, rotation{};
            for (std::size_t axis = 0; axis < translation.size(); ++axis)
            {
                translation[axis] = std::lerp(first.location[axis], last.location[axis], blend);
                rotation[axis] = first.rotation[axis] + std::remainder(last.rotation[axis] - first.rotation[axis], 360.) * blend;
            }
            Call position{rig, STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation"), 5};
            const bool placed = position.structure(STR("NewLocation"), vector_struct, translation) &&
                position.structure(STR("NewRotation"), rotator_struct, rotation) &&
                position.boolean(STR("bSweep"), false) && position.boolean(STR("bTeleport"), true) && position.run();
            if (!placed || elapsed >= rise + view.recoil.recovery) view.recoil = {};
        }
    }
    if ((view.stance == appearance::Held::handgun || view.stance == appearance::Held::long_gun) &&
        view.drawing == Clock::time_point{} && !view.components.empty() &&
        !track_sights(view, avatar.pawn,
            silverfish::resident_avatar_motion::sight_line(world, descriptor.visit, descriptor.player_id), now))
    {
        retire(view, true);
        view.next_check = now + std::chrono::milliseconds(500);
        return;
    }
    track_offhand_beam(view, now);
    if (between_samples)
    {
        // Continue the 200 ms lid motion each frame. Only full updates may
        // change mode, light the flame or play the latch sound.
        if (view.lighter.animation != Clock::time_point{})
            update_lighter(avatar.pawn, view.lighter, view.lighter.mode, now);
        return;
    }
    update_lighter(avatar.pawn, view.lighter, descriptor.look.lighter, now);
    const auto light = descriptor.look.flashlight;
    if (now < view.next_check)
    {
        if (light != view.flashlight_state) project_flashlights(view, light);
        return;
    }
    view.next_check = now + std::chrono::milliseconds(500);
    auto* type = resolve_class(view.held, !view.tried_load);
    view.tried_load = true;
    if (!type) return;
    if (!view.components.empty() && weapon_mounted(view, view.weapon_rig.Get(), avatar.pawn) &&
        std::ranges::all_of(view.components, [](auto& component) { return component.Get(); }))
    {
        mask_stock(view, type);
        project_flashlights(view, light);
        return;
    }
    retire(view);
    if (!mount(view, type))
    {
        retire(view);
        view.next_check = now + std::chrono::seconds(2);
    }
    else
    {
        carry_arc(view, avatar.pawn, now, false);
        update_lighter(avatar.pawn, view.lighter, descriptor.look.lighter, now);
        project_flashlights(view, light);
    }
}

bool equipment::play_cycle(U::UWorld* world, U::AActor* listener, std::string_view visit, std::int32_t player,
    std::string_view weapon, std::string_view animation)
{
    const auto found = views.find(player);
    if (!U::IsInGameThreadRaw() || !reflect::live_actor(listener, world) || found == views.end()) return false;
    auto& view = found->second;
    auto* pawn = view.pawn.Get();
    auto* rig = view.weapon_rig.Get();
    if (view.world.Get() != world || view.visit != visit || view.held != weapon || pawn == listener ||
        !current_weapon_body(world, player, view) ||
        !reflect::live_actor(pawn, world) || reflect::flag(pawn, STR("Dead")) != false ||
        !weapon_mounted(view, rig, pawn)) return false;
    const U::FWeakObjectPtr original_pawn{pawn}, original_body{view.body.Get()};
    const bool started = start_weapon_cycle(listener, rig, resolve_class(view.held, false), animation, view.cycle, [&] {
        return original_pawn.Get() == pawn && original_body.Get() && view.body.Get() == original_body.Get() &&
            view.weapon_rig.Get() == rig && current_weapon_body(world, player, view) &&
            reflect::live_actor(pawn, world) && reflect::flag(pawn, STR("Dead")) == false &&
            weapon_mounted(view, rig, pawn);
    });
    if (started && view.cycle.reload)
        silverfish::resident_avatar_motion::signal(world, visit, player,
            silverfish::resident_avatar_motion::Action::reload, view.cycle.length);
    return started;
}

bool equipment::play_recoil(U::UWorld* world, U::AActor* listener, std::string_view visit, std::int32_t player,
    std::string_view weapon, const Vector& offset, const Vector& angles, double recovery)
{
    const auto found = views.find(player);
    if (!U::IsInGameThreadRaw() || !reflect::live_actor(listener, world) || found == views.end() ||
        !silverfish::stock_recoil::valid(offset, angles, recovery)) return false;
    auto& view = found->second;
    auto* pawn = view.pawn.Get();
    auto* rig = view.weapon_rig.Get();
    if (view.world.Get() != world || view.visit != visit || view.held != weapon || pawn == listener ||
        !current_weapon_body(world, player, view) ||
        (view.stance != appearance::Held::handgun && view.stance != appearance::Held::long_gun) ||
        !reflect::live_actor(pawn, world) || reflect::flag(pawn, STR("Dead")) != false ||
        !weapon_mounted(view, rig, pawn)) return false;
    const auto now = template_pose(rig);
    const auto rotation = silverfish::stock_recoil::compose(view.weapon_rest.rotation, angles);
    if (!now || !rotation) return false;
    auto peak = view.weapon_rest;
    peak.rotation = *rotation;
    for (std::size_t axis = 0; axis < offset.size(); ++axis) peak.location[axis] += offset[axis];
    view.recoil = {*now, peak, Clock::now(), recovery};
    return true;
}

void equipment::advance_remote_uses(U::UWorld* world, std::string_view visit,
    std::span<const appearance::Descriptor> peers)
{
    retain_consumables(world, visit, peers);
}

void equipment::retain(U::UWorld* world, std::string_view visit, std::span<const appearance::Descriptor> peers)
{
    // Restore any consumable's temporary equipment visibility before removing the old mounts.
    retain_consumables(world, visit, peers);
    const auto admitted = [&](auto& entry)
    {
        const auto& view = entry.second;
        return view.world.Get() == world && view.visit == visit &&
            std::ranges::any_of(peers, [&](const auto& peer) {
                return peer.player_id == entry.first && peer.session == view.session && peer.visit == view.visit;
            });
    };
    std::erase_if(views, [&](auto& entry) {
        if (admitted(entry) && current_weapon_body(world, entry.first, entry.second)) return false;
        retire(entry.second);
        return true;
    });
    std::erase_if(visors, [&](auto& entry) {
        auto& visor = entry.second;
        const auto avatar = admitted(entry) ? resident_avatar_view::components(world, entry.first) : std::nullopt;
        if (avatar && avatar->pawn == visor.pawn.Get() && (avatar->helmet ? avatar->helmet : avatar->body) == visor.helmet.Get())
            return false;
        retire(visor);
        return true;
    });
}

void equipment::retire_for_pawn(U::AActor* pawn)
{
    if (!pawn || !U::IsInGameThreadRaw()) return;
    // Stop consumables first so their visibility cleanup still has its original mounts.
    for (auto& use : consumables)
        if (use.pawn.Get() == pawn) stop_use(use);
    const auto attached_to_pawn = [pawn](auto& entry) {
        if (entry.second.pawn.Get() != pawn) return false;
        retire(entry.second);
        return true;
    };
    std::erase_if(views, attached_to_pawn);
    std::erase_if(visors, attached_to_pawn);
}

void equipment::clear()
{
    clear_consumables();
    for (auto& [id, view] : views) retire(view);
    views.clear();
    for (auto& [id, visor] : visors) retire(visor);
    visors.clear();
}

void equipment::observe_consumable_use(U::UObject* item, U::UFunction* function, U::UObject* pawn, std::string_view map)
{
    if (map.empty() || !function || !pawn || !U::IsInGameThreadRaw()) return;
    static const U::FName primary{STR("Use_Item_Primary"), U::FNAME_Add};
    static const U::FName effects{STR("ApplyItemEffects"), U::FNAME_Add};
    const auto name = function->GetFName();
    if ((name != primary && name != effects) || function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) ||
        function->GetReturnProperty() || !reflect::live(pawn) || !reflect::live(item)) return;
    if ((name == primary && (function->GetNumParms() != 2 || (function != reflect::find<U::UFunction>(consumable_begin) &&
        item->GetFunctionByNameInChain(name) != function))) ||
        (name == effects && (function->GetNumParms() || item->GetFunctionByNameInChain(name) != function))) return;
    if (object(item, STR("Player_Ref")) != pawn || object(item, STR("Owner")) != pawn ||
        object(item, STR("Instigator")) != pawn || reflect::flag(item, STR("BeingUsed")) != true ||
        reflect::flag(pawn, STR("UsingItem")) != true) return;
    if (std::ranges::any_of(observed_consumables, [item](const auto& seen) { return seen.Get() == item; })) return;
    auto* world = pawn->GetWorld();
    auto* actor = U::Cast<U::AActor>(item);
    auto* type = item->GetClassPrivate();
    auto* root = object(item, STR("RootComponent"));
    auto* arrow = object(pawn, STR("Prop_Arrow"));
    auto* role = property<U::FByteProperty>(item, STR("Role"));
    if (!actor || !reflect::live_actor(actor, world) || !role || role->GetPropertyValueInContainer(item) != 3 ||
        !consumable_defaults(type) || !root || !arrow || object(root, STR("AttachParent")) != arrow ||
        reflect::owner(root) != item || reflect::owner(arrow) != pawn ||
        !(native_interaction_input::is_resident_pawn(pawn, true) ||
          native_interaction_input::is_resident_pawn(pawn, false))) return;
    const auto path = RC::to_utf8_string(type->GetPathName());
    if (relay_consumable(static_cast<U::AActor*>(pawn), path, use_location(actor), map))
    {
        observed_consumables[next_consumable] = item;
        next_consumable = (next_consumable + 1) % observed_consumables.size();
    }
}

int equipment::present_local_consumable(U::UWorld* world, U::AActor* pawn, std::string_view map, std::string_view item)
{
    if (!U::IsInGameThreadRaw() || !reflect::live_actor(pawn, world) || map.empty() ||
        reflect::flag(pawn, STR("Dead")) != false || reflect::flag(pawn, STR("UsingItem")) != false ||
        !native_interaction_input::is_resident_pawn(pawn, true) || !content_paths::item_class(item)) return 0;

    auto* arrow = object(pawn, STR("Prop_Arrow"));
    auto* type = resolve_class(item, true);
    auto* defaults = consumable_defaults(type);
    if (!defaults || !is_a(arrow, scene_class) || reflect::owner(arrow) != pawn ||
        RC::to_utf8_string(type->GetPathName()) != item ||
        !mount_use_prop(local_consumable, world, pawn, arrow, {}, {}, -1, type, defaults, item, 5.)) return 0;

    const auto point = use_location(pawn);
    local_use_sound = object(defaults, STR("UseSound"));
    if (use_coordinates(point, 1e7)) play_item_sound(pawn, object(defaults, STR("EquipSound")), point);
    relay_consumable(pawn, item, point, map);
    return static_cast<int>(std::ceil((local_consumable.duration + .8) * 1000.));
}

bool equipment::local_consumable_pending()
{
    return local_consumable.duration > 0;
}

void equipment::advance_local_consumable(U::UWorld* world)
{
    auto& use = local_consumable;
    if (!local_consumable_pending()) return;
    auto* pawn = U::Cast<U::AActor>(use.pawn.Get());
    auto* controller = object(pawn, STR("Controller"));
    const auto elapsed = std::chrono::duration<double>(Clock::now() - use.start).count();
    if (!world || use.world.Get() != world || !reflect::live_actor(pawn, world) ||
        object(controller, STR("Pawn")) != pawn ||
        use.body.Get() != object(pawn, STR("Prop_Arrow")) || reflect::flag(pawn, STR("Dead")) != false ||
        elapsed >= use.duration + .8 || !position_use(use, elapsed))
    {
        stop_use(use);
        local_use_sound = U::FWeakObjectPtr{};
        return;
    }
    if (auto* sound = local_use_sound.Get(); elapsed >= .3 && sound)
    {
        const auto point = use_location(pawn);
        if (use_coordinates(point, 1e7)) play_item_sound(pawn, sound, point);
        local_use_sound = U::FWeakObjectPtr{};
    }
}

bool equipment::taking_bite(U::UWorld* world, std::string_view visit, std::int32_t id)
{
    const auto slot = std::ranges::find(consumables, id, &UseProp::player_id);
    return slot != consumables.end() && slot->oral && slot->world.Get() == world &&
        slot->visit == visit && slot->prop.Get();
}

unsigned equipment::play_consumable(U::UWorld* world, U::UObject* listener, std::string_view visit,
    std::int32_t player_id, std::string_view item, const Vector& location)
{
    if (!U::IsInGameThreadRaw() || !reflect::live_actor(listener, world) || player_id < 0 || visit.empty() ||
        !content_paths::item_class(item) || !use_coordinates(location, 1e7)) return 0;
    const auto observer = static_cast<U::AActor*>(listener)->K2_GetActorLocation();
    if (std::hypot(location[0] - observer.X(), location[1] - observer.Y(), location[2] - observer.Z()) > 5000.)
        return 0;
    auto* type = resolve_class(item, true);
    auto* defaults = consumable_defaults(type);
    if (!defaults || RC::to_utf8_string(type->GetPathName()) != item) return 0;
    unsigned result = play_item_sound(listener, object(defaults, STR("UseSound")), location) ? use_audio : 0;
    double seconds = .8;
    if (start_use_prop(world, visit, player_id, type, defaults, item))
    {
        result |= use_visual;
        const auto slot = std::ranges::find(consumables, player_id, &UseProp::player_id);
        if (slot != consumables.end())
        {
            if (slot->oral) return result;
            seconds = std::min(slot->duration + .8, 4.);
        }
    }
    silverfish::resident_avatar_motion::signal(world, visit, player_id,
        silverfish::resident_avatar_motion::Action::use, seconds);
    return result;
}

bool equipment::play_pickup(U::UWorld* world, U::UObject* listener, std::string_view item, const Vector& location)
{
    if (!U::IsInGameThreadRaw() || !reflect::live_actor(listener, world) ||
        !content_paths::item_class(item) || !use_coordinates(location, 1e7)) return false;
    const auto observer = static_cast<U::AActor*>(listener)->K2_GetActorLocation();
    if (std::hypot(location[0] - observer.X(), location[1] - observer.Y(), location[2] - observer.Z()) > 1800.)
        return false;
    auto* type = resolve_class(item, false);
    auto* base = reflect::find<U::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
    if (!type || !base || !type->IsChildOf(base) || RC::to_utf8_string(type->GetPathName()) != item) return false;
    auto* defaults = type->GetClassDefaultObject().Get();
    auto* attenuation = reflect::find(
        STR("/Game/Assets/Sounds/SoundClasses/SmallSound_Attenuation.SmallSound_Attenuation"));
    return reflect::valid(defaults) && defaults->GetClassPrivate() == type &&
        defaults->HasAnyFlags(U::RF_ClassDefaultObject) && is_a(attenuation, STR("/Script/Engine.SoundAttenuation")) &&
        play_item_sound(listener, object(defaults, STR("Sound_Inventory")), location, attenuation);
}
