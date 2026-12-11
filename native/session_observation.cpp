#include "session_observation.hpp"
#include "world_path.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <utility>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace session = silverfish::session_observation;
    using Lua = RC::LuaMadeSimple::Lua;

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto net_driver_path = STR("/Script/Engine.NetDriver");
    constexpr auto net_connection_path = STR("/Script/Engine.NetConnection");
    constexpr std::string_view title = "/Game/Classes/Maps/MainMenu_P";
    constexpr int max_players = 16;
    constexpr int max_roster_connections = static_cast<int>(session::host_roster_limit);

    struct PhaseOwner
    {
        session::Role role{};
        std::string expected_map;
        std::optional<std::uint16_t> listen_port;
        bool leaving{}, was_connected{};

        session::PhaseScope scope() const { return {role, expected_map, listen_port, leaving}; }

        void title_idle()
        {
            role = session::Role::idle;
            listen_port.reset();
        }
    };

    std::atomic<std::uint64_t> phase_generation{};

    PhaseOwner& phase_owner()
    {
        thread_local PhaseOwner owner;
        thread_local std::uint64_t generation{};
        const auto current = phase_generation.load(std::memory_order_acquire);
        if (generation != current)
        {
            owner = {};
            generation = current;
        }
        return owner;
    }

    constexpr std::array phase_actions{
        std::pair{"host", session::PhaseAction::host},
        std::pair{"join", session::PhaseAction::join},
        std::pair{"host_travel", session::PhaseAction::host_travel},
        std::pair{"leave", session::PhaseAction::leave},
        std::pair{"title_idle", session::PhaseAction::title_idle},
    };

    constexpr std::array role_names{"idle", "host", "client"};
    constexpr std::array phase_names{"opening", "ready", "hosting", "joining", "connected", "disconnected", "leaving"};

    std::string_view stack_text(lua_State* stack, int index)
    {
        std::size_t length{};
        const auto* text = lua_tolstring(stack, index, &length);
        return {text, length};
    }

    void push_phase_scope(const Lua& lua, const session::PhaseScope& scope)
    {
        auto* stack = lua.get_lua_state();
        if (scope.expected_map.empty()) lua_pushnil(stack);
        else lua.set_string(scope.expected_map);
        if (scope.listen_port) lua_pushinteger(stack, *scope.listen_port);
        else lua_pushnil(stack);
        lua.set_bool(scope.leaving);
    }

    int lua_update_phase(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 3 || lua_type(stack, 1) != LUA_TSTRING) return 0;
        const auto name = stack_text(stack, 1);
        const auto found = std::ranges::find_if(phase_actions, [name](const auto& entry) { return entry.first == name; });
        if (found == phase_actions.end()) return 0;
        const auto action = found->second;
        const bool needs_map = action == session::PhaseAction::host || action == session::PhaseAction::host_travel;
        if (needs_map ? lua_type(stack, 2) != LUA_TSTRING : !lua_isnil(stack, 2)) return 0;
        std::optional<std::uint16_t> port;
        if (!lua_isnil(stack, 3))
        {
            if (action != session::PhaseAction::host || !lua_isinteger(stack, 3)) return 0;
            const auto value = lua_tointeger(stack, 3);
            if (value < 1 || value > 65535) return 0;
            port = static_cast<std::uint16_t>(value);
        }
        const auto scope = session::update_phase(action, needs_map ? stack_text(stack, 2) : std::string_view{}, port);
        if (!scope) return 0;
        lua.set_string(role_names[static_cast<std::size_t>(scope->role)]);
        push_phase_scope(lua, *scope);
        return 4;
    }

    int lua_observe_phase(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto count = lua_gettop(stack);
        if (!U::IsInGameThreadRaw() || (count != 5 && count != 6) || lua_type(stack, 1) != LUA_TSTRING) return 0;
        for (int index = 2; index <= count; ++index)
            if (!lua_isboolean(stack, index)) return 0;
        const auto flag = [stack](int index) { return lua_toboolean(stack, index) != 0; };
        const auto result = session::observe_phase({stack_text(stack, 1), flag(2), flag(3), flag(4), flag(5),
            flag(count == 6 ? 6 : 2)});
        if (!result) return 0;
        lua.set_string(role_names[static_cast<std::size_t>(result->scope.role)]);
        lua.set_string(phase_names[static_cast<std::size_t>(result->phase)]);
        push_phase_scope(lua, result->scope);
        return 5;
    }

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    template <typename Wrapper>
    auto live_wrapper(const Lua& lua, int index, const char* type)
    {
        using Object = decltype(lua.get_userdata<Wrapper>(index, true).get_remote_cpp_object());
        auto* stack = lua.get_lua_state();
        if (!luaL_testudata(stack, index, type)) return Object{};
        lua_getfield(stack, index, "IsValid");
        if (!lua_iscfunction(stack, -1))
        {
            lua_pop(stack, 1);
            return Object{};
        }
        lua_pushvalue(stack, index);
        const bool valid = lua_pcall(stack, 1, 1, 0) == LUA_OK && lua_toboolean(stack, -1);
        lua_pop(stack, 1);
        return valid ? lua.get_userdata<Wrapper>(index, true).get_remote_cpp_object() : Object{};
    }

    int lua_observe_host_roster(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto unavailable = [stack](std::string_view reason) {
            lua_pushnil(stack);
            lua_pushlstring(stack, reason.data(), reason.size());
            return 2;
        };
        if (!available() || lua_gettop(stack) != 5) return unavailable("reflection_unavailable");
        if (lua_type(stack, 2) != LUA_TSTRING) return unavailable("host_unavailable");
        auto* world = live_wrapper<RC::LuaType::UWorld>(lua, 1, "UWorld");
        auto* controller = live_wrapper<RC::LuaType::AActor>(lua, 3, "AActor");
        auto* pawn = live_wrapper<RC::LuaType::AActor>(lua, 4, "AActor");
        if (!world || !controller || !pawn) return unavailable("host_unavailable");

        int integral{};
        const auto count = lua_tointegerx(stack, 5, &integral);
        if (lua_type(stack, 5) != LUA_TNUMBER || !integral || count < 0 || count > max_roster_connections)
            return unavailable("connection_count_unqualified");
        const auto result = session::observe_host_roster(world, stack_text(stack, 2), controller, pawn, static_cast<int>(count));
        if (!result.roster) return unavailable(result.reason);
        const auto& roster = *result.roster;

        const auto address_field = [stack](const char* name, const U::UObject* object) {
            lua_pushinteger(stack, static_cast<lua_Integer>(reinterpret_cast<std::uintptr_t>(object)));
            lua_setfield(stack, -2, name);
        };
        const auto text_field = [stack](const char* name, std::string_view value) {
            lua_pushlstring(stack, value.data(), value.size());
            lua_setfield(stack, -2, name);
        };
        lua_createtable(stack, 0, 4);
        address_field("world", roster.world);
        address_field("driver", roster.driver);
        text_field("driver_name", roster.driver_name);
        lua_createtable(stack, static_cast<int>(roster.guests.size()), 0);
        lua_Integer index{1};
        for (const auto& guest : roster.guests)
        {
            const bool ready = guest.state == session::RosterMemberState::ready;
            lua_createtable(stack, 0, ready ? 6 : 5);
            address_field("address", guest.connection);
            text_field("name", guest.connection_name);
            text_field("status", ready ? "ready" : "joining");
            text_field("controller", guest.controller_name.empty() ? "-" : std::string_view{guest.controller_name});
            text_field("pawn", guest.pawn_name.empty() ? "-" : std::string_view{guest.pawn_name});
            if (ready && guest.pawn)
            {
                RC::LuaType::auto_construct_object(lua, guest.pawn);
                lua_setfield(stack, -2, "pawn_object");
            }
            lua_rawseti(stack, -2, index++);
        }
        lua_setfield(stack, -2, "guests");
        return 1;
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    U::UClass* loaded_class(const U::TCHAR* path)
    {
        return U::Cast<U::UClass>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    U::UClass* cached_class(U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        if (auto* type = cache.Get()) return static_cast<U::UClass*>(type);
        auto* type = loaded_class(path);
        cache = type;
        return type;
    }

    std::string stock_world_map(U::UWorld* world)
    {
        if (!live(world)) return {};
        static U::FWeakObjectPtr world_class;
        const auto* type = cached_class(world_class, STR("/Script/Engine.World"));
        if (!type || world->GetClassPrivate() != type) return {};
        const auto path = world->GetPathName();
        if (!silverfish::world_path::object(std::wstring_view{path})) return {};
        return RC::to_string(path.substr(0, path.find('.')));
    }

    template <typename Property>
    Property* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<Property>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object_value(U::FObjectProperty* property, const void* container)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(container));
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? object_value(property, object) : nullptr;
    }

    U::FObjectProperty* array_element(U::FArrayProperty* property)
    {
        auto* element = property ? U::CastField<U::FObjectProperty>(property->GetInner()) : nullptr;
        return element && element->GetArrayDim() == 1 ? element : nullptr;
    }

    bool member_connection(U::UObject* connection, const U::UClass* type, U::UObject* driver)
    {
        return live(connection) && connection->IsA(type) && object_field(connection, STR("Driver")) == driver;
    }

    bool false_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property && !property->GetPropertyValueInContainer(object);
    }

    U::UClass* stock_pawn_class()
    {
        static U::FWeakObjectPtr type;
        return cached_class(type, pawn_path);
    }

    bool read_stock_pawn(U::UWorld* world, U::AActor* actor, bool read_health, session::Pawn& result)
    {
        struct Schema
        {
            U::FWeakObjectPtr pawn_class, save_class;
            U::FBoolProperty* destroyed{};
            U::FByteProperty* role{};
            U::FDoubleProperty* maximum{};
            U::FObjectProperty* save{};
            U::FDoubleProperty* health{};
        };
        static Schema schema;
        auto* pawn_class = stock_pawn_class();
        if (!pawn_class || !live(actor) || actor->GetClassPrivate() != pawn_class || actor->GetWorld() != world)
            return false;
        if (schema.pawn_class.Get() != pawn_class)
        {
            schema = {};
            schema.pawn_class = pawn_class;
            schema.destroyed = field<U::FBoolProperty>(pawn_class, STR("bActorIsBeingDestroyed"));
            schema.role = field<U::FByteProperty>(pawn_class, STR("Role"));
            schema.maximum = field<U::FDoubleProperty>(pawn_class, STR("MaxHealth"));
            schema.save = field<U::FObjectProperty>(pawn_class, STR("Save"));
        }
        if (!schema.destroyed || schema.destroyed->GetPropertyValueInContainer(actor) || !schema.role || !schema.maximum)
            return false;
        const auto role = schema.role->GetPropertyValueInContainer(actor);
        // Simulated proxies still have a stock location and MaxHealth on a guest.
        if (role < 1 || role > 3) return false;

        const auto point = actor->K2_GetActorLocation();
        const auto maximum = schema.maximum->GetPropertyValueInContainer(actor);
        if (!std::isfinite(point.X()) || !std::isfinite(point.Y()) || !std::isfinite(point.Z()) || !std::isfinite(maximum))
            return false;

        U::UObject* save{};
        std::optional<double> health;
        if (read_health)
        {
            auto* save_class = static_cast<U::UClass*>(schema.save_class.Get());
            if (!save_class)
            {
                save_class = loaded_class(save_path);
                schema.save_class = save_class;
                schema.health = field<U::FDoubleProperty>(save_class, STR("PlayerHealth"));
            }
            if (!save_class || !schema.save || schema.save->GetPropertyClass().Get() != save_class || !schema.health)
                return false;
            save = object_value(schema.save, actor);
            if (save)
            {
                if (!live(save) || save->GetClassPrivate() != save_class) return false;
                const auto value = schema.health->GetPropertyValueInContainer(save);
                if (std::isfinite(value)) health = value;
                else save = nullptr;
            }
        }
        result.actor = actor;
        result.x = point.X();
        result.y = point.Y();
        result.z = point.Z();
        result.max_health = maximum;
        result.save = save;
        result.health = health;
        return true;
    }

    bool controlled_actor(U::UObject* actor, U::UClass* type, U::UWorld* world, int role)
    {
        if (!live(actor) || actor->GetClassPrivate() != type || !false_field(actor, STR("bActorIsBeingDestroyed")) ||
            static_cast<U::AActor*>(actor)->GetWorld() != world) return false;
        auto* actor_role = field<U::FByteProperty>(actor, STR("Role"));
        return actor_role && actor_role->GetPropertyValueInContainer(actor) == role;
    }

    U::UObject* local_controller(U::UWorld* world, U::UClass* type, int role)
    {
        static U::FWeakObjectPtr instance_class, local_class;
        auto* game_type = cached_class(instance_class, instance_path);
        auto* player_type = cached_class(local_class, STR("/Script/Engine.LocalPlayer"));
        auto* instance = object_field(world, STR("OwningGameInstance"));
        if (!game_type || !player_type || !live(instance) || instance->GetClassPrivate() != game_type) return nullptr;
        auto* local_players = field<U::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* element = array_element(local_players);
        if (!element) return nullptr;
        U::FScriptArrayHelper locals(local_players, local_players->ContainerPtrToValuePtr<void>(instance));
        if (locals.Num() != 1) return nullptr;
        auto* player = object_value(element, locals.GetRawPtr());
        if (!live(player) || !player->IsA(player_type)) return nullptr;
        auto* controller = object_field(player, STR("PlayerController"));
        return controlled_actor(controller, type, world, role) &&
            object_field(controller, STR("Player")) == player ? controller : nullptr;
    }

    U::AActor* possessed_pawn(U::UObject* controller, U::UWorld* world, int role)
    {
        auto* pawn = object_field(controller, STR("Pawn"));
        return controlled_actor(pawn, stock_pawn_class(), world, role) && object_field(pawn, STR("Controller")) == controller
            ? static_cast<U::AActor*>(pawn) : nullptr;
    }

    std::string roster_name(U::UObject* object, std::string_view prefix = {})
    {
        if (!object) return {};
        auto name = RC::to_string(object->GetFullName());
        if (name.empty() || name.size() > 512 || name.contains("Default__") || !name.starts_with(prefix) ||
            std::ranges::any_of(name, [](unsigned char value) { return value < 32 || value == 127; })) return {};
        return name;
    }

    void read_roster_participant(session::RosterMember& member, U::UWorld* world, U::UObject* local)
    {
        auto* connection = member.connection;
        auto* controller = object_field(connection, STR("PlayerController"));
        if (controller == local || !controlled_actor(controller, local->GetClassPrivate(), world, 3) ||
            object_field(controller, STR("Player")) != connection || object_field(connection, STR("OwningActor")) != controller)
            return;
        if (auto* property = controller->GetPropertyByNameInChain(STR("NetConnection")))
        {
            auto* reciprocal = U::CastField<U::FObjectProperty>(property);
            if (!reciprocal || reciprocal->GetArrayDim() != 1) return;
            auto* observed = object_value(reciprocal, controller);
            if (live(observed) && observed != connection) return;
        }

        member.controller_name = roster_name(controller, "PlayerControler_FP_C ");
        if (member.controller_name.empty()) return;
        member.controller = controller;
        auto* pawn = possessed_pawn(controller, world, 3);
        member.pawn_name = roster_name(pawn, "Player_FP_C ");
        if (member.pawn_name.empty()) return;
        member.pawn = pawn;
        member.state = session::RosterMemberState::ready;
    }

    bool append_pawn(session::Snapshot& snapshot, U::AActor* actor, U::UObject* controller, bool read_health)
    {
        if (snapshot.pawns.size() >= max_players ||
            std::ranges::find(snapshot.pawns, actor, &session::Pawn::actor) != snapshot.pawns.end()) return false;
        session::Pawn pawn;
        if (!read_stock_pawn(snapshot.world, actor, read_health, pawn)) return false;
        // Match UE4SS's LuaUObject GetFullName encoding, including mounted content.
        pawn.name = RC::to_string(actor->GetFullName());
        if (!pawn.name.starts_with("Player_FP_C ") || pawn.name.find("Default__") != pawn.name.npos) return false;
        if (controller)
        {
            pawn.controller_name = RC::to_string(controller->GetFullName());
            if (!pawn.controller_name.starts_with("PlayerControler_FP_C ")) return false;
        }
        pawn.controller = controller;
        snapshot.pawns.push_back(std::move(pawn));
        return true;
    }

    void append_guest_view(session::Snapshot& snapshot, U::AActor* local, bool read_health)
    {
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(snapshot.world, local->GetClassPrivate(), actors);
        // The possessed pawn is already qualified. Replicated peers can be incomplete
        // during arrival or replacement, so only publish the peers we can read now.
        for (auto* actor : actors)
        {
            if (snapshot.pawns.size() >= max_players) break;
            if (actor == local) continue;
            // Unreal normally replicates only the guest's own controller.
            (void)append_pawn(snapshot, actor, nullptr, read_health);
        }
    }

    std::optional<double> connection_timeout(U::UObject* driver)
    {
        if (auto* seconds = field<U::FFloatProperty>(driver, STR("ConnectionTimeout")))
            return seconds->GetPropertyValueInContainer(driver);
        if (auto* seconds = field<U::FDoubleProperty>(driver, STR("ConnectionTimeout")))
            return seconds->GetPropertyValueInContainer(driver);
        return {};
    }

    void finish_roster(std::vector<session::Pawn>& pawns)
    {
        std::array<bool, max_players> shared_saves{};
        for (std::size_t first = 0; first < pawns.size(); ++first)
        {
            if (!pawns[first].save) continue;
            for (std::size_t second = first + 1; second < pawns.size(); ++second)
            {
                if (pawns[second].save == pawns[first].save) shared_saves[first] = shared_saves[second] = true;
            }
        }
        std::array<session::Pawn*, max_players> guests{};
        for (std::size_t index = 0; index < pawns.size(); ++index)
        {
            if (shared_saves[index])
            {
                pawns[index].health.reset();
                pawns[index].save = nullptr;
            }
            guests[index] = &pawns[index];
        }
        const auto end = guests.begin() + pawns.size();
        std::sort(guests.begin() + 1, end, [](const auto* first, const auto* second) { return first->name < second->name; });
        for (auto next = guests.begin() + 1; next != end; ++next)
            (*next)->guest_slot = static_cast<int>(next - guests.begin());
    }
}

