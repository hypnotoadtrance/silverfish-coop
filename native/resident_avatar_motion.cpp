#include "resident_avatar_motion.hpp"

#include "resident_avatar_view.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Rotator.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    namespace motion = silverfish::resident_avatar_motion;
    namespace avatar = silverfish::resident_avatar_appearance;
    namespace view = silverfish::resident_avatar_view;
    namespace census = silverfish::session_observation;
    namespace reflect = silverfish::weather_reflection;
    namespace U = RC::Unreal;
    using Clock = std::chrono::steady_clock;
    using Axes = std::array<double, 3>;
    using Quat = std::array<double, 4>;
    using Transform = U::FTransform_As500Plus;
    using reflect::field;
    using reflect::find;
    using reflect::live;

    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto clip_root = STR("/Game/Classes/NPCs/NPC_Assets/Animations/");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");
    constexpr auto anim_asset_type = STR("/Script/Engine.AnimationAsset");
    constexpr auto single_node_type = STR("/Script/Engine.AnimSingleNodeInstance");
    constexpr auto body_type = STR("/Script/Engine.SkeletalMeshComponent");

    U::UObject* read(U::FObjectProperty* property, U::UObject* target)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(target));
    }

    bool stock_function(U::UFunction* method, int parameters, std::size_t size)
    {
        return method && method->HasAnyFunctionFlags(U::FUNC_Native) &&
            !method->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static) &&
            method->GetNumParms() == parameters && method->GetParmsSize() == size;
    }

    bool axis_layout(U::FStructProperty* property, const U::TCHAR* type, const std::array<const U::TCHAR*, 3>& names)
    {
        auto* structure = property ? property->GetStruct().Get() : nullptr;
        if (!structure || structure != find<U::UScriptStruct>(type) ||
            property->GetSize() != sizeof(Axes) || property->GetArrayDim() != 1) return false;
        for (std::size_t index = 0; index < names.size(); ++index)
        {
            auto* axis = field<U::FDoubleProperty>(structure, names[index]);
            if (!axis || axis->GetSize() != sizeof(double) || axis->GetOffset_Internal() != index * sizeof(double))
                return false;
        }
        return true;
    }

    constexpr std::array vector_names{STR("X"), STR("Y"), STR("Z")};
    constexpr std::array rotation_names{STR("Pitch"), STR("Yaw"), STR("Roll")};

    U::UFunction* axis_reader(const U::TCHAR* path, const U::TCHAR* type, const std::array<const U::TCHAR*, 3>& names)
    {
        auto* method = find<U::UFunction>(path);
        auto* output = method ? U::CastField<U::FStructProperty>(method->GetReturnProperty()) : nullptr;
        return stock_function(method, 1, sizeof(Axes)) && axis_layout(output, type, names) &&
            output->GetOffset_Internal() == 0 && output->HasAnyPropertyFlags(U::CPF_ReturnParm) ? method : nullptr;
    }

    struct SampleFields
    {
        U::FWeakObjectPtr pawn_class, movement_class, velocity, aim;
        U::FWeakObjectPtr arrow_class, capsule_class;
        U::FBoolProperty *destroying{}, *aiming{}, *sprinting{}, *crouched{}, *dead{}, *blocked{}, *ladder{}, *interact{}, *using_item{};
        U::FObjectProperty* movement{};
        U::FObjectProperty *lean_pivot{}, *capsule{}, *attach_parent{};
        U::FDoubleProperty* lean_angle{};
        U::FStructProperty* lean_rotation{};
        U::FProperty* mode{};

        bool ready() const
        {
            return pawn_class.Get() && movement_class.Get() && velocity.Get() &&
                destroying && aiming && sprinting && crouched && dead && blocked && movement && mode;
        }

        void bind()
        {
            auto* pawn = find<U::UClass>(pawn_type);
            auto* component = find<U::UClass>(STR("/Script/Engine.CharacterMovementComponent"));
            if (!pawn || !component) return;
            pawn_class = pawn;
            movement_class = component;
            velocity = axis_reader(STR("/Script/Engine.Actor:GetVelocity"), vector_type, vector_names);
            aim = axis_reader(STR("/Script/Engine.Pawn:GetBaseAimRotation"), rotator_type, rotation_names);
            destroying = field<U::FBoolProperty>(pawn, STR("bActorIsBeingDestroyed"));
            using_item = field<U::FBoolProperty>(pawn, STR("UsingItem"));
            interact = field<U::FBoolProperty>(pawn, STR("Holding_Interact"));
            ladder = field<U::FBoolProperty>(pawn, STR("OnLadder"));
            aiming = field<U::FBoolProperty>(pawn, STR("Aiming"));
            sprinting = field<U::FBoolProperty>(pawn, STR("Sprinting"));
            crouched = field<U::FBoolProperty>(pawn, STR("bIsCrouched"));
            dead = field<U::FBoolProperty>(pawn, STR("Dead"));
            blocked = field<U::FBoolProperty>(pawn, STR("IsWeaponBlocked"));
            movement = field<U::FObjectProperty>(pawn, STR("CharacterMovement"));
            auto* arrow = find<U::UClass>(STR("/Script/Engine.ArrowComponent"));
            arrow_class = arrow;
            capsule_class = find<U::UClass>(STR("/Script/Engine.CapsuleComponent"));
            lean_angle = field<U::FDoubleProperty>(pawn, STR("LeanAngle"));
            lean_pivot = field<U::FObjectProperty>(pawn, STR("LeanPivotArrow"));
            capsule = field<U::FObjectProperty>(pawn, STR("CapsuleComponent"));
            attach_parent = field<U::FObjectProperty>(arrow, STR("AttachParent"));
            auto* relative = field<U::FStructProperty>(arrow, STR("RelativeRotation"));
            lean_rotation = axis_layout(relative, rotator_type, rotation_names) ? relative : nullptr;
            auto* candidate = field<U::FProperty>(component, STR("MovementMode"));
            if (candidate && candidate->GetSize() == 1 &&
                (U::CastField<U::FByteProperty>(candidate) || U::CastField<U::FEnumProperty>(candidate)))
                mode = candidate;
        }
    } source;

    std::int16_t quantize(double angle)
    {
        return static_cast<std::int16_t>(std::lround(std::remainder(angle, 360.) * 100.));
    }

    std::int16_t lean_input(U::AActor* pawn)
    {
        // ApplyLean writes the pawn angle even on rigs where the camera
        // arrow is nested or has no relative roll of its own.
        if (source.lean_angle)
        {
            const double angle = source.lean_angle->GetPropertyValueInContainer(pawn);
            if (std::isfinite(angle) && std::abs(angle) > .01 && std::abs(angle) <= 40.)
                return quantize(angle);
        }
        if (!source.lean_pivot || !source.capsule || !source.attach_parent || !source.lean_rotation ||
            !source.arrow_class.Get() || !source.capsule_class.Get()) return 0;
        auto* arrow = read(source.lean_pivot, pawn);
        auto* capsule = read(source.capsule, pawn);
        if (!live(arrow) || arrow->GetClassPrivate() != source.arrow_class.Get() || arrow->GetOuterPrivate() != pawn ||
            !live(capsule) || capsule->GetClassPrivate() != source.capsule_class.Get() || capsule->GetOuterPrivate() != pawn ||
            read(source.attach_parent, arrow) != capsule) return 0;
        const auto& rotation = *source.lean_rotation->ContainerPtrToValuePtr<Axes>(arrow);
        return std::isfinite(rotation[2]) && std::abs(rotation[2]) <= 40. ? quantize(rotation[2]) : 0;
    }

    std::optional<motion::Sample> observe(U::AActor* pawn, U::UWorld* world, bool local = false)
    {
        if (!live(pawn) || !live(world) || pawn->GetWorld() != world) return {};
        if (!source.ready()) source.bind();
        if (!source.ready() || pawn->GetClassPrivate() != source.pawn_class.Get() ||
            source.destroying->GetPropertyValueInContainer(pawn)) return {};
        if (source.dead->GetPropertyValueInContainer(pawn)) return motion::Sample{motion::downed};
        auto* movement = read(source.movement, pawn);
        if (!live(movement) || !movement->IsA(static_cast<U::UClass*>(source.movement_class.Get())) ||
            movement->GetOuterPrivate() != pawn) return {};
        const auto mode = *source.mode->ContainerPtrToValuePtr<std::uint8_t>(movement);

        Axes velocity{};
        pawn->ProcessEvent(static_cast<U::UFunction*>(source.velocity.Get()), velocity.data());
        if (!std::isfinite(velocity[0]) || !std::isfinite(velocity[1])) return {};
        motion::Sample result;
        if (velocity[0]*velocity[0] + velocity[1]*velocity[1] > 400.) result.flags |= motion::moving;
        if (source.sprinting->GetPropertyValueInContainer(pawn)) result.flags |= motion::sprinting;
        if (source.aiming->GetPropertyValueInContainer(pawn) && !source.blocked->GetPropertyValueInContainer(pawn))
            result.flags |= motion::aiming;
        if (source.crouched->GetPropertyValueInContainer(pawn)) result.flags |= motion::crouched;
        if (source.ladder && source.ladder->GetPropertyValueInContainer(pawn))
        {
            result.flags = motion::climbing;
            if (std::abs(velocity[2]) > 5.) result.flags |= motion::moving;
        }
        else if (mode == 4) result.flags |= motion::swimming;
        else if (mode == 1 || mode == 2)
        {
            const bool reaching = (source.interact && source.interact->GetPropertyValueInContainer(pawn)) ||
                (source.using_item && source.using_item->GetPropertyValueInContainer(pawn));
            result.flags |= reaching ? motion::interacting : motion::grounded;
        }
        else if (mode == 3) result.flags |= motion::falling;
        if (local) result.lean = lean_input(pawn);
        if (auto* aim = static_cast<U::UFunction*>(source.aim.Get()))
        {
            Axes angles{};
            pawn->ProcessEvent(aim, angles.data());
            if (std::isfinite(angles[0]) && std::isfinite(angles[1]))
                result.aim = motion::Aim{quantize(angles[0]), quantize(angles[1])};
        }
        return result;
    }

    enum class Clip : std::size_t
    {
        unarmed, handgun, handgun_one_hand, rifle, aimed, crouch_armed,
        aim_idle, jump, crouch_idle, crouch_walk,
        slash, backhand, overhead, reload, toss, pickup, hit, landing, recover,
        climb, tread, swim, swim_fast, prone, crawl, count,
    };
    constexpr std::array clip_names{
        STR("Unarmed_Walk_Blendspace"), STR("HandGun_Lowered_BlendSpace"),
        STR("HandGun_Lowered_OneHand_BlendSpace"), STR("Rifle_Lowered_BlendSpace"),
        STR("RifleWalk_BlendSpace"), STR("RifleCrouch_BlendSpace"), STR("Rifle_Aiming_Idle"),
        STR("Rifle_Falling"), STR("Crouching_Idle"), STR("Crouched_Walking"),
        STR("Standing_Melee_Attack_Horizontal"), STR("Standing_Melee_Attack_Backhand"),
        STR("Standing_Melee_Attack_Downward"), STR("Reloading"), STR("Toss_Grenade"), STR("Picking_Up_Fast"),
        STR("Light_Hit_Reaction01"), STR("Falling_To_Landing_Subtle"), STR("Stand_Up"),
        STR("Climbing_A_Rope"), STR("Treading_Water"), STR("Swimming"), STR("SwimmingFast"),
        STR("Prone"), STR("Low_Crawl"),
    };
    static_assert(clip_names.size() == static_cast<std::size_t>(Clip::count));

    std::optional<Clip> desired(const motion::Sample& state, avatar::Held held, bool offhand_light)
    {
        const bool armed = held == avatar::Held::handgun || held == avatar::Held::long_gun || held == avatar::Held::optic;
        const bool ready = armed && (state.flags & motion::aiming) && !(state.flags & motion::sprinting);
        const auto mode = state.flags & motion::mode_mask;
        if (mode == motion::climbing) return Clip::climb;
        if (mode == motion::swimming)
        {
            if (!(state.flags & motion::moving)) return Clip::tread;
            return state.flags & motion::sprinting ? Clip::swim_fast : Clip::swim;
        }
        if (state.flags & motion::falling) return Clip::jump;
        if (!(state.flags & motion::grounded)) return {};
        if (state.flags & motion::crouched)
        {
            const bool walk = state.flags & motion::moving;
            if (armed) return Clip::crouch_armed;
            return walk ? Clip::crouch_walk : Clip::crouch_idle;
        }
        if (ready)
            return !(state.flags & motion::moving) && held == avatar::Held::long_gun ? Clip::aim_idle : Clip::aimed;
        if (held == avatar::Held::handgun) return offhand_light ? Clip::handgun_one_hand : Clip::handgun;
        if (held == avatar::Held::long_gun) return Clip::rifle;
        return Clip::unarmed;
    }

    struct LeanBase
    {
        Axes location{}, scale{}, stock_offset{}, anchor_scale{};
        Quat rotation{}, stock_rotation{};
    };

    struct Lean
    {
        std::optional<LeanBase> base;
        U::FWeakObjectPtr mesh;
        double roll{};
        double stance{}, forward{}, forward_speed{}, applied_forward{};
    };

    struct Gesture
    {
        Clip clip;
        Clock::time_point start;
        double duration;
        double fraction{};
    };

    struct OneShot
    {
        U::FWeakObjectPtr clip, mesh, instance;
        Clock::time_point start;
        double duration{}, first{}, length{};
        Clip kind{};
    };

    struct Pose
    {
        std::int32_t player_id{};
        U::FWeakObjectPtr pawn, body, head, head_pivot, mesh, instance;
        std::optional<Clip> clip;
        std::optional<Axes> angles;
        double axis{};
        Clock::time_point last{};
        bool seen{}, absolute_head{};
        U::FWeakObjectPtr eye_material;
        Lean lean;
        avatar::Held held{};
        std::optional<OneShot> active;
        std::optional<Gesture> pending;
        std::string equipment;
        int health{-1};
        bool airborne{}, incapacitated{}, ladder_paused{}, interacting{}, stowed{}, aiming{};
        double lateral{};
        double stance{}, gait{};
        bool low{}, striding{};
        double stride_weight{};
        std::uint8_t last_flags{};
        Clock::time_point touchdown{};
        std::optional<Axes> position;
        double forward{1.}, side{};
    };

    // One-shots are sampled on the observer only. Never run NPC gameplay
    // notifies, retain a pawn across travel, or restart on unchanged packets.
    void queue(Pose& pose, Gesture gesture)
    {
        pose.active.reset();
        pose.pending = gesture;
    }

    struct Playback
    {
        U::FWeakObjectPtr world;
        std::string session, visit;
        std::array<U::FWeakObjectPtr, clip_names.size()> assets;
        std::array<bool, clip_names.size()> missing{};
        std::vector<Pose> poses;
        Clock::time_point next_load{};
    } playing;

    struct Player
    {
        U::FWeakObjectPtr node_type, component_type, asset_type, setter, play, blend, physics;
        U::FObjectProperty *instance{}, *current{}, *skin{};
        U::FBoolProperty *loop{}, *simulating{};

        bool ready() const
        {
            return node_type.Get() && component_type.Get() && asset_type.Get() && setter.Get() && play.Get() &&
                blend.Get() && physics.Get() && instance && current && skin && loop && simulating;
        }

        void bind()
        {
            auto* component = find<U::UClass>(body_type);
            auto* node = find<U::UClass>(single_node_type);
            auto* asset = find<U::UClass>(anim_asset_type);
            if (!component || !node || !asset) return;
            auto* use = find<U::UFunction>(STR("/Script/Engine.SkeletalMeshComponent:SetAnimation"));
            auto* new_asset = field<U::FObjectProperty>(use, STR("NewAnimToPlay"));
            if (!stock_function(use, 1, sizeof(void*)) || !new_asset || use->GetReturnProperty() ||
                new_asset->GetOffset_Internal() != 0 || new_asset->GetSize() != sizeof(void*) ||
                new_asset->GetPropertyClass().Get() != asset || !new_asset->HasAnyPropertyFlags(U::CPF_Parm)) return;
            auto* run = find<U::UFunction>(STR("/Script/Engine.SkeletalMeshComponent:Play"));
            auto* loop_input = field<U::FBoolProperty>(run, STR("bLooping"));
            if (!stock_function(run, 1, 1) || !loop_input || run->GetReturnProperty() ||
                loop_input->GetOffset_Internal() != 0 || loop_input->GetByteOffset() != 0 ||
                !loop_input->HasAnyPropertyFlags(U::CPF_Parm)) return;
            auto* axis = find<U::UFunction>(STR("/Script/Engine.AnimSingleNodeInstance:SetBlendSpacePosition"));
            U::FStructProperty* arg{};
            if (!stock_function(axis, 1, sizeof(Axes)) || axis->GetReturnProperty()) return;
            for (auto* parameter : U::TFieldRange<U::FProperty>(axis, U::EFieldIterationFlags::None))
                if (parameter->HasAnyPropertyFlags(U::CPF_Parm)) arg = U::CastField<U::FStructProperty>(parameter);
            if (!axis_layout(arg, vector_type, vector_names) || arg->GetOffset_Internal() != 0 ||
                (arg->HasAnyPropertyFlags(U::CPF_OutParm) && !arg->HasAnyPropertyFlags(U::CPF_ConstParm))) return;
            auto* check = find<U::UFunction>(STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics"));
            auto* output = check ? U::CastField<U::FBoolProperty>(check->GetReturnProperty()) : nullptr;
            if (!stock_function(check, 1, 1) || !output || output->GetOffset_Internal() != 0 ||
                output->GetByteOffset() != 0 || !output->HasAnyPropertyFlags(U::CPF_ReturnParm)) return;

            node_type = node;
            component_type = component;
            asset_type = asset;
            instance = field<U::FObjectProperty>(component, STR("AnimScriptInstance"));
            current = field<U::FObjectProperty>(node, STR("CurrentAsset"));
            skin = field<U::FObjectProperty>(component, STR("SkinnedAsset"));
            setter = use;
            play = run;
            loop = loop_input;
            blend = axis;
            physics = check;
            simulating = output;
        }

        bool physics_running(U::UObject* component) const
        {
            std::uint8_t result{};
            component->ProcessEvent(static_cast<U::UFunction*>(physics.Get()), &result);
            return simulating->GetPropertyValueInContainer(&result);
        }

        U::UObject* single_node(U::UObject* body) const
        {
            auto* node = read(instance, body);
            return live(node) && node->GetClassPrivate() == node_type.Get() && node->GetOuterPrivate() == body ? node : nullptr;
        }

        void select(U::UObject* body, U::UObject* asset) const
        {
            body->ProcessEvent(static_cast<U::UFunction*>(setter.Get()), &asset);
        }

        void start_loop(U::UObject* body) const
        {
            std::uint8_t arguments{};
            loop->SetPropertyValueInContainer(&arguments, true);
            body->ProcessEvent(static_cast<U::UFunction*>(play.Get()), &arguments);
        }

        void axis(U::UObject* node, Clip clip, double value, double lateral) const
        {
            Axes param = clip == Clip::aimed || clip == Clip::crouch_armed ? Axes{lateral, value, 0.} : Axes{value, 0., 0.};
            node->ProcessEvent(static_cast<U::UFunction*>(blend.Get()), param.data());
        }
    } player;

    U::UObject* animation(Clip clip, Clock::time_point now)
    {
        const auto index = static_cast<std::size_t>(clip);
        if (playing.missing[index]) return nullptr;
        auto* asset = playing.assets[index].Get();
        if (!asset)
        {
            const auto* leaf = clip_names[index];
            RC::StringType path{clip_root};
            path.append(leaf).append(STR(".")).append(leaf);
            asset = find(path.c_str());
            if (!asset && now >= playing.next_load)
            {
                playing.next_load = now + std::chrono::milliseconds{100};
                asset = U::FSoftObjectPath{U::FString{path.c_str()}}.TryLoad();
                playing.missing[index] = !live(asset);
            }
            auto* kind = clip <= Clip::rifle ? find<U::UClass>(STR("/Script/Engine.BlendSpace1D")) :
                clip <= Clip::crouch_armed ? find<U::UClass>(STR("/Script/Engine.BlendSpace")) :
                find<U::UClass>(STR("/Script/Engine.AnimSequence"));
            if (!live(asset) || !kind || !asset->IsA(kind)) return nullptr;
            playing.assets[index] = asset;
        }
        return asset;
    }

    bool seek_without_notifies(U::UObject* body, float time)
    {
        reflect::Call position{body, STR("/Script/Engine.SkeletalMeshComponent:SetPosition"), 2, sizeof(float) + 1};
        if (!position.param<U::FFloatProperty>(STR("InPos"), 0, sizeof(float)) ||
            !position.set_bool(STR("bFireNotifies"), sizeof(float), false)) return false;
        position.copy_at(0, time);
        position.invoke(body);
        return true;
    }

    struct SpatialWriter
    {
        U::FWeakObjectPtr setter, hit_type;
        U::FStructProperty *input{}, *hit{};
        U::FBoolProperty *sweep{}, *teleport{};

        bool ready() const { return setter.Get() && hit_type.Get() && input && hit && sweep && teleport; }
        void bind(const U::TCHAR* function, bool transform = false)
        {
            auto* fn = find<U::UFunction>(function);
            auto* result = find<U::UScriptStruct>(STR("/Script/Engine.HitResult"));
            if (!fn || !result || !stock_function(fn, 4, fn->GetParmsSize()) || fn->GetParmsSize() > 384 ||
                fn->GetReturnProperty()) return;
            input = field<U::FStructProperty>(fn, transform ? STR("NewTransform") : STR("NewRotation"));
            sweep = field<U::FBoolProperty>(fn, STR("bSweep"));
            teleport = field<U::FBoolProperty>(fn, STR("bTeleport"));
            hit = field<U::FStructProperty>(fn, STR("SweepHitResult"));
            const bool input_valid = !transform ? axis_layout(input, rotator_type, rotation_names) :
                input && input->GetSize() == sizeof(Transform) && input->GetStruct().Get() &&
                input->GetStruct().Get() == find<U::UScriptStruct>(transform_type);
            if (!input_valid || !hit || hit->GetStruct().Get() != result ||
                !sweep || !teleport || !sweep->IsNativeBool() || !teleport->IsNativeBool()) return;
            const std::array<U::FProperty*, 4> parameters{input, sweep, hit, teleport};
            for (std::size_t i = 0; i < parameters.size(); ++i)
            {
                auto* prop = parameters[i];
                const int offset = prop->GetOffset_Internal();
                const int size = prop->GetSize();
                if (offset < 0 || size <= 0 || size > fn->GetParmsSize() - offset ||
                    !prop->HasAnyPropertyFlags(U::CPF_Parm) ||
                    (prop->HasAnyPropertyFlags(U::CPF_OutParm) != (prop == hit) &&
                     !(prop == input && prop->HasAnyPropertyFlags(U::CPF_ConstParm)))) return;
                for (std::size_t previous = 0; previous < i; ++previous)
                {
                    auto* other = parameters[previous];
                    const int other_offset = other->GetOffset_Internal();
                    if (offset < other_offset + other->GetSize() && other_offset < offset + size) return;
                }
            }
            setter = fn;
            hit_type = result;
        }

        template <typename Value>
        bool apply(U::UObject* component, const Value& value) const
        {
            if (!ready() || !live(component) || input->GetSize() != sizeof(Value)) return false;
            alignas(16) std::array<std::byte, 384> frame{};
            hit->InitializeValue_InContainer(frame.data());
            std::memcpy(input->ContainerPtrToValuePtr<void>(frame.data()), &value, sizeof(Value));
            sweep->SetPropertyValueInContainer(frame.data(), false);
            teleport->SetPropertyValueInContainer(frame.data(), true);
            component->ProcessEvent(static_cast<U::UFunction*>(setter.Get()), frame.data());
            hit->DestroyValue_InContainer(frame.data());
            return true;
        }
    } head_writer, relative_head_writer, body_writer;

    Quat quaternion(const Axes& value)
    {
        const auto q = U::FRotator{value[0], value[1], value[2]}.Quaternion();
        return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()};
    }

    Quat conjugate(const Quat& q) { return {-q[0], -q[1], -q[2], q[3]}; }

    Quat multiply(const Quat& a, const Quat& b)
    {
        return {
            a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1],
            a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0],
            a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3],
            a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2],
        };
    }

    Axes rotate(const Quat& q, const Axes& point)
    {
        const auto result = multiply(multiply(q, {point[0], point[1], point[2], 0.}), conjugate(q));
        return {result[0], result[1], result[2]};
    }

    template <typename Value>
    const Value* structure(U::UObject* object, const U::TCHAR* name, const U::TCHAR* kind)
    {
        auto* value = reflect::member<U::FStructProperty>(object, name);
        return value && value->GetSize() == sizeof(Value) && value->GetStruct().Get() &&
            value->GetStruct().Get() == find<U::UScriptStruct>(kind) ? value->ContainerPtrToValuePtr<Value>(object) : nullptr;
    }

    bool spatially_owned(U::UObject* pawn, U::UObject* body)
    {
        return live(pawn) && live(body) && body->GetOuterPrivate() == pawn &&
            reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false && reflect::flag(body, STR("bReplicates")) == false;
    }

    struct PlaybackBinding
    {
        U::FWeakObjectPtr world, pawn, body, mesh, node;
        std::int32_t player_id;

        bool current() const
        {
            const auto rig = view::components(U::Cast<U::UWorld>(world.Get()), player_id);
            auto* component = body.Get();
            auto* skin = mesh.Get();
            auto* instance = node.Get();
            return rig && rig->owns_body && rig->pawn == pawn.Get() && rig->body == component &&
                spatially_owned(rig->pawn, component) && reflect::flag(rig->pawn, STR("Dead")) == false &&
                player.ready() && live(skin) && live(instance) && read(player.skin, component) == skin &&
                player.single_node(component) == instance;
        }

        bool playing(U::UObject* asset) const
        {
            return current() && read(player.current, node.Get()) == asset;
        }

        bool prepare_pose_write(U::UObject* asset) const
        {
            return playing(asset) &&
                view::keep_animation_updates_on_game_thread(body.Get(), U::Cast<U::AActor>(pawn.Get()));
        }

        bool seek(U::UObject* asset, float time) const
        {
            return prepare_pose_write(asset) && seek_without_notifies(body.Get(), time) && playing(asset);
        }

        bool blend(U::UObject* asset, Clip clip, double value, double lateral) const
        {
            if (!prepare_pose_write(asset)) return false;
            player.axis(node.Get(), clip, value, lateral);
            return playing(asset);
        }

        // A blend space and a sequence need not use the same clock.
        // Read the single node's own time range on each side of the change.
        std::optional<float> cycle_length() const
        {
            reflect::Call length{node.Get(), STR("/Script/Engine.AnimSingleNodeInstance:GetLength"), 1, sizeof(float)};
            auto* value = length.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
            if (!value) return {};
            length.invoke(node.Get());
            const float seconds = value->GetPropertyValueInContainer(length.data.data());
            if (!std::isfinite(seconds) || seconds <= 0.f || seconds > 15.f) return {};
            return seconds;
        }

        std::optional<float> phase(U::UObject* asset) const
        {
            if (!asset || !playing(asset)) return {};
            const auto length = cycle_length();
            if (!length) return {};
            reflect::Call get{body.Get(), STR("/Script/Engine.SkeletalMeshComponent:GetPosition"), 1, sizeof(float)};
            auto* value = get.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
            if (!value) return {};
            get.invoke(body.Get());
            const float time = value->GetPropertyValueInContainer(get.data.data());
            if (!std::isfinite(time) || time < 0.f || time > *length) return {};
            return time / *length;
        }

        bool select(U::UObject* asset) const
        {
            if (!current()) return false;
            auto* skeleton = reflect::object_field(mesh.Get(), STR("Skeleton"));
            if (!skeleton || reflect::object_field(asset, STR("Skeleton")) != skeleton ||
                !view::keep_animation_updates_on_game_thread(body.Get(), U::Cast<U::AActor>(pawn.Get()))) return false;
            player.select(body.Get(), asset);
            return playing(asset);
        }
    };

    std::optional<LeanBase> lean_base(const view::Components& rig)
    {
        auto* anchor = reflect::object_field(rig.pawn, STR("Mesh"));
        if (!rig.owns_body || !spatially_owned(rig.pawn, rig.body) || !live(anchor) ||
            anchor->GetOuterPrivate() != rig.pawn || reflect::object_field(rig.body, STR("AttachParent")) != anchor)
            return {};
        const auto* location = structure<Axes>(rig.body, STR("RelativeLocation"), vector_type);
        const auto* rotation = structure<Axes>(rig.body, STR("RelativeRotation"), rotator_type);
        const auto* scale = structure<Axes>(rig.body, STR("RelativeScale3D"), vector_type);
        const auto* stock_offset = structure<Axes>(rig.pawn, STR("BaseTranslationOffset"), vector_type);
        // Use the same attached movement mesh basis as center_body, even
        // when the pawn has not initialized its cached rotation offset yet.
        const auto* stock_rotation = structure<Axes>(anchor, STR("RelativeRotation"), rotator_type);
        const auto* anchor_scale = structure<Axes>(anchor, STR("RelativeScale3D"), vector_type);
        if (!location || !rotation || !scale || !stock_offset || !stock_rotation || !anchor_scale) return {};
        const auto bounded = [](const Axes& value, double limit) {
            return std::ranges::all_of(value, [limit](double axis) { return std::isfinite(axis) && std::abs(axis) <= limit; });
        };
        if (!bounded(*location, 250.) || !bounded(*stock_offset, 250.) || !bounded(*rotation, 360.) || !bounded(*scale, 4.) ||
            !std::ranges::all_of(*anchor_scale, [](double axis) { return std::isfinite(axis) && axis >= .01 && axis <= 4.; }))
            return {};
        if (!bounded(*stock_rotation, 360.)) return {};
        const auto basis = quaternion(*stock_rotation);
        return LeanBase{*location, *scale, *stock_offset, *anchor_scale, quaternion(*rotation), basis};
    }

    bool write_lean(U::UObject* body, const LeanBase& base, double roll, double stance, double forward = 0.)
    {
        if (!body_writer.ready()) body_writer.bind(STR("/Script/Engine.SceneComponent:K2_SetRelativeTransform"), true);
        if (!body_writer.ready()) return false;
        auto location = base.location;
        auto rotation = base.rotation;
        if (forward || (stance > 0. && stance < 1.))
        {
            // The stock standing and kneeling clips are separate assets. Shift
            // weight forward over the feet through the handoff, then settle
            // back to the authored pose. Only the private mesh rotates.
            const double shift = 4. * stance * (1. - stance);
            const auto pitch = quaternion({-3.5 * shift * shift - forward, 0., 0.});
            rotation = multiply(multiply(multiply(conjugate(base.stock_rotation), pitch),
                base.stock_rotation), rotation);
        }
        if (roll != 0.)
        {
            // Express the standing/crouching capsule pivot and the roll in
            // the movement mesh's authored basis. The owned visual mesh
            // keeps its existing centering correction relative to the pivot.
            const auto basis_inverse = conjugate(base.stock_rotation);
            auto pivot = rotate(basis_inverse, {-base.stock_offset[0], -base.stock_offset[1],
                -20. * stance - base.stock_offset[2]});
            for (std::size_t i = 0; i < pivot.size(); ++i) pivot[i] /= base.anchor_scale[i];
            const auto roll_local = multiply(multiply(basis_inverse, quaternion({0., 0., roll})), base.stock_rotation);
            const auto radial = rotate(roll_local, {location[0] - pivot[0], location[1] - pivot[1], location[2] - pivot[2]});
            location = {pivot[0] + radial[0], pivot[1] + radial[1], pivot[2] + radial[2]};
            rotation = multiply(roll_local, rotation);
        }
        const Transform value{{rotation[0], rotation[1], rotation[2], rotation[3]},
            {location[0], location[1], location[2]}, {base.scale[0], base.scale[1], base.scale[2]}};
        return body_writer.apply(body, value);
    }

    void restore_lean(Pose& pose)
    {
        auto* body = pose.body.Get();
        if (pose.lean.base && spatially_owned(pose.pawn.Get(), body))
            write_lean(body, *pose.lean.base, 0., false);
        pose.lean = {};
    }

    void lean_body(Pose& pose, const view::Components& rig, const motion::Sample& state, double elapsed, bool peering, Clock::time_point now)
    {
        auto& lean = pose.lean;
        // The camera can roll farther than the whole body without lifting a foot.
        // The face leads a scan. Bank toward the turn and settle at the
        // normal lean angle once the player's gaze stops moving.
        const double turn = peering && state.aim && pose.angles && elapsed < .25 ?
            std::remainder(state.aim->yaw / 100. - (*pose.angles)[1], 360.) : 0.;
        const double target = std::clamp(state.lean / 100. + std::clamp(turn * .65, -8., 8.), -16., 16.);
        const bool shifting = pose.stance > 0. && pose.stance < 1.;
        if (!peering && !shifting && pose.touchdown == Clock::time_point{} &&
            target == 0. && lean.roll == 0. && !lean.base) return;
        if (!lean.base) lean.base = lean_base(rig);
        if (!lean.base) return;
        const double interval = std::clamp(elapsed, 0., .25);
        double roll = target + (lean.roll - target) * std::exp(-interval / .075);
        if (std::abs(roll - target) < .05) roll = target;
        auto* mesh = read(player.skin, rig.body);
        // Tip the private body toward the lenses about the feet. Let the head
        // keep following the observer's smoothed view, including when crouched.
        const double pitch = state.aim ? std::clamp(state.aim->pitch / 100., -40., 40.) : 0.;
        const double goal = peering ? (10. - .20 * pitch) * (1. - .35 * pose.stance) *
            ((state.flags & motion::moving) ? .55 : 1.) : 0.;
        if (lean.forward != goal || lean.forward_speed != 0.)
        {
            // Exact damped step. Peak just as the lenses reach the eyes.
            // Retain velocity on a reversal without restarting a timer.
            constexpr double decay = 9., frequency = 12.;
            const double offset = lean.forward - goal;
            const double sine = std::sin(frequency * interval) / frequency;
            const double cosine = std::cos(frequency * interval);
            const double falloff = std::exp(-decay * interval);
            const double next = goal + falloff * (offset * cosine + (lean.forward_speed + decay * offset) * sine);
            lean.forward_speed = falloff * (lean.forward_speed * cosine -
                (decay * lean.forward_speed + (decay * decay + frequency * frequency) * offset) * sine);
            if (elapsed >= .25 || (std::abs(next - goal) < .03 && std::abs(lean.forward_speed) < .5))
            {
                lean.forward = goal;
                lean.forward_speed = 0.;
            }
            else lean.forward = next;
        }
        // The full-body landing plants both feet. Moving landings keep the
        // gait running and absorb the impact with a short weight shift instead.
        double dip = 0.;
        if (pose.touchdown != Clock::time_point{})
        {
            const auto progress = std::chrono::duration<double>(now - pose.touchdown).count() / .24;
            if (progress >= 1.) pose.touchdown = {};
            else
            {
                const double t = progress < .32 ? progress / .32 : (1. - progress) / .68;
                dip = 3. * t * t * (3. - 2. * t);
            }
        }
        else if (roll == lean.roll && lean.stance == pose.stance && lean.mesh.Get() == mesh &&
            lean.applied_forward == lean.forward) return;
        if (!write_lean(rig.body, *lean.base, roll, pose.stance, lean.forward + dip)) return;
        lean.applied_forward = lean.forward + dip;
        lean.mesh = mesh;
        lean.roll = roll;
        lean.stance = pose.stance;
        if (lean.applied_forward == 0. && roll == 0. && !shifting && pose.touchdown == Clock::time_point{}) lean = {};
    }

    bool absolute(U::UObject* head, bool enabled)
    {
        reflect::Call command{head, STR("/Script/Engine.SceneComponent:SetAbsolute"), 3, 3};
        return command.set_bool(STR("bNewAbsoluteLocation"), 0, false) &&
            command.set_bool(STR("bNewAbsoluteRotation"), 1, enabled) &&
            command.set_bool(STR("bNewAbsoluteScale"), 2, false) && (command.invoke(head), true);
    }

    void restore_head(Pose& pose)
    {
        auto* head = pose.head_pivot.Get();
        auto* pawn = pose.pawn.Get();
        if (pose.absolute_head && live(head) && live(pawn) && head->GetOuterPrivate() == pawn &&
            reflect::flag(pawn, STR("bActorIsBeingDestroyed")) == false &&
            reflect::flag(head, STR("bReplicates")) == false)
        {
            if (!relative_head_writer.ready())
                relative_head_writer.bind(STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation"));
            if (absolute(head, false) && relative_head_writer.ready())
            {
                relative_head_writer.apply(head, Axes{});
                const auto rig = view::components(static_cast<U::AActor*>(pawn)->GetWorld(), pose.player_id);
                if (rig && rig->head_pivot == head) view::set_eye_look(*rig);
            }
        }
        pose.absolute_head = false;
        pose.angles.reset();
        pose.eye_material = U::FWeakObjectPtr{};
    }

    void restore(Pose& pose)
    {
        restore_lean(pose);
        restore_head(pose);
        pose.active.reset();
        pose.pending.reset();
        pose.clip.reset();
        pose.position.reset();
        pose.last = {};
        pose.interacting = pose.airborne = pose.ladder_paused = false;
        pose.touchdown = {};
    }

    void aim_head(Pose& pose, const view::Components& rig, const std::optional<motion::Aim>& wanted, double elapsed)
    {
        if (!wanted)
        {
            restore_head(pose);
            return;
        }
        auto* pivot = rig.head_pivot;
        if (!live(pivot) || pivot->GetOuterPrivate() != rig.pawn ||
            reflect::object_field(pivot, STR("AttachParent")) != rig.body ||
            reflect::object_field(rig.head, STR("AttachParent")) != pivot ||
            reflect::flag(pivot, STR("bReplicates")) != false) return;
        if (!head_writer.ready()) head_writer.bind(STR("/Script/Engine.SceneComponent:K2_SetWorldRotation"));
        if (!head_writer.ready()) return;
        if (!pose.absolute_head)
        {
            if (!absolute(pivot, true)) return;
            pose.absolute_head = true;
        }
        Axes target{std::clamp(wanted->pitch / 100., -45., 45.), wanted->yaw / 100., pose.lean.roll};
        if (pose.angles && elapsed >= 0. && elapsed < .25)
        {
            // A threshold on the per-frame step stalled slow pans at high
            // refresh rates. Test the remaining error instead and land exactly.
            const double fraction = -std::expm1(-elapsed / .055);
            for (std::size_t i = 0; i < 2; ++i)
            {
                const auto current = (*pose.angles)[i];
                const auto delta = std::remainder(target[i] - current, 360.);
                if (std::abs(delta) > .03)
                    target[i] = std::remainder(current + delta * fraction, 360.);
            }
        }
        const bool rotate = !pose.angles || *pose.angles != target;
        if (rotate)
        {
            if (!head_writer.apply(pivot, target)) return;
            pose.angles = target;
        }
        // A fresh outfit can replace the Eyes MID at the same head angle.
        if (!rig.eye_material) pose.eye_material = U::FWeakObjectPtr{};
        else if ((rotate || pose.eye_material.Get() != rig.eye_material) && view::set_eye_look(rig))
            pose.eye_material = rig.eye_material;
    }

    bool start_action(Pose& pose, const PlaybackBinding& binding, U::UObject* body, U::UObject* mesh,
        U::UObject* node, const Gesture& gesture, Clock::time_point now)
    {
        const auto [clip, start, duration, fraction] = gesture;
        auto* asset = animation(clip, now);
        if (!asset || !binding.current()) return false;
        reflect::Call length_call{asset, STR("/Script/Engine.AnimationAsset:GetPlayLength"), 1, sizeof(float)};
        auto* value = length_call.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!value) return false;
        length_call.invoke(asset);
        const double length = value->GetPropertyValueInContainer(length_call.data.data());
        if (!std::isfinite(length) || length <= 0. || length > 15.) return false;
        // Seek the observer's display rig without dispatching stock attack notifies.
        pose.clip.reset();
        if (!binding.select(asset)) return false;
        const auto first = length * fraction;
        // Loading a cold clip can defer its start. Sample the same timeline
        // on its first and subsequent frames so it cannot jump to catch up.
        const double age = std::chrono::duration<double>(now - start).count();
        const auto at = std::lerp(first, length, std::clamp(age / duration, 0., 1.));
        if (!reflect::invoke_empty(body, STR("/Script/Engine.SkeletalMeshComponent:Stop")) ||
            !binding.seek(asset, static_cast<float>(at))) return false;
        pose.active = OneShot{asset, mesh, node, start, duration, first, length, clip};
        pose.pending.reset();
        return true;
    }

    // Filter presentation only. Use hysteresis for the discrete stock clips
    // and continuous speed for the blend spaces. A single 50 ms correction
    // should not restart a stride or change which set of knees is playing.
    motion::Sample locomotion(Pose& pose, motion::Sample state, double elapsed, bool down)
    {
        const auto changed = pose.last_flags ^ state.flags;
        pose.last_flags = state.flags;
        const bool low = state.flags & motion::crouched;
        const bool moving = state.flags & motion::moving;
        const bool on_ground = !down && (state.flags & motion::grounded);
        const double speed = !moving ? 0. : !low && (state.flags & motion::sprinting) ? 2. : 1.;
        if (elapsed >= .25 || !on_ground || pose.airborne || (pose.clip && *pose.clip >= Clip::climb))
        {
            pose.stance = low ? 1. : 0.;
            pose.gait = speed;
            pose.low = low;
            pose.striding = moving;
            pose.stride_weight = moving ? 1. : 0.;
            return state;
        }
        const double dt = std::max(0., elapsed);
        // Do not charge the time before the first new sample to its new
        // direction. Even after a slow frame one short pulse must not
        // switch clips twice. A sustained change still settles in real time.
        const auto step = [&](int bit, double seconds) {
            return ((changed & bit) ? 0. : dt) / seconds;
        };
        const auto bend = step(motion::crouched, .16);
        pose.stance += std::clamp(double(low) - pose.stance, -bend, bend);
        if (pose.stance >= .55) pose.low = true;
        else if (pose.stance <= .45) pose.low = false;
        const double target = speed * (1. - .35 * 4. * pose.stance * (1. - pose.stance));
        pose.gait += (target - pose.gait) * -std::expm1(-dt / .055);
        if (std::abs(pose.gait - target) < .002) pose.gait = target;
        const auto stride = step(motion::moving, .11);
        pose.stride_weight += std::clamp(double(moving) - pose.stride_weight, -stride, stride);
        // Finishing a crouched walk and standing together should change
        // clips once, without playing a single intervening idle frame.
        if (pose.low == low)
        {
            if (pose.stride_weight >= .55) pose.striding = true;
            else if (pose.stride_weight <= .45) pose.striding = false;
        }
        state.flags &= ~(motion::moving | motion::crouched);
        if (pose.low) state.flags |= motion::crouched;
        if (pose.striding) state.flags |= motion::moving;
        return state;
    }

    bool shares_stride(Clip previous, Clip next, const Pose& pose)
    {
        const auto gait = [](Clip c) { return c <= Clip::crouch_armed || c == Clip::crouch_walk; };
        const auto stroke = [](Clip c) { return c == Clip::swim || c == Clip::swim_fast; };
        return (pose.striding && gait(previous) && gait(next)) || (stroke(previous) && stroke(next));
    }

    void animate(Pose& pose, const view::Components& rig, const motion::Peer& peer, Clock::time_point now)
    {
        if (!rig.owns_body || !spatially_owned(rig.pawn, rig.body)) return;
        auto state = peer.sample && motion::valid(*peer.sample) ? peer.sample : observe(rig.pawn, rig.pawn->GetWorld());
        const bool down = peer.incapacitated || (state && (state->flags & motion::downed));
        const bool rising = pose.incapacitated && !down;
        const double elapsed = pose.last == Clock::time_point{} ? 1. : std::chrono::duration<double>(now - pose.last).count();
        if (state) *state = locomotion(pose, *state, elapsed, down);
        const bool hurt = peer.health > 0 && peer.health < pose.health;
        pose.incapacitated = down;
        pose.aiming = state && state->aim && (state->flags & motion::aiming) && !(state->flags & motion::sprinting);
        const int movement = state ? (state->flags & motion::mode_mask) : 0;
        pose.stowed = down || peer.eating || movement == motion::climbing || movement == motion::swimming;
        if (peer.health >= 0) pose.health = peer.health;
        if (!state || reflect::flag(rig.pawn, STR("Dead")) != false)
        {
            restore(pose);
            return;
        }
        if (!player.ready()) player.bind();
        if (!player.ready() || rig.body->GetClassPrivate() != player.component_type.Get() || player.physics_running(rig.body))
        {
            restore(pose);
            return;
        }
        pose.last = now;
        const bool land = pose.airborne && !down && (state->flags & motion::grounded);
        const bool running_landing = land && (state->flags & motion::moving);
        if (down || !(state->flags & motion::grounded)) pose.touchdown = {};
        else if (running_landing) pose.touchdown = now;
        if (down)
        {
            restore_lean(pose);
            // The prone clip rolls the neck socket onto its side. Keep the
            // private head looking along the crawl direction, below horizontal.
            const auto yaw = rig.pawn->K2_GetActorRotation().GetYaw();
            if (std::isfinite(yaw)) aim_head(pose, rig, motion::Aim{-1600, quantize(yaw)}, elapsed);
            else restore_head(pose);
        }
        else
        {
            lean_body(pose, rig, *state, elapsed, peer.equipment == motion::binoculars &&
                !peer.eating && peer.held == avatar::Held::optic && pose.aiming && movement == motion::grounded && !pose.active, now);
            aim_head(pose, rig, state->aim, elapsed);
        }
        const auto requested = down ? std::optional{state->flags & motion::moving ? Clip::crawl : Clip::prone} : desired(*state,
            peer.eating ? avatar::Held::none :
            peer.held == avatar::Held::optic && peer.equipment == motion::binoculars ? avatar::Held::long_gun : peer.held,
            peer.offhand_light &&
            !playing.missing[static_cast<std::size_t>(Clip::handgun_one_hand)]);
        if (!requested)
        {
            // During a mode handoff there may be no ground sample yet.
            // Keep a paused last frame from surviving a lost completion cue.
            pose.pending.reset();
            pose.active.reset();
            pose.clip.reset();
            return;
        }
        auto* mesh = read(player.skin, rig.body);
        auto* node = player.single_node(rig.body);
        if (!live(mesh) || !node) return;
        const auto binding = [&] {
            return PlaybackBinding{rig.pawn->GetWorld(), rig.pawn, rig.body, mesh, node, peer.player_id};
        };
        const bool reach = movement == motion::interacting && !pose.interacting;
        pose.interacting = movement == motion::interacting;
        pose.airborne = movement == motion::falling;
        const bool interrupted = pose.stowed || pose.airborne;
        if (interrupted || pose.equipment != peer.equipment)
        {
            if (interrupted || !peer.equipment.empty() || !pose.active || pose.active->kind != Clip::toss) pose.active.reset();
            // A released item can clear the hands in the same update as its toss.
            if (interrupted || (pose.pending && (pose.pending->clip == Clip::reload ||
                (pose.pending->clip == Clip::toss && !peer.equipment.empty())))) pose.pending.reset();
        }
        pose.held = peer.held;
        pose.equipment = peer.equipment;
        if (!interrupted)
        {
            if (rising) queue(pose, {Clip::recover, now, .85});
            else if (!pose.active && !pose.pending)
            {
                if (hurt) queue(pose, {Clip::hit, now, .3});
                else if (land && !running_landing) queue(pose, {Clip::landing, now, .23});
                else if (reach && !(state->flags & (motion::sprinting | motion::aiming)))
                    queue(pose, {Clip::pickup, now, .52});
            }
        }
        if (pose.pending)
        {
            const auto action = *pose.pending;
            if (std::chrono::duration<double>(now - action.start).count() >= std::min(.25, action.duration))
                pose.pending.reset();
            else
            {
                const auto target = binding();
                if (start_action(pose, target, rig.body, mesh, node, action, now) || !target.current()) return;
            }
        }
        if (pose.active)
        {
            const auto& active = *pose.active;
            const auto age = std::chrono::duration<double>(now - active.start).count();
            if (age < active.duration && active.mesh.Get() == mesh &&
                active.instance.Get() == node &&
                active.clip.Get() &&
                binding().seek(active.clip.Get(), static_cast<float>(active.first + (active.length - active.first) * age / active.duration)))
                return;
            pose.active.reset();
        }
        const bool blend = *requested <= Clip::crouch_armed;
        const double speed = pose.gait;
        // Use replicated displacement in the pawn's facing frame. A simulated
        // proxy can have zero GetVelocity between network samples.
        if ((*requested == Clip::aimed || *requested == Clip::crouch_armed) && speed > 0.)
        {
            const auto point = rig.pawn->K2_GetActorLocation();
            // Accumulate short movements. At high frame rates a slow strafe
            // can be less than the dead zone on every individual frame.
            bool advance = !pose.position || elapsed >= .25;
            if (!advance)
            {
                const double dx = point.X() - (*pose.position)[0], dy = point.Y() - (*pose.position)[1];
                const auto distance = std::hypot(dx, dy);
                const double yaw = rig.pawn->K2_GetActorRotation().GetYaw() * .017453292519943295;
                advance = !std::isfinite(distance) || distance >= 1.;
                if (advance && distance < 200. && std::isfinite(yaw))
                {
                    pose.forward = (dx * std::cos(yaw) + dy * std::sin(yaw)) / distance;
                    pose.side = (dy * std::cos(yaw) - dx * std::sin(yaw)) / distance;
                }
            }
            if (advance) pose.position = Axes{point.X(), point.Y(), point.Z()};
        }
        else
        {
            pose.position.reset();
            pose.forward = 1.;
            pose.side = 0.;
        }
        const double goal = speed * pose.forward;
        const bool pause = *requested == Clip::climb && !(state->flags & motion::moving);
        const bool swapped_rig = pose.mesh.Get() != mesh || pose.instance.Get() != node;
        const bool resolve = swapped_rig || pose.clip != requested;
        auto* chosen = playing.assets[static_cast<std::size_t>(*requested)].Get();
        const bool changed = resolve || (chosen && read(player.current, node) != chosen);
        if (changed)
        {
            const auto playback = binding();
            if (resolve) chosen = animation(*requested, now);
            // Loading a stock asset can run engine work. Only apply it to the
            // mesh and animation instance that requested it.
            if (!chosen) return;
            // Only transfer timing between compatible live locomotion loops.
            // Leave gestures, restarts after stalls and newly dressed rigs at
            // their authored entry frame. Never replay gameplay notifies.
            const auto phase = !swapped_rig && elapsed < .25 && pose.clip && pose.clip != requested &&
                shares_stride(*pose.clip, *requested, pose) ?
                playback.phase(playing.assets[static_cast<std::size_t>(*pose.clip)].Get()) : std::nullopt;
            if (!playback.select(chosen)) return;
            if (pause)
            {
                if (!reflect::invoke_empty(rig.body, STR("/Script/Engine.SkeletalMeshComponent:Stop"))) return;
            }
            else player.start_loop(rig.body);
            pose.ladder_paused = pause;
            if (!playback.playing(chosen)) return;
            if (phase)
            {
                const auto length = playback.cycle_length();
                if (length && !playback.seek(chosen, *length * *phase) && !playback.playing(chosen)) return;
            }
            if (swapped_rig || !pose.clip || *pose.clip > Clip::crouch_armed || elapsed >= .25)
            {
                pose.axis = goal;
                pose.lateral = speed * pose.side;
            }
            pose.mesh = mesh;
            pose.instance = node;
            pose.clip = requested;
        }
        else if (chosen && pause != pose.ladder_paused && binding().prepare_pose_write(chosen))
        {
            // SetAnimation resets the playback cursor. A stationary climber
            // should keep the rung they were on, including on resume.
            if (pause)
            {
                if (!reflect::invoke_empty(rig.body, STR("/Script/Engine.SkeletalMeshComponent:Stop"))) return;
            }
            else player.start_loop(rig.body);
            pose.ladder_paused = pause;
        }
        if (!chosen || !blend) return;
        const double weight = elapsed >= .25 ? 1. : -std::expm1(-std::max(0., elapsed) / .032);
        const auto ease = [weight](double current, double target) {
            return std::abs(current - target) < .002 ? target : std::lerp(current, target, weight);
        };
        const double next = ease(pose.axis, goal);
        const double side = ease(pose.lateral, speed * pose.side);
        if ((changed || next != pose.axis || side != pose.lateral) && binding().blend(chosen, *requested, next, side))
        {
            pose.axis = next;
            pose.lateral = side;
        }
    }
}

