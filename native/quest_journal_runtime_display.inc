    // Runtime-only journal rows carry presentation fields. Script, rewards, and flags stay on the host.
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

    bool plain_display_byte(unsigned char ch)
    {
        return ch >= 32 && ch < 127 && ch != '%' && ch != ';' && ch != ',' && ch != '|';
    }

    std::optional<std::string> encode_display_text(U::FProperty* property, const void* value)
    {
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
        property->InitializeValue(buffer.data());
        property->CopySingleValue(buffer.data(), value);
        const auto text = U::FText::StealFromBuffer(buffer.data());
        const auto wide = text.ToString();
        if (wide.size() > journal::runtime_row_limit) return {};
        std::string result;
        constexpr std::string_view hex = "0123456789ABCDEF";
        for (const unsigned char ch : RC::to_utf8_string(std::wstring_view{wide}))
        {
            if (!ch) return {};
            if (plain_display_byte(ch)) result.push_back(static_cast<char>(ch));
            else
            {
                result.push_back('%');
                result.push_back(hex[ch >> 4]);
                result.push_back(hex[ch & 15]);
            }
            if (result.size() > journal::runtime_row_limit) return {};
        }
        return result;
    }

    std::optional<std::wstring> decode_display_text(std::string_view encoded)
    {
        std::string text;
        text.reserve(encoded.size());
        constexpr std::string_view hex = "0123456789ABCDEF";
        for (std::size_t i = 0; i < encoded.size(); ++i)
        {
            const unsigned char ch = encoded[i];
            if (plain_display_byte(ch)) text.push_back(static_cast<char>(ch));
            else
            {
                if (ch != '%' || encoded.size() - i < 3) return {};
                const auto high = hex.find(encoded[i + 1]), low = hex.find(encoded[i + 2]);
                if (high == hex.npos || low == hex.npos) return {};
                const auto raw = static_cast<unsigned char>((high << 4) | low);
                if (!raw || plain_display_byte(raw)) return {};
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

    std::string capture_runtime_display(const QuestMap& quests, const void* source)
    {
        if (!runtime_text_layout(quests) || !quests.valid_details(source)) return {};
        const auto& fields = quests.display;
        auto* kind = U::CastField<U::FByteProperty>(fields[2]);
        auto* icon = U::CastField<U::FObjectProperty>(fields[3]);
        const auto name = encode_display_text(fields[0], fields[0]->ContainerPtrToValuePtr<void>(source));
        const auto giver = encode_display_text(fields[1], fields[1]->ContainerPtrToValuePtr<void>(source));
        if (!name || !giver) return {};
        std::string data = std::format("~{};{};{};{}", kind->GetPropertyValueInContainer(source),
            *name, *giver, display_asset(icon, icon->ContainerPtrToValuePtr<void>(source), false));
        if (data.size() > journal::runtime_row_limit) return {};
        for (const int index : {4, 5, 6})
        {
            auto* array = U::CastField<U::FArrayProperty>(fields[index]);
            auto* child = array->GetInner();
            U::FScriptArrayHelper entries(array, array->ContainerPtrToValuePtr<void>(source));
            data.append(";").append(std::to_string(entries.Num()));
            for (int i = 0; i < entries.Num(); ++i)
            {
                if (index == 4)
                {
                    const auto text = encode_display_text(child, entries.GetRawPtr(i));
                    if (!text) return {};
                    data.append(";").append(*text);
                }
                else
                    data.append(";").append(display_asset(U::CastField<U::FObjectProperty>(child), entries.GetRawPtr(i), index == 6));
                if (data.size() > journal::runtime_row_limit) return {};
            }
        }
        return data.size() <= journal::runtime_row_limit ? std::move(data) : std::string{};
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

    U::UObject* local_display_asset(U::FObjectProperty* property, std::string_view path, bool objective)
    {
        if (path == "-") return nullptr;
        const auto wide = RC::to_wstring(path);
        if (objective)
        {
            auto* type = find<U::UClass>(wide.c_str());
            auto* base = U::CastField<U::FClassProperty>(property)->GetMetaClass().Get();
            return live(type) && type->IsChildOf(base) && type->GetPathName() == wide ? type : nullptr;
        }
        auto* texture = find<U::UObject>(wide.c_str());
        return live(texture) && texture->GetClassPrivate()->IsChildOf(property->GetPropertyClass().Get()) &&
            texture->GetPathName() == wide ? texture : nullptr;
    }

    bool write_runtime_display(const QuestMap& quests, void* destination, const RuntimeDisplay& display)
    {
        const auto& fields = quests.display;
        if (!write_runtime_text(fields[0], fields[0]->ContainerPtrToValuePtr<void>(destination), display.name) ||
            !write_runtime_text(fields[1], fields[1]->ContainerPtrToValuePtr<void>(destination), display.giver))
            return false;
        U::CastField<U::FByteProperty>(fields[2])->SetPropertyValueInContainer(destination, static_cast<U::uint8>(display.kind));
        auto* icon = U::CastField<U::FObjectProperty>(fields[3]);
        icon->SetObjectPropertyValue(icon->ContainerPtrToValuePtr<void>(destination), local_display_asset(icon, display.icon, false));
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
                    auto* asset = local_display_asset(property, path, index == 6);
                    // Keep image indexes aligned with the descriptions. Skip item classes absent on this seat.
                    if (asset || index == 5)
                        property->SetObjectPropertyValue(entries.GetRawPtr(entries.AddValues(1)), asset);
                }
            }
        }
        return true;
    }
