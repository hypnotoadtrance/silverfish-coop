    constexpr std::string_view dialogue_marker = "SFCoop_DialogueFlag_";

    std::string stock_advantage_name(std::wstring_view label)
    {
        if (!label.starts_with(STR("Adv_"))) return {};
        auto name = RC::to_utf8_string(label);
        return journal::valid_dialogue_flag(name) ? std::move(name) : std::string{};
    }

    std::optional<journal::DialogueFlag> parse_dialogue_flag(std::string_view text, char separator, bool projection)
    {
        const auto split = text.find(separator);
        const auto name = text.substr(0, split);
        if (split == text.npos || !journal::valid_dialogue_flag(name)) return {};
        const auto raw = text.substr(split + 1);
        if (projection && raw == "-") return journal::DialogueFlag{std::string{name}, std::nullopt};
        const auto value = number(raw);
        if (!value || std::to_string(*value) != raw) return {};
        return journal::DialogueFlag{std::string{name}, *value};
    }

    void append_dialogue_flags(std::string& output, std::span<const journal::DialogueFlag> flags)
    {
        for (const auto& flag : flags)
            output.append(std::format("native-stock-dialogue-flag\t{}\t{}\n",
                flag.name, flag.points ? std::to_string(*flag.points) : "-"));
    }

    enum class FlagUpdate { observe, settle, replace, add, project };

    struct DialogueFlagMap
    {
        NameMap flags;
        U::FScriptMap* live{};
        U::FIntProperty* value{};

        bool bind(U::UObject* save)
        {
            if (!exact(save, save_path)) return false;
            auto* property = field<U::FMapProperty>(save, STR("Flags"));
            value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
            if (!value || value->GetSize() != sizeof(int) || !flags.bind(save, STR("Flags"), value, flag_limit))
                return false;
            live = flags.data(save);
            return true;
        }

        PropertyValue copy() const
        {
            PropertyValue result{flags.map->AllocateAndInitializeValue(), {flags.map}};
            if (result) flags.map->CopyCompleteValue(result.get(), live);
            return result;
        }

        std::optional<int> read(const U::FName& name) const
        {
            const auto* entry = name.IsNone() ? nullptr : flags.find_value(live, name);
            return entry ? std::optional{value->GetPropertyValue(entry)} : std::nullopt;
        }

        bool matches(std::span<const journal::DialogueFlag> rows, bool complete = false) const
        {
            if (!std::ranges::all_of(rows, [&](const auto& row) {
                const U::FName name{RC::to_wstring(row.name).c_str(), U::FNAME_Find};
                return read(name) == row.points;
            })) return false;
            return !complete || each_advantage([&](const U::FName&, std::string name, int points) {
                const auto row = std::ranges::find(rows, name, &journal::DialogueFlag::name);
                return row != rows.end() && row->points == points;
            });
        }

        template <typename Visitor>
        bool each_advantage(Visitor visit) const
        {
            for (int index = 0; index < live->GetMaxIndex(); ++index)
            {
                if (!live->IsValidIndex(index)) continue;
                const auto* entry = live->GetData(index, flags.layout);
                if (!entry) return false;
                const auto key = flags.key->GetPropertyValue(entry);
                auto name = stock_advantage_name(key.ToString());
                if (!name.empty() && !visit(key, std::move(name), value->GetPropertyValueInContainer(entry))) return false;
            }
            return true;
        }

        std::optional<std::vector<journal::DialogueFlag>> known(bool include_advantages = false) const
        {
            std::vector<journal::DialogueFlag> result;
            constexpr auto marker = STR("SFCoop_DialogueFlag_");
            std::size_t marked{};
            for (int index = 0; index < live->GetMaxIndex(); ++index)
            {
                if (!live->IsValidIndex(index)) continue;
                const auto* entry = live->GetData(index, flags.layout);
                if (!entry) return {};
                const auto label = flags.key->GetPropertyValue(entry).ToString();
                const std::wstring_view text{label};
                if (include_advantages)
                {
                    auto advantage = stock_advantage_name(text);
                    if (!advantage.empty())
                    {
                        if (result.size() == journal::campaign_flag_limit) return {};
                        result.push_back({std::move(advantage), value->GetPropertyValueInContainer(entry)});
                        continue;
                    }
                }
                if (!text.starts_with(marker) || value->GetPropertyValueInContainer(entry) != 1) continue;
                const auto suffix = text.substr(dialogue_marker.size());
                // The stock prefix now identifies all faction advantages, including existing saves.
                if (!stock_advantage_name(suffix).empty()) continue;
                auto name = RC::to_utf8_string(suffix);
                if (!journal::valid_dialogue_flag(name) || ++marked > journal::dialogue_flag_limit ||
                    result.size() == journal::campaign_flag_limit) return {};
                const auto points = read(U::FName{RC::to_wstring(name).c_str(), U::FNAME_Find});
                result.push_back({std::move(name), points});
            }
            std::ranges::sort(result, {}, &journal::DialogueFlag::name);
            return result;
        }

        PropertyValue stage(std::span<const journal::DialogueFlag> rows, FlagUpdate update) const
        {
            PropertyValue failed{nullptr, {flags.map}};
            auto staged = copy();
            if (!staged) return failed;
            auto* incoming = static_cast<U::FScriptMap*>(staged.get());
            std::vector<U::FName> seen;
            const auto tracked = update == FlagUpdate::project ? std::nullopt : known();
            if (update != FlagUpdate::project && !tracked) return failed;
            auto keys = tracked ? tracked->size() : 0;
            const auto write = [&](const U::FName& name, int points) {
                auto* entry = flags.find_value(incoming, name);
                if (!entry && incoming->GetMaxIndex() < flag_limit) entry = flags.add(incoming, name, value);
                if (!entry) return false;
                value->SetPropertyValue(entry, points);
                return value->GetPropertyValue(entry) == points;
            };
            for (const auto& row : rows)
            {
                if (!journal::valid_dialogue_flag(row.name)) return failed;
                const U::FName name{RC::to_wstring(row.name).c_str(), U::FNAME_Add};
                if (name.IsNone() || std::ranges::find(seen, name) != seen.end()) return failed;
                seen.push_back(name);
                if (update == FlagUpdate::project)
                {
                    if (row.points)
                    {
                        if (!write(name, *row.points)) return failed;
                    }
                    else
                    {
                        const auto index = incoming->FindPairIndex(&name, flags.layout, flags.hash(), flags.equal());
                        if (index != U::INDEX_NONE) incoming->RemoveAt(index, flags.layout);
                    }
                    continue;
                }
                const auto previous = read(name);
                if (update == FlagUpdate::observe)
                {
                    if (row.points ? previous.value_or(0) < *row.points : previous.has_value()) continue;
                }
                else
                {
                    if (!row.points) return failed;
                    auto next = static_cast<std::int64_t>(*row.points);
                    if (update == FlagUpdate::add) next += previous.value_or(0);
                    const bool changes = update == FlagUpdate::replace || update == FlagUpdate::add ||
                        (update == FlagUpdate::settle && previous.value_or(0) < next);
                    if (changes && (!std::in_range<int>(next) || !write(name, static_cast<int>(next)))) return failed;
                }
                if (!stock_advantage_name(name.ToString()).empty()) continue;
                const auto label = RC::to_wstring(std::string{dialogue_marker} + row.name);
                const U::FName marker{label.c_str(), U::FNAME_Add};
                if (read(marker) != 1 && ++keys > journal::dialogue_flag_limit) return failed;
                if (marker.IsNone() || !write(marker, 1)) return failed;
            }
            if (update == FlagUpdate::project && !each_advantage([&](const U::FName& key, std::string, int) {
                if (std::ranges::find(seen, key) == seen.end())
                {
                    const int index = incoming->FindPairIndex(&key, flags.layout, flags.hash(), flags.equal());
                    if (index != U::INDEX_NONE) incoming->RemoveAt(index, flags.layout);
                }
                return true;
            })) return failed;
            return staged;
        }

        bool restore(const PropertyValue& snapshot) const
        {
            try
            {
                if (!flags.map->Identical(live, snapshot.get())) flags.map->CopyCompleteValue(live, snapshot.get());
                return flags.map->Identical(live, snapshot.get());
            }
            catch (const std::exception&) { return false; }
        }

        bool commit(const PropertyValue& replacement) const
        {
            if (flags.map->Identical(live, replacement.get())) return true;
            const auto previous = copy();
            if (!previous) return false;
            try
            {
                flags.map->CopyCompleteValue(live, replacement.get());
                if (flags.map->Identical(live, replacement.get())) return true;
            }
            catch (const std::exception&) {}
            restore(previous);
            return false;
        }
    };
