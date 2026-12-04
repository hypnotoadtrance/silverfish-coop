#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <DynamicOutput/DynamicOutput.hpp>
#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Mod/CppUserModBase.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UFunctionStructs.hpp>
#include <Unreal/World.hpp>

#include "loaded_object.hpp"
#include "black_stone.hpp"
#include "local_bridge.hpp"
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
#include "../tests/fixtures/native_blueprint_dispatch_timing.hpp"
#endif
#include "native_death.hpp"
#include "resident_party_view.hpp"
#include "guest_item.hpp"
#include "guest_armor.hpp"
#include "guest_melee.hpp"
#include "host_landmine.hpp"
#include "host_resume.hpp"
#include "host_dig.hpp"
#include "host_weather.hpp"
#include "host_invitation_clipboard.hpp"
#include "session_exit_input.hpp"
#include "session_observation.hpp"
#include "listener_bind.hpp"
#include "host_travel.hpp"
#include "inventory_census.hpp"
#include "inventory_wipe.hpp"
#include "guest_stack_drop.hpp"
#include "guest_drop_projection.hpp"
#include "inventory_view.hpp"
#include "bag_projection.hpp"
#include "finite_shop.hpp"
#include "interaction_input.hpp"
#include "stock_guest_prop_carry.hpp"
#include "authored_pickup.hpp"
#include "mindcore.hpp"
#include "mindcore_carry.hpp"
#include "datasilo_lift.hpp"
#include "datasilo_door.hpp"
#include "broker_menu.hpp"
#include "broker_input.hpp"
#include "campaign_npc.hpp"
#include "flood_jammer.hpp"
#include "lenny_quest.hpp"
#include "guest_clock.hpp"
#include "guest_lightning.hpp"
#include "guest_health.hpp"
#include "guest_primary_input.hpp"
#include "guest_reload_view.hpp"
#include "guest_consumable.hpp"
#include "guest_regen.hpp"
#include "guest_movement.hpp"
#include "guest_sickness.hpp"
#include "loot_crate_input.hpp"
#include "enemy_loot.hpp"
#include "stock_enemy_drops.hpp"
#include "fresh_clock.hpp"
#include "quest_rewards.hpp"
#include "borough_barter.hpp"
#include "shop_view.hpp"
#include "nothing_return.hpp"
#include "kill_volume.hpp"
#include "anomaly_fields.hpp"
#include "guest_npc.hpp"
#include "guest_reload_input.hpp"
#include "item_roundtrip.hpp"
#include "loot_escrow.hpp"
#include "pickup.hpp"
#include "transport_items.hpp"
#include "save_copy.hpp"
#include "save_scope.hpp"
#include "shared_loot.hpp"
#include "loot_catalog.hpp"
#include "stock_reputation.hpp"
#include "stock_rest.hpp"
#include "title_entry.hpp"
#include "title_startup.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

namespace
{
    namespace Unreal = RC::Unreal;
    using silverfish::loaded_objects::find;
    namespace Hook = Unreal::Hook;
    namespace resident_death = silverfish::native_death;
    using Lua = RC::LuaMadeSimple::Lua;
    using Clock = std::chrono::steady_clock;
    using Iteration = Hook::TCallbackIterationData<void>;

    constexpr auto mod_name = STR("SilverfishCoopNative");
    constexpr auto lua_mod_name = STR("SilverfishCoop");
    constexpr auto die_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Die");
    constexpr auto die_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:Die");
    constexpr auto damage_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:DealDamage");
    constexpr auto damage_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:DealDamage");
    constexpr auto direct_damage_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage");
    constexpr auto direct_damage_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:Deal_DirectDamage");
    constexpr auto radiation_damage_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:RadDamage");
    constexpr auto radiation_damage_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:RadDamage");
    constexpr auto offhand_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:OffhandFlashlight");
    constexpr auto offhand_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:OffhandFlashlight");
    constexpr auto mode_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:K2_OnMovementModeChanged");
    constexpr auto mode_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:K2_OnMovementModeChanged");
    constexpr auto landed_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:OnLanded");
    constexpr auto landed_full_name = STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:OnLanded");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto probe_timeout = std::chrono::seconds(2);
    constexpr auto scope_timeout = std::chrono::milliseconds(1250);
    constexpr auto fall_sample_interval = std::chrono::milliseconds(50);
    constexpr std::uint8_t simulated_role = 1; // ENetRole::ROLE_SimulatedProxy in UE 5.4.
    constexpr std::uint8_t autonomous_role = 2; // ENetRole::ROLE_AutonomousProxy in UE 5.4.
    constexpr std::uint8_t authority_role = 3; // ENetRole::ROLE_Authority in UE 5.4.
    constexpr std::uint8_t falling_mode = 3; // EMovementMode::MOVE_Falling in UE 5.4.
    constexpr double stock_fall_duration = 0.5;
    constexpr std::size_t max_guests = 4;
    constexpr auto resident_serial_limit = (std::uint64_t{1} << 53) - 1;

    // An even generation has no Lua bridge. Refreshing the generation invalidates
    // game-thread authorization without touching Lua from another thread.
    std::atomic<std::uint64_t> bridge_generation{};
    std::atomic<std::uint64_t> ordinary_damage_generation{1};
    std::atomic<bool> hooks_ready{};
    std::atomic<bool> scope_hooks_ready{};
    std::atomic<bool> client_damage_hooks_ready{};

    struct Probe
    {
        std::uintptr_t pawn_address{};
        Unreal::UFunction* die{};
        std::uint64_t generation{};
        Clock::time_point expires{};
        bool intercepted{};
    };

    struct ScopedPawn
    {
        std::uintptr_t address{};
        Unreal::FWeakObjectPtr object;
        Unreal::FByteProperty* role{};
    };

    struct SaveOwnership
    {
        Unreal::FWeakObjectPtr save;
        Unreal::FWeakObjectPtr instance;
        Unreal::UClass* save_class{};
        Unreal::FObjectProperty* pawn_save{};
        Unreal::FObjectProperty* world_instance{};
        Unreal::FObjectProperty* instance_slot{};
    };

    struct ControllerBinding
    {
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr player;
        Unreal::FObjectProperty* pawn_controller{};
        Unreal::FObjectProperty* controller_player{};
        Unreal::FObjectProperty* controller_pawn{};
    };

    struct ListenerBinding
    {
        Unreal::FWeakObjectPtr driver;
        Unreal::FWeakObjectPtr stock_save;
        Unreal::FObjectProperty* world_driver{};
        Unreal::FObjectProperty* server_connection{};
        Unreal::FArrayProperty* client_connections{};
        Unreal::FObjectProperty* connection_entry{};
        Unreal::FArrayProperty* local_players{};
    };

    struct FriendlyFire
    {
        Unreal::UFunction* damage{};
        Unreal::FObjectProperty* instigator{};
        Unreal::FDoubleProperty* total_damage{};
        Unreal::FBoolProperty* lethal{};
    };

    struct FallBinding
    {
        Unreal::UFunction* mode_changed{};
        Unreal::UFunction* landed{};
        Unreal::UFunction* time_seconds{};
        Unreal::UObject* gameplay_statics{};
        Unreal::FByteProperty* previous_mode{};
        Unreal::FByteProperty* new_mode{};
        Unreal::FObjectProperty* pawn_movement{};
        Unreal::FByteProperty* movement_mode{};
        Unreal::FStructProperty* velocity{};
        Unreal::FDoubleProperty* z{};
        Unreal::FBoolProperty* just_teleported{};
        Unreal::FStructProperty* hit{};
        Unreal::FBoolProperty* blocking_hit{};
        Unreal::FBoolProperty* start_penetrating{};
        Unreal::FDoubleProperty* fall_time{};
        Unreal::FFloatProperty* time_dilation{};
        Unreal::FDoubleProperty* guest_health{};
        Unreal::FBoolProperty* dead{};
        Unreal::FWeakObjectPtr movement;
    };

    struct FallEpisode
    {
        double start{-1.0};
        float time_dilation{};
    };

    struct FallStatus
    {
        std::int64_t mode_changes{};
        std::int64_t starts{};
        std::int64_t landings{};
        std::int64_t forwarded{};
        std::int64_t mode{-1};
        double elapsed{};
        double vertical_speed{};
        double original_fall_time{};
        bool actor_tick_enabled{};
        std::string_view reason{"no_landing"};
    };

    struct ScopedGuest
    {
        ScopedPawn pawn;
        SaveOwnership ownership;
        ControllerBinding controller;
        FallBinding fall;
        FallEpisode fall_episode;
        FallStatus fall_status;
    };

    struct DeathScope
    {
        ScopedPawn local;
        std::array<ScopedGuest, max_guests> remote;
        std::size_t remote_count{};
        SaveOwnership ownership;
        ControllerBinding local_controller;
        ListenerBinding listener;
        FriendlyFire friendly_fire;
        bool allow_friendly_fire{};
        Unreal::FWeakObjectPtr world;
        Unreal::UFunction* fall_mode{};
        Unreal::UFunction* fall_landed{};
        Clock::time_point next_fall_sample{};
        Unreal::UFunction* die{};
        std::uint64_t generation{};
        std::int64_t token{};
        Clock::time_point expires{};

        [[nodiscard]] std::span<const ScopedGuest> guests() const { return {remote.data(), remote_count}; }
        [[nodiscard]] std::span<ScopedGuest> guests() { return {remote.data(), remote_count}; }
    };

    struct DeathHit
    {
        std::uintptr_t address{};
        std::uint64_t generation{};
        std::int64_t token{};
    };

    enum class FatalDelivery { standing, pending, published };

    struct ResidentMember
    {
        ScopedPawn pawn;
        SaveOwnership ownership;
        ControllerBinding controller;
        Unreal::FObjectProperty* player_controller{};
        Unreal::FBoolProperty *destroying{}, *dead{};
        Unreal::FDoubleProperty* health{};
        std::string name, character;
        FallBinding fall;
        FallEpisode fall_episode;
        FallStatus fall_status;
        Unreal::FWeakObjectPtr melee_capsule;
        std::uint8_t melee_response{};
        std::uint64_t sequence{};
        FatalDelivery delivery{FatalDelivery::standing};
    };

    struct ResidentDeathScope
    {
        Unreal::FWeakObjectPtr world;
        Unreal::UFunction* die{};
        FriendlyFire friendly_fire;
        ListenerBinding listener;
        ResidentMember host;
        std::array<ResidentMember, max_guests> guests;
        std::string save_scope;
        Unreal::UFunction* fall_mode{};
        Unreal::UFunction* fall_landed{};
        Clock::time_point next_fall_sample{};
        std::uint64_t visit{};
        Clock::time_point expires{};
        bool intercept_fatal{}, allow_friendly_fire{};
    };

    thread_local Probe probe;
    thread_local DeathScope death_scope;
    thread_local std::int64_t next_scope_token{};
    thread_local std::array<DeathHit, 3 * (max_guests + 1)> death_hits;
    thread_local ResidentDeathScope resident_death_scope;
    thread_local std::uint64_t next_resident_visit{}, next_resident_hit{};
    thread_local std::uint64_t friendly_fire_generation{};
    thread_local std::int64_t friendly_fire_count{};
    thread_local bool warned_missing_damage_frame{};

    [[nodiscard]] bool environment_equals(const char* name, std::string_view expected)
    {
        std::array<char, 8> value{};
        std::size_t length{};
        return getenv_s(&length, value.data(), value.size(), name) == 0 &&
               length == expected.size() + 1 && std::string_view{value.data(), length - 1} == expected;
    }

    [[nodiscard]] bool ready()
    {
        return hooks_ready.load(std::memory_order_acquire) &&
               (bridge_generation.load(std::memory_order_acquire) & 1) != 0;
    }

    int lua_ready(const Lua& lua)
    {
        lua.set_bool(lua.get_stack_size() == 0 && ready());
        return 1;
    }

