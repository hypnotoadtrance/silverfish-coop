#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace RC::LuaMadeSimple
{
    class Lua;
}
namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_fresh_clock
{
    inline constexpr std::int64_t max_guest_milliseconds = (std::numeric_limits<std::int64_t>::max)() / 10'000;

    // Unspecified keeps the stock flag. Empty clears it. An integer sets it.
    using StaticSeed = std::optional<std::optional<std::int32_t>>;

    struct GuestWorldResult
    {
        std::string_view status;
        std::optional<double> previous_step;
    };

    struct WorldStart
    {
        std::int32_t seed{};
        std::int64_t milliseconds{};
        std::optional<std::int32_t> static_seed;
    };

    // Read a stock SaveGame already qualified by the session owner.
    std::optional<WorldStart> read_world_start(RC::Unreal::UObject* save);
    GuestWorldResult prepare_guest_world(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::UObject* save, std::string_view id, std::int32_t seed, std::int64_t milliseconds,
        StaticSeed static_seed);
    void register_lua(RC::LuaMadeSimple::Lua& lua);
}
