#include "stock_door.hpp"
#include "loaded_object.hpp"
#include "shared_loot.hpp"
#include "interaction_input.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <ranges>
#include <utility>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UFunctionStructs.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Door = silverfish::native_stock_door;
    namespace reflected = silverfish::weather_reflection;
    using Vector = std::array<double, 3>;
    using Clock = std::chrono::steady_clock;

    constexpr auto base_path = STR("/Game/Assets/StaticMeshes/Doors/BasicDoor_Master.BasicDoor_Master_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto scene_path = STR("/Script/Engine.SceneComponent");
    constexpr auto vector_path = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_path = STR("/Script/CoreUObject.Rotator");
    constexpr auto pivot_epsilon = .05;
    constexpr auto motion_limit = std::chrono::seconds{2};
    constexpr std::string_view streamed_prefix = "stream:";
    constexpr std::string_view level_separator = ":PersistentLevel.";

    using silverfish::loaded_objects::find;

    template<typename T> T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* value = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    U::UObject* read_object(U::FObjectProperty* property, const void* storage)
    {
        return property && storage ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(storage)) : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        return read_object(field<U::FObjectProperty>(owner, name), owner);
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(excluded);
    }

    bool exact(U::UObject* value, const U::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(path);
    }

    bool actor_in_world(U::UObject* value, U::UWorld* world, int role)
    {
        auto* type = find<U::UClass>(STR("/Script/Engine.Actor"));
        auto* ending = field<U::FBoolProperty>(value, STR("bActorIsBeingDestroyed"));
        auto* actor_role = field<U::FByteProperty>(value, STR("Role"));
        return live(value) && type && value->IsA(type) && ending && !ending->GetPropertyValueInContainer(value) &&
            actor_role && actor_role->GetPropertyValueInContainer(value) == role &&
            static_cast<U::AActor*>(value)->GetWorld() == world;
    }

    bool own_seat(const Door::Seat& seat)
    {
        if (!U::IsInGameThreadRaw() || !live(seat.world) || !live(seat.driver) ||
            !exact(seat.controller, controller_path) || !exact(seat.pawn, pawn_path) || !live(seat.save)) return false;
        const int role = seat.server ? 2 : 3;
        auto* player = object(seat.controller, STR("Player"));
        auto* local_player = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* instance = object(seat.world, STR("OwningGameInstance"));
        auto* locals = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = locals ? U::CastField<U::FObjectProperty>(locals->GetInner()) : nullptr;
        if (!entry || !live(player) || !local_player || !player->IsA(local_player) || !actor_in_world(seat.pawn, seat.world, role) ||
            !actor_in_world(seat.controller, seat.world, role) || object(seat.pawn, STR("Controller")) != seat.controller ||
            object(seat.controller, STR("Pawn")) != seat.pawn || object(player, STR("PlayerController")) != seat.controller ||
            object(seat.world, STR("NetDriver")) != seat.driver || object(seat.driver, STR("World")) != seat.world ||
            object(seat.driver, STR("ServerConnection")) != seat.server ||
            (seat.server && (!live(seat.server) || object(seat.server, STR("Driver")) != seat.driver)) ||
            object(instance, STR("SaveSlot_Ref")) != seat.save || object(seat.pawn, STR("Save")) != seat.save) return false;
        U::FScriptArrayHelper array(locals, locals->ContainerPtrToValuePtr<void>(instance));
        return array.Num() == 1 && read_object(entry, array.GetRawPtr(0)) == player;
    }

    bool standing(U::UObject* pawn)
    {
        auto* dead = field<U::FBoolProperty>(pawn, STR("Dead"));
        return dead && !dead->GetPropertyValueInContainer(pawn);
    }

    bool remote_member(const Door::Seat& seat, U::UObject* pawn, U::UObject* save)
    {
        auto* controller = object(pawn, STR("Controller"));
        auto* connection = object(controller, STR("Player"));
        auto* connection_type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
        auto* clients = field<U::FArrayProperty>(seat.driver, STR("ClientConnections"));
        auto* entry = clients ? U::CastField<U::FObjectProperty>(clients->GetInner()) : nullptr;
        if (!entry || !connection_type || !live(connection) || !connection->IsA(connection_type) ||
            !exact(pawn, pawn_path) || !exact(controller, controller_path) || !live(save) || save == seat.save ||
            pawn == seat.pawn || !actor_in_world(pawn, seat.world, 3) || !standing(pawn) ||
            !actor_in_world(controller, seat.world, 3) || object(controller, STR("Pawn")) != pawn ||
            object(connection, STR("Driver")) != seat.driver || object(pawn, STR("Save")) != save) return false;
        U::FScriptArrayHelper array(clients, clients->ContainerPtrToValuePtr<void>(seat.driver));
        if (array.Num() < 1 || array.Num() > 16) return false;
        int matches{};
        for (int index = 0; index < array.Num(); ++index)
            if (read_object(entry, array.GetRawPtr(index)) == connection) ++matches;
        return matches == 1;
    }

    bool bounded(const Vector& value, double limit)
    {
        return std::ranges::all_of(value, [limit](double x) { return std::isfinite(x) && std::abs(x) <= limit; });
    }

    bool position_matches(const Vector& a, const Vector& b)
    {
        return std::ranges::equal(a, b, [](double x, double y) { return std::abs(x - y) <= pivot_epsilon; });
    }

    bool pose_matches(const Door::Outcome& a, const Door::Outcome& b)
    {
        return a.locked == b.locked && a.broken == b.broken && a.open == b.open &&
            position_matches(a.location, b.location) && std::ranges::equal(a.rotation, b.rotation,
                [](double x, double y) { return std::abs(std::remainder(x - y, 360.0)) <= pivot_epsilon; });
    }

    bool structure(U::FStructProperty* property, const U::TCHAR* path, std::size_t size)
    {
        auto* type = property ? property->GetStruct().Get() : nullptr;
        return type && type == find<U::UScriptStruct>(path) && property->GetSize() == size;
    }

    Vector vector(U::FStructProperty* property, const void* storage)
    {
        Vector value{};
        std::memcpy(value.data(), property->ContainerPtrToValuePtr<void>(storage), sizeof(value));
        return value;
    }

    struct Hinge
    {
        U::UObject *actor{}, *arrow{}, *panel{}, *knob{};
        U::FBoolProperty *locked{}, *broken{}, *open{};
        U::FStructProperty *rotation{}, *location{};
        Vector closed, opened;
    };

    bool stock_path_position(const Hinge& door, const Vector& point)
    {
        if (position_matches(point, door.closed) || position_matches(point, door.opened)) return true;
        if (position_matches(door.closed, door.opened)) return false;
        Vector travel{};
        double length_squared{}, projection{};
        for (std::size_t axis = 0; axis < travel.size(); ++axis)
        {
            travel[axis] = door.opened[axis] - door.closed[axis];
            length_squared += travel[axis] * travel[axis];
            projection += (point[axis] - door.closed[axis]) * travel[axis];
        }
        const auto progress = std::clamp(projection / length_squared, 0., 1.);
        auto expected = door.closed;
        for (std::size_t axis = 0; axis < travel.size(); ++axis) expected[axis] += progress * travel[axis];
        return position_matches(point, expected);
    }

    const U::FTransform_As500Plus* door_transform(U::UObject* actor, const U::TCHAR* name)
    {
        auto* value = field<U::FStructProperty>(actor, name);
        return structure(value, STR("/Script/CoreUObject.Transform"), sizeof(U::FTransform_As500Plus))
            ? value->ContainerPtrToValuePtr<U::FTransform_As500Plus>(actor) : nullptr;
    }

    Vector position(const U::FTransform_As500Plus& transform)
    {
        return {transform.Translation.X, transform.Translation.Y, transform.Translation.Z};
    }

    std::optional<Hinge> qualify(const Door::Seat& seat, U::UObject* actor, std::string_view* diagnostic = nullptr,
        bool current_streamed_level = false)
    {
        if (diagnostic) *diagnostic = "stock_door_actor_class_unavailable";
        auto* type = find<U::UClass>(base_path);
        if (!type || !live(actor) || !actor->IsA(type)) return {};
        if (diagnostic) *diagnostic = "stock_door_actor_level_unavailable";
        auto* ending = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        auto* placed = static_cast<U::AActor*>(actor);
        auto* level = placed->GetLevel();
        const bool streamed = level != object(seat.world, STR("PersistentLevel"));
        if (!live(level) || !ending || ending->GetPropertyValueInContainer(actor) ||
            (streamed && (actor->GetOuterPrivate() != level || !actor->HasAnyFlags(U::RF_WasLoaded) ||
                (!current_streamed_level && !silverfish::native_zone::visible_actor_level(placed, seat.world))))) return {};
        // Only the host needs authority; guests present the matching stock occurrence.
        if (diagnostic) *diagnostic = "stock_door_actor_authority_unavailable";
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        if (!seat.server && (!actor->HasAnyFlags(U::RF_WasLoaded) ||
            (streamed ? !role || role->GetPropertyValueInContainer(actor) != 3 : !actor_in_world(actor, seat.world, 3))))
            return {};
        auto* root = object(actor, STR("RootComponent"));
        auto* arrow = object(actor, STR("Arrow"));
        auto* panel = object(actor, STR("DoorMesh"));
        auto* knob = object(actor, STR("Box_Knob"));
        auto* damage = field<U::FBoolProperty>(actor, STR("Broken"));
        auto* powered = field<U::FBoolProperty>(actor, STR("UnlockWhenPowered"));
        auto* sister = field<U::FObjectProperty>(actor, STR("SisterDoor"));
        if (diagnostic) *diagnostic = "stock_door_hinge_components_unavailable";
        if (!live(root) || !exact(arrow, STR("/Script/Engine.ArrowComponent")) ||
            !exact(panel, STR("/Script/Engine.StaticMeshComponent")) || !exact(knob, STR("/Script/Engine.BoxComponent")) ||
            arrow->GetOuterPrivate() != actor || panel->GetOuterPrivate() != actor || knob->GetOuterPrivate() != actor ||
            object(arrow, STR("AttachParent")) != root || object(panel, STR("AttachParent")) != arrow ||
            object(knob, STR("AttachParent")) != panel) return {};
        if (diagnostic) *diagnostic = "stock_door_standalone_hinge_unavailable";
        if (!damage || damage->GetPropertyValueInContainer(actor) || !powered || powered->GetPropertyValueInContainer(actor) ||
            !sister || read_object(sister, actor)) return {};
        const auto* open = door_transform(actor, STR("OpenTransform"));
        const auto* closed = door_transform(actor, STR("CloseTransform"));
        if (diagnostic) *diagnostic = "stock_door_stock_endpoints_unavailable";
        if (!open || !closed || !bounded(position(*open), 10000) || !bounded(position(*closed), 10000))
            return {};
        const auto& a = open->Rotation;
        const auto& b = closed->Rotation;
        const double dot = std::abs(a.X*b.X + a.Y*b.Y + a.Z*b.Z + a.W*b.W);
        if (!std::isfinite(dot) || (dot >= .999999 && position_matches(position(*open), position(*closed)))) return {};
        Hinge hinge{actor, arrow, panel, knob, field<U::FBoolProperty>(actor, STR("Locked")),
            field<U::FBoolProperty>(actor, STR("LockBroken")), field<U::FBoolProperty>(actor, STR("Open")),
            field<U::FStructProperty>(arrow, STR("RelativeRotation")),
            field<U::FStructProperty>(arrow, STR("RelativeLocation")), position(*closed), position(*open)};
        if (diagnostic) *diagnostic = "stock_door_hinge_pose_schema_unavailable";
        if (!hinge.locked || !hinge.broken || !hinge.open || !structure(hinge.rotation, rotator_path, sizeof(Vector)) ||
            !structure(hinge.location, vector_path, sizeof(Vector))) return {};
        return hinge;
    }

    bool name_token(std::string_view value)
    {
        return !value.empty() && std::ranges::all_of(value, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        });
    }

    std::string actor_key(const Door::Seat& seat, U::UObject* actor)
    {
        auto result = RC::to_utf8_string(actor->GetFullName());
        if (static_cast<U::AActor*>(actor)->GetLevel() != object(seat.world, STR("PersistentLevel")))
            result.insert(0, streamed_prefix);
        return result;
    }

    std::optional<Hinge> locate(const Door::Seat& seat, std::string_view actor, std::string_view* diagnostic = nullptr)
    {
        if (diagnostic) *diagnostic = "stock_door_actor_not_found";
        if (actor.size() > 384) return {};
        const bool streamed = actor.starts_with(streamed_prefix);
        if (streamed) actor.remove_prefix(streamed_prefix.size());
        const auto split = actor.find(' ');
        if (split == actor.npos || !name_token(actor.substr(0, split))) return {};
        const auto source = actor.substr(split + 1);
        U::UObject* found{};
        if (streamed) found = silverfish::native_zone::find_streamed_level_actor(seat.world, source);
        else
        {
            auto prefix = RC::to_utf8_string(seat.world->GetPathName());
            prefix.append(level_separator);
            if (!source.starts_with(prefix) || !name_token(source.substr(prefix.size()))) return {};
            found = silverfish::native_zone::find_level_actor(seat.world, source);
        }
        if (!found || RC::to_utf8_string(found->GetFullName()) != actor) return {};
        return qualify(seat, found, diagnostic, streamed);
    }

    std::optional<Door::Outcome> pose(const Hinge& hinge)
    {
        Door::Outcome out{hinge.locked->GetPropertyValueInContainer(hinge.actor),
            hinge.broken->GetPropertyValueInContainer(hinge.actor), hinge.open->GetPropertyValueInContainer(hinge.actor),
            vector(hinge.rotation, hinge.arrow), vector(hinge.location, hinge.arrow)};
        if (!bounded(out.rotation, 360) || !bounded(out.location, 10000) ||
            !stock_path_position(hinge, out.location)) return {};
        return out;
    }

    std::optional<Vector> world_position(U::UObject* component)
    {
        auto* fn = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        auto* result = fn ? U::CastField<U::FStructProperty>(fn->GetReturnProperty()) : nullptr;
        if (!structure(result, vector_path, sizeof(Vector)) || !fn->HasAnyFunctionFlags(U::FUNC_Native) ||
            fn->GetNumParms() != 1 || fn->GetParmsSize() != sizeof(Vector) || result->GetOffset_Internal()) return {};
        Vector coordinates{};
        component->ProcessEvent(fn, coordinates.data());
        return bounded(coordinates, 1e8) ? std::optional{coordinates} : std::nullopt;
    }

    bool byte_enum(U::FProperty* property, const U::TCHAR* type)
    {
        if (!property || property->GetSize() != 1) return false;
        U::UEnum* enumeration{};
        if (auto* byte = U::CastField<U::FByteProperty>(property)) enumeration = byte->GetIntPropertyEnum();
        else if (auto* value = U::CastField<U::FEnumProperty>(property)) enumeration = value->GetEnum().Get();
        return enumeration && enumeration->GetPathName() == type;
    }

    std::optional<Door::Outcome> observe(const Hinge& hinge, std::string_view* diagnostic = nullptr)
    {
        if (diagnostic) *diagnostic = "stock_door_current_hinge_pose_unavailable";
        auto current = pose(hinge);
        if (!current) return {};
        const auto panel = world_position(hinge.panel);
        const auto knob = world_position(hinge.knob);
        if (diagnostic) *diagnostic = "stock_door_collision_query_unavailable";
        auto* collision = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"));
        auto* result = collision ? collision->GetReturnProperty() : nullptr;
        if (!panel || !knob || !byte_enum(result, STR("/Script/Engine.ECollisionEnabled")) ||
            !collision->HasAnyFunctionFlags(U::FUNC_Native) || collision->GetNumParms() != 1 ||
            collision->GetParmsSize() != 1 || result->GetOffset_Internal()) return {};
        hinge.panel->ProcessEvent(collision, &current->collision);
        if (current->collision > 5) return {};
        current->panel_location = *panel;
        current->knob_location = *knob;
        return current;
    }

    template<typename T> T* input(U::UFunction* fn, const U::TCHAR* name)
    {
        auto* value = field<T>(fn, name);
        if (!value || !value->HasAllPropertyFlags(U::CPF_Parm) ||
            value->HasAnyPropertyFlags(U::CPF_ReturnParm | U::CPF_OutParm) || value->GetOffset_Internal() < 0 ||
            value->GetOffset_Internal() + value->GetSize() > fn->GetParmsSize()) return nullptr;
        return value;
    }

    struct Motion
    {
        U::FWeakObjectPtr world, driver, pawn, save, actor, hinge;
        Clock::time_point expires;
        bool open{};
        bool broken{};
        Vector destination;
        std::optional<Door::Outcome> goal;

        bool belongs(const Door::Seat& seat, const Hinge& door) const
        {
            return world.Get() == seat.world && driver.Get() == seat.driver && pawn.Get() == seat.pawn &&
                save.Get() == seat.save && actor.Get() == door.actor && hinge.Get() == door.arrow;
        }
    };

    // Match the worker's bound outstanding operations, with no world census.
    thread_local std::array<Motion, 8> motions;
    thread_local Motion* dispatching{};
    struct LocalMotion
    {
        U::FWeakObjectPtr actor, hinge;
        Clock::time_point expires;
        Door::Outcome goal;
    };

    struct UnpublishedDoor
    {
        U::FWeakObjectPtr actor, hinge;
        Door::Outcome goal;
    };

    struct LocalHost
    {
        U::FWeakObjectPtr world, driver, controller, pawn, save;
        std::array<LocalMotion, 8> motions;
        std::deque<UnpublishedDoor> unpublished;

        Door::Seat seat() const
        {
            return {static_cast<U::UWorld*>(world.Get()), driver.Get(), nullptr, controller.Get(), pawn.Get(), save.Get()};
        }

        bool matches(const Door::Seat& current) const
        {
            return world.Get() == current.world && driver.Get() == current.driver && controller.Get() == current.controller &&
                pawn.Get() == current.pawn && save.Get() == current.save;
        }
    };

    thread_local LocalHost local_host;
    U::FWeakObjectPtr move_hook_function;
    U::CallbackId move_hook = U::InvalidCallbackId;

    void capture_host_motion(U::UObject* actor, U::UObject* component, Door::Outcome goal, double seconds)
    {
        const auto seat = local_host.seat();
        if (!own_seat(seat)) return;
        const auto door = qualify(seat, actor);
        if (!door || door->arrow != component || door->locked->GetPropertyValueInContainer(actor) ||
            !position_matches(goal.location, goal.open ? door->opened : door->closed)) return;

        std::erase_if(local_host.unpublished, [actor](const auto& change) { return change.actor.Get() == actor; });
        const auto now = Clock::now();
        LocalMotion* slot{};
        for (auto& motion : local_host.motions)
        {
            auto* current = motion.actor.Get();
            if (current == actor)
            {
                slot = &motion;
                break;
            }
            if (!slot && (!current || now >= motion.expires)) slot = &motion;
        }
        if (!slot) return;
        goal.broken = door->broken->GetPropertyValueInContainer(actor);
        const auto deadline = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>{seconds + .5});
        *slot = {actor, component, now + deadline, goal};
    }

    bool observe_stock_motion()
    {
        if (move_hook != U::InvalidCallbackId && move_hook_function.Get()) return true;
        auto* fn = find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:MoveComponentTo"));
        if (!fn || fn->GetOuterPrivate() != find<U::UClass>(STR("/Script/Engine.KismetSystemLibrary")) ||
            !fn->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) || !fn->GetFunc() ||
            fn->GetNumParms() != 9 || fn->GetReturnProperty() || fn->GetParmsSize() > 192) return false;
        auto* component = input<U::FObjectProperty>(fn, STR("Component"));
        auto* location = input<U::FStructProperty>(fn, STR("TargetRelativeLocation"));
        auto* rotation = input<U::FStructProperty>(fn, STR("TargetRelativeRotation"));
        auto* duration = input<U::FFloatProperty>(fn, STR("OverTime"));
        auto* action = input<U::FProperty>(fn, STR("MoveAction"));
        auto* latent = input<U::FStructProperty>(fn, STR("LatentInfo"));
        auto* latent_type = latent ? latent->GetStruct().Get() : nullptr;
        auto* link = field<U::FIntProperty>(latent_type, STR("Linkage"));
        auto* target = field<U::FObjectProperty>(latent_type, STR("CallbackTarget"));
        if (!component || component->GetPropertyClass().Get() != find<U::UClass>(scene_path) ||
            !structure(location, vector_path, sizeof(Vector)) || !structure(rotation, rotator_path, sizeof(Vector)) ||
            !duration || !byte_enum(action, STR("/Script/Engine.EMoveComponentAction")) || !latent_type ||
            latent_type != find<U::UScriptStruct>(STR("/Script/Engine.LatentActionInfo")) || !link || !target) return false;

        try
        {
            move_hook = fn->RegisterPreHook(
                [fn, component, location, rotation, duration, action, latent, link, target](
                    U::UnrealScriptFunctionCallableContext& call, void*) {
                    if (!U::IsInGameThreadRaw()) return;
                    const bool vehicle = silverfish::shared_loot::capturing_resident_vehicle_lid();
                    const bool door = dispatching || local_host.world.Get();
                    if ((!door && !vehicle) ||
                        (call.TheStack.Node() != fn && call.TheStack.CurrentNativeFunction() != fn)) return;
                    const auto* parameters = call.TheStack.Locals();
                    if (!parameters || *action->ContainerPtrToValuePtr<std::uint8_t>(parameters) != 0) return;
                    const auto* continuation = latent->ContainerPtrToValuePtr<void>(parameters);
                    // Cooked BasicDoor_Master open/close MoveComponentTo continuations.
                    const auto linkage = link->GetPropertyValueInContainer(continuation);
                    const bool door_continuation = door && (linkage == 163 || linkage == 15);
                    if (!vehicle && !door_continuation) return;
                    const bool open = linkage == 163;
                    auto* actor = read_object(target, continuation);
                    auto* hinge = read_object(component, parameters);
                    if (!actor || !hinge) return;
                    const auto seconds = duration->GetPropertyValue(duration->ContainerPtrToValuePtr<float>(parameters));
                    const auto destination = vector(location, parameters);
                    const auto angles = vector(rotation, parameters);
                    if (!std::isfinite(seconds) || seconds < .06 || seconds > 3 ||
                        !bounded(destination, 10000) || !bounded(angles, 360)) return;
                    if (vehicle)
                        silverfish::shared_loot::capture_resident_vehicle_lid(actor, hinge, destination, angles, seconds);
                    if (!door_continuation || (dispatching && (dispatching->actor.Get() != actor ||
                        dispatching->hinge.Get() != hinge || dispatching->open != open))) return;
                    if (dispatching)
                    {
                        if (position_matches(destination, dispatching->destination))
                            dispatching->goal = Door::Outcome{false, dispatching->broken, open, angles, destination};
                    }
                    else capture_host_motion(actor, hinge, Door::Outcome{false, false, open, angles, destination}, seconds);
                });
        }
        catch (const std::exception&)
        {
            return false;
        }
        if (move_hook == U::InvalidCallbackId) return false;
        move_hook_function = fn;
        return true;
    }

    U::UFunction* interaction(const Hinge& door)
    {
        auto* base = find<U::UClass>(base_path);
        auto* fn = base ? base->GetFunctionByNameInChain(STR("SendInteractionToActor")) : nullptr;
        if (!fn || fn->GetOuterPrivate() != base || fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            door.actor->GetClassPrivate()->GetFunctionByNameInChain(fn->GetFName()) != fn ||
            fn->GetNumParms() != 2 || fn->GetParmsSize() != 2 * sizeof(void*) || fn->GetReturnProperty()) return nullptr;
        auto* pawn = input<U::FObjectProperty>(fn, STR("Player"));
        auto* hit = input<U::FObjectProperty>(fn, STR("HitComponent"));
        return pawn && hit && pawn->GetOffset_Internal() == 0 && hit->GetOffset_Internal() == sizeof(void*) &&
            pawn->GetPropertyClass().Get() == find<U::UClass>(pawn_path) &&
            hit->GetPropertyClass().Get() == find<U::UClass>(scene_path) ? fn : nullptr;
    }

    bool set_relative(U::UObject* component, const Door::Outcome& expected)
    {
        auto* fn = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation"));
        auto* location = input<U::FStructProperty>(fn, STR("NewLocation"));
        auto* rotation = input<U::FStructProperty>(fn, STR("NewRotation"));
        auto* sweep = input<U::FBoolProperty>(fn, STR("bSweep"));
        auto* hit = field<U::FStructProperty>(fn, STR("SweepHitResult"));
        auto* teleport = input<U::FBoolProperty>(fn, STR("bTeleport"));
        alignas(16) std::array<std::byte, 320> parameters{};
        if (!fn || fn->GetOuterPrivate() != find<U::UClass>(scene_path) ||
            !fn->HasAnyFunctionFlags(U::FUNC_Native) || fn->GetNumParms() != 5 || fn->GetReturnProperty() ||
            fn->GetParmsSize() > parameters.size() || !structure(location, vector_path, sizeof(Vector)) ||
            location->GetOffset_Internal() || !structure(rotation, rotator_path, sizeof(Vector)) ||
            rotation->GetOffset_Internal() != 0x18 || !sweep || sweep->GetOffset_Internal() != 0x30 ||
            !hit || hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !hit->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) || hit->GetOffset_Internal() != 0x38 ||
            hit->GetOffset_Internal() + hit->GetSize() > fn->GetParmsSize() ||
            !teleport || teleport->GetOffset_Internal() != 0x130) return false;
        struct InitializedHit
        {
            U::FStructProperty* type;
            void* parameters;
            ~InitializedHit() { type->DestroyValue_InContainer(parameters); }
        };
        hit->InitializeValue_InContainer(parameters.data());
        const InitializedHit initialized{hit, parameters.data()};
        std::memcpy(location->ContainerPtrToValuePtr<void>(parameters.data()), expected.location.data(), sizeof(Vector));
        std::memcpy(rotation->ContainerPtrToValuePtr<void>(parameters.data()), expected.rotation.data(), sizeof(Vector));
        sweep->SetPropertyValueInContainer(parameters.data(), false);
        teleport->SetPropertyValueInContainer(parameters.data(), true);
        component->ProcessEvent(fn, parameters.data());
        return true;
    }

