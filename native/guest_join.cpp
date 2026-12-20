#include "guest_join.hpp"
#include "guest_clock.hpp"
#include "guest_health.hpp"
#include "guest_reload_input.hpp"
#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "local_bridge.hpp"
#include "resident_party_view.hpp"
#include "session_observation.hpp"
#include "stock_rest.hpp"
#include "title_surface.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>
#include <vector>

#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace join = silverfish::native_guest_join;
    namespace rest = silverfish::native_stock_rest;
    namespace party = silverfish::native_resident_party_view;
    namespace save = silverfish::native_save_scope;
    namespace census = silverfish::session_observation;
    namespace travel = silverfish::native_host_travel;
    namespace title = silverfish::native_title_entry;
    using Clock = std::chrono::steady_clock;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";
    constexpr std::wstring_view title_package = L"/Game/Classes/Maps/MainMenu_P";
    constexpr auto timeout = std::chrono::seconds{15};
    // Covers the worker's initial wait and the one grace period for an active join.
    constexpr auto ordinary_join_timeout = std::chrono::seconds{33};
    constexpr auto transition_poll = std::chrono::milliseconds{50};
    constexpr auto connection_poll = std::chrono::milliseconds{250};
    constexpr auto binding_grace = std::chrono::milliseconds{750};

    enum class Stage { joining, connected, disconnected, leaving, returning_for_rejoin, held_title };

    struct Rejoin
    {
        std::string visit, map;
        std::uint16_t port;

        bool matches(std::string_view next_visit, std::string_view destination, std::uint16_t endpoint) const
        {
            return visit == next_visit && map == destination && port == endpoint;
        }
    };

    struct WorldStart
    {
        std::int32_t seed;
        std::int64_t milliseconds;
        silverfish::native_fresh_clock::StaticSeed static_seed;
    };

    struct RecoveryReceipt
    {
        U::FWeakObjectPtr pawn;
        rest::RecoveryAnchor anchor;
        rest::RecoveryPlacement requested;
        std::optional<rest::RecoveryPlacement> applied;
    };

    struct RecoveryArrival
    {
        std::string source_visit, destination_visit, wipe, character;
        rest::RecoveryRoute route;
        U::FWeakObjectPtr source, save;
        std::optional<RecoveryReceipt> receipt;

        bool matches(const join::RecoveryVisit& visit) const
        {
            return source_visit == visit.source_visit && destination_visit == visit.destination_visit &&
                wipe == visit.wipe && character == visit.character;
        }
    };

    struct Guest
    {
        std::string id, session, visit, map;
        std::wstring package;
        std::optional<WorldStart> world_start;
        std::uint16_t port;
        U::FWeakObjectPtr source, save, world, driver, server;
        std::string pawn, connection;
        U::FWeakObjectPtr return_source;
        Stage stage{Stage::joining};
        bool returning{}, closing{};
        Clock::time_point deadline{}, next_poll{};
        std::string_view error;
        std::optional<Rejoin> rejoin;
        std::vector<std::string> earlier_visits;
        // A rejoin does not consume its authorization until the new pawn binds.
        std::unique_ptr<Guest> held_visit;
        bool ordinary{}, ordinary_return_requested{};
        U::FWeakObjectPtr ordinary_instance;
        std::optional<RecoveryArrival> recovery;
        std::string ordinary_request;
        std::optional<Clock::time_point> missing_binding_since;

        save::GuestStart start() const
        {
            const auto& clock = *world_start;
            return {session, visit, map, clock.seed, clock.milliseconds, clock.static_seed};
        }
        travel::GuestConnection network() const { return {driver.Get(), server.Get()}; }
    };
    thread_local std::optional<Guest> guest;

    struct TravelCover
    {
        std::string scope, session, visit, destination;
        U::FWeakObjectPtr source, world, widget;
        Clock::time_point deadline, retry{};
        bool cue{}, shown{};
        std::string_view failure;
    };
    thread_local std::optional<TravelCover> travel_cover;

    save::TitleResult refused(std::string_view reason) { return {false, false, reason}; }

    bool visit_id(std::string_view id)
    {
        return id.size() == 32 && id.find_first_not_of('0') != id.npos && std::ranges::all_of(id, [](char byte) {
            return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
        });
    }

    bool valid_rejoin_target(std::string_view next_visit, std::string_view destination)
    {
        const auto& lineage = guest->held_visit ? *guest->held_visit : *guest;
        return visit_id(next_visit) && silverfish::world_path::package(destination) && destination != title_map &&
            (!guest->held_visit || next_visit == guest->visit || next_visit != lineage.visit) &&
            std::ranges::none_of(lineage.earlier_visits, [next_visit](const std::string& visit) { return visit == next_visit; });
    }

    bool recovery_character(std::string_view scope, std::string_view character)
    {
        if (character.size() != 36 || !visit_id(scope)) return false;
        for (std::size_t index = 0; index < character.size(); ++index)
        {
            if (index == 8 || index == 13 || index == 18 || index == 23)
            {
                if (character[index] != '-') return false;
            }
            else
            {
                if (character[index] != scope.front()) return false;
                scope.remove_prefix(1);
            }
        }
        return scope.empty();
    }

    bool recovery_scope(const join::RecoveryVisit& visit)
    {
        return guest && guest->ordinary && guest->id == visit.scope && guest->session == visit.session &&
            visit_id(visit.wipe) && visit_id(visit.source_visit) && visit_id(visit.destination_visit) &&
            visit.source_visit != visit.destination_visit && recovery_character(visit.scope, visit.character);
    }

    bool same_placement(const rest::RecoveryPlacement& first, const rest::RecoveryPlacement& second)
    {
        return first.character == second.character && first.pawn == second.pawn &&
            first.position == second.position && first.health == second.health;
    }

    bool returning_to_title()
    {
        return guest->stage == Stage::leaving || guest->stage == Stage::returning_for_rejoin;
    }

    std::optional<census::Snapshot> observe(U::UWorld* world, bool read_save, std::string_view* failure = nullptr)
    {
        const auto network = guest->network();
        if (!world || !network.driver || !network.server)
        {
            if (failure) *failure = !guest->error.empty() ? guest->error :
                "Unreal has not handed off the pending stock guest connection";
            return {};
        }
        auto current = failure ? census::observe(world, census::Seat::guest, guest->map, read_save, *failure) :
            census::observe(world, census::Seat::guest, guest->map, read_save);
        if (!current) return {};
        if (current->driver != network.driver || current->server_connection != network.server)
        {
            if (failure) *failure = "The destination connection differs from the accepted pending guest connection";
            return {};
        }
        if (current->pawns.empty() || current->pawns.front().guest_slot != 0)
        {
            if (failure) *failure = "The destination census did not qualify a local guest pawn";
            return {};
        }
        return current;
    }

    bool guest_view_matches(U::UWorld* world)
    {
        return guest->ordinary ? save::prepared_guest_matches(world, guest->id, guest->save.Get())
                               : save::guest_view_matches(world, guest->id, guest->save.Get());
    }

    std::optional<census::Snapshot> observe_bound_guest(U::UWorld* world)
    {
        if (guest->world.Get() != world) return {};
        auto connection = observe(world, false);
        census::Pawn local;
        // The all-pawn census hides shared saves. Only the possessed pawn may supply this private health.
        if (!connection || !guest_view_matches(world) ||
            !census::read_pawn(world, connection->pawns.front().actor, true, local) || local.save != guest->save.Get())
            return {};
        connection->pawns.front().health = local.health;
        return connection;
    }

    std::optional<U::UObject*> object_field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<U::FObjectProperty>(owner->GetPropertyByNameInChain(name)) : nullptr;
        if (!property || property->GetArrayDim() != 1) return {};
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner));
    }

    void clear_travel_cover(U::UWorld* world)
    {
        if (auto previous = std::exchange(travel_cover, std::nullopt);
            previous && world && previous->world.Get() == world)
            silverfish::native_title_surface::remove_stock_travel_cover(previous->widget.Get());
    }

    bool owns_travel_cover()
    {
        return guest && guest->ordinary && !guest->closing && travel_cover && guest->save.Get() &&
            save::selected_id() == travel_cover->scope && guest->id == travel_cover->scope &&
            guest->session == travel_cover->session;
    }

    bool mount_travel_cover(U::UWorld* world, U::UObject* controller)
    {
        if (!world || object_field(world, STR("OwningGameInstance")) != guest->ordinary_instance.Get() ||
            !guest->ordinary_instance.Get()) return false;
        auto& cover = *travel_cover;
        if (cover.world.Get() == world &&
            silverfish::native_title_surface::stock_travel_cover_mounted(cover.widget.Get())) return true;
        // A previously mounted widget can be torn down in the same
        // world as the travel. Reattach it without waiting for a retry.
        if (cover.world.Get() == world && !cover.widget.Get() && Clock::now() < cover.retry) return false;
        cover.world = world;
        cover.retry = Clock::now() + std::chrono::milliseconds{16};
        const bool source = cover.source.Get() == world;
        auto* widget = silverfish::native_title_surface::show_stock_travel_cover(
            world, controller, !source || cover.shown, cover.failure);
        cover.widget = widget;
        if (!widget) return false;
        cover.retry = {};
        if (!cover.shown) cover.cue = silverfish::native_title_surface::play_stock_travel_cue(world);
        cover.shown = true;
        return true;
    }

    bool connection_retired(U::UWorld* world)
    {
        const auto network = guest->network();
        if (!network.driver || !network.server) return true;
        const auto driver = object_field(world, STR("NetDriver"));
        if (!driver) return false;
        if (*driver != network.driver) return true;
        const auto server = object_field(*driver, STR("ServerConnection"));
        return server && *server != network.server;
    }

    bool wait_for_guest_binding(U::UWorld* world, Clock::time_point now)
    {
        if (!guest->ordinary || guest->closing || guest->ordinary_return_requested || !world ||
            guest->world.Get() != world || guest->pawn.empty() || !guest->ordinary_instance.Get() ||
            object_field(world, STR("OwningGameInstance")) != guest->ordinary_instance.Get() ||
            !guest->save.Get() || save::selected_id() != guest->id) return false;
        const auto network = guest->network();
        if (!network.driver || !network.server || object_field(world, STR("NetDriver")) != network.driver ||
            object_field(network.driver, STR("World")) != world ||
            object_field(network.driver, STR("ServerConnection")) != network.server ||
            object_field(network.server, STR("Driver")) != network.driver) return false;
        if (!guest->missing_binding_since) guest->missing_binding_since = now;
        return now - *guest->missing_binding_since < binding_grace;
    }

    bool owns_return_connection(U::UWorld* world)
    {
        const auto driver = object_field(world, STR("NetDriver"));
        if (!driver) return false;
        if (!*driver) return true;
        const auto network = guest->network();
        if (*driver != network.driver) return false;
        const auto server = object_field(*driver, STR("ServerConnection"));
        // Unreal may leave the closed source connection installed after it
        // has retired the replicated pawn. It still belongs to this visit.
        return server && (!*server || *server == network.server);
    }

    bool owns_unbound_arrival(U::UWorld* world)
    {
        auto* instance = guest->ordinary_instance.Get();
        auto* driver = guest->driver.Get();
        if (guest->stage != Stage::joining || !instance || !driver ||
            object_field(world, STR("OwningGameInstance")) != instance ||
            object_field(world, STR("NetDriver")) != driver || census::world_package(world) != guest->map)
            return false;
        const auto authority = object_field(world, STR("AuthorityGameMode"));
        const auto server = object_field(driver, STR("ServerConnection"));
        // LoadMap qualified the driver and connection before the local pawn could bind.
        return authority && !*authority && server && (!*server || *server == guest->server.Get());
    }

    bool owns_replacement_world(U::UWorld* world)
    {
        auto* instance = guest->ordinary_instance.Get();
        if (guest->stage != Stage::disconnected || !instance ||
            object_field(world, STR("OwningGameInstance")) != instance) return false;
        const auto driver = object_field(world, STR("NetDriver"));
        if (!driver) return false;
        if (!*driver || owns_return_connection(world)) return true;
        const auto server = object_field(*driver, STR("ServerConnection"));
        const auto authority = object_field(world, STR("AuthorityGameMode"));
        // Stock can leave the current viewport in a replacement world during
        // a failed client browse. It must have neither a foreign server nor
        // a locally authoritative listen game before this visit can leave it.
        return server && !*server && authority && !*authority;
    }

    void retire_ordinary_gameplay()
    {
        if (!guest->ordinary) return;
        silverfish::native_guest_clock::retire_ordinary();
        silverfish::native_guest_health::retire_ordinary();
        silverfish::native_guest_reload_input::retire_ordinary();
    }

    void start_return()
    {
        retire_ordinary_gameplay();
        const bool rejoining = !guest->closing && (guest->ordinary || guest->rejoin || guest->held_visit);
        guest->stage = rejoining ? Stage::returning_for_rejoin : Stage::leaving;
        guest->returning = false;
        guest->deadline = Clock::now() + timeout;
        guest->next_poll = {};
        guest->error = {};
        if (!guest->ordinary) census::update_phase(census::PhaseAction::leave);
    }

    save::TitleResult request_leave(U::UWorld* world, const std::optional<title::Input>& at_title)
    {
        if (returning_to_title()) return {true, false, "stock guest return already requested"};
        auto departure = std::optional<travel::Prepared>{};
        if (at_title && guest->source.Get() == world && guest->stage == Stage::joining)
            departure = travel::prepare_pending_guest_return(*at_title);
        else if (guest->world.Get() == world)
        {
            if (const auto current = observe(world, false))
                departure = travel::prepare_guest_return(world, current->controller, guest->network());
        }
        if (!departure) return refused("The stock guest return to title is unavailable");
        if (!travel::request(*departure)) return refused("The stock guest return to title was refused");
        if (!returning_to_title()) start_return();
        return {true, true, "stock native guest return to title requested"};
    }

    save::TitleResult release_title(const title::Input& current)
    {
        save::TitleResult result;
        if (const auto id = save::selected_id(); id == guest->id)
            result = save::release_at_title(current.world, current.controller, guest->id);
        else if (id.empty())
        {
            const auto error = title::refresh_singleplayer(current);
            result = error.empty() ? save::TitleResult{true, true, "restored stock singleplayer save"} : refused(error);
        }
        else result = refused("The returning guest save scope changed");
        if (!result.accepted) return result;
        if (!guest->ordinary) census::reset_phase();
        guest.reset();
        return result;
    }

    bool report_error(std::string_view message)
    {
        if (guest->error == message) return false;
        guest->error = message;
        return true;
    }

    bool finish_return(const title::Input& current)
    {
        if (!guest->ordinary && (guest->stage != Stage::returning_for_rejoin || guest->closing))
        {
            const auto result = release_title(current);
            return result.accepted || report_error(result.message);
        }
        if (save::selected_id() != guest->id || !guest->save.Get())
            return report_error("The returning guest save scope changed before rejoin");

        const bool ordinary_return_requested = guest->ordinary_return_requested;
        if (auto held = std::move(guest->held_visit)) guest.emplace(std::move(*held));
        guest->ordinary_return_requested = ordinary_return_requested;
        if (!guest->rejoin && !guest->ordinary) return report_error("The returning guest authorization was lost");

        // Stock has already torn down the old client world. Keep the scoped
        // save allocation until the authorized visit consumes it or we leave.
        guest->source = current.world;
        guest->world.Reset();
        guest->driver.Reset();
        guest->server.Reset();
        guest->return_source.Reset();
        guest->returning = false;
        guest->pawn.clear();
        guest->connection.clear();
        guest->error = {};
        guest->stage = Stage::held_title;
        if (!guest->ordinary) census::reset_phase();
        return true;
    }
}

