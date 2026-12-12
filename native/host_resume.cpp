#include "host_resume.hpp"
#include "dream_travel.hpp"
#include "stock_creator.hpp"
#include "fresh_clock.hpp"
#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "local_bridge.hpp"
#include "session_observation.hpp"
#include "stock_enemy_drops.hpp"
#include "stock_rest.hpp"
#include "transport_items.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace resume = silverfish::native_host_resume;
    namespace save = silverfish::native_save_scope;
    namespace fresh = silverfish::native_fresh_clock;
    namespace session = silverfish::session_observation;
    namespace travel = silverfish::native_host_travel;
    namespace rest = silverfish::native_stock_rest;
    namespace listener = silverfish::native_listener_bind;
    namespace guests = silverfish::native_host_guest_save;
    namespace title = silverfish::native_title_entry;
    using Clock = std::chrono::steady_clock;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";
    constexpr std::wstring_view title_package = L"/Game/Classes/Maps/MainMenu_P";
    constexpr auto transition_timeout = std::chrono::seconds{15};
    constexpr auto startup_poll_period = std::chrono::milliseconds{50};
    constexpr auto peer_poll_period = std::chrono::milliseconds{250};

    enum class Stage { opening, hosting, changing_zone, leaving };
    struct Zone
    {
        std::string map;
        std::wstring package;
    };
    struct Peer
    {
        U::FWeakObjectPtr connection;
        std::uint64_t id;
        session::RosterMemberState state;
        std::string name, controller, pawn;

        bool same_status(const Peer& other) const
        {
            return id == other.id && state == other.state && name == other.name &&
                controller == other.controller && pawn == other.pawn;
        }
    };
    struct Roster
    {
        std::uint64_t driver_id{};
        std::string driver_name;
        std::vector<Peer> peers;
    };
    struct Host
    {
        std::string id, generation, map, pawn;
        std::wstring package;
        U::FWeakObjectPtr source, stock_save, hosted_world;
        std::uint16_t port{};
        Stage stage{Stage::opening};
        Clock::time_point deadline{}, next_poll{};
        bool load_seen{};
        std::string_view error;
        std::optional<save::HostCapture> checkpoint;
        U::FWeakObjectPtr hosted_driver;
        std::optional<Zone> zone;
        std::optional<fresh::WorldStart> world_start;
        Roster roster;
        std::string_view roster_error;
    };
    thread_local std::optional<Host> host;
    thread_local std::uint64_t next_driver_id{}, next_connection_id{};

    enum class OrdinaryStage { opening, hosting, changing_zone, returning, at_title };
    struct RestoredSummary
    {
        std::int32_t seed{}, backpack_count{}, equipment_count{};
        std::optional<double> eather_remainder;
    };
    struct OrdinaryCheckpoint
    {
        save::HostCapture receipt;
        U::FWeakObjectPtr world, pawn, driver;
    };
    struct OrdinaryRecovery
    {
        std::string wipe;
        rest::RecoveryRoute route;
        std::optional<rest::RecoveryAnchor> anchor;
    };
    struct OrdinaryMatrix
    {
        std::string trip;
        silverfish::native_transport::MatrixPose pose;
        bool placement_uncertain{};
    };
    enum class TravelArrival { overlap, exact_entrance, player_start, door, discovered_door };
    struct TravellingGuest
    {
        std::string character, generation;
    };
    struct OrdinaryTravel
    {
        Zone destination;
        std::string entrance;
        U::FWeakObjectPtr source_driver;
        double previous_time{}, requested_time{};
        Clock::time_point placement_deadline{};
        U::FWeakObjectPtr placement_world;
        std::optional<travel::Arrival> placement;
        std::optional<OrdinaryRecovery> recovery;
        std::optional<rest::SavedRestRoute> saved_rest;
        std::string drawn_cube;
        std::string arrival_door;
        TravelArrival arrival{TravelArrival::overlap};
        std::optional<OrdinaryMatrix> matrix;
        std::vector<TravellingGuest> guests;
    };
    struct ScriptedWarp
    {
        std::string guid, kind;
        U::FWeakObjectPtr world, driver, host;
        std::vector<U::FWeakObjectPtr> guest_pawns;
    };

    struct OrdinaryHost
    {
        std::string id, generation, map;
        std::wstring package;
        std::uint16_t port{};
        U::FWeakObjectPtr source, save, instance, arrival_world;
        OrdinaryStage stage{OrdinaryStage::opening};
        Clock::time_point deadline{};
        bool load_seen{};
        std::optional<RestoredSummary> restored;
        std::string_view diagnostic;
        std::string creator_working_slot;
        U::FWeakObjectPtr creator_arrival_driver;
        std::optional<OrdinaryCheckpoint> checkpoint;
        std::optional<OrdinaryTravel> travel;
        std::optional<travel::Arrival> arrival;
        U::FWeakObjectPtr arrival_driver;
        std::vector<TravellingGuest> returning_guests;
        std::optional<ScriptedWarp> warp;
        std::string recovery_wipe;
        std::optional<rest::RecoveryAnchor> recovery_anchor;
        std::string matrix_trip;
    };
    thread_local std::optional<OrdinaryHost> ordinary;

    save::TitleResult refused(std::string_view reason) { return {false, false, reason}; }

    bool pawn_matches_save(U::UWorld* world, U::AActor* pawn)
    {
        session::Pawn local;
        return session::read_pawn(world, pawn, true, local) && local.save == host->stock_save.Get();
    }

    std::optional<session::Snapshot> observe_host(U::UWorld* world, std::string_view map)
    {
        if (!world || !host->stock_save.Get() || !save::host_resume_installed(world, host->id, host->stock_save.Get()))
            return {};
        // Qualify the local generation independently of newly possessed remote pawns.
        // The gameplay census omits shared saves from health and inventory observations.
        auto observed = session::observe(world, session::Seat::host, map, false);
        if (!observed || !observed->driver || observed->server_connection || observed->pawns.empty() ||
            observed->pawns.front().guest_slot != 0) return {};
        if (!pawn_matches_save(world, observed->pawns.front().actor)) return {};
        return observed;
    }

    void cancel_listener()
    {
        auto* source = host->stage == Stage::changing_zone ? host->hosted_world.Get() : host->source.Get();
        listener::cancel_host(U::Cast<U::UWorld>(source), host->port);
    }

    void start_leaving()
    {
        host->stage = Stage::leaving;
        host->deadline = Clock::now() + transition_timeout;
        host->next_poll = {};
        host->load_seen = false;
        host->error = {};
        session::update_phase(session::PhaseAction::leave);
    }

    bool roster_unavailable(std::string_view reason)
    {
        return std::exchange(host->roster_error, reason) != reason;
    }

    bool refresh_roster(U::UWorld* world)
    {
        if (!world || world != host->hosted_world.Get() ||
            !save::host_resume_installed(world, host->id, host->stock_save.Get()))
            return roster_unavailable("host_unavailable");
        auto result = session::observe_host_roster(world, host->map);
        if (!result.roster) return roster_unavailable(result.reason);
        auto& observed = *result.roster;
        if (observed.driver != host->hosted_driver.Get()) return roster_unavailable("listen_driver_unavailable");
        if (!pawn_matches_save(world, observed.pawn)) return roster_unavailable("host_unavailable");

        const auto& previous = host->roster;
        const bool same_driver = previous.driver_id && previous.driver_name == observed.driver_name;
        Roster current{same_driver ? previous.driver_id : ++next_driver_id, std::move(observed.driver_name)};
        current.peers.reserve(observed.guests.size());
        for (auto& member : observed.guests)
        {
            // Weak identity survives a phase change on the same connection and
            // excludes new UObjects which reuse a retired connection's address.
            const auto prior = same_driver ? std::ranges::find_if(previous.peers, [&member](const Peer& peer) {
                return peer.connection.Get() == member.connection && peer.name == member.connection_name;
            }) : previous.peers.end();
            const auto id = prior == previous.peers.end() ? ++next_connection_id : prior->id;
            current.peers.push_back(Peer{U::FWeakObjectPtr{member.connection}, id, member.state,
                std::move(member.connection_name), std::move(member.controller_name), std::move(member.pawn_name)});
        }
        const bool changed = !same_driver || !host->roster_error.empty() || host->pawn != observed.pawn_name ||
            !std::ranges::equal(previous.peers, current.peers, &Peer::same_status);
        host->roster = std::move(current);
        host->roster_error = {};
        host->pawn = std::move(observed.pawn_name);
        return changed;
    }

    void restore_hosting_phase()
    {
        session::reset_phase();
        session::update_phase(session::PhaseAction::host, host->map, host->port);
        host->stage = Stage::hosting;
        host->zone.reset();
        host->load_seen = false;
    }

    bool finish_opening(const session::Snapshot& observed)
    {
        const auto phase = session::observe_phase({observed.map, true, true, false, true, true});
        if (!phase || phase->phase != session::Phase::hosting) return false;
        if (host->hosted_world.Get() != observed.world || host->hosted_driver.Get() != observed.driver)
            host->roster = {};
        host->map = observed.map;
        host->hosted_world = observed.world;
        host->hosted_driver = observed.driver;
        host->stage = Stage::hosting;
        host->zone.reset();
        host->pawn = observed.pawns.front().name;
        host->world_start = fresh::read_world_start(host->stock_save.Get());
        refresh_roster(observed.world);
        host->error = {};
        return true;
    }

    bool release_title(const title::Input& current)
    {
        cancel_listener();
        std::string_view error;
        if (const auto id = save::selected_id(); id == host->id)
        {
            const auto released = save::release_at_title(current.world, current.controller, host->id);
            if (!released.accepted) error = released.message;
        }
        else if (id.empty()) error = title::refresh_singleplayer(current);
        else error = "The returning host save scope changed";
        if (error.empty())
        {
            resume::abandon();
            return true;
        }
        if (host->error == error) return false;
        host->error = error;
        return true;
    }

    void append_roster_rows(std::string& row)
    {
        const auto& roster = host->roster;
        const auto count = std::to_string(roster.peers.size());
        if (!host->roster_error.empty())
        {
            row.append("native-roster-state\tunavailable\t-\t").append(count).push_back('\t');
            silverfish::local_bridge::append_status_text(row, host->roster_error);
            row.push_back('\n');
            return;
        }

        row.append("native-roster-state\tqualified\td").append(std::to_string(roster.driver_id));
        row.append("\t").append(count).append("\t\n");
        std::vector<std::string_view> ready_pawns;
        ready_pawns.reserve(roster.peers.size());
        for (const auto& peer : roster.peers)
        {
            const bool ready = peer.state == session::RosterMemberState::ready;
            row.append(ready ? "native-roster\tready\tc" : "native-roster\tjoining\tc");
            row.append(std::to_string(peer.id)).push_back('\t');
            silverfish::local_bridge::append_status_text(row, peer.name);
            row.push_back('\t');
            silverfish::local_bridge::append_status_text(row, peer.controller.empty() ? "-" : peer.controller);
            row.push_back('\t');
            silverfish::local_bridge::append_status_text(row, peer.pawn.empty() ? "-" : peer.pawn);
            row.push_back('\n');
            if (ready) ready_pawns.push_back(peer.pawn);
        }
        std::ranges::sort(ready_pawns);
        std::size_t slot{};
        for (const auto pawn : ready_pawns)
        {
            row.append("native-host-peer\t").append(std::to_string(++slot)).push_back('\t');
            silverfish::local_bridge::append_status_text(row, pawn);
            row.push_back('\n');
        }
    }

    struct OrdinaryHostSeat
    {
        session::Snapshot connection;
        session::HostRoster roster;
    };

    std::optional<OrdinaryHostSeat> observe_ordinary_host(U::UWorld* world, std::string_view map,
        std::string_view* diagnostic = nullptr)
    {
        auto* stock = ordinary->save.Get();
        if (!world || !stock || !save::host_resume_installed(world, ordinary->id, stock))
        {
            if (diagnostic) *diagnostic = "The destination did not retain the scoped host save";
            return {};
        }
        auto census = session::observe_host_roster(world, map);
        if (!census.roster)
        {
            if (diagnostic) *diagnostic = census.reason;
            return {};
        }
        auto observed = session::read_host_snapshot(*census.roster);
        if (!observed || !observed->driver || observed->server_connection || observed->pawns.empty())
        {
            if (diagnostic) *diagnostic = "The destination host listener has no qualified local pawn";
            return {};
        }
        const auto& local = observed->pawns.front();
        if (local.guest_slot != 0 || local.save != stock)
        {
            if (diagnostic) *diagnostic = "The destination host pawn did not adopt its scoped save";
            return {};
        }
        return OrdinaryHostSeat{std::move(*observed), std::move(*census.roster)};
    }

    bool current_stock_title(U::UWorld* world, const std::optional<title::Input>& current)
    {
        if (!world || !current || current->world != world) return false;
        const auto observed = title::observe(*current);
        return observed && observed->ready();
    }

    U::FDoubleProperty* ordinary_travel_time()
    {
        auto* instance = ordinary->instance.Get();
        auto* property = instance
            ? U::CastField<U::FDoubleProperty>(instance->GetPropertyByNameInChain(STR("Travel_TimeStep"))) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    void cancel_ordinary_travel()
    {
        if (!ordinary->travel) return;
        if (auto* time = ordinary_travel_time(); time &&
            time->GetPropertyValueInContainer(ordinary->instance.Get()) == ordinary->travel->requested_time)
            time->SetPropertyValueInContainer(ordinary->instance.Get(), ordinary->travel->previous_time);
        listener::cancel_host(U::Cast<U::UWorld>(ordinary->source.Get()), ordinary->port);
        ordinary->travel.reset();
    }

    void hold_ordinary_title()
    {
        cancel_ordinary_travel();
        listener::cancel_host(U::Cast<U::UWorld>(ordinary->source.Get()), ordinary->port);
        ordinary->stage = OrdinaryStage::at_title;
        session::reset_phase();
    }

    void restore_ordinary_hosting(std::string_view map)
    {
        ordinary->stage = OrdinaryStage::hosting;
        session::reset_phase();
        session::update_phase(session::PhaseAction::host, map, ordinary->port);
    }

    bool ordinary_travel_scope(U::UWorld* world, std::string_view id, std::string_view source)
    {
        return U::IsInGameThreadRaw() && ordinary && ordinary->id == id && save::selected_id() == id &&
            ordinary->stage == OrdinaryStage::hosting && ordinary->map == source &&
            world && world == ordinary->arrival_world.Get();
    }

    bool ordinary_travel_checkpoint(const session::HostRoster& roster, std::string_view generation,
        std::span<const guests::TravelSave> members, bool allow_rebound = false,
        std::span<const std::string_view> absent = {})
    {
        const auto& checkpoint = ordinary->checkpoint;
        return checkpoint && checkpoint->world.Get() == roster.world && checkpoint->pawn.Get() == roster.pawn &&
            checkpoint->driver.Get() == roster.driver &&
            checkpoint->receipt.map == ordinary->map && checkpoint->receipt.slot == generation &&
            guests::travel_checkpoint_matches(roster, ordinary->save.Get(), ordinary->id, members, allow_rebound, absent);
    }

    save::TitleResult start_ordinary_travel(const session::HostRoster& roster, std::string_view destination,
        std::string entrance, double step, std::span<const guests::TravelSave> travelling,
        std::optional<OrdinaryRecovery> recovery = {},
        TravelArrival arrival = TravelArrival::overlap, std::optional<rest::SavedRestRoute> saved_rest = {},
        std::string_view drawn_cube = {}, std::optional<OrdinaryMatrix> matrix = {}, std::string_view arrival_door = {})
    {
        const bool recovering = recovery.has_value();
        const std::string_view refusal = recovering ? "wipe_recovery_travel_unavailable" : "travel_source_changed";
        auto* instance = ordinary->instance.Get();
        auto* time = ordinary_travel_time();
        const auto departure = travel::prepare_host_travel(roster.world, roster.controller, roster.driver, destination);
        if (!time || !departure) return refused(refusal);
        const auto previous = time->GetPropertyValueInContainer(instance);
        if (!std::isfinite(previous) || !std::isfinite(step) || step < 0 ||
            !listener::arm_host(roster.world, destination, ordinary->port)) return refused(refusal);

        OrdinaryTravel change;
        change.destination = {std::string{destination}, {destination.begin(), destination.end()}};
        change.entrance = std::move(entrance);
        change.source_driver = roster.driver;
        change.previous_time = previous;
        change.requested_time = step;
        change.recovery = std::move(recovery);
        change.saved_rest = std::move(saved_rest);
        change.drawn_cube = drawn_cube;
        change.arrival_door = arrival_door;
        change.matrix = std::move(matrix);
        change.arrival = arrival;
        // Wipe recovery carries its own party anchor and placement receipts.
        if (!recovering)
            for (const auto& guest : travelling)
                change.guests.push_back({std::string{guest.character}, std::string{guest.generation}});
        ordinary->source = roster.world;
        ordinary->travel.emplace(std::move(change));
        ordinary->stage = OrdinaryStage::changing_zone;
        ordinary->load_seen = false;
        ordinary->deadline = Clock::now() + transition_timeout;
        ordinary->diagnostic = {};
        time->SetPropertyValueInContainer(instance, step);
        const auto phase = session::update_phase(session::PhaseAction::host_travel, destination);
        if (time->GetPropertyValueInContainer(instance) != step || !phase || phase->role != session::Role::host ||
            phase->leaving || phase->listen_port != ordinary->port || !travel::request(*departure))
        {
            cancel_ordinary_travel();
            restore_ordinary_hosting(ordinary->map);
            return refused(refusal);
        }
        return {true, true, recovering ? "stock wipe recovery travel requested" : "zone travel requested"};
    }
}

