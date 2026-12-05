#include "title_form_exchange.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>

#include <Windows.h>

namespace forms = silverfish::native_title_forms;

namespace
{
    constexpr std::uint32_t maximum_action_bytes = 132 * 1024;
    constexpr std::uint32_t maximum_page_bytes = 140 * 1024;
    constexpr std::size_t choice_limit = 12, field_limit = 4, value_limit = 32 * 1024;
    constexpr std::size_t fixture_packet_limit = value_limit + 54;

    std::mutex mutex;
    using Clock = std::chrono::steady_clock;
    constexpr auto offer_lifetime = std::chrono::seconds{8};
    Clock::time_point expires;
    std::uint64_t lease{}, next_lease{}, pending_serial{}, next_serial{};
    unsigned actions{};
    bool pending_guest_creator{};
    std::string pending_action;
    std::optional<forms::Update> update;

    using FixtureTicket = std::pair<std::uint64_t, std::uint64_t>;
    std::uint64_t next_fixture_serial{};
    std::optional<forms::FixtureCommand> pending_fixture;
    std::optional<FixtureTicket> running_fixture;
    std::optional<std::pair<FixtureTicket, int>> fixture_receipt;

    bool flag(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    }

    bool fixtures_enabled()
    {
        return forms::enabled() && flag(L"SILVERFISH_COOP_HEADLESS") && flag(L"SILVERFISH_COOP_TITLE_FIXTURES");
    }

    FixtureTicket ticket(const forms::FixtureCommand& command) { return {command.lease, command.serial}; }

    void clear_fixture_value(forms::FixtureCommand& command)
    {
        if (!command.value.empty()) SecureZeroMemory(command.value.data(), command.value.size());
        command.value.clear();
    }

    void discard_fixture()
    {
        if (pending_fixture) clear_fixture_value(*pending_fixture);
        pending_fixture.reset();
    }

