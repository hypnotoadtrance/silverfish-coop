#pragma once

#include "host_guest_save.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace silverfish::native_stock_creator { struct Observation; }
namespace silverfish::native_host_travel { struct Arrival; }
namespace silverfish::native_stock_rest { struct RecoveryAnchor; struct RecoveryRoute; }
namespace silverfish::native_zone { struct ExitRequest; }

namespace silverfish::native_host_resume
{
    // Called only by the native command owner on the game thread.
    bool active();
    bool observation_due();
    native_save_scope::TitleResult begin(const native_title_entry::Input& title, std::string_view id,
        std::string_view generation, std::string_view map, std::uint16_t port);
    native_save_scope::TitleResult capture(RC::Unreal::UWorld* world, std::string_view id, std::string_view generation);
    native_save_scope::TitleResult change_zone(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view current_map, std::string_view destination);
    native_save_scope::TitleResult leave(RC::Unreal::UWorld* world, std::string_view id);
    bool preserve_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen, bool remote);
    bool poll(RC::Unreal::UWorld* world, const std::optional<native_title_entry::Input>& title);
    void close(RC::Unreal::UWorld* world, const std::optional<native_title_entry::Input>& title);
    void abandon();
    std::string status_rows();

    struct OrdinaryObservation
    {
        session_observation::Phase phase{session_observation::Phase::opening};
        std::string_view scope, generation;
        std::string map;
        std::uint16_t port{};
        std::optional<session_observation::Snapshot> connection;
        std::optional<session_observation::HostRoster> roster;
        std::optional<native_save_scope::HostPreparation> restored;
        std::string_view diagnostic;
        std::string_view creator_working_slot;
        const native_save_scope::HostCapture* captured{};
        const native_host_travel::Arrival* arrival{};
        std::string_view recovery_wipe;
        const native_stock_rest::RecoveryAnchor* recovery_anchor{};
        std::string_view matrix_trip;
    };

    bool ordinary_active();
    native_save_scope::TitleResult begin_ordinary(const native_title_entry::Input& title, std::string_view id,
        std::string_view generation, std::string_view map, std::uint16_t port, std::optional<double> carry);
    native_save_scope::TitleResult capture_ordinary(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view generation, std::string_view expected_map);
    native_save_scope::TitleResult change_ordinary_zone(RC::Unreal::UWorld* world, std::string_view id,
        const native_zone::ExitRequest& route, std::string_view host_generation,
        std::span<const native_host_guest_save::TravelSave> guests);
    // The worker has committed the item's debit, destination, and exact travel roster.
    native_save_scope::TitleResult change_ordinary_scripted(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view kind, std::string_view guid, std::string_view source, std::string_view destination,
        std::string_view entrance, std::string_view host_generation,
        std::span<const native_host_guest_save::TravelSave> guests);
    // A remaining stack is required for departure. Return uses the committed stock bed.
    native_save_scope::TitleResult change_ordinary_dream(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view direction, std::string_view source, std::string_view destination, std::string_view bed,
        std::string_view kind, std::string_view guid, std::optional<std::int32_t> remaining,
        std::string_view host_generation, std::span<const native_host_guest_save::TravelSave> guests);
    // Matrix departure consumes a verified payment and its committed destination pose.
    native_save_scope::TitleResult change_ordinary_matrix(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view source, std::string_view destination, std::string_view guid, std::string_view trip,
        std::string_view host_generation, std::span<const native_host_guest_save::TravelSave> guests);
    // The wipe owner has verified its downed roster and settled stock recovery inventory.
    native_save_scope::TitleResult change_ordinary_recovery(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view wipe_id, const native_stock_rest::RecoveryRoute& route, std::string_view host_generation,
        std::span<const native_host_guest_save::TravelSave> guests, std::span<const std::string_view> absent);
    native_save_scope::TitleResult adopt_creator_host(RC::Unreal::UWorld* world,
        const native_stock_creator::Observation& observed);
    bool accept_ordinary_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen, bool remote);
    // The snapshot and its engine pointers are borrowed for the synchronous game-thread caller.
    std::optional<OrdinaryObservation> observe_ordinary(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& title);
    std::string_view place_ordinary_returning_guest(const session_observation::HostRoster& roster,
        const native_host_guest_save::BindRequest& binding, RC::Unreal::UObject* detached_save);
    native_save_scope::TitleResult return_ordinary(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& title, std::string_view id);
    native_save_scope::TitleResult finish_ordinary(const native_title_entry::Input& title, std::string_view id);
}
