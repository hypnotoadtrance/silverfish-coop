#include "guest_storm_ambience.hpp"

#include "guest_join.hpp"
#include "guest_world_view.hpp"
#include "session_observation.hpp"
#include "storm_ambience_stock.hpp"

#include "weather_reflection.hpp"

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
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
#include <optional>
#include <utility>

namespace
{
    namespace U = RC::Unreal;
    using namespace silverfish::weather_reflection;
    namespace stock = silverfish::storm_ambience_stock;
    namespace guest = silverfish::native_guest_join;
    namespace view = silverfish::native_guest_world_view;
    using Clock = std::chrono::steady_clock;
    using Vector = std::array<double, 3>;
    using Tint = std::array<float, 4>;
    constexpr auto actor = STR("/Script/Engine.Actor");
    constexpr auto component = STR("/Script/Engine.ActorComponent");
    constexpr auto scene = STR("/Script/Engine.SceneComponent");
    constexpr auto niagara = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto system = STR("/Script/Niagara.NiagaraSystem");
    constexpr auto audio = STR("/Script/Engine.AudioComponent");
    constexpr auto wave = STR("/Script/Engine.SoundWave");
    constexpr auto post_process = STR("/Script/Engine.PostProcessComponent");
    constexpr auto object_type = STR("/Script/CoreUObject.Object");
    constexpr auto material = STR("/Script/Engine.Material");
    constexpr auto dynamic_material = STR("/Script/Engine.MaterialInstanceDynamic");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto transform_type = STR("/Script/CoreUObject.Transform");
    constexpr auto color_type = STR("/Script/CoreUObject.LinearColor");
    constexpr auto read_visible = STR("/Script/Engine.SceneComponent:IsVisible");
    constexpr auto command = "native-weather-ambience-apply";
    constexpr auto lease_duration = std::chrono::seconds{3};
    constexpr auto check_interval = std::chrono::milliseconds{100};

    enum class Phase { idle, active, fading };
    struct Fog
    {
        float density{}, start{};
        Tint tint{};
        bool operator==(const Fog&) const = default;
    };
    struct Report
    {
        Phase phase{};
        const stock::Profile* variant{};
        int level{};
        double blend{}, fade{}, volume{};
        bool particles{}, sound{};
        std::optional<Fog> fog;
    };
    struct LocalPresentation
    {
        U::FWeakObjectPtr storm, audio, particles, post;
        float volume{};
        bool visible{}, enabled{};
    };
    struct Projection
    {
        U::FWeakObjectPtr particles, audio, root, post, material;
        std::optional<float> volume;
        std::optional<Fog> requested_fog, observed_fog;
        int particle_attempts{}, audio_attempts{}, fog_attempts{};
    };
    struct Lease
    {
        U::FWeakObjectPtr world, pawn, day, connection, save;
        std::string visit, map;
        Report report;
        Projection projection;
        LocalPresentation local;
        Clock::time_point expires{}, next_check{};
        std::string frame;
    };
    std::optional<Lease> active;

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


    template <typename T>
    std::optional<T> number(std::string_view text, T upper)
    {
        T result{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
            !std::isfinite(static_cast<double>(result)) || result < 0 || result > upper) return {};
        return result;
    }

    bool matches(std::string_view offered, const U::TCHAR* path)
    {
        return path && offered == RC::to_utf8_string(path);
    }

    std::string wire_path(const U::TCHAR* path)
    {
        return path ? RC::to_utf8_string(path) : "-";
    }

