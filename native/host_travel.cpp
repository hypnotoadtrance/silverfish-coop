#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"
#include "world_path.hpp"

#include <charconv>
#include <cstddef>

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
        auto* value = U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
        cache = value;
        return value;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* field = U::CastField<T>(function->GetPropertyByNameInChain(name));
        return field && field->GetArrayDim() == 1 && field->HasAnyPropertyFlags(U::CPF_Parm) &&
            !field->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) && field->GetSize() == size &&
            field->GetOffset_Internal() == offset ? field : nullptr;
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
