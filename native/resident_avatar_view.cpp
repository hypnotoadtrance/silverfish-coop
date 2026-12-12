#include "resident_avatar_view.hpp"

#include "resident_avatar_equipment.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <Helpers/String.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Rotator.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    namespace appearance = silverfish::resident_avatar_appearance;
    namespace census = silverfish::session_observation;
    namespace view = silverfish::resident_avatar_view;
    namespace reflect = silverfish::weather_reflection;
    namespace U = RC::Unreal;
    using Clock = std::chrono::steady_clock;
    using Asset = const U::TCHAR*;

#include "resident_avatar_view_engine.inc"

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto armor_type = STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C");
    constexpr auto helmet_type = STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C");
    constexpr auto tracker_path =
        "/Game/Classes/NPCs/NPC_Assets/NPM_EyeTracker_BP.NPM_EyeTracker_BP_C";
    constexpr auto body_path = "/Game/Classes/NPCs/NPC_Assets/CharacterModels/Player_NoArmor.Player_NoArmor";
    constexpr auto head_path = "/Game/Classes/Player/PlayerAssets/HelmetMeshes/SM_Head_UV_01.SM_Head_UV_01";
    constexpr auto idle_path = "/Game/Classes/NPCs/NPC_Assets/Animations/Idle_Unarmed.Idle_Unarmed";
    constexpr auto long_tail = "/Game/Classes/NPCs/NPC_Assets/NPC_Tails/SK_Tail_01.SK_Tail_01";

    struct Assets
    {
        U::UObject *body{}, *head{}, *plumage{}, *tail{}, *helmet{}, *armor_material{}, *scale{}, *eye_outline{}, *idle{};
        bool skeletal_tail{}, hide_plumage{}, long_tail{};
    };

    struct EyeMaterial
    {
        U::FWeakObjectPtr material, original_override;
        U::FArrayProperty* overrides{};
        U::FObjectProperty* element{};
        int slot{-1};

        U::UObject* active_override(U::UObject* head) const
        {
            if (!reflect::live(head) || !overrides || !element || slot < 0) return nullptr;
            U::FScriptArrayHelper entries(overrides, overrides->ContainerPtrToValuePtr<void>(head));
            return slot < entries.Num() ? element->GetObjectPropertyValue(entries.GetRawPtr(slot)) : nullptr;
        }

        U::UObject* current(U::UObject* head) const
        {
            auto* owned = material.Get();
            return owned && active_override(head) == owned ? owned : nullptr;
        }

        void restore(U::UObject* head)
        {
            if (current(head)) set_material(head, slot, original_override.Get());
            *this = {};
        }
    };

    struct Peer
    {
        U::FWeakObjectPtr pawn, movement, body, head, plumage, tail, helmet, head_pivot;
        std::int32_t id{-1};
        std::uint64_t revision{};
        std::optional<appearance::Appearance> applied;
        Clock::time_point next_attempt{}, head_retry{}, next_attachment_check{};
        bool seen{}, owns_body{}, hides_stock_mesh{}, hide_plumage{}, has_plumage{}, has_tail{}, has_helmet{};
        EyeMaterial eyes;
    };

    struct Resource
    {
        U::FWeakObjectPtr object;
        bool unavailable{};
    };

    struct Frame
    {
        U::FWeakObjectPtr world, driver;
        std::string session, visit, map;
        std::vector<Peer> peers;
        std::unordered_map<std::string, Resource> resources;
        Clock::time_point now{}, next_load{};
        bool pending_load{};
    } frame;

    bool path_valid(std::string_view path)
    {
        const auto dot = path.find('.');
        return path.size() >= 5 && path.size() <= 256 && path.front() == '/' &&
            dot != path.npos && dot > 1 && dot + 1 < path.size() && !path.contains("//") &&
            path.find('.', dot + 1) == path.npos && std::ranges::all_of(path, [](char ch) {
                return ch == '_' || ch == '-' || ch == '/' || ch == '.' ||
                    (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
            });
    }

    U::UObject* load(const std::string& path)
    {
        if (!path_valid(path)) return nullptr;
        if (const auto previous = frame.resources.find(path); previous != frame.resources.end())
        {
            if (auto* cached = previous->second.object.Get()) return cached;
            if (previous->second.unavailable) return nullptr;
        }
        const auto name = RC::to_wstring(path);
        auto* asset = reflect::find(name.c_str());
        if (!asset)
        {
            if (frame.now < frame.next_load)
            {
                frame.pending_load = true;
                return nullptr;
            }
            // Loading an authored asset is a cold path. Limit missing package
            // loads across the whole observation when several peers appear.
            frame.next_load = frame.now + std::chrono::milliseconds{100};
            asset = U::FSoftObjectPath{U::FString{name.c_str()}}.TryLoad();
        }
        if (frame.resources.size() < 192) frame.resources.insert_or_assign(path, Resource{asset, !reflect::live(asset)});
        return reflect::live(asset) ? asset : nullptr;
    }

    U::UObject* load(const std::string& path, Asset expected)
    {
        auto* asset = load(path);
        auto* type = asset ? reflect::find<U::UClass>(expected) : nullptr;
        return type && asset->IsA(type) ? asset : nullptr;
    }

    U::UObject* defaults(const std::string& path, Asset ancestor)
    {
        auto* type = U::Cast<U::UClass>(load(path));
        auto* base = type ? reflect::find<U::UClass>(ancestor) : nullptr;
        if (!base || !type->IsChildOf(base) || type == base) return nullptr;
        auto* object = type->GetClassDefaultObject().Get();
        return reflect::valid(object) && object->GetClassPrivate() == type &&
            object->HasAnyFlags(U::RF_ClassDefaultObject) ? object : nullptr;
    }

    U::UObject* reference(U::UObject* object, const U::TCHAR* field)
    {
        // Stock default objects are valid here and have the qualified class
        // established by defaults(). Other appearance reads use live actors.
        auto* value = reflect::valid(object) ? reflect::field<U::FObjectProperty>(object->GetClassPrivate(), field) : nullptr;
        auto* target = value ? value->GetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(object)) : nullptr;
        return reflect::live(target) ? target : nullptr;
    }

    U::UObject* outline(std::optional<std::int32_t> style)
    {
        if (!style || *style < 0 || *style > 20) return nullptr;
        auto* type = U::Cast<U::UClass>(load(tracker_path));
        auto* object = type ? type->GetClassDefaultObject().Get() : nullptr;
        auto* list = reflect::valid(object) ? reflect::field<U::FArrayProperty>(type, STR("Eye_Outlines")) : nullptr;
        auto* item = list ? U::CastField<U::FObjectProperty>(list->GetInner()) : nullptr;
        if (!item) return nullptr;
        U::FScriptArrayHelper choices(list, list->ContainerPtrToValuePtr<void>(object));
        if (choices.Num() > 32 || *style >= choices.Num()) return nullptr;
        auto* target = item->GetObjectPropertyValue(choices.GetRawPtr(*style));
        auto* base = reflect::find<U::UClass>(texture);
        return reflect::live(target) && base && target->IsA(base) ? target : nullptr;
    }

    const std::string& part(const appearance::Appearance& profile, appearance::Part index)
    {
        return profile.parts[static_cast<std::size_t>(index)];
    }

    std::optional<appearance::Color> color(const appearance::Appearance& profile, appearance::Tint index)
    {
        const auto& value = profile.tints[static_cast<std::size_t>(index)];
        return value && std::ranges::all_of(*value, [](float ch) { return ch >= 0 && ch <= 8; }) ? value : std::nullopt;
    }

    bool same_look(const appearance::Appearance& a, const appearance::Appearance& b)
    {
        return a.parts == b.parts && a.tints == b.tints && a.eye_style == b.eye_style &&
            a.armor == b.armor && a.helmet == b.helmet;
    }

    std::optional<Assets> select_assets(const appearance::Appearance& profile, U::FWeakObjectPtr current_body)
    {
        frame.pending_load = false;
        auto* stock_body = load(body_path, skeletal_mesh);
        auto* skeleton = stock_body ? reference(stock_body, STR("Skeleton")) : nullptr;
        if (!skeleton) return {};
        Assets assets;
        auto* suit = defaults(profile.armor, armor_type);
        auto* suit_mesh = reference(suit, STR("SkeliMesh"));
        if (suit_mesh && reference(suit_mesh, STR("Skeleton")) == skeleton)
        {
            assets.body = suit_mesh;
            assets.armor_material = reference(suit, STR("Default_Material"));
        }
        else
        {
            auto* nude = load(part(profile, appearance::Part::nude_body), skeletal_mesh);
            assets.body = nude && reference(nude, STR("Skeleton")) == skeleton ? nude : stock_body;
        }
        assets.head = load(part(profile, appearance::Part::face), static_mesh);
        if (!assets.head) assets.head = load(head_path, static_mesh);
        assets.plumage = load(part(profile, appearance::Part::plumage), static_mesh);
        assets.scale = load(part(profile, appearance::Part::scale_pattern), texture);
        assets.eye_outline = outline(profile.eye_style);
        assets.tail = load(part(profile, appearance::Part::static_tail), static_mesh);
        if (!assets.tail)
        {
            assets.tail = load(part(profile, appearance::Part::skeletal_tail), skeletal_mesh);
            assets.skeletal_tail = assets.tail != nullptr;
            assets.long_tail = assets.skeletal_tail && part(profile, appearance::Part::skeletal_tail) == long_tail;
        }
        if (auto* helm = defaults(profile.helmet, helmet_type))
        {
            assets.helmet = reference(helm, STR("HelmMesh"));
            auto* field = reflect::field<U::FBoolProperty>(helm->GetClassPrivate(), STR("HideHair"));
            assets.hide_plumage = field && field->GetPropertyValueInContainer(helm);
        }
        if (reference(current_body.Get(), STR("SkinnedAsset")) != assets.body)
            assets.idle = load(idle_path, STR("/Script/Engine.AnimationAsset"));
        return assets.head && !frame.pending_load ? std::optional{assets} : std::nullopt;
    }

    bool play_stock_idle(U::UObject* body, U::UObject* anchor, const Assets& assets)
    {
        auto* skeleton = reference(assets.body, STR("Skeleton"));
        if (!skeleton) return false;
        if (assets.idle && reference(assets.idle, STR("Skeleton")) == skeleton)
        {
            Call call{body, STR("/Script/Engine.SkeletalMeshComponent:PlayAnimation"), 2};
            if (call.object(STR("NewAnimToPlay"), assets.idle) && call.boolean(STR("bLooping"), true) && call.run()) return true;
        }
        auto* anim = reference(anchor, STR("AnimClass"));
        if (!anim || reference(anim, STR("TargetSkeleton")) != skeleton) return false;
        Call call{body, STR("/Script/Engine.SkeletalMeshComponent:SetAnimInstanceClass"), 1};
        return call.object(STR("NewClass"), anim) && call.run();
    }

    void reset_materials(U::UObject* component, int retained_slot = -1)
    {
        const int count = material_count(component);
        for (int i = 0; i < count; ++i)
            if (i != retained_slot) set_material(component, i, nullptr);
    }

    void tint_mesh(U::UObject* component, const appearance::Appearance& profile)
    {
        const auto hide = color(profile, appearance::Tint::skin);
        const auto plumage = color(profile, appearance::Tint::plumage);
        if (!hide && !plumage) return;
        const auto scales = U::FName{STR("M_NPC_Scales_Master"), U::FNAME_Find};
        const auto feathers = U::FName{STR("M_NPC_Feathers_Master"), U::FNAME_Find};
        const int count = material_count(component);
        for (int i = 0; i < count; ++i)
        {
            auto* before = material_at(component, i);
            const auto base = base_material(before);
            if (base.IsNone()) continue;
            const auto value = base == scales ? hide : base == feathers ? plumage : std::nullopt;
            if (value) tint_material(dynamic_material(component, i, before), STR("Color"), value);
        }
    }

    int eye_slot(U::UObject* head)
    {
        auto* mesh = reference(head, STR("StaticMesh"));
        auto* materials = reflect::member<U::FArrayProperty>(mesh, STR("StaticMaterials"));
        auto* element = materials ? U::CastField<U::FStructProperty>(materials->GetInner()) : nullptr;
        auto* type = element ? element->GetStruct().Get() : nullptr;
        auto* name = reflect::field<U::FNameProperty>(type, STR("MaterialSlotName"));
        const U::FName eyes{STR("Eyes"), U::FNAME_Find};
        if (eyes.IsNone() || !name || type != reflect::find<U::UScriptStruct>(STR("/Script/Engine.StaticMaterial")))
            return -1;
        U::FScriptArrayHelper rows(materials, materials->ContainerPtrToValuePtr<void>(mesh));
        if (rows.Num() > 24) return -1;
        for (int index = 0; index < rows.Num(); ++index)
            if (name->GetPropertyValueInContainer(rows.GetRawPtr(index)) == eyes) return index;
        return -1;
    }

    bool look_forward(U::UObject* head, U::UObject* material)
    {
        if (!reflect::live(head) || !reflect::live(material)) return false;
        const U::FName parameter{STR("LookVector"), U::FNAME_Find};
        if (parameter.IsNone()) return false;
        Call forward{head, STR("/Script/Engine.SceneComponent:GetForwardVector"), 1};
        const auto axis = forward.structure_result<Vector>(vector_type);
        if (!axis) return false;
        const double length = (*axis)[0]*(*axis)[0] + (*axis)[1]*(*axis)[1] + (*axis)[2]*(*axis)[2];
        if (!std::isfinite(length) || length < .99 || length > 1.01) return false;
        const appearance::Color color{static_cast<float>((*axis)[0]), static_cast<float>((*axis)[1]),
            static_cast<float>((*axis)[2]), 1};
        Call set{material, STR("/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue"), 2};
        return set.name(STR("ParameterName"), parameter) &&
            set.structure(STR("Value"), STR("/Script/CoreUObject.LinearColor"), color) && set.run();
    }

    EyeMaterial tint_head(U::UObject* component, const Assets& assets, const appearance::Appearance& profile, int index)
    {
        const auto hide = color(profile, appearance::Tint::skin);
        const U::FName face{STR("M_NPC_Face_Master"), U::FNAME_Find};
        if (auto* before = material_at(component, 0);
            (hide || assets.scale) && !face.IsNone() && base_material(before) == face)
        {
            auto* material = dynamic_material(component, 0, before);
            tint_material(material, STR("Color"), hide);
            texture_material(material, STR("ScalePattern"), assets.scale);
        }
        if (index < 0 || index >= material_count(component)) return {};
        auto* before = material_at(component, index);
        const auto base = base_material(before);
        if (base.IsNone() || base != U::FName{STR("M_NPC_Eyes_Master"), U::FNAME_Find}) return {};
        auto* overrides = reflect::member<U::FArrayProperty>(component, STR("OverrideMaterials"));
        auto* element = overrides ? U::CastField<U::FObjectProperty>(overrides->GetInner()) : nullptr;
        if (!element || element->GetArrayDim() != 1 ||
            element->GetPropertyClass().Get() != reflect::find<U::UClass>(material_class)) return {};
        EyeMaterial eyes{{}, {}, overrides, element, index};
        eyes.original_override = eyes.active_override(component);
        auto* material = dynamic_material(component, index, before);
        if (!material || material == before) return {};
        eyes.material = material;
        if (!reflect::exact(material, STR("/Script/Engine.MaterialInstanceDynamic")) || eyes.current(component) != material)
        {
            eyes.restore(component);
            return {};
        }
        tint_material(material, STR("IrisColor"), color(profile, appearance::Tint::eyes));
        texture_material(material, STR("Eye_Outline"), assets.eye_outline);
        look_forward(component, material);
        return eyes;
    }

    void retire(Peer& entry)
    {
        auto* pawn = U::Cast<U::AActor>(entry.pawn.Get());
        // The roster can outlive this rig. Stop its attached presentation before removing the body.
        silverfish::resident_avatar_equipment::retire_for_pawn(pawn);
        destroy(entry.tail, pawn);
        destroy(entry.helmet, pawn);
        destroy(entry.plumage, pawn);
        if (reflect::live(pawn) && reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false)
            entry.eyes.restore(entry.head.Get());
        else entry.eyes = {};
        destroy(entry.head, pawn);
        destroy(entry.head_pivot, pawn);
        if (entry.owns_body) destroy(entry.body, pawn);
        else entry.body = U::FWeakObjectPtr{};
        auto* movement = entry.movement.Get();
        if (entry.hides_stock_mesh && reflect::live(pawn) && reflect::live(movement) && owner(movement) == pawn &&
            reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false &&
            reflect::flag(movement, STR("bVisible")) == false)
            visibility(movement, true);
        entry.hides_stock_mesh = false;
        entry.applied.reset();
        entry.owns_body = false;
        entry.revision = 0;
        entry.head_retry = {};
        entry.next_attachment_check = {};
        entry.has_plumage = entry.has_tail = entry.has_helmet = false;
    }

    bool attached(U::UObject* component, U::UObject* parent)
    {
        return reflect::live(component) && reflect::live(parent) &&
            reflect::object_field(component, STR("AttachParent")) == parent;
    }

    bool attachments_current(const Peer& entry, U::UObject* movement)
    {
        auto* body = entry.body.Get();
        auto* head = entry.head.Get();
        if (!attached(body, movement)) return false;
        if (entry.head_retry != Clock::time_point{})
        {
            if (!attached(head, body)) return false;
        }
        else
        {
            auto* pivot = entry.head_pivot.Get();
            if (!attached(pivot, body) || !attached(head, pivot)) return false;
            auto* socket = reflect::member<U::FNameProperty>(pivot, STR("AttachSocketName"));
            if (!socket || socket->GetPropertyValueInContainer(pivot) != U::FName{STR("Head"), U::FNAME_Find}) return false;
        }
        return (!entry.has_plumage || attached(entry.plumage.Get(), head)) &&
            (!entry.has_helmet || attached(entry.helmet.Get(), head)) &&
            (!entry.has_tail || attached(entry.tail.Get(), body));
    }

    bool set_part(U::FWeakObjectPtr& slot, U::AActor* pawn, U::UObject* parent, U::FName socket,
        U::UObject* asset, bool skeletal)
    {
        if (!asset)
        {
            destroy(slot, pawn);
            return true;
        }
        const auto* kind = skeletal ? skeletal_component : static_component;
        auto* existing = slot.Get();
        auto* attach = reflect::member<U::FNameProperty>(existing, STR("AttachSocketName"));
        if (existing && (!reflect::exact(existing, kind) || reflect::object_field(existing, STR("AttachParent")) != parent ||
            !attach || attach->GetPropertyValueInContainer(existing) != socket))
            destroy(slot, pawn);
        existing = slot.Get();
        if (!existing) slot = existing = bind_component(pawn, parent, kind, socket);
        if (existing && set_mesh(existing, asset, skeletal) &&
            (!skeletal || view::keep_animation_updates_on_game_thread(existing, pawn))) return true;
        destroy(slot, pawn);
        return false;
    }

    bool head_geometry_off_neck(U::UObject* head, U::UObject* pivot)
    {
        const auto bounds = view::head_bounds(head);
        Call location{pivot, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1};
        const auto origin = location.structure_result<Vector>(vector_type);
        if (!bounds || !origin) return false;
        const auto& center = bounds->center;
        // The head bone is at the base of the neck. The face mesh should
        // reach it even when its authored component origin is lower down.
        return std::hypot(center[0] - (*origin)[0], center[1] - (*origin)[1], center[2] - (*origin)[2]) >
            bounds->radius + 25.;
    }

    bool attach_to_neck(Peer& entry, U::AActor* pawn, U::UObject* body, U::FName head_socket)
    {
        const U::FName neck{STR("Head"), U::FNAME_Find};
        Call index{body, STR("/Script/Engine.SkinnedMeshComponent:GetBoneIndex"), 2};
        if (neck.IsNone() || !index.name(STR("BoneName"), neck) || index.int_result() < 0) return false;
        // Component-space origins let us distinguish an evaluated head bone
        // from the identity transform returned before the first pose.
        const auto joint = socket_transform(body, neck, 2);
        if (!joint) return false;
        const auto& bone = joint->Translation;
        const auto bone_distance = std::hypot(bone.X, bone.Y, bone.Z);
        if (!std::isfinite(bone_distance) || bone_distance < 1.) return false;
        const auto socket = head_socket.IsNone() ? std::nullopt : socket_transform(body, head_socket, 2);
        const bool nearby = socket && std::hypot(bone.X - socket->Translation.X, bone.Y - socket->Translation.Y,
                                                   bone.Z - socket->Translation.Z) <= 30.;

        auto* head = entry.head.Get();
        U::FWeakObjectPtr pivot{bind_component(pawn, body, scene_class, socket ? head_socket : neck)};
        if (!pivot.Get()) return false;
        // Retain the authored facing. Only preserve the head's world position
        // when its authored socket and the evaluated neck actually agree.
        if (attach_component(pivot.Get(), body, neck, 2, 1, 0) &&
            attach_component(head, pivot.Get(), U::FName{}, nearby ? 1 : 2, nearby ? 1 : 2, nearby ? 1 : 0))
        {
            if (head_geometry_off_neck(head, pivot.Get()))
            {
                // Some stock head meshes carry their height in the vertices.
                // Try the authored helmet origin before transferring that
                // world pose back to the animated Head bone.
                const U::FName helmet_socket{STR("HelmetSocket"), U::FNAME_Find};
                if (helmet_socket.IsNone() || !has_socket(body, helmet_socket) ||
                    !attach_component(head, body, helmet_socket, 2, 1, 1) ||
                    head_geometry_off_neck(head, pivot.Get()) ||
                    !attach_component(head, pivot.Get(), U::FName{}, 1, 1, 1))
                {
                    attach_component(head, body, head_socket);
                    destroy(pivot, pawn);
                    return false;
                }
            }
            entry.head_pivot = pivot;
            return true;
        }
        if (reflect::object_field(head, STR("AttachParent")) == pivot.Get()) attach_component(head, body, head_socket);
        destroy(pivot, pawn);
        return false;
    }

    bool show_head(Peer& entry, bool visible)
    {
        if (auto* plume = entry.plumage.Get()) visibility(plume, visible && !entry.hide_plumage);
        if (auto* helmet = entry.helmet.Get()) visibility(helmet, visible);
        return visibility(entry.head.Get(), visible);
    }

    bool apply_head(Peer& entry, U::AActor* pawn, U::UObject* body, U::UObject* mesh)
    {
        U::FName head_socket{STR("HeadSocket"), U::FNAME_Find};
        if (!has_socket(body, head_socket)) head_socket = {};
        if (auto* old_pivot = entry.head_pivot.Get(); old_pivot &&
            reflect::object_field(entry.head.Get(), STR("AttachParent")) == old_pivot)
            attach_component(entry.head.Get(), body, head_socket);
        if (!set_part(entry.head, pawn, body, head_socket, mesh, false)) return false;
        destroy(entry.head_pivot, pawn);
        entry.head_retry = attach_to_neck(entry, pawn, body, head_socket) ? Clock::time_point{} :
            frame.now + std::chrono::milliseconds{125};
        return true;
    }

    bool apply(Peer& entry, U::AActor* pawn, U::UObject* movement,
        const Assets& selected, const appearance::Appearance& profile)
    {
        view::ComponentMount body_mount{pawn, movement};
        auto* body = entry.body.Get();
        const bool new_body = !body;
        if (new_body)
        {
            entry.body = body = bind_component(pawn, movement, skeletal_component, U::FName{});
            entry.owns_body = body != nullptr;
            if (!body || !center_body(pawn, movement, body)) return false;
        }
        else if (!attached(body, movement) &&
            (!attach_component(body, movement, U::FName{}) || !center_body(pawn, movement, body))) return false;
        body_mount.component = body;
        const auto body_current = [&] { return body_mount.current() && attached(body, movement); };
        const bool body_changed = reference(body, STR("SkinnedAsset")) != selected.body;
        // A new mesh can change the socket bindings while keeping this component alive.
        // The equipment pass will remount against the new mesh in this frame.
        if (body_changed && !new_body) silverfish::resident_avatar_equipment::retire_for_pawn(pawn);
        if (!body_current() || !set_mesh(body, selected.body, true) || !body_current() ||
            !view::keep_animation_updates_on_game_thread(body, pawn)) return false;
        // Selecting the stock idle can replace the animation instance.
        if (body_changed &&
            (!play_stock_idle(body, movement, selected) || !body_current() ||
             !view::keep_animation_updates_on_game_thread(body, pawn))) return false;
        const U::FName tail_socket{selected.long_tail ? STR("Hips") : STR("TailSocket_01"), U::FNAME_Find};
        entry.eyes.restore(entry.head.Get());
        if (!apply_head(entry, pawn, body, selected.head)) return false;
        auto* head = entry.head.Get();
        set_part(entry.plumage, pawn, head, U::FName{}, selected.plumage, false);
        set_part(entry.helmet, pawn, head, U::FName{}, selected.helmet, false);
        if (selected.tail && tail_socket.IsNone()) destroy(entry.tail, pawn);
        else set_part(entry.tail, pawn, body, tail_socket, selected.tail, selected.skeletal_tail);

        auto* tail = entry.tail.Get();
        if (tail && selected.skeletal_tail)
        {
            if (selected.long_tail ? !set_relative(tail, {32, 91, 0}, {0, 0, -90}) : !center_tail(tail))
            {
                destroy(entry.tail, pawn);
                tail = nullptr;
            }
        }
        reset_materials(body);
        if (selected.armor_material) set_material(body, 0, selected.armor_material);
        tint_mesh(body, profile);
        const int eyes = eye_slot(head);
        reset_materials(head, eyes);
        entry.eyes = tint_head(head, selected, profile, eyes);
        entry.hide_plumage = selected.hide_plumage;
        if (auto* plume = entry.plumage.Get())
        {
            reset_materials(plume);
            tint_mesh(plume, profile);
        }
        if (tail)
        {
            reset_materials(tail);
            tint_mesh(tail, profile);
            visibility(tail, true);
        }
        entry.has_tail = tail != nullptr;
        entry.has_plumage = entry.plumage.Get() != nullptr;
        entry.has_helmet = entry.helmet.Get() != nullptr;
        entry.next_attachment_check = frame.now + std::chrono::milliseconds{200};
        return show_head(entry, entry.head_retry == Clock::time_point{}) && visibility(body, true);
    }

    struct LiveReader
    {
        U::FWeakObjectPtr player, state, mesh;
        U::FObjectProperty *player_state{}, *pawn_mesh{}, *state_pawn{}, *skin{};
        U::FIntProperty* state_id{};
        U::FBoolProperty *destroying{}, *visible{}, *hidden{}, *owner_only{};

        bool ready()
        {
            if (player.Get() && state.Get() && mesh.Get()) return player_state && pawn_mesh && state_id && state_pawn &&
                skin && destroying && visible && hidden && owner_only;
            auto* pawn_type = reflect::find<U::UClass>(pawn_path);
            auto* state_type = reflect::find<U::UClass>(STR("/Script/Engine.PlayerState"));
            auto* mesh_type = reflect::find<U::UClass>(skeletal_component);
            if (!pawn_type || !state_type || !mesh_type) return false;
            player = pawn_type;
            state = state_type;
            mesh = mesh_type;
            player_state = reflect::field<U::FObjectProperty>(pawn_type, STR("PlayerState"));
            pawn_mesh = reflect::field<U::FObjectProperty>(pawn_type, STR("Mesh"));
            state_pawn = reflect::field<U::FObjectProperty>(state_type, STR("PawnPrivate"));
            state_id = reflect::field<U::FIntProperty>(state_type, STR("PlayerId"));
            skin = reflect::field<U::FObjectProperty>(mesh_type, STR("SkinnedAsset"));
            destroying = reflect::field<U::FBoolProperty>(pawn_type, STR("bActorIsBeingDestroyed"));
            visible = reflect::field<U::FBoolProperty>(mesh_type, STR("bVisible"));
            hidden = reflect::field<U::FBoolProperty>(mesh_type, STR("bHiddenInGame"));
            owner_only = reflect::field<U::FBoolProperty>(mesh_type, STR("bOnlyOwnerSee"));
            return ready();
        }
    } live;

    U::UObject* read(U::FObjectProperty* field, U::UObject* owner)
    {
        return field->GetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(owner));
    }

    std::optional<std::int32_t> id(U::AActor* pawn, const census::Snapshot& snapshot)
    {
        if (!reflect::live(pawn) || pawn->GetClassPrivate() != live.player.Get() ||
            pawn->GetWorld() != snapshot.world || live.destroying->GetPropertyValueInContainer(pawn)) return {};
        auto* state = read(live.player_state, pawn);
        if (!reflect::live(state) || !state->IsA(static_cast<U::UClass*>(live.state.Get())) ||
            static_cast<U::AActor*>(state)->GetWorld() != snapshot.world) return {};
        auto* possessed = read(live.state_pawn, state);
        if (possessed && possessed != pawn) return {};
        const auto number = live.state_id->GetPropertyValueInContainer(state);
        return number >= 0 ? std::optional{number} : std::nullopt;
    }

    U::UObject* current_movement_mesh(U::AActor* pawn)
    {
        auto* movement = read(live.pawn_mesh, pawn);
        return reflect::live(movement) && movement->IsA(static_cast<U::UClass*>(live.mesh.Get())) &&
            movement->GetOuterPrivate() == pawn ? movement : nullptr;
    }

    void update(Peer& entry, U::AActor* pawn, const appearance::Descriptor* target)
    {
        auto* movement = current_movement_mesh(pawn);
        if (entry.movement.Get() != movement || (!movement && entry.body.Get()))
        {
            retire(entry);
            entry.movement = movement;
        }
        if (!movement) return;
        static const appearance::Appearance stock_look;
        const auto& look = target ? target->look : entry.applied ? *entry.applied : stock_look;
        const auto revision = target ? target->revision : entry.revision;
        // The observer does not own this pawn. An owner-hidden mesh can still
        // render remotely, and can receive its asset after the custom body.
        const bool shows_stock = live.visible->GetPropertyValueInContainer(movement) &&
            !live.hidden->GetPropertyValueInContainer(movement) && !live.owner_only->GetPropertyValueInContainer(movement) &&
            reflect::flag(pawn, STR("bHidden")) == false;
        const bool visible_stock = shows_stock && reflect::live(read(live.skin, movement));
        // A listen host's native replica may already have a visible default mesh.
        // Keep it as a fallback until the admitted player's appearance is available.
        if (visible_stock && !target && !entry.revision)
        {
            if (entry.owns_body) retire(entry);
            entry.body = movement;
            entry.revision = revision;
            return;
        }
        if (!entry.owns_body) entry.body = U::FWeakObjectPtr{};
        if (entry.owns_body && entry.body.Get() && entry.head.Get() && entry.applied &&
            (!target || entry.revision == revision || same_look(*entry.applied, look)))
        {
            const bool inspect = frame.now >= entry.next_attachment_check;
            if (inspect) entry.next_attachment_check = frame.now + std::chrono::milliseconds{200};
            auto* tail = entry.tail.Get();
            if (!inspect || (attachments_current(entry, movement) &&
                    view::keep_animation_updates_on_game_thread(entry.body.Get(), pawn) &&
                    (!reflect::exact(tail, skeletal_component) || view::keep_animation_updates_on_game_thread(tail, pawn))))
            {
                if (target) entry.revision = revision;
                if (entry.revision && shows_stock && visibility(movement, false))
                    entry.hides_stock_mesh = true;
                if (entry.head_retry != Clock::time_point{} && frame.now >= entry.head_retry)
                {
                    auto* body = entry.body.Get();
                    U::FName socket{STR("HeadSocket"), U::FNAME_Find};
                    if (!has_socket(body, socket)) socket = {};
                    if (attach_to_neck(entry, pawn, body, socket))
                    {
                        entry.head_retry = {};
                        show_head(entry, true);
                    }
                    else entry.head_retry = frame.now + std::chrono::milliseconds{125};
                }
                return;
            }
        }
        if (frame.now < entry.next_attempt) return;
        auto* body = entry.body.Get();
        const U::FWeakObjectPtr bound_movement{movement}, bound_body{body};
        auto* body_parent = reflect::object_field(body, STR("AttachParent"));
        const U::FWeakObjectPtr bound_parent{body_parent};
        const auto selected = select_assets(look, bound_body);
        // Resolving a cold asset can run engine loading callbacks. Retry on the
        // next view update if that changed the pawn or its presentation rig.
        auto* world = frame.world.Get();
        if (entry.pawn.Get() != pawn || !world || pawn->GetWorld() != world ||
            live.destroying->GetPropertyValueInContainer(pawn) || bound_movement.Get() != movement ||
            current_movement_mesh(pawn) != movement || bound_body.Get() != body || entry.body.Get() != body ||
            bound_parent.Get() != body_parent || reflect::object_field(body, STR("AttachParent")) != body_parent) return;
        if (!selected)
        {
            entry.next_attempt = frame.now + std::chrono::milliseconds{125};
            return;
        }
        if (!apply(entry, pawn, movement, *selected, look))
        {
            retire(entry);
            entry.next_attempt = frame.now + std::chrono::seconds{1};
            return;
        }
        entry.applied = look;
        entry.revision = revision;
        if (revision && shows_stock && visibility(movement, false))
            entry.hides_stock_mesh = true;
        entry.next_attempt = {};
    }
}

