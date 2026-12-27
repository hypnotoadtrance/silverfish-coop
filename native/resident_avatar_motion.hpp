#pragma once

#include "resident_avatar_appearance.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace RC::Unreal { class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::resident_avatar_motion
{
    inline constexpr std::string_view binoculars = "/Game/Classes/Equipment/Eqp_Binoculars.Eqp_Binoculars_C";

    enum Flag : std::uint8_t
    {
        moving = 1, sprinting = 2, aiming = 4, crouched = 8,
        downed = 64,
        // Three bits encode mutually exclusive movement modes. The existing
        // walking and airborne values keep their original wire representation.
        falling = 16, grounded = 32, swimming = 128, climbing = 144, interacting = 160,
        mode_mask = 176,
    };
    inline constexpr std::uint8_t flag_mask = moving | sprinting | aiming | crouched | mode_mask | downed;

    struct Aim
    {
        std::int16_t pitch{}, yaw{}; // Signed centidegrees, normalized to [-18000, 18000].
        bool operator==(const Aim&) const = default;
    };

    struct Sample
    {
        std::uint8_t flags{};
        std::optional<Aim> aim;
        std::int16_t lean{}; // Stock LeanPivotArrow roll in centidegrees.
        bool operator==(const Sample&) const = default;
    };

    struct Peer
    {
        std::int32_t player_id{};
        resident_avatar_appearance::Held held{};
        std::optional<Sample> sample;
        bool offhand_light{};
        int health{-1};
        bool incapacitated{};
        std::string_view equipment;
        bool eating{};
    };

    // The current qualified ordinary host or guest census supplies the local
    // possessed pawn. There are no actor searches or disk operations here.
    std::optional<Sample> observe_local(const session_observation::Snapshot& seat);
    bool valid(const Sample& sample);

    std::optional<std::array<double, 3>> sight_line(RC::Unreal::UWorld* world, std::string_view visit,
        std::int32_t player);
    bool stowed(RC::Unreal::UWorld* world, std::string_view visit, std::int32_t player);
    enum class Action { reload, toss, use };
    void signal(RC::Unreal::UWorld* world, std::string_view visit, std::int32_t player,
        Action action, double seconds);

    bool play_melee(RC::Unreal::UWorld* world, std::string_view visit, std::int32_t player,
        std::string_view kind, double duration, double fraction);

    // Use the already admitted avatar projections. An absent or stale motion
    // report can fall back to the owned display pawn's replicated stock state.
    void sync(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit, std::span<const Peer> peers);
    void clear();
}
