#include "stock_footsteps.hpp"

#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string>

namespace footsteps = silverfish::native_stock_footsteps;
namespace observation = silverfish::session_observation;

namespace
{
    namespace U = RC::Unreal;
    namespace stock = silverfish::weather_reflection;
    using Clock = std::chrono::steady_clock;
    using Vector = std::array<double, 3>;
    using Text = std::basic_string<U::TCHAR>;
    using TextView = std::basic_string_view<U::TCHAR>;

    constexpr auto player_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto camera_class = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C");
    constexpr auto power_armor_class = STR("/Game/Classes/Armor_Items/PowerArmor/PowerArmor_Master_BP.PowerArmor_Master_BP_C");
    constexpr auto take_picture = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C:TakePicture");
    constexpr auto player_step = STR("/Game/Classes/Player/Player_FP.Player_FP_C:PlayFootStep");
    constexpr auto capsule_class = STR("/Script/Engine.CapsuleComponent");
    constexpr auto scene_class = STR("/Script/Engine.SceneComponent");
    constexpr auto cue_class = STR("/Script/Engine.SoundCue");
    constexpr auto sound_class = STR("/Script/Engine.SoundBase");
    constexpr auto attenuation_class = STR("/Script/Engine.SoundAttenuation");
    constexpr auto concurrency_class = STR("/Script/Engine.SoundConcurrency");
    constexpr auto attenuation_path = STR("/Game/Assets/Sounds/SoundClasses/Player_FootStep_Attenuation.Player_FootStep_Attenuation");
    constexpr auto concurrency_path = STR("/Game/Assets/Sounds/SoundClasses/SoundCon_FootSteps.SoundCon_FootSteps");
    constexpr auto attached_path = STR("/Script/Engine.GameplayStatics:SpawnSoundAttached");
    constexpr auto local_audio_path = STR("/Script/Engine.GameplayStatics:PlaySound2D");
    constexpr auto statics_path = STR("/Script/Engine.Default__GameplayStatics");
    constexpr auto shutter_path = STR("/Game/Assets/Sounds/CUEs/Equipment_Cues/Cam_TakePhoto_Cue.Cam_TakePhoto_Cue");
    constexpr auto shutter_attenuation = STR("/Game/Assets/Sounds/SoundClasses/SmallSound_Attenuation.SmallSound_Attenuation");
    constexpr std::string_view shutter = "CameraShutter";
    constexpr std::string_view armor_layer = "ArmorLayer";
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotation_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto trash_path = STR("/Game/Assets/Sounds/CUEs/PhysImpact_Cues/Impact_Trash_Cue.Impact_Trash_Cue");
    constexpr TextView cue_prefix = STR("/Game/Assets/Sounds/CUEs/FootStep_Cues/FootStep_");
    constexpr TextView cue_separator = STR("_Cue.FootStep_");
    constexpr TextView cue_suffix = STR("_Cue");
    constexpr auto cue_lifetime = std::chrono::milliseconds(160);
    constexpr auto duplicate_window = std::chrono::milliseconds(8);
    constexpr std::size_t cue_limit = 16;

    struct Surface
    {
        std::string_view kind;
        TextView asset_name;
    };

    constexpr std::array surfaces{
        Surface{"Brush", STR("Brush")}, Surface{"Carpet", STR("Carpet")}, Surface{"ChainLink", STR("ChainLink")},
        Surface{"Default", STR("Default")}, Surface{"Dirt", STR("Dirt")}, Surface{"Glass", STR("Glass")},
        Surface{"Goop", STR("Goop")}, Surface{"Grass", STR("Grass")}, Surface{"Metal", STR("Metal")},
        Surface{"MetalLadder", STR("MetalLadder")}, Surface{"Sand", STR("Sand")}, Surface{"Stone", STR("Stone")},
        Surface{"Water_Deep", STR("Water_Deep")}, Surface{"Water_Shallow", STR("Water_Shallow")},
        Surface{"Wood", STR("Wood")}, Surface{"Trash", {}},
    };

