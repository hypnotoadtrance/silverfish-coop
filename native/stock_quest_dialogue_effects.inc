    void queue_dialogue_mutation(std::string body)
    {
        if (!turnins_fit(1)) return;
        photo_guest.pending.emplace_back(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            dialogue_action, photo_guest.session, photo_guest.visit, photo_guest.scope, photo_guest.map,
            photo_guest.pawn, ++photo_guest.serial, body));
    }

    bool exact_narrative_callback(U::UFunction* function)
    {
        static const U::FName name{STR("Add_JournalEntry")};
        return function && function->GetFName() == name && function == find<U::UFunction>(add_narrative);
    }

    void begin_narrative_note(U::UObject* instance, U::UFunction* function, int channel)
    {
        if (photo_guest.session.empty() || photo_guest.narrative_channel >= 0 || !exact_narrative_callback(function) ||
            !turnins_fit(1)) return;
        auto* world = U::Cast<U::UWorld>(photo_guest.world.Get());
        if (instance == object(world, STR("OwningGameInstance")) && dialogue_save(world, false))
            photo_guest.narrative_channel = channel;
    }

    void complete_narrative_note(U::UObject* instance, U::UFunction* function, const void* parameters, int channel, bool ran)
    {
        if (photo_guest.narrative_channel != channel || !exact_narrative_callback(function)) return;
        photo_guest.narrative_channel = -1;
        if (!ran || !parameters || !turnins_fit(1)) return;
        auto* world = U::Cast<U::UWorld>(photo_guest.world.Get());
        auto* save = dialogue_save(world, false);
        NarrativeRow schema;
        if (!save || instance != object(world, STR("OwningGameInstance")) || !schema.bind()) return;
        auto* entry = narrative_parameter(instance, function, schema);
        if (!entry || schema.sections(parameters) < 2) return;
        if (auto code = schema.encode(parameters))
            queue_dialogue_mutation("!note|" + *code);
    }

    std::string_view settle_narrative_note(U::UWorld* world, U::UObject* save, std::string_view code)
    {
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* function = find<U::UFunction>(add_narrative);
        NarrativeJournal journal;
        if (!live(instance) || !journal.bind(save)) return "stock_dialogue_journal_unavailable";
        auto* entry = narrative_parameter(instance, function, journal.schema);
        if (!entry) return "stock_dialogue_journal_unavailable";
        PropertyValue arguments{entry->AllocateAndInitializeValue(), {entry}};
        if (!arguments || !journal.schema.write(arguments.get(), code, 2, nullptr, true))
            return "stock_dialogue_journal_invalid";
        if (current_photo_host_save(world) != save || !journal.bind(save) ||
            instance != object(world, STR("OwningGameInstance")))
            return "stock_dialogue_journal_unavailable";
        const auto previous = journal.copy();
        if (!previous) return "stock_dialogue_journal_unavailable";

        // Stock appends a section or adds a page and sends the normal journal notice.
        try
        {
            instance->ProcessEvent(function, arguments.get());
            if (current_photo_host_save(world) == save && journal.bind(save) && journal.capture()) return "applied";
        }
        catch (const std::exception&) {}
        return current_photo_host_save(world) == save && journal.restore(previous)
            ? "stock_dialogue_journal_unavailable" : "stock_dialogue_journal_unverified";
    }

    enum class DialogueEffect { none, flags, reputation };

    DialogueEffect dialogue_callback(U::UFunction* function)
    {
        if (!function) return DialogueEffect::none;
        static const U::FName flags{STR("SaveFlags")};
        static const U::FName reputation{STR("ReputationGain")};
        const auto name = function->GetFName();
        if (name == flags && function == find<U::UFunction>(STR(
            "/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C:SaveFlags")))
            return DialogueEffect::flags;
        if (name == reputation && function == find<U::UFunction>(STR(
            "/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C:ReputationGain")))
            return DialogueEffect::reputation;
        return DialogueEffect::none;
    }

    void begin_dialogue_effects(U::UObject* card, U::UFunction* function, int channel)
    {
        auto& active = photo_guest.session.empty() ? photo_host.effects : photo_guest.effects;
        if (active.channel >= 0 || !card || active.card.Get() != card) return;
        if (active.expires <= std::chrono::steady_clock::now())
        {
            active = {};
            return;
        }
        const auto effect = dialogue_callback(function);
        if ((effect == DialogueEffect::flags && !active.effects.flags.empty()) ||
            (effect == DialogueEffect::reputation && !active.effects.reputation.empty()))
            active.channel = channel;
    }

    void complete_dialogue_effects(U::UObject* card, U::UFunction* function, int channel, bool ran)
    {
        const bool host = photo_guest.session.empty();
        auto& active = host ? photo_host.effects : photo_guest.effects;
        if (active.channel != channel || !card || active.card.Get() != card) return;
        const auto effect = dialogue_callback(function);
        if (effect == DialogueEffect::none) return;
        active.channel = -1;
        auto flags = effect == DialogueEffect::flags ? std::exchange(active.effects.flags, {}) :
            std::vector<journal::DialogueFlag>{};
        auto rep = effect == DialogueEffect::reputation ? std::exchange(active.effects.reputation, {}) :
            std::vector<journal::DialogueReputation>{};
        if (active.effects.flags.empty() && active.effects.reputation.empty() && !active.effects.scripted) active = {};
        if (!ran || (flags.empty() && rep.empty())) return;
        auto* world = U::Cast<U::UWorld>(host ? photo_host.world.Get() : photo_guest.world.Get());
        auto* save = dialogue_save(world, host);
        if (!save) return;

        if (host)
        {
            DialogueFlagMap map;
            if (map.bind(save))
                if (const auto replacement = map.stage(flags, FlagUpdate::observe))
                    map.commit(replacement);
            return;
        }

        if (!turnins_fit(1)) return;
        // Only report flags that stock actually applied or that already meet its authored level.
        if (!flags.empty())
        {
            DialogueFlagMap map;
            if (!map.bind(save)) return;
            std::erase_if(flags, [&](const auto& flag) {
                const U::FName key{RC::to_wstring(flag.name).c_str(), U::FNAME_Find};
                return map.read(key).value_or(0) < flag.points.value_or(0);
            });
            if (flags.empty()) return;
        }
        std::string body = flags.empty() ? "!rep|" : "!flags|";
        const auto append = [&](std::string_view key, int value) {
            if (body.back() != '|') body.push_back(',');
            body.append(key).append(":").append(std::to_string(value));
        };
        for (const auto& flag : flags) append(flag.name, *flag.points);
        for (auto row : rep) append(std::to_string(row.faction), row.adjustment);
        queue_dialogue_mutation(std::move(body));
    }

