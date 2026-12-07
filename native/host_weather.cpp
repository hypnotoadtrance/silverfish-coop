#include "host_weather.hpp"

#include "interaction_input.hpp"
#include "session_observation.hpp"
#include "storm_ambience_stock.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaUObject.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>

namespace weather = silverfish::native_host_weather;

namespace
{
    namespace U = RC::Unreal;
    namespace H = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Vector = std::array<double, 3>;
    using Color = std::array<float, 4>;
    using Clock = std::chrono::steady_clock;
    using weather::Profile;

#include "authored_world_view.inc"

    constexpr auto day_class = STR("/Game/Classes/Actors/DayCycle_SunControler_BP.DayCycle_SunControler_BP_C");
    constexpr auto sky_class = STR("/Game/Assets/StaticMeshes/Mesh_SkyBox/BP_Sky_Sphere_Custom.BP_Sky_Sphere_Custom_C");
    constexpr auto fog_class = STR("/Script/Engine.ExponentialHeightFog");
    constexpr auto cloud_class = STR("/Script/Engine.VolumetricCloud");
    constexpr auto mid_class = STR("/Script/Engine.MaterialInstanceDynamic");
    constexpr auto cloud_material = STR("/Game/Assets/Materials/Mat_Misc/m_SimpleVolumetricCloud_Stormy.m_SimpleVolumetricCloud_Stormy");
    constexpr auto rain_class = STR("/Game/Classes/Actors/Rain_BP.Rain_BP_C");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");