    [[nodiscard]] Unreal::UFunction* find_player_script(const Unreal::TCHAR* path, const Unreal::TCHAR* full_name)
    {
        auto* function = find<Unreal::UFunction>(path);
        if (!function || function->GetFullName() != full_name || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native) || function->HasAnyFunctionFlags(Unreal::FUNC_Net))
        {
            return nullptr;
        }
        return function;
    }

    int lua_arm(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw())
        {
            lua.set_bool(false);
            return 1;
        }

        probe = {};
        const auto generation = bridge_generation.load(std::memory_order_acquire);
        if (!hooks_ready.load(std::memory_order_acquire) || (generation & 1) == 0 ||
            lua.get_stack_size() != 1 || !lua.is_integer())
        {
            lua.set_bool(false);
            return 1;
        }

        const auto address = lua.get_integer();
        if (address <= 0)
        {
            lua.set_bool(false);
            return 1;
        }

        auto* die = find_player_script(die_path, die_full_name);
        if (!die)
        {
            lua.set_bool(false);
            return 1;
        }

        // Lua validates the live authority pawn and owns the lifetime of the
        // synchronous call. The address is compared with the engine context.
        probe = {static_cast<std::uintptr_t>(address), die, generation,
                 Clock::now() + probe_timeout, false};
        lua.set_bool(true);
        return 1;
    }

    int lua_disarm(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw())
        {
            probe = {};
        }
        return 0;
    }

    int lua_take_hit(const Lua& lua)
    {
        bool hit = false;
        if (Unreal::IsInGameThreadRaw())
        {
            hit = lua.get_stack_size() == 0 && probe.intercepted &&
                  probe.generation == bridge_generation.load(std::memory_order_acquire);
            probe = {};
        }
        lua.set_bool(hit);
        return 1;
    }

    [[nodiscard]] ScopedPawn find_scoped_pawn(std::uintptr_t address, Unreal::UFunction* die)
    {
        ScopedPawn result;
        // Check against the engine object registry before dereferencing a Lua
        // address. Capture an object serial so later pointer reuse cannot match.
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, auto, auto) {
            if (reinterpret_cast<std::uintptr_t>(object) != address)
            {
                return RC::LoopAction::Continue;
            }
            if (object->GetClassPrivate() == die->GetOuterPrivate() &&
                !object->HasAnyFlags(Unreal::RF_ClassDefaultObject))
            {
                result.address = address;
                result.object = object;
                result.role = Unreal::CastField<Unreal::FByteProperty>(
                    object->GetPropertyByNameInChain(STR("Role")));
            }
            return RC::LoopAction::Break;
        });
        return result;
    }

    [[nodiscard]] Unreal::UWorld* authority_world(const ScopedPawn& pawn)
    {
        auto* object = pawn.object.Get();
        if (!object || !pawn.role ||
            *pawn.role->ContainerPtrToValuePtr<std::uint8_t>(object) != authority_role)
        {
            return nullptr;
        }
        return static_cast<Unreal::AActor*>(object)->GetWorld();
    }

    [[nodiscard]] Unreal::FObjectProperty* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = object ? Unreal::CastField<Unreal::FObjectProperty>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    [[nodiscard]] Unreal::UObject* read_object(Unreal::FObjectProperty* property, Unreal::UObject* object)
    {
        return property && object ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    [[nodiscard]] bool live_object(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    [[nodiscard]] bool bind_save(SaveOwnership& ownership, Unreal::UObject* pawn, Unreal::UWorld* world)
    {
        ownership.save_class = find<Unreal::UClass>(save_path);
        auto* instance_class = find<Unreal::UClass>(instance_path);
        ownership.pawn_save = object_field(pawn, STR("Save"));
        ownership.world_instance = object_field(world, STR("OwningGameInstance"));
        auto* instance = read_object(ownership.world_instance, world);
        auto* save = read_object(ownership.pawn_save, pawn);
        if (!ownership.save_class || !instance_class || !live_object(instance) || !live_object(save) ||
            instance->GetClassPrivate() != instance_class || save->GetClassPrivate() != ownership.save_class ||
            ownership.pawn_save->GetPropertyClass().Get() != ownership.save_class)
        {
            return false;
        }
        ownership.instance_slot = object_field(instance, STR("SaveSlot_Ref"));
        if (!ownership.instance_slot || ownership.instance_slot->GetPropertyClass().Get() != ownership.save_class)
        {
            return false;
        }
        ownership.save = save;
        ownership.instance = instance;
        return true;
    }

    [[nodiscard]] bool same_detached_save(const SaveOwnership& ownership, Unreal::UObject* pawn, Unreal::UObject* world)
    {
        auto* save = ownership.save.Get();
        auto* instance = ownership.instance.Get();
        if (!live_object(save) || !live_object(instance) || read_object(ownership.pawn_save, pawn) != save ||
            read_object(ownership.world_instance, world) != instance)
        {
            return false;
        }
        auto* stock = read_object(ownership.instance_slot, instance);
        return stock != save && live_object(stock) && stock->GetClassPrivate() == ownership.save_class;
    }

    [[nodiscard]] bool bind_controller(ControllerBinding& ownership, Unreal::UObject* pawn, bool local)
    {
        auto* controller_class = find<Unreal::UClass>(STR("/Script/Engine.PlayerController"));
        auto* player_class = find<Unreal::UClass>(local ? STR("/Script/Engine.LocalPlayer") : STR("/Script/Engine.NetConnection"));
        if (!controller_class || !player_class)
        {
            return false;
        }
        ownership.pawn_controller = object_field(pawn, STR("Controller"));
        ownership.controller_player = object_field(controller_class, STR("Player"));
        ownership.controller_pawn = object_field(controller_class, STR("Pawn"));
        auto* controller = read_object(ownership.pawn_controller, pawn);
        if (!live_object(controller) || !controller->IsA(controller_class) ||
            read_object(ownership.controller_pawn, controller) != pawn)
        {
            return false;
        }
        auto* player = read_object(ownership.controller_player, controller);
        if (!live_object(player) || !player->IsA(player_class))
        {
            return false;
        }
        ownership.controller = controller;
        ownership.player = player;
        return true;
    }

    [[nodiscard]] bool same_controller(const ControllerBinding& ownership, Unreal::UObject* pawn)
    {
        auto* controller = ownership.controller.Get();
        auto* player = ownership.player.Get();
        return live_object(controller) && live_object(player) &&
               read_object(ownership.pawn_controller, pawn) == controller &&
               read_object(ownership.controller_pawn, controller) == pawn &&
               read_object(ownership.controller_player, controller) == player;
    }

    [[nodiscard]] bool controller_in_world(const ControllerBinding& controller, Unreal::UObject* pawn,
                                           Unreal::UObject* world)
    {
        return same_controller(controller, pawn) && static_cast<Unreal::AActor*>(controller.controller.Get())->GetWorld() == world;
    }

    [[nodiscard]] const ScopedGuest* find_guest(const DeathScope& scope, std::uintptr_t address)
    {
        const auto guests = scope.guests();
        const auto match = std::ranges::find_if(guests, [address](const ScopedGuest& guest) { return guest.pawn.address == address; });
        return match == guests.end() ? nullptr : &*match;
    }

    [[nodiscard]] bool includes_pawn(const DeathScope& scope, Unreal::UObject* pawn)
    {
        if (!pawn) return false;
        const auto address = reinterpret_cast<std::uintptr_t>(pawn);
        if (scope.local.address == address) return scope.local.object.Get() == pawn;
        const auto* guest = find_guest(scope, address);
        return guest && guest->pawn.object.Get() == pawn;
    }

    [[nodiscard]] Unreal::FArrayProperty* array_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = object ? Unreal::CastField<Unreal::FArrayProperty>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    [[nodiscard]] Unreal::UObject* only_object(Unreal::FArrayProperty* array, Unreal::UObject* owner)
    {
        const auto* inner = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        if (!inner || !owner)
        {
            return nullptr;
        }
        Unreal::FScriptArrayHelper helper(array, array->ContainerPtrToValuePtr<void>(owner));
        return helper.Num() == 1 ? inner->GetObjectPropertyValue(helper.GetRawPtr()) : nullptr;
    }

    [[nodiscard]] bool bind_listener(ListenerBinding& listener, const SaveOwnership& ownership, Unreal::UWorld* world)
    {
        auto* instance = ownership.instance.Get();
        listener.world_driver = object_field(world, STR("NetDriver"));
        auto* driver = read_object(listener.world_driver, world);
        auto* stock = read_object(ownership.instance_slot, instance);
        if (!live_object(driver) || !live_object(stock))
        {
            return false;
        }
        listener.server_connection = object_field(driver, STR("ServerConnection"));
        listener.client_connections = array_field(driver, STR("ClientConnections"));
        listener.connection_entry = listener.client_connections ?
            Unreal::CastField<Unreal::FObjectProperty>(listener.client_connections->GetInner()) : nullptr;
        listener.local_players = array_field(instance, STR("LocalPlayers"));
        listener.driver = driver;
        listener.stock_save = stock;
        return listener.server_connection && listener.connection_entry && listener.local_players;
    }

    [[nodiscard]] bool qualified_listener(const ListenerBinding& listener, const SaveOwnership& ownership,
                                          Unreal::UObject* world)
    {
        auto* instance = ownership.instance.Get();
        auto* driver = listener.driver.Get();
        auto* stock = listener.stock_save.Get();
        return world && live_object(instance) && live_object(driver) && live_object(stock) &&
            stock->GetClassPrivate() == ownership.save_class &&
            read_object(ownership.world_instance, world) == instance && read_object(ownership.instance_slot, instance) == stock &&
            read_object(listener.world_driver, world) == driver && !read_object(listener.server_connection, driver) &&
            listener.connection_entry;
    }

    [[nodiscard]] bool qualified_roster(const DeathScope& scope)
    {
        const auto& listener = scope.listener;
        auto* world = scope.world.Get();
        auto* instance = scope.ownership.instance.Get();
        auto* driver = listener.driver.Get();
        auto* stock = listener.stock_save.Get();
        if (!qualified_listener(listener, scope.ownership, world)) return false;
        if (scope.local.address)
        {
            auto* pawn = scope.local.object.Get();
            auto* local_player = scope.local_controller.player.Get();
            if (!live_object(pawn) || !local_player || world != authority_world(scope.local) ||
                !controller_in_world(scope.local_controller, pawn, world) ||
                read_object(scope.ownership.pawn_save, pawn) != stock ||
                only_object(listener.local_players, instance) != local_player)
            {
                return false;
            }
        }

        const auto guests = scope.guests();
        Unreal::FScriptArrayHelper clients(listener.client_connections, listener.client_connections->ContainerPtrToValuePtr<void>(driver));
        if (clients.Num() != static_cast<int>(guests.size())) return false;
        std::array<Unreal::UObject*, max_guests> connections{};
        for (int index = 0; index < clients.Num(); ++index)
        {
            auto* connection = listener.connection_entry->GetObjectPropertyValue(clients.GetRawPtr(index));
            if (!live_object(connection) || std::ranges::find(connections, connection) != connections.end()) return false;
            connections[static_cast<std::size_t>(index)] = connection;
        }

        std::array<Unreal::UObject*, max_guests> saves{};
        std::array<Unreal::UObject*, max_guests> controllers{};
        for (std::size_t index = 0; index < guests.size(); ++index)
        {
            const auto& guest = guests[index];
            auto* pawn = guest.pawn.object.Get();
            auto* save = guest.ownership.save.Get();
            auto* controller = guest.controller.controller.Get();
            auto* connection = guest.controller.player.Get();
            if (!live_object(pawn) || world != authority_world(guest.pawn) ||
                guest.ownership.instance.Get() != instance || !same_detached_save(guest.ownership, pawn, world) ||
                !controller_in_world(guest.controller, pawn, world) ||
                std::ranges::find(saves, save) != saves.end() || std::ranges::find(controllers, controller) != controllers.end())
            {
                return false;
            }
            const auto match = std::ranges::find(connections, connection);
            if (!connection || match == connections.end()) return false;
            *match = nullptr;
            saves[index] = save;
            controllers[index] = controller;
        }
        return true;
    }

    template <typename Property>
    [[nodiscard]] Property* damage_argument(Unreal::UFunction* function, const Unreal::TCHAR* name, bool output)
    {
        auto* argument = Unreal::CastField<Property>(function->GetPropertyByName(name));
        if (!argument || argument->GetArrayDim() != 1 || !argument->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            argument->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) ||
            argument->HasAnyPropertyFlags(Unreal::CPF_OutParm) != output ||
            (output && argument->HasAnyPropertyFlags(Unreal::CPF_ConstParm)))
        {
            return nullptr;
        }
        const auto offset = argument->GetOffset_Internal();
        const auto size = argument->GetSize();
        return offset >= 0 && size > 0 && offset + size <= function->GetParmsSize() ? argument : nullptr;
    }

    [[nodiscard]] FriendlyFire find_friendly_fire()
    {
        auto* damage = find_player_script(damage_path, damage_full_name);
        if (damage && damage->GetNumParms() == 7)
        {
            auto* instigator = damage_argument<Unreal::FObjectProperty>(damage, STR("Instigator"), false);
            auto* total = damage_argument<Unreal::FDoubleProperty>(damage, STR("TotalDamage"), true);
            auto* lethal = damage_argument<Unreal::FBoolProperty>(damage, STR("IsLethal"), true);
            if (instigator && total && lethal)
            {
                return {damage, instigator, total, lethal};
            }
        }
        RC::Output::send<RC::LogLevel::Warning>(
            STR("[SilverfishCoopNative] Stock DealDamage signature unavailable. Friendly fire follows stock behavior.\n"));
        return {};
    }

    template <typename Property>
    [[nodiscard]] Property* reflected_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = object ? Unreal::CastField<Property>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    [[nodiscard]] bool resident_wire_name(std::string_view text, std::size_t max_size)
    {
        return !text.empty() && text.size() <= max_size &&
            std::ranges::none_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
    }

    [[nodiscard]] bool resident_death_available()
    {
        return scope_hooks_ready.load(std::memory_order_acquire) &&
            (bridge_generation.load(std::memory_order_acquire) & 1) == 0 &&
            silverfish::native_host_resume::ordinary_active();
    }

    [[nodiscard]] std::optional<ResidentMember> bind_resident_member(Unreal::UWorld* world, Unreal::UFunction* die,
        Unreal::UObject* pawn, Unreal::UObject* controller, Unreal::UObject* connection, Unreal::UObject* save,
        std::string_view character)
    {
        if (!die || !live_object(pawn) || pawn->GetClassPrivate() != die->GetOuterPrivate() ||
            !resident_wire_name(character, 64)) return {};
        ResidentMember member;
        member.pawn = {reinterpret_cast<std::uintptr_t>(pawn), pawn, reflected_field<Unreal::FByteProperty>(pawn, STR("Role"))};
        if (authority_world(member.pawn) != world || !bind_save(member.ownership, pawn, world) ||
            member.ownership.save.Get() != save || !bind_controller(member.controller, pawn, !connection) ||
            member.controller.controller.Get() != controller || (connection && member.controller.player.Get() != connection))
            return {};
        member.destroying = reflected_field<Unreal::FBoolProperty>(pawn, STR("bActorIsBeingDestroyed"));
        member.dead = reflected_field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        member.health = reflected_field<Unreal::FDoubleProperty>(save, STR("PlayerHealth"));
        member.player_controller = connection ? object_field(connection, STR("PlayerController")) : nullptr;
        if (!member.destroying || !member.dead || !member.health || (connection && !member.player_controller)) return {};
        member.name = RC::to_utf8_string(pawn->GetFullName());
        if (!resident_wire_name(member.name, 512)) return {};
        member.character = character;
        return member;
    }

    [[nodiscard]] bool resident_body_current(const ResidentMember& member, Unreal::UWorld* world)
    {
        auto* pawn = member.pawn.object.Get();
        return live_object(pawn) && !member.destroying->GetPropertyValueInContainer(pawn) &&
            !member.dead->GetPropertyValueInContainer(pawn) && authority_world(member.pawn) == world &&
            controller_in_world(member.controller, pawn, world);
    }

    [[nodiscard]] bool resident_host_current(const ResidentDeathScope& scope, Unreal::UWorld* world)
    {
        const auto& host = scope.host;
        auto* local_player = host.controller.player.Get();
        auto* stock = scope.listener.stock_save.Get();
        return world && scope.world.Get() == world &&
            qualified_listener(scope.listener, host.ownership, world) && resident_body_current(host, world) &&
            read_object(host.ownership.pawn_save, host.pawn.object.Get()) == stock &&
            only_object(scope.listener.local_players, host.ownership.instance.Get()) == local_player;
    }

    [[nodiscard]] bool resident_guest_current(const ResidentDeathScope& scope, const ResidentMember& guest,
                                               Unreal::UWorld* world)
    {
        auto* connection = guest.controller.player.Get();
        auto* driver = scope.listener.driver.Get();
        if (!connection || !driver || !resident_body_current(guest, world) ||
            guest.ownership.instance.Get() != scope.host.ownership.instance.Get() ||
            !same_detached_save(guest.ownership, guest.pawn.object.Get(), world) ||
            read_object(guest.player_controller, connection) != guest.controller.controller.Get()) return false;

        const auto& listener = scope.listener;
        Unreal::FScriptArrayHelper clients(listener.client_connections,
            listener.client_connections->ContainerPtrToValuePtr<void>(driver));
        if (clients.Num() > static_cast<int>(silverfish::session_observation::host_roster_limit)) return false;
        bool present = false;
        for (int index = 0; index < clients.Num(); ++index)
        {
            if (listener.connection_entry->GetObjectPropertyValue(clients.GetRawPtr(index)) != connection) continue;
            if (present) return false;
            present = true;
        }
        return present;
    }

    [[nodiscard]] bool same_resident_guest(const ResidentMember& member, const resident_death::ResidentGuest& guest)
    {
        return member.pawn.object.Get() == guest.pawn && member.controller.controller.Get() == guest.controller &&
            member.controller.player.Get() == guest.connection && member.ownership.save.Get() == guest.detached &&
            member.character == guest.character;
    }

    [[nodiscard]] bool resident_visit_current(Unreal::UWorld* world)
    {
        const auto& scope = resident_death_scope;
        return scope.visit && Clock::now() < scope.expires && resident_death_available() &&
            silverfish::native_save_scope::selected_id() == scope.save_scope && resident_host_current(scope, world);
    }

    [[nodiscard]] ResidentMember* resident_target(Unreal::UWorld* world, Unreal::UObject* pawn)
    {
        auto& scope = resident_death_scope;
        if (!pawn || !resident_visit_current(world)) return nullptr;
        if (scope.host.pawn.object.Get() == pawn) return &scope.host;
        auto guest = std::ranges::find_if(scope.guests, [pawn](const ResidentMember& member) {
            return member.pawn.object.Get() == pawn;
        });
        return guest != scope.guests.end() && resident_guest_current(scope, *guest, world) ? &*guest : nullptr;
    }

    constexpr std::uint8_t melee_channel = 18;
    constexpr std::uint8_t melee_overlap = 1;

    struct MeleeCollision
    {
        silverfish::weather_reflection::Call read, write;
        Unreal::FByteProperty* response;

        explicit MeleeCollision(Unreal::UObject* capsule)
            : read{capsule, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2},
              write{capsule, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2},
              response{read.param<Unreal::FByteProperty>(STR("ReturnValue"), 1, 1, true)}
        {
            if (!read.param<Unreal::FByteProperty>(STR("Channel"), 0, 1) ||
                !write.param<Unreal::FByteProperty>(STR("Channel"), 0, 1) ||
                !write.param<Unreal::FByteProperty>(STR("NewResponse"), 1, 1)) response = nullptr;
            read.copy_at(0, melee_channel);
            write.copy_at(0, melee_channel);
        }

        std::optional<std::uint8_t> get(Unreal::UObject* capsule)
        {
            if (!response) return {};
            read.invoke(capsule);
            return response->GetPropertyValueInContainer(read.data.data());
        }

        void set(Unreal::UObject* capsule, std::uint8_t value)
        {
            write.copy_at(1, value);
            write.invoke(capsule);
        }
    };

    void restore_melee_capsule(ResidentMember& member)
    {
        auto* capsule = member.melee_capsule.Get();
        member.melee_capsule.Reset();
        if (!live_object(capsule) || capsule->GetOuterPrivate() != member.pawn.object.Get()) return;
        MeleeCollision collision{capsule};
        if (collision.get(capsule) == melee_overlap) collision.set(capsule, member.melee_response);
    }

    void sync_melee_capsule(ResidentMember& member, bool active)
    {
        namespace engine = silverfish::weather_reflection;
        auto* pawn = member.pawn.object.Get();
        auto* capsule = active && live_object(pawn) ? engine::object_field(pawn, STR("CapsuleComponent")) : nullptr;
        if (capsule == member.melee_capsule.Get()) return;
        restore_melee_capsule(member);
        if (!engine::exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != pawn) return;
        MeleeCollision collision{capsule};
        const auto previous = collision.get(capsule);
        if (!previous || *previous > 2 || *previous == melee_overlap) return;
        member.melee_capsule = capsule;
        member.melee_response = *previous;
        collision.set(capsule, melee_overlap);
    }

    void sync_melee_capsules(ResidentDeathScope& scope, bool active)
    {
        const bool peers = std::ranges::any_of(scope.guests, [](const auto& guest) { return !guest.name.empty(); });
        sync_melee_capsule(scope.host, active && peers);
        for (auto& guest : scope.guests) sync_melee_capsule(guest, active && !guest.name.empty());
    }

    [[nodiscard]] ResidentMember* next_resident_pending(Unreal::UWorld* world)
    {
        auto& scope = resident_death_scope;
        if (!resident_visit_current(world)) return nullptr;
        auto* pending = scope.host.delivery == FatalDelivery::pending ? &scope.host : nullptr;
        for (auto& guest : scope.guests)
        {
            if (guest.delivery == FatalDelivery::pending && (!pending || guest.sequence < pending->sequence) &&
                resident_guest_current(scope, guest, world)) pending = &guest;
        }
        return pending;
    }

    struct GameplayTimeParams
    {
        Unreal::UObject* world_context;
        double result;
    };

    [[nodiscard]] FallBinding bind_fall(Unreal::UObject* pawn, Unreal::UObject* save)
    {
        FallBinding binding;
        binding.mode_changed = find_player_script(mode_path, mode_full_name);
        binding.landed = find_player_script(landed_path, landed_full_name);
        if (!binding.mode_changed || binding.mode_changed->GetNumParms() != 4 || binding.mode_changed->GetParmsSize() != 4 ||
            !binding.landed || binding.landed->GetNumParms() != 1)
        {
            return {};
        }
        binding.previous_mode = damage_argument<Unreal::FByteProperty>(binding.mode_changed, STR("PrevMovementMode"), false);
        binding.new_mode = damage_argument<Unreal::FByteProperty>(binding.mode_changed, STR("NewMovementMode"), false);
        binding.hit = reflected_field<Unreal::FStructProperty>(binding.landed, STR("Hit"));
        auto* hit_type = binding.hit ? binding.hit->GetStruct().Get() : nullptr;
        constexpr auto hit_flags = static_cast<Unreal::EPropertyFlags>(
            Unreal::CPF_Parm | Unreal::CPF_ReferenceParm | Unreal::CPF_ConstParm);
        if (!binding.previous_mode || binding.previous_mode->GetOffset_Internal() != 0 || !binding.new_mode ||
            binding.new_mode->GetOffset_Internal() != 1 || !hit_type || hit_type->GetPathName() != STR("/Script/Engine.HitResult") ||
            !binding.hit->HasAllPropertyFlags(hit_flags) || binding.hit->GetOffset_Internal() != 0 ||
            binding.hit->GetSize() != binding.landed->GetParmsSize())
        {
            return {};
        }
        binding.blocking_hit = reflected_field<Unreal::FBoolProperty>(hit_type, STR("bBlockingHit"));
        binding.start_penetrating = reflected_field<Unreal::FBoolProperty>(hit_type, STR("bStartPenetrating"));

        binding.pawn_movement = object_field(pawn, STR("CharacterMovement"));
        auto* movement = read_object(binding.pawn_movement, pawn);
        auto* movement_class = find<Unreal::UClass>(STR("/Script/Engine.CharacterMovementComponent"));
        if (!live_object(movement) || !movement_class || !movement->IsA(movement_class))
        {
            return {};
        }
        binding.movement = movement;
        binding.movement_mode = reflected_field<Unreal::FByteProperty>(movement, STR("MovementMode"));
        binding.just_teleported = reflected_field<Unreal::FBoolProperty>(movement, STR("bJustTeleported"));
        binding.velocity = reflected_field<Unreal::FStructProperty>(movement, STR("Velocity"));
        auto* vector = binding.velocity ? binding.velocity->GetStruct().Get() : nullptr;
        if (!vector || vector->GetPathName() != STR("/Script/CoreUObject.Vector"))
        {
            return {};
        }
        binding.z = reflected_field<Unreal::FDoubleProperty>(vector, STR("Z"));
        binding.fall_time = reflected_field<Unreal::FDoubleProperty>(pawn, STR("FallTime"));
        binding.time_dilation = reflected_field<Unreal::FFloatProperty>(pawn, STR("CustomTimeDilation"));
        binding.guest_health = reflected_field<Unreal::FDoubleProperty>(save, STR("PlayerHealth"));
        binding.dead = reflected_field<Unreal::FBoolProperty>(pawn, STR("Dead"));

        binding.time_seconds = find<Unreal::UFunction>(STR("/Script/Engine.GameplayStatics:GetTimeSeconds"));
        binding.gameplay_statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* time = binding.time_seconds;
        auto* context = time ? damage_argument<Unreal::FObjectProperty>(time, STR("WorldContextObject"), false) : nullptr;
        auto* result = time ? Unreal::CastField<Unreal::FDoubleProperty>(time->GetReturnProperty()) : nullptr;
        constexpr auto time_flags = static_cast<Unreal::EFunctionFlags>(Unreal::FUNC_Native | Unreal::FUNC_Static);
        if (!binding.blocking_hit || !binding.start_penetrating || !binding.movement_mode || !binding.just_teleported ||
            !binding.z || !binding.fall_time || !binding.time_dilation || !binding.guest_health || !binding.dead ||
            !binding.gameplay_statics || !time || !time->HasAllFunctionFlags(time_flags) ||
            time->GetOuterPrivate() != binding.gameplay_statics->GetClassPrivate() || time->GetNumParms() != 2 ||
            time->GetParmsSize() != sizeof(GameplayTimeParams) || !context || !result ||
            context->GetOffset_Internal() != offsetof(GameplayTimeParams, world_context) ||
            result->GetOffset_Internal() != offsetof(GameplayTimeParams, result))
        {
            return {};
        }
        return binding;
    }

    [[nodiscard]] bool configure_scope(std::uintptr_t host_address, std::span<std::uintptr_t> addresses,
                                        bool allow_friendly_fire)
    {
        const auto generation = bridge_generation.load(std::memory_order_acquire);
        if (!scope_hooks_ready.load(std::memory_order_acquire) || (generation & 1) == 0) return false;
        std::ranges::sort(addresses);
        if (std::ranges::find(addresses, std::uintptr_t{}) != addresses.end() ||
            std::ranges::find(addresses, host_address) != addresses.end() ||
            std::ranges::adjacent_find(addresses) != addresses.end()) return false;
        if (death_scope.generation == generation && death_scope.local.address == host_address &&
            std::ranges::equal(death_scope.guests(), addresses,
                [](const ScopedGuest& guest, std::uintptr_t address) { return guest.pawn.address == address; }))
        {
            if (!qualified_roster(death_scope)) return false;
            const auto now = Clock::now();
            if (now >= death_scope.expires)
            {
                for (auto& guest : death_scope.guests()) guest.fall_episode = {};
            }
            death_scope.allow_friendly_fire = allow_friendly_fire;
            death_scope.expires = now + scope_timeout;
            return true;
        }

        DeathScope next;
        next.die = find_player_script(die_path, die_full_name);
        if (!next.die) return false;
        Unreal::UWorld* world = nullptr;
        if (host_address)
        {
            next.local = find_scoped_pawn(host_address, next.die);
            auto* host = next.local.object.Get();
            world = authority_world(next.local);
            if (!world || !bind_save(next.ownership, host, world) ||
                !bind_controller(next.local_controller, host, true)) return false;
        }
        next.remote_count = addresses.size();
        for (std::size_t index = 0; index < addresses.size(); ++index)
        {
            auto& guest = next.remote[index];
            guest.pawn = find_scoped_pawn(addresses[index], next.die);
            auto* pawn = guest.pawn.object.Get();
            auto* guest_world = authority_world(guest.pawn);
            if (!guest_world || (world && guest_world != world) || !bind_save(guest.ownership, pawn, guest_world) ||
                !bind_controller(guest.controller, pawn, false)) return false;
            world = guest_world;
            if (!host_address) next.ownership = guest.ownership;
        }
        if (!world) return false;
        next.world = world;
        if (!bind_listener(next.listener, next.ownership, world) || !qualified_roster(next)) return false;
        if (host_address)
        {
            if (!addresses.empty()) next.friendly_fire = find_friendly_fire();
            for (auto& guest : next.guests())
            {
                guest.fall = bind_fall(guest.pawn.object.Get(), guest.ownership.save.Get());
                if (guest.fall.mode_changed && guest.fall.landed)
                {
                    next.fall_mode = guest.fall.mode_changed;
                    next.fall_landed = guest.fall.landed;
                }
            }
        }
        next.allow_friendly_fire = allow_friendly_fire;
        next.generation = generation;
        next.token = ++next_scope_token;
        next.expires = Clock::now() + scope_timeout;
        death_scope = next;
        return true;
    }

    [[nodiscard]] bool read_scope(const Lua& lua, bool roster, bool has_rule)
    {
        if (has_rule && !lua.is_bool(1)) return false;
        const bool allow_friendly_fire = has_rule && lua.get_bool();
        const auto count = lua.get_stack_size();
        if (roster ? count < 1 || count > 1 + static_cast<int>(max_guests) : count != 2) return false;
        for (int index = 1; index <= count; ++index)
        {
            if (!lua.is_integer(index)) return false;
        }

        // LuaMadeSimple pops the value at index 1 on each read.
        const auto host = lua.get_integer();
        if (host < 0 || (roster && host == 0)) return false;
        std::array<std::uintptr_t, max_guests> storage{};
        const auto addresses = std::span{storage}.first(static_cast<std::size_t>(count - 1));
        for (auto& address : addresses)
        {
            const auto value = lua.get_integer();
            if (!roster && host == 0 && value == 0)
            {
                const auto generation = bridge_generation.load(std::memory_order_acquire);
                if (!scope_hooks_ready.load(std::memory_order_acquire) || (generation & 1) == 0) return false;
                death_scope = {};
                return true;
            }
            if (value <= 0) return false;
            address = static_cast<std::uintptr_t>(value);
        }
        return configure_scope(static_cast<std::uintptr_t>(host), addresses, allow_friendly_fire);
    }

    int publish_scope(const Lua& lua, bool roster, bool has_rule = false)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw())
        {
            accepted = read_scope(lua, roster, has_rule);
            if (!accepted) death_scope = {};
        }
        lua.set_bool(accepted);
        lua.set_integer(accepted ? death_scope.token : 0);
        return 2;
    }

    int lua_set_scope(const Lua& lua) { return publish_scope(lua, false); }
    int lua_set_roster(const Lua& lua) { return publish_scope(lua, true); }
    int lua_set_roster_rule(const Lua& lua) { return publish_scope(lua, true, true); }

    int lua_clear_scope(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw())
        {
            death_scope = {};
        }
        return 0;
    }

    int lua_has_scoped_hit(const Lua& lua)
    {
        bool hit = false;
        if (Unreal::IsInGameThreadRaw() && ready() && lua.get_stack_size() == 1 && lua.is_integer(1))
        {
            const auto token = lua.get_integer();
            const auto generation = bridge_generation.load(std::memory_order_acquire);
            hit = token > 0 && std::ranges::any_of(death_hits, [token, generation](const DeathHit& pending) {
                return pending.token == token && pending.generation == generation;
            });
        }
        lua.set_bool(hit);
        return 1;
    }

    int lua_take_scoped_hit(const Lua& lua)
    {
        bool hit = false;
        const auto count = lua.get_stack_size();
        if (Unreal::IsInGameThreadRaw() && ready() && (count == 1 || count == 2) && lua.is_integer(1) &&
            (count == 1 || lua.is_integer(2)))
        {
            const auto address = lua.get_integer();
            const auto token = count == 2 ? lua.get_integer() : death_scope.token;
            const auto generation = bridge_generation.load(std::memory_order_acquire);
            for (auto& pending : death_hits)
            {
                if (address > 0 && token > 0 && pending.address == static_cast<std::uintptr_t>(address) &&
                    pending.token == token && pending.generation == generation)
                {
                    // Authorization was checked when Die was intercepted. The old
                    // token can be consumed after the scope or controller goes away.
                    hit = true;
                    pending = {};
                    break;
                }
            }
        }
        lua.set_bool(hit);
        return 1;
    }

    int lua_friendly_fire_count(const Lua& lua)
    {
        std::int64_t count = 0;
        if (Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0 &&
            friendly_fire_generation == bridge_generation.load(std::memory_order_acquire))
        {
            count = friendly_fire_count;
        }
        lua.set_integer(count);
        return 1;
    }

    [[nodiscard]] bool fall_scope_current()
    {
        return ready() && death_scope.generation == bridge_generation.load(std::memory_order_acquire) &&
               death_scope.local.address && death_scope.remote_count && Clock::now() < death_scope.expires;
    }

    int lua_read_fall_status(const Lua& lua)
    {
        const ScopedGuest* guest = nullptr;
        if (Unreal::IsInGameThreadRaw() && fall_scope_current())
        {
            const auto count = lua.get_stack_size();
            if (count == 0 && death_scope.remote_count == 1) guest = &death_scope.guests().front();
            if (count == 1 && lua.is_integer(1))
            {
                const auto address = lua.get_integer();
                if (address > 0) guest = find_guest(death_scope, static_cast<std::uintptr_t>(address));
            }
        }
        auto* movement = guest ? guest->fall.movement.Get() : nullptr;
        const bool bound = movement && guest->fall.landed && qualified_roster(death_scope) &&
                           movement == read_object(guest->fall.pawn_movement, guest->pawn.object.Get());
        const FallStatus status = guest ? guest->fall_status : FallStatus{};
        lua.set_bool(bound);
        lua.set_integer(guest ? death_scope.token : 0);
        lua.set_integer(guest ? static_cast<std::int64_t>(guest->pawn.address) : 0);
        lua.set_integer(status.mode_changes);
        lua.set_integer(status.starts);
        lua.set_integer(status.landings);
        lua.set_integer(status.forwarded);
        lua.set_integer(status.mode);
        lua.set_number(status.elapsed);
        lua.set_number(status.vertical_speed);
        lua.set_number(status.original_fall_time);
        lua.set_bool(status.actor_tick_enabled);
        lua.set_string(!guest ? "inactive_scope" : !bound ? "guest_fall_schema_or_scope_unavailable" : status.reason);
        return 13;
    }

    [[nodiscard]] double game_seconds(const FallBinding& binding, Unreal::UWorld* world)
    {
        GameplayTimeParams params{world, -1.0};
        binding.gameplay_statics->ProcessEvent(binding.time_seconds, &params);
        return params.result;
    }

    template<typename Guest>
    void start_fall(Guest& guest, Unreal::UWorld* world)
    {
        const auto& binding = guest.fall;
        const auto now = game_seconds(binding, world);
        const auto dilation = binding.time_dilation->GetPropertyValueInContainer(guest.pawn.object.Get());
        if (std::isfinite(now) && now >= 0 && std::isfinite(dilation) && dilation > 0)
        {
            guest.fall_episode = {now, dilation};
            ++guest.fall_status.starts;
        }
    }

    template<typename Guest>
    void sample_guest_fall(Guest& guest, Unreal::UWorld* world)
    {
        const auto& binding = guest.fall;
        if (!binding.landed) return;
        auto* pawn = guest.pawn.object.Get();
        auto* movement = binding.movement.Get();
        if (!live_object(pawn) || !live_object(movement) || read_object(binding.pawn_movement, pawn) != movement)
            return;
        const auto mode = binding.movement_mode->GetPropertyValueInContainer(movement);
        guest.fall_status.mode = mode;
        if (mode != falling_mode)
        {
            guest.fall_episode = {};
            return;
        }
        // The guest's host-owned pawn can already be falling when its seat binds.
        if (guest.fall_episode.start < 0 && !binding.just_teleported->GetPropertyValueInContainer(movement))
            start_fall(guest, world);
    }

    void sample_authoritative_falls()
    {
        if (!Unreal::IsInGameThreadRaw()) return;
        const auto now = Clock::now();
        auto& resident = resident_death_scope;
        if (resident.fall_landed)
        {
            if (now < resident.next_fall_sample) return;
            resident.next_fall_sample = now + fall_sample_interval;
            auto* world = static_cast<Unreal::UWorld*>(resident.world.Get());
            if (!world || !resident_visit_current(world)) return;
            for (auto& guest : resident.guests)
                if (guest.fall.landed && resident_guest_current(resident, guest, world))
                    sample_guest_fall(guest, world);
            return;
        }
        if (!fall_scope_current() || !death_scope.fall_landed || now < death_scope.next_fall_sample ||
            !qualified_roster(death_scope)) return;
        death_scope.next_fall_sample = now + fall_sample_interval;
        auto* world = static_cast<Unreal::UWorld*>(death_scope.world.Get());
        for (auto& guest : death_scope.guests()) sample_guest_fall(guest, world);
    }

    template<typename Guest>
    void observe_mode_change(Guest& guest, Unreal::UWorld* world, Unreal::UObject* movement, const void* parameters)
    {
        auto& status = guest.fall_status;
        const auto& binding = guest.fall;
        const auto previous = binding.previous_mode->GetPropertyValueInContainer(parameters);
        const auto mode = binding.new_mode->GetPropertyValueInContainer(parameters);
        ++status.mode_changes;
        status.mode = mode;
        if (mode != falling_mode || binding.movement_mode->GetPropertyValueInContainer(movement) != mode)
        {
            guest.fall_episode = {};
            return;
        }
        if (previous != falling_mode && guest.fall_episode.start < 0) start_fall(guest, world);
    }

    template<typename Guest>
    void observe_landing(Guest& guest, Unreal::UWorld* world, Unreal::UObject* movement, const void* parameters)
    {
        auto* pawn = guest.pawn.object.Get();
        auto& status = guest.fall_status;
        const auto& binding = guest.fall;
        const auto episode = guest.fall_episode;
        guest.fall_episode = {};

        ++status.landings;
        const auto original_fall_time = binding.fall_time->GetPropertyValueInContainer(pawn);
        const auto vertical_speed = binding.z->GetPropertyValueInContainer(binding.velocity->ContainerPtrToValuePtr<void>(movement));
        status.original_fall_time = std::isfinite(original_fall_time) ? original_fall_time : 0.0;
        status.vertical_speed = std::isfinite(vertical_speed) ? vertical_speed : 0.0;
        status.actor_tick_enabled = static_cast<Unreal::AActor*>(pawn)->IsActorTickEnabled();
        status.elapsed = 0.0;
        const auto dilation = binding.time_dilation->GetPropertyValueInContainer(pawn);
        if (episode.start >= 0 && dilation == episode.time_dilation)
        {
            const auto elapsed = (game_seconds(binding, world) - episode.start) * dilation;
            if (std::isfinite(elapsed) && elapsed > 0)
            {
                status.elapsed = elapsed;
            }
        }

        const auto* hit = binding.hit->ContainerPtrToValuePtr<void>(parameters);
        const auto health = binding.guest_health->GetPropertyValueInContainer(guest.ownership.save.Get());
        if (!std::isfinite(original_fall_time) || original_fall_time < 0 || original_fall_time > stock_fall_duration)
        {
            status.reason = "stock_fall_time_preserved";
        }
        else if (episode.start < 0 || dilation != episode.time_dilation)
        {
            status.reason = "untracked_fall";
        }
        else if (status.elapsed <= stock_fall_duration)
        {
            status.reason = "short_fall";
        }
        else if (!std::isfinite(health) || health <= 0 || binding.dead->GetPropertyValueInContainer(pawn))
        {
            status.reason = "guest_not_alive";
        }
        else if (binding.movement_mode->GetPropertyValueInContainer(movement) != falling_mode ||
                 binding.just_teleported->GetPropertyValueInContainer(movement) || status.vertical_speed >= 0 ||
                 !binding.blocking_hit->GetPropertyValueInContainer(hit) || binding.start_penetrating->GetPropertyValueInContainer(hit))
        {
            status.reason = "landing_not_verified";
        }
        else
        {
            // Stock Resolve_Jump resets this value after running its own
            // Calc_FallDamage path, including the native impact threshold.
            binding.fall_time->SetPropertyValueInContainer(pawn, status.elapsed);
            ++status.forwarded;
            status.reason = "forwarded";
        }
    }

    template<typename Guest>
    void observe_guest_fall(Guest& guest, Unreal::UWorld* world, Unreal::UObject* pawn,
        Unreal::UFunction* callee, const void* parameters)
    {
        const auto& binding = guest.fall;
        if (!binding.landed || (callee != binding.mode_changed && callee != binding.landed)) return;
        auto* movement = binding.movement.Get();
        if (!live_object(movement) || read_object(binding.pawn_movement, pawn) != movement)
        {
            guest.fall_episode = {};
            return;
        }
        if (callee == binding.mode_changed) observe_mode_change(guest, world, movement, parameters);
        else observe_landing(guest, world, movement, parameters);
    }

    void observe_fall_event(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee, const void* parameters)
    {
        if (!parameters || iteration.OriginalFunctionCallPrevented()) return;
        auto& resident = resident_death_scope;
        if (callee == resident.fall_mode || callee == resident.fall_landed)
        {
            auto* world = static_cast<Unreal::UWorld*>(resident.world.Get());
            if (world && context != resident.host.pawn.object.Get())
                if (auto* guest = resident_target(world, context))
                    observe_guest_fall(*guest, world, context, callee, parameters);
        }
        if (!fall_scope_current()) return;
        const auto guests = death_scope.guests();
        auto match = std::ranges::find_if(guests, [context](const ScopedGuest& guest) { return guest.pawn.object.Get() == context; });
        if (match == guests.end() || !qualified_roster(death_scope)) return;
        observe_guest_fall(*match, static_cast<Unreal::UWorld*>(death_scope.world.Get()), context, callee, parameters);
    }

    [[nodiscard]] DeathHit* hit_slot(std::uintptr_t address, std::uint64_t generation, std::int64_t token)
    {
        DeathHit* free = nullptr;
        for (auto& pending : death_hits)
        {
            if (pending.address == address && pending.generation == generation && pending.token == token)
            {
                return &pending;
            }
            if (!free && pending.generation != generation)
            {
                free = &pending;
            }
        }
        return free;
    }

    void intercept_death(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee)
    {
        if (context && callee && callee == resident_death_scope.die && resident_death_scope.intercept_fatal &&
            !iteration.OriginalFunctionCallPrevented())
        {
            auto* world = static_cast<Unreal::UWorld*>(resident_death_scope.world.Get());
            auto* member = resident_target(world, context);
            if (member && (member->delivery != FatalDelivery::standing || next_resident_hit < resident_serial_limit))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented() && member->delivery == FatalDelivery::standing)
                {
                    member->sequence = ++next_resident_hit;
                    member->delivery = FatalDelivery::pending;
                }
                return;
            }
        }
        const auto address = reinterpret_cast<std::uintptr_t>(context);
        const bool probe_match = probe.pawn_address == address && probe.die == callee;
        if (!context || !callee || (!probe_match && death_scope.die != callee) ||
            !ready() || iteration.OriginalFunctionCallPrevented())
        {
            return;
        }

        const auto generation = bridge_generation.load(std::memory_order_acquire);
        const auto now = Clock::now();
        if (probe_match && probe.generation == generation && now < probe.expires)
        {
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented())
            {
                probe.intercepted = true;
                probe.pawn_address = 0;
                probe.die = nullptr;
            }
            return;
        }

        if (death_scope.die != callee || death_scope.generation != generation || now >= death_scope.expires)
        {
            return;
        }

        if (!includes_pawn(death_scope, context) || !qualified_roster(death_scope))
        {
            return;
        }
        auto* pending = hit_slot(address, generation, death_scope.token);
        if (!pending)
        {
            return;
        }
        iteration.PreventOriginalFunctionCall();
        if (iteration.OriginalFunctionCallPrevented())
        {
            *pending = {address, generation, death_scope.token};
        }
    }

    void warn_missing_damage_frame()
    {
        if (!warned_missing_damage_frame)
        {
            RC::Output::send<RC::LogLevel::Warning>(
                STR("[SilverfishCoopNative] Cannot verify a DealDamage parameter or output location. Damage follows stock behavior.\n"));
            warned_missing_damage_frame = true;
        }
    }

    struct DamageOutputs
    {
        void* total{};
        void* lethal{};
    };

    [[nodiscard]] DamageOutputs damage_outputs(const FriendlyFire& schema, void* parameters, Unreal::FFrame* frame)
    {
        if (!frame)
        {
            return {schema.total_damage->ContainerPtrToValuePtr<void>(parameters),
                    schema.lethal->ContainerPtrToValuePtr<void>(parameters)};
        }

        // Blueprint outputs have addresses in the caller's frame, rather than
        // the compiled callee's Locals. Only use an exact reflected property match.
        DamageOutputs outputs;
        auto* out = frame->OutParms();
        for (int remaining = schema.damage->GetNumParms(); out && remaining > 0; --remaining, out = out->NextOutParm)
        {
            if (out->Property == schema.total_damage)
            {
                outputs.total = out->PropAddr;
            }
            if (out->Property == schema.lethal)
            {
                outputs.lethal = out->PropAddr;
            }
        }
        return out ? DamageOutputs{} : outputs;
    }

    struct ClientDamageScope
    {
        ScopedPawn pawn;
        ControllerBinding owner;
        Unreal::FWeakObjectPtr world, instance, driver, connection;
        FriendlyFire damage;
        Unreal::UFunction* direct{};
        Unreal::UFunction* radiation{};
        Unreal::UFunction* die{};
        Unreal::UFunction* offhand{};
        Unreal::FBoolProperty* offhand_equip{};
        std::uint64_t generation{};
        std::string session, epoch;
        bool ordinary{};
        std::int64_t deal_blocked{}, direct_blocked{}, die_blocked{}, output_faults{};

        [[nodiscard]] bool accepts(Unreal::UFunction* callee) const
        {
            return callee && (callee == damage.damage || callee == direct || callee == radiation || callee == die);
        }
    };

    thread_local ClientDamageScope client_damage_scope;

    [[nodiscard]] Unreal::UObject* object_value(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        return read_object(object_field(object, name), object);
    }

    [[nodiscard]] bool qualified_client_damage(const ClientDamageScope& scope);

    void filter_jump_camera_shake(Unreal::UnrealScriptFunctionCallableContext& call, void*)
    {
        if (!Unreal::IsInGameThreadRaw()) return;
        auto& frame = call.TheStack;
        auto* caller = frame.PreviousFrame();
        auto* source = caller ? caller->Object() : nullptr;
        static const Unreal::FName jump{STR("Resolve_Jump")}, damage{STR("Damage_Effects")};
        if (!live_object(source) || !caller->Node() ||
            (caller->Node()->GetFName() != jump && caller->Node()->GetFName() != damage) ||
            caller->Node()->GetOuterPrivate() != source->GetClassPrivate() || !frame.Locals()) return;
        const bool landing = caller->Node()->GetFName() == jump;
        const auto expected = landing ? STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:Resolve_Jump") :
            STR("Function /Game/Classes/Player/Player_FP.Player_FP_C:Damage_Effects");
        if (caller->Node()->GetFullName() != expected) return;
        auto* world = static_cast<Unreal::AActor*>(source)->GetWorld();
        if (!live_object(world) || !live_object(object_value(world, STR("NetDriver")))) return;
        const bool legacy = (bridge_generation.load(std::memory_order_acquire) & 1) != 0;
        const bool resident_host = resident_death_scope.host.controller.controller.Get() == call.Context &&
            resident_visit_current(world);
        const bool resident_guest = client_damage_scope.ordinary &&
            client_damage_scope.owner.controller.Get() == call.Context && client_damage_scope.world.Get() == world &&
            qualified_client_damage(client_damage_scope);
        if (!(resident_host || resident_guest || (legacy && landing))) return;
        auto* function = frame.Node();
        auto* shake = function ? Unreal::CastField<Unreal::FClassProperty>(
            function->GetPropertyByNameInChain(STR("Shake"))) : nullptr;
        if (!shake || !shake->HasAnyPropertyFlags(Unreal::CPF_Parm)) return;
        auto* argument = shake->ContainerPtrToValuePtr<void>(frame.Locals());
        auto* type = shake->GetObjectPropertyValue(argument);
        if (!live_object(type) || type->GetPathName() != (landing ? STR("/Game/Classes/Player/CS_Jumping.CS_Jumping_C")
            : STR("/Game/Classes/Player/CS_Sprinting.CS_Sprinting_C")))
            return;
        // These stock effects ask controller zero, which can possess a different pawn.
        const bool remote = object_value(call.Context, STR("Pawn")) != source;
        if (remote) shake->SetObjectPropertyValue(argument, nullptr);
        if (landing && environment_equals("SILVERFISH_COOP_NATIVE_FIXTURES", "1"))
            RC::Output::send<RC::LogLevel::Verbose>(STR("[SilverfishCoopNative] Jump camera shake remote={}\n"), remote);
    }

    [[nodiscard]] bool live_client_actor(Unreal::UObject* object, Unreal::UObject* world,
                                        std::uint8_t expected_role = autonomous_role)
    {
        if (!live_object(object)) return false;
        auto* role = reflected_field<Unreal::FByteProperty>(object, STR("Role"));
        auto* ending = reflected_field<Unreal::FBoolProperty>(object, STR("bActorIsBeingDestroyed"));
        return role && role->GetPropertyValueInContainer(object) == expected_role &&
            ending && !ending->GetPropertyValueInContainer(object) &&
            static_cast<Unreal::AActor*>(object)->GetWorld() == world;
    }

    [[nodiscard]] std::string_view client_damage_unavailable(const ClientDamageScope& scope)
    {
        if (!client_damage_hooks_ready.load(std::memory_order_acquire)) return "guest_health_guard_hooks";
        if (scope.ordinary)
        {
            if (scope.generation != ordinary_damage_generation.load(std::memory_order_acquire))
                return "guest_health_guard_generation";
        }
        else if (!ready() || scope.generation != bridge_generation.load(std::memory_order_acquire))
            return "guest_health_guard_generation";
        auto* pawn = scope.pawn.object.Get();
        auto* controller = scope.owner.controller.Get();
        auto* player = scope.owner.player.Get();
        auto* world = scope.world.Get();
        auto* instance = scope.instance.Get();
        auto* driver = scope.driver.Get();
        auto* connection = scope.connection.Get();
        if (!live_object(world) || !live_object(instance) || object_value(world, STR("OwningGameInstance")) != instance)
            return "guest_health_guard_world";
        if (!live_client_actor(pawn, world)) return "guest_health_guard_pawn_role";
        if (!live_client_actor(controller, world)) return "guest_health_guard_controller_role";
        if (!same_controller(scope.owner, pawn) || object_value(player, STR("PlayerController")) != controller ||
            only_object(array_field(instance, STR("LocalPlayers")), instance) != player)
            return "guest_health_guard_possession";
        if (!live_object(driver) || object_value(world, STR("NetDriver")) != driver || object_value(driver, STR("World")) != world)
            return "guest_health_guard_driver";
        if (!live_object(connection) || object_value(driver, STR("ServerConnection")) != connection ||
            object_value(connection, STR("Driver")) != driver) return "guest_health_guard_connection";
        return {};
    }

    [[nodiscard]] bool qualified_client_damage(const ClientDamageScope& scope)
    {
        return client_damage_unavailable(scope).empty();
    }

    [[nodiscard]] bool bind_client_damage(ClientDamageScope& scope, std::uintptr_t address,
                                          Unreal::UObject* observed_pawn = nullptr, std::string_view* diagnostic = nullptr)
    {
        const auto refuse = [diagnostic](std::string_view reason) {
            if (diagnostic) *diagnostic = reason;
            return false;
        };
        auto* die = find_player_script(die_path, die_full_name);
        auto* direct = find_player_script(direct_damage_path, direct_damage_full_name);
        if (!die || die->GetNumParms() != 3 || !direct || direct->GetNumParms() != 4 ||
            die->GetOuterPrivate() != direct->GetOuterPrivate() ||
            !damage_argument<Unreal::FDoubleProperty>(direct, STR("Damage"), false) ||
            !damage_argument<Unreal::FBoolProperty>(direct, STR("ForceScopeCancel"), false))
            return refuse("guest_health_guard_stock_script");
        const auto damage = find_friendly_fire();
        if (!damage.damage || damage.damage->GetOuterPrivate() != die->GetOuterPrivate())
            return refuse("guest_health_guard_stock_damage");
        if (observed_pawn)
        {
            if (!live_object(observed_pawn) || observed_pawn->GetClassPrivate() != die->GetOuterPrivate())
                return refuse("guest_health_guard_stock_pawn");
            scope.pawn.address = address;
            scope.pawn.object = observed_pawn;
            scope.pawn.role = reflected_field<Unreal::FByteProperty>(observed_pawn, STR("Role"));
        }
        else scope.pawn = find_scoped_pawn(address, die);
        auto* pawn = scope.pawn.object.Get();
        if (!live_object(pawn)) return refuse("guest_health_guard_stock_pawn");
        if (!bind_controller(scope.owner, pawn, true)) return refuse("guest_health_guard_controller_binding");
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        auto* controller = scope.owner.controller.Get();
        auto* instance = object_value(world, STR("OwningGameInstance"));
        auto* driver = object_value(world, STR("NetDriver"));
        auto* connection = object_value(driver, STR("ServerConnection"));
        auto* controller_type = find<Unreal::UClass>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
        auto* instance_type = find<Unreal::UClass>(instance_path);
        auto* connection_type = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        if (!controller_type || controller->GetClassPrivate() != controller_type)
            return refuse("guest_health_guard_controller_class");
        if (!instance_type || !live_object(instance) || instance->GetClassPrivate() != instance_type)
            return refuse("guest_health_guard_instance_class");
        if (!connection_type || !live_object(connection) || !connection->IsA(connection_type))
            return refuse("guest_health_guard_connection_class");
        scope.world = world;
        scope.instance = instance;
        scope.driver = driver;
        scope.connection = connection;
        scope.damage = damage;
        scope.direct = direct;
        auto* radiation = find_player_script(radiation_damage_path, radiation_damage_full_name);
        if (radiation && radiation->GetOuterPrivate() == die->GetOuterPrivate() && radiation->GetNumParms() == 0 &&
            !radiation->GetReturnProperty()) scope.radiation = radiation;
        scope.die = die;
        auto* offhand = find_player_script(offhand_path, offhand_full_name);
        if (offhand && offhand->GetOuterPrivate() == die->GetOuterPrivate() && offhand->GetNumParms() == 1)
        {
            auto* equip = damage_argument<Unreal::FBoolProperty>(offhand, STR("Equip"), false);
            if (equip && !equip->HasAnyPropertyFlags(Unreal::CPF_ReferenceParm))
            {
                scope.offhand = offhand;
                scope.offhand_equip = equip;
            }
        }
        scope.generation = scope.ordinary ? ordinary_damage_generation.load(std::memory_order_acquire)
                                          : bridge_generation.load(std::memory_order_acquire);
        if (const auto failure = client_damage_unavailable(scope); !failure.empty()) return refuse(failure);
        return true;
    }

    struct ClientDamageRequest
    {
        std::uintptr_t address{};
        std::string session, epoch;
    };

    [[nodiscard]] bool client_damage_token(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of('0') != std::string_view::npos &&
            std::ranges::all_of(value, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    [[nodiscard]] ClientDamageRequest client_damage_request(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !client_damage_hooks_ready.load(std::memory_order_acquire) || !ready() ||
            lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_string(2) || !lua.is_string(3)) return {};
        auto address = lua.get_integer();
        std::string session{lua.get_string()};
        std::string epoch{lua.get_string()};
        if (address <= 0 || !client_damage_token(session) || !client_damage_token(epoch)) return {};
        return {static_cast<std::uintptr_t>(address), std::move(session), std::move(epoch)};
    }

    [[nodiscard]] bool current_client_damage(const ClientDamageRequest& request)
    {
        const auto& scope = client_damage_scope;
        return request.address && !scope.ordinary && scope.pawn.address == request.address && scope.session == request.session &&
            scope.epoch == request.epoch && qualified_client_damage(scope);
    }

    int lua_set_client_damage(const Lua& lua)
    {
        auto request = client_damage_request(lua);
        bool active = current_client_damage(request);
        if (!active && request.address)
        {
            ClientDamageScope next;
            next.session = std::move(request.session);
            next.epoch = std::move(request.epoch);
            if ((active = bind_client_damage(next, request.address))) client_damage_scope = std::move(next);
        }
        lua.set_bool(active);
        lua.set_string(active ? "stock_client_damage_guarded" : "stock_client_damage_scope_unavailable");
        return 2;
    }

    int lua_read_client_damage(const Lua& lua)
    {
        const bool active = current_client_damage(client_damage_request(lua));
        const auto& scope = client_damage_scope;
        lua.set_bool(active);
        lua.set_integer(active ? scope.deal_blocked : 0);
        lua.set_integer(active ? scope.direct_blocked : 0);
        lua.set_integer(active ? scope.die_blocked : 0);
        lua.set_integer(active ? scope.output_faults : 0);
        return 5;
    }

    int lua_clear_client_damage(const Lua& lua)
    {
        const bool cleared = Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 0;
        if (cleared && !client_damage_scope.ordinary) client_damage_scope = {};
        lua.set_bool(cleared);
        return 1;
    }

    [[nodiscard]] bool active_guest_save_slot(Unreal::UObject* instance)
    {
        auto* slot = reflected_field<Unreal::FStrProperty>(instance, STR("CurrentSaveSlot"));
        constexpr RC::StringViewType prefix{STR("SFCoopGuest_")};
        constexpr auto size = prefix.size() + 32;
        if (!slot) return false;
        const auto& value = slot->GetPropertyValueInContainer(instance);
        if (value.Len() != static_cast<int>(size)) return false;
        const RC::StringViewType name{*value, size};
        const auto id = name.substr(prefix.size());
        return name.starts_with(prefix) && id.find_first_not_of('0') != RC::StringViewType::npos &&
            std::ranges::all_of(id, [](Unreal::TCHAR letter) {
                return (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'f');
            });
    }

    void intercept_replica_offhand(Iteration& iteration, Unreal::UObject* replica,
                                   void* parameters, Unreal::FFrame* frame)
    {
        const auto& scope = client_damage_scope;
        if (iteration.OriginalFunctionCallPrevented() || (frame && frame->Object() != replica)) return;
        const auto* arguments = frame ? frame->Locals() : parameters;
        if (!arguments || scope.offhand_equip->GetPropertyValueInContainer(arguments) ||
            !live_object(replica) || replica->GetClassPrivate() != scope.offhand->GetOuterPrivate() ||
            !live_client_actor(replica, scope.world.Get(), simulated_role) || !qualified_client_damage(scope)) return;
        auto* instance = scope.instance.Get();
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        SaveOwnership ownership;
        if (!bind_save(ownership, scope.pawn.object.Get(), world) ||
            !active_guest_save_slot(instance) || ownership.instance.Get() != instance) return;
        auto* save = ownership.save.Get();
        auto* offhanding = reflected_field<Unreal::FBoolProperty>(save, STR("PlayerOffhandingFlashlight"));
        if (!save->GetOuterPrivate() || save->GetOuterPrivate()->GetPathName() != STR("/Engine/Transient") ||
            read_object(ownership.instance_slot, instance) != save ||
            read_object(ownership.pawn_save, replica) != save || !offhanding ||
            !offhanding->GetPropertyValueInContainer(save)) return;

        // Stock passive updates notify every Player_FP, including simulated replicas.
        // A replica with no held item must not clear the autonomous player's shared save flag.
        iteration.PreventOriginalFunctionCall();
    }

    // Host damage and downing still run on the enrolled authority pawn. Client
    // Blueprints can call these same wrappers locally before replication arrives.
    bool intercept_client_damage(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee,
                                 void* parameters, Unreal::FFrame* frame)
    {
        auto& scope = client_damage_scope;
        if (!scope.accepts(callee) || iteration.OriginalFunctionCallPrevented() ||
            !qualified_client_damage(scope)) return false;
        // The guest also has simulated copies of the other players. A locally
        // evaluated anomaly cannot damage or kill those pawns on this peer.
        if (scope.pawn.object.Get() != context &&
            (!live_client_actor(context, scope.world.Get(), simulated_role) ||
             context->GetClassPrivate() != scope.die->GetOuterPrivate())) return false;
        if (frame && frame->Object() != context) return false;

        if (scope.ordinary && callee == scope.direct && scope.pawn.object.Get() == context)
        {
            const auto* args = frame ? frame->Locals() : parameters;
            const auto* instigator = reflected_field<Unreal::FObjectProperty>(callee, STR("Instagator"));
            auto* caller = frame ? frame->PreviousFrame() : nullptr;
            if (caller && silverfish::native_transport::resident_consumable_damage(context, caller->Object()))
                return false;
            if (args && instigator && instigator->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                silverfish::native_transport::resident_consumable_damage(context,
                    instigator->GetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args))))
                return false;
        }

        DamageOutputs outputs;
        if (callee == scope.damage.damage && (parameters || frame))
            outputs = damage_outputs(scope.damage, parameters, frame);
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return false;
        if (scope.ordinary && callee == scope.direct && scope.pawn.object.Get() == context)
            silverfish::native_guest_sickness::note_local_sickness_damage(context, callee, frame);
        if (callee == scope.damage.damage)
        {
            ++scope.deal_blocked;
            if (outputs.total && outputs.lethal && outputs.total != outputs.lethal &&
                reinterpret_cast<std::uintptr_t>(outputs.total) % alignof(double) == 0)
            {
                scope.damage.total_damage->SetPropertyValue(outputs.total, 0.0);
                scope.damage.lethal->SetPropertyValue(outputs.lethal, false);
            }
            else
            {
                // Leave unknown addresses alone and still fence the duplicate local mutation.
                ++scope.output_faults;
            }
        }
        else if (callee == scope.direct) ++scope.direct_blocked;
        else if (callee == scope.die) ++scope.die_blocked;
        return true;
    }

    void intercept_friendly_fire(Iteration& iteration, Unreal::UObject* context, void* parameters, Unreal::FFrame* frame,
                                 bool resident)
    {
        const auto generation = bridge_generation.load(std::memory_order_acquire);
        if (!context || iteration.OriginalFunctionCallPrevented()) return;
        auto* world = static_cast<Unreal::UWorld*>(resident_death_scope.world.Get());
        if (resident)
        {
            if (resident_death_scope.allow_friendly_fire || !resident_target(world, context)) return;
        }
        else if (!ready() || death_scope.allow_friendly_fire || !death_scope.local.address || death_scope.generation != generation ||
            Clock::now() >= death_scope.expires || !includes_pawn(death_scope, context)) return;

        if (frame)
        {
            parameters = frame->Object() == context ? frame->Locals() : nullptr;
        }
        if (!parameters)
        {
            warn_missing_damage_frame();
            return;
        }

        const auto& schema = resident ? resident_death_scope.friendly_fire : death_scope.friendly_fire;
        auto* attacker = schema.instigator->GetObjectPropertyValue(schema.instigator->ContainerPtrToValuePtr<void>(parameters));
        if (attacker == context) return;
        if (resident ? !resident_target(world, attacker) : !includes_pawn(death_scope, attacker) || !qualified_roster(death_scope))
            return;

        const auto outputs = damage_outputs(schema, parameters, frame);
        if (!outputs.total || !outputs.lethal || outputs.total == outputs.lethal ||
            reinterpret_cast<std::uintptr_t>(outputs.total) % alignof(double) != 0)
        {
            warn_missing_damage_frame();
            return;
        }
        iteration.PreventOriginalFunctionCall();
        if (iteration.OriginalFunctionCallPrevented())
        {
            schema.total_damage->SetPropertyValue(outputs.total, 0.0);
            schema.lethal->SetPropertyValue(outputs.lethal, false);
            if (friendly_fire_generation != generation)
            {
                friendly_fire_generation = generation;
                friendly_fire_count = 0;
            }
            ++friendly_fire_count;
        }
    }

    bool projectile_prop_damage_call(Unreal::UFunction* callee)
    {
        static const Unreal::FName deal_damage{STR("DealDamage")};
        return callee && resident_death_scope.world.Get() && callee->GetFName() == deal_damage;
    }

    void attribute_projectile_prop_damage(Unreal::UObject* context, Unreal::UFunction* callee,
                                         void* parameters, Unreal::FFrame* frame)
    {
        if (frame) parameters = frame->Object() == context ? frame->Locals() : nullptr;
        if (!parameters || !live_object(context) || callee->GetReturnProperty() ||
            callee->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net | Unreal::FUNC_Static)) return;
        auto* instigator = damage_argument<Unreal::FObjectProperty>(callee, STR("Instigator"), false);
        if (!instigator || instigator->HasAnyPropertyFlags(Unreal::CPF_ReferenceParm) ||
            instigator->GetOffset_Internal() < 0 ||
            instigator->GetOffset_Internal() + instigator->GetSize() > callee->GetParmsSize()) return;
        auto* world = static_cast<Unreal::UWorld*>(resident_death_scope.world.Get());
        auto* argument = instigator->ContainerPtrToValuePtr<void>(parameters);
        auto* shooter = silverfish::native_anomaly_fields::projectile_prop_shooter(world,
            instigator->GetObjectPropertyValue(argument));
        if (!shooter || !shooter->IsA(instigator->GetPropertyClass().Get()) || !resident_visit_current(world)) return;
        auto* receiver = Unreal::Cast<Unreal::AActor>(context);
        if (receiver && silverfish::native_zone::visible_actor_level(receiver, world))
            instigator->SetObjectPropertyValue(argument, shooter);
    }

    void intercept_call(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee,
                        void* parameters, Unreal::FFrame* frame = nullptr)
    {
        if (callee && callee == client_damage_scope.offhand)
        {
            intercept_replica_offhand(iteration, context, parameters, frame);
            return;
        }
        if (intercept_client_damage(iteration, context, callee, parameters, frame)) return;
        if (!iteration.OriginalFunctionCallPrevented() && projectile_prop_damage_call(callee))
            attribute_projectile_prop_damage(context, callee, parameters, frame);
        if (callee && callee == resident_death_scope.friendly_fire.damage)
        {
            intercept_friendly_fire(iteration, context, parameters, frame, true);
        }
        else if (callee && callee == death_scope.friendly_fire.damage)
        {
            intercept_friendly_fire(iteration, context, parameters, frame, false);
        }
        else
        {
            intercept_death(iteration, context, callee);
        }
    }

    void intercept_script(Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw())
        {
            return;
        }
        auto* callee = frame.Node();
        if (context && callee && (callee == probe.die || callee == death_scope.die || callee == resident_death_scope.die ||
                                  callee == client_damage_scope.offhand ||
                                  callee == death_scope.friendly_fire.damage ||
                                  callee == resident_death_scope.friendly_fire.damage || client_damage_scope.accepts(callee) ||
                                  projectile_prop_damage_call(callee)))
        {
            // ProcessLocalScriptFunction receives the prepared callee frame on
            // UE 5.4. The caller has already consumed the argument expressions.
            intercept_call(iteration, context, callee, nullptr, &frame);
        }
    }

    class SilverfishNativeMod final : public RC::CppUserModBase
    {
    public:
        SilverfishNativeMod()
        {
            ModName = mod_name;
            ModVersion = STR("0.1.0");
            ModDescription = STR("Scoped UE4SS pre-call canary for the staged Silverfish co-op lab.");
            ModAuthors = STR("Silverfish Co-op");
        }

        ~SilverfishNativeMod() override
        {
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
            silverfish::fixture::blueprint_dispatch_timing::uninstall();
#endif
            silverfish::native_title_startup::uninstall_hooks();
            silverfish::session_observation::reset_phase();
            silverfish::local_bridge::stop();
            silverfish::native_save_scope::uninstall_hooks();
            silverfish::local_bridge::uninstall_native_dispatch();
            if (jump_shake) Unreal::UObjectGlobals::UnregisterHook(jump_shake, jump_shake_hook);
            silverfish::native_guest_item::shutdown();
            silverfish::native_zone::uninstall_hooks();
            silverfish::native_transport::uninstall_hooks();
            silverfish::stock_reputation::uninstall_hooks();
            silverfish::native_stock_rest::uninstall_hooks();
            silverfish::native_session_exit_input::uninstall_hooks();
            silverfish::native_listener_bind::uninstall_hooks();
            silverfish::native_datasilo_door::uninstall_hooks();
            silverfish::native_datasilo_lift::uninstall_hooks();
            silverfish::native_mindcore_carry::uninstall_hooks();
            silverfish::native_guest_npc::uninstall_hooks();
            silverfish::native_guest_reload_input::uninstall_hooks();
            silverfish::native_inventory_view::uninstall_hooks();
            silverfish::inventory_wipe::uninstall_screen_hooks();
            silverfish::native_guest_stack_drop::uninstall_hooks();
            silverfish::native_guest_drop_projection::uninstall_hooks();
            silverfish::native_bag_projection::uninstall_hooks();
            silverfish::native_stock_guest_prop_carry::uninstall_hooks();
            silverfish::native_interaction_input::uninstall_hooks();
            silverfish::native_authored_pickup::uninstall_hooks();
            silverfish::native_broker_menu::uninstall_hooks();
            silverfish::native_broker_input::uninstall_hooks();
            silverfish::campaign_npc::uninstall_hooks();
            silverfish::native_flood_jammer::uninstall_hooks();
            silverfish::native_lenny_quest::uninstall_hooks();
            silverfish::native_guest_clock::uninstall_hooks();
            silverfish::native_guest_lightning::uninstall_hooks();
            silverfish::native_resident_party_view::uninstall_hooks();
            silverfish::native_guest_primary_input::uninstall_hooks();
            silverfish::native_guest_reload_view::uninstall_hooks();
            silverfish::native_host_dig::uninstall_hooks();
            silverfish::native_guest_sickness::uninstall_hooks();
            silverfish::native_guest_melee::uninstall_hooks();
            silverfish::native_guest_consumable::uninstall_hooks();
            silverfish::native_loot_crate_input::uninstall_hooks();
            silverfish::native_enemy_loot::uninstall_hooks();
            silverfish::native_guest_movement::uninstall_hooks();
            silverfish::stock_enemy_drops::uninstall_hooks();
            silverfish::native_shop_view::uninstall_hooks();
            silverfish::native_nothing_return::uninstall_hooks();
            silverfish::native_kill_volume::uninstall_hooks();
            silverfish::native_anomaly_fields::uninstall_hooks();
            silverfish::shared_loot::uninstall_hooks();
            silverfish::native_black_stone::uninstall_hooks();
            invalidate_bridge();
            hooks_ready.store(false, std::memory_order_release);
            scope_hooks_ready.store(false, std::memory_order_release);
            client_damage_hooks_ready.store(false, std::memory_order_release);
            for (const auto id : hooks)
            {
                if (id != Hook::ERROR_ID)
                {
                    Hook::UnregisterCallback(id);
                }
            }
        }

        auto on_unreal_init() -> void override
        {
            // The resident bootstrap publishes its settings while UE4SS loads
            // the native mods. Read them after all startup constructors ran.
            enabled = environment_equals("SILVERFISH_COOP_NATIVE_DEATH", "cpp");
            scoped_events = enabled && environment_equals("SILVERFISH_COOP_NATIVE_EVENTS", "1");
            client_damage = enabled && environment_equals("SILVERFISH_COOP_NATIVE_ZONE", "1");
#ifdef SILVERFISH_PRIVATE_BLUEPRINT_TIMING
            if (environment_equals("SILVERFISH_COOP_HEADLESS", "1") &&
                environment_equals("SILVERFISH_COOP_TITLE_FIXTURES", "1") &&
                environment_equals("SILVERFISH_COOP_NATIVE_CROSSROADS_TRANSPORT_PROOF", "1"))
                (void)silverfish::fixture::blueprint_dispatch_timing::install_heads();
#endif
            silverfish::native_zone::install_hooks();
            silverfish::native_transport::install_hooks();
            silverfish::native_stock_rest::install_hooks();
            silverfish::stock_reputation::install_hooks();
            silverfish::native_session_exit_input::install_hooks();
            silverfish::native_listener_bind::install_hooks();
            silverfish::native_mindcore_carry::install_hooks();
            silverfish::native_datasilo_lift::install_hooks();
            silverfish::native_datasilo_door::install_hooks();
            silverfish::native_guest_npc::install_hooks();
            silverfish::native_guest_reload_input::install_hooks();
            silverfish::native_inventory_view::install_hooks();
            silverfish::inventory_wipe::install_screen_hooks();
            silverfish::native_bag_projection::install_hooks();
            silverfish::native_interaction_input::install_hooks();
            silverfish::native_guest_drop_projection::install_hooks();
            silverfish::native_authored_pickup::install_hooks();
            silverfish::native_broker_menu::install_hooks();
            silverfish::native_broker_input::install_hooks();
            silverfish::campaign_npc::install_hooks();
            silverfish::native_flood_jammer::install_hooks();
            silverfish::native_lenny_quest::install_hooks();
            silverfish::native_guest_clock::install_hooks();
            silverfish::native_guest_lightning::install_hooks();
            silverfish::local_bridge::install_native_dispatch();
            silverfish::native_guest_primary_input::install_hooks();
            silverfish::native_guest_reload_view::install_hooks();
            silverfish::native_host_dig::install_hooks();
            silverfish::native_guest_sickness::install_hooks();
            silverfish::native_guest_consumable::install_hooks();
            silverfish::native_loot_crate_input::install_hooks();
            silverfish::native_enemy_loot::install_hooks();
            silverfish::native_guest_movement::install_hooks();
            silverfish::stock_enemy_drops::install_hooks();
            silverfish::native_shop_view::install_hooks();
            silverfish::native_nothing_return::install_hooks();
            silverfish::native_kill_volume::install_hooks();
            silverfish::native_anomaly_fields::install_hooks();
            silverfish::shared_loot::install_hooks();
            silverfish::native_black_stone::install_hooks();
            silverfish::local_bridge::initialize();
            silverfish::native_title_startup::install_hooks();
            if (!enabled)
            {
                return;
            }
            if (scoped_events || client_damage)
            {
                // This engine export is bound during loader startup, before the runtime hash self-test can finish.
                jump_shake = Unreal::UObjectGlobals::StaticFindObject<Unreal::UFunction*>(
                    nullptr, nullptr, STR("/Script/Engine.PlayerController:ClientStartCameraShake"));
                if (jump_shake)
                    jump_shake_hook = Unreal::UObjectGlobals::RegisterHook(
                        jump_shake, filter_jump_camera_shake, {}, nullptr);
            }

            hooks[0] = Hook::RegisterProcessEventPreCallback(
                [](Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* callee, void* parameters) {
                    if (Unreal::IsInGameThreadRaw())
                    {
                        if (callee && (callee == death_scope.fall_mode || callee == death_scope.fall_landed ||
                                       callee == resident_death_scope.fall_mode || callee == resident_death_scope.fall_landed))
                        {
                            observe_fall_event(iteration, context, callee, parameters);
                        }
                        intercept_call(iteration, context, callee, parameters);
                    }
                },
                {false, false, mod_name, STR("Die reflected call")});
            hooks[1] = Hook::RegisterProcessInternalPreCallback(
                intercept_script, {false, false, mod_name, STR("Die Blueprint dispatch")});
            hooks[2] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
                intercept_script, {false, false, mod_name, STR("Die Blueprint call")});

            // Direct Blueprint calls require the local-script entry on UE 5.4.
            const bool installed = hooks[2] != Hook::ERROR_ID;
            hooks_ready.store(installed, std::memory_order_release);
            RC::Output::send<RC::LogLevel::Verbose>(
                STR("[SilverfishCoopNative] Death lab hooks: event={}, internal={}, local-script={}\n"),
                hooks[0], hooks[1], hooks[2]);
            if ((scoped_events || client_damage) && installed)
            {
                hooks[3] = Hook::RegisterLoadMapPreCallback(
                    [](Hook::TCallbackIterationData<bool>&, Unreal::UEngine*, Unreal::FWorldContext&,
                       Unreal::FURL, Unreal::UPendingNetGame*, Unreal::FString&) {
                        if (Unreal::IsInGameThreadRaw())
                        {
                            silverfish::native_guest_health::retire_ordinary();
                            silverfish::native_death::retire_resident_host();
                            death_scope = {};
                            client_damage_scope = {};
                        }
                    },
                    {false, true, mod_name, STR("Clear death scope before travel")});
                scope_hooks_ready.store(scoped_events && hooks[3] != Hook::ERROR_ID, std::memory_order_release);
                client_damage_hooks_ready.store(client_damage && hooks[0] != Hook::ERROR_ID && hooks[3] != Hook::ERROR_ID,
                    std::memory_order_release);
                if (scoped_events)
                    hooks[4] = Hook::RegisterEngineTickPreCallback(
                        [](Iteration&, Unreal::UEngine*, float, bool) { sample_authoritative_falls(); },
                        {false, false, mod_name, STR("Track authoritative guest falls before stock landing")});
            }
        }

        auto on_lua_start(RC::StringViewType name, Lua& lua, Lua&, Lua&, Lua*) -> void override
        {
            if (name != lua_mod_name)
            {
                return;
            }
            silverfish::native_death::retire_resident_host();
            ordinary_damage_generation.fetch_add(1, std::memory_order_acq_rel);
            silverfish::native_zone::register_lua(lua);
            silverfish::native_transport::register_lua(lua);
            silverfish::native_guest_item::register_lua(lua);
            silverfish::native_guest_armor::register_lua(lua);
            silverfish::native_listener_bind::register_lua(lua);
            silverfish::native_host_travel::register_lua(lua);
            silverfish::native_guest_melee::register_lua(lua);
            silverfish::native_host_landmine::register_lua(lua);
            silverfish::native_host_dig::register_lua(lua);
            silverfish::host_invitation_clipboard::register_lua(lua);
            silverfish::native_stock_rest::register_lua(lua);
            silverfish::native_session_exit_input::register_lua(lua);
            silverfish::shared_loot::register_lua(lua);
            silverfish::loot_catalog::register_lua(lua);
            silverfish::loot_escrow::register_lua(lua);
            silverfish::inventory_census::register_lua(lua);
            silverfish::inventory_wipe::register_lua(lua);
            silverfish::native_guest_stack_drop::register_lua(lua);
            silverfish::native_guest_drop_projection::register_lua(lua);
            silverfish::finite_shop::register_lua(lua);
            silverfish::native_guest_npc::register_lua(lua);
            silverfish::native_guest_reload_input::register_lua(lua);
            silverfish::native_inventory_view::register_lua(lua);
            silverfish::native_bag_projection::register_lua(lua);
            silverfish::native_interaction_input::register_lua(lua);
            silverfish::local_bridge::register_lua(lua);
            silverfish::session_observation::register_phase_lua(lua);
            silverfish::native_title_entry::register_lua(lua);
            silverfish::native_save_scope::register_lua(lua);
            silverfish::native_host_weather::register_lua(lua);
            silverfish::native_authored_pickup::register_lua(lua);
            silverfish::native_mindcore::register_lua(lua);
            silverfish::native_mindcore_carry::register_lua(lua);
            silverfish::native_datasilo_lift::register_lua(lua);
            silverfish::native_datasilo_door::register_lua(lua);
            silverfish::native_broker_menu::register_lua(lua);
            silverfish::native_broker_input::register_lua(lua);
            silverfish::campaign_npc::register_lua(lua);
            silverfish::native_flood_jammer::register_lua(lua);
            silverfish::native_lenny_quest::register_lua(lua);
            silverfish::native_guest_clock::register_lua(lua);
            silverfish::native_guest_lightning::register_lua(lua);
            silverfish::native_guest_health::register_lua(lua);
            silverfish::native_guest_primary_input::register_lua(lua);
            silverfish::native_guest_consumable::register_lua(lua);
            silverfish::native_guest_regen::register_lua(lua);
            silverfish::native_guest_sickness::register_lua(lua);
            silverfish::native_loot_crate_input::register_lua(lua);
            silverfish::native_enemy_loot::register_lua(lua);
            silverfish::stock_enemy_drops::register_lua(lua);
            silverfish::native_fresh_clock::register_lua(lua);
            silverfish::native_quest_rewards::register_lua(lua);
            silverfish::borough_barter::register_lua(lua);
            silverfish::native_shop_view::register_lua(lua);
            silverfish::native_nothing_return::register_lua(lua);
            silverfish::native_kill_volume::register_lua(lua);
            silverfish::native_anomaly_fields::register_lua(lua);
            silverfish::native_black_stone::register_lua(lua);
            if (!enabled)
            {
                return;
            }

            invalidate_bridge();
            lua.register_function("SilverfishNativeDeathReady", lua_ready);
            lua.register_function("SilverfishArmNativeDeath", lua_arm);
            lua.register_function("SilverfishDisarmNativeDeath", lua_disarm);
            lua.register_function("SilverfishTakeNativeDeathHit", lua_take_hit);
            if (client_damage)
            {
                lua.register_function("SilverfishSetNativeClientDamageScope", lua_set_client_damage);
                lua.register_function("SilverfishReadNativeClientDamageScope", lua_read_client_damage);
                lua.register_function("SilverfishClearNativeClientDamageScope", lua_clear_client_damage);
            }
            if (scoped_events)
            {
                lua.register_function("SilverfishSetNativeDeathScope", lua_set_scope);
                lua.register_function("SilverfishSetNativeDeathRoster", lua_set_roster);
                lua.register_function("SilverfishSetNativeDeathRosterRule", lua_set_roster_rule);
                lua.register_function("SilverfishClearNativeDeathScope", lua_clear_scope);
                lua.register_function("SilverfishHasScopedNativeDeathHit", lua_has_scoped_hit);
                lua.register_function("SilverfishTakeScopedNativeDeathHit", lua_take_scoped_hit);
                lua.register_function("SilverfishFriendlyFireBlockedCount", lua_friendly_fire_count);
                lua.register_function("SilverfishReadNativeFallStatus", lua_read_fall_status);
            }
            silverfish::register_native_pickup_lua(lua);
            silverfish::register_native_item_roundtrip_lua(lua);
            silverfish::register_native_save_copy_lua(lua);
            bridge_generation.fetch_add(1, std::memory_order_release);
        }

        auto on_lua_stop(RC::StringViewType name, Lua&, Lua&, Lua&, Lua*) -> void override
        {
            if (name == lua_mod_name)
            {
                silverfish::session_observation::reset_phase();
                silverfish::local_bridge::release_script_driver();
                silverfish::native_save_scope::clear();
                silverfish::native_zone::clear_scope();
                silverfish::native_transport::clear_scope();
                silverfish::native_stock_rest::clear_scope();
                silverfish::native_guest_npc::clear_scope();
                silverfish::native_inventory_view::clear_scope();
                silverfish::native_bag_projection::clear_scope();
                silverfish::native_guest_drop_projection::clear_scope();
                silverfish::native_interaction_input::clear_scope();
                silverfish::native_authored_pickup::clear_scope();
                silverfish::native_broker_menu::clear_scope();
                silverfish::native_broker_input::clear_scope();
                silverfish::campaign_npc::clear_scope();
                silverfish::native_guest_clock::clear_scope();
                silverfish::native_guest_primary_input::clear_scope();
                silverfish::native_host_dig::clear_scope();
                silverfish::native_guest_sickness::clear_scope();
                silverfish::native_loot_crate_input::clear_scope();
                silverfish::native_enemy_loot::clear_scope();
                silverfish::native_shop_view::clear_scope();
                silverfish::native_nothing_return::clear_scope();
                silverfish::native_black_stone::clear_scope();
                invalidate_bridge();
            }
        }

    private:
        static void invalidate_bridge()
        {
            if ((bridge_generation.load(std::memory_order_relaxed) & 1) != 0)
            {
                bridge_generation.fetch_add(1, std::memory_order_release);
            }
        }

        bool enabled{};
        bool scoped_events{};
        bool client_damage{};
        std::array<Hook::GlobalCallbackId, 5> hooks{};
        Unreal::UFunction* jump_shake{};
        std::pair<int, int> jump_shake_hook{};
    };
}

