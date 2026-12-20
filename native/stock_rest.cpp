#include "stock_rest.hpp"

#include "loaded_object.hpp"
#include "guest_join.hpp"
#include "guest_regen.hpp"
#include "host_resume.hpp"
#include "host_travel.hpp"
#include "resident_party_view.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <numeric>
#include <numbers>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;
    namespace rest = silverfish::native_stock_rest;
    namespace session = silverfish::session_observation;
    namespace host_resume = silverfish::native_host_resume;
    namespace guest_join = silverfish::native_guest_join;
    using Vector = std::array<double, 3>;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto bed_class = STR("/Game/Classes/Actors/SavePoint_BP.SavePoint_BP_C");
    constexpr auto alternate_class =
        STR("/Game/Classes/ScriptingActors/LevelExit_Spawn_BP.LevelExit_Spawn_BP_C");
    constexpr auto interaction_path = STR("/Game/Classes/Actors/SavePoint_BP.SavePoint_BP_C:SendInteractionToActor");
    constexpr auto bed_script_path = STR("/Game/Classes/Actors/SavePoint_BP.SavePoint_BP_C:ExecuteUbergraph_SavePoint_BP");
    constexpr auto sleep_path = STR("/Game/Classes/Actors/SavePoint_BP.SavePoint_BP_C:GoToSleep");
    constexpr auto screen_class = STR("/Game/Classes/GUI/New/SleepScreen.SleepScreen_C");
    constexpr auto screen_script = STR("/Game/Classes/GUI/New/SleepScreen.SleepScreen_C:ExecuteUbergraph_SleepScreen");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto gameplay_mode = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:EnterGameplayMode");
    constexpr auto menu_mode = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:EnterMenuMode");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto day_class = STR("/Game/Classes/Actors/DayCycle_SunControler_BP.DayCycle_SunControler_BP_C");
    constexpr auto antfarm_class = STR("/Game/Classes/AntFarm/AntfarmController.AntfarmController_C");
    constexpr auto bed_id_library = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C");
    constexpr auto bed_id_function = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:Calc_UniqueID");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto scope_lease = std::chrono::milliseconds(1250);
    constexpr auto request_lease = std::chrono::seconds(2);
    constexpr std::int32_t max_hours = 10;
    constexpr int max_clients = 4;

    struct Profile
    {
        RC::StringViewType world;
        RC::StringViewType bed;
    };

    // Stock scripted defaults and saves that store only the short level name.
    constexpr std::array<Profile, 11> profiles{{
        {STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P.DeadBridge_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P.DeadEnd_01_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/Lake_01_P.Lake_01_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"), STR("SavePoint_BP_C_3")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P.RuinFeilds_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/SouthEast_Road_P.SouthEast_Road_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_OverWorld/StoneMaze_P.StoneMaze_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_SafeZones/ArtifactForge_P.ArtifactForge_P"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_SafeZones/Borough.Borough"), STR("SavePoint_BP_C_1")},
        {STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P"), STR("SavePoint_BP_C_1")},
    }};

    struct Authorization
    {
        rest::Selection selection;
        Clock::time_point expires;
        std::optional<rest::Result> result;
    };

    struct Resident
    {
        std::string save_scope;
        Unreal::FWeakObjectPtr save;
        std::optional<Authorization> active;
        std::optional<Authorization> previous;
    };

    struct Guard
    {
        std::uint64_t generation{};
        bool host{};
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr player;
        Unreal::FWeakObjectPtr world;
        Unreal::FWeakObjectPtr driver;
        Unreal::FWeakObjectPtr server;
        Unreal::FWeakObjectPtr instance;
        Unreal::UClass* pawn_type{};
        Unreal::UClass* controller_type{};
        Unreal::UClass* bed_type{};
        Unreal::UClass* connection_type{};
        Unreal::UFunction* interaction{};
        Unreal::UFunction* sleep{};
        Unreal::UFunction* bed_script{};
        Unreal::UFunction* fixture_menu_mode{};
        Unreal::UFunction* fixture_gameplay_mode{};
        Unreal::FObjectProperty* interaction_player{};
        std::uint64_t guest_denials{};
        std::string_view status{"unbound"};
    };

    struct Scope
    {
        std::uint64_t generation{};
        Clock::time_point expires{};
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr bed;
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr player;
        Unreal::FWeakObjectPtr world;
        Unreal::FWeakObjectPtr driver;
        Unreal::FWeakObjectPtr instance;
        Unreal::FWeakObjectPtr save;
        Unreal::UFunction* sleep{};
        Unreal::FIntProperty* hours{};
        bool pending{};
        Clock::time_point request_expires{};
        std::int32_t selection{};
        bool insomnia{};
        std::string_view status{"unbound"};
    };

    std::atomic<bool> installed{};
    std::atomic<std::uint64_t> generation{1};
    std::array<Hook::GlobalCallbackId, 2> callbacks{Hook::ERROR_ID, Hook::ERROR_ID};
    thread_local Guard guard;
    thread_local Scope scope;
    thread_local Resident resident;
    thread_local std::uint64_t sequence{};
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;

    bool env(const char* key)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), key) == 0 &&
               size == value.size() && value[0] == '1';
    }

    bool enabled() { return env("SILVERFISH_COOP_NATIVE_ZONE"); }

    using silverfish::loaded_objects::find;

    template <typename T>
    T* field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* value = owner ? Unreal::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    Unreal::UObject* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* value = field<Unreal::FObjectProperty>(object, name);
        return value ? value->GetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool is_live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool is_false(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* value = field<Unreal::FBoolProperty>(object, name);
        return value && !value->GetPropertyValueInContainer(object);
    }

    bool actor_in_world(Unreal::UObject* object, Unreal::UObject* world)
    {
        return is_live(object) && is_false(object, STR("bActorIsBeingDestroyed")) &&
               static_cast<Unreal::AActor*>(object)->GetWorld() == world;
    }

    bool has_role(Unreal::UObject* object, std::uint8_t expected)
    {
        auto* role = field<Unreal::FByteProperty>(object, STR("Role"));
        return role && role->GetPropertyValueInContainer(object) == expected;
    }

    bool authority(Unreal::UObject* object, Unreal::UObject* world)
    {
        return actor_in_world(object, world) && has_role(object, 3);
    }

    Address address(Unreal::UObject* object)
    {
        return reinterpret_cast<Address>(object);
    }

    bool sole_local_player(Unreal::UObject* instance, Unreal::UObject* player)
    {
        auto* array = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        if (!entry) return false;
        Unreal::FScriptArrayHelper players(array, array->ContainerPtrToValuePtr<void>(instance));
        return players.Num() == 1 && entry->GetObjectPropertyValue(players.GetRawPtr()) == player;
    }

    RC::StringType placed_path(RC::StringViewType world, RC::StringViewType name)
    {
        RC::StringType path{world};
        path += STR(":PersistentLevel.");
        path += name;
        return path;
    }

    bool is_input(Unreal::FProperty* property, int offset)
    {
        return property && property->GetOffset_Internal() == offset &&
               property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
               !property->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
    }

    bool live_guard(const Guard& current)
    {
        auto* world = current.world.Get();
        auto* pawn = current.pawn.Get();
        auto* controller = current.controller.Get();
        auto* instance = current.instance.Get();
        auto* net = current.driver.Get();
        auto* local = current.player.Get();
        if (!is_live(world) || !is_live(instance) || !is_live(net) || !is_live(local) ||
            !actor_in_world(pawn, world) || !actor_in_world(controller, world) ||
            !has_role(pawn, current.host ? 3 : 2) || !has_role(controller, current.host ? 3 : 2))
            return false;

        if (object_field(world, STR("NetDriver")) != net || object_field(net, STR("World")) != world ||
            object_field(world, STR("OwningGameInstance")) != instance ||
            object_field(pawn, STR("Controller")) != controller || object_field(controller, STR("Pawn")) != pawn ||
            object_field(controller, STR("Player")) != local || !sole_local_player(instance, local) ||
            !field<Unreal::FObjectProperty>(net, STR("ServerConnection"))) return false;

        auto* connection = object_field(net, STR("ServerConnection"));
        if (current.host) return !connection;
        return is_live(connection) && connection == current.server.Get() && connection->IsA(current.connection_type) &&
               object_field(connection, STR("Driver")) == net;
    }

    bool guarded_bed(Unreal::UObject* context)
    {
        return is_live(context) && context->IsA(guard.bed_type) &&
            is_false(context, STR("bActorIsBeingDestroyed")) &&
            silverfish::native_zone::visible_actor_level(static_cast<Unreal::AActor*>(context),
                static_cast<Unreal::UWorld*>(guard.world.Get()));
    }

    bool configure_guard(Unreal::UObject* pawn, bool host)
    {
        const auto epoch = generation.load(std::memory_order_acquire);
        if (guard.generation == epoch && guard.host == host && guard.pawn.Get() == pawn)
            return live_guard(guard);

        auto* actor = is_live(pawn) ? Unreal::Cast<Unreal::AActor>(pawn) : nullptr;
        auto* world = actor ? actor->GetWorld() : nullptr;
        if (!is_live(world) || !Unreal::UnrealInitializer::ShouldUseHashTables()) return false;

        Guard next;
        next.host = host;
        next.pawn_type = find<Unreal::UClass>(pawn_class);
        next.controller_type = find<Unreal::UClass>(controller_class);
        next.connection_type = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        auto* local_type = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* rest_type = find<Unreal::UClass>(bed_class);
        next.bed_type = rest_type;
        auto* instance_type = find<Unreal::UClass>(instance_class);
        auto* scene_type = find<Unreal::UClass>(STR("/Script/Engine.SceneComponent"));
        if (!next.pawn_type || !next.controller_type || !next.connection_type || !local_type ||
            !rest_type || !instance_type || !scene_type) return false;

        if (pawn->GetClassPrivate() != next.pawn_type) return false;
        next.pawn = pawn;
        auto* controller = object_field(pawn, STR("Controller"));
        auto* player = object_field(controller, STR("Player"));
        auto* instance = object_field(world, STR("OwningGameInstance"));
        if (!is_live(controller) || controller->GetClassPrivate() != next.controller_type ||
            !is_live(instance) || instance->GetClassPrivate() != instance_type ||
            !is_live(player) || !player->IsA(local_type)) return false;

        next.world = world;
        next.controller = controller;
        next.player = player;
        next.instance = instance;
        next.driver = object_field(world, STR("NetDriver"));
        next.server = object_field(next.driver.Get(), STR("ServerConnection"));
        next.interaction = find<Unreal::UFunction>(interaction_path);
        next.sleep = find<Unreal::UFunction>(sleep_path);
        next.bed_script = find<Unreal::UFunction>(bed_script_path);
        next.interaction_player = field<Unreal::FObjectProperty>(next.interaction, STR("Player"));
        auto* hit = field<Unreal::FObjectProperty>(next.interaction, STR("HitComponent"));
        if (!next.interaction || !next.sleep || !next.bed_script ||
            next.interaction->GetOuterPrivate() != rest_type || next.sleep->GetOuterPrivate() != rest_type ||
            next.bed_script->GetOuterPrivate() != rest_type || !is_input(next.interaction_player, 0) ||
            next.interaction_player->GetPropertyClass().Get() != next.pawn_type || !is_input(hit, sizeof(void*)) ||
            hit->GetPropertyClass().Get() != scene_type || next.interaction->GetNumParms() != 2 ||
            next.interaction->GetParmsSize() != 2 * sizeof(void*) || next.interaction->GetReturnProperty() ||
            !live_guard(next)) return false;

        next.generation = epoch;
        next.status = "armed";
        guard = next;
        return true;
    }

    constexpr bool named_object(RC::StringViewType name)
    {
        return !name.empty() && name.size() <= 96 && name != STR("-") &&
            std::ranges::all_of(name, silverfish::content_paths::asset_token<RC::StringViewType::value_type>);
    }

    constexpr std::optional<RC::StringViewType> saved_bed_name(RC::StringViewType bed, RC::StringViewType level)
    {
        if (level.empty() || bed.size() > 160 || bed.size() <= level.size() + 2 || !bed.ends_with(STR('-')))
            return {};
        const auto split = bed.size() - level.size() - 2;
        const auto name = bed.substr(0, split);
        if (bed[split] != STR('-') || bed.substr(split + 1, level.size()) != level || !named_object(name)) return {};
        return name;
    }

    bool streamed_bed_path(RC::StringViewType path, RC::StringViewType map)
    {
        constexpr RC::StringViewType separator{STR(":PersistentLevel.")};
        const auto level = path.find(separator);
        const auto owner = path.substr(0, level);
        const auto dot = owner.find(STR('.'));
        if (path.size() > 256 || level == path.npos || dot == owner.npos) return false;
        const auto package = owner.substr(0, dot);
        return package != map && silverfish::world_path::package(package) &&
            named_object(owner.substr(dot + 1)) && named_object(path.substr(level + separator.size()));
    }

    bool visible_level_actor(Unreal::UObject* actor, Unreal::UObject* world)
    {
        if (!is_live(actor) || !is_false(actor, STR("bActorIsBeingDestroyed")) ||
            !named_object(actor->GetName())) return false;
        auto* placed = static_cast<Unreal::AActor*>(actor);
        // UE4SS GetWorld follows outers to the streamed package's world.
        // Verify that the active world owns and shows this level.
        return actor->GetOuterPrivate() == placed->GetLevel() &&
            silverfish::native_zone::visible_actor_level(placed, static_cast<Unreal::UWorld*>(world));
    }

    bool visible_placed_actor(Unreal::UObject* actor, Unreal::UObject* world)
    {
        return visible_level_actor(actor, world) && actor->HasAnyFlags(Unreal::RF_WasLoaded);
    }

    std::optional<RC::StringViewType> rest_start_name(RC::StringViewType marker)
    {
        constexpr RC::StringViewType prefix{STR("start:")};
        if (!marker.starts_with(prefix) || !named_object(marker.substr(prefix.size()))) return {};
        return marker.substr(prefix.size());
    }

    Unreal::AActor* persistent_recovery_start(Unreal::UWorld* world, RC::StringViewType exact_name = {});

    bool persistent_actor(Unreal::UObject* actor, Unreal::UObject* world)
    {
        return actor_in_world(actor, world) && actor->HasAnyFlags(Unreal::RF_WasLoaded) &&
            static_cast<Unreal::AActor*>(actor)->GetLevel() == object_field(world, STR("PersistentLevel")) &&
            named_object(actor->GetName());
    }

    struct BedSettings
    {
        std::uint8_t faction;
        std::int32_t minimum;
        Unreal::UObject* alternate;
    };

    std::optional<BedSettings> bed_settings(Unreal::UObject* bed, Unreal::UObject* world)
    {
        auto* base = find<Unreal::UClass>(bed_class);
        if (!base || !is_live(bed) || !bed->IsA(base) || !visible_level_actor(bed, world)) return {};
        for (const auto* path : {interaction_path, sleep_path, bed_script_path})
        {
            auto* function = find<Unreal::UFunction>(path);
            if (!function || bed->GetFunctionByNameInChain(function->GetFName()) != function) return {};
        }
        auto* faction = field<Unreal::FByteProperty>(bed, STR("Faction"));
        auto* minimum = field<Unreal::FIntProperty>(bed, STR("MinSafeRep"));
        auto* arrow = object_field(bed, STR("Arrow"));
        auto* alternate = object_field(bed, STR("Safe_AltSpawn"));
        if (!faction || !minimum || !is_live(arrow) || arrow->GetOuterPrivate() != bed ||
            arrow->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.ArrowComponent")) ||
            (alternate && (!is_live(alternate) || alternate->GetClassPrivate() != find<Unreal::UClass>(alternate_class) ||
                           !visible_placed_actor(alternate, world) ||
                           (!persistent_actor(alternate, world) &&
                            static_cast<Unreal::AActor*>(alternate)->GetLevel() !=
                                static_cast<Unreal::AActor*>(bed)->GetLevel())))) return {};
        return BedSettings{faction->GetPropertyValueInContainer(bed), minimum->GetPropertyValueInContainer(bed), alternate};
    }

    bool qualified_guest(Unreal::UObject* pawn)
    {
        if (!guard.host) return pawn == guard.pawn.Get();
        auto* world = guard.world.Get();
        if (!is_live(pawn) || pawn == guard.pawn.Get() || pawn->GetClassPrivate() != guard.pawn_type ||
            !authority(pawn, world)) return false;
        auto* controller = object_field(pawn, STR("Controller"));
        if (!is_live(controller) || controller->GetClassPrivate() != guard.controller_type ||
            !authority(controller, world) || object_field(controller, STR("Pawn")) != pawn) return false;
        auto* connection = object_field(controller, STR("Player"));
        auto* net = guard.driver.Get();
        if (!is_live(connection) || !connection->IsA(guard.connection_type) ||
            object_field(connection, STR("Driver")) != net ||
            object_field(connection, STR("OwningActor")) != controller ||
            object_field(connection, STR("PlayerController")) != controller) return false;

        auto* clients = field<Unreal::FArrayProperty>(net, STR("ClientConnections"));
        auto* entry = clients ? Unreal::CastField<Unreal::FObjectProperty>(clients->GetInner()) : nullptr;
        if (!entry) return false;
        Unreal::FScriptArrayHelper remotes(clients, clients->ContainerPtrToValuePtr<void>(net));
        if (remotes.Num() < 1 || remotes.Num() > max_clients) return false;
        int matches = 0;
        for (int index = 0; index < remotes.Num(); ++index)
            if (entry->GetObjectPropertyValue(remotes.GetRawPtr(index)) == connection) ++matches;
        return matches == 1;
    }

    bool live_scope(const Scope& current)
    {
        auto* world = current.world.Get();
        auto* pawn = current.pawn.Get();
        auto* bed = current.bed.Get();
        auto* controller = current.controller.Get();
        auto* instance = current.instance.Get();
        auto* save = current.save.Get();
        auto* net = current.driver.Get();
        auto* local = current.player.Get();
        if (!is_live(world) || !is_live(instance) || !is_live(save) || !is_live(net) || !is_live(local) ||
            !authority(pawn, world) || !authority(controller, world) || !has_role(bed, 3) ||
            !is_false(pawn, STR("Dead")) || !is_false(controller, STR("Loading"))) return false;

        return visible_level_actor(bed, world) &&
               object_field(world, STR("NetDriver")) == net && object_field(net, STR("World")) == world &&
               field<Unreal::FObjectProperty>(net, STR("ServerConnection")) && !object_field(net, STR("ServerConnection")) &&
               object_field(world, STR("OwningGameInstance")) == instance &&
               object_field(bed, STR("As Game Instance FP")) == instance &&
               object_field(instance, STR("SaveSlot_Ref")) == save && object_field(pawn, STR("Save")) == save &&
               object_field(pawn, STR("Controller")) == controller && object_field(controller, STR("Pawn")) == pawn &&
               object_field(controller, STR("Player")) == local && sole_local_player(instance, local);
    }

    bool configure(Unreal::UObject* pawn, Unreal::UObject* bed)
    {
        if (!configure_guard(pawn, true) || !guarded_bed(bed)) return false;
        const auto epoch = generation.load(std::memory_order_acquire);
        const auto now = Clock::now();
        if (scope.generation == epoch && scope.pawn.Get() == pawn && scope.bed.Get() == bed)
        {
            if (!live_scope(scope)) return false;
            scope.expires = now + scope_lease;
            return true;
        }

        if ((scope.pending && now < scope.request_expires) ||
            (resident.active && !resident.active->result && now < resident.active->expires)) return false;
        auto* world = guard.world.Get();
        auto* instance = guard.instance.Get();
        auto* save = object_field(instance, STR("SaveSlot_Ref"));
        if (!is_live(save) || save->GetClassPrivate() != find<Unreal::UClass>(save_class) ||
            !bed_settings(bed, world)) return false;
        Scope next;
        next.pawn = guard.pawn;
        next.bed = bed;
        next.world = guard.world;
        next.controller = guard.controller;
        next.player = guard.player;
        next.driver = guard.driver;
        next.instance = guard.instance;
        next.save = save;
        next.sleep = guard.sleep;
        next.hours = field<Unreal::FIntProperty>(next.sleep, STR("Hours"));
        if (!is_input(next.hours, 0) || next.sleep->GetNumParms() != 1 ||
            next.sleep->GetParmsSize() != sizeof(std::int32_t) || next.sleep->GetReturnProperty() ||
            !live_scope(next)) return false;

        next.generation = epoch;
        next.expires = now + scope_lease;
        next.status = "armed";
        scope = next;
        return true;
    }

    Unreal::UObject* qualified_screen(Unreal::FFrame& stack, Unreal::UObject* bed)
    {
        auto* caller = stack.PreviousFrame();
        auto* screen = caller ? caller->Object() : nullptr;
        auto* type = find<Unreal::UClass>(screen_class);
        auto* script = find<Unreal::UFunction>(screen_script);
        return is_live(screen) && type && script && caller->Node() == script && screen->GetClassPrivate() == type &&
               object_field(screen, STR("Bed")) == bed &&
               object_field(screen, STR("As Game Instance FP")) == scope.instance.Get() ? screen : nullptr;
    }

    void intercept(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, const void* locals,
                   Unreal::FFrame* frame)
    {
        if (!Unreal::IsInGameThreadRaw() || !context || !installed.load(std::memory_order_acquire) ||
            iteration.OriginalFunctionCallPrevented()) return;
        const auto epoch = generation.load(std::memory_order_acquire);
        if (guard.generation != epoch || !function) return;
        if (guard.controller.Get() == context &&
            (function == guard.fixture_menu_mode || function == guard.fixture_gameplay_mode))
        {
            if (live_guard(guard)) iteration.PreventOriginalFunctionCall();
            return;
        }
        if ((function != guard.interaction && function != guard.sleep) || !live_guard(guard) || !guarded_bed(context)) return;
        if (function == guard.interaction)
        {
            auto* instigator = locals
                ? guard.interaction_player->GetObjectPropertyValue(
                    guard.interaction_player->ContainerPtrToValuePtr<void>(locals))
                : nullptr;
            if (qualified_guest(instigator))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented())
                {
                    guard.status = "guest_interaction_denied";
                    ++guard.guest_denials;
                }
            }
            else if (guard.host && instigator == guard.pawn.Get() && !resident.save_scope.empty() &&
                     !configure(instigator, context))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented()) guard.status = "unsupported_stock_rest_veto";
            }
            return;
        }

        // Stock GoToSleep can load a local save. Capture the host screen or
        // the bed's own Insomnia roll without running the original on either peer.
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        auto* owner_pawn = object_field(context, STR("Player"));
        if (!guard.host || qualified_guest(owner_pawn))
        {
            guard.status = "guest_sleep_denied";
            ++guard.guest_denials;
            return;
        }
        if (scope.bed.Get() != context)
        {
            guard.status = "unsupported_stock_rest_veto";
            return;
        }
        auto* caller = frame ? frame->PreviousFrame() : nullptr;
        auto* faction = field<Unreal::FByteProperty>(context, STR("Faction"));
        // ProcessEvent has no script frame. On the armed host bed, allow its
        // screenless roll to reach inspection. Both inspection and apply require
        // the real Insomnia effect before the game clock can advance.
        const bool insomnia = faction && faction->GetPropertyValueInContainer(context) == 0 &&
            (!frame || (caller && caller->Object() == context && caller->Node() == guard.bed_script));
        auto* screen = !insomnia && frame ? qualified_screen(*frame, context) : nullptr;
        if (scope.generation != epoch || (!screen && !insomnia) || !live_scope(scope) || owner_pawn != scope.pawn.Get())
        {
            guard.status = "unqualified_native_rest_veto";
            return;
        }
        const auto now = Clock::now();
        if (now >= scope.expires)
        {
            scope.status = "stale_veto";
            return;
        }
        auto* count = field<Unreal::FIntProperty>(screen, STR("Count"));
        auto* maximum = field<Unreal::FIntProperty>(screen, STR("Max"));
        const auto hours = locals ? scope.hours->GetPropertyValueInContainer(locals) : -1;
        if (hours < (insomnia ? 1 : 0) || hours > max_hours ||
            (!insomnia && (!count || !maximum || maximum->GetPropertyValueInContainer(screen) != max_hours ||
                           count->GetPropertyValueInContainer(screen) != hours)))
        {
            scope.status = "unqualified_selection_veto";
            return;
        }
        if (scope.pending && now < scope.request_expires)
        {
            scope.status = "pending_selection_veto";
            return;
        }
        scope.pending = true;
        scope.selection = hours;
        scope.insomnia = insomnia;
        scope.request_expires = now + request_lease;
        scope.status = insomnia ? "selected_insomnia" : "selected";
    }

    void intercept_script(Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*)
    {
        intercept(iteration, context, frame.Node(), frame.Locals(), &frame);
    }

    void intercept_event(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, void* parameters)
    {
        intercept(iteration, context, function, parameters, nullptr);
    }

    bool bound()
    {
        return installed.load(std::memory_order_acquire) && scope.generation == generation.load(std::memory_order_acquire) &&
               scope.sleep && live_scope(scope);
    }

    Unreal::UObject* legacy_pawn(Address requested)
    {
        if (guard.generation == generation.load(std::memory_order_acquire) && address(guard.pawn.Get()) == requested)
            return guard.pawn.Get();
        Unreal::UObject* pawn{};
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* candidate, int, int) {
            if (address(candidate) != requested) return RC::LoopAction::Continue;
            pawn = candidate;
            return RC::LoopAction::Break;
        });
        return pawn;
    }


    bool ordinary_rest_guard(const host_resume::OrdinaryObservation& host)
    {
        if (!Unreal::IsInGameThreadRaw() || !host_resume::ordinary_active() || host.phase != session::Phase::hosting ||
            !host.connection || host.connection->pawns.empty() || host.scope.empty() || host.scope != resident.save_scope ||
            !guard.host || guard.generation != generation.load(std::memory_order_acquire) ||
            !live_guard(guard)) return false;
        const auto& connection = *host.connection;
        const auto& pawn = connection.pawns.front();
        return !connection.server_connection && connection.world == guard.world.Get() &&
            connection.controller == guard.controller.Get() && connection.driver == guard.driver.Get() &&
            connection.map == host.map && pawn.actor == guard.pawn.Get() && pawn.save == resident.save.Get();
    }

    bool current_ordinary_host(const host_resume::OrdinaryObservation& host)
    {
        return ordinary_rest_guard(host) && bound() && scope.save.Get() == resident.save.Get();
    }

    template <typename T>
    T* output(Unreal::UFunction* function, const Unreal::TCHAR* name, int offset)
    {
        auto* property = field<T>(function, name);
        return property && property->GetOffset_Internal() == offset &&
            property->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm) &&
            !property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) ? property : nullptr;
    }

    bool script(Unreal::UFunction* function, Unreal::UClass* owner_type, int count, int size)
    {
        return function && owner_type && function->GetOuterPrivate() == owner_type && !function->GetReturnProperty() &&
            function->GetNumParms() == count && function->GetParmsSize() == size &&
            !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net);
    }

    struct ScopedString
    {
        ScopedString(Unreal::FStrProperty* property, void* memory) : property{property}, memory{memory}
        {
            property->InitializeValue_InContainer(memory);
        }
        ~ScopedString() { property->DestroyValue_InContainer(memory); }
        ScopedString(const ScopedString&) = delete;
        ScopedString& operator=(const ScopedString&) = delete;
        Unreal::FStrProperty* property;
        void* memory;
    };

    std::optional<RC::StringViewType> bounded_text(const Unreal::FString& value)
    {
        if (value.Len() < 0 || value.Len() > 256) return {};
        if (!value.Len()) return RC::StringViewType{};
        const RC::StringViewType text{*value, static_cast<std::size_t>(value.Len())};
        if (std::ranges::any_of(text, [](auto character) { return character < 32 || character == 127; })) return {};
        return text;
    }

    bool verify_stock_bed_id(Unreal::UObject* bed, Unreal::UObject* context, RC::StringViewType expected)
    {
        auto* library = find<Unreal::UObject>(bed_id_library);
        auto* function = find<Unreal::UFunction>(bed_id_function);
        auto* actor = field<Unreal::FObjectProperty>(function, STR("Actor"));
        auto* world = field<Unreal::FObjectProperty>(function, STR("__WorldContext"));
        auto* id = output<Unreal::FStrProperty>(function, STR("ID"), 2 * sizeof(void*));
        alignas(std::max_align_t) std::array<std::byte, 32> args{};
        if (!library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            !script(function, library->GetClassPrivate(), 3, args.size()) || !is_input(actor, 0) ||
            actor->GetPropertyClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.Actor")) ||
            !is_input(world, sizeof(void*)) || !id) return false;
        ScopedString buffer{id, args.data()};
        actor->SetObjectPropertyValue(actor->ContainerPtrToValuePtr<void>(args.data()), bed);
        world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(args.data()), context);
        library->ProcessEvent(function, args.data());
        return bounded_text(id->GetPropertyValueInContainer(args.data())) == expected;
    }

    bool coordinate(double value) { return std::isfinite(value) && std::abs(value) <= 100000000.0; }

    std::optional<Vector> scene_vector(Unreal::UObject* component, const Unreal::TCHAR* path)
    {
        auto* function = find<Unreal::UFunction>(path);
        auto* value = function ? Unreal::CastField<Unreal::FStructProperty>(function->GetReturnProperty()) : nullptr;
        if (!is_live(component) || !value || value->GetStruct().Get() != find<Unreal::UScriptStruct>(vector_type) ||
            value->GetOffset_Internal() != 0 || function->GetParmsSize() != sizeof(Vector) ||
            function->GetNumParms() != 1 || !function->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
            component->GetFunctionByNameInChain(function->GetFName()) != function) return {};
        Vector result{};
        component->ProcessEvent(function, result.data());
        return std::ranges::all_of(result, coordinate) ? std::optional{result} : std::nullopt;
    }

    bool owned_component(Unreal::UObject* object, Unreal::UObject* actor, const Unreal::TCHAR* path)
    {
        return is_live(object) && object->GetClassPrivate() == find<Unreal::UClass>(path) &&
            object->GetOuterPrivate() == actor;
    }

    bool measure_reach(Unreal::UObject* pawn, Unreal::UObject* bed, rest::Rest& report)
    {
        auto* box = object_field(bed, STR("Box"));
        auto* camera = object_field(pawn, STR("Camera"));
        auto* property = field<Unreal::FDoubleProperty>(pawn, STR("InteractionRange"));
        if (!property || !owned_component(box, bed, STR("/Script/Engine.BoxComponent")) ||
            !owned_component(camera, pawn, STR("/Script/Engine.CameraComponent"))) return false;
        report.range = property->GetPropertyValueInContainer(pawn);
        if (!coordinate(report.range) || report.range <= 0) return false;

        constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        const auto eye = scene_vector(camera, location);
        const auto center = scene_vector(box, location);
        const auto extent = scene_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        if (!eye || !center || !extent || std::ranges::any_of(*extent, [](double value) { return value <= 0; }))
            return false;
        constexpr std::array axes{
            STR("/Script/Engine.SceneComponent:GetForwardVector"),
            STR("/Script/Engine.SceneComponent:GetRightVector"),
            STR("/Script/Engine.SceneComponent:GetUpVector"),
        };
        Vector offset{};
        for (std::size_t axis = 0; axis < offset.size(); ++axis) offset[axis] = (*eye)[axis] - (*center)[axis];
        double squared{};
        // The stock look trace measures the collision surface, so don't use distance to the bed center.
        for (std::size_t axis = 0; axis < axes.size(); ++axis)
        {
            const auto direction = scene_vector(box, axes[axis]);
            if (!direction || std::abs(std::inner_product(direction->begin(), direction->end(), direction->begin(), 0.0) - 1.0) > .001)
                return false;
            const auto projected = std::inner_product(offset.begin(), offset.end(), direction->begin(), 0.0);
            const auto separation = std::max(0.0, std::abs(projected) - (*extent)[axis]);
            squared += separation * separation;
        }
        report.location = *center;
        report.distance = std::sqrt(squared);
        return coordinate(report.distance);
    }

    std::optional<int> faction_reputation(Unreal::UObject* instance, std::uint8_t target,
        Unreal::FByteProperty* authored, std::uint8_t* rank = nullptr)
    {
        auto* function = instance->GetFunctionByNameInChain(Unreal::FName{STR("Find_PlayerReputation"), Unreal::FNAME_Find});
        auto* faction = field<Unreal::FByteProperty>(function, STR("Faction"));
        auto* points = output<Unreal::FIntProperty>(function, STR("Points"), 4);
        auto* relationship = rank ? output<Unreal::FByteProperty>(function, STR("Relationship"), 1) : nullptr;
        alignas(std::max_align_t) std::array<std::byte, 8> args{};
        if (!script(function, instance->GetClassPrivate(), 4, args.size()) || !is_input(faction, 0) || !points ||
            !faction->GetEnum() || (authored && faction->GetEnum().Get() != authored->GetEnum().Get()) ||
            (rank && !relationship)) return {};
        faction->SetPropertyValueInContainer(args.data(), target);
        instance->ProcessEvent(function, args.data());
        if (rank)
        {
            *rank = relationship->GetPropertyValueInContainer(args.data());
            if (*rank > 6) return {};
        }
        return points->GetPropertyValueInContainer(args.data());
    }

    std::optional<int> reputation(Unreal::UObject* instance, Unreal::UObject* bed, const BedSettings& settings)
    {
        if (!settings.faction) return 0;
        auto* authored = field<Unreal::FByteProperty>(bed, STR("Faction"));
        return authored ? faction_reputation(instance, settings.faction, authored) : std::nullopt;
    }

    std::optional<bool> insomnia_effect(Unreal::UObject* instance)
    {
        const Unreal::FName name{STR("Insomnia"), Unreal::FNAME_Find};
        auto* function = instance->GetFunctionByNameInChain(Unreal::FName{STR("FindPassiveEffect"), Unreal::FNAME_Find});
        auto* effect = field<Unreal::FNameProperty>(function, STR("EffectName"));
        auto* count = field<Unreal::FBoolProperty>(function, STR("CountInstances"));
        auto* active = output<Unreal::FBoolProperty>(function, STR("EffectActive"), 9);
        alignas(std::max_align_t) std::array<std::byte, 16> args{};
        if (name.IsNone() || !script(function, instance->GetClassPrivate(), 4, args.size()) ||
            !is_input(effect, 0) || !is_input(count, 8) || !active ||
            !output<Unreal::FIntProperty>(function, STR("Instances"), 12)) return {};
        effect->SetPropertyValueInContainer(args.data(), name);
        count->SetPropertyValueInContainer(args.data(), false);
        instance->ProcessEvent(function, args.data());
        return active->GetPropertyValueInContainer(args.data());
    }

    rest::Result refused(std::string_view reason) { return {rest::Outcome::refused, reason, {}}; }
    rest::Result unverified(std::string_view reason) { return {rest::Outcome::unverified, reason, {}}; }

    struct CheckpointMarker { RC::StringType bed, entrance; };

    std::optional<CheckpointMarker> checkpoint_marker(Unreal::UObject* bed, Unreal::UWorld* world, std::string_view map)
    {
        if (!bed->HasAnyFlags(Unreal::RF_WasLoaded))
        {
            // A generated bed can vanish when the destination world is loaded again.
            auto* start = persistent_recovery_start(world);
            if (!start) return {};
            const auto name = start->GetName();
            return CheckpointMarker{STR("start:") + name, name};
        }
        const auto level = world->GetName();
        const auto id = bed->GetName() + STR("-") + level + STR("-");
        if (!saved_bed_name(id, level) || !verify_stock_bed_id(bed, world, id)) return {};
        if (persistent_actor(bed, world)) return CheckpointMarker{id, id};
        const auto path = bed->GetPathName();
        if (!streamed_bed_path(path, RC::to_wstring(map))) return {};
        return CheckpointMarker{path, id};
    }

    rest::Result inspect(const host_resume::OrdinaryObservation& host, std::string_view requested)
    {
        if (!current_ordinary_host(host)) return refused("native_rest_host_unavailable");
        auto* bed = scope.bed.Get();
        auto* world = scope.world.Get();
        auto* instance = scope.instance.Get();
        auto* pawn = scope.pawn.Get();
        rest::Rest report;
        report.actor = RC::to_utf8_string(bed->GetFullName());
        if (requested != report.actor) return refused("native_rest_actor_unqualified");
        const auto settings = bed_settings(bed, world);
        if (!settings) return refused("native_rest_stock_bed_changed");

        const auto marker = checkpoint_marker(bed, static_cast<Unreal::UWorld*>(world), host.map);
        if (!marker || !current_ordinary_host(host))
            return refused("native_rest_stock_bed_id_changed");
        if (!measure_reach(pawn, bed, report)) return refused("native_rest_stock_interaction_range_unavailable");
        if (!current_ordinary_host(host)) return refused("native_rest_host_unavailable");
        const auto points = reputation(instance, bed, *settings);
        if (!points) return refused("native_rest_reputation_unavailable");
        if (!current_ordinary_host(host)) return refused("native_rest_host_unavailable");
        const auto effect = insomnia_effect(instance);
        if (!effect) return refused("native_rest_insomnia_unavailable");
        if (!current_ordinary_host(host)) return refused("native_rest_host_unavailable");

        report.map = host.map;
        report.pawn = host.connection->pawns.front().name;
        report.bed = RC::to_utf8_string(marker->bed);
        report.level = RC::to_utf8_string(world->GetName());
        report.points = *points;
        report.insomnia = *effect;
        if (report.distance > report.range) report.reason = "out_of_range";
        else if (settings->faction && *points < settings->minimum) report.reason = "reputation_too_low";
        else if (!settings->faction && *effect) report.reason = "insomnia_requires_stock_sleep_selection";
        report.eligible = report.reason.empty();
        return {rest::Outcome::inspected, {}, std::move(report)};
    }

    std::optional<double> saved_seconds(Unreal::UObject* save, Unreal::FStructProperty* time)
    {
        if (!is_live(save) || !time) return {};
        std::int64_t ticks{};
        std::memcpy(&ticks, time->ContainerPtrToValuePtr<void>(save), sizeof(ticks));
        return ticks >= 0 ? std::optional{static_cast<double>(ticks) / 10000000.0} : std::nullopt;
    }

    struct SleepPing
    {
        Unreal::FWeakObjectPtr recipient;
        Unreal::UFunction* function{};
        Unreal::FStrProperty* id{};
        Unreal::FObjectProperty* sender{};
        std::string_view status{"missing"};

        bool bind(Unreal::UWorld* world, Unreal::UObject* instance)
        {
            auto* type = find<Unreal::UClass>(antfarm_class);
            if (!type) return true;
            std::vector<Unreal::AActor*> actors;
            Unreal::UGameplayStatics::GetAllActorsOfClass(world, type, actors);
            for (auto* actor : actors)
            {
                if (!is_live(actor) || actor->GetClassPrivate() != type || !actor_in_world(actor, world)) continue;
                if (recipient.Get())
                {
                    recipient.Reset();
                    status = "ambiguous";
                    return true;
                }
                recipient = actor;
            }
            auto* actor = recipient.Get();
            if (!actor) return true;
            if (!authority(actor, world) || object_field(actor, STR("GameInstance")) != instance)
            {
                status = authority(actor, world) ? "uninitialized" : "authority_unavailable";
                recipient.Reset();
                return true;
            }
            function = actor->GetFunctionByNameInChain(
                Unreal::FName{STR("Send_GlobalPing_ToActor"), Unreal::FNAME_Find});
            id = field<Unreal::FStrProperty>(function, STR("Ping_ID"));
            sender = field<Unreal::FObjectProperty>(function, STR("SendingActor"));
            status = "antfarm";
            return script(function, type, 2, 24) && is_input(id, 0) && is_input(sender, 16) &&
                sender->GetPropertyClass().Get() == find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        }

        bool notify(Unreal::UWorld* world, Unreal::UObject* instance, Unreal::UObject* bed)
        {
            if (!function) return true;
            auto* actor = recipient.Get();
            if (!authority(actor, world) || object_field(actor, STR("GameInstance")) != instance) return false;
            alignas(std::max_align_t) std::array<std::byte, 24> args{};
            ScopedString buffer{id, args.data()};
            id->SetPropertyValueInContainer(args.data(), Unreal::FString{STR("Player_Sleep")});
            sender->SetObjectPropertyValue(sender->ContainerPtrToValuePtr<void>(args.data()), bed);
            actor->ProcessEvent(function, args.data());
            return true;
        }
    };

    rest::Result change_time(const host_resume::OrdinaryObservation& host, rest::Rest report, int hours,
                             bool& write_started)
    {
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        auto* instance = scope.instance.Get();
        auto* bed = scope.bed.Get();
        auto* save = scope.save.Get();
        auto* day_type = find<Unreal::UClass>(day_class);
        if (!day_type || !silverfish::native_zone::cooked_campaign_world(host.map))
            return refused("native_rest_stock_world_unavailable");
        std::vector<Unreal::AActor*> days;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, day_type, days);
        Unreal::UObject* day{};
        for (auto* actor : days)
        {
            if (!is_live(actor) || actor->GetClassPrivate() != day_type || !persistent_actor(actor, world) ||
                object_field(actor, STR("Game Instance")) != instance) continue;
            if (day) return refused("native_rest_stock_day_cycle_ambiguous");
            day = actor;
        }
        auto* ready = field<Unreal::FBoolProperty>(day, STR("Ready"));
        auto* step = field<Unreal::FDoubleProperty>(day, STR("StaticTimeStep"));
        auto* signal = day ? day->GetFunctionByNameInChain(Unreal::FName{STR("Send_PowerSignal"), Unreal::FNAME_Find}) : nullptr;
        auto* powered = field<Unreal::FBoolProperty>(signal, STR("Powered"));
        auto* instigator = field<Unreal::FObjectProperty>(signal, STR("Instigator"));
        if (!authority(day, world) || !ready || !ready->GetPropertyValueInContainer(day) || !step ||
            !std::isfinite(step->GetPropertyValueInContainer(day)) ||
            !script(signal, day_type, 2, 16) || !is_input(powered, 0) || !is_input(instigator, 8) ||
            instigator->GetPropertyClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.Actor")))
            return refused("native_rest_stock_day_cycle_unavailable");

        auto* time = field<Unreal::FStructProperty>(save, STR("GameTime"));
        auto* timespan = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Timespan"));
        if (!timespan || !time || time->GetStruct().Get() != timespan || time->GetSize() != sizeof(std::int64_t))
            return refused("native_rest_stock_time_unavailable");
        const auto before = saved_seconds(save, time);
        if (!before) return refused("native_rest_stock_time_unavailable");

        const std::array names{STR("RespawnLevel"), STR("Bed"), STR("Entrance")};
        std::array<Unreal::FStrProperty*, names.size()> routes{};
        std::array<Unreal::FString, names.size()> previous{};
        const auto level = RC::to_wstring(host.map);
        const auto marker = checkpoint_marker(bed, world, host.map);
        if (!marker || marker->bed != RC::to_wstring(report.bed) || !current_ordinary_host(host))
            return refused("native_rest_stock_bed_id_changed");
        const std::array desired{Unreal::FString{level}, Unreal::FString{marker->bed}, Unreal::FString{marker->entrance}};
        for (std::size_t index = 0; index < routes.size(); ++index)
        {
            routes[index] = field<Unreal::FStrProperty>(save, names[index]);
            if (!routes[index]) return refused("native_rest_checkpoint_schema_unavailable");
            previous[index] = routes[index]->GetPropertyValueInContainer(save);
            if (!bounded_text(previous[index])) return refused("native_rest_checkpoint_schema_unavailable");
        }
        const auto matches = [&](const auto& values) {
            for (std::size_t index = 0; index < routes.size(); ++index)
                if (bounded_text(routes[index]->GetPropertyValueInContainer(save)) != bounded_text(values[index])) return false;
            return true;
        };
        SleepPing ping;
        if (!ping.bind(world, instance)) return refused("native_rest_stock_sleep_receiver_unavailable");
        if (!current_ordinary_host(host)) return refused("native_rest_host_unavailable");

        const Unreal::FWeakObjectPtr stock_day{day};
        const auto previous_step = step->GetPropertyValueInContainer(day);
        const auto step_value = static_cast<double>(hours * 60);
        const auto same_day = [&] {
            return stock_day.Get() == day && authority(day, world) && object_field(day, STR("Game Instance")) == instance;
        };
        const auto restore_step = [&] {
            if (!same_day()) return false;
            step->SetPropertyValueInContainer(day, previous_step);
            return step->GetPropertyValueInContainer(day) == previous_step;
        };

        bool world_effect_started{};
        const auto fail = [&](std::string_view reason) {
            const bool step_restored = restore_step();
            if (!current_ordinary_host(host))
                return unverified("mutation_unverified_native_rest_scope_changed");
            for (std::size_t index = 0; index < routes.size(); ++index)
                routes[index]->SetPropertyValueInContainer(save, previous[index]);
            if (world_effect_started || !step_restored || !matches(previous))
                return unverified("mutation_unverified_native_rest_effect");
            return refused(reason);
        };

        try
        {
            write_started = true;
            for (std::size_t index = 0; index < routes.size(); ++index)
                routes[index]->SetPropertyValueInContainer(save, desired[index]);
            if (!matches(desired)) return fail("native_rest_checkpoint_readback_failed");

            step->SetPropertyValueInContainer(day, step_value);
            if (step->GetPropertyValueInContainer(day) != step_value)
                return fail("native_rest_stock_time_step_readback_failed");
            alignas(std::max_align_t) std::array<std::byte, 16> args{};
            powered->SetPropertyValueInContainer(args.data(), true);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), bed);
            world_effect_started = true;
            day->ProcessEvent(signal, args.data());
            if (!current_ordinary_host(host)) return fail("native_rest_host_unavailable");
            const auto after = saved_seconds(save, time);
            if (!after || std::abs(*after - *before - hours * 3600.0) > .25)
                return fail("native_rest_stock_time_readback_failed");

            // Only the exact stock Antfarm receives Player_Sleep.
            if (!ping.notify(world, instance, bed) || !current_ordinary_host(host))
                return fail("native_rest_stock_sleep_receiver_unavailable");
            const auto final = saved_seconds(save, time);
            if (!final || std::abs(*final - *after) > .25 || !matches(desired) || !restore_step())
                return fail("native_rest_final_readback_failed");
            report.hours = hours;
            report.before = *before;
            report.after = *after;
            report.ping = ping.status;
            return {rest::Outcome::applied, {}, std::move(report)};
        }
        catch (const std::exception&)
        {
            return fail("native_rest_stock_advance_failed");
        }
    }

    int lua_set_scope(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_integer(2))
        {
            const auto pawn = lua.get_integer();
            const auto bed = lua.get_integer();
            auto* local = pawn > 0 ? legacy_pawn(static_cast<Address>(pawn)) : nullptr;
            accepted = local && bed > 0 && configure(local, legacy_pawn(static_cast<Address>(bed)));
        }
        lua.set_bool(accepted);
        return 1;
    }

    int lua_set_guard(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_bool(2))
        {
            const auto pawn = lua.get_integer();
            const auto host = lua.get_bool();
            accepted = pawn > 0 && configure_guard(legacy_pawn(static_cast<Address>(pawn)), host);
        }
        lua.set_bool(accepted);
        return 1;
    }

    int lua_read_guard_status(const Lua& lua)
    {
        const bool current = Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0 &&
            installed.load(std::memory_order_acquire) && guard.generation == generation.load(std::memory_order_acquire) &&
            live_guard(guard);
        lua.set_bool(current);
        lua.set_string(current ? guard.status : "unbound");
        lua.set_integer(current ? static_cast<std::int64_t>(guard.guest_denials) : 0);
        return 3;
    }

    int lua_take_request(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0 && scope.pending)
        {
            accepted = bound() && Clock::now() < scope.expires && Clock::now() < scope.request_expires;
            scope.pending = false;
            scope.status = accepted ? "selection_taken" : "selection_expired";
        }
        lua.set_bool(accepted);
        lua.set_integer(accepted ? static_cast<std::int64_t>(address(scope.pawn.Get())) : 0);
        lua.set_integer(accepted ? static_cast<std::int64_t>(address(scope.bed.Get())) : 0);
        lua.set_integer(accepted ? scope.selection : 0);
        lua.set_bool(accepted && scope.insomnia);
        return 5;
    }

    int lua_read_status(const Lua& lua)
    {
        const bool current = Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0 && bound();
        lua.set_bool(installed.load(std::memory_order_acquire));
        lua.set_bool(current);
        lua.set_bool(current && Clock::now() < scope.expires);
        lua.set_string(current ? scope.status : "unbound");
        return 4;
    }

    int lua_clear_scope(const Lua&)
    {
        silverfish::native_stock_rest::clear_scope();
        return 0;
    }

    bool set_fixture_menu_guard(bool arm)
    {
        guard.fixture_menu_mode = guard.fixture_gameplay_mode = nullptr;
        if (!arm) return true;
        if (guard.generation != generation.load(std::memory_order_acquire) || !live_guard(guard)) return false;

        auto* menu = find<Unreal::UFunction>(menu_mode);
        auto* game = find<Unreal::UFunction>(gameplay_mode);
        auto* type = guard.controller.Get()->GetClassPrivate();
        if (!menu || !game || menu->GetOuterPrivate() != type || game->GetOuterPrivate() != type ||
            menu->GetReturnProperty() || game->GetReturnProperty() ||
            menu->GetNumParms() != 0 || game->GetNumParms() != 1) return false;
        guard.fixture_menu_mode = menu;
        guard.fixture_gameplay_mode = game;
        return true;
    }

    bool ordinary_host_rest_scope(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* bed)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) || !world || !pawn || !bed ||
            resident.save_scope.empty() || !guard.host) return false;
        const auto epoch = generation.load(std::memory_order_acquire);
        return guard.generation == epoch && guard.world.Get() == world && guard.pawn.Get() == pawn &&
            live_guard(guard) && guarded_bed(bed);
    }

    int lua_test_menu_guard(const Lua& lua)
    {
        const bool accepted = Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 1 && lua.is_bool(1) &&
            env("SILVERFISH_COOP_HEADLESS") && env("SILVERFISH_COOP_NATIVE_FIXTURES") &&
            set_fixture_menu_guard(lua.get_bool());
        lua.set_bool(accepted);
        return 1;
    }
}