    bool key_valid(std::string_view value)
    {
        return !value.empty() && value.size() <= 48 && std::ranges::all_of(value, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_';
        });
    }

    bool scope_token(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of('0') != value.npos &&
            std::ranges::all_of(value, [](char c) { return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9'); });
    }

    bool line_valid(std::string_view value, std::size_t limit)
    {
        if (value.size() > limit || std::ranges::any_of(value, [](unsigned char c) { return c < 32 || c == 127; }))
            return false;
        return value.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            value.data(), static_cast<int>(value.size()), nullptr, 0) > 0;
    }

    bool fixed_columns(std::string_view source, std::span<std::string_view> row)
    {
        if (row.empty()) return false;
        for (auto& value : row.first(row.size() - 1))
        {
            const auto end = source.find('\t');
            if (end == source.npos) return false;
            value = source.substr(0, end);
            source.remove_prefix(end + 1);
        }
        row.back() = source;
        return source.find('\t') == source.npos;
    }

    std::string_view line(std::string_view& source)
    {
        const auto end = source.find('\n');
        if (end == source.npos) return {};
        const auto text = source.substr(0, end);
        source.remove_prefix(end + 1);
        return text;
    }

    using FixtureAction = forms::FixtureCommand::Action;
    struct FixtureFields { std::string_view key, value; FixtureAction action; };

    std::optional<FixtureFields> decode_fixture(std::string_view packet)
    {
        if (!packet.ends_with('\n')) return {};
        const auto entry = line(packet);
        if (!packet.empty()) return {};
        if (entry.starts_with("click\t") || entry.starts_with("avatar\t"))
        {
            std::array<std::string_view, 2> columns;
            if (fixed_columns(entry, columns) && key_valid(columns[1]))
                return FixtureFields{columns[1], {}, columns[0] == "avatar" ? FixtureAction::avatar : FixtureAction::click};
        }
        else if (entry.starts_with("set\t"))
        {
            std::array<std::string_view, 3> columns;
            if (fixed_columns(entry, columns) && key_valid(columns[1]) && line_valid(columns[2], value_limit))
                return FixtureFields{columns[1], columns[2], FixtureAction::set};
        }
        return {};
    }

    std::optional<forms::Update> decode(std::string_view packet)
    {
        using Kind = forms::Update::Kind;
        if (packet == "back\n") return forms::Update{Kind::back, {}};
        if (packet == "launch\n") return forms::Update{Kind::launch, {}};
        if (!packet.ends_with('\n')) return {};
        if (packet.starts_with("guest\t"))
        {
            std::array<std::string_view, 3> request;
            if (!fixed_columns(line(packet), request) || !packet.empty() ||
                !scope_token(request[1]) || !scope_token(request[2]) || request[1] == request[2]) return {};
            return forms::Update{Kind::guest_creator, {}, std::string{request[1]}, std::string{request[2]}};
        }

        std::array<std::string_view, 5> header;
        if (!fixed_columns(line(packet), header) || header[0] != "page" ||
            !key_valid(header[1]) || header[2].empty() || !line_valid(header[2], 160) ||
            !line_valid(header[3], 300) || (!header[4].empty() && !key_valid(header[4]))) return {};
        forms::Page page{std::string{header[1]}, std::string{header[2]}, std::string{header[3]}, std::string{header[4]}};
        std::vector<std::string_view> used_keys;
        while (!packet.empty())
        {
            const auto entry = line(packet);
            if (entry.starts_with("choice\t"))
            {
                std::array<std::string_view, 3> columns;
                if (!fixed_columns(entry, columns) || page.choices.size() >= choice_limit || !key_valid(columns[1]) ||
                    columns[2].empty() || !line_valid(columns[2], 120) || std::ranges::find(used_keys, columns[1]) != used_keys.end())
                    return {};
                page.choices.push_back({std::string{columns[1]}, std::string{columns[2]}});
                used_keys.push_back(columns[1]);
            }
            else if (entry.starts_with("avatar\t") || entry.starts_with("detail\t"))
            {
                std::array<std::string_view, 3> columns;
                if (!fixed_columns(entry, columns)) return {};
                const auto row = std::ranges::find(page.choices, columns[1], &forms::Choice::key);
                if (row == page.choices.end()) return {};
                const bool avatar = columns[0] == "avatar";
                auto& value = avatar ? row->avatar : row->detail;
                if (!value.empty() || (!avatar && columns[2].empty()) || !line_valid(columns[2], avatar ? 8500 : 100)) return {};
                value = columns[2];
            }
            else if (entry.starts_with("field\t"))
            {
                std::array<std::string_view, 5> columns;
                if (!fixed_columns(entry, columns) || page.fields.size() >= field_limit || !key_valid(columns[1]) ||
                    columns[2].empty() || !line_valid(columns[2], 120) || !line_valid(columns[3], value_limit) ||
                    (columns[4] != "0" && (columns[4] != "1" || !columns[3].empty())) ||
                    std::ranges::find(used_keys, columns[1]) != used_keys.end()) return {};
                page.fields.push_back({std::string{columns[1]}, std::string{columns[2]}, std::string{columns[3]}, columns[4] == "1"});
                used_keys.push_back(columns[1]);
            }
            else return {};
        }
        if (page.choices.empty() || (!page.focus.empty() && std::ranges::find(used_keys, page.focus) == used_keys.end()))
            return {};
        return forms::Update{Kind::page, std::move(page)};
    }

    void clear_pending()
    {
        if (!pending_action.empty()) SecureZeroMemory(pending_action.data(), pending_action.size());
        pending_action.clear();
        pending_serial = 0;
        pending_guest_creator = false;
    }

    void withdraw_offer()
    {
        clear_pending();
        update = forms::Update{forms::Update::Kind::back, {}};
        actions = 0;
    }
}

bool forms::enabled()
{
    return flag(L"SILVERFISH_COOP_NATIVE_TITLE_FORMS") && flag(L"SILVERFISH_COOP_UNIFIED_TITLE");
}

void forms::mount()
{
    if (!enabled()) return;
    std::lock_guard lock(mutex);
    lease = ++next_lease;
    actions = 0;
    clear_pending();
    update.reset();
    discard_fixture();
}

void forms::retire()
{
    std::lock_guard lock(mutex);
    lease = 0;
    actions = 0;
    clear_pending();
    update.reset();
    discard_fixture();
}

unsigned forms::offered()
{
    std::lock_guard lock(mutex);
    if (actions && Clock::now() >= expires) withdraw_offer();
    return actions;
}

bool forms::enqueue(std::string_view page, std::string_view key, std::span<const Values::value_type> values)
{
    if (!key_valid(page) || !key_valid(key) || values.size() > field_limit) return false;
    for (const auto& [name, value] : values)
        if (!key_valid(name) || !line_valid(value, value_limit)) return false;
    std::lock_guard lock(mutex);
    if (!lease || !actions || Clock::now() >= expires || pending_serial || update) return false;
    pending_guest_creator = (actions & 2) && page == "join-catalogue" && key == "new-character" && values.empty();
    pending_serial = ++next_serial;
    pending_action.append("1\t").append(page).append("\t").append(key).append("\n");
    for (const auto& [name, value] : values)
        pending_action.append(name).append("\t").append(value).append("\n");
    return true;
}