    std::optional<Report> parse(std::span<const std::string_view> fields)
    {
        if (fields.size() < 4 || fields[1] != command) return {};
        if (fields[3] == "idle") return fields.size() == 4 ? std::optional{Report{}} : std::nullopt;
        if ((fields.size() != 11 && fields.size() != 18) || (fields[3] != "active" && fields[3] != "fading")) return {};
        const auto variant = std::ranges::find_if(stock::profiles,
            [&](const stock::Profile& profile) { return matches(fields[4], profile.variant); });
        if (variant == stock::profiles.end()) return {};
        const auto level = number(fields[5], 3);
        const auto blend = number(fields[6], 1.0), fade = number(fields[7], 60.0), volume = number(fields[10], 2.0);
        const bool particles = fields[8] != "-", sound = fields[9] != "-";
        if (!level || !blend || !fade || !volume || (particles && !matches(fields[8], variant->particle)) ||
            (sound && !matches(fields[9], variant->sound)) || (!sound && *volume != 0)) return {};
        Report result{fields[3] == "active" ? Phase::active : Phase::fading, &*variant,
            *level, *blend, *fade, *volume, particles, sound};
        if (fields.size() == 18)
        {
            if (!matches(fields[11], variant->fog)) return {};
            const auto density = number(fields[12], 1.0f), start = number(fields[13], 100000.0f);
            if (!density || !start) return {};
            Fog fog{*density, *start};
            for (std::size_t index = 0; index < fog.tint.size(); ++index)
            {
                const auto value = number(fields[14 + index], 1.0f);
                if (!value) return {};
                fog.tint[index] = *value;
            }
            result.fog = fog;
        }
        return result;
    }

    bool isolated()
    {
        static const bool enabled = [] {
            std::array<char, 2> value{};
            std::size_t count{};
            return getenv_s(&count, value.data(), value.size(), "SILVERFISH_COOP_HEADLESS") == 0 &&
                count == value.size() && value[0] == '1';
        }();
        return enabled;
    }

    bool isolated_switch(std::wstring_view name)
    {
        if (!isolated()) return false;
        auto text = std::wstring_view{GetCommandLineW()};
        while (!text.empty())
        {
            const auto start = text.find_first_not_of(L" \t");
            if (start == text.npos) return false;
            text.remove_prefix(start);
            const auto end = text.front() == L'"' ? text.find(L'"', 1) : text.find_first_of(L" \t");
            const auto word = text.substr(0, end);
            if (word.size() == name.size() && _wcsnicmp(word.data(), name.data(), name.size()) == 0) return true;
            if (end == text.npos) return false;
            text.remove_prefix(end + 1);
        }
        return false;
    }

    bool owned(U::UObject* value, U::UObject* owning_actor, const U::TCHAR* type)
    {
        return exact(value, type) && owner(value) == owning_actor;
    }

    bool set_volume(U::UObject* value, float amount)
    {
        return set_float(value, STR("/Script/Engine.AudioComponent:SetVolumeMultiplier"), STR("NewVolumeMultiplier"), amount);
    }

    void destroy(U::UObject* value)
    {
        Call call{value, STR("/Script/Engine.ActorComponent:K2_DestroyComponent"), 1, sizeof(void*)};
        if (!call.object(STR("Object"), 0, object_type)) return;
        call.copy_at(0, owner(value));
        call.invoke(value);
    }

    void retire_particle(U::UObject* value)
    {
        if (!exact(value, niagara)) return;
        invoke_empty(value, STR("/Script/Engine.ActorComponent:Deactivate"));
        destroy(value);
    }

    void retire_audio(U::UObject* value)
    {
        if (!exact(value, audio)) return;
        invoke_empty(value, STR("/Script/Engine.AudioComponent:Stop"));
        destroy(value);
    }

    void retire_post(Projection& state, U::UObject* pawn)
    {
        if (auto* post = state.post.Get(); owned(post, pawn, post_process))
        {
            write_flag(post, STR("bEnabled"), false);
            destroy(post);
        }
        state.post = U::FWeakObjectPtr{};
        state.material = U::FWeakObjectPtr{};
        state.requested_fog.reset();
        state.observed_fog.reset();
    }

    void retire_projection(Projection& state, U::UObject* pawn)
    {
        retire_particle(state.particles.Get());
        retire_audio(state.audio.Get());
        retire_post(state, pawn);
        state = {};
    }

