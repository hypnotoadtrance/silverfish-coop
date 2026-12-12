    namespace resident_steps = silverfish::native_stock_footsteps;
    constexpr std::size_t steps_batch_limit = 16;

    void clear_resident_footsteps()
    {
        resident_steps::clear();
        std::unique_lock lock(mutex, std::try_to_lock);
        if (lock) resident_footstep_frames.clear();
    }

    struct ResidentStepPlayer
    {
        RC::Unreal::AActor* actor;
        std::string_view name;
        int id;
    };

    std::string_view step_column(std::string_view& row, char separator)
    {
        const auto end = row.find(separator);
        const auto head = row.substr(0, end);
        row = end == row.npos ? std::string_view{} : row.substr(end + 1);
        return head;
    }

    template <typename Number>
    bool read_step_number(std::string_view value, Number& result)
    {
        if (value.empty() || value.size() > 10) return false;
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    void play_resident_footstep_frame(std::string_view body,
        const silverfish::session_observation::Snapshot& seat, std::string_view binding,
        std::span<const ResidentStepPlayer> players)
    {
        if (body.empty() || body.back() != '\n' || step_column(body, '\n') != resident_steps_tag ||
            step_column(body, '\n') != seat.map || step_column(body, '\n') != binding ||
            step_column(body, '\n') != seat.pawns.front().name) return;
        struct Step
        {
            RC::Unreal::AActor* source;
            resident_steps::Cue cue;
        };
        std::array<Step, steps_batch_limit> steps{};
        std::size_t count{};
        std::size_t submitted{};
        while (!body.empty())
        {
            if (submitted++ == steps.size()) return;
            auto row = step_column(body, '\n');
            resident_steps::Cue cue;
            int id{};
            if (!read_step_number(step_column(row, '|'), id) || id < 0 ||
                !read_step_number(step_column(row, '|'), cue.sequence) || !cue.sequence) return;
            cue.surface = step_column(row, '|');
            if (cue.surface.empty() || cue.surface.size() > 13 ||
                !read_step_number(step_column(row, '|'), cue.volume) || cue.volume < 1 || cue.volume > 4000 ||
                !read_step_number(row, cue.pitch) || cue.pitch < 1 || cue.pitch > 1000) return;
            const auto source = std::ranges::find(players, id, &ResidentStepPlayer::id);
            if (source == players.end() || source->actor == seat.pawns.front().actor ||
                std::ranges::count(players, id, &ResidentStepPlayer::id) != 1) continue;
            steps[count++] = {source->actor, cue};
        }
        for (const auto& step : std::span{steps}.first(count))
            resident_steps::play(seat, step.source, binding, step.cue);
    }

    void play_resident_footsteps(const silverfish::session_observation::Snapshot& seat, std::string_view binding,
        std::span<const ResidentStepPlayer> players)
    {
        std::array<ResidentFootstepFrame, resident_footstep_frames_limit> pending;
        std::size_t count{};
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || !attached || resident_footstep_frames.empty()) return;
            const auto now = BridgeClock::now();
            for (auto& frame : resident_footstep_frames)
                if (frame.expires > now) pending[count++] = std::move(frame);
            resident_footstep_frames.clear();
        }
        for (const auto& frame : std::span{pending}.first(count))
            play_resident_footstep_frame(frame.payload, seat, binding, players);
    }

    void append_resident_footsteps(std::string& frame, const silverfish::session_observation::Snapshot& seat,
        std::string_view binding)
    {
        if (!resident_steps::observe(seat, binding)) return;
        std::array<ResidentStepPlayer, silverfish::session_observation::host_roster_limit + 1> players{};
        std::size_t count{};
        for (const auto& pawn : seat.pawns)
        {
            if (count == players.size()) return;
            if (const auto id = resident_steps::player_id(seat.world, pawn.actor)) players[count++] = {pawn.actor, pawn.name, *id};
        }
        const auto known = std::span{players}.first(count);
        for (const auto& player : known)
        {
            if (std::ranges::count(known, player.id, &ResidentStepPlayer::id) != 1) continue;
            frame.append("native-footstep-player\t").append(std::to_string(player.id)).push_back('\t');
            append_status_field(frame, player.name);
            frame.push_back('\n');
        }
        const auto& local = seat.pawns.front();
        for (const auto& cue : resident_steps::take(seat.world, local.actor, binding))
            silverfish::local_bridge::publish_weapon_cue(seat.map, std::format("step|{}|{}|{}|{}|{}|{}",
                cue.sequence, cue.surface, cue.volume, cue.pitch, local.name, binding), 125);
        play_resident_footsteps(seat, binding, known);
    }
