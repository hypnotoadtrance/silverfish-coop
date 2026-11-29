    namespace bags_view = silverfish::native_bag_projection;
    namespace bags_inventory = silverfish::inventory_wipe;
    namespace bags_engine = silverfish::weather_reflection;

    struct ResidentBagClaim
    {
        RC::Unreal::FWeakObjectPtr world, canonical;
        std::string scope, session, visit, bag, slot, owner, operation;
        int count{};
        bags_inventory::BagRecovery result;
    };
    thread_local std::deque<ResidentBagClaim> resident_bag_claims;

    bool resident_bag_owner_current(const party_view::Target& target)
    {
        auto* pawn = target.pawn;
        const auto& object = bags_engine::object_field;
        if (!bags_engine::live_actor(target.pawn, target.world) ||
            !bags_engine::live(target.controller) || !bags_engine::live(target.save) ||
            pawn->GetWorld() != target.world || object(target.pawn, STR("Controller")) != target.controller ||
            object(target.controller, STR("Pawn")) != target.pawn || object(target.pawn, STR("Save")) != target.save ||
            object(target.world, STR("NetDriver")) != target.driver || object(target.driver, STR("World")) != target.world ||
            object(target.driver, STR("ServerConnection")) != target.server_connection ||
            party_view::downed(target.world, target.pawn)) return false;
        const auto canonical = object(resident_game_instance(target.world), STR("SaveSlot_Ref"));
        return canonical == (target.seat == party_view::Seat::guest ? target.save : target.canonical_save);
    }

    bool native_bag_field_count(NativeCommand action, std::size_t count)
    {
        if (action == NativeCommand::resident_bag_frame) return count == 8;
        if (action == NativeCommand::resident_bag_apply) return count == 11;
        if (action == NativeCommand::resident_bag_claim || action == NativeCommand::resident_bag_receipt)
            return count == 12;
        return action == NativeCommand::resident_bag_read && count == 13;
    }

    std::string_view split_bag_rows(std::string_view payload, const auto& consume)
    {
        if (payload.empty() || !payload.ends_with('\n') || payload.find_first_of("\r\0", 0, 2) != payload.npos)
            return "native_bag_payload_invalid";
        while (!payload.empty())
        {
            const auto end = payload.find('\n');
            if (end == payload.npos || !consume(payload.substr(0, end))) return "native_bag_payload_invalid";
            payload.remove_prefix(end + 1);
        }
        return {};
    }

    std::string_view apply_resident_bag_frame(const bags_view::ResidentSeat& seat, std::string_view payload)
    {
        std::vector<bags_view::ResidentBag> bags;
        if (payload != "-\n")
        {
            const auto error = split_bag_rows(payload, [&](std::string_view line) {
                const auto row = split_fixed_fields<4>(line, '\t');
                if (!row || bags.size() >= 128 || !native_scope_id(row->front())) return false;
                const auto x = title_number<double>((*row)[1]), y = title_number<double>((*row)[2]),
                    z = title_number<double>((*row)[3]);
                if (!x || !y || !z) return false;
                bags.push_back({row->front(), {*x, *y, *z}, *z});
                return true;
            });
            if (!error.empty()) return error;
        }
        return bags_view::apply_resident_bags(seat, seat.visit, bags);
    }

    RC::Unreal::UObject* resident_bag_escrow(const observation::HostRoster& roster, RC::Unreal::UObject* stock,
        std::string_view scope, std::string_view owner, std::string_view bag, std::string_view slot)
    {
        if (const auto entry = find_resident_escrow(slot); entry != resident_escrows.end())
        {
            if (!entry->bag || !entry->adopted || !escrow_belongs_to(*entry, roster, stock, scope) ||
                entry->crate != bag || entry->character != owner) return nullptr;
            return entry->save.Get();
        }
        namespace saves = silverfish::native_save_scope;
        auto* instance = resident_game_instance(roster.world);
        if (!instance || resident_escrows.size() >= 128) return nullptr;
        const auto loaded = saves::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
            stock, scope, slot);
        if (!loaded.save || !saves::reference_detached_guest_save(instance, loaded.save, true)) return nullptr;
        ResidentEscrow frame{roster.world, instance, stock, loaded.save, std::string{scope}, std::string{slot},
            std::string{bag}, std::string{owner}, {}, {}};
        frame.bag = frame.adopted = frame.flushed = true;
        resident_escrows.emplace_back(std::move(frame));
        return loaded.save;
    }

    bool exact_bag_claim(const ResidentBagClaim& claim, std::span<const std::string_view> fields, int count)
    {
        return claim.session == fields[2] && claim.visit == fields[3] && claim.owner == fields[7] &&
            claim.slot == fields[9] && claim.operation == fields[10] && claim.count == count;
    }

    std::string_view read_resident_bag_receipt(const party_view::Target& host, std::span<const std::string_view> fields)
    {
        const auto owner = fields[7], bag = fields[8], slot = fields[9], operation = fields[10];
        const auto count = title_number<int>(fields[11]);
        if (host.seat != party_view::Seat::host || owner.empty() || !count || *count < 1 || *count > 4096 ||
            !native_scope_id(bag) || !stock_generation(slot) || slot.substr(7) != bag || !native_scope_id(operation))
            return "native_bag_receipt_unavailable";

        // Both commands run synchronously on the game thread. A prior claim is
        // finished here even if its bridge acknowledgement was cancelled.
        const auto claim = std::ranges::find(resident_bag_claims, bag, &ResidentBagClaim::bag);
        if (claim == resident_bag_claims.end()) return "native_bag_claim_absent";
        if (claim->world.Get() != host.world || claim->canonical.Get() != host.canonical_save ||
            claim->scope != host.scope || !exact_bag_claim(*claim, fields, *count))
            return "native_bag_receipt_unavailable";
        return claim->result.accepted ? std::string_view{} : claim->result.status;
    }

    std::string_view settle_resident_bag(const party_view::Target& target,
        std::span<const std::string_view> fields, bool read, std::string& body)
    {
        constexpr auto unavailable = "native_bag_escrow_unavailable";
        const auto owner = fields[7], bag = fields[8], slot = fields[9], operation = fields[10];
        const auto requested = title_number<int>(fields[11]);
        if (!requested || *requested < 1 || *requested > 4096 || !native_scope_id(bag) ||
            !native_scope_id(operation) || !stock_generation(slot) || slot.substr(7) != bag ||
            !resident_bag_owner_current(target)) return unavailable;

        namespace host = silverfish::native_host_resume;
        const auto live = host::observe_ordinary(target.world, std::nullopt);
        if (!live || live->phase != observation::Phase::hosting || live->scope != target.scope ||
            !live->roster || !live->connection || live->connection->pawns.empty() ||
            live->connection->pawns.front().save != target.canonical_save) return unavailable;

        std::erase_if(resident_bag_claims, [&](const auto& entry) {
            return entry.world.Get() != target.world || entry.canonical.Get() != target.canonical_save ||
                entry.scope != target.scope;
        });
        auto claim = std::ranges::find(resident_bag_claims, bag, &ResidentBagClaim::bag);
        if (claim != resident_bag_claims.end() && !exact_bag_claim(*claim, fields, *requested))
            return "native_bag_already_claimed";
        auto* pool = resident_bag_escrow(*live->roster, target.canonical_save, target.scope, owner, bag, slot);
        if (!pool) return unavailable;

        if (read)
        {
            if (claim == resident_bag_claims.end() || !claim->result.accepted || owner == "host")
                return "native_bag_receipt_unavailable";
            const auto offset = title_number<int>(fields[12]);
            if (!offset || *offset < 0 || *offset >= *requested) return "native_bag_page_unavailable";
            std::vector<escrow::StockRow> rows;
            const auto reason = bags_inventory::read_stock_bag_rows(pool, *offset, std::min(6, *requested - *offset), rows);
            if (!reason.empty()) return reason;
            std::size_t emitted{};
            for (const auto& row : rows)
            {
                if (body.size() + row.guid.size() + row.class_path.size() + row.text.size() + 3 > 20 * 1024) break;
                append_loot_columns(body, {row.guid, row.class_path, row.text});
                ++emitted;
            }
            return emitted ? std::string_view{} : "native_bag_page_unavailable";
        }

        if (claim != resident_bag_claims.end())
            return claim->result.accepted ? std::string_view{} : claim->result.status;
        // Reject a guest bag whose rows cannot all be relayed before altering the detached player.
        if (owner != "host")
        {
            for (int offset = 0; offset < *requested; offset += 8)
            {
                std::vector<escrow::StockRow> verified;
                const auto reason = bags_inventory::read_stock_bag_rows(pool, offset, std::min(8, *requested - offset), verified);
                if (!reason.empty()) return reason;
            }
        }
        if (resident_bag_claims.size() >= 128) return "native_bag_receipt_capacity";
        if (owner != "host")
        {
            const auto retained = silverfish::native_host_guest_save::retain(*live->roster, target.canonical_save,
                target.scope, owner, fields[6]);
            if (!retained.accepted) return "native_bag_owner_retention_unavailable";
        }
        auto& receipt = resident_bag_claims.emplace_back(ResidentBagClaim{target.world, target.canonical_save,
            std::string{target.scope}, std::string{fields[2]}, std::string{fields[3]},
            std::string{bag}, std::string{slot}, std::string{owner}, std::string{operation},
            *requested, {"mutation_unverified_native_bag_recovery"}});
        receipt.result = bags_inventory::recover_stock_bag(pool, target.save, *requested,
            [&] { return resident_bag_owner_current(target); });
        const auto result = receipt.result;
        if (!result.accepted && !result.status.starts_with("mutation_unverified_")) resident_bag_claims.pop_back();
        return result.accepted ? std::string_view{} : result.status;
    }

    void dispatch_resident_bag(std::int64_t ticket, NativeCommand action, std::span<const std::string_view> fields,
        RC::Unreal::UEngine* engine, bool host_seat, const std::shared_ptr<const std::string>& payload)
    {
        if (!claim_native_command(ticket, action, native_bag_field_count(action, fields.size()))) return;
        const bool frame = action == NativeCommand::resident_bag_frame;
        const bool apply = action == NativeCommand::resident_bag_apply;
        const bool read = action == NativeCommand::resident_bag_read;
        const bool receipt = action == NativeCommand::resident_bag_receipt;
        const auto session = fields[2], visit = fields[3], area = fields[4], scope = fields[5], pawn = fields[6], owner = fields[7];
        auto* world = silverfish::native_title_startup::command_world(engine);
        std::string body, reply;
        std::optional<bags_view::ResidentSeat> seat;
        std::optional<bags_view::ResidentPress> press;
        std::string_view error = "native_bag_scope_unavailable";
        if (world && native_scope_id(session) && native_scope_id(visit) && native_scope_id(scope) &&
            area == observation::world_package(world))
        {
            const auto target = host_seat ? resident_party_host_target(world, area, scope, visit,
                receipt ? "host" : owner, pawn)
                : resident_party_guest_target(world, session, visit, area, scope, pawn);
            if (target && host_seat && receipt)
                error = read_resident_bag_receipt(*target, fields);
            else if (target && frame && payload && host_seat == (owner == "host"))
            {
                seat.emplace(bags_view::ResidentSeat{world, target->pawn, target->save, session, visit, area, scope, host_seat});
                error = apply_resident_bag_frame(*seat, *payload);
                if (error.empty())
                {
                    press = bags_view::peek_resident_press(*seat);
                    if (press) append_loot_columns(body, {press->id, std::to_string(press->sequence)});
                }
            }
            else if (target && !host_seat && apply && payload && native_scope_id(fields[8]) && native_scope_id(fields[9]))
            {
                const auto count = title_number<int>(fields[10]);
                std::vector<escrow::StockRow> rows;
                if (count && *count > 0 && *count <= 4096)
                {
                    error = split_bag_rows(*payload, [&](std::string_view line) {
                        const auto row = split_fixed_fields<3>(line, '\t');
                        if (!row || rows.size() >= static_cast<std::size_t>(*count)) return false;
                        rows.push_back({std::string{row->front()}, std::string{(*row)[1]}, std::string{row->back()}});
                        return true;
                    });
                    if (error.empty())
                    {
                        if (rows.size() != static_cast<std::size_t>(*count)) error = "native_bag_payload_count";
                        else
                        {
                            const auto result = bags_inventory::apply_stock_bag(rows, target->save,
                                [&] { return resident_bag_owner_current(*target); });
                            if (!result.accepted) error = result.status;
                        }
                    }
                }
            }
            else if (target && host_seat && !frame && !apply)
                error = settle_resident_bag(*target, fields, read, body);
        }
        append_loot_columns(reply, {"native-resident-bag-reply", "1", fields[0], fields[1], area, visit, pawn,
            error.empty() ? "accepted" : "error", error.empty() ? "-" : error});
        if (error.empty()) reply.append(body);
        if (publish_reply_frame(ticket, std::make_shared<const std::string>(std::move(reply))) && seat && press)
            bags_view::consume_resident_press(*seat, press->sequence);
    }
