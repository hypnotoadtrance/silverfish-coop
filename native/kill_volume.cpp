#include "kill_volume.hpp"

#include "guest_join.hpp"
#include "host_resume.hpp"
#include "native_death.hpp"
#include "resident_party_view.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <ranges>
#include <vector>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;

    constexpr auto owner = STR("SilverfishCoopNative");
    constexpr auto world_path = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P");
    constexpr auto volume_path = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.KillVolume_BP_C_0");
    constexpr auto volume_class = STR("/Game/Classes/Actors/KillVolume_BP.KillVolume_BP_C");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto box_class = STR("/Script/Engine.BoxComponent");
    constexpr auto capsule_class = STR("/Script/Engine.CapsuleComponent");
    constexpr auto overlap_name = STR("BndEvt__KillVolume_BP_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto overlap_path = STR("/Game/Classes/Actors/KillVolume_BP.KillVolume_BP_C:BndEvt__KillVolume_BP_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature");
    constexpr auto reload_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Load_GameState");
    constexpr auto intent_lease = std::chrono::seconds(5);

    struct Crossing
    {
        std::int64_t sequence{};
        Clock::time_point expires{}, retry{};
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr save;
        Unreal::FWeakObjectPtr volume;
    };

    struct Visit
    {
        Unreal::FWeakObjectPtr world;
        Unreal::FWeakObjectPtr driver;
        Unreal::FWeakObjectPtr volume;
        std::int64_t overlaps{};
        std::int64_t reloads{};
        bool resident_owned{};
        std::array<Crossing, 5> active;
    };

    std::array<Hook::GlobalCallbackId, 2> hooks{Hook::ERROR_ID, Hook::ERROR_ID};
    thread_local Visit visit;
    thread_local std::int64_t sequence{};
    bool authority_enabled{};

    bool env(const char* key)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), key) == 0 && size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return env("SILVERFISH_COOP_NATIVE_ZONE") && env("SILVERFISH_COOP_NATIVE_TRANSPORT") &&
               env("SILVERFISH_COOP_NATIVE_EXPANDED_ZONES");
    }

    bool installed() { return hooks[0] != Hook::ERROR_ID && hooks[1] != Hook::ERROR_ID; }

    template <typename T>
    T* find(const Unreal::TCHAR* path)
    {
        return Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* result = owner ? Unreal::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return result && result->GetArrayDim() == 1 ? result : nullptr;
    }

    Unreal::UObject* read_object(Unreal::FObjectProperty* property, const void* data)
    {
        return property && data ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(data)) : nullptr;
    }

    Unreal::UObject* object(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        return read_object(field<Unreal::FObjectProperty>(owner, name), owner);
    }

    Unreal::FObjectProperty* argument(Unreal::UFunction* function, const Unreal::TCHAR* name, std::size_t offset)
    {
        auto* value = field<Unreal::FObjectProperty>(function, name);
        return value && value->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
            !value->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm) &&
            value->GetOffset_Internal() == static_cast<int>(offset) &&
            offset + sizeof(void*) <= function->GetParmsSize() ? value : nullptr;
    }

    bool live(Unreal::UObject* value)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return value && !value->HasAnyFlags(excluded) && !value->IsUnreachable();
    }

    bool exact(Unreal::UObject* value, const Unreal::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<Unreal::UClass>(path);
    }

    bool authority(Unreal::UObject* actor)
    {
        auto* role = field<Unreal::FByteProperty>(actor, STR("Role"));
        auto* destroying = field<Unreal::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        return live(actor) && role && role->GetPropertyValueInContainer(actor) == 3 &&
            destroying && !destroying->GetPropertyValueInContainer(actor);
    }

    bool is_overlap(Unreal::UObject* box, Unreal::UObject* pawn)
    {
        struct Params { Unreal::UObject* other{}; bool overlaps{}; } args{pawn};
        auto* function = find<Unreal::UFunction>(STR("/Script/Engine.PrimitiveComponent:IsOverlappingActor"));
        auto* other = argument(function, STR("Other"), offsetof(Params, other));
        auto* result = field<Unreal::FBoolProperty>(function, STR("ReturnValue"));
        if (!other || !result || function->GetNumParms() != 2 || !function->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
            function->GetReturnProperty() != result || result->GetOffset_Internal() != offsetof(Params, overlaps) ||
            function->GetParmsSize() < offsetof(Params, overlaps) + sizeof(bool) || function->GetParmsSize() > sizeof(Params)) return false;
        box->ProcessEvent(function, &args);
        return result->GetPropertyValueInContainer(&args);
    }

    Unreal::UObject* network_driver(Unreal::UWorld* world)
    {
        if (!live(world)) return nullptr;
        auto* driver = object(world, STR("NetDriver"));
        if (!live(driver) || object(driver, STR("World")) != world ||
            !field<Unreal::FObjectProperty>(driver, STR("ServerConnection"))) return nullptr;
        if (!authority_enabled && !live(object(driver, STR("ServerConnection")))) return nullptr;
        return driver;
    }

    Unreal::UObject* listen_or_client_driver(Unreal::UWorld* world)
    {
        return live(world) && world->GetPathName() == world_path ? network_driver(world) : nullptr;
    }

    Unreal::UObject* ordinary_driver(Unreal::UWorld* world)
    {
        if (silverfish::native_save_scope::selected_id().empty()) return nullptr;
        auto* driver = network_driver(world);
        if (!driver) return nullptr;
        const bool guest = object(driver, STR("ServerConnection")) != nullptr;
        return (guest ? silverfish::native_guest_join::ordinary_active() :
            silverfish::native_host_resume::ordinary_active()) ? driver : nullptr;
    }

    Unreal::UObject* volume_level(Unreal::UObject* volume, Unreal::UWorld* world)
    {
        if (!live(volume)) return nullptr;
        auto* level = static_cast<Unreal::AActor*>(volume)->GetLevel();
        return live(level) && volume->GetOuterPrivate() == level &&
            (object(world, STR("PersistentLevel")) == level || object(level, STR("OwningWorld")) == world) ? level : nullptr;
    }

    bool live_crossing(const Crossing& event, Unreal::UWorld* world)
    {
        auto* pawn = event.pawn.Get();
        auto* controller = event.controller.Get();
        return event.sequence && live(pawn) && live(controller) && pawn->GetWorld() == world && controller->GetWorld() == world &&
            object(pawn, STR("Controller")) == controller && object(controller, STR("Pawn")) == pawn;
    }

    void reset_visit(Unreal::UWorld* world, Unreal::UObject* driver)
    {
        if (visit.world.Get() == world && visit.driver.Get() == driver) return;
        visit = {};
        visit.world = world;
        visit.driver = driver;
    }

    void enqueue(Unreal::UWorld* world, Unreal::UObject* volume, Unreal::UObject* pawn, Unreal::UObject* controller)
    {
        Crossing* empty = nullptr;
        for (auto& event : visit.active)
        {
            if (live_crossing(event, world))
            {
                if (event.pawn.Get() == pawn) return;
            }
            else if (!empty)
            {
                empty = &event;
            }
        }
        if (!empty) return;
        visit.volume = volume;
        empty->sequence = ++sequence;
        empty->expires = Clock::now() + intent_lease;
        empty->pawn = pawn;
        empty->controller = controller;
        empty->save = object(pawn, STR("Save"));
        empty->volume = volume;
    }

    bool intercept_ordinary_overlap(Iteration& iteration, Unreal::UObject* context,
        Unreal::UFunction* function, const void* args)
    {
        const auto* player_type = find<Unreal::UClass>(pawn_class);
        auto* pawn = read_object(argument(function, STR("OtherActor"), sizeof(void*)), args);
        if (!live(pawn) || !player_type || !pawn->IsA(player_type)) return false;
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        auto* driver = ordinary_driver(world);
        auto* base = driver ? find<Unreal::UClass>(volume_class) : nullptr;
        if (!base || !live(context) || !context->IsA(base) || function->GetOuterPrivate() != base ||
            function != find<Unreal::UFunction>(overlap_path)) return false;
        auto* level = volume_level(context, world);
        if (!level) return false;
        auto* box = object(context, STR("Box"));
        auto* capsule = object(pawn, STR("CapsuleComponent"));
        auto* other = read_object(argument(function, STR("OtherComp"), sizeof(void*) * 2), args);
        if (function->GetNumParms() != 6 || function->GetReturnProperty() ||
            !exact(box, box_class) || box->GetOuterPrivate() != context ||
            !exact(capsule, capsule_class) || capsule->GetOuterPrivate() != pawn ||
            box != read_object(argument(function, STR("OverlappedComponent"), 0), args) ||
            !live(other) || (other != capsule && silverfish::weather_reflection::owner(other) != pawn)) return false;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return false;
        reset_visit(world, driver);
        ++visit.overlaps;

        // Overlap work from a departing sublevel can arrive after visibility
        // or collision is gone. It must not reopen the campaign or down anyone.
        if (other != capsule || !authority_enabled || object(driver, STR("ServerConnection")) || !authority(context) ||
            !authority(pawn) || (level != object(world, STR("PersistentLevel")) &&
                silverfish::weather_reflection::flag(level, STR("bIsVisible")) != true) ||
            !is_overlap(box, pawn)) return true;
        auto* controller = object(pawn, STR("Controller"));
        if (exact(controller, controller_class) && authority(controller) &&
            controller->GetWorld() == world && object(controller, STR("Pawn")) == pawn)
            enqueue(world, context, pawn, controller);
        return true;
    }

    void intercept(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, const void* args)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed() || !context || !function ||
            iteration.OriginalFunctionCallPrevented()) return;
        static const Unreal::FName overlap{overlap_name};
        static const Unreal::FName reload{STR("Load_GameState")};
        const auto name = function->GetFName();
        if (name != overlap && name != reload) return;
        if (name == overlap && intercept_ordinary_overlap(iteration, context, function, args)) return;
        auto* world = context->GetWorld();
        auto* driver = listen_or_client_driver(world);
        if (!driver) return;
        reset_visit(world, driver);

        if (name == reload)
        {
            if (context == object(world, STR("OwningGameInstance")) && function == find<Unreal::UFunction>(reload_path))
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented()) ++visit.reloads;
            }
            return;
        }

        if (!exact(context, volume_class) || context->GetPathName() != volume_path ||
            static_cast<Unreal::AActor*>(context)->GetLevel() != object(world, STR("PersistentLevel")) ||
            function != find<Unreal::UFunction>(overlap_path) || function->GetOuterPrivate() != context->GetClassPrivate()) return;
        auto* pawn = read_object(argument(function, STR("OtherActor"), sizeof(void*)), args);
        auto* player_type = find<Unreal::UClass>(pawn_class);
        // The unrelated Damage_Interface branch remains stock, including InstantKill on NPCs.
        if (!pawn || !player_type || !pawn->IsA(player_type)) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        ++visit.overlaps;
        if (!authority_enabled || object(driver, STR("ServerConnection")) || pawn->GetClassPrivate() != player_type ||
            !authority(context) || !authority(pawn) || pawn->GetWorld() != world ||
            function->GetNumParms() != 6 || function->GetReturnProperty()) return;

        auto* box = object(context, STR("Box"));
        auto* capsule = object(pawn, STR("CapsuleComponent"));
        auto* controller = object(pawn, STR("Controller"));
        if (!exact(box, box_class) || box->GetOuterPrivate() != context ||
            !exact(capsule, capsule_class) || capsule->GetOuterPrivate() != pawn ||
            !exact(controller, controller_class) || !authority(controller) || controller->GetWorld() != world ||
            object(controller, STR("Pawn")) != pawn ||
            box != read_object(argument(function, STR("OverlappedComponent"), 0), args) ||
            capsule != read_object(argument(function, STR("OtherComp"), sizeof(void*) * 2), args) ||
            !is_overlap(box, pawn)) return;
        enqueue(world, context, pawn, controller);
    }

    Unreal::UWorld* loaded_crossroads()
    {
        if (!Unreal::UnrealInitializer::ShouldUseHashTables()) return nullptr;
        return Unreal::Cast<Unreal::UWorld>(Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, world_path, false, true));
    }

    int visit_status(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !installed() || lua.get_stack_size() != 2 ||
            !lua.is_integer(1) || !lua.is_bool(2)) return 0;
        const auto expected_world = static_cast<std::uintptr_t>(lua.get_integer());
        const bool hosting = lua.get_bool();
        if (!expected_world) return 0;
        auto* world = static_cast<Unreal::UWorld*>(visit.world.Get());
        if (reinterpret_cast<std::uintptr_t>(world) != expected_world) world = loaded_crossroads();
        if (reinterpret_cast<std::uintptr_t>(world) != expected_world) return 0;
        auto* driver = listen_or_client_driver(world);
        if (!driver) return 0;
        auto* connection = object(driver, STR("ServerConnection"));
        if (hosting ? connection != nullptr : !live(connection)) return 0;
        reset_visit(world, driver);
        lua.set_integer(reinterpret_cast<std::uintptr_t>(driver));
        lua.set_integer(visit.overlaps);
        lua.set_integer(visit.reloads);
        return 3;
    }

    int status(const Lua& lua)
    {
        const bool ready = Unreal::IsInGameThreadRaw() && installed() && lua.get_stack_size() == 0;
        auto* world = ready ? loaded_crossroads() : nullptr;
        auto* driver = world ? listen_or_client_driver(world) : nullptr;
        if (driver) reset_visit(world, driver);
        lua.set_bool(driver != nullptr);
        lua.set_integer(driver ? visit.overlaps : 0);
        lua.set_integer(driver ? visit.reloads : 0);
        return 3;
    }

    int next_crossing(const Lua& lua)
    {
        const Crossing* next = nullptr;
        Unreal::UObject* volume = nullptr;
        if (Unreal::IsInGameThreadRaw() && installed() && lua.get_stack_size() == 1 && lua.is_integer(1))
        {
            auto* world = static_cast<Unreal::UWorld*>(visit.world.Get());
            volume = visit.volume.Get();
            if (live(volume) && volume->GetWorld() == world && !visit.resident_owned &&
                visit.driver.Get() == listen_or_client_driver(world))
            {
                const auto after = lua.get_integer();
                for (const auto& event : visit.active)
                {
                    if (event.sequence > after && live_crossing(event, world) && (!next || next->sequence > event.sequence)) next = &event;
                }
            }
        }
        lua.set_integer(next ? next->sequence : 0);
        lua.set_integer(next ? reinterpret_cast<std::uintptr_t>(next->pawn.Get()) : 0);
        lua.set_integer(next ? reinterpret_cast<std::uintptr_t>(volume) : 0);
        lua.set_bool(next && Clock::now() >= next->expires);
        return 4;
    }

    int finish_crossing(const Lua& lua)
    {
        bool finished = false;
        if (Unreal::IsInGameThreadRaw() && installed() && !visit.resident_owned &&
            lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_integer(2))
        {
            const auto id = lua.get_integer();
            const auto pawn = static_cast<std::uintptr_t>(lua.get_integer());
            for (auto& event : visit.active)
            {
                if (id > 0 && pawn > 0 && event.sequence == id && reinterpret_cast<std::uintptr_t>(event.pawn.Get()) == pawn)
                {
                    event = {};
                    finished = true;
                    break;
                }
            }
        }
        lua.set_bool(finished);
        return 1;
    }
}

#include "resident_kill_volume.inc"

namespace silverfish::native_kill_volume
{
    void install_hooks()
    {
        if (!enabled() || installed()) return;
        authority_enabled = env("SILVERFISH_COOP_NATIVE_EVENTS") && env("SILVERFISH_COOP_NATIVE_GUEST_SAVE");
        hooks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& iteration, Unreal::UObject* object, Unreal::UFunction* function, void* args) {
                intercept(iteration, object, function, args);
            }, {false, false, owner, STR("Guard stock KillVolume callbacks")});
        hooks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& iteration, Unreal::UObject* object, Unreal::FFrame& frame, void*) {
                intercept(iteration, object, frame.Node(), frame.Locals());
            }, {false, false, owner, STR("Guard stock KillVolume Blueprint calls")});
        if (!installed()) uninstall_hooks();
    }

    void uninstall_hooks()
    {
        for (auto& id : hooks)
        {
            if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
            id = Hook::ERROR_ID;
        }
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishReadNativeKillVolumeVisit", visit_status);
        lua.register_function("SilverfishReadNativeKillVolume", status);
        lua.register_function("SilverfishNextNativeKillVolumeCrossing", next_crossing);
        lua.register_function("SilverfishFinishNativeKillVolumeCrossing", finish_crossing);
    }
}
