    namespace avatar_motion = silverfish::resident_avatar_motion;
    constexpr std::string_view avatar_motion_tag = "stock-avatar-motion-v1";
    constexpr std::int16_t no_avatar_aim = -32768;
    constexpr auto avatar_motion_max_age = std::chrono::milliseconds{400};

    struct ResidentMotionRow
    {
        std::int32_t player{};
        avatar_motion::Sample value;
    };

    struct ResidentMotionFrame
    {
        std::string visit, binding;
        std::array<ResidentMotionRow, 16> rows{};
        std::size_t count{};
        BridgeClock::time_point received;
    } resident_motion_frame;

    void publish_resident_avatar_motion(const observation::Snapshot& seat, std::string_view save_scope)
    {
        if (!native_scope_id(save_scope) || seat.pawns.empty()) return;
        const auto sample = avatar_motion::observe_local(seat);
        if (!sample || !avatar_motion::valid(*sample)) return;
        const auto aim = sample->aim.value_or(avatar_motion::Aim{no_avatar_aim, no_avatar_aim});
        const auto frame = std::format("stock-avatar-motion\t{}\t{}\t{}\t{}\t{}\t{}", save_scope,
            seat.pawns.front().name, static_cast<unsigned int>(sample->flags), aim.pitch, aim.yaw, sample->lean);
        if (frame.size() > avatar_poses_limit) return;
        std::unique_lock lock(mutex, std::try_to_lock);
        if (lock && attached && !coop_lua_registered && native_resident_owner != ResidentOwner::none)
            local_avatar_pose = frame;
    }

    std::string_view avatar_motion_column(std::string_view& body)
    {
        const auto end = body.find('\n');
        const auto field = body.substr(0, end);
        body = end == body.npos ? std::string_view{} : body.substr(end + 1);
        return field;
    }

    void take_resident_avatar_motion(std::string_view visit, std::string_view binding)
    {
        if (resident_motion_frame.visit != visit || resident_motion_frame.binding != binding)
            resident_motion_frame = {};
        std::string frame;
        BridgeClock::time_point received;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || !attached || !remote_avatar_poses.starts_with(avatar_motion_tag)) return;
            frame.swap(remote_avatar_poses);
            received = remote_avatar_pose_received;
        }
        std::string_view body{frame};
        if (body.empty() || body.back() != '\n' || BridgeClock::now() - received > avatar_motion_max_age ||
            avatar_motion_column(body) != avatar_motion_tag || avatar_motion_column(body) != visit ||
            avatar_motion_column(body) != binding) return;
        const auto serial = title_number<std::uint32_t>(avatar_motion_column(body));
        if (!serial || !*serial) return;
        ResidentMotionFrame next{std::string{visit}, std::string{binding}, {}, 0, received};
        while (!body.empty())
        {
            if (next.count == next.rows.size()) return;
            const auto row = split_fixed_fields<5>(avatar_motion_column(body), '|');
            if (!row) return;
            const auto player = title_number<std::int32_t>((*row)[0]);
            const auto flags = title_number<unsigned int>((*row)[1]);
            const auto pitch = title_number<std::int16_t>((*row)[2]);
            const auto yaw = title_number<std::int16_t>((*row)[3]);
            const auto lean = title_number<std::int16_t>((*row)[4]);
            if (!player || *player < 0 || !flags || *flags > avatar_motion::flag_mask || !pitch || !yaw || !lean) return;
            avatar_motion::Sample sample;
            sample.flags = static_cast<std::uint8_t>(*flags);
            sample.lean = *lean;
            if (*pitch != no_avatar_aim || *yaw != no_avatar_aim) sample.aim = avatar_motion::Aim{*pitch, *yaw};
            const auto accepted = std::span{next.rows}.first(next.count);
            if (!avatar_motion::valid(sample) || std::ranges::find(accepted, *player, &ResidentMotionRow::player) != accepted.end())
                return;
            next.rows[next.count++] = {*player, sample};
        }
        resident_motion_frame = std::move(next);
    }

    void render_resident_avatar_motion(RC::Unreal::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view binding, std::span<const appearance::Descriptor> peers, const auto& party)
    {
        take_resident_avatar_motion(visit, binding);
        const auto count = BridgeClock::now() - resident_motion_frame.received <= avatar_motion_max_age ?
            resident_motion_frame.count : 0;
        const auto samples = std::span{resident_motion_frame.rows}.first(count);
        std::array<avatar_motion::Peer, 16> records{};
        std::size_t size{};
        for (const auto& peer : peers)
        {
            if (size == records.size()) break;
            const auto sample = std::ranges::find(samples, peer.player_id, &ResidentMotionRow::player);
            const auto member = std::ranges::find_if(party, [&](const auto& row) { return row.player_id == peer.player_id; });
            records[size++] = {peer.player_id, peer.look.held_kind,
                sample == samples.end() ? std::nullopt : std::optional{sample->value},
                peer.look.flashlight.offhand != 0, member == party.end() ? -1 : member->percent,
                member != party.end() && member->downed, peer.look.held_class,
                avatar_equipment::taking_bite(world, visit, peer.player_id)};
        }
        avatar_motion::sync(world, session, visit, std::span{records}.first(size));
    }

    void clear_resident_avatar_motion()
    {
        avatar_motion::clear();
        resident_motion_frame = {};
    }