bool resume::active() { return host.has_value(); }

bool resume::observation_due()
{
    return host && Clock::now() >= host->next_poll;
}

save::TitleResult resume::begin(const native_title_entry::Input& title, std::string_view id,
    std::string_view generation, std::string_view map, std::uint16_t port)
{
    if (host) return refused("A native host resume is already active");
    if (save::selected_id() != id) return refused("The co-op save scope did not match");
    const auto departure = travel::prepare(title, map);
    if (!departure) return refused("The stock host travel request is unavailable");
    RC::Output::send<RC::LogLevel::Verbose>(STR("[SilverfishCoopNative] Read private host generation\n"));
    const auto loaded = save::prepare_host_resume(title.world, id, generation);
    if (!loaded.save) return refused(loaded.reason);
    if (!listener::arm_host(title.world, map, port))
    {
        save::rollback_host_resume_at_title(title.world, id);
        return refused("The private co-op listener is unavailable");
    }
    host.emplace(Host{std::string{id}, std::string{generation}, std::string{map}, {},
        {map.begin(), map.end()}, U::FWeakObjectPtr{title.world}, U::FWeakObjectPtr{loaded.save}, {}, port});
    host->deadline = Clock::now() + transition_timeout;
    RC::Output::send<RC::LogLevel::Verbose>(STR("[SilverfishCoopNative] Request stock private listen travel\n"));
    if (session::update_phase(session::PhaseAction::host, map, port) && travel::request(*departure))
        return {true, true, "stock native host travel requested"};
    listener::cancel_host(title.world, port);
    const auto rollback = save::rollback_host_resume_at_title(title.world, id);
    abandon();
    return rollback.accepted ? refused("The stock host travel request was refused") : rollback;
}

