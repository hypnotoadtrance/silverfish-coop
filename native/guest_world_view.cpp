#include "guest_world_view.hpp"

#include "guest_join.hpp"
#include "guest_lightning.hpp"
#include "host_weather.hpp"

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>
#include <Windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <utility>

namespace
{
    namespace U = RC::Unreal;
    namespace host = silverfish::native_host_weather;
    namespace join = silverfish::native_guest_join;
    using Clock = std::chrono::steady_clock;
    using Vector = std::array<double, 3>;
    constexpr auto scene = STR("/Script/Engine.SceneComponent");
    constexpr auto actor = STR("/Script/Engine.Actor");
    constexpr auto audio = STR("/Script/Engine.AudioComponent");
    constexpr auto niagara = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto system_type = STR("/Script/Niagara.NiagaraSystem");
    constexpr auto rain_type = STR("/Game/Classes/Actors/Rain_BP.Rain_BP_C");
    constexpr auto rain_particles = STR("/Game/Assets/PFX/NI_Rain_01.NI_Rain_01");
    constexpr auto rain_sound = STR("/Game/Assets/Sounds/MetaSounds/MS_Rain_SFX.MS_Rain_SFX");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto timespan_type = STR("/Script/CoreUObject.Timespan");
    constexpr auto updater = STR("UpdateInRealTime");
    constexpr auto sun_tolerance = .025;
    constexpr auto weather_tolerance = .0001;
    constexpr auto renew_for = std::chrono::seconds{3};
    constexpr auto recheck_after = std::chrono::milliseconds{500};
    constexpr auto stock_rain_recheck = std::chrono::milliseconds{100};

    struct AudioRestore
    {
        U::FWeakObjectPtr component;
        float volume{};
    };

    struct LocalRain
    {
        U::FWeakObjectPtr actor, particles;
        std::array<AudioRestore, 2> audio;
        bool tick{}, visible{}, lightning{};
        double lightning_chance{};
        bool restore_particles{}, restore_lightning{};
    };

    struct Rain
    {
        U::FWeakObjectPtr root, particles, audio;
        std::optional<std::array<double, 4>> applied;
        Clock::time_point next_audio_attempt{};
    };

    constexpr std::array targets{
        &host::Targets::day, &host::Targets::north, &host::Targets::sun, &host::Targets::light, &host::Targets::sky,
        &host::Targets::sky_mesh, &host::Targets::sky_material, &host::Targets::fog, &host::Targets::height,
        &host::Targets::cloud, &host::Targets::volume, &host::Targets::material,
    };

    struct Lease
    {
        U::FWeakObjectPtr world, instance, driver, connection, pawn, save;
        const host::Profile* profile{};
        std::array<U::FWeakObjectPtr, targets.size()> topology;
        std::string visit;
        host::Sample original, requested;
        bool realtime{}, changed_weather{}, rain_skipped{};
        std::int64_t saved_ticks{};
        std::uint64_t sequence{};
        Clock::time_point expires{}, next_check{}, next_rain_check{};
        LocalRain local_rain;
        Rain projected;
        std::string row;
    };

    struct Receipt
    {
        U::FWeakObjectPtr world, connection, pawn, save;
        std::string visit;
        std::uint64_t sequence{};
    };

    std::optional<Lease> lease;
    Receipt receipt;

    template <typename T = U::UObject>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    bool valid(U::UObject* value)
    {
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(destroyed);
    }

