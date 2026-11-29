#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UWorld; class UObject; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_quest_journal
{
    inline constexpr std::size_t row_limit = 128;

    struct Projection
    {
        std::string_view status;
        std::size_t count{};
    };

    // The caller supplies the authenticated local snapshot on Unreal's game thread.
    std::string canonical_rows(const session_observation::Snapshot& host);
    bool inactive_or_at_step(RC::Unreal::UObject* canonical, std::string_view quest, int step);

    // Each row is id|current step|final step, taken from the current host visit.
    Projection project(RC::Unreal::UWorld* world, std::string_view visit, std::string_view map,
        std::span<const std::string_view> rows);
    std::string guest_rows(RC::Unreal::UWorld* world);
    void clear(RC::Unreal::UWorld* world = nullptr);
}
