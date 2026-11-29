#include "player_callouts.hpp"

#include "host_guest_save.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <Helpers/String.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <format>
#include <iterator>
#include <vector>

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    namespace stock = silverfish::weather_reflection;
    namespace voice = silverfish::native_player_callouts;
    namespace census = silverfish::session_observation;
    using Iteration = H::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using stock::exact;
    using stock::field;
    using stock::find;
    using stock::live;
    using stock::member;
    using stock::object_field;

    constexpr auto player_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto character_type = STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct");
    constexpr auto speak_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Speak");
    constexpr auto psyche_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Resolve_PsyAttack");
    constexpr auto voices_table = STR("/Game/Classes/Libraries/DataTables/Player_Vox_DT.Player_Vox_DT");
    constexpr auto voices_row = STR("/Game/Classes/Libraries/Structs/Player_Vox_Struct.Player_Vox_Struct");
    constexpr auto voice_attenuation = STR("/Game/Assets/Sounds/SoundClasses/Vocal_Attenuation.Vocal_Attenuation");
    constexpr auto attenuation_type = STR("/Script/Engine.SoundAttenuation");
    constexpr auto sound_type = STR("/Script/Engine.SoundBase");
    constexpr auto audio_type = STR("/Script/Engine.AudioComponent");
    constexpr auto object_type = STR("/Script/CoreUObject.Object");
    constexpr auto vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto rotation_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto voice_range = 5030.;
    constexpr float stock_volume = 2.f;
    constexpr auto event_lifetime = std::chrono::seconds{4};
    constexpr auto repeated_hook = std::chrono::milliseconds{4};
    constexpr std::size_t event_limit = 12;
    constexpr std::size_t playback_limit = 32;
    constexpr std::uint64_t serial_limit = std::uint64_t{1} << 53;

    struct Callout
    {
        voice::Kind kind;
        std::string_view name;
        const U::TCHAR* member;
        const U::TCHAR* row;
        std::size_t offset;
    };

    constexpr std::array callouts{
        Callout{voice::Kind::hurt, "hurt", STR("Vox_Hurt"), STR("Hurt_12_75EF6B0846F3DB6C14A2B7A0B87D768B"), 0x28},
        Callout{voice::Kind::cough, "cough", STR("Vox_Cough"), STR("Cough_6_55773E784129D29653402E8321212748"), 0x10},
        Callout{voice::Kind::gasp, "gasp", STR("Vox_Gasp"), STR("SurfaceGasp_4_233A78E142BD30C24559E695390DA09D"), 0x08},
        Callout{voice::Kind::drown, "drown", STR("Vox_Drown"), STR("Drowning_2_FFD0669A42978CDA00EC8FA8B8151978"), 0x00},
        Callout{voice::Kind::death, "death", STR("Vox_Death"), STR("Death_16_D62EEA16439329F99DF0C9BB6AFF47B4"), 0x38},
        Callout{voice::Kind::stunned, "stunned", STR("Vox_Stunned"), STR("Panic_14_5386B72945F3382BCE1023A37D4D1814"), 0x30},
    };

    struct Profile
    {
        std::string personality;
        double pitch{};
    };

    struct Speaker
    {
        U::FWeakObjectPtr pawn, save;
        std::string name;
    };

    struct Event
    {
        std::uint64_t serial{};
        U::FWeakObjectPtr pawn, save;
        voice::Kind kind{};
        Clock::time_point captured;
    };

    enum class Role { idle, host, guest };
    struct Capture
    {
        Role role{};
        U::FWeakObjectPtr world, listener, controller, driver, server, speak;
        std::string scope;
        std::vector<Speaker> speakers;
        std::deque<Event> events;
    };

    struct Listener
    {
        U::FWeakObjectPtr world, pawn;
        std::string visit;
        std::deque<std::string> played;
    };

    thread_local Capture capture;
    thread_local Listener playback;
    thread_local bool suppress_capture{};
    std::uint64_t next_serial{};
    std::array<H::GlobalCallbackId, 3> hooks{H::ERROR_ID, H::ERROR_ID, H::ERROR_ID};

    bool token(std::string_view name)
    {
        return !name.empty() && name.size() <= 30 && std::ranges::all_of(name, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        });
    }

    bool visit_id(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of('0') != value.npos && std::ranges::all_of(value,
            [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    bool bounded(const voice::Point& point)
    {
        return std::ranges::all_of(point, [](double axis) { return std::isfinite(axis) && std::abs(axis) <= 1e7; });
    }

    bool valid_pitch(double pitch)
    {
        return std::isfinite(pitch) && pitch > 0. && pitch <= 3.;
    }

    bool attached(U::UObject* pawn, U::UObject* save, U::UWorld* world)
    {
        return world && exact(pawn, player_type) && exact(save, save_type) &&
            static_cast<U::AActor*>(pawn)->GetWorld() == world && object_field(pawn, STR("Save")) == save;
    }

    std::optional<Profile> profile(U::UObject* save)
    {
        auto* data = member<U::FStructProperty>(save, STR("Character"));
        auto* type = find<U::UScriptStruct>(character_type);
        if (!data || !type || data->GetStruct().Get() != type) return {};
        auto* name = field<U::FNameProperty>(type, STR("VoxRef_97_E223354141E070B2E1F41F9E2CB7BD58"));
        auto* pitch = field<U::FDoubleProperty>(type, STR("Vox_Pitch_100_3439A01A4F568098E2FC93ADB75FE9D7"));
        if (!name || !pitch || name->GetSize() != sizeof(U::FName) || pitch->GetSize() != sizeof(double)) return {};
        const auto row = data->ContainerPtrToValuePtr<void>(save);
        const auto key = name->GetPropertyValueInContainer(row);
        auto personality = RC::to_utf8_string(key.ToString());
        const auto value = pitch->GetPropertyValueInContainer(row);
        if (key.IsNone() || !token(personality) || !valid_pitch(value)) return {};
        return Profile{std::move(personality), value};
    }

    std::optional<voice::Point> emitter_origin(U::UObject* pawn)
    {
        auto* emitter = object_field(pawn, STR("Voice"));
        if (!exact(emitter, audio_type) || emitter->GetOuterPrivate() != pawn) return {};
        stock::Call position{emitter, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(voice::Point)};
        const auto* result = position.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(voice::Point), true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(vector_type)) return {};
        position.invoke(emitter);
        voice::Point point{};
        std::memcpy(point.data(), position.data.data(), sizeof(point));
        return bounded(point) ? std::optional{point} : std::nullopt;
    }

    bool speaker_name(std::string_view name)
    {
        return name.starts_with("Player_FP_C ") && name.size() <= 512 &&
            name.find_first_of(std::string_view{"\t\n\r\0", 4}) == name.npos;
    }

    bool listener_current()
    {
        auto* listener = capture.listener.Get();
        auto* world = static_cast<U::UWorld*>(capture.world.Get());
        auto* controller = capture.controller.Get();
        auto* driver = capture.driver.Get();
        return world && controller && driver && exact(listener, player_type) &&
            static_cast<U::AActor*>(listener)->GetWorld() == world && object_field(listener, STR("Controller")) == controller &&
            object_field(controller, STR("Pawn")) == listener && object_field(world, STR("NetDriver")) == driver &&
            object_field(driver, STR("ServerConnection")) == capture.server.Get() &&
            (capture.role == Role::guest ? capture.server.Get() != nullptr : capture.role == Role::host);
    }

    void observe(const census::Snapshot& snapshot, Role role, U::UObject* save, std::string_view scope)
    {
        auto* server = snapshot.server_connection;
        const auto* local = snapshot.pawns.empty() ? nullptr : &snapshot.pawns.front();
        if (!local || !visit_id(scope) || (role == Role::guest) != (server != nullptr)
            || !attached(local->actor, save, snapshot.world) || local->controller != snapshot.controller ||
            !speaker_name(local->name))
        {
            voice::retire();
            return;
        }
        if (capture.role != role || capture.world.Get() != snapshot.world || capture.listener.Get() != local->actor ||
            capture.controller.Get() != snapshot.controller || capture.driver.Get() != snapshot.driver ||
            capture.server.Get() != server || capture.scope != scope)
        {
            voice::retire();
            capture.role = role;
            capture.world = snapshot.world;
            capture.listener = local->actor;
            capture.controller = snapshot.controller;
            capture.driver = snapshot.driver;
            capture.server = server;
            capture.scope = scope;
        }
        if (!capture.speak.Get())
        {
            auto* speak = find<U::UFunction>(speak_path);
            if (live(speak) && speak->GetOuterPrivate() == local->actor->GetClassPrivate() && speak->GetNumParms() == 1 &&
                speak->GetParmsSize() == sizeof(void*) && !speak->GetReturnProperty() &&
                !speak->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native))
                capture.speak = speak;
        }
        capture.speakers.clear();
        capture.speakers.push_back({local->actor, save, local->name});
    }

    void capture_call(Iteration& call, U::UObject* pawn, U::UFunction* function, const void* args, U::FFrame* frame = nullptr)
    {
        if (!U::IsInGameThreadRaw() || suppress_capture || !args || function != capture.speak.Get() ||
            !listener_current() || !function || next_serial + 1 >= serial_limit) return;
        const auto speaker = std::ranges::find_if(capture.speakers, [pawn](const Speaker& row) { return row.pawn.Get() == pawn; });
        if (speaker == capture.speakers.end() ||
            !attached(pawn, speaker->save.Get(), static_cast<U::UWorld*>(capture.world.Get()))) return;
        auto* parameter = field<U::FObjectProperty>(function, STR("NewSound"));
        auto* sound_base = find<U::UClass>(sound_type);
        if (!parameter || !sound_base || parameter->GetOffset_Internal() != 0 || parameter->GetSize() != sizeof(void*) ||
            parameter->GetPropertyClass().Get() != sound_base || !parameter->HasAnyPropertyFlags(U::CPF_Parm) ||
            parameter->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm)) return;
        auto* cue = parameter->GetObjectPropertyValue(parameter->ContainerPtrToValuePtr<void>(args));
        if (!live(cue) || !cue->IsA(sound_base)) return;
        const auto recipe = std::ranges::find_if(callouts, [&](const Callout& c) { return object_field(pawn, c.member) == cue; });
        if (recipe == callouts.end()) return;
        auto kind = recipe->kind;
        // Fem_01 uses the same stock sound for gasping and psychic panic.
        if (kind == voice::Kind::gasp && object_field(pawn, STR("Vox_Stunned")) == cue)
        {
            auto* caller = frame ? frame->PreviousFrame() : nullptr;
            if (!caller || caller->Object() != pawn) return;
            if (caller->Node() == find<U::UFunction>(psyche_path)) kind = voice::Kind::stunned;
        }
        // Only Speak on a detached authority pawn can be consumed by the hurt relay.
        const bool routed_hurt = kind == voice::Kind::hurt && capture.role == Role::host && pawn != capture.listener.Get();
        if (call.OriginalFunctionCallPrevented() && !routed_hurt) return;
        const auto now = Clock::now();
        if (std::ranges::any_of(capture.events, [&](const Event& event) {
                return event.pawn.Get() == pawn && event.kind == kind && now - event.captured <= repeated_hook;
            })) return;
        if (capture.events.size() == event_limit) capture.events.pop_front();
        capture.events.push_back({++next_serial, pawn, speaker->save, kind, now});
    }

    U::UObject* emitter_sound(std::string_view personality, voice::Kind kind)
    {
        const auto row = std::ranges::find(callouts, kind, &Callout::kind);
        auto* table = find<U::UDataTable>(voices_table);
        auto* type = find<U::UScriptStruct>(voices_row);
        auto* sound_base = find<U::UClass>(sound_type);
        if (row == callouts.end() || !exact(table, STR("/Script/Engine.DataTable")) || !type || !sound_base ||
            table->GetRowStruct().Get() != type || table->GetRowMap().Num() > 256) return nullptr;
        auto* property = field<U::FObjectProperty>(type, row->row);
        if (!property || property->GetPropertyClass().Get() != sound_base || property->GetOffset_Internal() != row->offset ||
            property->GetSize() != sizeof(void*)) return nullptr;
        const auto name = RC::to_wstring(personality);
        const U::FName key{name.c_str(), U::FNAME_Find};
        const auto* data = key.IsNone() ? nullptr : table->FindRowUnchecked(key);
        auto* sound = data ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(data)) : nullptr;
        return live(sound) && sound->IsA(sound_base) ? sound : nullptr;
    }

    U::UObject* attenuation()
    {
        if (auto* loaded = find(voice_attenuation); exact(loaded, attenuation_type)) return loaded;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
        auto record = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(
            U::FName{voice_attenuation, U::FNAME_Add});
        auto* loaded = record.PackageName().IsNone() ? nullptr : U::UAssetRegistryHelpers::GetAsset(record);
        return exact(loaded, attenuation_type) && loaded->GetPathName() == voice_attenuation ? loaded : nullptr;
    }

    bool invoke_sound(U::AActor* pawn, U::UObject* sound, const voice::Cue& cue)
    {
        auto* radius = attenuation();
        auto* library = find(STR("/Script/Engine.Default__GameplayStatics"));
        stock::Call play{library, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        if (!radius || !play.object(STR("WorldContextObject"), 0, object_type) || !play.object(STR("Sound"), 8, sound_type) ||
            !play.structure(STR("Location"), 0x10, sizeof(voice::Point), vector_type) ||
            !play.structure(STR("Rotation"), 0x28, sizeof(voice::Point), rotation_type) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("StartTime"), 0x48, sizeof(float)) ||
            !play.object(STR("AttenuationSettings"), 0x50, attenuation_type) ||
            !play.object(STR("ConcurrencySettings"), 0x58, STR("/Script/Engine.SoundConcurrency")) ||
            !play.object(STR("OwningActor"), 0x60, STR("/Script/Engine.Actor")) ||
            !play.object(STR("InitialParams"), 0x68, STR("/Script/Engine.InitialActiveSoundParams"))) return false;
        play.copy_at(0, static_cast<U::UObject*>(pawn));
        play.copy_at(8, sound);
        play.copy_at(0x10, cue.origin);
        play.copy_at(0x40, stock_volume);
        play.copy_at(0x44, static_cast<float>(cue.pitch));
        play.copy_at(0x50, radius);
        play.copy_at(0x60, pawn);
        play.invoke(library);
        return true;
    }
}