bool motion::valid(const Sample& sample)
{
    return !((sample.flags & falling) && (sample.flags & grounded)) &&
        std::abs(sample.lean) <= 4000 &&
        (!sample.aim || (std::abs(sample.aim->pitch) <= 18000 && std::abs(sample.aim->yaw) <= 18000));
}

std::optional<std::array<double, 3>> motion::sight_line(U::UWorld* world, std::string_view visit, std::int32_t id)
{
    if (!U::IsInGameThreadRaw() || !world || playing.world.Get() != world || playing.visit != visit) return {};
    const auto pose = std::ranges::find(playing.poses, id, &Pose::player_id);
    if (pose == playing.poses.end() || !pose->aiming || pose->stowed || pose->active ||
        (pose->clip != Clip::aim_idle && pose->clip != Clip::aimed && pose->clip != Clip::crouch_armed)) return {};
    return pose->angles;
}

bool motion::stowed(U::UWorld* world, std::string_view visit, std::int32_t id)
{
    if (!U::IsInGameThreadRaw() || !world || playing.world.Get() != world || playing.visit != visit) return false;
    const auto pose = std::ranges::find(playing.poses, id, &Pose::player_id);
    return pose != playing.poses.end() && (pose->stowed ||
        (pose->active && pose->active->kind == Clip::recover) ||
        (pose->pending && pose->pending->clip == Clip::recover));
}