static bool poll_guest(U::UWorld* world, const std::optional<title::Input>& current,
    std::optional<census::Snapshot>* checked_connection);

bool join::active() { return guest.has_value(); }

bool join::ordinary_active() { return guest && guest->ordinary; }

bool join::observation_due()
{
    return guest && (guest->stage != Stage::held_title || guest->closing) && Clock::now() >= guest->next_poll;
}

bool join::awaiting_rejoin() { return guest && guest->stage == Stage::held_title && !guest->closing; }

static bool connected_visit_matches(U::UWorld* world, std::string_view visit, std::string_view map)
{
    return U::IsInGameThreadRaw() && world && join::ordinary_active() && guest->stage == Stage::connected &&
        !guest->closing && !guest->ordinary_return_requested && guest->world.Get() == world &&
        !guest->session.empty() && guest->visit == visit && guest->map == map && guest->save.Get() &&
        save::selected_id() == guest->id && !connection_retired(world);
}

bool join::clock_visit_matches(U::UWorld* world, std::string_view visit, std::string_view map)
{
    return connected_visit_matches(world, visit, map) && !guest->missing_binding_since;
}

std::optional<join::ClockSeat> join::clock_seat(U::UWorld* world, std::string_view visit, std::string_view map)
{
    if (!clock_visit_matches(world, visit, map) || !guest_view_matches(world)) return {};
    const auto current = observe(world, false);
    if (!current) return {};
    return ClockSeat{current->pawns.front().actor, current->controller, current->driver, current->server_connection, guest->save.Get()};
}

