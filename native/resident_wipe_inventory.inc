// Compiled with inventory_wipe.cpp to reuse the stock row and partition schema.
#include "resident_wipe_inventory.hpp"

#include "content_paths.hpp"
#include "loot_escrow.hpp"
#include "save_scope.hpp"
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

        bool exact_save(Unreal::UObject* save, Unreal::UClass* type)
        {
            return save && type && save->GetClassPrivate() == type && live(save);
        }

        Unreal::UClass* stock_save_class(const party::Target& target)
        {
            auto* type = find<Unreal::UClass>(save_path);
            if (!exact_save(target.save, type)) return nullptr;
            // A connected guest owns its private save. Only the authority seats have a canonical host save.
            const bool owner_matches = target.seat == party::Seat::guest
                ? target.canonical_save == nullptr
                : exact_save(target.canonical_save, type);
            return owner_matches ? type : nullptr;
        }

        bool detached_save(Unreal::UObject* save, Unreal::UClass* type)
        {
            if (!exact_save(save, type)) return false;
            auto* outer = save->GetOuterPrivate();
            return live(outer) && outer->GetPathName() == STR("/Engine/Transient");
        }

        struct FrameReference
        {
            Unreal::FWeakObjectPtr frame, instance, type;
            mutable bool retained{};

            void operator()(Unreal::UObject*) const
            {
                if (!retained || !Unreal::IsInGameThreadRaw()) return;
                auto* object = frame.Get();
                auto* expected = type.Get();
                if (object && expected && object->GetClassPrivate() == expected)
                    native_save_scope::reference_detached_guest_save(instance.Get(), object, false);
            }
        };
        using StockFrame = std::unique_ptr<Unreal::UObject, FrameReference>;

        Unreal::UObject* qualified_frame(const StockFrame& owner, Unreal::UObject* instance, Unreal::UClass* type)
        {
            const auto& reference = owner.get_deleter();
            auto* frame = reference.frame.Get();
            return instance && reference.instance.Get() == instance && reference.type.Get() == type &&
                frame == owner.get() && detached_save(frame, type) ? frame : nullptr;
        }

        StockFrame make_frame(Unreal::UObject* instance, Unreal::UClass* type)
        {
            if (!live(instance) || !type) return {};
            const Unreal::FWeakObjectPtr instance_identity{instance}, type_identity{type};
            auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
            auto* base = find<Unreal::UClass>(STR("/Script/Engine.SaveGame"));
            engine::Call create{statics, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
            auto* input = create.param<Unreal::FClassProperty>(STR("SaveGameClass"), 0, sizeof(void*));
            if (!base || !type->IsChildOf(base) || !input || input->GetMetaClass().Get() != base ||
                !create.object(STR("ReturnValue"), sizeof(void*), STR("/Script/Engine.SaveGame"), true)) return {};
            create.copy_at(0, type);
            create.invoke(statics);
            auto* frame = create.output(sizeof(void*));
            if (instance_identity.Get() != instance || type_identity.Get() != type || !detached_save(frame, type) ||
                !native_save_scope::reference_detached_guest_save(instance, frame, true)) return {};
            return StockFrame{frame, FrameReference{frame, instance_identity, type_identity, true}};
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

        bool read_items(const Inventory& inventory, Unreal::UObject* stock, std::vector<Item>& items)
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
                    important->GetPropertyValueInContainer(defaults), cannot_keep->GetPropertyValueInContainer(defaults), {}});
                // A detached guest save may have assigned a different stack ID.
                // Compare the stock serialization including payload, ignoring only
                // the top-level GUID. Never alter either copy of the frozen save.
                if (source == "backpack" && index < 256)
                {
                    auto normalized = new_value(inventory.row, item);
                    if (normalized)
                    {
                        auto* data = inventory.guid->ContainerPtrToValuePtr<void>(normalized.get());
                        for (auto* word : inventory.words) word->SetPropertyValueInContainer(data, 1);
                        const auto row = silverfish::loot_escrow::export_stock_inventory_row(
                            stock, inventory.row, normalized.get());
                        if (row && !row->text.empty())
                            items.back().backpack_key = std::format("{:016x}", std::hash<std::string>{}(row->text));
                    }
                }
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
        auto* type = stock_save_class(target);
        if (!type) return {.reason = "native_resident_wipe_capture_save_class"};
        auto* instance = object_field(target.world, STR("OwningGameInstance"));
        auto frame = make_frame(instance, type);
        auto* captured = qualified_frame(frame, instance, type);
        if (!captured) return {.reason = "native_resident_wipe_capture_frame_unavailable"};
        if (!party::downed(target) || !exact_save(target.save, type))
            return {.reason = "native_resident_wipe_owner_unavailable"};
        Inventory inventory;
        if (!inventory.bind(target.save) || !bounded(inventory, target.save))
            return {.reason = "native_resident_wipe_capture_schema"};
        copy_inventory(inventory, target.save, captured);
        std::vector<Item> items;
        if (!matches_inventory(inventory, target.save, captured) || !read_items(inventory, captured, items) ||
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

        auto* type = stock_save_class(target);
        auto* instance = object_field(target.world, STR("OwningGameInstance"));
        auto* before = qualified_frame(frozen->frame, instance, type);
        if (!before) return {.reason = "native_resident_wipe_frozen_frame_unavailable"};
        Inventory inventory;
        if (!inventory.bind(before) || !bounded(inventory, before)) return {.reason = "native_resident_wipe_plan_schema"};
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

        auto after = make_frame(instance, type);
        auto* staged = qualified_frame(after, instance, type);
        const auto blank = new_value(inventory.row);
        if (!staged || !blank || !inventory.blank(blank.get()) || !party::downed(target) ||
            qualified_frame(frozen->frame, instance, type) != before)
            return {.reason = "native_resident_wipe_plan_snapshot_unavailable"};
        copy_inventory(inventory, before, staged);
        auto backpack = store(inventory.backpack, before, staged);
        auto equipment = store(inventory.equipment, before, staged);
        auto armor = store(inventory.armor, before, staged);
        auto helmet = store(inventory.helmet, before, staged);
        if (!project_array(backpack, inventory, partition, blank.get(), true))
            return {.reason = "native_resident_wipe_backpack_partition_unverified"};
        if (!project_array(equipment, inventory, partition, blank.get(), false))
            return {.reason = "native_resident_wipe_equipment_partition_unverified"};
        if (!project_scalar(armor, inventory, partition, blank.get()) || !project_scalar(helmet, inventory, partition, blank.get()))
            return {.reason = "native_resident_wipe_armor_partition_unverified"};
        if (!partition.complete()) return {.reason = "native_resident_wipe_partition_incomplete"};
        for (auto* entry : {&backpack, &equipment, &armor, &helmet})
        {
            entry->property->CopyCompleteValue(entry->destination, entry->projected.get());
            if (!matches_store(inventory, entry->property, entry->projected.get(), entry->destination))
                return {.reason = "native_resident_wipe_plan_readback_unverified"};
        }
        StockFrame bag;
        if (!partition.bag_rows.empty())
        {
            bag = make_frame(instance, type);
            auto* staged_bag = qualified_frame(bag, instance, type);
            if (!staged_bag || qualified_frame(frozen->frame, instance, type) != before ||
                !blank_bag(inventory, staged_bag) || partition.bag_rows.size() != result.dropped.size())
                return {.reason = "native_resident_wipe_bag_snapshot_unavailable"};
            Unreal::FScriptArrayHelper rows(inventory.backpack,
                inventory.backpack->ContainerPtrToValuePtr<void>(staged_bag));
            for (const auto* row : partition.bag_rows)
                inventory.row->CopyCompleteValue(rows.GetRawPtr(rows.AddValue()), row);
            if (!verify_rows(inventory, rows, partition.bag_rows) || !bag_gear_empty(inventory, staged_bag))
                return {.reason = "native_resident_wipe_bag_snapshot_unverified"};
        }
        result.plan = std::make_shared<Plan>(Plan{frozen, std::move(after), std::move(bag)});
        return result;
    }

    Unreal::UObject* prepared_bag(const std::shared_ptr<const Plan>& plan)
    {
        if (!Unreal::IsInGameThreadRaw() || !plan || !plan->bag) return nullptr;
        return qualified_frame(plan->bag, plan->bag.get_deleter().instance.Get(), find<Unreal::UClass>(save_path));
    }

    bool transfer_bag_reference(const std::shared_ptr<const Plan>& plan, Unreal::UObject* instance)
    {
        if (!Unreal::IsInGameThreadRaw() || !plan || !instance) return false;
        const auto& reference = plan->bag.get_deleter();
        if (!reference.retained || !qualified_frame(plan->bag, instance, find<Unreal::UClass>(save_path))) return false;
        reference.retained = false;
        return true;
    }

    Commit commit(std::span<const OwnerCommit> owners)
    {
        if (!Unreal::IsInGameThreadRaw() || owners.empty() || owners.size() > session_observation::host_roster_limit + 1)
            return {false, "native_resident_wipe_commit_scope_unavailable"};
        const auto& first = owners.front();
        const auto& anchor = first.target;
        if (!first.plan || !party::downed(anchor)) return {false, "native_resident_wipe_commit_schema"};
        const bool preserve = first.plan->preserves_inventory();
        auto* type = preserve ? nullptr : stock_save_class(anchor);
        auto* instance = object_field(anchor.world, STR("OwningGameInstance"));
        Inventory inventory;
        if (!preserve && (!type || !live(instance) || !inventory.bind(anchor.save)))
            return {false, "native_resident_wipe_commit_schema"};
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
            const auto* bag = qualified_frame(owner.plan->bag, instance, type);
            if ((owner.plan->bag && !bag) || owner.admitted_bag_escrow != bag)
                return {false, "native_resident_wipe_bag_escrow_unavailable"};

            // Preserve carries the live inventory through recovery, including stock changes since capture.
            if (preserve) continue;

            auto* before = qualified_frame(owner.plan->before->frame, instance, type);
            auto* after = qualified_frame(owner.plan->after, instance, type);
            if (!exact_save(target.save, type) || !before || !after || !bounded(inventory, target.save) ||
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
                auto* after = qualified_frame(owner->plan->after, instance, type);
                if (!after || !party::downed(owner->target) || !exact_save(owner->target.save, type)) break;
                ++attempted;
                copy_inventory(inventory, after, owner->target.save);
            }
            if (attempted == pending.size() && std::ranges::all_of(owners, [&](const auto& owner) {
                    auto* after = qualified_frame(owner.plan->after, instance, type);
                    return after && party::downed(owner.target) && exact_save(owner.target.save, type) &&
                        matches_inventory(inventory, after, owner.target.save);
                })) return {true, {}};
        }
        catch (const std::exception&) {}

        bool restored = true;
        while (attempted)
        {
            const auto& owner = *pending[--attempted];
            try
            {
                const auto* before = qualified_frame(owner.plan->before->frame, instance, type);
                if (!before || !party::downed(owner.target) || !exact_save(owner.target.save, type))
                {
                    restored = false;
                    continue;
                }
                copy_inventory(inventory, before, owner.target.save);
                restored &= matches_inventory(inventory, before, owner.target.save);
            }
            catch (const std::exception&) { restored = false; }
        }
        return {false, restored ? "native_resident_wipe_commit_rolled_back" : "mutation_unverified_native_resident_wipe_rollback"};
    }
}
