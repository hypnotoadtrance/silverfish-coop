#include "stock_host_guest_prop.hpp"

#include "anomaly_fields.hpp"
#include "campaign_npc.hpp"
#include "content_paths.hpp"
#include "stock_prop_motion.hpp"

#include "guest_melee.hpp"
#include "guest_regen.hpp"
#include "host_resume.hpp"
#include "physics_body_velocity.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <memory>
#include <utility>

namespace
{
    namespace U = RC::Unreal;
    namespace engine = silverfish::weather_reflection;
    namespace carry = silverfish::native_stock_host_guest_prop;
    namespace corpses = silverfish::native_stock_prop_motion;
    namespace melee = silverfish::native_guest_melee;
    using engine::exact;
    using engine::find;
    using engine::flag;
    using engine::live;
    using engine::member;
    using engine::object_field;
    using carry::Vector;
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto handle_type = STR("/Script/Engine.PhysicsHandleComponent");
    constexpr auto camera_type = STR("/Script/Engine.CameraComponent");
    constexpr auto prop_type = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto core_type = STR("/Game/Classes/Actors/MindCore_BP.MindCore_BP_C");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto prop_lifetime = 1500ms;
    constexpr auto pose_interval = 50ms;
    constexpr double carry_reach = 375., handoff_offset = 175.;
    constexpr double max_linear = 6000., max_angular = 7200.;
    constexpr double linear_velocity_tolerance = 8., angular_velocity_tolerance = 10.;

    enum class Edge { grab, drop, throwing };

    struct Grip
    {
        U::FWeakObjectPtr world, pawn, detached, canonical, controller, connection, driver, actor, body, handle, camera, level;
        std::string session, visit, scope, character, lease, area, pawn_name, actor_name, placement, item_class;
        std::uint64_t grab_sequence{}, received_pose{};
        Vector initial_location{};
        double initial_pitch{}, initial_yaw{};
        Clock::time_point expires{}, next_pose{}, next_release{};
        std::optional<carry::Pose> pending;
        unsigned release_attempts{}, corpse{}, runtime{};
        std::string bone;
        U::FName bone_name;
        Vector bone_position{};
        U::FWeakObjectPtr local_pawn;
        bool flare{}, stock_item{};

