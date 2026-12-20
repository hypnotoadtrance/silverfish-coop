#pragma once

#include "save_scope.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UPendingNetGame; }

namespace silverfish::native_stock_rest
{
    struct RecoveryRoute;
    struct RecoveryAnchor;
    struct RecoveryPlacement;
    struct RecoveryResult;
}

namespace silverfish::native_guest_join
{
    // All lifecycle operations run on Unreal's game thread.
    bool active();
    bool ordinary_active();
    bool observation_due();
    bool awaiting_rejoin();

    struct OrdinaryStatus
    {
        session_observation::Role role{session_observation::Role::client};
        session_observation::Phase phase{session_observation::Phase::joining};
        std::string map;
        int clients{};
        bool server{};
        std::optional<session_observation::Snapshot> connection;
        std::optional<native_save_scope::GuestStart> world_start;
        std::string_view diagnostic;
        std::string_view pending_pawn;
    };

    enum class OrdinaryPoll { status_only, when_due };

    // Backend objects and world-start strings are borrowed for a synchronous game-thread read.
    // The optional title context must come from the current qualified stock title.
    // The recurring publisher may also poll and consume its successful bound snapshot in this call.
    std::optional<OrdinaryStatus> observe_ordinary(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& title, OrdinaryPoll poll = OrdinaryPoll::status_only);

    native_save_scope::TitleResult set_travel_cover(RC::Unreal::UWorld*, RC::Unreal::UObject* controller,
        std::string_view scope, std::string_view session, std::string_view visit, std::string_view destination);
    bool travel_cover_pending();
    void refresh_travel_cover(RC::Unreal::UWorld*, RC::Unreal::UObject* controller = nullptr);
    std::string travel_cover_rows(RC::Unreal::UWorld*);

    struct ClockSeat
    {
        RC::Unreal::AActor* pawn;
        RC::Unreal::UObject *controller, *driver, *connection, *save;
    };

    // The authenticated worker already admitted this exact visit and private save.
    bool clock_visit_matches(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map);
    std::optional<ClockSeat> clock_seat(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map);

    struct OrdinaryVisit
    {
        std::string_view session, visit, map, scope;
        RC::Unreal::UObject* save;
    };
    std::optional<OrdinaryVisit> ordinary_visit(const session_observation::Snapshot& snapshot);
    bool ordinary_visit_matches(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view map, std::string_view scope);
    // Record stock outcomes during a brief census gap only after checking the live local pawn and private save.
    // Command handlers and report publication still require ordinary_visit_matches or ordinary_visit.
    bool ordinary_local_report_matches(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view map, std::string_view scope);

    inline std::optional<OrdinaryVisit> ordinary_health_visit(const session_observation::Snapshot& snapshot)
    {
        return ordinary_visit(snapshot);
    }

    struct RecoveryVisit
    {
        std::string_view scope, session, source_visit, destination_visit, wipe, character;
    };

    // The worker authenticates the confirmed wipe before authorizing travel
    // and uses the host's verified destination receipt after the private save rebinds.
    native_save_scope::TitleResult authorize_recovery_arrival(RC::Unreal::UWorld* source,
        const RecoveryVisit&, const native_stock_rest::RecoveryRoute&);
    native_stock_rest::RecoveryResult apply_recovery_arrival(RC::Unreal::UWorld* destination,
        const RecoveryVisit&, std::string_view local_pawn, const native_stock_rest::RecoveryAnchor&,
        const native_stock_rest::RecoveryPlacement&, const native_stock_rest::RecoveryRoute* committed_route = nullptr);

    native_save_scope::TitleResult begin(const native_title_entry::Input& title, std::string_view id,
        const native_save_scope::GuestStart& start, std::uint16_t port);
    // The ordinary worker has already selected and prepared this exact save.
    native_save_scope::TitleResult begin_ordinary(const native_title_entry::Input& title, std::string_view id,
        std::string_view session, std::string_view visit, std::string_view map, std::uint16_t port,
        RC::Unreal::UObject* prepared_save, const std::optional<native_save_scope::GuestStart>& start);
    // Prepare or retain the private save before accepting a scoped native guest visit.
    native_save_scope::TitleResult begin_ordinary(const native_title_entry::Input& title, std::string_view id,
        std::string_view session, std::string_view visit, std::string_view map, std::uint16_t port,
        const std::optional<native_save_scope::GuestStart>& start, std::string_view request = {});
    inline constexpr std::string_view joined_before_return = "stock native guest joined before recovery";
    native_save_scope::TitleResult return_ordinary(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& current, std::string_view id,
        std::string_view pending_request = {});
    // Retire the held ordinary owner before the worker releases the save route.
    native_save_scope::TitleResult finish_ordinary(const native_title_entry::Input& title, std::string_view id);
    // Leave the connected world via stock travel and retain the guest save at
    // title for exactly this next visit, map, and private relay port.
    native_save_scope::TitleResult prepare_rejoin(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view session, std::string_view current_visit, std::string_view next_visit,
        std::string_view destination, std::uint16_t port);
    native_save_scope::TitleResult leave(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& title,
        std::string_view id, std::string_view session, std::string_view visit);
    bool accept_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen,
        std::wstring_view host, int port, RC::Unreal::UPendingNetGame* pending);
    bool poll(RC::Unreal::UWorld* world, const std::optional<native_title_entry::Input>& title);
    void close();
    std::string status_rows();
}