std::optional<session::PhaseScope> session::update_phase(PhaseAction action, std::string_view map,
                                                         std::optional<std::uint16_t> port)
{
    if (!U::IsInGameThreadRaw()) return {};
    const bool needs_map = action == PhaseAction::host || action == PhaseAction::host_travel;
    if ((needs_map ? !world_path::package(map) : !map.empty()) ||
        (port && (action != PhaseAction::host || *port == 0))) return {};
    auto& owner = phase_owner();
    switch (action)
    {
        case PhaseAction::host:
            owner.role = Role::host;
            owner.expected_map.assign(map);
            owner.listen_port = port;
            break;
        case PhaseAction::join:
            owner.role = Role::client;
            owner.was_connected = false;
            break;
        case PhaseAction::host_travel:
            owner.expected_map.assign(map);
            break;
        case PhaseAction::leave:
            owner.leaving = true;
            break;
        case PhaseAction::title_idle:
            owner.title_idle();
            break;
    }
    return owner.scope();
}

std::optional<session::PhaseObservation> session::observe_phase(const PhaseFacts& facts)
{
    if (!U::IsInGameThreadRaw()) return {};
    auto& owner = phase_owner();
    if (owner.leaving)
    {
        if (!facts.controller_present || facts.map != title || facts.listening)
            return PhaseObservation{owner.scope(), Phase::leaving};
        owner.title_idle();
        owner.leaving = false;
        owner.was_connected = false;
    }
    if (owner.role == Role::host)
    {
        const bool hosting = facts.map == owner.expected_map && facts.listening && !facts.server && facts.has_local_pawn;
        return PhaseObservation{owner.scope(), hosting ? Phase::hosting : Phase::opening};
    }
    if (owner.role == Role::client)
    {
        if (facts.server && facts.has_local_pawn && facts.map != title)
        {
            owner.was_connected = true;
            return PhaseObservation{owner.scope(), Phase::connected};
        }
        return PhaseObservation{owner.scope(), owner.was_connected ? Phase::disconnected : Phase::joining};
    }
    return PhaseObservation{owner.scope(), facts.controller_valid ? Phase::ready : Phase::opening};
}

