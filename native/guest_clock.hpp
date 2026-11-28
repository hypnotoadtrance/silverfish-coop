#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UWorld; }

namespace silverfish::native_guest_clock
{
    void install_hooks();
    void uninstall_hooks();
    void clear_scope();
    void retire_ordinary();
    void register_lua(RC::LuaMadeSimple::Lua& lua);

    struct PreparedRefresh
    {
        // These views are valid during the synchronous bridge dispatch only.
        std::string_view epoch, map, pawn, refusal;
        std::int64_t sequence{}, milliseconds{}, previous_sequence{};
        std::uint64_t generation{};
    };

    std::optional<PreparedRefresh> prepare_refresh(std::string_view epoch, std::string_view map,
        std::int64_t sequence, std::int64_t milliseconds);
    bool apply_refresh(const PreparedRefresh& refresh);

    struct Report
    {
        std::string_view epoch, map, pawn;
        std::int64_t sequence, milliseconds, original;
        int hits;
    };

    std::string_view apply_ordinary(RC::Unreal::UWorld* world, std::string_view epoch, std::string_view map,
        std::int64_t sequence, std::int64_t milliseconds);
    // Borrowed until the next scope change on the game thread.
    std::optional<Report> ordinary_report();

    struct FixtureProof
    {
        std::string_view refusal;
        std::string text;
        std::int64_t saved_ticks_before{}, saved_ticks_after{};
    };

    bool ordinary_fixture_enabled();
    FixtureProof run_ordinary_fixture(RC::Unreal::UWorld* world, std::string_view epoch, std::string_view map,
        std::int64_t sequence);
}
