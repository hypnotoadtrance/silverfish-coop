#include "title_guest_creator.hpp"

#include "save_scope.hpp"
#include "stock_creator.hpp"
#include "stock_creator_fixture.hpp"
#include "stock_guest_editor.hpp"
#include "stock_guest_profile.hpp"
#include "title_form_exchange.hpp"
#include "title_startup.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>

#include <Windows.h>

namespace title_guest = silverfish::native_title_guest_creator;

namespace
{
    namespace U = RC::Unreal;
    namespace title = silverfish::native_title_entry;
    namespace creator = silverfish::native_stock_creator;
    namespace save = silverfish::native_save_scope;
    namespace startup = silverfish::native_title_startup;
    using Clock = std::chrono::steady_clock;

    constexpr auto sample_period = std::chrono::milliseconds{50};
    constexpr std::uint32_t packet_limit = 8192;

    // Run is consumed only on the game thread. The worker sees a bounded copy of
    // the receipt, independent of the title widgets and of the gameplay queue.
    struct Run
    {
        std::string scope, attempt;
        std::string diagnostic, fixture_result;
        std::optional<creator::GuestChoice> character;
        std::string_view terminal;
        bool owns_scope{}, editor_active{};
        Clock::time_point next_tick{};
    };

    struct FixtureRequest
    {
        std::string action, value;
    };

    std::optional<Run> current;
    std::mutex publication_mutex;
    std::string published_attempt, published_packet;
    std::uint64_t revision{};
    bool fixture_enabled_for_attempt{};
    std::optional<FixtureRequest> fixture_request;

    bool flag(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    }