void session::reset_phase()
{
    // UE4SS can retire the driver away from the game thread. The next
    // game-thread caller discards the retired owner before using it.
    phase_generation.fetch_add(1, std::memory_order_release);
}

void session::register_phase_lua(Lua& lua)
{
    lua.register_function("SilverfishUpdateNativeSessionPhase", lua_update_phase);
    lua.register_function("SilverfishObserveNativeSessionPhase", lua_observe_phase);
    lua.register_function("SilverfishObserveNativeHostRoster", lua_observe_host_roster);
}

bool silverfish::session_observation::read_pawn(U::UWorld* world, U::AActor* actor, bool read_health, Pawn& result)
{
    return available() && live(world) && read_stock_pawn(world, actor, read_health, result);
}

std::string session::world_package(U::UWorld* world)
{
    return available() ? stock_world_map(world) : std::string{};
}

std::optional<silverfish::session_observation::Snapshot> silverfish::session_observation::observe(
    U::UWorld* world, Seat seat, std::string_view expected_map, bool read_health)
{
    std::string_view failure;
    return observe(world, seat, expected_map, read_health, failure);
}

std::optional<silverfish::session_observation::Snapshot> silverfish::session_observation::observe(
    U::UWorld* world, Seat seat, std::string_view expected_map, bool read_health, std::string_view& failure)
{
    failure = {};
    const auto waiting = [&](std::string_view reason) -> std::optional<Snapshot> {
        failure = reason;
        return {};
    };
    if (!available()) return waiting("The stock connection observer is unavailable");
    static U::FWeakObjectPtr controller_class, net_driver_class, net_connection_class;
    const bool host = seat == Seat::host;
    auto map = stock_world_map(world);
    if (map.empty() || map == title || (host && expected_map.empty()) || (!expected_map.empty() && map != expected_map))
        return waiting("The stock world is not the authorized destination");

    auto* driver_type = cached_class(net_driver_class, net_driver_path);
    auto* connection_type = cached_class(net_connection_class, net_connection_path);
    auto* driver = object_field(world, STR("NetDriver"));
    if (!driver_type || !connection_type || !live(driver) || !driver->IsA(driver_type) ||
        object_field(driver, STR("World")) != world) return waiting("The destination net driver is unavailable");
    auto* server_slot = field<U::FObjectProperty>(driver, STR("ServerConnection"));
    auto* clients_slot = field<U::FArrayProperty>(driver, STR("ClientConnections"));
    auto* element = array_element(clients_slot);
    if (!server_slot || !element) return waiting("The stock connection fields are unavailable");
    auto* server = object_value(server_slot, driver);
    if (host ? server != nullptr : !member_connection(server, connection_type, driver))
        return waiting("The destination net driver has the wrong server connection");
    U::FScriptArrayHelper clients(clients_slot, clients_slot->ContainerPtrToValuePtr<void>(driver));
    if (clients.Num() < 0 || clients.Num() >= max_players) return waiting("The destination connection count is invalid");
    const auto timeout = connection_timeout(driver);
    if (!timeout || !std::isfinite(*timeout)) return waiting("The stock connection timeout is unavailable");

    auto* controller_type = cached_class(controller_class, controller_path);
    const auto local_role = host ? 3 : 2;
    auto* controller = controller_type ? local_controller(world, controller_type, local_role) : nullptr;
    if (!controller) return waiting("The stock local controller does not belong to the destination connection");
    if (!false_field(controller, STR("Loading"))) return waiting("The stock local controller is still loading");
    auto* local = possessed_pawn(controller, world, local_role);
    if (!local) return waiting("The stock local controller has not possessed its destination pawn");

    Snapshot snapshot{world, driver, server, controller, std::move(map), clients.Num(), *timeout};
    snapshot.pawns.reserve(host ? static_cast<std::size_t>(clients.Num()) + 1 : 4);
    if (!append_pawn(snapshot, local, controller, read_health))
        return waiting("The stock local pawn could not be read");
    if (host)
    {
        for (int index = 0; index < clients.Num(); ++index)
        {
            auto* connection = object_value(element, clients.GetRawPtr(index));
            if (!member_connection(connection, connection_type, driver))
                return waiting("A guest connection does not belong to the host net driver");
            auto* peer = object_field(connection, STR("PlayerController"));
            if (!controlled_actor(peer, controller_type, world, 3) || peer == controller ||
                object_field(peer, STR("Player")) != connection)
                return waiting("A guest controller does not belong to its host connection");
            auto* pawn = possessed_pawn(peer, world, 3);
            if (!pawn || !append_pawn(snapshot, pawn, peer, read_health))
                return waiting("A guest pawn is unavailable on the host");
        }
    }
    else
    {
        append_guest_view(snapshot, local, read_health);
    }
    finish_roster(snapshot.pawns);
    return snapshot;
}

