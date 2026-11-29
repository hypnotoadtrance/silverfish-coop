#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_guest_prop_carry
{
    struct FilterTarget
    {
        RC::Unreal::UObject *pawn{}, *actor{}, *root{};
    };

    void install_hooks(void (*retire_filter)() = nullptr);
    void uninstall_hooks();
    bool available();
    void observe_ordinary(const session_observation::Snapshot& snapshot);
    void clear_ordinary();

    // The bridge consumes a queued edge only after its reliable input mailbox accepts it.
    std::string peek_edge(RC::Unreal::UWorld* world);
    void consume_edge(RC::Unreal::UWorld* world);
    std::string rows(RC::Unreal::UWorld* world);
    std::string take_pose(RC::Unreal::UWorld* world);

    // These are qualified against the currently held actor and the original grab sequence.
    std::optional<FilterTarget> filter_target(RC::Unreal::UWorld* world, std::uint64_t grab, std::string_view actor);
    bool refuse_ordinary(RC::Unreal::UWorld* world, std::uint64_t grab);
}
