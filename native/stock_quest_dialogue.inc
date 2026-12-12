namespace
{
    constexpr std::string_view dialogue_action = "native-resident-stock-dialogue";
    constexpr std::string_view turnin_action = "native-resident-dialogue-turnin";
    constexpr auto dialogue_lifetime = std::chrono::seconds{2};
    constexpr std::uint64_t sequence_limit = (std::uint64_t{1} << 53) - 1;

    U::UObject* dialogue_save(U::UWorld* world, bool host)
    {
        if (host) return current_photo_host_save(world);
        auto* save = guest_save(world, photo_guest.visit, photo_guest.map);
        return photo_guest.world.Get() == world && photo_guest.save.Get() == save ? save : nullptr;
    }

    enum class TemplateStatus { ready, unavailable, pending, scope_changed };

    TemplateStatus resolve_reported_template(U::UWorld* world, U::UObject* save, QuestMap& quests,
        std::string_view id, std::string_view path, const void*& definition)
    {
        definition = journal::loaded_template(quests.type, id, path);
        if (definition) return TemplateStatus::ready;
        const auto object_path = RC::to_wstring(path);
        if (find<U::UObject>(object_path.c_str())) return TemplateStatus::unavailable;

        // Only an explicit gameplay report can load a cooked quest table here.
        const auto visit = photo_host.visit;
        const auto* loaded = load_cooked_quest_table(path);
        if (photo_host.visit != visit || photo_host.world.Get() != world ||
            current_photo_host_save(world) != save || !quests.bind(save)) return TemplateStatus::scope_changed;
        if (!loaded)
            return find<U::UObject>(object_path.c_str()) ? TemplateStatus::unavailable : TemplateStatus::pending;
        definition = journal::loaded_template(quests.type, id, path);
        return definition ? TemplateStatus::ready : TemplateStatus::unavailable;
    }

    void* insert_quest(QuestMap& quests, U::FScriptMap* active, const U::FName& key, const void* source, int step)
    {
        if (active->Num() >= sparse_limit) return nullptr;
        auto* row = quests.entries.add(active, key, quests.row);
        if (!row) return nullptr;
        quests.row->CopyCompleteValue(row, source);
        quests.step->SetPropertyValueInContainer(row, step);
        return row;
    }

    bool turnins_fit(std::size_t count)
    {
        return count && photo_guest.pending.size() + count <= photo_queue_limit &&
            photo_guest.serial <= sequence_limit && count <= sequence_limit - photo_guest.serial;
    }

    U::UFunction* stock_quest_start(U::UObject* instance)
    {
        auto* start = find<U::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:AddQuest_ByName"));
        auto* name = field<U::FNameProperty>(start, STR("Quest_ID"));
        return exact(instance, instance_path) && live(start) && start->GetOuterPrivate() == instance->GetClassPrivate() &&
            !start->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && start->GetNumParms() == 1 &&
            start->GetParmsSize() == sizeof(U::FName) && !start->GetReturnProperty() && name &&
            name->GetOffset_Internal() == 0 && name->GetSize() == sizeof(U::FName) &&
            name->HasAnyPropertyFlags(U::CPF_Parm) && !name->HasAnyPropertyFlags(U::CPF_OutParm) ? start : nullptr;
    }

    bool mission_document_use(U::UFunction* function)
    {
        static const U::FName name{STR("Use_Item_Primary")};
        return function && function->GetFName() == name && function == find<U::UFunction>(STR(
            "/Game/Classes/Items/Key_Items/MissionDoc_Master.MissionDoc_Master_C:Use_Item_Primary"));
    }

    void begin_mission_document(U::UObject* item, U::UFunction* function, int channel)
    {
        const bool host = photo_guest.session.empty();
        auto& document = host ? photo_host.document : photo_guest.document;
        if (document || !mission_document_use(function) || !live(item) ||
            !item->IsA(U::Cast<U::UClass>(function->GetOuterPrivate())) ||
            (!host && photo_guest.dialogue.size() >= photo_queue_limit)) return;
        auto* world = U::Cast<U::UWorld>((host ? photo_host.world : photo_guest.world).Get());
        auto* save = dialogue_save(world, host);
        auto* instance = object(world, STR("OwningGameInstance"));
        if (!save || !instance || object(item, STR("As Game Instance FP")) != instance ||
            static_cast<U::AActor*>(item)->GetWorld() != world) return;
        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* quest = field<U::FStructProperty>(item, STR("QuestID"));
        auto* table_field = field<U::FObjectProperty>(handle, STR("DataTable"));
        auto* row_field = field<U::FNameProperty>(handle, STR("RowName"));
        if (!handle || !quest || quest->GetStruct().Get() != handle || !table_field || !row_field) return;
        const auto* value = quest->ContainerPtrToValuePtr<void>(item);
        auto* table = U::Cast<U::UDataTable>(table_field->GetObjectPropertyValue(
            table_field->ContainerPtrToValuePtr<void>(value)));
        const auto key = row_field->GetPropertyValueInContainer(value);
        QuestMap rows;
        if (!live(table) || key.IsNone() || !rows.bind(save) || table->GetRowStruct().Get() != rows.type ||
            !table->FindRowUnchecked(key) || rows.entries.find_value(rows.entries.data(save), key)) return;
        auto id = wire_id(key);
        auto source = RC::to_utf8_string(table->GetPathName());
        if (!valid_id(id) || !valid_table_path(source)) return;
        document = DocumentActivation{item, {std::move(id), std::move(source)}, channel};
    }

    void complete_mission_document(U::UObject* receiver, U::UFunction* function, const void* args, int channel, bool ran)
    {
        const bool host = photo_guest.session.empty();
        auto& document = host ? photo_host.document : photo_guest.document;
        if (!document || !function) return;
        auto& capture = *document;
        static const U::FName start_name{STR("AddQuest_ByName")};
        auto* world = U::Cast<U::UWorld>((host ? photo_host.world : photo_guest.world).Get());
        if (function->GetFName() == start_name)
        {
            if (!ran || !args || receiver != object(world, STR("OwningGameInstance")) ||
                function != stock_quest_start(receiver)) return;
            const auto key = known_name(capture.quest.id);
            auto* parameter = field<U::FNameProperty>(function, STR("Quest_ID"));
            capture.started |= key && parameter && parameter->GetPropertyValueInContainer(args) == *key;
            return;
        }
        if (capture.channel != channel || capture.item.Get() != receiver || !mission_document_use(function)) return;
        auto completed = std::exchange(document, std::nullopt);
        if (!ran || !completed->started || (!host && photo_guest.dialogue.size() >= photo_queue_limit)) return;
        auto* save = dialogue_save(world, host);
        QuestMap rows;
        const auto key = known_name(completed->quest.id);
        if (!save || !key || !rows.bind(save)) return;
        const auto* source = journal::loaded_template(rows.type, completed->quest.id, completed->quest.table);
        auto* active = rows.entries.data(save);
        auto* row = rows.entries.find_value(active, *key);
        if (!source) return;
        const int step = rows.step->GetPropertyValueInContainer(source);
        if (step <= 0 || step > rows.final->GetPropertyValueInContainer(source)) return;
        if (auto* stock = stock_table(rows))
        {
            const auto* base = stock->FindRowUnchecked(*key);
            if (!row && !base) row = insert_quest(rows, active, *key, source, step);
            // This quest was absent when the document was opened. Replace only
            // the unchanged base row inserted by the stock AddQuest_ByName call.
            else if (row && base && source != base && rows.row->Identical(row, base))
                rows.row->CopyCompleteValue(row, source);
        }
        if (!host && rows.same_definition(row, source) &&
            std::ranges::none_of(photo_guest.dialogue, [&](const auto& queued) {
                return queued.quest.id == completed->quest.id;
            }))
            photo_guest.dialogue.push_back({std::move(completed->quest),
                std::chrono::steady_clock::now() + dialogue_lifetime});
    }

    bool relay_dialogue_turnin(photo_hook::TCallbackIterationData<void>& call, U::UObject* card, U::UFunction* function)
    {
        const auto& turnin = photo_guest.turnin;
        if (!turnin || turnin->card.Get() != card || !function) return false;
        static const U::FName quests{STR("Quests")};
        if (function->GetFName() != quests || function != find<U::UFunction>(STR(
            "/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C:Quests"))) return false;
        auto pending = std::exchange(photo_guest.turnin, std::nullopt);
        auto* world = U::Cast<U::UWorld>(photo_guest.world.Get());
        if (pending->expires <= std::chrono::steady_clock::now() ||
            !dialogue_save(world, false) || !turnins_fit(pending->targets.size())) return false;

        auto* instance = object(world, STR("OwningGameInstance"));
        auto* start = pending->activations.empty() ? nullptr : stock_quest_start(instance);
        if (!pending->activations.empty() && !start) return false;

        const auto previous = photo_guest.pending.size();
        auto next = photo_guest.serial;
        // The game-thread queue cannot drain while this callback is preparing the card's reports.
        try
        {
            for (const auto& target : pending->targets)
                photo_guest.pending.emplace_back(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                    turnin_action, photo_guest.session, photo_guest.visit, photo_guest.scope, photo_guest.map,
                    photo_guest.pawn, ++next, target));
            call.PreventOriginalFunctionCall();
        }
        catch (...)
        {
            photo_guest.pending.resize(previous);
            throw;
        }
        if (!call.OriginalFunctionCallPrevented())
        {
            photo_guest.pending.resize(previous);
            return false;
        }
        photo_guest.serial = next;
        if (start)
        {
            // Stock Quests turns in ready rows first and then starts its authored quests.
            // The host settles the first part. Run the stock start callback locally.
            std::vector<U::FName> names;
            names.reserve(pending->activations.size());
            for (const auto& quest : pending->activations)
                if (const auto key = known_name(quest.id)) names.emplace_back(*key);
            journal::observe_dialogue_choice(world, false, pending->activations);
            for (auto& name : names)
                instance->ProcessEvent(start, &name);
        }
        return true;
    }