namespace silverfish::native_player_callouts
{
    std::optional<Kind> parse_kind(std::string_view name)
    {
        const auto found = std::ranges::find(callouts, name, &Callout::name);
        return found == callouts.end() ? std::nullopt : std::optional{found->kind};
    }

    std::string_view kind_name(Kind kind)
    {
        const auto found = std::ranges::find(callouts, kind, &Callout::kind);
        return found == callouts.end() ? std::string_view{} : found->name;
    }

    void observe_host(const census::Snapshot& snapshot, std::span<const native_host_guest_save::LiveGuest> guests,
        std::string_view scope)
    {
        if (!U::IsInGameThreadRaw()) return;
        observe(snapshot, Role::host, snapshot.pawns.empty() ? nullptr : snapshot.pawns.front().save, scope);
        if (capture.role != Role::host || guests.size() > census::host_roster_limit) return;
        for (const auto& guest : guests)
            if (guest.save != snapshot.pawns.front().save && speaker_name(guest.pawn_name) &&
                attached(guest.pawn, guest.save, snapshot.world) && object_field(guest.pawn, STR("Controller")) == guest.controller &&
                object_field(guest.controller, STR("Player")) == guest.connection)
                capture.speakers.push_back({guest.pawn, guest.save, std::string{guest.pawn_name}});
    }