    struct CaptureSchema
    {
        U::FObjectProperty *sound{}, *component{}, *attenuation{}, *concurrency{};
        U::FFloatProperty *volume{}, *pitch{};
    };

    struct LocalAudioSchema
    {
        U::FObjectProperty *context{}, *sound{}, *concurrency{}, *owner{};
        U::FFloatProperty *volume{}, *pitch{}, *start{};
        U::FBoolProperty* ui{};
    };

    enum class Lane : std::size_t { surface, shutter, armor, count };

    struct ObservedCue
    {
        footsteps::Cue cue;
        Clock::time_point at;
    };

    struct PlayedCue
    {
        U::FWeakObjectPtr source;
        std::array<std::uint32_t, static_cast<std::size_t>(Lane::count)> sequence{};
    };

    struct Visit
    {
        U::FWeakObjectPtr world, driver, server, controller, listener, capsule, attenuation, concurrency;
        std::string id;
        bool host{};
        std::array<ObservedCue, cue_limit> captured{};
        std::array<PlayedCue, observation::host_roster_limit> played{};
        std::size_t captured_count{};
        std::array<ObservedCue, static_cast<std::size_t>(Lane::count)> last{};
    };

    thread_local Visit visit;
    U::FWeakObjectPtr capture_function;
    U::FWeakObjectPtr local_audio_function;
    U::CallbackId capture_hook = U::InvalidCallbackId;
    U::CallbackId local_audio_hook = U::InvalidCallbackId;
    Clock::time_point next_local_audio_install{};
    std::uint32_t sequence{};