namespace silverfish::native_stock_rest
{
    void observe_ordinary(const session::Snapshot& snapshot, session::Seat seat, std::string_view save_scope)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire)) return;
        const auto idle = [] {
            if (!resident.save_scope.empty()) clear_scope();
        };
        const bool host = seat == session::Seat::host;
        if (save_scope.empty() || !is_live(snapshot.world) || snapshot.pawns.empty())
        {
            idle();
            return;
        }
        const auto& local = snapshot.pawns.front();
        const auto guest = host ? std::nullopt : guest_join::ordinary_visit(snapshot);
        // Guest status intentionally omits pawn save pointers. Use the independently admitted private save.
        auto* save = host ? local.save : guest ? guest->save : nullptr;
        auto* instance = object_field(snapshot.world, STR("OwningGameInstance"));
        if ((host && (!host_resume::ordinary_active() || snapshot.server_connection ||
                      native_save_scope::selected_id() != save_scope)) ||
            (!host && (!guest || guest->scope != save_scope)) ||
            !is_live(local.actor) || local.actor->GetWorld() != snapshot.world || !is_live(save) ||
            !is_live(instance) || local.controller != snapshot.controller ||
            object_field(local.actor, STR("Save")) != save || object_field(instance, STR("SaveSlot_Ref")) != save)
        {
            idle();
            return;
        }
        if (!resident.save_scope.empty() && (resident.save_scope != save_scope || guard.host != host ||
                                             guard.world.Get() != snapshot.world || guard.pawn.Get() != local.actor ||
                                             resident.save.Get() != save))
            clear_scope();
        if (!configure_guard(local.actor, host))
        {
            idle();
            return;
        }
        if (host && scope.bed.Get()) configure(local.actor, scope.bed.Get());
        if (resident.save_scope.empty()) resident.save_scope = save_scope;
        resident.save = save;
    }

    std::optional<GuestVeto> ordinary_guest_veto(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* bed)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed.load(std::memory_order_acquire) ||
            !guest_join::ordinary_active() || resident.save_scope.empty() || guard.host ||
            guard.generation != generation.load(std::memory_order_acquire) || !live_guard(guard) ||
            guard.world.Get() != world || guard.pawn.Get() != pawn || !guarded_bed(bed)) return {};
        auto* save = resident.save.Get();
        if (!is_live(save) || object_field(pawn, STR("Save")) != save ||
            object_field(guard.instance.Get(), STR("SaveSlot_Ref")) != save) return {};
        return GuestVeto{guard.guest_denials, guard.status};
    }

    std::optional<HostSelectionStatus> ordinary_host_selection_status(
        Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* bed)
    {
        if (!ordinary_host_rest_scope(world, pawn, bed) || !host_resume::ordinary_active() ||
            native_save_scope::selected_id() != resident.save_scope) return {};
        const auto now = Clock::now();
        return HostSelectionStatus{bound() && scope.bed.Get() == bed, now < scope.expires, scope.pending,
            scope.pending && now < scope.request_expires, scope.insomnia, scope.selection, scope.status, guard.status};
    }

    bool set_ordinary_host_fixture_menu_guard(
        Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* bed, bool arm)
    {
        if (!ordinary_host_rest_scope(world, pawn, bed)) return false;
        if (arm && (!env("SILVERFISH_COOP_HEADLESS") || !env("SILVERFISH_COOP_NATIVE_STOCK_REST_PROOF") ||
                    !host_resume::ordinary_active() || native_save_scope::selected_id() != resident.save_scope ||
                    !bed_settings(bed, world))) return false;
        return set_fixture_menu_guard(arm);
    }

    std::optional<Selection> take_ordinary_selection(const host_resume::OrdinaryObservation& host)
    {
        if (!current_ordinary_host(host) || !scope.pending || sequence >= max_sequence) return {};
        const auto now = Clock::now();
        if (now >= scope.expires || now >= scope.request_expires)
        {
            scope.pending = false;
            scope.status = "selection_expired";
            return {};
        }
        if (resident.active && !resident.active->result && now < resident.active->expires) return {};
        Selection selection{++sequence, host.map, host.connection->pawns.front().name,
                            RC::to_utf8_string(scope.bed.Get()->GetFullName()), scope.selection, scope.insomnia};
        if (resident.active && resident.active->result) resident.previous = std::move(resident.active);
        resident.active.emplace(Authorization{selection, now + std::chrono::seconds(20), {}});
        scope.pending = false;
        scope.status = "selection_taken";
        return selection;
    }

    Result inspect_ordinary(const host_resume::OrdinaryObservation& host, std::string_view actor)
    {
        try
        {
            if (!ordinary_rest_guard(host) || actor.empty() || actor.size() > 512)
                return refused("native_rest_host_unavailable");
            if (!scope.bed.Get() || RC::to_utf8_string(scope.bed.Get()->GetFullName()) != actor)
            {
                const auto split = actor.find(' ');
                auto* bed = split == actor.npos ? nullptr : silverfish::native_zone::find_level_actor(
                    host.connection->world, actor.substr(split + 1));
                if (!bed || RC::to_utf8_string(bed->GetFullName()) != actor || !configure(guard.pawn.Get(), bed))
                    return refused("native_rest_actor_unqualified");
            }
            return inspect(host, actor);
        }
        catch (const std::exception&) { return refused("native_rest_stock_inspection_failed"); }
    }

    Result apply_ordinary(const host_resume::OrdinaryObservation& host, std::string_view actor,
                          std::uint64_t serial, int hours, bool insomnia)
    {
        if (!current_ordinary_host(host) || !resident.active || hours < 0 || hours > max_hours)
            return refused("native_rest_selection_unavailable");
        const auto matches = [&](const Selection& selection) {
            return selection.sequence == serial && selection.map == host.map &&
                selection.pawn == host.connection->pawns.front().name && selection.actor == actor &&
                selection.hours == hours && selection.insomnia == insomnia;
        };
        if (resident.previous && resident.previous->result && matches(resident.previous->selection))
            return *resident.previous->result;
        auto& authorization = *resident.active;
        if (!matches(authorization.selection)) return refused("native_rest_selection_unavailable");
        if (authorization.result) return *authorization.result;
        if (Clock::now() >= authorization.expires) return refused("native_rest_selection_expired");

        auto result = inspect_ordinary(host, actor);
        if (!result.rest) return result;
        auto& report = *result.rest;
        if (insomnia)
        {
            if (hours == 0 || report.reason != "insomnia_requires_stock_sleep_selection")
                return refused("native_rest_insomnia_selection_unavailable");
            report.eligible = true;
            report.reason = {};
        }
        else if (!report.eligible)
            return refused(report.reason);

        // Mark the selection before invoking stock callbacks so a lost receipt cannot rerun a rest.
        auto applied = unverified("mutation_unverified_native_rest_effect");
        authorization.result = applied;
        bool write_started{};
        try { applied = change_time(host, std::move(report), hours, write_started); }
        catch (const std::exception&)
        {
            if (!write_started) applied = refused("native_rest_stock_advance_preflight_failed");
        }
        if (!resident.active || resident.active->selection.sequence != serial)
            return write_started ? unverified("mutation_unverified_native_rest_scope_changed")
                                 : refused("native_rest_selection_unavailable");
        resident.active->result = std::move(applied);
        return *resident.active->result;
    }

    void install_hooks()
    {
        if (!enabled() || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            intercept_script, {false, false, owner, STR("Stock co-op sleep selection")});
        callbacks[1] = Hook::RegisterProcessEventPreCallback(
            intercept_event, {false, false, owner, STR("Stock co-op rest interaction")});
        if (callbacks[0] == Hook::ERROR_ID || callbacks[1] == Hook::ERROR_ID)
        {
            uninstall_hooks();
            return;
        }
        installed.store(true, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        clear_scope();
        for (auto& callback : callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        clear_scope();
        lua.register_function("SilverfishSetNativeStockRestScope", lua_set_scope);
        lua.register_function("SilverfishSetNativeStockRestGuard", lua_set_guard);
        lua.register_function("SilverfishTakeNativeStockRestRequest", lua_take_request);
        lua.register_function("SilverfishReadNativeStockRestStatus", lua_read_status);
        lua.register_function("SilverfishReadNativeStockRestGuardStatus", lua_read_guard_status);
        lua.register_function("SilverfishClearNativeStockRestScope", lua_clear_scope);
        lua.register_function("SilverfishSetNativeStockRestTestMenuGuard", lua_test_menu_guard);
    }

    void clear_scope()
    {
        generation.fetch_add(1, std::memory_order_acq_rel);
        if (Unreal::IsInGameThreadRaw())
        {
            scope = {};
            guard = {};
            resident = {};
        }
    }
}

namespace
{
    namespace party = silverfish::native_resident_party_view;
    namespace reflection = silverfish::weather_reflection;
    constexpr auto observatory_level = STR("Observitory_P");
    constexpr auto observatory_package = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr double recovery_radius = 260.;

    enum class Cube { green, purple, both };
    struct CubeArrival
    {
        std::string_view map;
        Cube cube;
        std::string_view start{};
    };

    // Blank starts use the placed bed and its stock reputation alternate.
    constexpr std::array cube_arrivals{
        CubeArrival{"/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P", Cube::green},
        CubeArrival{"/Game/Classes/Maps/Maps_SafeZones/Shop_ShopKeep_P", Cube::green, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_SafeZones/Borough", Cube::green},
        CubeArrival{"/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01", Cube::green, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Observitory_P", Cube::both},
        CubeArrival{"/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01", Cube::green, "PlayerStart_2"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P", Cube::both},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Forest_01_P", Cube::both, "PlayerStart_2"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/City_01_P", Cube::purple},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", Cube::purple, "PlayerStart_2"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/RailYard_P", Cube::purple, "PlayerStart_2"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P", Cube::purple},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Beach_01_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Docks_01_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Lake_01_P", Cube::purple},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/NorthEast_Rail_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/Slums_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_OverWorld/TrashPit_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_Dungeons/Cistern_P", Cube::purple, "PlayerStart_1"},
        CubeArrival{"/Game/Classes/Maps/Maps_Dungeons/Refinery_01_P", Cube::purple, "PlayerStart_1"},
    };

    const CubeArrival* find_cube_arrival(std::string_view kind, std::string_view map)
    {
        if (kind != "green" && kind != "purple") return nullptr;
        const auto choice = kind == "green" ? Cube::green : Cube::purple;
        const auto found = std::ranges::find(cube_arrivals, map, &CubeArrival::map);
        return found != cube_arrivals.end() && (found->cube == choice || found->cube == Cube::both) ? &*found : nullptr;
    }

    bool recovery_listen_seat(const session::HostRoster&, Unreal::UObject* save);

    bool recovery_host(const host_resume::OrdinaryObservation& host)
    {
        if (!Unreal::IsInGameThreadRaw() || host.phase != session::Phase::hosting || !host.roster ||
            !host.connection || host.connection->pawns.empty() || host.scope.empty() ||
            silverfish::native_save_scope::selected_id() != host.scope) return false;
        const auto& snapshot = *host.connection;
        const auto& roster = *host.roster;
        const auto& local = snapshot.pawns.front();
        return roster.world == snapshot.world && !snapshot.server_connection && roster.driver == snapshot.driver &&
            roster.map == host.map && snapshot.map == host.map && roster.pawn == local.actor &&
            roster.controller == snapshot.controller && recovery_listen_seat(roster, local.save);
    }

    std::optional<rest::RecoveryRules> recovery_rules(Unreal::UObject* save)
    {
        auto* storage = field<Unreal::FStructProperty>(save, STR("GameRules"));
        auto* type = find<Unreal::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/GameMode_Rules_Struct.GameMode_Rules_Struct"));
        if (!storage || !type || storage->GetStruct().Get() != type) return {};
        auto* data = storage->ContainerPtrToValuePtr<void>(save);
        auto* extraction = field<Unreal::FBoolProperty>(type, STR("ExtractionMode_45_FC0B60E8470417127E7367B262395F41"));
        auto* drop = field<Unreal::FBoolProperty>(type, STR("Drop_BonePile_43_877E5A2C4F77E5E91CB0ED82EBC3738D"));
        auto* shrink = field<Unreal::FBoolProperty>(type, STR("LoseSlot_PerDeath_41_60DB8A134132D666D7FD9E9714F51A77"));
        auto* slots = field<Unreal::FIntProperty>(type, STR("Items_KeptOnDeath_14_9602AB054254974168B43BB0C2924307"));
        if (!extraction || !drop || !shrink || !slots) return {};
        const auto limit = slots->GetPropertyValueInContainer(data);
        if (limit < 0 || limit > 10) return {};
        return rest::RecoveryRules{extraction->GetPropertyValueInContainer(data),
            drop->GetPropertyValueInContainer(data), shrink->GetPropertyValueInContainer(data), limit};
    }

    RC::StringViewType profile_package(const Profile& profile)
    {
        return profile.world.substr(0, profile.world.find(STR(".")));
    }

    RC::StringViewType profile_level(const Profile& profile)
    {
        return profile.world.substr(profile.world.find(STR(".")) + 1);
    }

    RC::StringType recovery_bed_id(const Profile& profile)
    {
        RC::StringType result{profile.bed};
        result += STR("-");
        result += profile_level(profile);
        result += STR("-");
        return result;
    }

    // Saved stock routes name a map by package or by the authored world name.
    std::optional<rest::SavedRestRoute> read_saved_rest(Unreal::UObject* save, std::string_view source,
        std::string_view* diagnostic)
    {
        if (diagnostic) *diagnostic = "party_recovery_stock_save_schema";
        auto* respawn = field<Unreal::FStrProperty>(save, STR("RespawnLevel"));
        auto* saved_bed = field<Unreal::FStrProperty>(save, STR("Bed"));
        if (!respawn || !saved_bed) return {};
        const auto stored_level = respawn->GetPropertyValueInContainer(save);
        const auto stored_bed = saved_bed->GetPropertyValueInContainer(save);
        const auto level = bounded_text(stored_level);
        const auto bed_id = bounded_text(stored_bed);
        if (!level || !bed_id) return {};
        // Before the first rest the creator can leave the tutorial dock in
        // RespawnLevel even after travel. It has no selected bed. Use the
        // same Observatory entrance as an empty fresh campaign checkpoint.
        if (bed_id->empty() && (level->empty() || *level == observatory_level || *level == observatory_package ||
            *level == STR("Tut_Dock_P") || *level == STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P")))
        {
            if (diagnostic) *diagnostic = {};
            return rest::SavedRestRoute{std::string{source}, RC::to_utf8_string(observatory_package), {}};
        }

        RC::StringViewType package;
        if (silverfish::world_path::package(*level))
        {
            const auto world = level->substr(level->rfind(STR('/')) + 1);
            if ((saved_bed_name(*bed_id, world) || streamed_bed_path(*bed_id, *level) || rest_start_name(*bed_id)) &&
                silverfish::native_zone::cooked_campaign_world(RC::to_utf8_string(*level)))
                package = *level;
        }
        else
        {
            const auto profile = std::ranges::find_if(profiles,
                [&](const Profile& candidate) { return *level == profile_level(candidate); });
            if (profile != profiles.end() && *bed_id == recovery_bed_id(*profile))
                package = profile_package(*profile);
        }
        if (package.empty())
        {
            if (diagnostic) *diagnostic = "party_recovery_stock_rest_marker_unavailable";
            return {};
        }
        if (diagnostic) *diagnostic = {};
        return rest::SavedRestRoute{std::string{source}, RC::to_utf8_string(package),
            RC::to_utf8_string(*bed_id)};
    }

    std::optional<rest::RecoveryRoute> read_recovery_route(Unreal::UObject* save, std::string_view source,
        std::string_view* diagnostic)
    {
        const auto rules = recovery_rules(save);
        if (!rules)
        {
            if (diagnostic) *diagnostic = "party_recovery_stock_save_schema";
            return {};
        }
        auto route = read_saved_rest(save, source, diagnostic);
        if (!route) return {};
        const bool default_start = route->bed.empty();
        return rest::RecoveryRoute{std::move(route->source), std::move(route->destination), std::move(route->bed),
            default_start, *rules};
    }

    bool recovery_listen_seat(const session::HostRoster& roster, Unreal::UObject* save)
    {
        if (!Unreal::IsInGameThreadRaw() || !Unreal::UnrealInitializer::ShouldUseHashTables() ||
            !host_resume::ordinary_active() || silverfish::native_save_scope::selected_id().empty() ||
            !is_live(roster.world) || !is_live(roster.driver) ||
            !is_live(save) || save->GetClassPrivate() != find<Unreal::UClass>(save_class) ||
            session::world_package(roster.world) != roster.map) return false;
        auto* instance = object_field(roster.world, STR("OwningGameInstance"));
        auto* player = object_field(roster.controller, STR("Player"));
        return is_live(instance) && instance->GetClassPrivate() == find<Unreal::UClass>(instance_class) &&
            object_field(roster.world, STR("NetDriver")) == roster.driver &&
            object_field(roster.driver, STR("World")) == roster.world &&
            !object_field(roster.driver, STR("ServerConnection")) &&
            is_live(roster.pawn) && roster.pawn->GetClassPrivate() == find<Unreal::UClass>(pawn_class) &&
            is_live(roster.controller) && roster.controller->GetClassPrivate() == find<Unreal::UClass>(controller_class) &&
            authority(roster.pawn, roster.world) && authority(roster.controller, roster.world) &&
            object_field(roster.pawn, STR("Controller")) == roster.controller &&
            object_field(roster.controller, STR("Pawn")) == roster.pawn && is_live(player) &&
            sole_local_player(instance, player) && object_field(instance, STR("SaveSlot_Ref")) == save &&
            object_field(roster.pawn, STR("Save")) == save;
    }

    const Profile* recovery_profile(Unreal::UWorld* world)
    {
        if (!is_live(world)) return nullptr;
        const auto key = world->GetPathName();
        const auto profile = std::ranges::find(profiles, RC::StringViewType{key}, &Profile::world);
        return profile == profiles.end() ? nullptr : &*profile;
    }

    Unreal::UObject* recovery_bed(Unreal::UWorld* world, RC::StringViewType id)
    {
        if (!is_live(world)) return nullptr;
        if (streamed_bed_path(id, RC::to_wstring(session::world_package(world))))
        {
            auto* bed = silverfish::native_zone::find_streamed_level_actor(world, RC::to_utf8_string(id), true);
            return visible_placed_actor(bed, world) && bed_settings(bed, world) ? bed : nullptr;
        }
        const auto level = world->GetName();
        const auto name = saved_bed_name(id, level);
        if (!name) return nullptr;
        auto* bed = find<Unreal::UObject>(placed_path(world->GetPathName(), *name).c_str());
        return visible_placed_actor(bed, world) && bed_settings(bed, world) ? bed : nullptr;
    }

    Vector recovery_position(Unreal::AActor* actor)
    {
        const auto position = actor->K2_GetActorLocation();
        return {position.X(), position.Y(), position.Z()};
    }

    Vector recovery_rotation(Unreal::AActor* actor)
    {
        const auto rotation = actor->K2_GetActorRotation();
        return {rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()};
    }

    bool recovery_coordinates(const Vector& point) { return std::ranges::all_of(point, coordinate); }

    Unreal::AActor* persistent_recovery_start(Unreal::UWorld* world, RC::StringViewType exact_name)
    {
        auto* type = find<Unreal::UClass>(STR("/Script/Engine.PlayerStart"));
        if (!type) return nullptr;
        if (!exact_name.empty())
        {
            auto* start = find<Unreal::UObject>(placed_path(world->GetPathName(), exact_name).c_str());
            return persistent_actor(start, world) && start->IsA(type) && has_role(start, 3)
                ? static_cast<Unreal::AActor*>(start) : nullptr;
        }
        std::vector<Unreal::AActor*> starts;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, type, starts);
        const bool observatory = session::world_package(world) == RC::to_utf8_string(observatory_package);
        Unreal::AActor* selected{};
        RC::StringType name;
        for (auto* start : starts)
        {
            if (!persistent_actor(start, world) || !has_role(start, 3)) continue;
            const auto candidate = start->GetName();
            if (observatory && candidate == STR("PlayerStart_4")) return start;
            if (!selected || candidate < name)
            {
                selected = start;
                name = candidate;
            }
        }
        return selected;
    }

    double recovery_distance(const Vector& first, const Vector& second)
    {
        return std::hypot(first[0] - second[0], first[1] - second[1], first[2] - second[2]);
    }

    double recovery_rotation_distance(const Vector& first, const Vector& second)
    {
        return std::hypot(std::remainder(first[0] - second[0], 360.),
            std::remainder(first[1] - second[1], 360.), std::remainder(first[2] - second[2], 360.));
    }

    std::optional<rest::RecoveryAnchor> recovery_anchor(Unreal::UWorld* world, std::string_view map, std::string_view placement,
        std::string_view id, rest::RecoveryRules rules, silverfish::native_host_travel::StockMarker* target = nullptr,
        std::string_view guest_start = {})
    {
        if (!is_live(world) || session::world_package(world) != map) return {};
        rest::RecoveryAnchor anchor{std::string{map}, std::string{id}, {}, std::string{placement}, {}, {}, rules};
        Unreal::UObject* marker{};
        if (placement == "player_start")
        {
            if (RC::to_wstring(map) != observatory_package || !id.empty()) return {};
            marker = find<Unreal::UObject>(placed_path(world->GetPathName(), STR("PlayerStart_4")).c_str());
            if (!is_live(marker) || marker->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.PlayerStart")) ||
                !persistent_actor(marker, world)) return {};
        }
        else if (placement == "fallback_start")
        {
            const auto marker_id = RC::to_wstring(id);
            const auto name = rest_start_name(marker_id);
            if (!name && !streamed_bed_path(marker_id, RC::to_wstring(map))) return {};
            if (guest_start.empty())
                marker = persistent_recovery_start(world, name.value_or(RC::StringViewType{}));
            else
            {
                // Resolve the host's exact persistent actor locally. Player Starts
                // in the guest world do not need the listen server's actor role.
                const auto separator = guest_start.find(' ');
                if (separator == std::string_view::npos) return {};
                const auto path = RC::to_wstring(guest_start.substr(separator + 1));
                auto* start = find<Unreal::UClass>(STR("/Script/Engine.PlayerStart"));
                marker = find<Unreal::UObject>(path.c_str());
                if (!start || !persistent_actor(marker, world) || !marker->IsA(start) ||
                    (name && marker->GetName() != *name)) return {};
            }
        }
        else
        {
            const auto expected = RC::to_wstring(id);
            auto* bed = recovery_bed(world, expected);
            if (!bed) return {};
            const auto stock_id = bed->GetName() + STR("-") + world->GetName() + STR("-");
            if (!verify_stock_bed_id(bed, world, stock_id)) return {};
            if (placement == "arrow")
            {
                auto* arrow = object_field(bed, STR("Arrow"));
                if (!owned_component(arrow, bed, STR("/Script/Engine.ArrowComponent"))) return {};
                const auto position = scene_vector(arrow, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
                reflection::Call read{arrow, STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), 1, sizeof(Vector)};
                auto* rotation = read.param<Unreal::FStructProperty>(STR("ReturnValue"), 0, sizeof(Vector), true);
                if (!position || !recovery_coordinates(*position) || !rotation ||
                    rotation->GetStruct().Get() != find<Unreal::UScriptStruct>(rotator_type)) return {};
                const Unreal::FWeakObjectPtr bed_ref{bed}, arrow_ref{arrow};
                read.invoke(arrow);
                anchor.position = *position;
                std::memcpy(anchor.rotation.data(), read.data.data(), sizeof(Vector));
                if (bed_ref.Get() != bed || arrow_ref.Get() != arrow || !recovery_coordinates(anchor.rotation)) return {};
                anchor.actor = RC::to_utf8_string(bed->GetFullName());
                if (target) *target = {bed_ref, arrow_ref, anchor.position, anchor.rotation, anchor.actor, placement};
                return anchor;
            }
            if (placement != "alternate") return {};
            marker = object_field(bed, STR("Safe_AltSpawn"));
            if (!visible_placed_actor(marker, world) || !has_role(marker, 3)) return {};
        }
        if (!marker) return {};
        anchor.actor = RC::to_utf8_string(marker->GetFullName());
        anchor.position = recovery_position(static_cast<Unreal::AActor*>(marker));
        if (placement == "alternate") anchor.position[2] += 50.;
        anchor.rotation = recovery_rotation(static_cast<Unreal::AActor*>(marker));
        if (!recovery_coordinates(anchor.position) || !recovery_coordinates(anchor.rotation)) return {};
        if (target) *target = {marker, marker, anchor.position, anchor.rotation, anchor.actor, placement};
        return anchor;
    }

    std::optional<rest::RecoveryAnchor> faction_rest_anchor(const session::HostRoster& roster, Unreal::UObject* canonical,
        std::string_view id, rest::RecoveryRules rules, std::string_view* diagnostic,
        silverfish::native_host_travel::StockMarker* target = nullptr)
    {
        if (diagnostic) *diagnostic = "party_recovery_stock_rest_marker_unavailable";
        auto* world = roster.world;
        auto expected_id = RC::to_wstring(id);
        if (id.empty())
        {
            const auto* profile = recovery_profile(world);
            if (!profile) return {};
            expected_id = recovery_bed_id(*profile);
        }
        auto* bed = recovery_bed(world, expected_id);
        const auto settings = bed_settings(bed, world);
        if (!settings || !has_role(bed, 3)) return {};
        auto* instance = object_field(world, STR("OwningGameInstance"));
        const auto points = reputation(instance, bed, *settings);
        if (!points || !recovery_listen_seat(roster, canonical)) return {};
        auto anchor = recovery_anchor(world, roster.map, *points < settings->minimum && settings->faction ? "alternate" : "arrow",
            RC::to_utf8_string(expected_id), rules, target);
        if (anchor && diagnostic) *diagnostic = {};
        return anchor;
    }

    std::optional<rest::RecoveryAnchor> select_rest_anchor(const session::HostRoster& roster, Unreal::UObject* canonical,
        std::string_view id, rest::RecoveryRules rules, std::string_view* diagnostic,
        bool allow_fallback, silverfish::native_host_travel::StockMarker* target = nullptr)
    {
        const bool named_start = rest_start_name(RC::to_wstring(id)).has_value();
        if (!named_start)
        {
            if (auto anchor = faction_rest_anchor(roster, canonical, id, rules, diagnostic, target)) return anchor;
            if (!allow_fallback || !id.starts_with("/")) return {};
        }
        if (!recovery_listen_seat(roster, canonical)) return {};
        auto anchor = recovery_anchor(roster.world, roster.map, "fallback_start", id, rules, target);
        if (anchor && diagnostic) *diagnostic = {};
        return anchor;
    }
}

std::optional<rest::SavedRestRoute> rest::inspect_saved_rest(const host_resume::OrdinaryObservation& host,
    std::string_view& diagnostic)
{
    diagnostic = "scripted_travel_rest_host_unavailable";
    if (!recovery_host(host)) return {};
    const auto route = read_saved_rest(host.connection->pawns.front().save, host.map, nullptr);
    diagnostic = route ? "" : "scripted_travel_rest_route_unavailable";
    return route;
}

std::optional<silverfish::native_host_travel::Arrival> rest::warp_saved_rest(const session::HostRoster& roster,
    Unreal::UObject* canonical, const SavedRestRoute& expected, bool inspect_only, std::string_view& diagnostic,
    bool allow_fallback)
{
    diagnostic = "scripted_travel_rest_host_unavailable";
    if (expected.source.empty() || roster.map != expected.destination || !recovery_listen_seat(roster, canonical)) return {};
    const auto current = read_saved_rest(canonical, expected.source, nullptr);
    diagnostic = "scripted_travel_rest_route_changed";
    if (!current || *current != expected) return {};
    // The item uses the Observatory bed for a fresh campaign. Party recovery
    // keeps its separate Player Start for the same unbound stock save.
    silverfish::native_host_travel::StockMarker target;
    diagnostic = "scripted_travel_rest_marker_unavailable";
    if (!select_rest_anchor(roster, canonical, expected.bed, {}, nullptr, allow_fallback, &target)) return {};
    target.exact_host_anchor = true;
    return silverfish::native_host_travel::warp_stock_party(roster, target, inspect_only, diagnostic);
}

std::optional<std::array<std::uint8_t, rest::green_factions.size()>> rest::inspect_green_reputation(
    const host_resume::OrdinaryObservation& host)
{
    if (!recovery_host(host)) return {};
    const auto& roster = *host.roster;
    auto* save = host.connection->pawns.front().save;
    auto* instance = object_field(roster.world, STR("OwningGameInstance"));
    if (!is_live(instance)) return {};
    const Unreal::FWeakObjectPtr expected{instance};
    std::array<std::uint8_t, green_factions.size()> ranks{};
    for (std::size_t i = 0; i < ranks.size(); ++i)
    {
        if (expected.Get() != instance || !faction_reputation(instance, green_factions[i], nullptr, &ranks[i])) return {};
    }
    return expected.Get() == instance && recovery_listen_seat(roster, save) ? std::optional{ranks} : std::nullopt;
}

bool rest::supports_cube_arrival(std::string_view kind, std::string_view destination)
{
    return find_cube_arrival(kind, destination) != nullptr;
}

std::optional<silverfish::native_host_travel::Arrival> rest::warp_cube_arrival(const session::HostRoster& roster,
    Unreal::UObject* canonical, std::string_view kind, bool inspect_only, std::string_view& diagnostic)
{
    namespace travel = silverfish::native_host_travel;
    const auto* marker = find_cube_arrival(kind, roster.map);
    diagnostic = "scripted_travel_cube_marker_unavailable";
    if (!marker || !recovery_listen_seat(roster, canonical)) return {};
    if (!marker->start.empty())
    {
        const auto start = travel::resolve_player_start(roster, marker->start, diagnostic);
        if (!start)
        {
            diagnostic = "scripted_travel_cube_marker_unavailable";
            return {};
        }
        return travel::warp_stock_party(roster, *start, inspect_only, diagnostic);
    }
    travel::StockMarker target;
    if (!faction_rest_anchor(roster, canonical, {}, {}, nullptr, &target)) return {};
    target.exact_host_anchor = true;
    return travel::warp_stock_party(roster, target, inspect_only, diagnostic);
}

bool rest::settle_wipe_retention(const party::Target& target, const RecoveryRules& expected, bool inspect_only)
{
    const auto next = expected.after_wipe();
    if (next == expected) return true;
    if (target.seat != party::Seat::host || target.save != target.canonical_save ||
        silverfish::native_save_scope::selected_id() != target.scope) return false;
    const auto roster = session::observe_host_roster(target.world, target.map, target.controller, target.pawn);
    if (!roster.roster || roster.roster->driver != target.driver ||
        !recovery_listen_seat(*roster.roster, target.save) || recovery_rules(target.save) != expected) return false;
    if (inspect_only) return true;

    auto* storage = field<Unreal::FStructProperty>(target.save, STR("GameRules"));
    auto* slots = field<Unreal::FIntProperty>(storage->GetStruct().Get(),
        STR("Items_KeptOnDeath_14_9602AB054254974168B43BB0C2924307"));
    if (!slots) return false;
    slots->SetPropertyValueInContainer(storage->ContainerPtrToValuePtr<void>(target.save), next.keep_slots);
    return recovery_rules(target.save) == next;
}

std::optional<rest::RecoveryRoute> rest::inspect_recovery_route(const host_resume::OrdinaryObservation& host,
    std::string_view* diagnostic)
{
    if (diagnostic) *diagnostic = "party_recovery_host_unavailable";
    if (!recovery_host(host)) return {};
    return read_recovery_route(host.connection->pawns.front().save, host.map, diagnostic);
}

std::optional<rest::RecoveryAnchor> rest::resolve_recovery_arrival(const session::HostRoster& roster,
    Unreal::UObject* canonical, const RecoveryRoute& expected, std::string_view* diagnostic, bool allow_fallback)
{
    if (diagnostic) *diagnostic = "party_recovery_destination_host_unavailable";
    if (expected.source.empty() || roster.map != expected.destination || !recovery_listen_seat(roster, canonical))
        return {};
    const auto current = read_recovery_route(canonical, expected.source, diagnostic);
    if (!current || *current != expected)
    {
        if (current && diagnostic) *diagnostic = "party_recovery_plan_changed";
        return {};
    }
    if (!expected.default_start)
        return select_rest_anchor(roster, canonical, expected.bed, expected.rules, diagnostic, allow_fallback);
    if (diagnostic) *diagnostic = "party_recovery_stock_rest_marker_unavailable";
    auto anchor = recovery_anchor(roster.world, expected.destination, "player_start", expected.bed, expected.rules);
    if (anchor && diagnostic) *diagnostic = {};
    return anchor;
}

std::optional<rest::RecoveryAnchor> rest::inspect_recovery(const host_resume::OrdinaryObservation& host,
    std::string_view* diagnostic)
{
    const auto route = inspect_recovery_route(host, diagnostic);
    if (!route) return {};
    if (route->destination != host.map)
    {
        if (diagnostic) *diagnostic = "party_recovery_requires_level_travel";
        return {};
    }
    return resolve_recovery_arrival(*host.roster, host.connection->pawns.front().save, *route, diagnostic, true);
}

namespace
{
    struct RecoveredSeat
    {
        Unreal::FWeakObjectPtr pawn, controller, save, movement, equipped;
        Unreal::UFunction *release_prop{}, *cancel_scope{};
        Unreal::FObjectProperty* equip_field{};
        Unreal::FDoubleProperty *health{}, *regen{};
        bool retire_equipped{};
        rest::RecoveryPlacement result;
    };

    bool recovery_seat_current(const RecoveredSeat& seat, Unreal::UWorld* world)
    {
        auto* pawn = seat.pawn.Get();
        auto* controller = seat.controller.Get();
        auto* save = seat.save.Get();
        return actor_in_world(pawn, world) && actor_in_world(controller, world) && is_live(save) &&
            object_field(pawn, STR("Controller")) == controller && object_field(controller, STR("Pawn")) == pawn &&
            object_field(pawn, STR("Save")) == save && object_field(pawn, STR("CharacterMovement")) == seat.movement.Get() &&
            is_false(pawn, STR("Dead"));
    }

    bool owned_equipment(Unreal::UObject* held, Unreal::UObject* pawn, Unreal::UWorld* world)
    {
        auto* type = find<Unreal::UClass>(STR("/Game/Classes/Equipment/Equipment_Master_BP.Equipment_Master_BP_C"));
        return is_live(held) && type && held->IsA(type) && authority(held, world) &&
            object_field(held, STR("Owner")) == pawn && object_field(held, STR("Instigator")) == pawn &&
            object_field(held, STR("User")) == pawn && reflection::flag(held, STR("HeldByPlayer")) == true;
    }

    bool verified_equipment_selection(RecoveredSeat& seat, Unreal::UWorld* world, Unreal::UObject* pawn,
                                       Unreal::UObject* save)
    {
        auto* item = object_field(pawn, STR("EquipedItem"));
        seat.equip_field = field<Unreal::FObjectProperty>(pawn, STR("EquipedItem"));
        if (!seat.equip_field) return false;
        if (!item) return true;
        if (!owned_equipment(item, pawn, world)) return false;
        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        auto* array = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* row = array ? Unreal::CastField<Unreal::FStructProperty>(array->GetInner()) : nullptr;
        auto* type = row ? row->GetStruct().Get() : nullptr;
        auto* item_class = field<Unreal::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* guid = field<Unreal::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        if (!selected || !type || !item_class || !guid || guid->GetSize() != 16 ||
            guid->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Guid"))) return false;
        Unreal::FScriptArrayHelper slots(array, array->ContainerPtrToValuePtr<void>(save));
        const auto slot = selected->GetPropertyValueInContainer(save);
        if (slots.Num() < 0 || slots.Num() > 4096 || slot < -1 || slot >= slots.Num()) return false;
        seat.equipped = item;
        seat.retire_equipped = true;
        if (slot == -1) return true;
        auto* data = slots.GetRawPtr(slot);
        const auto* expected = item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(data));
        std::array<std::uint32_t, 4> identity{};
        std::memcpy(identity.data(), guid->ContainerPtrToValuePtr<void>(data), sizeof(identity));
        if (!!expected != (identity != std::array<std::uint32_t, 4>{})) return false;
        seat.retire_equipped = expected != item->GetClassPrivate();
        return true;
    }

    std::optional<RecoveredSeat> prepare_recovery_seat(Unreal::UWorld* world, Unreal::AActor* pawn,
        Unreal::UObject* controller, Unreal::UObject* save, std::string_view character, bool require_placement = true)
    {
        RecoveredSeat seat;
        seat.pawn = pawn;
        seat.controller = controller;
        seat.save = save;
        auto* movement = object_field(pawn, STR("CharacterMovement"));
        seat.movement = movement;
        auto* pawn_type = find<Unreal::UClass>(pawn_class);
        if (!pawn_type || !is_live(pawn) || pawn->GetClassPrivate() != pawn_type ||
            !is_live(movement) || movement->GetOuterPrivate() != pawn || !recovery_seat_current(seat, world) ||
            !verified_equipment_selection(seat, world, pawn, save) || character.empty()) return {};
        auto* maximum = field<Unreal::FDoubleProperty>(pawn, STR("MaxHealth"));
        seat.health = field<Unreal::FDoubleProperty>(save, STR("PlayerHealth"));
        seat.regen = field<Unreal::FDoubleProperty>(save, STR("PlayerRegen"));
        if (!maximum || !seat.health || !seat.regen) return {};
        const auto cap = maximum->GetPropertyValueInContainer(pawn);
        if (!std::isfinite(cap) || cap <= 0. || cap > 1e6) return {};
        seat.result = {std::string{character}, RC::to_utf8_string(pawn->GetFullName()), {}, cap};
        seat.cancel_scope = find<Unreal::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:CancelScope"));
        seat.release_prop = find<Unreal::UFunction>(STR("/Game/Classes/Player/Player_FP.Player_FP_C:Grab_Release_Object"));
        if (!script(seat.cancel_scope, pawn_type, 0, 0) ||
            (!script(seat.release_prop, pawn_type, 3, 3) && !script(seat.release_prop, pawn_type, 3, 4)) ||
            !is_input(field<Unreal::FBoolProperty>(seat.release_prop, STR("Throw")), 0) ||
            !is_input(field<Unreal::FBoolProperty>(seat.release_prop, STR("Drop")), 1) ||
            !is_input(field<Unreal::FBoolProperty>(seat.release_prop, STR("PickUp_Items")), 2)) return {};
        reflection::Call net_update{pawn, STR("/Script/Engine.Actor:ForceNetUpdate"), 0, 0};
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        if (!field<Unreal::FObjectProperty>(pawn, STR("HeldObject")) ||
            (has_role(pawn, 3) && !net_update.target) || !is_live(handle) || handle->GetOuterPrivate() != pawn ||
            !field<Unreal::FObjectProperty>(handle, STR("GrabbedComponent"))) return {};
        if (!require_placement) return seat;

        reflection::Call stop{movement, STR("/Script/Engine.MovementComponent:StopMovementImmediately"), 0, 0};
        reflection::Call control{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(Vector)};
        constexpr auto teleport_path = STR("/Script/Engine.Actor:K2_TeleportTo");
        const auto* teleport_function = find<Unreal::UFunction>(teleport_path);
        const auto teleport_size = teleport_function ? static_cast<std::size_t>(teleport_function->GetParmsSize()) : 0;
        reflection::Call teleport{pawn, teleport_path, 3, teleport_size};
        if (!stop.target || !control.structure(STR("NewRotation"), 0, sizeof(Vector), rotator_type) ||
            teleport_size < 0x31 || teleport_size > 0x38 ||
            !teleport.structure(STR("DestLocation"), 0, sizeof(Vector), vector_type) ||
            !teleport.structure(STR("DestRotation"), sizeof(Vector), sizeof(Vector), rotator_type) ||
            !teleport.param<Unreal::FBoolProperty>(STR("ReturnValue"), 2 * sizeof(Vector), 1, true)) return {};
        return seat;
    }

    bool remove_recovery_holds(const RecoveredSeat& seat, Unreal::UWorld* world)
    {
        auto* pawn = seat.pawn.Get();
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        if (reflection::flag(pawn, STR("Aiming")) == true) pawn->ProcessEvent(seat.cancel_scope, nullptr);
        if (!recovery_seat_current(seat, world)) return false;
        if (object_field(pawn, STR("HeldObject")))
        {
            std::array<std::byte, 4> args{};
            field<Unreal::FBoolProperty>(seat.release_prop, STR("Drop"))->SetPropertyValueInContainer(args.data(), true);
            pawn->ProcessEvent(seat.release_prop, args.data());
        }
        if (!recovery_seat_current(seat, world) || object_field(pawn, STR("PhysicsHandle")) != handle ||
            object_field(pawn, STR("HeldObject")) || object_field(handle, STR("GrabbedComponent"))) return false;
        if (!seat.retire_equipped) return true;
        auto* held = object_field(pawn, STR("EquipedItem"));
        if (!held) return true;
        if (seat.equipped.Get() != held || !owned_equipment(held, pawn, world)) return false;
        static_cast<Unreal::AActor*>(held)->K2_DestroyActor();
        if (!recovery_seat_current(seat, world) || actor_in_world(seat.equipped.Get(), world)) return false;
        if (object_field(pawn, STR("EquipedItem")) == held)
            seat.equip_field->SetObjectPropertyValue(seat.equip_field->ContainerPtrToValuePtr<void>(pawn), nullptr);
        return !object_field(pawn, STR("EquipedItem"));
    }

    bool place_recovery_seat(RecoveredSeat& seat, Unreal::UWorld* world, const Vector& point, const Vector& rotation)
    {
        if (!recovery_seat_current(seat, world)) return false;
        auto* pawn = static_cast<Unreal::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        reflection::Call control{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, sizeof(Vector)};
        if (!control.structure(STR("NewRotation"), 0, sizeof(Vector), rotator_type)) return false;
        const Unreal::FRotator facing{rotation[0], rotation[1], rotation[2]};
        if (!pawn->K2_TeleportTo(Unreal::FVector{point[0], point[1], point[2]}, facing) ||
            !recovery_seat_current(seat, world)) return false;
        const auto position = recovery_position(pawn);
        if (!recovery_coordinates(position) || recovery_distance(position, point) > 55.) return false;
        control.copy_at(0, rotation);
        control.invoke(controller);
        seat.result.position = position;
        return recovery_seat_current(seat, world) && reflection::invoke_empty(seat.movement.Get(),
            STR("/Script/Engine.MovementComponent:StopMovementImmediately"));
    }

    bool heal_recovery_seat(const RecoveredSeat& seat, Unreal::UWorld* world, bool server)
    {
        if (!recovery_seat_current(seat, world)) return false;
        auto* save = seat.save.Get();
        seat.health->SetPropertyValueInContainer(save, seat.result.health);
        seat.regen->SetPropertyValueInContainer(save, seat.result.health);
        return seat.health->GetPropertyValueInContainer(save) == seat.result.health &&
            seat.regen->GetPropertyValueInContainer(save) == seat.result.health &&
            (!server || reflection::invoke_empty(seat.pawn.Get(), STR("/Script/Engine.Actor:ForceNetUpdate")));
    }
}

std::optional<silverfish::native_host_travel::Arrival> rest::place_recovery_arrival(const session::HostRoster& roster,
    Unreal::UObject* canonical, const RecoveryRoute& route, std::string_view* diagnostic, RecoveryAnchor* resolved,
    bool allow_fallback)
{
    if (diagnostic) *diagnostic = "party_recovery_destination_host_unavailable";
    if (route.source == route.destination || !roster.guests.empty()) return {};
    auto anchor = resolve_recovery_arrival(roster, canonical, route, diagnostic, allow_fallback);
    if (!anchor) return {};
    if (diagnostic) *diagnostic = "party_recovery_destination_placement_unavailable";
    auto seat = prepare_recovery_seat(roster.world, roster.pawn, roster.controller, canonical, "host");
    if (!seat || !place_recovery_seat(*seat, roster.world, anchor->position, anchor->rotation) ||
        !recovery_listen_seat(roster, canonical) ||
        !reflection::invoke_empty(roster.pawn, STR("/Script/Engine.Actor:ForceNetUpdate"))) return {};
    silverfish::native_host_travel::Arrival result{anchor->actor, anchor->placement, seat->result.position};
    if (resolved) *resolved = std::move(*anchor);
    if (diagnostic) *diagnostic = {};
    return result;
}

rest::RecoveryDeparture rest::prepare_recovery_departure(const party::Target& target, bool inspect_only)
{
    if (!party::downed(target)) return {Outcome::refused, "party_recovery_member_not_ready"};
    const auto seat = prepare_recovery_seat(target.world, target.pawn, target.controller, target.save, target.scope, false);
    if (!seat) return {Outcome::refused, "party_recovery_member_not_ready"};
    if (inspect_only) return {Outcome::inspected, {}, seat->result.health};
    if (!remove_recovery_holds(*seat, target.world) ||
        !heal_recovery_seat(*seat, target.world, target.seat != party::Seat::guest) || !party::downed(target))
        return {Outcome::unverified, "mutation_unverified_party_recovery_departure"};
    return {Outcome::applied, {}, seat->result.health};
}

rest::RecoveryResult rest::recover_same_map(const host_resume::OrdinaryObservation& host, const RecoveryAnchor& expected,
    std::span<const RecoveryMember> members, bool inspect_only)
{
    std::string_view diagnostic;
    // Once the wipe has selected its start, late streaming cannot move the party's recovery point.
    std::optional<RecoveryAnchor> live;
    if (expected.placement == "fallback_start")
    {
        const auto route = inspect_recovery_route(host, &diagnostic);
        if (!route || route->destination != host.map || route->bed != expected.bed || route->rules != expected.rules)
            return {Outcome::refused, "party_recovery_plan_changed", {}};
        diagnostic = "party_recovery_stock_rest_marker_unavailable";
        live = recovery_anchor(host.roster->world, host.map, expected.placement, expected.bed, expected.rules);
    }
    else live = inspect_recovery(host, &diagnostic);
    if (!live) return {Outcome::refused, diagnostic, {}};
    if (*live != expected || members.empty() || members.size() > 5 || members.front().character != "host")
        return {Outcome::refused, "party_recovery_plan_changed", {}};
    const auto& connection = *host.connection;
    const auto& local = connection.pawns.front();
    auto* world = connection.world;
    using namespace silverfish::native_host_guest_save;
    const auto guests = live_guests(*host.roster, local.save, host.scope);
    if (members.size() != guests.size() + 1) return {Outcome::refused, "party_recovery_roster_changed", {}};
    std::vector<RecoveredSeat> seats;
    seats.reserve(members.size());
    for (const auto& member : members)
    {
        const auto match = std::ranges::find(guests, member.character, &LiveGuest::character);
        const bool is_host = member.character == "host";
        if ((is_host ? local.name != member.pawn : match == guests.end() || match->pawn_name != member.pawn) ||
            std::ranges::any_of(seats, [&](const RecoveredSeat& seat) { return seat.result.character == member.character; }))
            return {Outcome::refused, "party_recovery_member_changed", {}};
        auto* pawn = is_host ? local.actor : match->pawn;
        auto* controller = is_host ? connection.controller : match->controller;
        auto* save = is_host ? local.save : match->save;
        auto seat = prepare_recovery_seat(world, pawn, controller, save, member.character);
        if (!seat || !party::downed(world, pawn)) return {Outcome::refused, "party_recovery_member_not_ready", {}};
        seats.push_back(std::move(*seat));
    }
    if (inspect_only) return {Outcome::inspected, {}, {}};

    const double yaw = live->rotation[1] * std::numbers::pi / 180.;
    const std::array used_offsets{std::array{0., 0.}, std::array{0., 115.}, std::array{0., -115.},
        std::array{115., 0.}, std::array{-115., 0.}, std::array{105., 105.}, std::array{105., -105.},
        std::array{-105., 105.}, std::array{-105., -105.}};
    RecoveryResult outcome{Outcome::unverified, "mutation_unverified_party_recovery", {}};
    outcome.placements.reserve(seats.size());
    for (auto& seat : seats)
    {
        if (!recovery_host(host) || !remove_recovery_holds(seat, world)) return outcome;
        bool moved = false;
        for (const auto& offset : used_offsets)
        {
            Vector candidate = live->position;
            candidate[0] += std::cos(yaw) * offset[0] - std::sin(yaw) * offset[1];
            candidate[1] += std::sin(yaw) * offset[0] + std::cos(yaw) * offset[1];
            if (std::ranges::any_of(outcome.placements, [&](const auto& prior) {
                return recovery_distance(prior.position, candidate) < 90.;
            })) continue;
            if ((moved = place_recovery_seat(seat, world, candidate, live->rotation))) break;
        }
        if (!moved) return outcome;
        outcome.placements.push_back(seat.result);
    }
    for (const auto& seat : seats)
        if (!recovery_host(host) || !heal_recovery_seat(seat, world, true)) return outcome;
    outcome.outcome = Outcome::applied;
    outcome.reason = {};
    return outcome;
}

namespace
{
    bool recovery_arrived_guest(const party::Target& target, const rest::RecoveryRoute& route)
    {
        const auto& [world, driver, server, pawn, controller, save, canonical, scope, visit, map, seat] = target;
        if (!Unreal::IsInGameThreadRaw() || !Unreal::UnrealInitializer::ShouldUseHashTables() ||
            !is_live(world) || !is_live(driver) || scope.empty() || visit.empty() ||
            silverfish::native_save_scope::selected_id() != scope ||
            route.source.empty() || route.source == route.destination || route.destination != map ||
            session::world_package(world) != map || object_field(world, STR("NetDriver")) != driver ||
            object_field(driver, STR("World")) != world || object_field(driver, STR("ServerConnection")) != server ||
            !is_live(pawn) || pawn->GetClassPrivate() != find<Unreal::UClass>(pawn_class) ||
            !is_live(controller) || controller->GetClassPrivate() != find<Unreal::UClass>(controller_class) ||
            !actor_in_world(pawn, world) || !actor_in_world(controller, world) ||
            object_field(pawn, STR("Controller")) != controller || object_field(controller, STR("Pawn")) != pawn ||
            object_field(pawn, STR("Save")) != save || !is_false(pawn, STR("Dead")) || party::downed(world, pawn))
            return false;

        if (seat == party::Seat::host_guest)
            return !server && host_resume::ordinary_active() &&
                silverfish::native_guest_regen::qualifies_detached_guest(pawn, save, canonical) &&
                read_recovery_route(canonical, route.source, nullptr) == route;

        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* player = object_field(controller, STR("Player"));
        return seat == party::Seat::guest && is_live(server) && object_field(server, STR("Driver")) == driver &&
            has_role(pawn, 2) && has_role(controller, 2) && is_live(player) &&
            object_field(player, STR("PlayerController")) == controller && is_live(instance) &&
            instance->GetClassPrivate() == find<Unreal::UClass>(instance_class) && sole_local_player(instance, player) &&
            is_live(save) && save->GetClassPrivate() == find<Unreal::UClass>(save_class) &&
            object_field(instance, STR("SaveSlot_Ref")) == save && (!canonical || canonical == save);
    }

    rest::RecoveryResult recover_positioned_guest(const party::Target& target, const rest::RecoveryAnchor& expected,
        const rest::RecoveryPlacement& placement, const rest::RecoveryRoute* travel, bool inspect_only)
    {
        using rest::Outcome;
        if (target.map != expected.map || placement.character.empty() || placement.character == "host" ||
            !recovery_coordinates(placement.position) || !recovery_coordinates(expected.position) ||
            !recovery_coordinates(expected.rotation))
            return {Outcome::refused, "party_recovery_local_scope_unavailable", {}};
        if (travel && (travel->destination != expected.map || travel->bed != expected.bed ||
            travel->rules != expected.rules || travel->default_start != (expected.placement == "player_start")))
            return {Outcome::refused, "party_recovery_plan_changed", {}};
        const std::string_view guest_start = target.seat == party::Seat::guest && expected.placement == "fallback_start"
            ? std::string_view{expected.actor} : std::string_view{};
        const auto local = recovery_anchor(target.world, expected.map, expected.placement, expected.bed, expected.rules,
            nullptr, guest_start);
        if (!local) return {Outcome::refused, "party_recovery_local_marker_unavailable", {}};
        if (local->actor != expected.actor || recovery_distance(local->position, expected.position) > 2. ||
            recovery_rotation_distance(local->rotation, expected.rotation) > 2.)
            return {Outcome::refused, "party_recovery_local_marker_changed", {}};
        if (recovery_distance(local->position, placement.position) > recovery_radius)
            return {Outcome::refused, "party_recovery_local_position_outside_marker", {}};
        auto seat = prepare_recovery_seat(target.world, target.pawn, target.controller, target.save, placement.character);
        if (!seat || seat->result.health != placement.health || (travel && seat->result.pawn != placement.pawn))
            return {Outcome::refused, "party_recovery_local_vitals_changed", {}};
        if (inspect_only) return {Outcome::inspected, {}, {}};
        if (!remove_recovery_holds(*seat, target.world) ||
            !place_recovery_seat(*seat, target.world, placement.position, local->rotation) ||
            !heal_recovery_seat(*seat, target.world, target.seat != party::Seat::guest) ||
            (travel && !recovery_arrived_guest(target, *travel)))
            return {Outcome::unverified, "mutation_unverified_party_recovery_local", {}};
        return {Outcome::applied, {}, {std::move(seat->result)}};
    }
}

rest::RecoveryResult rest::recover_local(const party::Target& target, const RecoveryAnchor& expected,
    const RecoveryPlacement& placement, bool inspect_only)
{
    if (target.seat != party::Seat::guest || !party::downed(target))
        return {Outcome::refused, "party_recovery_local_scope_unavailable", {}};
    return recover_positioned_guest(target, expected, placement, nullptr, inspect_only);
}

rest::RecoveryResult rest::recover_settled_guest(const party::Target& target, const RecoveryAnchor& expected,
    const RecoveryPlacement& placement)
{
    if (target.seat == party::Seat::host || !is_live(target.pawn) || !is_false(target.pawn, STR("Dead")) ||
        party::downed(target) || placement.pawn != RC::to_utf8_string(target.pawn->GetFullName()))
        return {Outcome::refused, "party_recovery_settled_guest_unavailable", {}};
    return recover_positioned_guest(target, expected, placement, nullptr, false);
}

rest::RecoveryResult rest::recover_arrived_local(const party::Target& target, const RecoveryRoute& route,
    const RecoveryAnchor& expected, const RecoveryPlacement& placement, bool inspect_only)
{
    if (target.seat != party::Seat::guest || !recovery_arrived_guest(target, route))
        return {Outcome::refused, "party_recovery_local_scope_unavailable", {}};
    return recover_positioned_guest(target, expected, placement, &route, inspect_only);
}

rest::RecoveryResult rest::recover_arrived_host_guest(const party::Target& target, const RecoveryRoute& route,
    const RecoveryAnchor& expected, const RecoveryPlacement& placement, bool inspect_only)
{
    if (target.seat != party::Seat::host_guest || !recovery_arrived_guest(target, route))
        return {Outcome::refused, "party_recovery_destination_guest_unavailable", {}};
    return recover_positioned_guest(target, expected, placement, &route, inspect_only);
}