    bool live(U::UObject* value)
    {
        return valid(value) && !value->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject));
    }

    bool exact(U::UObject* value, const U::TCHAR* path)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(path);
    }

    template <typename T>
    T* field(U::UStruct* type, const U::TCHAR* name)
    {
        auto* property = type ? U::CastField<T>(type->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename T>
    T* member(U::UObject* object, const U::TCHAR* name)
    {
        return live(object) ? field<T>(object->GetClassPrivate(), name) : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = member<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    std::optional<bool> flag(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = member<U::FBoolProperty>(object, name);
        return property ? std::optional{property->GetPropertyValueInContainer(object)} : std::nullopt;
    }

    bool write_flag(U::UObject* object, const U::TCHAR* name, bool value)
    {
        auto* property = member<U::FBoolProperty>(object, name);
        if (!property) return false;
        property->SetPropertyValueInContainer(object, value);
        return property->GetPropertyValueInContainer(object) == value;
    }

    bool live_actor(U::UObject* value, U::UWorld* world)
    {
        auto* type = find<U::UClass>(actor);
        return live(value) && type && value->IsA(type) && flag(value, STR("bActorIsBeingDestroyed")) == false &&
            static_cast<U::AActor*>(value)->GetWorld() == world;
    }

    std::optional<std::int64_t> game_ticks(U::UObject* save)
    {
        auto* property = member<U::FStructProperty>(save, STR("GameTime"));
        if (!property || property->GetSize() != sizeof(std::int64_t) ||
            property->GetStruct().Get() != find<U::UScriptStruct>(timespan_type)) return {};
        std::int64_t ticks{};
        std::memcpy(&ticks, property->ContainerPtrToValuePtr<void>(save), sizeof(ticks));
        return ticks >= 0 ? std::optional{ticks} : std::nullopt;
    }

    struct Call
    {
        U::UFunction* target{};
        alignas(16) std::array<std::byte, 0x120> data{};

        Call(U::UObject* receiver, const U::TCHAR* path, int count, std::size_t bytes, bool static_function = false)
        {
            if (!valid(receiver) || receiver->HasAnyFlags(U::RF_ClassDefaultObject) != static_function) return;
            auto* function = find<U::UFunction>(path);
            auto* owner = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
            if (live(function) && owner && receiver->IsA(owner) && function->HasAnyFunctionFlags(U::FUNC_Native) &&
                !function->HasAnyFunctionFlags(U::FUNC_Net) && function->HasAnyFunctionFlags(U::FUNC_Static) == static_function &&
                function->GetNumParms() == count && function->GetParmsSize() == bytes && bytes <= data.size())
                target = function;
        }

        template <typename T>
        T* param(const U::TCHAR* name, std::size_t offset, std::size_t size, bool result = false) const
        {
            auto* property = field<T>(target, name);
            if (!property || property->GetOffset_Internal() != offset || property->GetSize() != size ||
                !property->HasAnyPropertyFlags(U::CPF_Parm) || property->HasAnyPropertyFlags(U::CPF_ReturnParm) != result ||
                (result && property != target->GetReturnProperty())) return nullptr;
            return property;
        }

        bool object(const U::TCHAR* name, std::size_t offset, const U::TCHAR* expected, bool result = false) const
        {
            auto* property = param<U::FObjectProperty>(name, offset, sizeof(void*), result);
            return property && property->GetPropertyClass().Get() == find<U::UClass>(expected);
        }

        U::FStructProperty* structure(const U::TCHAR* name, std::size_t offset, std::size_t size,
            const U::TCHAR* type) const
        {
            auto* property = param<U::FStructProperty>(name, offset, size);
            return property && property->GetStruct().Get() == find<U::UScriptStruct>(type) ? property : nullptr;
        }

        void invoke(U::UObject* receiver) { receiver->ProcessEvent(target, data.data()); }

        template <typename T>
        void copy_at(std::size_t offset, const T& value)
        {
            std::memcpy(data.data() + offset, &value, sizeof(value));
        }

        U::UObject* output(std::size_t offset) const
        {
            U::UObject* value{};
            std::memcpy(&value, data.data() + offset, sizeof(value));
            return value;
        }

        bool set_bool(const U::TCHAR* field, std::size_t offset, bool value)
        {
            auto* property = param<U::FBoolProperty>(field, offset, 1);
            if (!property) return false;
            property->SetPropertyValueInContainer(data.data(), value);
            return true;
        }
    };

    bool invoke_empty(U::UObject* object, const U::TCHAR* function)
    {
        Call call{object, function, 0, 0};
        if (!call.target || call.target->GetReturnProperty()) return false;
        call.invoke(object);
        return true;
    }

    std::optional<bool> read_bool(U::UObject* target, const U::TCHAR* path)
    {
        Call call{target, path, 1, 1};
        auto* value = call.param<U::FBoolProperty>(STR("ReturnValue"), 0, 1, true);
        if (!value) return {};
        call.invoke(target);
        return value->GetPropertyValueInContainer(call.data.data());
    }

    bool write_bool(U::UObject* target, const U::TCHAR* path, const U::TCHAR* parameter, bool value)
    {
        Call call{target, path, 1, 1};
        if (!call.set_bool(parameter, 0, value)) return false;
        call.invoke(target);
        return true;
    }

    U::UObject* owner(U::UObject* component)
    {
        if (!live(component)) return nullptr;
        Call call{component, STR("/Script/Engine.ActorComponent:GetOwner"), 1, sizeof(void*)};
        if (!call.object(STR("ReturnValue"), 0, actor, true)) return nullptr;
        call.invoke(component);
        return call.output(0);
    }

    bool set_visible(U::UObject* target, bool value)
    {
        Call call{target, STR("/Script/Engine.SceneComponent:SetVisibility"), 2, 2};
        if (!call.set_bool(STR("bNewVisibility"), 0, value) || !call.set_bool(STR("bPropagateToChildren"), 1, false)) return false;
        call.invoke(target);
        return true;
    }

    bool set_float(U::UObject* target, const U::TCHAR* path, const U::TCHAR* parameter, double value)
    {
        Call call{target, path, 1, sizeof(float)};
        if (!call.param<U::FFloatProperty>(parameter, 0, sizeof(float))) return false;
        call.copy_at(0, static_cast<float>(value));
        call.invoke(target);
        return true;
    }

    bool set_named_float(U::UObject* target, const U::TCHAR* path, const U::TCHAR* parameter, const U::TCHAR* amount,
        const U::TCHAR* field_name, double value)
    {
        Call call{target, path, 2, 12};
        const U::FName name{field_name, U::FNAME_Find};
        if (name.IsNone() || !call.param<U::FNameProperty>(parameter, 0, sizeof(U::FName)) ||
            !call.param<U::FFloatProperty>(amount, 8, sizeof(float))) return false;
        call.copy_at(0, name);
        call.copy_at(8, static_cast<float>(value));
        call.invoke(target);
        return true;
    }

    bool rotate_north(U::UObject* north, const Vector& rotation)
    {
        Call call{north, STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation"), 4, 0x119};
        auto* hit = call.structure(STR("SweepHitResult"), 0x20, 0xf8, STR("/Script/Engine.HitResult"));
        if (!call.structure(STR("NewRotation"), 0, sizeof(rotation), rotator_type) ||
            !hit || !hit->HasAnyPropertyFlags(U::CPF_OutParm) || !call.set_bool(STR("bSweep"), 0x18, false) ||
            !call.set_bool(STR("bTeleport"), 0x118, false)) return false;
        hit->InitializeValue_InContainer(call.data.data());
        const auto clean = [hit](std::byte* args) { hit->DestroyValue_InContainer(args); };
        const std::unique_ptr<std::byte, decltype(clean)> guard{call.data.data(), clean};
        call.copy_at(0, rotation);
        call.invoke(north);
        return true;
    }

    bool update_sky(U::UObject* sky)
    {
        if (!live(sky)) return false;
        const U::FName name{STR("UpdateSunDirection"), U::FNAME_Find};
        auto* type = sky->GetClassPrivate();
        auto* function = type->GetFunctionByNameInChain(name);
        if (!live(function) || function->GetOuterPrivate() != type || function->GetNumParms() || function->GetParmsSize() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static)) return false;
        sky->ProcessEvent(function, nullptr);
        return true;
    }

    bool project_sun(const host::Targets& scene, const host::Sample& value)
    {
        return rotate_north(scene.north, value.north) && set_visible(scene.light, value.visible) &&
            set_float(scene.light, STR("/Script/Engine.LightComponent:SetIntensity"), STR("NewIntensity"), value.intensity) &&
            (!scene.sky || update_sky(scene.sky));
    }

    bool project_fog(U::UObject* height, const std::array<double, 5>& weather)
    {
        return set_float(height, STR("/Script/Engine.ExponentialHeightFogComponent:SetFogDensity"), STR("Value"), weather[0]) &&
            set_float(height, STR("/Script/Engine.ExponentialHeightFogComponent:SetFogHeightFalloff"), STR("Value"), weather[1]);
    }

    bool project_cloud(U::UObject* volume, U::UObject* material, const std::array<double, 5>& weather)
    {
        return set_float(volume, STR("/Script/Engine.VolumetricCloudComponent:SetLayerBottomAltitude"), STR("NewValue"), weather[2]) &&
            set_float(volume, STR("/Script/Engine.VolumetricCloudComponent:SetLayerHeight"), STR("NewValue"), weather[3]) &&
            set_named_float(material, STR("/Script/Engine.MaterialInstanceDynamic:SetScalarParameterValue"),
                STR("ParameterName"), STR("Value"), STR("DensityOffset"), weather[4]);
    }

    constexpr std::array local_audio{STR("MS_Rain_SFX"), STR("Rain_Storm_Loop_3")};

    U::UObject* local_rain_actor(U::UObject* day, U::UWorld* world)
    {
        auto* rain = object_field(day, STR("RainController"));
        return exact(rain, rain_type) && live_actor(rain, world) &&
            read_bool(rain, STR("/Script/Engine.Actor:HasAuthority")) == true ? rain : nullptr;
    }

    bool set_tick(U::UObject* target, bool enabled)
    {
        return write_bool(target, STR("/Script/Engine.Actor:SetActorTickEnabled"), STR("bEnabled"), enabled);
    }

    bool set_volume(U::UObject* target, float amount)
    {
        return set_float(target, STR("/Script/Engine.AudioComponent:SetVolumeMultiplier"), STR("NewVolumeMultiplier"), amount);
    }

    void restore_local_rain(LocalRain& previous, U::UWorld* world)
    {
        auto* rain = previous.actor.Get();
        if (exact(rain, rain_type) && live_actor(rain, world) &&
            read_bool(rain, STR("/Script/Engine.Actor:HasAuthority")) == true)
        {
            if (previous.restore_lightning)
            {
                if (auto* chance = member<U::FDoubleProperty>(rain, STR("Max_LightningChance")))
                    chance->SetPropertyValueInContainer(rain, previous.lightning_chance);
                write_flag(rain, STR("CanSpawnLightning"), previous.lightning);
            }
            if (previous.restore_particles)
            {
                if (auto* particles = previous.particles.Get(); exact(particles, niagara) &&
                    object_field(rain, STR("NI_Rain_01")) == particles && owner(particles) == rain)
                    set_visible(particles, previous.visible);
                for (std::size_t index = 0; index < local_audio.size(); ++index)
                {
                    const auto& saved = previous.audio[index];
                    if (auto* sound = saved.component.Get(); exact(sound, audio) &&
                        object_field(rain, local_audio[index]) == sound && owner(sound) == rain)
                        set_volume(sound, saved.volume);
                }
                set_tick(rain, previous.tick);
            }
        }
        previous = {};
    }

    void suppress_local_rain(U::UObject* day, U::UWorld* world, LocalRain& previous)
    {
        auto* rain = local_rain_actor(day, world);
        auto* particles = object_field(rain, STR("NI_Rain_01"));
        if (rain != previous.actor.Get() || (previous.restore_particles && particles != previous.particles.Get()))
            restore_local_rain(previous, world);
        if (!rain) return;
        previous.actor = rain;
        // A stock latent rain update can enable lightning again while tick is disabled.
        auto* chance = member<U::FDoubleProperty>(rain, STR("Max_LightningChance"));
        const auto permission = flag(rain, STR("CanSpawnLightning"));
        if (chance && permission)
        {
            const double value = chance->GetPropertyValueInContainer(rain);
            if (!previous.restore_lightning && std::isfinite(value) && value >= 0 && value <= 1)
            {
                previous.lightning = *permission;
                previous.lightning_chance = value;
                previous.restore_lightning = true;
            }
            if (previous.restore_lightning)
            {
                if (*permission) write_flag(rain, STR("CanSpawnLightning"), false);
                if (value != 0) chance->SetPropertyValueInContainer(rain, 0);
            }
        }
        if (!exact(particles, niagara) || owner(particles) != rain ||
            object_field(particles, STR("Asset")) != find(rain_particles)) return;
        const auto ticking = read_bool(rain, STR("/Script/Engine.Actor:IsActorTickEnabled"));
        const auto visible = read_bool(particles, STR("/Script/Engine.SceneComponent:IsVisible"));
        if (!ticking || !visible) return;
        if (!previous.restore_particles)
        {
            previous.particles = particles;
            previous.restore_particles = true;
            previous.tick = *ticking;
            previous.visible = *visible;
        }
        if (*ticking) set_tick(rain, false);
        if (*visible) set_visible(particles, false);
        for (std::size_t index = 0; index < local_audio.size(); ++index)
        {
            auto* sound = object_field(rain, local_audio[index]);
            if (!exact(sound, audio) || owner(sound) != rain) continue;
            auto* volume = member<U::FFloatProperty>(sound, STR("VolumeMultiplier"));
            if (!volume) continue;
            const float amount = volume->GetPropertyValueInContainer(sound);
            if (!std::isfinite(amount)) continue;
            auto& saved = previous.audio[index];
            if (saved.component.Get() != sound) saved = {sound, amount};
            if (amount != 0) set_volume(sound, 0);
        }
    }

    U::UObject* asset(const U::TCHAR* path, const U::TCHAR* exact_type)
    {
        const auto qualified = [&](auto* value) { return exact(value, exact_type) && value->GetPathName() == path; };
        if (auto* loaded = find(path); qualified(loaded)) return loaded;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto data = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(U::FName{path, U::FNAME_Add});
        auto* loaded = data.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(data);
        return qualified(loaded) ? loaded : nullptr;
    }

    bool attached(U::UObject* component, const U::TCHAR* type, U::UObject* root, U::UObject* pawn)
    {
        if (!exact(component, type) || !live(root) || object_field(component, STR("AttachParent")) != root) return false;
        auto* component_owner = owner(component);
        return !component_owner || component_owner == pawn;
    }

    U::UObject* spawn_particles(U::UObject* root, U::UObject* pawn)
    {
        auto* effect = asset(rain_particles, system_type);
        auto* library = find(STR("/Script/Niagara.Default__NiagaraFunctionLibrary"));
        if (!effect) return nullptr;
        Call call{library, STR("/Script/Niagara.NiagaraFunctionLibrary:SpawnSystemAttached"), 11, 0x58, true};
        const auto* pool = call.param<U::FEnumProperty>(STR("PoolingMethod"), 0x4b, 1);
        if (!call.object(STR("SystemTemplate"), 0, system_type) || !call.object(STR("AttachToComponent"), 8, scene) ||
            !call.param<U::FNameProperty>(STR("AttachPointName"), 0x10, sizeof(U::FName)) ||
            !call.structure(STR("Location"), 0x18, sizeof(Vector), vector_type) ||
            !call.structure(STR("Rotation"), 0x30, sizeof(Vector), rotator_type) ||
            !call.param<U::FByteProperty>(STR("LocationType"), 0x48, 1) ||
            !call.set_bool(STR("bAutoDestroy"), 0x49, false) || !call.set_bool(STR("bAutoActivate"), 0x4a, false) ||
            !pool || pool->GetEnum().Get() != find<U::UEnum>(STR("/Script/Niagara.ENCPoolMethod")) ||
            !call.set_bool(STR("bPreCullCheck"), 0x4c, false) || !call.object(STR("ReturnValue"), 0x50, niagara, true))
            return nullptr;
        call.copy_at(0, effect);
        call.copy_at(8, root);
        call.copy_at(0x10, U::FName{});
        call.invoke(library);
        auto* created = call.output(0x50);
        if (attached(created, niagara, root, pawn) && object_field(created, STR("Asset")) == effect) return created;
        // Auto-activation was disabled. Retire an unexpected component from the stock call.
        if (exact(created, niagara))
        {
            invoke_empty(created, STR("/Script/Engine.ActorComponent:Deactivate"));
            Call destroy{created, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
            if (destroy.object(STR("Object"), 0, STR("/Script/CoreUObject.Object")))
            {
                destroy.copy_at(0, owner(created));
                destroy.invoke(created);
            }
        }
        return nullptr;
    }

    U::UObject* spawn_audio(U::UObject* root, U::UObject* pawn)
    {
        auto* sound = asset(rain_sound, STR("/Script/MetasoundEngine.MetaSoundSource"));
        auto* library = find(STR("/Script/Engine.Default__GameplayStatics"));
        if (!sound) return nullptr;
        Call call{library, STR("/Script/Engine.GameplayStatics:SpawnSoundAttached"), 14, 0x78, true};
        if (!call.object(STR("Sound"), 0, STR("/Script/Engine.SoundBase")) || !call.object(STR("AttachToComponent"), 8, scene) ||
            !call.param<U::FNameProperty>(STR("AttachPointName"), 0x10, sizeof(U::FName)) ||
            !call.structure(STR("Location"), 0x18, sizeof(Vector), vector_type) ||
            !call.structure(STR("Rotation"), 0x30, sizeof(Vector), rotator_type) ||
            !call.param<U::FByteProperty>(STR("LocationType"), 0x48, 1) ||
            !call.set_bool(STR("bStopWhenAttachedToDestroyed"), 0x49, true) ||
            !call.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x4c, 4) ||
            !call.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x50, 4) ||
            !call.param<U::FFloatProperty>(STR("StartTime"), 0x54, 4) ||
            !call.object(STR("AttenuationSettings"), 0x58, STR("/Script/Engine.SoundAttenuation")) ||
            !call.object(STR("ConcurrencySettings"), 0x60, STR("/Script/Engine.SoundConcurrency")) ||
            !call.set_bool(STR("bAutoDestroy"), 0x68, true) || !call.object(STR("ReturnValue"), 0x70, audio, true))
            return nullptr;
        call.copy_at(0, sound);
        call.copy_at(8, root);
        call.copy_at(0x10, U::FName{});
        call.copy_at(0x4c, 1.0f);
        call.copy_at(0x50, 1.0f);
        call.invoke(library);
        auto* created = call.output(0x70);
        if (attached(created, audio, root, pawn)) return created;
        if (exact(created, audio)) invoke_empty(created, STR("/Script/Engine.AudioComponent:Stop"));
        return nullptr;
    }

    void destroy_rain(Rain& rain, U::UObject* pawn)
    {
        auto* root = rain.root.Get();
        auto* particles = rain.particles.Get();
        const auto same_emitter = [&](U::UObject* component, const U::TCHAR* type) {
            if (!exact(component, type)) return false;
            const auto* parent = object_field(component, STR("AttachParent"));
            return (root && parent == root) || (!parent && owner(component) == pawn);
        };
        if (auto* sound = rain.audio.Get(); same_emitter(sound, audio))
            invoke_empty(sound, STR("/Script/Engine.AudioComponent:Stop"));
        if (same_emitter(particles, niagara))
        {
            invoke_empty(particles, STR("/Script/Engine.ActorComponent:Deactivate"));
            Call destroy{particles, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
            if (destroy.object(STR("Object"), 0, STR("/Script/CoreUObject.Object")))
            {
                destroy.copy_at(0, owner(particles));
                destroy.invoke(particles);
            }
        }
        rain = {};
    }

    bool rain_vector(U::UObject* particles, const Vector& vector)
    {
        Call call{particles, STR("/Script/Niagara.NiagaraComponent:SetVariableVec3"), 2, 32};
        const U::FName direction{STR("User.RainDirection"), U::FNAME_Find};
        if (direction.IsNone() || !call.param<U::FNameProperty>(STR("InVariableName"), 0, sizeof(U::FName)) ||
            !call.structure(STR("InValue"), 8, sizeof(vector), vector_type)) return false;
        call.copy_at(0, direction);
        call.copy_at(8, vector);
        call.invoke(particles);
        return true;
    }

    bool guest_rain(Rain& rain, U::AActor* pawn, const std::optional<std::array<double, 4>>& sample)
    {
        if (!sample || (*sample)[0] == 0)
        {
            destroy_rain(rain, pawn);
            return true;
        }
        auto* root = object_field(pawn, STR("RootComponent"));
        if (!live(root) || owner(root) != pawn) return false;
        if (rain.root.Get() && (rain.root.Get() != root || !attached(rain.particles.Get(), niagara, root, pawn)))
            destroy_rain(rain, pawn);
        rain.root = root;
        if (!rain.particles.Get()) rain.particles = spawn_particles(root, pawn);
        auto* particles = rain.particles.Get();
        if (!attached(particles, niagara, root, pawn)) return false;
        if (sample != rain.applied &&
            (!set_named_float(particles, STR("/Script/Niagara.NiagaraComponent:SetVariableFloat"), STR("InVariableName"),
                STR("InValue"), STR("User.Intensity"), (*sample)[0]) ||
             !rain_vector(particles, {(*sample)[1], (*sample)[2], (*sample)[3]}))) return false;
        if (read_bool(particles, STR("/Script/Engine.ActorComponent:IsActive")) != true &&
            !write_bool(particles, STR("/Script/Engine.ActorComponent:Activate"), STR("bReset"), true)) return false;
        if (read_bool(particles, STR("/Script/Engine.ActorComponent:IsActive")) != true) return false;
        const auto now = Clock::now();
        bool new_audio{};
        if (!rain.audio.Get() && now >= rain.next_audio_attempt)
        {
            rain.next_audio_attempt = now + std::chrono::seconds{1};
            rain.audio = spawn_audio(root, pawn);
            new_audio = rain.audio.Get() != nullptr;
        }
        if ((new_audio || sample != rain.applied) && attached(rain.audio.Get(), audio, root, pawn))
            set_named_float(rain.audio.Get(), STR("/Script/Engine.AudioComponent:SetFloatParameter"), STR("InName"),
                STR("InFloat"), STR("StormIntensity"), (*sample)[0]);
        rain.applied = sample;
        return true;
    }

    bool null_renderer_fixture()
    {
        static const bool active = [] {
            std::array<char, 2> flag{};
            std::size_t bytes{};
            if (getenv_s(&bytes, flag.data(), flag.size(), "SILVERFISH_COOP_HEADLESS") ||
                bytes != flag.size() || flag[0] != '1') return false;
            // The first token can be a quoted executable path. Match a whole switch.
            auto line = std::wstring_view{GetCommandLineW()};
            constexpr std::wstring_view blank{L" \t"};
            while (!line.empty())
            {
                const auto start = line.find_first_not_of(blank);
                if (start == line.npos) break;
                line.remove_prefix(start);
                const auto end = line.front() == L'"' ? line.find(L'"', 1) : line.find_first_of(blank);
                if ((line.substr(0, end) == L"-nullrhi" || line.substr(0, end) == L"-NullRHI")) return true;
                if (end == line.npos) break;
                line.remove_prefix(end + 1);
            }
            return false;
        }();
        return active;
    }

    struct Frame
    {
        std::string_view visit;
        std::uint64_t sequence{};
        const host::Profile* profile{};
        host::Sample sample;
    };

    std::optional<double> number(std::string_view text, double low, double high)
    {
        double value{};
        if (text.empty() || text.size() > 32) return {};
        const auto [end, issue] = std::from_chars(text.data(), text.data() + text.size(), value);
        return issue == std::errc{} && end == text.data() + text.size() && std::isfinite(value) &&
            value >= low && value <= high ? std::optional{value} : std::nullopt;
    }

    template <std::size_t N>
    std::optional<std::array<double, N>> values(std::span<const std::string_view> input,
        const std::array<std::pair<double, double>, N>& limits)
    {
        std::array<double, N> result{};
        for (std::size_t index = 0; index < N; ++index)
        {
            const auto bound = limits[index];
            const auto value = number(input[index], bound.first, bound.second);
            if (!value) return {};
            result[index] = *value;
        }
        return result;
    }

    std::optional<Frame> parse(std::span<const std::string_view> fields)
    {
        if (fields.size() != 18 && fields.size() != 23 && fields.size() != 27) return {};
        Frame result{};
        result.visit = fields[2];
        if (result.visit.empty() || result.visit.size() > 128 || !std::ranges::all_of(result.visit, [](char value) {
            return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                (value >= '0' && value <= '9') || value == '_' || value == '-';
        })) return {};
        const auto serial = fields[3];
        const auto [end, issue] = std::from_chars(serial.data(), serial.data() + serial.size(), result.sequence);
        if (issue != std::errc{} || end != serial.data() + serial.size() || !result.sequence ||
            result.sequence > 9'007'199'254'740'991ull) return {};
        result.profile = host::profile(fields[4]);
        if (!result.profile || fields[5] != result.profile->day) return {};
        using Range = std::pair<double, double>;
        constexpr Range angles{-360, 360}, unit{-1.01, 1.01};
        const auto clock = number(fields[6], 0, 922337203685.0);
        const auto north = values(fields.subspan(7, 3), std::array{angles, angles, angles});
        const auto sun = values(fields.subspan(10, 3), std::array{unit, unit, unit});
        const auto intensity = number(fields[14], 0, 100000);
        if (!clock || !north || !sun || (fields[13] != "0" && fields[13] != "1") || !intensity) return {};
        const auto length = (*sun)[0] * (*sun)[0] + (*sun)[1] * (*sun)[1] + (*sun)[2] * (*sun)[2];
        if (length < .95 || length > 1.05) return {};
        result.sample.north = *north;
        result.sample.sun = *sun;
        result.sample.visible = fields[13] == "1";
        result.sample.intensity = *intensity;
        result.sample.seconds = *clock;
        const auto absent = [](std::string_view value) { return value == "-"; };
        const auto sky = fields.subspan(15, 3);
        if (!std::ranges::all_of(sky, absent))
        {
            const auto direction = values(sky, std::array{unit, unit, unit});
            if (!direction) return {};
            result.sample.sky = {static_cast<float>((*direction)[0]), static_cast<float>((*direction)[1]),
                static_cast<float>((*direction)[2]), 1.0f};
        }
        if (fields.size() >= 23)
        {
            const auto weather = fields.subspan(18, 5);
            if (!std::ranges::all_of(weather, absent))
            {
                result.sample.weather = values(weather,
                    std::array{Range{0, 1.2001}, Range{0, 2}, Range{1, 10}, Range{3, 20}, Range{0, 1}});
                if (!result.sample.weather) return {};
            }
        }
        if (fields.size() == 27)
        {
            result.sample.rain = values(fields.subspan(23, 4), std::array{Range{0, 20}, unit, unit, Range{.99, 1.01}});
            if (!result.sample.rain) return {};
        }
        return result;
    }

    bool same_scope(const Lease& current, U::UWorld* world, const join::ClockSeat& seat, const host::Profile& profile,
        std::string_view visit)
    {
        return current.world.Get() == world && current.profile == &profile && current.visit == visit &&
            current.driver.Get() == seat.driver && current.connection.Get() == seat.connection &&
            current.pawn.Get() == seat.pawn && current.save.Get() == seat.save &&
            current.instance.Get() == object_field(world, STR("OwningGameInstance"));
    }

    bool same_topology(const Lease& current, const host::Targets& actual)
    {
        for (std::size_t index = 0; index < targets.size(); ++index)
            if (current.topology[index].Get() != actual.*targets[index]) return false;
        return true;
    }

    host::Targets weak_targets(const Lease& current)
    {
        host::Targets result{};
        for (std::size_t index = 0; index < targets.size(); ++index)
            result.*targets[index] = current.topology[index].Get();
        return result;
    }

    bool matches_weather(const std::array<double, 5>& measured, const std::array<double, 5>& desired)
    {
        for (std::size_t index = 0; index < desired.size(); ++index)
            if (std::abs(measured[index] - desired[index]) > weather_tolerance) return false;
        return true;
    }

    template <typename Values>
    bool matches_direction(const Values& measured, const Values& desired)
    {
        double distance{};
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const double difference = static_cast<double>(measured[axis]) - desired[axis];
            distance += difference * difference;
        }
        return distance <= sun_tolerance * sun_tolerance;
    }

    bool matches_sun(const host::Sample& local, const host::Sample& desired)
    {
        return local.visible == desired.visible && std::abs(local.intensity - desired.intensity) <= sun_tolerance &&
            matches_direction(local.sun, desired.sun);
    }

    bool restore_weather(const host::Targets& old, const host::Targets& actual, const host::Sample& original)
    {
        if (!original.weather) return true;
        const bool fog = old.fog && old.fog == actual.fog && old.height == actual.height;
        const bool cloud = old.cloud && old.cloud == actual.cloud && old.volume == actual.volume &&
            old.material == actual.material;
        const bool restored_fog = !fog || project_fog(actual.height, *original.weather);
        const bool restored_cloud = !cloud || project_cloud(actual.volume, actual.material, *original.weather);
        return restored_fog && restored_cloud;
    }

    bool restore(Lease&& previous)
    {
        auto* world = static_cast<U::UWorld*>(previous.world.Get());
        if (!live(world)) return true;
        auto* pawn = previous.pawn.Get();
        const auto protect = [](auto&& operation) {
            try { return operation(); }
            catch (const std::exception&) { return false; }
        };
        const bool stock_rain_restored = protect([&] { restore_local_rain(previous.local_rain, world); return true; });
        const bool rain_removed = protect([&] { destroy_rain(previous.projected, pawn); return true; });
        const bool light_removed = protect([&] {
            silverfish::native_guest_lightning::clear_ordinary(world);
            return true;
        });
        const bool projected_objects_restored = protect([&] {
            const auto old = weak_targets(previous);
            auto* instance = previous.instance.Get();
            const auto current = host::resolve_targets(world, instance, *previous.profile);
            bool day_restored = true;
            if (live_actor(old.day, world) && instance && object_field(old.day, STR("Game Instance")) == instance)
                day_restored = write_flag(old.day, updater, previous.realtime);
            if (!current) return day_restored;
            const bool weather_restored = !previous.changed_weather || restore_weather(old, *current, previous.original);
            const bool sun = old.day && old.day == current->day && old.north == current->north && old.light == current->light &&
                old.sun == current->sun;
            const bool sun_restored = !sun || project_sun(*current, previous.original);
            return day_restored && weather_restored && sun_restored;
        });
        return stock_rain_restored && rain_removed && light_removed && projected_objects_restored;
    }

    bool release()
    {
        if (!lease) return true;
        auto previous = std::move(*lease);
        lease.reset();
        return restore(std::move(previous));
    }

    std::string status_row(const Lease& current, const host::Sample& observed, bool sky_verified, bool weather_verified)
    {
        const auto seconds = current.requested.seconds;
        const auto minutes = static_cast<std::uint64_t>(seconds) / 60;
        std::string row = std::format("native-world-view\tapplied\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            current.profile->map, current.profile->day, current.visit, current.sequence, seconds, observed.north[0],
            observed.north[1], observed.north[2], observed.sun[0], observed.sun[1], observed.sun[2],
            observed.visible ? 1 : 0, observed.intensity);
        if (observed.sky)
            row += std::format("\t{}\t{}\t{}", (*observed.sky)[0], (*observed.sky)[1], (*observed.sky)[2]);
        else row += "\t-\t-\t-";
        row += std::format("\t{}:{:02}\t1\t{}", (minutes / 60) % 24, minutes % 60, sky_verified ? 1 : 0);
        if (observed.weather)
            for (double value : *observed.weather) row += std::format("\t{}", value);
        else row += "\t-\t-\t-\t-\t-";
        row += weather_verified ? "\t1" : "\t0";
        if (current.requested.rain)
        {
            for (double value : *current.requested.rain) row += std::format("\t{}", value);
            row += current.rain_skipped ? "\tnullrhi" : "\t1";
        }
        else row += "\t-\t-\t-\t-\t0";
        row.push_back('\n');
        return row;
    }

    bool observe(Lease& current, const host::Targets& scene, U::UWorld* world, const join::ClockSeat& seat)
    {
        if (flag(scene.day, updater) != false || game_ticks(seat.save) != current.saved_ticks) return false;
        const auto measured = host::read_view(world, seat.save, *current.profile, scene);
        if (!measured || !matches_sun(*measured, current.requested)) return false;
        const bool sky = current.requested.sky && measured->sky &&
            matches_direction(*measured->sky, *current.requested.sky);
        if (current.requested.sky && measured->sky && !sky) return false;
        const bool weather = current.requested.weather && measured->weather &&
            matches_weather(*measured->weather, *current.requested.weather);
        if (current.requested.weather && !weather) return false;
        if (current.requested.rain && (*current.requested.rain)[0] > 0 && !current.rain_skipped &&
            (!attached(current.projected.particles.Get(), niagara, current.projected.root.Get(), seat.pawn) ||
             read_bool(current.projected.particles.Get(), STR("/Script/Engine.ActorComponent:IsActive")) != true ||
             current.projected.applied != current.requested.rain)) return false;
        current.row = status_row(current, *measured, sky, weather);
        current.next_check = Clock::now() + recheck_after;
        return true;
    }

    bool current_lease(U::UWorld* world)
    {
        if (!lease) return false;
        const auto now = Clock::now();
        const auto bound = join::clock_seat(world, lease->visit, lease->profile->map);
        if (!bound || lease->expires <= now || !same_scope(*lease, world, *bound, *lease->profile, lease->visit))
        {
            release();
            return false;
        }
        if (now >= lease->next_rain_check)
        {
            const auto prior = weak_targets(*lease);
            if (live_actor(prior.day, world)) suppress_local_rain(prior.day, world, lease->local_rain);
            lease->next_rain_check = now + stock_rain_recheck;
        }
        if (now >= lease->next_check)
        {
            const auto scene = host::resolve_targets(world, lease->instance.Get(), *lease->profile);
            if (!scene || !same_topology(*lease, *scene) || !observe(*lease, *scene, world, *bound))
            {
                release();
                return false;
            }
        }
        return true;
    }

    std::string report(std::string_view nonce, std::int64_t bridge_sequence, std::string_view pawn,
        std::string_view problem, std::string_view row = {})
    {
        auto result = std::format("native-world-view-reply\t1\t{}\t{}\nack\t{}\t{}\t{}\n", bridge_sequence, pawn, nonce,
            problem.empty() ? "accepted" : "refused", problem.empty() ? "stock world view verified" : problem);
        result.append(row);
        return result;
    }

    std::string apply(U::UWorld* world, std::span<const std::string_view> fields, std::int64_t bridge_sequence,
        const Frame& frame)
    {
        constexpr std::string_view invalid = "native_world_authenticated_snapshot_required";
        const auto reject = [&](std::string_view problem, std::string_view pawn = "-") {
            return report(fields[0], bridge_sequence, pawn, problem);
        };
        const auto seat = join::clock_seat(world, frame.visit, frame.profile->map);
        if (!seat || !live(world) || bridge_sequence <= 0) return reject(invalid);
        const auto pawn = RC::to_utf8_string(seat->pawn->GetFullName());
        if (pawn.empty() || pawn.size() > 512 || pawn.find_first_of("\t\r\n") != pawn.npos) return reject(invalid);
        if (receipt.world.Get() == world && receipt.connection.Get() == seat->connection &&
            receipt.pawn.Get() == seat->pawn && receipt.save.Get() == seat->save && receipt.visit == frame.visit &&
            frame.sequence <= receipt.sequence) return reject("native_world_snapshot_already_observed", pawn);
        const auto ticks = game_ticks(seat->save);
        if (!ticks) return reject("native_world_clock_unavailable", pawn);
        auto* instance = object_field(world, STR("OwningGameInstance"));
        if (lease && !same_scope(*lease, world, *seat, *frame.profile, frame.visit) && !release())
            return reject("native_world_projection_restore_unverified", pawn);
        auto scene = host::resolve_targets(world, instance, *frame.profile);
        if (lease && (!scene || !same_topology(*lease, *scene)))
        {
            if (!release()) return reject("native_world_projection_restore_unverified", pawn);
            scene = host::resolve_targets(world, instance, *frame.profile);
        }
        if (!scene) return reject("native_world_day_cycle_unavailable", pawn);
        if (!lease)
        {
            const auto stock = host::read_view(world, seat->save, *frame.profile, *scene);
            const auto realtime = flag(scene->day, updater);
            if (!stock || !realtime) return reject("native_world_sun_readback_unavailable", pawn);
            if (frame.sample.weather && !stock->weather) return reject("native_world_weather_components_unavailable", pawn);
            auto& current = lease.emplace();
            current.world = world;
            current.instance = instance;
            current.driver = seat->driver;
            current.connection = seat->connection;
            current.pawn = seat->pawn;
            current.save = seat->save;
            current.profile = frame.profile;
            current.visit = frame.visit;
            current.original = *stock;
            current.realtime = *realtime;
            for (std::size_t index = 0; index < targets.size(); ++index)
                current.topology[index] = (*scene).*targets[index];
        }
        auto& current = *lease;
        if (frame.sample.weather && !current.original.weather) return reject("native_world_weather_components_unavailable", pawn);
        const auto now = Clock::now();
        current.requested = frame.sample;
        current.sequence = frame.sequence;
        current.saved_ticks = *ticks;
        current.expires = now + renew_for;
        current.next_rain_check = now + stock_rain_recheck;
        const auto fail = [&] {
            return reject(release() ? "native_world_projection_readback_mismatch" :
                "native_world_projection_restore_unverified", pawn);
        };
        if (!write_flag(scene->day, updater, false) || !project_sun(*scene, frame.sample)) return fail();
        if (frame.sample.weather)
        {
            current.changed_weather = true;
            if (!project_fog(scene->height, *frame.sample.weather) ||
                !project_cloud(scene->volume, scene->material, *frame.sample.weather)) return fail();
        }
        else if (current.changed_weather)
        {
            if (!restore_weather(*scene, *scene, current.original)) return fail();
            current.changed_weather = false;
        }
        suppress_local_rain(scene->day, world, current.local_rain);
        current.rain_skipped = frame.sample.rain && (*frame.sample.rain)[0] > 0 && null_renderer_fixture();
        if (!guest_rain(current.projected, seat->pawn, current.rain_skipped ? std::nullopt : frame.sample.rain) ||
            !observe(current, *scene, world, *seat)) return fail();
        receipt = {world, seat->connection, seat->pawn, seat->save, std::string(frame.visit), frame.sequence};
        return report(fields[0], bridge_sequence, pawn, {}, current.row);
    }
}

namespace silverfish::native_guest_world_view
{
    std::string apply_ordinary(U::UWorld* world, std::span<const std::string_view> fields, std::int64_t bridge_sequence)
    {
        if (!U::IsInGameThreadRaw() || fields.empty()) return {};
        try
        {
            if (const auto request = parse(fields)) return apply(world, fields, bridge_sequence, *request);
            return report(fields[0], bridge_sequence, "-", "native_world_authenticated_snapshot_required");
        }
        catch (const std::exception&)
        {
            release();
            return report(fields[0], bridge_sequence, "-", "native_world_projection_readback_mismatch");
        }
    }

    std::string rows(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw()) return {};
        try { return current_lease(world) ? lease->row : std::string{}; }
        catch (const std::exception&) { release(); return {}; }
    }

    bool has_lease(U::UWorld* world, std::string_view visit, std::string_view map)
    {
        if (!U::IsInGameThreadRaw() || !lease || lease->visit != visit || lease->profile->map != map) return false;
        try { return current_lease(world); }
        catch (const std::exception&) { release(); return false; }
    }

    void clear(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw()) return;
        if (lease && (!world || lease->world.Get() == world)) release();
        if (!world || receipt.world.Get() == world) receipt = {};
    }
}
