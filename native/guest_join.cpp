#include "guest_join.hpp"
#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "local_bridge.hpp"
#include "session_observation.hpp"

#include <chrono>

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace join = silverfish::native_guest_join;
    namespace save = silverfish::native_save_scope;
    namespace census = silverfish::session_observation;
    namespace travel = silverfish::native_host_travel;
    namespace title = silverfish::native_title_entry;
    using Clock = std::chrono::steady_clock;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";
    constexpr std::wstring_view title_package = L"/Game/Classes/Maps/MainMenu_P";
    constexpr auto timeout = std::chrono::seconds{15};
    constexpr auto transition_poll = std::chrono::milliseconds{50};
    constexpr auto connection_poll = std::chrono::milliseconds{250};

    enum class Stage { joining, connected, disconnected, leaving };
    struct Guest
    {
        std::string id, session, visit, map;
        std::wstring package;
        std::int32_t seed;
        std::int64_t milliseconds;
        std::optional<std::optional<std::int32_t>> static_seed;
        std::uint16_t port;
        U::FWeakObjectPtr source, save, world, driver, server;
        std::string pawn, connection;
        U::FWeakObjectPtr return_source;
        Stage stage{Stage::joining};
        bool returning{}, closing{};
        Clock::time_point deadline{}, next_poll{};
        std::string_view error;

        save::GuestStart start() const { return {session, visit, map, seed, milliseconds, static_seed}; }
        travel::GuestConnection network() const { return {driver.Get(), server.Get()}; }
    };
    thread_local std::optional<Guest> guest;

    save::TitleResult refused(std::string_view reason) { return {false, false, reason}; }

    std::optional<census::Snapshot> observe(U::UWorld* world, bool read_save)
    {
        const auto network = guest->network();
        if (!world || !network.driver || !network.server) return {};
        auto current = census::observe(world, census::Seat::guest, guest->map, read_save);
        if (!current || current->driver != network.driver || current->server_connection != network.server ||
            current->pawns.empty() || current->pawns.front().guest_slot != 0) return {};
        return current;
    }

    void start_leaving()
    {
        guest->stage = Stage::leaving;
        guest->returning = false;
        guest->deadline = Clock::now() + timeout;
        guest->next_poll = {};
        guest->error = {};
        census::update_phase(census::PhaseAction::leave);
    }

    save::TitleResult request_leave(U::UWorld* world, const std::optional<title::Input>& at_title)
    {
        if (guest->stage == Stage::leaving) return {true, false, "stock guest return already requested"};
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
        if (guest->stage != Stage::leaving) start_leaving();
        return {true, true, "stock native guest return to title requested"};
    }

    bool finish_return(const title::Input& current)
    {
        auto error = std::string_view{};
        if (const auto id = save::selected_id(); id == guest->id)
        {
            const auto result = save::release_at_title(current.world, current.controller, guest->id);
            if (!result.accepted) error = result.message;
        }
        else if (id.empty()) error = title::refresh_singleplayer(current);
        else error = "The returning guest save scope changed";
        if (!error.empty())
        {
            if (guest->error == error) return false;
            guest->error = error;
            return true;
        }
        census::reset_phase();
        guest.reset();
        return true;
    }

    bool report_error(std::string_view message)
    {
        if (guest->error == message) return false;
        guest->error = message;
        return true;
    }
}

bool join::active() { return guest.has_value(); }

bool join::observation_due() { return guest && Clock::now() >= guest->next_poll; }

save::TitleResult join::begin(const title::Input& current, std::string_view id, const save::GuestStart& start,
    std::uint16_t port)
{
    if (guest) return refused("A native guest join is already active");
    if (save::selected_id() != id) return refused("The co-op save scope did not match");
    const auto departure = travel::prepare_guest(current, port);
    if (!departure) return refused("The stock guest travel request is unavailable");
    const auto staged = save::prepare_guest_start(current.world, current.controller, id, start);
    const auto rollback = [&] (std::string_view reason) -> save::TitleResult {
        if (staged.mutated)
        {
            const auto released = save::release_at_title(current.world, current.controller, id);
            if (!released.accepted) return released;
        }
        return {false, staged.mutated, reason};
    };
    if (!staged.save) return rollback(staged.reason);
    if (!silverfish::native_listener_bind::arm_guest(current.world))
        return rollback("The private co-op guest socket is unavailable");
    guest.emplace(Guest{std::string{id}, std::string{start.session}, std::string{start.visit}, std::string{start.map},
        {start.map.begin(), start.map.end()}, start.seed, start.milliseconds, start.static_seed, port,
        U::FWeakObjectPtr{current.world}, U::FWeakObjectPtr{staged.save}});
    guest->deadline = Clock::now() + timeout;
    if (census::update_phase(census::PhaseAction::join) && travel::request(*departure))
        return {true, true, "stock native guest travel requested"};
    guest.reset();
    census::reset_phase();
    silverfish::native_listener_bind::cancel_guest(current.world);
    return rollback("The stock guest travel request was refused");
}