std::optional<forms::Update> forms::take_update()
{
    std::lock_guard lock(mutex);
    return std::exchange(update, {});
}

std::optional<forms::FixtureCommand> forms::take_fixture()
{
    std::lock_guard lock(mutex);
    if (!pending_fixture || pending_fixture->lease != lease || running_fixture) return {};
    running_fixture = ticket(*pending_fixture);
    return std::exchange(pending_fixture, {});
}

void forms::finish_fixture(FixtureCommand& command, bool accepted)
{
    clear_fixture_value(command);
    std::lock_guard lock(mutex);
    if (running_fixture != ticket(command)) return;
    // A valid final click can retire this lease as it starts the game.
    fixture_receipt = std::pair{*running_fixture, accepted ? 1 : -1};
    running_fixture.reset();
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishTitleFormFixtureSubmitV1(
    std::uint64_t expected, const char* packet, std::uint32_t length)
{
    if (!expected || !packet || !length || length > fixture_packet_limit || !fixtures_enabled()) return 0;
    const auto fields = decode_fixture({packet, length});
    if (!fields) return 0;
    std::lock_guard lock(mutex);
    if (lease != expected || pending_fixture || running_fixture) return 0;
    const auto serial = ++next_fixture_serial;
    pending_fixture.emplace(forms::FixtureCommand{expected, serial, std::string{fields->key},
        std::string{fields->value}, fields->action});
    return serial;
}

extern "C" __declspec(dllexport) int SilverfishTitleFormFixtureResultV1(std::uint64_t expected, std::uint64_t serial)
{
    if (!expected || !serial || !fixtures_enabled()) return -2;
    const FixtureTicket requested{expected, serial};
    std::lock_guard lock(mutex);
    if (fixture_receipt && fixture_receipt->first == requested) return fixture_receipt->second;
    return running_fixture == requested || (pending_fixture && ticket(*pending_fixture) == requested) ? 0 : -2;
}

extern "C" __declspec(dllexport) std::uint64_t SilverfishTitleFormLeaseV1()
{
    std::lock_guard lock(mutex);
    return lease;
}

extern "C" __declspec(dllexport) int SilverfishTitleFormOfferV1(std::uint64_t expected, unsigned enabled)
{
    if (enabled > 15 || ((enabled & 4) && !(enabled & 2))) return 0;
    std::lock_guard lock(mutex);
    if (!lease || lease != expected) return 0;
    if (actions && !enabled) withdraw_offer();
    actions = enabled;
    expires = Clock::now() + offer_lifetime;
    return 1;
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishTitleFormActionV1(std::uint64_t expected,
    char* buffer, std::uint32_t capacity, std::uint64_t* serial)
{
    if (!buffer || !serial) return 0;
    std::lock_guard lock(mutex);
    if (lease != expected || Clock::now() >= expires || !pending_serial || pending_action.size() > maximum_action_bytes ||
        capacity < pending_action.size()) return 0;
    std::memcpy(buffer, pending_action.data(), pending_action.size());
    *serial = pending_serial;
    return static_cast<std::uint32_t>(pending_action.size());
}

extern "C" __declspec(dllexport) int SilverfishTitleFormReplyV1(std::uint64_t expected, std::uint64_t serial,
    const char* packet, std::uint32_t length)
{
    if (!packet || !length || length > maximum_page_bytes) return 0;
    auto result = decode({packet, length});
    if (!result) return 0;
    constexpr unsigned host = 1, join = 2;
    unsigned eligible = join;
    if (result->page)
    {
        if (result->page->key == "multiplayer-recovery") eligible = host | join;
        else if (result->page->key.starts_with("host-")) eligible = host;
    }
    std::lock_guard lock(mutex);
    // A fast read may finish before the game thread draws the loading page.
    const bool replaces_loading = !serial && update && update->page &&
        update->page->key == "multiplayer-loading" && result->kind == forms::Update::Kind::page;
    if (!lease || lease != expected || Clock::now() >= expires || pending_serial != serial ||
        (update && !replaces_loading) ||
        (!serial && (!(actions & eligible) || result->kind != forms::Update::Kind::page)) ||
        (result->kind == forms::Update::Kind::guest_creator && !pending_guest_creator)) return 0;
    clear_pending();
    update = std::move(result);
    return 1;
}
