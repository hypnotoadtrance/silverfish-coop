#include "host_travel.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"
#include "world_path.hpp"

#include <cstddef>

#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace title = silverfish::native_title_entry;
    namespace travel = silverfish::native_host_travel;
    namespace session = silverfish::session_observation;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";

    struct Parameters
    {
        U::UObject* context;
        U::FName level;
        bool absolute{true};
        U::FString options;
    };

    struct OpenLevel
    {
        U::UObject* statics;
        U::UFunction* function;
    };

    bool available()
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables();
    }

    template <typename T>
    T* loaded(U::FWeakObjectPtr& cache, const U::TCHAR* path)
    {
        if (auto* value = cache.Get()) return static_cast<T*>(value);
        auto* value = U::Cast<T>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true));
        cache = value;
        return value;
    }

    template <typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, int size)
    {
        auto* field = U::CastField<T>(function->GetPropertyByNameInChain(name));
        return field && field->GetArrayDim() == 1 && field->HasAnyPropertyFlags(U::CPF_Parm) &&
            !field->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) && field->GetSize() == size &&
            field->GetOffset_Internal() == offset ? field : nullptr;
    }

    std::optional<OpenLevel> open_level()
    {
        static U::FWeakObjectPtr statics_cache, statics_type_cache, function_cache, object_type_cache;
        auto* statics = loaded<U::UObject>(statics_cache, STR("/Script/Engine.Default__GameplayStatics"));
        auto* statics_type = loaded<U::UClass>(statics_type_cache, STR("/Script/Engine.GameplayStatics"));
        auto* function = loaded<U::UFunction>(function_cache, STR("/Script/Engine.GameplayStatics:OpenLevel"));
        auto* object_type = loaded<U::UClass>(object_type_cache, STR("/Script/CoreUObject.Object"));
        if (!statics || !statics_type || !statics->HasAnyFlags(U::RF_ClassDefaultObject) ||
            statics->GetClassPrivate() != statics_type || !function || !object_type ||
            function->GetOuterPrivate() != statics_type || !function->GetFunc() || !function->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) ||
            function->HasAnyFunctionFlags(U::FUNC_Net) || function->GetNumParms() != 4 ||
            function->GetParmsSize() != sizeof(Parameters) || function->GetReturnProperty()) return {};

        auto* context = parameter<U::FObjectProperty>(function, STR("WorldContextObject"),
            offsetof(Parameters, context), sizeof(Parameters::context));
        auto* level = parameter<U::FNameProperty>(function, STR("LevelName"),
            offsetof(Parameters, level), sizeof(Parameters::level));
        auto* absolute = parameter<U::FBoolProperty>(function, STR("bAbsolute"),
            offsetof(Parameters, absolute), sizeof(Parameters::absolute));
        auto* options = parameter<U::FStrProperty>(function, STR("Options"),
            offsetof(Parameters, options), sizeof(Parameters::options));
        if (!context || context->GetPropertyClass().Get() != object_type || !level ||
            !absolute || !absolute->IsNativeBool() || absolute->GetByteOffset() != 0 || !options) return {};
        return OpenLevel{statics, function};
    }

    bool at_title(const title::Input& input)
    {
        const auto observation = title::observe(input);
        return observation && observation->ready() && observation->controller == input.controller;
    }

    bool hosting(U::UWorld* world, U::UObject* controller)
    {
        if (!world || !controller) return false;
        const auto path = world->GetPathName();
        if (!silverfish::world_path::object(std::wstring_view{path})) return false;
        const auto map = RC::to_string(path.substr(0, path.find('.')));
        const auto observation = session::observe(world, session::Seat::host, map, false);
        return observation && observation->controller == controller;
    }
}

travel::Prepared::Prepared(U::UWorld* world, U::UObject* controller, U::UObject* statics,
                           U::UObject* function, std::string_view map, bool listen)
    : world_{world}, controller_{controller}, statics_{statics}, function_{function},
      map_{map.begin(), map.end()}, listen_{listen}
{}

std::optional<travel::Prepared> travel::prepare(const title::Input& input, std::string_view map)
{
    if (!available() || !world_path::package(map) || map == title_map || !at_title(input)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{input.world, input.controller, call->statics, call->function, map, true};
}

std::optional<travel::Prepared> travel::prepare_return(U::UWorld* world, U::UObject* controller)
{
    if (!available() || !hosting(world, controller)) return {};
    const auto call = open_level();
    if (!call) return {};
    return Prepared{world, controller, call->statics, call->function, title_map, false};
}

bool travel::request(const Prepared& prepared)
{
    if (!available()) return false;
    auto* world = U::Cast<U::UWorld>(prepared.world_.Get());
    auto* controller = prepared.controller_.Get();
    auto* statics = prepared.statics_.Get();
    auto* function = U::Cast<U::UFunction>(prepared.function_.Get());
    if (!world || !controller || !statics || !function ||
        !(prepared.listen_ ? at_title({world, controller, title::Phase::ready}) : hosting(world, controller))) return false;

    const U::FName map{prepared.map_.c_str(), U::FNAME_Add};
    if (map.IsNone()) return false;
    Parameters arguments{controller, map, true, U::FString{prepared.listen_ ? STR("listen") : STR("")}};
    statics->ProcessEvent(function, &arguments);
    return true;
}
