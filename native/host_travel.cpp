#include "host_travel.hpp"
#include "loaded_object.hpp"
#include "listener_bind.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <ranges>
#include <span>
#include <vector>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace title = silverfish::native_title_entry;
    namespace travel = silverfish::native_host_travel;
    namespace session = silverfish::session_observation;
    namespace listener = silverfish::native_listener_bind;
    using Lua = RC::LuaMadeSimple::Lua;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";

    struct Parameters
    {
        U::UObject* context;
        U::FName level;
        bool absolute{true};
        U::FString options;
    };

    struct OpenLevel
    {
        U::UObject* statics;
        U::UFunction* function;
    };

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    U::UObject* object_property(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<U::FObjectProperty>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1
            ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    template <typename T>
    T* loaded(U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        if (auto* value = cache.Get()) return static_cast<T*>(value);
        auto* value = silverfish::loaded_objects::find<T>(path);
        cache = value;
        return value;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* field = U::CastField<T>(function->GetPropertyByNameInChain(name));
        return field && field->GetArrayDim() == 1 && field->HasAnyPropertyFlags(U::CPF_Parm) &&
            !field->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            (!field->HasAnyPropertyFlags(U::CPF_OutParm) ||
             field->HasAllPropertyFlags(U::CPF_ConstParm | U::CPF_ReferenceParm)) && field->GetSize() == size &&
            field->GetOffset_Internal() == offset ? field : nullptr;
    }

    using TransformPart = std::array<double, 3>;

    bool transform_parameter(U::UFunction* function, const U::TCHAR* name, int offset, U::UScriptStruct* type)
    {
        auto* field = parameter<U::FStructProperty>(function, name, offset, sizeof(TransformPart));
        return type && field && field->GetStruct().Get() == type;
    }

    bool callable(U::UFunction* function, U::UObject* object, int count, int size, int storage = 0)
    {
        auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
        return owner && live(object) && object->IsA(owner) && function->GetFunc() &&
            function->GetNumParms() == count && function->GetParmsSize() >= size &&
            function->GetParmsSize() <= (storage ? storage : size) &&
            function->HasAnyFunctionFlags(U::FUNC_Native) && !function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Static);
    }

    std::optional<TransformPart> component_transform(U::UObject* arrow, U::UFunction* getter, U::UScriptStruct* structure)
    {
        if (!callable(getter, arrow, 1, sizeof(TransformPart))) return {};
        auto* result = U::CastField<U::FStructProperty>(getter->GetReturnProperty());
        if (!structure || !result || result->GetArrayDim() != 1 || result->GetStruct().Get() != structure ||
            result->GetSize() != sizeof(TransformPart) || result->GetOffset_Internal() != 0) return {};
        TransformPart value{};
        arrow->ProcessEvent(getter, value.data());
        return std::ranges::all_of(value, [](double coordinate) {
            return std::isfinite(coordinate) && std::abs(coordinate) <= 100'000'000;
        }) ? std::optional{value} : std::nullopt;
    }

    std::optional<U::UObject*> object_result(U::UObject* receiver, U::UFunction* getter)
    {
        if (!callable(getter, receiver, 1, sizeof(U::UObject*))) return {};
        auto* result = U::CastField<U::FObjectProperty>(getter->GetReturnProperty());
        if (!result || result->GetArrayDim() != 1 || result->GetOffset_Internal() != 0 ||
            result->GetSize() != sizeof(U::UObject*)) return {};
        U::UObject* value{};
        receiver->ProcessEvent(getter, &value);
        return value;
    }

    bool teleport_arrival(U::UWorld* world, U::AActor* actor, U::UObject* player_controller,
        const TransformPart& position, const TransformPart& rotation,
        U::UScriptStruct* vector, U::UScriptStruct* rotator, std::string_view& diagnostic)
    {
        static U::FWeakObjectPtr teleport_cache, control_cache;
        auto* teleport = loaded<U::UFunction>(teleport_cache, STR("/Script/Engine.Actor:K2_TeleportTo"));
        auto* aim = loaded<U::UFunction>(control_cache, STR("/Script/Engine.Controller:SetControlRotation"));
        constexpr int transform_size = sizeof(TransformPart);
        constexpr int result_offset = 2 * transform_size;
        struct Parameters { TransformPart position, orientation; std::uint8_t moved{}; };
        diagnostic = "The stock arrival teleport schema did not match";
        if (!callable(teleport, actor, 3, result_offset + 1, sizeof(Parameters)) ||
            !transform_parameter(teleport, STR("DestLocation"), 0, vector) ||
            !transform_parameter(teleport, STR("DestRotation"), transform_size, rotator)) return false;
        auto* result = U::CastField<U::FBoolProperty>(teleport->GetReturnProperty());
        if (!result || result->GetArrayDim() != 1 || result->GetOffset_Internal() != result_offset ||
            result->GetSize() != 1) return false;
        diagnostic = "The stock arrival control rotation schema did not match";
        if (!callable(aim, player_controller, 1, transform_size) || aim->GetReturnProperty() ||
            !transform_parameter(aim, STR("NewRotation"), 0, rotator)) return false;
        Parameters parameters{position, rotation};
        const U::FWeakObjectPtr pawn{actor}, controller{player_controller};
        diagnostic = "The stock arrival teleport did not retain the destination pawn";
        actor->ProcessEvent(teleport, &parameters);
        if (!result->GetPropertyValueInContainer(&parameters) ||
            pawn.Get() != actor || controller.Get() != player_controller ||
            actor->GetWorld() != world || object_property(player_controller, STR("Pawn")) != actor)
            return false;
        auto control_rotation = rotation;
        player_controller->ProcessEvent(aim, control_rotation.data());
        return true;
    }

    std::optional<OpenLevel> open_level()
    {
        static U::FWeakObjectPtr statics_cache, statics_type_cache, function_cache, object_type_cache;
        auto* statics = loaded<U::UObject>(statics_cache, STR("/Script/Engine.Default__GameplayStatics"));
        auto* statics_type = loaded<U::UClass>(statics_type_cache, STR("/Script/Engine.GameplayStatics"));
        auto* function = loaded<U::UFunction>(function_cache, STR("/Script/Engine.GameplayStatics:OpenLevel"));
        auto* object_type = loaded<U::UClass>(object_type_cache, STR("/Script/CoreUObject.Object"));
        if (!statics || !statics_type || !statics->HasAnyFlags(U::RF_ClassDefaultObject) ||
            statics->GetClassPrivate() != statics_type || !function || !object_type ||
            function->GetOuterPrivate() != statics_type || !function->GetFunc() || !function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) ||
            function->HasAnyFunctionFlags(U::FUNC_Net) || function->GetNumParms() != 4 ||
            function->GetParmsSize() != sizeof(Parameters) || function->GetReturnProperty()) return {};

        auto* context = parameter<U::FObjectProperty>(function, STR("WorldContextObject"),
            offsetof(Parameters, context), sizeof(Parameters::context));
        auto* level = parameter<U::FNameProperty>(function, STR("LevelName"),
            offsetof(Parameters, level), sizeof(Parameters::level));
        auto* absolute = parameter<U::FBoolProperty>(function, STR("bAbsolute"),
            offsetof(Parameters, absolute), sizeof(Parameters::absolute));
        auto* options = parameter<U::FStrProperty>(function, STR("Options"),
            offsetof(Parameters, options), sizeof(Parameters::options));
        if (!context || context->GetPropertyClass().Get() != object_type || !level ||
            !absolute || !absolute->IsNativeBool() || absolute->GetByteOffset() != 0 || !options) return {};
        return OpenLevel{statics, function};
    }

    bool invoke_open_level(const OpenLevel& call, U::UObject* controller, const wchar_t* destination, bool listen)
    {
        const U::FName level{destination, U::FNAME_Add};
        if (level.IsNone()) return false;
        Parameters arguments{controller, level, true, U::FString{listen ? STR("listen") : STR("")}};
        call.statics->ProcessEvent(call.function, &arguments);
        return true;
    }

    // The ordinary bridge can return a disconnected guest or covered title.
    // Qualify the local controller without requiring a ready menu or a pawn.
    U::UWorld* local_controller_world(U::AActor* controller)
    {
        if (!live(controller)) return nullptr;
        static U::FWeakObjectPtr controller_cache, world_cache, instance_cache, player_cache;
        const auto* controller_type = loaded<U::UClass>(controller_cache,
            STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
        if (!controller_type || controller->GetClassPrivate() != controller_type) return nullptr;
        auto* destroyed = U::CastField<U::FBoolProperty>(controller->GetPropertyByNameInChain(STR("bActorIsBeingDestroyed")));
        auto* role = U::CastField<U::FByteProperty>(controller->GetPropertyByNameInChain(STR("Role")));
        if (!destroyed || destroyed->GetArrayDim() != 1 || destroyed->GetPropertyValueInContainer(controller) ||
            !role || role->GetArrayDim() != 1) return nullptr;
        const auto local_role = role->GetPropertyValueInContainer(controller);
        if (local_role != 2 && local_role != 3) return nullptr;

        auto* world = controller->GetWorld();
        const auto* world_type = loaded<U::UClass>(world_cache, STR("/Script/Engine.World"));
        if (!live(world) || !world_type || world->GetClassPrivate() != world_type ||
            !silverfish::world_path::object(std::wstring_view{world->GetPathName()})) return nullptr;

        auto* player = object_property(controller, STR("Player"));
        const auto* player_type = loaded<U::UClass>(player_cache, STR("/Script/Engine.LocalPlayer"));
        if (!live(player) || !player_type || !player->IsA(player_type) ||
            object_property(player, STR("PlayerController")) != controller) return nullptr;
        auto* instance = object_property(world, STR("OwningGameInstance"));
        const auto* instance_type = loaded<U::UClass>(instance_cache, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"));
        if (!live(instance) || !instance_type || instance->GetClassPrivate() != instance_type) return nullptr;
        auto* players = U::CastField<U::FArrayProperty>(instance->GetPropertyByNameInChain(STR("LocalPlayers")));
        auto* element = players ? U::CastField<U::FObjectProperty>(players->GetInner()) : nullptr;
        if (!players || players->GetArrayDim() != 1 || !element || element->GetArrayDim() != 1) return nullptr;
        U::FScriptArrayHelper locals(players, players->ContainerPtrToValuePtr<void>(instance));
        return locals.Num() == 1 && element->GetObjectPropertyValue(locals.GetRawPtr()) == player ? world : nullptr;
    }

    U::AActor* live_controller_wrapper(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!luaL_testudata(stack, 1, "AActor")) return nullptr;
        lua_getfield(stack, 1, "IsValid");
        if (!lua_iscfunction(stack, -1))
        {
            lua_pop(stack, 1);
            return nullptr;
        }
        lua_pushvalue(stack, 1);
        const bool valid = lua_pcall(stack, 1, 1, 0) == LUA_OK && lua_toboolean(stack, -1);
        lua_pop(stack, 1);
        return valid ? lua.get_userdata<RC::LuaType::AActor>(1, true).get_remote_cpp_object() : nullptr;
    }

    std::string_view lua_text(lua_State* stack, int index)
    {
        std::size_t length{};
        const auto* value = lua_tolstring(stack, index, &length);
        return {value, length};
    }

    bool loopback_endpoint(std::string_view level)
    {
        constexpr std::string_view address = "127.0.0.1:";
        if (!level.starts_with(address)) return false;
        const auto digits = level.substr(address.size());
        if (digits.empty() || digits.size() > 5) return false;
        std::uint16_t port{};
        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
        return error == std::errc{} && end == digits.data() + digits.size() && port != 0;
    }

    int lua_open_session_level(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto refuse = [stack](std::string_view reason) {
            lua_pushboolean(stack, false);
            lua_pushlstring(stack, reason.data(), reason.size());
            return 2;
        };
        if (!available() || lua_gettop(stack) != 4 || lua_type(stack, 2) != LUA_TSTRING || lua_type(stack, 3) != LUA_TSTRING)
            return refuse("The stock level travel request is unavailable");
        auto* controller = live_controller_wrapper(lua);
        auto* world = local_controller_world(controller);
        if (!world) return refuse("No current local player controller");

        const auto level = lua_text(stack, 2);
        const auto options = lua_text(stack, 3);
        const bool listen = options == "listen";
        if (listen ? (!silverfish::world_path::package(level) || level == title_map)
                   : (!options.empty() || (level != title_map && !loopback_endpoint(level))))
            return refuse("The stock level travel destination is unqualified");
        std::uint16_t port{};
        if (!lua_isnil(stack, 4))
        {
            int integral{};
            const auto requested = lua_tointegerx(stack, 4, &integral);
            if (!listen || lua_type(stack, 4) != LUA_TNUMBER || !integral || requested < 1 || requested > 65535)
                return refuse("Expected a private co-op listener port");
            port = static_cast<std::uint16_t>(requested);
        }

        const auto call = open_level();
        if (!call) return refuse("GameplayStatics is unavailable");
        const std::wstring destination{level.begin(), level.end()};
        if (port && !listener::arm_host(world, level, port))
            return refuse("The game could not reserve the requested private co-op listener");
        if (!invoke_open_level(*call, controller, destination.c_str(), listen))
        {
            if (port) listener::cancel_host(world, port);
            return refuse("The stock level travel request was refused");
        }
        lua_pushboolean(stack, true);
        return 1;
    }

    bool at_title(const title::Input& input)
    {
        const auto observation = title::observe(input);
        return observation && observation->ready() && observation->controller == input.controller;
    }

    std::optional<session::Snapshot> current_session(U::UWorld* world, U::UObject* controller, session::Seat seat)
    {
        if (!live(world) || !live(controller)) return {};
        const auto path = world->GetPathName();
        if (!silverfish::world_path::object(std::wstring_view{path})) return {};
        const auto map = RC::to_string(path.substr(0, path.find('.')));
        auto observation = session::observe(world, seat, map, false);
        if (!observation || observation->controller != controller) return {};
        return observation;
    }

    std::optional<session::Snapshot> current_stock_host(U::UWorld* world, U::UObject* controller, U::UObject* driver)
    {
        if (!driver) return {};
        auto observation = current_session(world, controller, session::Seat::host);
        if (!observation || observation->driver != driver) return {};
        static U::FWeakObjectPtr driver_cache;
        const auto* driver_type = loaded<U::UClass>(driver_cache, STR("/Script/OnlineSubsystemUtils.IpNetDriver"));
        if (!driver_type || driver->GetClassPrivate() != driver_type) return {};
        return observation;
    }

    struct EntranceAnchor
    {
        U::FWeakObjectPtr marker, arrow;
        U::UScriptStruct *vector{}, *rotator{};
        TransformPart position, rotation;
        std::string name;
        std::string_view placement;
    };

    std::optional<EntranceAnchor> visible_entrance(U::UWorld* world, std::string_view tag, std::string_view& diagnostic,
        std::string_view door_name = {}, bool discover_door = false)
    {
        const auto unavailable = [&](std::string_view reason) -> std::optional<EntranceAnchor> {
            diagnostic = reason;
            return {};
        };
        static U::FWeakObjectPtr marker_cache, arrow_cache, parent_cache, owner_cache;
        static U::FWeakObjectPtr location_cache, rotation_cache, vector_cache, rotator_cache;
        auto* marker_type = loaded<U::UClass>(marker_cache,
            STR("/Game/Classes/ScriptingActors/LevelExit_Spawn_BP.LevelExit_Spawn_BP_C"));
        auto* arrow_type = loaded<U::UClass>(arrow_cache, STR("/Script/Engine.ArrowComponent"));
        if (!marker_type || !arrow_type) return unavailable("entrance-unavailable");
        const auto entrance = RC::to_wstring(tag);
        const auto matches_tag = [&](U::AActor* candidate) {
            auto* property = U::CastField<U::FStrProperty>(candidate->GetPropertyByNameInChain(STR("EntranceTag")));
            if (!property || property->GetArrayDim() != 1) return false;
            const auto name = property->GetPropertyValueInContainer(candidate);
            return name.Len() == static_cast<int>(entrance.size()) && std::wstring_view{*name, entrance.size()} == entrance;
        };

        auto* parent_getter = loaded<U::UFunction>(parent_cache, STR("/Script/Engine.Actor:GetParentComponent"));
        auto* owner_getter = loaded<U::UFunction>(owner_cache, STR("/Script/Engine.ActorComponent:GetOwner"));
        std::optional<EntranceAnchor> anchor;
        const auto read_marker = [&](U::AActor* marker, U::AActor* door, U::UObject* component) {
            const U::FWeakObjectPtr marker_ref{marker}, door_ref{door};
            const auto parent = object_result(marker, parent_getter);
            if (!parent || *parent != component || marker_ref.Get() != marker)
                return unavailable(door ? "arrival-door-unavailable" : "entrance-not-standalone");
            auto* arrow = object_property(marker, STR("Arrow"));
            if (!live(arrow) || arrow->GetClassPrivate() != arrow_type || object_result(arrow, owner_getter) != marker)
                return unavailable("arrival-arrow-unavailable");

            const U::FWeakObjectPtr arrow_ref{arrow};
            auto* vector = loaded<U::UScriptStruct>(vector_cache, STR("/Script/CoreUObject.Vector"));
            auto* rotator = loaded<U::UScriptStruct>(rotator_cache, STR("/Script/CoreUObject.Rotator"));
            const auto position = component_transform(arrow, loaded<U::UFunction>(location_cache,
                STR("/Script/Engine.SceneComponent:K2_GetComponentLocation")), vector);
            const auto rotation = component_transform(arrow, loaded<U::UFunction>(rotation_cache,
                STR("/Script/Engine.SceneComponent:K2_GetComponentRotation")), rotator);
            if (!position || !rotation || arrow_ref.Get() != arrow || marker_ref.Get() != marker || door_ref.Get() != door)
                return unavailable("arrival-arrow-unavailable");
            auto* placed = door ? door : marker;
            const bool persistent = placed->GetOuterPrivate() == object_property(world, STR("PersistentLevel"));
            auto name = RC::to_utf8_string(placed->GetFullName());
            if (name.empty() || name.size() > 512 || name.find_first_of("\t\r\n") != name.npos)
                return unavailable("arrival-marker-name-unavailable");
            return std::optional{EntranceAnchor{marker_ref, arrow_ref, vector, rotator, *position, *rotation,
                std::move(name), persistent ? "arrow" : "streamed-arrow"}};
        };

        if (door_name.empty() && !discover_door)
        {
            diagnostic = "entrance-unavailable";
            std::vector<U::FWeakObjectPtr> candidates;
            U::FUObjectHashTables::Get().ForEachObjectOfClassIncludingDerived(marker_type, [&](U::UObjectBase* base) {
                auto* object = static_cast<U::UObject*>(base);
                if (live(object)) candidates.emplace_back(object);
            });
            for (const auto& reference : candidates)
            {
                auto* candidate = static_cast<U::AActor*>(reference.Get());
                if (!live(candidate) || !matches_tag(candidate) ||
                    !silverfish::native_zone::visible_actor_level(candidate, world)) continue;
                if (auto resolved = read_marker(candidate, nullptr, nullptr))
                {
                    if (anchor) return unavailable("duplicate-entrance-tag");
                    anchor = std::move(resolved);
                }
            }
        }
        else
        {
            diagnostic = "arrival-door-unavailable";
            static U::FWeakObjectPtr child_type_cache, door_type_cache;
            auto* component_type = loaded<U::UClass>(child_type_cache, STR("/Script/Engine.ChildActorComponent"));
            auto* door_type = loaded<U::UClass>(door_type_cache,
                STR("/Game/Classes/Actors/Dungeon_TransitionDoor_BP.Dungeon_TransitionDoor_BP_C"));
            if (!component_type || !door_type) return {};
            const auto find_marker = [&](U::AActor* candidate) -> std::optional<EntranceAnchor> {
                if (!live(candidate) || !candidate->HasAnyFlags(U::RF_WasLoaded) ||
                    !silverfish::native_zone::visible_actor_level(candidate, world)) return {};
                auto* owned = object_property(candidate, STR("LevelExit_Spawn_BP"));
                auto* child = U::Cast<U::AActor>(object_property(owned, STR("ChildActor")));
                if (!live(owned) || owned->GetClassPrivate() != component_type || owned->GetOuterPrivate() != candidate ||
                    object_result(owned, owner_getter) != candidate || !live(child) || !child->IsA(marker_type) ||
                    (!discover_door && child->GetClassPrivate() != marker_type) ||
                    child->GetLevel() != candidate->GetLevel() || !matches_tag(child)) return {};
                return read_marker(child, candidate, owned);
            };
            if (discover_door)
            {
                std::vector<U::FWeakObjectPtr> candidates;
                U::FUObjectHashTables::Get().ForEachObjectOfClassIncludingDerived(door_type, [&](U::UObjectBase* base) {
                    if (live(static_cast<U::UObject*>(base))) candidates.emplace_back(static_cast<U::UObject*>(base));
                });
                for (const auto& reference : candidates)
                {
                    if (auto resolved = find_marker(static_cast<U::AActor*>(reference.Get())))
                    {
                        if (anchor) return unavailable("duplicate-entrance-tag");
                        anchor = std::move(resolved);
                    }
                }
            }
            else
            {
                const auto path = world->GetPathName() + STR(":PersistentLevel.") + RC::to_wstring(door_name);
                auto* candidate = silverfish::loaded_objects::find<U::AActor>(path.c_str());
                if (live(candidate) && candidate->GetClassPrivate() == door_type &&
                    candidate->GetOuterPrivate() == object_property(world, STR("PersistentLevel")))
                    anchor = find_marker(candidate);
            }
        }
        return anchor;
    }

    bool connected_guest(U::UWorld* world, U::UObject* controller, const travel::GuestConnection& expected)
    {
        if (!live(expected.driver) || !live(expected.server)) return false;
        const auto observation = current_session(world, controller, session::Seat::guest);
        return observation && observation->driver == expected.driver && observation->server_connection == expected.server;
    }
}