        bool matches(const carry::Scope& selected) const
        {
            return world.Get() == selected.world && pawn.Get() == selected.pawn &&
                detached.Get() == selected.detached && canonical.Get() == selected.canonical &&
                session == selected.session && visit == selected.visit && scope == selected.scope &&
                character == selected.character && lease == selected.lease;
        }
    };
    // The existing carry mailbox can describe up to four independent grips.
    std::array<std::optional<Grip>, 4> grips;
    bool processing_stock{};

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables() && !processing_stock;
    }

    bool finite(double value, double limit) { return std::isfinite(value) && std::abs(value) <= limit; }

    bool bounded(const Vector& value, double limit)
    {
        return std::ranges::all_of(value, [&](double axis) { return finite(axis, limit); });
    }

    bool angle(double pitch, double yaw) { return finite(pitch, 89.9) && finite(yaw, 180.); }
    bool serial(std::uint64_t value) { return value && value < (std::uint64_t{1} << 53); }

    bool token(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of("0123456789abcdef") == value.npos;
    }

    bool wire_text(std::string_view value, std::size_t limit)
    {
        return !value.empty() && value.size() <= limit && value.find_first_of("\r\n\t") == value.npos;
    }

    double distance(const Vector& a, const Vector& b)
    {
        return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
    }

    std::optional<Vector> actor_position(U::UObject* actor)
    {
        if (!live(actor)) return {};
        auto point = static_cast<U::AActor*>(actor)->K2_GetActorLocation();
        Vector value{point.GetX(), point.GetY(), point.GetZ()};
        return bounded(value, 1e7) ? std::optional{value} : std::nullopt;
    }

    std::optional<Vector> read_vec(U::UObject* object, const U::TCHAR* method, const U::TCHAR* type, double limit,
                                   bool bone = false)
    {
        const auto offset = bone ? sizeof(U::FName) : 0;
        engine::Call read{object, method, bone ? 2 : 1, offset + sizeof(Vector)};
        auto* result = read.param<U::FStructProperty>(STR("ReturnValue"), offset, sizeof(Vector), true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(type)) return {};
        if (bone)
        {
            if (!read.param<U::FNameProperty>(STR("BoneName"), 0, sizeof(U::FName))) return {};
            read.copy_at(0, U::FName{});
        }
        read.invoke(object);
        Vector value{};
        std::memcpy(value.data(), read.data.data() + offset, sizeof(value));
        return bounded(value, limit) ? std::optional{value} : std::nullopt;
    }

    constexpr auto component_position = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
    constexpr auto component_rotation = STR("/Script/Engine.SceneComponent:K2_GetComponentRotation");
    constexpr auto physics_velocity = STR("/Script/Engine.PrimitiveComponent:GetPhysicsLinearVelocity");
    constexpr auto physics_spin = STR("/Script/Engine.PrimitiveComponent:GetPhysicsAngularVelocityInDegrees");

    bool authority(U::UObject* actor)
    {
        auto* role = member<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 3;
    }

    U::UObject* rigid_body(U::UObject* object, U::UWorld* world)
    {
        if (!live(object) || !object->HasAnyFlags(U::RF_WasLoaded) || !authority(object) ||
            flag(object, STR("bNetLoadOnClient")) != true || flag(object, STR("bActorIsBeingDestroyed")) != false) return nullptr;
        if (auto* box = corpses::authored_item_body(world, object, true)) return box;
        auto* prop = find<U::UClass>(prop_type);
        auto* core = find<U::UClass>(core_type);
        if (!prop || !object->IsA(prop) || (core && object->IsA(core)) ||
            !silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(object), world)) return nullptr;
        auto* body = object_field(object, STR("RootComponent"));
        auto* mesh = find<U::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        return live(body) && mesh && body->IsA(mesh) && body->GetOuterPrivate() == object &&
            object_field(object, STR("PropMesh")) == body ? body : nullptr;
    }

    bool simulating(U::UObject* body)
    {
        constexpr auto offset = sizeof(U::FName);
        engine::Call read{body, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, offset + 1};
        auto* answer = read.param<U::FBoolProperty>(STR("ReturnValue"), offset, 1, true);
        if (!answer || !read.param<U::FNameProperty>(STR("BoneName"), 0, offset)) return false;
        read.copy_at(0, U::FName{});
        read.invoke(body);
        return answer->GetPropertyValueInContainer(read.data.data());
    }

    bool owns_pawn(const Grip& grip, U::UWorld* world)
    {
        auto* pawn = grip.pawn.Get();
        auto* controller = grip.controller.Get();
        auto* connection = grip.connection.Get();
        auto* driver = grip.driver.Get();
        auto* instance = object_field(world, STR("OwningGameInstance"));
        return live(world) && grip.world.Get() == world && live(pawn) && pawn->GetWorld() == world &&
            authority(pawn) && live(controller) && live(connection) && live(driver) &&
            live(grip.detached.Get()) && live(grip.canonical.Get()) &&
            object_field(pawn, STR("Save")) == grip.detached.Get() &&
            object_field(instance, STR("SaveSlot_Ref")) == grip.canonical.Get() &&
            object_field(world, STR("NetDriver")) == driver && !object_field(driver, STR("ServerConnection")) &&
            object_field(pawn, STR("Controller")) == controller && object_field(controller, STR("Pawn")) == pawn &&
            object_field(controller, STR("Player")) == connection && object_field(connection, STR("Driver")) == driver;
    }

    bool same_body(const Grip& grip, U::UWorld* world)
    {
        auto* actor = grip.actor.Get();
        auto* body = grip.body.Get();
        auto* level = grip.level.Get();
        if (!live(world) || grip.world.Get() != world || !live(actor) || actor->GetWorld() != world ||
            !authority(actor) || flag(actor, STR("bActorIsBeingDestroyed")) != false || !live(body) ||
            body->GetOuterPrivate() != actor || !live(level) || static_cast<U::AActor*>(actor)->GetLevel() != level ||
            (level != object_field(world, STR("PersistentLevel")) && flag(level, STR("bIsVisible")) != true)) return false;
        if (grip.corpse) return flag(actor, STR("Alive")) == false && object_field(actor, STR("Mesh")) == body;
        if (grip.flare) return silverfish::native_anomaly_fields::ordinary_flare_capsule(world, actor, true) == body;
        if (grip.stock_item) return corpses::carry_item_body(world, actor, true) == body;
        return object_field(actor, STR("RootComponent")) == body && object_field(actor, STR("PropMesh")) == body;
    }

    bool held(const Grip& grip, U::UWorld* world)
    {
        auto* pawn = grip.pawn.Get();
        auto* actor = grip.actor.Get();
        auto* body = grip.body.Get();
        auto* handle = grip.handle.Get();
        return live(pawn) && pawn->GetWorld() == world && authority(pawn) && same_body(grip, world) &&
            live(handle) && handle->GetOuterPrivate() == pawn && object_field(pawn, STR("PhysicsHandle")) == handle &&
            object_field(handle, STR("GrabbedComponent")) == body && object_field(pawn, STR("HeldObject")) == actor &&
            (grip.corpse || grip.flare || grip.stock_item ||
             (flag(actor, STR("BeingHeld")) == true && object_field(actor, STR("Holding Actor")) == pawn));
    }

    bool host_holds_shared_body(const Grip& grip)
    {
        if (!grip.corpse && !grip.flare && !grip.stock_item) return false;
        auto* local = grip.local_pawn.Get();
        auto* actor = grip.actor.Get();
        auto* body = grip.body.Get();
        return live(local) && live(actor) && live(body) &&
            object_field(local, STR("HeldObject")) == actor &&
            object_field(object_field(local, STR("PhysicsHandle")), STR("GrabbedComponent")) == body;
    }

    bool free_grip(const Grip& grip)
    {
        auto* pawn = grip.pawn.Get();
        auto* actor = grip.actor.Get();
        auto* handle = grip.handle.Get();
        auto* body = grip.body.Get();
        auto* current_holder = object_field(actor, STR("Holding Actor"));
        // A retiring pawn can remain in the prop's stock property after a normal weak lookup drops it.
        // Compare the original weak identity without invoking anything on that pawn.
        const bool another_holder = live(current_holder) && current_holder != grip.pawn.GetEvenIfUnreachable();
        return (!actor || !live(pawn) || object_field(pawn, STR("HeldObject")) != actor) &&
            (!body || !live(handle) || object_field(handle, STR("GrabbedComponent")) != body) &&
            (grip.corpse || grip.flare || grip.stock_item || !live(actor) ||
             another_holder || (!current_holder && flag(actor, STR("BeingHeld")) == false));
    }

    int remaining(const Grip& grip, Clock::time_point now)
    {
        return static_cast<int>(std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(grip.expires - now).count(),
            std::int64_t{0}, std::int64_t{1500}));
    }

    std::optional<Grip>* lease_slot(std::string_view lease)
    {
        auto found = std::ranges::find_if(grips, [&](const auto& value) { return value && value->lease == lease; });
        return found == grips.end() ? nullptr : &*found;
    }

    bool publish_motion(U::UObject* actor)
    {
        engine::Call replicates{actor, STR("/Script/Engine.Actor:SetReplicates"), 1, 1};
        engine::Call moves{actor, STR("/Script/Engine.Actor:SetReplicateMovement"), 1, 1};
        auto* frequency = member<U::FFloatProperty>(actor, STR("NetUpdateFrequency"));
        if (!frequency || !replicates.set_bool(STR("bInReplicates"), 0, true) ||
            !moves.set_bool(STR("bInReplicateMovement"), 0, true)) return false;
        const float rate = frequency->GetPropertyValueInContainer(actor);
        if (!std::isfinite(rate) || rate <= 0) return false;
        if (rate > 15.f) frequency->SetPropertyValueInContainer(actor, 15.f);
        if (flag(actor, STR("bReplicates")) == false) replicates.invoke(actor);
        if (flag(actor, STR("bReplicateMovement")) == false) moves.invoke(actor);
        return flag(actor, STR("bReplicates")) == true && flag(actor, STR("bReplicateMovement")) == true &&
            engine::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
    }

    struct StockGrab
    {
        U::UFunction* action = find<U::UFunction>(
            STR("/Game/Classes/Player/Player_FP.Player_FP_C:Grab_Release_Object"));
        U::FBoolProperty* throwing = engine::field<U::FBoolProperty>(action, STR("Throw"));
        U::FBoolProperty* dropping = engine::field<U::FBoolProperty>(action, STR("Drop"));
        U::FBoolProperty* pickup = engine::field<U::FBoolProperty>(action, STR("PickUp_Items"));

        bool qualified(U::UObject* pawn) const
        {
            const auto parameter = [](U::FBoolProperty* field, int offset) {
                return field && field->GetOffset_Internal() == offset && field->HasAnyPropertyFlags(U::CPF_Parm) &&
                    !field->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
            };
            return live(action) && live(pawn) && action->GetOuterPrivate() == pawn->GetClassPrivate() &&
                action->GetNumParms() == 3 && action->GetParmsSize() >= 3 && action->GetParmsSize() <= 4 &&
                !action->GetReturnProperty() && !action->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) &&
                parameter(throwing, 0) && parameter(dropping, 1) && parameter(pickup, 2);
        }

        void invoke(U::UObject* pawn, Edge edge, bool pickup_item = false) const
        {
            std::array<std::byte, 4> arguments{};
            throwing->SetPropertyValueInContainer(arguments.data(), edge == Edge::throwing);
            dropping->SetPropertyValueInContainer(arguments.data(), edge == Edge::drop);
            pickup->SetPropertyValueInContainer(arguments.data(), edge == Edge::grab && pickup_item);
            pawn->ProcessEvent(action, arguments.data());
        }
    };

    struct StockInvokeGuard
    {
        StockInvokeGuard() { processing_stock = true; }
        ~StockInvokeGuard() { processing_stock = false; }
    };

    bool stock_input(const Grip& grip, Edge edge, double pitch = 0., double yaw = 0., double range = 0.)
    {
        auto* pawn = grip.pawn.Get();
        const StockGrab call;
        if (!call.qualified(pawn)) return false;
        if (edge == Edge::drop)
        {
            try
            {
                const StockInvokeGuard guard;
                call.invoke(pawn, edge);
                return true;
            }
            catch (const std::exception&) { return false; }
        }

        auto* camera = grip.camera.Get();
        if (!exact(camera, camera_type) || camera->GetOuterPrivate() != pawn || object_field(pawn, STR("Camera")) != camera)
            return false;
        auto* target = member<U::FObjectProperty>(pawn, STR("ActorBeingLookedAt"));
        auto* component = member<U::FObjectProperty>(pawn, STR("InteractionTarget_Component"));
        auto* distance = member<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        const bool skeletal = edge == Edge::grab && grip.corpse;
        auto* bone = skeletal ? member<U::FNameProperty>(pawn, STR("Hit Bone Name")) : nullptr;
        auto* point = skeletal ? member<U::FStructProperty>(pawn, STR("WhereI'mLooking")) : nullptr;
        if (edge == Edge::grab && (!target || !component || !distance)) return false;
        if (skeletal && (!bone || !point || point->GetSize() != sizeof(Vector) ||
            point->GetStruct().Get() != find<U::UScriptStruct>(vector_type))) return false;

        melee::StockCameraPose old_camera;
        if (!melee::apply_stock_camera_pose(camera, grip.controller.Get(), melee::StockCameraPose{{pitch, yaw, 0.}, {}},
            old_camera)) return false;
        const auto put = [pawn](U::FObjectProperty* field, U::UObject* value) {
            field->SetObjectPropertyValue(field->ContainerPtrToValuePtr<void>(pawn), value);
        };
        const U::FWeakObjectPtr old_target{edge == Edge::grab ? object_field(pawn, STR("ActorBeingLookedAt")) : nullptr};
        const U::FWeakObjectPtr old_component{edge == Edge::grab ? object_field(pawn, STR("InteractionTarget_Component")) : nullptr};
        const double old_distance = edge == Edge::grab ? distance->GetPropertyValueInContainer(pawn) : 0.;
        const auto old_bone = skeletal ? bone->GetPropertyValue(bone->ContainerPtrToValuePtr<void>(pawn)) : U::FName{};
        Vector old_point{};
        if (edge == Edge::grab)
        {
            put(target, grip.actor.Get());
            put(component, grip.stock_item ? grip.body.Get() : nullptr);
            distance->SetPropertyValueInContainer(pawn, range);
            if (skeletal)
            {
                auto* packed = point->ContainerPtrToValuePtr<void>(pawn);
                std::memcpy(old_point.data(), packed, sizeof(Vector));
                std::memcpy(packed, grip.bone_position.data(), sizeof(Vector));
                bone->SetPropertyValue(bone->ContainerPtrToValuePtr<void>(pawn), grip.bone_name);
            }
        }
        bool invoked{};
        try
        {
            const StockInvokeGuard guard;
            call.invoke(pawn, edge, grip.stock_item);
            invoked = true;
        }
        catch (const std::exception&) {}
        if (edge == Edge::grab && grip.pawn.Get() == pawn)
        {
            put(target, old_target.Get());
            put(component, old_component.Get());
            distance->SetPropertyValueInContainer(pawn, old_distance);
            if (skeletal)
            {
                auto* packed = point->ContainerPtrToValuePtr<void>(pawn);
                std::memcpy(packed, old_point.data(), sizeof(Vector));
                bone->SetPropertyValue(bone->ContainerPtrToValuePtr<void>(pawn), old_bone);
            }
        }
        const bool restored = grip.camera.Get() == camera && melee::restore_stock_camera_pose(camera, old_camera);
        return invoked && restored;
    }

    bool set_handle_target(U::UObject* handle, const carry::Pose& target)
    {
        engine::Call set{handle, STR("/Script/Engine.PhysicsHandleComponent:SetTargetLocationAndRotation"), 2, 2 * sizeof(Vector)};
        if (!set.structure(STR("NewLocation"), 0, sizeof(Vector), vector_type) ||
            !set.structure(STR("NewRotation"), sizeof(Vector), sizeof(Vector), rotator_type)) return false;
        set.copy_at(0, target.location);
        set.copy_at(sizeof(Vector), target.rotation);
        set.invoke(handle);
        return true;
    }

    std::optional<carry::BodyPose> read_body(U::UObject* body)
    {
        const auto location = read_vec(body, component_position, vector_type, 1e7);
        const auto rotation = read_vec(body, component_rotation, rotator_type, 360.);
        const auto velocity = read_vec(body, physics_velocity, vector_type, max_linear + linear_velocity_tolerance, true);
        const auto spin = read_vec(body, physics_spin, vector_type, max_angular + angular_velocity_tolerance, true);
        if (!location || !rotation || !velocity || !spin) return {};
        return carry::BodyPose{*location, *rotation, *velocity, *spin};
    }

    bool angles_near(const Vector& a, const Vector& b)
    {
        for (std::size_t axis = 0; axis < a.size(); ++axis)
            if (std::abs(std::remainder(a[axis] - b[axis], 360.)) > 2.) return false;
        return true;
    }

    struct BodyWriter
    {
        U::UObject* body;
        U::UFunction* move = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation"));
        U::FStructProperty* hit = engine::field<U::FStructProperty>(move, STR("SweepHitResult"));
        silverfish::physics_body::VelocityWriter velocity{body};

        bool qualified()
        {
            auto* scene = find<U::UClass>(STR("/Script/Engine.SceneComponent"));
            const auto structure = [this](const U::TCHAR* name, int offset, const U::TCHAR* type) {
                auto* field = engine::field<U::FStructProperty>(move, name);
                return field && field->GetOffset_Internal() == offset && field->GetSize() == sizeof(Vector) &&
                    field->GetStruct().Get() == find<U::UScriptStruct>(type) &&
                    field->HasAnyPropertyFlags(U::CPF_Parm) && !field->HasAnyPropertyFlags(U::CPF_OutParm);
            };
            const auto boolean = [this](const U::TCHAR* name, int offset) {
                auto* field = engine::field<U::FBoolProperty>(move, name);
                return field && field->GetOffset_Internal() == offset && field->HasAnyPropertyFlags(U::CPF_Parm) &&
                    !field->HasAnyPropertyFlags(U::CPF_OutParm);
            };
            return move && scene && body->IsA(scene) && move->GetOuterPrivate() == scene &&
                move->HasAnyFunctionFlags(U::FUNC_Native) && !move->HasAnyFunctionFlags(U::FUNC_Net) &&
                move->GetNumParms() == 5 && !move->GetReturnProperty() && move->GetParmsSize() == 0x131 &&
                structure(STR("NewLocation"), 0, vector_type) && structure(STR("NewRotation"), 0x18, rotator_type) &&
                hit && hit->GetOffset_Internal() == 0x38 && hit->GetSize() == 0xf8 &&
                hit->GetStruct().Get() == find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) &&
                hit->HasAnyPropertyFlags(U::CPF_OutParm) && boolean(STR("bSweep"), 0x30) && boolean(STR("bTeleport"), 0x130) &&
                velocity.qualified();
        }

        bool apply(const carry::BodyPose& pose)
        {
            alignas(16) std::array<std::byte, 0x140> arguments{};
            hit->InitializeValue_InContainer(arguments.data());
            const auto destroy = [hit = hit](std::byte* bytes) { hit->DestroyValue_InContainer(bytes); };
            const std::unique_ptr<std::byte, decltype(destroy)> cleanup{arguments.data(), destroy};
            std::memcpy(arguments.data(), pose.location.data(), sizeof(Vector));
            std::memcpy(arguments.data() + 0x18, pose.rotation.data(), sizeof(Vector));
            engine::field<U::FBoolProperty>(move, STR("bTeleport"))->SetPropertyValueInContainer(arguments.data(), true);
            const U::FWeakObjectPtr lifetime{body};
            body->ProcessEvent(move, arguments.data());
            if (lifetime.Get() != body || !velocity.apply(pose.velocity, pose.spin)) return false;
            const auto applied = lifetime.Get() == body ? read_body(body) : std::nullopt;
            return applied && distance(applied->location, pose.location) <= 2. &&
                angles_near(applied->rotation, pose.rotation) &&
                distance(applied->velocity, pose.velocity) <= linear_velocity_tolerance &&
                distance(applied->spin, pose.spin) <= angular_velocity_tolerance;
        }
    };

    std::string_view apply_body_pose(const Grip& grip, U::UWorld* world, const carry::BodyPose& pose,
                                     bool correct_drift = false)
    {
        if (!bounded(pose.location, 1e7) || !bounded(pose.rotation, 360.) ||
            !bounded(pose.velocity, max_linear) || !bounded(pose.spin, max_angular)) return "invalid-pose";
        auto* body = grip.body.Get();
        const auto pawn = actor_position(grip.pawn.Get());
        if (!pawn) return "holder-unavailable";
        if (distance(*pawn, pose.location) > carry_reach) return "out-of-reach";
        if (!simulating(body)) return "body-not-simulating";
        const auto prior = read_body(body);
        if (!prior) return "prior-body-unavailable";
        const auto offset = distance(prior->location, pose.location);
        if (offset > handoff_offset) return "too-far-from-host-body";
        if (correct_drift && offset <= 3. && angles_near(prior->rotation, pose.rotation))
        {
            // A steady guest hold can agree in position while the host's handle
            // is still moving the body. Correct the motion without a teleport.
            if (distance(pose.velocity, {}) > linear_velocity_tolerance ||
                distance(pose.spin, {}) > angular_velocity_tolerance ||
                (distance(prior->velocity, pose.velocity) <= linear_velocity_tolerance &&
                 distance(prior->spin, pose.spin) <= angular_velocity_tolerance)) return {};
            silverfish::physics_body::VelocityWriter velocity{body};
            if (!velocity.qualified()) return "velocity-writer-schema";
            return velocity.apply(pose.velocity, pose.spin) ? std::string_view{} : "body-unavailable";
        }
        BodyWriter writer{body};
        if (!writer.qualified()) return "body-writer-schema";
        if (writer.apply(pose)) return {};
        if (held(grip, world)) (void)writer.apply(*prior);
        return "body-readback";
    }

    void attribute_throw(const Grip& grip, U::UWorld* world)
    {
        auto* actor = grip.actor.Get();
        auto* body = grip.body.Get();
        auto* pawn = grip.pawn.Get();
        if (!live(pawn) || !body || rigid_body(actor, world) != body ||
            object_field(pawn, STR("HeldObject")) == actor || flag(actor, STR("BeingHeld")) != false || !simulating(body))
            return;
        auto* instigator = member<U::FObjectProperty>(actor, STR("Instigator"));
        auto* instigator_type = instigator ? instigator->GetPropertyClass().Get() : nullptr;
        if (instigator_type && pawn->IsA(instigator_type))
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(actor), pawn);
        if (flag(actor, STR("IgnorePawn_WhenAsleep")) == true)
        {
            engine::Call read{body, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2};
            engine::Call set{body, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
            auto* response = read.param<U::FByteProperty>(STR("ReturnValue"), 1, 1, true);
            if (!response || !read.param<U::FByteProperty>(STR("Channel"), 0, 1) ||
                !set.param<U::FByteProperty>(STR("Channel"), 0, 1) ||
                !set.param<U::FByteProperty>(STR("NewResponse"), 1, 1)) return;
            read.copy_at(0, std::uint8_t{2}); // ECC_Pawn
            read.invoke(body);
            if (response->GetPropertyValueInContainer(read.data.data()) == 0)
            {
                set.copy_at(0, std::uint8_t{2});
                set.copy_at(1, std::uint8_t{2}); // ECR_Block
                set.invoke(body);
            }
        }
    }

    bool finish_grip(Grip& grip, U::UWorld* world, Edge edge, double pitch = 0., double yaw = 0.)
    {
        const bool released = held(grip, world);
        const bool offering = released && edge == Edge::throwing && grip.stock_item;
        if (offering) silverfish::native_anomaly_fields::watch_ordinary_observer_throw(grip.actor.Get());
        const bool played = !released || stock_input(grip, edge, pitch, yaw);
        const bool attempted = offering && silverfish::native_anomaly_fields::take_ordinary_observer_throw();
        if (!played) return false;
        if (!free_grip(grip)) return false;
        // Preserve the stock Observer's decision when the proxy throw already reached it.
        if (offering && !attempted)
            silverfish::native_anomaly_fields::offer_ordinary_observer(world, grip.pawn.Get(), grip.actor.Get(), pitch, yaw);
        else if (edge == Edge::throwing && !grip.corpse && !grip.stock_item) attribute_throw(grip, world);
        if (auto* actor = grip.actor.Get(); !grip.corpse && same_body(grip, world))
            engine::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
        return true;
    }

    bool release_orphan_prop(U::UObject* actor)
    {
        auto* function = find<U::UFunction>(STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C:PickUp_Object"));
        auto* picked = engine::field<U::FBoolProperty>(function, STR("PickUp"));
        auto* holder = engine::field<U::FObjectProperty>(function, STR("HoldingActor"));
        if (!live(function) || actor->GetFunctionByNameInChain(function->GetFName()) != function ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || function->GetReturnProperty() ||
            function->GetNumParms() != 2 || function->GetParmsSize() != 2 * sizeof(void*) ||
            !picked || picked->GetOffset_Internal() != 0 || !picked->HasAnyPropertyFlags(U::CPF_Parm) ||
            !holder || holder->GetOffset_Internal() != sizeof(void*) || !holder->HasAnyPropertyFlags(U::CPF_Parm) ||
            picked->HasAnyPropertyFlags(U::CPF_OutParm) || holder->HasAnyPropertyFlags(U::CPF_OutParm)) return false;
        alignas(void*) std::array<std::byte, 2 * sizeof(void*)> arguments{};
        picked->SetPropertyValueInContainer(arguments.data(), false);
        holder->SetObjectPropertyValue(holder->ContainerPtrToValuePtr<void>(arguments.data()), nullptr);
        const U::FWeakObjectPtr lifetime{actor};
        try
        {
            const StockInvokeGuard guard;
            actor->ProcessEvent(function, arguments.data());
        }
        catch (const std::exception&) { return false; }
        return lifetime.Get() == actor && flag(actor, STR("BeingHeld")) == false &&
            !object_field(actor, STR("Holding Actor"));
    }

    bool disown_or_drop(Grip& grip, U::UWorld* world)
    {
        if (free_grip(grip)) return true;
        const bool stock_held = held(grip, world);
        if (stock_held && finish_grip(grip, world, Edge::drop)) return true;
        // The engine can destroy the remote pawn between status ticks. Do not
        // touch another holder, even when the same prop still exists in this world.
        auto* actor = grip.actor.Get();
        auto* body = grip.body.Get();
        auto* handle = grip.handle.Get();
        auto* pawn = grip.pawn.Get();
        auto* current_holder = object_field(actor, STR("Holding Actor"));
        if (!same_body(grip, world) || (live(current_holder) && current_holder != grip.pawn.GetEvenIfUnreachable()))
            return false;
        auto* lingering_held_object = member<U::FObjectProperty>(pawn, STR("HeldObject"));
        if (lingering_held_object && object_field(pawn, STR("HeldObject")) == actor)
        {
            // A native disconnect can clear one side of the constraint first.
            // The old pawn can still clear its own exact stock HeldObject.
            if (pawn->GetWorld() != world || !authority(pawn) || !live(handle) || handle->GetOuterPrivate() != pawn ||
                object_field(pawn, STR("PhysicsHandle")) != handle ||
                (live(object_field(handle, STR("GrabbedComponent"))) && object_field(handle, STR("GrabbedComponent")) != body))
                return false;
            if (!stock_held) (void)stock_input(grip, Edge::drop);
            if (free_grip(grip)) return true;
            pawn = grip.pawn.Get();
            if (object_field(pawn, STR("HeldObject")) == actor &&
                (grip.corpse || grip.flare || grip.stock_item || owns_pawn(grip, world))) return false;
        }
        handle = grip.handle.Get();
        if (live(handle) && object_field(handle, STR("GrabbedComponent")) == body &&
            !engine::invoke_empty(handle, STR("/Script/Engine.PhysicsHandleComponent:ReleaseComponent"))) return false;
        if (!same_body(grip, world)) return false;
        current_holder = object_field(actor, STR("Holding Actor"));
        if (live(current_holder) && current_holder != grip.pawn.GetEvenIfUnreachable())
            return free_grip(grip);
        if (!grip.corpse && !grip.flare && !grip.stock_item &&
            (current_holder || flag(actor, STR("BeingHeld")) != false) && !release_orphan_prop(actor))
            return false;
        // Stock Drop may stop latching input as soon as the controller departs.
        // Clear only the old pawn's exact link, after the body's release is verified.
        if (lingering_held_object && grip.pawn.Get() == pawn && object_field(pawn, STR("HeldObject")) == actor)
        {
            if (owns_pawn(grip, world)) return false;
            lingering_held_object->SetObjectPropertyValue(lingering_held_object->ContainerPtrToValuePtr<void>(pawn), nullptr);
        }
        engine::invoke_empty(actor, STR("/Script/Engine.Actor:ForceNetUpdate"));
        return free_grip(grip);
    }

    bool retire_grip(Grip& grip, U::UWorld* world, Clock::time_point now)
    {
        grip.pending.reset();
        grip.expires = now;
        if (now < grip.next_release) return free_grip(grip);
        if (grip.release_attempts < 3) ++grip.release_attempts;
        // A streamed-out body may become available after the initial release attempts.
        grip.next_release = now + (grip.release_attempts < 3 ? 250ms : 1000ms);
        return disown_or_drop(grip, world);
    }
}

