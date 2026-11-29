// Compiled with inventory_wipe.cpp to reuse the stock row and partition schema.
#include "resident_wipe_inventory.hpp"

#include "content_paths.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <exception>
#include <format>
#include <utility>

#include <Unreal/World.hpp>

namespace silverfish::native_resident_wipe_inventory
{
    namespace
    {
        namespace engine = weather_reflection;
        namespace party = native_resident_party_view;
        constexpr std::string_view black_stone = "/Game/Classes/Items/Artifacts/Art_BlackStone.Art_BlackStone_C";
        constexpr std::array<std::string_view, 4> sources{"backpack", "equipment", "armor", "helmet"};

        struct Owner
        {
            Unreal::FWeakObjectPtr world, driver, server, pawn, controller, save, canonical;
            std::string scope, visit, map;
            party::Seat seat;

            explicit Owner(const party::Target& target)
                : world(target.world), driver(target.driver), server(target.server_connection), pawn(target.pawn),
                  controller(target.controller), save(target.save), canonical(target.canonical_save), scope(target.scope),
                  visit(target.visit), map(target.map), seat(target.seat) {}

            bool matches(const party::Target& target) const
            {
                return world.Get() == target.world && driver.Get() == target.driver && server.Get() == target.server_connection &&
                    pawn.Get() == target.pawn && controller.Get() == target.controller && save.Get() == target.save &&
                    canonical.Get() == target.canonical_save && scope == target.scope && visit == target.visit &&
                    map == target.map && seat == target.seat;
            }
        };

        struct Unroot
        {
            void operator()(Unreal::UObject* object) const
            {
                if (live(object) && object->IsRootSet()) object->ClearRootSet();
            }
        };
        using StockFrame = std::unique_ptr<Unreal::UObject, Unroot>;

        StockFrame make_frame()
        {
            auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
            auto* type = find<Unreal::UClass>(save_path);
            auto* base = find<Unreal::UClass>(STR("/Script/Engine.SaveGame"));
            engine::Call create{statics, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
            auto* input = create.param<Unreal::FClassProperty>(STR("SaveGameClass"), 0, sizeof(void*));
            if (!type || !base || !type->IsChildOf(base) || !input || input->GetMetaClass().Get() != base ||
                !create.object(STR("ReturnValue"), sizeof(void*), STR("/Script/Engine.SaveGame"), true)) return {};
            create.copy_at(0, type);
            create.invoke(statics);
            auto* frame = create.output(sizeof(void*));
            if (!live(frame) || frame->GetClassPrivate() != type || frame->IsRootSet()) return {};
            auto* outer = frame->GetOuterPrivate();
            if (!live(outer) || outer->GetPathName() != STR("/Engine/Transient")) return {};
            frame->SetRootSet();
            return StockFrame{frame};
        }

        std::array<Unreal::FProperty*, 4> properties(const Inventory& inventory)
        {
            return {inventory.backpack, inventory.equipment, inventory.armor, inventory.helmet};
        }

        bool bounded(const Inventory& inventory, const Unreal::UObject* save)
        {
            return std::ranges::all_of(std::array{inventory.backpack, inventory.equipment}, [&](auto* property) {
                const auto count = Unreal::FScriptArrayHelper{property, property->ContainerPtrToValuePtr<void>(save)}.Num();
                return count >= 0 && count <= max_array_rows;
            });
        }

        void copy_inventory(const Inventory& inventory, const Unreal::UObject* from, Unreal::UObject* to)
        {
            for (auto* property : properties(inventory))
                property->CopyCompleteValue(property->ContainerPtrToValuePtr<void>(to),
                                            property->ContainerPtrToValuePtr<void>(from));
        }

        bool matches_inventory(const Inventory& inventory, const Unreal::UObject* left, const Unreal::UObject* right)
        {
            return std::ranges::all_of(properties(inventory), [&](auto* property) {
                return matches_store(inventory, property, property->ContainerPtrToValuePtr<void>(left),
                                     property->ContainerPtrToValuePtr<void>(right));
            });
        }

        bool read_items(const Inventory& inventory, const Unreal::UObject* stock, std::vector<Item>& items)
        {
            auto* ammo = field<Unreal::FIntProperty>(inventory.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
            if (!ammo) return false;
            std::set<Guid> seen;
            const auto add_row = [&](const void* item, std::string_view source, int index) {
                Guid identity;
                if (!read_recovery_guid(inventory, item, identity)) return false;
                if (identity == Guid{}) return true;
                auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(item));
                auto* defaults = type->GetClassDefaultObject().Get();
                if (!defaults || defaults->IsUnreachable() || defaults->GetClassPrivate() != type ||
                    !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject)) return false;
                auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
                auto* important = field<Unreal::FBoolProperty>(defaults, STR("Important"));
                auto* cannot_keep = field<Unreal::FBoolProperty>(defaults, STR("CanNotKeep_AfterDeath"));
                auto path = RC::to_utf8_string(type->GetPathName());
                if (!stacks || !important || !cannot_keep || !content_paths::item_class(std::string_view{path}, 512) ||
                    !seen.insert(identity).second) return false;
                const auto stackable = stacks->GetPropertyValueInContainer(defaults);
                const auto quantity = stackable ? ammo->GetPropertyValueInContainer(item) : 1;
                if (quantity < 1) return false;
                items.push_back({std::format("{:08X}{:08X}{:08X}{:08X}", identity[0], identity[1], identity[2], identity[3]),
                    std::move(path), std::string{source}, index, quantity, stackable,
                    important->GetPropertyValueInContainer(defaults), cannot_keep->GetPropertyValueInContainer(defaults)});
                return true;
            };

            const auto stores = properties(inventory);
            for (std::size_t source = 0; source < stores.size(); ++source)
            {
                auto* property = stores[source];
                const auto* data = property->ContainerPtrToValuePtr<void>(stock);
                if (auto* array = Unreal::CastField<Unreal::FArrayProperty>(property))
                {
                    Unreal::FScriptArrayHelper rows(array, data);
                    for (int index = 0; index < rows.Num(); ++index)
                        if (!add_row(rows.GetRawPtr(index), sources[source], index)) return false;
                }
                else if (!add_row(data, sources[source], 0)) return false;
            }
            return true;
        }
    }

