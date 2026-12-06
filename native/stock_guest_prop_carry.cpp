#include "stock_guest_prop_carry.hpp"

#include "anomaly_fields.hpp"
#include "content_paths.hpp"
#include "campaign_npc.hpp"
#include "guest_join.hpp"
#include "session_observation.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <numbers>
#include <utility>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    namespace engine = silverfish::weather_reflection;
    namespace guest = silverfish::native_guest_join;
    namespace corpses = silverfish::native_stock_prop_motion;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Axes = std::array<double, 3>;
    using engine::exact;
    using engine::field;
    using engine::find;
    using engine::flag;
    using engine::live;
    using engine::member;
    using engine::object_field;

    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto prop_type = STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C");
    constexpr auto core_type = STR("/Game/Classes/Actors/MindCore_BP.MindCore_BP_C");
    constexpr auto grab_function = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Grab_Release_Object");
    constexpr auto handle_type = STR("/Script/Engine.PhysicsHandleComponent");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto sample_interval = std::chrono::milliseconds{50};
    constexpr std::size_t edge_limit = 12;
    constexpr std::uint64_t sequence_limit = (std::uint64_t{1} << 53) - 1;

    struct Scope
    {
        U::FWeakObjectPtr world, driver, connection, controller, pawn, save;
        std::string session, visit, map, save_scope, pawn_name;
    };

    struct Pose { Axes position, rotation; };
    struct ReleasePose { Pose pose; Axes velocity, spin; };

    struct Grip
    {
        U::FWeakObjectPtr actor, root, handle;
        std::string name, placement, class_path, bone;
        unsigned corpse{}, runtime{};
        std::uint64_t sequence{};
        std::optional<Pose> sample;
        std::optional<ReleasePose> solved;
        Clock::time_point next_sample{};
        bool unread{}, flare{}, stock_item{};
    };

    enum class CallSite { event, internal, script };

    struct StockCall
    {
        CallSite site;
        U::FFrame* frame;
        unsigned nested{};
        bool throwing{};
        std::optional<ReleasePose> release;
    };

    std::optional<Scope> scope;
    std::optional<Grip> grip;
    struct DeferredRuntimeGrab
    {
        U::FWeakObjectPtr actor;
        Clock::time_point retry, expires;
    };
    std::optional<DeferredRuntimeGrab> delayed_grab;
    std::optional<StockCall> input;
    std::deque<std::string> edges;
    std::uint64_t sequence{};
    U::UFunction* grab{};
    U::FBoolProperty* throw_input{};
    U::FBoolProperty* drop_input{};
    U::FName grab_name{};
    std::array<Hook::GlobalCallbackId, 6> callbacks{};
    void (*release_filter)(){};
    bool installed{}, reconciling{};

    bool bounded(const Axes& values, double limit)
    {
        return std::ranges::all_of(values, [limit](double value) { return std::isfinite(value) && std::abs(value) <= limit; });
    }

    bool plain_field(std::string_view value, std::size_t limit)
    {
        return !value.empty() && value.size() <= limit && std::ranges::all_of(value, [](unsigned char c) { return c >= 32 && c < 127; });
    }

    bool same_visit(U::UWorld* world)
    {
        return U::IsInGameThreadRaw() && scope && scope->world.Get() == world &&
            guest::ordinary_visit_matches(world, scope->session, scope->visit, scope->map, scope->save_scope);
    }

    bool current_pawn(U::UObject* pawn)
    {
        if (!scope || !live(pawn) || scope->pawn.Get() != pawn) return false;
        auto* world = U::Cast<U::UWorld>(scope->world.Get());
        auto* controller = scope->controller.Get();
        auto* driver = scope->driver.Get();
        auto* connection = scope->connection.Get();
        auto* save = scope->save.Get();
        return same_visit(world) && live(controller) && live(driver) && live(connection) && live(save) &&
            object_field(world, STR("NetDriver")) == driver && object_field(driver, STR("ServerConnection")) == connection &&
            object_field(controller, STR("Pawn")) == pawn && object_field(pawn, STR("Controller")) == controller &&
            object_field(pawn, STR("Save")) == save;
    }

    bool ready_pawn(U::UObject* pawn)
    {
        return current_pawn(pawn) && flag(pawn, STR("Dead")) == false &&
            flag(scope->controller.Get(), STR("Loading")) == false;
    }

    std::optional<int> role(U::UObject* actor)
    {
        auto* property = member<U::FByteProperty>(actor, STR("Role"));
        return property ? std::optional<int>{property->GetPropertyValueInContainer(actor)} : std::nullopt;
    }

    U::UObject* rigid_root(U::UObject* actor, U::UWorld* world)
    {
        if (auto* box = corpses::carry_item_body(world, actor, false)) return box;
        if (live(actor) && !actor->HasAnyFlags(U::RF_WasLoaded)) return corpses::runtime_body(world, actor, false);
        if (!live(actor) || flag(actor, STR("bNetLoadOnClient")) != true ||
            flag(actor, STR("bActorIsBeingDestroyed")) != false) return nullptr;
        const auto current_role = role(actor);
        // The stock level instance can exist locally before the host starts replicating it.
        if (current_role != 0 && current_role != 1 && current_role != 3) return nullptr;
        auto* prop = find<U::UClass>(prop_type);
        auto* core = find<U::UClass>(core_type);
        auto* mesh = find<U::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        if (!prop || !actor->IsA(prop) || (core && actor->IsA(core)) || !mesh ||
            !silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(actor), world)) return nullptr;
        auto* root = object_field(actor, STR("RootComponent"));
        return live(root) && root->IsA(mesh) && root->GetOuterPrivate() == actor &&
            object_field(actor, STR("PropMesh")) == root ? root : nullptr;
    }

    std::optional<std::string> placement_path(U::AActor* actor, U::UWorld* world)
    {
        auto path = RC::to_utf8_string(actor->GetPathName());
        constexpr std::string_view marker = ":PersistentLevel.";
        const auto separator = path.find(marker);
        if (path.size() > 320 || separator == path.npos) return {};
        const std::string_view view{path};
        const auto level = view.substr(0, separator);
        const auto dot = level.find('.');
        const auto instance = view.substr(separator + marker.size());
        const auto word = [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        };
        if (dot == level.npos || instance.empty() || instance.size() > 100 ||
            !std::ranges::all_of(instance, word)) return {};
        const auto package = level.substr(0, dot);
        const auto export_name = level.substr(dot + 1);
        const auto asset_name = package.substr(package.rfind('/') + 1);
        if (!silverfish::world_path::package(package) || export_name.empty() ||
            !std::ranges::all_of(export_name, word)) return {};
        const bool streamed = actor->GetLevel() != object_field(world, STR("PersistentLevel"));
        if (streamed) return package != scope->map ? std::optional{"stream:" + path} : std::nullopt;
        return package == scope->map && export_name == asset_name ?
            std::optional{std::move(path)} : std::nullopt;
    }

    bool body_held(const Grip& current, U::UObject* pawn)
    {
        auto* actor = current.actor.Get();
        auto* root = current.root.Get();
        auto* handle = current.handle.Get();
        if (!live(actor) || !live(root) || !live(handle) || handle->GetOuterPrivate() != pawn ||
            object_field(pawn, STR("HeldObject")) != actor || object_field(pawn, STR("PhysicsHandle")) != handle ||
            object_field(handle, STR("GrabbedComponent")) != root || root->GetOuterPrivate() != actor) return false;
        if (current.corpse)
            return object_field(actor, STR("Mesh")) == root && flag(actor, STR("Alive")) == false;
        if (current.flare)
            return silverfish::native_anomaly_fields::ordinary_flare_capsule(actor->GetWorld(), actor, false) == root;
        if (current.stock_item) return corpses::carry_item_body(actor->GetWorld(), actor, false) == root;
        return object_field(actor, STR("PropMesh")) == root && object_field(actor, STR("RootComponent")) == root;
    }

    bool simulating(U::UObject* root)
    {
        constexpr auto offset = sizeof(U::FName);
        engine::Call call{root, STR("/Script/Engine.SceneComponent:IsSimulatingPhysics"), 2, offset + 1};
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), offset, 1, true);
        if (!result || !call.param<U::FNameProperty>(STR("BoneName"), 0, offset)) return false;
        call.copy_at(0, U::FName{STR("None"), U::FNAME_Find});
        call.invoke(root);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    std::optional<Axes> read_axes(U::UObject* object, const U::TCHAR* method, const U::TCHAR* type,
                                  double limit, bool bone = false)
    {
        const std::size_t offset = bone ? sizeof(U::FName) : 0;
        engine::Call call{object, method, bone ? 2 : 1, offset + sizeof(Axes)};
        auto* result_schema = call.param<U::FStructProperty>(STR("ReturnValue"), offset, sizeof(Axes), true);
        if (!result_schema || result_schema->GetStruct().Get() != find<U::UScriptStruct>(type)) return {};
        if (bone)
        {
            if (!call.param<U::FNameProperty>(STR("BoneName"), 0, offset)) return {};
            call.copy_at(0, U::FName{STR("None"), U::FNAME_Find});
        }
        call.invoke(object);
        Axes result;
        std::memcpy(result.data(), call.data.data() + offset, sizeof(result));
        return bounded(result, limit) ? std::optional{result} : std::nullopt;
    }

    std::optional<std::array<double, 2>> aim(U::UObject* pawn)
    {
        auto* camera = object_field(pawn, STR("Camera"));
        if (!live(camera) || camera->GetOuterPrivate() != pawn) return {};
        const auto direction = read_axes(camera, STR("/Script/Engine.SceneComponent:GetForwardVector"), vector_type, 1.01);
        if (!direction) return {};
        const auto [x, y, z] = *direction;
        constexpr double degrees = 180.0 / std::numbers::pi;
        if (std::abs(std::hypot(x, y, z) - 1.0) > .01) return {};
        return std::array{std::clamp(degrees * std::atan2(z, std::hypot(x, y)), -89.9, 89.9),
            std::clamp(degrees * std::atan2(y, x), -180.0, 180.0)};
    }

    std::optional<ReleasePose> capture_release(U::UObject* root)
    {
        const auto location = read_axes(root, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), vector_type, 1e7);
        const auto rotation = read_axes(root, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), rotator_type, 360);
        const auto movement = read_axes(root, STR("/Script/Engine.PrimitiveComponent:GetPhysicsLinearVelocity"), vector_type, 6000, true);
        const auto spin = read_axes(root, STR("/Script/Engine.PrimitiveComponent:GetPhysicsAngularVelocityInDegrees"), vector_type, 7200, true);
        if (!location || !rotation || !movement || !spin) return {};
        return ReleasePose{{*location, *rotation}, *movement, *spin};
    }

    std::optional<Pose> capture_target(U::UObject* handle)
    {
        engine::Call call{handle, STR("/Script/Engine.PhysicsHandleComponent:GetTargetLocationAndRotation"), 2, sizeof(Pose)};
        auto* location = call.structure(STR("TargetLocation"), 0, sizeof(Axes), vector_type);
        auto* rotation = call.structure(STR("TargetRotation"), sizeof(Axes), sizeof(Axes), rotator_type);
        if (!location || !rotation || !location->HasAnyPropertyFlags(U::CPF_OutParm) ||
            !rotation->HasAnyPropertyFlags(U::CPF_OutParm)) return {};
        call.invoke(handle);
        Pose result;
        std::memcpy(&result, call.data.data(), sizeof(result));
        return bounded(result.position, 1e7) && bounded(result.rotation, 360) ? std::optional{result} : std::nullopt;
    }

    std::string pose_columns(const Pose& pose)
    {
        const auto [x, y, z] = pose.position;
        const auto [pitch, yaw, roll] = pose.rotation;
        return std::format("{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}", x, y, z, pitch, yaw, roll);
    }

    std::string body_columns(const ReleasePose& body)
    {
        const auto [dx, dy, dz] = body.velocity;
        const auto [rx, ry, rz] = body.spin;
        return pose_columns(body.pose) +
            std::format("\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}", dx, dy, dz, rx, ry, rz);
    }

    std::uint64_t emit(U::UObject* pawn, std::string_view action, const Grip& current,
                      const Axes& position, const std::optional<ReleasePose>& released = {})
    {
        const auto angles = aim(pawn);
        if (!angles || !bounded(position, 1e7) || edges.size() >= edge_limit || sequence >= sequence_limit) return 0;
        const auto [pitch, yaw] = *angles;
        const auto [x, y, z] = position;
        const auto id = sequence + 1;
        auto row = std::format("native-prop-carry-input\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            scope->map, id, scope->pawn_name, action, current.class_path, x, y, z, pitch, yaw);
        if (action == "grab")
        {
            if (current.corpse) row.append(std::format("\t{}\t{}", current.corpse, current.bone));
            else if (current.runtime) row.append(std::format("\truntime:{}", current.runtime));
            else row.append("\t").append(current.placement);
        }
        if (released) row.append("\t").append(body_columns(*released));
        edges.emplace_back(std::move(row));
        sequence = id;
        return id;
    }

    Axes position(U::UObject* object)
    {
        auto at = static_cast<U::AActor*>(object)->K2_GetActorLocation();
        return {at.GetX(), at.GetY(), at.GetZ()};
    }

    void forget_grip()
    {
        if (grip && release_filter) release_filter();
        grip.reset();
    }

    void finish_grip(U::UObject* pawn, bool throwing, const std::optional<ReleasePose>& released)
    {
        const auto old = std::move(*grip);
        forget_grip();
        emit(pawn, throwing ? "throw" : "drop", old, position(pawn), released);
    }

    void capture_grab(U::UObject* pawn, bool allow_retry = true)
    {
        // Reserve the other reliable slot for this grab's release.
        if (grip || edges.size() + 2 > edge_limit || sequence + 1 >= sequence_limit) return;
        auto* world = U::Cast<U::UWorld>(scope->world.Get());
        auto* actor = object_field(pawn, STR("HeldObject"));
        auto* root = rigid_root(actor, world);
        const auto corpse = root ? 0u : silverfish::campaign_npc::resident_corpse_number(world, actor);
        if (corpse) root = corpses::corpse_mesh(actor, world);
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        if (!root || !exact(handle, handle_type) || handle->GetOuterPrivate() != pawn ||
            object_field(handle, STR("GrabbedComponent")) != root) return;

        Grip candidate{actor, root, handle, RC::to_utf8_string(actor->GetFullName()), {},
            RC::to_utf8_string(actor->GetClassPrivate()->GetPathName())};
        if (!plain_field(candidate.name, 512) ||
            !silverfish::content_paths::item_class(std::string_view{candidate.class_path}, 200)) return;
        auto observed = position(actor);
        if (corpse)
        {
            auto* field = member<U::FNameProperty>(pawn, STR("Hit Bone Name"));
            const auto bone = field ? field->GetPropertyValue(field->ContainerPtrToValuePtr<void>(pawn)) : U::FName{};
            const auto location = corpses::corpse_bone_location(root, bone);
            if (!location) return;
            candidate.bone = RC::to_utf8_string(bone.ToString());
            if (candidate.bone.empty() || candidate.bone.size() > 64 ||
                candidate.bone.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_ .-")
                    != std::string::npos) return;
            candidate.corpse = corpse;
            observed = *location;
        }
        else
        {
            candidate.flare = silverfish::native_anomaly_fields::ordinary_flare_capsule(world, actor, false) == root;
            candidate.stock_item = corpses::carry_item_body(world, actor, false) == root;
            if ((!candidate.flare && !candidate.stock_item && (flag(actor, STR("BeingHeld")) != true ||
                object_field(actor, STR("Holding Actor")) != pawn)) || !simulating(root)) return;
            if (actor->HasAnyFlags(U::RF_WasLoaded))
            {
                auto path = placement_path(static_cast<U::AActor*>(actor), world);
                if (!path) return;
                candidate.placement = std::move(*path);
            }
            else
            {
                auto* connection = scope->connection.Get();
                candidate.runtime = candidate.stock_item ? corpses::guest_stock_drop_reference(world, connection, actor)
                                                         : corpses::guest_runtime_reference(world, connection, actor);
                if (!candidate.runtime)
                {
                    if (allow_retry)
                    {
                        const auto now = Clock::now();
                        // The owner's actor channel can arrive before its reference marker.
                        delayed_grab = DeferredRuntimeGrab{actor, now + sample_interval,
                            now + std::chrono::milliseconds{650}};
                    }
                    return;
                }
            }
        }
        candidate.sequence = emit(pawn, "grab", candidate, observed);
        if (candidate.sequence)
        {
            delayed_grab.reset();
            grip.emplace(std::move(candidate));
        }
    }

    void sample_grip(U::UObject* pawn)
    {
        const auto now = Clock::now();
        if (!grip || now < grip->next_sample || !body_held(*grip, pawn)) return;
        grip->next_sample = now + sample_interval;
        const auto sample = capture_target(grip->handle.Get());
        if (!sample) return;
        grip->sample = sample;
        grip->solved = (!grip->corpse && !grip->flare && !grip->stock_item)
            ? capture_release(grip->root.Get()) : std::nullopt;
        grip->unread = true;
    }

    bool bind_method(U::UFunction* function)
    {
        if (!function || function != find<U::UFunction>(grab_function) ||
            function->GetOuterPrivate() != find<U::UClass>(pawn_type) ||
            function->GetNumParms() != 3 || function->GetParmsSize() < 3 || function->GetParmsSize() > 4 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return false;
        const auto parameter = [&](const U::TCHAR* name, int offset) -> U::FBoolProperty* {
            auto* property = field<U::FBoolProperty>(function, name);
            return property && property->GetOffset_Internal() == offset && property->GetSize() == 1 &&
                property->HasAnyPropertyFlags(U::CPF_Parm) && !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm)
                ? property : nullptr;
        };
        auto* throw_value = parameter(STR("Throw"), 0);
        auto* drop_value = parameter(STR("Drop"), 1);
        if (!throw_value || !drop_value || !parameter(STR("PickUp_Items"), 2)) return false;
        grab = function;
        throw_input = throw_value;
        drop_input = drop_value;
        return true;
    }

    bool stock_receiver(U::UObject* pawn, U::UFunction* function)
    {
        return function && function->GetFName() == grab_name && U::IsInGameThreadRaw() &&
            scope && pawn == scope->pawn.Get() && !reconciling;
    }

    void before(Iteration& call, U::UObject* pawn, U::UFunction* function, const void* args, CallSite site, U::FFrame* frame)
    {
        if (!stock_receiver(pawn, function)) return;
        if (input)
        {
            if (input->site == site && input->frame == frame) ++input->nested;
            return;
        }
        if (!args || call.OriginalFunctionCallPrevented() || !ready_pawn(pawn) ||
            (grab != function && !bind_method(function))) return;
        try
        {
            StockCall started{site, frame, 0, throw_input->GetPropertyValueInContainer(args)};
            if (grip && !grip->corpse && body_held(*grip, pawn) && simulating(grip->root.Get()))
                started.release = capture_release(grip->root.Get());
            input.emplace(std::move(started));
        }
        catch (const std::exception&) { input.reset(); }
    }

    void after(Iteration& call, U::UObject* pawn, U::UFunction* function, CallSite site, U::FFrame* frame)
    {
        if (!stock_receiver(pawn, function) || !input || function != grab || input->site != site || input->frame != frame) return;
        if (input->nested)
        {
            --input->nested;
            return;
        }
        const auto completed = std::exchange(input, std::nullopt);
        if (call.OriginalFunctionCallPrevented() || !ready_pawn(pawn)) return;
        try
        {
            if (grip && !body_held(*grip, pawn)) finish_grip(pawn, completed->throwing, completed->release);
            capture_grab(pawn);
            sample_grip(pawn);
        }
        catch (const std::exception&) { forget_grip(); }
    }
}