save::TitleResult resume::capture(U::UWorld* world, std::string_view id, std::string_view generation)
{
    if (!host || host->id != id || save::selected_id() != id) return refused("The co-op save scope did not match");
    if (host->stage != Stage::hosting || host->hosted_world.Get() != world)
        return refused("The native host world is unavailable");
    const auto observed = observe_host(world, host->map);
    if (!observed) return refused("The authoritative host save is unavailable");
    auto result = save::capture_host_generation(world, observed->controller, observed->pawns.front().actor,
        id, generation, observed->map);
    if (!result.capture) return {false, result.wrote, result.reason};
    host->checkpoint = std::move(result.capture);
    return {true, result.wrote, "canonical stock host save captured"};
}

save::TitleResult resume::change_zone(U::UWorld* world, std::string_view id,
    std::string_view current_map, std::string_view destination)
{
    if (!host || host->id != id || save::selected_id() != id) return refused("The co-op save scope did not match");
    if (host->stage != Stage::hosting || host->hosted_world.Get() != world || host->map != current_map)
        return refused("The native host source world did not match");
    if (destination == current_map || !silverfish::native_zone::cooked_campaign_world(destination))
        return refused("The requested campaign map is unavailable");
    const auto observed = observe_host(world, current_map);
    if (!observed || observed->driver != host->hosted_driver.Get())
        return refused("The authoritative host save or listener is unavailable");
    const auto departure = travel::prepare_host_travel(world, observed->controller, observed->driver, destination);
    if (!departure) return refused("The stock host world change is unavailable");
    if (!listener::arm_host(world, destination, host->port))
        return refused("The private co-op listener is unavailable");

    host->zone.emplace(Zone{std::string{destination}, {destination.begin(), destination.end()}});
    host->stage = Stage::changing_zone;
    host->load_seen = false;
    host->deadline = Clock::now() + transition_timeout;
    host->next_poll = {};
    const auto phase = session::update_phase(session::PhaseAction::host_travel, destination);
    if (!phase || phase->role != session::Role::host || phase->leaving || phase->listen_port != host->port ||
        !travel::request(*departure))
    {
        cancel_listener();
        restore_hosting_phase();
        return refused("The stock host world change was refused");
    }
    // Do not publish source peers during nonseamless travel. Their weak IDs
    // can still be used if the source remains live and the request rolls back.
    host->pawn.clear();
    host->world_start.reset();
    host->error = {};
    return {true, true, "stock native host world change requested"};
}

save::TitleResult resume::leave(U::UWorld* world, std::string_view id)
{
    if (!host || host->id != id || save::selected_id() != id) return refused("The co-op save scope did not match");
    if (host->stage != Stage::hosting || host->hosted_world.Get() != world)
        return refused("The native host world is unavailable");
    const auto observed = observe_host(world, host->map);
    const auto departure = observed ? travel::prepare_return(world, observed->controller) : std::nullopt;
    if (!departure) return refused("The stock return to title is unavailable");
    start_leaving();
    if (travel::request(*departure)) return {true, true, "stock native return to title requested"};
    restore_hosting_phase();
    return refused("The stock return to title was refused");
}

