namespace wipe_inventory = silverfish::native_resident_wipe_inventory;
    namespace wipe_chooser = silverfish::inventory_wipe;
    namespace wipe_rest = silverfish::native_stock_rest;

    struct ResidentWipeSeat
    {
        RC::Unreal::FWeakObjectPtr pawn, save;
        std::string owner;
        wipe_inventory::Capture capture;
        std::shared_ptr<const wipe_inventory::Plan> plan;
        std::string prepare_argument, prepare_receipt, bag_slot;
    };

    struct ResidentWipe
    {
        RC::Unreal::FWeakObjectPtr world;
        std::string scope, visit, map, identifier;
        std::vector<ResidentWipeSeat> seats;
        std::optional<wipe_rest::RecoveryAnchor> rest;
        std::vector<wipe_rest::RecoveryPlacement> placements;
        std::string guest_receipt;
        std::optional<wipe_rest::RecoveryRoute> route;
        std::vector<std::pair<std::string, double>> departure_vitals;
        std::string departure_argument;
        bool inventory_committed{};

        bool matches(const party_view::Target& target, std::string_view wipe) const
        {
            return world.Get() == target.world && scope == target.scope && visit == target.visit &&
                map == target.map && identifier == wipe;
        }
    };

    std::optional<ResidentWipe> resident_wipe;

    bool release_uncommitted_wipe_bag(const ResidentWipe& wipe, const ResidentWipeSeat& seat)
    {
        if (seat.bag_slot.empty()) return true;
        const auto entry = find_resident_escrow(seat.bag_slot);
        if (entry == resident_escrows.end() || !entry->bag || entry->scope != wipe.scope ||
            entry->character != seat.owner || entry->save.Get() != wipe_inventory::prepared_bag(seat.plan) ||
            !silverfish::native_save_scope::reference_detached_guest_save(entry->instance.Get(), entry->save.Get(), false))
            return false;
        resident_escrows.erase(entry);
        return true;
    }

    void clear_resident_wipe()
    {
        if (!wipe_chooser::clear_chooser()) return;
        if (resident_wipe && !resident_wipe->inventory_committed)
            for (const auto& seat : resident_wipe->seats)
                release_uncommitted_wipe_bag(*resident_wipe, seat);
        resident_wipe.reset();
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

    std::string wipe_decimal(double value)
    {
        std::array<char, 32> digits{};
        const auto [end, error] = std::to_chars(digits.data(), digits.data() + digits.size(), value,
            std::chars_format::general, std::numeric_limits<double>::max_digits10);
        return error == std::errc{} ? std::string(digits.data(), end) : "-";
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

        const auto route = wipe_rest::inspect_recovery_route(*observed, &refusal);
        if (!route) return wipe_error(refusal);
        const bool crossing = route->destination != route->source;
        if (!crossing)
        {
            const auto anchor = wipe_rest::inspect_recovery(*observed, &refusal);
            if (!anchor) return wipe_error(refusal);
            resident_wipe->rest = *anchor;
        }
        resident_wipe->route = *route;
        const auto& rules = route->rules;
        std::string proof;
        append_loot_columns(proof, {rules.extraction ? std::to_string(rules.keep_slots) : "-",
            rules.drop_bone_pile ? "1" : "0", rules.lose_slot_per_death ? "1" : "0"});
        if (crossing)
            append_loot_columns(proof, {route->destination, route->bed.empty() ? "-" : route->bed,
                route->default_start ? "1" : "0", std::to_string(rules.keep_slots)});
        return {"inspected", "-", std::move(proof)};
    }


    void append_wipe_anchor(std::string& rows, const wipe_rest::RecoveryAnchor& rest)
    {
        const auto& pos = rest.position;
        const auto& rot = rest.rotation;
        append_loot_columns(rows, {"rest", rest.actor, rest.placement, rest.bed.empty() ? "-" : rest.bed,
            wipe_decimal(pos[0]), wipe_decimal(pos[1]), wipe_decimal(pos[2]),
            wipe_decimal(rot[0]), wipe_decimal(rot[1]), wipe_decimal(rot[2]),
            rest.rules.extraction ? "1" : "0", rest.rules.drop_bone_pile ? "1" : "0",
            rest.rules.lose_slot_per_death ? "1" : "0", std::to_string(rest.rules.keep_slots)});
    }

    void append_wipe_arrival(std::string& frame, const silverfish::native_host_resume::OrdinaryObservation& observed)
    {
        if (!observed.recovery_anchor || !native_scope_id(observed.recovery_wipe)) return;
        std::string row;
        append_wipe_anchor(row, *observed.recovery_anchor);
        frame.append("native-resident-wipe-arrival\t").append(observed.recovery_wipe).append("\t")
            .append(observed.map).append("\t").append(row.substr(5));
    }

    std::string wipe_recovery_receipt(const ResidentWipe& wipe)
    {
        std::string rows;
        append_wipe_anchor(rows, *wipe.rest);
        for (const auto& placement : wipe.placements)
            append_loot_columns(rows, {"member", placement.character, placement.pawn,
                wipe_decimal(placement.position[0]), wipe_decimal(placement.position[1]),
                wipe_decimal(placement.position[2]), wipe_decimal(placement.health)});
        return rows;
    }

    RC::Unreal::UObject* admitted_wipe_bag(const party_view::Target& target, const ResidentWipeSeat& seat)
    {
        auto* bag = wipe_inventory::prepared_bag(seat.plan);
        if (!bag || target.seat == party_view::Seat::guest) return bag;
        const auto entry = find_resident_escrow(seat.bag_slot);
        if (entry == resident_escrows.end() || !entry->bag || !entry->adopted ||
            entry->scope != target.scope || entry->stock.Get() != target.canonical_save ||
            entry->world.Get() != target.world || entry->save.Get() != bag || entry->character != seat.owner)
            return nullptr;
        return bag;
    }

    WipeReply recover_resident_host_wipe(const party_view::Target& target)
    {
        namespace host = silverfish::native_host_resume;
        auto& wipe = *resident_wipe;
        if (!wipe.rest) return wipe_error("native_wipe_rest_unavailable");
        if (!wipe.placements.empty()) return {"recovered", "-", wipe_recovery_receipt(wipe)};
        if (wipe.inventory_committed) return wipe_error("mutation_unverified_native_wipe_recovery");
        const auto observation = host::observe_ordinary(target.world, std::nullopt);
        if (!observation) return wipe_error("native_wipe_rest_unavailable");
        if (wipe.route && wipe.route->bed.starts_with("/") && wipe.rest->placement != "fallback_start" &&
            wipe_rest::inspect_recovery_route(*observation) == wipe.route)
        {
            const auto refreshed = wipe_rest::inspect_recovery(*observation);
            if (refreshed && refreshed->placement == "fallback_start") wipe.rest = *refreshed;
        }
        std::vector<wipe_rest::RecoveryMember> members;
        std::vector<wipe_inventory::OwnerCommit> plans;
        const auto add = [&](const ResidentWipeSeat& seat) {
            auto* pawn = seat.pawn.Get();
            if (!pawn || !seat.plan) return false;
            const auto scope = resident_party_host_target(target.world, target.map, target.scope, target.visit,
                seat.owner, RC::to_utf8_string(pawn->GetFullName()));
            if (!scope || scope->save != seat.save.Get()) return false;
            plans.push_back({*scope, seat.plan, admitted_wipe_bag(*scope, seat)});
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
        if (!wipe_rest::settle_wipe_retention(target, wipe.rest->rules, true))
            return wipe_error("native_wipe_retention_plan_changed");
        const auto committed = wipe_inventory::commit(plans);
        if (!committed.applied)
        {
            wipe.inventory_committed = committed.reason.starts_with("mutation_unverified_");
            return wipe_error(committed.reason);
        }
        wipe.inventory_committed = true;
        auto recovery = wipe_rest::recover_same_map(*observation, *wipe.rest, members);
        if (recovery.outcome != wipe_rest::Outcome::applied) return wipe_error(recovery.reason);
        if (!wipe_rest::settle_wipe_retention(target, wipe.rest->rules))
            return wipe_error("mutation_unverified_native_wipe_retention");
        wipe.placements = std::move(recovery.placements);
        return {"recovered", "-", wipe_recovery_receipt(wipe)};
    }

    std::optional<std::pair<wipe_rest::RecoveryAnchor, wipe_rest::RecoveryPlacement>> read_wipe_placement(
        const party_view::Target& target, std::string_view owner, std::span<const std::string_view, 18> f)
    {
        const auto slots = unsigned_field(f[12]);
        const auto bit = [](std::string_view text) { return text == "1" || text == "0"; };
        if (!bit(f[9]) || !bit(f[10]) || !bit(f[11]) || !slots || *slots > 10 || f[13] != owner)
            return {};
        std::array<double, 6> anchor{};
        std::array<double, 4> vitals{};
        for (std::size_t index = 0; index < anchor.size(); ++index)
        {
            const auto value = title_number<double>(f[3 + index]);
            if (!value || !std::isfinite(*value) || std::abs(*value) > 1.e8)
                return {};
            anchor[index] = *value;
        }
        for (std::size_t index = 0; index < vitals.size(); ++index)
        {
            const auto value = title_number<double>(f[14 + index]);
            if (!value || !std::isfinite(*value) || std::abs(*value) > 1.e8)
                return {};
            vitals[index] = *value;
        }
        if (vitals[3] <= 0. || vitals[3] > 1.e6) return {};

        const wipe_rest::RecoveryAnchor rest{std::string(target.map), f[2] == "-" ? "" : std::string(f[2]),
            std::string(f[0]), std::string(f[1]), {anchor[0], anchor[1], anchor[2]}, {anchor[3], anchor[4], anchor[5]},
            {f[9] == "1", f[10] == "1", f[11] == "1", static_cast<int>(*slots)}};
        const wipe_rest::RecoveryPlacement placement{std::string(f[13]),
            RC::to_utf8_string(target.pawn->GetFullName()), {vitals[0], vitals[1], vitals[2]}, vitals[3]};
        return std::pair{rest, placement};
    }

    WipeReply recover_resident_guest_wipe(const party_view::Target& target, std::string_view owner,
        std::string_view argument)
    {
        auto& wipe = *resident_wipe;
        if (!wipe.guest_receipt.empty())
            return wipe.guest_receipt == argument ? WipeReply{"applied", "-", {}} : wipe_error("native_wipe_recovery_changed");
        const auto fields = wipe_parts<18>(argument, '|');
        const auto arrival = fields ? read_wipe_placement(target, owner, *fields) : std::nullopt;
        if (!arrival || wipe.seats.size() != 1 || !wipe.seats.front().plan)
            return wipe_error("native_wipe_recovery_plan_unavailable");
        const auto& [rest, placement] = *arrival;
        const auto preflight = wipe_rest::recover_local(target, rest, placement, true);
        if (preflight.outcome != wipe_rest::Outcome::inspected) return wipe_error(preflight.reason);
        const auto& seat = wipe.seats.front();
        const std::array plans{wipe_inventory::OwnerCommit{target, seat.plan, admitted_wipe_bag(target, seat)}};
        const auto committed = wipe_inventory::commit(plans);
        if (!committed.applied)
        {
            wipe.inventory_committed = committed.reason.starts_with("mutation_unverified_");
            return wipe_error(committed.reason);
        }
        wipe.inventory_committed = true;
        const auto recovery = wipe_rest::recover_local(target, rest, placement);
        if (recovery.outcome != wipe_rest::Outcome::applied) return wipe_error(recovery.reason);
        const auto standing = party_view::project(target, party_view::State::standing, placement.health);
        if (!standing.view || !standing.view->revived) return wipe_error(standing.reason);
        wipe.guest_receipt = argument;
        return {"applied", "-", {}};
    }


    std::optional<wipe_rest::RecoveryRoute> wipe_route(std::span<const std::string_view, 7> values,
        std::string_view source)
    {
        const auto bit = [](std::string_view text) { return text == "1" || text == "0"; };
        const auto slots = unsigned_field(values[6]);
        if (!silverfish::world_path::package(values[0]) || values[0] == source ||
            values[1].size() > 256 || !bit(values[2]) || !bit(values[3]) || !bit(values[4]) ||
            !bit(values[5]) || !slots || *slots > 10 || (values[1] == "-") != (values[2] == "1"))
            return {};
        return wipe_rest::RecoveryRoute{std::string(source), std::string(values[0]),
            values[1] == "-" ? "" : std::string(values[1]), values[2] == "1",
            {values[3] == "1", values[4] == "1", values[5] == "1", static_cast<int>(*slots)}};
    }

    WipeReply wipe_departure_receipt(const ResidentWipe& wipe)
    {
        std::string body;
        for (const auto& [character, health] : wipe.departure_vitals)
            append_loot_columns(body, {character, wipe_decimal(health)});
        return {"prepared", "-", std::move(body)};
    }

    WipeReply depart_resident_wipe(const party_view::Target& target, std::string_view owner,
        std::string_view session, std::string_view argument)
    {
        namespace guest = silverfish::native_guest_join;
        auto& wipe = *resident_wipe;
        if (target.seat == party_view::Seat::host_guest)
            return wipe_error("native_wipe_departure_unavailable");
        const bool host = target.seat == party_view::Seat::host;
        if (!wipe.departure_vitals.empty())
            return argument == wipe.departure_argument ? wipe_departure_receipt(wipe) : wipe_error("native_wipe_departure_changed");
        if (wipe.inventory_committed) return wipe_error("mutation_unverified_native_wipe_departure");

        std::optional<guest::RecoveryVisit> guest_visit;
        std::optional<wipe_rest::RecoveryRoute> supplied_route;
        if (host)
        {
            if (argument != "-" || !wipe.route || wipe.route->source == wipe.route->destination)
                return wipe_error("native_wipe_departure_route_unavailable");
            if (!wipe_rest::settle_wipe_retention(target, wipe.route->rules, true))
                return wipe_error("native_wipe_retention_plan_changed");
        }
        else
        {
            const auto fields = wipe_parts<8>(argument, '|');
            if (!fields || !native_scope_id(fields->front()) || fields->front() == target.visit)
                return wipe_error("native_wipe_departure_invalid_visit");
            supplied_route = wipe_route(std::span{*fields}.subspan<1>(), target.map);
            if (!supplied_route) return wipe_error("native_wipe_departure_route_unavailable");
            supplied_route->rules = supplied_route->rules.after_wipe();
            // The fields in argument are borrowed for this synchronous game-thread command.
            guest_visit = guest::RecoveryVisit{target.scope, session, target.visit,
                argument.substr(0, 32), wipe.identifier, owner};
        }

        std::vector<wipe_inventory::OwnerCommit> plans;
        for (const auto& seat : wipe.seats)
        {
            auto* pawn = seat.pawn.Get();
            if (!pawn || !seat.plan) return wipe_error("native_wipe_departure_plan_unavailable");
            const auto bound = host ? resident_party_host_target(target.world, target.map, target.scope, target.visit,
                seat.owner, RC::to_utf8_string(pawn->GetFullName())) : std::optional{target};
            if (!bound || bound->save != seat.save.Get() || bound->pawn != pawn || !party_view::downed(*bound))
                return wipe_error("native_wipe_departure_owner_changed");
            plans.push_back({*bound, seat.plan, admitted_wipe_bag(*bound, seat)});
        }
        if (plans.empty() || (!host && plans.size() != 1)) return wipe_error("native_wipe_departure_plan_unavailable");

        std::vector<std::pair<std::string, double>> vitals;
        for (std::size_t index = 0; index < plans.size(); ++index)
        {
            const auto result = wipe_rest::prepare_recovery_departure(plans[index].target, true);
            if (result.outcome != wipe_rest::Outcome::inspected) return wipe_error(result.reason);
            vitals.emplace_back(wipe.seats[index].owner, result.health);
        }
        if (guest_visit)
        {
            const auto authorized = guest::authorize_recovery_arrival(target.world, *guest_visit, *supplied_route);
            if (!authorized.accepted) return wipe_error(authorized.message);
        }
        const auto committed = wipe_inventory::commit(plans);
        if (!committed.applied)
        {
            wipe.inventory_committed = committed.reason.starts_with("mutation_unverified_");
            return wipe_error(committed.reason);
        }
        wipe.inventory_committed = true;
        for (std::size_t index = 0; index < plans.size(); ++index)
        {
            const auto result = wipe_rest::prepare_recovery_departure(plans[index].target);
            if (result.outcome != wipe_rest::Outcome::applied || result.health != vitals[index].second)
                return wipe_error(result.reason);
        }
        if (host)
        {
            if (!wipe_rest::settle_wipe_retention(target, wipe.route->rules))
                return wipe_error("mutation_unverified_native_wipe_retention");
            wipe.route->rules = wipe.route->rules.after_wipe();
        }
        // A committed wipe can tear down the guest connection before the
        // ordinary zone notice arrives. The cover is presentation only.
        if (guest_visit)
            (void)guest::set_travel_cover(target.world, target.controller, target.scope, session,
                target.visit, supplied_route->destination);
        wipe.departure_vitals = std::move(vitals);
        wipe.departure_argument = argument;
        return wipe_departure_receipt(wipe);
    }

    silverfish::native_save_scope::TitleResult run_wipe_travel(RC::Unreal::UWorld* world, const NativeFields& fields)
    {
        namespace host = silverfish::native_host_resume;
        namespace save = silverfish::native_save_scope;
        namespace guests = silverfish::native_host_guest_save;
        const auto refusal = [](std::string_view error) { return save::TitleResult{false, false, error}; };
        constexpr std::size_t first_guest = 8;
        std::array<guests::TravelSave, resident_travel_guest_limit> saves;
        std::array<std::string_view, saves.size()> absent_guests;
        if (!resident_party_enabled() || !resident_wipe || !world || fields.count < first_guest ||
            fields.count > first_guest + 2 * saves.size() || (fields.count - first_guest) % 2)
            return refusal("native_wipe_travel_unavailable");
        const auto& value = fields.values;
        const auto& wipe = *resident_wipe;
        if (!wipe.route || wipe.world.Get() != world || wipe.scope != value[2] || wipe.map != value[3] ||
            wipe.route->destination != value[4] || wipe.identifier != value[5] ||
            wipe.departure_vitals.size() != (fields.count - first_guest) / 2 + 1 || !stock_generation(value[6]))
            return refusal("native_wipe_travel_source_changed");
        std::size_t absent_count = 0;
        if (auto owners = value[7]; owners != "-")
        {
            while (true)
            {
                const auto separator = owners.find(',');
                const auto owner = owners.substr(0, separator);
                if (owner.size() != 36 || absent_count == absent_guests.size() ||
                    std::ranges::find(std::span{absent_guests}.first(absent_count), owner) !=
                        std::span{absent_guests}.first(absent_count).end() ||
                    std::ranges::find(wipe.departure_vitals, owner, &std::pair<std::string, double>::first) ==
                        wipe.departure_vitals.end())
                    return refusal("native_wipe_travel_source_changed");
                absent_guests[absent_count++] = owner;
                if (separator == owners.npos) break;
                owners.remove_prefix(separator + 1);
            }
        }
        const auto absent = std::span{absent_guests}.first(absent_count);
        const auto visit = unsigned_field(wipe.visit);
        if (!visit || !*visit || std::ranges::any_of(wipe.seats, [&](const ResidentWipeSeat& seat) {
            if (std::ranges::find(absent, seat.owner) != absent.end()) return false;
            auto* pawn = static_cast<RC::Unreal::AActor*>(seat.pawn.Get());
            if (!pawn) return true;
            const auto target = resident_party_host_target(world, wipe.map, wipe.scope, wipe.visit,
                seat.owner, RC::to_utf8_string(pawn->GetFullName()));
            if (!target || target->pawn != pawn || target->save != seat.save.Get() || !party_view::downed(*target))
                return true;
            const auto posture = std::ranges::find_if(resident_party_projections,
                [&](const PartyProjection& entry) { return entry.matches(*target); });
            return posture == resident_party_projections.end() || posture->state != party_view::State::downed ||
                !death::resident_hit_matches(world, pawn, target->save, *visit, posture->sequence);
        })) return refusal("native_wipe_travel_source_changed");
        const auto count = (fields.count - first_guest) / 2;
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto field = first_guest + 2 * index;
            if (value[field] == "host" || !stock_generation(value[field + 1]) ||
                std::ranges::find(std::span{saves}.first(index), value[field], &guests::TravelSave::character) !=
                    std::span{saves}.first(index).end() ||
                std::ranges::find(wipe.departure_vitals, value[field],
                    &std::pair<std::string, double>::first) == wipe.departure_vitals.end())
                return refusal("native_wipe_travel_source_changed");
            saves[index] = {value[field], value[field + 1]};
        }
        if (!wipe_chooser::clear_chooser(world)) return refusal("native_wipe_chooser_close_unverified");
        return host::change_ordinary_recovery(world, wipe.scope, wipe.identifier, *wipe.route,
            value[6], std::span{saves}.first(count), absent);
    }

    WipeReply arrive_resident_wipe(const party_view::Target& target, std::string_view identifier, std::string_view owner,
        std::string_view verb, std::string_view argument, std::string_view session)
    {
        namespace guest = silverfish::native_guest_join;
        namespace host = silverfish::native_host_resume;
        const auto fields = wipe_parts<20>(argument, '|');
        if (!fields || !native_scope_id((*fields)[0]) ||
            !silverfish::world_path::package((*fields)[1]) || (*fields)[1] == target.map)
            return wipe_error("native_wipe_arrival_arguments");
        const auto arrival = read_wipe_placement(target, owner, std::span{*fields}.subspan<2>());
        if (!arrival) return wipe_error("native_wipe_arrival_arguments");
        const auto& [anchor, placement] = *arrival;
        wipe_rest::RecoveryResult result;
        if ((verb == "arrive" || verb == "resume-arrival") && target.seat == party_view::Seat::guest)
        {
            const guest::RecoveryVisit visit{target.scope, session, (*fields)[0], target.visit, identifier, owner};
            const wipe_rest::RecoveryRoute route{std::string((*fields)[1]), anchor.map, anchor.bed,
                anchor.placement == "player_start", anchor.rules};
            result = guest::apply_recovery_arrival(target.world, visit, placement.pawn, anchor, placement,
                verb == "resume-arrival" ? &route : nullptr);
        }
        else if (verb == "place" && target.seat == party_view::Seat::host_guest)
        {
            const auto observed = host::observe_ordinary(target.world, std::nullopt);
            if (!observed || observed->recovery_wipe != identifier || !observed->recovery_anchor)
                return wipe_error("native_wipe_arrival_scope_unavailable");
            const auto& exact_anchor = *observed->recovery_anchor;
            if (anchor.map != exact_anchor.map || anchor.bed != exact_anchor.bed || anchor.actor != exact_anchor.actor ||
                anchor.rules != exact_anchor.rules || anchor.placement != exact_anchor.placement)
                return wipe_error("native_wipe_arrival_marker_changed");
            const wipe_rest::RecoveryRoute route{std::string((*fields)[1]), exact_anchor.map, exact_anchor.bed,
                exact_anchor.placement == "player_start", exact_anchor.rules};
            result = wipe_rest::recover_arrived_host_guest(target, route, exact_anchor, placement);
        }
        else return wipe_error("native_wipe_arrival_owner_unavailable");
        if (result.outcome != wipe_rest::Outcome::applied || result.placements.size() != 1)
            return wipe_error(result.reason);
        const auto& placed = result.placements.front();
        std::string row;
        append_loot_columns(row, {wipe_decimal(placed.position[0]), wipe_decimal(placed.position[1]),
            wipe_decimal(placed.position[2]), wipe_decimal(placed.health)});
        return {"placed", "-", std::move(row)};
    }

    WipeReply project_resident_wipe(const party_view::Target& target, std::string_view wipe,
        std::string_view owner, std::string_view verb, std::string_view argument, std::string_view session)
    {
        if (verb == "commit-status")
        {
            if (target.seat != party_view::Seat::host || argument != "-" ||
                !resident_wipe || !resident_wipe->matches(target, wipe))
                return wipe_error("native_wipe_commit_status_unavailable");
            const auto& draft = *resident_wipe;
            if (!draft.placements.empty()) return {"recovered", "-", wipe_recovery_receipt(draft)};
            if (!draft.departure_vitals.empty()) return wipe_departure_receipt(draft);
            if (draft.inventory_committed) return wipe_error("mutation_unverified_native_wipe_recovery");
            return {"uncommitted", "-", {}};
        }
        if (verb == "arrive" || verb == "resume-arrival" || verb == "place")
            return arrive_resident_wipe(target, wipe, owner, verb, argument, session);
        if (verb == "settled-place")
        {
            if (target.seat == party_view::Seat::host_guest && argument == "-" && resident_wipe &&
                resident_wipe->matches(target, wipe) && resident_wipe->inventory_committed && resident_wipe->rest)
            {
                const auto& draft = *resident_wipe;
                const auto prior = std::ranges::find(draft.seats, owner, &ResidentWipeSeat::owner);
                const auto placed = std::ranges::find(draft.placements, owner, &wipe_rest::RecoveryPlacement::character);
                if (prior != draft.seats.end() && placed != draft.placements.end() &&
                    prior->save.Get() == target.save && prior->pawn.Get() != target.pawn)
                {
                    auto arrival = *placed;
                    arrival.pawn = RC::to_utf8_string(target.pawn->GetFullName());
                    const auto result = wipe_rest::recover_settled_guest(target, *draft.rest, arrival);
                    return result.outcome == wipe_rest::Outcome::applied ?
                        WipeReply{"applied", "-", {}} : wipe_error(result.reason);
                }
            }
            if (target.seat == party_view::Seat::guest)
            {
                const auto fields = wipe_parts<18>(argument, '|');
                const auto arrival = fields ? read_wipe_placement(target, owner, *fields) : std::nullopt;
                if (!arrival) return wipe_error("native_wipe_arrival_arguments");
                const auto& [anchor, placement] = *arrival;
                const auto result = wipe_rest::recover_settled_guest(target, anchor, placement);
                return result.outcome == wipe_rest::Outcome::applied ?
                    WipeReply{"applied", "-", {}} : wipe_error(result.reason);
            }
            return wipe_error("native_wipe_settled_save_unavailable");
        }
        const bool settled_rebind = verb == "rebind-settled";
        const bool rebind = verb == "rebind" || settled_rebind;
        if (rebind && (target.seat != party_view::Seat::host_guest || argument != "-"))
            return wipe_error("native_wipe_rebind_owner_unavailable");
        const bool binding_start = verb == "capture" || verb == "inspect" || verb == "rebind";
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
                std::string(target.map), std::string(wipe), {}, {}, {}, {}, {}, {}, {}};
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
        if (verb == "retire")
        {
            auto& draft = *resident_wipe;
            if (target.seat != party_view::Seat::host || argument.size() != 36)
                return wipe_error("native_wipe_roster_locked");
            if (!draft.placements.empty()) return {"recovered", "-", wipe_recovery_receipt(draft)};
            if (draft.inventory_committed) return wipe_error("mutation_unverified_native_wipe_recovery");
            if (!party_view::downed(target)) return wipe_error("native_wipe_roster_locked");
            const auto seat = std::ranges::find(draft.seats, argument, &ResidentWipeSeat::owner);
            if (seat != draft.seats.end())
            {
                if (!release_uncommitted_wipe_bag(draft, *seat)) return wipe_error("native_wipe_bag_release_unavailable");
                draft.seats.erase(seat);
            }
            return {"applied", "-", {}};
        }
        if (rebind)
        {
            auto& draft = *resident_wipe;
            if (draft.inventory_committed != settled_rebind)
                return wipe_error("native_wipe_roster_locked");
            const auto prior = std::ranges::find(draft.seats, owner, &ResidentWipeSeat::owner);
            const auto vitals = std::ranges::find(draft.departure_vitals, owner, &std::pair<std::string, double>::first);
            if (settled_rebind && (!draft.route || draft.route->source == draft.route->destination ||
                vitals == draft.departure_vitals.end() || prior == draft.seats.end() || prior->save.Get() != target.save))
                return wipe_error("native_wipe_settled_save_unavailable");
            const auto visit = unsigned_field(target.visit);
            if (!visit || *visit <= 0 || *visit >= (1ll << 53)) return wipe_error("native_wipe_rebind_visit");
            const auto carried = death::carry_resident_casualty(target.world, target.pawn, target.save, *visit, owner);
            if (!carried) return wipe_error("native_wipe_rebind_casualty_unavailable");
            const auto error = apply_resident_party(target, *visit, *carried, party_view::State::downed, 0.);
            if (!error.empty()) return wipe_error(error);
            if (settled_rebind)
            {
                const auto ready = wipe_rest::prepare_recovery_departure(target, true);
                if (ready.outcome != wipe_rest::Outcome::inspected || ready.health != vitals->second)
                    return wipe_error("native_wipe_rebind_health_unverified");
                const auto recovered = wipe_rest::prepare_recovery_departure(target);
                if (recovered.outcome != wipe_rest::Outcome::applied || recovered.health != vitals->second)
                    return wipe_error("mutation_unverified_native_wipe_rebind");
                // Keep the settled partition and saved generation on the original SaveGame.
                prior->pawn = target.pawn;
            }
            else if (!death::restore_carried_resident_health(target.world, target.pawn, target.save, *visit, *carried))
                return wipe_error("native_wipe_rebind_health_unverified");
            else if (prior != draft.seats.end() && (prior->pawn.Get() != target.pawn || prior->save.Get() != target.save))
            {
                if (!release_uncommitted_wipe_bag(draft, *prior)) return wipe_error("native_wipe_bag_release_unavailable");
                draft.seats.erase(prior);
            }
            return {"rebound", "-", std::to_string(*carried) + '\n'};
        }
        if (!party_view::downed(target)) return wipe_error("native_wipe_owner_not_downed");
        if (verb == "depart") return depart_resident_wipe(target, owner, session, argument);
        if (verb == "inspect" && argument == "-") return inspect_resident_wipe(target);

        auto& seats = resident_wipe->seats;
        auto seat = std::ranges::find(seats, owner, &ResidentWipeSeat::owner);
        if (seat != seats.end() && (seat->pawn.Get() != target.pawn || seat->save.Get() != target.save))
        {
            if (target.seat != party_view::Seat::guest || verb != "capture" || argument != "-" ||
                resident_wipe->inventory_committed ||
                !wipe_chooser::clear_chooser()) return wipe_error("native_wipe_owner_changed");
            seats.erase(seat);
            seat = seats.end();
        }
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
            {
                const auto policy = wipe_inventory::selection_policy(item);
                if (item.source == "backpack" && !item.backpack_key.empty() && seat->capture.items.size() <= 256)
                    append_loot_columns(rows, {item.guid, policy, item.source, item.backpack_key,
                        item.class_path, std::to_string(item.quantity)});
                else if (item.source == "backpack") append_loot_columns(rows, {item.guid, policy});
                else append_loot_columns(rows, {item.guid, policy, item.source, std::to_string(item.index),
                    item.class_path, std::to_string(item.quantity)});
            }
            return {"captured", "-", std::move(rows)};
        }
        if (seat == seats.end()) return wipe_error("native_wipe_owner_unavailable");
        if (verb == "prepare")
        {
            if (seat->plan)
                return seat->prepare_argument == argument ? WipeReply{"planned", "-", seat->prepare_receipt}
                                                          : wipe_error("native_wipe_plan_changed");
            const auto fields = wipe_parts<5>(argument, '|');
            const bool authority = target.seat != party_view::Seat::guest;
            if (!fields || (authority ? !stock_generation((*fields)[4]) : (*fields)[4] != "-"))
                return wipe_error("native_wipe_invalid_plan");
            const auto slots = unsigned_field((*fields)[0]);
            const auto guids = wipe_selection((*fields)[3]);
            const auto bit = [](std::string_view text) { return text == "1" || text == "0"; };
            if (((*fields)[0] != "-" && (!slots || *slots < 0 || *slots > 10)) ||
                !bit((*fields)[1]) || !bit((*fields)[2]) || !guids) return wipe_error("native_wipe_invalid_plan");
            const wipe_inventory::Rules rules{slots ? std::optional<int>(static_cast<int>(*slots)) : std::nullopt,
                (*fields)[1] == "1", (*fields)[2] == "1"};
            auto prepared = wipe_inventory::prepare(target, seat->capture.frozen, rules, *guids);
            if (!prepared.plan) return wipe_error(prepared.reason);
            std::string rows;
            for (const auto& guid : prepared.kept) append_loot_columns(rows, {"kept", guid});
            for (const auto& guid : prepared.dropped) append_loot_columns(rows, {"dropped", guid});
            for (const auto& guid : prepared.discarded) append_loot_columns(rows, {"discarded", guid});
            std::string binding{argument};
            std::string slot;
            if (authority && !prepared.dropped.empty())
            {
                auto* bag = wipe_inventory::prepared_bag(prepared.plan);
                auto* instance = resident_game_instance(target.world);
                auto position = target.pawn->K2_GetActorLocation();
                const std::array source{position.GetX(), position.GetY(), position.GetZ()};
                slot = (*fields)[4];
                if (!bag || !instance || resident_escrows.size() >= 128 ||
                    find_resident_escrow(slot) != resident_escrows.end() ||
                    !std::ranges::all_of(source, [](double axis) { return std::isfinite(axis) && std::abs(axis) <= 1.e8; }))
                    return wipe_error("native_wipe_bag_escrow_unavailable");
                const auto id = (*fields)[4].substr(std::string_view{"SFCoop_"}.size());
                append_loot_columns(rows, {"bag", id, wipe_decimal(source[0]), wipe_decimal(source[1]), wipe_decimal(source[2])});
                ResidentEscrow entry{target.world, instance, target.canonical_save, bag, std::string(target.scope),
                    slot, std::string(id), std::string(owner), RC::to_utf8_string(target.pawn->GetFullName()), {}};
                entry.adopted = entry.bag = true;
                resident_escrows.push_back(std::move(entry));
                if (!wipe_inventory::transfer_bag_reference(prepared.plan, instance))
                {
                    resident_escrows.pop_back();
                    return wipe_error("native_wipe_bag_escrow_reference_unavailable");
                }
            }
            seat->bag_slot = std::move(slot);
            seat->prepare_argument = std::move(binding);
            seat->prepare_receipt = std::move(rows);
            seat->plan = std::move(prepared.plan);
            return {"planned", "-", seat->prepare_receipt};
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
        if (resident_party_enabled() && native_scope_id(id))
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
                try { result = project_resident_wipe(*target, id, host ? fields[5] : guest_owner, verb, argument, host ? "" : fields[2]); }
                catch (const std::exception&) { result = wipe_error("native_wipe_native_failure"); }
            }
        }
        std::string reply;
        append_loot_columns(reply, {"native-resident-wipe-reply", "1", fields[0], fields[1], id, verb,
            result.outcome, result.reason});
        reply.append(result.body);
        publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply)));
    }
