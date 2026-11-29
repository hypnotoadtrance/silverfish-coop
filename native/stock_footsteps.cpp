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
    constexpr auto capsule_class = STR("/Script/Engine.CapsuleComponent");
    constexpr auto scene_class = STR("/Script/Engine.SceneComponent");
    constexpr auto cue_class = STR("/Script/Engine.SoundCue");
    constexpr auto sound_class = STR("/Script/Engine.SoundBase");
    constexpr auto attenuation_class = STR("/Script/Engine.SoundAttenuation");
    constexpr auto concurrency_class = STR("/Script/Engine.SoundConcurrency");
    constexpr auto attenuation_path = STR("/Game/Assets/Sounds/SoundClasses/Player_FootStep_Attenuation.Player_FootStep_Attenuation");
    constexpr auto concurrency_path = STR("/Game/Assets/Sounds/SoundClasses/SoundCon_FootSteps.SoundCon_FootSteps");
    constexpr auto attached_path = STR("/Script/Engine.GameplayStatics:SpawnSoundAttached");
    constexpr auto statics_path = STR("/Script/Engine.Default__GameplayStatics");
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

    struct ObservedCue
    {
        footsteps::Cue cue;
        Clock::time_point at;
    };

    struct PlayedCue
    {
        U::FWeakObjectPtr source;
        std::uint32_t sequence{};
    };

    struct Visit
    {
        U::FWeakObjectPtr world, driver, server, controller, listener, capsule, attenuation, concurrency;
        std::string id;
        bool host{};
        std::array<ObservedCue, cue_limit> captured{};
        std::array<PlayedCue, observation::host_roster_limit> played{};
        std::size_t captured_count{};
        ObservedCue last{};
    };

    thread_local Visit visit;
    U::FWeakObjectPtr capture_function;
    U::CallbackId capture_hook = U::InvalidCallbackId;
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

    void expire_cues(Clock::time_point now)
    {
        const auto first = std::find_if(visit.captured.begin(), visit.captured.begin() + visit.captured_count,
            [now](const auto& row) { return now - row.at <= cue_lifetime; });
        const auto end = visit.captured.begin() + visit.captured_count;
        if (first != visit.captured.begin())
            visit.captured_count = static_cast<std::size_t>(std::move(first, end, visit.captured.begin()) - visit.captured.begin());
    }

    void capture(const CaptureSchema& fields, const void* arguments)
    {
        auto* capsule = visit.capsule.Get();
        auto* attenuation = visit.attenuation.Get();
        auto* concurrency = visit.concurrency.Get();
        if (!arguments || !capsule || !attenuation || !concurrency) return;
        const auto selected = [arguments](const U::FObjectProperty* property) {
            return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(arguments));
        };
        if (selected(fields.component) != capsule || selected(fields.attenuation) != attenuation ||
            selected(fields.concurrency) != concurrency) return;
        auto* listener = U::Cast<U::AActor>(visit.listener.Get());
        auto* world = U::Cast<U::UWorld>(visit.world.Get());
        if (!current_listener(world, listener) || capsule != stock_capsule(listener)) return;
        const auto* surface = matching_surface(selected(fields.sound));
        const auto volume = fields.volume->GetPropertyValueInContainer(arguments);
        const auto pitch = fields.pitch->GetPropertyValueInContainer(arguments);
        if (!surface || !(volume > 0 && volume <= 4 && pitch > 0 && pitch <= 1)) return;
        const auto gain = static_cast<std::uint16_t>(std::lround(volume * 1000.0));
        const auto note = static_cast<std::uint16_t>(std::lround(pitch * 1000.0));
        if (!gain || !note) return;
        const auto now = Clock::now();
        const auto& last = visit.last;
        if (last.cue.surface == surface->kind && last.cue.volume == gain && last.cue.pitch == note &&
            now - last.at <= duplicate_window) return;
        expire_cues(now);
        if (visit.captured_count == visit.captured.size())
        {
            std::move(visit.captured.begin() + 1, visit.captured.end(), visit.captured.begin());
            --visit.captured_count;
        }
        if (sequence == std::numeric_limits<std::uint32_t>::max()) sequence = 0;
        visit.last = {{++sequence, surface->kind, gain, note}, now};
        visit.captured[visit.captured_count++] = visit.last;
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

    bool play_audio(U::AActor* listener, U::AActor* source, U::UObject* sound, const Vector& point,
        const footsteps::Cue& cue)
    {
        auto* statics = stock::find(statics_path);
        auto* attenuation = visit.attenuation.Get();
        auto* concurrency = visit.concurrency.Get();
        if (!sound || !attenuation || !concurrency) return false;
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
    if (!U::IsInGameThreadRaw() || available()) return;
    auto* function = stock::find<U::UFunction>(attached_path);
    const auto schema = capture_schema(function);
    if (!schema) return;
    capture_hook = function->RegisterPreHook(
        [function, fields = *schema](U::UnrealScriptFunctionCallableContext& call, void*) {
            if (!U::IsInGameThreadRaw() || visit.id.empty() ||
                (call.TheStack.Node() != function && call.TheStack.CurrentNativeFunction() != function)) return;
            capture(fields, call.TheStack.Locals());
        }, nullptr);
    if (capture_hook != U::InvalidCallbackId) capture_function = function;
}

void footsteps::uninstall_hooks()
{
    if (!U::IsInGameThreadRaw()) return;
    auto* function = U::Cast<U::UFunction>(capture_function.Get());
    if (function && capture_hook != U::InvalidCallbackId) function->UnregisterHook(capture_hook);
    capture_function.Reset();
    capture_hook = U::InvalidCallbackId;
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
    if (!available()) install_hooks();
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
    const auto surface = std::ranges::find(surfaces, cue.surface, &Surface::kind);
    auto* listener = seat.pawns.front().actor;
    if (surface == surfaces.end() || !source || source == listener ||
        std::ranges::count_if(seat.pawns, [source](const auto& member) { return member.actor == source; }) != 1 ||
        !stock_pawn(source, seat.world, visit.host ? 3 : 1) || is_local(source) != false) return Playback::unavailable;
    auto played = std::ranges::find_if(visit.played, [source](const auto& record) { return record.source.Get() == source; });
    if (played != visit.played.end())
    {
        const auto distance = static_cast<std::uint32_t>(cue.sequence - played->sequence);
        if (!distance || distance >= (std::uint32_t{1} << 31)) return Playback::already;
    }
    if (played == visit.played.end())
        played = std::ranges::find_if(visit.played, [](const auto& record) { return !record.source.Get(); });
    if (played == visit.played.end()) return Playback::unavailable;
    const auto foot = foot_position(stock_capsule(source));
    if (!foot) return Playback::unavailable;
    const auto origin = listener->K2_GetActorLocation();
    if (!(std::hypot(origin.X() - (*foot)[0], origin.Y() - (*foot)[1], origin.Z() - (*foot)[2]) <= 3000))
    {
        *played = {source, cue.sequence};
        return Playback::inaudible;
    }
    if (!play_audio(listener, source, loaded_asset(cue_path(*surface).c_str(), cue_class), *foot, cue))
        return Playback::unavailable;
    *played = {source, cue.sequence};
    return Playback::played;
}

void footsteps::clear()
{
    if (U::IsInGameThreadRaw() && !visit.id.empty()) visit = {};
}