    void observe_guest(const census::Snapshot& snapshot, U::UObject* private_save, std::string_view visit)
    {
        if (U::IsInGameThreadRaw()) observe(snapshot, Role::guest, private_save, visit);
    }

    void retire()
    {
        if (!U::IsInGameThreadRaw()) return;
        capture = {};
        playback = {};
    }

    void append_status(std::string& frame)
    {
        if (!U::IsInGameThreadRaw() || !listener_current()) return;
        auto* world = static_cast<U::UWorld*>(capture.world.Get());
        const auto now = Clock::now();
        while (!capture.events.empty() && now - capture.events.front().captured >= event_lifetime)
            capture.events.pop_front();
        for (const auto& speaker : capture.speakers)
        {
            auto* pawn = speaker.pawn.Get();
            if (!attached(pawn, speaker.save.Get(), world)) continue;
            if (capture.role == Role::host)
                if (const auto info = profile(speaker.save.Get()))
                {
                    std::format_to(std::back_inserter(frame), "native-voice-speaker\t{}\t{}\t{}", speaker.name,
                        info->personality, info->pitch);
                    if (const auto point = emitter_origin(pawn))
                        std::format_to(std::back_inserter(frame), "\t{:.2f}\t{:.2f}\t{:.2f}", (*point)[0], (*point)[1], (*point)[2]);
                    frame.push_back('\n');
                }
            for (const auto& event : capture.events)
                if (event.pawn.Get() == pawn && event.save.Get() == speaker.save.Get())
                    std::format_to(std::back_inserter(frame), "native-voice-event\t{}\t{}\t{}\n", event.serial,
                        kind_name(event.kind), speaker.name);
        }
    }