namespace silverfish::native_stock_guest_prop_carry
{
    void install_hooks(void (*retire_filter)())
    {
        if (installed) return;
        release_filter = retire_filter;
        grab_name = U::FName{STR("Grab_Release_Object"), U::FNAME_Add};
        constexpr auto owner = STR("SilverfishStockGuestPropCarry");
        const auto begin_script = [](Iteration& call, U::UObject* object, U::FFrame& frame, CallSite site) {
            if (U::IsInGameThreadRaw() && scope && object == scope->pawn.Get() && frame.Object() == object)
                before(call, object, frame.Node(), frame.Locals(), site, &frame);
        };
        const auto end_script = [](Iteration& call, U::UObject* object, U::FFrame& frame, CallSite site) {
            if (U::IsInGameThreadRaw() && input) after(call, object, frame.Node(), site, &frame);
        };
        callbacks = {
            Hook::RegisterProcessEventPreCallback([](Iteration& call, U::UObject* object, U::UFunction* function, void* args) {
                before(call, object, function, args, CallSite::event, nullptr);
            }, {false, false, owner, STR("Observe guest stock carry input")}),
            Hook::RegisterProcessEventPostCallback([](Iteration& call, U::UObject* object, U::UFunction* function, void*) {
                after(call, object, function, CallSite::event, nullptr);
            }, {false, false, owner, STR("Verify completed guest stock carry")}),
            Hook::RegisterProcessInternalPreCallback([begin_script](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
                begin_script(call, object, frame, CallSite::internal);
            }, {false, false, owner, STR("Observe guest reflected carry input")}),
            Hook::RegisterProcessInternalPostCallback([end_script](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
                end_script(call, object, frame, CallSite::internal);
            }, {false, false, owner, STR("Verify guest reflected carry result")}),
            Hook::RegisterProcessLocalScriptFunctionPreCallback([begin_script](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
                begin_script(call, object, frame, CallSite::script);
            }, {false, false, owner, STR("Observe guest Blueprint carry input")}),
            Hook::RegisterProcessLocalScriptFunctionPostCallback([end_script](Iteration& call, U::UObject* object, U::FFrame& frame, void*) {
                end_script(call, object, frame, CallSite::script);
            }, {false, false, owner, STR("Verify guest Blueprint carry result")})
        };
        installed = std::ranges::all_of(callbacks, [](auto id) { return id != Hook::ERROR_ID; });
        if (!installed) uninstall_hooks();
    }