    bool visit_id(std::string_view id)
    {
        return id.size() == 32 && id != "00000000000000000000000000000000" &&
            std::ranges::all_of(id, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
    }

    U::UObject* loaded_asset(const U::TCHAR* path, const U::TCHAR* type)
    {
        auto* asset = stock::find(path);
        return stock::exact(asset, type) && asset->GetPathName() == path ? asset : nullptr;
    }

    std::optional<bool> is_local(U::UObject* pawn)
    {
        return stock::read_bool(pawn, STR("/Script/Engine.Pawn:IsLocallyControlled"));
    }

    bool stock_pawn(U::AActor* pawn, U::UWorld* world, unsigned role)
    {
        auto* field = stock::member<U::FByteProperty>(pawn, STR("Role"));
        return world && stock::exact(pawn, player_class) && stock::live_actor(pawn, world) &&
            field && field->GetPropertyValueInContainer(pawn) == role;
    }

    U::UObject* stock_capsule(U::AActor* pawn)
    {
        auto* capsule = stock::object_field(pawn, STR("CapsuleComponent"));
        return stock::exact(capsule, capsule_class) && capsule->GetOuterPrivate() == pawn &&
            capsule == stock::object_field(pawn, STR("RootComponent")) ? capsule : nullptr;
    }

    bool current_listener(U::UWorld* world, U::AActor* listener)
    {
        auto* driver = visit.driver.Get();
        auto* controller = visit.controller.Get();
        auto* server = visit.server.Get();
        return world && listener && visit.world.Get() == world && visit.listener.Get() == listener &&
            stock::live(driver) && driver == stock::object_field(world, STR("NetDriver")) &&
            stock::object_field(driver, STR("World")) == world &&
            stock::member<U::FObjectProperty>(driver, STR("ServerConnection")) &&
            stock::object_field(driver, STR("ServerConnection")) == server && visit.host == (server == nullptr) &&
            stock::live(controller) && stock::object_field(controller, STR("Pawn")) == listener &&
            stock::object_field(listener, STR("Controller")) == controller &&
            stock_pawn(listener, world, visit.host ? 3 : 2) && is_local(listener) == true;
    }

    Text cue_path(const Surface& surface)
    {
        if (surface.asset_name.empty()) return trash_path;
        Text path{cue_prefix};
        path.append(surface.asset_name).append(cue_separator).append(surface.asset_name).append(cue_suffix);
        return path;
    }

    const Surface* matching_surface(U::UObject* sound)
    {
        if (!stock::exact(sound, cue_class)) return nullptr;
        const auto stored = sound->GetPathName();
        TextView path{stored};
        if (path == trash_path) return &surfaces.back();
        if (!path.starts_with(cue_prefix) || !path.ends_with(cue_suffix)) return nullptr;
        path.remove_prefix(cue_prefix.size());
        path.remove_suffix(cue_suffix.size());
        const auto separator = path.find(cue_separator);
        if (separator == path.npos || path.substr(0, separator) != path.substr(separator + cue_separator.size()))
            return nullptr;
        const auto id = path.substr(0, separator);
        const auto found = std::ranges::find(surfaces, id, &Surface::asset_name);
        return found != surfaces.end() && !found->asset_name.empty() ? &*found : nullptr;
    }

    Lane lane(std::string_view cue)
    {
        if (cue == shutter) return Lane::shutter;
        if (cue == armor_layer) return Lane::armor;
        return Lane::surface;
    }

    U::UObject* object_parameter(U::FObjectProperty* property, const void* arguments)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(arguments));
    }

    U::UObject* active_armor_layer(U::AActor* pawn, U::UWorld* world)
    {
        if (!world || !stock::live(pawn)) return nullptr;
        auto* armor = stock::object_field(pawn, STR("PowerArmor"));
        auto* base = stock::find<U::UClass>(power_armor_class);
        auto* audio = stock::find<U::UClass>(sound_class);
        if (!base || !audio || !stock::live_actor(armor, world) || !armor->IsA(base) ||
            stock::flag(armor, STR("Active")) != true) return nullptr;
        const auto* player = stock::object_field(armor, STR("Player"));
        if (player && player != pawn) return nullptr;
        stock::Call attachment{armor, STR("/Script/Engine.Actor:GetAttachParentActor"), 1, sizeof(void*)};
        if (!attachment.object(STR("ReturnValue"), 0, STR("/Script/Engine.Actor"), true)) return nullptr;
        attachment.invoke(armor);
        if (attachment.output(0) != pawn) return nullptr;
        auto* sound = stock::object_field(armor, STR("WalkLayer"));
        return stock::live(sound) && sound->IsA(audio) ? sound : nullptr;
    }

    std::optional<CaptureSchema> capture_schema(U::UFunction* function)
    {
        auto* statics = stock::find(statics_path);
        stock::Call attached{statics, attached_path, 14, 0x78, true};
        if (!function || attached.target != function || function->GetOuterPrivate() != statics->GetClassPrivate() ||
            !attached.object(STR("Sound"), 0, sound_class) ||
            !attached.object(STR("AttachToComponent"), 8, scene_class) ||
            !attached.object(STR("AttenuationSettings"), 0x58, attenuation_class) ||
            !attached.object(STR("ConcurrencySettings"), 0x60, concurrency_class) ||
            !attached.object(STR("ReturnValue"), 0x70, STR("/Script/Engine.AudioComponent"), true)) return {};
        CaptureSchema fields{
            attached.param<U::FObjectProperty>(STR("Sound"), 0, sizeof(void*)),
            attached.param<U::FObjectProperty>(STR("AttachToComponent"), 8, sizeof(void*)),
            attached.param<U::FObjectProperty>(STR("AttenuationSettings"), 0x58, sizeof(void*)),
            attached.param<U::FObjectProperty>(STR("ConcurrencySettings"), 0x60, sizeof(void*)),
            attached.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x4c, sizeof(float)),
            attached.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x50, sizeof(float)),
        };
        return fields.volume && fields.pitch ? std::optional{fields} : std::nullopt;
    }

    std::optional<LocalAudioSchema> local_audio_schema(U::UFunction* function)
    {
        auto* statics = stock::find(statics_path);
        if (!function || !statics || function->GetParmsSize() < 0x31 || function->GetParmsSize() > 0x38 ||
            function->GetReturnProperty() || function->GetOuterPrivate() != statics->GetClassPrivate()) return {};
        stock::Call call{statics, local_audio_path, 8, function->GetParmsSize(), true};
        if (call.target != function || !call.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !call.object(STR("Sound"), 8, sound_class) || !call.object(STR("ConcurrencySettings"), 0x20, concurrency_class) ||
            !call.object(STR("OwningActor"), 0x28, STR("/Script/Engine.Actor"))) return {};
        LocalAudioSchema result{
            call.param<U::FObjectProperty>(STR("WorldContextObject"), 0, sizeof(void*)),
            call.param<U::FObjectProperty>(STR("Sound"), 8, sizeof(void*)),
            call.param<U::FObjectProperty>(STR("ConcurrencySettings"), 0x20, sizeof(void*)),
            call.param<U::FObjectProperty>(STR("OwningActor"), 0x28, sizeof(void*)),
            call.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x10, sizeof(float)),
            call.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x14, sizeof(float)),
            call.param<U::FFloatProperty>(STR("StartTime"), 0x18, sizeof(float)),
            call.param<U::FBoolProperty>(STR("bIsUISound"), 0x30, 1),
        };
        return result.volume && result.pitch && result.start && result.ui ? std::optional{result} : std::nullopt;
    }

    void expire_cues(Clock::time_point now)
    {
        const auto first = std::find_if(visit.captured.begin(), visit.captured.begin() + visit.captured_count,
            [now](const auto& row) { return now - row.at <= cue_lifetime; });
        const auto end = visit.captured.begin() + visit.captured_count;
        if (first != visit.captured.begin())
            visit.captured_count = static_cast<std::size_t>(std::move(first, end, visit.captured.begin()) - visit.captured.begin());
    }

    void record(std::string_view kind, float volume, float pitch)
    {
        if (!(volume > 0 && volume <= 4 && pitch > 0 && pitch <= 1)) return;
        const auto gain = static_cast<std::uint16_t>(std::lround(volume * 1000.0));
        const auto note = static_cast<std::uint16_t>(std::lround(pitch * 1000.0));
        if (!gain || !note) return;
        const auto now = Clock::now();
        auto& last = visit.last[static_cast<std::size_t>(lane(kind))];
        if (last.cue.surface == kind && last.cue.volume == gain && last.cue.pitch == note &&
            now - last.at <= duplicate_window) return;
        expire_cues(now);
        if (visit.captured_count == visit.captured.size())
        {
            std::move(visit.captured.begin() + 1, visit.captured.end(), visit.captured.begin());
            --visit.captured_count;
        }
        if (sequence == std::numeric_limits<std::uint32_t>::max()) sequence = 0;
        last = {{++sequence, kind, gain, note}, now};
        visit.captured[visit.captured_count++] = last;
    }

    void capture(const CaptureSchema& fields, const void* arguments)
    {
        auto* capsule = visit.capsule.Get();
        auto* attenuation = visit.attenuation.Get();
        auto* concurrency = visit.concurrency.Get();
        if (!arguments || !capsule || !attenuation || !concurrency) return;
        if (object_parameter(fields.component, arguments) != capsule || object_parameter(fields.attenuation, arguments) != attenuation ||
            object_parameter(fields.concurrency, arguments) != concurrency) return;
        auto* listener = U::Cast<U::AActor>(visit.listener.Get());
        auto* world = U::Cast<U::UWorld>(visit.world.Get());
        if (!current_listener(world, listener) || capsule != stock_capsule(listener)) return;
        const auto* surface = matching_surface(object_parameter(fields.sound, arguments));
        if (surface) record(surface->kind, fields.volume->GetPropertyValueInContainer(arguments),
            fields.pitch->GetPropertyValueInContainer(arguments));
    }

    void capture_local_audio(U::FFrame& frame, const LocalAudioSchema& fields)
    {
        const auto* arguments = frame.Locals();
        auto* caller = frame.PreviousFrame();
        if (!arguments || !caller || !caller->Node() || object_parameter(fields.context, arguments) != caller->Object() ||
            object_parameter(fields.concurrency, arguments) || object_parameter(fields.owner, arguments) ||
            fields.volume->GetPropertyValueInContainer(arguments) != 1.0f ||
            fields.start->GetPropertyValueInContainer(arguments) != 0.0f) return;
        auto* world = U::Cast<U::UWorld>(visit.world.Get());
        auto* listener = U::Cast<U::AActor>(visit.listener.Get());
        auto* sound = object_parameter(fields.sound, arguments);
        const float pitch = fields.pitch->GetPropertyValueInContainer(arguments);
        const bool ui = fields.ui->GetPropertyValueInContainer(arguments);
        if (ui)
        {
            auto* camera = caller->Object();
            if (pitch != 1.0f || caller->Node() != stock::find<U::UFunction>(take_picture) ||
                !stock::exact(camera, camera_class) || !stock::live_actor(camera, world) ||
                stock::object_field(listener, STR("EquipedItem")) != camera ||
                stock::object_field(camera, STR("User")) != listener ||
                !sound || sound != loaded_asset(shutter_path, cue_class) || !current_listener(world, listener)) return;
            record(shutter, 1, 1);
            return;
        }
        if ((pitch == .9f || pitch == 1.f) && caller->Object() == listener && caller->Node() == stock::find<U::UFunction>(player_step) &&
            current_listener(world, listener) && sound && sound == active_armor_layer(listener, world))
            record(armor_layer, 1, pitch);
    }

    std::optional<Vector> foot_position(U::UObject* capsule)
    {
        stock::Call position{capsule, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(Vector)};
        stock::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, sizeof(float)};
        auto* point_result = position.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(Vector), true);
        if (!point_result || point_result->GetStruct().Get() != stock::find<U::UScriptStruct>(vector_type) ||
            !height.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true)) return {};
        position.invoke(capsule);
        height.invoke(capsule);
        Vector point{};
        float half{};
        std::memcpy(point.data(), position.data.data(), sizeof(point));
        std::memcpy(&half, height.data.data(), sizeof(half));
        if (!(half > 0 && half <= 300)) return {};
        point[2] -= half;
        if (!std::ranges::all_of(point, [](double axis) { return std::abs(axis) <= 1e7; })) return {};
        return point;
    }

    std::optional<Vector> observer_position(U::AActor* source, Lane layer)
    {
        if (layer == Lane::surface) return foot_position(stock_capsule(source));
        auto origin = source->K2_GetActorLocation();
        Vector point{origin.GetX(), origin.GetY(), origin.GetZ()};
        if (layer == Lane::shutter)
        {
            auto* height = stock::member<U::FFloatProperty>(source, STR("BaseEyeHeight"));
            if (!height) return {};
            const auto eye = height->GetPropertyValueInContainer(source);
            if (!std::isfinite(eye)) return {};
            point[2] += std::clamp(eye, 0.f, 100.f);
        }
        return std::ranges::all_of(point, [](double axis) { return std::abs(axis) <= 1e7; }) ? std::optional{point} : std::nullopt;
    }

    bool play_audio(U::AActor* listener, U::AActor* source, U::UObject* sound, U::UObject* attenuation,
        U::UObject* concurrency, const Vector& point, const footsteps::Cue& cue)
    {
        auto* statics = stock::find(statics_path);
        if (!sound || !attenuation) return false;
        stock::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) || !play.object(STR("Sound"), 8, sound_class) ||
            !play.structure(STR("Location"), 0x10, sizeof(Vector), vector_type) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(Vector), rotation_type) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("StartTime"), 0x48, sizeof(float)) ||
            !play.object(STR("AttenuationSettings"), 0x50, attenuation_class) ||
            !play.object(STR("ConcurrencySettings"), 0x58, concurrency_class) ||
            !play.object(STR("OwningActor"), 0x60, STR("/Script/Engine.Actor")) ||
            !play.object(STR("InitialParams"), 0x68, STR("/Script/Engine.InitialActiveSoundParams"))) return false;
        play.copy_at(0, listener);
        play.copy_at(8, sound);
        play.copy_at(0x10, point);
        play.copy_at(0x40, static_cast<float>(cue.volume) / 1000.0f);
        play.copy_at(0x44, static_cast<float>(cue.pitch) / 1000.0f);
        play.copy_at(0x50, attenuation);
        play.copy_at(0x58, concurrency);
        play.copy_at(0x60, source);
        play.invoke(statics);
        return true;
    }
}