std::optional<join::OrdinaryVisit> join::ordinary_visit(const census::Snapshot& snapshot)
{
    if (!ordinary_active() || !clock_visit_matches(snapshot.world, guest->visit, snapshot.map) ||
        snapshot.driver != guest->driver.Get() || snapshot.server_connection != guest->server.Get() ||
        snapshot.pawns.empty() || snapshot.pawns.front().guest_slot != 0 ||
        snapshot.pawns.front().controller != snapshot.controller || !guest_view_matches(snapshot.world)) return {};
    return OrdinaryVisit{guest->session, guest->visit, guest->map, guest->id, guest->save.Get()};
}

bool join::ordinary_visit_matches(U::UWorld* world, std::string_view session, std::string_view visit,
    std::string_view map, std::string_view scope)
{
    return clock_visit_matches(world, visit, map) && guest->session == session && guest->id == scope;
}

bool join::ordinary_local_report_matches(U::UWorld* world, std::string_view session, std::string_view visit,
    std::string_view map, std::string_view scope)
{
    return connected_visit_matches(world, visit, map) && guest->session == session && guest->id == scope &&
        (!guest->missing_binding_since || wait_for_guest_binding(world, Clock::now()));
}

save::TitleResult join::authorize_recovery_arrival(U::UWorld* world, const RecoveryVisit& visit,
    const rest::RecoveryRoute& route)
{
    if (!U::IsInGameThreadRaw() || !recovery_scope(visit) ||
        !ordinary_visit_matches(world, visit.session, visit.source_visit, route.source, visit.scope) ||
        route.source == route.destination || !valid_rejoin_target(visit.destination_visit, route.destination))
        return refused("guest_wipe_source_scope_unavailable");
    const auto seat = clock_seat(world, visit.source_visit, route.source);
    if (!seat || !seat->save) return refused("guest_wipe_source_save_unavailable");
    if (guest->recovery && guest->recovery->source_visit == visit.source_visit)
    {
        const auto& existing = *guest->recovery;
        return existing.matches(visit) && existing.route == route && existing.source.Get() == world &&
                existing.save.Get() == seat->save
            ? save::TitleResult{true, false, "guest_wipe_arrival_authorized"}
            : refused("guest_wipe_arrival_already_authorized");
    }
    if (!silverfish::native_zone::cooked_campaign_world(route.destination))
        return refused("guest_wipe_destination_package_unavailable");
    guest->recovery = RecoveryArrival{std::string{visit.source_visit}, std::string{visit.destination_visit},
        std::string{visit.wipe}, std::string{visit.character}, route, world, seat->save, {}};
    return {true, true, "guest_wipe_arrival_authorized"};
}

