// Included only in the private stock door proof translation unit.
#include "weather_reflection.hpp"

namespace
{
    namespace stream_fields = silverfish::weather_reflection;
    constexpr auto dock_stream_class = STR("/Script/Engine.LevelStreamingDynamic");
    constexpr auto dock_stream_package = STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P");

    enum class DockStreamTarget { visible, hidden, unloaded };

    struct DockDoorStream
    {
        U::FWeakObjectPtr world, driver, stream;
        DockStreamTarget target = DockStreamTarget::visible;

        bool current(const Seat& seat) const
        {
            return world.Get() == seat.world.Get() && driver.Get() == seat.driver.Get();
        }
    };

    std::optional<DockDoorStream> dock_door_stream;

    struct DockStreamStrings
    {
        U::FStrProperty& package;
        U::FStrProperty& instance;
        void* data;

        DockStreamStrings(U::FStrProperty& package, U::FStrProperty& instance, void* data)
            : package(package), instance(instance), data(data)
        {
            package.InitializeValue_InContainer(data);
            instance.InitializeValue_InContainer(data);
        }

        ~DockStreamStrings()
        {
            instance.DestroyValue_InContainer(data);
            package.DestroyValue_InContainer(data);
        }
    };

    U::UObject* load_proof_level(U::UObject* world, const U::TCHAR* package_name, const U::TCHAR* instance_name,
        FixtureVector location = {50000., 50000., 8000.})
    {
        auto* api = find<U::UObject>(STR("/Script/Engine.Default__LevelStreamingDynamic"));
        // Exact Steam UE 5.4 native signature from the stock reflection dump.
        stream_fields::Call call{
            api, STR("/Script/Engine.LevelStreamingDynamic:LoadLevelInstance"), 9, 0x78, true};
        auto* package = call.param<U::FStrProperty>(STR("LevelName"), 0x08, sizeof(U::FString));
        auto* instance = call.param<U::FStrProperty>(STR("OptionalLevelNameOverride"), 0x50, sizeof(U::FString));
        auto* success = call.param<U::FBoolProperty>(STR("bOutSuccess"), 0x48, 1);
        auto* custom = call.param<U::FClassProperty>(STR("OptionalLevelStreamingClass"), 0x60, sizeof(void*));
        auto* type = find<U::UClass>(dock_stream_class);
        if (!package || !instance || !success || !success->HasAnyPropertyFlags(U::CPF_OutParm) ||
            !custom || !type || custom->GetMetaClass().Get() != type ||
            !call.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !call.structure(STR("Location"), 0x18, sizeof(FixtureVector), STR("/Script/CoreUObject.Vector")) ||
            !call.structure(STR("Rotation"), 0x30, sizeof(FixtureVector), STR("/Script/CoreUObject.Rotator")) ||
            !call.set_bool(STR("bLoadAsTempPackage"), 0x68, false) ||
            !call.object(STR("ReturnValue"), 0x70, dock_stream_class, true)) return nullptr;
        DockStreamStrings strings{*package, *instance, call.data.data()};
        *package->ContainerPtrToValuePtr<U::FString>(call.data.data()) = U::FString{package_name};
        *instance->ContainerPtrToValuePtr<U::FString>(call.data.data()) = U::FString{instance_name};
        call.copy_at(0, world);
        call.copy_at(0x18, location);
        call.copy_at(0x30, FixtureVector{});
        call.invoke(api);
        auto* stream = call.output(0x70);
        return success->GetPropertyValueInContainer(call.data.data()) && exact(stream, dock_stream_class) &&
            stream->GetOuterPrivate() == world ? stream : nullptr;
    }

    struct DockStreamReadback
    {
        bool loaded, visible;
        U::UObject* level;
    };

    std::optional<DockStreamReadback> read_dock_door_stream(U::UObject* stream)
    {
        const auto loaded = stream_fields::read_bool(stream, STR("/Script/Engine.LevelStreaming:IsLevelLoaded"));
        const auto visible = stream_fields::read_bool(stream, STR("/Script/Engine.LevelStreaming:IsLevelVisible"));
        stream_fields::Call level{stream, STR("/Script/Engine.LevelStreaming:GetLoadedLevel"), 1, sizeof(void*)};
        if (!loaded || !visible || !level.object(STR("ReturnValue"), 0, STR("/Script/Engine.Level"), true)) return {};
        level.invoke(stream);
        return DockStreamReadback{*loaded, *visible, level.output(0)};
    }

