    constexpr auto narrative_type = STR("/Game/Classes/Libraries/Structs/JournalEntry_Struct.JournalEntry_Struct");
    constexpr auto add_narrative = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Add_JournalEntry");
    constexpr int narrative_sections = 16;
    constexpr std::string_view unavailable_notes = "#~";

    U::UObject* load_narrative_texture(U::FObjectProperty* property, std::string_view path)
    {
        auto* texture_type = find<U::UClass>(STR("/Script/Engine.Texture2D"));
        auto* package = texture_type ? texture_type->GetOuterPrivate() : nullptr;
        if (!package || !texture_type->IsChildOf(property->GetPropertyClass().Get())) return nullptr;
        auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        if (!live(registry) || registry->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
            return nullptr;
        const auto wide = RC::to_wstring(path);
        auto cooked = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(U::FName{wide.c_str(), U::FNAME_Add});
        if (cooked.PackageName().IsNone() || cooked.AssetClassPath().GetPackageName() != package->GetFName() ||
            cooked.AssetClassPath().GetAssetName() != texture_type->GetFName()) return nullptr;
        auto* loaded = U::UAssetRegistryHelpers::GetAsset(cooked);
        return live(loaded) && loaded->GetClassPrivate() == texture_type && loaded->GetPathName() == wide ? loaded : nullptr;
    }

    struct NarrativeRow
    {
        U::UScriptStruct* type{};
        U::FTextProperty* header{};
        U::FArrayProperty* body{};
        U::FTextProperty* paragraph{};
        U::FObjectProperty* image{};

        bool bind()
        {
            type = find<U::UScriptStruct>(narrative_type);
            header = field<U::FTextProperty>(type, STR("Header_2_F519DEE247621F4BFF89E2BF92B4DE49"));
            body = field<U::FArrayProperty>(type, STR("Body_6_0085FFB14DEABEFA900A46A1A53AC532"));
            image = field<U::FObjectProperty>(type, STR("Image_9_00979C944126E5FE0A030B93256AD50A"));
            paragraph = body ? U::CastField<U::FTextProperty>(body->GetInner()) : nullptr;
            const auto text_size = U::FText::StaticSize();
            return header && paragraph && image && text_size > 0 && text_size <= U::FText::MaxStorageSize &&
                header->GetSize() == text_size && paragraph->GetSize() == text_size &&
                paragraph->GetArrayDim() == 1 && image->GetSize() == sizeof(void*);
        }

        int sections(const void* row) const
        {
            return U::FScriptArrayHelper(body, body->ContainerPtrToValuePtr<void>(row)).Num();
        }

        std::optional<std::string> encode(const void* row) const
        {
            const auto title = encode_display_text(header, header->ContainerPtrToValuePtr<void>(row), true);
            U::FScriptArrayHelper paragraphs(body, body->ContainerPtrToValuePtr<void>(row));
            if (!title || paragraphs.Num() < 1 || paragraphs.Num() > narrative_sections) return {};
            std::string code = "#" + *title;
            for (int index = 0; index < paragraphs.Num(); ++index)
            {
                const auto text = encode_display_text(paragraph, paragraphs.GetRawPtr(index), true);
                if (!text || code.size() + text->size() + 1 > journal::note_row_limit) return {};
                code.append(";").append(*text);
            }
            const auto asset = display_asset(image, image->ContainerPtrToValuePtr<void>(row), false);
            if (asset != "-" && code.size() + asset.size() + 1 <= journal::note_row_limit)
                code.append("^").append(asset);
            return code;
        }

        bool write(void* row, std::string_view code, int minimum, bool* pending_image = nullptr, bool load_image = false) const
        {
            if (!code.starts_with('#') || code.size() > journal::note_row_limit) return false;
            const auto delimiter = code.find('^');
            const auto asset = delimiter == code.npos ? std::string_view{"-"} : code.substr(delimiter + 1);
            if (delimiter != code.npos && !silverfish::content_paths::asset(asset)) return false;
            code = code.substr(0, delimiter);
            const auto separator = code.find(';');
            if (separator == code.npos) return false;
            const auto title = decode_display_text(code.substr(1, separator - 1), true);
            if (!title || !write_runtime_text(header, header->ContainerPtrToValuePtr<void>(row), *title)) return false;
            U::FScriptArrayHelper paragraphs(body, body->ContainerPtrToValuePtr<void>(row));
            paragraphs.EmptyValues();
            for (const auto entry : std::views::split(code.substr(separator + 1), ';'))
            {
                if (paragraphs.Num() == narrative_sections) return false;
                const auto text = decode_display_text(std::string_view{entry.begin(), entry.end()}, true);
                if (!text || !write_runtime_text(paragraph, paragraphs.GetRawPtr(paragraphs.AddValues(1)), *text))
                    return false;
            }
            if (paragraphs.Num() < minimum) return false;
            auto* texture = local_display_asset(image, asset, false, pending_image);
            if (!texture && load_image && asset != "-") texture = load_narrative_texture(image, asset);
            image->SetObjectPropertyValue(image->ContainerPtrToValuePtr<void>(row), texture);
            return true;
        }
    };

    struct NarrativeJournal
    {
        NarrativeRow schema;
        U::FArrayProperty* property{};
        U::FStructProperty* row{};
        void* live{};

        bool bind(U::UObject* save)
        {
            if (!exact(save, save_path) || !schema.bind()) return false;
            property = field<U::FArrayProperty>(save, STR("JournalEntries"));
            row = property ? U::CastField<U::FStructProperty>(property->GetInner()) : nullptr;
            if (!row || row->GetStruct().Get() != schema.type || row->GetArrayDim() != 1 ||
                row->GetSize() != schema.type->GetStructureSize()) return false;
            live = property->ContainerPtrToValuePtr<void>(save);
            const auto count = U::FScriptArrayHelper(property, live).Num();
            return count >= 0 && count <= journal::note_limit;
        }

        std::optional<std::vector<std::string>> capture() const
        {
            U::FScriptArrayHelper existing(property, live);
            std::vector<std::string> result;
            std::size_t bytes{};
            for (int index = 0; index < existing.Num(); ++index)
            {
                auto code = schema.encode(existing.GetRawPtr(index));
                if (!code || (bytes += code->size()) > journal::note_body_limit) return {};
                result.push_back(std::move(*code));
            }
            return result;
        }

        PropertyValue copy() const
        {
            PropertyValue value{property->AllocateAndInitializeValue(), {property}};
            if (value) property->CopyCompleteValue(value.get(), live);
            return value;
        }

        PropertyValue stage(std::span<const std::string> codes, bool& pending_image) const
        {
            PropertyValue failed{nullptr, {property}};
            const auto current = capture();
            if (!current) return failed;

            PropertyValue value{property->AllocateAndInitializeValue(), {property}};
            if (!value) return failed;
            U::FScriptArrayHelper prepared(property, value.get()), existing(property, live);
            for (const auto& code : codes)
            {
                auto* target = prepared.GetRawPtr(prepared.AddValues(1));
                if (const auto prior = std::ranges::find(*current, code); prior != current->end())
                    row->CopyCompleteValue(target, existing.GetRawPtr(static_cast<int>(prior - current->begin())));
                else if (!schema.write(target, code, 1, &pending_image))
                    return failed;
            }
            return value;
        }

        bool restore(const PropertyValue& previous) const
        {
            try
            {
                if (!property->Identical(live, previous.get())) property->CopyCompleteValue(live, previous.get());
                return property->Identical(live, previous.get());
            }
            catch (const std::exception&) { return false; }
        }

        bool apply(const PropertyValue& prepared) const
        {
            if (property->Identical(live, prepared.get())) return true;
            const auto previous = copy();
            if (!previous) return false;
            try
            {
                property->CopyCompleteValue(live, prepared.get());
                if (property->Identical(live, prepared.get())) return true;
            }
            catch (const std::exception&) {}
            restore(previous);
            return false;
        }
    };

    void append_narrative_notes(std::string& output, std::span<const std::string> notes)
    {
        for (const auto& note : notes) output.append("native-stock-journal-note\t").append(note).push_back('\n');
    }

    U::FStructProperty* narrative_parameter(U::UObject* instance, U::UFunction* function, const NarrativeRow& schema)
    {
        auto* entry = function && function->GetOuterPrivate() == instance->GetClassPrivate() &&
            function->GetNumParms() == 1 && function->GetParmsSize() == schema.type->GetStructureSize() &&
            !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
            ? field<U::FStructProperty>(function, STR("Entry")) : nullptr;
        return entry && entry->GetStruct().Get() == schema.type && entry->GetOffset_Internal() == 0 &&
            entry->HasAnyPropertyFlags(U::CPF_Parm) && !entry->HasAnyPropertyFlags(U::CPF_OutParm) ? entry : nullptr;
    }