    constexpr auto vector_path = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_path = STR("/Script/CoreUObject.Rotator");
    constexpr auto color_path = STR("/Script/CoreUObject.LinearColor");
    constexpr std::array vector_axes{STR("X"), STR("Y"), STR("Z")};
    constexpr std::array rotator_axes{STR("Pitch"), STR("Yaw"), STR("Roll")};
    constexpr std::array color_axes{STR("R"), STR("G"), STR("B"), STR("A")};

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
    }

    template <typename T>
    T* field(U::UStruct* type, const U::TCHAR* name)
    {
        auto* property = type ? U::CastField<T>(type->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        return object ? field<T>(object->GetClassPrivate(), name) : nullptr;
    }

    bool live(U::UObject* object)
    {
        constexpr auto discarded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(discarded) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        if (!live(object)) return false;
        auto* type = find<U::UClass>(path);
        return type && object->GetClassPrivate() == type;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    std::optional<bool> boolean(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property ? std::optional{property->GetPropertyValueInContainer(object)} : std::nullopt;
    }

    std::optional<double> bounded(double value, double low, double high)
    {
        return std::isfinite(value) && value >= low && value <= high ? std::optional{value} : std::nullopt;
    }

    std::optional<double> scalar(U::UObject* object, const U::TCHAR* name, double low, double high)
    {
        if (auto* property = field<U::FFloatProperty>(object, name))
            return bounded(property->GetPropertyValueInContainer(object), low, high);
        if (auto* property = field<U::FDoubleProperty>(object, name))
            return bounded(property->GetPropertyValueInContainer(object), low, high);
        return {};
    }

    template <typename Element, typename Property, std::size_t Size>
    std::optional<std::array<Element, Size>> struct_value(U::FStructProperty* property, const void* data,
        const U::TCHAR* path, const std::array<const U::TCHAR*, Size>& names)
    {
        std::array<Element, Size> result{};
        auto* type = property ? property->GetStruct().Get() : nullptr;
        if (!type || type != find<U::UScriptStruct>(path) || property->GetSize() != sizeof(result)) return {};
        for (std::size_t index = 0; index < names.size(); ++index)
        {
            auto* axis = field<Property>(type, names[index]);
            if (!axis || axis->GetOffset_Internal() != index * sizeof(Element)) return {};
        }
        std::memcpy(result.data(), property->ContainerPtrToValuePtr<void>(data), sizeof(result));
        return result;
    }

    struct NativeRead
    {
        U::UFunction* function;
        alignas(16) std::array<std::byte, 48> arguments{};

        NativeRead(U::UObject* object, const U::TCHAR* name, int count) : function(nullptr)
        {
            // Every caller has already certified the exact stock target class.
            const U::FName function_name{name, U::FNAME_Find};
            auto* stock = function_name.IsNone() ? nullptr : object->GetClassPrivate()->GetFunctionByNameInChain(function_name);
            if (live(stock) && stock->HasAnyFunctionFlags(U::FUNC_Native) && !stock->HasAnyFunctionFlags(U::FUNC_Static) &&
                stock->GetNumParms() == count && stock->GetParmsSize() <= arguments.size())
                function = stock;
        }

        template <typename T>
        T* parameter(const U::TCHAR* name = STR("ReturnValue")) const
        {
            auto* property = field<T>(function, name);
            if (!property || !property->HasAnyPropertyFlags(U::CPF_Parm) || property->GetOffset_Internal() < 0 ||
                property->GetOffset_Internal() + property->GetSize() > function->GetParmsSize()) return nullptr;
            return property;
        }

        template <typename T>
        T* result() const
        {
            auto* property = parameter<T>();
            return property && property == function->GetReturnProperty() ? property : nullptr;
        }

        void invoke(U::UObject* object) { object->ProcessEvent(function, arguments.data()); }
    };

    U::UObject* owner(U::UObject* component)
    {
        NativeRead read(component, STR("GetOwner"), 1);
        auto* result = read.result<U::FObjectProperty>();
        if (!result) return nullptr;
        read.invoke(component);
        return result->GetObjectPropertyValue(result->ContainerPtrToValuePtr<void>(read.arguments.data()));
    }

    bool owned(U::UObject* component, U::UObject* actor, const U::TCHAR* path)
    {
        return exact(component, path) && owner(component) == actor;
    }

    U::UObject* mesh_material(U::UObject* mesh)
    {
        NativeRead read(mesh, STR("GetMaterial"), 2);
        auto* index = read.parameter<U::FIntProperty>(STR("ElementIndex"));
        auto* result = read.result<U::FObjectProperty>();
        if (!index || !result) return nullptr;
        index->SetPropertyValueInContainer(read.arguments.data(), 0);
        read.invoke(mesh);
        return result->GetObjectPropertyValue(result->ContainerPtrToValuePtr<void>(read.arguments.data()));
    }

    template <typename Output, typename ReadResult>
    std::optional<Output> material_parameter(U::UObject* material, const U::TCHAR* method,
        const U::TCHAR* name, ReadResult read_result)
    {
        NativeRead read(material, method, 2);
        auto* parameter = read.parameter<U::FNameProperty>(STR("ParameterName"));
        const U::FName value{name, U::FNAME_Find};
        if (!parameter || parameter->GetSize() != sizeof(value) || value.IsNone()) return {};
        // The reflected input is an FName with no owned storage.
        parameter->SetPropertyValueInContainer(read.arguments.data(), value);
        return read_result(read, material);
    }

    std::optional<Color> material_color(U::UObject* material, const U::TCHAR* name)
    {
        return material_parameter<Color>(material, STR("K2_GetVectorParameterValue"), name,
            [](NativeRead& read, U::UObject* target) -> std::optional<Color> {
                auto* result = read.result<U::FStructProperty>();
                if (!result) return {};
                read.invoke(target);
                return struct_value<float, U::FFloatProperty>(result, read.arguments.data(), color_path, color_axes);
            });
    }

    std::optional<double> material_scalar(U::UObject* material, const U::TCHAR* name, double maximum)
    {
        return material_parameter<double>(material, STR("K2_GetScalarParameterValue"), name,
            [maximum](NativeRead& read, U::UObject* target) -> std::optional<double> {
                auto* result = read.result<U::FFloatProperty>();
                if (!result) return {};
                read.invoke(target);
                return bounded(result->GetPropertyValueInContainer(read.arguments.data()), 0, maximum);
            });
    }

    std::optional<std::string_view> profile_string(lua_State* stack, const char* key)
    {
        lua_pushstring(stack, key);
        lua_rawget(stack, 3);
        std::optional<std::string_view> result;
        if (lua_type(stack, -1) == LUA_TSTRING)
        {
            std::size_t size{};
            const char* text = lua_tolstring(stack, -1, &size);
            if (size > 0 && size <= 320 && std::string_view{text, size}.find('\0') == std::string_view::npos)
                result = std::string_view{text, size};
        }
        lua_pop(stack, 1);
        return result;
    }

    bool live_actor(U::UObject* object, U::UWorld* world)
    {
        return live(object) && boolean(object, STR("bActorIsBeingDestroyed")) == false &&
            static_cast<U::AActor*>(object)->GetWorld() == world;
    }

    namespace zone = silverfish::native_zone;

    U::UObject* attached_actor(U::UObject* actor, U::UWorld* world, const U::TCHAR* type, std::string_view name,
        bool discovered = false)
    {
        if (!exact(actor, type) || !live_actor(actor, world) || boolean(actor, STR("bReplicates")) != false)
            return nullptr;
        if (discovered)
        {
            auto* placed = static_cast<U::AActor*>(actor);
            if (!placed->HasAnyFlags(U::RF_WasLoaded) || !zone::visible_actor_level(placed, world))
                return nullptr;
        }
        return (discovered && name.empty()) || actor->GetFullName() == RC::to_wstring(name) ? actor : nullptr;
    }

    bool ready_day(U::UObject* day, U::UObject* instance)
    {
        return day && boolean(day, STR("Ready")) == true && boolean(day, STR("OnlyTrackTime")) == false &&
            boolean(day, STR("UpdateInRealTime")).has_value() && object_field(day, STR("Game Instance")) == instance;
    }

    std::string_view day_actor_path(std::string_view name)
    {
        constexpr std::string_view level{":PersistentLevel."};
        const auto space = name.find(' ');
        if (space == name.npos || space > 128) return {};
        const auto type = name.substr(0, space);
        const auto path = name.substr(space + 1);
        const auto dot = path.find('.');
        const auto separator = path.find(level);
        if (type.size() <= 2 || !type.ends_with("_C") || path.size() > 384 ||
            dot == path.npos || separator == path.npos || separator <= dot + 1 ||
            !silverfish::world_path::package(path.substr(0, dot))) return {};
        const auto token = [](std::string_view value) {
            return !value.empty() && std::ranges::all_of(value, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
            });
        };
        if (!token(type) || !token(path.substr(dot + 1, separator - dot - 1)) ||
            !token(path.substr(separator + level.size()))) return {};
        return path;
    }

    bool ready_placed_day(U::UObject* day, U::UWorld* world, U::UObject* instance, U::UClass* type)
    {
        return type && live(day) && day->GetClassPrivate()->IsChildOf(type) && live_actor(day, world) &&
            day->HasAnyFlags(U::RF_WasLoaded) && zone::visible_actor_level(static_cast<U::AActor*>(day), world) &&
            boolean(day, STR("bReplicates")) == false && ready_day(day, instance);
    }

    U::UObject* authored_day(U::UWorld* world, U::UObject* instance, std::string_view name, bool discovered = false)
    {
        const auto path = day_actor_path(name);
        if (path.empty()) return nullptr;
        if (discovered)
        {
            auto* candidate = zone::find_level_actor(world, path);
            return ready_placed_day(candidate, world, instance, find<U::UClass>(day_class)) &&
                candidate->GetFullName() == RC::to_wstring(name) ? candidate : nullptr;
        }

        const auto separator = path.find(':');
        if (!silverfish::world_path::object(path.substr(0, separator))) return nullptr;
        auto* candidate = find<U::AActor>(RC::to_wstring(path).c_str());
        auto* day = attached_actor(candidate, world, day_class, name);
        return ready_day(day, instance) ? day : nullptr;
    }

    std::optional<double> saved_seconds(U::UObject* save)
    {
        auto* time = field<U::FStructProperty>(save, STR("GameTime"));
        if (!time || time->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Timespan")) ||
            time->GetSize() != sizeof(std::int64_t)) return {};
        std::int64_t ticks{};
        std::memcpy(&ticks, time->ContainerPtrToValuePtr<void>(save), sizeof(ticks));
        if (ticks < 0) return {};
        const auto milliseconds = ticks / 10000;
        return bounded(static_cast<double>(milliseconds / 1000) + static_cast<double>(milliseconds % 1000) / 1000,
            0, 922337203685.0);
    }

    struct SunTargets
    {
        U::UObject* north;
        U::UObject* sun;
        U::UObject* light;
    };

    std::optional<SunTargets> sun_targets(U::UObject* day)
    {
        auto* north = object_field(day, STR("Arrow_North"));
        auto* sun = object_field(day, STR("Arrow_Sun"));
        auto* light = object_field(day, STR("DLight_Sun"));
        auto* root = object_field(day, STR("RootComponent"));
        if (!live(root) || !owned(north, day, STR("/Script/Engine.ArrowComponent")) ||
            !owned(sun, day, STR("/Script/Engine.ArrowComponent")) ||
            !owned(light, day, STR("/Script/Engine.DirectionalLightComponent")) ||
            object_field(north, STR("AttachParent")) != root || object_field(sun, STR("AttachParent")) != north ||
            object_field(light, STR("AttachParent")) != sun) return {};
        return SunTargets{north, sun, light};
    }

    bool read_sun(weather::Sample& report, U::UObject* north, U::UObject* light)
    {
        const auto rotation = struct_value<double, U::FDoubleProperty>(
            field<U::FStructProperty>(north, STR("RelativeRotation")), north, rotator_path, rotator_axes);
        const auto intensity = scalar(light, STR("Intensity"), 0, 100000);
        if (!rotation || !intensity ||
            !std::ranges::all_of(*rotation, [](double angle) { return bounded(angle, -360, 360).has_value(); }))
            return false;

        NativeRead forward(light, STR("GetForwardVector"), 1);
        NativeRead visibility(light, STR("IsVisible"), 1);
        auto* direction = forward.result<U::FStructProperty>();
        auto* visible = visibility.result<U::FBoolProperty>();
        if (!direction || !visible) return false;
        forward.invoke(light);
        const auto facing = struct_value<double, U::FDoubleProperty>(direction, forward.arguments.data(), vector_path, vector_axes);
        if (!facing || !std::ranges::all_of(*facing, [](double axis) { return bounded(axis, -1.01, 1.01).has_value(); }))
            return false;
        visibility.invoke(light);
        report.north = *rotation;
        report.sun = *facing;
        report.visible = visible->GetPropertyValueInContainer(visibility.arguments.data());
        report.intensity = *intensity;
        return true;
    }

    struct SkyTargets
    {
        U::UObject *sky{}, *mesh{}, *material{};
    };

    std::optional<SkyTargets> sky_targets(U::UWorld* world, U::UObject* day, U::UObject* light,
        std::string_view name, bool discovered = false)
    {
        auto* sky = attached_actor(object_field(day, STR("SkySphere")), world, sky_class, name, discovered);
        if (!sky || object_field(sky, STR("Sun_Component")) != light) return {};
        auto* mesh = object_field(sky, STR("SkySphereMesh"));
        auto* material = object_field(sky, STR("Sky material"));
        if (!owned(mesh, sky, STR("/Script/Engine.StaticMeshComponent")) || !exact(material, mid_class) ||
            mesh_material(mesh) != material) return {};
        return SkyTargets{sky, mesh, material};
    }

    std::optional<Color> read_sky(U::UObject* material)
    {
        const auto color = material_color(material, STR("Light direction"));
        return color && std::all_of(color->begin(), color->begin() + 3,
            [](float axis) { return bounded(axis, -1.01, 1.01).has_value(); }) ? color : std::nullopt;
    }

    struct FogTargets
    {
        U::UObject* fog;
        U::UObject* height;
    };

    struct CloudTargets
    {
        U::UObject* cloud;
        U::UObject* volume;
        U::UObject* material;
    };

    std::optional<FogTargets> fog_targets(U::UWorld* world, U::UObject* day,
        std::string_view name, bool discovered)
    {
        auto* fog = attached_actor(object_field(day, STR("HightFog")), world, fog_class, name, discovered);
        auto* height = object_field(fog, STR("Component"));
        if (!owned(height, fog, STR("/Script/Engine.ExponentialHeightFogComponent")) ||
            object_field(fog, STR("RootComponent")) != height) return {};
        return FogTargets{fog, height};
    }

    std::optional<CloudTargets> cloud_targets(U::UWorld* world, U::UObject* day,
        std::string_view name, bool discovered)
    {
        auto* cloud = attached_actor(object_field(day, STR("Clouds_Ref")), world, cloud_class, name, discovered);
        auto* volume = object_field(cloud, STR("VolumetricCloudComponent"));
        auto* material = object_field(day, STR("ClodMat_Inst"));
        auto* parent = object_field(material, STR("Parent"));
        if (!owned(volume, cloud, STR("/Script/Engine.VolumetricCloudComponent")) ||
            object_field(cloud, STR("RootComponent")) != volume ||
            !exact(material, mid_class) || object_field(volume, STR("Material")) != material ||
            !live(parent) || parent != find<U::UObject>(cloud_material)) return {};
        return CloudTargets{cloud, volume, material};
    }

    std::optional<std::array<double, 2>> read_fog(U::UObject* height)
    {
        const auto density = scalar(height, STR("FogDensity"), 0, 1.2001);
        const auto falloff = scalar(height, STR("FogHeightFalloff"), 0, 2);
        if (!density || !falloff) return {};
        return std::array{*density, *falloff};
    }

    std::optional<std::array<double, 3>> read_cloud(U::UObject* volume, U::UObject* material)
    {
        const auto bottom = scalar(volume, STR("LayerBottomAltitude"), 1, 10);
        const auto depth = scalar(volume, STR("LayerHeight"), 3, 20);
        const auto offset = material_scalar(material, STR("DensityOffset"), 1);
        if (!bottom || !depth || !offset) return {};
        return std::array{*bottom, *depth, *offset};
    }

    std::optional<std::array<double, 4>> read_rain(U::UWorld* world, U::UObject* day)
    {
        constexpr std::array dry{0.0, 0.0, 0.0, 1.0};
        auto* controller = field<U::FObjectProperty>(day, STR("RainController"));
        if (!controller) return {};
        auto* rain = controller->GetObjectPropertyValue(controller->ContainerPtrToValuePtr<void>(day));
        // The stock observer reports a fixed dry snapshot without a live stock rain controller.
        if (!exact(rain, rain_class)) return dry;
        const auto destroyed = boolean(rain, STR("bActorIsBeingDestroyed"));
        if (!destroyed) return {};
        if (*destroyed || static_cast<U::AActor*>(rain)->GetWorld() != world) return dry;
        const auto intensity = scalar(rain, STR("Intensity"), 0, 20);
        if (!intensity) return {};
        if (*intensity == 0) return dry;
        const auto vector = struct_value<double, U::FDoubleProperty>(
            field<U::FStructProperty>(rain, STR("RainVector")), rain, vector_path, vector_axes);
        if (!vector || !bounded((*vector)[0], -1.01, 1.01) || !bounded((*vector)[1], -1.01, 1.01) ||
            !bounded((*vector)[2], .99, 1.01)) return {};
        return std::array{*intensity, (*vector)[0], (*vector)[1], (*vector)[2]};
    }

    int refuse(lua_State* stack, const char* reason)
    {
        static const bool fixture = [] {
            std::array<char, 2> value{};
            std::size_t size{};
            return getenv_s(&size, value.data(), value.size(), "SILVERFISH_COOP_HEADLESS") == 0 &&
                size == value.size() && value[0] == '1';
        }();
        if (!fixture) return 0;
        lua_pushnil(stack);
        lua_pushstring(stack, reason);
        return 2;
    }

    int verify_guest_components(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        const int count = lua_gettop(stack);
        const bool weather = count == 12;
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() ||
            (count != 7 && !weather) || !lua_istable(stack, 3)) return 0;
        for (int index = 1; index <= count; ++index)
            if (index != 3 && (!lua_isinteger(stack, index) || lua_tointeger(stack, index) <= 0)) return 0;
        const auto matches = [stack](int index, U::UObject* object) {
            return live(object) && reinterpret_cast<std::uintptr_t>(object) ==
                static_cast<std::uintptr_t>(lua_tointeger(stack, index));
        };

        // The address arguments identify the applied lease. Resolve every pointer
        // from the current game-thread world and its stock actor bindings.
        auto* world = silverfish::native_interaction_input::current_listen_world();
        if (!matches(1, world)) return 0;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* driver = object_field(world, STR("NetDriver"));
        if (!matches(2, instance) || !live(object_field(driver, STR("ServerConnection")))) return 0;

        const auto map = profile_string(stack, "map");
        const auto world_name = profile_string(stack, "world");
        const auto day_name = profile_string(stack, "day");
        if (!map || !world_name || !day_name || !silverfish::world_path::package(*map) ||
            world->GetFullName() != RC::to_wstring(*world_name)) return 0;
        const auto path = world->GetPathName();
        if (std::wstring_view{path}.substr(0, path.find('.')) != RC::to_wstring(*map)) return 0;
        auto* day = authored_day(world, instance, *day_name);
        if (!matches(4, day)) return 0;

        const auto sun = sun_targets(day);
        if (!sun || !matches(5, sun->north) || !matches(6, sun->sun) || !matches(7, sun->light)) return 0;
        if (weather)
        {
            const auto fog_name = profile_string(stack, "fog");
            const auto cloud_name = profile_string(stack, "cloud");
            if (!fog_name || !cloud_name) return 0;
            const auto fog = fog_targets(world, day, *fog_name, false);
            const auto cloud = cloud_targets(world, day, *cloud_name, false);
            if (!fog || !cloud || !matches(8, fog->fog) || !matches(9, fog->height) || !matches(10, cloud->cloud) ||
                !matches(11, cloud->volume) || !matches(12, cloud->material)) return 0;
        }
        lua_pushboolean(stack, true);
        return 1;
    }

    int read_host_weather(const Lua& lua)
    {
        auto* stack = lua.get_lua_state();
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() || lua_gettop(stack) != 3 ||
            !lua_isinteger(stack, 1) || !lua_isinteger(stack, 2) || !lua_istable(stack, 3)) return 0;
        const auto world_address = lua_tointeger(stack, 1);
        const auto pawn_address = lua_tointeger(stack, 2);
        if (world_address <= 0 || pawn_address <= 0) return 0;
        auto* world = silverfish::native_interaction_input::current_listen_world();
        if (reinterpret_cast<std::uintptr_t>(world) != static_cast<std::uintptr_t>(world_address))
            return refuse(stack, "world_scope");
        auto* pawn = silverfish::native_interaction_input::current_local_pawn(pawn_address);
        auto* role = field<U::FByteProperty>(pawn, STR("Role"));
        if (!role || role->GetPropertyValueInContainer(pawn) != 3) return refuse(stack, "host_pawn_scope");
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* save = object_field(instance, STR("SaveSlot_Ref"));
        if (!exact(instance, instance_class) || !exact(save, save_class) || object_field(pawn, STR("Save")) != save)
            return refuse(stack, "canonical_save");

        const auto map = profile_string(stack, "map");
        const auto world_name = profile_string(stack, "world");
        const auto day_name = profile_string(stack, "day");
        const auto sky_name = profile_string(stack, "sky");
        const auto fog_name = profile_string(stack, "fog");
        const auto cloud_name = profile_string(stack, "cloud");
        if (!map || !world_name || !day_name || !sky_name || !fog_name || !cloud_name ||
            !silverfish::world_path::package(*map) || world->GetFullName() != RC::to_wstring(*world_name))
            return refuse(stack, "authored_world");
        const Profile selected{*map, *world_name, *day_name, *sky_name, *fog_name, *cloud_name};
        const auto targets = weather::resolve_targets(world, instance, selected);
        if (!targets) return refuse(stack, "authored_day");
        weather::Sample report;
        const auto seconds = saved_seconds(save);
        if (!seconds) return refuse(stack, "saved_clock");
        if (!read_sun(report, targets->north, targets->light)) return refuse(stack, "sun");
        if (!targets->sky_material || !(report.sky = read_sky(targets->sky_material))) return refuse(stack, "sky");
        report.fog = read_fog(targets->height);
        report.cloud = read_cloud(targets->volume, targets->material);
        if (!report.fog || !report.cloud) return refuse(stack, "fog_cloud");
        if (!(report.rain = read_rain(world, targets->day))) return refuse(stack, "rain");
        report.seconds = *seconds;

        lua_createtable(stack, 0, 23);
        const auto number = [stack](const char* key, double value) {
            lua_pushnumber(stack, value);
            lua_setfield(stack, -2, key);
        };
        lua_pushlstring(stack, map->data(), map->size());
        lua_setfield(stack, -2, "map");
        lua_pushlstring(stack, day_name->data(), day_name->size());
        lua_setfield(stack, -2, "actor");
        lua_pushboolean(stack, report.visible);
        lua_setfield(stack, -2, "sun_visible");
        number("pitch", report.north[0]); number("yaw", report.north[1]); number("roll", report.north[2]);
        number("sun_x", report.sun[0]); number("sun_y", report.sun[1]); number("sun_z", report.sun[2]);
        number("sun_intensity", report.intensity);
        number("game_seconds", report.seconds);
        const auto& sky = *report.sky;
        number("sky_r", sky[0]); number("sky_g", sky[1]); number("sky_b", sky[2]);
        number("fog_density", (*report.fog)[0]); number("fog_falloff", (*report.fog)[1]);
        number("cloud_bottom_km", (*report.cloud)[0]); number("cloud_height_km", (*report.cloud)[1]);
        number("cloud_density_offset", (*report.cloud)[2]);
        const auto& rain = *report.rain;
        number("rain_intensity", rain[0]);
        number("rain_x", rain[1]); number("rain_y", rain[2]); number("rain_z", rain[3]);
        RC::LuaType::auto_construct_object(lua, targets->day);
        return 2;
    }

    constexpr auto bolt_class = STR("/Game/Classes/Actors/LightningBolt_BP.LightningBolt_BP_C");
    constexpr auto direction_class = STR("/Script/Engine.DirectionalLightComponent");
    constexpr auto niagara_class = STR("/Script/Niagara.NiagaraComponent");
    constexpr auto strike_path = STR("/Game/Assets/PFX/NI_Lightning_Strike.NI_Lightning_Strike");
    constexpr auto blast_path =
        STR("/Game/Assets/PFX/FX_Blast_PulseGrenade_Converted.FX_Blast_PulseGrenade_Converted");
    constexpr auto thunder_path = STR("/Game/Assets/Sounds/MetaSounds/MS_LightningStrike.MS_LightningStrike");
    constexpr auto blast_function =
        STR("/Game/Classes/Libraries/Fuctions_Lib/FL_GameEffects.FL_GameEffects_C:SpawnExplosion");
    constexpr auto siren_class = STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP_C");
    constexpr auto siren_function = STR("/Game/Classes/Actors/AlarmSiren_BP.AlarmSiren_BP_C:StormSiren");
    constexpr std::array siren_sounds{
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_01_Cue.StormSiren_01_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_02_Cue.StormSiren_02_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_03_Cue.StormSiren_03_Cue"),
        STR("/Game/Assets/Sounds/CUEs/Alarm_Cues/StormSiren_04_Cue.StormSiren_04_Cue")
    };

    struct Strike
    {
        U::FWeakObjectPtr actor;
        Clock::time_point until;
        std::uint32_t serial{};
        Vector point{}, rotation{};
    };

    struct Siren
    {
        std::string source;
        Clock::time_point until, reset;
        std::uint64_t serial{};
        std::size_t cue{};
    };

    struct ResidentWeather
    {
        U::FWeakObjectPtr world, driver, controller, pawn, save, blast, siren;
        U::UFunction *blast_address{}, *siren_address{};
        std::string map;
        Clock::time_point expires{}, next_sample{};
        std::string sample;
        std::array<Strike, 4> strikes{};
        std::array<Siren, 4> sirens{};
    };

    constexpr std::uint64_t max_serial = (std::uint64_t{1} << 53) - 1;
    constexpr auto sample_interval = std::chrono::seconds{1};
    constexpr auto observer_lease = std::chrono::seconds{3};
    constexpr auto strike_lifetime = std::chrono::seconds{3};
    constexpr auto module = STR("SilverfishCoopNative");
    ResidentWeather resident;
    std::uint64_t sample_serial{}, siren_serial{};
    std::uint32_t strike_serial{};
    std::array<H::GlobalCallbackId, 3> event_hooks{H::ERROR_ID, H::ERROR_ID, H::ERROR_ID};

    bool authority(U::UObject* actor)
    {
        auto* role = field<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 3;
    }

    bool bound_fog_material(U::UObject* post, U::UObject* material)
    {
        auto* settings = field<U::FStructProperty>(post, STR("Settings"));
        auto* settings_type = settings ? settings->GetStruct().Get() : nullptr;
        if (!settings_type || settings_type != find<U::UScriptStruct>(STR("/Script/Engine.PostProcessSettings"))) return false;

        auto* blendables = field<U::FStructProperty>(settings_type, STR("WeightedBlendables"));
        auto* blendables_type = blendables ? blendables->GetStruct().Get() : nullptr;
        if (!blendables_type || blendables_type != find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendables"))) return false;

        auto* array = field<U::FArrayProperty>(blendables_type, STR("Array"));
        auto* element = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        auto* element_type = element ? element->GetStruct().Get() : nullptr;
        if (!element_type || element_type != find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendable"))) return false;

        auto* weight = field<U::FFloatProperty>(element_type, STR("Weight"));
        auto* object = field<U::FObjectProperty>(element_type, STR("Object"));
        if (!weight || !object) return false;
        auto* data = blendables->ContainerPtrToValuePtr<void>(settings->ContainerPtrToValuePtr<void>(post));
        U::FScriptArrayHelper slots(array, array->ContainerPtrToValuePtr<void>(data));
        if (slots.Num() != 1) return false;
        const auto* slot = slots.GetRawPtr();
        return weight->GetPropertyValueInContainer(slot) == 1 &&
            object->GetObjectPropertyValue(object->ContainerPtrToValuePtr<void>(slot)) == material;
    }

    void append_storm_fog(std::string& frame, U::UObject* storm, const silverfish::storm_ambience_stock::Profile& profile,
        std::string_view variant)
    {
        if (!profile.fog) return;
        auto* post = object_field(storm, STR("PostProcess"));
        auto* material = object_field(storm, STR("CustomFogMat"));
        auto* authored = object_field(storm, STR("CustomFogMaterial"));
        if (!owned(post, storm, STR("/Script/Engine.PostProcessComponent")) ||
            boolean(post, STR("bEnabled")) != true || boolean(post, STR("bUnbound")) != true ||
            !exact(material, mid_class) || !live(authored) || authored != find<U::UObject>(profile.fog) ||
            object_field(material, STR("Parent")) != authored || !bound_fog_material(post, material)) return;

        const auto density = material_scalar(material, STR("Density"), 1);
        const auto distance = material_scalar(material, STR("StartDistance"), 100000);
        const auto color = material_color(material, STR("Color"));
        if (!density || !distance || !color ||
            !std::ranges::all_of(*color, [](float axis) { return bounded(axis, 0, 1).has_value(); })) return;
        frame.append(std::format("native-weather-ambience-fog\t{}\t{}\t{:.9g}\t{:.9g}\t{:.9g}\t{:.9g}\t{:.9g}\t{:.9g}\n",
            variant, RC::to_string(std::wstring_view{profile.fog}), *density, *distance,
            (*color)[0], (*color)[1], (*color)[2], (*color)[3]));
    }

    void append_storm_ambience(std::string& frame, U::UWorld* world, U::UObject* day)
    {
        constexpr auto idle = "native-weather-ambience\tidle\n";
        auto* storm = object_field(day, STR("LocalStorm"));
        auto* type = live(storm) ? storm->GetClassPrivate() : nullptr;
        if (!type)
        {
            frame.append(idle);
            return;
        }
        const auto path = type->GetPathName();
        const auto& profiles = silverfish::storm_ambience_stock::profiles;
        const auto profile = std::ranges::find_if(profiles, [&path](const auto& entry) { return path == entry.variant; });
        if (profile == profiles.end() || !live_actor(storm, world) || !authority(storm))
        {
            frame.append(idle);
            return;
        }

        auto* storm_level = field<U::FByteProperty>(storm, STR("StormLevel"));
        const auto level = storm_level ? storm_level->GetPropertyValueInContainer(storm) : 255;
        const auto blend = scalar(storm, STR("BlendAlpha"), 0, 1);
        const auto fade = scalar(storm, STR("Fade in Duration"), 0, 60);
        const auto fading = boolean(storm, STR("Fading"));
        const auto first = boolean(storm, STR("FirstActivation"));
        if (level > 3 || !blend || !fade || !fading || !first)
        {
            frame.append(idle);
            return;
        }

        std::string particle = "-", sound = "-";
        double volume = 0;
        if (profile->particle && !*fading && level != 2)
        {
            auto* emitter = object_field(storm, STR("Ambiant_PFX"));
            if (owned(emitter, storm, STR("/Script/Niagara.NiagaraComponent")))
                if (auto* asset = object_field(emitter, STR("Asset")); live(asset) && asset == find<U::UObject>(profile->particle))
                    particle = RC::to_string(std::wstring_view{profile->particle});
        }
        if (profile->sound)
        {
            auto* source = object_field(storm, STR("Ambiant_SFX"));
            if (owned(source, storm, STR("/Script/Engine.AudioComponent")))
            {
                auto* asset = object_field(source, STR("Sound"));
                if (const auto multiplier = scalar(source, STR("VolumeMultiplier"), 0, 2);
                    multiplier && live(asset) && asset == find<U::UObject>(profile->sound))
                {
                    sound = RC::to_string(std::wstring_view{profile->sound});
                    volume = *multiplier * (*first && level == 2 ? .5 : 1);
                }
            }
        }
        const auto variant = RC::to_string(std::wstring_view{profile->variant});
        frame.append(std::format("native-weather-ambience\t{}\t{}\t{}\t{:.9g}\t{:.9g}\t{}\t{}\t{:.9g}\n",
            *fading ? "fading" : "active", variant, level, *blend, *fading || *first ? *fade : .3,
            particle, sound, volume));
        append_storm_fog(frame, storm, *profile, variant);
    }

    bool current_host(U::UWorld* world, U::UObject* driver, U::UObject* controller, U::AActor* pawn, U::UObject* save)
    {
        if (!live(world) || !live(driver) || !live(controller) || !live(pawn) || !live(save) ||
            object_field(world, STR("NetDriver")) != driver || object_field(driver, STR("World")) != world ||
            !field<U::FObjectProperty>(driver, STR("ServerConnection")) || object_field(driver, STR("ServerConnection")) ||
            object_field(controller, STR("Pawn")) != pawn || object_field(pawn, STR("Controller")) != controller ||
            !live_actor(pawn, world) || !authority(pawn) || object_field(pawn, STR("Save")) != save)
            return false;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        return exact(instance, instance_class) && object_field(instance, STR("SaveSlot_Ref")) == save;
    }

    std::string sample_row(const Profile& profile, const weather::Sample& view, std::uint64_t serial)
    {
        std::string row = std::format("native-world-view\tsample\t{}\t{}\t-\t{}\t{:.15g}", profile.map,
            profile.day, serial, view.seconds);
        const auto append = [&row](const auto& values) {
            for (auto value : values) row.append(std::format("\t{:.9g}", value));
        };
        append(view.north);
        append(view.sun);
        row.append(view.visible ? "\t1" : "\t0").append(std::format("\t{:.9g}", view.intensity));
        if (view.sky) append(std::span<const float>{view.sky->data(), 3});
        else row.append("\t-\t-\t-");
        row.append("\t-\t0\t0");
        if (view.fog) append(*view.fog);
        else row.append("\t-\t-");
        if (view.cloud) append(*view.cloud);
        else row.append("\t-\t-\t-");
        row.append("\t0");
        if (view.rain) append(*view.rain);
        else row.append("\t-\t-\t-\t-");
        row.append("\t0\n");
        return row;
    }

    template <typename T>
    T* input(U::UFunction* function, const U::TCHAR* name, int offset)
    {
        auto* property = field<T>(function, name);
        return property && property->GetOffset_Internal() == offset && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) &&
            offset + property->GetSize() <= function->GetParmsSize() ? property : nullptr;
    }

    U::UObject* parameter_object(U::UFunction* function, const void* params, const U::TCHAR* name, int offset)
    {
        auto* property = input<U::FObjectProperty>(function, name, offset);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(params)) : nullptr;
    }

    bool named_asset(U::UObject* asset, const U::TCHAR* path)
    {
        // Avoid a global object look-up during a stock explosion.
        return live(asset) && asset->GetPathName() == path;
    }

    template <std::size_t Count>
    std::optional<Vector> read_component_vector(U::UObject* component, const U::TCHAR* method,
        const U::TCHAR* path, const std::array<const U::TCHAR*, Count>& axes)
    {
        NativeRead read(component, method, 1);
        auto* property = read.result<U::FStructProperty>();
        if (!property) return {};
        read.invoke(component);
        return struct_value<double, U::FDoubleProperty>(property, read.arguments.data(), path, axes);
    }

    bool same_point(const Vector& left, const Vector& right)
    {
        return std::ranges::all_of(left, [](double value) { return bounded(value, -1e7, 1e7).has_value(); }) &&
            std::ranges::all_of(right, [](double value) { return bounded(value, -1e7, 1e7).has_value(); }) &&
            std::abs(left[0] - right[0]) <= .02 && std::abs(left[1] - right[1]) <= .02 &&
            std::abs(left[2] - right[2]) <= .02;
    }

    void capture_strike(U::UFunction* function, const void* params, U::UWorld* world, Clock::time_point now)
    {
        if (strike_serial >= 0x7fffffff) return;
        auto* actor = parameter_object(function, params, STR("__WorldContext"), 0x120);
        if (!exact(actor, bolt_class) || !live_actor(actor, world) || !authority(actor) ||
            parameter_object(function, params, STR("Instigator"), 0xf8) != actor ||
            !named_asset(parameter_object(function, params, STR("PFX"), 0xc8), blast_path) ||
            !named_asset(parameter_object(function, params, STR("SFX"), 0xd8), thunder_path))
            return;
        for (const auto& strike : resident.strikes)
            if (strike.until > now && strike.actor.Get() == actor) return;
        auto* scale = input<U::FDoubleProperty>(function, STR("PFX_Scale"), 0xd0);
        auto* volume = input<U::FDoubleProperty>(function, STR("SFX_Vol"), 0xe0);
        if (!scale || !volume || scale->GetPropertyValueInContainer(params) != 1 ||
            volume->GetPropertyValueInContainer(params) != 1) return;
        const auto point = struct_value<double, U::FDoubleProperty>(
            input<U::FStructProperty>(function, STR("Location"), 0), params, vector_path, vector_axes);
        const auto impact = struct_value<double, U::FDoubleProperty>(
            field<U::FStructProperty>(actor, STR("Impact Point")), actor, vector_path, vector_axes);
        auto* light = object_field(actor, STR("DirectionalLight"));
        auto* bolt = object_field(actor, STR("NI_Lightning_Strike"));
        if (!point || !impact || !same_point(*point, *impact) || !owned(light, actor, direction_class) ||
            !owned(bolt, actor, niagara_class) || !named_asset(object_field(bolt, STR("Asset")), strike_path)) return;
        const auto location = read_component_vector(bolt, STR("K2_GetComponentLocation"), vector_path, vector_axes);
        const auto rotation = read_component_vector(light, STR("K2_GetComponentRotation"), rotator_path, rotator_axes);
        if (!location || !same_point(*point, *location) || !rotation ||
            !std::ranges::all_of(*rotation, [](double value) { return bounded(value, -360, 360).has_value(); })) return;
        auto& entry = *std::ranges::min_element(resident.strikes, {}, &Strike::until);
        entry = {actor, now + strike_lifetime, ++strike_serial, *point, *rotation};
    }

    void capture_siren(U::UObject* actor, U::UFunction* function, const void* params,
        U::UWorld* world, Clock::time_point now)
    {
        if (siren_serial >= max_serial || !exact(actor, siren_class) || !live_actor(actor, world) ||
            !authority(actor) || boolean(actor, STR("bReplicates")) != false) return;
        auto* duration = input<U::FDoubleProperty>(function, STR("Time"), 8);
        const auto seconds = duration ? bounded(duration->GetPropertyValueInContainer(params), .25, 120) : std::nullopt;
        auto* sound = parameter_object(function, params, STR("NewSound"), 0);
        auto* audio = object_field(actor, STR("Audio"));
        // Capture after the stock call so its DoOnce can decline a competing warning.
        if (!seconds || !live(sound) || !owned(audio, actor, STR("/Script/Engine.AudioComponent")) ||
            object_field(audio, STR("Sound")) != sound) return;
        const auto sound_path = sound->GetPathName();
        const auto cue = std::ranges::find_if(siren_sounds, [&sound_path](auto* path) { return sound_path == path; });
        if (cue == siren_sounds.end()) return;
        const auto index = static_cast<std::size_t>(cue - siren_sounds.begin()) + 1;
        auto source = RC::to_utf8_string(actor->GetPathName());
        if (!actor->HasAnyFlags(U::RF_WasLoaded) || zone::find_level_actor(world, source) != actor) return;
        auto previous = std::ranges::find(resident.sirens, source, &Siren::source);
        if (previous != resident.sirens.end() && previous->cue == index && now < previous->reset) return;
        if (previous == resident.sirens.end()) previous = std::ranges::min_element(resident.sirens, {}, &Siren::until);
        const auto expires = now + std::chrono::milliseconds{static_cast<int>(*seconds * 1000)};
        *previous = {std::move(source), expires, expires + std::chrono::seconds{4}, ++siren_serial, index};
    }

    void capture_event(H::TCallbackIterationData<void>& call, U::UObject* object, U::UFunction* function,
        const void* params)
    {
        if (!U::IsInGameThreadRaw() || !function ||
            (function != resident.blast_address && function != resident.siren_address) ||
            !params || call.OriginalFunctionCallPrevented()) return;
        const bool strike = function == resident.blast_address;
        if ((strike ? resident.blast.Get() : resident.siren.Get()) != function) return;
        const auto now = Clock::now();
        auto* world = static_cast<U::UWorld*>(resident.world.Get());
        if (now >= resident.expires || !current_host(world, resident.driver.Get(), resident.controller.Get(),
            static_cast<U::AActor*>(resident.pawn.Get()), resident.save.Get())) return;
        if (strike) capture_strike(function, params, world, now);
        else capture_siren(object, function, params, world, now);
    }

    void append_cues(std::string& frame, Clock::time_point now)
    {
        std::array<const Strike*, 4> strikes{};
        const auto end = std::ranges::transform(resident.strikes, strikes.begin(), [](const Strike& strike) { return &strike; }).out;
        std::sort(strikes.begin(), end, [](const Strike* first, const Strike* second) {
            return first->serial < second->serial;
        });
        for (const auto* strike : strikes)
        {
            const double remaining = std::chrono::duration<double>(strike->until - now).count();
            if (remaining < .001) continue;
            const auto& point = strike->point;
            const auto& angles = strike->rotation;
            frame.append(std::format("native-weather-lightning\t{}\t{:.3f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\t{:.6f}\n",
                strike->serial, remaining, point[0], point[1], point[2], angles[0], angles[1], angles[2]));
        }
        const auto wall_seconds = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        for (const auto& siren : resident.sirens)
        {
            const auto remaining = std::chrono::duration<double>(siren.until - now).count();
            if (remaining < .2) continue;
            frame.append(std::format("native-weather-siren\t{}\t{}\t{}\t{:.3f}\n",
                siren.serial, siren.source, siren.cue, wall_seconds + remaining));
        }
    }
}

