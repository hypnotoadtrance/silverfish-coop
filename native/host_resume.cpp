#include "host_resume.hpp"
#include "host_travel.hpp"
#include "listener_bind.hpp"
#include "local_bridge.hpp"
#include "session_observation.hpp"

#include <charconv>
#include <chrono>
#include <utility>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace resume = silverfish::native_host_resume;
    namespace save = silverfish::native_save_scope;
    namespace session = silverfish::session_observation;
    namespace travel = silverfish::native_host_travel;
    namespace listener = silverfish::native_listener_bind;
    using Clock = std::chrono::steady_clock;

    constexpr std::string_view title_map = "/Game/Classes/Maps/MainMenu_P";
    constexpr std::wstring_view title_package = L"/Game/Classes/Maps/MainMenu_P";
    constexpr auto transition_timeout = std::chrono::seconds{15};
    constexpr auto startup_poll_period = std::chrono::milliseconds{50};
    constexpr auto peer_poll_period = std::chrono::milliseconds{250};

    enum class Stage { opening, hosting, leaving };
    struct Host
    {
        std::string id, generation, map, pawn;
        std::wstring package;
        U::FWeakObjectPtr source, stock_save, hosted_world;
        std::uint16_t port{};
        int clients{};
        Stage stage{Stage::opening};
        Clock::time_point deadline{}, next_poll{};
        bool load_seen{};
        std::string_view error;
        std::vector<std::pair<int, std::string>> peers;
        std::optional<save::HostCapture> checkpoint;
    };
    thread_local std::optional<Host> host;

    save::TitleResult refused(std::string_view reason) { return {false, false, reason}; }

    std::optional<session::Snapshot> observe_host(U::UWorld* world)
    {
        if (!world || !host->stock_save.Get() || !save::host_resume_installed(world, host->id, host->stock_save.Get()))
            return {};
        // Qualify the local generation independently of newly possessed remote pawns.
        // The gameplay census omits shared saves from health and inventory observations.
        auto observed = session::observe(world, session::Seat::host, host->map, false);
        if (!observed || !observed->driver || observed->server_connection || observed->pawns.empty() ||
            observed->pawns.front().guest_slot != 0) return {};
        session::Pawn local;
        if (!session::read_pawn(world, observed->pawns.front().actor, true, local) ||
            local.save != host->stock_save.Get()) return {};
        return observed;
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

    bool refresh_peers(const session::Snapshot& observed)
    {
        std::vector<std::pair<int, std::string>> current;
        for (const auto& pawn : observed.pawns)
            if (pawn.guest_slot != 0) current.emplace_back(pawn.guest_slot, pawn.name);
        if (host->clients == observed.clients && host->peers == current) return false;
        host->clients = observed.clients;
        host->peers = std::move(current);
        return true;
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
    const auto observed = observe_host(world);
    if (!observed) return refused("The authoritative host save is unavailable");
    auto result = save::capture_host_generation(world, observed->controller, observed->pawns.front().actor,
        id, generation, observed->map);
    if (!result.capture) return {false, result.wrote, result.reason};
    host->checkpoint = std::move(result.capture);
    return {true, result.wrote, "canonical stock host save captured"};
}

save::TitleResult resume::leave(U::UWorld* world, std::string_view id)
{
    if (!host || host->id != id || save::selected_id() != id) return refused("The co-op save scope did not match");
    if (host->stage != Stage::hosting || host->hosted_world.Get() != world)
        return refused("The native host world is unavailable");
    const auto observed = observe_host(world);
    const auto departure = observed ? travel::prepare_return(world, observed->controller) : std::nullopt;
    if (!departure) return refused("The stock return to title is unavailable");
    start_leaving();
    if (travel::request(*departure)) return {true, true, "stock native return to title requested"};
    session::reset_phase();
    session::update_phase(session::PhaseAction::host, host->map, host->port);
    host->stage = Stage::hosting;
    return refused("The stock return to title was refused");
}

bool resume::preserve_load(U::UWorld* source, std::wstring_view map, bool listen, bool remote)
{
    if (!host || !source || remote || save::selected_id() != host->id) return false;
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
        if (host->hosted_world.Get() != world) return false;
        const auto observed = observe_host(world);
        return observed && refresh_peers(*observed);
    }
    host->next_poll = now + startup_poll_period;
    if (host->stage == Stage::opening && host->load_seen)
    {
        if (const auto observed = observe_host(world))
        {
            const auto phase = session::observe_phase({observed->map, true, true, false, true, true});
            if (!phase || phase->phase != session::Phase::hosting) return false;
            host->hosted_world = world;
            host->stage = Stage::hosting;
            host->pawn = observed->pawns.front().name;
            refresh_peers(*observed);
            host->error = {};
            return true;
        }
    }
    if (title && ((host->stage == Stage::leaving && host->load_seen) || now >= host->deadline))
    {
        listener::cancel_host(U::Cast<U::UWorld>(host->source.Get()), host->port);
        const auto released = save::release_at_title(title->world, title->controller, host->id);
        if (released.accepted)
        {
            abandon();
            return true;
        }
        if (host->error == released.message) return false;
        host->error = released.message;
        return true;
    }
    if (now < host->deadline || !host->error.empty()) return false;
    host->error = "The native host did not complete stock travel";
    return true;
}

void resume::close(U::UWorld* world, const std::optional<native_title_entry::Input>& title)
{
    if (!host) return;
    if (host->stage == Stage::hosting) leave(world, host->id);
    if (!title || (host->stage == Stage::opening && Clock::now() < host->deadline)) return;
    listener::cancel_host(U::Cast<U::UWorld>(host->source.Get()), host->port);
    save::release_at_title(title->world, title->controller, host->id);
    if (save::active()) save::clear();
    abandon();
}

void resume::abandon()
{
    if (!host) return;
    listener::cancel_host(U::Cast<U::UWorld>(host->source.Get()), host->port);
    session::reset_phase();
    host.reset();
}

std::string resume::status_rows()
{
    if (!host) return {};
    std::string row{"session\thost\t"};
    if (host->stage == Stage::hosting)
    {
        row.append("hosting\t").append(host->map).append("\t").append(std::to_string(host->clients)).append("\t0\n");
        row.append("native-host-resume\t").append(host->id).append("\t").append(host->generation).append("\t");
        row.append(host->map).append("\t").append(std::to_string(host->port)).append("\t");
        silverfish::local_bridge::append_status_text(row, host->pawn);
        row.push_back('\n');
        for (const auto& [slot, pawn] : host->peers)
        {
            row.append("native-host-peer\t").append(std::to_string(slot)).push_back('\t');
            silverfish::local_bridge::append_status_text(row, pawn);
            row.push_back('\n');
        }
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
        row.append(host->stage == Stage::opening ? "opening\t" : "leaving\t");
        const bool still_at_source = !host->load_seen;
        const auto map = host->stage == Stage::opening && still_at_source ? title_map : std::string_view{host->map};
        row.append(map).append("\t0\t0\n");
    }
    if (!host->error.empty())
    {
        row.append("diagnostic\t");
        silverfish::local_bridge::append_status_text(row, host->error);
        row.push_back('\n');
    }
    return row;
}