#include "stock_door_preview.inc"

    bool unit_rotation(const auto& q)
    {
        return std::abs(q.X*q.X + q.Y*q.Y + q.Z*q.Z + q.W*q.W - 1.) <= 1e-5;
    }

    std::optional<U::FTransform_As500Plus> component_world(U::UObject* component)
    {
        auto* fn = find<U::UFunction>(STR("/Script/Engine.SceneComponent:K2_GetComponentToWorld"));
        auto* output = fn ? U::CastField<U::FStructProperty>(fn->GetReturnProperty()) : nullptr;
        using Transform = U::FTransform_As500Plus;
        if (!live(component) || !structure(output, STR("/Script/CoreUObject.Transform"), sizeof(Transform)) ||
            fn->GetOuterPrivate() != find<U::UClass>(scene_path) || !fn->HasAnyFunctionFlags(U::FUNC_Native) ||
            fn->GetNumParms() != 1 || fn->GetParmsSize() != sizeof(Transform) || output->GetOffset_Internal()) return {};
        Transform result{};
        component->ProcessEvent(fn, &result);
        const auto& scale = result.Scale3D;
        if (!bounded(position(result), 1e7) || !unit_rotation(result.Rotation) ||
            !std::isfinite(scale.X) || !std::isfinite(scale.Y) || !std::isfinite(scale.Z) ||
            scale.X < .01 || scale.Y < .01 || scale.Z < .01) return {};
        return result;
    }

    Vector rotated(const auto& quaternion, const Vector& point, bool inverse = false)
    {
        const Vector axis{quaternion.X, quaternion.Y, quaternion.Z};
        const auto cross = [](const Vector& a, const Vector& b) -> Vector {
            return {a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]};
        };
        const auto once = cross(axis, point);
        const auto twice = cross(axis, once);
        const double w = inverse ? -quaternion.W : quaternion.W;
        return {point[0] + 2*(w*once[0] + twice[0]), point[1] + 2*(w*once[1] + twice[1]),
                point[2] + 2*(w*once[2] + twice[2])};
    }

    Vector hinge_point(const U::FTransform_As500Plus& root, const U::FTransform_As500Plus& arrow,
                       const U::FTransform_As500Plus& target, const Vector& point)
    {
        const auto origin = position(arrow);
        // The hinge's scale stays fixed when stock moves its relative rotation and translation.
        // A uniform parent scale lets us change the relative pose without introducing shear.
        const auto offset = rotated(arrow.Rotation, {point[0] - origin[0], point[1] - origin[1], point[2] - origin[2]}, true);
        const auto relative = rotated(target.Rotation, offset);
        const auto destination = position(target);
        const auto scale = root.Scale3D.X;
        const auto world = rotated(root.Rotation, {relative[0] + scale * destination[0], relative[1] + scale * destination[1],
                                                   relative[2] + scale * destination[2]});
        const auto parent = position(root);
        return {parent[0] + world[0], parent[1] + world[1], parent[2] + world[2]};
    }

    Door::Dispatch in_progress(const Motion& motion)
    {
        return {Door::Stage::pending, motion.open ? "stock hinged door interaction dispatched closed"
                                                 : "stock hinged door interaction dispatched open", {}, motion.goal};
    }
}