rest::RecoveryResult join::apply_recovery_arrival(U::UWorld* world, const RecoveryVisit& visit,
    std::string_view local_pawn, const rest::RecoveryAnchor& anchor, const rest::RecoveryPlacement& placement,
    const rest::RecoveryRoute* committed_route)
{
    if (!U::IsInGameThreadRaw() || !recovery_scope(visit) ||
        !ordinary_visit_matches(world, visit.session, visit.destination_visit, anchor.map, visit.scope) ||
        placement.character != visit.character || placement.pawn.size() > 512)
        return {rest::Outcome::refused, "guest_wipe_arrival_scope_unavailable", {}};

    const bool restore = committed_route && !guest->recovery;
    if (!restore && (!guest->recovery || !guest->recovery->matches(visit) ||
        guest->recovery->route.destination != anchor.map || guest->recovery->source.Get() == world ||
        (committed_route && guest->recovery->route != *committed_route)))
        return {rest::Outcome::refused, "guest_wipe_arrival_scope_unavailable", {}};

    const auto seat = clock_seat(world, visit.destination_visit, anchor.map);
    if (!seat || !seat->pawn || !seat->save || (!restore && seat->save != guest->recovery->save.Get()) ||
        local_pawn != RC::to_utf8_string(seat->pawn->GetFullName()))
        return {rest::Outcome::refused, "guest_wipe_arrival_save_or_pawn_changed", {}};
    const auto same_seat = [&] {
        if (!ordinary_visit_matches(world, visit.session, visit.destination_visit, anchor.map, visit.scope)) return false;
        const auto current = clock_seat(world, visit.destination_visit, anchor.map);
        return current && current->pawn == seat->pawn && current->save == seat->save &&
            current->controller == seat->controller && current->connection == seat->connection;
    };
    const auto same_recovery = [&] {
        return guest->recovery && guest->recovery->matches(visit) && guest->recovery->save.Get() == seat->save;
    };
    if (guest->recovery && guest->recovery->receipt)
    {
        const auto& receipt = *guest->recovery->receipt;
        if (receipt.pawn.Get() != seat->pawn || receipt.anchor != anchor || !same_placement(receipt.requested, placement))
            return {rest::Outcome::refused, "guest_wipe_arrival_receipt_changed", {}};
        if (receipt.applied) return {rest::Outcome::applied, {}, {*receipt.applied}};
    }

    const party::Target target{world, seat->driver, seat->connection, seat->pawn, seat->controller,
        seat->save, nullptr, visit.scope, visit.destination_visit, anchor.map, party::Seat::guest};
    const rest::RecoveryRoute route = restore ? *committed_route : guest->recovery->route;
    rest::RecoveryPlacement local = placement;
    local.pawn = local_pawn;
    if (!guest->recovery || !guest->recovery->receipt)
    {
        const auto preflight = rest::recover_arrived_local(target, route, anchor, local, true);
        if (preflight.outcome != rest::Outcome::inspected) return preflight;
        if (!same_seat() || (restore ? guest->recovery.has_value() : !same_recovery() || guest->recovery->receipt))
            return {rest::Outcome::refused, "guest_wipe_arrival_scope_changed", {}};
        if (restore)
            guest->recovery = RecoveryArrival{std::string{visit.source_visit}, std::string{visit.destination_visit},
                std::string{visit.wipe}, std::string{visit.character}, route, {}, seat->save, {}};
        guest->recovery->receipt = RecoveryReceipt{seat->pawn, anchor, placement, {}};
    }
    auto result = rest::recover_arrived_local(target, route, anchor, local);
    if (result.outcome != rest::Outcome::applied) return result;
    // Stock teleport may re-enter engine hooks. Verify the route and private
    // owner again before publishing an applied receipt.
    if (!same_seat() || !same_recovery() || !guest->recovery->receipt || guest->recovery->receipt->pawn.Get() != seat->pawn ||
        result.placements.size() != 1)
        return {rest::Outcome::unverified, "guest_wipe_arrival_readback_unavailable", {}};
    guest->recovery->receipt->applied = result.placements.front();
    return result;
}

