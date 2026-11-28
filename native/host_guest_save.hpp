#pragma once

#include "save_scope.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace silverfish::native_host_guest_save
{
    struct CreatorProfile
    {
        std::string_view name, appearance, profile;
    };

    struct BindRequest
    {
        std::string_view scope, character, pawn, controller, connection, generation;
        std::optional<double> health;
        std::optional<CreatorProfile> creator;
    };

    struct BindResult
    {
        RC::Unreal::UObject* save{};
        std::string_view reason;
        bool rebound{}, restored{};
        int backpack{}, equipment{};
    };

    struct TravelSave
    {
        std::string_view character, generation;
    };

    // The worker authenticated the character to this exact stock roster member.
    BindResult bind(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock, const BindRequest& request);
    native_save_scope::TitleResult reconcile(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope);
    native_save_scope::TitleResult retain(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view character, std::string_view pawn);
    native_save_scope::TitleResult capture(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view character, std::string_view pawn, std::string_view generation);
    native_save_scope::TitleResult release_retained(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view character, std::string_view generation = {});
    RC::Unreal::UObject* find_live(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view character, std::string_view pawn);
    bool travel_checkpoint_matches(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::span<const TravelSave> guests);
    bool retire_travel_source(const session_observation::HostRoster& destination, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view source);
    std::string status_rows(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock, std::string_view scope);
    native_save_scope::TitleResult close_scope(const native_title_entry::Input& title, std::string_view scope);
}