void footsteps::install_hooks()
{
    if (!U::IsInGameThreadRaw()) return;
    if (!available())
    {
        auto* function = stock::find<U::UFunction>(attached_path);
        if (const auto schema = capture_schema(function))
        {
            capture_hook = function->RegisterPreHook(
                [function, fields = *schema](U::UnrealScriptFunctionCallableContext& call, void*) {
                    if (!U::IsInGameThreadRaw() || visit.id.empty() ||
                        (call.TheStack.Node() != function && call.TheStack.CurrentNativeFunction() != function)) return;
                    capture(fields, call.TheStack.Locals());
                }, nullptr);
            if (capture_hook != U::InvalidCallbackId) capture_function = function;
        }
    }
    const auto now = Clock::now();
    if ((local_audio_hook != U::InvalidCallbackId && local_audio_function.Get()) || now < next_local_audio_install) return;
    next_local_audio_install = now + std::chrono::seconds(1);
    auto* function = stock::find<U::UFunction>(local_audio_path);
    if (const auto schema = local_audio_schema(function))
    {
        local_audio_hook = function->RegisterPreHook(
            [function, fields = *schema](U::UnrealScriptFunctionCallableContext& call, void*) {
                if (U::IsInGameThreadRaw() && !visit.id.empty() &&
                    (call.TheStack.Node() == function || call.TheStack.CurrentNativeFunction() == function))
                    capture_local_audio(call.TheStack, fields);
            }, nullptr);
        if (local_audio_hook != U::InvalidCallbackId) local_audio_function = function;
    }
}