void view::sync(const census::Snapshot& snapshot, std::string_view session, std::string_view visit,
    std::span<const appearance::Descriptor> peers)
{
    if (!U::IsInGameThreadRaw()) return;
    if (!reflect::live(snapshot.world) || !reflect::live(snapshot.driver) || snapshot.map.empty() ||
        snapshot.pawns.empty() || snapshot.pawns.size() > census::host_roster_limit + 1 ||
        peers.size() > census::host_roster_limit || session.empty() || visit.empty() || !live.ready())
    {
        clear();
        return;
    }
    if (frame.world.Get() != snapshot.world || frame.driver.Get() != snapshot.driver ||
        frame.session != session || frame.visit != visit || frame.map != snapshot.map)
    {
        clear();
        frame.world = snapshot.world;
        frame.driver = snapshot.driver;
        frame.session = session;
        frame.visit = visit;
        frame.map = snapshot.map;
        frame.peers.reserve(census::host_roster_limit);
    }
    const auto& local = snapshot.pawns.front();
    const auto local_id = id(local.actor, snapshot);
    if (!reflect::live(local.actor) || local.guest_slot != 0 || local.controller != snapshot.controller)
    {
        clear();
        return;
    }
    frame.now = Clock::now();
    for (auto& current : frame.peers) current.seen = false;
    const auto remote_pawns = std::span{snapshot.pawns}.subspan(1);
    std::array<std::optional<std::int32_t>, census::host_roster_limit> remote_ids{};
    for (std::size_t index = 0; index < remote_pawns.size(); ++index)
        remote_ids[index] = id(remote_pawns[index].actor, snapshot);

    for (std::size_t index = 0; index < remote_pawns.size(); ++index)
    {
        const auto& remote = remote_pawns[index];
        auto* pawn = remote.actor;
        if (!reflect::live(pawn) || pawn->GetClassPrivate() != live.player.Get() || pawn->GetWorld() != snapshot.world ||
            live.destroying->GetPropertyValueInContainer(pawn) || pawn == local.actor || remote.controller == local.controller)
            continue;
        // The admitted engine pawn can need a body before its appearance row
        // arrives. Only a unique current PlayerState can supply its look.
        const auto player_id = remote_ids[index];
        const bool known = player_id && player_id != local_id && std::ranges::count(remote_ids, player_id) == 1;
        const appearance::Descriptor* target{};
        if (known && std::ranges::count(peers, *player_id, &appearance::Descriptor::player_id) == 1)
        {
            const auto match = std::ranges::find(peers, *player_id, &appearance::Descriptor::player_id);
            if (match->session == session && match->visit == visit && match->map == snapshot.map && match->revision)
                target = &*match;
        }
        auto current = std::ranges::find_if(frame.peers, [pawn](const Peer& peer) { return peer.pawn.Get() == pawn; });
        if (current == frame.peers.end())
        {
            frame.peers.push_back(Peer{.pawn = pawn});
            current = std::prev(frame.peers.end());
        }
        current->id = known ? *player_id : -1;
        current->seen = true;
        update(*current, pawn, target);
    }
    std::erase_if(frame.peers, [](Peer& peer) {
        if (peer.seen) return false;
        retire(peer);
        return true;
    });
}