const weather::Profile* weather::profile(std::string_view area)
{
    const auto found = std::ranges::lower_bound(profiles, area, {}, &Profile::map);
    return found != profiles.end() && found->map == area ? &*found : nullptr;
}

std::optional<weather::Profile> weather::profile_for_actor(std::string_view area, std::string_view day)
{
    if (!world_path::package(area) || day_actor_path(day).empty()) return {};
    if (const auto* known = profile(area); known && known->day == day) return *known;
    return Profile{area, {}, day, {}, {}, {}};
}

namespace
{
    std::string discover_day(U::UWorld* world, U::UObject* instance)
    {
        if (!U::FUObjectHashTables::IsAvailable()) return {};
        auto* type = find<U::UClass>(day_class);
        if (!type) return {};
        std::vector<U::FWeakObjectPtr> candidates;
        U::FUObjectHashTables::Get().ForEachObjectOfClassIncludingDerived(type, [&](U::UObjectBase* base) {
            auto* object = static_cast<U::UObject*>(base);
            if (live(object) && object->HasAnyFlags(U::RF_WasLoaded))
                candidates.emplace_back(object);
        });
        std::string result;
        for (const auto& candidate : candidates)
        {
            auto* day = candidate.Get();
            if (!ready_placed_day(day, world, instance, type) || !sun_targets(day)) continue;
            auto name = RC::to_utf8_string(day->GetFullName());
            if (day_actor_path(name).empty()) continue;
            if (!result.empty()) return {};
            result = std::move(name);
        }
        return result;
    }
}