void footsteps::uninstall_hooks()
{
    if (!U::IsInGameThreadRaw()) return;
    auto* function = U::Cast<U::UFunction>(capture_function.Get());
    if (function && capture_hook != U::InvalidCallbackId) function->UnregisterHook(capture_hook);
    auto* audio = U::Cast<U::UFunction>(local_audio_function.Get());
    if (audio && local_audio_hook != U::InvalidCallbackId) audio->UnregisterHook(local_audio_hook);
    capture_function.Reset();
    local_audio_function.Reset();
    capture_hook = U::InvalidCallbackId;
    local_audio_hook = U::InvalidCallbackId;
    next_local_audio_install = {};
    clear();
}

bool footsteps::available()
{
    return U::IsInGameThreadRaw() && capture_hook != U::InvalidCallbackId && capture_function.Get();
}

bool footsteps::observe(const observation::Snapshot& seat, std::string_view id)
{
    if (!U::IsInGameThreadRaw()) return false;
    if (!visit_id(id) || seat.pawns.empty() || !stock::live(seat.world) || !stock::live(seat.driver) ||
        !stock::live(seat.controller) || seat.pawns.front().controller != seat.controller)
    {
        clear();
        return false;
    }
    auto* listener = seat.pawns.front().actor;
    if (visit.world.Get() != seat.world || visit.listener.Get() != listener || visit.driver.Get() != seat.driver ||
        visit.controller.Get() != seat.controller || visit.server.Get() != seat.server_connection || visit.id != id)
    {
        clear();
        visit.world = seat.world;
        visit.driver = seat.driver;
        visit.server = seat.server_connection;
        visit.controller = seat.controller;
        visit.listener = listener;
        visit.id = id;
        visit.host = seat.server_connection == nullptr;
    }
    if (!current_listener(seat.world, listener))
    {
        clear();
        return false;
    }
    visit.capsule = stock_capsule(listener);
    if (!visit.attenuation.Get()) visit.attenuation = loaded_asset(attenuation_path, attenuation_class);
    if (!visit.concurrency.Get()) visit.concurrency = loaded_asset(concurrency_path, concurrency_class);
    if (!available() || local_audio_hook == U::InvalidCallbackId) install_hooks();
    return available() && visit.capsule.Get();
}