namespace silverfish::native_stock_host_guest_prop
{
    Result grab(const Scope& scope, const Grab& request)
    {
        constexpr auto refused = "native_prop_carry_stock_target_unavailable";
        if (!available() || !native_host_resume::ordinary_active() || !token(scope.session) || !token(scope.visit) ||
            !token(scope.lease) || !wire_text(scope.scope, 80) || !wire_text(scope.character, 80) ||
            !serial(request.sequence) || !angle(request.pitch, request.yaw) || !bounded(request.location, 1e7) ||
            !content_paths::item_class(request.item_class, 200) || !live(scope.world) ||
            !exact(scope.pawn, pawn_type) || scope.pawn->GetWorld() != scope.world ||
            flag(scope.pawn, STR("Dead")) != false ||
            !native_guest_regen::qualifies_detached_guest(scope.pawn, scope.detached, scope.canonical) ||
            native_save_scope::selected_id() != scope.scope) return {refused};

        const bool streamed = request.actor.starts_with("stream:");
        const auto path = streamed ? request.actor.substr(7) : request.actor;
        if (request.corpse)
        {
            if (request.runtime || !path.empty() || request.corpse > 65535 || request.bone.empty() || request.bone.size() > 64 ||
                request.bone.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_ .-")
                    != request.bone.npos) return {refused};
        }
        else if (request.runtime)
        {
            if (!path.empty() || !request.bone.empty() || request.runtime > 65535) return {refused};
        }
        else if (!request.bone.empty() || path.size() > 320 || !path.contains(":PersistentLevel.") ||
            !world_path::package(path.substr(0, path.find('.')))) return {refused};
        const auto now = Clock::now();
        if (auto* existing = lease_slot(scope.lease))
        {
            const auto& grip = **existing;
            if (grip.matches(scope) && grip.expires > now && !grip.release_attempts &&
                request.sequence == grip.grab_sequence && request.actor == grip.placement &&
                request.item_class == grip.item_class && request.location == grip.initial_location &&
                request.corpse == grip.corpse && request.bone == grip.bone && request.runtime == grip.runtime &&
                request.pitch == grip.initial_pitch && request.yaw == grip.initial_yaw && held(grip, scope.world))
                return {"stock physics prop action verified", grip.actor_name, request.sequence, remaining(grip, now), true,
                    false, grip.corpse, grip.bone, grip.runtime};
            return {"native_prop_carry_wrong_holder"};
        }
        auto entry = std::ranges::find_if(grips, [](const auto& slot) { return !slot; });
        if (entry == grips.end()) return {"native_prop_carry_guest_hands_busy"};
        for (const auto& grip : grips)
            if (grip && (grip->pawn.Get() == scope.pawn ||
                (request.corpse ? grip->corpse == request.corpse :
                    request.runtime ? grip->runtime == request.runtime : grip->placement == request.actor)))
                return {"native_prop_carry_guest_hands_busy"};

        auto* actor = request.corpse ? silverfish::campaign_npc::resolve_resident_corpse(scope.world, request.corpse)
            : request.runtime ? corpses::resolve_runtime_reference(scope.world, scope.scope, request.runtime)
            : streamed ? silverfish::native_zone::find_streamed_level_actor(scope.world, path)
            : silverfish::native_zone::find_level_actor(scope.world, path);
        const bool runtime_item = !actor && request.runtime && !request.corpse;
        if (runtime_item) actor = corpses::resolve_stock_drop_body(scope.world, scope.scope, request.runtime);
        auto* body = request.corpse ? corpses::corpse_mesh(actor, scope.world)
            : runtime_item ? corpses::carry_item_body(scope.world, actor, true)
            : request.runtime ? corpses::runtime_body(scope.world, actor, true) : rigid_body(actor, scope.world);
        const bool flare = request.runtime && body &&
            silverfish::native_anomaly_fields::ordinary_flare_capsule(scope.world, actor, true) == body;
        const bool stock_item = !request.corpse && (!request.runtime || runtime_item) && body &&
            corpses::carry_item_body(scope.world, actor, true) == body;
        const auto bone = request.corpse ? U::FName{RC::to_generic_string(request.bone).c_str(), U::FNAME_Find} : U::FName{};
        auto* handle = object_field(scope.pawn, STR("PhysicsHandle"));
        auto* camera = object_field(scope.pawn, STR("Camera"));
        const auto root = request.corpse ? corpses::corpse_bone_location(body, bone) : actor_position(actor);
        const auto eye = read_vec(camera, component_position, vector_type, 1e7);
        const auto pawn = actor_position(scope.pawn);
        auto* range_field = member<U::FDoubleProperty>(scope.pawn, STR("InteractionRange"));
        const auto range = range_field ? range_field->GetPropertyValueInContainer(scope.pawn) : 0.;
        if ((request.corpse || flare || stock_item) && (!exact(scope.local_pawn, pawn_type) || scope.local_pawn == scope.pawn ||
            scope.local_pawn->GetWorld() != scope.world || object_field(scope.local_pawn, STR("Save")) != scope.canonical ||
            object_field(scope.local_pawn, STR("HeldObject")) == actor ||
            object_field(object_field(scope.local_pawn, STR("PhysicsHandle")), STR("GrabbedComponent")) == body))
            return {refused};
        if (!body || !actor || RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()) != request.item_class ||
            !exact(camera, camera_type) || camera->GetOuterPrivate() != scope.pawn ||
            !exact(handle, handle_type) || handle->GetOuterPrivate() != scope.pawn ||
            object_field(scope.pawn, STR("HeldObject")) || object_field(handle, STR("GrabbedComponent")) ||
            (stock_item && (flag(actor, STR("bHidden")) != false || !actor->GetActorEnableCollision() ||
                silverfish::native_anomaly_fields::ordinary_observer_holds_item(scope.world, body))) ||
            (!request.corpse && ((!flare && !stock_item && (flag(actor, STR("BeingHeld")) != false ||
                live(object_field(actor, STR("Holding Actor"))))) || !simulating(body))) ||
            !root || !eye || !pawn || distance(*pawn, *eye) > 150. ||
            !std::isfinite(range) || range <= 0. || range > 1000. || distance(*eye, *root) > range + 100. ||
            distance(*eye, request.location) > range + 100.) return {refused};

