#pragma once

#include "resident_avatar_appearance.hpp"

#include <Unreal/FWeakObjectPtr.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace RC::Unreal { class AActor; class UObject; class UWorld; }
namespace silverfish::session_observation { struct Snapshot; }

namespace silverfish::resident_avatar_view
{
    // The worker supplies the complete admitted appearance frame for the live
    // visit. Each descriptor is matched to exactly one possessed remote pawn.
    void sync(const session_observation::Snapshot& snapshot, std::string_view session, std::string_view visit,
        std::span<const resident_avatar_appearance::Descriptor> peers);
    void clear();
    void retire_component(RC::Unreal::UObject* component, RC::Unreal::AActor* pawn);
    bool keep_animation_updates_on_game_thread(RC::Unreal::UObject* component, RC::Unreal::AActor* pawn);

    struct ComponentMount
    {
        ComponentMount(RC::Unreal::AActor* pawn, RC::Unreal::UObject* parent);
        bool parent_current() const;
        bool current() const;
        bool attached_current() const;
        void retire() const;

        RC::Unreal::FWeakObjectPtr component;

    private:
        RC::Unreal::FWeakObjectPtr pawn_, parent_, movement_, world_, parent_link_;
        bool had_parent_link_{};
    };

    struct Components
    {
        RC::Unreal::AActor* pawn{};
        RC::Unreal::UObject* body{};
        RC::Unreal::UObject* head{};
        bool owns_body{};
        RC::Unreal::UObject* eye_material{};
        RC::Unreal::UObject* helmet{};
        RC::Unreal::UObject* head_pivot{};
    };

    // These components are borrowed for the synchronous game-thread caller.
    std::optional<Components> components(RC::Unreal::UWorld* world, std::int32_t player_id);
    RC::Unreal::UObject* portrait_plumage(RC::Unreal::UWorld* world, std::int32_t player_id);
    struct HeadBounds
    {
        std::array<double, 3> center;
        float radius;
    };
    std::optional<HeadBounds> head_bounds(RC::Unreal::UObject* head);
    bool set_eye_look(const Components& rig);
}