save::TitleResult join::set_travel_cover(U::UWorld* world, U::UObject* controller, std::string_view scope,
    std::string_view session, std::string_view visit, std::string_view destination)
{
    if (!U::IsInGameThreadRaw() || !ordinary_active() || !world || guest->closing ||
        save::selected_id() != scope || guest->id != scope || guest->session != session || guest->visit != visit ||
        !guest->ordinary_instance.Get() || object_field(world, STR("OwningGameInstance")) != guest->ordinary_instance.Get())
        return refused("The guest travel cover did not match its private visit");
    if (destination == "-")
    {
        if (owns_travel_cover() && travel_cover->visit == visit) clear_travel_cover(world);
        return {true, false, "Guest travel cover cleared"};
    }
    if (!valid_rejoin_target(visit, destination) || destination == guest->map)
        return refused("The guest travel cover destination was invalid");

    const bool at_source = census::world_package(world) == guest->map && guest->world.Get() == world &&
        (guest->stage == Stage::connected || guest->stage == Stage::disconnected);
    const bool at_title = census::world_package(world) == title_map &&
        (guest->stage == Stage::held_title || returning_to_title() || guest->stage == Stage::disconnected);
    if (!at_source && !at_title) return refused("The guest travel cover source changed");
    if (!owns_travel_cover() || travel_cover->visit != visit || travel_cover->destination != destination)
    {
        clear_travel_cover(world);
        travel_cover.emplace(TravelCover{std::string{scope}, std::string{session}, std::string{visit},
            std::string{destination}, at_source ? world : nullptr, {}, {}, Clock::now() + std::chrono::seconds{45}});
    }
    if (!mount_travel_cover(world, controller))
        return refused(travel_cover->failure.empty() ? "The stock guest travel widget is unavailable" :
            travel_cover->failure);
    return {true, true, "Guest travel cover shown"};
}

bool join::travel_cover_pending()
{
    return U::IsInGameThreadRaw() && travel_cover.has_value();
}

void join::refresh_travel_cover(U::UWorld* world, U::UObject* controller)
{
    if (!U::IsInGameThreadRaw() || !travel_cover) return;
    if (!owns_travel_cover() || Clock::now() >= travel_cover->deadline)
    {
        clear_travel_cover(world);
        return;
    }
    mount_travel_cover(world, controller);
}

std::string join::travel_cover_rows(U::UWorld* world)
{
    if (!owns_travel_cover() || travel_cover->world.Get() != world || !travel_cover->widget.Get()) return {};
    const auto& cover = *travel_cover;
    return "native-zone-loading-cover\t" + cover.destination + "\nnative-zone-loading-cue\t" +
        cover.destination + "\tguest\t" + (cover.cue ? "1\n" : "0\n");
}

std::optional<join::OrdinaryStatus> join::observe_ordinary(U::UWorld* world,
    const std::optional<title::Input>& current_title, OrdinaryPoll poll)
{
    if (!U::IsInGameThreadRaw()) return {};
    std::optional<census::Snapshot> checked_connection;
    if (poll == OrdinaryPoll::when_due && observation_due())
        poll_guest(world, current_title, &checked_connection);
    if (!ordinary_active()) return {};
    OrdinaryStatus result;
    result.map = census::world_package(world);
    result.diagnostic = guest->error;
    if (save::selected_id() != guest->id || !guest->save.Get())
    {
        result.phase = census::Phase::disconnected;
        result.diagnostic = "The native guest status lost its private save scope";
        return result;
    }

    const bool held_title = current_title && current_title->world == world && result.map == title_map &&
        guest->stage == Stage::held_title && guest->source.Get() == world &&
        save::guest_owned_at_title(world, guest->id, guest->save.Get());
    if (held_title && guest->ordinary_return_requested)
    {
        result.role = census::Role::idle;
        result.phase = census::Phase::ready;
        census::observe_phase({result.map, true, false, false, false, true});
        return result;
    }

    if (guest->stage == Stage::connected && guest->world.Get() == world)
    {
        auto connection = checked_connection ? std::move(checked_connection) : observe_bound_guest(world);
        if (connection)
        {
            guest->missing_binding_since.reset();
            guest->pawn = connection->pawns.front().name;
            result.phase = census::Phase::connected;
            result.clients = connection->clients;
            result.server = true;
            result.connection = std::move(connection);
            if (guest->world_start) result.world_start = guest->start();
            if (owns_travel_cover() && travel_cover->visit != guest->visit && travel_cover->destination == result.map)
                clear_travel_cover(world);
            census::observe_phase({result.map, true, true, true, true, true});
            return result;
        }
        if (wait_for_guest_binding(world, Clock::now()))
        {
            // Keep the visit while the existing transport waits for its private pawn binding.
            // Publish no pawn census until the normal checks pass again.
            result.phase = census::Phase::connected;
            result.server = true;
            result.pending_pawn = guest->pawn;
            result.diagnostic = "Waiting for the native guest pawn on the current connection";
            return result;
        }
        result.diagnostic = "The scoped native guest connection or pawn save is unavailable";
    }

    if (guest->stage != Stage::joining)
        result.phase = guest->ordinary_return_requested ? census::Phase::leaving : census::Phase::disconnected;
    return result;
}

save::TitleResult join::begin(const title::Input& current, std::string_view id, const save::GuestStart& start,
    std::uint16_t port)
{
    const bool rejoining = awaiting_rejoin();
    if (guest && (guest->ordinary || !rejoining)) return refused("A native guest join is already active");
    if (save::selected_id() != id) return refused("The co-op save scope did not match");
    auto* held_save = rejoining ? guest->save.Get() : nullptr;
    if (rejoining && (!held_save || current.world != guest->source.Get() || guest->id != id ||
        guest->session != start.session || !guest->rejoin || !guest->rejoin->matches(start.visit, start.map, port)))
        return refused("The native guest rejoin did not match the authorized visit");
    const auto departure = travel::prepare_guest(current, port);
    if (!departure) return refused("The stock guest travel request is unavailable");
    const auto staged = save::prepare_guest_start(current.world, current.controller, id, start);
    const auto rollback = [&] (std::string_view reason) -> save::TitleResult {
        if (staged.mutated && !rejoining)
        {
            const auto released = save::release_at_title(current.world, current.controller, id);
            if (!released.accepted) return released;
        }
        return {false, staged.mutated, reason};
    };
    if (!staged.save) return rollback(staged.reason);
    if (rejoining && staged.save != held_save) return rollback("The private guest save changed before rejoin");
    if (!silverfish::native_listener_bind::arm_guest(current.world))
        return rollback("The private co-op guest socket is unavailable");
    auto previous = rejoining ? std::make_unique<Guest>(std::move(*guest)) : nullptr;
    guest.emplace(Guest{std::string{id}, std::string{start.session}, std::string{start.visit}, std::string{start.map},
        {start.map.begin(), start.map.end()}, WorldStart{start.seed, start.milliseconds, start.static_seed}, port,
        U::FWeakObjectPtr{current.world}, U::FWeakObjectPtr{staged.save}});
    guest->held_visit = std::move(previous);
    guest->deadline = Clock::now() + timeout;
    if (census::update_phase(census::PhaseAction::join) && travel::request(*departure))
        return {true, true, rejoining ? "stock native guest rejoin requested" : "stock native guest travel requested"};
    if (auto held = std::move(guest->held_visit)) guest.emplace(std::move(*held));
    else guest.reset();
    census::reset_phase();
    silverfish::native_listener_bind::cancel_guest(current.world);
    return rollback("The stock guest travel request was refused");
}

