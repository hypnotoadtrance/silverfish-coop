#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class UObject; }
namespace silverfish::session_observation { struct Pawn; struct Snapshot; }
namespace silverfish::native_host_guest_save { struct LiveGuest; }

namespace silverfish::native_guest_health
{
    struct ClientSeat
    {
        RC::Unreal::UObject *pawn{}, *controller{}, *world{}, *instance{};
    };

    // Borrow the live seat certified by the client damage guard.
    std::optional<ClientSeat> client_damage_seat(std::string_view session, std::string_view epoch, bool ordinary = false);

    struct OrdinaryDamage
    {
        bool dead{};
        std::int64_t deal{}, direct{}, die{}, faults{};
    };

    // Used only by the Lua-disabled resident guest status owner, after stock
    // connection and private save observation on the game thread.
    std::optional<OrdinaryDamage> observe_ordinary(const session_observation::Snapshot& snapshot,
        std::string_view* diagnostic = nullptr);
    void retire_ordinary();
    std::optional<OrdinaryDamage> arm_ordinary_damage(const ClientSeat& seat,
        RC::Unreal::UObject* driver, RC::Unreal::UObject* connection,
        std::string_view session, std::string_view epoch, std::string_view* diagnostic);
    void retire_ordinary_damage();

    void append_resident_vitals(std::string& frame, const session_observation::Pawn& pawn);
    void append_resident_host_vitals(std::string& frame, session_observation::Snapshot& snapshot,
        std::span<const native_host_guest_save::LiveGuest> guests);
    void retire_resident_host_vitals();

    void register_lua(RC::LuaMadeSimple::Lua& lua);

    struct Prepared
    {
        std::array<std::optional<double>, 9> values;
        std::size_t count{};
        std::uint64_t binding{};
    };

    std::optional<Prepared> prepare(std::span<const std::string_view> fields, bool ordinary = false);
    // True game readback fields, starting with a tab and ending with a newline.
    std::optional<std::string> apply(const Prepared& operation);
}