bool resume::preserve_load(U::UWorld* source, std::wstring_view map, bool listen, bool remote)
{
    if (!host || remote || save::selected_id() != host->id) return false;
    if (host->stage == Stage::changing_zone)
    {
        const auto* departing = host->hosted_world.Get();
        if (listen && !host->load_seen && source && source == departing && host->zone &&
            map == host->zone->package && Clock::now() < host->deadline)
        {
            host->load_seen = true;
            return true;
        }
        // Unreal can fall back to its default map after a failed LoadMap.
        // Retain the save lease until the recovered stock title can restore it.
        if (!listen && map == title_package && host->load_seen && (!source || source == departing))
        {
            cancel_listener();
            start_leaving();
            host->load_seen = true;
            host->error = "The stock host world change returned to title";
            return true;
        }
        return false;
    }
    if (!source) return false;
    if (host->stage == Stage::opening && !host->load_seen && listen && map == host->package &&
        host->source.Get() == source && Clock::now() < host->deadline)
    {
        host->load_seen = true;
        RC::Output::send<RC::LogLevel::Verbose>(STR("[SilverfishCoopNative] Scoped host LoadMap started\n"));
        return true;
    }
    if (!listen && map == title_package && host->hosted_world.Get() == source &&
        (host->stage == Stage::hosting || (host->stage == Stage::leaving && !host->load_seen)))
    {
        if (host->stage == Stage::hosting) start_leaving();
        host->load_seen = true;
        return true;
    }
    return false;
}

bool resume::poll(U::UWorld* world, const std::optional<native_title_entry::Input>& title)
{
    const auto now = Clock::now();
    if (!host || now < host->next_poll) return false;
    if (host->stage == Stage::hosting)
    {
        host->next_poll = now + peer_poll_period;
        return refresh_roster(world);
    }
    host->next_poll = now + startup_poll_period;
    if (host->load_seen && host->stage == Stage::opening)
    {
        if (const auto observed = observe_host(world, host->map))
            if (finish_opening(*observed)) return true;
    }
    if (host->stage == Stage::changing_zone)
    {
        if (host->load_seen && host->zone && world != host->hosted_world.Get())
            if (const auto observed = observe_host(world, host->zone->map))
                if (finish_opening(*observed)) return true;
        if (now >= host->deadline && world == host->hosted_world.Get())
        {
            if (const auto observed = observe_host(world, host->map);
                observed && observed->driver == host->hosted_driver.Get())
            {
                cancel_listener();
                restore_hosting_phase();
                host->pawn = observed->pawns.front().name;
                host->world_start = fresh::read_world_start(host->stock_save.Get());
                refresh_roster(world);
                host->error = "The stock host world change did not leave the source";
                return true;
            }
        }
    }
    if (title && ((host->stage == Stage::leaving && host->load_seen) || now >= host->deadline))
        return release_title(*title);
    if (now < host->deadline || !host->error.empty()) return false;
    host->error = "The native host did not complete stock travel";
    return true;
}

void resume::close(U::UWorld* world, const std::optional<native_title_entry::Input>& title)
{
    if (!host) return;
    if (host->stage != Stage::hosting) return;
    if (title) release_title(*title);
    else leave(world, host->id);
}

void resume::abandon()
{
    if (!host) return;
    cancel_listener();
    session::reset_phase();
    host.reset();
}

bool resume::ordinary_active() { return ordinary.has_value(); }

save::TitleResult resume::begin_ordinary(const title::Input& input, std::string_view id, std::string_view generation,
    std::string_view map, std::uint16_t port, std::optional<double> carry)
{
    if (!U::IsInGameThreadRaw() || ordinary || host || !port || save::selected_id() != id)
        return refused("The private host scope did not match");
    if (!silverfish::native_zone::cooked_campaign_world(map))
        return refused("The requested campaign map is unavailable");
    const auto departure = travel::prepare(input, map);
    if (!departure) return refused("The stock host travel request is unavailable");
    if (!listener::arm_host(input.world, map, port))
        return refused("The private co-op listener is unavailable");
    const auto loaded = save::prepare_ordinary_host_resume(input.world, input.controller, id, generation, carry);
    if (!loaded.preparation)
    {
        listener::cancel_host(input.world, port);
        return refused(loaded.reason);
    }

    const auto& bound = *loaded.preparation;
    ordinary.emplace(OrdinaryHost{std::string{id}, std::string{generation}, std::string{map}, {map.begin(), map.end()},
        port, U::FWeakObjectPtr{input.world}, U::FWeakObjectPtr{bound.save}, U::FWeakObjectPtr{bound.instance}});
    ordinary->deadline = Clock::now() + transition_timeout;
    const auto phase = session::update_phase(session::PhaseAction::host, map, port);
    if (phase && phase->role == session::Role::host && !phase->leaving && travel::request(*departure))
        return {true, true, "listen travel requested"};

    hold_ordinary_title();
    const auto rollback = save::rollback_host_resume_at_title(input.world, id);
    if (rollback.accepted)
    {
        ordinary.reset();
        return {false, true, "The stock host travel request was refused"};
    }
    ordinary->diagnostic = rollback.message;
    return {false, true, rollback.message};
}

save::TitleResult resume::capture_ordinary(U::UWorld* world, std::string_view id, std::string_view generation,
    std::string_view expected_map)
{
    if (!U::IsInGameThreadRaw() || !ordinary || ordinary->id != id || save::selected_id() != id)
        return refused("host_save_capture_scope");
    if (ordinary->stage != OrdinaryStage::hosting) return refused("host_save_capture_pawn");
    const auto observed = observe_ordinary_host(world, expected_map);
    if (!observed) return refused("host_save_capture_pawn");
    // A stock dig can retire its permanent source before the exact reward reaches the co-op escrow.
    if (silverfish::stock_enemy_drops::pending_farmhouse_birth(world))
        return refused("host_save_capture_pending_buried_reward");
    const auto& connection = observed->connection;
    if (connection.pawns.size() != static_cast<std::size_t>(connection.clients) + 1 ||
        std::ranges::any_of(connection.pawns, [](const auto& pawn) { return !pawn.save; }))
        return refused("host_save_capture_guests");
    const auto& local = connection.pawns.front();
    const auto expected_save = ordinary->save;
    auto captured = save::capture_ordinary_host_generation(world, connection.controller, local.actor, expected_save.Get(),
        id, generation, expected_map);
    if (!captured.capture) return {false, captured.wrote, captured.reason};
    if (!ordinary || ordinary->stage != OrdinaryStage::hosting || ordinary->id != id ||
        !expected_save.Get() || ordinary->save.Get() != expected_save.Get())
        return {false, captured.wrote, "host_save_capture_scope_changed"};
    ordinary->checkpoint.emplace(OrdinaryCheckpoint{std::move(*captured.capture), world, local.actor, connection.driver});
    return {true, captured.wrote, "canonical stock host save captured"};
}

save::TitleResult resume::change_ordinary_zone(U::UWorld* world, std::string_view id,
    const silverfish::native_zone::ExitRequest& route, std::string_view host_generation,
    std::span<const guests::TravelSave> members)
{
    if (!ordinary_travel_scope(world, id, route.source)) return refused("travel_source_changed");
    const bool door = route.kind == "door";
    const bool discovered_door = route.kind == "discovered-door";
    if (door && route.arrival_actor.empty())
        return refused("authored_door_destination_unverified");
    if ((!door && !discovered_door && route.kind != "overlap" && route.kind != "discovered-overlap") ||
        route.entrance.empty() || route.source == route.destination ||
        !silverfish::native_zone::cooked_campaign_world(route.destination)) return refused("exit_crossing_unavailable");
    const auto seat = observe_ordinary_host(world, route.source);
    if (!seat || !ordinary_travel_checkpoint(seat->roster, host_generation, members))
        return refused("travel_source_changed");
    const auto& arrival_tag = route.arrival_entrance.empty() ? route.entrance : route.arrival_entrance;
    const auto arrival = door ? TravelArrival::door :
        discovered_door ? TravelArrival::discovered_door : TravelArrival::overlap;
    return start_ordinary_travel(seat->roster, route.destination, arrival_tag, route.travel_time_step.value_or(0), members, {},
        arrival, {}, {}, {}, route.arrival_actor);
}

