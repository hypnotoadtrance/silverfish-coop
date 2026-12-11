#include "guest_lightning.hpp"

#include "content_paths.hpp"
#include "guest_join.hpp"
#include "guest_world_view.hpp"
#include "interaction_input.hpp"
#include "session_observation.hpp"
#include "stock_explosion_cue.hpp"
#include "title_startup.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaAActor.hpp>
#include <LuaType/LuaUWorld.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWorldContext.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UEngine.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <string>
#include <utility>

namespace light = silverfish::native_guest_lightning;

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    using Clock = std::chrono::steady_clock;
    using Lua = RC::LuaMadeSimple::Lua;
    using Vector = std::array<double, 3>;
    using Byte = std::uint8_t;

    constexpr auto direction_class = STR("/Script/Engine.DirectionalLightComponent");
    constexpr auto component_class = STR("/Script/Engine.ActorComponent");
    constexpr auto actor_class = STR("/Script/Engine.Actor");
    constexpr auto object_class = STR("/Script/CoreUObject.Object");
    constexpr auto niagara_class = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto system_class = STR("/Script/Niagara.NiagaraSystem");
    constexpr auto audio_class = STR("/Script/Engine.AudioComponent");
    constexpr auto siren_class = STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP_C");
    constexpr auto sound_cue_class = STR("/Script/Engine.SoundCue");
    constexpr std::array siren_assets{
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_01_Cue.StormSiren_01_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_02_Cue.StormSiren_02_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_03_Cue.StormSiren_03_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_04_Cue.StormSiren_04_Cue"),
    };
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotation_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");
    constexpr auto strike_path = STR("/Game/Assets/PFX/NI_Lightning_Strike.NI_Lightning_Strike");
    constexpr auto blast_path =
        STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted");
    constexpr auto thunder_path = STR("/Game/Assets/Sounds/MetaSounds/MS_LightningStrike.MS_LightningStrike");
    constexpr auto visibility_set = STR("/Script/Engine.SceneComponent:SetVisibility");
    constexpr auto intensity_set = STR("/Script/Engine.LightComponent:SetIntensity");
    constexpr auto module = STR("SilverfishCoopNative");
    constexpr auto cue_lifetime = std::chrono::seconds{8};
    constexpr auto flash_lifetime = std::chrono::milliseconds{125};

    struct Entry
    {
        U::FWeakObjectPtr world, pawn, flash, audio;
        std::array<U::FWeakObjectPtr, 2> particles;
        Clock::time_point flash_until, expires;
    };

    struct Receipt
    {
        U::FWeakObjectPtr world;
        std::string visit;
        std::uint64_t serial{};
        std::string map;
        Vector position{}, rotation{};
        std::array<bool, 4> flags{};
    };

    struct SirenEntry
    {
        U::FWeakObjectPtr actor, audio, sound;
        std::uint64_t serial{};
    };

    struct SirenState
    {
        U::FWeakObjectPtr world;
        std::string visit;
        std::array<SirenEntry, 8> sources;
    };

    std::array<Entry, 8> entries;
    Receipt receipt;
    SirenState sirens;
    H::GlobalCallbackId tick_hook = H::ERROR_ID, travel_hook = H::ERROR_ID;

    template <typename T = U::UObject>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    bool valid(U::UObject* object)
    {
        constexpr auto stale = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(stale);
    }

    bool live(U::UObject* object)
    {
        constexpr auto templates = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject);
        return valid(object) && !object->HasAnyFlags(templates);
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() == find<U::UClass>(path);
    }

    template <typename T>
    T* field(U::UStruct* type, const U::TCHAR* name)
    {
        auto* result = type ? U::CastField<T>(type->GetPropertyByNameInChain(name)) : nullptr;
        return result && result->GetArrayDim() == 1 ? result : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = live(object) ? field<U::FObjectProperty>(object->GetClassPrivate(), name) : nullptr;
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool enabled(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 && size == value.size() && value[0] == '1';
    }

    bool source_cli()
    {
        static const bool allowed = enabled("SILVERFISH_COOP_NATIVE_ZONE") &&
            !enabled("SILVERFISH_COOP_EMBEDDED_ENGINE") && !enabled("SILVERFISH_COOP_INSTALLED_TITLE");
        return allowed;
    }

    U::UWorld* source_viewport_world(U::UObject* engine, U::UObject* local_player = nullptr)
    {
        if (!exact(engine, STR("/Script/Engine.GameEngine"))) return nullptr;
        auto* viewport = object_field(engine, STR("GameViewport"));
        auto* instance = object_field(engine, STR("GameInstance"));
        if (!exact(viewport, STR("/Script/Engine.GameViewportClient")) ||
            !exact(instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C")) ||
            viewport->GetOuterPrivate() != engine || instance->GetOuterPrivate() != engine ||
            object_field(viewport, STR("GameInstance")) != instance ||
            (local_player && object_field(local_player, STR("ViewportClient")) != viewport)) return nullptr;
        auto* world = object_field(viewport, STR("World"));
        return exact(world, STR("/Script/Engine.World")) && object_field(world, STR("OwningGameInstance")) == instance
            ? static_cast<U::UWorld*>(world) : nullptr;
    }

    bool source_guest(U::UWorld* world, U::AActor* pawn, std::string_view map)
    {
        namespace input = silverfish::native_interaction_input;
        namespace session = silverfish::session_observation;
        if (!source_cli() || silverfish::native_guest_join::ordinary_active() || !pawn || !world ||
            input::current_guest_pawn(reinterpret_cast<std::uintptr_t>(pawn)) != pawn ||
            input::current_listen_world() != world || session::world_package(world) != map) return false;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* player = object_field(object_field(pawn, STR("Controller")), STR("Player"));
        return live(instance) && live(player) && source_viewport_world(instance->GetOuterPrivate(), player) == world;
    }

    struct Call
    {
        U::UFunction* function{};

        Call(U::UObject* target, const U::TCHAR* path, int count, std::size_t size, bool is_static = false)
        {
            if (!valid(target) || target->HasAnyFlags(U::RF_ClassDefaultObject) != is_static) return;
            auto* candidate = find<U::UFunction>(path);
            auto* owner = candidate ? U::Cast<U::UClass>(candidate->GetOuterPrivate()) : nullptr;
            if (live(candidate) && owner && target->IsA(owner) && candidate->HasAnyFunctionFlags(U::FUNC_Native) &&
                !candidate->HasAnyFunctionFlags(U::FUNC_Net) && candidate->HasAnyFunctionFlags(U::FUNC_Static) == is_static &&
                candidate->GetNumParms() == count && candidate->GetParmsSize() == size) function = candidate;
        }

        template <typename T>
        T* parameter(const U::TCHAR* name, std::size_t offset, std::size_t size, bool output = false) const
        {
            auto* property = field<T>(function, name);
            if (!property || property->GetSize() != size || property->GetOffset_Internal() != offset ||
                !property->HasAnyPropertyFlags(U::CPF_Parm) ||
                property->HasAnyPropertyFlags(U::CPF_ReturnParm) != output ||
                (output && property != function->GetReturnProperty())) return nullptr;
            return property;
        }

        bool structure(const U::TCHAR* name, std::size_t offset, std::size_t size, const U::TCHAR* path) const
        {
            const auto* property = parameter<U::FStructProperty>(name, offset, size);
            return property && property->GetStruct().Get() == find<U::UScriptStruct>(path);
        }

        bool object(const U::TCHAR* name, std::size_t offset, const U::TCHAR* path, bool result = false) const
        {
            const auto* property = parameter<U::FObjectProperty>(name, offset, sizeof(void*), result);
            return property && property->GetPropertyClass().Get() == find<U::UClass>(path);
        }

        bool boolean(const U::TCHAR* name, std::size_t offset) const
        {
            return parameter<U::FBoolProperty>(name, offset, 1);
        }

        bool real(const U::TCHAR* name, std::size_t offset) const
        {
            return parameter<U::FFloatProperty>(name, offset, sizeof(float));
        }
    };

    template <typename Property, typename Value>
    bool scalar(U::UObject* target, const U::TCHAR* path, const U::TCHAR* name, Value value)
    {
        const Call call{target, path, 1, sizeof(Value)};
        if (!call.parameter<Property>(name, 0, sizeof(Value))) return false;
        target->ProcessEvent(call.function, &value);
        return true;
    }

    void no_arg(U::UObject* target, const U::TCHAR* path)
    {
        const Call call{target, path, 0, 0};
        if (call.function && !call.function->GetReturnProperty()) target->ProcessEvent(call.function, nullptr);
    }

    bool visible(U::UObject* component)
    {
        const Call call{component, STR("/Script/Engine.SceneComponent:IsVisible"), 1, 1};
        auto* result = call.parameter<U::FBoolProperty>(STR("ReturnValue"), 0, 1, true);
        Byte output{};
        if (!result) return true; // Unknown visibility cannot prove a lit component is dark.
        component->ProcessEvent(call.function, &output);
        return result->GetPropertyValueInContainer(&output);
    }

    bool visibility(U::UObject* component, bool enable)
    {
        const Call call{component, visibility_set, 2, 2};
        if (!call.boolean(STR("bNewVisibility"), 0) || !call.boolean(STR("bPropagateToChildren"), 1)) return false;
        std::array<Byte, 2> args{static_cast<Byte>(enable), 0};
        component->ProcessEvent(call.function, args.data());
        return true;
    }

    U::AActor* owner(U::UObject* component)
    {
        const Call call{component, STR("/Script/Engine.ActorComponent:GetOwner"), 1, sizeof(void*)};
        U::AActor* actor{};
        if (call.object(STR("ReturnValue"), 0, actor_class, true))
            component->ProcessEvent(call.function, &actor);
        return actor;
    }

    void destroy(U::UObject* component, U::AActor* actor)
    {
        const Call call{component, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (call.object(STR("Object"), 0, object_class)) component->ProcessEvent(call.function, &actor);
    }

    bool pawn_live(U::AActor* pawn, U::UWorld* world)
    {
        if (!live(pawn) || pawn->GetWorld() != world) return false;
        auto* dying = field<U::FBoolProperty>(pawn->GetClassPrivate(), STR("bActorIsBeingDestroyed"));
        return dying && !dying->GetPropertyValueInContainer(pawn);
    }

    U::UObject* siren_audio(U::AActor* actor, U::UWorld* world)
    {
        if (!exact(actor, siren_class) || !pawn_live(actor, world)) return nullptr;
        auto* replicates = field<U::FBoolProperty>(actor->GetClassPrivate(), STR("bReplicates"));
        auto* audio = object_field(actor, STR("Audio"));
        return replicates && !replicates->GetPropertyValueInContainer(actor) &&
            exact(audio, audio_class) && owner(audio) == actor ? audio : nullptr;
    }

    void stop_siren(SirenEntry& entry, U::UWorld* world)
    {
        auto* actor = static_cast<U::AActor*>(entry.actor.Get());
        auto* audio = entry.audio.Get();
        auto* sound = entry.sound.Get();
        entry.audio = U::FWeakObjectPtr{};
        entry.sound = U::FWeakObjectPtr{};
        if (!sound || !audio || siren_audio(actor, world) != audio || object_field(audio, STR("Sound")) != sound) return;
        no_arg(audio, STR("/Script/Engine.AudioComponent:Stop"));
        auto* indicator = object_field(actor, STR("FX_MineBlink_Converted"));
        if (exact(indicator, niagara_class) && owner(indicator) == actor)
            no_arg(indicator, STR("/Script/Engine.ActorComponent:Deactivate"));
    }

    void clear_sirens(U::UWorld* world)
    {
        auto* tracked_world = static_cast<U::UWorld*>(sirens.world.Get());
        if (world && tracked_world != world) return;
        if (!live(tracked_world))
        {
            sirens = {};
            return;
        }
        for (auto& entry : sirens.sources)
        {
            try { stop_siren(entry, tracked_world); }
            catch (const std::exception&) {}
        }
    }

    bool extinguish(Entry& entry, U::UWorld* world)
    {
        auto* component = entry.flash.Get();
        auto* pawn = static_cast<U::AActor*>(entry.pawn.Get());
        if (exact(component, direction_class) && pawn_live(pawn, world) && owner(component) == pawn)
        {
            // Both ways to shut off the light are independent of component destruction.
            try { visibility(component, false); }
            catch (const std::exception&) {}
            try { scalar<U::FFloatProperty>(entry.flash.Get(), intensity_set, STR("NewIntensity"), 0.0f); }
            catch (const std::exception&) {}
            try { destroy(entry.flash.Get(), pawn); }
            catch (const std::exception&) {}
            component = entry.flash.Get();
            if (live(component) && visible(component))
            {
                auto* intensity = field<U::FFloatProperty>(component->GetClassPrivate(), STR("Intensity"));
                if (!intensity || intensity->GetPropertyValueInContainer(component) != 0.0f) return false;
            }
        }
        entry.flash = U::FWeakObjectPtr{};
        return true;
    }

    bool finish(Entry& entry, U::UWorld* world)
    {
        const bool dark = extinguish(entry, world);
        for (auto& reference : entry.particles)
        {
            auto* particle = reference.Get();
            if (exact(particle, niagara_class))
            {
                no_arg(particle, STR("/Script/Engine.ActorComponent:Deactivate"));
                if (auto* actor = live(particle) ? owner(particle) : nullptr; pawn_live(actor, world))
                    destroy(particle, actor);
            }
            reference = U::FWeakObjectPtr{};
        }
        auto* sound = entry.audio.Get();
        if (exact(sound, audio_class)) no_arg(sound, STR("/Script/Engine.AudioComponent:Stop"));
        entry.audio = U::FWeakObjectPtr{};
        return dark;
    }

    bool retire(Entry& entry)
    {
        auto* world = static_cast<U::UWorld*>(entry.world.Get());
        if (live(world))
        {
            entry.expires = {};
            try
            {
                if (!finish(entry, world)) return false;
            }
            catch (const std::exception&) { return false; }
        }
        entry = {};
        return true;
    }

    void clear_flashes(U::UWorld* world)
    {
        for (auto& entry : entries)
            if (!world || entry.world.Get() == world) retire(entry);
    }

    U::UObject* asset(const U::TCHAR* path, const U::TCHAR* type, bool verify_cooked_class = false)
    {
        if (auto* loaded = find(path); exact(loaded, type)) return loaded;
        auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!valid(object) || object->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
            return nullptr;
        auto* registry = static_cast<U::UAssetRegistry*>(object);
        auto record = registry->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
        if (record.PackageName().IsNone()) return nullptr;
        if (verify_cooked_class)
        {
            const auto* expected = find<U::UClass>(type);
            const auto* package = expected ? expected->GetOuterPrivate() : nullptr;
            const auto& cooked_class = record.AssetClassPath();
            if (!package || cooked_class.GetPackageName() != package->GetFName() ||
                cooked_class.GetAssetName() != expected->GetFName()) return nullptr;
        }
        auto* loaded = U::UAssetRegistryHelpers::GetAsset(record);
        return exact(loaded, type) && loaded->GetPathName() == path ? loaded : nullptr;
    }

    bool pose(U::UObject* component, const Vector& point, const Vector& rotation)
    {
        constexpr auto hit_offset = 0x38, hit_size = 0xf8;
        const Call call{component, STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation"), 5, 0x131};
        auto* hit = call.parameter<U::FStructProperty>(STR("SweepHitResult"), hit_offset, hit_size);
        if (!call.structure(STR("NewLocation"), 0, sizeof(Vector), vector_type) ||
            !call.structure(STR("NewRotation"), 0x18, sizeof(Vector), rotation_type) ||
            !hit || hit->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) ||
            !hit->HasAnyPropertyFlags(U::CPF_OutParm) ||
            !call.boolean(STR("bSweep"), 0x30) || !call.boolean(STR("bTeleport"), 0x130)) return false;
        alignas(16) std::array<std::byte, 0x140> args{};
        hit->InitializeValue_InContainer(args.data());
        const auto reset = [hit](std::byte* data) { hit->DestroyValue_InContainer(data); };
        const std::unique_ptr<std::byte, decltype(reset)> guard{args.data(), reset};
        std::memcpy(args.data(), point.data(), sizeof(point));
        std::memcpy(args.data() + 0x18, rotation.data(), sizeof(rotation));
        args[0x130] = std::byte{1};
        component->ProcessEvent(call.function, args.data());
        return true;
    }

    bool add_flash(Entry& entry, U::AActor* pawn, Vector point, const Vector& rotation, U::UClass* type)
    {
        struct Add
        {
            U::UClass* type;
            Byte manual{};
            U::FTransform_As500Plus relative;
            Byte deferred{1};
            U::UObject* result{};
        };
        struct Finish { U::UObject* component; Byte manual{}; U::FTransform_As500Plus relative; };
        static_assert(offsetof(Add, relative) == 0x10 && offsetof(Add, result) == 0x78);
        static_assert(offsetof(Finish, relative) == 0x10);
        const Call begin{pawn, STR("/Script/Engine.Actor:AddComponentByClass"), 5, 0x80};
        const Call register_component{pawn, STR("/Script/Engine.Actor:FinishAddComponent"), 3, 0x70};
        const auto* component_type = begin.parameter<U::FClassProperty>(STR("Class"), 0, sizeof(void*));
        if (!component_type || component_type->GetMetaClass().Get() != find<U::UClass>(component_class) ||
            !begin.boolean(STR("bManualAttachment"), 8) || !begin.boolean(STR("bDeferredFinish"), 0x70) ||
            !begin.structure(STR("RelativeTransform"), 0x10, 0x60, transform_type) ||
            !begin.object(STR("ReturnValue"), 0x78, component_class, true) ||
            !register_component.object(STR("Component"), 0, component_class) ||
            !register_component.boolean(STR("bManualAttachment"), 8) ||
            !register_component.structure(STR("RelativeTransform"), 0x10, 0x60, transform_type)) return false;
        point[2] += 5000.0;
        Add args{type};
        args.relative = U::FTransform{U::FQuat(0, 0, 0, 1), U::FVector(point[0], point[1], point[2]), U::FVector(1, 1, 1)};
        pawn->ProcessEvent(begin.function, &args);
        auto* component = args.result;
        if (!exact(component, direction_class) || component->GetOuterPrivate() != pawn || owner(component) != pawn) return false;
        entry.flash = component;
        if (!visibility(component, false)) return false;
        const Call absolute{component, STR("/Script/Engine.SceneComponent:SetAbsolute"), 3, 3};
        auto* priority = field<U::FIntProperty>(type, STR("ForwardShadingPriority"));
        if (!absolute.boolean(STR("bNewAbsoluteLocation"), 0) || !absolute.boolean(STR("bNewAbsoluteRotation"), 1) ||
            !absolute.boolean(STR("bNewAbsoluteScale"), 2) || !priority ||
            !scalar<U::FByteProperty>(component, STR("/Script/Engine.SceneComponent:SetMobility"), STR("NewMobility"), Byte{2}))
            return false;
        std::array<Byte, 3> absolute_args{1, 1, 1};
        component->ProcessEvent(absolute.function, absolute_args.data());
        // Values from the cooked LightningBolt_BP directional light template.
        priority->SetPropertyValueInContainer(component, 100);
        if (!scalar<U::FBoolProperty>(component, STR("/Script/Engine.DirectionalLightComponent:SetAtmosphereSunLight"),
                STR("bNewValue"), Byte{0}) ||
            !scalar<U::FBoolProperty>(component, STR("/Script/Engine.LightComponent:SetUseTemperature"), STR("bNewValue"), Byte{1}) ||
            !scalar<U::FFloatProperty>(component, STR("/Script/Engine.LightComponent:SetTemperature"), STR("NewTemperature"), 8065.5996f) ||
            !scalar<U::FFloatProperty>(component, intensity_set, STR("NewIntensity"), 6.0f) ||
            !scalar<U::FBoolProperty>(component, STR("/Script/Engine.LightComponentBase:SetCastShadows"), STR("bNewValue"), Byte{0}))
            return false;
        Finish completed{component, 0, args.relative};
        pawn->ProcessEvent(register_component.function, &completed);
        if (!live(component) || owner(component) != pawn || !pose(component, point, rotation)) return false;
        return visibility(component, true) && visible(component);
    }

    U::UObject* add_effect(U::AActor* pawn, U::UObject* effect, const Vector& position,
        const Vector& rotation = {}, const Vector& scale = {1, 1, 1}, bool auto_activate = true)
    {
        auto* library = find(STR("/Script/Niagara.Default__NiagaraFunctionLibrary"));
        const Call call{library, STR("/Script/Niagara.NiagaraFunctionLibrary:SpawnSystemAtLocation"), 10, 0x68, true};
        const auto* pool = call.parameter<U::FEnumProperty>(STR("PoolingMethod"), 0x5a, 1);
        if (!call.object(STR("WorldContextObject"), 0, object_class) || !call.object(STR("SystemTemplate"), 8, system_class) ||
            !call.structure(STR("Location"), 0x10, 0x18, vector_type) || !call.structure(STR("Rotation"), 0x28, 0x18, rotation_type) ||
            !call.structure(STR("Scale"), 0x40, 0x18, vector_type) || !call.boolean(STR("bAutoDestroy"), 0x58) ||
            !call.boolean(STR("bAutoActivate"), 0x59) || !pool ||
            pool->GetEnum().Get() != find<U::UEnum>(STR("/Script/Niagara.ENCPoolMethod")) ||
            !call.boolean(STR("bPreCullCheck"), 0x5b) || !call.object(STR("ReturnValue"), 0x60, niagara_class, true))
            return nullptr;
        struct Args
        {
            U::UObject* context;
            U::UObject* effect;
            Vector point, rotation{}, scale{1, 1, 1};
            Byte autodestroy{1}, active{1}, pool{}, cull{1};
            U::UObject* result{};
        } args{pawn, effect, position, rotation, scale};
        static_assert(sizeof(Args) == 0x68 && offsetof(Args, result) == 0x60);
        args.active = auto_activate;
        args.cull = auto_activate;
        library->ProcessEvent(call.function, &args);
        return exact(args.result, niagara_class) ? args.result : nullptr;
    }

    U::UObject* add_sound(U::AActor* pawn, U::UObject* sound, const Vector& position,
        const Vector& rotation = {}, float volume = 1.0f, U::UObject* attenuation = nullptr,
        U::UObject* concurrency = nullptr)
    {
        auto* library = find(STR("/Script/Engine.Default__GameplayStatics"));
        const Call call{library, STR("/Script/Engine.GameplayStatics:SpawnSoundAtLocation"), 11, 0x70, true};
        if (!call.object(STR("WorldContextObject"), 0, object_class) ||
            !call.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) ||
            !call.structure(STR("Location"), 0x10, 0x18, vector_type) || !call.structure(STR("Rotation"), 0x28, 0x18, rotation_type) ||
            !call.real(STR("VolumeMultiplier"), 0x40) || !call.real(STR("PitchMultiplier"), 0x44) ||
            !call.real(STR("StartTime"), 0x48) || !call.object(STR("AttenuationSettings"), 0x50, STR("/Script/Engine.SoundAttenuation")) ||
            !call.object(STR("ConcurrencySettings"), 0x58, STR("/Script/Engine.SoundConcurrency")) ||
            !call.boolean(STR("bAutoDestroy"), 0x60) || !call.object(STR("ReturnValue"), 0x68, audio_class, true))
            return nullptr;
        struct Args
        {
            U::UObject* context;
            U::UObject* sound;
            Vector point, rotation{};
            float volume{1}, pitch{1}, start{};
            U::UObject *attenuation{}, *concurrency{};
            Byte autodestroy{1};
            U::UObject* result{};
        } args{pawn, sound, position, rotation, volume, 1.0f, 0.0f, attenuation, concurrency};
        static_assert(sizeof(Args) == 0x70 && offsetof(Args, result) == 0x68);
        library->ProcessEvent(call.function, &args);
        return exact(args.result, audio_class) ? args.result : nullptr;
    }

    void set_audio_parameter(U::UObject* audio, const U::TCHAR* name, float value)
    {
        const Call call{audio, STR("/Script/Engine.AudioComponent:SetFloatParameter"), 2, 12};
        if (!call.parameter<U::FNameProperty>(STR("InName"), 0, 8) || !call.real(STR("InFloat"), 8)) return;
        struct Args { U::FName name; float value; };
        static_assert(offsetof(Args, value) == 8);
        Args args{U::FName{name, U::FNAME_Add}, value};
        audio->ProcessEvent(call.function, &args);
    }

    void set_distance(U::UObject* audio, U::AActor* pawn, const Vector& point)
    {
        auto from = pawn->K2_GetActorLocation();
        const auto distance = std::hypot(from.GetX() - point[0], from.GetY() - point[1], from.GetZ() - point[2]);
        if (std::isfinite(distance)) set_audio_parameter(audio, STR("Distance"), static_cast<float>(distance));
    }

    light::Playback play(U::UWorld* world, U::AActor* pawn, std::string_view visit, std::uint64_t serial,
                const Vector& position, const Vector& rotation, std::string_view native_map = {})
    {
        if (receipt.world.Get() != world || receipt.visit != visit)
        {
            clear_flashes(nullptr);
            receipt = {world, std::string{visit}, 0};
        }
        if (serial <= receipt.serial) return {"duplicate"};
        const U::FWeakObjectPtr live_pawn{pawn};
        const U::FWeakObjectPtr live_world{world};
        const U::FWeakObjectPtr strike_asset{asset(strike_path, system_class)};
        const U::FWeakObjectPtr blast_asset{asset(blast_path, system_class)};
        const U::FWeakObjectPtr thunder_asset{asset(thunder_path, STR("/Script/MetasoundEngine.MetaSoundSource"))};
        auto* strike = strike_asset.Get();
        auto* blast = blast_asset.Get();
        auto* thunder = thunder_asset.Get();
        auto* type = find<U::UClass>(direction_class);
        if (!strike || !blast || !thunder || !type) return {"guest_weather_lightning_assets_unavailable"};
        if (live_world.Get() != world || live_pawn.Get() != pawn || !pawn_live(pawn, world) ||
            (!native_map.empty() && !silverfish::native_guest_world_view::has_lease(world, visit, native_map)))
            return {"guest_weather_lightning_scope_unavailable"};

        const auto now = Clock::now();
        auto slot = std::ranges::find_if(entries, [](const auto& entry) { return !entry.world.Get(); });
        if (slot == entries.end())
        {
            auto oldest = std::ranges::min_element(entries, {}, &Entry::expires);
            if (!retire(*oldest)) return {"guest_weather_lightning_playback_capacity"};
            slot = oldest;
        }
        // Consume the serial before presenting any effect. A partial effect never replays the cue.
        receipt.serial = serial;
        light::Playback result{"played", {}, true};
        *slot = {world, pawn, {}, {}, {}, now + flash_lifetime, now + cue_lifetime};
        try { result.flags[0] = add_flash(*slot, pawn, position, rotation, type); }
        catch (const std::exception&) {}
        if (!result.flags[0])
        {
            try { extinguish(*slot, world); }
            catch (const std::exception&) {}
        }
        for (const auto& [index, effect] : std::array{std::pair{0, strike}, std::pair{1, blast}})
        {
            try
            {
                if (auto* particle = add_effect(pawn, effect, position))
                {
                    result.flags[index + 1] = true;
                    slot->particles[index] = particle;
                }
            }
            catch (const std::exception&) {}
        }
        try
        {
            if (auto* audio = add_sound(pawn, thunder, position))
            {
                result.flags[3] = true;
                slot->audio = audio;
                set_distance(audio, pawn, position);
            }
        }
        catch (const std::exception&) {}
        return result;
    }

    bool cue_ready()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables() &&
            tick_hook != H::ERROR_ID && travel_hook != H::ERROR_ID;
    }

    bool call_siren(U::AActor* actor, U::UObject* sound, double remaining)
    {
        auto* function = actor->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("StormSiren"), U::FNAME_Find});
        if (!live(function) || function->GetOuterPrivate() != actor->GetClassPrivate() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            function->GetNumParms() != 2 || function->GetParmsSize() != 16)
            return false;
        auto* cue = field<U::FObjectProperty>(function, STR("NewSound"));
        auto* time = field<U::FDoubleProperty>(function, STR("Time"));
        const auto input = [](const U::FProperty* property, int offset, int size) {
            return property && property->GetOffset_Internal() == offset && property->GetSize() == size &&
                property->HasAnyPropertyFlags(U::CPF_Parm) && !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm);
        };
        if (!input(cue, 0, sizeof(void*)) || !input(time, 8, sizeof(double))) return false;
        auto* sound_type = cue->GetPropertyClass().Get();
        if (!sound_type || (sound_type != find<U::UClass>(sound_cue_class) &&
            sound_type != find<U::UClass>(STR("/Script/Engine.SoundBase")))) return false;
        struct Inputs { U::UObject* sound; double time; } args{sound, remaining};
        static_assert(sizeof(Inputs) == 16);
        actor->ProcessEvent(function, &args);
        return true;
    }

    constexpr const char* siren_scope_unavailable = "guest_weather_siren_scope_unavailable";
    constexpr const char* siren_played = "stock weather siren played";
    constexpr const char* siren_duplicate = "weather siren already played";

    const char* play_siren(U::UWorld* world, std::string_view visit, std::string_view map, std::uint64_t serial,
                          std::string_view source, int cue, double remaining)
    {
        if (sirens.world.Get() != world || sirens.visit != visit)
        {
            clear_sirens(nullptr);
            sirens = {world, std::string{visit}, {}};
        }
        auto* actor = silverfish::native_zone::find_level_actor(world, source);
        auto* audio = siren_audio(actor, world);
        if (!audio || !actor->HasAnyFlags(U::RF_WasLoaded)) return "guest_weather_siren_actor_unavailable";
        auto matching = std::ranges::find_if(sirens.sources, [actor](const auto& entry) { return entry.actor.Get() == actor; });
        if (matching != sirens.sources.end() && serial <= matching->serial) return siren_duplicate;
        if (matching == sirens.sources.end())
            matching = std::ranges::find_if(sirens.sources, [](const auto& entry) { return !entry.actor.Get(); });
        if (matching == sirens.sources.end())
            matching = std::ranges::find_if(sirens.sources, [](const auto& entry) {
                auto* sound = entry.sound.Get();
                return !sound || object_field(entry.audio.Get(), STR("Sound")) != sound;
            });
        if (matching == sirens.sources.end()) return "guest_weather_siren_playback_capacity";

        const U::FWeakObjectPtr original_actor{actor}, original_audio{audio};
        auto* sound = asset(siren_assets[static_cast<std::size_t>(cue) - 1], sound_cue_class);
        if (!sound) return "guest_weather_siren_sound_unavailable";
        if (!silverfish::native_guest_world_view::has_lease(world, visit, map) || original_actor.Get() != actor ||
            original_audio.Get() != audio || siren_audio(actor, world) != audio)
            return siren_scope_unavailable;
        if (object_field(audio, STR("Sound")) == sound)
        {
            if (matching->actor.Get() != actor) *matching = {actor};
            matching->serial = serial;
            return siren_duplicate;
        }
        const U::FWeakObjectPtr original_sound{sound};
        if (!call_siren(actor, sound, remaining) || original_actor.Get() != actor || original_audio.Get() != audio ||
            original_sound.Get() != sound || siren_audio(actor, world) != audio ||
            object_field(audio, STR("Sound")) != sound)
            return "guest_weather_siren_playback_unverified";
        *matching = {actor, audio, sound, serial};
        return siren_played;
    }

    void tick(U::UEngine* engine)
    {
        if (std::ranges::none_of(entries, [](const auto& entry) { return entry.world.Get(); })) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (!world && source_cli()) world = source_viewport_world(engine);
        const auto now = Clock::now();
        for (auto& entry : entries)
        {
            auto* tracked_world = static_cast<U::UWorld*>(entry.world.Get());
            if (!tracked_world) continue;
            if (!live(tracked_world) || (world && world != tracked_world) || now >= entry.expires || !entry.pawn.Get())
            {
                retire(entry);
                continue;
            }
            try { if (entry.flash.Get() && now >= entry.flash_until) extinguish(entry, tracked_world); }
            catch (const std::exception&) {} // Keep the lease so the next tick can retry cleanup.
        }
    }

    int play_lua(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const auto refuse = [stack](const char* reason) {
            lua_pushnil(stack);
            lua_pushstring(stack, reason);
            return 2;
        };
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() ||
            tick_hook == H::ERROR_ID || travel_hook == H::ERROR_ID || lua_gettop(stack) != 11 ||
            !luaL_testudata(stack, 1, "UWorld") || !luaL_testudata(stack, 2, "AActor") ||
            lua_type(stack, 3) != LUA_TSTRING || lua_type(stack, 4) != LUA_TSTRING || !lua_isinteger(stack, 5))
            return refuse("guest_weather_lightning_scope_unavailable");
        const auto map = std::string_view{lua_tostring(stack, 3), lua_rawlen(stack, 3)};
        const auto visit = std::string_view{lua_tostring(stack, 4), lua_rawlen(stack, 4)};
        const auto serial = lua_tointeger(stack, 5);
        if (serial < 1 || serial >= (std::int64_t{1} << 53)) return refuse("guest_weather_lightning_scope_unavailable");
        std::array<double, 6> values;
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            int numeric{};
            const auto value = lua_tonumberx(stack, static_cast<int>(index) + 6, &numeric);
            if (!numeric || !std::isfinite(value) || std::abs(value) > (index < 3 ? 10000000.0 : 360.0))
                return refuse("guest_weather_lightning_scope_unavailable");
            values[index] = value;
        }
        auto* world = lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object();
        auto* pawn = lua.get_userdata<RC::LuaType::AActor>(2, true).get_remote_cpp_object();
        try
        {
            const auto seat = silverfish::native_guest_join::clock_seat(world, visit, map);
            if (seat ? seat->pawn != pawn : !source_guest(world, pawn, map))
                return refuse("guest_weather_lightning_scope_unavailable");
            const auto result = play(world, pawn, visit, static_cast<std::uint64_t>(serial),
                                     {values[0], values[1], values[2]}, {values[3], values[4], values[5]});
            if (!result.played && std::string_view{result.status} != "duplicate") return refuse(result.status);
            lua_pushstring(stack, result.status);
            if (!result.played) return 1;
            for (const bool flag : result.flags) lua_pushinteger(stack, flag ? 1 : 0);
            return 5;
        }
        catch (const std::exception&)
        {
            return refuse("guest_weather_lightning_native_unavailable");
        }
    }

    int clear_lua(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || lua_gettop(stack) != 1 || !luaL_testudata(stack, 1, "UWorld")) return 0;
        try { clear_flashes(lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object()); }
        catch (const std::exception&) {}
        return 0;
    }
}