namespace silverfish::native_stock_door
{
    bool observe_component_motion()
    {
        return U::IsInGameThreadRaw() && observe_stock_motion();
    }

    std::optional<Outcome> animate_owned_component(U::UObject* actor, U::UObject* component,
                                                   const wchar_t* destination, float seconds)
    {
        if (!U::IsInGameThreadRaw() || !live(actor) || !live(component) || component->GetOuterPrivate() != actor ||
            !std::isfinite(seconds) || seconds <= 0 || seconds > 15) return {};
        const auto* authored = door_transform(actor, destination);
        if (!authored || !bounded(position(*authored), 10000)) return {};
        const auto goal = component_goal(*authored, true);
        return goal && move_guest_hinge(component, *goal, seconds) ? goal : std::nullopt;
    }

    std::optional<bool> owned_component_arrived(U::UObject* actor, U::UObject* component, const Outcome& goal)
    {
        if (!U::IsInGameThreadRaw() || !live(actor) || !live(component) || component->GetOuterPrivate() != actor)
            return {};
        auto* location = field<U::FStructProperty>(component, STR("RelativeLocation"));
        auto* rotation = field<U::FStructProperty>(component, STR("RelativeRotation"));
        if (!structure(location, vector_path, sizeof(Vector)) || !structure(rotation, rotator_path, sizeof(Vector)))
            return {};
        auto actual = goal;
        actual.location = vector(location, component);
        actual.rotation = vector(rotation, component);
        return pose_matches(actual, goal);
    }