save::TitleResult resume::change_ordinary_scripted(U::UWorld* world, std::string_view id,
    std::string_view kind, std::string_view guid, std::string_view source, std::string_view destination,
    std::string_view entrance, std::string_view host_generation, std::span<const guests::TravelSave> members)
{
    if (!ordinary_travel_scope(world, id, source) ||
        !silverfish::native_zone::cooked_campaign_world(destination)) return refused("scripted_travel_scope_unavailable");
    const bool staying = source == destination;
    const bool inspect = host_generation == "-";
    constexpr std::string_view nexus = "/Game/Classes/Maps/Dreams/GoldNexus_P";
    const bool to_start = kind == "gold" && destination == nexus && entrance == "PlayerStart_1";
    const bool to_entrance = kind == "red" && entrance == "Red_Tes";
    const bool to_rest = kind == "blue";
    const bool to_draw = entrance == "Bed" && rest::supports_cube_arrival(kind, destination);
    const bool can_warp = to_entrance || to_rest || to_draw;
    if ((!to_start && !can_warp) || ((staying || inspect) && !can_warp) ||
        (inspect && (!staying || !members.empty()))) return refused("scripted_travel_route_unavailable");
    const auto seat = observe_ordinary_host(world, source);
    if (!seat) return refused("scripted_travel_scope_unavailable");
    std::optional<rest::SavedRestRoute> saved_rest;
    std::string_view status;
    if (to_rest)
    {
        OrdinaryObservation departure{session::Phase::hosting, ordinary->id, ordinary->generation,
            std::string{source}, ordinary->port};
        departure.connection = seat->connection;
        departure.roster = seat->roster;
        saved_rest = rest::inspect_saved_rest(departure, status);
        if (!saved_rest) return refused(status);
        if (saved_rest->source != source || saved_rest->destination != destination ||
            (saved_rest->bed.empty() ? "-" : std::string_view{saved_rest->bed}) != entrance)
            return refused("scripted_travel_rest_route_changed");
    }
    const auto warp_party = [&](bool inspect_only) {
        if (saved_rest) return rest::warp_saved_rest(seat->roster, ordinary->save.Get(), *saved_rest,
            inspect_only, status, true);
        if (to_draw) return rest::warp_cube_arrival(seat->roster, ordinary->save.Get(), kind, inspect_only, status);
        return travel::warp_entrance_party(seat->roster, entrance, inspect_only, status);
    };
    struct WarpAcknowledgment { std::string_view kind, ready, placed; };
    constexpr std::array warp_ack{
        WarpAcknowledgment{"red", "stock red cube party warp ready", "stock red cube party warped"},
        WarpAcknowledgment{"blue", "stock blue cube party warp ready", "stock blue cube party warped"},
        WarpAcknowledgment{"green", "stock green cube party warp ready", "stock green cube party warped"},
        WarpAcknowledgment{"purple", "stock purple cube party warp ready", "stock purple cube party warped"},
    };
    const auto warp_reply = std::ranges::find(warp_ack, kind, &WarpAcknowledgment::kind);
    const auto item = silverfish::native_transport::operate_resident_transport(
        seat->connection, ordinary->save.Get(), id, kind, "inspect", guid);
    if (inspect)
    {
        if (!item.accepted || item.status != "present") return refused("scripted_travel_item_unverified");
        if (guests::live_guests(seat->roster, ordinary->save.Get(), id).size() != seat->roster.guests.size())
            return refused("scripted_travel_warp_roster_unavailable");
        return warp_party(true) ? save::TitleResult{true, false, warp_reply->ready} : refused(status);
    }
    if (!ordinary_travel_checkpoint(seat->roster, host_generation, members))
        return refused("scripted_travel_checkpoint_changed");
    if (!item.accepted || item.status != "absent") return refused("scripted_travel_debit_unverified");
    if (staying)
    {
        const auto& roster = seat->roster;
        const auto& prior = ordinary->warp;
        if (prior && prior->guid == guid)
        {
            const bool same_party = prior->kind == kind && prior->world.Get() == roster.world && prior->driver.Get() == roster.driver &&
                prior->host.Get() == roster.pawn && prior->guest_pawns.size() == roster.guests.size() &&
                std::ranges::all_of(roster.guests, [&](const auto& member) {
                    return std::ranges::any_of(prior->guest_pawns, [&](const auto& pawn) { return pawn.Get() == member.pawn; });
                });
            return same_party && ordinary->arrival ? save::TitleResult{true, false, warp_reply->placed}
                : refused("scripted_travel_warp_roster_changed");
        }
        // Reserve the exact retry identity before attempting to move any pawn.
        ScriptedWarp warp{std::string{guid}, std::string{kind}, roster.world, roster.driver, roster.pawn, {}};
        warp.guest_pawns.reserve(roster.guests.size());
        for (const auto& guest : roster.guests) warp.guest_pawns.emplace_back(guest.pawn);
        const auto expected_save = ordinary->save;
        auto arrived = warp_party(false);
        if (!arrived) return {false, status.starts_with("mutation_unverified_"), status};
        if (!ordinary_travel_scope(world, id, source) || ordinary->save.Get() != expected_save.Get())
            return {false, true, "mutation_unverified_scripted_travel_warp"};
        ordinary->arrival = std::move(*arrived);
        ordinary->warp = std::move(warp);
        return {true, true, warp_reply->placed};
    }
    return start_ordinary_travel(seat->roster, destination, std::string{entrance}, 0.0, members, {},
        to_start ? TravelArrival::player_start : TravelArrival::exact_entrance, std::move(saved_rest),
        to_draw ? kind : std::string_view{});
}

