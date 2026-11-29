#pragma once

#include "resident_lighter.hpp"
#include "resident_flashlight.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace silverfish::session_observation { enum class Seat; struct Snapshot; }
namespace silverfish::native_host_resume { struct OrdinaryObservation; }
namespace silverfish::native_guest_join { struct OrdinaryVisit; }

namespace silverfish::resident_avatar_appearance
{
    // Asset identity defines the stock phenotype. The slots retain each modular
    // piece independently of armor, with an empty path for an absent piece.
    enum class Part : std::size_t { face, plumage, nude_body, static_tail, skeletal_tail, scale_pattern, count };
    enum class Tint : std::size_t { skin, plumage, eyes, count };
    enum class Tail { none, static_mesh, skeletal_mesh };
    enum class Held { none, utility, handgun, long_gun, optic };
    using Color = std::array<float, 4>;

    struct Appearance
    {
        std::array<std::string, static_cast<std::size_t>(Part::count)> parts;
        std::array<std::optional<Color>, static_cast<std::size_t>(Tint::count)> tints;
        std::optional<std::int32_t> eye_style;
        Tail tail{};
        std::string armor, helmet, held_class;
        Held held_kind{};
        resident_lighter::Mode lighter{};
        resident_flashlight::State flashlight{};
    };

    struct Descriptor
    {
        std::string session, visit, save_scope, map, pawn;
        std::int32_t player_id{};
        std::uint64_t revision{};
        Appearance look;
    };

    // The returned engine-independent descriptor is borrowed until this seat
    // is next sampled or retired. Call only on the game thread with the
    // current, qualified native observation. Each seat keeps its own revision.
    const Descriptor* capture_host(const native_host_resume::OrdinaryObservation& host, std::string_view visit);
    const Descriptor* capture_guest(const session_observation::Snapshot& guest,
        const native_guest_join::OrdinaryVisit& visit);
    void clear(session_observation::Seat seat);
}
