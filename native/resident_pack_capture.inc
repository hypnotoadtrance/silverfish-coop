    constexpr auto workbench_board = STR("/Game/Classes/Items/Item_CompBoard.Item_CompBoard_C");
    constexpr auto workbench_scrap = STR("/Game/Classes/Items/Item_ElectronicScrap.Item_ElectronicScrap_C");

    bool pack_record_prefix(std::string_view body) { return body.starts_with("pack|") || body.starts_with("bench|"); }

    bool pack_stackable(Unreal::UClass* type)
    {
        auto* base = find<Unreal::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
        auto* defaults = live(type) && base && type != base && type->IsChildOf(base) ?
            type->GetClassDefaultObject().Get() : nullptr;
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        return stacks && defaults->GetClassPrivate() == type && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            stacks->GetPropertyValueInContainer(defaults);
    }

    std::optional<std::string> pack_report(const StashCapture& before, const StashCapture& after)
    {
        std::map<Guid, const StashItem*> previous, next;
        for (const auto& row : before.rows) previous.emplace(row.guid, &row);
        for (const auto& row : after.rows) next.emplace(row.guid, &row);

        struct Lane { std::int64_t difference{}; unsigned changes{}; };
        std::map<Unreal::UObject*, Lane> affected;
        const auto update = [&](const StashItem& row, bool new_amount) {
            auto* type = row.type.Get();
            if (!type || row.amount <= 0) return;
            auto& lane = affected[type];
            lane.difference += new_amount ? row.amount : -static_cast<std::int64_t>(row.amount);
            ++lane.changes;
        };
        for (const auto& row : before.rows)
        {
            const auto found = next.find(row.guid);
            if (found == next.end() || found->second->amount != row.amount || found->second->type.Get() != row.type.Get())
                update(row, false);
        }
        for (const auto& row : after.rows)
            if (!row.text.empty()) update(row, true);

        std::set<Unreal::UObject*> conserved;
        for (const auto& [type, lane] : affected)
            if (lane.changes > 1 && !lane.difference &&
                pack_stackable(Unreal::Cast<Unreal::UClass>(type)))
                conserved.insert(type);

        std::string output{"pack|"};
        const auto join = [&] { if (output.size() > 5) output.push_back(';'); };
        for (const auto& row : before.rows)
        {
            if (next.contains(row.guid) || !conserved.contains(row.type.Get())) continue;
            join();
            output.append(std::format("{},{},-1,-,-", stash_wire_guid(row.guid), row.amount));
            if (output.size() > stash_report_limit) return {};
        }
        for (const auto& row : after.rows)
        {
            if (row.text.empty() || !conserved.contains(row.type.Get())) continue;
            const auto found = previous.find(row.guid);
            const auto* old = found != previous.end() ? found->second : nullptr;
            if (old && (old->type.Get() != row.type.Get() || old->amount <= 0)) return {};
            join();
            output.append(std::format("{},{},{},{},", stash_wire_guid(row.guid), old ? old->amount : 0, row.index, row.path));
            stash_append_hex(output, row.text);
            if (output.size() > stash_report_limit) return {};
        }
        return output.size() > 5 ? std::move(output) : std::string{};
    }

    std::optional<std::string> workbench_report(const StashCapture& before, const StashCapture& after)
    {
        auto* board = find<Unreal::UClass>(workbench_board);
        auto* scrap = find<Unreal::UClass>(workbench_scrap);
        if (!board || !scrap) return {};
        const StashItem *spent{}, *received{};
        int prior_quantity{};
        for (const auto& row : before.rows)
        {
            auto* type = row.type.Get();
            if (type != board && type != scrap) continue;
            const auto current = std::ranges::find(after.rows, row.guid, &StashItem::guid);
            if (type == board && current == after.rows.end())
            {
                if (spent) return {};
                spent = &row;
            }
            else if (current == after.rows.end() || current->type.Get() != type ||
                (type == board && current->amount != row.amount)) return {};
        }
        for (const auto& row : after.rows)
        {
            auto* type = row.type.Get();
            if ((type != board && type != scrap) || row.text.empty()) continue;
            if (type != scrap || received) return {};
            const auto previous = std::ranges::find(before.rows, row.guid, &StashItem::guid);
            prior_quantity = previous == before.rows.end() ? 0 : previous->amount;
            if (prior_quantity < 0 || static_cast<std::int64_t>(row.amount) != static_cast<std::int64_t>(prior_quantity) + 1)
                return {};
            received = &row;
        }
        if (!spent || !received) return {};
        auto output = std::format("bench|{},1,-1,-,-;{},{},{},{},", stash_wire_guid(spent->guid),
            stash_wire_guid(received->guid), prior_quantity, received->index, received->path);
        stash_append_hex(output, received->text);
        return output.size() <= stash_report_limit ? std::optional{std::move(output)} : std::nullopt;
    }

    struct PackEdit
    {
        Guid guid{};
        int before{}, index{};
        std::string_view type;
        std::string text;
    };

    std::optional<std::vector<PackEdit>> parse_pack_report(std::string_view body)
    {
        if (body.size() > stash_report_limit || !pack_record_prefix(body)) return {};
        auto records = body.substr(body.find('|') + 1);
        std::vector<PackEdit> result;
        std::set<Guid> unique;
        std::set<int> positions;
        for (;;)
        {
            const auto separator = records.find(';');
            std::array<std::string_view, 5> fields;
            PackEdit edit;
            if (!inventory_fields(records.substr(0, separator), fields, ',') || !parse_guid(fields[0], edit.guid) ||
                !unique.insert(edit.guid).second || !inventory_integer(fields[1], edit.before) || edit.before < 0 ||
                !inventory_integer(fields[2], edit.index) || edit.index < -1 || edit.index >= max_inventory) return {};
            if (edit.index == -1)
            {
                if (!edit.before || fields[3] != "-" || fields[4] != "-") return {};
            }
            else
            {
                if (!positions.insert(edit.index).second || !silverfish::content_paths::item_class(fields[3], 512)) return {};
                edit.type = fields[3];
                edit.text = decode_container_row(fields[4], stash_row_text_limit);
                if (edit.text.empty()) return {};
            }
            result.push_back(std::move(edit));
            if (separator == records.npos) return result.size() > 1 ? std::optional{std::move(result)} : std::nullopt;
            records.remove_prefix(separator + 1);
        }
    }

    bool pack_guid_is_carried_elsewhere(Unreal::UObject* save, Inventory& stock, const std::set<Guid>& created)
    {
        if (created.empty()) return false;
        const auto matches = [&](const void* row) { return created.contains(stock.identity(row)); };
        if (matches(stock.helmet->ContainerPtrToValuePtr<void>(save)) || matches(stock.armor->ContainerPtrToValuePtr<void>(save)))
            return true;
        Unreal::FScriptArrayHelper gear(stock.equipment, stock.equipment->ContainerPtrToValuePtr<void>(save));
        for (int index = 0; index < gear.Num(); ++index)
            if (matches(gear.GetRawPtr(index))) return true;
        resident_stash::Schema stashes;
        if (!stashes.bind(save, stock.type)) return true;
        Unreal::FScriptArrayHelper sites(stashes.stores, stashes.stores->ContainerPtrToValuePtr<void>(save));
        if (sites.Num() > max_inventory) return true;
        for (int index = 0; index < sites.Num(); ++index)
        {
            auto rows = stashes.items(sites.GetRawPtr(index));
            if (rows.Num() > max_inventory) return true;
            for (int row = 0; row < rows.Num(); ++row)
                if (matches(rows.GetRawPtr(row))) return true;
        }
        return false;
    }

    std::string_view settle_pack(Unreal::UObject* pawn, Unreal::UObject* save, std::string_view body)
    {
        const auto edits = parse_pack_report(body);
        if (!edits) return "native_inventory_layout_pack_format";
        const bool crafting = body.starts_with("bench|");
        if (crafting && (edits->size() != 2 || edits->front().index != -1 || edits->front().before != 1 ||
            edits->back().index < 0 || RC::to_wstring(edits->back().type) != workbench_scrap))
            return "native_inventory_layout_pack_format";
        Context context;
        Inventory stock;
        if (!bind_detached_owner(context, pawn, save).empty() || !bind_inventory(context, stock).empty())
            return "native_inventory_layout_owner";
        if (crafting && silverfish::session_observation::world_package(context.world) !=
            "/Game/Classes/Maps/Maps_OverWorld/Observitory_P") return "native_inventory_layout_owner";
        auto* live_slot = stock.backpack->ContainerPtrToValuePtr<void>(save);
        Unreal::FScriptArrayHelper backpack(stock.backpack, live_slot);
        if (backpack.Num() > max_inventory) return "native_inventory_layout_pack_bounds";

        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value previous(stock.backpack->AllocateAndInitializeValue(), {stock.backpack});
        Value planned(stock.backpack->AllocateAndInitializeValue(), {stock.backpack});
        if (!previous || !planned) return "native_inventory_layout_pack_bounds";
        stock.backpack->CopyCompleteValue(previous.get(), live_slot);
        stock.backpack->CopyCompleteValue(planned.get(), previous.get());
        Unreal::FScriptArrayHelper before(stock.backpack, previous.get());
        Unreal::FScriptArrayHelper after(stock.backpack, planned.get());
        std::map<Guid, const void*> rows;
        for (int index = 0; index < before.Num(); ++index)
        {
            auto* row = before.GetRawPtr(index);
            const auto guid = stock.identity(row);
            if (guid != Guid{} && !rows.emplace(guid, row).second) return "native_inventory_layout_pack_conflict";
        }
        auto* base = stock.item_class->GetMetaClass().Get();
        auto* board = crafting ? find<Unreal::UClass>(workbench_board) : nullptr;
        auto* scrap = crafting ? find<Unreal::UClass>(workbench_scrap) : nullptr;
        if (crafting && (!board || !scrap)) return "native_inventory_layout_pack_class";
        std::map<Unreal::UClass*, std::int64_t> units;
        std::map<int, Value> inserts;
        std::set<Guid> changed, created;
        for (const auto& edit : *edits)
        {
            changed.insert(edit.guid);
            const auto old = rows.find(edit.guid);
            auto* old_row = old != rows.end() ? old->second : nullptr;
            auto* type = old_row ? Unreal::Cast<Unreal::UClass>(stock.row_class(old_row)) :
                load_inventory_class(edit.type, base);
            const bool spent_board = crafting && edit.index == -1 && type == board;
            const auto old_amount = old_row ? (spent_board ? 1 : stock.ammo->GetPropertyValueInContainer(old_row)) : 0;
            if ((old_row != nullptr) != (edit.before > 0) || old_amount != edit.before)
                return "native_inventory_layout_pack_preimage";
            if ((!spent_board && !pack_stackable(type)) || (crafting && !spent_board && type != scrap))
                return "native_inventory_layout_pack_class";
            units[type] -= edit.before;
            if (edit.index < 0) continue;
            Value item(stock.type->AllocateAndInitializeValue(), {stock.type});
            if (!item || type->GetPathName() != RC::to_wstring(edit.type) ||
                !import_bootstrap_row(context, stock, item.get(), edit.guid, type, edit.text))
                return "native_inventory_layout_pack_row";
            const auto quantity = stock.ammo->GetPropertyValueInContainer(item.get());
            if (quantity <= 0 || quantity == edit.before) return "native_inventory_layout_pack_quantity";
            units[type] += quantity;
            inserts.emplace(edit.index, std::move(item));
            if (!old_row) created.insert(edit.guid);
        }
        const auto authorized_amounts = crafting ? units.size() == 2 && units[board] == -1 && units[scrap] == 1 :
            std::ranges::all_of(units, [](const auto& entry) { return entry.second == 0; });
        if (!authorized_amounts ||
            pack_guid_is_carried_elsewhere(save, stock, created)) return "native_inventory_layout_pack_conflict";
        for (int index = after.Num() - 1; index >= 0; --index)
            if (changed.contains(stock.identity(after.GetRawPtr(index)))) after.RemoveValues(index, 1);
        for (const auto& [index, row] : inserts)
        {
            // An exact recipe can settle while an unrelated guest pickup is still in flight.
            const auto count = after.Num();
            const auto destination = crafting ? std::min(index, count) : index;
            if (destination > count || count >= max_inventory) return "native_inventory_layout_pack_order";
            after.InsertValues(destination, 1);
            stock.type->CopyCompleteValue(after.GetRawPtr(destination), row.get());
        }
        if (!ownership_current(context) || !stock.backpack->Identical(previous.get(), live_slot))
            return "native_inventory_layout_pack_conflict";
        stock.backpack->CopyCompleteValue(live_slot, planned.get());
        if (stock.backpack->Identical(live_slot, planned.get())) return "applied";
        stock.backpack->CopyCompleteValue(live_slot, previous.get());
        return stock.backpack->Identical(live_slot, previous.get())
            ? "native_inventory_layout_pack_rolled_back" : "mutation_unverified_native_pack";
    }
