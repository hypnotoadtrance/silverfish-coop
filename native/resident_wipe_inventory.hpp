#pragma once

#include "resident_party_view.hpp"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace silverfish::native_resident_wipe_inventory
{
    struct Item
    {
        std::string guid, class_path, source;
        int index{}, quantity{};
        bool stackable{}, important{}, cannot_keep{};
        std::string backpack_key;
    };

    struct Frozen;
    struct Plan;

    struct Capture
    {
        std::shared_ptr<const Frozen> frozen;
        std::vector<Item> items;
        std::string_view reason;
    };

    struct Rules
    {
        std::optional<int> keep_slots;
        bool drop_bone_pile{}, lose_slot_per_death{};
    };

    struct Prepared
    {
        std::shared_ptr<const Plan> plan;
        std::vector<std::string> kept, dropped, discarded;
        std::string_view reason;
    };

    struct OwnerCommit
    {
        native_resident_party_view::Target target;
        std::shared_ptr<const Plan> plan;
        RC::Unreal::UObject* admitted_bag_escrow{};
    };

    struct Commit
    {
        bool applied{};
        std::string_view reason;
    };

    std::string_view selection_policy(const Item& item);

    // Keep all snapshot and plan ownership on the game thread. The images retain stock item references until released.
    Capture capture(const native_resident_party_view::Target& target);
    Prepared prepare(const native_resident_party_view::Target& target, const std::shared_ptr<const Frozen>& frozen,
                     const Rules& rules, std::span<const std::string_view> selected);
    // The authority takes over the exact typed bag reference when it creates its owner-scoped escrow.
    RC::Unreal::UObject* prepared_bag(const std::shared_ptr<const Plan>& plan);
    bool transfer_bag_reference(const std::shared_ptr<const Plan>& plan, RC::Unreal::UObject* instance);
    Commit commit(std::span<const OwnerCommit> owners);
}
