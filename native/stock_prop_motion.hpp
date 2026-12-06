#pragma once

#include <array>
#include <optional>
#include <string_view>

namespace RC::Unreal { class AActor; class FName; class UFunction; class UObject; class UWorld; struct FWeakObjectPtr; }

namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::native_stock_prop_motion
{
    using Point = std::array<double, 3>;

    enum class RuntimeEffectPhase { active, stopping, spent, landed, flare_fading, flare_landed_fading };

    enum class RestingReplicaResult
    {
        ineligible,
        no_sleeping_pose,
        body_unavailable,
        rebase_unavailable,
        sleep_unavailable,
        velocity_unavailable,
        movement_failed,
        already_settled,
        pose_corrected,
        sleep_requested,
    };

    struct CorpseAnchor
    {
        int bone{-1};
        Point position{};
    };

    // Stock NPC body, exact grabbed bone, and replicated ragdoll presentation.
    RC::Unreal::UObject* corpse_mesh(RC::Unreal::UObject* actor, RC::Unreal::UWorld* world);
    std::optional<Point> corpse_bone_location(RC::Unreal::UObject* mesh, const RC::Unreal::FName& bone);
    std::optional<CorpseAnchor> corpse_anchor(RC::Unreal::UObject* mesh, int preferred, int& scan);
    bool present_corpse_anchor(RC::Unreal::UObject* actor, RC::Unreal::UWorld* world, RC::Unreal::UObject* viewer,
        const CorpseAnchor& anchor);

    // Use the admitted ordinary listen-host snapshot on the game thread.
    void observe_stock_loot_birth(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor);
    bool eligible_loot_body(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor);
    bool can_publish_adopted_loot(RC::Unreal::UWorld* world, std::string_view scope);
    bool publish_adopted_loot(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, std::string_view scope);
    unsigned publish_runtime_prop(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, std::string_view scope);
    unsigned guest_runtime_reference(RC::Unreal::UWorld* world, RC::Unreal::UObject* connection,
        RC::Unreal::UObject* actor);
    bool publish_runtime_effect_phase(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, RuntimeEffectPhase phase);
    std::optional<RuntimeEffectPhase> guest_runtime_effect_phase(RC::Unreal::UWorld* world, RC::Unreal::UObject* connection,
        RC::Unreal::UObject* actor, RC::Unreal::FWeakObjectPtr& marker);
    RC::Unreal::AActor* resolve_guest_runtime_reference(RC::Unreal::UWorld* world,
        RC::Unreal::UObject* connection, unsigned reference);
    RC::Unreal::AActor* resolve_runtime_reference(RC::Unreal::UWorld* world, std::string_view scope, unsigned reference);
    RC::Unreal::UObject* runtime_body(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, bool authority);
    RC::Unreal::UObject* projectile_body(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, bool authority);
    RC::Unreal::UObject* authored_item_body(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, bool authority);
    // Stock inventory bodies use their own marker range. Weapon, projectile and
    // anomaly lookups continue to resolve regular runtime props only.
    unsigned publish_stock_drop_body(RC::Unreal::UWorld*, RC::Unreal::AActor*, std::string_view scope);
    bool registered_stock_drop_body(RC::Unreal::UWorld*, RC::Unreal::UObject*);
    RC::Unreal::UObject* carry_item_body(RC::Unreal::UWorld*, RC::Unreal::UObject*, bool authority);
    unsigned guest_stock_drop_reference(RC::Unreal::UWorld*, RC::Unreal::UObject* connection, RC::Unreal::UObject* actor);
    RC::Unreal::AActor* resolve_stock_drop_body(RC::Unreal::UWorld*, std::string_view scope, unsigned reference);
    RC::Unreal::AActor* resolve_guest_stock_drop_body(RC::Unreal::UWorld*, RC::Unreal::UObject* connection, unsigned reference);
    bool ordinary_host_holds_item(RC::Unreal::UWorld* world, RC::Unreal::UObject* actor, RC::Unreal::UObject* save);
    RestingReplicaResult settle_placed_replica(RC::Unreal::UWorld* world, RC::Unreal::UObject* viewer,
                                               RC::Unreal::UObject* actor, bool clear_motion = false);
    void apply_prop_impulse(RC::Unreal::UObject* actor, RC::Unreal::UObject* body, const Point& position, const Point& force);
    void predict_guest_prop_impact(RC::Unreal::UObject* viewer, RC::Unreal::UObject* actor, RC::Unreal::UObject* root,
                                   const Point& position, const Point& force);
    bool guest_impacts_pending();
    bool defer_guest_impact_sleep(RC::Unreal::UObject* actor, RC::Unreal::UFunction* notify);
    void observe_ordinary_guest(const session_observation::Snapshot& snapshot, std::string_view visit);
    void note_guest_host_grip_marker(RC::Unreal::UObject* marker);
    void note_guest_prop_movement(RC::Unreal::UWorld* world, RC::Unreal::UObject* viewer, RC::Unreal::UObject* actor);
    bool guest_rests_pending();
    void settle_guest_after_physics(RC::Unreal::UWorld* world);
    void clear_ordinary_guest();
    void observe_ordinary_host(const session_observation::Snapshot& snapshot, std::string_view scope);
    void clear_ordinary_host();
}