    bool stock_storm(U::UObject* storm, U::UObject* day, U::UWorld* world)
    {
        if (!live_actor(storm, world) || object_field(storm, STR("DayControler_Ref")) != day ||
            read_bool(storm, STR("/Script/Engine.Actor:HasAuthority")) != true) return false;
        return std::ranges::any_of(stock::profiles, [&](const stock::Profile& profile) {
            return storm->GetClassPrivate() == find<U::UClass>(profile.variant);
        });
    }

    void restore_local(Lease& current)
    {
        auto& local = current.local;
        auto* storm = local.storm.Get();
        auto* world = static_cast<U::UWorld*>(current.world.Get());
        if (auto* day = current.day.Get(); live(day) && live_actor(day, world) && stock_storm(storm, day, world))
        {
            if (auto* sound = local.audio.Get(); owned(sound, storm, audio) &&
                sound == object_field(storm, STR("Ambiant_SFX"))) set_volume(sound, local.volume);
            if (auto* particle = local.particles.Get(); owned(particle, storm, niagara) &&
                particle == object_field(storm, STR("Ambiant_PFX"))) set_visible(particle, local.visible);
            if (auto* post = local.post.Get(); owned(post, storm, post_process) &&
                post == object_field(storm, STR("PostProcess"))) write_flag(post, STR("bEnabled"), local.enabled);
        }
        local = {};
    }

    void suppress_local(Lease& current)
    {
        auto* day = current.day.Get();
        auto* storm = object_field(day, STR("LocalStorm"));
        if (!stock_storm(storm, day, static_cast<U::UWorld*>(current.world.Get()))) storm = nullptr;
        if (storm != current.local.storm.Get()) restore_local(current);
        if (!storm) return;
        auto& local = current.local;
        local.storm = storm;
        // A stock storm can replace components after the first observation.
        if (auto* sound = object_field(storm, STR("Ambiant_SFX")); owned(sound, storm, audio))
        {
            if (auto* property = member<U::FFloatProperty>(sound, STR("VolumeMultiplier")))
            {
                const auto volume = property->GetPropertyValueInContainer(sound);
                if (std::isfinite(volume))
                {
                    if (local.audio.Get() != sound)
                    {
                        local.audio = sound;
                        local.volume = volume;
                    }
                    if (volume != 0.0f) set_volume(sound, 0.0f);
                }
            }
        }
        if (auto* particles = object_field(storm, STR("Ambiant_PFX")); owned(particles, storm, niagara))
        {
            if (const auto visible = read_bool(particles, read_visible))
            {
                if (local.particles.Get() != particles)
                {
                    local.particles = particles;
                    local.visible = *visible;
                }
                if (*visible) set_visible(particles, false);
            }
        }
        if (auto* post = object_field(storm, STR("PostProcess")); owned(post, storm, post_process))
        {
            if (const auto enabled = flag(post, STR("bEnabled")))
            {
                if (local.post.Get() != post)
                {
                    local.post = post;
                    local.enabled = *enabled;
                }
                if (*enabled) write_flag(post, STR("bEnabled"), false);
            }
        }
    }

    void release()
    {
        if (!active) return;
        auto previous = std::move(*active);
        active.reset();
        retire_projection(previous.projection, previous.pawn.Get());
        restore_local(previous);
    }

