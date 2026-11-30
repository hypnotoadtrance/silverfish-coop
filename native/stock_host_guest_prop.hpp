#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UWorld; }

namespace silverfish::native_stock_host_guest_prop
{
    using Vector = std::array<double, 3>;

    // The bridge authenticates the visit and obtains the exact current detached save.
    struct Scope
    {
        RC::Unreal::UWorld* world{};
        RC::Unreal::UObject* pawn{};
        RC::Unreal::UObject* detached{};
        RC::Unreal::UObject* canonical{};
        std::string_view session, visit, scope, character, lease;
        RC::Unreal::UObject* local_pawn{};
    };

    struct Grab
    {
        std::uint64_t sequence{};
        std::string_view actor, item_class;
        Vector location{};
        double pitch{}, yaw{};
        unsigned corpse{};
        std::string_view bone;
        unsigned runtime{};
    };

    struct BodyPose
    {
        Vector location{}, rotation{}, velocity{}, spin{};
    };

    struct Pose
    {
        std::uint64_t sequence{};
        Vector location{}, rotation{};
        std::optional<BodyPose> solved;
    };

    struct Release
    {
        std::uint64_t sequence{};
        bool throwing{};
        double pitch{}, yaw{};
        std::optional<BodyPose> solved;
    };

    struct Result
    {
        std::string_view status;
        std::string actor;
        std::uint64_t sequence{};
        int remaining_ms{};
        bool accepted{}, release_pose_applied{};
        unsigned corpse{};
        std::string bone;
        unsigned runtime{};
        std::string_view release_pose_failure;
    };

    // Game thread only. The wire worker owns reliable action deduplication.
    Result grab(const Scope& scope, const Grab& request);
    Result release(const Scope& scope, const Release& request);
    bool queue_pose(std::string_view lease, const Pose& pose);
    void tick(RC::Unreal::UWorld* current_world);
    std::string held_rows(RC::Unreal::UWorld* current_world);
    bool ordinary_guest_holds_item(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, RC::Unreal::UObject* canonical);
    void clear();
}