static save::TitleResult begin_ordinary_guest(const title::Input& current, std::string_view id,
    std::string_view session, std::string_view visit, std::string_view map, std::uint16_t port,
    U::UObject* prepared_save, const std::optional<save::GuestStart>& start, std::string_view request = {})
{
    if (!U::IsInGameThreadRaw() || !visit_id(id) || !visit_id(session) || !visit_id(visit) ||
        !silverfish::world_path::package(map) || map == title_map || !port ||
        (start && (start->session != session || start->visit != visit || start->map != map ||
            start->milliseconds <= 0 || start->milliseconds > silverfish::native_fresh_clock::max_guest_milliseconds)))
        return refused("The native guest visit was invalid");
    const bool rejoining = join::awaiting_rejoin();
    if (guest && (!guest->ordinary || !rejoining)) return refused("A native guest join is already active");
    if (save::selected_id() != id || (prepared_save && !save::guest_prepared_at_title(current.world, id, prepared_save)))
        return refused("The private guest title save was unavailable");
    auto* held_save = rejoining ? guest->save.Get() : nullptr;
    if (rejoining && (!held_save || guest->source.Get() != current.world || guest->id != id || guest->session != session ||
        !save::guest_owned_at_title(current.world, id, held_save) || (prepared_save && prepared_save != held_save) ||
        !valid_rejoin_target(visit, map) || (visit == guest->visit && map != guest->map)))
        return refused("The native guest rejoin did not match the authorized visit");

    const auto departure = travel::prepare_guest(current, port);
    if (!departure) return refused("The stock guest travel request is unavailable");
    const auto staged = prepared_save ? save::GuestGenerationResult{prepared_save, {}}
        : save::prepare_ordinary_guest(current.world, current.controller, id, start);
    if (!staged.save) return {false, staged.mutated, staged.reason};
    if (rejoining && (!join::awaiting_rejoin() || guest->source.Get() != current.world || guest->id != id ||
        guest->session != session || guest->save.Get() != held_save || staged.save != held_save))
        return {false, staged.mutated, "The private guest save changed before rejoin"};
    const auto ownership = save::observe_ordinary_guest(current.world, id);
    if (!ownership || ownership->save != staged.save)
        return {false, staged.mutated, "The native guest could not retain its private GameInstance"};
    if (!silverfish::native_listener_bind::arm_guest(current.world))
        return {false, staged.mutated, "The private co-op guest socket is unavailable"};

    std::optional<WorldStart> clock;
    if (start) clock = WorldStart{start->seed, start->milliseconds, start->static_seed};
    std::optional<RecoveryArrival> recovery;
    // A returning guest may lose its connection after placement but before
    // the worker acknowledges arrival. Preserve authorization for the exact
    // destination and private save, and require a new receipt for the new pawn.
    if (rejoining && guest->recovery && guest->recovery->destination_visit == visit &&
        guest->recovery->route.destination == map && guest->recovery->save.Get() == staged.save &&
        (guest->recovery->source_visit == guest->visit || guest->recovery->destination_visit == guest->visit))
    {
        const auto& held = *guest->recovery;
        recovery = RecoveryArrival{held.source_visit, held.destination_visit, held.wipe, held.character,
            held.route, held.source, held.save, {}};
    }
    auto previous = rejoining ? std::make_unique<Guest>(std::move(*guest)) : nullptr;
    guest.emplace(Guest{std::string{id}, std::string{session}, std::string{visit}, std::string{map},
        {map.begin(), map.end()}, std::move(clock), port, U::FWeakObjectPtr{current.world}, U::FWeakObjectPtr{staged.save}});
    guest->recovery = std::move(recovery);
    guest->held_visit = std::move(previous);
    guest->ordinary = true;
    guest->ordinary_instance = ownership->instance;
    guest->ordinary_request = request;
    guest->deadline = Clock::now() + ordinary_join_timeout;
    if (travel::request(*departure)) return {true, true, "client travel requested"};
    if (auto held = std::move(guest->held_visit)) guest.emplace(std::move(*held));
    else guest.reset();
    silverfish::native_listener_bind::cancel_guest(current.world);
    return {false, staged.mutated, "The stock guest travel request was refused"};
}

save::TitleResult join::begin_ordinary(const title::Input& current, std::string_view id,
    std::string_view session, std::string_view visit, std::string_view map, std::uint16_t port,
    U::UObject* prepared_save, const std::optional<save::GuestStart>& start)
{
    if (!prepared_save) return refused("The private guest title save was unavailable");
    return begin_ordinary_guest(current, id, session, visit, map, port, prepared_save, start);
}

save::TitleResult join::begin_ordinary(const title::Input& current, std::string_view id,
    std::string_view session, std::string_view visit, std::string_view map, std::uint16_t port,
    const std::optional<save::GuestStart>& start, std::string_view request)
{
    return begin_ordinary_guest(current, id, session, visit, map, port, nullptr, start, request);
}