void motion::signal(U::UWorld* world, std::string_view visit, std::int32_t id, Action action, double seconds)
{
    if (!U::IsInGameThreadRaw() || !world || playing.world.Get() != world || playing.visit != visit ||
        !std::isfinite(seconds) || seconds <= 0. || seconds > 30.) return;
    const auto pose = std::ranges::find(playing.poses, id, &Pose::player_id);
    if (pose == playing.poses.end() || pose->incapacitated) return;
    // Use the raised hands from the stock handling sequence. Picking_Up_Fast
    // bends down to the floor and leaves an attached consumable at the thigh.
    const auto clip = action == Action::toss ? Clip::toss : Clip::reload;
    queue(*pose, {clip, Clock::now(), seconds, action == Action::use ? .12 : 0.});
}

bool motion::play_melee(U::UWorld* world, std::string_view visit, std::int32_t player_id,
    std::string_view kind, double duration, double fraction)
{
    const auto clip = kind == "slash" ? Clip::slash : kind == "backhand" ? Clip::backhand :
        kind == "overhead" ? Clip::overhead : Clip::count;
    if (!U::IsInGameThreadRaw() || clip == Clip::count || playing.world.Get() != world || playing.visit != visit ||
        !std::isfinite(duration) || duration < .25 || duration > 1.5 ||
        !std::isfinite(fraction) || fraction < 0. || fraction > .75) return false;
    auto pose = std::ranges::find(playing.poses, player_id, &Pose::player_id);
    const auto rig = view::components(world, player_id);
    if (pose == playing.poses.end() || pose->held != avatar::Held::utility || !rig || !rig->owns_body ||
        pose->pawn.Get() != rig->pawn || pose->body.Get() != rig->body || !spatially_owned(rig->pawn, rig->body) ||
        reflect::flag(rig->pawn, STR("Dead")) != false || !player.ready() || player.physics_running(rig->body))
        return false;
    auto* mesh = read(player.skin, rig->body);
    auto* node = player.single_node(rig->body);
    if (!live(mesh) || !node) return false;
    const PlaybackBinding binding{world, rig->pawn, rig->body, mesh, node, player_id};
    const auto now = Clock::now();
    return start_action(*pose, binding, rig->body, mesh, node, {clip, now, duration, fraction}, now);
}

