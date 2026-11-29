#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_death
{
    struct ResidentHost
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject *driver{}, *controller{}, *pawn{}, *canonical{};
        std::string_view save_scope;
        bool intercept_fatal{}, friendly_fire{};
    };

    struct ResidentGuest
    {
        RC::Unreal::UObject *connection{}, *controller{}, *pawn{}, *detached{};
        std::string_view character;
    };

    struct ResidentHit
    {
        std::uint64_t visit{}, sequence{};
        std::string_view save_scope, pawn, character;
    };

    struct ResidentHurtTarget
    {
        RC::Unreal::UObject* save{};
        std::uint64_t visit{};
        std::string_view pawn;
    };

    std::optional<ResidentHurtTarget> resident_hurt_target(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn);

    // The game-thread caller supplies the current stock host and exact admitted detached guests.
    // Renew only while the native down, revive, and recovery routes are available.
    std::optional<std::uint64_t> observe_resident_host(const ResidentHost&, std::span<const ResidentGuest>);
    bool set_resident_friendly_fire(RC::Unreal::UWorld*, std::string_view save_scope, bool allowed);
    void retire_resident_host();

    // Hit names are borrowed until the next scope change. Mark delivery only after the FIFO accepts the row.
    std::optional<ResidentHit> pending_resident_hit(RC::Unreal::UWorld*);
    bool publish_resident_hit(RC::Unreal::UWorld*, std::uint64_t visit, std::uint64_t sequence);
    bool resident_hit_matches(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::uint64_t visit, std::uint64_t sequence);
    // Rebind a host ledger casualty to the current stock seat without publishing a new hit.
    std::optional<std::uint64_t> carry_resident_casualty(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* save, std::uint64_t visit, std::string_view character);
    bool restore_carried_resident_health(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::uint64_t visit, std::uint64_t sequence);
    // Admit a verified guest-local fatal outcome without replaying its stock presentation.
    bool resident_passive_fatal(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save, bool commit);

    // Call after verified standing projection on this save, with the original fatal sequence.
    bool rearm_resident(RC::Unreal::UWorld*, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
        std::uint64_t visit, std::uint64_t sequence);
}