void view::clear()
{
    if (!U::IsInGameThreadRaw()) return;
    for (auto& entry : frame.peers) retire(entry);
    frame = {};
}

view::ComponentMount::ComponentMount(U::AActor* pawn, U::UObject* parent)
    : pawn_{pawn}, parent_{parent}, movement_{reflect::object_field(pawn, STR("Mesh"))},
      world_{reflect::live(pawn) ? pawn->GetWorld() : nullptr},
      parent_link_{reflect::object_field(parent, STR("AttachParent"))}, had_parent_link_{parent_link_.Get() != nullptr}
{
}

bool view::ComponentMount::parent_current() const
{
    auto* pawn = U::Cast<U::AActor>(pawn_.Get());
    auto* parent = parent_.Get();
    auto* movement = movement_.Get();
    auto* world = world_.Get();
    auto* parent_link = parent_link_.Get();
    return reflect::live(pawn) && world && pawn->GetWorld() == world &&
        reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false &&
        reflect::live(movement) && reflect::object_field(pawn, STR("Mesh")) == movement &&
        reflect::live(parent) && parent->GetOuterPrivate() == pawn && owner(parent) == pawn &&
        (!had_parent_link_ || parent_link) && reflect::object_field(parent, STR("AttachParent")) == parent_link;
}