    bool qualified_seat(const Seat& seat)
    {
        return own_seat(seat);
    }

    bool qualified_guest(const Seat& seat, U::UObject* pawn, U::UObject* detached_save)
    {
        return !seat.server && own_seat(seat) && remote_member(seat, pawn, detached_save);
    }

    void observe_host(const Seat& seat, std::size_t available,
        const std::function<bool(std::string_view, U::UObject*, const Outcome&)>& publish)
    {
        if (!U::IsInGameThreadRaw()) return;
        if (seat.server || !own_seat(seat) || !observe_stock_motion())
        {
            local_host = {};
            return;
        }
        if (!local_host.matches(seat))
            local_host = {seat.world, seat.driver, seat.controller, seat.pawn, seat.save};

        auto& unpublished = local_host.unpublished;
        const auto attempts = std::min(unpublished.size(), std::size_t{24});
        for (std::size_t index{}; available && index < attempts; ++index)
        {
            auto change = std::move(unpublished.front());
            unpublished.pop_front();
            auto* actor = change.actor.Get();
            auto* hinge = change.hinge.Get();
            if (!live(actor) || !live(hinge) || object(actor, STR("Arrow")) != hinge) continue;
            const auto door = qualify(seat, actor);
            const auto actual = door ? observe(*door) : std::nullopt;
            if (!actual)
            {
                unpublished.push_back(std::move(change));
                continue;
            }
            auto goal = change.goal;
            goal.locked = actual->locked;
            goal.broken = actual->broken;
            if (!pose_matches(*actual, goal)) continue;
            if (!publish(actor_key(seat, actor), actor, *actual))
            {
                unpublished.push_front(std::move(change));
                break;
            }
            --available;
        }

        const auto now = Clock::now();
        for (auto& motion : local_host.motions)
        {
            auto* actor = motion.actor.Get();
            if (!actor || now >= motion.expires)
            {
                motion = {};
                continue;
            }
            const auto door = qualify(seat, actor);
            if (!door || door->arrow != motion.hinge.Get())
            {
                motion = {};
                continue;
            }
            const auto current = pose(*door);
            if (!current || !pose_matches(*current, motion.goal)) continue;
            if (auto actual = observe(*door))
            {
                if (!publish(actor_key(seat, actor), actor, *actual))
                {
                    if (unpublished.size() == max_observed_doors) unpublished.pop_front();
                    unpublished.push_back({motion.actor, motion.hinge, *actual});
                }
                motion = {};
            }
        }
    }