    Playback play(U::UWorld* world, U::AActor* listener, std::string_view visit, const Cue& cue)
    {
        if (!U::IsInGameThreadRaw() || capture.world.Get() != world || capture.listener.Get() != listener ||
            !listener_current() || capture.scope != visit || !visit_id(cue.nonce) ||
            !token(cue.personality) || !valid_pitch(cue.pitch) || !bounded(cue.origin)) return Playback::unavailable;
        if (playback.world.Get() != world || playback.pawn.Get() != listener || playback.visit != visit)
            playback = {world, listener, std::string{visit}, {}};
        if (std::ranges::find(playback.played, cue.nonce) != playback.played.end()) return Playback::duplicate;
        auto origin = listener->K2_GetActorLocation();
        const auto distance = std::hypot(origin.GetX() - cue.origin[0], origin.GetY() - cue.origin[1], origin.GetZ() - cue.origin[2]);
        if (!std::isfinite(distance) || distance > voice_range) return Playback::unavailable;
        auto* sound = emitter_sound(cue.personality, cue.kind);
        if (!sound || !invoke_sound(listener, sound, cue)) return Playback::unavailable;
        if (playback.played.size() == playback_limit) playback.played.pop_front();
        playback.played.emplace_back(cue.nonce);
        return Playback::played;
    }