session::HostRosterResult session::observe_host_roster(U::UWorld* world, std::string_view expected_map,
    U::UObject* expected_controller, U::AActor* expected_pawn, std::optional<int> expected_clients)
{
    if (!available()) return {{}, "reflection_unavailable"};
    auto map = stock_world_map(world);
    if (map.empty() || map == title || map != expected_map) return {{}, "host_unavailable"};
    static U::FWeakObjectPtr controller_class, net_driver_class, net_connection_class;
    auto* controller_type = cached_class(controller_class, controller_path);
    auto* controller = controller_type ? local_controller(world, controller_type, 3) : nullptr;
    auto* pawn = controller ? possessed_pawn(controller, world, 3) : nullptr;
    if (!pawn || (expected_controller && expected_controller != controller) || (expected_pawn && expected_pawn != pawn))
        return {{}, "host_unavailable"};
    auto controller_name = roster_name(controller, "PlayerControler_FP_C ");
    auto pawn_name = roster_name(pawn, "Player_FP_C ");
    if (controller_name.empty() || pawn_name.empty()) return {{}, "host_unavailable"};

    auto* driver_type = cached_class(net_driver_class, net_driver_path);
    auto* driver = object_field(world, STR("NetDriver"));
    if (!driver_type || !live(driver) || !driver->IsA(driver_type) || object_field(driver, STR("World")) != world)
        return {{}, "listen_driver_unavailable"};
    auto* server_slot = field<U::FObjectProperty>(driver, STR("ServerConnection"));
    if (!server_slot || live(object_value(server_slot, driver)))
        return {{}, "listen_driver_unavailable"};
    auto driver_name = roster_name(driver);
    if (driver_name.empty()) return {{}, "listen_driver_identity_unavailable"};

    auto* clients_slot = field<U::FArrayProperty>(driver, STR("ClientConnections"));
    auto* element = array_element(clients_slot);
    if (!element) return {{}, "reflection_unavailable"};
    U::FScriptArrayHelper clients(clients_slot, clients_slot->ContainerPtrToValuePtr<void>(driver));
    const int count = clients.Num();
    if (count < 0 || count > max_roster_connections || (expected_clients && count != *expected_clients))
        return {{}, "connection_count_unqualified"};
    auto* connection_type = count ? cached_class(net_connection_class, net_connection_path) : nullptr;
    if (count && !connection_type) return {{}, "connection_class_unavailable"};

    HostRoster observed{world, driver, controller, pawn, std::move(map), std::move(driver_name),
        std::move(controller_name), std::move(pawn_name)};
    observed.guests.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
    {
        auto* connection = object_value(element, clients.GetRawPtr(index));
        if (!member_connection(connection, connection_type, driver)) return {{}, "connection_membership_unqualified"};
        auto name = roster_name(connection);
        if (name.empty() || std::ranges::any_of(observed.guests, [&](const auto& prior) {
                return prior.connection == connection || prior.connection_name == name;
            })) return {{}, "connection_identity_ambiguous"};

        RosterMember row{.connection = connection, .connection_name = std::move(name)};
        read_roster_participant(row, world, controller);
        if (row.state == RosterMemberState::ready && std::ranges::any_of(observed.guests, [&](const auto& prior) {
                return prior.state == RosterMemberState::ready &&
                    (prior.controller_name == row.controller_name || prior.pawn_name == row.pawn_name);
            })) return {{}, "participant_identity_ambiguous"};
        observed.guests.push_back(std::move(row));
    }
    return {std::move(observed), {}};
}

