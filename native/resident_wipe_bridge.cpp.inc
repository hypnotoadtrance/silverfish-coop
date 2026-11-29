namespace wipe_inventory = silverfish::native_resident_wipe_inventory;
    namespace wipe_chooser = silverfish::inventory_wipe;
    namespace wipe_rest = silverfish::native_stock_rest;

    struct ResidentWipeSeat
    {
        RC::Unreal::FWeakObjectPtr pawn, save;
        std::string owner;
        wipe_inventory::Capture capture;
        std::shared_ptr<const wipe_inventory::Plan> plan;
    };

    struct ResidentWipe
    {
        RC::Unreal::FWeakObjectPtr world;
        std::string scope, visit, map, identifier;
        std::vector<ResidentWipeSeat> seats;
        std::optional<wipe_rest::RecoveryAnchor> rest;
        std::vector<wipe_rest::RecoveryPlacement> placements;
        std::string guest_receipt;

        bool matches(const party_view::Target& target, std::string_view wipe) const
        {
            return world.Get() == target.world && scope == target.scope && visit == target.visit &&
                map == target.map && identifier == wipe;
        }
    };

    std::optional<ResidentWipe> resident_wipe;

    void clear_resident_wipe()
    {
        if (wipe_chooser::clear_chooser()) resident_wipe.reset();
    }

    template <std::size_t Size>
    std::optional<std::array<std::string_view, Size>> wipe_parts(std::string_view text, char separator)
    {
        std::array<std::string_view, Size> result;
        for (auto& field : result)
        {
            const auto end = text.find(separator);
            field = text.substr(0, end);
            if (field.empty() || (end == text.npos) != (&field == &result.back())) return {};
            if (end != text.npos) text.remove_prefix(end + 1);
        }
        return result;
    }

    bool wipe_guid(std::string_view text)
    {
        return text.size() == 32 && text.find_first_not_of('0') != text.npos && std::ranges::all_of(text, [](char letter) {
            return (letter >= '0' && letter <= '9') || (letter >= 'A' && letter <= 'F');
        });
    }

    std::optional<std::vector<std::string_view>> wipe_selection(std::string_view text)
    {
        std::vector<std::string_view> guids;
        if (text == "-") return guids;
        while (true)
        {
            const auto end = text.find(',');
            auto guid = text.substr(0, end);
            if (guids.size() == 10 || !wipe_guid(guid) || std::ranges::find(guids, guid) != guids.end()) return {};
            guids.push_back(guid);
            if (end == text.npos) return guids;
            text.remove_prefix(end + 1);
        }
    }

    wipe_chooser::KeepPolicy wipe_policy(std::string_view policy)
    {
        if (policy == "locked") return wipe_chooser::KeepPolicy::locked;
        if (policy == "excluded") return wipe_chooser::KeepPolicy::excluded;
        return wipe_chooser::KeepPolicy::selectable;
    }

    struct WipeReply
    {
        std::string_view outcome, reason;
        std::string body;
    };

    WipeReply wipe_error(std::string_view reason)
    {
        return {"error", reason.empty() ? "native_wipe_unverified" : reason, {}};
    }

    WipeReply inspect_resident_wipe(const party_view::Target& target)
    {
        namespace host = silverfish::native_host_resume;
        const auto observed = host::observe_ordinary(target.world, std::nullopt);
        if (target.seat != party_view::Seat::host || !observed) return wipe_error("native_wipe_rest_scope_unavailable");
        std::string_view refusal;
        const auto anchor = wipe_rest::inspect_recovery(*observed, &refusal);
        if (!anchor) return wipe_error(refusal);
        resident_wipe->rest = *anchor;
        const auto& rules = anchor->rules;
        std::string proof;
        append_loot_columns(proof, {rules.extraction ? std::to_string(rules.keep_slots) : "-",
            rules.drop_bone_pile ? "1" : "0", rules.lose_slot_per_death ? "1" : "0"});
        return {"inspected", "-", std::move(proof)};
    }


    std::string wipe_recovery_receipt(const ResidentWipe& wipe)
    {
        const auto& rest = *wipe.rest;
        const auto& pos = rest.position;
        const auto& rot = rest.rotation;
        std::string rows;
        append_loot_columns(rows, {"rest", rest.actor, rest.placement, rest.bed.empty() ? "-" : rest.bed,
            std::to_string(pos[0]), std::to_string(pos[1]), std::to_string(pos[2]),
            std::to_string(rot[0]), std::to_string(rot[1]), std::to_string(rot[2]),
            rest.rules.extraction ? "1" : "0", rest.rules.drop_bone_pile ? "1" : "0",
            rest.rules.lose_slot_per_death ? "1" : "0", std::to_string(rest.rules.keep_slots)});
        for (const auto& placement : wipe.placements)
            append_loot_columns(rows, {"member", placement.character, placement.pawn,
                std::to_string(placement.position[0]), std::to_string(placement.position[1]),
                std::to_string(placement.position[2]), std::to_string(placement.health)});
        return rows;
    }

    WipeReply recover_resident_host_wipe(const party_view::Target& target)
    {
        namespace host = silverfish::native_host_resume;
        auto& wipe = *resident_wipe;
        if (!wipe.rest) return wipe_error("native_wipe_rest_unavailable");
        if (!wipe.placements.empty()) return {"recovered", "-", wipe_recovery_receipt(wipe)};
        const auto observation = host::observe_ordinary(target.world, std::nullopt);
        if (!observation) return wipe_error("native_wipe_rest_unavailable");
        std::vector<wipe_rest::RecoveryMember> members;
        std::vector<wipe_inventory::OwnerCommit> plans;
        const auto add = [&](const ResidentWipeSeat& seat) {
            auto* pawn = seat.pawn.Get();
            if (!pawn || !seat.plan) return false;
            const auto scope = resident_party_host_target(target.world, target.map, target.scope, target.visit,
                seat.owner, RC::to_utf8_string(pawn->GetFullName()));
            if (!scope || scope->save != seat.save.Get()) return false;
            plans.push_back({*scope, seat.plan});
            return true;
        };
        auto local = std::ranges::find(wipe.seats, "host", &ResidentWipeSeat::owner);
        if (local == wipe.seats.end() || !add(*local)) return wipe_error("native_wipe_host_plan_unavailable");
        for (const auto& seat : wipe.seats)
            if (&seat != &*local && !add(seat)) return wipe_error("native_wipe_guest_plan_unavailable");
        std::vector<std::string> names;
        names.reserve(plans.size());
        for (const auto& plan : plans) names.push_back(RC::to_utf8_string(plan.target.pawn->GetFullName()));
        members.push_back({"host", names.front()});
        for (std::size_t index = 1; index < plans.size(); ++index)
        {
            const auto owner = std::ranges::find_if(wipe.seats, [&](const auto& seat) {
                return seat.pawn.Get() == plans[index].target.pawn;
            });
            members.push_back({owner->owner, names[index]});
        }

        const auto preflight = wipe_rest::recover_same_map(*observation, *wipe.rest, members, true);
        if (preflight.outcome != wipe_rest::Outcome::inspected) return wipe_error(preflight.reason);
        const auto committed = wipe_inventory::commit(plans);
        if (!committed.applied) return wipe_error(committed.reason);
        auto recovery = wipe_rest::recover_same_map(*observation, *wipe.rest, members);
        if (recovery.outcome != wipe_rest::Outcome::applied) return wipe_error(recovery.reason);
        wipe.placements = std::move(recovery.placements);
        return {"recovered", "-", wipe_recovery_receipt(wipe)};
    }

    WipeReply recover_resident_guest_wipe(const party_view::Target& target, std::string_view owner,
        std::string_view argument)
    {
        auto& wipe = *resident_wipe;
        if (!wipe.guest_receipt.empty())
            return wipe.guest_receipt == argument ? WipeReply{"applied", "-", {}} : wipe_error("native_wipe_recovery_changed");
        const auto fields = wipe_parts<18>(argument, '|');
        if (!fields) return wipe_error("native_wipe_recovery_arguments");
        const auto& f = *fields;
        const auto slots = unsigned_field(f[12]);
        const auto bit = [](std::string_view text) { return text == "1" || text == "0"; };
        if (!bit(f[9]) || !bit(f[10]) || !bit(f[11]) || !slots || *slots > 10 || f[13] != owner)
            return wipe_error("native_wipe_recovery_arguments");
        std::array<double, 6> anchor{};
        std::array<double, 4> vitals{};
        for (std::size_t index = 0; index < anchor.size(); ++index)
        {
            const auto value = title_number<double>(f[3 + index]);
            if (!value || !std::isfinite(*value) || std::abs(*value) > 1.e8)
                return wipe_error("native_wipe_recovery_anchor");
            anchor[index] = *value;
        }
        for (std::size_t index = 0; index < vitals.size(); ++index)
        {
            const auto value = title_number<double>(f[14 + index]);
            if (!value || !std::isfinite(*value) || std::abs(*value) > 1.e8)
                return wipe_error("native_wipe_recovery_position");
            vitals[index] = *value;
        }
        if (vitals[3] <= 0. || vitals[3] > 1.e6 || wipe.seats.size() != 1 || !wipe.seats.front().plan)
            return wipe_error("native_wipe_recovery_plan_unavailable");

        const wipe_rest::RecoveryAnchor rest{std::string(target.map), f[2] == "-" ? "" : std::string(f[2]),
            std::string(f[0]), std::string(f[1]), {anchor[0], anchor[1], anchor[2]}, {anchor[3], anchor[4], anchor[5]},
            {f[9] == "1", f[10] == "1", f[11] == "1", static_cast<int>(*slots)}};
        const wipe_rest::RecoveryPlacement placement{std::string(f[13]),
            RC::to_utf8_string(target.pawn->GetFullName()), {vitals[0], vitals[1], vitals[2]}, vitals[3]};
        const auto preflight = wipe_rest::recover_local(target, rest, placement, true);
        if (preflight.outcome != wipe_rest::Outcome::inspected) return wipe_error(preflight.reason);
        const std::array plans{wipe_inventory::OwnerCommit{target, wipe.seats.front().plan}};
        const auto committed = wipe_inventory::commit(plans);
        if (!committed.applied) return wipe_error(committed.reason);
        const auto recovery = wipe_rest::recover_local(target, rest, placement);
        if (recovery.outcome != wipe_rest::Outcome::applied) return wipe_error(recovery.reason);
        const auto standing = party_view::project(target, party_view::State::standing, placement.health);
        if (!standing.view || !standing.view->revived) return wipe_error(standing.reason);
        wipe.guest_receipt = argument;
        return {"applied", "-", {}};
    }

    WipeReply project_resident_wipe(const party_view::Target& target, std::string_view wipe,
        std::string_view owner, std::string_view verb, std::string_view argument)
    {
        const bool binding_start = verb == "capture" || verb == "inspect";
        if (resident_wipe && !resident_wipe->matches(target, wipe))
        {
            if (resident_wipe->world.Get() == target.world && resident_wipe->scope == target.scope &&
                resident_wipe->visit == target.visit) return wipe_error("native_wipe_already_open");
            clear_resident_wipe();
            if (resident_wipe) return wipe_error("native_wipe_prior_chooser_open");
        }
        if (!resident_wipe)
        {
            if (verb == "close") return {"applied", "-", {}};
            if (!binding_start || argument != "-") return wipe_error("native_wipe_binding_unavailable");
            resident_wipe = ResidentWipe{target.world, std::string(target.scope), std::string(target.visit),
                std::string(target.map), std::string(wipe), {}, {}, {}, {}};
        }
        if (verb == "close" && argument == "-" && target.seat != party_view::Seat::host_guest)
        {
            clear_resident_wipe();
            return resident_wipe ? wipe_error("native_wipe_chooser_close_unverified") : WipeReply{"applied", "-", {}};
        }

        if (verb == "recover")
        {
            if (target.seat == party_view::Seat::host && argument == "-") return recover_resident_host_wipe(target);
            if (target.seat == party_view::Seat::guest) return recover_resident_guest_wipe(target, owner, argument);
            return wipe_error("native_wipe_recovery_owner_unavailable");
        }
        if (!party_view::downed(target)) return wipe_error("native_wipe_owner_not_downed");
        if (verb == "inspect" && argument == "-") return inspect_resident_wipe(target);

        auto& seats = resident_wipe->seats;
        auto seat = std::ranges::find(seats, owner, &ResidentWipeSeat::owner);
        if (seat != seats.end() && (seat->pawn.Get() != target.pawn || seat->save.Get() != target.save))
            return wipe_error("native_wipe_owner_changed");
        if (verb == "capture" && argument == "-")
        {
            if (seat == seats.end())
            {
                if (seats.size() >= observation::host_roster_limit + 1) return wipe_error("native_wipe_capacity");
                auto capture = wipe_inventory::capture(target);
                if (!capture.frozen) return wipe_error(capture.reason);
                seats.push_back({target.pawn, target.save, std::string(owner), std::move(capture), {}});
                seat = std::prev(seats.end());
            }
            std::string rows;
            for (const auto& item : seat->capture.items)
                append_loot_columns(rows, {item.guid, wipe_inventory::selection_policy(item)});
            return {"captured", "-", std::move(rows)};
        }
        if (seat == seats.end()) return wipe_error("native_wipe_owner_unavailable");
        if (verb == "prepare")
        {
            const auto fields = wipe_parts<4>(argument, '|');
            if (!fields) return wipe_error("native_wipe_invalid_plan");
            const auto slots = unsigned_field((*fields)[0]);
            const auto guids = wipe_selection((*fields)[3]);
            const auto bit = [](std::string_view text) { return text == "1" || text == "0"; };
            if (((*fields)[0] != "-" && (!slots || *slots < 0 || *slots > 10)) ||
                !bit((*fields)[1]) || !bit((*fields)[2]) || !guids) return wipe_error("native_wipe_invalid_plan");
            const wipe_inventory::Rules rules{slots ? std::optional<int>(static_cast<int>(*slots)) : std::nullopt,
                (*fields)[1] == "1", (*fields)[2] == "1"};
            auto prepared = wipe_inventory::prepare(seat->capture.frozen, rules, *guids);
            if (!prepared.plan) return wipe_error(prepared.reason);
            seat->plan = std::move(prepared.plan);
            return {"applied", "-", {}};
        }
        if (target.seat == party_view::Seat::host_guest) return wipe_error("native_wipe_chooser_owner_unavailable");
        if (verb == "show")
        {
            const auto fields = wipe_parts<2>(argument, '|');
            if (!fields) return wipe_error("native_wipe_invalid_chooser");
            const auto limit = unsigned_field((*fields)[0]);
            const auto chosen = (*fields)[1] == "pending" ? std::nullopt : wipe_selection((*fields)[1]);
            if (!limit || *limit < 0 || *limit > 10 || ((*fields)[1] != "pending" && !chosen))
                return wipe_error("native_wipe_invalid_chooser");
            std::vector<wipe_chooser::ChooserItem> items;
            items.reserve(seat->capture.items.size());
            for (const auto& item : seat->capture.items)
                items.push_back({item.guid, item.source, item.class_path, item.index, item.quantity,
                    item.stackable, wipe_policy(wipe_inventory::selection_policy(item))});
            const auto result = wipe_chooser::show_chooser(target, {wipe, owner, static_cast<int>(*limit), items,
                chosen ? std::optional<std::span<const std::string_view>>(*chosen) : std::nullopt});
            return result.visible ? WipeReply{"applied", "-", {}} : wipe_error(result.reason);
        }
        if (verb == "poll" && argument == "-")
        {
            const auto selected = wipe_chooser::chooser_submission(target, wipe);
            if (!selected) return {"waiting", "-", {}};
            std::string values;
            for (const auto& guid : selected->guids)
            {
                if (!values.empty()) values.push_back(',');
                values.append(guid);
            }
            std::string receipt;
            append_loot_columns(receipt, {std::to_string(selected->sequence), values.empty() ? "-" : values});
            return {"selected", "-", std::move(receipt)};
        }
        if (verb == "ack")
        {
            const auto fields = wipe_parts<2>(argument, '|');
            const auto sequence = fields ? unsigned_field((*fields)[0]) : std::nullopt;
            if (!sequence || *sequence <= 0 || *sequence >= (1ll << 53) ||
                ((*fields)[1] != "0" && (*fields)[1] != "1")) return wipe_error("native_wipe_invalid_ack");
            if (!wipe_chooser::chooser_result(target, wipe, *sequence, (*fields)[1] == "1"))
                return wipe_error("native_wipe_chooser_changed");
            return {"applied", "-", {}};
        }
        return wipe_error("native_wipe_invalid_command");
    }

    void dispatch_resident_wipe(std::int64_t ticket, NativeCommand action,
        std::span<const std::string_view> fields, RC::Unreal::UEngine* engine)
    {
        if (!claim_native_command(ticket, action, fields.size() == wipe_fields)) return;
        const auto id = fields[7], verb = fields[8], argument = fields[9];
        const bool host = action == NativeCommand::resident_wipe_host;
        WipeReply result = wipe_error("native_wipe_scope_unavailable");
        if (resident_wipe_enabled() && native_scope_id(id))
        {
            auto* world = silverfish::native_title_startup::command_world(engine);
            const auto target = world ? (host ? resident_party_host_target(world, fields[2], fields[3], fields[4], fields[5], fields[6]) :
                resident_party_guest_target(world, fields[2], fields[3], fields[4], fields[5], fields[6])) : std::nullopt;
            if (target && (host || native_scope_id(target->scope)))
            {
                const std::string guest_owner = host ? std::string{} :
                    std::string{target->scope.substr(0, 8)} + '-' + std::string{target->scope.substr(8, 4)} + '-' +
                    std::string{target->scope.substr(12, 4)} + '-' + std::string{target->scope.substr(16, 4)} + '-' +
                    std::string{target->scope.substr(20)};
                try { result = project_resident_wipe(*target, id, host ? fields[5] : guest_owner, verb, argument); }
                catch (const std::exception&) { result = wipe_error("native_wipe_native_failure"); }
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-wipe-reply", "1", fields[0], fields[1], id, verb,
            result.outcome, result.reason});
        reply.append(result.body);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }
