#include "subway_valve.hpp"

#include "interaction_input.hpp"
#include "stock_quest_journal.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <chrono>
#include <cmath>

namespace
{
    namespace U = RC::Unreal;
    namespace valve = silverfish::native_subway_valve;
    namespace journal = silverfish::native_stock_quest_journal;
    namespace stock = silverfish::weather_reflection;
    using Clock = std::chrono::steady_clock;
    using stock::exact;
    using stock::find;
    using stock::flag;
    using stock::live;
    using stock::member;
    using stock::object_field;

    constexpr auto world_path = STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P");
    constexpr auto valve_path =
        STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P:PersistentLevel.ValveSwitch_BP_C_1");
    constexpr auto trigger_path =
        STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P:PersistentLevel.Quest_Trigger_BP_C_1");
    constexpr auto sludge_path =
        STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P:PersistentLevel.ToxicSludge_Plane_BP_C_1");
    constexpr auto audio_path =
        STR("/Game/Classes/Maps/Maps_Dungeons/Subway_01_P.Subway_01_P:PersistentLevel.AmbientSound_9");
    constexpr auto valve_type = STR("/Game/Classes/ScriptingActors/ValveSwitch_BP.ValveSwitch_BP_C");
    constexpr auto trigger_type = STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C");
    constexpr auto sludge_type = STR("/Game/Classes/Actors/ToxicSludge_Plane_BP.ToxicSludge_Plane_BP_C");
    constexpr auto callback_path =
        STR("/Game/Classes/ScriptingActors/ValveSwitch_BP.ValveSwitch_BP_C:SendInteractionToActor");
    constexpr auto lock_path = STR("/Game/Classes/ScriptingActors/ValveSwitch_BP.ValveSwitch_BP_C:Lock_Valve");
    constexpr auto quest_table = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto box_type = STR("/Script/Engine.BoxComponent");
    constexpr auto audio_type = STR("/Script/Engine.AudioComponent");
    constexpr std::string_view quest{"Sub_Valve"}, closed_flag{"SubValve_Closed"};

    struct Retiring
    {
        U::FWeakObjectPtr world, audio;
        Clock::time_point muted_after{};
        bool closed{};
    };

    thread_local Retiring retiring;

    U::AActor* placement(U::UWorld* world, const U::TCHAR* path, const U::TCHAR* type)
    {
        auto* object = find(path);
        if (!exact(object, type) || flag(object, STR("bActorIsBeingDestroyed")) != false ||
            !object->HasAnyFlags(U::RF_WasLoaded)) return nullptr;
        auto* actor = static_cast<U::AActor*>(object);
        return actor->GetWorld() == world && actor->GetOuterPrivate() == object_field(world, STR("PersistentLevel")) ? actor : nullptr;
    }

    U::AActor* control(U::UWorld* world)
    {
        static const U::FName level{STR("Subway_01_P")};
        if (!world || world->GetFName() != level || world->GetPathName() != world_path) return nullptr;
        auto* actor = placement(world, valve_path, valve_type);
        auto* mode = member<U::FByteProperty>(actor, STR("SaveState_Mode"));
        if (flag(actor, STR("Lock_AfterUse")) != true || flag(actor, STR("bReplicates")) != false ||
            !mode || mode->GetPropertyValueInContainer(actor) != 2) return nullptr;
        return actor;
    }

    struct Opening { U::UObject* box{}; bool valid{}; };

    Opening opening(U::AActor* actor)
    {
        auto* type = find<U::UClass>(box_type);
        if (!actor || !type) return {};
        const auto owned = actor->K2_GetComponentsByClass(type);
        if (owned.Num() == 0) return {nullptr, true};
        if (owned.Num() != 1) return {};
        auto* box = object_field(actor, STR("Box"));
        return exact(box, box_type) && box->GetOuterPrivate() == actor && owned[0] == box ? Opening{box, true} : Opening{};
    }

    U::FObjectProperty* object_parameter(U::UFunction* function, const U::TCHAR* name,
        int offset, const U::TCHAR* type)
    {
        auto* value = stock::field<U::FObjectProperty>(function, name);
        if (!value || value->GetOffset_Internal() != offset || value->GetSize() != sizeof(void*) ||
            !value->HasAnyPropertyFlags(U::CPF_Parm) || value->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ||
            value->GetPropertyClass().Get() != find<U::UClass>(type)) return nullptr;
        return value;
    }

    struct SendInteraction
    {
        U::UFunction* function{};
        U::FObjectProperty *pawn{}, *hit{};