std::optional<weather::Targets> weather::resolve_targets(U::UWorld* world, U::UObject* instance, const Profile& profile)
{
    const bool discovered = profile.world.empty();
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables() || !live(world) ||
        !exact(instance, instance_class) || object_field(world, STR("OwningGameInstance")) != instance ||
        !world_path::package(profile.map) || (!discovered && world->GetFullName() != RC::to_wstring(profile.world)))
        return {};
    const auto path = world->GetPathName();
    if (std::wstring_view{path}.substr(0, path.find('.')) != RC::to_wstring(profile.map)) return {};
    auto* day = authored_day(world, instance, profile.day, discovered);
    const auto sun = day ? sun_targets(day) : std::nullopt;
    if (!sun) return {};
    Targets result{day, sun->north, sun->sun, sun->light};
    auto sky = sky_targets(world, day, sun->light, profile.sky, discovered);
    if (!sky && !discovered) sky = sky_targets(world, day, sun->light, {}, true);
    if (sky)
    {
        result.sky = sky->sky;
        result.sky_mesh = sky->mesh;
        result.sky_material = sky->material;
    }
    auto fog = fog_targets(world, day, profile.fog, discovered);
    if (!fog && !discovered) fog = fog_targets(world, day, {}, true);
    if (fog)
    {
        result.fog = fog->fog;
        result.height = fog->height;
    }
    auto cloud = cloud_targets(world, day, profile.cloud, discovered);
    if (!cloud && !discovered) cloud = cloud_targets(world, day, {}, true);
    if (cloud)
    {
        result.cloud = cloud->cloud;
        result.volume = cloud->volume;
        result.material = cloud->material;
    }
    return result;
}

