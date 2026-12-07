#include "zone_exit.hpp"
#include "loaded_object.hpp"
#include "authored_exit_registry.hpp"
#include "guest_join.hpp"
#include "host_resume.hpp"
#include "save_scope.hpp"
#include "local_bridge.hpp"
#include "session_observation.hpp"
#include "world_path.hpp"
#include "weather_reflection.hpp"
#include "stock_alert.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUObject.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/SoftObjectPtr.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    namespace Authored = silverfish::authored_exits;
    namespace Session = silverfish::session_observation;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Lua = RC::LuaMadeSimple::Lua;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto exit_path = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C");
    constexpr auto overlap_path = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C:BndEvt__Level_Exit_BP_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto activate_path = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C:ActivateLevel");
    constexpr auto prep_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Prep_OpenNextLevel");
    constexpr auto load_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:LoadNextLevel");
    constexpr auto load_save_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Load_GameState");
    constexpr auto door_path = STR("/Game/Classes/Actors/Dungeon_TransitionDoor_BP.Dungeon_TransitionDoor_BP_C:SendInteractionToActor");
    constexpr auto door_power_path = STR("/Game/Classes/Actors/Dungeon_TransitionDoor_BP.Dungeon_TransitionDoor_BP_C:Send_PowerSignal");
    constexpr auto exit_power_path = STR("/Game/Classes/ScriptingActors/Level_Exit_BP.Level_Exit_BP_C:Send_PowerSignal");
    constexpr auto crossroads_world = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P");
    constexpr auto cistern_world = STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P.Cistern_P");
    constexpr auto railway_world = STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P");
    constexpr auto ruins_world = STR("/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P.RuinFeilds_P");
    constexpr auto northeast_world = STR("/Game/Classes/Maps/Maps_OverWorld/NorthEast_Rail_P.NorthEast_Rail_P");
    constexpr auto slums_world = STR("/Game/Classes/Maps/Maps_OverWorld/Slums_P.Slums_P");
    constexpr auto city_world = STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P");
    constexpr auto lake_world = STR("/Game/Classes/Maps/Maps_OverWorld/Lake_01_P.Lake_01_P");
    constexpr auto exchange_world = STR("/Game/Classes/Maps/Maps_Dungeons/Exchange_01_P.Exchange_01_P");
    constexpr auto rook_world = STR("/Game/Classes/Maps/Dreams/TheRook_P.TheRook_P");
    constexpr auto pyroclast_world = STR("/Game/Classes/Maps/Dreams/Pyroclast_P.Pyroclast_P");
    constexpr auto slate_world = STR("/Game/Classes/Maps/Dreams/Slate_P.Slate_P");
    constexpr auto black_ocean_world = STR("/Game/Classes/Maps/Dreams/BlackOcean_P.BlackOcean_P");
    constexpr auto slate_trigger_path = STR("/Game/Classes/Maps/Dreams/Slate_P.Slate_P:PersistentLevel.TriggerBox_1");
    constexpr auto slate_overlap_path = STR("/Game/Classes/Maps/Dreams/Slate_P.Slate_P_C:BndEvt__Slate_P_TriggerBox_1_K2Node_ActorBoundEvent_0_ActorBeginOverlapSignature__DelegateSignature");
    constexpr auto black_stone_path = STR("/Game/Classes/Maps/Dreams/BlackOcean_P.BlackOcean_P:PersistentLevel.Art_BlackStone_C_1");
    constexpr auto black_stone_reference = STR("Art_BlackStone_C_1_ExecuteUbergraph_BlackOcean_P_RefProperty");
    constexpr auto actor_overlap_path = STR("/Script/Engine.Actor:IsOverlappingActor");
    constexpr auto dream_power_path = STR("/Game/Classes/Actors/Dream_CountDown_BP.Dream_CountDown_BP_C:Send_PowerSignal");
    constexpr auto dream_script_path = STR("/Game/Classes/Actors/Dream_CountDown_BP.Dream_CountDown_BP_C:ExecuteUbergraph_Dream_CountDown_BP");
    constexpr int countdown_timed_return = 588;
    constexpr int countdown_signal_return = 15;
    constexpr auto ttl = std::chrono::seconds(2);
    constexpr auto approach_ttl = std::chrono::milliseconds(850);
    constexpr double approach_displacement_squared = 800.0 * 800.0;
    constexpr double max_distance_squared = 1500.0 * 1500.0;
    constexpr double max_interaction_squared = 350.0 * 350.0;
    constexpr auto max_remote_players = Session::resident_party_guest_limit;

    struct CountdownRoute
    {
        RC::StringViewType world;
        const RC::CharType* actor;
        bool accepts_world_power;
        bool accepts_host_power;
        int time_multiplier;
    };

    constexpr auto countdown_routes = std::array{
        CountdownRoute{exchange_world,
            STR("/Game/Classes/Maps/Maps_Dungeons/Exchange_01_P.Exchange_01_P:PersistentLevel.Dream_CountDown_BP_C_1"), true, true, 1},
        CountdownRoute{rook_world, STR("/Game/Classes/Maps/Dreams/TheRook_P.TheRook_P:PersistentLevel.Dream_CountDown_BP_C_1"),
            false, true, 2},
        CountdownRoute{pyroclast_world, STR("/Game/Classes/Maps/Dreams/Pyroclast_P.Pyroclast_P:PersistentLevel.Dream_CountDown_BP_C_1"),
            false, false, 3},
    };

    struct ScriptedDreamRoute
    {
        RC::StringViewType world;
        const RC::CharType* actor;
        const RC::CharType* script;
        const RC::CharType* early_event;
        std::span<const int> blocked_entries;
    };

    constexpr std::array slate_return_entries{15, 923};
    constexpr std::array black_ocean_return_entries{70, 715, 992};
    constexpr std::array scripted_dream_routes{
        ScriptedDreamRoute{slate_world,
            STR("/Game/Classes/Maps/Dreams/Slate_P.Slate_P:PersistentLevel.Slate_P_C_0"),
            STR("/Game/Classes/Maps/Dreams/Slate_P.Slate_P_C:ExecuteUbergraph_Slate_P"),
            slate_overlap_path, slate_return_entries},
        ScriptedDreamRoute{black_ocean_world,
            STR("/Game/Classes/Maps/Dreams/BlackOcean_P.BlackOcean_P:PersistentLevel.BlackOcean_P_C_0"),
            STR("/Game/Classes/Maps/Dreams/BlackOcean_P.BlackOcean_P_C:ExecuteUbergraph_BlackOcean_P"),
            STR("/Game/Classes/Maps/Dreams/BlackOcean_P.BlackOcean_P_C:PickedUpStone"), black_ocean_return_entries},
    };

    struct ActorOverlapParams
    {
        Unreal::UObject* other{};
        bool overlapping{};
    };

    struct DoorRoute
    {
        RC::StringViewType actor;
        RC::StringViewType destination;
        RC::StringViewType entrance;
    };

    struct Route
    {
        RC::StringViewType world;
        RC::StringViewType exit;
        RC::StringViewType destination;
        RC::StringViewType entrance;
        DoorRoute door{};
        std::array<RC::StringViewType, 2> alternate_exits{};
        RC::StringViewType secondary_exit{};
        RC::StringViewType secondary_destination{};
        RC::StringViewType secondary_entrance{};
    };

    constexpr std::array routes{
        Route{STR("/Game/Classes/Maps/PlaytestMap_01.PlaytestMap_01"), STR("Level_Exit_BP_C_0"), {}, {}},
        Route{STR("/Game/Classes/Maps/PlaytestMap_02.PlaytestMap_02"), STR("Level_Exit_BP_C_0"), {}, {}},
        Route{crossroads_world, STR("Level_Exit_BP_C_275"),
              STR("/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P.DeadBridge_P"), STR("DB_CR"),
              {STR("Dungeon_TransitionDoor_BP_C_1"), cistern_world, STR("CR_Cstrn")}, {}, STR("Level_Exit_BP_C_2"),
              STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"), STR("Obsv_Etr")},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P.DeadBridge_P"), STR("Level_Exit_BP_C_3"),
              crossroads_world, STR("DB_CR")},
        Route{cistern_world, {}, {}, {}, {STR("Dungeon_TransitionDoor_BP_C_1"), crossroads_world, STR("CR_Cstrn")}},
        Route{STR("/Game/Classes/Maps/Dreams/GoldNexus_P.GoldNexus_P"), STR("Level_Exit_BP_C_178"),
              crossroads_world, STR("Nexus_CrossRoads"), {},
              {STR("Level_Exit_BP_C_181"), STR("Level_Exit_BP_C_182")}},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"), STR("Level_Exit_BP_C_1"),
              crossroads_world, STR("Obsv_Etr")},
        Route{exchange_world, {}, {}, {}},
        Route{rook_world, {}, {}, {}},
        Route{pyroclast_world, {}, {}, {}},
        Route{slate_world, {}, {}, {}},
        Route{black_ocean_world, {}, {}, {}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_1"), railway_world, STR("RY_Lab206")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Lab_EastWing_P.Lab_EastWing_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), ruins_world, STR("RgEast_Flood")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/OldPipes_01_P.OldPipes_01_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), northeast_world, STR("NE_Pipe")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Slums_Tunnel_01_P.Slums_Tunnel_01_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_1"), slums_world, STR("Slums_GreenLine")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Sci_Tunnel_01_P.Sci_Tunnel_01_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), cistern_world, STR("Cistern_Sci")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_1"), city_world, STR("Subway")}},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/UtilityTunnels_01_P.UtilityTunnels_01_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), railway_world, STR("Rail_Utility")}},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/TrashPit_P.TrashPit_P"), STR("Level_Exit_BP_C_169"),
              northeast_world, STR("M35_Maw")},
        Route{railway_world, STR("Level_Exit_BP_C_0"), crossroads_world, STR("Depot_Cross_Rail")},
        Route{ruins_world, STR("Level_Exit_BP_C_1"), crossroads_world, STR("CR_RF")},
        Route{northeast_world, STR("Level_Exit_BP_C_269"), crossroads_world, STR("Cross_NE")},
        Route{slums_world, STR("Level_Exit_BP_C_0"), railway_world, STR("Slum_Depot")},
        Route{city_world, STR("Level_Exit_BP_C_1"), railway_world, STR("Rail_City")},
        Route{STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_2"), slums_world, STR("Bar_Slums")}},
        Route{STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ShopKeep_P.Shop_ShopKeep_P"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), northeast_world, STR("ShopKeep")}},
        Route{STR("/Game/Classes/Maps/Maps_SafeZones/Borough.Borough"), STR("Level_Exit_BP_C_1"),
              city_world, STR("City_Borough")},
        Route{STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_0"), lake_world, STR("BlackMarket")}},
        Route{STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01"), {}, {}, {},
              {STR("Dungeon_TransitionDoor_BP_C_2"), ruins_world, STR("Market_Flood")}},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/Forest_01_P.Forest_01_P"), STR("Level_Exit_BP_C_1"),
              crossroads_world, STR("CR_Forest")},
        Route{lake_world, STR("Level_Exit_BP_C_2"), crossroads_world, STR("Lake_Cave")},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/Beach_01_P.Beach_01_P"), STR("Level_Exit_BP_C_0"),
              ruins_world, STR("Flood_Beach")},
        Route{STR("/Game/Classes/Maps/Maps_OverWorld/Docks_01_P.Docks_01_P"), STR("Level_Exit_BP_C_2"),
              city_world, STR("Metro_Dock")},
        Route{STR("/Game/Classes/Maps/Maps_Dungeons/Refinery_01_P.Refinery_01_P"), STR("Level_Exit_BP_C_242"),
              slums_world, STR("Slum_Refine")},
    };

    std::atomic<std::uint64_t> generation{};
    std::atomic<bool> installed{};
    std::array<Hook::GlobalCallbackId, 4> callbacks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};

    struct RemotePlayer
    {
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr connection;
    };

    struct GameRoster
    {
        std::array<RemotePlayer, max_remote_players> remotes;
        std::size_t count{};
        Unreal::FWeakObjectPtr driver;
        Unreal::FObjectProperty* world_driver{};
        Unreal::FObjectProperty* server_connection{};
        Unreal::FArrayProperty* client_connections{};
        Unreal::FObjectProperty* connection_entry{};
        Unreal::FObjectProperty* pawn_controller{};
        Unreal::FObjectProperty* controller_player{};
        Unreal::FObjectProperty* controller_pawn{};

        [[nodiscard]] std::span<const RemotePlayer> players() const { return {remotes.data(), count}; }
    };

    struct Point
    {
        double x{}, y{}, z{};

        [[nodiscard]] bool finite() const { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
        [[nodiscard]] Point operator-(const Point& other) const { return {x - other.x, y - other.y, z - other.z}; }
        [[nodiscard]] double dot(const Point& other) const { return x * other.x + y * other.y + z * other.z; }
    };

    struct ExitApproach
    {
        Unreal::FWeakObjectPtr actor;
        Point position;
        Clock::time_point expires{};
    };

    struct DiscoveredExit
    {
        RC::StringType destination;
        RC::StringType entrance;
        std::int32_t time_step{};
        bool operator==(const DiscoveredExit&) const = default;
    };

    struct ExitCrossing
    {
        Unreal::FWeakObjectPtr actor;
        Unreal::FWeakObjectPtr box;
        Unreal::FWeakObjectPtr door;
        const Authored::Route* route{};
        DiscoveredExit discovered;
        std::int64_t ticket{};
        bool published{};
    };

    struct Scope
    {
        std::uint64_t generation{};
        Clock::time_point expires{};
        bool host{};
        bool accepting{};
        bool request_latched{};
        Unreal::FWeakObjectPtr local;
        Unreal::FWeakObjectPtr resident_controller, resident_guest_server, resident_guest_save;
        std::string resident_id, resident_guest_visit;
        GameRoster roster;
        Unreal::FWeakObjectPtr fixture;
        Unreal::FWeakObjectPtr world;
        Unreal::FWeakObjectPtr instance;
        Unreal::FWeakObjectPtr dream;
        Unreal::FWeakObjectPtr dream_trigger;
        Unreal::UClass* pawn_class{};
        Unreal::UClass* exit_class{};
        Unreal::UFunction* overlap{};
        Unreal::UFunction* activate{};
        Unreal::UFunction* prep{};
        Unreal::UFunction* load{};
        Unreal::UFunction* load_save{};
        Unreal::UFunction* door{};
        Unreal::UFunction* door_power{};
        Unreal::UFunction* exit_power{};
        Unreal::UFunction* dream_power{};
        Unreal::UFunction* dream_script{};
        Unreal::UFunction* dream_early_event{};
        Unreal::UFunction* actor_overlap{};
        Unreal::FObjectProperty* door_player{};
        Unreal::FObjectProperty* door_hit{};
        Unreal::FObjectProperty* door_instigator{};
        Unreal::FObjectProperty* exit_instigator{};
        Unreal::FBoolProperty* exit_powered{};
        Unreal::FBoolProperty* dream_powered{};
        Unreal::FObjectProperty* dream_instigator{};
        Unreal::FIntProperty* dream_entry{};
        Unreal::FObjectProperty* dream_overlapped_actor{};
        Unreal::FObjectProperty* dream_other_actor{};
        Unreal::FObjectProperty* overlap_actor{};
        Unreal::FObjectProperty* overlap_component{};
        Unreal::FObjectProperty* fixture_box{};
        Unreal::FSoftObjectProperty* next_level{};
        Unreal::FStrProperty* entrance_tag{};
        Unreal::FByteProperty* role{};
        const Route* route{};
        RC::StringType authored_world;
        const Authored::Route* authored_request{};
        ExitApproach approach;
        ExitCrossing crossing;
        Unreal::FWeakObjectPtr probing_exit;
        Unreal::FWeakObjectPtr probing_box;
        const CountdownRoute* countdown{};
        const ScriptedDreamRoute* scripted_dream{};
        std::string_view event;
        std::string_view door_event;
        std::string_view door_detail;
        Unreal::FWeakObjectPtr pending_door;
        std::optional<DiscoveredExit> pending_door_route;
        Unreal::FWeakObjectPtr pending_child;
        Clock::time_point pending_expires{};
        bool dream_return_requested{};
    };

    thread_local Scope scope;
    thread_local std::int64_t crossing_sequence{};

    bool env_flag(const char* name)
    {
        const auto* value = std::getenv(name);
        return value && std::string_view{value} == "1";
    }

    bool enabled()
    {
        return env_flag("SILVERFISH_COOP_NATIVE_ZONE");
    }

    RC::StringViewType expanded_world(RC::StringViewType map, bool expanded)
    {
        if (!expanded) return {};
        const auto outgoing = Authored::for_world(map);
        if (!outgoing.empty()) return outgoing.front().source_world;
        const auto incoming = std::ranges::find(Authored::routes, map, &Authored::Route::destination_world);
        return incoming != Authored::routes.end() ? incoming->destination_world : RC::StringViewType{};
    }

    template <typename Property>
    Property* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        if (!object) return nullptr;
        auto* property = Unreal::CastField<Property>(object->GetPropertyByNameInChain(name));
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    Unreal::UObject* read_object(Unreal::FObjectProperty* property, void* container)
    {
        return property && container ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(container)) : nullptr;
    }

    Unreal::UWorld* actor_world(Unreal::UObject* object)
    {
        return object ? static_cast<Unreal::AActor*>(object)->GetWorld() : nullptr;
    }

    Address address(const Unreal::UObject* object)
    {
        return reinterpret_cast<Address>(object);
    }

    bool live_object(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject | Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool live_actor_for_wall(Unreal::UObject* actor)
    {
        if (!live_object(actor)) return false;
        auto* destroying = field<Unreal::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        return destroying && !destroying->GetPropertyValueInContainer(actor);
    }

    using silverfish::loaded_objects::find;

    const char* game_roster_failure(const Scope& current)
    {
        const auto& roster = current.roster;
        auto* world = current.world.Get();
        auto* driver = roster.driver.Get();
        if (!world || !live_object(driver) || read_object(roster.world_driver, world) != driver)
            return "Waiting for the current world network driver";
        if ((read_object(roster.server_connection, driver) != nullptr) == current.host)
            return "The network driver role does not match the co-op session";
        if (!current.host) return nullptr;

        const auto players = roster.players();
        Unreal::FScriptArrayHelper clients(roster.client_connections, roster.client_connections->ContainerPtrToValuePtr<void>(driver));
        if (clients.Num() != static_cast<int>(players.size())) return "The connected Unreal roster differs from the co-op roster";
        std::array<Unreal::UObject*, max_remote_players> connections{};
        for (int index = 0; index < clients.Num(); ++index)
        {
            auto* connection = read_object(roster.connection_entry, clients.GetRawPtr(index));
            if (!live_object(connection) || std::find(connections.begin(), connections.end(), connection) != connections.end())
            {
                return "An Unreal client connection is unavailable or duplicated";
            }
            connections[static_cast<std::size_t>(index)] = connection;
        }
        for (const auto& remote : players)
        {
            auto* pawn = remote.pawn.Get();
            auto* controller = remote.controller.Get();
            auto* connection = remote.connection.Get();
            if (!live_object(pawn) || !live_object(controller) || !live_object(connection) || actor_world(pawn) != world ||
                current.role->GetPropertyValueInContainer(pawn) != 3 ||
                read_object(roster.pawn_controller, pawn) != controller || read_object(roster.controller_pawn, controller) != pawn ||
                read_object(roster.controller_player, controller) != connection)
            {
                return "A remote pawn no longer matches its controller and client connection";
            }
            const auto match = std::find(connections.begin(), connections.end(), connection);
            if (match == connections.end()) return "A remote pawn's connection is absent from the current driver";
            *match = nullptr;
        }
        return nullptr;
    }

    const char* bind_game_roster(Scope& scope, bool roster_ready)
    {
        auto& roster = scope.roster;
        auto* world = scope.world.Get();
        roster.world_driver = field<Unreal::FObjectProperty>(world, STR("NetDriver"));
        auto* driver = read_object(roster.world_driver, world);
        if (!live_object(driver) || (!scope.resident_id.empty() && roster.driver.Get() != driver))
            return "Waiting for the current world network driver";
        roster.driver = driver;
        roster.server_connection = field<Unreal::FObjectProperty>(driver, STR("ServerConnection"));
        roster.client_connections = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        if (!roster.server_connection || !roster.client_connections) return "The network driver connection fields are unavailable";
        roster.connection_entry = Unreal::CastField<Unreal::FObjectProperty>(roster.client_connections->GetInner());
        if (!roster.connection_entry) return "The Unreal client connection array is unavailable";
        auto* player_controller = find<Unreal::UClass>(STR("/Script/Engine.PlayerController"));
        auto* net_connection = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        if (!roster.count && scope.resident_id.empty()) return game_roster_failure(scope);
        roster.pawn_controller = field<Unreal::FObjectProperty>(scope.pawn_class, STR("Controller"));
        roster.controller_player = field<Unreal::FObjectProperty>(player_controller, STR("Player"));
        roster.controller_pawn = field<Unreal::FObjectProperty>(player_controller, STR("Pawn"));
        if (!net_connection || !roster.pawn_controller || !roster.controller_player || !roster.controller_pawn)
            return "The remote pawn's possession fields are unavailable";
        if (!roster_ready)
            return read_object(roster.server_connection, driver) ? "The native zone requires the listen host" : nullptr;
        for (auto& remote : std::span{roster.remotes}.first(roster.count))
        {
            auto* pawn = remote.pawn.Get();
            auto* controller = read_object(roster.pawn_controller, pawn);
            auto* connection = read_object(roster.controller_player, controller);
            if (!live_object(controller) || !controller->IsA(player_controller) || !live_object(connection) ||
                !connection->IsA(net_connection))
            {
                return "Waiting for a remote pawn's network controller";
            }
            if (!scope.resident_id.empty() &&
                (remote.controller.Get() != controller || remote.connection.Get() != connection))
                return "The live connection no longer matches the admitted zone roster";
            remote.controller = controller;
            remote.connection = connection;
        }
        return game_roster_failure(scope);
    }

    bool is_local_pawn(Unreal::UObject* pawn)
    {
        auto* controller = read_object(field<Unreal::FObjectProperty>(pawn, STR("Controller")), pawn);
        auto* player = read_object(field<Unreal::FObjectProperty>(controller, STR("Player")), controller);
        auto* local_player = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        return player && local_player && player->IsA(local_player);
    }

    bool owns_local_pawn(const Scope& current, Unreal::UObject* pawn)
    {
        if (!is_local_pawn(pawn)) return false;
        if (current.resident_id.empty()) return true;
        auto* controller = current.resident_controller.Get();
        return live_object(controller) && pawn == current.local.Get() &&
            read_object(current.roster.pawn_controller, pawn) == controller &&
            read_object(current.roster.controller_pawn, controller) == pawn;
    }

    double distance_squared(Unreal::UObject* one, Unreal::UObject* two)
    {
        auto first = static_cast<Unreal::AActor*>(one)->K2_GetActorLocation();
        auto second = static_cast<Unreal::AActor*>(two)->K2_GetActorLocation();
        const auto dx = first.GetX() - second.GetX();
        const auto dy = first.GetY() - second.GetY();
        const auto dz = first.GetZ() - second.GetZ();
        return dx * dx + dy * dy + dz * dz;
    }

    Point actor_position(Unreal::UObject* actor)
    {
        auto at = static_cast<Unreal::AActor*>(actor)->K2_GetActorLocation();
        return {at.GetX(), at.GetY(), at.GetZ()};
    }

    bool allows_distance_from(const Scope& current, const Point& at)
    {
        if (!at.finite()) return false;
        for (const auto& player : current.roster.players())
        {
            auto* remote = player.pawn.Get();
            if (!remote || actor_world(remote) != current.world.Get() || current.role->GetPropertyValueInContainer(remote) != 3)
            {
                return false;
            }
            const auto delta = actor_position(remote) - at;
            const auto squared = delta.dot(delta);
            if (!std::isfinite(squared) || squared > max_distance_squared) return false;
        }
        return true;
    }

    bool allows_distance(const Scope& current, Unreal::UObject* local)
    {
        return allows_distance_from(current, actor_position(local));
    }

    bool matches_target(Unreal::UObject* exit, Unreal::FSoftObjectProperty* level, Unreal::FStrProperty* entrance_tag,
                        RC::StringViewType target, RC::StringViewType tag)
    {
        if (!level || !entrance_tag || level->GetPropertyClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.World")))
        {
            return false;
        }
        // UE4SS stores the largest supported soft pointer layout in C++. The
        // accessor resolves the reflected engine layout, so do not copy it.
        const auto* soft = level->ContainerPtrToValuePtr<Unreal::FSoftObjectPtr>(exit);
        const auto& path = soft->ToSoftObjectPath();
        const auto destination = path.GetAssetPathString();
        const auto& entrance = entrance_tag->GetPropertyValueInContainer(exit);
        return path.GetSubPathString().IsEmpty() && RC::StringViewType{*destination} == target && RC::StringViewType{*entrance} == tag;
    }

    bool is_secondary_exit(const Scope& current, Unreal::UObject* exit)
    {
        return !current.route->secondary_exit.empty() && exit->GetName() == current.route->secondary_exit;
    }

    bool matches_authored_route(const Scope& current, Unreal::UObject* exit, bool secondary)
    {
        const auto destination = secondary ? current.route->secondary_destination : current.route->destination;
        const auto entrance = secondary ? current.route->secondary_entrance : current.route->entrance;
        return destination.empty() || matches_target(exit, current.next_level, current.entrance_tag, destination, entrance);
    }

    bool in_persistent_level(Unreal::UObject* actor, Unreal::UWorld* world)
    {
        auto* level = read_object(field<Unreal::FObjectProperty>(world, STR("PersistentLevel")), world);
        return level && static_cast<Unreal::AActor*>(actor)->GetLevel() == level;
    }

    Unreal::UObject* streaming_level_descriptor(Unreal::UWorld* world, const Unreal::FName& package)
    {
        auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* lookup = find<Unreal::UFunction>(STR("/Script/Engine.GameplayStatics:GetStreamingLevel"));
        if (!statics || !lookup) return nullptr;
        struct
        {
            Unreal::UObject* context;
            Unreal::FName package;
            Unreal::UObject* result{};
        } args{world, package};
        if (lookup->GetNumParms() != 3 || lookup->GetParmsSize() != sizeof(args) ||
            !lookup->GetReturnProperty() || lookup->GetReturnProperty()->GetOffset_Internal() != offsetof(decltype(args), result) ||
            !field<Unreal::FObjectProperty>(lookup, STR("WorldContextObject")) ||
            !field<Unreal::FNameProperty>(lookup, STR("PackageName"))) return nullptr;
        statics->ProcessEvent(lookup, &args);
        return live_object(args.result) ? args.result : nullptr;
    }

    std::optional<Unreal::UObject*> level_from_streaming_descriptor(Unreal::UObject* descriptor)
    {
        auto* loaded = find<Unreal::UFunction>(STR("/Script/Engine.LevelStreaming:GetLoadedLevel"));
        Unreal::UObject* result{};
        if (!descriptor || !loaded || loaded->GetNumParms() != 1 || loaded->GetParmsSize() != sizeof(result) ||
            !loaded->GetReturnProperty() || loaded->GetReturnProperty()->GetOffset_Internal() != 0) return {};
        descriptor->ProcessEvent(loaded, &result);
        return live_object(result) ? result : nullptr;
    }

    Unreal::UObject* loaded_streaming_level(Unreal::UWorld* world, const Unreal::FName& package)
    {
        return level_from_streaming_descriptor(streaming_level_descriptor(world, package)).value_or(nullptr);
    }

    bool level_visible(Unreal::UObject* level)
    {
        auto* visible = field<Unreal::FBoolProperty>(level, STR("bIsVisible"));
        return visible && visible->GetPropertyValueInContainer(level);
    }

    bool active_exit_level(Unreal::UObject* actor, Unreal::UWorld* world, bool visible_only = true)
    {
        if (!live_object(actor) || !live_object(world)) return false;
        auto* level = static_cast<Unreal::AActor*>(actor)->GetLevel();
        if (!live_object(level)) return false;
        if (level == read_object(field<Unreal::FObjectProperty>(world, STR("PersistentLevel")), world)) return true;
        if (visible_only && !level_visible(level)) return false;
        auto* subworld = level->GetOuterPrivate();
        auto* package = live_object(subworld) ? subworld->GetOuterPrivate() : nullptr;
        return live_object(package) && loaded_streaming_level(world, package->GetFName()) == level;
    }

    std::vector<Unreal::FWeakObjectPtr> inactive_streamed_level_controllers;

    Unreal::UWorld* controller_gameplay_world(Unreal::UObject* actor)
    {
        // UE4SS's actor GetWorld follows the UObject outers to the sublevel asset world.
        // Use the same world context resolution as the stock Blueprint instead.
        auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        silverfish::weather_reflection::Call call{
            statics, STR("/Script/Engine.GameplayStatics:GetPlayerController"), 3, 0x18, true};
        if (!call.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !call.param<Unreal::FIntProperty>(STR("PlayerIndex"), 8, sizeof(std::int32_t)) ||
            !call.object(STR("ReturnValue"), 0x10, STR("/Script/Engine.PlayerController"), true)) return nullptr;
        call.copy_at(0, actor);
        call.invoke(statics);
        auto* controller = call.output(0x10);
        return live_object(controller) ? actor_world(controller) : nullptr;
    }

    bool guard_streamed_level_controller(Iteration& iteration, Unreal::UObject* actor, Unreal::UFunction* function)
    {
        static const Unreal::FName controller_name{STR("LevelControler_BP_C")};
        auto* type = actor->GetClassPrivate();
        if (!type || type->GetFName() != controller_name || function->GetOuterPrivate() != type) return false;

        static const Unreal::FName begin{STR("ReceiveBeginPlay")};
        static const Unreal::FName tick{STR("ReceiveTick")};
        static const Unreal::FName end{STR("ReceiveEndPlay")};
        const auto event = function->GetFName();
        if (event != begin && event != tick && event != end) return false;

        auto& inactive = inactive_streamed_level_controllers;
        const auto is_controller = [actor](const auto& controller) { return controller.GetEvenIfUnreachable() == actor; };
        if (event != begin)
        {
            const auto found = std::ranges::find_if(inactive, is_controller);
            if (found == inactive.end()) return false;
            iteration.PreventOriginalFunctionCall();
            if (event == end && iteration.OriginalFunctionCallPrevented()) inactive.erase(found);
            return iteration.OriginalFunctionCallPrevented();
        }

        if (!silverfish::native_host_resume::ordinary_active() && !silverfish::native_guest_join::ordinary_active())
            return false;
        if (!live_object(actor) || !actor->HasAnyFlags(Unreal::RF_WasLoaded) ||
            type != find<Unreal::UClass>(STR("/Game/Classes/Actors/LevelControler_BP.LevelControler_BP_C"))) return false;
        auto* world = controller_gameplay_world(actor);
        auto* persistent = live_object(world) ? read_object(field<Unreal::FObjectProperty>(world, STR("PersistentLevel")), world) : nullptr;
        if (!live_object(persistent) || static_cast<Unreal::AActor*>(actor)->GetLevel() == persistent ||
            !active_exit_level(actor, world, false)) return false;

        // This stock controller bootstraps the whole map. A streamed copy would overwrite the
        // current map label and run its loading screen, player initialization, and explosives save.
        std::erase_if(inactive, [](const auto& controller) { return !controller.Get(); });
        if (std::ranges::find_if(inactive, is_controller) == inactive.end()) inactive.emplace_back(actor);
        iteration.PreventOriginalFunctionCall();
        if (iteration.OriginalFunctionCallPrevented()) return true;
        std::erase_if(inactive, is_controller);
        return false;
    }

    bool exit_token(RC::StringViewType text)
    {
        return !text.empty() && std::ranges::all_of(text, [](RC::CharType c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
    }

    bool package_path(RC::StringViewType package)
    {
        if (package.size() > 240 || !package.starts_with(STR("/"))) return false;
        package.remove_prefix(1);
        if (package.find(STR('/')) == package.npos) return false;
        while (true)
        {
            const auto split = package.find(STR('/'));
            if (!exit_token(package.substr(0, split))) return false;
            if (split == package.npos) return true;
            package.remove_prefix(split + 1);
        }
    }

    bool campaign_map_package(RC::StringViewType package)
    {
        return package != STR("/Game/Classes/Maps/MainMenu_P") && silverfish::world_path::package(package);
    }

    std::string_view map_package_status(RC::StringViewType package)
    {
        if (!package_path(package)) return "invalid-package";
        const auto separator = package.rfind(STR('/'));
        const auto asset_name = package.substr(separator + 1);
        RC::StringType object{package};
        object += STR('.');
        object += asset_name;
        auto* lookup = find<Unreal::UFunction>(STR("/Script/AssetRegistry.AssetRegistry:GetAssetByObjectPath"));
        auto* asset_type = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.AssetData"));
        auto* class_type = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.TopLevelAssetPath"));
        auto* result = lookup ? Unreal::CastField<Unreal::FStructProperty>(lookup->GetReturnProperty()) : nullptr;
        auto* object_path = field<Unreal::FNameProperty>(lookup, STR("ObjectPath"));
        auto* disk_only = field<Unreal::FBoolProperty>(lookup, STR("bIncludeOnlyOnDiskAssets"));
        auto* found_package = field<Unreal::FNameProperty>(asset_type, STR("PackageName"));
        auto* found_asset = field<Unreal::FNameProperty>(asset_type, STR("AssetName"));
        auto* found_class = field<Unreal::FStructProperty>(asset_type, STR("AssetClassPath"));
        alignas(16) std::array<std::byte, 384> storage{};
        if (!lookup || !result || !object_path || !disk_only ||
            lookup->GetNumParms() != 3 || lookup->GetParmsSize() > storage.size() ||
            result->GetOffset_Internal() + result->GetSize() > lookup->GetParmsSize()) return "registry-lookup-schema";
        if (!asset_type || result->GetStruct().Get() != asset_type || !class_type ||
            !found_package || !found_asset || !found_class || found_class->GetStruct().Get() != class_type ||
            found_class->GetSize() != sizeof(Unreal::FTopLevelAssetPath)) return "registry-asset-schema";
        auto* registry = Unreal::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_class = find<Unreal::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        // The engine registry may be exposed through its class default object.
        if (!registry || !registry_class || !registry->IsA(registry_class) || registry->IsUnreachable() ||
            registry->HasAnyFlags(static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed))) return "registry-unavailable";

        result->InitializeValue_InContainer(storage.data());
        const auto release = [result](std::byte* bytes) { result->DestroyValue_InContainer(bytes); };
        const std::unique_ptr<std::byte, decltype(release)> cleanup{storage.data(), release};
        *object_path->ContainerPtrToValuePtr<Unreal::FName>(storage.data()) = Unreal::FName(object.c_str());
        disk_only->SetPropertyValueInContainer(storage.data(), true);
        registry->ProcessEvent(lookup, storage.data());

        const auto* metadata = result->ContainerPtrToValuePtr<void>(storage.data());
        const auto& resolved_package = *found_package->ContainerPtrToValuePtr<Unreal::FName>(metadata);
        if (resolved_package.IsNone())
        {
            // A miss during the initial asset scan is inconclusive. Keep the
            // query nonblocking so the host can still serve its current level.
            auto* scan = find<Unreal::UFunction>(STR("/Script/AssetRegistry.AssetRegistry:IsLoadingAssets"));
            auto* loading = scan ? Unreal::CastField<Unreal::FBoolProperty>(scan->GetReturnProperty()) : nullptr;
            if (loading && scan->HasAnyFunctionFlags(Unreal::FUNC_Native) &&
                !scan->HasAnyFunctionFlags(Unreal::FUNC_Net | Unreal::FUNC_Static) &&
                scan->GetNumParms() == 1 && scan->GetParmsSize() == 1 &&
                loading->GetOffset_Internal() == 0 && loading->GetSize() == 1)
            {
                std::uint8_t pending{};
                registry->ProcessEvent(scan, &pending);
                if (loading->GetPropertyValueInContainer(&pending)) return "registry-loading";
            }
            return "missing";
        }
        const auto& resolved_asset = *found_asset->ContainerPtrToValuePtr<Unreal::FName>(metadata);
        if (resolved_package.ToString() != package || resolved_asset.ToString() != asset_name) return "missing";
        const auto& asset_class = *found_class->ContainerPtrToValuePtr<Unreal::FTopLevelAssetPath>(metadata);
        return asset_class.GetPackageName().ToString() == STR("/Script/Engine") &&
            asset_class.GetAssetName().ToString() == STR("World") ? "world" : "non-world";
    }

    int lua_inspect_map_package(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_string(1)) return 0;
        const auto status = map_package_status(RC::to_wstring(lua.get_string()));
        lua.set_string(std::string{status});
        return 1;
    }

    int lua_snapshot_world_actor_paths(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_string(2) || !lua.is_string(3)) return 0;
        const auto address_expected = static_cast<Address>(lua.get_integer());
        const auto world_path = RC::to_wstring(lua.get_string());
        const auto kind = lua.get_string();
        static constexpr std::pair<std::string_view, const RC::CharType*> bases[] = {
            {"destructible", STR("/Game/Assets/StaticMeshes/Destructable/Static_DestructableObject_Master_BP.Static_DestructableObject_Master_BP_C")},
            {"physics-prop", STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C")},
            {"hinged-door", STR("/Game/Assets/StaticMeshes/Doors/BasicDoor_Master.BasicDoor_Master_C")},
            {"npc", STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C")},
            {"npc-drone", STR("/Game/Classes/NPCs/NPC_Drones/NPC_Drone.NPC_Drone_C")},
            {"npc-turret", STR("/Game/Classes/NPCs/NPC_Assets/Turret_Master_BP.Turret_Master_BP_C")},
        };
        const auto entry = std::ranges::find(bases, kind, [](const auto& entry) { return entry.first; });
        if (entry == std::ranges::end(bases) || !silverfish::world_path::object(RC::StringViewType{world_path})) return 0;
        auto* world = find<Unreal::UWorld>(world_path.c_str());
        auto* base = find<Unreal::UClass>(entry->second);
        auto* mine = kind == "destructible"
            ? find<Unreal::UClass>(STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C")) : nullptr;
        if (!live_object(world) || address(world) != address_expected || world->GetPathName() != world_path ||
            (!base && !mine)) return 0;

        std::string paths;
        for (auto* family : {base, mine})
        {
            if (!family) continue;
            std::vector<Unreal::AActor*> actors;
            Unreal::UGameplayStatics::GetAllActorsOfClass(world, family, actors);
            for (auto* actor : actors)
            {
                if (!live_object(actor) || (family == mine && (!actor->HasAnyFlags(Unreal::RF_WasLoaded) ||
                    actor->GetClassPrivate() != mine))) continue;
                const auto path = RC::to_utf8_string(actor->GetPathName());
                if (path.empty() || path.find_first_of("\r\n\t") != std::string::npos) continue;
                paths.append(path);
                paths.push_back('\n');
            }
        }
        lua.set_string(paths);
        return 1;
    }

    bool uses_stock_function(Unreal::UObject* actor, Unreal::UFunction* stock)
    {
        return stock && actor->GetClassPrivate()->GetFunctionByNameInChain(stock->GetFName()) == stock;
    }

    bool has_route_actor_name(Unreal::UObject* actor)
    {
        const auto name = actor->GetName();
        return name.size() <= 96 && exit_token(name);
    }

    std::optional<DiscoveredExit> read_discovered_route(Unreal::UObject* exit)
    {
        auto* level = field<Unreal::FSoftObjectProperty>(exit, STR("NextLevel"));
        auto* tag = field<Unreal::FStrProperty>(exit, STR("Entrance Tag"));
        auto* duration = field<Unreal::FDoubleProperty>(exit, STR("Travel_TimeStep"));
        if (!level || !tag || !duration || level->GetPropertyClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.World")))
            return {};
        const auto& path = level->ContainerPtrToValuePtr<Unreal::FSoftObjectPtr>(exit)->ToSoftObjectPath();
        if (!path.GetSubPathString().IsEmpty()) return {};
        const auto asset = path.GetAssetPathString();
        const RC::StringViewType object{*asset};
        const RC::StringViewType entrance{*tag->GetPropertyValueInContainer(exit)};
        const auto split = object.find(STR('.'));
        const auto slash = object.rfind(STR('/'));
        if (split == object.npos || slash >= split || !campaign_map_package(object.substr(0, split)) ||
            object.substr(slash + 1, split - slash - 1) != object.substr(split + 1) ||
            !exit_token(object.substr(split + 1)) || object == scope.authored_world ||
            entrance.size() > 64 || entrance == STR("None") || !exit_token(entrance)) return {};
        const double time = duration->GetPropertyValueInContainer(exit);
        if (!std::isfinite(time) || time < 0 || time > 2147483647 || std::trunc(time) != time) return {};
        return DiscoveredExit{RC::StringType{object.substr(0, split)}, RC::StringType{entrance}, static_cast<std::int32_t>(time)};
    }

    std::optional<DiscoveredExit> discover_exit(Unreal::UObject* exit, Unreal::UObject* box, Unreal::UWorld* world)
    {
        if (scope.authored_world.empty() || !scope.exit_class || !live_object(exit) || !live_object(box) ||
            !exit->GetClassPrivate()->IsChildOf(scope.exit_class) || !active_exit_level(exit, world) ||
            box->GetOuterPrivate() != exit || box != read_object(field<Unreal::FObjectProperty>(exit, STR("Box")), exit) ||
            box->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.BoxComponent")) ||
            !has_route_actor_name(exit) || !uses_stock_function(exit, scope.overlap) ||
            !uses_stock_function(exit, scope.activate) || !uses_stock_function(exit, scope.exit_power)) return {};
        return read_discovered_route(exit);
    }

    const Authored::Route* expanded_route(const Scope& current, Unreal::UObject* actor)
    {
        auto* world = static_cast<Unreal::UWorld*>(current.world.Get());
        return !current.authored_world.empty() && live_object(actor) && world &&
            (current.resident_id.empty() || actor->HasAnyFlags(Unreal::RF_WasLoaded)) &&
            in_persistent_level(actor, world)
            ? Authored::find(current.authored_world, actor->GetName()) : nullptr;
    }

    bool is_expanded_exit(const Scope& current, Unreal::UObject* actor, Unreal::UWorld* world, const Authored::Route& route)
    {
        return route.mode == Authored::Mode::overlap && live_object(actor) && actor->GetClassPrivate() == current.exit_class &&
               (current.resident_id.empty() || actor->HasAnyFlags(Unreal::RF_WasLoaded)) &&
               in_persistent_level(actor, world);
    }

    bool matches_expanded_exit(Unreal::UObject* actor, const Authored::Route& route)
    {
        if (!matches_target(actor, field<Unreal::FSoftObjectProperty>(actor, STR("NextLevel")),
                            field<Unreal::FStrProperty>(actor, STR("Entrance Tag")), route.destination_world, route.entrance))
        {
            return false;
        }
        if (!route.travel_time_step) return true;
        auto* time_step = field<Unreal::FDoubleProperty>(actor, STR("Travel_TimeStep"));
        return time_step && time_step->GetPropertyValueInContainer(actor) == *route.travel_time_step;
    }

    bool is_route_exit(const Scope& current, Unreal::UObject* actor, Unreal::UWorld* world)
    {
        if (!current.route || actor->GetClassPrivate() != current.exit_class || !in_persistent_level(actor, world))
        {
            return false;
        }
        const auto name = actor->GetName();
        if (name == current.route->exit || (!current.route->secondary_exit.empty() && name == current.route->secondary_exit))
        {
            return true;
        }
        for (const auto alternate : current.route->alternate_exits)
        {
            if (!alternate.empty() && name == alternate) return true;
        }
        return false;
    }

    bool bind_scripted_dream(Scope& next, const ScriptedDreamRoute& route, Unreal::UWorld* world)
    {
        auto* dream = find<Unreal::UObject>(route.actor);
        auto* level = read_object(field<Unreal::FObjectProperty>(world, STR("PersistentLevel")), world);
        auto* level_script_class = find<Unreal::UClass>(STR("/Script/Engine.LevelScriptActor"));
        if (!live_object(dream) || !level_script_class || !dream->IsA(level_script_class) ||
            read_object(field<Unreal::FObjectProperty>(level, STR("LevelScriptActor")), level) != dream ||
            actor_world(dream) != world || !in_persistent_level(dream, world)) return false;

        next.load_save = find<Unreal::UFunction>(load_save_path);
        next.dream_script = find<Unreal::UFunction>(route.script);
        next.dream_entry = field<Unreal::FIntProperty>(next.dream_script, STR("EntryPoint"));
        next.dream_early_event = find<Unreal::UFunction>(route.early_event);
        if (!next.load_save || !next.dream_script || !next.dream_entry || !next.dream_early_event ||
            next.load_save->GetOuterPrivate() != next.instance.Get()->GetClassPrivate() ||
            next.dream_script->GetOuterPrivate() != dream->GetClassPrivate() ||
            next.dream_script->GetNumParms() != 1 || next.dream_script->GetReturnProperty() ||
            next.dream_entry->GetOffset_Internal() != 0 || next.dream_script->GetParmsSize() != sizeof(int) ||
            next.dream_early_event->GetOuterPrivate() != dream->GetClassPrivate() ||
            next.dream_early_event->GetNumParms() != 2 || next.dream_early_event->GetReturnProperty()) return false;

        if (route.world == slate_world)
        {
            auto* trigger = find<Unreal::UObject>(slate_trigger_path);
            auto* trigger_class = find<Unreal::UClass>(STR("/Script/Engine.TriggerBox"));
            next.dream_overlapped_actor = field<Unreal::FObjectProperty>(next.dream_early_event, STR("OverlappedActor"));
            next.dream_other_actor = field<Unreal::FObjectProperty>(next.dream_early_event, STR("OtherActor"));
            next.actor_overlap = find<Unreal::UFunction>(actor_overlap_path);
            auto* overlap_other = field<Unreal::FObjectProperty>(next.actor_overlap, STR("Other"));
            auto* overlap_result = field<Unreal::FBoolProperty>(next.actor_overlap, STR("ReturnValue"));
            if (!live_object(trigger) || trigger->GetClassPrivate() != trigger_class ||
                actor_world(trigger) != world || !in_persistent_level(trigger, world) ||
                !next.dream_overlapped_actor || !next.dream_other_actor || !next.actor_overlap ||
                !overlap_other || !overlap_result || next.actor_overlap->GetNumParms() != 2 ||
                !next.actor_overlap->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
                next.actor_overlap->GetReturnProperty() != overlap_result ||
                overlap_other->GetOffset_Internal() != offsetof(ActorOverlapParams, other) ||
                overlap_result->GetOffset_Internal() != offsetof(ActorOverlapParams, overlapping) ||
                next.actor_overlap->GetParmsSize() < offsetof(ActorOverlapParams, overlapping) + sizeof(bool) ||
                next.actor_overlap->GetParmsSize() > sizeof(ActorOverlapParams)) return false;
            next.dream_trigger = trigger;
        }
        else
        {
            auto* source = field<Unreal::FObjectProperty>(dream, black_stone_reference);
            auto* stone = read_object(source, dream);
            auto* stone_class = find<Unreal::UClass>(STR("/Game/Classes/Items/Artifacts/Art_BlackStone.Art_BlackStone_C"));
            if (!source || !field<Unreal::FObjectProperty>(next.dream_early_event, STR("Actor")) ||
                (stone && (stone->GetClassPrivate() != stone_class || stone->GetPathName() != black_stone_path ||
                           (live_object(stone) && (actor_world(stone) != world || !in_persistent_level(stone, world))))))
                return false;
            // The placed stone can disappear on pickup. The timer guard must survive that destruction.
            next.dream_trigger = stone;
        }

        next.scripted_dream = &route;
        next.dream = dream;
        return true;
    }

    bool bind_countdown(Scope& next, const CountdownRoute& route, Unreal::UWorld* world)
    {
        auto* dream = find<Unreal::UObject>(route.actor);
        next.load_save = find<Unreal::UFunction>(load_save_path);
        next.dream_power = find<Unreal::UFunction>(dream_power_path);
        next.dream_script = find<Unreal::UFunction>(dream_script_path);
        next.dream_powered = field<Unreal::FBoolProperty>(next.dream_power, STR("Powered"));
        next.dream_instigator = field<Unreal::FObjectProperty>(next.dream_power, STR("Instigator"));
        next.dream_entry = field<Unreal::FIntProperty>(next.dream_script, STR("EntryPoint"));
        if (!live_object(dream) || !next.load_save || !next.dream_power || !next.dream_script || !next.dream_powered ||
            !next.dream_instigator || !next.dream_entry || dream->GetClassPrivate() != next.dream_power->GetOuterPrivate() ||
            dream->GetClassPrivate() != next.dream_script->GetOuterPrivate() || actor_world(dream) != world ||
            !in_persistent_level(dream, world)) return false;
        const auto matches_multiplier = [&]<class Property>() {
            auto* value = field<Property>(dream, STR("Time_Mod"));
            return value && value->GetPropertyValueInContainer(dream) == route.time_multiplier;
        };
        if (!matches_multiplier.template operator()<Unreal::FDoubleProperty>() &&
            !matches_multiplier.template operator()<Unreal::FFloatProperty>() &&
            !matches_multiplier.template operator()<Unreal::FIntProperty>()) return false;

        std::vector<Unreal::AActor*> countdowns;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, dream->GetClassPrivate(), countdowns);
        if (countdowns.size() != 1 || countdowns.front() != dream) return false;
        next.countdown = &route;
        next.dream = dream;
        return true;
    }

    bool resident_guest_current(const Scope& current)
    {
        auto* world = current.world.Get();
        auto* driver = current.roster.driver.Get();
        auto* server = current.resident_guest_server.Get();
        auto* local = current.local.Get();
        auto* save = current.resident_guest_save.Get();
        auto* instance = current.instance.Get();
        return world && driver && server && live_object(local) && live_object(save) && live_object(instance) &&
            silverfish::native_guest_join::ordinary_active() && actor_world(local) == world &&
            read_object(current.roster.world_driver, world) == driver &&
            read_object(current.roster.server_connection, driver) == server &&
            owns_local_pawn(current, local) && read_object(field<Unreal::FObjectProperty>(local, STR("Save")), local) == save &&
            read_object(field<Unreal::FObjectProperty>(instance, STR("SaveSlot_Ref")), instance) == save;
    }

    void revoke_crossing()
    {
        if (!scope.crossing.ticket) return;
        scope.crossing = {};
        scope.authored_request = nullptr;
        scope.request_latched = false;
        scope.event = "request_unavailable";
    }

    const char* configure_stock(Scope& next, Unreal::UWorld* world, std::uint64_t current_generation,
                                bool accepting, bool roster_ready);

    const char* configure(Address local_address, Address exit_address, bool host, bool accepting, std::span<const Address> remote_addresses)
    {
        if (!scope.resident_id.empty() && scope.generation == generation.load(std::memory_order_acquire))
            return "The native host owns the zone scope";
        if (!local_address || remote_addresses.size() > max_remote_players || (!host && !remote_addresses.empty()))
            return "The native zone roster does not match the session role";
        std::array<Address, max_remote_players> sorted{};
        std::copy(remote_addresses.begin(), remote_addresses.end(), sorted.begin());
        const auto roster = std::span{sorted}.first(remote_addresses.size());
        std::sort(roster.begin(), roster.end());
        if (std::find(roster.begin(), roster.end(), Address{}) != roster.end() ||
            std::find(roster.begin(), roster.end(), local_address) != roster.end() ||
            std::adjacent_find(roster.begin(), roster.end()) != roster.end()) return "The native zone roster contains invalid pawn addresses";

        const auto current_generation = generation.load(std::memory_order_acquire);
        if (scope.generation == current_generation && address(scope.local.Get()) == local_address &&
            address(scope.fixture.Get()) == exit_address && scope.host == host && actor_world(scope.local.Get()) == scope.world.Get() &&
            std::ranges::equal(scope.roster.players(), roster,
                [](const RemotePlayer& remote, Address expected) { return address(remote.pawn.Get()) == expected; }))
        {
            if (const auto* failure = game_roster_failure(scope))
            {
                scope.accepting = false;
                scope.approach = {};
                revoke_crossing();
                return failure;
            }
            if (!is_local_pawn(scope.local.Get()))
            {
                scope.accepting = false;
                scope.approach = {};
                revoke_crossing();
                return "Waiting for the local player to possess the zone pawn";
            }
            scope.expires = Clock::now() + ttl;
            scope.accepting = accepting;
            return nullptr;
        }

        // Rebinding a visit or roster must not preserve permission from the old scope,
        // even while the new one waits for its pawns.
        scope.approach = {};
        revoke_crossing();
        Scope next;
        next.pawn_class = find<Unreal::UClass>(pawn_path);
        next.exit_class = find<Unreal::UClass>(exit_path);
        next.roster.count = roster.size();
        if (!next.pawn_class || (exit_address && !next.exit_class)) return "The native zone actor classes are unavailable";
        std::size_t found_remotes{};
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            const auto candidate = address(object);
            if (candidate == local_address && object->GetClassPrivate() == next.pawn_class && live_object(object)) next.local = object;
            if (candidate == exit_address && object->GetClassPrivate() == next.exit_class && live_object(object)) next.fixture = object;
            const auto remote = std::find(roster.begin(), roster.end(), candidate);
            if (remote != roster.end() && object->GetClassPrivate() == next.pawn_class && live_object(object))
            {
                next.roster.remotes[static_cast<std::size_t>(remote - roster.begin())].pawn = object;
                ++found_remotes;
            }
            return next.local.Get() && found_remotes == roster.size() && (!exit_address || next.fixture.Get())
                ? RC::LoopAction::Break : RC::LoopAction::Continue;
        });
        auto* local = next.local.Get();
        auto* fixture = next.fixture.Get();
        auto* world = actor_world(local);
        if (!world || !is_local_pawn(local)) return "Waiting for the local player to possess the zone pawn";
        if (found_remotes != roster.size()) return "Waiting for the remote zone pawns";
        if (exit_address && !fixture) return "The cached exit no longer identifies a live level exit";
        if (exit_address && actor_world(fixture) != world) return "Waiting for the exit in the active world";
        next.host = host;
        return configure_stock(next, world, current_generation, accepting, true);
    }

    const char* configure_stock(Scope& next, Unreal::UWorld* world, std::uint64_t current_generation,
                                bool accepting, bool roster_ready)
    {
        auto* local = next.local.Get();
        auto* fixture = next.fixture.Get();
        const auto map = world->GetPathName();
        for (const auto& route : routes)
        {
            if (map == route.world)
            {
                next.route = &route;
                break;
            }
        }
        next.world = world;
        const bool expanded = !next.resident_id.empty() || env_flag("SILVERFISH_COOP_NATIVE_EXPANDED_ZONES");
        next.authored_world.assign(expanded_world(map, expanded));
        if ((!next.route || !next.resident_id.empty()) && next.authored_world.empty())
        {
            const auto package = RC::StringViewType{map}.substr(0, map.rfind(STR('.')));
            if (!expanded || !campaign_map_package(package) ||
                (scope.world.Get() != world && map_package_status(package) != "world"))
                return "This world has no qualified co-op routes";
            next.authored_world = map;
        }
        if (fixture)
        {
            const auto* authored = expanded_route(next, fixture);
            if (authored ? !is_expanded_exit(next, fixture, world, *authored) : !is_route_exit(next, fixture, world))
                return "The placed exit differs from its authored route";
        }

        next.instance = read_object(field<Unreal::FObjectProperty>(world, STR("OwningGameInstance")), world);
        next.role = field<Unreal::FByteProperty>(next.pawn_class, STR("Role"));
        next.overlap = find<Unreal::UFunction>(overlap_path);
        next.activate = find<Unreal::UFunction>(activate_path);
        next.prep = find<Unreal::UFunction>(prep_path);
        next.load = find<Unreal::UFunction>(load_path);
        next.door = find<Unreal::UFunction>(door_path);
        next.door_power = find<Unreal::UFunction>(door_power_path);
        next.exit_power = find<Unreal::UFunction>(exit_power_path);
        next.door_player = field<Unreal::FObjectProperty>(next.door, STR("Player"));
        next.door_hit = field<Unreal::FObjectProperty>(next.door, STR("HitComponent"));
        next.door_instigator = field<Unreal::FObjectProperty>(next.door_power, STR("Instigator"));
        next.exit_instigator = field<Unreal::FObjectProperty>(next.exit_power, STR("Instigator"));
        next.exit_powered = field<Unreal::FBoolProperty>(next.exit_power, STR("Powered"));
        next.overlap_actor = field<Unreal::FObjectProperty>(next.overlap, STR("OtherActor"));
        next.overlap_component = field<Unreal::FObjectProperty>(next.overlap, STR("OverlappedComponent"));
        next.fixture_box = field<Unreal::FObjectProperty>(fixture, STR("Box"));
        next.next_level = field<Unreal::FSoftObjectProperty>(fixture, STR("NextLevel"));
        next.entrance_tag = field<Unreal::FStrProperty>(fixture, STR("Entrance Tag"));
        if (!next.instance.Get() || !next.role || !next.prep || !next.load)
            return "The native travel functions or game instance are unavailable";
        if (const auto* failure = bind_game_roster(next, roster_ready)) return failure;
        if (!next.resident_id.empty() && !owns_local_pawn(next, local))
            return "The local pawn no longer matches the admitted zone controller";
        const auto countdown = std::find_if(countdown_routes.begin(), countdown_routes.end(),
            [&](const CountdownRoute& candidate) { return map == candidate.world; });
        if (countdown != countdown_routes.end())
        {
            if (!bind_countdown(next, *countdown, world)) return "The placed dream return is unavailable";
            next.dream_return_requested = scope.generation == current_generation && scope.local.Get() == local &&
                scope.dream.Get() == next.dream.Get() && scope.dream_return_requested;
        }
        else
        {
            const auto scripted = std::find_if(scripted_dream_routes.begin(), scripted_dream_routes.end(),
                [&](const ScriptedDreamRoute& candidate) { return map == candidate.world; });
            if (scripted != scripted_dream_routes.end())
            {
                if (!bind_scripted_dream(next, *scripted, world)) return "The scripted dream return is unavailable";
                next.dream_return_requested = scope.generation == current_generation && scope.local.Get() == local &&
                    scope.dream.Get() == next.dream.Get() && scope.dream_return_requested;
            }
            else if (!next.exit_class || !next.overlap_actor || !next.overlap_component || (fixture && !next.fixture_box) ||
                     !next.activate || !next.exit_power) return "The native exit interaction functions are unavailable";
        }
        next.generation = current_generation;
        next.expires = Clock::now() + ttl;
        next.accepting = accepting;
        scope = std::move(next);
        return nullptr;
    }

    namespace reflection = silverfish::weather_reflection;

    constexpr auto slate_package = "/Game/Classes/Maps/Dreams/Slate_P";
    constexpr auto slate_vector = STR("/Script/CoreUObject.Vector");
    constexpr auto slate_rotator = STR("/Script/CoreUObject.Rotator");
    constexpr std::uint8_t slate_falling = 3;
    constexpr double slate_min_depth = -1500., slate_return_plane = -18785.228689655527;
    constexpr double slate_descent_sample = 25., slate_vertical_gap = 240., slate_horizontal_range = 1450.;

    struct SlateMember
    {
        Unreal::FWeakObjectPtr pawn, controller, connection, save;
        double z{};
    };

    struct SlateParty
    {
        Unreal::FWeakObjectPtr world, host, driver, save;
        std::string id;
        std::vector<SlateMember> guests;
        std::optional<double> previous_z;
        Clock::time_point next_poll{}, next_enrollment{};
        std::uint64_t adjustments{};
        std::string detail{"waiting"};
    };

    thread_local SlateParty slate_party;

    bool slate_finite(const Point& value)
    {
        return value.finite() && std::abs(value.x) <= 1e8 && std::abs(value.y) <= 1e8 && std::abs(value.z) <= 1e8;
    }

    bool slate_authority(Unreal::UObject* pawn)
    {
        return live_object(pawn) && pawn->GetClassPrivate() == scope.pawn_class && scope.role &&
            scope.role->GetPropertyValueInContainer(pawn) == 3 && reflection::flag(pawn, STR("Dead")) == false &&
            reflection::flag(pawn, STR("bActorIsBeingDestroyed")) == false;
    }

    bool slate_member_current(const SlateMember& member, const Session::HostRoster& roster)
    {
        auto* pawn = member.pawn.Get();
        auto* controller = member.controller.Get();
        auto* connection = member.connection.Get();
        auto* save = member.save.Get();
        return slate_authority(pawn) && live_object(controller) && live_object(connection) && live_object(save) &&
            actor_world(pawn) == roster.world && actor_world(controller) == roster.world &&
            reflection::object_field(pawn, STR("Controller")) == controller &&
            reflection::object_field(pawn, STR("Save")) == save &&
            reflection::object_field(controller, STR("Pawn")) == pawn &&
            reflection::object_field(controller, STR("Player")) == connection &&
            reflection::object_field(connection, STR("Driver")) == roster.driver &&
            reflection::object_field(connection, STR("PlayerController")) == controller &&
            reflection::object_field(roster.world, STR("NetDriver")) == roster.driver &&
            std::ranges::any_of(roster.guests, [&](const auto& candidate) {
                return candidate.state == Session::RosterMemberState::ready && candidate.pawn == pawn &&
                    candidate.controller == controller && candidate.connection == connection;
            });
    }

    struct SlateMovement
    {
        Unreal::UObject* component{};
        Unreal::FStructProperty* velocity{};
        Unreal::FByteProperty* mode{};

        Point read_velocity() const
        {
            Point value;
            std::memcpy(&value, velocity->ContainerPtrToValuePtr<void>(component), sizeof(value));
            return value;
        }

        bool falling() const { return mode->GetPropertyValueInContainer(component) == slate_falling; }

        void write_velocity(const Point& value) const
        {
            std::memcpy(velocity->ContainerPtrToValuePtr<void>(component), &value, sizeof(value));
        }
    };

    std::optional<SlateMovement> slate_movement(Unreal::UObject* pawn)
    {
        auto* movement = reflection::object_field(pawn, STR("CharacterMovement"));
        auto* base = find<Unreal::UClass>(STR("/Script/Engine.CharacterMovementComponent"));
        auto* vector = find<Unreal::UScriptStruct>(slate_vector);
        if (!live_object(movement) || !base || !movement->IsA(base) ||
            movement->GetOuterPrivate() != pawn || !vector) return {};
        auto* velocity = field<Unreal::FStructProperty>(movement, STR("Velocity"));
        auto* mode = field<Unreal::FByteProperty>(movement, STR("MovementMode"));
        static_assert(sizeof(Point) == 3 * sizeof(double));
        if (!velocity || velocity->GetStruct().Get() != vector || velocity->GetSize() != sizeof(Point) || !mode) return {};
        return SlateMovement{movement, velocity, mode};
    }

    bool place_slate_guest(SlateMember& guest, const Session::HostRoster& roster, const Point& lead,
        const SlateMovement& host_movement, const Point& stock_velocity)
    {
        if (!slate_member_current(guest, roster) || !slate_finite(stock_velocity)) return false;
        auto* pawn = static_cast<Unreal::AActor*>(guest.pawn.Get());
        auto* controller = guest.controller.Get();
        const auto movement = slate_movement(pawn);
        if (!movement) return false;
        const Unreal::FWeakObjectPtr component{movement->component};
        const auto current = [&] {
            return slate_member_current(guest, roster) && component.Get() == movement->component &&
                reflection::object_field(pawn, STR("CharacterMovement")) == movement->component;
        };
        auto rotation = roster.pawn->K2_GetActorRotation();
        const Point aim{rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()};
        if (!slate_finite(aim) || !current()) return false;
        reflection::Call face{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(Point)};
        reflection::Call update{pawn, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        if (!face.structure(STR("NewRotation"), 0, sizeof(Point), slate_rotator) || !update.target) return false;
        const bool falling = host_movement.falling();
        reflection::Call fall{movement->component, STR("/Script/Engine.CharacterMovementComponent:SetMovementMode"), 2, 2};
        if (falling && (!fall.param<Unreal::FByteProperty>(STR("NewMovementMode"), 0, 1) ||
                        !fall.param<Unreal::FByteProperty>(STR("NewCustomMode"), 1, 1))) return false;

        constexpr std::array offsets{Point{110., 0., 0.}, Point{-110., 0., 0.},
                                     Point{0., 110., 0.}, Point{0., -110., 0.}};
        for (const auto& offset : offsets)
        {
            if (!current()) return false;
            if (!pawn->K2_TeleportTo({lead.x + offset.x, lead.y + offset.y, lead.z}, rotation)) continue;
            if (!current()) return false;
            if (falling)
            {
                fall.copy_at(0, slate_falling);
                fall.invoke(movement->component);
                if (!current() || !movement->falling()) return false;
                movement->write_velocity(stock_velocity);
                const auto velocity = movement->read_velocity();
                if (!slate_finite(velocity) || std::abs(velocity.z - stock_velocity.z) > 1.) return false;
            }
            face.copy_at(0, aim);
            face.invoke(controller);
            if (!current()) return false;
            update.invoke(pawn);
            if (!current()) return false;
            guest.z = lead.z;
            return true;
        }
        return false;
    }

    void follow_slate_host(SlateMember& guest, const Session::HostRoster& roster, const Point& host, bool host_falling,
                           const Point& stock_velocity)
    {
        auto* pawn = static_cast<Unreal::AActor*>(guest.pawn.Get());
        if (!slate_member_current(guest, roster)) return;
        const auto at = actor_position(pawn);
        if (!slate_finite(at)) return;
        const bool guest_falling = at.z < guest.z - slate_descent_sample;
        guest.z = at.z;
        const auto delta = at - host;
        slate_party.detail = std::format("{} {} dx={:.1f} dy={:.1f} dz={:.1f}",
            host_falling ? "host_descending" : "host_stationary",
            guest_falling ? "guest_descending" : "guest_stationary", delta.x, delta.y, delta.z);
        const bool past_return = at.z <= slate_return_plane && host.z <= slate_return_plane;
        if ((!past_return && (!host_falling || !guest_falling)) || at.z > slate_min_depth ||
            std::abs(delta.z) <= slate_vertical_gap || delta.x * delta.x + delta.y * delta.y >
                slate_horizontal_range * slate_horizontal_range) return;
        const auto movement = slate_movement(pawn);
        if (!movement) return;
        const Unreal::FWeakObjectPtr component{movement->component};
        reflection::Call update{pawn, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        if (!update.target || !pawn->K2_TeleportTo({at.x, at.y, host.z}, pawn->K2_GetActorRotation()) ||
            !slate_member_current(guest, roster) || component.Get() != movement->component ||
            reflection::object_field(pawn, STR("CharacterMovement")) != movement->component) return;
        if (slate_finite(stock_velocity) && stock_velocity.z < 0.)
        {
            auto velocity = movement->read_velocity();
            if (slate_finite(velocity))
            {
                velocity.z = stock_velocity.z;
                movement->write_velocity(velocity);
            }
        }
        update.invoke(pawn);
        guest.z = host.z;
        ++slate_party.adjustments;
    }

    bool active_host(Unreal::UObject* local)
    {
        return live_object(local) && scope.host && scope.accepting && Clock::now() < scope.expires &&
               actor_world(local) == scope.world.Get() && !game_roster_failure(scope) && owns_local_pawn(scope, local) &&
               scope.role->GetPropertyValueInContainer(local) == 3;
    }

    bool host_is_ready(Unreal::UObject* local)
    {
        return !scope.request_latched && active_host(local);
    }

    Unreal::UObject* matching_door_child(Unreal::UObject* door, const Authored::Route* authored)
    {
        if (!live_object(door) || (authored && authored->mode != Authored::Mode::door)) return nullptr;
        const auto route = authored ? DoorRoute{authored->source_actor, authored->destination_world, authored->entrance}
                                    : scope.route ? scope.route->door : DoorRoute{};
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        if (route.actor.empty() || door->GetName() != route.actor || !scope.door ||
            door->GetClassPrivate() != scope.door->GetOuterPrivate() || actor_world(door) != world ||
            !in_persistent_level(door, world)) return nullptr;

        auto* component = read_object(field<Unreal::FObjectProperty>(door, STR("Level_Exit_BP")), door);
        if (authored && (!live_object(component) || component->GetOuterPrivate() != door ||
            component->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.ChildActorComponent")))) return nullptr;
        auto* child = read_object(field<Unreal::FObjectProperty>(component, STR("ChildActor")), component);
        if (!live_object(child) || child->GetClassPrivate() != scope.exit_class || actor_world(child) != world ||
            (authored && !in_persistent_level(child, world)) ||
            child != read_object(field<Unreal::FObjectProperty>(door, STR("As Level Exit BP")), door)) return nullptr;
        if (!matches_target(door, field<Unreal::FSoftObjectProperty>(door, STR("Next Level")),
                            field<Unreal::FStrProperty>(door, STR("Entrance Tag")), route.destination, route.entrance) ||
            !matches_target(child, field<Unreal::FSoftObjectProperty>(child, STR("NextLevel")),
                            field<Unreal::FStrProperty>(child, STR("Entrance Tag")), route.destination, route.entrance)) return nullptr;
        return child;
    }

    Unreal::UObject* discover_door_child(Unreal::UObject* door, Unreal::UWorld* world)
    {
        if (scope.authored_world.empty() || !active_exit_level(door, world) ||
            !has_route_actor_name(door) || !uses_stock_function(door, scope.door) ||
            !uses_stock_function(door, scope.door_power)) return nullptr;
        auto* component = read_object(field<Unreal::FObjectProperty>(door, STR("Level_Exit_BP")), door);
        if (!live_object(component) || component->GetOuterPrivate() != door ||
            component->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.ChildActorComponent"))) return nullptr;
        auto* child = read_object(field<Unreal::FObjectProperty>(component, STR("ChildActor")), component);
        if (!live_object(child) || !scope.exit_class || !child->IsA(scope.exit_class) ||
            child != read_object(field<Unreal::FObjectProperty>(door, STR("As Level Exit BP")), door) ||
            static_cast<Unreal::AActor*>(child)->GetLevel() != static_cast<Unreal::AActor*>(door)->GetLevel() ||
            !uses_stock_function(child, scope.exit_power) || !uses_stock_function(child, scope.activate)) return nullptr;
        return child;
    }

    std::optional<DiscoveredExit> discover_door_route(Unreal::UObject* door, Unreal::UObject* child)
    {
        if (!child) return {};
        auto route = read_discovered_route(child);
        if (!route) return {};
        auto destination = route->destination + STR('.') + route->destination.substr(route->destination.rfind(STR('/')) + 1);
        if (!matches_target(door, field<Unreal::FSoftObjectProperty>(door, STR("Next Level")),
                            field<Unreal::FStrProperty>(door, STR("Entrance Tag")), destination, route->entrance)) return {};
        return route;
    }

    bool approaching(Unreal::UObject* actor, const Point& at)
    {
        const auto delta = at - scope.approach.position;
        return scope.approach.actor.Get() == actor && Clock::now() < scope.approach.expires &&
            delta.finite() && delta.dot(delta) <= approach_displacement_squared;
    }

    bool crossing_current(Unreal::UObject* local)
    {
        const auto& crossing = scope.crossing;
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        auto* exit = crossing.actor.Get();
        // The exact stock overlap commits the route. Keep that decision while the
        // source checkpoints, provided the world, pawn, exit and live roster still match.
        if (!scope.request_latched || !crossing.ticket || !world || !scope.host ||
            !live_object(local) || actor_world(local) != world || !owns_local_pawn(scope, local) ||
            scope.role->GetPropertyValueInContainer(local) != 3 || game_roster_failure(scope)) return false;
        if (auto* door = crossing.door.Get())
        {
            auto* locked = field<Unreal::FBoolProperty>(door, STR("Locked"));
            if (!locked || locked->GetPropertyValueInContainer(door) || !allows_distance(scope, local) || !exit) return false;
            if (crossing.route)
                return expanded_route(scope, door) == crossing.route && matching_door_child(door, crossing.route) == exit;
            return discover_door_child(door, world) == exit && discover_door_route(door, exit) == crossing.discovered;
        }
        if (!crossing.route) return discover_exit(exit, crossing.box.Get(), world) == crossing.discovered;
        auto* box = crossing.box.Get();
        return expanded_route(scope, exit) == crossing.route && is_expanded_exit(scope, exit, world, *crossing.route) &&
            matches_expanded_exit(exit, *crossing.route) &&
            live_object(box) && box->GetOuterPrivate() == exit &&
            box == read_object(field<Unreal::FObjectProperty>(exit, STR("Box")), exit);
    }

    std::optional<silverfish::native_zone::ExitRequest> read_resident_crossing()
    {
        if (!crossing_current(scope.local.Get()))
        {
            revoke_crossing();
            return {};
        }
        const auto& crossing = scope.crossing;
        const auto* route = crossing.route;
        const RC::StringViewType source = route ? route->source_world : RC::StringViewType{scope.authored_world};
        const bool door = crossing.door.Get() != nullptr;
        if (route)
            return silverfish::native_zone::ExitRequest{crossing.ticket,
                RC::to_utf8_string(source.substr(0, source.rfind(STR('.')))), RC::to_utf8_string(route->destination_package),
                RC::to_utf8_string(route->entrance), RC::to_utf8_string(route->source_actor),
                door ? "door" : "overlap", route->travel_time_step,
                RC::to_utf8_string(route->arrival_actor), RC::to_utf8_string(route->arrival_entrance)};

        auto* actor = door ? crossing.door.Get() : crossing.actor.Get();
        return silverfish::native_zone::ExitRequest{crossing.ticket,
            RC::to_utf8_string(source.substr(0, source.rfind(STR('.')))), RC::to_utf8_string(crossing.discovered.destination),
            RC::to_utf8_string(crossing.discovered.entrance), RC::to_utf8_string(actor->GetName()),
            door ? "discovered-door" : "discovered-overlap", crossing.discovered.time_step};
    }

    bool resident_crossing_owner(Unreal::UWorld* world, std::string_view id, std::int64_t ticket)
    {
        return Unreal::IsInGameThreadRaw() && world && !id.empty() && ticket > 0 &&
            scope.resident_id == id && scope.world.Get() == world &&
            scope.generation == generation.load(std::memory_order_acquire) &&
            scope.crossing.ticket == ticket && scope.crossing.published;
    }

    Unreal::UObject* exit_by_name(std::string_view name)
    {
        if (name.empty() || name.size() > 512 || scope.authored_world.empty()) return nullptr;
        const auto key = RC::to_wstring(name);
        RC::StringType path;
        if (exit_token(key))
        {
            path = scope.authored_world;
            path += STR(":PersistentLevel.");
            path += key;
        }
        else
        {
            constexpr RC::StringViewType level_separator{STR(":PersistentLevel.")};
            const auto level = key.find(level_separator);
            if (!key.starts_with(STR("/")) || level == key.npos ||
                !exit_token(RC::StringViewType{key}.substr(level + level_separator.size()))) return nullptr;
            path = key;
        }
        auto* actor = find<Unreal::UObject>(path.c_str());
        return live_object(actor) && scope.exit_class && actor->IsA(scope.exit_class) && actor->GetPathName() == path
            ? actor : nullptr;
    }

    std::optional<DiscoveredExit> unregistered_exit(Unreal::UObject* exit, Unreal::UWorld* world)
    {
        if (!live_object(exit) || expanded_route(scope, exit) || is_route_exit(scope, exit, world)) return {};
        return discover_exit(exit, read_object(field<Unreal::FObjectProperty>(exit, STR("Box")), exit), world);
    }

    template <typename Visit>
    bool visit_discovered_overlaps(Unreal::UWorld* world, Visit&& visit)
    {
        std::vector<Unreal::AActor*> actors;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, scope.exit_class, actors);
        constexpr std::size_t candidate_limit = 128;
        for (auto* actor : std::span{actors}.first(std::min(actors.size(), candidate_limit)))
        {
            if (!live_object(actor) || !actor->GetActorEnableCollision()) continue;
            auto* parent = field<Unreal::FWeakObjectProperty>(actor, STR("ParentComponent"));
            if (parent && parent->GetPropertyValueInContainer(actor).Get()) continue;
            const auto route = unregistered_exit(actor, world);
            if (!route) continue;
            const auto path = RC::to_utf8_string(actor->GetPathName());
            if (!path.starts_with('/') || path.size() > 512 || path.find_first_of("\r\n\t") != std::string::npos) continue;
            if (!visit(actor, path, route->entrance, parent != nullptr)) return false;
        }
        return true;
    }

    int lua_snapshot_discovered_overlaps(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || scope.generation != generation.load(std::memory_order_acquire) ||
            Clock::now() >= scope.expires || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        if (!live_object(world) || !scope.exit_class || address(world) != static_cast<Address>(lua.get_integer())) return 0;
        std::string rows;
        visit_discovered_overlaps(world, [&](Unreal::AActor*, const std::string& path, const RC::StringType& entrance, bool) {
            rows.append(path).push_back('\t');
            rows.append(RC::to_utf8_string(entrance)).push_back('\n');
            return true;
        });
        lua.set_string(rows);
        return 1;
    }

    int lua_exit_approach_position(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            !scope.host || !scope.accepting || scope.generation != generation.load(std::memory_order_acquire) ||
            Clock::now() >= scope.expires || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2))
            return 0;
        const auto world_address = static_cast<Address>(lua.get_integer());
        const auto pawn_address = static_cast<Address>(lua.get_integer());
        auto* world = scope.world.Get();
        auto* pawn = scope.local.Get();
        auto* driver = scope.roster.driver.Get();
        if (!live_object(world) || !live_object(pawn) || !live_object(driver) ||
            address(world) != world_address || address(pawn) != pawn_address ||
            pawn->GetClassPrivate() != scope.pawn_class || !scope.role ||
            scope.role->GetPropertyValueInContainer(pawn) != 3 || actor_world(pawn) != world ||
            read_object(scope.roster.world_driver, world) != driver)
            return 0;
        const auto position = actor_position(pawn);
        if (!position.finite()) return 0;
        lua.set_number(position.x);
        lua.set_number(position.y);
        lua.set_number(position.z);
        return 3;
    }

    Unreal::UWorld* qualified_wall_world(Address expected)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            !Unreal::UnrealInitializer::ShouldUseHashTables() || scope.authored_world.empty() ||
            scope.generation != generation.load(std::memory_order_acquire) || Clock::now() >= scope.expires) return nullptr;
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        auto* driver = scope.roster.driver.Get();
        return live_object(world) && address(world) == expected && live_object(driver) &&
            read_object(scope.roster.world_driver, world) == driver ? world : nullptr;
    }

    Unreal::UObject* qualified_authored_wall(Unreal::UWorld* world, const Authored::Route& route)
    {
        if (route.mode != Authored::Mode::overlap) return nullptr;
        auto path = scope.authored_world + STR(":PersistentLevel.");
        path.append(route.source_actor);
        auto* actor = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, path.c_str(), false, true);
        if (!live_actor_for_wall(actor) || !is_expanded_exit(scope, actor, world, route) ||
            actor_world(actor) != world || actor->GetPathName() != path) return nullptr;
        auto* tag = field<Unreal::FStrProperty>(actor, STR("Entrance Tag"));
        return tag && RC::StringViewType{*tag->GetPropertyValueInContainer(actor)} == route.entrance ? actor : nullptr;
    }

#include "resident_zone_wall.inc"

    int lua_certify_authored_overlap_wall(const Lua& lua)
    {
        if (lua.get_stack_size() != 4 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_string(4)) return 0;
        auto* world = qualified_wall_world(static_cast<Address>(lua.get_integer()));
        if (!world) return 0;
        const auto actor_address = static_cast<Address>(lua.get_integer());
        const auto name = RC::to_wstring(lua.get_string());
        const auto entrance = RC::to_wstring(lua.get_string());
        const auto* route = Authored::find(scope.authored_world, name);
        if (!route || route->entrance != entrance || !actor_address ||
            address(qualified_authored_wall(world, *route)) != actor_address) return 0;
        lua.set_bool(true);
        return 1;
    }

    bool wall_actor_token(std::string_view name)
    {
        return !name.empty() && std::ranges::all_of(name, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
    }

    struct WallActorWrapper
    {
        std::string key;
        Unreal::FWeakObjectPtr actor;
        const void* userdata{};
    };

    struct AuthoredWallStorage
    {
        Unreal::FWeakObjectPtr world, driver;
        std::uint64_t generation{};
        const void* table{};
        std::vector<WallActorWrapper> values;
    };

    thread_local AuthoredWallStorage authored_wall_storage;

    void clear_wall_storage_table(lua_State* stack, int table)
    {
        lua_pushnil(stack);
        while (lua_next(stack, table))
        {
            lua_pop(stack, 1);
            lua_pushvalue(stack, -1);
            lua_pushnil(stack);
            lua_rawset(stack, table);
        }
    }

    void append_authored_wall_sources(const Lua& lua, Unreal::UWorld* world, bool reuse)
    {
        auto* stack = lua.get_lua_state();
        const auto routes = Authored::for_world(scope.authored_world);
        if (reuse) lua_pushvalue(stack, 3);
        else lua_createtable(stack, 0, static_cast<int>(routes.size()));
        const auto result = lua_gettop(stack);
        auto& storage = authored_wall_storage;
        const auto table = lua_topointer(stack, result);
        auto* driver = scope.roster.driver.Get();
        if (reuse && (storage.table != table || storage.world.Get() != world || storage.driver.Get() != driver ||
            storage.generation != scope.generation || storage.values.size() != routes.size()))
        {
            clear_wall_storage_table(stack, result);
            storage = {world, driver, scope.generation, table, {}};
            storage.values.reserve(routes.size());
            for (const auto& route : routes) storage.values.push_back({RC::to_utf8_string(route.source_actor)});
        }

        for (std::size_t index = 0; index < routes.size(); ++index)
        {
            const auto& route = routes[index];
            auto* actor = qualified_authored_wall(world, route);
            if (!reuse)
            {
                if (!actor) continue;
                lua.set_string(RC::to_utf8_string(route.source_actor));
                RC::LuaType::auto_construct_object(lua, actor);
                lua_rawset(stack, result);
                continue;
            }

            auto& value = storage.values[index];
            lua.set_string(value.key);
            lua_pushvalue(stack, -1);
            lua_rawget(stack, result);
            if (!actor && lua_isnil(stack, -1))
            {
                value.actor = Unreal::FWeakObjectPtr{};
                value.userdata = nullptr;
                lua_pop(stack, 2);
                continue;
            }
            // The weak identity rejects an actor replaced at the same address. A
            // table entry is reusable only if it still contains that actor's wrapper.
            if (actor && value.actor.Get() == actor && value.userdata == lua_topointer(stack, -1) &&
                luaL_testudata(stack, -1, "AActor") &&
                lua.get_userdata<RC::LuaType::AActor>(-1, true).get_remote_cpp_object() == actor)
            {
                lua_pop(stack, 2);
                continue;
            }
            lua_pop(stack, 1);
            if (actor) RC::LuaType::auto_construct_object(lua, actor);
            else lua_pushnil(stack);
            value.actor = actor;
            value.userdata = actor ? lua_topointer(stack, -1) : nullptr;
            lua_rawset(stack, result);
        }
    }

    int lua_snapshot_wall_overlap_sources(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw()) return 0;
        auto* stack = lua.get_lua_state();
        const auto arguments = lua_gettop(stack);
        if ((arguments != 2 && arguments != 3) || !lua_isinteger(stack, 1) || !lua_isboolean(stack, 2) ||
            (arguments == 3 && !lua_isnil(stack, 3) && !lua_istable(stack, 3))) return 0;
        auto* world = qualified_wall_world(static_cast<Address>(lua_tointeger(stack, 1)));
        if (!world || !scope.exit_class) return 0;
        const bool discover = lua_toboolean(stack, 2);
        if (!lua_checkstack(stack, 8)) return 0;
        append_authored_wall_sources(lua, world, lua_istable(stack, 3));
        if (!discover) return 1;
        lua_newtable(stack);
        const auto discovered_index = lua_gettop(stack);
        const bool complete = visit_discovered_overlaps(world, [&](Unreal::AActor* actor, const std::string& path,
            const RC::StringType& entrance, bool parent_known) {
            constexpr std::string_view separator = ":PersistentLevel.";
            const auto level = path.rfind(separator);
            const auto name = level != path.npos ? std::string_view{path}.substr(level + separator.size()) : std::string_view{};
            if (!wall_actor_token(name) || !live_actor_for_wall(actor)) return true;
            auto* box = read_object(field<Unreal::FObjectProperty>(actor, STR("Box")), actor);
            auto* overlaps = field<Unreal::FBoolProperty>(box, STR("bGenerateOverlapEvents"));
            // Let UE4SS's stock getters decide if this engine schema differs.
            if (!parent_known || !overlaps) return false;
            if (!overlaps->GetPropertyValueInContainer(box)) return true;
            lua.set_string(path);
            lua_createtable(stack, 0, 6);
            RC::LuaType::auto_construct_object(lua, actor);
            lua_setfield(stack, -2, "fixture");
            lua.set_string(RC::to_utf8_string(entrance));
            lua_setfield(stack, -2, "tag");
            lua.set_string(name);
            lua_setfield(stack, -2, "name");
            lua_pushboolean(stack, in_persistent_level(actor, world));
            lua_setfield(stack, -2, "persistent");
            lua_pushliteral(stack, "overlap");
            lua_setfield(stack, -2, "kind");
            lua_pushboolean(stack, true);
            lua_setfield(stack, -2, "discovered");
            lua_rawset(stack, discovered_index);
            return true;
        });
        if (!complete)
        {
            lua_pop(stack, 1);
            return 1;
        }
        return 2;
    }

    int lua_exit_approach(const Lua& lua)
    {
        bool allowed{};
        if (Unreal::IsInGameThreadRaw() && scope.generation == generation.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 1 && lua.is_string(1))
        {
            const auto name = lua.get_string();
            auto* local = scope.local.Get();
            if (scope.crossing.ticket && !scope.authored_request && !crossing_current(local)) revoke_crossing();
            auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
            if (!name.empty() && name.size() <= 512 && world && !scope.authored_world.empty())
            {
                const auto actor_name = RC::to_wstring(name);
                const auto same_exit = [&](Unreal::UObject* exit) {
                    return exit && (exit_token(actor_name)
                        ? exit->GetName() == actor_name && in_persistent_level(exit, world)
                        : exit->GetPathName() == actor_name);
                };
                auto* exit = scope.crossing.actor.Get();
                if (same_exit(exit))
                {
                    allowed = scope.authored_request || crossing_current(local);
                }
                else if (host_is_ready(local))
                {
                    const auto position = actor_position(local);
                    exit = scope.approach.actor.Get();
                    if (!allows_distance_from(scope, position))
                    {
                        allowed = same_exit(exit) && approaching(exit, position);
                    }
                    else
                    {
                        if (!same_exit(exit)) exit = exit_by_name(name);
                        const auto* route = expanded_route(scope, exit);
                        const bool qualified = route
                            ? is_expanded_exit(scope, exit, world, *route) && matches_expanded_exit(exit, *route)
                            : unregistered_exit(exit, world).has_value();
                        if (qualified)
                        {
                            scope.approach.actor = exit;
                            scope.approach.position = position;
                            scope.approach.expires = Clock::now() + approach_ttl;
                            allowed = true;
                        }
                    }
                }
            }
            if (!allowed) scope.approach = {};
        }
        lua.set_bool(allowed);
        return 1;
    }

    int lua_exit_crossing(const Lua& lua)
    {
        bool accepted{};
        if (Unreal::IsInGameThreadRaw() && scope.generation == generation.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 3 && lua.is_integer(1) && lua.is_string(2) && lua.is_integer(3))
        {
            const auto ticket = lua.get_integer();
            const auto destination = lua.get_string();
            const auto step = lua.get_integer();
            const auto& crossing = scope.crossing;
            const RC::StringViewType expected = crossing.route ? crossing.route->destination_package : crossing.discovered.destination;
            const auto time = crossing.route ? crossing.route->travel_time_step.value_or(0) : crossing.discovered.time_step;
            const bool matching = ticket > 0 && ticket == crossing.ticket &&
                destination == RC::to_utf8_string(expected) && step == time;
            if (matching && crossing.published)
            {
                accepted = crossing_current(scope.local.Get());
                if (!accepted) revoke_crossing();
            }
        }
        lua.set_bool(accepted);
        return 1;
    }

    void queue_request(const Authored::Route* authored, std::string_view legacy_event)
    {
        scope.request_latched = true;
        scope.authored_request = authored;
        scope.event = authored ? std::string_view{} : legacy_event;
    }

    void handle_door_interaction(Iteration& iteration, Unreal::UObject* door, void* locals)
    {
        auto* player = read_object(scope.door_player, locals);
        auto* local = scope.local.Get();
        if (!scope.host || !player || player != local)
        {
            iteration.PreventOriginalFunctionCall();
            scope.door_event = "guest_denied";
            return;
        }
        const auto* authored = expanded_route(scope, door);
        auto* child = matching_door_child(door, authored);
        std::optional<DiscoveredExit> discovered;
        if (!authored && !scope.resident_id.empty()) child = nullptr;
        if (!child && !authored)
        {
            child = discover_door_child(door, static_cast<Unreal::UWorld*>(scope.world.Get()));
            discovered = discover_door_route(door, child);
            if (!discovered) child = nullptr;
        }
        auto* locked = field<Unreal::FBoolProperty>(door, STR("Locked"));
        auto* hit = read_object(scope.door_hit, locals);
        if (!child || !locked || !hit || (hit != read_object(field<Unreal::FObjectProperty>(door, STR("Box")), door) &&
            hit != read_object(field<Unreal::FObjectProperty>(door, STR("SK_DungeonDoor_01")), door)))
        {
            iteration.PreventOriginalFunctionCall();
            scope.door_event = "unsupported_door";
            return;
        }
        if (!host_is_ready(local) || !(distance_squared(local, door) <= max_interaction_squared) || !allows_distance(scope, local))
        {
            iteration.PreventOriginalFunctionCall();
            scope.door_event = "host_out_of_range";
            return;
        }
        if (locked->GetPropertyValueInContainer(door))
        {
            scope.door_event = "host_locked";
            return;
        }

        // The stock unlocked branch starts its animation, then powers this
        // exact child after 0.75 seconds. That child owns the travel handoff.
        scope.pending_door = door;
        scope.pending_door_route = std::move(discovered);
        scope.pending_child = child;
        scope.pending_expires = Clock::now() + ttl;
        scope.door_event = "host_opening";
    }

    void handle_exit_power(Iteration& iteration, Unreal::UObject* context, void* locals)
    {
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented() || context != scope.pending_child.Get()) return;
        auto* door = scope.pending_door.Get();
        auto* local = scope.local.Get();
        auto* locked = field<Unreal::FBoolProperty>(door, STR("Locked"));
        const auto* authored = expanded_route(scope, door);
        const auto discovered = std::exchange(scope.pending_door_route, std::nullopt);
        scope.pending_door.Reset();
        scope.pending_child.Reset();
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        auto* child = discovered ? discover_door_child(door, world) : matching_door_child(door, authored);
        std::string_view detail;
        if (!door || !locked || !locals || !scope.exit_powered || !scope.exit_instigator)
            detail = "stock_power_context";
        else if (!scope.exit_powered->GetPropertyValueInContainer(locals))
            detail = "stock_power_disabled";
        else if (read_object(scope.exit_instigator, locals))
            detail = "stock_power_instigator";
        else if (locked->GetPropertyValueInContainer(door))
            detail = "stock_door_locked";
        else if (child != context)
            detail = "stock_door_child_changed";
        else if (discovered && discover_door_route(door, child) != discovered)
            detail = "stock_door_route_changed";
        else if ((discovered || (authored && !scope.resident_id.empty())) &&
            crossing_sequence >= (std::int64_t{1} << 53) - 1)
            detail = "stock_door_request_unavailable";
        else if (Clock::now() >= scope.pending_expires)
            detail = "stock_power_late";
        else if (!host_is_ready(local))
            detail = "host_not_ready";
        else if (!allows_distance(scope, local))
            detail = "party_out_of_range";
        if (!detail.empty())
        {
            scope.door_event = "handoff_denied";
            scope.door_detail = detail;
            return;
        }
        if (discovered || (authored && !scope.resident_id.empty()))
        {
            scope.crossing.actor = context;
            scope.crossing.door = door;
            scope.crossing.route = authored;
            if (discovered) scope.crossing.discovered = *discovered;
            scope.crossing.ticket = ++crossing_sequence;
            scope.request_latched = true;
        }
        else
        {
            queue_request(authored, "door_request");
        }
        scope.door_event = "travel_requested";
    }

    void handle_scripted_dream(Iteration& iteration, Unreal::UFunction* callee, void* locals)
    {
        if (callee == scope.dream_script)
        {
            if (locals && std::ranges::find(scope.scripted_dream->blocked_entries,
                                           scope.dream_entry->GetPropertyValueInContainer(locals)) !=
                          scope.scripted_dream->blocked_entries.end())
                iteration.PreventOriginalFunctionCall();
            return;
        }

        iteration.PreventOriginalFunctionCall();
        // Black Ocean's OnEndPlay callback supplies a stone, not a verified collector.
        if (!iteration.OriginalFunctionCallPrevented() || !scope.actor_overlap || !locals) return;
        auto* local = scope.local.Get();
        auto* trigger = scope.dream_trigger.Get();
        if (!live_object(trigger) || actor_world(trigger) != scope.world.Get() ||
            read_object(scope.dream_overlapped_actor, locals) != trigger ||
            read_object(scope.dream_other_actor, locals) != local || !host_is_ready(local)) return;

        ActorOverlapParams params{local};
        trigger->ProcessEvent(scope.actor_overlap, &params);
        if (params.overlapping) scope.dream_return_requested = true;
    }

    void finish_exit_probe(Iteration&, Unreal::UObject* actor, Unreal::UFunction* function, void*)
    {
        if (actor && function == scope.overlap && Unreal::IsInGameThreadRaw() && actor == scope.probing_exit.Get())
        {
            scope.probing_exit.Reset();
            scope.probing_box.Reset();
        }
    }

    void intercept(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee, void* locals)
    {
        if (!Unreal::IsInGameThreadRaw() || !context || !callee || !installed.load(std::memory_order_acquire) ||
            scope.generation != generation.load(std::memory_order_acquire)) return;
        if (!scope.resident_guest_visit.empty())
        {
            const bool stock_return = (scope.countdown || scope.scripted_dream) &&
                (callee == scope.dream_power || callee == scope.dream_script || callee == scope.dream_early_event ||
                 callee == scope.prep || callee == scope.load || callee == scope.load_save);
            const bool stock_exit = callee == scope.overlap || callee == scope.activate || callee == scope.door ||
                callee == scope.exit_power || callee == scope.door_power;
            if ((!stock_return && !stock_exit) || !resident_guest_current(scope)) return;
        }
        if (scope.scripted_dream && scope.dream.Get() == context &&
            (callee == scope.dream_script || callee == scope.dream_early_event))
        {
            if (!iteration.OriginalFunctionCallPrevented()) handle_scripted_dream(iteration, callee, locals);
            return;
        }
        if (scope.countdown && scope.dream.Get() == context &&
            (callee == scope.dream_power || callee == scope.dream_script) && locals &&
            !iteration.OriginalFunctionCallPrevented())
        {
            if (callee == scope.dream_power)
            {
                const auto powered = scope.dream_powered->GetPropertyValueInContainer(locals);
                auto* instigator = read_object(scope.dream_instigator, locals);
                auto* local = scope.local.Get();
                iteration.PreventOriginalFunctionCall();
                const bool host_power = scope.countdown->accepts_host_power && instigator == local;
                const bool world_power = scope.countdown->accepts_world_power &&
                    (!instigator || (instigator->GetClassPrivate() != scope.pawn_class &&
                                    actor_world(instigator) == scope.world.Get()));
                if (powered && iteration.OriginalFunctionCallPrevented() && host_is_ready(local) &&
                    (host_power || world_power))
                {
                    scope.dream_return_requested = true;
                }
            }
            else
            {
                const auto entry = scope.dream_entry->GetPropertyValueInContainer(locals);
                if (entry == countdown_timed_return || entry == countdown_signal_return) iteration.PreventOriginalFunctionCall();
            }
            return;
        }
        const bool is_overlap = callee == scope.overlap;
        const bool is_instance = callee == scope.prep || callee == scope.load || callee == scope.load_save;
        if (!is_overlap && !is_instance && callee != scope.activate && callee != scope.door &&
            callee != scope.exit_power && callee != scope.door_power) return;
        auto* world = scope.world.Get();
        if (!world || iteration.OriginalFunctionCallPrevented()) return;
        if (is_instance)
        {
            if (scope.instance.Get() != context) return;
        }
        else if (callee == scope.door || callee == scope.door_power ||
                 ((is_overlap || callee == scope.activate || callee == scope.exit_power) &&
                  scope.exit_class && context->IsA(scope.exit_class)))
        {
            if (!active_exit_level(context, static_cast<Unreal::UWorld*>(world))) return;
        }
        else if (actor_world(context) != world) return;

        if (callee == scope.door)
        {
            handle_door_interaction(iteration, context, locals);
            return;
        }
        if (callee == scope.exit_power)
        {
            handle_exit_power(iteration, context, locals);
            return;
        }
        if (callee == scope.door_power)
        {
            auto* instigator = read_object(scope.door_instigator, locals);
            if (instigator && instigator->GetClassPrivate() == scope.pawn_class &&
                (!scope.host || instigator != scope.local.Get()))
            {
                iteration.PreventOriginalFunctionCall();
                scope.door_event = "guest_denied";
            }
            return;
        }

        // Let the stock overlap evaluate its own conditions on a new exit. Only a
        // nested, stock ActivateLevel can commit it; every direct load stays blocked.
        auto* local_pawn = scope.local.Get();
        if (callee == scope.activate && context == scope.probing_exit.Get())
        {
            iteration.PreventOriginalFunctionCall();
            auto* box = scope.probing_box.Get();
            scope.probing_exit.Reset();
            scope.probing_box.Reset();
            if (!iteration.OriginalFunctionCallPrevented() || !host_is_ready(local_pawn) ||
                (!approaching(context, actor_position(local_pawn)) && !allows_distance(scope, local_pawn)) ||
                crossing_sequence >= (std::int64_t{1} << 53) - 1) return;
            if (auto route = discover_exit(context, box, static_cast<Unreal::UWorld*>(world)))
            {
                scope.crossing.actor = context;
                scope.crossing.box = box;
                scope.crossing.discovered = std::move(*route);
                scope.crossing.ticket = ++crossing_sequence;
                scope.request_latched = true;
            }
            return;
        }

        auto* other = is_overlap ? read_object(scope.overlap_actor, locals) : nullptr;
        if (other && other->GetClassPrivate() != scope.pawn_class) return;
        if (is_overlap && other && other == local_pawn && host_is_ready(other) &&
            !expanded_route(scope, context) &&
            (!scope.resident_id.empty() || !is_route_exit(scope, context, static_cast<Unreal::UWorld*>(world))))
        {
            auto* box = read_object(scope.overlap_component, locals);
            if (discover_exit(context, box, static_cast<Unreal::UWorld*>(world)))
            {
                if (approaching(context, actor_position(other)) || allows_distance(scope, other))
                {
                    scope.probing_exit = context;
                    scope.probing_box = box;
                    return;
                }
                iteration.PreventOriginalFunctionCall();
                scope.event = "too_far";
                return;
            }
        }
        iteration.PreventOriginalFunctionCall();
        if (!is_overlap || !iteration.OriginalFunctionCallPrevented() || scope.request_latched || !other) return;
        auto* local = scope.local.Get();
        if (!scope.host || other != local)
        {
            scope.event = "guest_denied";
            return;
        }
        const auto* authored = expanded_route(scope, context);
        auto* exit_world = static_cast<Unreal::UWorld*>(world);
        const bool qualified = authored ? is_expanded_exit(scope, context, exit_world, *authored)
                                       : scope.fixture.Get() && is_route_exit(scope, context, exit_world);
        auto* component = read_object(scope.overlap_component, locals);
        auto* box = authored ? field<Unreal::FObjectProperty>(context, STR("Box")) : scope.fixture_box;
        if (!qualified || !component || component != read_object(box, context) ||
            (authored && (!live_object(component) || component->GetOuterPrivate() != context ||
                component->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.BoxComponent")))))
        {
            scope.event = "unsupported_exit";
            return;
        }
        if (!host_is_ready(local))
        {
            scope.event = "host_not_ready";
            return;
        }
        const auto crossed = actor_position(local);
        const bool crossed_open_wall = authored && approaching(context, crossed);
        if (!crossed_open_wall && !allows_distance(scope, local))
        {
            scope.event = "too_far";
            return;
        }
        const bool secondary = !authored && is_secondary_exit(scope, context);
        if (authored ? !matches_expanded_exit(context, *authored) : !matches_authored_route(scope, context, secondary))
        {
            scope.event = "destination_mismatch";
            return;
        }
        if (authored)
        {
            if (crossing_sequence >= (std::int64_t{1} << 53) - 1) return;
            scope.crossing.actor = context;
            scope.crossing.box = component;
            scope.crossing.route = authored;
            scope.crossing.ticket = ++crossing_sequence;
        }
        scope.approach = {};
        queue_request(authored, secondary ? "secondary_request" : "request");
    }

    int lua_set_scope(const Lua& lua)
    {
        const char* failure = "The native zone hook is unavailable or received invalid arguments";
        if (Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) && lua.get_stack_size() == 5 &&
            lua.is_integer(1) && lua.is_integer(2) && lua.is_integer(3) && lua.is_bool(4) && lua.is_bool(5))
        {
            const auto local = lua.get_integer();
            const auto remote = lua.get_integer();
            const auto fixture = lua.get_integer();
            const auto host = lua.get_bool();
            const auto accepting = lua.get_bool();
            const auto remote_address = static_cast<Address>(remote);
            const auto roster = remote > 0 ? std::span<const Address>{&remote_address, 1} : std::span<const Address>{};
            if (local > 0 && remote >= 0 && fixture >= 0)
                failure = configure(static_cast<Address>(local), static_cast<Address>(fixture), host, accepting, roster);
        }
        lua.set_bool(!failure);
        if (!failure) return 1;
        lua.set_string(failure);
        return 2;
    }

    int lua_set_roster(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        const char* failure = "The native zone hook is unavailable or received invalid arguments";
        bool clear_wall{};
        if (Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) &&
            count >= 4 && count <= 4 + static_cast<int>(max_remote_players) &&
            lua.is_integer(1) && lua.is_integer(2) && lua.is_bool(3) && lua.is_bool(4))
        {
            bool valid = true;
            for (int index = 5; index <= count; ++index)
            {
                if (!lua.is_integer(index)) valid = false;
            }
            if (valid)
            {
                const auto local = lua.get_integer();
                const auto fixture = lua.get_integer();
                const auto host = lua.get_bool();
                const auto accepting = lua.get_bool();
                std::array<Address, max_remote_players> addresses{};
                const auto remotes = std::span{addresses}.first(static_cast<std::size_t>(count - 4));
                for (auto& remote : remotes)
                {
                    const auto value = lua.get_integer();
                    if (value <= 0) valid = false;
                    remote = static_cast<Address>(value);
                }
                if (valid && local > 0 && fixture >= 0)
                {
                    failure = configure(static_cast<Address>(local), static_cast<Address>(fixture), host, accepting, remotes);
                    static const bool walls_enabled = env_flag("SILVERFISH_COOP_NATIVE_ZONE_WALLS");
                    if (!failure && host && accepting && walls_enabled)
                    {
                        auto* pawn = scope.local.Get();
                        clear_wall = live_actor_for_wall(pawn) && scope.role &&
                            scope.role->GetPropertyValueInContainer(pawn) == 3 &&
                            std::ranges::all_of(scope.roster.players(), [](const RemotePlayer& remote) {
                                return live_actor_for_wall(remote.pawn.Get());
                            }) && allows_distance(scope, pawn);
                    }
                }
            }
        }
        lua.set_bool(!failure);
        if (clear_wall)
        {
            lua.set_nil();
            lua.set_bool(true);
            return 3;
        }
        if (!failure) return 1;
        lua.set_string(failure);
        return 2;
    }

    int lua_clear(const Lua&)
    {
        silverfish::native_zone::clear_scope();
        return 0;
    }

    int lua_pause(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw() && scope.generation == generation.load(std::memory_order_acquire))
        {
            scope.accepting = false;
            scope.approach = {};
        }
        return 0;
    }

    int lua_take_event(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || scope.generation != generation.load(std::memory_order_acquire) || scope.event.empty())
        {
            lua.set_nil();
            return 1;
        }
        lua.set_string(scope.event);
        scope.event = {};
        return 1;
    }

    int lua_take_authored_route(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || scope.generation != generation.load(std::memory_order_acquire) ||
            !scope.resident_id.empty()) return 0;
        const auto* route = scope.authored_request;
        const auto& crossing = scope.crossing;
        const bool discovered = crossing.ticket && !crossing.route && !crossing.published;
        if (!route && !discovered) return 0;
        scope.authored_request = nullptr;
        auto* local = scope.local.Get();
        if (scope.crossing.ticket ? !crossing_current(local) : !active_host(local) || !allows_distance(scope, local))
        {
            scope.request_latched = false;
            scope.crossing = {};
            scope.event = "request_unavailable";
            return 0;
        }
        scope.crossing.published = scope.crossing.ticket != 0;
        const RC::StringViewType source = discovered ? RC::StringViewType{scope.authored_world} : route->source_world;
        lua.set_string(RC::to_string(source.substr(0, source.rfind(STR('.')))));
        if (discovered)
        {
            lua.set_string(RC::to_string(crossing.discovered.destination));
            lua.set_string(RC::to_string(crossing.discovered.entrance));
            auto* door = crossing.door.Get();
            lua.set_string(RC::to_string((door ? door : crossing.actor.Get())->GetName()));
            lua.set_string(door ? "discovered-door" : "discovered-overlap");
            lua.set_integer(crossing.discovered.time_step);
            lua.set_integer(crossing.ticket);
            return 7;
        }
        lua.set_string(RC::to_string(route->destination_package));
        lua.set_string(RC::to_string(route->entrance));
        lua.set_string(RC::to_string(route->source_actor));
        lua.set_string(route->mode == Authored::Mode::door ? "door" : "overlap");
        if (route->travel_time_step) lua.set_integer(*route->travel_time_step);
        else lua.set_nil();
        if (scope.crossing.ticket) lua.set_integer(scope.crossing.ticket);
        else lua.set_nil();
        return 7;
    }

    int lua_take_door_event(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || scope.generation != generation.load(std::memory_order_acquire) || scope.door_event.empty())
        {
            lua.set_nil();
            return 1;
        }
        lua.set_string(scope.door_event);
        if (scope.door_event == "handoff_denied" && !scope.door_detail.empty()) lua.set_string(scope.door_detail);
        else lua.set_nil();
        scope.door_event = {};
        scope.door_detail = {};
        return 2;
    }

    int lua_release_request(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw() && scope.generation == generation.load(std::memory_order_acquire))
        {
            scope.request_latched = false;
            scope.authored_request = nullptr;
            scope.approach = {};
            scope.crossing = {};
        }
        return 0;
    }

    int lua_inspect_exchange(const Lua& lua)
    {
        const bool match = Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) &&
            scope.generation == generation.load(std::memory_order_acquire) && live_object(scope.dream.Get()) &&
            (!scope.actor_overlap || live_object(scope.dream_trigger.Get())) &&
            lua.get_stack_size() == 1 && lua.is_integer(1) &&
            address(scope.dream.Get()) == static_cast<Address>(lua.get_integer()) && Clock::now() < scope.expires;
        lua.set_bool(match);
        lua.set_string(match ? "native_countdown_guard_ready" : "native_countdown_guard_unavailable");
        return 2;
    }

    int lua_take_exchange_return(const Lua& lua)
    {
        bool requested = false;
        if (Unreal::IsInGameThreadRaw() && scope.generation == generation.load(std::memory_order_acquire) &&
            scope.dream.Get() && host_is_ready(scope.local.Get()))
        {
            requested = scope.dream_return_requested;
            scope.dream_return_requested = false;
        }
        lua.set_bool(requested);
        return 1;
    }
}