    std::optional<Intent> from_press(const Seat& seat, U::UObject* knob)
    {
        if (!seat.server || !own_seat(seat) || !standing(seat.pawn) ||
            !exact(knob, STR("/Script/Engine.BoxComponent"))) return {};
        const auto door = qualify(seat, knob->GetOuterPrivate());
        if (!door || door->knob != knob ||
            !native_interaction_input::guest_interaction_in_reach(seat.pawn, door->actor, knob)) return {};
        const auto state = pose(*door);
        if (!state || state->locked) return {};
        auto name = actor_key(seat, door->actor);
        auto full_name = std::string_view{name};
        if (full_name.starts_with(streamed_prefix)) full_name.remove_prefix(streamed_prefix.size());
        const auto space = full_name.find(' ');
        if (name.size() > 384 || space == full_name.npos || !name_token(full_name.substr(0, space))) return {};
        return Intent{std::move(name), !state->open};
    }

    bool guest_stock_callback(const Seat& seat, U::UObject* actor, U::UFunction* function, const void* args)
    {
        static const U::FName interact{STR("SendInteractionToActor")};
        static const U::FName base{STR("BasicDoor_Master_C")};
        if (!seat.server || !function || function->GetFName() != interact || !function->GetOuterPrivate() ||
            function->GetOuterPrivate()->GetFName() != base || !args || !live(actor)) return false;
        auto* knob = object(seat.pawn, STR("InteractionTarget_Component"));
        if (!knob || knob->GetOuterPrivate() != actor ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || reflected::flag(actor, STR("bReplicates")) != false ||
            !from_press(seat, knob)) return false;
        const auto door = qualify(seat, actor);
        return door && interaction(*door) == function &&
            read_object(input<U::FObjectProperty>(function, STR("Player")), args) == seat.pawn &&
            read_object(input<U::FObjectProperty>(function, STR("HitComponent")), args) == knob;
    }