namespace
{
    struct StarburstCharge
    {
        U::FWeakObjectPtr world, component;
        Vector point{};
        Clock::time_point expires{};
    };

    thread_local std::array<StarburstCharge, 12> starburst_charges;

    void retire_charge(StarburstCharge& charge)
    {
        auto* component = charge.component.Get();
        if (exact(component, niagara_class) && component->GetWorld() == charge.world.Get())
        {
            no_arg(component, STR("/Script/Engine.ActorComponent:Deactivate"));
            if (charge.component.Get() == component) destroy(component, owner(component));
        }
        charge = {};
    }
}

void silverfish::stock_explosion_cue::maintain_charges(U::UWorld* world)
{
    if (!U::IsInGameThreadRaw()) return;
    const auto now = Clock::now();
    for (auto& charge : starburst_charges)
        if (charge.world.Get() != world || charge.expires <= now) retire_charge(charge);
}

unsigned silverfish::stock_explosion_cue::play(U::AActor* pawn, const Media& media, const Vector& point,
    double scale, double volume, bool verify_cooked_class, unsigned completed_effects)
{
    if (!U::IsInGameThreadRaw() || !live(pawn)) return {};
    using native_weapon_cues::Effect;
    const bool want_particles = media.particle && !(completed_effects & Effect::particles);
    const bool want_sound = media.sound && volume > 0 && !(completed_effects & Effect::audio);
    const U::FWeakObjectPtr seat{pawn};
    const U::FWeakObjectPtr visual{want_particles ? asset(media.particle, system_class, verify_cooked_class) : nullptr};
    const U::FWeakObjectPtr sound_asset{want_sound ? asset(media.sound, media.sound_class, verify_cooked_class) : nullptr};
    auto* falloff = want_sound && media.falloff
        ? asset(media.falloff, STR("/Script/Engine.SoundAttenuation"), verify_cooked_class) : nullptr;
    if (seat.Get() != pawn) return {};
    auto* world = pawn->GetWorld();
    if (media.kind == "charge" || media.kind == "blast")
    {
        maintain_charges(world);
        for (auto& charge : starburst_charges)
            if (charge.world.Get() == world &&
                std::hypot(charge.point[0] - point[0], charge.point[1] - point[1], charge.point[2] - point[2]) < 3)
                retire_charge(charge);
    }
    const auto play_audio = [&]() -> bool {
        auto* source = sound_asset.Get();
        if (!source || (media.falloff && !falloff) || volume <= 0) return false;
        auto* audio = add_sound(pawn, source, point, {}, static_cast<float>(volume), falloff);
        if (!audio) return false;
        if (media.falloff) set_distance(audio, pawn, point);
        return true;
    };
    unsigned played{};
    if (auto* sound = sound_asset.Get(); media.prop_break && sound)
    {
        // The SoundCue is a one-shot and can play while the particle is unavailable.
        auto* statics = silverfish::weather_reflection::find(STR("/Script/Engine.Default__GameplayStatics"));
        silverfish::weather_reflection::Call play{
            statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (play.object(STR("WorldContextObject"), 0, object_class) &&
            play.object(STR("Sound"), 8, STR("/Script/Engine.SoundBase")) &&
            play.structure(STR("Location"), 0x10, sizeof(Vector), vector_type) &&
            play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) &&
            play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float)) &&
            play.object(STR("AttenuationSettings"), 0x50, STR("/Script/Engine.SoundAttenuation")))
        {
            play.copy_at(0, static_cast<U::UObject*>(pawn));
            play.copy_at(8, sound);
            play.copy_at(0x10, point);
            play.copy_at(0x40, static_cast<float>(volume));
            play.copy_at(0x44, 1.f);
            play.copy_at(0x50, falloff);
            play.invoke(statics);
            played |= Effect::audio;
            if (seat.Get() != pawn) return played;
        }
    }
    if (auto* effect = visual.Get())
        if (auto* result = add_effect(pawn, effect, point, {}, {scale, scale, scale}))
        {
            played |= native_weapon_cues::Effect::particles;
            if (media.kind == "charge")
            {
                const auto oldest = std::ranges::min_element(starburst_charges, {}, &StarburstCharge::expires);
                retire_charge(*oldest);
                *oldest = {world, result, point, Clock::now() + std::chrono::seconds{3}};
            }
        }
    if (!media.prop_break && seat.Get() == pawn && play_audio()) played |= native_weapon_cues::Effect::audio;
    return played;
}