save::TitleResult join::return_ordinary(U::UWorld* world, const std::optional<title::Input>& current,
    std::string_view id, std::string_view pending_request)
{
    if (!U::IsInGameThreadRaw() || !ordinary_active() || guest->closing || guest->id != id || save::selected_id() != id)
        return refused("The co-op save scope did not match");
    if (!world || (current && current->world != world) || !guest->save.Get())
        return refused("The current native guest view is unavailable");
    if (!pending_request.empty())
    {
        if (guest->ordinary_request != pending_request)
            return refused("The stock guest join attempt changed before recovery");
        if (guest->stage == Stage::joining)
        {
            // The pawn can bind between publishing joining status and receiving the retry.
            guest->next_poll = {};
            const bool changed = poll(world, current);
            if (guest->stage == Stage::connected) return {true, changed, joined_before_return};
        }
        else if (guest->stage == Stage::connected)
        {
            return {true, false, joined_before_return};
        }
    }
    const bool exact_arrival = owns_unbound_arrival(world);
    if (!current && !exact_arrival && guest->stage != Stage::disconnected && !returning_to_title())
        return refused("The current native guest view is unavailable");
    const auto acknowledge_return = [](save::TitleResult result) {
        if (result.accepted) guest->ordinary_return_requested = true;
        return result;
    };
    if (guest->stage == Stage::held_title)
        return guest->source.Get() == world && save::guest_owned_at_title(world, id, guest->save.Get())
            ? acknowledge_return({true, false, "stock native guest title already holds the save"})
            : refused("The stock guest return title was unavailable");

    if (current && guest->stage == Stage::disconnected && guest->world.Get() != world &&
        save::guest_owned_at_title(world, id, guest->save.Get()))
    {
        const auto report = title::observe(*current);
        if (!report || !report->ready()) return refused("The stock guest return title was unavailable");
        start_return();
        if (finish_return(*current)) return acknowledge_return({true, true, "stock native guest title holds the save"});
        return refused("The stock guest return title was unavailable");
    }

    const auto result = request_leave(world, current);
    if (result.accepted) return acknowledge_return(result);
    const bool exact_source = guest->world.Get() == world || (guest->stage == Stage::joining && guest->source.Get() == world);
    if (!exact_arrival && !(exact_source && owns_return_connection(world)) && !owns_replacement_world(world))
        return refused("The outgoing native guest world or connection did not match");
    guest->return_source = world;
    if (!travel::request_guest_source_title(world, guest->ordinary_instance.Get()))
    {
        guest->return_source.Reset();
        return refused("The outgoing native guest GameInstance could not return to title");
    }
    if (!returning_to_title()) start_return();
    return acknowledge_return({true, true, "stock native guest return to title requested"});
}

save::TitleResult join::finish_ordinary(const title::Input& current, std::string_view id)
{
    if (!U::IsInGameThreadRaw() || !ordinary_active() || guest->id != id || save::selected_id() != id)
        return refused("The co-op save scope did not match");
    if (guest->stage != Stage::held_title || guest->source.Get() != current.world ||
        !save::guest_owned_at_title(current.world, id, guest->save.Get()))
        return refused("The stock guest return title was unavailable");
    const auto report = title::observe(current);
    if (!report || !report->ready()) return refused("The stock guest return title was unavailable");
    clear_travel_cover(current.world);
    guest.reset();
    return {true, true, "stock native guest owner retired at title"};
}

save::TitleResult join::prepare_rejoin(U::UWorld* world, std::string_view id,
    std::string_view session, std::string_view current_visit, std::string_view next_visit,
    std::string_view destination, std::uint16_t port)
{
    if (!U::IsInGameThreadRaw() || !guest || guest->closing || guest->id != id || save::selected_id() != id)
        return refused("The co-op save scope did not match");
    if (guest->session != session || guest->visit != current_visit)
        return refused("The native guest visit did not match");
    if (guest->rejoin)
        return guest->rejoin->matches(next_visit, destination, port)
            ? save::TitleResult{true, false, "stock native guest rejoin already authorized"}
            : refused("A different native guest rejoin is already authorized");
    if (!valid_rejoin_target(next_visit, destination) || next_visit == current_visit || !port)
        return refused("The next native guest visit was invalid");
    if (guest->stage != Stage::connected || guest->world.Get() != world)
        return refused("The native guest is not connected in the current visit");
    const auto current = observe(world, false);
    if (!current || !guest_view_matches(world))
        return refused("The scoped native guest connection or pawn save was lost");
    const auto departure = travel::prepare_guest_return(world, current->controller, guest->network());
    if (!departure) return refused("The stock guest return to title is unavailable");

    guest->rejoin.emplace(Rejoin{std::string{next_visit}, std::string{destination}, port});
    if (!travel::request(*departure))
    {
        guest->rejoin.reset();
        return refused("The stock guest return to title was refused");
    }
    if (!returning_to_title()) start_return();
    return {true, true, "stock native guest return for rejoin requested"};
}

save::TitleResult join::leave(U::UWorld* world, const std::optional<title::Input>& current,
    std::string_view id, std::string_view session, std::string_view visit)
{
    if (!guest || guest->id != id || save::selected_id() != id)
        return refused("The co-op save scope did not match");
    if (guest->session != session || guest->visit != visit) return refused("The native guest visit did not match");
    if (guest->stage == Stage::held_title)
    {
        if (!current || current->world != world || guest->source.Get() != world)
            return refused("The stock guest return title was unavailable");
        guest->rejoin.reset();
        start_return();
        guest->returning = true;
        const auto result = release_title(*current);
        if (!result.accepted) report_error(result.message);
        return result;
    }
    if (guest->stage == Stage::returning_for_rejoin)
    {
        guest->rejoin.reset();
        guest->held_visit.reset();
        guest->stage = Stage::leaving;
        return {true, true, "stock native guest return will release the save scope"};
    }
    auto held = std::move(guest->held_visit);
    const auto result = request_leave(world, current);
    if (!result.accepted) guest->held_visit = std::move(held);
    return result;
}

bool join::accept_load(U::UWorld* source, std::wstring_view map, bool listen,
    std::wstring_view host, int port, U::UPendingNetGame* pending)
{
    if (!guest || !source || listen || save::selected_id() != guest->id) return false;
    if (map == title_package && !pending && host.empty() && guest->stage != Stage::held_title &&
        (guest->world.Get() == source || (guest->stage != Stage::connected && guest->source.Get() == source) ||
         (guest->ordinary && guest->return_source.Get() == source &&
          (returning_to_title() || guest->stage == Stage::disconnected))))
    {
        if (!returning_to_title()) start_return();
        guest->return_source = source;
        guest->returning = true;
        return true;
    }
    if (guest->stage != Stage::joining || guest->source.Get() != source || map != guest->package ||
        !pending || guest->driver.Get() || Clock::now() >= guest->deadline ||
        (!host.empty() && (host != L"127.0.0.1" || port != guest->port)))
    {
        guest->error = "The stock load did not match the current native guest visit";
        return false;
    }
    const auto arrival = travel::observe_pending_guest(pending);
    if (!arrival)
    {
        guest->error = "The pending stock guest connection was unavailable";
        return false;
    }
    guest->driver = arrival->driver;
    guest->server = arrival->server;
    guest->error = {};
    return true;
}