#include "stock_quest_dialogue_effects.inc"
#include "stock_quest_triggers.inc"
#include "stock_scripted_aggression.inc"

    void publish_dialogue_activations(U::UWorld* world, U::UObject* save)
    {
        if (photo_guest.dialogue.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        QuestMap quests;
        if (guest_save(world, photo_guest.visit, photo_guest.map) != save || !quests.bind(save)) return;
        auto* active = quests.entries.data(save);
        for (auto activation = photo_guest.dialogue.begin(); activation != photo_guest.dialogue.end();)
        {
            if (activation->sequence)
            {
                ++activation;
                continue;
            }
            if (activation->expires <= now)
            {
                activation = photo_guest.dialogue.erase(activation);
                continue;
            }
            if (photo_guest.pending.size() >= photo_queue_limit || photo_guest.serial == sequence_limit) break;
            const auto& quest = activation->quest;
            const auto key = known_name(quest.id);
            const auto* row = key ? quests.entries.find_value(active, *key) : nullptr;
            const auto step = row ? quests.step->GetPropertyValueInContainer(row) : 0;
            if (step <= 0 || step > quests.final->GetPropertyValueInContainer(row))
            {
                ++activation;
                continue;
            }
            const auto* source = journal::loaded_template(quests.type, quest.id, quest.table);
            if (!quests.same_definition(source, row))
            {
                activation = photo_guest.dialogue.erase(activation);
                continue;
            }
            photo_guest.pending.emplace_back(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}|{}|{}\n",
                dialogue_action, photo_guest.session, photo_guest.visit, photo_guest.scope, photo_guest.map,
                photo_guest.pawn, ++photo_guest.serial, quest.id, quest.table, step));
            activation->sequence = photo_guest.serial;
            ++activation;
        }
    }
}