save::TitleResult resume::change_ordinary_dream(U::UWorld* world, std::string_view id,
    std::string_view direction, std::string_view source, std::string_view destination, std::string_view bed,
    std::string_view kind, std::string_view guid, std::optional<std::int32_t> remaining,
    std::string_view host_generation, std::span<const guests::TravelSave> members)
{
    namespace dream = silverfish::native_dream_travel;
    if (!ordinary_travel_scope(world, id, source)) return refused("scripted_travel_dream_scope_unavailable");
    if ((kind != "stardust" && kind != "fruiting-stardust") || guid.size() != 32 ||
        guid.find_first_not_of('0') == guid.npos || !std::ranges::all_of(guid, [](char digit) {
            return (digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F');
        })) return refused("scripted_travel_dream_item_unavailable");
    const bool outbound = direction == "outbound";
    if (source == destination || !silverfish::native_zone::cooked_campaign_world(destination) ||
        (outbound && (!dream::is_dream_map(destination) || !bed.empty() || !remaining || *remaining < 0 ||
                      *remaining == std::numeric_limits<std::int32_t>::max())) ||
        (!outbound && (direction != "return" || !dream::is_dream_map(source) || remaining)))
        return refused("scripted_travel_dream_route_unavailable");

    auto seat = observe_ordinary_host(world, source);
    if (!seat || !ordinary_travel_checkpoint(seat->roster, host_generation, members))
        return refused("scripted_travel_dream_checkpoint_changed");
    OrdinaryObservation departure{session::Phase::hosting, ordinary->id, ordinary->generation,
        std::string{source}, ordinary->port};
    departure.connection = std::move(seat->connection);
    departure.roster = std::move(seat->roster);
    if (outbound)
    {
        const auto item = silverfish::native_transport::operate_resident_transport(
            *departure.connection, ordinary->save.Get(), id, kind, "inspect", guid);
        const auto status = *remaining ? "present" : "absent";
        const std::string_view stock_stack = kind == "stardust" ? "stock-default-v1" : "stock-fruiting-default-v1";
        if (!item.accepted || item.status != status || item.quantity != *remaining ||
            (*remaining && item.payload != stock_stack))
            return refused("scripted_travel_dream_debit_unverified");
        if (!ordinary_travel_scope(world, id, source) ||
            !ordinary_travel_checkpoint(*departure.roster, host_generation, members) || !dream::prepare_duration(departure, kind))
            return refused("scripted_travel_dream_duration_unavailable");
        auto result = start_ordinary_travel(*departure.roster, destination, "PlayerStart_1", 0.0, members, {},
            TravelArrival::player_start);
        if (result.accepted) result.message = "stock dream travel requested";
        return result;
    }

    std::string_view diagnostic;
    auto rest_route = rest::inspect_saved_rest(departure, diagnostic);
    if (!rest_route || rest_route->source != source || rest_route->destination != destination || rest_route->bed != bed)
        return refused("scripted_travel_dream_rest_changed");
    auto result = start_ordinary_travel(*departure.roster, destination, {}, 0.0, members, {}, TravelArrival::exact_entrance,
        std::move(rest_route));
    if (result.accepted) result.message = "stock dream return requested";
    return result;
}

save::TitleResult resume::change_ordinary_matrix(U::UWorld* world, std::string_view id,
    std::string_view source, std::string_view destination, std::string_view guid, std::string_view trip,
    std::string_view host_generation, std::span<const guests::TravelSave> members)
{
    if (!ordinary_travel_scope(world, id, source) || source == destination ||
        !silverfish::native_zone::cooked_campaign_world(destination)) return refused("matrix_travel_scope_unavailable");
    const auto seat = observe_ordinary_host(world, source);
    if (!seat || !ordinary_travel_checkpoint(seat->roster, host_generation, members))
        return refused("matrix_travel_checkpoint_changed");
    const auto pose = silverfish::native_transport::resident_matrix_departure(seat->connection, ordinary->save.Get(),
        id, destination, guid, trip);
    if (!pose) return refused("matrix_travel_payment_unverified");
    auto result = start_ordinary_travel(seat->roster, destination, {}, 0., members, {}, TravelArrival::exact_entrance,
        {}, {}, OrdinaryMatrix{std::string{trip}, *pose});
    if (result.accepted) result.message = "stock Matrix travel requested";
    return result;
}

save::TitleResult resume::change_ordinary_recovery(U::UWorld* world, std::string_view id, std::string_view wipe_id,
    const rest::RecoveryRoute& route, std::string_view host_generation, std::span<const guests::TravelSave> members,
    std::span<const std::string_view> absent)
{
    if (!ordinary_travel_scope(world, id, route.source) || wipe_id.size() != 32 ||
        wipe_id.find_first_not_of('0') == wipe_id.npos || !std::ranges::all_of(wipe_id, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) return refused("wipe_recovery_scope_unavailable");
    if (route.source == route.destination || !silverfish::native_zone::cooked_campaign_world(route.destination))
        return refused("wipe_recovery_route_unavailable");

    auto seat = observe_ordinary_host(world, route.source);
    if (!seat) return refused("wipe_recovery_scope_unavailable");
    // The stock census can retire the connection before the detached save
    // registry has seen the departure. Keep the original captured generation.
    if (!absent.empty() && !guests::reconcile(seat->roster, ordinary->save.Get(), ordinary->id).accepted)
        return refused("wipe_recovery_retained_guests_pending");
    if (!ordinary_travel_checkpoint(seat->roster, host_generation, members, true, absent))
        return refused("wipe_recovery_checkpoint_changed");
    OrdinaryObservation departure{session::Phase::hosting, ordinary->id, ordinary->generation, route.source, ordinary->port};
    departure.connection = std::move(seat->connection);
    departure.roster = std::move(seat->roster);
    std::string_view diagnostic;
    const auto current = rest::inspect_recovery_route(departure, &diagnostic);
    if (!current) return refused(diagnostic.empty() ? "wipe_recovery_route_unavailable" : diagnostic);
    if (*current != route) return refused("wipe_recovery_route_changed");
    return start_ordinary_travel(*departure.roster, route.destination, {}, 0.0, members,
        OrdinaryRecovery{std::string{wipe_id}, route});
}

std::string_view resume::place_ordinary_returning_guest(const session::HostRoster& roster,
    const guests::BindRequest& binding, U::UObject* detached_save)
{
    const auto same_arrival = [&] {
        return ordinary_travel_scope(roster.world, binding.scope, roster.map) && ordinary->arrival &&
            ordinary->arrival_driver.Get() == roster.driver;
    };
    if (!same_arrival() || ordinary->returning_guests.empty()) return "native guest save bound";
    const auto planned = std::ranges::find(ordinary->returning_guests, binding.character, &TravellingGuest::character);
    if (planned == ordinary->returning_guests.end()) return "native guest save bound";
    if (planned->generation != binding.generation) return "guest_arrival_generation_changed";
    if (!detached_save || detached_save != guests::find_live(roster, ordinary->save.Get(), binding.scope,
            binding.character, binding.pawn)) return "guest_arrival_binding_changed";

    const auto arrival = *ordinary->arrival;
    std::string_view diagnostic;
    const bool placed = travel::place_returning_guest(roster, arrival, binding.pawn, diagnostic);
    if (!same_arrival()) return "guest_arrival_visit_changed";
    // A blocked anchor leaves the guest on their stock spawn with the bound
    // inventory. A later reconnect must not replay this visit's arrival.
    std::erase_if(ordinary->returning_guests, [&](const TravellingGuest& guest) {
        return guest.character == binding.character && guest.generation == binding.generation;
    });
    return placed ? "guest_arrival_applied" : diagnostic.empty() ? "guest_arrival_unavailable" : diagnostic;
}

save::TitleResult resume::adopt_creator_host(U::UWorld* world, const native_stock_creator::Observation& observed)
{
    if (!U::IsInGameThreadRaw() || ordinary || host || !world || !observed.port ||
        observed.mode != save::CreatorMode::host || observed.stage != native_stock_creator::Stage::verified ||
        !observed.connection || observed.connection->world != world || !observed.connection->driver ||
        observed.connection->server_connection || observed.connection->pawns.empty() || observed.slot.empty())
        return refused("The stock host creator has not adopted its private world");

    const auto& connection = *observed.connection;
    const auto roster = session::observe_host_roster(world, observed.map, connection.controller, connection.pawns.front().actor);
    const auto phase = session::observe_phase({observed.map, true, true, false, true, true});
    if (!roster.roster || roster.roster->driver != connection.driver || !phase ||
        phase->phase != session::Phase::hosting || phase->scope.role != session::Role::host ||
        phase->scope.expected_map != observed.map || phase->scope.listen_port != observed.port)
        return refused("The authoritative stock host listener did not match");

    OrdinaryHost adopted;
    adopted.id = observed.scope;
    adopted.map = observed.map;
    adopted.port = observed.port;
    adopted.source = world;
    adopted.arrival_world = world;
    adopted.stage = OrdinaryStage::hosting;
    adopted.creator_working_slot = observed.slot;
    adopted.creator_arrival_driver = connection.driver;
    const auto anchor = native_stock_creator::complete_host_adoption(observed, *roster.roster);
    if (!anchor) return refused("The private working save did not match the authoritative host pawn");
    adopted.instance = anchor->instance;
    adopted.save = anchor->save;
    ordinary.emplace(std::move(adopted));
    return {true, true, "the stock creator campaign was adopted"};
}

bool resume::accept_ordinary_load(U::UWorld* source, std::wstring_view map, bool listen, bool remote)
{
    if (!ordinary || ordinary->stage == OrdinaryStage::hosting) return true;
    if (save::selected_id() != ordinary->id || remote) return false;
    const bool has_source = source && ordinary->source.Get() == source;
    if (ordinary->stage == OrdinaryStage::opening || ordinary->stage == OrdinaryStage::changing_zone)
    {
        const auto& package = ordinary->travel ? ordinary->travel->destination.package : ordinary->package;
        if (listen && has_source && map == package && !ordinary->load_seen && Clock::now() < ordinary->deadline)
        {
            ordinary->load_seen = true;
            return true;
        }
        if (!listen && map == title_package && ordinary->load_seen)
        {
            cancel_ordinary_travel();
            ordinary->stage = OrdinaryStage::returning;
            ordinary->deadline = Clock::now() + transition_timeout;
            ordinary->diagnostic = "The stock host load returned to title";
            session::update_phase(session::PhaseAction::leave);
            return true;
        }
        return false;
    }
    const bool returning = !listen && map == title_package && (has_source || !source);
    if (returning) ordinary->load_seen = true;
    return returning;
}

std::optional<resume::OrdinaryObservation> resume::observe_ordinary(U::UWorld* world,
    const std::optional<title::Input>& current)
{
    if (!U::IsInGameThreadRaw() || !ordinary) return {};
    if (save::selected_id() != ordinary->id)
    {
        ordinary.reset();
        return {};
    }
    const auto now = Clock::now();
    auto map = session::world_package(world);
    OrdinaryObservation result{session::Phase::opening, ordinary->id, ordinary->generation, std::move(map), ordinary->port};
    const auto adopt = [&result](OrdinaryHostSeat&& seat) {
        result.connection = std::move(seat.connection);
        result.roster = std::move(seat.roster);
    };
    if (ordinary->stage == OrdinaryStage::opening && ordinary->load_seen && result.map == ordinary->map)
    {
        auto observed = observe_ordinary_host(world, ordinary->map);
        if (observed)
        {
            const auto arrived = save::observe_ordinary_host_resume(world, ordinary->id, ordinary->save.Get());
            const auto phase = session::observe_phase({result.map, true, true, false, true, true});
            if (arrived && phase && phase->phase == session::Phase::hosting)
            {
                ordinary->stage = OrdinaryStage::hosting;
                ordinary->arrival_world = world;
                ordinary->restored.emplace(RestoredSummary{arrived->seed, arrived->backpack_count,
                    arrived->equipment_count, arrived->eather_remainder});
                ordinary->diagnostic = {};
                adopt(std::move(*observed));
            }
        }
    }
    if (ordinary->stage == OrdinaryStage::changing_zone && ordinary->load_seen && ordinary->travel &&
        result.map == ordinary->travel->destination.map && world != ordinary->source.Get())
    {
        ordinary->diagnostic = "The destination did not expose its scoped host pawn and listener";
        auto observed = observe_ordinary_host(world, result.map, &ordinary->diagnostic);
        if (observed && observed->roster.driver != ordinary->travel->source_driver.Get() &&
            observed->roster.guests.empty())
        {
            auto& change = *ordinary->travel;
            if (change.placement_world.Get() != world)
            {
                change.placement_world = world;
                change.placement_deadline = now + std::chrono::seconds{2};
                change.placement.reset();
                if (change.recovery) change.recovery->anchor.reset();
            }
            if (!change.placement)
            {
                if (auto& recovery = change.recovery; recovery)
                {
                    rest::RecoveryAnchor anchor;
                    change.placement = rest::place_recovery_arrival(observed->roster, ordinary->save.Get(),
                        recovery->route, &ordinary->diagnostic, &anchor, now >= change.placement_deadline);
                    if (change.placement) recovery->anchor.emplace(std::move(anchor));
                }
                else if (auto& matrix = change.matrix; matrix)
                {
                    if (!matrix->placement_uncertain)
                    {
                        change.placement = travel::warp_matrix_party(observed->roster, matrix->pose.position,
                            matrix->pose.rotation, false, ordinary->diagnostic);
                        matrix->placement_uncertain = ordinary->diagnostic.starts_with("mutation_unverified_");
                    }
                    else ordinary->diagnostic = "mutation_unverified_matrix_party_arrival";
                }
                else if (change.saved_rest)
                    change.placement = rest::warp_saved_rest(observed->roster, ordinary->save.Get(), *change.saved_rest,
                        false, ordinary->diagnostic, now >= change.placement_deadline);
                else if (!change.drawn_cube.empty())
                    change.placement = rest::warp_cube_arrival(observed->roster, ordinary->save.Get(), change.drawn_cube,
                        false, ordinary->diagnostic);
                else if (change.arrival == TravelArrival::player_start)
                    change.placement = travel::place_player_start_arrival(observed->roster, change.entrance,
                        ordinary->diagnostic);
                else if (change.arrival == TravelArrival::door)
                    change.placement = travel::place_door_arrival(observed->roster, change.entrance, change.arrival_door,
                        ordinary->diagnostic);
                else if (change.arrival == TravelArrival::discovered_door)
                    change.placement = travel::place_discovered_door_arrival(observed->roster, change.entrance,
                        now >= change.placement_deadline, ordinary->diagnostic);
                else
                    change.placement = travel::place_overlap_arrival(observed->roster, change.entrance,
                        change.arrival == TravelArrival::overlap && now >= change.placement_deadline, ordinary->diagnostic);
            }
            const auto phase = session::observe_phase({result.map, true, true, false, true, true});
            if (change.placement)
            {
                if (!phase || phase->phase != session::Phase::hosting)
                    ordinary->diagnostic = "The destination did not acquire the native host session phase";
                else if (!guests::retire_travel_source(observed->roster, ordinary->save.Get(), ordinary->id, ordinary->map))
                    ordinary->diagnostic = "The destination could not retire the committed source guest roster";
                else
                {
                    ordinary->arrival = std::move(change.placement);
                    ordinary->arrival_driver = observed->roster.driver;
                    ordinary->returning_guests = std::move(change.guests);
                    ordinary->warp.reset();
                    ordinary->recovery_wipe = change.recovery ? std::move(change.recovery->wipe) : std::string{};
                    ordinary->recovery_anchor = change.recovery ? std::move(change.recovery->anchor) : std::nullopt;
                    ordinary->matrix_trip = change.matrix ? std::move(change.matrix->trip) : std::string{};
                    ordinary->map = result.map;
                    ordinary->package = std::move(change.destination.package);
                    ordinary->arrival_world = world;
                    ordinary->travel.reset();
                    ordinary->restored.reset();
                    ordinary->checkpoint.reset();
                    ordinary->stage = OrdinaryStage::hosting;
                    ordinary->diagnostic = {};
                    // Refresh the pawn position on the destination after stock teleport.
                    if (auto placed = observe_ordinary_host(world, result.map)) adopt(std::move(*placed));
                }
            }
        }
    }
    if (ordinary->stage == OrdinaryStage::hosting)
    {
        if (!result.connection)
            if (auto observed = observe_ordinary_host(world, result.map)) adopt(std::move(*observed));
        if (result.connection)
        {
            result.phase = session::Phase::hosting;
            if (const auto& summary = ordinary->restored; summary && world == ordinary->arrival_world.Get())
                result.restored.emplace(save::HostPreparation{ordinary->instance.Get(), ordinary->save.Get(),
                    summary->seed, summary->backpack_count, summary->equipment_count, summary->eather_remainder});
            if (world == ordinary->arrival_world.Get() &&
                result.connection->driver == ordinary->creator_arrival_driver.Get())
                result.creator_working_slot = ordinary->creator_working_slot;
            const auto& checkpoint = ordinary->checkpoint;
            if (checkpoint && checkpoint->world.Get() == world &&
                checkpoint->driver.Get() == result.connection->driver &&
                checkpoint->pawn.Get() == result.connection->pawns.front().actor && checkpoint->receipt.map == result.map)
                result.captured = &checkpoint->receipt;
            if (world == ordinary->arrival_world.Get() && ordinary->arrival)
            {
                result.arrival = &*ordinary->arrival;
                if (ordinary->arrival->placement == "matrix") result.matrix_trip = ordinary->matrix_trip;
                if (ordinary->recovery_anchor)
                {
                    result.recovery_wipe = ordinary->recovery_wipe;
                    result.recovery_anchor = &*ordinary->recovery_anchor;
                }
            }
        }
        else if (result.map == title_map && current_stock_title(world, current)) hold_ordinary_title();
    }
    else if (ordinary->stage == OrdinaryStage::returning)
    {
        if (current_stock_title(world, current)) hold_ordinary_title();
        else if (now >= ordinary->deadline)
        {
            ordinary->diagnostic = "The native host did not return to title";
            if (!ordinary->load_seen && world == ordinary->source.Get())
            {
                if (auto observed = observe_ordinary_host(world, result.map))
                {
                    adopt(std::move(*observed));
                    restore_ordinary_hosting(result.map);
                    result.phase = session::Phase::hosting;
                }
            }
        }
    }
    else if (ordinary->stage == OrdinaryStage::opening && now >= ordinary->deadline)
    {
        ordinary->diagnostic = "The native host did not complete stock travel";
        if (current_stock_title(world, current))
        {
            hold_ordinary_title();
            const auto rollback = save::rollback_host_resume_at_title(world, ordinary->id);
            if (!rollback.accepted) ordinary->diagnostic = rollback.message;
        }
    }
    else if (ordinary->stage == OrdinaryStage::changing_zone && now >= ordinary->deadline)
    {
        if (ordinary->diagnostic.empty())
            ordinary->diagnostic = "The native host did not complete the stock zone transition";
        if (current_stock_title(world, current)) hold_ordinary_title();
        else if (world == ordinary->source.Get() && result.map == ordinary->map)
        {
            if (auto source = observe_ordinary_host(world, result.map);
                source && ordinary->travel && source->roster.driver == ordinary->travel->source_driver.Get())
            {
                cancel_ordinary_travel();
                restore_ordinary_hosting(result.map);
                adopt(std::move(*source));
                result.phase = session::Phase::hosting;
                ordinary->diagnostic = "stock_zone_travel_restored_source";
            }
        }
    }
    if (ordinary->stage == OrdinaryStage::returning) result.phase = session::Phase::leaving;
    if (ordinary->stage == OrdinaryStage::at_title && result.map == title_map && current_stock_title(world, current))
        result.phase = session::Phase::ready;
    result.diagnostic = ordinary->diagnostic;
    return result;
}

save::TitleResult resume::return_ordinary(U::UWorld* world, const std::optional<title::Input>& current, std::string_view id)
{
    if (!U::IsInGameThreadRaw() || !ordinary || ordinary->id != id || save::selected_id() != id)
        return refused("The private host scope did not match");
    if (ordinary->stage != OrdinaryStage::opening && current_stock_title(world, current))
    {
        hold_ordinary_title();
        return {true, false, "The stock title is already available"};
    }
    if (ordinary->stage == OrdinaryStage::returning) return {true, false, "leaving session"};
    const bool failed_arrival = (ordinary->stage == OrdinaryStage::opening || ordinary->stage == OrdinaryStage::changing_zone) &&
        ordinary->load_seen &&
        Clock::now() >= ordinary->deadline;
    if (ordinary->stage != OrdinaryStage::hosting && !failed_arrival)
        return refused("The native host world is unavailable");
    const auto map = session::world_package(world);
    auto* stock = ordinary->save.Get();
    const auto observed = session::observe_host_roster(world, map);
    session::Pawn local;
    const bool exact = observed.roster && stock && save::host_resume_installed(world, id, stock) &&
        session::read_pawn(world, observed.roster->pawn, true, local) && local.save == stock;
    if (!exact) return refused("The stock return to title is unavailable");

    cancel_ordinary_travel();
    ordinary->stage = OrdinaryStage::returning;
    ordinary->source = world;
    ordinary->load_seen = false;
    ordinary->deadline = Clock::now() + transition_timeout;
    ordinary->diagnostic = {};
    session::update_phase(session::PhaseAction::leave);
    if (travel::request_local_title(world, observed.roster->controller)) return {true, true, "leaving session"};
    restore_ordinary_hosting(map);
    return refused("The stock return to title was refused");
}

save::TitleResult resume::finish_ordinary(const title::Input& input, std::string_view id)
{
    if (!U::IsInGameThreadRaw() || !ordinary || ordinary->id != id || save::selected_id() != id ||
        ordinary->stage != OrdinaryStage::at_title)
        return refused("The returning host save scope did not match");
    const auto released = save::release_at_title(input.world, input.controller, id);
    if (released.accepted || (released.mutated && save::selected_id().empty())) ordinary.reset();
    return released;
}

std::string resume::status_rows()
{
    if (!host) return {};
    std::string row{"session\thost\t"};
    if (host->stage == Stage::hosting)
    {
        row.append("hosting\t").append(host->map).append("\t");
        row.append(std::to_string(host->roster.peers.size())).append("\t0\n");
        row.append("native-host-resume\t").append(host->id).append("\t").append(host->generation).append("\t");
        row.append(host->map).append("\t").append(std::to_string(host->port)).append("\t");
        silverfish::local_bridge::append_status_text(row, host->pawn);
        row.push_back('\n');
        if (const auto& start = host->world_start)
        {
            row.append("native-host-world-start\t").append(host->map).append("\t");
            row.append(std::to_string(start->seed)).append("\t").append(std::to_string(start->milliseconds)).push_back('\t');
            row.append(start->static_seed ? std::to_string(*start->static_seed) : "-").push_back('\n');
        }
        append_roster_rows(row);
        if (const auto& saved = host->checkpoint)
        {
            row.append("native-host-save\tcaptured\t").append(saved->slot).append("\t").append(saved->map).push_back('\t');
            silverfish::local_bridge::append_status_text(row, saved->pawn);
            row.append("\t").append(std::to_string(saved->seed)).append("\t").append(std::to_string(saved->backpack_count));
            row.append("\t").append(std::to_string(saved->equipment_count)).push_back('\t');
            char remainder[32];
            const auto converted = saved->eather_remainder
                ? std::to_chars(remainder, remainder + sizeof remainder, *saved->eather_remainder)
                : std::to_chars_result{remainder, std::errc::invalid_argument};
            if (converted.ec == std::errc{}) row.append(remainder, converted.ptr);
            else row.push_back('-');
            row.push_back('\n');
        }
    }
    else
    {
        row.append(host->stage == Stage::leaving ? "leaving\t" : "opening\t");
        const bool still_at_source = !host->load_seen;
        const auto map = host->stage == Stage::opening && still_at_source ? title_map : std::string_view{host->map};
        row.append(map).append("\t0\t0\n");
        if (host->stage == Stage::changing_zone && host->zone)
        {
            row.append("native-host-travel\topening\t").append(host->id).append("\t").append(host->map);
            row.append("\t").append(host->zone->map).append("\t").append(std::to_string(host->port)).push_back('\n');
        }
    }
    if (!host->error.empty())
    {
        row.append("diagnostic\t");
        silverfish::local_bridge::append_status_text(row, host->error);
        row.push_back('\n');
    }
    return row;
}