    struct Frozen
    {
        Owner owner;
        StockFrame frame;
        std::vector<Item> items;
    };

    struct Plan
    {
        std::shared_ptr<const Frozen> before;
        StockFrame after, bag;
        bool preserves_inventory() const { return !after; }
    };

    std::string_view selection_policy(const Item& item)
    {
        if (item.source != "backpack") return "selectable";
        if (item.class_path == black_stone) return "locked";
        return item.cannot_keep ? "excluded" : "selectable";
    }

    Capture capture(const party::Target& target)
    {
        if (!party::downed(target)) return {.reason = "native_resident_wipe_owner_unavailable"};
        auto frame = make_frame();
        Inventory inventory;
        if (!frame || !party::downed(target) || !inventory.bind(target.save) || !bounded(inventory, target.save))
            return {.reason = "native_resident_wipe_capture_schema"};
        copy_inventory(inventory, target.save, frame.get());
        std::vector<Item> items;
        if (!matches_inventory(inventory, target.save, frame.get()) || !read_items(inventory, frame.get(), items) ||
            !party::downed(target)) return {.reason = "native_resident_wipe_capture_unverified"};
        auto frozen = std::make_shared<Frozen>(Frozen{Owner{target}, std::move(frame), items});
        return {std::move(frozen), std::move(items), {}};
    }