bool view::ComponentMount::current() const
{
    auto* child = component.Get();
    auto* pawn = pawn_.Get();
    return parent_current() && reflect::live(child) && child != movement_.Get() && child != parent_.Get() &&
        child->GetOuterPrivate() == pawn && owner(child) == pawn;
}

bool view::ComponentMount::attached_current() const
{
    return current() && reflect::object_field(component.Get(), STR("AttachParent")) == parent_.Get();
}

void view::ComponentMount::retire() const
{
    auto* pawn = U::Cast<U::AActor>(pawn_.Get());
    auto* world = world_.Get();
    auto* child = component.Get();
    if (reflect::live(pawn) && world && pawn->GetWorld() == world &&
        child && child != movement_.Get() && child != parent_.Get())
        retire_component(child, pawn);
}

bool view::keep_animation_updates_on_game_thread(U::UObject* component, U::AActor* pawn)
{
    if (!U::IsInGameThreadRaw() || !reflect::exact(component, skeletal_component) ||
        !reflect::live(pawn) || reflect::flag(pawn, STR("bActorIsBeingDestroyed")) != false ||
        component->GetOuterPrivate() != pawn || owner(component) != pawn ||
        reflect::object_field(pawn, STR("Mesh")) == component) return false;
    auto* type = reflect::find<U::UClass>(STR("/Script/Engine.AnimInstance"));
    auto* threaded = reflect::field<U::FBoolProperty>(type, STR("bUseMultiThreadedAnimationUpdate"));
    auto* layers = reflect::member<U::FArrayProperty>(component, STR("LinkedInstances"));
    auto* layer = layers ? U::CastField<U::FObjectProperty>(layers->GetInner()) : nullptr;
    if (!threaded || !layer || layer->GetPropertyClass().Get() != type || layer->GetSize() != sizeof(void*)) return false;
    U::FScriptArrayHelper linked(layers, layers->ContainerPtrToValuePtr<void>(component));
    if (linked.Num() < 0 || linked.Num() > 64) return false;

    // Linked layers can be initialized separately from the main animation.
    // Restrict only the stock instances owned by this co-op display component.
    const auto qualify = [&](U::UObject* instance) {
        if (!instance) return true;
        if (!reflect::live(instance) || instance->GetOuterPrivate() != component || !instance->IsA(type))
            return false;
        if (threaded->GetPropertyValueInContainer(instance)) threaded->SetPropertyValueInContainer(instance, false);
        return !threaded->GetPropertyValueInContainer(instance);
    };
    if (!qualify(reflect::object_field(component, STR("AnimScriptInstance"))) ||
        !qualify(reflect::object_field(component, STR("PostProcessAnimInstance")))) return false;
    for (int index = 0; index < linked.Num(); ++index)
        if (!qualify(layer->GetObjectPropertyValue(linked.GetRawPtr(index)))) return false;
    return true;
}