namespace silverfish::native_zone
{
    bool configure_resident_host(const Session::HostRoster& roster, std::string_view id)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire)) return false;
        const auto current_generation = generation.load(std::memory_order_acquire);
        const auto decline = [] {
            if (!scope.resident_id.empty())
            {
                scope.accepting = false;
                scope.approach = {};
                revoke_crossing();
            }
            return false;
        };
        auto* local = roster.pawn;
        auto* world = roster.world;
        if (id.empty() || !world || !roster.driver || !roster.controller || !live_object(local) ||
            actor_world(local) != world || roster.guests.size() > max_remote_players) return decline();
        if (scope.generation == current_generation && scope.local.Get() && scope.resident_id.empty()) return false;

        const bool complete = std::ranges::all_of(roster.guests, [](const Session::RosterMember& member) {
            return member.state == Session::RosterMemberState::ready && member.pawn && member.controller && member.connection;
        });
        const bool same_host = scope.generation == current_generation && scope.resident_id == id &&
            scope.local.Get() == local && scope.world.Get() == world && scope.roster.driver.Get() == roster.driver &&
            scope.resident_controller.Get() == roster.controller;
        if (same_host)
        {
            if (!owns_local_pawn(scope, local)) return decline();
            scope.expires = Clock::now() + ttl;
            if (!complete)
            {
                decline();
                observe_resident_walls(world, local);
                return false;
            }
            // The driver can reorder its connections while the party checkpoints.
            // Preserve a crossing when the exact pawn/controller/connection triples still match.
            if (std::ranges::is_permutation(scope.roster.players(), roster.guests, {},
                [](const RemotePlayer& member) {
                    return std::array{member.pawn.Get(), member.controller.Get(), member.connection.Get()};
                },
                [](const Session::RosterMember& member) {
                    return std::array<Unreal::UObject*, 3>{member.pawn, member.controller, member.connection};
                }))
            {
                scope.accepting = !game_roster_failure(scope);
                if (!scope.accepting) decline();
                observe_resident_walls(world, local);
                return scope.accepting;
            }
        }
        decline();
        Scope next;
        next.pawn_class = find<Unreal::UClass>(pawn_path);
        next.exit_class = find<Unreal::UClass>(exit_path);
        if (!next.pawn_class || local->GetClassPrivate() != next.pawn_class) return false;
        next.host = true;
        next.local = local;
        next.resident_controller = roster.controller;
        next.resident_id = id;
        next.roster.driver = roster.driver;
        if (complete)
        {
            next.roster.count = roster.guests.size();
            for (std::size_t index = 0; index < next.roster.count; ++index)
            {
                const auto& member = roster.guests[index];
                next.roster.remotes[index] = {member.pawn, member.controller, member.connection};
            }
        }
        if (configure_stock(next, world, current_generation, complete, complete)) return false;
        observe_resident_walls(world, local);
        return complete;
    }

    static bool configure_resident_guest(const Session::Snapshot& snapshot, std::string_view id)
    {
        if (id.empty() || !installed.load(std::memory_order_acquire) || snapshot.pawns.empty() ||
            !snapshot.server_connection || !live_object(snapshot.world)) return false;
        const auto& local = snapshot.pawns.front();
        if (!live_object(local.actor) || local.guest_slot || local.controller != snapshot.controller) return false;
        const auto visit = native_guest_join::ordinary_visit(snapshot);
        if (!visit || visit->scope != id || !live_object(visit->save)) return false;
        const auto current_generation = generation.load(std::memory_order_acquire);
        if (scope.generation != current_generation || scope.host || scope.resident_id != id ||
            scope.world.Get() != snapshot.world || scope.local.Get() != local.actor ||
            scope.resident_controller.Get() != snapshot.controller || scope.roster.driver.Get() != snapshot.driver ||
            scope.resident_guest_visit != visit->visit || scope.resident_guest_server.Get() != snapshot.server_connection ||
            scope.resident_guest_save.Get() != visit->save)
        {
            Scope next;
            next.pawn_class = find<Unreal::UClass>(pawn_path);
            next.exit_class = find<Unreal::UClass>(exit_path);
            if (!next.pawn_class || local.actor->GetClassPrivate() != next.pawn_class) return false;
            next.local = local.actor;
            next.resident_controller = snapshot.controller;
            next.resident_id = id;
            next.resident_guest_visit = visit->visit;
            next.resident_guest_server = snapshot.server_connection;
            next.resident_guest_save = visit->save;
            next.roster.driver = snapshot.driver;
            if (configure_stock(next, snapshot.world, current_generation, false, true)) return false;
        }
        if (!resident_guest_current(scope)) return false;
        scope.expires = Clock::now() + ttl;
        return true;
    }

    std::optional<DreamGuard> observe_resident_dream(const Session::Snapshot& snapshot, std::string_view id)
    {
        if (!Unreal::IsInGameThreadRaw()) return {};
        auto* world = snapshot.world;
        const bool host = !snapshot.server_connection;
        if (!host)
        {
            if (configure_resident_guest(snapshot, id))
                observe_resident_walls(world, scope.local.Get());
            else if (!scope.resident_guest_visit.empty())
                clear_scope();
        }

        const bool supported = snapshot.map.starts_with("/Game/Classes/Maps/Dreams/") ||
            snapshot.map == "/Game/Classes/Maps/Maps_Dungeons/Exchange_01_P";
        if (!supported || !live_object(world)) return {};
        const auto map = world->GetPathName();
        const auto countdown = std::ranges::find(countdown_routes, map, &CountdownRoute::world);
        const auto scripted = std::ranges::find(scripted_dream_routes, map, &ScriptedDreamRoute::world);
        if (countdown == countdown_routes.end() && scripted == scripted_dream_routes.end()) return {};

        const auto blocked = DreamGuard{false, {}, "native_countdown_guard_unavailable"};
        if (id.empty() || !installed.load(std::memory_order_acquire) || snapshot.pawns.empty()) return blocked;
        const auto& local = snapshot.pawns.front();
        if (scope.generation != generation.load(std::memory_order_acquire) || scope.host != host ||
            scope.resident_id != id || scope.world.Get() != world || scope.local.Get() != local.actor ||
            scope.resident_controller.Get() != snapshot.controller || scope.roster.driver.Get() != snapshot.driver ||
            !live_object(local.actor) || local.guest_slot || local.controller != snapshot.controller)
            return blocked;
        if (host && (!live_object(local.save) || !native_host_resume::ordinary_active() ||
            native_save_scope::selected_id() != id ||
            read_object(field<Unreal::FObjectProperty>(scope.instance.Get(), STR("SaveSlot_Ref")), scope.instance.Get()) != local.save))
            return blocked;
        auto* actor = scope.dream.Get();
        if (!live_object(actor) || Clock::now() >= scope.expires ||
            (scope.actor_overlap && !live_object(scope.dream_trigger.Get()))) return blocked;
        return DreamGuard{true, RC::to_utf8_string(actor->GetName()), "native_countdown_guard_ready",
            host && scope.dream_return_requested && host_is_ready(local.actor)};
    }

    std::optional<SlateFormation> observe_resident_slate(const Session::HostRoster& roster, std::string_view id)
    {
        if (!Unreal::IsInGameThreadRaw()) return {};
        if (roster.map != slate_package || !live_object(roster.world) || roster.world->GetPathName() != slate_world)
        {
            if (!slate_party.id.empty()) slate_party = {};
            return {};
        }
        auto* save = reflection::object_field(roster.pawn, STR("Save"));
        const bool ready = !id.empty() && native_host_resume::ordinary_active() && native_save_scope::selected_id() == id &&
            scope.generation == generation.load(std::memory_order_acquire) && scope.host && scope.resident_id == id &&
            scope.world.Get() == roster.world && scope.local.Get() == roster.pawn && scope.resident_controller.Get() == roster.controller &&
            scope.roster.driver.Get() == roster.driver && Clock::now() < scope.expires && live_object(scope.dream.Get()) &&
            scope.scripted_dream && scope.scripted_dream->world == slate_world && slate_authority(roster.pawn) &&
            owns_local_pawn(scope, roster.pawn) && live_object(save) &&
            reflection::object_field(scope.instance.Get(), STR("SaveSlot_Ref")) == save;
        if (!ready) return {};
        if (slate_party.world.Get() != roster.world || slate_party.host.Get() != roster.pawn ||
            slate_party.driver.Get() != roster.driver || slate_party.save.Get() != save || slate_party.id != id)
        {
            slate_party = {};
            slate_party.world = roster.world;
            slate_party.host = roster.pawn;
            slate_party.driver = roster.driver;
            slate_party.save = save;
            slate_party.id = id;
        }
        const auto result = [] {
            return SlateFormation{slate_party.adjustments, slate_party.guests.size(), slate_party.detail};
        };
        const auto now = Clock::now();
        if (now < slate_party.next_poll) return result();
        slate_party.next_poll = now + std::chrono::milliseconds(50);
        std::erase_if(slate_party.guests, [&](const auto& member) { return !slate_member_current(member, roster); });

        const auto movement = slate_movement(roster.pawn);
        const auto at = actor_position(roster.pawn);
        if (!movement || !slate_finite(at)) return result();
        const auto velocity = movement->read_velocity();
        const bool falling = slate_party.previous_z && at.z < *slate_party.previous_z - slate_descent_sample;
        slate_party.previous_z = at.z;
        slate_party.detail = falling ? "host_descending" : "host_stationary";
        if (at.z <= slate_min_depth)
            for (auto& enrolled : slate_party.guests) follow_slate_host(enrolled, roster, at, falling, velocity);

        if (now >= slate_party.next_enrollment && roster.guests.size() > slate_party.guests.size())
        {
            slate_party.next_enrollment = now + std::chrono::milliseconds(250);
            for (const auto& guest : native_host_guest_save::live_guests(roster, save, id))
            {
                if (std::ranges::any_of(slate_party.guests, [&](const auto& member) { return member.pawn.Get() == guest.pawn; }))
                    continue;
                SlateMember enrolled{guest.pawn, guest.controller, guest.connection, guest.save};
                if (place_slate_guest(enrolled, roster, at, *movement, velocity))
                    slate_party.guests.push_back(enrolled);
            }
        }
        return result();
    }

    bool publish_resident_request()
    {
        if (!Unreal::IsInGameThreadRaw() || scope.resident_id.empty() ||
            scope.generation != generation.load(std::memory_order_acquire) || !scope.request_latched ||
            !scope.crossing.ticket || scope.crossing.published) return false;

        const auto request = read_resident_crossing();
        if (!request) return false;
        const auto ticket = std::to_string(request->ticket);
        std::string record{"authored-request\t"};
        record.append(ticket).append("\t").append(request->source).append("\t").append(request->destination)
            .append("\t").append(request->entrance).append("\t").append(request->actor).append("\t").append(request->kind)
            .append("\t").append(request->travel_time_step ? std::to_string(*request->travel_time_step) : "-")
            .append("\t").append(ticket);
        if (!local_bridge::queue_input(std::move(record))) return false;
        scope.crossing.published = true;
        scope.authored_request = nullptr;
        return true;
    }

    std::optional<ExitRequest> resident_request(Unreal::UWorld* world, std::string_view id, std::int64_t ticket)
    {
        return resident_crossing_owner(world, id, ticket) ? read_resident_crossing() : std::nullopt;
    }

    bool release_resident_request(Unreal::UWorld* world, std::string_view id, std::int64_t ticket)
    {
        if (!resident_crossing_owner(world, id, ticket)) return false;
        scope.approach = {};
        revoke_crossing();
        return true;
    }

    void append_runtime_walls(std::string& frame)
    {
        if (scope.host && !scope.resident_id.empty() && resident_walls.world.Get() == scope.world.Get() &&
            !resident_walls.runtime_rows.empty())
            frame.append("native-runtime-exit-walls\t").append(resident_walls.runtime_rows).push_back('\n');
    }

    bool apply_runtime_walls(Unreal::UWorld* world, std::string_view visit, std::string_view shapes)
    {
        if (!Unreal::IsInGameThreadRaw() || scope.host || scope.countdown || scope.scripted_dream ||
            scope.generation != generation.load(std::memory_order_acquire) || visit != scope.resident_guest_visit ||
            world != resident_walls.world.Get() || scope.local.Get() != resident_walls.pawn.Get() ||
            !resident_guest_current(scope)) return false;
        auto rows = parse_projected_walls(shapes);
        if (!rows) return false;
        const auto at = actor_position(scope.local.Get());
        if (!at.finite()) return false;
        resident_walls.projected_visit = visit;
        resident_walls.projected_expiry = Clock::now() + projected_wall_lease;
        resident_walls.projected_rows = std::move(*rows);
        reconcile_projected_walls(world, at);
        return true;
    }

    void clear_resident_host()
    {
        if (Unreal::IsInGameThreadRaw() && scope.host && !scope.resident_id.empty()) clear_scope();
    }

    void clear_resident_guest()
    {
        if (Unreal::IsInGameThreadRaw() && !scope.resident_guest_visit.empty()) clear_scope();
    }

    std::string_view cooked_campaign_world_status(std::string_view package)
    {
        if (!world_path::package(package) || package == "/Game/Classes/Maps/MainMenu_P") return "missing";
        if (!Unreal::IsInGameThreadRaw()) return "unavailable";
        const auto result = map_package_status(RC::to_wstring(package));
        if (result == "world") return result;
        if (result == "missing" || result == "non-world" || result == "invalid-package") return "missing";
        return "unavailable";
    }

    bool cooked_campaign_world(std::string_view package)
    {
        return cooked_campaign_world_status(package) == "world";
    }

    std::optional<std::string> creator_destination(std::string_view target)
    {
        constexpr std::string_view editor = "/Game/Classes/Maps/CharacterSelect_Map_P";
        if (!Unreal::IsInGameThreadRaw() || target.empty() || target == editor) return {};
        if (world_path::package(target))
            return cooked_campaign_world(target) ? std::optional{std::string{target}} : std::nullopt;
        if (target.size() > 96 || !std::ranges::all_of(target, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        })) return {};

        auto* query = find<Unreal::UFunction>(STR("/Script/AssetRegistry.AssetRegistry:GetAssetsByPath"));
        auto* registry = Unreal::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_class = find<Unreal::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        auto* path = field<Unreal::FNameProperty>(query, STR("PackagePath"));
        auto* out = field<Unreal::FArrayProperty>(query, STR("OutAssetData"));
        auto* recursive = field<Unreal::FBoolProperty>(query, STR("bRecursive"));
        auto* on_disk = field<Unreal::FBoolProperty>(query, STR("bIncludeOnlyOnDiskAssets"));
        auto* found = query ? Unreal::CastField<Unreal::FBoolProperty>(query->GetReturnProperty()) : nullptr;
        auto* row = out ? Unreal::CastField<Unreal::FStructProperty>(out->GetInner()) : nullptr;
        auto* asset = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.AssetData"));
        auto* class_path = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.TopLevelAssetPath"));
        auto* name = field<Unreal::FNameProperty>(asset, STR("AssetName"));
        auto* package = field<Unreal::FNameProperty>(asset, STR("PackageName"));
        auto* type = field<Unreal::FStructProperty>(asset, STR("AssetClassPath"));
        alignas(16) std::array<std::byte, 48> storage{};
        if (!query || !registry || !registry_class || !registry->IsA(registry_class) || registry->IsUnreachable() ||
            registry->HasAnyFlags(static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed)) ||
            query->GetNumParms() != 5 || query->GetParmsSize() > storage.size() ||
            !path || !out || !recursive || !on_disk || !found || !row || !asset || row->GetStruct().Get() != asset ||
            !name || !package || !type || !class_path || type->GetStruct().Get() != class_path ||
            type->GetSize() != sizeof(Unreal::FTopLevelAssetPath)) return {};

        const auto expected = Unreal::FName{RC::to_wstring(target).c_str(), Unreal::FNAME_Find};
        if (expected.IsNone()) return {};
        *path->ContainerPtrToValuePtr<Unreal::FName>(storage.data()) = Unreal::FName{STR("/Game/Classes/Maps")};
        recursive->SetPropertyValueInContainer(storage.data(), true);
        on_disk->SetPropertyValueInContainer(storage.data(), true);
        out->InitializeValue_InContainer(storage.data());
        const auto destroy = [out](std::byte* buffer) { out->DestroyValue_InContainer(buffer); };
        const std::unique_ptr<std::byte, decltype(destroy)> cleanup{storage.data(), destroy};
        registry->ProcessEvent(query, storage.data());
        if (!found->GetPropertyValueInContainer(storage.data())) return {};

        Unreal::FScriptArrayHelper assets(out, out->ContainerPtrToValuePtr<void>(storage.data()));
        const auto engine = Unreal::FName{STR("/Script/Engine")};
        const auto world = Unreal::FName{STR("World")};
        std::optional<std::string> destination;
        for (int index = 0; index < assets.Num(); ++index)
        {
            const auto* data = assets.GetRawPtr(index);
            if (*name->ContainerPtrToValuePtr<Unreal::FName>(data) != expected) continue;
            const auto& asset_type = *type->ContainerPtrToValuePtr<Unreal::FTopLevelAssetPath>(data);
            if (asset_type.GetPackageName() != engine || asset_type.GetAssetName() != world) continue;
            auto candidate = RC::to_string(package->ContainerPtrToValuePtr<Unreal::FName>(data)->ToString());
            if (!world_path::package(std::string_view{candidate}) || candidate == editor ||
                candidate == "/Game/Classes/Maps/MainMenu_P") continue;
            if (destination && *destination != candidate) return {};
            destination = std::move(candidate);
        }
        return destination;
    }

    Unreal::UWorld* gameplay_world_for_actor(Unreal::AActor* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !live_object(actor)) return nullptr;
        auto* world = controller_gameplay_world(actor);
        return active_exit_level(actor, world, false) ? world : nullptr;
    }

    bool visible_actor_level(Unreal::AActor* actor, Unreal::UWorld* world)
    {
        return active_exit_level(actor, world);
    }

    bool loaded_actor_level(Unreal::AActor* actor, Unreal::UWorld* world)
    {
        return active_exit_level(actor, world, false);
    }

    static Unreal::UObject* streamed_level(Unreal::UWorld* world, std::string_view package)
    {
        if (!Unreal::IsInGameThreadRaw() || !live_object(world) || !world_path::package(package)) return nullptr;
        const auto text = RC::to_wstring(package);
        const Unreal::FName name{text.c_str(), Unreal::FNAME_Find};
        return name.IsNone() ? nullptr : loaded_streaming_level(world, name);
    }

    bool streamed_level_loaded(Unreal::UWorld* world, std::string_view package)
    {
        return streamed_level(world, package) != nullptr;
    }

    bool streamed_level_visible(Unreal::UWorld* world, std::string_view package)
    {
        const auto level = streamed_level(world, package);
        return level && level_visible(level);
    }

    struct LevelActorPath
    {
        std::string_view owner, package, leaf;
    };

    static std::optional<LevelActorPath> level_actor_path(std::string_view path)
    {
        constexpr std::string_view separator{":PersistentLevel."};
        const auto level = path.find(separator);
        const auto owner = path.substr(0, level);
        const auto dot = owner.find('.');
        if (path.size() > 384 || level == path.npos || dot == owner.npos) return {};
        const auto package = owner.substr(0, dot);
        const auto leaf = path.substr(level + separator.size());
        if (!world_path::package(package) || !exit_token(RC::to_wstring(owner.substr(dot + 1))) ||
            !exit_token(RC::to_wstring(leaf))) return {};
        return LevelActorPath{owner, package, leaf};
    }

    bool registered_streamed_actor_unavailable(Unreal::UWorld* world, std::string_view path)
    {
        if (!Unreal::IsInGameThreadRaw() || !live_object(world)) return false;
        const auto parsed = level_actor_path(path);
        if (!parsed) return false;
        const auto current = RC::to_utf8_string(world->GetPathName());
        if (parsed->package == std::string_view{current}.substr(0, current.find('.'))) return false;
        const auto package_text = RC::to_wstring(parsed->package);
        const Unreal::FName name{package_text.c_str(), Unreal::FNAME_Find};
        if (name.IsNone()) return false;
        auto* descriptor = streaming_level_descriptor(world, name);
        if (!descriptor) return false;
        const auto loaded = level_from_streaming_descriptor(descriptor);
        return loaded && (!*loaded || !level_visible(*loaded));
    }

    static Unreal::AActor* lookup_level_actor(Unreal::UWorld* world, std::string_view path, bool visible, bool streamed_only)
    {
        if (!Unreal::IsInGameThreadRaw() || !live_object(world) ||
            !Unreal::UnrealInitializer::ShouldUseHashTables() || !Unreal::FUObjectHashTables::IsAvailable())
            return nullptr;
        const auto parsed = level_actor_path(path);
        if (!parsed) return nullptr;
        const auto [owner, package, leaf] = *parsed;
        const auto world_path = RC::to_utf8_string(world->GetPathName());
        auto* persistent = read_object(field<Unreal::FObjectProperty>(world, STR("PersistentLevel")), world);
        auto* owned_level = persistent;
        if (owner == world_path)
        {
            if (streamed_only || !live_object(persistent)) return nullptr;
        }
        else
        {
            if (package == std::string_view{world_path}.substr(0, world_path.find('.'))) return nullptr;
            const auto package_name = RC::to_wstring(package);
            const Unreal::FName loaded_name{package_name.c_str(), Unreal::FNAME_Find};
            if (loaded_name.IsNone()) return nullptr;
            owned_level = loaded_streaming_level(world, loaded_name);
            if (!owned_level || owned_level == persistent || (visible && !level_visible(owned_level))) return nullptr;
        }

        const auto actor_name = RC::to_wstring(leaf);
        const Unreal::FName name{actor_name.c_str(), Unreal::FNAME_Find};
        if (name.IsNone()) return nullptr;
        auto* found = Unreal::FUObjectHashTables::Get().StaticFindObjectFast(nullptr, owned_level, name);
        auto* actor = live_object(found) ? Unreal::Cast<Unreal::AActor>(found) : nullptr;
        return actor && actor->GetOuterPrivate() == owned_level && actor->GetLevel() == owned_level &&
            RC::to_utf8_string(actor->GetPathName()) == path ? actor : nullptr;
    }

    Unreal::AActor* find_level_actor(Unreal::UWorld* world, std::string_view path)
    {
        return lookup_level_actor(world, path, true, false);
    }

    Unreal::AActor* find_streamed_level_actor(Unreal::UWorld* world, std::string_view path, bool visible)
    {
        return lookup_level_actor(world, path, visible, true);
    }

    void install_hooks()
    {
        if (!enabled()) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, void* parameters) {
                if (context && function && installed.load(std::memory_order_acquire) && Unreal::IsInGameThreadRaw() &&
                    guard_streamed_level_controller(iteration, context, function)) return;
                intercept(iteration, context, function, parameters);
            }, {false, false, owner, STR("Stock map lifecycle and level exit events")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*) {
                intercept(iteration, context, frame.Node(), frame.Locals());
            }, {false, false, owner, STR("Stock level exit script")});
        callbacks[2] = Hook::RegisterProcessEventPostCallback(finish_exit_probe,
            {false, false, owner, STR("Release the stock exit overlap probe")});
        callbacks[3] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            [](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*) {
                finish_exit_probe(iteration, context, frame.Node(), frame.Locals());
            }, {false, false, owner, STR("Release the stock exit script probe")});
        installed.store(std::ranges::all_of(callbacks, [](auto id) { return id != Hook::ERROR_ID; }), std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        clear_scope();
        inactive_streamed_level_controllers.clear();
        for (auto& id : callbacks)
        {
            if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
            id = Hook::ERROR_ID;
        }
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        clear_scope();
        lua.register_function("SilverfishSetNativeZoneScope", lua_set_scope);
        lua.register_function("SilverfishSetNativeZoneRoster", lua_set_roster);
        lua.register_function("SilverfishClearNativeZoneScope", lua_clear);
        lua.register_function("SilverfishPauseNativeZoneScope", lua_pause);
        lua.register_function("SilverfishSetNativeExitApproach", lua_exit_approach);
        lua.register_function("SilverfishReadNativeExitApproachPosition", lua_exit_approach_position);
        lua.register_function("SilverfishCertifyNativeAuthoredOverlapWall", lua_certify_authored_overlap_wall);
        lua.register_function("SilverfishSnapshotDiscoveredOverlaps", lua_snapshot_discovered_overlaps);
        lua.register_function("SilverfishSnapshotNativeWallOverlapSources", lua_snapshot_wall_overlap_sources);
        lua.register_function("SilverfishInspectMapPackage", lua_inspect_map_package);
        lua.register_function("SilverfishSnapshotNativeWorldActorPaths", lua_snapshot_world_actor_paths);
        lua.register_function("SilverfishCheckNativeExitCrossing", lua_exit_crossing);
        lua.register_function("SilverfishTakeNativeZoneEvent", lua_take_event);
        lua.register_function("SilverfishTakeNativeAuthoredRoute", lua_take_authored_route);
        lua.register_function("SilverfishTakeNativeDoorEvent", lua_take_door_event);
        lua.register_function("SilverfishReleaseNativeZoneRequest", lua_release_request);
        lua.register_function("SilverfishInspectNativeExchangeCountdown", lua_inspect_exchange);
        lua.register_function("SilverfishTakeNativeExchangeReturn", lua_take_exchange_return);
    }

    void clear_scope()
    {
        generation.fetch_add(1, std::memory_order_release);
        if (Unreal::IsInGameThreadRaw())
        {
            clear_resident_walls();
            scope = {};
            authored_wall_storage = {};
            slate_party = {};
        }
    }
}
