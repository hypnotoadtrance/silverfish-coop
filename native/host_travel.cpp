#include "host_travel.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"
#include "world_path.hpp"

#include <cstddef>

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

    const U::FName map{prepared.destination_.c_str(), U::FNAME_Add};
    if (map.IsNone()) return false;
    const bool listen = prepared.kind_ == Kind::host || prepared.kind_ == Kind::host_travel;
    Parameters arguments{controller, map, true, U::FString{listen ? STR("listen") : STR("")}};
    statics->ProcessEvent(function, &arguments);
    return true;
}