    void preview_guest(const Seat& seat, U::UObject* knob, const Intent& intent, std::uint64_t sequence)
    {
        preview_attempt = "guest_admission";
        if (!seat.server || !sequence || !live(knob)) return;
        const auto door = qualify(seat, knob->GetOuterPrivate());
        if (!door || door->knob != knob || !interaction(*door) ||
            !door->actor->HasAnyFlags(U::RF_WasLoaded) || reflected::flag(door->actor, STR("bReplicates")) != false ||
            actor_key(seat, door->actor) != intent.actor) return;
        begin_guest_preview(seat, *door, intent, sequence);
    }

    void maintain_guest_previews(const Seat& seat)
    {
        for (auto& preview : previews)
            if (preview.sequence && (Clock::now() >= preview.expires || !preview.in_seat(seat) ||
                !live(preview.actor.Get()) || !live(preview.panel.Get()) || !live(preview.pivot.Get()) ||
                !live(preview.visual.Get()) || (preview.name.starts_with(streamed_prefix) &&
                !streamed_actor_visible(seat, preview.actor.Get()))))
                retire_preview(preview);
    }

    void cancel_guest_preview(const Seat& seat, std::uint64_t sequence, std::string_view actor)
    {
        for (auto& preview : previews)
            if (sequence && preview.sequence == sequence && preview.name == actor && preview.in_seat(seat))
                retire_preview(preview);
    }

    bool streamed_actor_visible(const Seat& seat, U::UObject* actor)
    {
        auto* placed = U::Cast<U::AActor>(actor);
        if (!live(seat.world) || !live(placed) || reflected::flag(placed, STR("bActorIsBeingDestroyed")) != false)
            return false;
        auto* level = placed->GetLevel();
        return level && level == placed->GetOuterPrivate() && level != object(seat.world, STR("PersistentLevel")) &&
            native_zone::visible_actor_level(placed, seat.world);
    }

    std::optional<Outcome> read(const Seat& seat, std::string_view actor, std::string_view* diagnostic,
        U::UObject** occurrence)
    {
        if (diagnostic) *diagnostic = "stock_door_local_seat_unavailable";
        if (occurrence) *occurrence = nullptr;
        const auto door = own_seat(seat) ? locate(seat, actor, diagnostic) : std::nullopt;
        auto observed = door ? observe(*door, diagnostic) : std::nullopt;
        if (observed && diagnostic) *diagnostic = {};
        if (observed && occurrence) *occurrence = door->actor;
        return observed;
    }