    SuppressCapture::SuppressCapture() : previous(suppress_capture) { suppress_capture = true; }
    SuppressCapture::~SuppressCapture() { suppress_capture = previous; }

    void install_hooks()
    {
        if (hooks.front() != H::ERROR_ID) return;
        const auto options = H::FCallbackOptions{false, false, STR("SilverfishCoopNative"), STR("Observe scoped stock callouts")};
        hooks[0] = H::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* pawn, U::UFunction* function, void* args) {
                capture_call(call, pawn, function, args);
            }, options);
        const auto script_hook = [](Iteration& call, U::UObject* pawn, U::FFrame& frame, void*) {
            if (frame.Object() == pawn) capture_call(call, pawn, frame.Node(), frame.Locals(), &frame);
        };
        hooks[1] = H::RegisterProcessLocalScriptFunctionPreCallback(script_hook, options);
        hooks[2] = H::RegisterProcessInternalPreCallback(script_hook, options);
        if (std::ranges::find(hooks, H::ERROR_ID) != hooks.end()) uninstall_hooks();
    }

    void uninstall_hooks()
    {
        for (auto& hook : hooks)
        {
            if (hook != H::ERROR_ID) H::UnregisterCallback(hook);
            hook = H::ERROR_ID;
        }
        retire();
    }
}