unsigned silverfish::stock_explosion_cue::play_grenade(U::AActor* pawn, const GrenadeMedia& media, const Vector& point,
    double scale, double volume)
{
    const auto particle = RC::to_wstring(media.particle);
    const auto sound = RC::to_wstring(media.sound);
    const auto falloff = RC::to_wstring(media.falloff);
    const Media cue{authored_grenade.kind, media.particle == "-" ? nullptr : particle.c_str(),
        media.sound == "-" ? nullptr : sound.c_str(), media.falloff == "-" ? nullptr : falloff.c_str(),
        grenade_sound_class(media.sound_type)};
    return play(pawn, cue, point, scale, volume, true);
}

unsigned silverfish::stock_explosion_cue::play_glass(U::AActor* pawn, const Media& media, const Vector& point,
    const GlassShape& shape)
{
    if (!U::IsInGameThreadRaw() || !live(pawn) || media.kind != "glassthread") return 0;
    namespace engine = silverfish::weather_reflection;
    const U::FWeakObjectPtr seat{pawn};
    const U::FWeakObjectPtr visual{asset(media.particle, system_class)};
    const U::FWeakObjectPtr sound{asset(media.sound, media.sound_class)};
    auto* falloff = asset(media.falloff, STR("/Script/Engine.SoundAttenuation"));
    if (seat.Get() != pawn) return 0;
    unsigned played{};
    if (auto* system = visual.Get())
        if (auto* component = add_effect(pawn, system, point, shape.rotation, {1, 1, 1}, false))
        {
            constexpr std::size_t value_offset = sizeof(U::FName);
            engine::Call length{component, STR("/Script/Engine.FXSystemComponent:SetFloatParameter"), 2,
                value_offset + sizeof(float)};
            engine::Call break_point{component, STR("/Script/Engine.FXSystemComponent:SetVectorParameter"), 2,
                value_offset + sizeof(Vector)};
            engine::Call activate{component, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
            const U::FName length_name{STR("User.Length"), U::FNAME_Find};
            const U::FName break_name{STR("User.BreakPoint"), U::FNAME_Find};
            if (!length_name.IsNone() && !break_name.IsNone() &&
                length.param<U::FNameProperty>(STR("ParameterName"), 0, value_offset) &&
                length.param<U::FFloatProperty>(STR("Param"), value_offset, sizeof(float)) &&
                break_point.param<U::FNameProperty>(STR("ParameterName"), 0, value_offset) &&
                break_point.structure(STR("Param"), value_offset, sizeof(Vector), vector_type) &&
                activate.set_bool(STR("bReset"), 0, true))
            {
                length.copy_at(0, length_name);
                length.copy_at(value_offset, static_cast<float>(shape.length));
                break_point.copy_at(0, break_name);
                break_point.copy_at(value_offset, shape.break_point);
                length.invoke(component);
                break_point.invoke(component);
                activate.invoke(component);
                played |= native_weapon_cues::Effect::particles;
            }
            else destroy(component, owner(component));
        }
    if (seat.Get() == pawn && sound.Get() && falloff)
        if (auto* audio = add_sound(pawn, sound.Get(), point, {}, 1.f, falloff))
        {
            set_distance(audio, pawn, point);
            played |= native_weapon_cues::Effect::audio;
        }
    return played;
}

unsigned silverfish::native_weapon_cues::play(U::AActor* pawn, std::string_view weapon,
    const Vector& point, const Vector& rotation, double scale, double volume, double pitch_shift)
{
    if (!U::IsInGameThreadRaw() || !live(pawn)) return {};
    constexpr auto attenuation_type = STR("/Script/Engine.SoundAttenuation");
    if (weapon == "dry")
    {
        auto* sound = asset(STR("/Game/Assets/Sounds/CUEs/Weapon_Cues/Reload_Cues/TriggerClick_Cue.TriggerClick_Cue"),
            sound_cue_class);
        auto* attenuation = asset(STR("/Game/Assets/Sounds/SoundClasses/SmallSound_Attenuation.SmallSound_Attenuation"),
            attenuation_type);
        return (sound ? Effect::sound : 0u) |
            (sound && attenuation && add_sound(pawn, sound, point, {}, 1.0f, attenuation) ? Effect::audio : 0u);
    }
    if (!content_paths::item_class(weapon, 160)) return {};
    auto* type = find<U::UClass>(RC::to_wstring(weapon).c_str());
    auto* root = find<U::UClass>(STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C"));
    auto* turret_root = find<U::UClass>(STR("/Game/Classes/NPCs/NPC_Assets/Turret_Master_BP.Turret_Master_BP_C"));
    const bool turret = live(type) && turret_root && type->IsChildOf(turret_root);
    if (!turret && (!live(type) || !root || !type->IsChildOf(root))) return {};
    auto* defaults = type->GetClassDefaultObject().Get();
    if (!valid(defaults)) return {};
    const auto member = [defaults](const U::TCHAR* name) {
        auto* property = field<U::FObjectProperty>(defaults->GetClassPrivate(), name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(defaults)) : nullptr;
    };
    auto* effect = member(STR("MuzzleFlash"));
    const bool particles = scale > 0 && exact(effect, system_class) &&
        add_effect(pawn, effect, point, rotation, {scale, scale, scale});
    auto* sound = member(STR("FireSound"));
    auto* sound_type = find<U::UClass>(STR("/Script/Engine.SoundBase"));
    const bool has_sound = live(sound) && sound_type && sound->IsA(sound_type);
    bool heard{};
    if (volume > 0 && has_sound)
    {
        auto* attenuation = asset(STR("/Game/Assets/Sounds/SoundClasses/Weapon_Attenuation.Weapon_Attenuation"),
            attenuation_type);
        auto* concurrency = member(STR("Concurrency Settings"));
        if (turret)
            concurrency = asset(STR("/Game/Assets/Sounds/SoundClasses/Weapons_SoundConcurrency.Weapons_SoundConcurrency"),
                STR("/Script/Engine.SoundConcurrency"));
        if (!exact(concurrency, STR("/Script/Engine.SoundConcurrency"))) concurrency = nullptr;
        if (attenuation)
            if (auto* audio = add_sound(pawn, sound, point, rotation, static_cast<float>(volume), attenuation, concurrency))
            {
                set_distance(audio, pawn, point);
                set_audio_parameter(audio, STR("PitchShift"), static_cast<float>(pitch_shift));
                heard = true;
            }
    }
    return (particles ? Effect::particles : 0u) | (heard ? Effect::audio : 0u) | (has_sound ? Effect::sound : 0u);
}

bool silverfish::native_weapon_cues::play_throw_sound(U::AActor* pawn, U::UObject* sound, const Vector& point)
{
    if (!U::IsInGameThreadRaw() || !live(pawn) || !live(sound)) return false;
    constexpr auto sound_type = STR("/Script/Engine.SoundBase");
    auto* base = find<U::UClass>(sound_type);
    auto* statics = find(STR("/Script/Engine.Default__GameplayStatics"));
    silverfish::weather_reflection::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
    if (!base || !sound->IsA(base) || !play.object(STR("WorldContextObject"), 0, object_class) ||
        !play.object(STR("Sound"), 8, sound_type) || !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_type) ||
        !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
        !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float))) return false;
    play.copy_at(0, static_cast<U::UObject*>(pawn));
    play.copy_at(8, sound);
    play.copy_at(0x10, point);
    play.copy_at(0x40, 1.f);
    play.copy_at(0x44, 1.f);
    play.invoke(statics);
    return true;
}