std::optional<motion::Sample> motion::observe_local(const census::Snapshot& seat)
{
    if (!U::IsInGameThreadRaw() || !live(seat.driver) || seat.pawns.empty()) return {};
    const auto& local = seat.pawns.front();
    if (local.guest_slot != 0 || !live(local.controller) || local.controller != seat.controller ||
        reflect::object_field(local.controller, STR("Pawn")) != local.actor) return {};
    return observe(local.actor, seat.world, true);
}

void motion::sync(U::UWorld* world, std::string_view session, std::string_view visit, std::span<const Peer> peers)
{
    if (!U::IsInGameThreadRaw()) return;
    if (!live(world) || session.empty() || visit.empty() || peers.size() > census::host_roster_limit)
    {
        clear();
        return;
    }
    if (playing.world.Get() != world || playing.session != session || playing.visit != visit)
    {
        clear();
        playing.world = world;
        playing.session = session;
        playing.visit = visit;
        playing.poses.reserve(census::host_roster_limit);
    }
    for (auto& pose : playing.poses) pose.seen = false;
    const auto now = Clock::now();
    for (const auto& peer : peers)
    {
        const auto rig = view::components(world, peer.player_id);
        if (!rig || !rig->owns_body || peer.player_id < 0 ||
            std::ranges::count(peers, peer.player_id, &Peer::player_id) != 1) continue;
        auto pose = std::ranges::find(playing.poses, peer.player_id, &Pose::player_id);
        auto* pivot = rig->head_pivot;
        if (pose == playing.poses.end())
        {
            playing.poses.push_back(Pose{peer.player_id, rig->pawn, rig->body, rig->head, pivot});
            pose = std::prev(playing.poses.end());
        }
        else if (pose->pawn.Get() != rig->pawn || pose->body.Get() != rig->body || pose->head.Get() != rig->head ||
                 pose->head_pivot.Get() != pivot)
        {
            restore(*pose);
            *pose = Pose{peer.player_id, rig->pawn, rig->body, rig->head, pivot};
        }
        pose->seen = true;
        animate(*pose, *rig, peer, now);
    }
    std::erase_if(playing.poses, [](Pose& pose) {
        if (pose.seen) return false;
        restore(pose);
        return true;
    });
}

void motion::clear()
{
    if (!U::IsInGameThreadRaw()) return;
    for (auto& pose : playing.poses) restore(pose);
    playing = {};
}
