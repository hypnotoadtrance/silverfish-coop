#pragma once

#include "save_scope.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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
        bool attached{};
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
    RC::Unreal::UObject* find_retained(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view character);
    bool travel_checkpoint_matches(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::span<const TravelSave> guests, bool allow_rebound = false,
        std::span<const std::string_view> absent = {});
    bool retire_travel_source(const session_observation::HostRoster& destination, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view source);
    struct LiveGuest
    {
        RC::Unreal::AActor* pawn{};
        RC::Unreal::UObject *controller{}, *connection{}, *save{};
        std::string_view character, pawn_name;
    };

    // The views belong to this synchronous game-thread census.
    std::vector<LiveGuest> live_guests(const session_observation::HostRoster& roster,
        RC::Unreal::UObject* stock, std::string_view scope);
    void refresh_personal_effects(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, bool approval_changed);
    std::string status_rows(const session_observation::HostRoster& roster, RC::Unreal::UObject* stock, std::string_view scope);
    native_save_scope::TitleResult close_scope(const native_title_entry::Input& title, std::string_view scope);
}
