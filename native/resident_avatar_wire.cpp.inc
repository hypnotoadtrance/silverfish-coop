    namespace appearance = silverfish::resident_avatar_appearance;
    namespace avatar_view = silverfish::resident_avatar_view;
    namespace avatar_equipment = silverfish::resident_avatar_equipment;
    constexpr std::size_t avatar_peer_limit = 16;
    constexpr std::size_t avatar_row_limit = 2496;
    constexpr std::size_t avatar_body_limit = avatar_peer_limit * (avatar_row_limit + 1);

    template <std::size_t Count>
    std::optional<std::array<std::string_view, Count>> split_fixed_fields(std::string_view text, char separator);

#include "resident_avatar_motion_wire.cpp.inc"

    struct ResidentAvatarProjection
    {
        RC::Unreal::FWeakObjectPtr world, listener;
        std::string session, visit, binding, map;
        std::vector<appearance::Descriptor> peers;
    };

    ResidentAvatarProjection avatar_projection;

    bool avatar_asset(std::string_view value, bool is_class)
    {
        if (value == "-") return true;
        if (value.size() > 256 || !value.starts_with('/') || value.find("//") != value.npos) return false;
        const auto dot = value.find('.');
        const auto slash = value.rfind('/');
        if (dot == value.npos || dot <= slash + 1 || slash == 0) return false;
        auto object = value.substr(dot + 1);
        if (is_class)
        {
            if (!object.ends_with("_C")) return false;
            object.remove_suffix(2);
        }
        return value.substr(slash + 1, dot - slash - 1) == object &&
            std::ranges::all_of(value.substr(1, dot - 1), [](char character) {
                return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                    (character >= '0' && character <= '9') || character == '_' || character == '-' || character == '/';
            });
    }

    std::optional<appearance::Descriptor> resident_avatar_row(std::string_view raw,
        std::string_view session, std::string_view visit, std::string_view map)
    {
        const auto columns = raw.size() <= avatar_row_limit ? split_fixed_fields<19>(raw, '|') : std::nullopt;
        if (!columns) return {};
        const auto& fields = *columns;
        const auto player = title_number<std::int32_t>(fields[0]);
        const auto revision = unsigned_field(fields[1]);
        const auto eye = title_number<int>(fields[2]);
        const auto tail = title_number<int>(fields[3]);
        const auto held = title_number<int>(fields[4]);
        const auto lighter = title_number<int>(fields[17]);
        const auto beam = split_fixed_fields<3>(fields[18], ',');
        if (!beam) return {};
        const auto held_light = title_number<unsigned>((*beam)[0]);
        const auto offhand_light = title_number<unsigned>((*beam)[1]);
        const auto visor_light = title_number<unsigned>((*beam)[2]);
        using silverfish::resident_flashlight::last_token;
        using silverfish::resident_flashlight::regular_off;
        using silverfish::resident_flashlight::regular_on;
        if (!player || *player < 0 || !revision || !*revision || !eye || *eye < -1 || *eye > 20 ||
            !tail || *tail < 0 || *tail > 2 || !held || *held < 0 || *held > 4 ||
            !lighter || *lighter < 0 || *lighter > 3 || !held_light || *held_light > last_token ||
            !offhand_light || (*offhand_light && *offhand_light != regular_off && *offhand_light != regular_on) ||
            !visor_light || *visor_light > last_token || ((*held_light || *offhand_light) && !*held)) return {};
        appearance::Descriptor result;
        result.session = session;
        result.visit = visit;
        result.map = map;
        result.player_id = *player;
        result.revision = *revision;
        result.look.tail = static_cast<appearance::Tail>(*tail);
        result.look.held_kind = static_cast<appearance::Held>(*held);
        if (*eye >= 0) result.look.eye_style = *eye;
        for (std::size_t index = 0; index < result.look.tints.size(); ++index)
        {
            const auto color = fields[5 + index];
            if (color == "-") continue;
            const auto channels = split_fixed_fields<4>(color, ',');
            if (!channels) return {};
            appearance::Color tint{};
            for (std::size_t channel = 0; channel < tint.size(); ++channel)
            {
                const auto value = title_number<float>((*channels)[channel]);
                if (!value || !std::isfinite(*value) || *value < 0 || *value > 8) return {};
                tint[channel] = *value;
            }
            result.look.tints[index] = tint;
        }
        for (std::size_t index = 0; index < result.look.parts.size(); ++index)
        {
            const auto part = fields[8 + index];
            if (!avatar_asset(part, false)) return {};
            if (part != "-") result.look.parts[index] = part;
        }
        const std::array gear{&result.look.armor, &result.look.helmet, &result.look.held_class};
        for (std::size_t index = 0; index < gear.size(); ++index)
        {
            const auto part = fields[14 + index];
            if (!avatar_asset(part, true)) return {};
            if (part != "-") *gear[index] = part;
        }
        const int expected_tail = fields[11] != "-" ? 1 : fields[12] != "-" ? 2 : 0;
        if (*tail != expected_tail || (*held == 0) != result.look.held_class.empty() ||
            (*visor_light && result.look.helmet.empty()) ||
            (*lighter && (result.look.held_kind != appearance::Held::utility ||
                          result.look.held_class != silverfish::resident_lighter::item))) return {};
        result.look.lighter = static_cast<silverfish::resident_lighter::Mode>(*lighter);
        result.look.flashlight = {static_cast<std::uint8_t>(*held_light), static_cast<std::uint8_t>(*offhand_light),
            static_cast<std::uint8_t>(*visor_light)};
        return result;
    }

    void clear_resident_avatar_projection()
    {
        if (!avatar_projection.session.empty())
        {
            clear_resident_avatar_motion();
            avatar_equipment::clear();
            avatar_view::clear();
            avatar_projection = {};
        }
    }

    void advance_resident_avatar(const observation::Snapshot& seat,
        std::string_view binding, std::string_view expected_visit = {})
    {
        if (avatar_projection.session.empty()) return;
        if (seat.pawns.empty() || avatar_projection.world.Get() != seat.world ||
            avatar_projection.listener.Get() != seat.pawns.front().actor || avatar_projection.binding != binding ||
            avatar_projection.map != seat.map || (!expected_visit.empty() && avatar_projection.visit != expected_visit))
        {
            clear_resident_avatar_projection();
            return;
        }
        avatar_view::sync(seat, avatar_projection.session, avatar_projection.visit, avatar_projection.peers);
        avatar_equipment::retain(seat.world, avatar_projection.visit, avatar_projection.peers);
        for (const auto& peer : avatar_projection.peers)
            if (const auto rig = avatar_view::components(seat.world, peer.player_id))
                avatar_equipment::sync(seat.world, peer, *rig);
        render_resident_avatar_motion(seat.world, avatar_projection.session, avatar_projection.visit, binding,
            avatar_projection.peers);
    }

    struct ResidentAvatarRow
    {
        std::uint64_t revision{};
        std::string status;
    };

    void append_resident_avatar(std::string& frame, const appearance::Descriptor* descriptor, observation::Seat seat)
    {
        if (!descriptor || !descriptor->revision) return;
        static thread_local std::array<ResidentAvatarRow, 2> cache;
        auto& row = cache[seat == observation::Seat::host ? 0 : 1];
        if (row.revision != descriptor->revision)
        {
            const auto& look = descriptor->look;
            row.status = "native-resident-avatar-look";
            for (const auto field : {std::string_view{descriptor->session}, std::string_view{descriptor->visit},
                std::string_view{descriptor->save_scope}, std::string_view{descriptor->map},
                std::string_view{descriptor->pawn}})
            {
                row.status.push_back('\t');
                append_status_field(row.status, field);
            }
            std::format_to(std::back_inserter(row.status), "\t{}|{}|{}|{}|{}", descriptor->player_id,
                descriptor->revision, look.eye_style.value_or(-1), static_cast<int>(look.tail), static_cast<int>(look.held_kind));
            for (const auto& tint : look.tints)
            {
                if (tint)
                    std::format_to(std::back_inserter(row.status), "|{:.5f},{:.5f},{:.5f},{:.5f}",
                        (*tint)[0], (*tint)[1], (*tint)[2], (*tint)[3]);
                else row.status.append("|-");
            }
            for (const auto& part : look.parts)
                row.status.append("|").append(part.empty() ? "-" : part);
            for (const auto& part : {std::string_view{look.armor}, std::string_view{look.helmet}, std::string_view{look.held_class}})
                row.status.append("|").append(part.empty() ? "-" : part);
            std::format_to(std::back_inserter(row.status), "|{}|{},{},{}", static_cast<int>(look.lighter),
                look.flashlight.held, look.flashlight.offhand, look.flashlight.visor);
            row.status.push_back('\n');
            row.revision = descriptor->revision;
        }
        frame.append(row.status);
    }