    U::UObject* add_particles(U::UObject* pawn, const U::TCHAR* path)
    {
        auto* payload = asset(path, system);
        if (!payload) return nullptr;
        auto* library = find(STR("/Script/Niagara.Default__NiagaraFunctionLibrary"));
        Call call{library, STR("/Script/Niagara.NiagaraFunctionLibrary:SpawnSystemAtLocation"), 10, 0x68, true};
        const auto* pool = call.param<U::FEnumProperty>(STR("PoolingMethod"), 0x5a, 1);
        if (!call.object(STR("WorldContextObject"), 0, object_type) || !call.object(STR("SystemTemplate"), 8, system) ||
            !call.structure(STR("Location"), 0x10, sizeof(Vector), vector_type) ||
            !call.structure(STR("Rotation"), 0x28, sizeof(Vector), rotator_type) ||
            !call.structure(STR("Scale"), 0x40, sizeof(Vector), vector_type) ||
            !call.set_bool(STR("bAutoDestroy"), 0x58, false) || !call.set_bool(STR("bAutoActivate"), 0x59, true) ||
            !pool || pool->GetEnum().Get() != find<U::UEnum>(STR("/Script/Niagara.ENCPoolMethod")) ||
            !call.set_bool(STR("bPreCullCheck"), 0x5b, false) || !call.object(STR("ReturnValue"), 0x60, niagara, true))
            return nullptr;
        call.copy_at(0, pawn);
        call.copy_at(8, payload);
        // Stock DayCycle places LocalStorm at the origin. Its ambient Niagara offset is 100 m.
        call.copy_at(0x10, Vector{0.0, 0.0, 10000.0});
        call.copy_at(0x40, Vector{1.0, 1.0, 1.0});
        call.invoke(library);
        auto* created = call.output(0x60);
        if (exact(created, niagara) && object_field(created, STR("Asset")) == payload) return created;
        retire_particle(created);
        return nullptr;
    }

    bool attached_audio(U::UObject* value, U::UObject* root, U::UObject* pawn)
    {
        if (!exact(value, audio) || !live(root) || object_field(value, STR("AttachParent")) != root) return false;
        auto* attached_owner = owner(value);
        return !attached_owner || attached_owner == pawn;
    }

    void fade_in(U::UObject* emitter, float time)
    {
        Call fade{emitter, STR("/Script/Engine.AudioComponent:FadeIn"), 4, 13};
        const auto* curve = fade.param<U::FEnumProperty>(STR("FadeCurve"), 12, 1);
        if (!curve || curve->GetEnum().Get() != find<U::UEnum>(STR("/Script/Engine.EAudioFaderCurve")) ||
            !fade.param<U::FFloatProperty>(STR("FadeInDuration"), 0, 4) ||
            !fade.param<U::FFloatProperty>(STR("FadeVolumeLevel"), 4, 4) ||
            !fade.param<U::FFloatProperty>(STR("StartTime"), 8, 4)) return;
        fade.copy_at(0, time);
        fade.copy_at(4, 1.0f);
        fade.invoke(emitter);
    }