travel::Prepared::Prepared(U::UWorld* world, U::UObject* controller, U::UObject* statics,
                           U::UObject* function, std::string_view destination, Kind kind, U::UObject* driver, U::UObject* server)
    : world_{world}, controller_{controller}, statics_{statics}, function_{function},
      driver_{driver}, server_{server}, destination_{destination.begin(), destination.end()}, kind_{kind}
{}

std::optional<travel::Prepared> travel::prepare(const title::Input& input, std::string_view map)
{
    if (!available() || !world_path::package(map) || map == title_map || !at_title(input)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{input.world, input.controller, call->statics, call->function, map, Prepared::Kind::host};
}

std::optional<travel::Prepared> travel::prepare_host_travel(U::UWorld* world, U::UObject* controller,
                                                            U::UObject* driver, std::string_view map)
{
    if (!available() || !world_path::package(map) || map == title_map) return {};
    const auto observation = current_stock_host(world, controller, driver);
    if (!observation || observation->map == map) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{world, controller, call->statics, call->function, map, Prepared::Kind::host_travel, driver};
}

std::optional<travel::Prepared> travel::prepare_guest(const title::Input& input, std::uint16_t loopback_port)
{
    if (!available() || !loopback_port || !at_title(input)) return {};
    const auto call = open_level();
    if (!call) return {};
    const auto endpoint = "127.0.0.1:" + std::to_string(loopback_port);
    return Prepared{input.world, input.controller, call->statics, call->function, endpoint, Prepared::Kind::guest};
}

std::optional<travel::Prepared> travel::prepare_pending_guest_return(const title::Input& input)
{
    if (!available() || !at_title(input)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{input.world, input.controller, call->statics, call->function, title_map, Prepared::Kind::pending_guest_return};
}

std::optional<travel::Prepared> travel::prepare_return(U::UWorld* world, U::UObject* controller)
{
    if (!available() || !current_session(world, controller, session::Seat::host)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{world, controller, call->statics, call->function, title_map, Prepared::Kind::host_return};
}

std::optional<travel::Prepared> travel::prepare_guest_return(U::UWorld* world, U::UObject* controller,
                                                            const GuestConnection& expected)
{
    if (!available() || !connected_guest(world, controller, expected)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{world, controller, call->statics, call->function, title_map,
                    Prepared::Kind::guest_return, expected.driver, expected.server};
}

std::optional<travel::GuestConnection> travel::observe_pending_guest(U::UPendingNetGame* pending)
{
    if (!available() || !pending) return {};
    auto* request = reinterpret_cast<U::UObject*>(pending);
    static U::FWeakObjectPtr pending_cache, driver_cache, connection_cache;
    const auto* pending_type = loaded<U::UClass>(pending_cache, STR("/Script/Engine.PendingNetGame"));
    const auto* driver_type = loaded<U::UClass>(driver_cache, STR("/Script/OnlineSubsystemUtils.IpNetDriver"));
    const auto* connection_type = loaded<U::UClass>(connection_cache, STR("/Script/Engine.NetConnection"));
    if (!live(request) || !pending_type || request->GetClassPrivate() != pending_type || !driver_type || !connection_type)
        return {};
    auto* driver = object_property(request, STR("NetDriver"));
    if (!live(driver) || driver->GetClassPrivate() != driver_type) return {};
    auto* server = object_property(driver, STR("ServerConnection"));
    if (!live(server) || !server->IsA(connection_type) || object_property(server, STR("Driver")) != driver) return {};
    return GuestConnection{driver, server};
}

bool travel::request(const Prepared& prepared)
{
    if (!available()) return false;
    auto* world = U::Cast<U::UWorld>(prepared.world_.Get());
    auto* controller = prepared.controller_.Get();
    auto* statics = prepared.statics_.Get();
    auto* function = U::Cast<U::UFunction>(prepared.function_.Get());
    if (!world || !controller || !statics || !function) return false;

    using Kind = Prepared::Kind;
    switch (prepared.kind_)
    {
    case Kind::host:
    case Kind::guest:
    case Kind::pending_guest_return:
        if (!at_title({world, controller, title::Phase::ready})) return false;
        break;
    case Kind::host_travel:
        if (!current_stock_host(world, controller, prepared.driver_.Get())) return false;
        break;
    case Kind::host_return:
        if (!current_session(world, controller, session::Seat::host)) return false;
        break;
    case Kind::guest_return:
        if (!connected_guest(world, controller, {prepared.driver_.Get(), prepared.server_.Get()})) return false;
        break;
    }

    const bool listen = prepared.kind_ == Kind::host || prepared.kind_ == Kind::host_travel;
    return invoke_open_level({statics, function}, controller, prepared.destination_.c_str(), listen);
}

static std::optional<travel::Arrival> place_qualified_arrival(const session::HostRoster& roster,
    std::string_view tag, std::string_view door, bool allow_stock_spawn, std::string_view& diagnostic,
    bool discover_door = false)
{
    using travel::Arrival;
    diagnostic = "The destination listen seat could not place the travelling host";
    if (!available() || tag.empty() || tag.size() > 64 || tag == "None" ||
        !current_stock_host(roster.world, roster.controller, roster.driver)) return {};
    session::Pawn local;
    if (object_property(roster.controller, STR("Pawn")) != roster.pawn ||
        !session::read_pawn(roster.world, roster.pawn, false, local)) return {};
    const auto fallback = [&](std::string_view reason) -> std::optional<Arrival> {
        diagnostic = reason;
        if (!allow_stock_spawn || roster.pawn_name.empty()) return {};
        return Arrival{roster.pawn_name, "stock-spawn:" + std::string{reason}, {local.x, local.y, local.z}};
    };

    auto anchor = visible_entrance(roster.world, tag, diagnostic, door, discover_door);
    if (!anchor && discover_door && diagnostic == "arrival-door-unavailable")
        anchor = visible_entrance(roster.world, tag, diagnostic);
    if (!anchor)
    {
        if (diagnostic == "arrival-marker-name-unavailable") return {};
        return fallback(diagnostic);
    }
    if (!teleport_arrival(roster.world, roster.pawn, roster.controller, anchor->position, anchor->rotation,
            anchor->vector, anchor->rotator, diagnostic)) return {};
    diagnostic = "The stock arrival teleport did not reach the entrance marker";
    if (!session::read_pawn(roster.world, roster.pawn, false, local)) return {};
    const double x = local.x - anchor->position[0], y = local.y - anchor->position[1], z = local.z - anchor->position[2];
    if (x * x + y * y + z * z > 200.0 * 200.0) return {};
    return Arrival{anchor->name, std::string{anchor->placement}, {local.x, local.y, local.z}};
}

std::optional<travel::Arrival> travel::place_overlap_arrival(const session::HostRoster& roster,
    std::string_view tag, bool allow_stock_spawn, std::string_view& diagnostic)
{
    return place_qualified_arrival(roster, tag, {}, allow_stock_spawn, diagnostic);
}

std::optional<travel::Arrival> travel::place_door_arrival(const session::HostRoster& roster,
    std::string_view tag, std::string_view door, std::string_view& diagnostic)
{
    if (door.empty() || door.size() > 96)
    {
        diagnostic = "arrival-door-unavailable";
        return {};
    }
    return place_qualified_arrival(roster, tag, door, false, diagnostic);
}

std::optional<travel::Arrival> travel::place_discovered_door_arrival(const session::HostRoster& roster,
    std::string_view tag, bool allow_stock_spawn, std::string_view& diagnostic)
{
    return place_qualified_arrival(roster, tag, {}, allow_stock_spawn, diagnostic, true);
}

std::optional<travel::Arrival> travel::warp_entrance_party(const session::HostRoster& roster, std::string_view tag,
    bool inspect_only, std::string_view& diagnostic)
{
    diagnostic = "scripted_travel_warp_roster_unavailable";
    if (!available() || !current_stock_host(roster.world, roster.controller, roster.driver) ||
        roster.guests.size() > session::resident_party_guest_limit) return {};
    const auto anchor = visible_entrance(roster.world, tag, diagnostic);
    if (!anchor)
    {
        diagnostic = "scripted_travel_warp_marker_unavailable";
        return {};
    }
    return warp_stock_party(roster, {anchor->marker, anchor->arrow, anchor->position, anchor->rotation,
        anchor->name, anchor->placement}, inspect_only, diagnostic);
}

static std::optional<travel::Arrival> warp_qualified_party(const session::HostRoster& roster,
    const travel::StockMarker& anchor, bool inspect_only, bool matrix, std::string_view& diagnostic,
    const session::RosterMember* returning = nullptr)
{
    using travel::Arrival;
    diagnostic = "scripted_travel_warp_roster_unavailable";
    if (!available() || !current_stock_host(roster.world, roster.controller, roster.driver) ||
        roster.guests.size() > session::resident_party_guest_limit) return {};
    const auto marker_current = [&] {
        if (matrix || returning) return current_stock_host(roster.world, roster.controller, roster.driver).has_value();
        auto* actor = U::Cast<U::AActor>(anchor.actor.Get());
        return live(actor) && live(anchor.anchor.Get()) &&
            silverfish::native_zone::visible_actor_level(actor, roster.world);
    };
    if (!marker_current())
    {
        diagnostic = "scripted_travel_warp_marker_unavailable";
        return {};
    }
    static U::FWeakObjectPtr vector_cache, rotator_cache;
    auto* vector = loaded<U::UScriptStruct>(vector_cache, STR("/Script/CoreUObject.Vector"));
    auto* rotator = loaded<U::UScriptStruct>(rotator_cache, STR("/Script/CoreUObject.Rotator"));
    static U::FWeakObjectPtr location_cache, rotation_cache, control_read_cache, control_write_cache;
    static U::FWeakObjectPtr stop_cache, update_cache, client_cache;
    auto* location = loaded<U::UFunction>(location_cache, STR("/Script/Engine.Actor:K2_GetActorLocation"));
    auto* rotation = loaded<U::UFunction>(rotation_cache, STR("/Script/Engine.Actor:K2_GetActorRotation"));
    auto* control_read = loaded<U::UFunction>(control_read_cache, STR("/Script/Engine.Controller:GetControlRotation"));
    auto* control_write = loaded<U::UFunction>(control_write_cache, STR("/Script/Engine.Controller:SetControlRotation"));
    auto* stop = loaded<U::UFunction>(stop_cache, STR("/Script/Engine.MovementComponent:StopMovementImmediately"));
    auto* update = loaded<U::UFunction>(update_cache, STR("/Script/Engine.Actor:ForceNetUpdate"));
    auto* client = loaded<U::UFunction>(client_cache, STR("/Script/Engine.Controller:ClientSetLocation"));
    auto orientation = anchor.rotation;
    if (returning)
    {
        const auto local = component_transform(roster.controller, control_read, rotator);
        if (!local) return {};
        orientation = {0., (*local)[1], 0.};
    }
    struct ClientPoint { TransformPart location, rotation; };
    constexpr auto size = sizeof(TransformPart);
    constexpr auto client_flags = U::FUNC_Native | U::FUNC_Net | U::FUNC_NetReliable | U::FUNC_NetClient;
    auto* client_owner = client ? U::Cast<U::UClass>(client->GetOuterPrivate()) : nullptr;
    if (!roster.guests.empty() &&
        (!client_owner || !client->GetFunc() || !client->HasAllFunctionFlags(client_flags) ||
         client->HasAnyFunctionFlags(U::FUNC_Static | U::FUNC_NetServer | U::FUNC_NetMulticast) ||
         client->GetNumParms() != 2 || client->GetParmsSize() != sizeof(ClientPoint) || client->GetReturnProperty() ||
         !transform_parameter(client, STR("NewLocation"), 0, vector) ||
         !transform_parameter(client, STR("NewRotation"), size, rotator)))
    {
        diagnostic = "scripted_travel_warp_client_shape_unavailable";
        return {};
    }

    struct Traveller
    {
        U::FWeakObjectPtr pawn, controller, save, movement, connection;
        TransformPart start, facing, look, placed;
        bool remote;
    };
    std::vector<Traveller> members;
    members.reserve(1 + roster.guests.size());
    std::vector<TransformPart> occupied;
    const U::FWeakObjectPtr world{roster.world}, driver{roster.driver};
    const auto member_current = [&](const Traveller& member) {
        auto* avatar = U::Cast<U::AActor>(member.pawn.Get());
        auto* controller = member.controller.Get();
        auto* member_connection = member.connection.Get();
        return world.Get() == roster.world && driver.Get() == roster.driver &&
            object_property(roster.world, STR("NetDriver")) == roster.driver &&
            live(avatar) && live(controller) && live(member.save.Get()) && live(member.movement.Get()) &&
            avatar->GetWorld() == roster.world && object_property(controller, STR("Pawn")) == avatar &&
            object_property(avatar, STR("Controller")) == controller && object_property(avatar, STR("Save")) == member.save.Get() &&
            object_property(avatar, STR("CharacterMovement")) == member.movement.Get() &&
            (!member.remote || (live(member_connection) && object_property(controller, STR("Player")) == member_connection &&
                object_property(member_connection, STR("Driver")) == roster.driver &&
                object_property(member_connection, STR("PlayerController")) == controller));
    };
    const auto collect = [&](U::AActor* pawn, U::UObject* controller, U::UObject* connection) {
        const auto start = component_transform(pawn, location, vector);
        const auto facing = component_transform(pawn, rotation, rotator);
        const auto look = component_transform(controller, control_read, rotator);
        auto* movement = object_property(pawn, STR("CharacterMovement"));
        auto* save = object_property(pawn, STR("Save"));
        if (!start || !facing || !look || !live(movement) || movement->GetOuterPrivate() != pawn ||
            object_property(pawn, STR("HeldObject")) ||
            !callable(control_write, controller, 1, size) || !transform_parameter(control_write, STR("NewRotation"), 0, rotator) ||
            !callable(stop, movement, 0, 0) || !callable(update, pawn, 0, 0) ||
            (connection && (!live(connection) || !controller->IsA(client_owner)))) return false;
        Traveller member{pawn, controller, save, movement, connection, *start, *facing, *look, {}, connection != nullptr};
        if (!member_current(member)) return false;
        members.push_back(std::move(member));
        return true;
    };
    diagnostic = "scripted_travel_warp_roster_unavailable";
    const auto distance_squared = [](const TransformPart& left, const TransformPart& right) {
        const auto x = left[0] - right[0], y = left[1] - right[1], z = left[2] - right[2];
        return x * x + y * y + z * z;
    };
    if (returning)
    {
        if (!collect(returning->pawn, returning->controller, returning->connection)) return {};
        if (distance_squared(members.front().start, anchor.position) <= 300. * 300.)
            return Arrival{anchor.name, std::string{anchor.placement}, members.front().start};
        const auto add_occupied = [&](U::AActor* pawn) {
            if (auto position = component_transform(pawn, location, vector)) occupied.push_back(*position);
        };
        add_occupied(roster.pawn);
        for (const auto& guest : roster.guests)
            if (&guest != returning && guest.state == session::RosterMemberState::ready) add_occupied(guest.pawn);
    }
    else
    {
        if (!collect(roster.pawn, roster.controller, nullptr)) return {};
        for (const auto& guest : roster.guests)
            if (guest.state != session::RosterMemberState::ready || !guest.connection ||
                !collect(guest.pawn, guest.controller, guest.connection)) return {};
        if (std::ranges::any_of(members, [&](const auto& member) {
                return distance_squared(member.start, members.front().start) > 1500. * 1500.;
            }))
        {
            diagnostic = "scripted_travel_warp_regroup_required";
            return {};
        }
    }
    if (inspect_only) return Arrival{anchor.name, std::string{anchor.placement}, anchor.position};

    constexpr std::array offsets{std::array{0., 0.}, std::array{140., 0.}, std::array{-140., 0.},
        std::array{0., 140.}, std::array{0., -140.}, std::array{140., 140.}, std::array{-140., -140.}};
    constexpr std::array heights{0., 50., 100.};
    const auto rise = std::span{heights}.first(returning || anchor.placement == "alternate" ? heights.size() : 1);
    const double facing = orientation[1] * std::numbers::pi / 180.;
    const auto mover = [&](Traveller& member, const TransformPart& point, const TransformPart& facing) {
        auto* pawn = U::Cast<U::AActor>(member.pawn.Get());
        auto* controller = member.controller.Get();
        return member_current(member) && teleport_arrival(roster.world, pawn, controller, point, facing,
            vector, rotator, diagnostic);
    };
    const auto rollback = [&](std::size_t attempted) -> std::optional<Arrival> {
        bool restored = true;
        for (auto& member : std::span{members}.first(attempted) | std::views::reverse)
        {
            if (!member_current(member))
            {
                restored = false;
                continue;
            }
            const auto at = component_transform(member.pawn.Get(), location, vector);
            const auto orientation = component_transform(member.pawn.Get(), rotation, rotator);
            if (!at || !orientation ||
                ((distance_squared(member.start, *at) > 4. || distance_squared(member.facing, *orientation) > 1.) &&
                    !mover(member, member.start, member.facing)))
            {
                restored = false;
                continue;
            }
            if (member_current(member)) member.controller.Get()->ProcessEvent(control_write, member.look.data());
            const auto after = component_transform(member.pawn.Get(), location, vector);
            restored &= member_current(member) && after && distance_squared(member.start, *after) <= 4.;
        }
        diagnostic = restored ? "scripted_travel_warp_blocked" : "mutation_unverified_scripted_travel_warp";
        return {};
    };
    for (std::size_t index = 0; index < members.size(); ++index)
    {
        auto& member = members[index];
        bool placed{};
        // The party leader already occupied the center when this arrival was
        // recorded. Returning guests start with offset points around it.
        const auto points = returning ? std::span{offsets}.subspan(1)
            : std::span{offsets}.first(index == 0 && anchor.exact_host_anchor ? 1 : offsets.size());
        for (const auto& offset : points)
        {
            auto point = anchor.position;
            point[0] += std::cos(facing) * offset[0] - std::sin(facing) * offset[1];
            point[1] += std::sin(facing) * offset[0] + std::cos(facing) * offset[1];
            const auto separated = [&](const TransformPart& candidate) {
                return std::ranges::none_of(occupied, [&](const auto& prior) {
                    return distance_squared(prior, candidate) < 90. * 90.;
                }) && std::ranges::none_of(std::span{members}.first(index), [&](const auto& prior) {
                    return distance_squared(prior.placed, candidate) < 90. * 90.;
                });
            };
            for (double height : rise)
            {
                point[2] = anchor.position[2] + height;
                if (!separated(point) || !mover(member, point, orientation)) continue;
                const auto at = component_transform(member.pawn.Get(), location, vector);
                if (!at || !member_current(member)) return rollback(index + 1);
                if (distance_squared(*at, point) > 55. * 55. || !separated(*at)) continue;
                if (matrix && index == 0)
                {
                    const auto look = component_transform(member.controller.Get(), control_read, rotator);
                    for (std::size_t axis = 0; axis < 3; ++axis)
                        if (!look || std::abs((*at)[axis] - point[axis]) > (axis == 2 ? 25. : 2.) ||
                            std::abs(std::remainder((*look)[axis] - orientation[axis], 360.)) > .05)
                            return rollback(index + 1);
                }
                member.placed = *at;
                placed = true;
                break;
            }
            if (placed) break;
        }
        if (!placed) return rollback(index + 1);
    }
    if (!marker_current() ||
        !std::ranges::all_of(members, member_current)) return rollback(members.size());

    for (const auto& member : members)
    {
        if (!member_current(member)) return rollback(members.size());
        member.movement.Get()->ProcessEvent(stop, nullptr);
        if (!member_current(member)) return rollback(members.size());
        member.pawn.Get()->ProcessEvent(update, nullptr);
    }
    if (!std::ranges::all_of(members, member_current)) return rollback(members.size());

    // Publish the owning client's stock controller move only after all server
    // bodies have reached a verified destination in the unchanged world.
    for (const auto& member : members)
    {
        if (!member.remote) continue;
        if (!member_current(member))
        {
            diagnostic = "mutation_unverified_scripted_travel_warp";
            return {};
        }
        ClientPoint message{member.placed, orientation};
        member.controller.Get()->ProcessEvent(client, &message);
    }
    diagnostic = {};
    return Arrival{anchor.name, std::string{anchor.placement}, members.front().placed};
}

std::optional<travel::Arrival> travel::warp_stock_party(const session::HostRoster& roster, const StockMarker& anchor,
    bool inspect_only, std::string_view& diagnostic)
{
    return warp_qualified_party(roster, anchor, inspect_only, false, diagnostic);
}

bool travel::place_returning_guest(const session::HostRoster& roster, const Arrival& arrival,
    std::string_view pawn, std::string_view& diagnostic)
{
    const auto guest = std::ranges::find(roster.guests, pawn, &session::RosterMember::pawn_name);
    if (guest == roster.guests.end() || guest->state != session::RosterMemberState::ready || !guest->connection)
    {
        diagnostic = "guest_arrival_pawn_unavailable";
        return false;
    }
    const StockMarker anchor{{}, {}, arrival.position, {}, arrival.actor, arrival.placement};
    return warp_qualified_party(roster, anchor, false, false, diagnostic, &*guest).has_value();
}

bool travel::place_joining_guest(const session::HostRoster& roster, std::string_view pawn,
    std::string_view& diagnostic)
{
    if (!current_stock_host(roster.world, roster.controller, roster.driver) || !live(roster.pawn))
    {
        diagnostic = "guest_join_anchor_unavailable";
        return false;
    }
    auto* movement = object_property(roster.pawn, STR("CharacterMovement"));
    auto* mode = live(movement) ? U::CastField<U::FByteProperty>(
        movement->GetPropertyByNameInChain(STR("MovementMode"))) : nullptr;
    const auto locomotion = mode && mode->GetArrayDim() == 1 ? mode->GetPropertyValueInContainer(movement) : 0;
    // Unreal's walking and nav-walking modes qualify an anchor at the host's feet.
    if (locomotion != 1 && locomotion != 2)
    {
        diagnostic = "guest_join_host_not_grounded";
        return false;
    }
    const auto here = roster.pawn->K2_GetActorLocation();
    const TransformPart position{here.X(), here.Y(), here.Z()};
    if (!std::ranges::all_of(position, [](double value) { return std::isfinite(value) && std::abs(value) <= 1.e8; }))
    {
        diagnostic = "guest_join_anchor_unavailable";
        return false;
    }
    return place_returning_guest(roster, Arrival{roster.pawn_name, "host", position}, pawn, diagnostic);
}

std::optional<travel::Arrival> travel::warp_matrix_party(const session::HostRoster& roster,
    const std::array<double, 3>& position, const std::array<double, 3>& rotation,
    bool inspect_only, std::string_view& diagnostic)
{
    if (!std::ranges::all_of(position, [](double value) { return std::isfinite(value) && std::abs(value) <= 1.e8; }) ||
        !std::ranges::all_of(rotation, [](double value) { return std::isfinite(value) && std::abs(value) <= 360.; }))
    {
        diagnostic = "matrix_anchor_transform_invalid";
        return {};
    }
    return warp_qualified_party(roster, {{}, {}, position, rotation, "Matrix", "matrix", true},
        inspect_only, true, diagnostic);
}

std::optional<travel::StockMarker> travel::resolve_player_start(const session::HostRoster& roster,
    std::string_view name, std::string_view& diagnostic)
{
    constexpr std::string_view prefix = "PlayerStart_";
    diagnostic = "stock_player_start_unavailable";
    if (!available() || !name.starts_with(prefix) || name.size() <= prefix.size() || name.size() > 24 ||
        !std::ranges::all_of(name.substr(prefix.size()), [](char digit) { return digit >= '0' && digit <= '9'; }) ||
        !current_stock_host(roster.world, roster.controller, roster.driver)) return {};
    static U::FWeakObjectPtr start_cache, vector_cache, rotator_cache, location_cache, rotation_cache;
    auto* start_type = loaded<U::UClass>(start_cache, STR("/Script/Engine.PlayerStart"));
    const auto path = roster.world->GetPathName() + STR(":PersistentLevel.") + RC::to_wstring(name);
    auto* marker = silverfish::loaded_objects::find<U::UObject>(path.c_str());
    if (!live(marker) || !start_type || !marker->IsA(start_type) ||
        marker->GetOuterPrivate() != object_property(roster.world, STR("PersistentLevel")) ||
        static_cast<U::AActor*>(marker)->GetWorld() != roster.world) return {};
    const U::FWeakObjectPtr marker_ref{marker};
    auto* vector = loaded<U::UScriptStruct>(vector_cache, STR("/Script/CoreUObject.Vector"));
    auto* rotator = loaded<U::UScriptStruct>(rotator_cache, STR("/Script/CoreUObject.Rotator"));
    const auto position = component_transform(marker,
        loaded<U::UFunction>(location_cache, STR("/Script/Engine.Actor:K2_GetActorLocation")), vector);
    const auto rotation = component_transform(marker,
        loaded<U::UFunction>(rotation_cache, STR("/Script/Engine.Actor:K2_GetActorRotation")), rotator);
    if (!position || !rotation || marker_ref.Get() != marker ||
        object_property(roster.controller, STR("Pawn")) != roster.pawn) return {};
    const auto full_name = RC::to_utf8_string(marker->GetFullName());
    if (full_name.empty() || full_name.size() > 512 || full_name.find_first_of("\t\r\n") != full_name.npos) return {};
    return StockMarker{marker_ref, marker_ref, *position, *rotation, full_name, "player_start", true};
}

std::optional<travel::Arrival> travel::place_player_start_arrival(const session::HostRoster& roster,
    std::string_view name, std::string_view& diagnostic)
{
    const auto marker = resolve_player_start(roster, name, diagnostic);
    if (!marker) return {};
    static U::FWeakObjectPtr vector_cache, rotator_cache;
    auto* vector = loaded<U::UScriptStruct>(vector_cache, STR("/Script/CoreUObject.Vector"));
    auto* rotator = loaded<U::UScriptStruct>(rotator_cache, STR("/Script/CoreUObject.Rotator"));
    if (!teleport_arrival(roster.world, roster.pawn, roster.controller, marker->position, marker->rotation,
        vector, rotator, diagnostic)) return {};
    diagnostic = "stock_player_start_placement_unverified";
    session::Pawn local;
    if (!session::read_pawn(roster.world, roster.pawn, false, local)) return {};
    const double x = local.x - marker->position[0], y = local.y - marker->position[1], z = local.z - marker->position[2];
    if (x * x + y * y + z * z > 200.0 * 200.0) return {};
    return Arrival{marker->name, std::string{marker->placement}, {local.x, local.y, local.z}};
}

bool travel::request_guest_source_title(U::UWorld* world, U::UObject* instance)
{
    if (!available() || !live(world) || !live(instance) || object_property(world, STR("OwningGameInstance")) != instance)
        return false;
    const auto call = open_level();
    return call && invoke_open_level(*call, world, STR("/Game/Classes/Maps/MainMenu_P"), false);
}

bool travel::request_local_title(U::UWorld* world, U::UObject* controller)
{
    if (!available() || !world || !live(controller) || local_controller_world(U::Cast<U::AActor>(controller)) != world)
        return false;
    const auto call = open_level();
    return call && invoke_open_level(*call, controller, STR("/Game/Classes/Maps/MainMenu_P"), false);
}

void travel::register_lua(Lua& lua)
{
    lua.register_function("SilverfishOpenNativeSessionLevel", lua_open_session_level);
}