    std::optional<std::array<Outcome, 2>> streamed_endpoints(const Seat& seat, U::UObject* actor, const Outcome& current)
    {
        if (seat.server || current.locked || current.broken || !streamed_actor_visible(seat, actor)) return {};
        const auto door = qualify(seat, actor);
        if (!door || !interaction(*door) || reflected::flag(actor, STR("bReplicates")) != false ||
            reflected::flag(door->arrow, STR("bAbsoluteLocation")) != false ||
            reflected::flag(door->arrow, STR("bAbsoluteRotation")) != false ||
            reflected::flag(door->panel, STR("bAbsoluteLocation")) != false ||
            reflected::flag(door->panel, STR("bAbsoluteRotation")) != false ||
            reflected::flag(door->knob, STR("bAbsoluteLocation")) != false) return {};
        const auto root = component_world(object(door->arrow, STR("AttachParent")));
        const auto arrow = component_world(door->arrow);
        if (!root || !arrow || std::abs(root->Scale3D.X - root->Scale3D.Y) > 1e-6 ||
            std::abs(root->Scale3D.X - root->Scale3D.Z) > 1e-6) return {};
        std::array<Outcome, 2> endpoints;
        for (const bool open : {false, true})
        {
            const auto* target = door_transform(actor, open ? STR("OpenTransform") : STR("CloseTransform"));
            if (!target || !unit_rotation(target->Rotation)) return {};
            auto goal = component_goal(*target, open);
            if (!goal || (open == current.open && !pose_matches(current, *goal))) return {};
            goal->panel_location = hinge_point(*root, *arrow, *target, current.panel_location);
            goal->knob_location = hinge_point(*root, *arrow, *target, current.knob_location);
            goal->collision = current.collision;
            if (!bounded(goal->panel_location, 1e7) || !bounded(goal->knob_location, 1e7)) return {};
            if (open == current.open && (!position_matches(goal->panel_location, current.panel_location) ||
                !position_matches(goal->knob_location, current.knob_location))) return {};
            endpoints[open] = std::move(*goal);
        }
        return endpoints;
    }

    bool unlocked_hinge(U::UObject* actor)
    {
        return reflected::flag(actor, STR("Locked")) == false && reflected::flag(actor, STR("LockBroken")) == false &&
            reflected::flag(actor, STR("Broken")) == false;
    }

    Dispatch dispatch(const Seat& seat, U::UObject* guest_pawn,
        U::UObject* exact_detached_save, std::string_view actor, bool open)
    {
        const auto refused = [](std::string_view reason) { return Dispatch{Stage::refused, reason}; };
        if (seat.server || !own_seat(seat) || !remote_member(seat, guest_pawn, exact_detached_save))
            return refused("stock_door_guest_unavailable");
        const auto door = locate(seat, actor);
        const auto before = door ? pose(*door) : std::nullopt;
        if (!before) return refused("stock_door_guest_unavailable");
        if (before->locked) return refused("stock_door_locked");

        const auto now = Clock::now();
        Motion* free{};
        for (auto& motion : motions)
        {
            if (motion.expires <= now || !motion.actor.Get() || motion.world.Get() != seat.world ||
                motion.driver.Get() != seat.driver)
            {
                if (!free) free = &motion;
                continue;
            }
            if (!motion.belongs(seat, *door)) continue;
            if (!motion.goal || !pose_matches(*before, *motion.goal))
                return motion.open == open ? in_progress(motion) : refused("stock_door_in_motion");
            free = &motion;
        }

        if (before->open == open)
        {
            const auto current = observe(*door);
            return current ? Dispatch{Stage::settled, "stock hinged door outcome unchanged", current}
                           : refused("stock_door_guest_readback_unavailable");
        }
        auto* fn = interaction(*door);
        if (!free || dispatching || !fn || !observe_stock_motion()) return refused("stock_door_guest_unavailable");

        *free = {seat.world, seat.driver, seat.pawn, seat.save, door->actor, door->arrow,
            now + motion_limit, open, before->broken, open ? door->opened : door->closed};
        struct DispatchGuard
        {
            ~DispatchGuard() { dispatching = nullptr; }
        } guard;
        dispatching = free;
        std::array<U::UObject*, 2> parameters{guest_pawn, door->knob};
        door->actor->ProcessEvent(fn, parameters.data());
        if (dispatching != free || !own_seat(seat) || !free->belongs(seat, *door))
            return refused("stock_door_guest_unavailable");
        if (actor.starts_with(streamed_prefix) && !streamed_actor_visible(seat, free->actor.Get()))
        {
            *free = {};
            return refused("stock_door_guest_unavailable");
        }
        return in_progress(*free);
    }

    std::optional<Outcome> settled(const Seat& seat, std::string_view actor, bool open)
    {
        if (seat.server || !own_seat(seat)) return {};
        const auto door = locate(seat, actor);
        if (!door) return {};
        const auto now = Clock::now();
        const auto matching = std::ranges::find_if(motions, [&](const Motion& motion) {
            return motion.expires > now && motion.open == open && motion.goal && motion.belongs(seat, *door);
        });
        if (matching == motions.end()) return {};
        const auto actual = pose(*door);
        return actual && pose_matches(*actual, *matching->goal) ? observe(*door) : std::nullopt;
    }

    static std::string_view apply_hinge_pose(const Seat& seat, const Hinge& door,
        const Outcome& before, const Outcome& expected, bool streamed)
    {
        if (pose_matches(before, expected)) return {};
        const U::FWeakObjectPtr door_actor{door.actor}, arrow{door.arrow};
        const auto binding_current = [&] {
            return own_seat(seat) && live(door_actor.Get()) && live(arrow.Get()) &&
                object(door.actor, STR("Arrow")) == door.arrow &&
                (!streamed || streamed_actor_visible(seat, door.actor));
        };
        if (!binding_current() || !set_relative(door.arrow, expected)) return "stock_door_projection_transform_unavailable";
        if (!binding_current()) return "stock_door_projection_owner_changed";
        door.open->SetPropertyValueInContainer(door.actor, expected.open);
        if (const auto actual = pose(door); actual && pose_matches(*actual, expected)) return {};
        if (binding_current() && set_relative(door.arrow, before) && binding_current())
            door.open->SetPropertyValueInContainer(door.actor, before.open);
        return "stock_door_projection_readback";
    }