void journal::observe_dialogue_choice(U::UWorld* world, bool host, std::span<DialogueQuest> offered)
{
    if (!U::IsInGameThreadRaw()) return;
    auto* save = dialogue_save(world, host);
    QuestMap quests;
    if (!save || !quests.bind(save)) return;
    auto& pending = host ? photo_host.dialogue : photo_guest.dialogue;
    auto* active = quests.entries.data(save);
    const auto now = std::chrono::steady_clock::now();
    auto* stock = stock_table(quests);
    if (!stock) return;
    std::erase_if(pending, [now](const auto& activation) { return !activation.sequence && activation.expires <= now; });
    for (auto& quest : offered)
    {
        if (pending.size() >= photo_queue_limit) break;
        const auto key = known_name(quest.id);
        if (!key || quests.entries.find_value(active, *key) ||
            std::ranges::any_of(pending, [&](const auto& entry) { return entry.quest.id == quest.id; })) continue;
        const auto* source = loaded_template(quests.type, quest.id, quest.table);
        if (!source) continue;
        if (source != stock->FindRowUnchecked(*key))
        {
            const auto step = quests.step->GetPropertyValueInContainer(source);
            if (step <= 0 || step > quests.final->GetPropertyValueInContainer(source)) continue;
            // The selected stock card carries a table handle, but its activation looks up
            // only the row name in the base table. Supply the row before the stock call.
            if (!insert_quest(quests, active, *key, source, step)) continue;
        }
        if (!host) pending.push_back({std::move(quest), now + dialogue_lifetime});
    }
}

