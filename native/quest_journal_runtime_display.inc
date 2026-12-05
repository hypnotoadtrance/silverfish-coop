    // Runtime-only journal rows carry presentation and the reward preview. Settlement stays on the host.
    struct RuntimeDisplay
    {
        int kind{};
        std::wstring name, giver;
        std::string icon;
        std::vector<std::wstring> descriptions;
        std::vector<std::string> images, objectives;
    };

    bool runtime_text_layout(const QuestMap& quests)
    {
        const auto size = U::FText::StaticSize();
        auto* descriptions = U::CastField<U::FArrayProperty>(quests.display[4]);
        return size > 0 && size <= U::FText::MaxStorageSize &&
            quests.display[0]->GetSize() == size && quests.display[1]->GetSize() == size &&
            descriptions->GetInner()->GetSize() == size;
    }

    bool plain_display_byte(unsigned char ch, bool escape_scope = false)
    {
        return ch >= 32 && ch < 127 && ch != '%' && ch != ';' && ch != ',' && ch != '|' && ch != '^' && (!escape_scope || ch != '@');
    }

    std::optional<std::string> encode_display_text(U::FProperty* property, const void* value, bool escape_scope = false,
        std::optional<std::size_t> preview_limit = std::nullopt)
    {
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
        property->InitializeValue(buffer.data());
        property->CopySingleValue(buffer.data(), value);
        const auto text = U::FText::StealFromBuffer(buffer.data());
        const auto wide = text.ToString();
        const auto limit = preview_limit.value_or(journal::runtime_row_limit);
        if (!preview_limit && wide.size() > limit) return {};
        auto prefix = std::wstring_view{wide};
        if (prefix.size() > limit + 1)
        {
            prefix = prefix.substr(0, limit + 1);
            if (prefix.back() >= 0xD800 && prefix.back() <= 0xDBFF) prefix.remove_suffix(1);
        }
        std::string result;
        constexpr std::string_view hex = "0123456789ABCDEF";
        constexpr std::string_view ellipsis = "...";
        std::size_t boundary{};
        for (const unsigned char ch : RC::to_utf8_string(prefix))
        {
            if (!ch) return {};
            if ((ch & 0xC0) != 0x80 && result.size() + ellipsis.size() <= limit) boundary = result.size();
            if (plain_display_byte(ch, escape_scope)) result.push_back(static_cast<char>(ch));
            else
            {
                result.push_back('%');
                result.push_back(hex[ch >> 4]);
                result.push_back(hex[ch & 15]);
            }
            if (result.size() > limit)
            {
                if (!preview_limit) return {};
                break;
            }
        }
        if (result.size() > limit || prefix.size() < wide.size())
        {
            result.resize(boundary);
            if (limit >= ellipsis.size()) result.append(ellipsis);
        }
        return result;
    }

    std::optional<std::wstring> decode_display_text(std::string_view encoded, bool escape_scope = false)
    {
        std::string text;
        text.reserve(encoded.size());
        constexpr std::string_view hex = "0123456789ABCDEF";
        for (std::size_t i = 0; i < encoded.size(); ++i)
        {
            const unsigned char ch = encoded[i];
            if (plain_display_byte(ch, escape_scope)) text.push_back(static_cast<char>(ch));
            else
            {
                if (ch != '%' || encoded.size() - i < 3) return {};
                const auto high = hex.find(encoded[i + 1]), low = hex.find(encoded[i + 2]);
                if (high == hex.npos || low == hex.npos) return {};
                const auto raw = static_cast<unsigned char>((high << 4) | low);
                if (!raw || plain_display_byte(raw, escape_scope)) return {};
                text.push_back(static_cast<char>(raw));
                i += 2;
            }
        }
        if (text.empty()) return std::wstring{};
        const auto size = static_cast<int>(text.size());
        const auto wide_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
        if (wide_size <= 0) return {};
        std::wstring value(wide_size, L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, value.data(), wide_size) != wide_size)
            return {};
        return value;
    }

    bool display_asset_path(std::string_view path, bool objective)
    {
        return path == "-" || (objective ? silverfish::content_paths::item_class(path) :
            silverfish::content_paths::asset(path));
    }

    std::string display_asset(U::FObjectProperty* property, const void* value, bool objective)
    {
        auto* asset = property->GetObjectPropertyValue(value);
        if (!live(asset)) return "-";
        auto path = RC::to_utf8_string(asset->GetPathName());
        return display_asset_path(path, objective) ? std::move(path) : "-";
    }

    std::string capture_runtime_display(const QuestMap& quests, const void* source,
        std::size_t limit = journal::runtime_row_limit)
    {
        if (!runtime_text_layout(quests) || !quests.valid_details(source)) return {};
        const auto& fields = quests.display;
        auto* kind = U::CastField<U::FByteProperty>(fields[2]);
        auto* icon = U::CastField<U::FObjectProperty>(fields[3]);
        auto* description_field = U::CastField<U::FArrayProperty>(fields[4]);
        U::FScriptArrayHelper descriptions(description_field, description_field->ContainerPtrToValuePtr<void>(source));
        const auto heading = std::format("~{};", kind->GetPropertyValueInContainer(source));
        const auto icon_and_count = std::format(";{};{}",
            display_asset(icon, icon->ContainerPtrToValuePtr<void>(source), false), descriptions.Num());
        std::string assets;
        for (const int index : {5, 6})
        {
            auto* array = U::CastField<U::FArrayProperty>(fields[index]);
            auto* child = U::CastField<U::FObjectProperty>(array->GetInner());
            U::FScriptArrayHelper entries(array, array->ContainerPtrToValuePtr<void>(source));
            assets.append(";").append(std::to_string(entries.Num()));
            for (int i = 0; i < entries.Num(); ++i)
            {
                assets.append(";").append(display_asset(child, entries.GetRawPtr(i), index == 6));
                if (assets.size() > limit) return {};
            }
        }
        // Reserve the wire layout and asset references before abbreviating presentation text.
        const auto count = static_cast<std::size_t>(descriptions.Num());
        const auto fixed = heading.size() + 1 + icon_and_count.size() + count + assets.size();
        if (fixed >= limit) return {};
        auto remaining = limit - fixed;
        const auto text = [&](U::FProperty* property, const void* value) {
            auto result = encode_display_text(property, value, false, remaining);
            if (result) remaining -= result->size();
            return result;
        };
        const auto name = text(fields[0], fields[0]->ContainerPtrToValuePtr<void>(source));
        const auto giver = text(fields[1], fields[1]->ContainerPtrToValuePtr<void>(source));
        if (!name || !giver) return {};
        std::string data = heading + *name + ";" + *giver + icon_and_count;
        std::vector<std::string> lines(count);
        const auto step = quests.step->GetPropertyValueInContainer(source);
        const auto first = step > 0 && step <= descriptions.Num() ? static_cast<std::size_t>(step - 1) : 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto index = (first + i) % count;
            auto line = text(description_field->GetInner(), descriptions.GetRawPtr(static_cast<int>(index)));
            if (!line) return {};
            lines[index] = std::move(*line);
        }
        for (const auto& line : lines) data.append(";").append(line);
        return data + assets;
    }

    std::optional<RuntimeDisplay> decode_runtime_display(std::string_view encoded)
    {
        if (!encoded.starts_with("~") || encoded.size() > journal::runtime_row_limit) return {};
        std::vector<std::string_view> fields;
        for (const auto field : std::views::split(encoded.substr(1), ';'))
            fields.emplace_back(field.begin(), field.end());
        if (fields.size() < 7) return {};
        const auto kind = number(fields[0]);
        auto name = decode_display_text(fields[1]), giver = decode_display_text(fields[2]);
        if (!kind || *kind < 0 || *kind > 255 || !name || !giver || !display_asset_path(fields[3], false)) return {};
        RuntimeDisplay result{*kind, std::move(*name), std::move(*giver), std::string{fields[3]}, {}, {}, {}};
        std::size_t next = 4;
        for (const int index : {4, 5, 6})
        {
            const auto count = next < fields.size() ? number(fields[next++]) : std::nullopt;
            if (!count || *count < 0 || *count > detail_limit || static_cast<std::size_t>(*count) > fields.size() - next)
                return {};
            for (int i = 0; i < *count; ++i)
            {
                const auto value = fields[next++];
                if (index == 4)
                {
                    auto text = decode_display_text(value);
                    if (!text) return {};
                    result.descriptions.push_back(std::move(*text));
                }
                else
                {
                    if (!display_asset_path(value, index == 6)) return {};
                    (index == 5 ? result.images : result.objectives).emplace_back(value);
                }
            }
        }
        return next == fields.size() ? std::optional{std::move(result)} : std::nullopt;
    }

    bool write_runtime_text(U::FProperty* property, void* destination, const std::wstring& text)
    {
        const U::FText converted{text.c_str()};
        if (!text.empty() && !converted.GetTextData()) return false;
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
        converted.CopyBorrowedTo(buffer.data());
        property->CopyCompleteValue(destination, buffer.data());
        return property->Identical(destination, buffer.data());
    }

    U::UObject* local_display_asset(U::FObjectProperty* property, std::string_view path, bool objective,
        bool* pending_assets)
    {
        if (path == "-") return nullptr;
        const auto wide = RC::to_wstring(path);
        if (objective)
        {
            auto* type = find<U::UClass>(wide.c_str());
            auto* base = U::CastField<U::FClassProperty>(property)->GetMetaClass().Get();
            if (live(type) && type->IsChildOf(base) && type->GetPathName() == wide) return type;
        }
        else
        {
            auto* texture = find<U::UObject>(wide.c_str());
            if (live(texture) && texture->GetClassPrivate()->IsChildOf(property->GetPropertyClass().Get()) &&
                texture->GetPathName() == wide) return texture;
        }
        if (pending_assets) *pending_assets = true;
        return nullptr;
    }

    bool write_runtime_display(const QuestMap& quests, void* destination, const RuntimeDisplay& display,
        bool* pending_assets)
    {
        const auto& fields = quests.display;
        if (!write_runtime_text(fields[0], fields[0]->ContainerPtrToValuePtr<void>(destination), display.name) ||
            !write_runtime_text(fields[1], fields[1]->ContainerPtrToValuePtr<void>(destination), display.giver))
            return false;
        U::CastField<U::FByteProperty>(fields[2])->SetPropertyValueInContainer(destination, static_cast<U::uint8>(display.kind));
        auto* icon = U::CastField<U::FObjectProperty>(fields[3]);
        icon->SetObjectPropertyValue(icon->ContainerPtrToValuePtr<void>(destination),
            local_display_asset(icon, display.icon, false, pending_assets));
        for (const int index : {4, 5, 6})
        {
            auto* array = U::CastField<U::FArrayProperty>(fields[index]);
            U::FScriptArrayHelper entries(array, array->ContainerPtrToValuePtr<void>(destination));
            entries.EmptyValues();
            if (index == 4)
            {
                for (const auto& text : display.descriptions)
                    if (!write_runtime_text(array->GetInner(), entries.GetRawPtr(entries.AddValues(1)), text)) return false;
            }
            else
            {
                auto* property = U::CastField<U::FObjectProperty>(array->GetInner());
                for (const auto& path : index == 5 ? display.images : display.objectives)
                {
                    auto* asset = local_display_asset(property, path, index == 6, pending_assets);
                    // Keep image indexes aligned with the descriptions. Skip item classes absent on this seat.
                    if (asset || index == 5)
                        property->SetObjectPropertyValue(entries.GetRawPtr(entries.AddValues(1)), asset);
                }
            }
        }
        return true;
    }

    std::string capture_runtime_offer(const QuestMap& quests, const void* source)
    {
        constexpr int reward_limit = 8;
        U::FScriptArrayHelper rewards(quests.rewards, quests.rewards->ContainerPtrToValuePtr<void>(source));
        if (rewards.Num() < 0 || rewards.Num() > reward_limit) return {};
        const auto cash = quests.cash->GetPropertyValueInContainer(source);
        const auto xp = quests.xp->GetPropertyValueInContainer(source);
        if (cash < 0 || xp < 0) return {};
        auto payout = std::format("^{};{};{};{};{}", quests.step->GetPropertyValueInContainer(source),
            quests.final->GetPropertyValueInContainer(source), cash, xp,
            quests.consumed->GetPropertyValueInContainer(source) ? 1 : 0);
        for (int i = 0; i < rewards.Num(); ++i)
            payout.append(";").append(display_asset(quests.reward, rewards.GetRawPtr(i), true));
        if (payout.size() >= journal::runtime_row_limit) return {};
        auto display = capture_runtime_display(quests, source, journal::runtime_row_limit - payout.size());
        if (!display.empty()) display.append(payout);
        return display;
    }

    bool write_runtime_offer(const QuestMap& quests, void* prepared_row, std::string_view source, bool for_offer,
        bool* pending_assets = nullptr)
    {
        constexpr std::size_t fixed_terms = 5, reward_limit = 8;
        if (!prepared_row || source.size() > journal::runtime_row_limit || !runtime_text_layout(quests)) return false;
        const auto divider = source.find('^');
        if (divider == source.npos) return false;
        const auto display = decode_runtime_display(source.substr(0, divider));
        if (!display) return false;
        std::vector<std::string_view> terms;
        for (const auto term : std::views::split(source.substr(divider + 1), ';'))
            terms.emplace_back(term.begin(), term.end());
        if (terms.size() < fixed_terms || terms.size() > fixed_terms + reward_limit) return false;
        const auto step = number(terms[0]), final = number(terms[1]), cash = number(terms[2]), xp = number(terms[3]);
        if (!step || !final || *final < 1 || (for_offer && (*step < 1 || *step > *final)) ||
            !cash || *cash < 0 || !xp || *xp < 0 || (terms[4] != "0" && terms[4] != "1")) return false;
        const auto rewards = std::span{terms}.subspan(fixed_terms);
        if (!std::ranges::all_of(rewards, [](auto path) { return display_asset_path(path, true); }) ||
            !write_runtime_display(quests, prepared_row, *display, pending_assets)) return false;
        quests.step->SetPropertyValueInContainer(prepared_row, *step);
        quests.final->SetPropertyValueInContainer(prepared_row, *final);
        quests.cash->SetPropertyValueInContainer(prepared_row, *cash);
        quests.xp->SetPropertyValueInContainer(prepared_row, *xp);
        quests.consumed->SetPropertyValueInContainer(prepared_row, terms[4] == "1");
        U::FScriptArrayHelper items(quests.rewards, quests.rewards->ContainerPtrToValuePtr<void>(prepared_row));
        items.EmptyValues();
        for (const auto path : rewards)
            if (auto* item = local_display_asset(quests.reward, path, true, pending_assets))
                quests.reward->SetObjectPropertyValue(items.GetRawPtr(items.AddValues(1)), item);
        return true;
    }
