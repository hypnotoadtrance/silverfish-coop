#include "subway_valve.hpp"

#include "interaction_input.hpp"
#include "stock_quest_journal.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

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
    using Vector = std::array<double, 3>;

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
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");
    constexpr auto scene_type = STR("/Script/Engine.SceneComponent");
    constexpr std::string_view quest{"Sub_Valve"}, closed_flag{"SubValve_Closed"};

    struct Retiring
    {
        U::FWeakObjectPtr world, audio, observed_open;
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

    bool bounded(const Vector& values, double maximum)
    {
        return std::ranges::all_of(values, [maximum](double value) {
            return std::isfinite(value) && std::abs(value) <= maximum;
        });
    }

    std::optional<stock::Call> lever_close(U::AActor* actor, bool animate)
    {
        auto* mesh = object_field(actor, STR("Switch_Mesh"));
        auto* pose = member<U::FStructProperty>(actor, STR("Switch_Off_Trans"));
        if (!exact(mesh, STR("/Script/Engine.StaticMeshComponent")) || stock::owner(mesh) != actor ||
            !pose || pose->GetSize() != sizeof(U::FTransform_As500Plus) ||
            pose->GetStruct().Get() != find<U::UScriptStruct>(transform_type)) return {};
        const auto* transform = pose->ContainerPtrToValuePtr<U::FTransform_As500Plus>(actor);
        const auto& quat = transform->Rotation;
        const auto distance = quat.X * quat.X + quat.Y * quat.Y + quat.Z * quat.Z + quat.W * quat.W;
        if (!(distance >= .999 && distance <= 1.001)) return {};

        auto* math = find(STR("/Script/Engine.Default__KismetMathLibrary"));
        constexpr auto break_path = STR("/Script/Engine.KismetMathLibrary:BreakTransform");
        const auto* break_fn = find<U::UFunction>(break_path);
        const auto break_size = break_fn ? break_fn->GetParmsSize() : 0;
        if (break_size != 0xA8 && break_size != 0xB0) return {};
        stock::Call unpack{math, break_path, 4, static_cast<std::size_t>(break_size), true};
        if (!unpack.structure(STR("InTransform"), 0, sizeof(*transform), transform_type) ||
            !unpack.structure(STR("Location"), 0x60, sizeof(Vector), vector_type) ||
            !unpack.structure(STR("Rotation"), 0x78, sizeof(Vector), rotator_type) ||
            !unpack.structure(STR("Scale"), 0x90, sizeof(Vector), vector_type)) return {};
        unpack.copy_at(0, *transform);
        unpack.invoke(math);
        Vector translation{}, rotation{};
        std::memcpy(translation.data(), unpack.data.data() + 0x60, sizeof(translation));
        std::memcpy(rotation.data(), unpack.data.data() + 0x78, sizeof(rotation));
        if (!bounded(translation, 1000.) || !bounded(rotation, 360.)) return {};

        double seconds{};
        if (animate)
        {
            if (auto* real = member<U::FDoubleProperty>(actor, STR("Switch_Speed")))
                seconds = real->GetPropertyValueInContainer(actor);
            else if (auto* real = member<U::FFloatProperty>(actor, STR("Switch_Speed")))
                seconds = real->GetPropertyValueInContainer(actor);
            if (!(seconds > 0. && seconds <= 10.)) return {};
        }

        auto* statics = find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        stock::Call movement{statics, STR("/Script/Engine.KismetSystemLibrary:MoveComponentTo"), 9, 0x60, true};
        constexpr auto latent_type = STR("/Script/Engine.LatentActionInfo");
        constexpr auto move_enum = STR("/Script/Engine.EMoveComponentAction");
        auto* action = movement.param<U::FProperty>(STR("MoveAction"), 0x41, 1);
        auto* enumeration = action ? U::CastField<U::FEnumProperty>(action) : nullptr;
        auto* byte = action ? U::CastField<U::FByteProperty>(action) : nullptr;
        auto* mode = enumeration && U::CastField<U::FByteProperty>(enumeration->GetUnderlyingProperty())
            ? enumeration->GetEnum().Get() : byte ? byte->GetEnum().Get() : nullptr;
        auto* latency = movement.structure(STR("LatentInfo"), 0x48, 24, latent_type);
        auto* layout = latency ? latency->GetStruct().Get() : nullptr;
        auto* link = stock::field<U::FIntProperty>(layout, STR("Linkage"));
        auto* identifier = stock::field<U::FIntProperty>(layout, STR("UUID"));
        auto* function = stock::field<U::FNameProperty>(layout, STR("ExecutionFunction"));
        auto* target = stock::field<U::FObjectProperty>(layout, STR("CallbackTarget"));
        if (!movement.object(STR("Component"), 0, scene_type) ||
            !movement.structure(STR("TargetRelativeLocation"), 8, sizeof(Vector), vector_type) ||
            !movement.structure(STR("TargetRelativeRotation"), 0x20, sizeof(Vector), rotator_type) ||
            !movement.set_bool(STR("bEaseOut"), 0x38, false) || !movement.set_bool(STR("bEaseIn"), 0x39, true) ||
            !movement.param<U::FFloatProperty>(STR("OverTime"), 0x3C, sizeof(float)) ||
            !movement.set_bool(STR("bForceShortestRotationPath"), 0x40, true) ||
            !mode || mode != find<U::UEnum>(move_enum) ||
            !link || link->GetOffset_Internal() != 0 || link->GetSize() != 4 ||
            !identifier || identifier->GetOffset_Internal() != 4 || identifier->GetSize() != 4 ||
            !function || function->GetOffset_Internal() != 8 || function->GetSize() != sizeof(U::FName) ||
            !target || target->GetOffset_Internal() != 16 || target->GetSize() != sizeof(void*) ||
            target->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/CoreUObject.Object"))) return {};
        movement.copy_at(0, mesh);
        movement.copy_at(0x08, translation);
        movement.copy_at(0x20, rotation);
        movement.copy_at(0x3C, static_cast<float>(seconds));
        movement.copy_at(0x41, std::uint8_t{0}); // Stock move action
        // The cooked valve uses the same motion and easing. Its latent
        // continuation remains disabled on the observer.
        movement.copy_at(0x48, std::int32_t{-1});
        movement.copy_at(0x4C, std::int32_t{0x53464356});
        movement.copy_at(0x50, U::FName{});
        movement.copy_at(0x58, actor);
        return movement;
    }

    void clang(U::AActor* actor)
    {
        auto* sound = object_field(actor, STR("Sound_Off"));
        auto* sound_type = find<U::UClass>(STR("/Script/Engine.SoundBase"));
        auto* statics = find(STR("/Script/Engine.Default__GameplayStatics"));
        stock::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!live(sound) || !sound_type || !sound->IsA(sound_type) ||
            !play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !play.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) ||
            !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_type) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(Vector), rotator_type) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float))) return;
        auto location = actor->K2_GetActorLocation();
        const Vector origin{location.GetX(), location.GetY(), location.GetZ()};
        if (!bounded(origin, 1.e7)) return;
        play.copy_at(0, actor);
        play.copy_at(8, sound);
        play.copy_at(0x10, origin);
        play.copy_at(0x40, 1.f);
        play.copy_at(0x44, 1.f);
        play.invoke(statics);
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

    bool project(const Seat& seat, bool closed)
    {
        if (!U::IsInGameThreadRaw() || !seat.server) return false;
        if (retiring.world.Get() != seat.world)
        {
            retiring = {};
            retiring.world = seat.world;
        }
        if (retiring.closed) return closed;
        auto* actor = control(seat.world);
        const auto current = opening(actor);
        if (!closed)
        {
            if (!current.valid || !current.box || !flag(actor, STR("Powered")).has_value()) return false;
            retiring.observed_open = actor;
            return true;
        }
        if (!current.valid) return false;
        auto plan = closure_plan(seat.world, true);
        const bool live_edge = current.box && retiring.observed_open.Get() == actor;
        auto movement = current.box ? lever_close(actor, live_edge) : std::nullopt;
        if (live_edge && !movement) movement = lever_close(actor, false);
        if (!plan || (current.box && !lock_valve(actor))) return false;
        if (current.box)
        {
            stock::write_flag(actor, STR("Powered"), false);
            if (movement) movement->invoke(find(STR("/Script/Engine.Default__KismetSystemLibrary")));
            if (live_edge) clang(actor);
        }
        close_scene(seat.world, *plan, true);
        return true;
    }

    void clear() { retiring = {}; }
}
