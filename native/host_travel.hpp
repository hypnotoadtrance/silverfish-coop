#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <Unreal/FWeakObjectPtr.hpp>

namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::native_title_entry { struct Input; }

namespace silverfish::native_host_travel
{
    class Prepared
    {
        Prepared(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
                 RC::Unreal::UObject* statics, RC::Unreal::UObject* function, std::string_view map, bool listen);

        RC::Unreal::FWeakObjectPtr world_, controller_, statics_, function_;
        std::wstring map_;
        bool listen_;

        friend std::optional<Prepared> prepare(const native_title_entry::Input&, std::string_view);
        friend std::optional<Prepared> prepare_return(RC::Unreal::UWorld*, RC::Unreal::UObject*);
        friend bool request(const Prepared&);
    };

    // The caller qualifies the destination and owns the listener and save scope.
    std::optional<Prepared> prepare(const native_title_entry::Input& input, std::string_view map);
    std::optional<Prepared> prepare_return(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller);
    // Success means stock OpenLevel was called. Observe the new world separately.
    bool request(const Prepared& prepared);
}
