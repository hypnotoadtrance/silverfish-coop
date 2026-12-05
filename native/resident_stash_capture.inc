    namespace resident_stash = silverfish::resident_stash;
    constexpr auto stash_row_text_limit = 7'000;
    constexpr auto stash_report_limit = silverfish::native_guest_item::resident_stash_report_limit;
    struct StashItem
    {
        Guid guid{};
        int store{}, index{}, amount{};
        Unreal::FWeakObjectPtr type;
        std::string path, text;
    };

    struct StashCapture
    {
        Guid site{};
        bool combined{};
        std::vector<StashItem> rows;
    };

    std::optional<Guid> stash_actor_identity(const Context& context, Unreal::UObject* stash)
    {
        auto* type = find<Unreal::UClass>(resident_stash::stash_class);
        if (!live(stash) || !type || !stash->IsA(type) ||
            !silverfish::native_zone::visible_actor_level(static_cast<Unreal::AActor*>(stash), context.world) ||
            !boolean(stash, STR("bActorIsBeingDestroyed"), false) ||
            object(stash, STR("GameInstanceFP")) != context.instance) return {};
        auto* id = field<Unreal::FStructProperty>(stash, STR("Stash_ID"));
        if (!id || id->GetSize() != sizeof(Guid) ||
            id->GetStruct().Get() != find<Unreal::UScriptStruct>(resident_stash::guid_type)) return {};
        const auto& identity = *id->ContainerPtrToValuePtr<Guid>(stash);
        return identity != Guid{} ? std::optional{identity} : std::nullopt;
    }

    int stash_site(const resident_stash::Schema& stashes, Unreal::FScriptArrayHelper& sites, bool combined, const Guid& id)
    {
        if (sites.Num() < 0 || sites.Num() > max_inventory) return -2;
        if (combined) return sites.Num() == 0 ? -1 : 0;
        int selected = -1;
        for (int index = 0; index < sites.Num(); ++index)
            if (stashes.identity(sites.GetRawPtr(index)) == id)
            {
                if (selected >= 0) return -2;
                selected = index;
            }
        return selected;
    }

    std::optional<StashCapture> capture_stash(Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* stash,
        const StashCapture* before = nullptr)
    {
        Context context;
        Inventory stock;
        if (!bind_hydrated_inventory_owner(context, pawn, save) || !bind_inventory(context, stock).empty()) return {};
        StashCapture result;
        std::set<Guid> seen;
        std::map<Guid, const StashItem*> previous;
        if (before)
            for (const auto& row : before->rows) previous.emplace(row.guid, &row);
        const auto append = [&](int store, int index, const void* item)
        {
            const auto guid = stock.identity(item);
            auto* type = Unreal::Cast<Unreal::UClass>(stock.row_class(item));
            if (!type) return !stock.row_class(item) && guid == Guid{};
            if (!live(type) || guid == Guid{} || !seen.insert(guid).second) return false;
            const auto amount = stock.ammo->GetPropertyValueInContainer(item);
            StashItem row{guid, store, index, amount, type};
            const auto old = previous.find(guid);
            if (before && (old == previous.end() || old->second->type.Get() != type || old->second->amount != amount))
            {
                row.path = RC::to_utf8_string(type->GetPathName());
                row.text = inventory_item_text(context, stock, item);
                if (!silverfish::content_paths::item_class(std::string_view{row.path}, 512) ||
                    row.text.size() > stash_row_text_limit || !inventory_row_text(row.text)) return false;
            }
            result.rows.push_back(std::move(row));
            return true;
        };
        const auto append_array = [&](int store, Unreal::FScriptArrayHelper values) {
            if (values.Num() < 0 || values.Num() > max_inventory) return false;
            for (int index = 0; index < values.Num(); ++index)
                if (!append(store, index, values.GetRawPtr(index))) return false;
            return true;
        };
        if (!append_array(0, Unreal::FScriptArrayHelper(stock.backpack, stock.backpack->ContainerPtrToValuePtr<void>(save))))
            return {};
        if (stash)
        {
            resident_stash::Schema stashes;
            const auto id = stash_actor_identity(context, stash);
            if (!id || !stashes.bind(save, stock.type)) return {};
            result.site = *id;
            result.combined = stashes.combined->GetPropertyValueInContainer(save);
            Unreal::FScriptArrayHelper sites(stashes.stores, stashes.stores->ContainerPtrToValuePtr<void>(save));
            const auto selected = stash_site(stashes, sites, result.combined, result.site);
            if (selected == -2 || (selected >= 0 && !append_array(1, stashes.items(sites.GetRawPtr(selected))))) return {};
        }
        return result;
    }

    std::string stash_wire_guid(const Guid& id)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", id[0], id[1], id[2], id[3]);
    }

    void stash_append_hex(std::string& packet, std::string_view text)
    {
        constexpr std::string_view digits = "0123456789ABCDEF";
        for (const auto character : text)
        {
            const auto value = static_cast<unsigned char>(character);
            packet.push_back(digits[value >> 4]);
            packet.push_back(digits[value & 0x0F]);
        }
    }

    std::optional<std::string> stash_report(const StashCapture& before, const StashCapture& after)
    {
        if (before.site != after.site || before.combined != after.combined) return {};
        std::map<Guid, const StashItem*> previous, next;
        for (const auto& row : before.rows) previous.emplace(row.guid, &row);
        for (const auto& row : after.rows) next.emplace(row.guid, &row);
        std::array<std::vector<Guid>, 2> same_before, same_after;
        const auto same = [](const StashItem& lhs, const StashItem& rhs) {
            return lhs.store == rhs.store && lhs.type.Get() == rhs.type.Get() && lhs.amount == rhs.amount;
        };
        for (const auto& row : before.rows)
            if (const auto found = next.find(row.guid); found != next.end() && same(row, *found->second))
                same_before[row.store].push_back(row.guid);
        for (const auto& row : after.rows)
            if (const auto found = previous.find(row.guid); found != previous.end() && same(row, *found->second))
                same_after[row.store].push_back(row.guid);
        const std::array reordered{same_before[0] != same_after[0], same_before[1] != same_after[1]};
        std::string records;
        bool changes_stash{};
        for (const auto& row : before.rows)
            if (!next.contains(row.guid))
            {
                changes_stash |= row.store == 1;
                records.append(std::format("{}{},{},-1,-1,-,-", records.empty() ? "" : ";", stash_wire_guid(row.guid), row.store));
                if (records.size() > stash_report_limit - 48) return {};
            }
        for (const auto& row : after.rows)
        {
            const auto found = previous.find(row.guid);
            const auto* old = found != previous.end() ? found->second : nullptr;
            const bool payload = !row.text.empty();
            if (old && !payload && old->store == row.store && !reordered[row.store]) continue;
            changes_stash |= row.store == 1 || (old && old->store == 1);
            records.append(std::format("{}{},{},{},{},{},", records.empty() ? "" : ";", stash_wire_guid(row.guid),
                old ? old->store : -1, row.store, row.index, payload ? row.path : "-"));
            if (payload) stash_append_hex(records, row.text);
            else records.push_back('-');
            if (records.size() > stash_report_limit - 48) return {};
        }
        return !changes_stash ? std::string{} :
            std::format("stash|{}|{}|{}", stash_wire_guid(after.site), after.combined ? 1 : 0, records);
    }

    struct StashEdit
    {
        Guid guid{};
        int from{}, to{}, index{};
        std::string_view type;
        std::string text;
    };

    struct StashReport
    {
        Guid site{};
        bool combined{};
        std::vector<StashEdit> edits;
    };

    std::optional<StashReport> parse_stash_report(std::string_view body)
    {
        std::array<std::string_view, 4> fields;
        StashReport output;
        if (body.size() > stash_report_limit || !inventory_fields(body, fields, '|') || fields[0] != "stash" ||
            !parse_guid(fields[1], output.site) || (fields[2] != "0" && fields[2] != "1") || fields[3].empty()) return {};
        output.combined = fields[2] == "1";
        std::set<Guid> unique;
        std::set<std::pair<int, int>> destinations;
        auto records = fields[3];
        bool changes_stash{};
        for (;;)
        {
            const auto separator = records.find(';');
            std::array<std::string_view, 6> row;
            StashEdit edit;
            if (!inventory_fields(records.substr(0, separator), row, ',') || !parse_guid(row[0], edit.guid) ||
                !unique.insert(edit.guid).second || !inventory_integer(row[1], edit.from) ||
                !inventory_integer(row[2], edit.to) || !inventory_integer(row[3], edit.index) ||
                edit.from < -1 || edit.from > 1 || edit.to < -1 || edit.to > 1 ||
                (edit.to < 0 ? edit.from < 0 || edit.index != -1 : edit.index < 0 || edit.index >= max_inventory) ||
                (edit.to >= 0 && !destinations.insert({edit.to, edit.index}).second)) return {};
            if (row[4] == "-" && row[5] == "-")
            {
                if (edit.from < 0) return {};
            }
            else
            {
                if (edit.to < 0 || !silverfish::content_paths::item_class(row[4], 512)) return {};
                edit.type = row[4];
                edit.text = decode_container_row(row[5], stash_row_text_limit);
                if (edit.text.empty()) return {};
            }
            changes_stash |= edit.from == 1 || edit.to == 1;
            output.edits.push_back(std::move(edit));
            if (separator == records.npos) return changes_stash ? std::optional{std::move(output)} : std::nullopt;
            records.remove_prefix(separator + 1);
        }
    }

    std::string_view settle_stash(Unreal::UObject* pawn, Unreal::UObject* save, std::string_view body)
    {
        const auto report = parse_stash_report(body);
        if (!report) return "native_inventory_layout_stash_format";
        Context context;
        Inventory stock;
        resident_stash::Schema stashes;
        if (!bind_detached_owner(context, pawn, save).empty() || !bind_inventory(context, stock).empty() ||
            !stashes.bind(save, stock.type) || stashes.combined->GetPropertyValueInContainer(context.stock) != report->combined)
            return "native_inventory_layout_stash_owner";
        auto* bag_slot = stock.backpack->ContainerPtrToValuePtr<void>(save);
        auto* stash_slot = stashes.stores->ContainerPtrToValuePtr<void>(save);
        Unreal::FScriptArrayHelper bag(stock.backpack, bag_slot);
        Unreal::FScriptArrayHelper sites(stashes.stores, stash_slot);
        const auto original_site = stash_site(stashes, sites, report->combined, report->site);
        if (original_site == -2 || bag.Num() > max_inventory) return "native_inventory_layout_stash_storage";
        using Value = std::unique_ptr<void, PropertyDeleter>;
        const auto clone = [](Unreal::FProperty* property, const void* live_value) {
            Value output(property->AllocateAndInitializeValue(), {property});
            if (output) property->CopyCompleteValue(output.get(), live_value);
            return output;
        };
        auto old_bag = clone(stock.backpack, bag_slot), new_bag = clone(stock.backpack, bag_slot);
        auto old_stashes = clone(stashes.stores, stash_slot), new_stashes = clone(stashes.stores, stash_slot);
        if (!old_bag || !new_bag || !old_stashes || !new_stashes) return "native_inventory_layout_stash_storage";
        Unreal::FScriptArrayHelper staged_bag(stock.backpack, new_bag.get());
        Unreal::FScriptArrayHelper staged_sites(stashes.stores, new_stashes.get());
        const auto index = original_site < 0 ? staged_sites.AddValue() : original_site;
        if (index < 0 || index >= max_inventory) return "native_inventory_layout_stash_storage";
        auto* site = staged_sites.GetRawPtr(index);
        auto staged_stash = stashes.items(site);
        *stashes.id->ContainerPtrToValuePtr<Guid>(site) = report->site;
        std::array stores{&staged_bag, &staged_stash};
        auto* base = stock.item_class->GetMetaClass().Get();
        std::map<Guid, std::pair<int, const void*>> live_rows;
        for (int store = 0; store < static_cast<int>(stores.size()); ++store)
        {
            auto& rows = *stores[store];
            if (rows.Num() > max_inventory) return "native_inventory_layout_stash_storage";
            for (int where = 0; where < rows.Num(); ++where)
            {
                const auto* row = rows.GetRawPtr(where);
                const auto current = stock.identity(row);
                if (current != Guid{} && !live_rows.emplace(current, std::pair{store, row}).second) return "native_inventory_layout_stash_conflict";
            }
        }
        std::vector<std::pair<const StashEdit*, Value>> destinations;
        std::set<Guid> edited;
        for (const auto& edit : report->edits)
        {
            edited.insert(edit.guid);
            const auto old = live_rows.find(edit.guid);
            if ((old == live_rows.end() ? -1 : old->second.first) != edit.from) return "native_inventory_layout_stash_conflict";
            if (edit.to < 0) continue;
            Value item(stock.type->AllocateAndInitializeValue(), {stock.type});
            if (!item) return "native_inventory_layout_stash_storage";
            if (edit.type.empty())
            {
                if (old == live_rows.end()) return "native_inventory_layout_stash_conflict";
                stock.type->CopyCompleteValue(item.get(), old->second.second);
            }
            else
            {
                auto* type = load_inventory_class(edit.type, base);
                if (!type || (old != live_rows.end() && stock.row_class(old->second.second) != type) ||
                    !import_bootstrap_row(context, stock, item.get(), edit.guid, type, edit.text)) return "native_inventory_layout_stash_row";
            }
            destinations.emplace_back(&edit, std::move(item));
        }
        // A split's new GUID must be unique across the whole private save, including the other stash sites.
        const auto edit_source = [&](const void* row) {
            const auto id = stock.identity(row);
            return edited.contains(id);
        };
        if (edit_source(stock.armor->ContainerPtrToValuePtr<void>(save)) ||
            edit_source(stock.helmet->ContainerPtrToValuePtr<void>(save))) return "native_inventory_layout_stash_equipped_row";
        Unreal::FScriptArrayHelper equipment(stock.equipment, stock.equipment->ContainerPtrToValuePtr<void>(save));
        if (equipment.Num() > max_bootstrap_equipment) return "native_inventory_layout_stash_storage";
        for (int cell = 0; cell < equipment.Num(); ++cell)
            if (edit_source(equipment.GetRawPtr(cell))) return "native_inventory_layout_stash_equipped_row";
        for (int other = 0; other < staged_sites.Num(); ++other)
        {
            if (other == index) continue;
            auto rows = stashes.items(staged_sites.GetRawPtr(other));
            if (rows.Num() > max_inventory) return "native_inventory_layout_stash_storage";
            for (int item = 0; item < rows.Num(); ++item)
                if (edit_source(rows.GetRawPtr(item))) return "native_inventory_layout_stash_conflict";
        }
        for (auto* rows : stores)
            for (int where = rows->Num() - 1; where >= 0; --where)
                if (edit_source(rows->GetRawPtr(where))) rows->RemoveValues(where, 1);
        std::ranges::sort(destinations, [](const auto& first, const auto& second) {
            return std::tie(first.first->to, first.first->index) < std::tie(second.first->to, second.first->index);
        });
        for (const auto& [edit, item] : destinations)
        {
            auto* rows = stores[edit->to];
            if (edit->index > rows->Num() || rows->Num() >= max_inventory) return "native_inventory_layout_stash_order_conflict";
            rows->InsertValues(edit->index, 1);
            stock.type->CopyCompleteValue(rows->GetRawPtr(edit->index), item.get());
        }
        if (!ownership_current(context) || !stock.backpack->Identical(old_bag.get(), bag_slot) ||
            !stashes.stores->Identical(old_stashes.get(), stash_slot)) return "native_inventory_layout_stash_conflict";
        stock.backpack->CopyCompleteValue(bag_slot, new_bag.get());
        stashes.stores->CopyCompleteValue(stash_slot, new_stashes.get());
        if (stock.backpack->Identical(bag_slot, new_bag.get()) && stashes.stores->Identical(stash_slot, new_stashes.get()))
            return "applied";
        stock.backpack->CopyCompleteValue(bag_slot, old_bag.get());
        stashes.stores->CopyCompleteValue(stash_slot, old_stashes.get());
        return stock.backpack->Identical(bag_slot, old_bag.get()) && stashes.stores->Identical(stash_slot, old_stashes.get())
            ? "native_inventory_layout_stash_rolled_back" : "mutation_unverified_native_stash";
    }