    void uninstall_hooks()
    {
        clear_ordinary();
        installed = false;
        release_filter = nullptr;
        grab = nullptr;
        throw_input = drop_input = nullptr;
        for (auto& callback : callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    bool available() { return installed; }

    void observe_ordinary(const session_observation::Snapshot& snapshot)
    {
        if (!U::IsInGameThreadRaw()) return;
        const auto visit = installed ? guest::ordinary_visit(snapshot) : std::nullopt;
        if (!visit || !snapshot.server_connection || !plain_field(visit->map, 320) ||
            !plain_field(snapshot.pawns.front().name, 320))
        {
            clear_ordinary();
            return;
        }

        const auto& local = snapshot.pawns.front();
        if (!same_visit(snapshot.world) || scope->driver.Get() != snapshot.driver ||
            scope->connection.Get() != snapshot.server_connection || scope->controller.Get() != snapshot.controller ||
            scope->pawn.Get() != local.actor || scope->save.Get() != visit->save || scope->pawn_name != local.name)
        {
            clear_ordinary();
            scope.emplace(Scope{snapshot.world, snapshot.driver, snapshot.server_connection, snapshot.controller,
                local.actor, visit->save, std::string{visit->session}, std::string{visit->visit}, std::string{visit->map},
                std::string{visit->scope}, local.name});
        }
        if ((!grip && !delayed_grab) || input) return;
        auto* pawn = scope->pawn.Get();
        if (!current_pawn(pawn))
        {
            clear_ordinary();
            return;
        }
        if (delayed_grab)
        {
            const auto now = Clock::now();
            if (!ready_pawn(pawn) || !delayed_grab->actor.Get() || now >= delayed_grab->expires ||
                object_field(pawn, STR("HeldObject")) != delayed_grab->actor.Get())
                delayed_grab.reset();
            else if (now >= delayed_grab->retry)
            {
                delayed_grab->retry = now + sample_interval;
                capture_grab(pawn, false);
            }
        }
        if (!grip) return;
        if (!body_held(*grip, pawn)) finish_grip(pawn, false, {});
        else if (flag(pawn, STR("Dead")) == false) sample_grip(pawn);
    }

    void clear_ordinary()
    {
        if (!U::IsInGameThreadRaw()) return;
        forget_grip();
        delayed_grab.reset();
        scope.reset();
        input.reset();
        edges.clear();
    }

    std::string peek_edge(U::UWorld* world)
    {
        if (!same_visit(world) || edges.empty()) return {};
        return edges.front();
    }

    void consume_edge(U::UWorld* world)
    {
        if (same_visit(world) && !edges.empty()) edges.pop_front();
    }

    std::string rows(U::UWorld* world)
    {
        if (!same_visit(world) || !grip || !grip->sample || !body_held(*grip, scope->pawn.Get())) return {};
        if (grip->corpse)
            return std::format("native-prop-carry-target\t{}\t{}\t{}\n", scope->map, grip->sequence, pose_columns(*grip->sample));
        const bool streamed = grip->runtime ? static_cast<U::AActor*>(grip->actor.Get())->GetLevel() !=
            object_field(world, STR("PersistentLevel")) : grip->placement.starts_with("stream:");
        if (grip->runtime)
            return std::format("native-prop-carry-target\t{}\t{}\t{}\t{}{}\truntime:{}\n", scope->map, grip->sequence,
                pose_columns(*grip->sample), streamed ? "stream:" : "", grip->name, grip->runtime);
        return std::format("native-prop-carry-target\t{}\t{}\t{}\t{}{}\n", scope->map, grip->sequence,
            pose_columns(*grip->sample), streamed ? "stream:" : "", grip->name);
    }

    std::string take_pose(U::UWorld* world)
    {
        if (!same_visit(world) || !grip || !grip->unread || !grip->sample || !body_held(*grip, scope->pawn.Get())) return {};
        grip->unread = false;
        auto row = std::format("{}\t{}\t{}", scope->pawn_name, grip->sequence, pose_columns(*grip->sample));
        if (grip->solved) row.append("\t").append(body_columns(*grip->solved));
        return row;
    }

    std::optional<FilterTarget> filter_target(U::UWorld* world, std::uint64_t sequence, std::string_view actor_name)
    {
        if (!same_visit(world) || !grip || !sequence || grip->sequence != sequence || grip->name != actor_name) return {};
        auto* pawn = scope->pawn.Get();
        auto* actor = grip->actor.Get();
        auto* root = grip->root.Get();
        if (!ready_pawn(pawn) || !body_held(*grip, pawn) || role(actor) != 1 ||
            flag(actor, STR("bReplicateMovement")) != true || rigid_root(actor, world) != root) return {};
        return FilterTarget{pawn, actor, root};
    }

    bool refuse_ordinary(U::UWorld* world, std::uint64_t sequence)
    {
        if (!sequence || !same_visit(world)) return false;
        if (!grip || grip->sequence != sequence) return true;
        auto* pawn = scope->pawn.Get();
        if (!current_pawn(pawn)) return false;
        if (!body_held(*grip, pawn))
        {
            forget_grip();
            return true;
        }

        auto* actor = grip->actor.Get();
        auto* root = grip->root.Get();
        auto* handle = grip->handle.Get();
        auto* function = find<U::UFunction>(grab_function);
        if (!bind_method(function)) return false;
        std::array<std::byte, 4> args{};
        drop_input->SetPropertyValueInContainer(args.data(), true);
        forget_grip();
        struct Reconciling
        {
            Reconciling() { reconciling = true; }
            ~Reconciling() { reconciling = false; }
        } guard;
        pawn->ProcessEvent(function, args.data());
        return object_field(pawn, STR("HeldObject")) != actor && object_field(handle, STR("GrabbedComponent")) != root;
    }
}