bool silverfish::native_weapon_cues::play_throw_sound(U::AActor* pawn, std::string_view path, const Vector& point)
{
    if (!U::IsInGameThreadRaw() || !live(pawn) || !content_paths::asset(path, 192)) return false;
    const U::FWeakObjectPtr seat{pawn};
    const auto exact_path = RC::to_wstring(path);
    auto* sound = find(exact_path.c_str());
    if (!sound)
    {
        for (const auto* type : {sound_cue_class, STR("/Script/Engine.SoundWave"), STR("/Script/MetasoundEngine.MetaSoundSource")})
            if ((sound = asset(exact_path.c_str(), type, true))) break;
    }
    return seat.Get() == pawn && play_throw_sound(pawn, sound, point);
}

bool silverfish::native_weapon_cues::play_impact(U::AActor* pawn, std::string_view path, const Vector& point, bool npc)
{
    if (!U::IsInGameThreadRaw() || !live(pawn) || !path.starts_with("/Game/Assets/Sounds/") ||
        !content_paths::asset(path, 192)) return false;
    const auto exact_path = RC::to_wstring(path);
    const U::FWeakObjectPtr seat{pawn};
    auto* sound = find(exact_path.c_str());
    if (!sound)
    {
        asset(exact_path.c_str(), sound_cue_class);
        sound = find(exact_path.c_str());
    }
    if (!exact(sound, sound_cue_class) && !exact(sound, STR("/Script/Engine.SoundWave")) &&
        !exact(sound, STR("/Script/MetasoundEngine.MetaSoundSource"))) return false;
    const U::FWeakObjectPtr source{sound};
    auto* attenuation = npc ? asset(STR("/Game/Assets/Sounds/SoundClasses/Default_Attenuation.Default_Attenuation"),
                                    STR("/Script/Engine.SoundAttenuation")) : nullptr;
    if (seat.Get() != pawn || source.Get() != sound || (npc && !attenuation)) return false;
    auto* audio = add_sound(pawn, sound, point, {}, 1.0f, attenuation);
    if (!audio) return false;
    set_distance(audio, pawn, point);
    return true;
}