std::optional<std::uint64_t> silverfish::native_death::observe_resident_host(const ResidentHost& host,
    std::span<const ResidentGuest> guests)
{
    if (!Unreal::IsInGameThreadRaw()) return {};
    auto& scope = resident_death_scope;
    if (!resident_death_available() || !Unreal::UnrealInitializer::ShouldUseHashTables() || !host.world || !host.driver ||
        guests.size() > max_guests || host.save_scope.size() != 32 ||
        host.save_scope.find_first_not_of("0123456789abcdef") != std::string_view::npos ||
        silverfish::native_save_scope::selected_id() != host.save_scope)
    {
        retire_resident_host();
        return {};
    }

    for (std::size_t index = 0; index < guests.size(); ++index)
    {
        const auto& guest = guests[index];
        if (!guest.connection || !guest.controller || !guest.pawn || !guest.detached || guest.pawn == host.pawn ||
            guest.controller == host.controller || guest.detached == host.canonical || guest.character == "host" ||
            std::ranges::any_of(guests.first(index), [&](const ResidentGuest& earlier) {
                return earlier.connection == guest.connection || earlier.controller == guest.controller ||
                    earlier.pawn == guest.pawn || earlier.detached == guest.detached || earlier.character == guest.character;
            }))
        {
            retire_resident_host();
            return {};
        }
    }

    if (scope.world.Get() != host.world || scope.listener.driver.Get() != host.driver ||
        scope.host.controller.controller.Get() != host.controller || scope.host.pawn.object.Get() != host.pawn ||
        scope.listener.stock_save.Get() != host.canonical || scope.save_scope != host.save_scope)
    {
        retire_resident_host();
        if (next_resident_visit == resident_serial_limit) return {};
        ResidentDeathScope next;
        next.die = find_player_script(die_path, die_full_name);
        next.friendly_fire = find_friendly_fire();
        auto member = bind_resident_member(host.world, next.die, host.pawn, host.controller, nullptr, host.canonical, "host");
        if (!member) return {};
        next.host = std::move(*member);
        next.world = host.world;
        if (!bind_listener(next.listener, next.host.ownership, host.world) || next.listener.driver.Get() != host.driver ||
            next.listener.stock_save.Get() != host.canonical || !resident_host_current(next, host.world)) return {};
        next.save_scope = host.save_scope;
        next.visit = ++next_resident_visit;
        scope = std::move(next);
    }
    else if (!resident_host_current(scope, host.world))
    {
        retire_resident_host();
        return {};
    }

    // A connecting client can exist in the driver array before its detached owner is ready.
    // Keep current enrolled pawns armed while membership changes around them.
    for (auto& member : scope.guests)
    {
        if (!member.name.empty() && (!resident_guest_current(scope, member, host.world) ||
            std::ranges::none_of(guests, [&](const ResidentGuest& guest) { return same_resident_guest(member, guest); })))
        {
            restore_melee_capsule(member);
            member = {};
        }
    }
    for (const auto& guest : guests)
    {
        if (std::ranges::any_of(scope.guests, [&](const ResidentMember& member) { return same_resident_guest(member, guest); }))
            continue;
        auto member = bind_resident_member(host.world, scope.die, guest.pawn, guest.controller, guest.connection,
            guest.detached, guest.character);
        if (!member || !resident_guest_current(scope, *member, host.world)) continue;
        member->fall = bind_fall(guest.pawn, guest.detached);
        if (member->fall.landed)
        {
            scope.fall_mode = member->fall.mode_changed;
            scope.fall_landed = member->fall.landed;
        }
        auto entry = std::ranges::find_if(scope.guests, [](const ResidentMember& row) { return row.name.empty(); });
        if (entry != scope.guests.end()) *entry = std::move(*member);
    }
    scope.intercept_fatal = host.intercept_fatal;
    scope.allow_friendly_fire = host.friendly_fire && scope.friendly_fire.damage;
    scope.expires = Clock::now() + scope_timeout;
    sync_melee_capsules(scope, scope.allow_friendly_fire);
    return scope.visit;
}

