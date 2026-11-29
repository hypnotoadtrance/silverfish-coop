#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace RC::Unreal { class AActor; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_footsteps
{
    struct Cue
    {
        std::uint32_t sequence{};
        std::string_view surface;
        std::uint16_t volume{}, pitch{};
    };

    enum class Playback { unavailable, played, already, inaudible };

    // Game-thread only. The caller supplies the current admitted native visit.
    void install_hooks();
    void uninstall_hooks();
    bool available();
    bool observe(const session_observation::Snapshot& seat, std::string_view visit);
    std::optional<int> player_id(RC::Unreal::UWorld* world, RC::Unreal::AActor* pawn);
    std::vector<Cue> take(RC::Unreal::UWorld* world, RC::Unreal::AActor* listener, std::string_view visit);
    Playback play(const session_observation::Snapshot& seat, RC::Unreal::AActor* admitted_source,
        std::string_view visit, const Cue& cue);
    void clear();
}