std::optional<int> footsteps::player_id(U::UWorld* world, U::AActor* pawn)
{
    if (!U::IsInGameThreadRaw() || !stock::exact(pawn, player_class) || !stock::live_actor(pawn, world)) return {};
    auto* state = stock::object_field(pawn, STR("PlayerState"));
    auto* type = stock::find<U::UClass>(STR("/Script/Engine.PlayerState"));
    if (!type || !stock::live_actor(state, world) || !state->IsA(type)) return {};
    auto* identity = stock::member<U::FIntProperty>(state, STR("PlayerId"));
    if (!identity) return {};
    const auto id = identity->GetPropertyValueInContainer(state);
    return id >= 0 ? std::optional<int>{id} : std::nullopt;
}

std::vector<footsteps::Cue> footsteps::take(U::UWorld* world, U::AActor* listener, std::string_view id)
{
    if (!U::IsInGameThreadRaw() || id != visit.id || !visit.captured_count || !current_listener(world, listener))
        return {};
    expire_cues(Clock::now());
    std::vector<Cue> result;
    result.reserve(visit.captured_count);
    for (std::size_t index = 0; index < visit.captured_count; ++index) result.push_back(visit.captured[index].cue);
    visit.captured_count = 0;
    return result;
}

footsteps::Playback footsteps::play(const observation::Snapshot& seat, U::AActor* source, std::string_view id, const Cue& cue)
{
    if (!U::IsInGameThreadRaw() || !cue.sequence || !cue.volume || cue.volume > 4000 || !cue.pitch || cue.pitch > 1000 ||
        !observe(seat, id)) return Playback::unavailable;
    const auto layer = lane(cue.surface);
    const auto surface = std::ranges::find(surfaces, cue.surface, &Surface::kind);
    auto* listener = seat.pawns.front().actor;
    if ((layer == Lane::surface && surface == surfaces.end()) ||
        (layer == Lane::shutter && (cue.volume != 1000 || cue.pitch != 1000)) ||
        (layer == Lane::armor && (cue.volume != 1000 || (cue.pitch != 900 && cue.pitch != 1000))) || !source || source == listener ||
        std::ranges::count_if(seat.pawns, [source](const auto& member) { return member.actor == source; }) != 1 ||
        !stock_pawn(source, seat.world, visit.host ? 3 : 1) || is_local(source) != false) return Playback::unavailable;
    auto played = std::ranges::find_if(visit.played, [source](const auto& record) { return record.source.Get() == source; });
    const auto index = static_cast<std::size_t>(layer);
    if (played != visit.played.end())
    {
        const auto previous = played->sequence[index];
        const auto distance = static_cast<std::uint32_t>(cue.sequence - previous);
        if (previous && (!distance || distance >= (std::uint32_t{1} << 31))) return Playback::already;
    }
    if (played == visit.played.end())
    {
        played = std::ranges::find_if(visit.played, [](const auto& record) { return !record.source.Get(); });
        if (played == visit.played.end()) return Playback::unavailable;
        *played = {source, {}};
    }
    const auto point = observer_position(source, layer);
    if (!point) return Playback::unavailable;
    auto origin = listener->K2_GetActorLocation();
    const double radius = layer == Lane::shutter ? 1800 : 3000;
    if (!(std::hypot(origin.GetX() - (*point)[0], origin.GetY() - (*point)[1], origin.GetZ() - (*point)[2]) <= radius))
    {
        played->sequence[index] = cue.sequence;
        return Playback::inaudible;
    }
    auto* sound = layer == Lane::shutter ? loaded_asset(shutter_path, cue_class)
        : layer == Lane::armor ? active_armor_layer(source, seat.world) : loaded_asset(cue_path(*surface).c_str(), cue_class);
    auto* attenuation = layer == Lane::shutter ? loaded_asset(shutter_attenuation, attenuation_class) : visit.attenuation.Get();
    auto* concurrency = layer == Lane::surface ? visit.concurrency.Get() : nullptr;
    if ((layer == Lane::surface && !concurrency) || !play_audio(listener, source, sound, attenuation, concurrency, *point, cue))
        return Playback::unavailable;
    played->sequence[index] = cue.sequence;
    return Playback::played;
}

void footsteps::clear()
{
    if (U::IsInGameThreadRaw() && !visit.id.empty()) visit = {};
}
