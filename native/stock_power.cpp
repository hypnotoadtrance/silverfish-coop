#include "stock_power.hpp"

#include "loot_crate_input.hpp"
#include "datasilo_lift.hpp"
#include "interaction_input.hpp"
#include "subway_valve.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Power = silverfish::native_stock_power;
    using silverfish::weather_reflection::find;
    namespace terminal = silverfish::native_datasilo_lift;
    namespace valve = silverfish::native_subway_valve;
    namespace door = silverfish::native_stock_door;
    namespace reflected = silverfish::weather_reflection;
    using Lamp = Power::LampCondition;
    using Clock = std::chrono::steady_clock;

    enum class Kind { lantern, gas_lamp, candle, radio, television, music_box, circuit, light_switch,
                      interlock, generator, branch, scripted_door, door_latch, alarm, container_alarm, point_light, spot_light };
    constexpr auto alarm_type = STR("/Game/Classes/DynamicLights/AlarmLight_BP.AlarmLight_BP_C");
    struct Profile
    {
        const U::TCHAR *type, *power;
        Kind kind;
        bool breakable_lamp() const { return kind == Kind::lantern || kind == Kind::gas_lamp; }
        bool flame() const { return breakable_lamp() || kind == Kind::candle; }
        bool media() const { return kind == Kind::radio || kind == Kind::television; }
        bool standalone_power() const { return flame() || media(); }
        bool circuit() const { return kind == Kind::circuit || kind == Kind::light_switch || kind == Kind::interlock; }
        bool linked_light() const { return kind == Kind::point_light || kind == Kind::spot_light; }
        bool alarm() const { return kind == Kind::alarm || kind == Kind::container_alarm; }
    };

    constexpr std::array profiles{
        Profile{STR("/Game/Classes/ScriptingActors/CircutBox_BP.CircutBox_BP_C"), STR("Powered"), Kind::circuit},
        Profile{STR("/Game/Classes/ScriptingActors/Switch_Lever_Toggle_01_BP.Switch_Lever_Toggle_01_BP_C"), STR("Powered"), Kind::circuit},
        Profile{STR("/Game/Classes/ScriptingActors/LightSwitch_BP.LightSwitch_BP_C"), STR("Powered"), Kind::light_switch},
        Profile{STR("/Game/Classes/ScriptingActors/Switch_MultiCircut_BP.Switch_MultiCircut_BP_C"), STR("Powered"), Kind::interlock},
        Profile{STR("/Game/Classes/ScriptingActors/Switch_EatherGenerator_BP.Switch_EatherGenerator_BP_C"), STR("Active"), Kind::generator},
        Profile{STR("/Game/Classes/ScriptingActors/BasicBranch_BP.BasicBranch_BP_C"), STR("Powered"), Kind::branch},
        Profile{STR("/Game/Assets/StaticMeshes/Doors/GarageDoor_01_BP.GarageDoor_01_BP_C"), STR("Open"), Kind::scripted_door},
        Profile{STR("/Game/Assets/StaticMeshes/Doors/DoorLatch_BP.DoorLatch_BP_C"), STR("Locked"), Kind::door_latch},
        Profile{alarm_type, STR("Looping"), Kind::alarm},
        Profile{STR("/Game/Classes/Actors/Lootables/ElectronicLocker_01_BP.ElectronicLocker_01_BP_C"), STR("Looping"), Kind::container_alarm},
        Profile{STR("/Game/Classes/Actors/Lootables/Loot_Machine_01_BP.Loot_Machine_01_BP_C"), STR("Looping"), Kind::container_alarm},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Lantern_01.Prop_Lantern_01_C"), STR("Lit"), Kind::lantern},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_GassLight_01.Prop_GassLight_01_C"), STR("Lit"), Kind::gas_lamp},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_GassLight_02.Prop_GassLight_02_C"), STR("Lit"), Kind::gas_lamp},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Candle_01.Prop_Candle_01_C"), STR("Lit"), Kind::candle},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Candle_02.Prop_Candle_02_C"), STR("Lit"), Kind::candle},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Candle_03.Prop_Candle_03_C"), STR("Lit"), Kind::candle},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/MusicBox_BP.MusicBox_BP_C"), STR("Running"), Kind::music_box},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_Radio01.Prop_Radio01_C"), STR("Powered"), Kind::radio},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_01.Prop_TV_01_C"), STR("Power"), Kind::television},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_02.Prop_TV_02_C"), STR("Power"), Kind::television},
        Profile{STR("/Game/Assets/StaticMeshes/Mesh_Props/Prop_TV_03.Prop_TV_03_C"), STR("Power"), Kind::television},
        Profile{STR("/Game/Classes/DynamicLights/DynamicLight_Master_BP.DynamicLight_Master_BP_C"), STR("Powered"), Kind::point_light},
        Profile{STR("/Game/Classes/DynamicLights/Dynamic_SpotLight_Master_BP.Dynamic_SpotLight_Master_BP_C"), STR("Powered"), Kind::spot_light},
    };
    constexpr auto primitive = STR("/Script/Engine.PrimitiveComponent");
    constexpr auto scene = STR("/Script/Engine.SceneComponent");
    constexpr auto max_actors = 512u;

    template<class T> T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* value = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->IsUnreachable() && !value->HasAnyFlags(excluded);
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool flag(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(owner, name);
        return property && property->GetPropertyValueInContainer(owner);
    }

    const Profile* profile(U::UObject* actor)
    {
        if (!live(actor) || !actor->HasAnyFlags(U::RF_WasLoaded)) return nullptr;
        for (auto* type = actor->GetClassPrivate(); type; type = type->GetSuperClass())
        {
            const auto path = type->GetPathName();
            for (const auto& value : profiles)
                if (path == value.type) return &value;
        }
        return nullptr;
    }

    U::UFunction* stock_interaction(U::UObject* actor, const Profile& kind)
    {
        static const U::FName name{STR("SendInteractionToActor")};
        auto* type = actor->GetClassPrivate();
        auto* stock_type = find<U::UClass>(kind.type);
        if (!stock_type) return nullptr;
        auto* function = stock_type->GetFunctionByNameInChain(name);
        // A data-only child inherits the same function. An override owns the
        // interaction even if it uses the stock component layout.
        return type->GetFunctionByNameInChain(name) == function ? function : nullptr;
    }

    bool owning_level(U::UObject* level, U::UWorld* world)
    {
        return world && live(level) && (level == object(world, STR("PersistentLevel")) ||
            object(level, STR("OwningWorld")) == world);
    }

    bool visible_level(U::UObject* level, U::UWorld* world)
    {
        return owning_level(level, world) &&
            (level == object(world, STR("PersistentLevel")) || flag(level, STR("bIsVisible")));
    }

    U::UObject* component(U::UObject* actor, const U::TCHAR* member, const U::TCHAR* type)
    {
        auto* value = object(actor, member);
        auto* base = find<U::UClass>(type);
        return live(value) && base && value->IsA(base) && value->GetOuterPrivate() == actor ? value : nullptr;
    }

    struct Device
    {
        U::AActor* actor{};
        const Profile* profile{};
        U::UObject *hit{}, *mesh{}, *light{}, *glass{};
        U::FBoolProperty *power{}, *broken{};
        U::AActor* alarm{};
        U::UObject* alarm_audio{};
        U::AActor* latch_door{};
    };

    bool resolve_alarm(Device& device, U::UObject* value, U::UObject* level)
    {
        auto* type = find<U::UClass>(alarm_type);
        if (!live(value) || !type || !value->IsA(type) || flag(value, STR("bActorIsBeingDestroyed"))) return false;
        auto* alarm = static_cast<U::AActor*>(value);
        if (alarm->GetLevel() != level) return false;
        device.light = component(alarm, STR("PointLight"), STR("/Script/Engine.PointLightComponent"));
        device.alarm_audio = component(alarm, STR("Audio"), STR("/Script/Engine.AudioComponent"));
        device.mesh = component(alarm, STR("SM_Prop_AlarmLight_01"), STR("/Script/Engine.StaticMeshComponent"));
        device.power = field<U::FBoolProperty>(alarm, STR("Looping"));
        device.broken = field<U::FBoolProperty>(alarm, STR("Broken"));
        device.alarm = alarm;
        return device.light && device.mesh && device.alarm_audio && device.power && device.broken;
    }

    std::optional<Device> qualify(const Power::Seat& seat, U::UObject* actor, const Profile* kind,
                                  U::UObject* enrolled_level = nullptr, std::string_view* reason = nullptr)
    {
        if (reason) *reason = "stock_switch_actor_class_unavailable";
        if (!kind || !live(actor) || !actor->HasAnyFlags(U::RF_WasLoaded)) return {};
        auto* placed = static_cast<U::AActor*>(actor);
        auto* level = placed->GetLevel();
        auto* destroying = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        if (reason) *reason = "stock_switch_actor_level_unavailable";
        if (!destroying || destroying->GetPropertyValueInContainer(actor) ||
            !visible_level(level, seat.world) || actor->GetOuterPrivate() != level) return {};
        if (enrolled_level ? level != enrolled_level : !silverfish::native_zone::visible_actor_level(placed, seat.world))
            return {};
        // The host settles power on its authoritative actor. The guest projects
        // onto the exact actor already loaded by its local map, regardless of net role.
        if (!seat.server)
        {
            if (reason) *reason = "stock_switch_actor_authority_unavailable";
            auto* role = field<U::FByteProperty>(actor, STR("Role"));
            if (!role || role->GetPropertyValueInContainer(actor) != 3) return {};
        }
        if (reason) *reason = "stock_switch_device_components_unavailable";
        Device device{placed, kind};
        if (kind->alarm())
        {
            auto* alarm = actor;
            if (kind->kind == Kind::container_alarm)
            {
                auto* mount = component(actor, STR("AlarmLight_BP"), STR("/Script/Engine.ChildActorComponent"));
                alarm = object(mount, STR("ChildActor"));
                auto* parent = live(alarm) ? field<U::FWeakObjectProperty>(alarm, STR("ParentComponent")) : nullptr;
                if (!mount || !parent || parent->GetPropertyValueInContainer(alarm).Get() != mount) return {};
            }
            return resolve_alarm(device, alarm, level) ? std::optional{device} : std::nullopt;
        }
        constexpr auto mesh = STR("/Script/Engine.StaticMeshComponent");
        if (kind->kind == Kind::door_latch)
        {
            auto* door_actor = object(actor, STR("Door"));
            auto* base = find<U::UClass>(STR("/Game/Assets/StaticMeshes/Doors/BasicDoor_Master.BasicDoor_Master_C"));
            if (!base || !live(door_actor) || !door_actor->IsA(base) || !door_actor->HasAnyFlags(U::RF_WasLoaded) ||
                flag(door_actor, STR("bActorIsBeingDestroyed"))) return {};
            device.latch_door = static_cast<U::AActor*>(door_actor);
            if (!silverfish::native_zone::visible_actor_level(device.latch_door, seat.world)) return {};
            if (!seat.server)
            {
                auto* target_role = field<U::FByteProperty>(door_actor, STR("Role"));
                if (!target_role || target_role->GetPropertyValueInContainer(door_actor) != 3) return {};
            }
            device.power = field<U::FBoolProperty>(door_actor, kind->power);
            device.hit = component(actor, STR("Box_Knob"), STR("/Script/Engine.BoxComponent"));
            if (!device.power || !device.hit || !field<U::FBoolProperty>(door_actor, STR("Open")) ||
                !field<U::FBoolProperty>(door_actor, STR("LockBroken"))) return {};
            return device;
        }
        device.power = field<U::FBoolProperty>(actor, kind->power);
        if (!device.power) return {};
        if (kind->linked_light())
        {
            const bool spot = kind->kind == Kind::spot_light;
            device.light = component(actor, spot ? STR("SpotLight") : STR("PointLight"),
                spot ? STR("/Script/Engine.SpotLightComponent") : STR("/Script/Engine.PointLightComponent"));
            device.broken = field<U::FBoolProperty>(actor, STR("Broken"));
            if (!device.light || !device.broken) return {};
            return device;
        }
        if (kind->kind == Kind::scripted_door)
        {
            device.mesh = component(actor, STR("Door_A"), mesh);
            if (!device.mesh || !field<U::FFloatProperty>(actor, STR("Over Time"))) return {};
            return device;
        }
        if (kind->kind == Kind::branch)
        {
            if (!field<U::FArrayProperty>(actor, STR("Actors_ToPower"))) return {};
            return device;
        }
        if (!kind->flame())
        {
            device.hit = component(actor, STR("Box"), STR("/Script/Engine.BoxComponent"));
            if (kind->media())
            {
                auto* working = field<U::FBoolProperty>(actor, STR("Working"));
                // PropBroken destroys the interaction box. The actor remains
                // the identity for late observers and must still be sampled.
                if (!working) return {};
                if (!working->GetPropertyValueInContainer(actor)) return device;
            }
            if (!device.hit) return {};
            if (kind->circuit())
            {
                const bool box = kind->kind != Kind::light_switch;
                device.mesh = component(actor, box ? STR("SM_Switch_Lever_Stick_02") : STR("Switch_Mesh"), mesh);
                if (!device.mesh || !component(actor, box ? STR("LightPanel") : STR("SwitchPanel"), mesh) ||
                    !field<U::FArrayProperty>(actor, STR("ActorsToPower"))) return {};
            }
            if (kind->kind == Kind::generator)
            {
                device.mesh = component(actor, STR("SM_Button_Lit"), mesh);
                if (!device.mesh || !component(actor, STR("Motor_01_Cue"), STR("/Script/Engine.AudioComponent"))) return {};
            }
            return device;
        }
        device.hit = component(actor, STR("Sphere"), STR("/Script/Engine.SphereComponent"));
        device.mesh = component(actor, STR("PropMesh"), STR("/Script/Engine.StaticMeshComponent"));
        device.light = component(actor, STR("PointLight"), STR("/Script/Engine.PointLightComponent"));
        if (kind->breakable_lamp())
        {
            device.broken = field<U::FBoolProperty>(actor, STR("Broken_0"));
            if (!device.broken) return {};
            if (kind->kind == Kind::lantern)
                device.glass = component(actor, STR("SM_Prop_Lantern_01_Glass"), STR("/Script/Engine.StaticMeshComponent"));
            // A stock break can retire the trigger, flame, and glass before we sample it.
            if (device.broken->GetPropertyValueInContainer(actor) && device.mesh &&
                object(actor, STR("RootComponent")) == device.mesh) return device;
            if (kind->kind == Kind::lantern && !device.glass) return {};
        }
        if (!device.hit || !device.mesh || !device.light || object(actor, STR("RootComponent")) != device.mesh ||
            !component(actor, STR("FX_CandleFlame_01_Converted"), STR("/Script/Niagara.NiagaraComponent"))) return {};
        return device;
    }

    Power::State state(const Device& device)
    {
        auto* receiver = device.alarm ? device.alarm : device.latch_door ? device.latch_door : device.actor;
        if (device.profile->media() && !flag(device.actor, STR("Working"))) return {false, Lamp::broken};
        const auto lamp = !device.broken ? Lamp::none :
            device.broken->GetPropertyValueInContainer(receiver) ? Lamp::broken : Lamp::intact;
        return {lamp != Lamp::broken && device.power->GetPropertyValueInContainer(receiver), lamp};
    }

    constexpr auto media_type = STR("/Script/MediaAssets.MediaPlayer");
    constexpr std::string_view radio_directory = "Music/Radio/", television_directory = "Movies/TV_Clips/";
    constexpr auto media_restore_timeout = std::chrono::seconds{10};

    bool active_media_source(U::UObject* actor, std::string_view directory)
    {
        // PropBroken closes the shared TV player but leaves Power set. Drop
        // this source before it can reopen a clip or outrank another screen.
        return live(actor) && flag(actor, STR("Working")) &&
            flag(actor, directory == radio_directory ? STR("Powered") : STR("Power"));
    }

    std::string_view media_directory(const Device& device)
    {
        if (device.profile->kind == Kind::radio) return radio_directory;
        if (device.profile->kind == Kind::television && !live(object(device.actor, STR("MediaOverride"))))
            return television_directory;
        return {};
    }

    U::UObject* media_player(U::UObject* actor, std::string_view directory)
    {
        auto* player = object(actor, directory == radio_directory ? STR("MediaPlayer") : STR("MediaPlayer_Ref"));
        if (!reflected::exact(player, media_type)) return nullptr;
        if (directory == radio_directory)
            return player->GetOuterPrivate() == actor ? player : nullptr;
        return player == find(STR("/Game/Assets/Videos/TV_MediaPlayer.TV_MediaPlayer")) ? player : nullptr;
    }

    bool media_matches_directory(std::string_view filename, std::string_view directory)
    {
        if (!Power::media_filename(filename)) return false;
        const auto extension = filename.substr(filename.rfind('.'));
        return directory == radio_directory ? extension == ".wav" :
            directory == television_directory && (extension == ".mov" || extension == ".mp4");
    }

    std::string playing_file(U::UObject* player, std::string_view directory)
    {
        reflected::Call get{player, STR("/Script/MediaAssets.MediaPlayer:GetUrl"), 1, sizeof(U::FString)};
        if (!get.param<U::FStrProperty>(STR("ReturnValue"), 0, sizeof(U::FString), true)) return {};
        U::FString url;
        player->ProcessEvent(get.target, &url);
        if (url.Len() <= 0 || url.Len() > 2048) return {};
        auto text = RC::to_utf8_string(std::wstring_view{*url, static_cast<std::size_t>(url.Len())});
        std::ranges::replace(text, '\\', '/');
        const auto marker = std::string{"/Content/"}.append(directory);
        const auto offset = text.rfind(marker);
        if (!text.starts_with("file://") || offset == std::string::npos) return {};
        const auto file = std::string_view{text}.substr(offset + marker.size());
        return media_matches_directory(file, directory) ? std::string{file} : std::string{};
    }

    bool open_media_file(U::UObject* player, std::string_view directory, std::string_view filename)
    {
        if (!live(player) || !media_matches_directory(filename, directory)) return false;
        auto* paths = find(STR("/Script/Engine.Default__BlueprintPathsLibrary"));
        reflected::Call content{paths, STR("/Script/Engine.BlueprintPathsLibrary:ProjectContentDir"), 1, sizeof(U::FString), true};
        if (!content.param<U::FStrProperty>(STR("ReturnValue"), 0, sizeof(U::FString), true)) return false;
        U::FString root;
        paths->ProcessEvent(content.target, &root);
        if (root.Len() <= 0 || root.Len() > 1024) return false;
        std::wstring path{*root, static_cast<std::size_t>(root.Len())};
        if (!path.ends_with(L'/') && !path.ends_with(L'\\')) path.push_back(L'/');
        path.append(RC::to_wstring(directory)).append(RC::to_wstring(filename));

        struct Open { U::FString path; std::uint8_t result{}; };
        constexpr auto result_offset = offsetof(Open, result);
        reflected::Call exists{paths, STR("/Script/Engine.BlueprintPathsLibrary:FileExists"), 2, result_offset + 1, true};
        auto* found = exists.param<U::FBoolProperty>(STR("ReturnValue"), result_offset, 1, true);
        if (!found || !exists.param<U::FStrProperty>(STR("InPath"), 0, sizeof(U::FString))) return false;
        Open args{U::FString{path}};
        paths->ProcessEvent(exists.target, &args);
        if (!found->GetPropertyValueInContainer(&args)) return false;

        reflected::Call open{player, STR("/Script/MediaAssets.MediaPlayer:OpenFile"), 2, result_offset + 1};
        auto* result = open.param<U::FBoolProperty>(STR("ReturnValue"), result_offset, 1, true);
        if (!result || !open.param<U::FStrProperty>(STR("FilePath"), 0, sizeof(U::FString))) return false;
        args.result = 0;
        player->ProcessEvent(open.target, &args);
        return result->GetPropertyValueInContainer(&args);
    }

    constexpr auto timespan_type = STR("/Script/CoreUObject.Timespan");
    constexpr std::int64_t ticks_per_millisecond = 10000;

    std::optional<std::int64_t> media_time_ms(U::UObject* player, const U::TCHAR* method)
    {
        reflected::Call call{player, method, 1, sizeof(std::int64_t)};
        auto* result = call.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(std::int64_t), true);
        auto* timespan = find<U::UScriptStruct>(timespan_type);
        if (!result || !timespan || result->GetStruct().Get() != timespan) return {};
        call.invoke(player);
        std::int64_t ticks{};
        std::memcpy(&ticks, call.data.data(), sizeof(ticks));
        if (ticks < 0 || ticks / ticks_per_millisecond > Power::max_media_position_ms) return {};
        return ticks / ticks_per_millisecond;
    }

    std::uint64_t media_origin(U::UObject* player, std::uint64_t previous)
    {
        if (reflected::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:IsPlaying")) != true ||
            reflected::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:SupportsSeeking")) != true) return 0;
        const auto position = media_time_ms(player, STR("/Script/MediaAssets.MediaPlayer:GetTime"));
        if (!position) return 0;
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (now <= *position) return 0;
        const auto origin = static_cast<std::uint64_t>(now - *position);
        // Keep the same observation while playback advances normally. Publish a new
        // origin after a jump, loop, or restart, without sending a ticking position.
        constexpr std::uint64_t drift = 400;
        return previous && origin <= previous + drift && previous <= origin + drift ? previous : origin;
    }

    bool seek_media(U::UObject* player, std::int64_t position)
    {
        constexpr auto method = STR("/Script/MediaAssets.MediaPlayer:Seek");
        const auto* function = find<U::UFunction>(method);
        const auto bytes = function ? function->GetParmsSize() : 0;
        if (bytes != 9 && bytes != 16) return false;
        reflected::Call call{player, method, 2, static_cast<std::size_t>(bytes)};
        const auto* input = call.param<U::FStructProperty>(STR("Time"), 0, sizeof(std::int64_t));
        auto* timespan = find<U::UScriptStruct>(timespan_type);
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), sizeof(std::int64_t), 1, true);
        if (!input || !timespan || input->GetStruct().Get() != timespan || !result) return false;
        const auto target = position * ticks_per_millisecond;
        call.copy_at(0, target);
        call.invoke(player);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    Power::State observed_state(const Device& device)
    {
        auto observed = state(device);
        const auto directory = media_directory(device);
        if (observed.powered && !directory.empty())
            if (auto* player = media_player(device.actor, directory)) observed.media = playing_file(player, directory);
        return observed;
    }

    bool token(std::string_view text)
    {
        return !text.empty() && std::ranges::all_of(text, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
    }

    std::string_view actor_path(std::string_view name)
    {
        const auto space = name.find(' ');
        constexpr std::string_view marker{":PersistentLevel."};
        const auto separator = name.find(marker);
        if (name.size() > 384 || space == name.npos || separator == name.npos || separator <= space ||
            !name.substr(0, space).ends_with("_C") || !token(name.substr(0, space)) ||
            !token(name.substr(separator + marker.size()))) return {};
        const auto owner = name.substr(space + 1, separator - space - 1);
        const auto dot = owner.find('.');
        // A streamed instance has its own package name and retains the source world export.
        if (dot == owner.npos || !silverfish::world_path::package(owner.substr(0, dot)) ||
            !token(owner.substr(dot + 1))) return {};
        return name.substr(space + 1);
    }

    std::optional<Device> locate(const Power::Seat& seat, std::string_view name, std::string_view* reason = nullptr)
    {
        if (reason) *reason = "stock_switch_actor_identity_unavailable";
        const auto path = actor_path(name);
        if (path.empty()) return {};
        auto* actor = silverfish::native_zone::find_level_actor(seat.world, path);
        if (!live(actor) || RC::to_utf8_string(actor->GetFullName()) != name) return {};
        return qualify(seat, actor, profile(actor), nullptr, reason);
    }

    U::UObject* streamed_actor(const Power::Seat& seat, const Device& device)
    {
        return device.actor->GetLevel() == object(seat.world, STR("PersistentLevel")) ? nullptr : device.actor;
    }

    template<class T> T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, bool returns = false)
    {
        auto* property = field<T>(function, name);
        return function && property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            property->HasAnyPropertyFlags(U::CPF_ReturnParm) == returns &&
            property->GetOffset_Internal() == offset &&
            offset + property->GetSize() <= function->GetParmsSize() ? property : nullptr;
    }

    U::UFunction* method(U::UObject* receiver, const U::TCHAR* name, int count, int size)
    {
        auto* function = receiver->GetClassPrivate()->GetFunctionByNameInChain(name);
        if (!live(function) || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            function->GetNumParms() != count || function->GetParmsSize() != size || function->GetReturnProperty())
            return nullptr;
        // The lantern overrides the candle setter and inherits the candle burn
        // events. A derived instance can reuse these qualified stock methods.
        auto* declaring = function->GetOuterPrivate();
        for (const auto& candidate : profiles)
            if (declaring && declaring->GetPathName() == candidate.type) return function;
        return nullptr;
    }

    U::UFunction* method(const Device& device, const U::TCHAR* name, int count, int size)
    {
        return method(device.actor, name, count, size);
    }

    U::UFunction* native_method(const U::TCHAR* path, const U::TCHAR* owner, int count, int size)
    {
        auto* function = find<U::UFunction>(path);
        return live(function) && function->GetOuterPrivate() == find<U::UClass>(owner) &&
            function->HasAnyFunctionFlags(U::FUNC_Native) && function->GetNumParms() == count &&
            function->GetParmsSize() == size ? function : nullptr;
    }

    bool set_overlap(U::UObject* sphere, bool enabled)
    {
        auto* function = native_method(STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), primitive, 1, 1);
        auto* value = parameter<U::FBoolProperty>(function, STR("bInGenerateOverlapEvents"), 0);
        if (!value || function->GetReturnProperty()) return false;
        std::uint8_t args{};
        value->SetPropertyValueInContainer(&args, enabled);
        sphere->ProcessEvent(function, &args);
        return flag(sphere, STR("bGenerateOverlapEvents")) == enabled;
    }

    bool set_visible(U::UObject* mesh, bool visible)
    {
        auto* function = native_method(STR("/Script/Engine.SceneComponent:SetVisibility"), scene, 2, 2);
        auto* value = parameter<U::FBoolProperty>(function, STR("bNewVisibility"), 0);
        auto* propagate = parameter<U::FBoolProperty>(function, STR("bPropagateToChildren"), 1);
        if (!value || !propagate || function->GetReturnProperty()) return false;
        std::array<std::uint8_t, 2> args{};
        value->SetPropertyValueInContainer(args.data(), visible);
        propagate->SetPropertyValueInContainer(args.data(), true);
        mesh->ProcessEvent(function, args.data());
        return flag(mesh, STR("bVisible")) == visible;
    }

    std::optional<std::uint8_t> collision_mode(U::UObject* mesh)
    {
        auto* function = native_method(STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), primitive, 1, 1);
        if (!parameter<U::FByteProperty>(function, STR("ReturnValue"), 0, true)) return {};
        std::uint8_t result{0xff};
        mesh->ProcessEvent(function, &result);
        return result != 0xff ? std::optional{result} : std::nullopt;
    }

    bool set_collision(U::UObject* mesh, std::uint8_t mode)
    {
        auto* function = native_method(STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), primitive, 1, 1);
        if (!parameter<U::FByteProperty>(function, STR("NewType"), 0) || function->GetReturnProperty()) return false;
        mesh->ProcessEvent(function, &mode);
        return collision_mode(mesh) == mode;
    }

    constexpr auto material_type = STR("/Script/Engine.MaterialInterface");

    U::UObject* invisible_glass_material()
    {
        return find<U::UObject>(STR("/Game/Assets/Materials/Mat_Misc/M_Invisible.M_Invisible"));
    }

    U::UObject* gas_glass_material(U::UObject* mesh)
    {
        namespace reflected = silverfish::weather_reflection;
        reflected::Call get{mesh, STR("/Script/Engine.PrimitiveComponent:GetMaterial"), 2, 16};
        if (!get.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !get.object(STR("ReturnValue"), 8, material_type, true)) return nullptr;
        get.copy_at(0, std::int32_t{1});
        get.invoke(mesh);
        return get.output(8);
    }

    bool set_gas_glass_material(U::UObject* mesh, U::UObject* material)
    {
        namespace reflected = silverfish::weather_reflection;
        auto* type = find<U::UClass>(material_type);
        reflected::Call set{mesh, STR("/Script/Engine.PrimitiveComponent:SetMaterial"), 2, 16};
        if (!live(material) || !type || !material->IsA(type) ||
            !set.param<U::FIntProperty>(STR("ElementIndex"), 0, 4) ||
            !set.object(STR("Material"), 8, material_type)) return false;
        set.copy_at(0, std::int32_t{1});
        set.copy_at(8, material);
        set.invoke(mesh);
        return gas_glass_material(mesh) == material;
    }

    bool set_power(const Device& device, bool desired, bool stop_burn, bool cue)
    {
        const auto before = state(device);
        if (before.lamp == Lamp::broken) return desired == before.powered;
        if (device.profile->flame())
        {
            if (before.powered == desired && flag(device.light, STR("bVisible")) == desired) return true;
            const bool gas = device.profile->kind == Kind::gas_lamp;
            auto* function = method(device, gas ? STR("Set_LitUnlit") : STR("SetLitUnlit"), 2, 2);
            auto* value = parameter<U::FBoolProperty>(function, gas ? STR("Light") : STR("Lit"), 0);
            auto* sounds = parameter<U::FBoolProperty>(function, STR("PlaySounds"), 1);
            if (!value || !sounds) return false;
            if (!gas && stop_burn && before.powered && !desired)
            {
                auto* extinguish = method(device, STR("Extinguish"), 1, sizeof(double));
                if (!parameter<U::FDoubleProperty>(extinguish, STR("ExtinguishChance"), 0)) return false;
                double chance{1.0};
                device.actor->ProcessEvent(extinguish, &chance);
                if (!live(device.actor) || !live(device.light)) return false;
                if (!state(device).powered && !flag(device.light, STR("bVisible"))) return true;
            }
            std::array<std::uint8_t, 2> args{};
            value->SetPropertyValueInContainer(args.data(), desired);
            sounds->SetPropertyValueInContainer(args.data(), cue);
            device.actor->ProcessEvent(function, args.data());
            return live(device.actor) && live(device.light) && state(device).powered == desired &&
                flag(device.light, STR("bVisible")) == desired;
        }
        if (before.powered == desired) return true;
        auto* function = method(device, STR("Toggle_Power"), 1, 1);
        auto* value = parameter<U::FBoolProperty>(function, STR("power"), 0);
        if (!value) return false;
        std::uint8_t args{};
        value->SetPropertyValueInContainer(&args, desired);
        device.actor->ProcessEvent(function, &args);
        return live(device.actor) && state(device).powered == desired;
    }

    std::optional<bool> interlock_has_power(const Device& device)
    {
        auto* check = method(device, STR("CheckPower"), 1, 1);
        auto* result = parameter<U::FBoolProperty>(check, STR("Powered"), 0);
        if (!result || !result->HasAnyPropertyFlags(U::CPF_OutParm)) return {};
        std::uint8_t args{};
        device.actor->ProcessEvent(check, &args);
        return result->GetPropertyValueInContainer(&args);
    }

    bool press_stock_control(const Device& device, U::UObject* guest_pawn)
    {
        auto* function = method(device, STR("SendInteractionToActor"), 2, 2 * sizeof(void*));
        auto* player = parameter<U::FObjectProperty>(function, STR("Player"), 0);
        auto* hit = parameter<U::FObjectProperty>(function, STR("HitComponent"), sizeof(void*));
        auto* pawn_class = player ? player->GetPropertyClass().Get() : nullptr;
        auto* hit_class = hit ? hit->GetPropertyClass().Get() : nullptr;
        if (!pawn_class || !hit_class || !guest_pawn->IsA(pawn_class) || !device.hit->IsA(hit_class) ||
            player->HasAnyPropertyFlags(U::CPF_OutParm) || hit->HasAnyPropertyFlags(U::CPF_OutParm))
            return false;
        std::array<U::UObject*, 2> args{};
        player->SetObjectPropertyValue(player->ContainerPtrToValuePtr<void>(args.data()), guest_pawn);
        hit->SetObjectPropertyValue(hit->ContainerPtrToValuePtr<void>(args.data()), device.hit);
        device.actor->ProcessEvent(function, args.data());
        return live(device.actor);
    }

    bool settle_stock_control(const Device& device, U::UObject* guest_pawn, bool desired)
    {
        return state(device).powered == desired ||
            (press_stock_control(device, guest_pawn) && state(device).powered == desired);
    }

    bool latch_can_toggle(const Device& device)
    {
        return !flag(device.latch_door, STR("Open")) && !flag(device.latch_door, STR("LockBroken"));
    }

    bool press_latch(U::UWorld* world, const Device& device, U::UObject* pawn, bool desired)
    {
        if (state(device).powered == desired) return true;
        if (!latch_can_toggle(device)) return false;
        if (desired) silverfish::native_loot_crate_input::observe_hinged_unlock_before_latch(world, device.latch_door);
        const U::FWeakObjectPtr target{device.latch_door};
        return press_stock_control(device, pawn) && target.Get() == device.latch_door &&
            object(device.actor, STR("Door")) == device.latch_door;
    }

    const U::TCHAR* power_wiring(const Profile& profile)
    {
        if (profile.kind == Kind::branch) return STR("Actors_ToPower");
        if (profile.kind == Kind::scripted_door) return STR("Power_WhenActivated");
        if (profile.circuit() || profile.kind == Kind::generator) return STR("ActorsToPower");
        return nullptr;
    }

    void visit_wired_endpoints(const Power::Seat& seat, const Device& source, const auto& visit)
    {
        const auto* wiring = power_wiring(*source.profile);
        auto* linked = wiring ? field<U::FArrayProperty>(source.actor, wiring) : nullptr;
        auto* entry = linked ? U::CastField<U::FObjectProperty>(linked->GetInner()) : nullptr;
        if (!entry) return;
        U::FScriptArrayHelper targets(linked, linked->ContainerPtrToValuePtr<void>(source.actor));
        if (targets.Num() > 256) return;
        for (int index = 0; index < targets.Num(); ++index)
        {
            auto* target = entry->GetObjectPropertyValue(targets.GetRawPtr(index));
            const auto* kind = profile(target);
            if (kind && (kind->linked_light() || kind->alarm()))
                if (const auto endpoint = qualify(seat, target, kind)) visit(*endpoint);
        }
    }

    bool project_linked_light(const Device& device, Power::State expected)
    {
        if (expected.lamp != Lamp::intact && expected.lamp != Lamp::broken) return false;
        auto* flickering = field<U::FBoolProperty>(device.actor, STR("Flickering"));
        if (state(device) == expected && flag(device.light, STR("bVisible")) == expected.powered &&
            !(flickering && flickering->GetPropertyValueInContainer(device.actor))) return true;
        // Use the stock visual/sound setter. The host owns the light's damage and persistence.
        auto* toggle = method(device, STR("TogglePower"), 0, 0);
        if (!toggle) return false;
        if (flickering) flickering->SetPropertyValueInContainer(device.actor, false);
        device.broken->SetPropertyValueInContainer(device.actor, expected.lamp == Lamp::broken);
        device.power->SetPropertyValueInContainer(device.actor, expected.powered);
        device.actor->ProcessEvent(toggle, nullptr);
        return live(device.actor) && live(device.light) && state(device) == expected &&
            flag(device.light, STR("bVisible")) == expected.powered;
    }

    std::vector<Power::LightPreview> preview_wired_lights(const Power::Seat& seat, const Device& source, bool desired)
    {
        std::vector<Power::LightPreview> updates;
        visit_wired_endpoints(seat, source, [&](const Device& bulb) {
            if (!bulb.profile->linked_light()) return;
            const auto current = state(bulb);
            const Power::State expected{desired, Lamp::intact};
            if (current.lamp != Lamp::intact || current == expected || flag(bulb.actor, STR("Flickering"))) return;
            auto name = RC::to_utf8_string(bulb.actor->GetFullName());
            if (actor_path(name).empty() || !project_linked_light(bulb, expected)) return;
            updates.push_back({std::move(name), expected, streamed_actor(seat, bulb)});
        });
        return updates;
    }

    bool project_circuit(const Device& device, bool desired)
    {
        const bool interlocked = device.profile->kind == Kind::interlock;
        const bool starts_motion = interlocked && desired && !state(device).powered;
        auto* visuals = method(device, STR("UserConstructionScript"), 0, 0);
        auto* move = starts_motion ? method(device, STR("PositionSwitch"), 0, 0) : nullptr;
        if (!visuals || (starts_motion && !move)) return false;
        device.power->SetPropertyValueInContainer(device.actor, desired);
        device.actor->ProcessEvent(visuals, nullptr);
        if (move && live(device.actor)) device.actor->ProcessEvent(move, nullptr);
        return live(device.actor) && state(device).powered == desired;
    }

    bool project_generator(const Device& device, bool desired)
    {
        if (state(device).powered == desired) return true;
        auto* visuals = method(device, STR("ApplyActivation"), 1, 1);
        auto* active = parameter<U::FBoolProperty>(visuals, STR("Active"), 0);
        if (!active) return false;
        auto* motor = component(device.actor, STR("Motor_01_Cue"), STR("/Script/Engine.AudioComponent"));
        if (!desired && !silverfish::weather_reflection::invoke_empty(motor, STR("/Script/Engine.ActorComponent:Deactivate")))
            return false;
        std::uint8_t args{};
        active->SetPropertyValueInContainer(&args, desired);
        device.power->SetPropertyValueInContainer(device.actor, desired);
        device.actor->ProcessEvent(visuals, &args);
        return live(device.actor) && state(device).powered == desired;
    }

    bool can_retain_power(const Device& device)
    {
        return device.profile->standalone_power() && device.hit &&
            (!device.profile->media() || flag(device.actor, STR("Working")));
    }

    struct MediaPlayback
    {
        std::string actor, filename;
        U::FWeakObjectPtr source, level;
        Clock::time_point check_at;
        std::uint64_t version{};
        unsigned reopen_attempts{};
        std::uint64_t media_origin_ms{};
        std::optional<std::uint64_t> position_ms;
        Clock::time_point position_received{};
        bool seek_pending{};
        unsigned seek_attempts{};
        Clock::time_point seek_retry_at{}, seek_ready_until{};

        void begin_seek()
        {
            seek_pending = position_ms.has_value();
            seek_attempts = 0;
            seek_retry_at = {};
            seek_ready_until = {};
        }
    };

    struct Enrollment
    {
        U::FWeakObjectPtr actor, level;
        const Profile* profile{};
        std::string name;
        std::optional<Power::State> published;
        Clock::time_point media_sample_at{};
        bool retain_power{};
        bool break_confirmed{}, restore_break{}, removal_pending{};
        std::optional<MediaPlayback> restoring_media;
    };

    struct HostView
    {
        U::FWeakObjectPtr world, pawn, save;
        std::vector<Enrollment> entries;
        std::optional<bool> terminal_power;
        std::optional<bool> flood_control_closed;
        std::size_t next_profile{}, next_entry{};
        Clock::time_point discover_at{}, observe_at{};
    };
    thread_local HostView host;

    struct GuestMirror
    {
        U::FWeakObjectPtr actor, level, sphere;
        bool overlap_suppressed{}, hidden{}, collision{}, retired{};
        bool projected_break{}, glass_visible{};
        std::uint8_t sphere_collision{};
        U::FWeakObjectPtr gas_glass_material;
    };
    struct GuestAlarm
    {
        std::string actor;
        U::FWeakObjectPtr alarm, level;
    };
    struct GarageAudio
    {
        std::string actor;
        U::FWeakObjectPtr door_actor, panel, audio, level;
        door::Outcome destination;
        double deadline{};
    };
    struct GuestView
    {
        U::FWeakObjectPtr world, pawn, save;
        std::vector<GuestMirror> entries;
        std::vector<GuestAlarm> alarms;
        std::vector<GarageAudio> garages;
        std::vector<MediaPlayback> media;
        Clock::time_point media_check_at;
    };
    thread_local GuestView guest;

    bool matches(const Power::Seat& seat, const auto& previous)
    {
        return previous.world.Get() == seat.world && previous.pawn.Get() == seat.pawn &&
            previous.save.Get() == seat.save;
    }

    bool stop_alarm(const GuestAlarm& entry, U::UWorld* world)
    {
        auto* level = entry.level.Get();
        Device device;
        if (!live(world) || !owning_level(level, world) ||
            !resolve_alarm(device, entry.alarm.Get(), level)) return true;
        auto* stop = method(device.alarm, STR("EndAlarm"), 0, 0);
        if (!stop) return false;
        device.alarm->ProcessEvent(stop, nullptr);
        return !flag(device.alarm, STR("Looping")) && !flag(device.light, STR("bVisible"));
    }

    constexpr auto gameplay_statics = STR("/Script/Engine.Default__GameplayStatics");
    constexpr auto garage_audio = STR("RollingWheels_Loop_01_Cue");
    constexpr auto audio_type = STR("/Script/Engine.AudioComponent");
    constexpr auto garage_stop_cue = STR("/Game/Assets/Sounds/CUEs/Mechanical_Cues/Lift_S_End_Cue.Lift_S_End_Cue");
    using SoundLocation = std::array<double, 3>;

    std::optional<double> game_seconds(U::UWorld* world)
    {
        auto* statics = find(gameplay_statics);
        reflected::Call clock{statics, STR("/Script/Engine.GameplayStatics:GetTimeSeconds"), 2, 16, true};
        auto* output = clock.param<U::FDoubleProperty>(STR("ReturnValue"), 8, sizeof(double), true);
        if (!output || !clock.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object"))) return {};
        clock.copy_at(0, static_cast<U::UObject*>(world));
        clock.invoke(statics);
        const auto seconds = output->GetPropertyValueInContainer(clock.data.data());
        return std::isfinite(seconds) ? std::optional{seconds} : std::nullopt;
    }

    void play_garage_stop(U::AActor* actor, U::UObject* audio)
    {
        constexpr auto location_path = STR("/Script/CoreUObject.Vector");
        constexpr auto sound_path = STR("/Script/Engine.SoundBase");
        auto* sound = find(garage_stop_cue);
        auto* type = find<U::UClass>(sound_path);
        auto* statics = find(gameplay_statics);
        reflected::Call point{audio, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"), 1, sizeof(SoundLocation)};
        reflected::Call play{statics, STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"), 11, 0x70, true};
        auto* result = point.param<U::FStructProperty>(STR("ReturnValue"), 0, sizeof(SoundLocation), true);
        if (!result || result->GetStruct().Get() != find<U::UScriptStruct>(location_path) ||
            !live(sound) || !type || !sound->IsA(type) ||
            !play.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !play.object(STR("Sound"), 8, sound_path) ||
            !play.structure(STR("Location"), 0x10, sizeof(SoundLocation), location_path) ||
            !play.param<U::FFloatProperty>(STR("VolumeMultiplier"), 0x40, sizeof(float)) ||
            !play.param<U::FFloatProperty>(STR("PitchMultiplier"), 0x44, sizeof(float))) return;
        point.invoke(audio);
        SoundLocation origin{};
        std::memcpy(origin.data(), point.data.data(), sizeof(origin));
        if (!std::ranges::all_of(origin, [](double axis) { return std::isfinite(axis); })) return;
        play.copy_at(0, static_cast<U::UObject*>(actor));
        play.copy_at(8, sound);
        play.copy_at(0x10, origin);
        play.copy_at(0x40, 1.f);
        play.copy_at(0x44, 1.f);
        play.invoke(statics);
    }

    void finish_garage_audio(const GarageAudio& motion, U::UWorld* world, bool arrived)
    {
        auto* actor = static_cast<U::AActor*>(motion.door_actor.Get());
        auto* audio = motion.audio.Get();
        if (!live(world) || !live(actor) || !owning_level(motion.level.Get(), world) ||
            actor->GetLevel() != motion.level.Get() || flag(actor, STR("bActorIsBeingDestroyed")) ||
            !audio || component(actor, garage_audio, audio_type) != audio)
            return;
        if (arrived)
        {
            constexpr auto fade_path = STR("/Script/Engine.AudioComponent:FadeOut");
            const auto* fn = find<U::UFunction>(fade_path);
            const auto size = fn ? fn->GetParmsSize() : 0;
            if (size == 9 || size == 12)
            {
                reflected::Call fade{audio, fade_path, 3, static_cast<std::size_t>(size)};
                auto* curve = fade.param<U::FEnumProperty>(STR("FadeCurve"), 8, 1);
                if (curve && curve->GetEnum().Get() == find<U::UEnum>(STR("/Script/Engine.EAudioFaderCurve")) &&
                    fade.param<U::FFloatProperty>(STR("FadeOutDuration"), 0, sizeof(float)) &&
                    fade.param<U::FFloatProperty>(STR("FadeVolumeLevel"), 4, sizeof(float)))
                {
                    fade.copy_at(0, .3f);
                    fade.invoke(audio);
                    play_garage_stop(actor, audio);
                    return;
                }
            }
        }
        reflected::invoke_empty(audio, STR("/Script/Engine.AudioComponent:Stop"));
    }

    bool restore_mirrored_visibility(GuestMirror& entry, U::AActor* actor)
    {
        if (!entry.retired) return true;
        if (!flag(actor, STR("bHidden")) || actor->GetActorEnableCollision()) return false;
        actor->SetActorHiddenInGame(entry.hidden);
        actor->SetActorEnableCollision(entry.collision);
        if (flag(actor, STR("bHidden")) != entry.hidden || actor->GetActorEnableCollision() != entry.collision)
        {
            actor->SetActorHiddenInGame(true);
            actor->SetActorEnableCollision(false);
            return false;
        }
        entry.retired = false;
        return true;
    }

    bool restore_mirrored_glass(GuestMirror& entry, U::UObject* actor, U::UObject* sphere,
                                U::UObject* mesh, U::UObject* glass, U::FBoolProperty* broken)
    {
        if (!entry.projected_break) return true;
        if (!broken || !broken->GetPropertyValueInContainer(actor) || collision_mode(sphere) != 0) return false;
        auto* material = entry.gas_glass_material.Get();
        auto* invisible = !glass && material ? invisible_glass_material() : nullptr;
        if (glass ? flag(glass, STR("bVisible")) : !invisible || gas_glass_material(mesh) != invisible) return false;
        const auto set_glass = [&](bool restore) {
            return glass ? set_visible(glass, restore && entry.glass_visible) :
                           set_gas_glass_material(mesh, restore ? material : invisible);
        };
        if (!set_glass(true)) return false;
        if (!set_collision(sphere, entry.sphere_collision))
        {
            set_collision(sphere, 0);
            set_glass(false);
            return false;
        }
        broken->SetPropertyValueInContainer(actor, false);
        entry.projected_break = false;
        entry.gas_glass_material.Reset();
        return true;
    }

    void release_guest()
    {
        auto* world = static_cast<U::UWorld*>(guest.world.Get());
        for (const auto& entry : guest.alarms) stop_alarm(entry, world);
        for (const auto& motion : guest.garages) finish_garage_audio(motion, world, false);
        for (auto& entry : guest.entries)
        {
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            auto* sphere = entry.sphere.Get();
            if (!live(world) || !live(actor) || !visible_level(entry.level.Get(), world) ||
                actor->GetLevel() != entry.level.Get() || flag(actor, STR("bActorIsBeingDestroyed"))) continue;
            restore_mirrored_visibility(entry, actor);
            if (entry.projected_break && live(sphere) && sphere->GetOuterPrivate() == actor)
                restore_mirrored_glass(entry, actor, sphere,
                    component(actor, STR("PropMesh"), STR("/Script/Engine.StaticMeshComponent")),
                    component(actor, STR("SM_Prop_Lantern_01_Glass"), STR("/Script/Engine.StaticMeshComponent")),
                    field<U::FBoolProperty>(actor, STR("Broken_0")));
            if (entry.overlap_suppressed && live(sphere) && sphere->GetOuterPrivate() == actor &&
                !flag(sphere, STR("bGenerateOverlapEvents"))) set_overlap(sphere, true);
        }
        guest = {};
    }

    void adopt_guest(const Power::Seat& seat)
    {
        if (!matches(seat, guest))
        {
            release_guest();
            guest.world = seat.world;
            guest.pawn = seat.pawn;
            guest.save = seat.save;
        }
    }

    void project_media(const Power::Seat& seat, const Device& device, std::string_view actor,
                       const Power::State& expected, std::uint64_t version,
                       std::optional<std::uint64_t> position_ms)
    {
        adopt_guest(seat);
        auto& entries = guest.media;
        const auto previous = std::ranges::find(entries, actor, &MediaPlayback::actor);
        const auto directory = media_directory(device);
        if (!expected.powered || !media_matches_directory(expected.media, directory))
        {
            if (previous != entries.end()) entries.erase(previous);
            return;
        }
        if (previous != entries.end() && previous->source.Get() == device.actor && previous->filename == expected.media)
        {
            previous->version = version;
            if (previous->media_origin_ms != expected.media_origin_ms || (!previous->position_ms && position_ms))
            {
                previous->media_origin_ms = expected.media_origin_ms;
                previous->position_ms = position_ms;
                previous->position_received = previous->check_at = Clock::now();
                previous->begin_seek();
            }
            return;
        }
        // The stock TV fires its channel change after a brief static effect.
        const auto delay = device.profile->kind == Kind::television ? 750 : 0;
        MediaPlayback update{std::string{actor}, expected.media, device.actor, device.actor->GetLevel(),
            Clock::now() + std::chrono::milliseconds{delay}, version, 0,
            expected.media_origin_ms, position_ms, Clock::now(), position_ms.has_value()};
        if (previous != entries.end()) *previous = std::move(update);
        else if (entries.size() < max_actors) entries.push_back(std::move(update));
    }

    void align_media(U::UObject* player, MediaPlayback& entry, Clock::time_point now)
    {
        if (!entry.seek_pending || !entry.position_ms) return;
        if (entry.seek_ready_until == Clock::time_point{}) entry.seek_ready_until = now + media_restore_timeout;
        const bool ready = reflected::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:IsReady")) == true &&
            reflected::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:SupportsSeeking")) == true;
        const auto duration = ready ? media_time_ms(player, STR("/Script/MediaAssets.MediaPlayer:GetDuration")) : std::nullopt;
        const auto current = duration && *duration > 0
            ? media_time_ms(player, STR("/Script/MediaAssets.MediaPlayer:GetTime")) : std::nullopt;
        if (!current)
        {
            // The filename can already match while the decoder is still preparing its timeline.
            if (now >= entry.seek_ready_until) entry.seek_pending = false;
            return;
        }
        auto target = static_cast<std::int64_t>(*entry.position_ms) +
            std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.position_received).count();
        const bool loop = reflected::read_bool(player, STR("/Script/MediaAssets.MediaPlayer:IsLooping")) == true;
        if (loop) target %= *duration;
        if (target >= *duration)
        {
            entry.seek_pending = false;
            return;
        }
        const auto position = loop ? *current % *duration : *current;
        const auto difference = std::abs(target - position);
        constexpr std::int64_t tolerance_ms = 350;
        const bool close = difference <= tolerance_ms || (loop && *duration - difference <= tolerance_ms);
        if (close)
        {
            entry.seek_pending = false;
            return;
        }
        if (now < entry.seek_retry_at) return;
        if (entry.seek_attempts >= 3)
        {
            entry.seek_pending = false;
            return;
        }
        // A stock player may accept an asynchronous seek before its position changes.
        // Read the position on subsequent checks, then retry once the player has had time to settle.
        ++entry.seek_attempts;
        entry.seek_retry_at = now + std::chrono::seconds{2};
        (void)seek_media(player, target);
    }

    bool poll_media(MediaPlayback& entry, std::string_view directory, Clock::time_point now)
    {
        if (entry.check_at > now) return false;
        entry.check_at = now + std::chrono::seconds{1};
        auto* player = media_player(entry.source.Get(), directory);
        if (!player) return false;
        if (playing_file(player, directory) == entry.filename)
        {
            entry.reopen_attempts = 0;
            align_media(player, entry, now);
            return !entry.seek_pending;
        }
        if (open_media_file(player, directory, entry.filename))
            entry.begin_seek();
        // A transient file or player failure must not consume the observation.
        entry.check_at = now + std::chrono::seconds{1u << entry.reopen_attempts};
        entry.reopen_attempts = std::min(entry.reopen_attempts + 1, 3u);
        return false;
    }

    bool resume_host_media(const Power::Seat& seat, const Device& device, Enrollment& entry,
        const Power::State& expected, Clock::time_point now)
    {
        const auto directory = media_directory(device);
        if (!expected.powered || !media_matches_directory(expected.media, directory) ||
            !active_media_source(device.actor, directory)) return true;
        if (directory == television_directory && std::ranges::any_of(host.entries, [&](const auto& other) {
            // A different television can already be using the shared stock player.
            return &other != &entry && other.profile->kind == Kind::television && other.published &&
                other.published->powered && !other.published->media.empty() && other.published->media != expected.media &&
                visible_level(other.level.Get(), seat.world) && active_media_source(other.actor.Get(), directory);
        })) return true;
        if (!entry.restoring_media || entry.restoring_media->filename != expected.media ||
            entry.restoring_media->media_origin_ms != expected.media_origin_ms)
        {
            std::optional<std::uint64_t> position;
            const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (wall > 0 && expected.media_origin_ms && expected.media_origin_ms <= static_cast<std::uint64_t>(wall))
            {
                const auto elapsed = static_cast<std::uint64_t>(wall) - expected.media_origin_ms;
                if (elapsed <= Power::max_media_position_ms) position = elapsed;
            }
            const auto delay = directory == television_directory ? 750 : 0;
            entry.restoring_media = MediaPlayback{entry.name, expected.media, device.actor, device.actor->GetLevel(),
                now + std::chrono::milliseconds{delay}, 0, 0, expected.media_origin_ms, position, now, position.has_value()};
        }
        auto& playback = *entry.restoring_media;
        // Let stock playback take over if an exact local file cannot be reopened.
        return now >= playback.position_received + media_restore_timeout || poll_media(playback, directory, now);
    }

    void maintain_media(const Power::Seat& seat)
    {
        const auto now = Clock::now();
        if (guest.media_check_at > now) return;
        guest.media_check_at = now + std::chrono::milliseconds{250};
        const auto active = [&](const MediaPlayback& entry) {
            const auto directory = entry.filename.ends_with(".wav") ? radio_directory : television_directory;
            auto* actor = entry.source.Get();
            return visible_level(entry.level.Get(), seat.world) && active_media_source(actor, directory) &&
                (directory == radio_directory || !live(object(actor, STR("MediaOverride"))));
        };
        std::erase_if(guest.media, [&](const auto& entry) { return !active(entry); });
        for (auto& entry : guest.media)
        {
            if (entry.check_at > now) continue;
            const auto directory = entry.filename.ends_with(".wav") ? radio_directory : television_directory;
            if (directory == television_directory && std::ranges::any_of(guest.media, [&](const auto& newer) {
                // Qualified stock TVs use one shared player, including while it initializes.
                return !newer.filename.ends_with(".wav") && (newer.version > entry.version ||
                    (newer.version == entry.version && newer.actor < entry.actor));
            }))
            {
                entry.check_at = now + std::chrono::seconds{1};
                continue;
            }
            (void)poll_media(entry, directory, now);
        }
    }

    bool project_scripted_door(const Power::Seat& seat, const Device& device, bool desired, bool play_motion)
    {
        if (state(device).powered == desired) return true;
        auto* duration = field<U::FFloatProperty>(device.actor, STR("Over Time"));
        const auto seconds = duration->GetPropertyValue(duration->ContainerPtrToValuePtr<float>(device.actor));
        // Reuse the stock endpoint and easing. The host already ran the door's downstream signals.
        const auto goal = door::animate_owned_component(device.actor, device.mesh,
            desired ? STR("Trans_Open_Top") : STR("Trans_Close"), seconds);
        if (!goal) return false;
        device.power->SetPropertyValueInContainer(device.actor, desired);
        if (!play_motion) return true;

        adopt_guest(seat);
        auto* audio = component(device.actor, garage_audio, audio_type);
        const auto started = game_seconds(seat.world);
        const auto arrived = door::owned_component_arrived(device.actor, device.mesh, *goal);
        auto previous = std::ranges::find_if(guest.garages,
            [&](const auto& motion) { return motion.door_actor.Get() == device.actor; });
        if (!audio || !started || arrived != false)
        {
            if (previous != guest.garages.end())
            {
                finish_garage_audio(*previous, seat.world, false);
                guest.garages.erase(previous);
            }
            return true;
        }
        const auto deadline = *started + seconds + 1.;
        if (previous != guest.garages.end())
        {
            previous->destination = *goal;
            previous->deadline = deadline;
            return true;
        }
        if (guest.garages.size() >= max_actors) return true;
        reflected::Call start{audio, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
        if (start.set_bool(STR("bReset"), 0, false))
        {
            start.invoke(audio);
            guest.garages.push_back({RC::to_utf8_string(device.actor->GetFullName()), device.actor,
                device.mesh, audio, device.actor->GetLevel(), *goal, deadline});
        }
        return true;
    }

    GuestMirror* guest_mirror(const Power::Seat& seat, const Device& device)
    {
        adopt_guest(seat);
        std::erase_if(guest.entries, [](const auto& entry) { return !entry.actor.Get(); });
        auto found = std::ranges::find_if(guest.entries, [&](const auto& entry) { return entry.actor.Get() == device.actor; });
        if (found == guest.entries.end())
        {
            if (guest.entries.size() >= max_actors) return nullptr;
            found = guest.entries.insert(guest.entries.end(), GuestMirror{device.actor, device.actor->GetLevel(), device.hit});
        }
        if (found->level.Get() != device.actor->GetLevel() || found->sphere.Get() != device.hit) return nullptr;
        return &*found;
    }

    bool project_alarm(const Power::Seat& seat, const Device& device, Power::State expected)
    {
        if (expected.lamp != Lamp::intact && expected.lamp != Lamp::broken) return false;
        adopt_guest(seat);
        auto* alarm = device.alarm;
        auto* level = alarm->GetLevel();
        auto name = RC::to_utf8_string(device.actor->GetFullName());
        auto tracked = std::ranges::find(guest.alarms, name, &GuestAlarm::actor);
        const auto current = state(device);
        if (tracked != guest.alarms.end() && tracked->alarm.Get() != alarm)
        {
            if (!stop_alarm(*tracked, seat.world)) return false;
            guest.alarms.erase(tracked);
            tracked = guest.alarms.end();
        }
        if (!expected.powered)
        {
            if ((current != expected || flag(alarm, STR("Looping")) || flag(device.light, STR("bVisible"))) &&
                !stop_alarm({{}, alarm, level}, seat.world)) return false;
            if (tracked != guest.alarms.end()) guest.alarms.erase(tracked);
            device.broken->SetPropertyValueInContainer(alarm, expected.lamp == Lamp::broken);
            return state(device) == expected;
        }
        if (tracked == guest.alarms.end() && guest.alarms.size() >= max_actors) return false;
        if (current != expected)
        {
            auto* flash = method(alarm, STR("LightFunc"), 1, 1);
            auto* on = parameter<U::FBoolProperty>(flash, STR("On"), 0);
            silverfish::weather_reflection::Call play{device.alarm_audio,
                STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
            if (!on || !play.set_bool(STR("bReset"), 0, true)) return false;
            // SoundAlarm also reports an AI noise and schedules a local end.
            // Mirror presentation here and let the host report the actual end.
            device.broken->SetPropertyValueInContainer(alarm, false);
            std::uint8_t args{};
            on->SetPropertyValueInContainer(&args, true);
            alarm->ProcessEvent(flash, &args);
            play.invoke(device.alarm_audio);
            device.power->SetPropertyValueInContainer(alarm, true);
        }
        if (tracked == guest.alarms.end()) guest.alarms.push_back({std::move(name), alarm, level});
        return state(device) == expected;
    }

    bool apply_lamp_break(const Device& device, const Power::State& current, GuestMirror* mirror)
    {
        if (current.lamp == Lamp::broken) return true;
        if (current.lamp != Lamp::intact || !device.broken) return false;
        const auto original_collision = collision_mode(device.hit);
        const auto original_visibility = flag(device.glass, STR("bVisible"));
        const bool gas = device.profile->kind == Kind::gas_lamp;
        auto* original_material = gas ? gas_glass_material(device.mesh) : nullptr;
        auto* invisible = gas ? invisible_glass_material() : nullptr;
        const U::FWeakObjectPtr actor{device.actor}, glass{device.glass}, mesh{device.mesh}, hit{device.hit};
        if (!original_collision || (gas && (!original_material || !invisible)) ||
            !set_power(device, false, false, false) || actor.Get() != device.actor ||
            (gas ? mesh.Get() != device.mesh : glass.Get() != device.glass) || hit.Get() != device.hit) return false;
        const bool hid_glass = gas ? set_gas_glass_material(device.mesh, invisible) : set_visible(device.glass, false);
        if (!hid_glass || !set_collision(device.hit, 0))
        {
            if (gas) set_gas_glass_material(device.mesh, original_material);
            else set_visible(device.glass, original_visibility);
            set_collision(device.hit, *original_collision);
            set_power(device, current.powered, false, false);
            return false;
        }
        if (mirror)
        {
            mirror->projected_break = true;
            mirror->glass_visible = original_visibility;
            mirror->sphere_collision = *original_collision;
            mirror->gas_glass_material = original_material;
        }
        device.broken->SetPropertyValueInContainer(device.actor, true);
        return true;
    }

    bool break_media(const Device& device)
    {
        if (!device.profile->media()) return false;
        if (state(device).lamp == Lamp::broken) return true;
        struct Hit { std::array<double, 3> location; U::UObject* instigator{}; };
        auto* broken = method(device, STR("PropBroken"), 2, sizeof(Hit));
        auto* point = parameter<U::FStructProperty>(broken, STR("HitLoc"), 0);
        if (!point || point->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            !parameter<U::FObjectProperty>(broken, STR("Instigator"), offsetof(Hit, instigator))) return false;
        const U::FWeakObjectPtr actor{device.actor};
        const auto at = device.actor->K2_GetActorLocation();
        Hit args{{at.X(), at.Y(), at.Z()}};
        device.actor->ProcessEvent(broken, &args);
        return actor.Get() == device.actor && state(device).lamp == Lamp::broken;
    }

    std::string_view project(const Power::Seat& seat, const Device& device, Power::State expected, bool cue)
    {
        const auto current = state(device);
        if (device.profile->media() && expected.lamp != Lamp::none)
        {
            // Media actors remain in the level when broken. They have no
            // lamp mirror on which to apply a glass repair or removal.
            if (expected.lamp != Lamp::broken || expected.powered) return "stock_switch_state_unavailable";
            return break_media(device) ? std::string_view{} : "stock_media_break_unverified";
        }
        if ((expected.lamp == Lamp::none) != (current.lamp == Lamp::none) ||
            (expected.lamp >= Lamp::broken && expected.powered)) return "stock_switch_state_unavailable";
        if (device.profile->circuit())
            return project_circuit(device, expected.powered) ? std::string_view{} : "stock_switch_toggle_unverified";
        if (device.profile->linked_light())
            return project_linked_light(device, expected) ? std::string_view{} : "stock_linked_light_unverified";
        if (device.profile->alarm())
            return project_alarm(seat, device, expected) ? std::string_view{} : "stock_alarm_unverified";
        switch (device.profile->kind)
        {
        case Kind::music_box:
            // Its stock interaction winds the mechanism and starts/fades the
            // embedded sound. Do not route through the TV media player.
            return current.powered == expected.powered ||
                (live(seat.pawn) && settle_stock_control(device, seat.pawn, expected.powered))
                ? std::string_view{} : "stock_switch_toggle_unverified";
        case Kind::branch:
            device.power->SetPropertyValueInContainer(device.actor, expected.powered);
            return {};
        case Kind::generator:
            return project_generator(device, expected.powered) ? std::string_view{} : "stock_switch_generator_unverified";
        case Kind::door_latch:
            // Guests can preview and receive the linked door's lock state
            // without invoking the latch's AddToSaveState path.
            if (expected.powered && flag(device.latch_door, STR("LockBroken"))) return "stock_switch_latch_broken";
            device.power->SetPropertyValueInContainer(device.latch_door, expected.powered);
            return {};
        default:
            break;
        }
        auto* mirror = device.profile->flame() ? guest_mirror(seat, device) : nullptr;
        if (device.profile->flame() && !mirror) return "stock_switch_scope_unavailable";
        if (expected.lamp < Lamp::broken && (current.lamp == Lamp::broken || (mirror && mirror->retired)))
            return "stock_switch_lamp_broken";
        if (mirror && flag(device.hit, STR("bGenerateOverlapEvents")))
        {
            if (!set_overlap(device.hit, false)) return "stock_switch_overlap_unverified";
            mirror->overlap_suppressed = true;
        }
        if (expected.lamp < Lamp::broken)
            return set_power(device, expected.powered, false, cue) ? std::string_view{} : "stock_switch_toggle_unverified";
        if (mirror->retired) return {};
        if (!apply_lamp_break(device, current, mirror)) return "stock_switch_lamp_break_unverified";
        if (expected.lamp == Lamp::removed)
        {
            mirror->hidden = flag(device.actor, STR("bHidden"));
            mirror->collision = device.actor->GetActorEnableCollision();
            device.actor->SetActorHiddenInGame(true);
            device.actor->SetActorEnableCollision(false);
            if (!flag(device.actor, STR("bHidden")) || device.actor->GetActorEnableCollision())
            {
                device.actor->SetActorHiddenInGame(mirror->hidden);
                device.actor->SetActorEnableCollision(mirror->collision);
                return "stock_switch_lamp_removal_unverified";
            }
            mirror->retired = true;
        }
        return {};
    }

    void enroll(const Device& device)
    {
        auto* actor = device.actor;
        if (std::ranges::any_of(host.entries, [actor](const auto& entry) { return entry.actor.Get() == actor; }))
            return;
        auto name = RC::to_utf8_string(actor->GetFullName());
        if (actor_path(name).empty()) return;
        const auto previous = std::ranges::find(host.entries, name, &Enrollment::name);
        if (previous != host.entries.end())
        {
            const bool restore_break = previous->profile == device.profile && previous->break_confirmed;
            *previous = Enrollment{.actor = actor, .level = actor->GetLevel(), .profile = device.profile,
                .name = std::move(name), .break_confirmed = restore_break, .restore_break = restore_break};
        }
        else if (host.entries.size() < max_actors)
            host.entries.push_back({actor, actor->GetLevel(), device.profile, std::move(name), {}});
    }

    void discover(const Power::Seat& seat, const Clock::time_point now)
    {
        if (now < host.discover_at) return;
        const auto& kind = profiles[host.next_profile];
        host.next_profile = (host.next_profile + 1) % profiles.size();
        // Discover light endpoints from the authored controls. Unwired lights
        // and their ambient flicker do not need a power stream.
        while (profiles[host.next_profile].linked_light())
            host.next_profile = (host.next_profile + 1) % profiles.size();
        host.discover_at = now + (host.next_profile ? std::chrono::milliseconds{100} : std::chrono::seconds{2});
        auto* base = find<U::UClass>(kind.type);
        if (!base) return;
        std::vector<U::AActor*> found;
        U::UGameplayStatics::GetAllActorsOfClass(seat.world, base, found);
        for (auto* actor : found)
        {
            const auto* exact = profile(actor);
            if (exact != &kind) continue;
            if (const auto device = qualify(seat, actor, exact))
            {
                enroll(*device);
                visit_wired_endpoints(seat, *device, enroll);
            }
        }
    }
}

namespace silverfish::native_stock_power
{
    bool uses_stock_interaction(U::UObject* actor, U::UFunction* function)
    {
        const auto* kind = profile(actor);
        return kind && function && stock_interaction(actor, *kind) == function;
    }

    bool media_filename(std::string_view filename)
    {
        if (filename.empty() || filename.size() > 128 || filename.front() == '.' || filename.front() == ' ' ||
            filename.find_first_of("\\/:*?\"<>|") != std::string_view::npos ||
            std::ranges::any_of(filename, [](unsigned char value) { return value < 32 || value == 127; }))
            return false;
        const auto extension = filename.rfind('.');
        if (extension == std::string_view::npos) return false;
        const auto suffix = filename.substr(extension);
        if (suffix != ".wav" && suffix != ".mov" && suffix != ".mp4") return false;
        const auto stem = filename.substr(0, filename.find('.'));
        std::string device{stem.substr(0, stem.find_last_not_of(' ') + 1)};
        std::ranges::transform(device, device.begin(), [](char c) {
            return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        });
        return device != "CON" && device != "PRN" && device != "AUX" && device != "NUL" &&
            device != "CONIN$" && device != "CONOUT$" &&
            !(device.starts_with("COM") && device.size() == 4) &&
            !(device.starts_with("LPT") && device.size() == 4);
    }

    void record_destroyed_lamp(U::AActor* actor)
    {
        if (!U::IsInGameThreadRaw() || !host.world.Get() || !live(host.pawn.Get()) || !live(host.save.Get()) ||
            !live(actor) || !actor->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* level = actor->GetLevel();
        if (actor->GetOuterPrivate() != level || !visible_level(level, static_cast<U::UWorld*>(host.world.Get())))
            return;
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        if (!role || role->GetPropertyValueInContainer(actor) != 3) return;
        const auto* kind = profile(actor);
        if (!kind || !kind->breakable_lamp()) return;

        // Destruction can precede the first device scan of a visible level.
        auto name = RC::to_utf8_string(actor->GetFullName());
        if (actor_path(name).empty()) return;
        const auto previous = std::ranges::find(host.entries, name, &Enrollment::name);
        if (previous != host.entries.end())
        {
            previous->actor.Reset();
            previous->level = level;
            previous->break_confirmed = previous->restore_break = false;
            previous->removal_pending = true;
        }
        else if (host.entries.size() < max_actors)
            host.entries.push_back({.level = level, .profile = kind, .name = std::move(name), .removal_pending = true});
    }

    std::optional<bool> capture_press(const Seat& seat, U::UObject* hit)
    {
        if (!seat.server || !live(hit)) return {};
        if (valve::input_target(seat, hit)) return true;
        auto* actor = hit->GetOuterPrivate();
        const auto* kind = profile(actor);
        if (!kind || !native_stock_door::qualified_seat(seat)) return {};
        const auto device = qualify(seat, actor, kind);
        if (!device || !device->hit || (hit != device->hit && hit != device->mesh) ||
            !stock_interaction(actor, *kind)) return {};
        const auto current = state(*device);
        const bool focused = flag(seat.pawn, STR("CanInteract")) &&
            object(seat.pawn, STR("InteractionTarget_Component")) == hit;
        if (kind->kind == Kind::door_latch)
        {
            // The latch's stock focus is its knob. Its placed root can be
            // farther away and does not constrain the stock interaction.
            if (hit != device->hit || !focused ||
                !latch_can_toggle(*device)) return {};
            return !current.powered;
        }
        // Stock media uses the focused Box, including a screen mounted past
        // the actor origin. Keep the range check for programmatic lamp focus.
        if (kind->media() ? !focused : !native_interaction_input::guest_interaction_in_reach(seat.pawn, actor, hit))
            return {};
        if (kind->kind == Kind::generator && current.powered) return {};
        if (current.lamp == Lamp::broken) return {};
        if (kind->flame() && kind->kind != Kind::gas_lamp)
            return current.powered ? std::optional{false} : std::nullopt;
        return !current.powered;
    }

    U::UObject* capture_ignition(const Seat& seat, U::UObject* actor, U::UFunction* function, const void* parameters)
    {
        if (!seat.server || !function || !parameters || function->GetFName() != U::FName{STR("SetOnFire")})
            return nullptr;
        const auto* kind = profile(actor);
        if (!kind || !kind->flame() || !native_stock_door::qualified_seat(seat)) return nullptr;
        const auto device = qualify(seat, actor, kind);
        if (!device || method(*device, STR("SetOnFire"), 3, 2 * sizeof(double) + sizeof(void*)) != function)
            return nullptr;
        const auto current = state(*device);
        if (current.powered || current.lamp == Lamp::broken) return nullptr;
        auto* duration = parameter<U::FDoubleProperty>(function, STR("Durration"), 0);
        auto* strength = parameter<U::FDoubleProperty>(function, STR("IgnitionStrength"), sizeof(double));
        auto* instigator = parameter<U::FObjectProperty>(function, STR("Instigator"), 2 * sizeof(double));
        if (!duration || !strength || !instigator ||
            instigator->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Pawn")) ||
            instigator->GetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(parameters)) != seat.pawn)
            return nullptr;
        const auto seconds = duration->GetPropertyValueInContainer(parameters);
        const auto force = strength->GetPropertyValueInContainer(parameters);
        return std::isfinite(seconds) && seconds > 0 && std::isfinite(force) && force > 0 ? device->hit : nullptr;
    }

    U::UObject* lantern_focus(const Seat& seat, U::UObject* looked_at)
    {
        const auto* kind = profile(looked_at);
        if (!seat.server || !kind || kind->kind != Kind::lantern || !native_stock_door::qualified_seat(seat)) return nullptr;
        const auto lamp = qualify(seat, looked_at, kind);
        return lamp && state(*lamp).powered ? lamp->mesh : nullptr;
    }

    std::optional<LocalOutcome> from_press(const Seat& seat, const native_interaction_input::ResidentPress& press)
    {
        if (!seat.server || !press.desired_power || press.pawn != seat.pawn || !live(press.component) ||
            !native_stock_door::qualified_seat(seat)) return {};
        if (*press.desired_power && valve::input_target(seat, press.component))
        {
            valve::project(seat, false);
            return LocalOutcome{std::string{valve::actor_name}, {true}, false};
        }
        auto* actor = press.component->GetOuterPrivate();
        const auto device = qualify(seat, actor, profile(actor));
        if (!device || !device->hit || (press.component != device->mesh && press.component != device->hit)) return {};
        auto name = RC::to_utf8_string(actor->GetFullName());
        if (actor_path(name).empty()) return {};
        const auto current = state(*device);
        if (*press.desired_power && device->profile->kind == Kind::interlock)
        {
            const auto has_power = interlock_has_power(*device);
            if (has_power != true)
            {
                // Run the stock local refusal when the exact control read an unpowered branch.
                // The host can still accept the press if its branch changed before this snapshot.
                if (has_power == false && !current.powered)
                    press_stock_control(*device, seat.pawn);
                return LocalOutcome{std::move(name), {true}, false, streamed_actor(seat, *device)};
            }
        }
        if (current.lamp == Lamp::broken ||
            !project(seat, *device, {*press.desired_power, current.lamp}, true).empty()) return {};
        LocalOutcome outcome{std::move(name), state(*device), true, streamed_actor(seat, *device)};
        outcome.linked_door = device->latch_door != nullptr;
        if (device->profile->circuit() && device->profile->kind != Kind::interlock)
            outcome.lights = preview_wired_lights(seat, *device, *press.desired_power);
        return outcome;
    }

    void observe_host(const Seat& seat,
        const std::function<bool(std::string_view, const std::optional<State>&, bool retain_device)>& publish,
        const std::function<std::optional<State>(std::string_view)>& retained_power)
    {
        if (!U::IsInGameThreadRaw() || seat.server || !live(seat.world)) return;
        const auto now = Clock::now();
        if (matches(seat, host) && now < host.observe_at) return;
        if (!native_stock_door::qualified_seat(seat))
        {
            host = {};
            return;
        }
        if (!matches(seat, host))
        {
            host = {};
            host.world = seat.world;
            host.pawn = seat.pawn;
            host.save = seat.save;
        }
        host.observe_at = now + std::chrono::milliseconds{50};
        discover(seat, now);
        const auto publish_switch = [&](std::string_view name, std::optional<bool> current, std::optional<bool>& previous) {
            if (current == previous) return;
            const auto state = current ? std::optional{State{*current}} : std::nullopt;
            if (publish(name, state, false)) previous = current;
        };
        terminal::observe_lab_terminal(seat.world, seat.pawn, seat.save, false);
        publish_switch(terminal::lab_terminal_actor, terminal::lab_terminal_power(seat.world), host.terminal_power);
        publish_switch(valve::actor_name, valve::observe_host(seat), host.flood_control_closed);
        if (host.entries.empty()) return;
        bool prune{};
        for (std::size_t count = 0; count < std::min(host.entries.size(), std::size_t{24}); ++count)
        {
            auto& entry = host.entries[host.next_entry];
            host.next_entry = (host.next_entry + 1) % host.entries.size();
            auto* level = entry.level.Get();
            auto* actor = entry.actor.Get();
            std::optional<State> current;
            const bool visible = visible_level(level, seat.world);
            if (!visible)
            {
                if (entry.break_confirmed) entry.restore_break = true;
                entry.restoring_media.reset();
            }
            if (entry.removal_pending)
                current = State{false, Lamp::removed};
            else if (visible)
            {
                if (const auto device = qualify(seat, actor, entry.profile, level))
                {
                    // A streamed level can recreate its authored lamp with intact
                    // glass. Restore the confirmed break before publishing that actor.
                    if (entry.restore_break)
                    {
                        if (entry.profile->media() ? !break_media(*device) :
                            !apply_lamp_break(*device, state(*device), nullptr)) continue;
                        entry.restore_break = false;
                    }
                    auto settled = observed_state(*device);
                    entry.break_confirmed = (entry.profile->breakable_lamp() || entry.profile->media()) &&
                        settled.lamp == Lamp::broken;
                    entry.retain_power = can_retain_power(*device);
                    const auto retained = entry.retain_power && settled.lamp < Lamp::broken
                        ? retained_power(entry.name) : std::nullopt;
                    if (retained && (!entry.restoring_media || settled.powered == retained->powered))
                    {
                        // Publish the settled device after the retained state has reached the stock actor.
                        const U::FWeakObjectPtr occurrence{actor};
                        if (!set_power(*device, retained->powered, true, false) || occurrence.Get() != actor ||
                            !resume_host_media(seat, *device, entry, *retained, now) || occurrence.Get() != actor) continue;
                        settled = observed_state(*device);
                    }
                    entry.restoring_media.reset();
                    if (!settled.media.empty())
                    {
                        const bool same = entry.published && entry.published->media == settled.media;
                        const auto previous = same ? entry.published->media_origin_ms :
                            retained && retained->media == settled.media ? retained->media_origin_ms : 0;
                        if (!same || now >= entry.media_sample_at)
                        {
                            entry.media_sample_at = now + std::chrono::seconds{2};
                            settled.media_origin_ms = media_origin(media_player(actor, media_directory(*device)), previous);
                        }
                        else settled.media_origin_ms = previous;
                    }
                    if (!entry.profile->linked_light() || settled.lamp == Lamp::broken ||
                        !flag(actor, STR("Flickering"))) current = settled;
                    // Most containers never sound an alarm during a visit.
                    if (entry.profile->kind == Kind::container_alarm && !entry.published &&
                        !settled.powered && settled.lamp == Lamp::intact) current.reset();
                }
                else if (entry.profile->breakable_lamp() && (!live(actor) || flag(actor, STR("bActorIsBeingDestroyed"))))
                {
                    if (entry.restore_break) continue;
                    entry.break_confirmed = false;
                    current = State{false, Lamp::removed};
                }
            }
            const bool retain_device = !visible && entry.published &&
                (entry.retain_power || entry.published->lamp >= Lamp::broken);
            if (current != entry.published && publish(entry.name, current, retain_device))
                entry.published = std::move(current);
            if (entry.removal_pending && entry.published && entry.published->lamp == Lamp::removed)
                entry.removal_pending = false;
            prune |= !live(level) || (!entry.profile->breakable_lamp() && !live(actor));
        }
        if (prune)
        {
            std::erase_if(host.entries, [](const auto& entry) {
                return !entry.published && !entry.break_confirmed && !entry.removal_pending && (!live(entry.level.Get()) ||
                    (!entry.profile->breakable_lamp() && !live(entry.actor.Get())));
            });
            host.next_entry = host.entries.empty() ? 0 : host.next_entry % host.entries.size();
        }
    }

    std::optional<State> read(const Seat& seat, std::string_view actor, std::string_view* reason)
    {
        if (reason) *reason = "stock_switch_scope_unavailable";
        if (!native_stock_door::qualified_seat(seat)) return {};
        if (actor == terminal::lab_terminal_actor)
        {
            const auto current = terminal::lab_terminal_power(seat.world);
            return current ? std::optional{State{*current}} : std::nullopt;
        }
        if (actor == valve::actor_name)
        {
            const auto closed = valve::observe_host(seat);
            return closed ? std::optional{State{*closed}} : std::nullopt;
        }
        const auto device = locate(seat, actor, reason);
        if (!device) return {};
        const auto current = observed_state(*device);
        if (seat.server && matches(seat, guest))
        {
            const auto mirror = std::ranges::find_if(guest.entries,
                [&](const auto& entry) { return entry.actor.Get() == device->actor; });
            if (mirror != guest.entries.end() && mirror->retired) return State{false, Lamp::removed};
        }
        if (seat.server && device->light && !device->alarm && current.lamp < Lamp::broken &&
            flag(device->light, STR("bVisible")) != current.powered)
        {
            if (reason) *reason = "stock_switch_light_state_unavailable";
            return {};
        }
        return current;
    }

    static Result finish_control(const Seat& seat, std::string_view actor, const Device& device)
    {
        if (device.latch_door && state(device).powered)
            silverfish::native_loot_crate_input::observe_latch_relock(seat.world, device.latch_door);
        auto current = observed_state(device);
        if (matches(seat, host))
        {
            auto* level = device.actor->GetLevel();
            auto existing = std::ranges::find(host.entries, actor, &Enrollment::name);
            if (!current.media.empty())
            {
                const auto previous = existing != host.entries.end() && existing->actor.Get() == device.actor &&
                    existing->published && existing->published->media == current.media
                    ? existing->published->media_origin_ms : 0;
                current.media_origin_ms = media_origin(media_player(device.actor, media_directory(device)), previous);
            }
            // The interaction receipt can publish a device before its next discovery pass.
            Enrollment observed{device.actor, level, device.profile, std::string{actor}, current};
            if (current.media_origin_ms) observed.media_sample_at = Clock::now() + std::chrono::seconds{2};
            observed.retain_power = can_retain_power(device);
            if (existing != host.entries.end()) *existing = std::move(observed);
            else if (host.entries.size() < max_actors) host.entries.push_back(std::move(observed));
        }
        return {std::move(current), {}};
    }

    Result confirm_latch(const Seat& seat, std::string_view actor, bool desired, U::UObject* latch, U::UObject* door)
    {
        if (!latch || !door || !native_stock_door::qualified_seat(seat))
            return {{}, "stock_switch_scope_unavailable"};
        const auto device = locate(seat, actor);
        if (!device || device->actor != latch || device->latch_door != door)
            return {{}, "stock_switch_unavailable"};
        if (state(*device).powered != desired)
            return {{}, "stock_switch_latch_pending", latch, door};
        return finish_control(seat, actor, *device);
    }

    Result dispatch(const Seat& seat, U::UObject* guest_pawn, U::UObject* guest_save, std::string_view actor, bool desired)
    {
        if (!native_stock_door::qualified_guest(seat, guest_pawn, guest_save))
            return {{}, "stock_switch_guest_unavailable"};
        if (actor == terminal::lab_terminal_actor)
            return terminal::apply_lab_terminal_power(seat.world, desired, false)
                ? Result{State{desired}, {}} : Result{{}, "stock_switch_lab_terminal_unavailable"};
        if (actor == valve::actor_name)
            return desired && valve::close(seat, guest_pawn)
                ? Result{State{true}, {}} : Result{{}, "stock_switch_subway_valve_objective_unavailable"};
        const auto device = locate(seat, actor);
        if (!device) return {{}, "stock_switch_unavailable"};
        if (!device->hit) return {{}, "stock_switch_not_interactive"};
        if (state(*device).lamp == Lamp::broken) return {{}, "stock_switch_lamp_broken"};
        const auto kind = device->profile->kind;
        if (kind == Kind::generator && !desired) return {{}, "stock_switch_generator_cannot_toggle_off"};
        if (kind == Kind::interlock && desired && !state(*device).powered && interlock_has_power(*device) == false)
            return {{}, "stock_switch_requires_power"};
        const U::FWeakObjectPtr occurrence{device->actor};
        const bool applied = kind == Kind::door_latch ? press_latch(seat.world, *device, guest_pawn, desired)
            : (device->profile->circuit() || kind == Kind::generator || kind == Kind::television || kind == Kind::music_box)
                ? settle_stock_control(*device, guest_pawn, desired)
            : set_power(*device, desired, true, false);
        if (!applied || occurrence.Get() != device->actor) return {{}, "stock_switch_toggle_unverified"};
        // DoorLatch_BP writes Locked after the knob animation, not during the press.
        if (kind == Kind::door_latch && state(*device).powered != desired)
            return {{}, "stock_switch_latch_pending", device->actor, device->latch_door};
        return finish_control(seat, actor, *device);
    }

    Projection apply(const Seat& seat, std::string_view actor, const State& expected, std::uint64_t version,
                     std::optional<std::uint64_t> media_position_ms,
                     const std::function<std::optional<bool>(U::UObject*)>& prepare)
    {
        if (!seat.server || !native_stock_door::qualified_seat(seat)) return Projection::deferred;
        const bool lab_terminal = actor == terminal::lab_terminal_actor;
        const bool flood_valve = actor == valve::actor_name;
        std::string_view reason;
        const auto device = lab_terminal || flood_valve ? std::nullopt : locate(seat, actor, &reason);
        if (!device && !lab_terminal && !flood_valve)
            return reason == "stock_switch_actor_identity_unavailable" || reason == "stock_switch_actor_level_unavailable"
                ? Projection::unavailable : Projection::deferred;
        const auto motion = prepare(device ? streamed_actor(seat, *device) : nullptr);
        if (!motion) return Projection::deferred;
        if (lab_terminal)
            return expected.lamp == Lamp::none && terminal::apply_lab_terminal_power(seat.world, expected.powered, true)
                ? Projection::applied : Projection::deferred;
        if (flood_valve)
            return expected.lamp == Lamp::none && valve::project(seat, expected.powered)
                ? Projection::applied : Projection::deferred;
        if (device->profile->kind == Kind::scripted_door)
            return expected.lamp == Lamp::none && project_scripted_door(seat, *device, expected.powered, *motion)
                ? Projection::applied : Projection::deferred;
        if (device->profile->breakable_lamp() && (expected.lamp == Lamp::intact || expected.lamp == Lamp::broken) &&
            matches(seat, guest))
        {
            const auto mirror = std::ranges::find_if(guest.entries, [&](const auto& entry) {
                return entry.actor.Get() == device->actor && entry.level.Get() == device->actor->GetLevel() &&
                    entry.sphere.Get() == device->hit;
            });
            // A host can reload a streamed lamp while the guest still has its old occurrence.
            if (mirror != guest.entries.end() &&
                (!restore_mirrored_visibility(*mirror, device->actor) ||
                 (expected.lamp == Lamp::intact && !restore_mirrored_glass(*mirror, device->actor, device->hit,
                     device->mesh, device->glass, device->broken))))
                return Projection::deferred;
        }
        if (!project(seat, *device, expected, false).empty()) return Projection::deferred;
        if (device->profile->media())
            project_media(seat, *device, actor, expected, version, media_position_ms);
        return Projection::applied;
    }

    void maintain_guest(const Seat& seat)
    {
        if (!seat.server || !matches(seat, guest)) return;
        if (!guest.media.empty()) maintain_media(seat);
        if (guest.garages.empty()) return;
        const auto now = game_seconds(seat.world);
        std::erase_if(guest.garages, [&](const auto& motion) {
            const auto visible = visible_level(motion.level.Get(), seat.world);
            const auto arrived = visible ? door::owned_component_arrived(motion.door_actor.Get(), motion.panel.Get(),
                motion.destination) : std::nullopt;
            if (arrived == false && now && *now < motion.deadline) return false;
            finish_garage_audio(motion, seat.world, arrived == true);
            return true;
        });
    }

    bool retire_presentation(const Seat& seat, std::string_view actor)
    {
        if (!U::IsInGameThreadRaw() || !seat.server || !matches(seat, guest)) return true;
        std::erase_if(guest.media, [&](const auto& entry) { return entry.actor == actor; });
        const auto motion = std::ranges::find(guest.garages, actor, &GarageAudio::actor);
        if (motion != guest.garages.end())
        {
            finish_garage_audio(*motion, seat.world, false);
            guest.garages.erase(motion);
        }
        const auto entry = std::ranges::find(guest.alarms, actor, &GuestAlarm::actor);
        if (entry == guest.alarms.end()) return true;
        if (!stop_alarm(*entry, seat.world)) return false;
        guest.alarms.erase(entry);
        return true;
    }

    void clear_scope()
    {
        if (!U::IsInGameThreadRaw()) return;
        terminal::observe_lab_terminal(nullptr, nullptr, nullptr, false);
        valve::clear();
        host = {};
        release_guest();
    }
}