bool silverfish::native_death::set_resident_friendly_fire(Unreal::UWorld* world, std::string_view save_scope, bool allowed)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_visit_current(world) || !resident_death_scope.friendly_fire.damage ||
        resident_death_scope.save_scope != save_scope) return false;
    resident_death_scope.allow_friendly_fire = allowed;
    sync_melee_capsules(resident_death_scope, allowed);
    return true;
}

void silverfish::native_death::retire_resident_host()
{
    if (!Unreal::IsInGameThreadRaw()) return;
    sync_melee_capsules(resident_death_scope, false);
    resident_death_scope = {};
}

std::optional<silverfish::native_death::ResidentHurtTarget> silverfish::native_death::resident_hurt_target(
    Unreal::UWorld* world, Unreal::UObject* pawn)
{
    if (!Unreal::IsInGameThreadRaw() || !pawn || pawn == resident_death_scope.host.pawn.object.Get()) return {};
    const auto* member = resident_target(world, pawn);
    if (!member) return {};
    return ResidentHurtTarget{member->ownership.save.Get(), resident_death_scope.visit, member->name};
}

std::optional<silverfish::native_death::ResidentHit> silverfish::native_death::pending_resident_hit(Unreal::UWorld* world)
{
    const auto* member = Unreal::IsInGameThreadRaw() ? next_resident_pending(world) : nullptr;
    if (!member) return {};
    return ResidentHit{resident_death_scope.visit, member->sequence, resident_death_scope.save_scope,
        member->name, member->character};
}