    Prepared prepare(const party::Target& target, const std::shared_ptr<const Frozen>& frozen, const Rules& rules,
                     std::span<const std::string_view> selected)
    {
        if (!Unreal::IsInGameThreadRaw() || !frozen || !frozen->owner.matches(target) || !party::downed(target))
            return {.reason = "native_resident_wipe_frozen_owner_unavailable"};
        const auto keep_slots = rules.keep_slots.value_or(0);
        if (keep_slots < 0 || keep_slots > 10 || selected.size() > static_cast<std::size_t>(keep_slots))
            return {.reason = "native_resident_wipe_invalid_selection_limit"};

        Prepared result;
        if (!rules.keep_slots)
        {
            for (const auto& item : frozen->items) result.kept.push_back(item.guid);
            result.plan = std::make_shared<Plan>(Plan{frozen, {}});
            return result;
        }

        const auto locked = std::ranges::count_if(frozen->items, [](const Item& item) { return selection_policy(item) == "locked"; });
        if (locked > 1 || selected.size() > static_cast<std::size_t>(std::max(0, keep_slots - static_cast<int>(locked))))
            return {.reason = "native_resident_wipe_locked_selection_limit"};
        std::set<Guid> choices;
        for (const auto id : selected)
        {
            const auto guid = parse_guid(id);
            if (guid == Guid{} || !choices.insert(guid).second) return {.reason = "native_resident_wipe_invalid_selection"};
        }

        auto* before = frozen->frame.get();
        Inventory inventory;
        if (!live(before) || !inventory.bind(before)) return {.reason = "native_resident_wipe_plan_schema"};
        Partition partition{inventory};
        for (const auto& item : frozen->items)
        {
            const auto guid = parse_guid(item.guid);
            const auto policy = selection_policy(item);
            const bool chosen = choices.erase(guid) != 0;
            if (chosen && policy != "selectable") return {.reason = "native_resident_wipe_item_cannot_be_kept"};
            const bool retained = chosen || policy == "locked";
            const bool dropped = !retained && policy != "excluded" && (rules.drop_bone_pile || item.important);
            const auto disposition = retained ? Disposition::Keep : dropped ? Disposition::Drop : Disposition::Discard;
            partition.choices.emplace(guid, Choice{disposition});
            (retained ? result.kept : dropped ? result.dropped : result.discarded).push_back(item.guid);
        }
        if (!choices.empty()) return {.reason = "native_resident_wipe_item_unavailable"};

        auto after = make_frame();
        const auto blank = new_value(inventory.row);
        if (!after || !blank || !inventory.blank(blank.get()) || !party::downed(target))
            return {.reason = "native_resident_wipe_plan_snapshot_unavailable"};
        copy_inventory(inventory, before, after.get());
        auto backpack = store(inventory.backpack, before, after.get());
        auto equipment = store(inventory.equipment, before, after.get());
        auto armor = store(inventory.armor, before, after.get());
        auto helmet = store(inventory.helmet, before, after.get());
        if (!project_array(backpack, inventory, partition, blank.get(), true) ||
            !project_array(equipment, inventory, partition, blank.get(), false) ||
            !project_scalar(armor, inventory, partition, blank.get()) || !project_scalar(helmet, inventory, partition, blank.get()) ||
            !partition.complete()) return {.reason = "native_resident_wipe_plan_unverified"};
        for (auto* entry : {&backpack, &equipment, &armor, &helmet})
        {
            entry->property->CopyCompleteValue(entry->destination, entry->projected.get());
            if (!matches_store(inventory, entry->property, entry->projected.get(), entry->destination))
                return {.reason = "native_resident_wipe_plan_unverified"};
        }
        StockFrame bag;
        if (!partition.bag_rows.empty())
        {
            bag = make_frame();
            if (!bag || !blank_bag(inventory, bag.get()) || partition.bag_rows.size() != result.dropped.size())
                return {.reason = "native_resident_wipe_bag_snapshot_unavailable"};
            Unreal::FScriptArrayHelper rows(inventory.backpack,
                inventory.backpack->ContainerPtrToValuePtr<void>(bag.get()));
            for (const auto* row : partition.bag_rows)
                inventory.row->CopyCompleteValue(rows.GetRawPtr(rows.AddValue()), row);
            if (!verify_rows(inventory, rows, partition.bag_rows) || !bag_gear_empty(inventory, bag.get()))
                return {.reason = "native_resident_wipe_bag_snapshot_unverified"};
        }
        result.plan = std::make_shared<Plan>(Plan{frozen, std::move(after), std::move(bag)});
        return result;
    }

    Unreal::UObject* prepared_bag(const std::shared_ptr<const Plan>& plan)
    {
        return Unreal::IsInGameThreadRaw() && plan && live(plan->bag.get()) ? plan->bag.get() : nullptr;
    }