    U::UObject* add_sound(U::UObject* pawn, U::UObject* root, const U::TCHAR* path,
        float volume, float pitch, float fade)
    {
        auto* payload = asset(path, wave);
        if (!payload) return nullptr;
        auto* library = find(STR("/Script/Engine.Default__GameplayStatics"));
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
            !call.set_bool(STR("bAutoDestroy"), 0x68, false) || !call.object(STR("ReturnValue"), 0x70, audio, true))
            return nullptr;
        call.copy_at(0, payload);
        call.copy_at(8, root);
        call.copy_at(0x10, U::FName{});
        call.copy_at(0x4c, volume);
        call.copy_at(0x50, pitch);
        call.invoke(library);
        auto* created = call.output(0x70);
        if (attached_audio(created, root, pawn) && object_field(created, STR("Sound")) == payload)
        {
            if (fade > 0.0f) fade_in(created, fade);
            return created;
        }
        retire_audio(created);
        return nullptr;
    }

    U::UObject* add_post(U::UObject* pawn)
    {
        auto* type = find<U::UClass>(post_process);
        if (!type) return nullptr;
        Call add{pawn, STR("/Script/Engine.Actor:AddComponentByClass"), 5, 0x80};
        Call finish{pawn, STR("/Script/Engine.Actor:FinishAddComponent"), 3, 0x70};
        const auto* kind = add.param<U::FClassProperty>(STR("Class"), 0, 8);
        if (!kind || kind->GetMetaClass().Get() != find<U::UClass>(component) ||
            !add.set_bool(STR("bManualAttachment"), 8, false) ||
            !add.structure(STR("RelativeTransform"), 0x10, 0x60, transform_type) ||
            !add.set_bool(STR("bDeferredFinish"), 0x70, true) || !add.object(STR("ReturnValue"), 0x78, component, true) ||
            !finish.object(STR("Component"), 0, component) || !finish.set_bool(STR("bManualAttachment"), 8, false) ||
            !finish.structure(STR("RelativeTransform"), 0x10, 0x60, transform_type)) return nullptr;
        U::FTransform_As500Plus transform;
        transform = U::FTransform{};
        add.copy_at(0, type);
        add.copy_at(0x10, transform);
        add.invoke(pawn);
        auto* created = add.output(0x78);
        if (!owned(created, pawn, post_process) || created->GetOuterPrivate() != pawn) return nullptr;
        auto* weight = member<U::FFloatProperty>(created, STR("BlendWeight"));
        if (!weight || !write_flag(created, STR("bEnabled"), false) ||
            !write_flag(created, STR("bUnbound"), true))
        {
            destroy(created);
            return nullptr;
        }
        weight->SetPropertyValueInContainer(created, 1.0f);
        finish.copy_at(0, created);
        finish.copy_at(0x10, transform);
        finish.invoke(pawn);
        return owned(created, pawn, post_process) ? created : nullptr;
    }

    U::UObject* add_material(U::UObject* pawn, const U::TCHAR* path)
    {
        auto* payload = asset(path, material);
        if (!payload) return nullptr;
        auto* library = find(STR("/Script/Engine.Default__KismetMaterialLibrary"));
        Call call{library, STR("/Script/Engine.KismetMaterialLibrary:CreateDynamicMaterialInstance"), 5, 0x28, true};
        const auto* flags = call.param<U::FEnumProperty>(STR("CreationFlags"), 0x18, 1);
        if (!call.object(STR("WorldContextObject"), 0, object_type) ||
            !call.object(STR("Parent"), 8, STR("/Script/Engine.MaterialInterface")) ||
            !call.param<U::FNameProperty>(STR("OptionalName"), 0x10, sizeof(U::FName)) ||
            !flags || flags->GetEnum().Get() != find<U::UEnum>(STR("/Script/Engine.EMIDCreationFlags")) ||
            !call.object(STR("ReturnValue"), 0x20, dynamic_material, true)) return nullptr;
        call.copy_at(0, pawn);
        call.copy_at(8, payload);
        call.copy_at(0x10, U::FName{});
        call.copy_at(0x18, std::uint8_t{1}); // Transient.
        call.invoke(library);
        auto* created = call.output(0x20);
        return exact(created, dynamic_material) && object_field(created, STR("Parent")) == payload ? created : nullptr;
    }

    bool attach_fog(U::UObject* post, U::UObject* instance, bool attach)
    {
        auto* settings = member<U::FStructProperty>(post, STR("Settings"));
        if (!settings || settings->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.PostProcessSettings")))
            return false;
        auto* blends = field<U::FStructProperty>(settings->GetStruct().Get(), STR("WeightedBlendables"));
        if (!blends || blends->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendables")))
            return false;
        auto* property = field<U::FArrayProperty>(blends->GetStruct().Get(), STR("Array"));
        auto* entry = property ? U::CastField<U::FStructProperty>(property->GetInner()) : nullptr;
        if (!entry || entry->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendable"))) return false;
        auto* weight = field<U::FFloatProperty>(entry->GetStruct().Get(), STR("Weight"));
        auto* value = field<U::FObjectProperty>(entry->GetStruct().Get(), STR("Object"));
        if (!weight || !value || value->GetPropertyClass().Get() != find<U::UClass>(object_type)) return false;
        auto* settings_value = settings->ContainerPtrToValuePtr<void>(post);
        auto* blend_value = blends->ContainerPtrToValuePtr<void>(settings_value);
        U::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(blend_value));
        if (attach)
        {
            if (rows.Num() != 0) return false;
            auto* row = rows.GetRawPtr(rows.AddValues(1));
            weight->SetPropertyValueInContainer(row, 1.0f);
            value->SetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(row), instance);
        }
        if (rows.Num() != 1) return false;
        auto* row = rows.GetRawPtr(0);
        return weight->GetPropertyValueInContainer(row) == 1.0f &&
            value->GetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(row)) == instance;
    }

    std::optional<float> project_scalar(U::UObject* instance, const U::TCHAR* parameter, float amount)
    {
        const U::FName name{parameter, U::FNAME_Find};
        Call set{instance, STR("/Script/Engine.MaterialInstanceDynamic:SetScalarParameterValue"), 2, 12};
        Call get{instance, STR("/Script/Engine.MaterialInstanceDynamic:K2_GetScalarParameterValue"), 2, 12};
        if (name.IsNone() || !set.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !set.param<U::FFloatProperty>(STR("Value"), 8, 4) ||
            !get.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !get.param<U::FFloatProperty>(STR("ReturnValue"), 8, 4, true)) return {};
        set.copy_at(0, name);
        set.copy_at(8, amount);
        set.invoke(instance);
        get.copy_at(0, name);
        get.invoke(instance);
        float observed{};
        std::memcpy(&observed, get.data.data() + 8, sizeof(observed));
        if (!std::isfinite(observed) || std::abs(observed - amount) > 0.005f) return {};
        return observed;
    }

    std::optional<Tint> project_tint(U::UObject* instance, const Tint& tint)
    {
        const U::FName name{STR("Color"), U::FNAME_Find};
        Call set{instance, STR("/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue"), 2, 24};
        Call get{instance, STR("/Script/Engine.MaterialInstanceDynamic:K2_GetVectorParameterValue"), 2, 24};
        auto* ret = get.param<U::FStructProperty>(STR("ReturnValue"), 8, sizeof(Tint), true);
        if (name.IsNone() || !set.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !set.structure(STR("Value"), 8, sizeof(Tint), color_type) ||
            !get.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !ret || ret->GetStruct().Get() != find<U::UScriptStruct>(color_type)) return {};
        set.copy_at(0, name);
        set.copy_at(8, tint);
        set.invoke(instance);
        get.copy_at(0, name);
        get.invoke(instance);
        Tint result{};
        std::memcpy(&result, get.data.data() + 8, sizeof(Tint));
        for (std::size_t index = 0; index < result.size(); ++index)
            if (!std::isfinite(result[index]) || std::abs(result[index] - tint[index]) > 0.005f) return {};
        return result;
    }

    void project_fog(Lease& current, int max_attempts)
    {
        auto& projection = current.projection;
        auto* pawn = current.pawn.Get();
        const auto& fog = current.report.fog;
        if (!fog)
        {
            retire_post(projection, pawn);
            projection.fog_attempts = 0;
            return;
        }
        auto* post = projection.post.Get();
        auto* instance = projection.material.Get();
        const bool qualified = owned(post, pawn, post_process) && exact(instance, dynamic_material) &&
            attach_fog(post, instance, false);
        if (qualified && projection.requested_fog == fog && flag(post, STR("bEnabled")) == true) return;
        if (!qualified)
        {
            retire_post(projection, pawn);
            if (projection.fog_attempts >= max_attempts) return;
            ++projection.fog_attempts;
            post = add_post(pawn);
            if (!post) return;
            projection.post = post;
            instance = add_material(pawn, current.report.variant->fog);
            if (!instance || !attach_fog(post, instance, true))
            {
                retire_post(projection, pawn);
                return;
            }
            projection.material = instance;
        }
        projection.observed_fog.reset();
        write_flag(post, STR("bEnabled"), false);
        const auto density = project_scalar(instance, STR("Density"), fog->density);
        const auto distance = project_scalar(instance, STR("StartDistance"), fog->start);
        const auto tint = project_tint(instance, fog->tint);
        if (!density || !distance || !tint || !write_flag(post, STR("bEnabled"), true))
        {
            retire_post(projection, pawn);
            return;
        }
        projection.requested_fog = fog;
        projection.observed_fog = Fog{*density, *distance, *tint};
        projection.fog_attempts = 0;
    }

    void project(Lease& current)
    {
        auto& projection = current.projection;
        auto* pawn = current.pawn.Get();
        const auto& report = current.report;
        if (!report.variant)
        {
            retire_projection(projection, pawn);
            return;
        }
        static const bool null_renderer = isolated_switch(L"-nullrhi");
        static const bool muted = isolated_switch(L"-nosound");
        const int max_attempts = isolated() ? 1 : 3;
        if (!report.particles)
        {
            retire_particle(projection.particles.Get());
            projection.particles = U::FWeakObjectPtr{};
            projection.particle_attempts = 0;
        }
        else if (!null_renderer && !exact(projection.particles.Get(), niagara) && projection.particle_attempts < max_attempts)
        {
            ++projection.particle_attempts;
            projection.particles = add_particles(pawn, report.variant->particle);
        }

        auto* root = object_field(pawn, STR("RootComponent"));
        auto* root_type = find<U::UClass>(scene);
        if (!report.sound || !live(root) || !root_type || !root->IsA(root_type) || owner(root) != pawn) root = nullptr;
        if (!root || root != projection.root.Get())
        {
            retire_audio(projection.audio.Get());
            projection.audio = U::FWeakObjectPtr{};
            projection.root = root;
            projection.volume.reset();
            projection.audio_attempts = 0;
        }
        if (root && !muted)
        {
            const auto amount = static_cast<float>(report.phase == Phase::fading ? report.volume * report.blend : report.volume);
            if (!attached_audio(projection.audio.Get(), root, pawn) && projection.audio_attempts < max_attempts)
            {
                retire_audio(projection.audio.Get());
                ++projection.audio_attempts;
                const auto fade = report.phase == Phase::active ? static_cast<float>(report.fade) : 0.0f;
                projection.audio = add_sound(pawn, root, report.variant->sound, amount, report.variant->pitch, fade);
                projection.volume.reset();
            }
            if (projection.volume != amount && attached_audio(projection.audio.Get(), root, pawn) &&
                set_volume(projection.audio.Get(), amount)) projection.volume = amount;
        }
        project_fog(current, max_attempts);
    }

    std::string status(const Lease& current)
    {
        const auto& report = current.report;
        if (!report.variant) return std::format("native-weather-ambience-guest\t{}\tidle\n", current.visit);
        const auto& projection = current.projection;
        const auto variant = wire_path(report.variant->variant);
        const auto phase = report.phase == Phase::active ? "active" : "fading";
        const bool particle = exact(projection.particles.Get(), niagara);
        const bool sound = attached_audio(projection.audio.Get(), projection.root.Get(), current.pawn.Get());
        const bool fog = projection.observed_fog.has_value() &&
            owned(projection.post.Get(), current.pawn.Get(), post_process) &&
            flag(projection.post.Get(), STR("bEnabled")) == true && exact(projection.material.Get(), dynamic_material);
        auto rows = std::format("native-weather-ambience-guest\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            current.visit, phase, variant, report.level, report.blend, wire_path(report.particles ? report.variant->particle : nullptr),
            wire_path(report.sound ? report.variant->sound : nullptr), report.volume, int(particle), int(sound), int(fog));
        if (fog)
        {
            const auto& observed = *projection.observed_fog;
            rows += std::format("native-weather-ambience-guest-fog\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                current.visit, variant, wire_path(report.variant->fog), observed.density, observed.start,
                observed.tint[0], observed.tint[1], observed.tint[2], observed.tint[3]);
        }
        return rows;
    }

    bool same_lease(const Lease& current, U::UWorld* world, const guest::ClockSeat& seat, U::UObject* day,
        std::string_view visit, std::string_view map)
    {
        return current.world.Get() == world && current.connection.Get() == seat.connection &&
            current.pawn.Get() == seat.pawn && current.save.Get() == seat.save && current.day.Get() == day &&
            current.visit == visit && current.map == map;
    }

    std::string reply(std::string_view nonce, std::int64_t sequence, std::string_view map, std::string_view pawn,
        std::string_view reason, std::string_view frame = {}, bool idle = false)
    {
        auto text = std::format("native-weather-ambience-reply\t1\t{}\t{}\t{}\nack\t{}\t{}\t{}\n",
            sequence, map, pawn, nonce, reason.empty() ? "accepted" : "refused",
            reason.empty() ? (idle ? "cleared" : "projected") : reason);
        text.append(frame);
        return text;
    }

    bool safe_field(std::string_view value)
    {
        return !value.empty() && value.size() <= 512 && value.find_first_of("\t\r\n") == value.npos;
    }

    std::string apply(U::UWorld* world, std::span<const std::string_view> fields, std::int64_t sequence)
    {
        constexpr std::string_view invalid = "guest_weather_ambience_scope_unavailable";
        const auto report = parse(fields);
        if (!report) return reply(fields[0], sequence, "-", "-", "guest_weather_ambience_payload_unavailable");
        const auto map = world ? silverfish::session_observation::world_package(world) : std::string{};
        const auto visit = fields[2];
        if (!safe_field(map)) return reply(fields[0], sequence, "-", "-", invalid);
        const auto seat = guest::clock_seat(world, visit, map);
        auto* day = seat ? view::storm_day(world, visit, map) : nullptr;
        if (!seat || !day) return reply(fields[0], sequence, map, "-", invalid);
        const auto pawn = RC::to_utf8_string(seat->pawn->GetFullName());
        if (!safe_field(pawn)) return reply(fields[0], sequence, map, "-", invalid);
        if (!active || !same_lease(*active, world, *seat, day, visit, map))
        {
            release();
            active.emplace();
            active->world = world;
            active->pawn = seat->pawn;
            active->day = day;
            active->connection = seat->connection;
            active->save = seat->save;
            active->visit = visit;
            active->map = map;
        }
        auto& current = *active;
        if (current.report.variant != report->variant ||
            (current.report.phase == Phase::fading && report->phase == Phase::active))
            retire_projection(current.projection, seat->pawn);
        current.report = *report;
        current.expires = Clock::now() + lease_duration;
        current.next_check = Clock::now() + check_interval;
        suppress_local(current);
        project(current);
        current.frame = status(current);
        return reply(fields[0], sequence, map, pawn, {}, current.frame, report->phase == Phase::idle);
    }
}