void view::retire_component(U::UObject* component, U::AActor* pawn)
{
    if (!U::IsInGameThreadRaw() || !reflect::live(component) || !reflect::live(pawn)) return;
    const U::FWeakObjectPtr retained_component{component}, retained_pawn{pawn};
    const auto still_owned = [&] {
        return retained_component.Get() == component && retained_pawn.Get() == pawn &&
            component->GetOuterPrivate() == pawn && owner(component) == pawn &&
            reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false &&
            reflect::object_field(pawn, STR("Mesh")) != component;
    };
    if (!still_owned()) return;
    visibility(component, false);
    if (!still_owned()) return;

    auto* skeletal = reflect::find<U::UClass>(skeletal_component);
    if (skeletal && component->IsA(skeletal))
    {
        // A component without a mesh can still retain animation instances.
        // Disable future ticks, then qualify any layers left by the mesh setter.
        Call tick{component, STR("/Script/Engine.ActorComponent:SetComponentTickEnabled"), 1};
        if (!tick.boolean(STR("bEnabled"), false) || !tick.run() || !still_owned()) return;
        if (reflect::object_field(component, STR("SkinnedAsset")) && !set_mesh(component, nullptr, true)) return;
        if (!still_owned() || !keep_animation_updates_on_game_thread(component, pawn)) return;
    }
    if (!still_owned()) return;
    Call destroy{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1};
    if (destroy.object(STR("Object"), pawn)) destroy.run();
}