light::Playback light::play_ordinary(U::UWorld* world, std::string_view visit, std::string_view map,
    std::uint64_t serial, const Vector& position, const Vector& rotation)
{
    constexpr auto unavailable = "guest_weather_lightning_scope_unavailable";
    const auto within = [](const Vector& values, double limit) {
        return std::ranges::all_of(values, [limit](double value) { return std::isfinite(value) && std::abs(value) <= limit; });
    };
    if (!cue_ready() || !world || serial == 0 || serial >= (std::uint64_t{1} << 31) ||
        !within(position, 10000000.0) || !within(rotation, 360.0))
        return {unavailable};
    try
    {
        const auto seat = native_guest_join::clock_seat(world, visit, map);
        if (!seat || !native_guest_world_view::has_lease(world, visit, map)) return {unavailable};
        const auto result = play(world, seat->pawn, visit, serial, position, rotation, map);
        if (result.played)
        {
            receipt.map = map;
            receipt.position = position;
            receipt.rotation = rotation;
            receipt.flags = result.flags;
        }
        return result;
    }
    catch (const std::exception&)
    {
        return {"guest_weather_lightning_native_unavailable"};
    }
}

const char* light::play_siren_ordinary(U::UWorld* world, std::string_view visit, std::string_view map,
    std::uint64_t serial, std::string_view source, int cue, double remaining)
{
    if (!cue_ready() || !world || serial == 0 || serial >= (std::uint64_t{1} << 53) ||
        cue < 1 || cue > static_cast<int>(siren_assets.size()) || !std::isfinite(remaining) ||
        remaining < 0.2 || remaining > 120.0)
        return siren_scope_unavailable;
    try
    {
        if (!native_guest_join::clock_seat(world, visit, map) || !native_guest_world_view::has_lease(world, visit, map))
            return siren_scope_unavailable;
        return play_siren(world, visit, map, serial, source, cue, remaining);
    }
    catch (const std::exception&)
    {
        return "guest_weather_siren_native_unavailable";
    }
}