save::TitleResult join::leave(U::UWorld* world, const std::optional<title::Input>& current,
    std::string_view id, std::string_view session, std::string_view visit)
{
    if (!guest || guest->id != id || save::selected_id() != id)
        return refused("The co-op save scope did not match");
    if (guest->session != session || guest->visit != visit) return refused("The native guest visit did not match");
    return request_leave(world, current);
}

bool join::accept_load(U::UWorld* source, std::wstring_view map, bool listen,
    std::wstring_view host, int port, U::UPendingNetGame* pending)
{
    if (!guest || !source || listen || save::selected_id() != guest->id) return false;
    if (map == title_package && !pending && host.empty() &&
        (guest->source.Get() == source || guest->world.Get() == source))
    {
        if (guest->stage != Stage::leaving) start_leaving();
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
    return true;
}

bool join::poll(U::UWorld* world, const std::optional<title::Input>& current)
{
    if (!guest || Clock::now() < guest->next_poll) return false;
    const auto now = Clock::now();
    guest->next_poll = now + (guest->stage == Stage::connected ? connection_poll : transition_poll);
    if (guest->stage == Stage::leaving)
    {
        if (current && guest->returning && current->world != guest->return_source.Get()) return finish_return(*current);
        return now >= guest->deadline && report_error("The native guest did not return to the stock title");
    }
    if (guest->closing || (guest->stage == Stage::joining && now >= guest->deadline && current))
    {
        const auto result = request_leave(world, current);
        if (result.accepted) return true;
        if (guest->closing && guest->stage != Stage::connected) return report_error(result.message);
    }
    if (guest->stage == Stage::joining)
    {
        if (const auto observed = observe(world, false))
        {
            const auto bound = save::bind_arrived_guest(world, observed->controller, observed->pawns.front().actor,
                guest->id, guest->start());
            if (bound.save && bound.save == guest->save.Get())
            {
                const auto phase = census::observe_phase({observed->map, true, false, true, true, true});
                if (!phase || phase->phase != census::Phase::connected) return false;
                guest->world = world;
                guest->stage = Stage::connected;
                guest->pawn = observed->pawns.front().name;
                guest->connection = RC::to_string(observed->server_connection->GetFullName());
                guest->error = {};
                return true;
            }
            if (now >= guest->deadline) return report_error(bound.reason);
        }
        return now >= guest->deadline && report_error("The native guest did not adopt the stock connection");
    }
    if (guest->stage != Stage::connected) return false;
    const auto observed = observe(world, false);
    if (world == guest->world.Get() && observed && save::guest_view_matches(world, guest->id, guest->save.Get()))
    {
        census::Pawn local;
        if (census::read_pawn(world, observed->pawns.front().actor, true, local) && local.save == guest->save.Get())
            return false;
    }
    guest->stage = Stage::disconnected;
    census::observe_phase({guest->map, false, false, false, false, false});
    return report_error("The scoped native guest connection or pawn save was lost");
}

void join::close()
{
    if (!guest || guest->closing) return;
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
        case Stage::disconnected: row.append("disconnected\t"); break;
        case Stage::leaving: row.append("leaving\t"); break;
    }
    const bool connected = guest->stage == Stage::connected;
    const bool in_world = guest->world.Get() != nullptr;
    row.append(in_world ? std::string_view{guest->map} : title_map).append(connected ? "\t0\t1\n" : "\t0\t0\n");
    if (connected)
    {
        const auto static_text = !guest->static_seed ? "~" : !*guest->static_seed ? "-" : std::to_string(**guest->static_seed);
        row.append("native-guest-join\t").append(guest->id).append("\t").append(guest->session).append("\t");
        row.append(guest->visit).append("\t").append(guest->map).append("\t").append(std::to_string(guest->port));
        row.append("\t").append(std::to_string(guest->seed)).append("\t").append(std::to_string(guest->milliseconds));
        row.append("\t").append(static_text).push_back('\t');
        silverfish::local_bridge::append_status_text(row, guest->pawn);
        row.push_back('\t');
        silverfish::local_bridge::append_status_text(row, guest->connection);
        row.push_back('\n');
        row.append("native-guest-world-start\t").append(guest->session).append("\t").append(guest->visit);
        row.append("\t").append(guest->map).append("\t").append(std::to_string(guest->seed));
        row.append("\t").append(std::to_string(guest->milliseconds));
        if (guest->static_seed) row.append("\t").append(static_text);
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