    Commit commit(std::span<const OwnerCommit> owners)
    {
        if (!Unreal::IsInGameThreadRaw() || owners.empty() || owners.size() > session_observation::host_roster_limit + 1)
            return {false, "native_resident_wipe_commit_scope_unavailable"};
        const auto& first = owners.front();
        const auto& anchor = first.target;
        if (!first.plan || !party::downed(anchor)) return {false, "native_resident_wipe_commit_schema"};
        const bool preserve = first.plan->preserves_inventory();
        Inventory inventory;
        if (!preserve && !inventory.bind(anchor.save)) return {false, "native_resident_wipe_commit_schema"};
        std::set<Unreal::UObject*> saves, pawns;
        std::set<const void*> live_arrays;
        std::vector<const OwnerCommit*> pending;
        pending.reserve(owners.size());
        for (const auto& owner : owners)
        {
            const auto& target = owner.target;
            if (!owner.plan || !owner.plan->before->owner.matches(target) || target.world != anchor.world ||
                target.driver != anchor.driver || target.server_connection != anchor.server_connection || target.scope != anchor.scope ||
                target.visit != anchor.visit || target.map != anchor.map || target.canonical_save != anchor.canonical_save ||
                (target.seat == party::Seat::guest && owners.size() != 1) || !party::downed(target) ||
                !saves.insert(target.save).second || !pawns.insert(target.pawn).second)
                return {false, "native_resident_wipe_commit_owner_unavailable"};
            if (owner.plan->preserves_inventory() != preserve)
                return {false, "native_resident_wipe_commit_mode_changed"};
            if (owner.admitted_bag_escrow != owner.plan->bag.get() ||
                (owner.admitted_bag_escrow && (preserve || !live(owner.admitted_bag_escrow))))
                return {false, "native_resident_wipe_bag_escrow_unavailable"};

            // Preserve carries the live inventory through recovery, including stock changes since capture.
            if (preserve) continue;

            auto* before = owner.plan->before->frame.get();
            auto* after = owner.plan->after.get();
            if (!bounded(inventory, target.save) || !live(before) || !live(after) ||
                !std::ranges::all_of(properties(inventory), [&](auto* property) {
                    const auto* current = property->ContainerPtrToValuePtr<void>(target.save);
                    return independent_store(property, current, property->ContainerPtrToValuePtr<void>(before)) &&
                        independent_store(property, current, property->ContainerPtrToValuePtr<void>(after));
                })) return {false, "native_resident_wipe_commit_inventory_unavailable"};
            for (auto* array : {inventory.backpack, inventory.equipment})
            {
                Unreal::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(target.save));
                if (rows.Num() && !live_arrays.insert(rows.GetRawPtr(0)).second)
                    return {false, "native_resident_wipe_commit_inventory_alias"};
            }
            if (matches_inventory(inventory, after, target.save)) continue;
            if (!matches_inventory(inventory, before, target.save)) return {false, "native_resident_wipe_live_inventory_changed"};
            pending.push_back(&owner);
        }

        if (preserve) return {true, {}};

        std::size_t attempted = 0;
        try
        {
            for (const auto* owner : pending)
            {
                ++attempted;
                copy_inventory(inventory, owner->plan->after.get(), owner->target.save);
            }
            if (std::ranges::all_of(owners, [&](const auto& owner) {
                    return party::downed(owner.target) && matches_inventory(inventory, owner.plan->after.get(), owner.target.save);
                })) return {true, {}};
        }
        catch (const std::exception&) {}

        bool restored = true;
        while (attempted)
        {
            const auto& owner = *pending[--attempted];
            const auto* before = owner.plan->before->frame.get();
            try
            {
                if (!party::downed(owner.target)) { restored = false; continue; }
                copy_inventory(inventory, before, owner.target.save);
                restored &= matches_inventory(inventory, before, owner.target.save);
            }
            catch (const std::exception&) { restored = false; }
        }
        return {false, restored ? "native_resident_wipe_commit_rolled_back" : "mutation_unverified_native_resident_wipe_rollback"};
    }
}