    U::UObject* exact_dock_stream_door(U::UObject* level)
    {
        if (!exact(level, STR("/Script/Engine.Level")) || !bool_field(level, STR("bIsVisible"), true)) return nullptr;
        const auto level_path = level->GetPathName();
        if (level_path.find(STR("/CoopDoorSublevel.")) == RC::StringType::npos ||
            !level_path.ends_with(STR(":PersistentLevel"))) return nullptr;
        const auto path = level_path + STR(".Door_Bars_01_BP_C_1");
        auto* door = find<U::AActor>(path.c_str());
        static const U::FName class_name{STR("Door_Bars_01_BP_C")};
        if (!live(door) || door->GetClassPrivate()->GetFName() != class_name || door->GetOuterPrivate() != level ||
            door->GetLevel() != level || !door->HasAnyFlags(U::RF_WasLoaded)) return nullptr;
        auto* knob = object_field(door, STR("Box_Knob"));
        return exact(knob, STR("/Script/Engine.BoxComponent")) && stream_fields::owner(knob) == door ? door : nullptr;
    }

    U::UObject* stock_streamed_door_actor(const Seat& seat)
    {
        if (!dock_door_stream || !dock_door_stream->current(seat)) return nullptr;
        auto* stream = dock_door_stream->stream.Get();
        if (!exact(stream, dock_stream_class) || stream->GetOuterPrivate() != seat.world.Get()) return nullptr;
        const auto read = read_dock_door_stream(stream);
        return read && read->loaded && read->visible ? exact_dock_stream_door(read->level) : nullptr;
    }

    std::string stock_streamed_door_setup(const Seat& seat, std::string_view operation)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        if (!live(world) || !live(seat.driver.Get()) || session::world_package(world) != stock_overlaps[1].map)
            return "streamed_door_wrong_playable_world";
        if (operation == "load")
        {
            if (dock_door_stream && dock_door_stream->current(seat)) return "streamed_door_already_requested";
            auto* stream = load_proof_level(world, dock_stream_package, STR("CoopDoorSublevel"));
            if (!stream) return "streamed_door_load_unavailable";
            dock_door_stream.emplace(DockDoorStream{seat.world, seat.driver, U::FWeakObjectPtr{stream}});
            return "streamed-door-loading";
        }
        if (!dock_door_stream || !dock_door_stream->current(seat)) return "streamed_door_scope_unavailable";
        auto& state = *dock_door_stream;
        auto* stream = state.stream.Get();
        if (operation == "loaded" && !stream && state.target == DockStreamTarget::unloaded)
            return "streamed-door-unloaded";
        if (!exact(stream, dock_stream_class) || stream->GetOuterPrivate() != world)
            return "streamed_door_stream_unavailable";
        if (operation == "loaded")
        {
            const auto read = read_dock_door_stream(stream);
            if (!read) return "streamed_door_readback_unavailable";
            if (state.target == DockStreamTarget::unloaded && !read->loaded && !read->visible && !read->level)
                return "streamed-door-unloaded";
            if (state.target == DockStreamTarget::hidden && read->loaded && !read->visible &&
                exact(read->level, STR("/Script/Engine.Level")) && bool_field(read->level, STR("bIsVisible"), false))
                return "streamed-door-hidden";
            if (state.target == DockStreamTarget::visible && read->loaded && read->visible)
            {
                auto* door = exact_dock_stream_door(read->level);
                return door ? "streamed-door-visible\t" + RC::to_utf8_string(door->GetFullName())
                            : "streamed_door_exact_actor_unavailable";
            }
            return "streamed-door-waiting";
        }
        if (operation != "show" && operation != "hide" && operation != "unload") return "streamed_door_unknown_operation";
        if (state.target == DockStreamTarget::unloaded)
            return operation == "unload" ? "streamed-door-unload-queued" : "streamed_door_unload_already_requested";
        const bool show = operation == "show";
        const bool unload = operation == "unload";
        stream_fields::Call visibility{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
        stream_fields::Call loading{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
        if (!visibility.set_bool(STR("bInShouldBeVisible"), 0, show) ||
            (unload && !loading.set_bool(STR("bInShouldBeLoaded"), 0, false))) return "streamed_door_setter_unavailable";
        visibility.invoke(stream);
        if (unload) loading.invoke(stream);
        state.target = unload ? DockStreamTarget::unloaded : show ? DockStreamTarget::visible : DockStreamTarget::hidden;
        return "streamed-door-" + std::string(operation) + "-queued";
    }
}