std::optional<session::Snapshot> session::read_host_snapshot(HostRoster& roster)
{
    if (!available() || !live(roster.world) || !live(roster.driver) ||
        roster.guests.size() >= max_players) return {};
    const auto timeout = connection_timeout(roster.driver);
    if (!timeout || !std::isfinite(*timeout)) return {};
    Snapshot snapshot{roster.world, roster.driver, nullptr, roster.controller, roster.map,
        static_cast<int>(roster.guests.size()), *timeout};
    snapshot.pawns.reserve(roster.guests.size() + 1);
    if (!append_pawn(snapshot, roster.pawn, roster.controller, true)) return {};
    const auto host_save = snapshot.pawns.front().save;
    const auto host_health = snapshot.pawns.front().health;
    for (auto& guest : roster.guests)
    {
        if (guest.state != RosterMemberState::ready || append_pawn(snapshot, guest.pawn, guest.controller, true))
            continue;
        guest.state = RosterMemberState::joining;
        guest.pawn = nullptr;
        guest.pawn_name.clear();
    }
    finish_roster(snapshot.pawns);
    // Stock gives a newly joined pawn the host save. Its personal state stays
    // absent until detach, while the independently qualified host keeps its own view.
    snapshot.pawns.front().save = host_save;
    snapshot.pawns.front().health = host_health;
    return snapshot;
}