    bool token(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of('0') != value.npos &&
            std::ranges::all_of(value, [](char c) { return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9'); });
    }

    bool field_text(std::string_view value)
    {
        return std::ranges::none_of(value, [](unsigned char c) { return c < 32 || c == 127; });
    }

    void publish(const Run& run, std::string_view stage, bool action_completed = false)
    {
        std::string packet = "1\t";
        packet.append(run.attempt).append("\t").append(stage).append("\t")
            .append(run.diagnostic).append("\t").append(run.fixture_result).append("\n");
        if (stage == "captured" && run.character)
        {
            const auto& character = *run.character;
            if (field_text(character.name) && field_text(character.model) && field_text(character.profile))
                packet.append("character\t").append(character.name).append("\t")
                    .append(character.model).append("\t").append(character.profile).append("\n");
        }
        if (packet.size() > packet_limit) return;
        std::lock_guard lock(publication_mutex);
        if (action_completed || packet != published_packet || published_attempt != run.attempt)
        {
            published_attempt = run.attempt;
            published_packet.swap(packet);
            ++revision;
        }
        fixture_enabled_for_attempt = stage == "creating";
        if (!fixture_enabled_for_attempt) fixture_request.reset();
    }

    bool release(Run& run, const std::optional<title::Input>& input)
    {
        if (!run.owns_scope) return true;
        if (!input) return false;
        const auto result = save::release_at_title(input->world, input->controller, run.scope);
        if (!result.accepted)
        {
            run.diagnostic = result.message;
            // The scope may already have been released before the stock
            // menu refresh failed. Retry only while this run still owns it.
            if (!save::selected_id().empty()) return false;
        }
        run.owns_scope = false;
        return true;
    }
}

void title_guest::begin(const title::Input& input, std::string_view scope, std::string_view attempt)
{
    if (!silverfish::native_title_forms::enabled() || current || !token(scope) || !token(attempt) || scope == attempt)
        return;

    current.emplace(Run{std::string{scope}, std::string{attempt}});
    auto& run = *current;
    if (!save::active() && !creator::active())
    {
        const auto selected = save::select_at_title(input.world, run.scope);
        if (selected.accepted)
        {
            run.owns_scope = true;
            const auto started = creator::begin_guest(input, run.scope, run.attempt,
                silverfish::native_stock_guest_editor::configure, [](U::UObject* editor, U::UObject* save) {
                    return silverfish::native_stock_guest_profile::capture(editor, save);
                });
            // Stock can schedule its own travel even if allocating a working
            // save fails. Retain the scope and wait for its safe return.
            run.editor_active = creator::active();
            if (started.accepted || run.editor_active)
            {
                if (!started.accepted) run.diagnostic = started.message;
                publish(run, "opening");
                return;
            }
            run.diagnostic = started.message;
        }
        else run.diagnostic = selected.message;
    }
    else run.diagnostic = "The guest creator needs an idle stock title";

    run.terminal = "failed";
    if (!release(run, input))
    {
        publish(run, "returning");
        return;
    }
    publish(run, run.terminal);
    current.reset();
}

void title_guest::tick(U::UEngine* engine)
{
    if (!current) return;
    auto& run = *current;
    const auto now = Clock::now();
    if (now < run.next_tick) return;
    run.next_tick = now + sample_period;

    const auto input = startup::command_context(engine);
    auto* world = input ? input->world : startup::command_world(engine);
    bool action_completed{};
    if (run.editor_active)
    {
        auto observed = creator::observe(world, input);
        if (!observed || observed->mode != save::CreatorMode::guest || observed->scope != run.scope ||
            observed->attempt != run.attempt)
        {
            run.diagnostic = "The stock guest creator is waiting for its save scope";
            publish(run, "opening");
            return;
        }
        using Stage = creator::Stage;
        const auto stage = observed->stage;
        const bool editor_ready = stage == Stage::creating && creator::qualified_guest_editor(world, run.scope);
        if (editor_ready)
        {
            std::optional<FixtureRequest> command;
            {
                std::lock_guard lock(publication_mutex);
                command = std::exchange(fixture_request, {});
            }
            if (command)
            {
                const auto result = silverfish::native_stock_creator_fixture::run_guest(
                    world, run.scope, command->action, command->value);
                run.fixture_result = result.message;
                action_completed = true;
            }
        }

        run.diagnostic = observed->diagnostic;
        if (stage == Stage::captured || stage == Stage::cancelled || stage == Stage::failed)
        {
            if (!input)
            {
                publish(run, "returning", action_completed);
                return;
            }
            const auto terminal = stage == Stage::captured ? "captured" :
                stage == Stage::cancelled ? "cancelled" : "failed";
            const auto character = observed->guest ? std::optional{*observed->guest} : std::nullopt;
            const auto finished = creator::finish(*input, run.scope);
            if (!finished.accepted)
            {
                run.diagnostic = finished.message;
                publish(run, "returning", action_completed);
                return;
            }
            run.editor_active = false;
            run.terminal = terminal;
            run.character = character;
            if (stage == Stage::captured && (!run.character || run.character->name.empty() ||
                !field_text(run.character->name) || run.character->model.empty() ||
                !field_text(run.character->model) || run.character->profile.empty() ||
                !field_text(run.character->profile)))
            {
                run.terminal = "failed";
                run.character.reset();
                run.diagnostic = "The stock editor did not produce a complete character";
            }
        }
        else
        {
            const auto label = editor_ready ? "creating" :
                stage == Stage::returning ? "returning" : "opening";
            publish(run, label, action_completed);
            return;
        }
    }

    if (!release(run, input))
    {
        publish(run, "returning", action_completed);
        return;
    }
    publish(run, run.terminal, action_completed);
    current.reset();
}

void title_guest::retire()
{
    current.reset();
    std::lock_guard lock(publication_mutex);
    published_attempt.clear();
    published_packet.clear();
    fixture_enabled_for_attempt = false;
    fixture_request.reset();
}

extern "C" __declspec(dllexport) std::uint32_t SilverfishTitleGuestCreatorStatusV1(
    const char* attempt, std::uint32_t length, char* buffer, std::uint32_t capacity, std::uint64_t* sequence)
{
    if (!attempt || length != 32 || !buffer || !sequence) return 0;
    std::lock_guard lock(publication_mutex);
    if (published_attempt != std::string_view{attempt, length} || published_packet.size() > capacity) return 0;
    std::memcpy(buffer, published_packet.data(), published_packet.size());
    *sequence = revision;
    return static_cast<std::uint32_t>(published_packet.size());
}

extern "C" __declspec(dllexport) int SilverfishTitleGuestCreatorFixtureV1(
    const char* attempt, std::uint32_t length, const char* action, std::uint32_t action_length,
    const char* value, std::uint32_t value_length)
{
    if (!flag(L"SILVERFISH_COOP_HEADLESS") || !flag(L"SILVERFISH_COOP_TITLE_FIXTURES") ||
        !attempt || length != 32 || !action || !action_length || action_length > 24 ||
        !value || value_length > 256) return 0;
    std::lock_guard lock(publication_mutex);
    if (!fixture_enabled_for_attempt || fixture_request || published_attempt != std::string_view{attempt, length})
        return 0;
    fixture_request.emplace(FixtureRequest{std::string{action, action_length}, std::string{value, value_length}});
    return 1;
}