std::optional<view::Components> view::components(U::UWorld* world, std::int32_t player_id)
{
    if (!U::IsInGameThreadRaw() || !world || frame.world.Get() != world) return {};
    const auto entry = std::ranges::find(frame.peers, player_id, &Peer::id);
    if (entry == frame.peers.end() || !entry->seen) return {};
    auto* pawn = U::Cast<U::AActor>(entry->pawn.Get());
    auto* body = entry->body.Get();
    auto* head = entry->head.Get();
    if (!reflect::live(pawn) || pawn->GetWorld() != world || !reflect::live(body) ||
        !live.ready() || live.destroying->GetPropertyValueInContainer(pawn)) return {};
    // Commands can arrive before the avatar pass repairs a detached body or
    // retires a replaced movement mesh. Child equipment can still be attached
    // to that body, so check both ends of the rig.
    auto* movement = entry->movement.Get();
    if (!movement || current_movement_mesh(pawn) != movement || body->GetOuterPrivate() != pawn ||
        (entry->owns_body ? !attached(body, movement) : body != movement) ||
        !reflect::live(read(live.skin, body))) return {};
    return Components{pawn, body, head, entry->owns_body,
        entry->owns_body ? entry->eyes.current(head) : nullptr, entry->helmet.Get(), entry->head_pivot.Get()};
}

