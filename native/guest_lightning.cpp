#include "guest_lightning.hpp"

#include "guest_join.hpp"
#include "interaction_input.hpp"
#include "session_observation.hpp"
#include "title_startup.hpp"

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
    using Flags = std::array<bool, 4>;
    using Byte = std::uint8_t;

    constexpr auto direction_class = STR("/Script/Engine.DirectionalLightComponent");
    constexpr auto component_class = STR("/Script/Engine.ActorComponent");
    constexpr auto actor_class = STR("/Script/Engine.Actor");
    constexpr auto object_class = STR("/Script/CoreUObject.Object");
    constexpr auto niagara_class = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto system_class = STR("/Script/Niagara.NiagaraSystem");
    constexpr auto audio_class = STR("/Script/Engine.AudioComponent");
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
    };

    struct Result { const char* status; Flags flags{}; bool played{}; };

    std::array<Entry, 8> entries;
    Receipt receipt;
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
            reference = U::FWeakObjectPtr{};
            if (!exact(particle, niagara_class)) continue;
            no_arg(particle, STR("/Script/Engine.ActorComponent:Deactivate"));
            if (auto* actor = live(particle) ? owner(particle) : nullptr; pawn_live(actor, world))
                destroy(particle, actor);
        }
        auto* sound = entry.audio.Get();
        entry.audio = U::FWeakObjectPtr{};
        if (exact(sound, audio_class)) no_arg(sound, STR("/Script/Engine.AudioComponent:Stop"));
        return dark;
    }

    void clear(U::UWorld* world)
    {
        if (!live(world)) return;
        for (auto& entry : entries)
        {
            if (entry.world.Get() != world) continue;
            entry.expires = {};
            if (finish(entry, world)) entry = {};
        }
    }

    U::UObject* asset(const U::TCHAR* path, const U::TCHAR* type)
    {
        if (auto* loaded = find(path); exact(loaded, type)) return loaded;
        auto* object = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!valid(object) || object->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
            return nullptr;
        auto* registry = static_cast<U::UAssetRegistry*>(object);
        auto record = registry->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
        auto* loaded = record.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(record);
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

    U::UObject* add_effect(U::AActor* pawn, U::UObject* effect, const Vector& position)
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
        } args{pawn, effect, position};
        static_assert(sizeof(Args) == 0x68 && offsetof(Args, result) == 0x60);
        library->ProcessEvent(call.function, &args);
        return exact(args.result, niagara_class) ? args.result : nullptr;
    }

    U::UObject* add_sound(U::AActor* pawn, U::UObject* sound, const Vector& position)
    {
        auto* library = find(STR("/Script/Engine.Default__GameplayStatics"));
        const Call call{library, STR("/Script/Engine.GameplayStatics:SpawnSoundAtLocation"), 10, 0x70, true};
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
        } args{pawn, sound, position};
        static_assert(sizeof(Args) == 0x70 && offsetof(Args, result) == 0x68);
        library->ProcessEvent(call.function, &args);
        return exact(args.result, audio_class) ? args.result : nullptr;
    }

    void set_distance(U::UObject* audio, U::AActor* pawn, const Vector& point)
    {
        const Call call{audio, STR("/Script/Engine.AudioComponent:SetFloatParameter"), 2, 12};
        if (!call.parameter<U::FNameProperty>(STR("InName"), 0, 8) || !call.real(STR("InFloat"), 8)) return;
        auto from = pawn->K2_GetActorLocation();
        const auto distance = std::hypot(from.GetX() - point[0], from.GetY() - point[1], from.GetZ() - point[2]);
        if (!std::isfinite(distance)) return;
        struct Args { U::FName name; float distance; };
        static_assert(offsetof(Args, distance) == 8);
        Args args{U::FName{STR("Distance"), U::FNAME_Add}, static_cast<float>(distance)};
        audio->ProcessEvent(call.function, &args);
    }

    Result play(U::UWorld* world, U::AActor* pawn, std::string_view visit, std::uint64_t serial,
                const Vector& position, const Vector& rotation)
    {
        if (receipt.world.Get() != world || receipt.visit != visit)
        {
            clear(world);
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
        if (live_world.Get() != world || live_pawn.Get() != pawn || !pawn_live(pawn, world))
            return {"guest_weather_lightning_scope_unavailable"};

        // Consume the serial before presenting any effect. A partial effect never replays the cue.
        receipt.serial = serial;
        Result result{"played", {}, true};
        const auto now = Clock::now();
        auto slot = std::ranges::find_if(entries, [](const auto& entry) { return !entry.world.Get(); });
        if (slot == entries.end())
        {
            auto oldest = std::ranges::min_element(entries, {}, &Entry::expires);
            if (oldest->world.Get() != world || finish(*oldest, world)) slot = oldest;
        }
        if (slot != entries.end())
        {
            *slot = {world, pawn, {}, {}, {}, now + flash_lifetime, now + cue_lifetime};
            try { result.flags[0] = add_flash(*slot, pawn, position, rotation, type); }
            catch (const std::exception&) {}
            if (!result.flags[0])
            {
                try { extinguish(*slot, world); }
                catch (const std::exception&) {}
            }
        }
        for (const auto& [index, effect] : std::array{std::pair{0, strike}, std::pair{1, blast}})
        {
            try
            {
                if (auto* particle = add_effect(pawn, effect, position))
                {
                    result.flags[index + 1] = true;
                    if (slot != entries.end()) slot->particles[index] = particle;
                }
            }
            catch (const std::exception&) {}
        }
        try
        {
            if (auto* audio = add_sound(pawn, thunder, position))
            {
                result.flags[3] = true;
                if (slot != entries.end()) slot->audio = audio;
                set_distance(audio, pawn, position);
            }
        }
        catch (const std::exception&) {}
        return result;
    }

    void tick(U::UEngine* engine)
    {
        if (std::ranges::none_of(entries, [](const auto& entry) { return entry.world.Get(); })) return;
        auto* world = silverfish::native_title_startup::command_world(engine);
        if (!world && source_cli()) world = source_viewport_world(engine);
        if (!world) return;
        const auto now = Clock::now();
        for (auto& entry : entries)
        {
            if (entry.world.Get() != world) entry = {};
            else
            {
                try
                {
                    if (now >= entry.expires || !entry.pawn.Get())
                    {
                        if (finish(entry, world)) entry = {};
                    }
                    else if (entry.flash.Get() && now >= entry.flash_until) extinguish(entry, world);
                }
                catch (const std::exception&) {} // Keep the lease so the next tick can retry cleanup.
            }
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
        try { clear(lua.get_userdata<RC::LuaType::UWorld>(1, true).get_remote_cpp_object()); }
        catch (const std::exception&) {}
        return 0;
    }
}

void light::install_hooks()
{
    if (tick_hook != H::ERROR_ID || travel_hook != H::ERROR_ID) return;
    travel_hook = H::RegisterLoadMapPreCallback(
        [](auto& call, U::UEngine*, U::FWorldContext& context, U::FURL, U::UPendingNetGame*, U::FString&) {
            if (!U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
            try { clear(context.GetThisCurrentWorld().Get()); }
            catch (const std::exception&) {}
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
    if (tick_hook != H::ERROR_ID) H::UnregisterCallback(tick_hook);
    if (travel_hook != H::ERROR_ID) H::UnregisterCallback(travel_hook);
    tick_hook = travel_hook = H::ERROR_ID;
    entries = {};
    receipt = {};
}

void light::register_lua(Lua& lua)
{
    lua.register_function("SilverfishPlayNativeGuestLightning", play_lua);
    lua.register_function("SilverfishClearNativeGuestLightning", clear_lua);
}