bool silverfish::native_death::publish_resident_hit(Unreal::UWorld* world, std::uint64_t visit, std::uint64_t sequence)
{
    if (!Unreal::IsInGameThreadRaw() || visit != resident_death_scope.visit) return false;
    auto* member = next_resident_pending(world);
    if (!member || member->sequence != sequence) return false;
    member->delivery = FatalDelivery::published;
    return true;
}

bool silverfish::native_death::resident_hit_matches(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
    std::uint64_t visit, std::uint64_t sequence)
{
    if (!Unreal::IsInGameThreadRaw() || !sequence || visit != resident_death_scope.visit) return false;
    const auto* member = resident_target(world, pawn);
    return member && member->delivery != FatalDelivery::standing && member->sequence == sequence &&
        member->ownership.save.Get() == save;
}

std::optional<std::uint64_t> silverfish::native_death::carry_resident_casualty(Unreal::UWorld* world,
    Unreal::UObject* pawn, Unreal::UObject* save, std::uint64_t visit, std::string_view character)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_death_scope.intercept_fatal ||
        visit != resident_death_scope.visit) return {};
    auto* member = resident_target(world, pawn);
    if (!member || member->character != character || member->ownership.save.Get() != save) return {};
    // Preserve a genuine pending or published fatal, including its original delivery.
    if (member->delivery != FatalDelivery::standing) return member->sequence;
    // An already rearmed pawn can only be downed again by a real fatal.
    if (member->sequence || next_resident_hit >= resident_serial_limit) return {};
    member->sequence = ++next_resident_hit;
    member->delivery = FatalDelivery::published;
    return member->sequence;
}