std::optional<weather::Sample> weather::read_view(U::UWorld* world, U::UObject* save,
    const Profile& profile, const Targets& targets)
{
    if (!U::IsInGameThreadRaw() || !live(world) || !exact(save, save_class) || !live_actor(targets.day, world) ||
        object_field(object_field(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != save ||
        targets.day->GetFullName() != RC::to_wstring(profile.day) ||
        !live(targets.north) || !live(targets.light)) return {};
    const auto seconds = saved_seconds(save);
    Sample sample;
    if (!seconds || !read_sun(sample, targets.north, targets.light)) return {};
    sample.seconds = *seconds;
    if (live(targets.sky_material)) sample.sky = read_sky(targets.sky_material);
    if (live(targets.height)) sample.fog = read_fog(targets.height);
    if (live(targets.volume) && live(targets.material)) sample.cloud = read_cloud(targets.volume, targets.material);
    sample.rain = read_rain(world, targets.day);
    return sample;
}

void weather::append_resident(std::string& frame, const session_observation::Snapshot& host)
{
    if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables()) return;
    if (host.server_connection || host.pawns.empty() || !host.world || !host.driver || !host.controller)
    {
        retire_resident();
        return;
    }
    const auto& local = host.pawns.front();
    const auto now = Clock::now();
    if (resident.map != host.map || resident.world.Get() != host.world ||
        resident.driver.Get() != host.driver || resident.controller.Get() != host.controller ||
        resident.pawn.Get() != local.actor || resident.save.Get() != local.save)
    {
        resident = {};
        if (!world_path::package(std::string_view{host.map}) || local.controller != host.controller ||
            !current_host(host.world, host.driver, host.controller, local.actor, local.save)) return;
        resident.world = host.world;
        resident.driver = host.driver;
        resident.controller = host.controller;
        resident.pawn = local.actor;
        resident.save = local.save;
        resident.map = host.map;
    }
    resident.expires = now + observer_lease;
    if (now >= resident.next_sample)
    {
        resident.next_sample = now + sample_interval;
        resident.sample.clear();
        if (!current_host(host.world, host.driver, host.controller, local.actor, local.save))
        {
            retire_resident();
            return;
        }
        if (!resident.blast.Get())
        {
            resident.blast_address = find<U::UFunction>(blast_function);
            resident.blast = resident.blast_address;
        }
        if (!resident.siren.Get())
        {
            resident.siren_address = find<U::UFunction>(siren_function);
            resident.siren = resident.siren_address;
        }
        auto* instance = object_field(host.world, STR("OwningGameInstance"));
        const auto* known = profile(host.map);
        std::string discovered_day;
        auto selected = known ? std::optional{*known} : std::nullopt;
        auto targets = selected ? resolve_targets(host.world, instance, *selected) : std::nullopt;
        if (!targets)
        {
            discovered_day = discover_day(host.world, instance);
            selected = profile_for_actor(host.map, discovered_day);
            if (selected) targets = resolve_targets(host.world, instance, *selected);
        }
        if (targets && sample_serial < max_serial)
        {
            if (const auto observed = read_view(host.world, local.save, *selected, *targets))
            {
                resident.sample = sample_row(*selected, *observed, ++sample_serial);
                append_storm_ambience(resident.sample, host.world, targets->day);
            }
        }
    }
    frame.append(resident.sample);
    append_cues(frame, now);
}

void weather::retire_resident()
{
    if (U::IsInGameThreadRaw()) resident = {};
}

void weather::install_hooks()
{
    if (std::ranges::any_of(event_hooks, [](auto id) { return id != H::ERROR_ID; })) return;
    event_hooks[0] = H::RegisterProcessEventPostCallback(
        [](auto& call, U::UObject* object, U::UFunction* function, void* params) {
            try { capture_event(call, object, function, params); }
            catch (const std::exception&) {}
        }, {false, false, module, STR("Observe stock host weather cues")});
    const auto script = [](auto& call, U::UObject* object, U::FFrame& frame, void*) {
        try { capture_event(call, object, frame.Node(), frame.Locals()); }
        catch (const std::exception&) {}
    };
    event_hooks[1] = H::RegisterProcessInternalPostCallback(script,
        {false, false, module, STR("Observe stock host weather script cues")});
    event_hooks[2] = H::RegisterProcessLocalScriptFunctionPostCallback(script,
        {false, false, module, STR("Observe stock authored host weather effects")});
    if (std::ranges::any_of(event_hooks, [](auto id) { return id == H::ERROR_ID; })) uninstall_hooks();
}

void weather::uninstall_hooks()
{
    for (auto& hook : event_hooks)
    {
        if (hook != H::ERROR_ID) H::UnregisterCallback(hook);
        hook = H::ERROR_ID;
    }
    resident = {};
}

void silverfish::native_host_weather::register_lua(Lua& lua)
{
    lua.register_function("SilverfishReadNativeHostWeather", read_host_weather);
    lua.register_function("SilverfishVerifyNativeGuestWeatherComponents", verify_guest_components);
}