        bool bind(U::UObject* actor)
        {
            if (!actor) return false;
            function = find<U::UFunction>(callback_path);
            if (!live(function) || function->GetOuterPrivate() != actor->GetClassPrivate() ||
                function->GetNumParms() != 2 || function->GetParmsSize() != 2 * sizeof(void*) ||
                function->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) || function->GetReturnProperty()) return false;
            pawn = object_parameter(function, STR("Player"), 0, pawn_type);
            hit = object_parameter(function, STR("HitComponent"), sizeof(void*), STR("/Script/Engine.SceneComponent"));
            return pawn && hit;
        }
    };

    bool matches_trigger(U::UWorld* world)
    {
        auto* trigger = placement(world, trigger_path, trigger_type);
        auto* role = member<U::FByteProperty>(trigger, STR("Role"));
        auto* step = member<U::FIntProperty>(trigger, STR("Target_QuestStep"));
        auto* advance = member<U::FIntProperty>(trigger, STR("Add_QuestStep"));
        auto* row = member<U::FStructProperty>(trigger, STR("TrackedQuest"));
        auto* row_type = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        if (flag(trigger, STR("ForceComplete")) != true || !role || role->GetPropertyValueInContainer(trigger) != 3 ||
            !step || step->GetPropertyValueInContainer(trigger) != 1 ||
            !advance || advance->GetPropertyValueInContainer(trigger) != 1 ||
            !row || !row_type || row->GetStruct().Get() != row_type) return false;
        auto* table = stock::field<U::FObjectProperty>(row_type, STR("DataTable"));
        auto* key = stock::field<U::FNameProperty>(row_type, STR("RowName"));
        const auto* value = row->ContainerPtrToValuePtr<void>(trigger);
        auto* expected = find(quest_table);
        return expected && table && key &&
            table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(value)) == expected &&
            key->GetPropertyValueInContainer(value).ToString() == STR("Sub_Valve");
    }

    bool participant_in_reach(U::UObject* pawn, U::AActor* actor, U::UObject* box)
    {
        auto* reach = member<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        stock::Call location{box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, 24};
        const auto* result = location.param<U::FStructProperty>(STR("ReturnValue"), 0, 24, true);
        if (!reach || !result || result->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            flag(pawn, STR("Dead")) != false || flag(actor, STR("bActorIsBeingDestroyed")) != false) return false;
        const auto limit = reach->GetPropertyValueInContainer(pawn);
        if (!std::isfinite(limit) || limit <= 0. || limit > 1000.) return false;
        location.invoke(box);
        std::array<double, 3> target{};
        std::memcpy(target.data(), location.data.data(), sizeof(target));
        auto from = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        const auto distance = std::hypot(from.GetX() - target[0], from.GetY() - target[1], from.GetZ() - target[2]);
        return std::isfinite(distance) && distance <= limit;
    }

    bool lock_valve(U::AActor* actor)
    {
        auto* lock = find<U::UFunction>(lock_path);
        if (!live(lock) || lock->GetOuterPrivate() != actor->GetClassPrivate() || lock->GetNumParms() ||
            lock->GetParmsSize() || lock->GetReturnProperty() || lock->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native))
            return false;
        actor->ProcessEvent(lock, nullptr);
        const auto current = opening(actor);
        return current.valid && !current.box;
    }

    void retire_actor(U::AActor* actor)
    {
        actor->SetActorEnableCollision(false);
        actor->SetActorTickEnabled(false);
        actor->SetActorHiddenInGame(true);
    }

    struct Closure
    {
        U::AActor *sludge{}, *ambient{};
        U::UObject* audio{};
        std::optional<stock::Call> fade;
    };

    std::optional<Closure> closure_plan(U::UWorld* world, bool guest)
    {
        Closure plan;
        plan.sludge = placement(world, sludge_path, sludge_type);
        plan.ambient = placement(world, audio_path, STR("/Script/Engine.AmbientSound"));
        if ((plan.sludge && flag(plan.sludge, STR("bReplicates")) != false) ||
            (plan.ambient && flag(plan.ambient, STR("bReplicates")) != false)) return {};
        if (plan.ambient && retiring.audio.Get() != plan.ambient)
        {
            plan.audio = object_field(plan.ambient, STR("AudioComponent"));
            if (!exact(plan.audio, audio_type) || plan.audio->GetOuterPrivate() != plan.ambient) return {};
            if (guest)
            {
                constexpr auto fade_path = STR("/Script/Engine.AudioComponent:FadeOut");
                const auto* function = find<U::UFunction>(fade_path);
                const auto size = function ? function->GetParmsSize() : 0;
                if (size != 9 && size != 12) return {};
                auto& fade = plan.fade.emplace(plan.audio, fade_path, 3, static_cast<std::size_t>(size));
                const auto* curve = fade.param<U::FEnumProperty>(STR("FadeCurve"), 8, 1);
                if (!curve || curve->GetEnum().Get() != find<U::UEnum>(STR("/Script/Engine.EAudioFaderCurve")) ||
                    !fade.param<U::FFloatProperty>(STR("FadeOutDuration"), 0, sizeof(float)) ||
                    !fade.param<U::FFloatProperty>(STR("FadeVolumeLevel"), 4, sizeof(float))) return {};
                fade.copy_at(0, 1.f);
            }
        }
        return plan;
    }

    void close_scene(U::UWorld* world, Closure& plan, bool guest)
    {
        if (plan.audio)
        {
            if (plan.fade) plan.fade->invoke(plan.audio);
            retiring.audio = plan.ambient;
            if (!guest) retiring.muted_after = Clock::now() + std::chrono::seconds{1};
            retire_actor(plan.ambient);
        }
        if (plan.sludge)
        {
            retire_actor(plan.sludge);
            plan.sludge->K2_DestroyActor();
        }
        retiring.world = world;
        retiring.closed = true;
    }

    void mute_after_fade(U::UWorld* world)
    {
        if (retiring.world.Get() != world)
        {
            retiring = {};
            return;
        }
        if (!retiring.muted_after.time_since_epoch().count() || Clock::now() < retiring.muted_after) return;
        auto* ambient = retiring.audio.Get();
        auto* sound = object_field(ambient, STR("AudioComponent"));
        if (exact(sound, audio_type) && sound->GetOuterPrivate() == ambient)
            stock::set_float(sound, STR("/Script/Engine.AudioComponent:SetVolumeMultiplier"), STR("NewVolumeMultiplier"), 0.);
        retiring.muted_after = {};
    }
}