        const auto full_name = RC::to_utf8_string(actor->GetFullName());
        const auto pawn_name = RC::to_utf8_string(scope.pawn->GetFullName());
        auto area = session_observation::world_package(scope.world);
        if (!wire_text(full_name, 420) || !wire_text(pawn_name, 420) || !wire_text(area, 256)) return {refused};
        auto* controller = object_field(scope.pawn, STR("Controller"));
        Grip grip{scope.world, scope.pawn, scope.detached, scope.canonical, controller,
            object_field(controller, STR("Player")), object_field(scope.world, STR("NetDriver")), actor, body, handle, camera, actor->GetLevel(),
            std::string{scope.session}, std::string{scope.visit}, std::string{scope.scope}, std::string{scope.character},
            std::string{scope.lease}, std::move(area), pawn_name, full_name, std::string{request.actor}, std::string{request.item_class}};
        grip.grab_sequence = request.sequence;
        grip.corpse = request.corpse;
        grip.runtime = request.runtime;
        grip.flare = flare;
        grip.stock_item = stock_item;
        grip.bone = request.bone;
        grip.bone_name = bone;
        grip.local_pawn = scope.local_pawn;
        if (request.corpse) grip.bone_position = *root;
        grip.initial_location = request.location;
        grip.initial_pitch = request.pitch;
        grip.initial_yaw = request.yaw;
        grip.expires = now + prop_lifetime;
        // The guest has already gone through its stock focus. Qualify the same
        // authored root on the host and let stock open its remote physics handle.
        const double focus_distance = std::clamp(distance(*eye, request.location), range * 0.001, std::nextafter(range, 0.));
        if (!stock_input(grip, Edge::grab, request.pitch, request.yaw, focus_distance) || !held(grip, scope.world) ||
            (!grip.corpse && !publish_motion(actor)))
        {
            if (!disown_or_drop(grip, scope.world))
            {
                grip.expires = now;
                entry->emplace(std::move(grip));
            }
            return {"native_prop_carry_stock_grab_unverified"};
        }
        entry->emplace(std::move(grip));
        return {"stock physics prop action verified", full_name, request.sequence, 1500, true, false,
            request.corpse, std::string{request.bone}, request.runtime};
    }

    Result release(const Scope& scope, const Release& request)
    {
        if (!available() || !serial(request.sequence) || !angle(request.pitch, request.yaw))
            return {"native_prop_carry_invalid_action"};
        auto* entry = lease_slot(scope.lease);
        if (!entry || !(**entry).matches(scope) || request.sequence <= (**entry).grab_sequence ||
            !owns_pawn(**entry, scope.world)) return {"native_prop_carry_wrong_holder"};
        auto& grip = **entry;
        const auto now = Clock::now();
        if (grip.expires <= now || grip.release_attempts || !held(grip, scope.world))
            return {"native_prop_carry_wrong_holder"};
        const bool handoff_requested = !grip.corpse && request.solved.has_value();
        const auto handoff_failure = handoff_requested ? apply_body_pose(grip, scope.world, *request.solved) : std::string_view{};
        if (!finish_grip(grip, scope.world, request.throwing ? Edge::throwing : Edge::drop, request.pitch, request.yaw))
        {
            grip.expires = now;
            grip.pending.reset();
            return {"native_prop_carry_stock_release_unverified"};
        }
        const Result result{"stock physics prop action verified", grip.actor_name, request.sequence, 0, true,
            handoff_requested && handoff_failure.empty(), grip.corpse, grip.bone, grip.runtime, handoff_failure};
        entry->reset();
        return result;
    }

    bool queue_pose(std::string_view lease, const Pose& pose)
    {
        if (!available() || !token(lease) || !serial(pose.sequence) ||
            !bounded(pose.location, 1e7) || !bounded(pose.rotation, 360.)) return false;
        auto* entry = lease_slot(lease);
        if (!entry) return false;
        auto& grip = **entry;
        const auto now = Clock::now();
        auto* world = U::Cast<U::UWorld>(grip.world.Get());
        const auto pawn = actor_position(grip.pawn.Get());
        if (!pawn || !world || grip.release_attempts || grip.expires <= now || pose.sequence <= grip.received_pose ||
            host_holds_shared_body(grip) ||
            distance(*pawn, pose.location) > carry_reach || !owns_pawn(grip, world) || !held(grip, world) ||
            flag(grip.pawn.Get(), STR("Dead")) != false) return false;
        grip.received_pose = pose.sequence;
        grip.pending = pose;
        grip.expires = now + prop_lifetime;
        return true;
    }

    void tick(U::UWorld* current_world)
    {
        if (!available()) return;
        const auto now = Clock::now();
        for (auto& entry : grips)
        {
            if (!entry) continue;
            auto& grip = *entry;
            if (!live(current_world) || grip.world.Get() != current_world)
            {
                entry.reset();
                continue;
            }
            if (grip.expires <= now || !owns_pawn(grip, current_world) || host_holds_shared_body(grip) ||
                flag(grip.pawn.Get(), STR("Dead")) != false || !held(grip, current_world))
            {
                if (retire_grip(grip, current_world, now)) entry.reset();
                continue;
            }
            if (!grip.pending || now < grip.next_pose) continue;
            const auto pose = std::exchange(grip.pending, {});
            grip.next_pose = now + pose_interval;
            if (!set_handle_target(grip.handle.Get(), *pose))
                grip.expires = now;
            else if (pose->solved && !grip.corpse && !grip.flare && !grip.stock_item)
                (void)apply_body_pose(grip, current_world, *pose->solved, true);
        }
    }

    bool ordinary_guest_holds_item(U::UWorld* world, U::UObject* actor, U::UObject* canonical)
    {
        return available() && live(world) && std::ranges::any_of(grips, [&](const auto& grip) {
            return grip && grip->stock_item && grip->world.Get() == world && grip->actor.Get() == actor &&
                grip->canonical.Get() == canonical && held(*grip, world);
        });
    }

    std::string held_rows(U::UWorld* current_world)
    {
        if (!available() || !live(current_world)) return {};
        const auto now = Clock::now();
        std::string result;
        for (const auto& entry : grips)
        {
            if (!entry || !owns_pawn(*entry, current_world) || !held(*entry, current_world)) continue;
            const int milliseconds = remaining(*entry, now);
            if (milliseconds && !entry->release_attempts && flag(entry->pawn.Get(), STR("Dead")) == false)
                result += std::format("native-prop-carry-held\t{}\t{}\t{}\t{}\t{}\t{}\n",
                    entry->area, entry->lease, entry->grab_sequence, entry->pawn_name, entry->actor_name, milliseconds);
        }
        return result;
    }

    void clear()
    {
        if (!available()) return;
        const auto now = Clock::now();
        for (auto& entry : grips)
        {
            if (!entry) continue;
            auto* world = U::Cast<U::UWorld>(entry->world.Get());
            if (!live(world) || retire_grip(*entry, world, now)) entry.reset();
        }
    }
}