bool silverfish::native_death::restore_carried_resident_health(Unreal::UWorld* world, Unreal::UObject* pawn,
    Unreal::UObject* save, std::uint64_t visit, std::uint64_t sequence)
{
    if (!resident_hit_matches(world, pawn, save, visit, sequence)) return false;
    auto* health = reflected_field<Unreal::FDoubleProperty>(save, STR("PlayerHealth"));
    auto* maximum = reflected_field<Unreal::FDoubleProperty>(pawn, STR("MaxHealth"));
    if (!health || !maximum) return false;
    const double previous = health->GetPropertyValueInContainer(save);
    const double cap = maximum->GetPropertyValueInContainer(pawn);
    constexpr double downed_health = 1.;
    if (!std::isfinite(previous) || !std::isfinite(cap) || cap < downed_health) return false;
    if (previous == downed_health) return true;
    health->SetPropertyValueInContainer(save, downed_health);
    if (health->GetPropertyValueInContainer(save) == downed_health) return true;
    health->SetPropertyValueInContainer(save, previous);
    return false;
}

bool silverfish::native_death::resident_passive_fatal(Unreal::UWorld* world, Unreal::UObject* pawn,
    Unreal::UObject* save, bool commit)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_death_scope.intercept_fatal ||
        next_resident_hit >= resident_serial_limit) return false;
    auto* member = resident_target(world, pawn);
    if (!member || member->ownership.save.Get() != save || member->delivery != FatalDelivery::standing) return false;
    if (commit)
    {
        member->sequence = ++next_resident_hit;
        member->delivery = FatalDelivery::pending;
    }
    return true;
}

