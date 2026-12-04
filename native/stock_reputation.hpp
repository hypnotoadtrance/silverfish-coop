#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::stock_reputation
{
    inline constexpr std::size_t max_flags = 64;
    inline constexpr std::size_t max_bonuses = 64;
    inline constexpr std::size_t max_name_bytes = 256;

    struct Flag
    {
        std::string name;
        std::int32_t points;
        bool operator==(const Flag&) const = default;
    };

    using Snapshot = std::vector<Flag>;
    struct Bonus
    {
        std::uint8_t faction;
        std::int32_t points;
        bool operator==(const Bonus&) const = default;
    };
    using Bonuses = std::vector<Bonus>;

    enum class Outcome { refused, unchanged, applied, unverified };
    struct ApplyResult
    {
        Outcome outcome;
        std::string_view reason;
    };

    bool valid_flag_name(std::string_view name);

    // The caller owns the current host or guest scope. A present empty snapshot is authoritative.
    std::optional<Snapshot> read_flags(RC::Unreal::UObject* save);
    ApplyResult apply_flags(RC::Unreal::UObject* save, std::span<const Flag> complete);

    std::optional<Bonuses> read_bonuses(RC::Unreal::UWorld* world, RC::Unreal::UObject* canonical_save);
    bool refresh_disguise(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* personal_save,
                          RC::Unreal::UObject* canonical_save);
    ApplyResult apply_guest(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
                            std::string_view session, std::string_view visit, std::string_view map, std::string_view scope,
                            std::span<const Flag> flags, std::span<const Bonus> bonuses);
    void install_hooks();
    void uninstall_hooks();
    void clear_guest();
}
