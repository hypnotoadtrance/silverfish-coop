#pragma once

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_save_scope
{
    struct TitleResult
    {
        bool accepted{}, mutated{};
        std::string_view message;
    };

    struct HostGenerationResult
    {
        RC::Unreal::UObject* save{};
        std::string_view reason;
    };

    TitleResult select_at_title(RC::Unreal::UWorld* world, std::string_view id);
    TitleResult release_at_title(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller, std::string_view id);
    HostGenerationResult load_host_generation(RC::Unreal::UWorld* world, std::string_view id, std::string_view generation);
    HostGenerationResult prepare_host_resume(RC::Unreal::UWorld* world, std::string_view id, std::string_view generation);
    bool host_resume_installed(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    TitleResult rollback_host_resume_at_title(RC::Unreal::UWorld* world, std::string_view id);
    void cleanup_retired_host_resume();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool active();
    std::string selected_id();
    void clear();
    void uninstall_hooks();
}