U::UObject* view::portrait_plumage(U::UWorld* world, std::int32_t player_id)
{
    if (!U::IsInGameThreadRaw() || !world || frame.world.Get() != world) return nullptr;
    const auto entry = std::ranges::find(frame.peers, player_id, &Peer::id);
    return entry != frame.peers.end() && entry->seen && !entry->hide_plumage ? entry->plumage.Get() : nullptr;
}

std::optional<view::HeadBounds> view::head_bounds(U::UObject* head)
{
    if (!reflect::live(head)) return {};
    auto* library = reflect::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
    reflect::Call query{library, STR("/Script/Engine.KismetSystemLibrary:GetComponentBounds"), 4, 60, true};
    if (!query.object(STR("Component"), 0, scene_class) ||
        !query.structure(STR("Origin"), 8, sizeof(Vector), vector_type) ||
        !query.structure(STR("BoxExtent"), 32, sizeof(Vector), vector_type) ||
        !query.param<U::FFloatProperty>(STR("SphereRadius"), 56, sizeof(float))) return {};
    query.copy_at(0, head);
    query.invoke(library);
    HeadBounds bounds{};
    std::memcpy(bounds.center.data(), query.data.data() + 8, sizeof(Vector));
    std::memcpy(&bounds.radius, query.data.data() + 56, sizeof(bounds.radius));
    if (!std::ranges::all_of(bounds.center, [](double value) { return std::isfinite(value) && std::abs(value) < 1e7; }) ||
        !std::isfinite(bounds.radius) || bounds.radius < 1 || bounds.radius > 75) return {};
    return bounds;
}

bool view::set_eye_look(const Components& rig)
{
    if (!U::IsInGameThreadRaw() || !rig.owns_body || !rig.eye_material || !reflect::live(rig.pawn) ||
        !reflect::live(rig.head) || rig.pawn->GetWorld() != frame.world.Get() || rig.head->GetOuterPrivate() != rig.pawn)
        return false;
    const auto owner = std::ranges::find_if(frame.peers, [&](const Peer& entry) {
        return entry.seen && entry.owns_body && entry.pawn.Get() == rig.pawn &&
            entry.body.Get() == rig.body && entry.head.Get() == rig.head;
    });
    return owner != frame.peers.end() && owner->eyes.current(rig.head) == rig.eye_material &&
        look_forward(rig.head, rig.eye_material);
}