    std::optional<Outcome> restore_streamed_hinge(const Seat& seat, std::string_view actor,
        const Outcome& expected, U::UObject*& occurrence)
    {
        occurrence = nullptr;
        if (seat.server || !own_seat(seat) || !actor.starts_with(streamed_prefix) || expected.locked || expected.broken)
            return {};
        const auto door = locate(seat, actor);
        const auto before = door ? pose(*door) : std::nullopt;
        if (!before) return {};
        const auto now = Clock::now();
        if (std::ranges::any_of(local_host.motions, [&](const LocalMotion& motion) {
                return motion.expires > now && motion.actor.Get() == door->actor && motion.hinge.Get() == door->arrow;
            }) || std::ranges::any_of(motions, [&](const Motion& motion) {
                return motion.expires > now && motion.belongs(seat, *door);
            })) return {};
        // A standalone hinge can restore its last confirmed position. Keep the
        // stock flags on a newly loaded actor if its lock or geometry changed.
        const auto* target = door_transform(door->actor, expected.open ? STR("OpenTransform") : STR("CloseTransform"));
        const auto goal = target ? component_goal(*target, expected.open) : std::nullopt;
        if (!before->locked && !before->broken && goal && pose_matches(expected, *goal) &&
            !apply_hinge_pose(seat, *door, *before, expected, true).empty()) return {};
        return read(seat, actor, nullptr, &occurrence);
    }

    std::string_view apply(const Seat& seat, std::string_view actor, const Outcome& expected, bool animate)
    {
        if (!seat.server || expected.locked || !own_seat(seat) ||
            !bounded(expected.location, 10000) || !bounded(expected.rotation, 360)) return "stock_door_projection_scope_unavailable";
        std::string_view lookup;
        const bool streamed = actor.starts_with(streamed_prefix);
        const auto door = locate(seat, actor, streamed ? &lookup : nullptr);
        if (!door && (lookup == "stock_door_actor_not_found" || lookup == "stock_door_actor_level_unavailable"))
            return "stock_door_projection_stream_unavailable";
        const auto before = door ? pose(*door) : std::nullopt;
        if (!before || before->locked || before->broken != expected.broken ||
            !stock_path_position(*door, expected.location)) return "stock_door_projection_pose_unavailable";
        const auto now = Clock::now();
        auto pending = std::ranges::find_if(guest_motions, [&](const Motion& motion) {
            return motion.goal && motion.belongs(seat, *door);
        });
        auto at_target = *before;
        at_target.open = expected.open;
        const bool moved = pose_matches(at_target, expected);
        const bool continuing = pending != guest_motions.end() && pose_matches(*pending->goal, expected);
        if (continuing && !moved && now < pending->expires) return "stock_door_projection_moving";
        const bool predicted = confirm_guest_preview(seat, *door, expected.open);
        if (!continuing && !predicted && animate && !moved &&
            (before->open != expected.open || pending != guest_motions.end()) &&
            reflected::flag(door->actor, STR("bReplicates")) == false &&
            position_matches(expected.location, expected.open ? door->opened : door->closed))
        {
            auto slot = pending == guest_motions.end() ? std::ranges::find_if(guest_motions, [now](const Motion& motion) {
                return !motion.goal || now >= motion.expires || !motion.actor.Get() || !motion.hinge.Get();
            }) : pending;
            auto* duration = field<U::FFloatProperty>(door->actor, STR("Over Time"));
            const float seconds = duration ? duration->GetPropertyValueInContainer(door->actor) : 0.f;
            if (slot != guest_motions.end() && seconds >= .06f && seconds <= 3.f &&
                move_guest_hinge(door->arrow, expected, seconds))
            {
                const auto wait = std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double>{seconds}) + std::chrono::milliseconds{250};
                *slot = {seat.world, seat.driver, seat.pawn, seat.save, door->actor, door->arrow,
                    now + wait, expected.open, expected.broken, expected.location, expected};
                play_preview_sound(*door, expected.open);
                return "stock_door_projection_moving";
            }
        }
        if (pending != guest_motions.end())
        {
            move_guest_hinge(door->arrow, *pending->goal, 0.f, true);
            *pending = {};
        }
        return apply_hinge_pose(seat, *door, *before, expected, streamed);
    }

    void clear_scope()
    {
        if (!U::IsInGameThreadRaw()) return;
        dispatching = nullptr;
        motions = {};
        local_host = {};
        for (auto& motion : guest_motions)
        {
            auto* world = U::Cast<U::UWorld>(motion.world.Get());
            auto* actor = U::Cast<U::AActor>(motion.actor.Get());
            auto* hinge = motion.hinge.Get();
            if (motion.goal && live(actor) && live(hinge) && object(actor, STR("Arrow")) == hinge &&
                reflected::flag(actor, STR("bActorIsBeingDestroyed")) == false &&
                native_zone::visible_actor_level(actor, world))
                move_guest_hinge(hinge, *motion.goal, 0.f, true);
        }
        guest_motions = {};
        for (auto& preview : previews) retire_preview(preview);
        preview_attempt = {};
    }

    void shutdown()
    {
        clear_scope();
        auto* function = static_cast<U::UFunction*>(move_hook_function.Get());
        if (function && move_hook != U::InvalidCallbackId) function->UnregisterHook(move_hook);
        move_hook = U::InvalidCallbackId;
        move_hook_function.Reset();
    }
}

namespace silverfish::stock_door_fixture
{
    std::string preview_sample(const native_stock_door::Seat& seat, std::string_view actor)
    {
        if (!seat.server || !own_seat(seat)) return "door_preview_fixture_scope_unavailable";
        for (const auto& preview : previews)
        {
            if (!preview.sequence || preview.name != actor || !preview.in_seat(seat)) continue;
            auto* pivot = preview.pivot.Get();
            auto* visual = preview.visual.Get();
            auto* panel = preview.panel.Get();
            auto* rotation = field<U::FStructProperty>(pivot, STR("RelativeRotation"));
            reflected::Call collision{visual, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
            auto* enabled = collision.param<U::FByteProperty>(STR("ReturnValue"), 0, 1, true);
            if (!live(panel) || !enabled || !structure(rotation, rotator_path, sizeof(Vector)))
                return "door_preview_fixture_readback_unavailable";
            collision.invoke(visual);
            const auto angles = vector(rotation, pivot);
            return std::format("preview\t{}\t{}\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}", preview.sequence,
                preview.open ? 1 : 0, preview.cue ? 1 : 0,
                reflected::read_bool(panel, STR("/Script/Engine.SceneComponent:IsVisible")) == false ? 1 : 0,
                reflected::read_bool(visual, STR("/Script/Engine.SceneComponent:IsVisible")) == true &&
                    enabled->GetPropertyValueInContainer(collision.data.data()) == 0 ? 1 : 0,
                angles[0], angles[1], angles[2]);
        }
        return std::string{"door_preview_fixture_absent:"}.append(preview_attempt);
    }
}