bool silverfish::native_death::rearm_resident(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
    std::uint64_t visit, std::uint64_t sequence)
{
    if (!Unreal::IsInGameThreadRaw() || !sequence || visit != resident_death_scope.visit) return false;
    auto* member = resident_target(world, pawn);
    if (!member || member->sequence != sequence || member->delivery == FatalDelivery::pending ||
        member->ownership.save.Get() != save) return false;
    const auto health = member->health->GetPropertyValueInContainer(save);
    if (!std::isfinite(health) || health <= 0.) return false;
    member->delivery = FatalDelivery::standing;
    return true;
}

std::optional<silverfish::native_guest_health::ClientSeat> silverfish::native_guest_health::client_damage_seat(
    std::string_view session, std::string_view epoch, bool ordinary)
{
    if (!Unreal::IsInGameThreadRaw() || client_damage_scope.ordinary != ordinary || client_damage_scope.session != session ||
        client_damage_scope.epoch != epoch || !qualified_client_damage(client_damage_scope)) return {};
    return ClientSeat{client_damage_scope.pawn.object.Get(), client_damage_scope.owner.controller.Get(),
        client_damage_scope.world.Get(), client_damage_scope.instance.Get()};
}

std::optional<silverfish::native_guest_health::OrdinaryDamage> silverfish::native_guest_health::arm_ordinary_damage(
    const ClientSeat& seat, Unreal::UObject* driver, Unreal::UObject* connection,
    std::string_view session, std::string_view epoch, std::string_view* diagnostic)
{
    const auto refuse = [diagnostic](std::string_view reason) -> std::optional<OrdinaryDamage> {
        if (diagnostic) *diagnostic = reason;
        return {};
    };
    if (!Unreal::IsInGameThreadRaw() || !client_damage_hooks_ready.load(std::memory_order_acquire))
        return refuse("guest_health_guard_hooks");
    if (!seat.pawn || !client_damage_token(session) || !client_damage_token(epoch))
        return refuse("guest_health_guard_identity");
    auto& scope = client_damage_scope;
    const auto matches = [&](const ClientDamageScope& candidate) {
        return candidate.ordinary && candidate.pawn.object.Get() == seat.pawn &&
            candidate.owner.controller.Get() == seat.controller && candidate.world.Get() == seat.world &&
            candidate.instance.Get() == seat.instance && candidate.driver.Get() == driver &&
            candidate.connection.Get() == connection && candidate.session == session && candidate.epoch == epoch;
    };
    if (!matches(scope) || !qualified_client_damage(scope))
    {
        ClientDamageScope next;
        next.ordinary = true;
        next.session = session;
        next.epoch = epoch;
        if (!bind_client_damage(next, reinterpret_cast<std::uintptr_t>(seat.pawn), seat.pawn, diagnostic))
            return {};
        if (!matches(next)) return refuse("guest_health_guard_exact_seat");
        scope = std::move(next);
    }
    auto* dead = reflected_field<Unreal::FBoolProperty>(seat.pawn, STR("Dead"));
    if (!dead) return refuse("guest_health_guard_dead_schema");
    return OrdinaryDamage{dead->GetPropertyValueInContainer(seat.pawn), scope.deal_blocked,
        scope.direct_blocked, scope.die_blocked, scope.output_faults};
}

void silverfish::native_guest_health::retire_ordinary_damage()
{
    if (!Unreal::IsInGameThreadRaw() || !client_damage_scope.ordinary) return;
    ordinary_damage_generation.fetch_add(1, std::memory_order_acq_rel);
    client_damage_scope = {};
}

bool silverfish::native_death::friendly_fire_pair(RC::Unreal::UObject* attacker, RC::Unreal::UObject* target)
{
    if (!Unreal::IsInGameThreadRaw() || !attacker || !target || attacker == target) return false;
    if (auto* world = static_cast<Unreal::UWorld*>(resident_death_scope.world.Get()); world)
        return resident_death_scope.allow_friendly_fire && resident_target(world, attacker) && resident_target(world, target);
    return ready() && death_scope.allow_friendly_fire && death_scope.generation == bridge_generation.load(std::memory_order_acquire) &&
        Clock::now() < death_scope.expires && includes_pawn(death_scope, attacker) &&
        includes_pawn(death_scope, target) && qualified_roster(death_scope);
}

extern "C" __declspec(dllexport) RC::CppUserModBase* start_mod()
{
    return new SilverfishNativeMod();
}

extern "C" __declspec(dllexport) void uninstall_mod(RC::CppUserModBase* mod)
{
    delete mod;
}