static bool poll_guest(U::UWorld* world, const std::optional<title::Input>& current,
    std::optional<census::Snapshot>* checked_connection)
{
    if (!guest || Clock::now() < guest->next_poll) return false;
    const auto now = Clock::now();
    guest->next_poll = now + (guest->stage == Stage::connected ? connection_poll : transition_poll);
    if (guest->stage == Stage::held_title)
    {
        if (guest->ordinary || !guest->closing || !current) return false;
        const auto result = release_title(*current);
        return result.accepted || report_error(result.message);
    }
    if (returning_to_title())
    {
        if (current && guest->returning && (current->world != guest->return_source.Get() ||
            (guest->ordinary && guest->source.Get() == current->world && !guest->world.Get() &&
                save::guest_owned_at_title(current->world, guest->id, guest->save.Get()))))
            return finish_return(*current);
        return now >= guest->deadline && report_error("The native guest did not return to the stock title");
    }
    if (guest->closing || (!guest->ordinary && guest->stage == Stage::joining && now >= guest->deadline && current))
    {
        const auto result = request_leave(world, current);
        if (result.accepted) return true;
        if (guest->closing && guest->stage != Stage::connected) return report_error(result.message);
    }
    if (guest->stage == Stage::joining)
    {
        std::string_view failure;
        const auto expired = now >= guest->deadline;
        if (const auto observed = observe(world, false, expired ? &failure : nullptr))
        {
            const auto bound = guest->ordinary
                ? save::bind_prepared_guest(world, observed->controller, observed->pawns.front().actor, guest->id, guest->save.Get())
                : save::bind_arrived_guest(world, observed->controller, observed->pawns.front().actor, guest->id, guest->start());
            if (bound.save && bound.save == guest->save.Get())
            {
                if (!guest->ordinary)
                {
                    const auto phase = census::observe_phase({observed->map, true, false, true, true, true});
                    if (!phase || phase->phase != census::Phase::connected) return false;
                }
                guest->world = world;
                guest->stage = Stage::connected;
                guest->pawn = observed->pawns.front().name;
                guest->connection = RC::to_string(observed->server_connection->GetFullName());
                guest->error = {};
                if (auto held = std::move(guest->held_visit))
                {
                    guest->earlier_visits = std::move(held->earlier_visits);
                    if (held->visit != guest->visit) guest->earlier_visits.push_back(std::move(held->visit));
                }
                return true;
            }
            return expired && report_error(bound.reason);
        }
        return expired && report_error(failure);
    }
    if (guest->stage != Stage::connected) return false;
    if (auto observed = observe_bound_guest(world))
    {
        guest->missing_binding_since.reset();
        // A join or closing poll can change ownership. Reuse only this successful, read-only poll.
        if (checked_connection && guest->ordinary && !guest->closing)
            *checked_connection = std::move(observed);
        return false;
    }
    if (wait_for_guest_binding(world, now)) return false;
    guest->stage = Stage::disconnected;
    retire_ordinary_gameplay();
    if (!guest->ordinary) census::observe_phase({guest->map, false, false, false, false, false});
    return report_error("The scoped native guest connection or pawn save was lost");
}

bool join::poll(U::UWorld* world, const std::optional<title::Input>& current)
{
    return poll_guest(world, current, nullptr);
}

void join::close()
{
    if (!guest || guest->closing) return;
    retire_ordinary_gameplay();
    guest->closing = true;
    guest->next_poll = {};
}

std::string join::status_rows()
{
    if (!guest) return {};
    std::string row{"session\tclient\t"};
    switch (guest->stage)
    {
        case Stage::joining: row.append("joining\t"); break;
        case Stage::connected: row.append("connected\t"); break;
        case Stage::disconnected:
        case Stage::held_title: row.append("disconnected\t"); break;
        case Stage::leaving:
        case Stage::returning_for_rejoin: row.append("leaving\t"); break;
    }
    const bool connected = guest->stage == Stage::connected;
    const bool in_world = guest->world.Get() != nullptr;
    row.append(in_world ? std::string_view{guest->map} : title_map).append(connected ? "\t0\t1\n" : "\t0\t0\n");
    const auto& authorization = guest->held_visit ? *guest->held_visit : *guest;
    if (authorization.rejoin && (guest->stage == Stage::returning_for_rejoin || guest->stage == Stage::held_title))
    {
        const auto& plan = *authorization.rejoin;
        row.append("native-guest-rejoin\t").append(guest->stage == Stage::held_title ? "ready" : "returning");
        row.append("\t").append(authorization.id).append("\t").append(authorization.session);
        row.append("\t").append(authorization.visit).append("\t").append(plan.visit).append("\t").append(plan.map);
        row.append("\t").append(std::to_string(plan.port)).push_back('\n');
    }
    if (connected && guest->world_start)
    {
        const auto& clock = *guest->world_start;
        const auto static_text = !clock.static_seed ? "~" : !*clock.static_seed ? "-" : std::to_string(**clock.static_seed);
        row.append("native-guest-join\t").append(guest->id).append("\t").append(guest->session).append("\t");
        row.append(guest->visit).append("\t").append(guest->map).append("\t").append(std::to_string(guest->port));
        row.append("\t").append(std::to_string(clock.seed)).append("\t").append(std::to_string(clock.milliseconds));
        row.append("\t").append(static_text).push_back('\t');
        silverfish::local_bridge::append_status_text(row, guest->pawn);
        row.push_back('\t');
        silverfish::local_bridge::append_status_text(row, guest->connection);
        row.push_back('\n');
        row.append("native-guest-world-start\t").append(guest->session).append("\t").append(guest->visit);
        row.append("\t").append(guest->map).append("\t").append(std::to_string(clock.seed));
        row.append("\t").append(std::to_string(clock.milliseconds));
        if (clock.static_seed) row.append("\t").append(static_text);
        row.push_back('\n');
    }
    if (!guest->error.empty())
    {
        row.append("diagnostic\t");
        silverfish::local_bridge::append_status_text(row, guest->error);
        row.push_back('\n');
    }
    return row;
}