void light::clear_ordinary(U::UWorld* world)
{
    if (!U::IsInGameThreadRaw()) return;
    clear_flashes(world);
    clear_sirens(world);
}

std::string light::rows_ordinary(U::UWorld* world)
{
    if (!U::IsInGameThreadRaw() || !world || world != receipt.world.Get() || receipt.map.empty() ||
        !native_guest_world_view::has_lease(world, receipt.visit, receipt.map))
        return {};
    const auto flashes = std::ranges::count_if(entries, [world](const auto& entry) {
        return entry.world.Get() == world && entry.flash.Get();
    });
    const auto& point = receipt.position;
    const auto& angles = receipt.rotation;
    const auto& flags = receipt.flags;
    return std::format("native-weather-lightning-played\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:d}\t{:d}\t{:d}\t{:d}\n"
                       "native-weather-lightning-flashes\t{}\t{}\n", receipt.visit, receipt.serial,
        point[0], point[1], point[2], angles[0], angles[1], angles[2],
        static_cast<int>(flags[0]), static_cast<int>(flags[1]), static_cast<int>(flags[2]), static_cast<int>(flags[3]),
        receipt.visit, flashes);
}

void light::install_hooks()
{
    if (tick_hook != H::ERROR_ID || travel_hook != H::ERROR_ID) return;
    travel_hook = H::RegisterLoadMapPreCallback(
        [](auto& call, U::UEngine*, U::FWorldContext& context, U::FURL, U::UPendingNetGame*, U::FString&) {
            if (!U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
            auto* world = context.GetThisCurrentWorld().Get();
            try { native_guest_world_view::clear(world); }
            catch (const std::exception&) {}
            clear_ordinary(world);
        }, {false, true, module, STR("Retire guest lightning before stock travel")});
    if (travel_hook == H::ERROR_ID) return;
    tick_hook = H::RegisterEngineTickPostCallback(
        [](auto&, U::UEngine* engine, float, bool idle) {
            if (idle || !U::IsInGameThreadRaw()) return;
            try { tick(engine); }
            catch (const std::exception&) {}
        }, {false, true, module, STR("Expire the guest stock lightning presentation")});
    if (tick_hook == H::ERROR_ID)
    {
        H::UnregisterCallback(travel_hook);
        travel_hook = H::ERROR_ID;
    }
}

void light::uninstall_hooks()
{
    clear_ordinary(nullptr);
    if (tick_hook != H::ERROR_ID) H::UnregisterCallback(tick_hook);
    if (travel_hook != H::ERROR_ID) H::UnregisterCallback(travel_hook);
    tick_hook = travel_hook = H::ERROR_ID;
    entries = {};
    receipt = {};
    sirens = {};
}

void light::register_lua(Lua& lua)
{
    lua.register_function("SilverfishPlayNativeGuestLightning", play_lua);
    lua.register_function("SilverfishClearNativeGuestLightning", clear_lua);
}