namespace silverfish::native_guest_storm_ambience
{
    std::string apply_ordinary(U::UWorld* world, std::span<const std::string_view> fields, std::int64_t sequence)
    {
        if (!U::IsInGameThreadRaw() || fields.empty()) return {};
        try { return apply(world, fields, sequence); }
        catch (const std::exception&)
        {
            release();
            return reply(fields[0], sequence, "-", "-", "guest_weather_ambience_native_unavailable");
        }
    }

    std::string rows(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !active) return {};
        try
        {
            const auto now = Clock::now();
            if (active->world.Get() != world || active->expires <= now)
            {
                release();
                return {};
            }
            if (now < active->next_check) return active->frame;
            // Weather retirement can also clear this projection. Borrow no lease data across that call.
            const auto map = active->map, visit = active->visit;
            const auto seat = guest::clock_seat(world, visit, map);
            auto* day = seat ? view::storm_day(world, visit, map) : nullptr;
            if (!active || !seat || !day || !same_lease(*active, world, *seat, day, visit, map))
            {
                release();
                return {};
            }
            active->next_check = now + check_interval;
            suppress_local(*active);
            active->frame = status(*active);
            return active->frame;
        }
        catch (const std::exception&) { release(); return {}; }
    }

    void clear(U::UWorld* world)
    {
        if (U::IsInGameThreadRaw() && active && (!world || active->world.Get() == world)) release();
    }
}