#include "stock_scripted_dialogue.inc"

    std::string_view settle_quest_trigger(U::UWorld* world, U::UObject* save, std::string_view body);
    std::string_view settle_scripted_aggression(U::UWorld* world, U::AActor* initiator, std::string_view path);

    std::optional<journal::DialogueEffects> read_dialogue_effects(std::string_view body, FlagUpdate& update)
    {
        const auto divider = body.find('|');
        const auto kind = body.substr(0, divider);
        const bool flags = kind == "!flags" || kind == "!flagset" || kind == "!flagadd";
        if (divider == body.npos || (!flags && kind != "!rep") || body.size() > 896) return {};
        update = kind == "!flagset" ? FlagUpdate::replace : kind == "!flagadd" ? FlagUpdate::add : FlagUpdate::settle;
        const auto values = body.substr(divider + 1);
        if (values.empty()) return {};
        journal::DialogueEffects result;
        for (const auto raw : std::views::split(values, ','))
        {
            if (result.flags.size() + result.reputation.size() == journal::dialogue_effect_limit) return {};
            const std::string_view row{raw.begin(), raw.end()};
            if (flags)
            {
                auto item = parse_dialogue_flag(row, ':', false);
                if (!item) return {};
                result.flags.emplace_back(std::move(*item));
                continue;
            }
            const auto cut = row.find(':');
            if (cut == row.npos) return {};
            const auto faction = number(row.substr(0, cut));
            const auto value = number(row.substr(cut + 1));
            if (!faction || !std::in_range<std::uint8_t>(*faction) || !value || !*value ||
                std::to_string(*faction) != row.substr(0, cut) || std::to_string(*value) != row.substr(cut + 1) ||
                std::ranges::find(result.reputation, static_cast<unsigned>(*faction), &journal::DialogueReputation::faction)
                    != result.reputation.end()) return {};
            result.reputation.push_back({static_cast<unsigned>(*faction), *value});
        }
        return result;
    }

    std::string_view settle_dialogue_effects(const census::Snapshot& host, std::uint64_t visit,
        std::string_view operation, std::string_view body, U::AActor* guest)
    {
        auto* save = host_save(host);
        if (!save || photo_host.visit != visit || current_photo_host_save(host.world) != save)
            return "stock_dialogue_scope_unavailable";
        for (const auto& receipt : photo_host.dialogue_receipts)
            if (receipt.operation == operation) return receipt.body == body ? receipt.replay : "stock_dialogue_operation_conflict";

        const bool aggression = body.starts_with("!aggro|");
        if (aggression || body.starts_with("!step|"))
        {
            constexpr std::string_view pending = "stock_dialogue_scope_unavailable";
            photo_host.dialogue_receipts.push_back({std::string{operation}, std::string{body}, pending});
            constexpr std::string_view unverified = "stock_dialogue_trigger_unverified";
            auto result = aggression ? unverified : "stock_dialogue_trigger_unavailable";
            try
            {
                result = aggression ? settle_scripted_aggression(host.world, guest, body.substr(7)) :
                    settle_quest_trigger(host.world, save, body.substr(6));
            }
            catch (const std::exception&) {}
            if (photo_host.visit != visit || photo_host.world.Get() != host.world ||
                photo_host.save.Get() != save) return pending;
            const auto reserved = std::ranges::find(photo_host.dialogue_receipts, operation, &PhotoHost::DialogueReceipt::operation);
            if (reserved == photo_host.dialogue_receipts.end()) return pending;
            if (result == unverified) reserved->replay = result;
            else if (result == "applied" || result == "already-applied") reserved->replay = "already-applied";
            else photo_host.dialogue_receipts.erase(reserved);
            if (photo_host.dialogue_receipts.size() > photo_receipt_limit) photo_host.dialogue_receipts.pop_front();
            return result;
        }

        if (body.starts_with("!note|"))
        {
            photo_host.dialogue_receipts.push_back({std::string{operation}, std::string{body}});
            auto& receipt = photo_host.dialogue_receipts.back();
            receipt.replay = "stock_dialogue_journal_unverified";
            const auto outcome = settle_narrative_note(host.world, save, body.substr(6));
            if (outcome != receipt.replay && outcome != "applied") photo_host.dialogue_receipts.pop_back();
            else if (outcome == "applied") receipt.replay = "already-applied";
            if (photo_host.dialogue_receipts.size() > photo_receipt_limit) photo_host.dialogue_receipts.pop_front();
            return outcome;
        }
        FlagUpdate update = FlagUpdate::settle;
        const auto request = read_dialogue_effects(body, update);
        if (!request) return "stock_dialogue_effects_invalid";
        DialogueFlagMap flags;
        if (!flags.bind(save)) return "stock_dialogue_flags_unavailable";
        // Reserve the receipt before applying an operation that can change reputation relatively.
        photo_host.dialogue_receipts.push_back({std::string{operation}, std::string{body}});
        bool applied = false;
        bool can_retry = true;
        try
        {
            if (!request->flags.empty())
            {
                const auto replacement = flags.stage(request->flags, update);
                applied = replacement && flags.commit(replacement);
            }
            else if (const auto before = flags.copy())
            {
                try
                {
                    applied = silverfish::stock_board_contract::apply_dialogue_reputation(host.world,
                        host.pawns.front().actor, save, request->reputation);
                }
                catch (const std::exception&) {}
                if (!applied) can_retry = current_photo_host_save(host.world) == save && flags.restore(before);
            }
        }
        catch (const std::exception&) {}
        if (!applied && can_retry)
        {
            photo_host.dialogue_receipts.pop_back();
            return "stock_dialogue_effects_unavailable";
        }
        if (!applied) photo_host.dialogue_receipts.back().replay = "stock_dialogue_effects_unverified";
        if (photo_host.dialogue_receipts.size() > photo_receipt_limit) photo_host.dialogue_receipts.pop_front();
        return applied ? "applied" : "stock_dialogue_effects_unverified";
    }