namespace silverfish::native_subway_valve
{
    bool stock_callback(U::UWorld* world, U::UObject* actor, U::UFunction* function, const void* args, U::UObject* pawn)
    {
        SendInteraction signature;
        auto* target = args && function && function == find<U::UFunction>(callback_path) ? control(world) : nullptr;
        if (!target || actor != target || !signature.bind(actor) ||
            signature.pawn->GetObjectPropertyValue(signature.pawn->ContainerPtrToValuePtr<void>(args)) != pawn) return false;
        return signature.hit->GetObjectPropertyValue(signature.hit->ContainerPtrToValuePtr<void>(args)) ==
            object_field(actor, STR("Box"));
    }

    bool host_ready(const Seat& seat)
    {
        if (seat.server || !native_stock_door::qualified_seat(seat)) return false;
        return journal::save_flag(seat.save, closed_flag) == 0 && journal::active_step(seat.save, quest) == 1 &&
            matches_trigger(seat.world);
    }

    bool input_target(const Seat& seat, U::UObject* box)
    {
        auto* actor = seat.server && live(box) ? control(seat.world) : nullptr;
        return actor && opening(actor).box == box &&
            native_interaction_input::guest_interaction_in_reach(seat.pawn, actor, box);
    }

    std::optional<bool> observe_host(const Seat& seat)
    {
        if (seat.server) return {};
        mute_after_fade(seat.world);
        if (retiring.closed) return true;
        auto* actor = control(seat.world);
        if (!actor) return {};
        const auto flag = journal::save_flag(seat.save, closed_flag);
        if (!flag || *flag < 0 || *flag > 1) return {};
        if (!*flag) return false;
        const auto current = opening(actor);
        if (!current.valid || current.box) return {};
        auto plan = closure_plan(seat.world, false);
        if (!plan) return {};
        close_scene(seat.world, *plan, false);
        return true;
    }

    bool close(const Seat& seat, U::UObject* pawn)
    {
        auto* actor = control(seat.world);
        const auto current = opening(actor);
        if (!current.valid) return false;
        if (!current.box) return valve::observe_host(seat) == true;
        SendInteraction callback;
        if (!host_ready(seat) || !participant_in_reach(pawn, actor, current.box) || !callback.bind(actor) ||
            !closure_plan(seat.world, false)) return false;
        std::array<U::UObject*, 2> args{pawn, current.box};
        actor->ProcessEvent(callback.function, args.data());
        return valve::observe_host(seat) == true && journal::active_step(seat.save, quest) == 2;
    }

    bool project_closed(const Seat& seat)
    {
        if (!seat.server) return false;
        if (retiring.world.Get() == seat.world && retiring.closed) return true;
        retiring = {};
        auto* actor = control(seat.world);
        const auto current = opening(actor);
        if (!current.valid) return false;
        auto plan = closure_plan(seat.world, true);
        if (!plan || (current.box && !lock_valve(actor))) return false;
        close_scene(seat.world, *plan, true);
        return true;
    }

    void clear() { retiring = {}; }
}