void journal::arm_dialogue_effects(U::UWorld* world, bool host, U::UObject* card, DialogueEffects effects)
{
    if (host) effects.reputation.clear();
    if ((effects.flags.empty() && effects.reputation.empty() && !effects.scripted) ||
        !U::IsInGameThreadRaw() || !live(card) || !dialogue_save(world, host)) return;
    auto& active = host ? photo_host.effects : photo_guest.effects;
    if (active.channel >= 0 || active.script_channel >= 0) return;
    active = {card, std::move(effects), std::chrono::steady_clock::now() + dialogue_lifetime};
}

void journal::arm_dialogue_turnins(U::UWorld* world, U::UObject* card, std::vector<std::string> targets,
    std::vector<DialogueQuest> activations)
{
    if (!U::IsInGameThreadRaw() || !dialogue_save(world, false) || !live(card) || !turnins_fit(targets.size())) return;
    photo_guest.turnin = PhotoGuest::DialogueTurnIn{
        card, std::move(targets), std::move(activations), std::chrono::steady_clock::now() + dialogue_lifetime};
}

std::string_view journal::settle_dialogue(const census::Snapshot& host, std::uint64_t visit,
    std::string_view operation, std::string_view activation, U::AActor* guest)
{
    if (!U::IsInGameThreadRaw() || operation.size() != 32) return "stock_dialogue_scope_unavailable";
    if (activation.starts_with('!')) return settle_dialogue_effects(host, visit, operation, activation, guest);
    const auto first = activation.find('|');
    const auto second = first == activation.npos ? activation.npos : activation.find('|', first + 1);
    if (second == activation.npos) return "stock_dialogue_activation_invalid";
    const auto id = activation.substr(0, first);
    const auto path = activation.substr(first + 1, second - first - 1);
    const auto step = number(activation.substr(second + 1));
    if (!valid_id(id) || !valid_table_path(path) || !step || *step < 1) return "stock_dialogue_activation_invalid";
    auto* save = host_save(host);
    if (!save || photo_host.visit != visit || photo_host.save.Get() != save || photo_host.world.Get() != host.world)
        return "stock_dialogue_scope_unavailable";
    for (const auto& receipt : photo_host.dialogue_receipts)
        if (receipt.operation == operation) return receipt.body == activation ? receipt.replay : "stock_dialogue_operation_conflict";

    QuestMap quests;
    if (!quests.bind(save)) return "stock_dialogue_journal_unavailable";
    const void* source{};
    const auto template_status = resolve_reported_template(host.world, save, quests, id, path, source);
    if (template_status == TemplateStatus::pending) return "stock_dialogue_template_pending";
    if (template_status == TemplateStatus::scope_changed) return "stock_dialogue_scope_unavailable";
    if (template_status != TemplateStatus::ready) return "stock_dialogue_template_unavailable";
    if (host_save(host) != save) return "stock_dialogue_scope_unavailable";
    const auto key = known_name(id);
    if (!key || *step > quests.final->GetPropertyValueInContainer(source))
        return "stock_dialogue_template_unavailable";
    auto* active = quests.entries.data(save);
    std::string_view result = "already-applied";
    if (const auto* existing = quests.entries.find_value(active, *key))
    {
        if (!quests.same_definition(existing, source)) return "stock_dialogue_activation_conflict";
    }
    else
    {
        if (host_save(host) != save) return "stock_dialogue_journal_unavailable";
        const auto* row = insert_quest(quests, active, *key, source, *step);
        if (!row) return "stock_dialogue_journal_unavailable";
        if (quests.step->GetPropertyValueInContainer(row) != *step)
            return "stock_dialogue_result_unverified";
        result = "applied";
    }
    photo_host.dialogue_receipts.push_back({std::string{operation}, std::string{activation}});
    if (photo_host.dialogue_receipts.size() > photo_receipt_limit) photo_host.dialogue_receipts.pop_front();
    return result;
}
