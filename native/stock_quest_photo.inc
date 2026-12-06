    namespace photo_hook = U::Hook;
    namespace reflected = silverfish::weather_reflection;
    constexpr auto photo_class = STR("/Game/Classes/Actors/ActorAssets/CameraTarget_BP.CameraTarget_BP_C");
    constexpr auto photo_fn = STR("/Game/Classes/Actors/ActorAssets/CameraTarget_BP.CameraTarget_BP_C:TakePhoto");
    constexpr auto quarry_world = STR("/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P.Quarry_01_P");
    constexpr auto quarry_actor =
        STR("/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P.Quarry_01_P:PersistentLevel.StaticMeshActor_1147");
    constexpr std::size_t photo_queue_limit = 16;
    constexpr std::size_t photo_receipt_limit = 128;
    constexpr std::size_t photo_reference_limit = 768;
    constexpr std::string_view photo_flag_reference = "!flags";

    struct PhotoObjective
    {
        std::string reference;
        U::FName key;
        int step{}, final{}, increment{}, required_step{};
        bool once{}, wrong_definition{};
        void* row{};

        bool flag_only() const { return key.IsNone(); }

        bool can_advance() const
        {
            return row && !wrong_definition && step >= 1 && step < final && increment > 0 && increment <= final - step &&
                (required_step == -1 || required_step == step);
        }
    };

    std::optional<std::vector<journal::DialogueFlag>> photo_flag_rows(U::UObject* target, const U::TCHAR* name)
    {
        NameMap flags;
        auto* property = field<U::FMapProperty>(target, name);
        auto* value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
        if (!value || value->GetSize() != sizeof(int) ||
            !flags.bind(target, name, value, static_cast<int>(journal::dialogue_flag_limit))) return {};

        std::vector<journal::DialogueFlag> rows;
        const auto* data = flags.data(target);
        for (int index = 0; index < data->GetMaxIndex(); ++index)
        {
            if (!data->IsValidIndex(index)) continue;
            const auto* entry = data->GetData(index, flags.layout);
            if (!entry) return {};
            auto key = RC::to_utf8_string(flags.key->GetPropertyValue(entry).ToString());
            if (!journal::valid_dialogue_flag(key)) return {};
            rows.push_back({std::move(key), value->GetPropertyValueInContainer(entry)});
        }
        std::ranges::sort(rows, {}, &journal::DialogueFlag::name);
        return rows;
    }

    struct PhotoFlags
    {
        std::vector<journal::DialogueFlag> prerequisites, rewards;
        FlagUpdate update;
        bool operator==(const PhotoFlags&) const = default;

        std::optional<std::vector<journal::DialogueFlag>> expected(const DialogueFlagMap& flags) const
        {
            for (const auto& requirement : prerequisites)
            {
                const U::FName key{RC::to_wstring(requirement.name).c_str(), U::FNAME_Find};
                if (flags.read(key).value_or(0) < *requirement.points) return {};
            }

            auto result = rewards;
            for (auto& reward : result)
            {
                const U::FName key{RC::to_wstring(reward.name).c_str(), U::FNAME_Find};
                const auto prior = flags.read(key);
                if (update == FlagUpdate::settle && prior.value_or(0) >= *reward.points)
                    reward.points = prior;
                if (update == FlagUpdate::add)
                {
                    const auto next = static_cast<std::int64_t>(prior.value_or(0)) + *reward.points;
                    if (!std::in_range<int>(next)) return {};
                    reward.points = static_cast<int>(next);
                }
            }
            return result;
        }
    };

    std::optional<PhotoFlags> photo_flags(U::UObject* component)
    {
        auto prerequisites = photo_flag_rows(component, STR("ReqiredFlags"));
        auto rewards = photo_flag_rows(component, STR("SetFlags"));
        auto* overwrite = field<U::FBoolProperty>(component, STR("FlagOverwite"));
        if (!prerequisites || !rewards || !overwrite) return {};
        return PhotoFlags{std::move(*prerequisites), std::move(*rewards),
            overwrite->GetPropertyValueInContainer(component) ? FlagUpdate::settle : FlagUpdate::add};
    }

    bool photo_definition(QuestMap& quests, const void* recipe)
    {
        if (!recipe) return false;
        auto* kind = field<U::FByteProperty>(quests.type, STR("QuestType_47_1031681D471E9929E30B17985E174BBE"));
        auto* objectives = field<U::FArrayProperty>(quests.type, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
        return kind && objectives && kind->GetPropertyValueInContainer(recipe) == 2 &&
            quests.track->GetPropertyValueInContainer(recipe).IsNone() &&
            U::FScriptArrayHelper(objectives, objectives->ContainerPtrToValuePtr<void>(recipe)).Num() == 0;
    }

    struct PhotoReport
    {
        int before{}, increment{}, required{};
        bool once{};
        PhotoFlags flags;
    };

    std::string photo_report(const PhotoObjective& objective, const PhotoFlags& flags)
    {
        std::string result = std::format(";{},{},{},{},{}", objective.step, objective.increment,
            objective.required_step, static_cast<int>(objective.once), flags.update == FlagUpdate::add ? "a" : "m");
        for (const auto* group : {&flags.prerequisites, &flags.rewards})
        {
            result.push_back(';');
            if (group->empty()) result.push_back('-');
            for (const auto& row : *group)
            {
                if (result.back() != ';') result.push_back(',');
                result.append(std::format("{}:{}", row.name, *row.points));
            }
        }
        return result;
    }

    std::optional<PhotoReport> read_photo_report(std::string_view body, bool flag_only)
    {
        const auto split_fields = [](std::string_view input, char delimiter, auto& result) {
            std::size_t count{};
            for (const auto field : std::views::split(input, delimiter))
            {
                if (count == result.size()) return false;
                result[count++] = std::string_view{field.begin(), field.end()};
            }
            return count == result.size();
        };
        std::array<std::string_view, 3> groups{};
        std::array<std::string_view, 5> fields{};
        if (!split_fields(body, ';', groups) || !split_fields(groups[0], ',', fields)) return {};
        const auto before = number(fields[0]), advance = number(fields[1]), required = number(fields[2]);
        if (!before || !advance || !required || (fields[3] != "0" && fields[3] != "1") ||
            (fields[4] != "a" && fields[4] != "m")) return {};
        if (flag_only ? (*before || *advance || *required || fields[3] != "0") :
            (*before < 1 || *advance < 1 || (*required != -1 && *required != *before))) return {};
        PhotoReport result{*before, *advance, *required, fields[3] == "1",
            {{}, {}, fields[4] == "a" ? FlagUpdate::add : FlagUpdate::settle}};
        const auto read_flags = [](std::string_view group, auto& rows) {
            if (group == "-") return true;
            std::vector<std::string> keys;
            for (const auto field : std::views::split(group, ','))
            {
                auto row = parse_dialogue_flag(std::string_view{field.begin(), field.end()}, ':', false);
                if (!row || rows.size() == journal::dialogue_flag_limit) return false;
                auto key = row->name;
                for (auto& letter : key)
                    if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
                if (std::ranges::find(keys, key) != keys.end()) return false;
                keys.push_back(std::move(key));
                rows.push_back(std::move(*row));
            }
            std::ranges::sort(rows, {}, &journal::DialogueFlag::name);
            return !rows.empty();
        };
        if (!read_flags(groups[1], result.flags.prerequisites) || !read_flags(groups[2], result.flags.rewards) ||
            (flag_only && result.flags.rewards.empty())) return {};
        return result;
    }

    std::optional<PhotoObjective> reported_photo(QuestMap& quests, U::UObject* save, std::string_view reference,
        const PhotoReport& report)
    {
        if (reference == photo_flag_reference) return PhotoObjective{std::string{reference}, {}};
        const auto source = reference.find('#');
        const auto id = reference.substr(0, source);
        const auto key = known_name(id);
        if (!key) return {};
        auto* table = source == reference.npos ? stock_table(quests) : nullptr;
        const auto* recipe = source == reference.npos ? (table ? table->FindRowUnchecked(*key) : nullptr) :
            journal::loaded_template(quests.type, id, reference.substr(source + 1));
        if (!photo_definition(quests, recipe)) return {};
        auto* row = quests.entries.find_value(quests.entries.data(save), *key);
        if (!row || !quests.same_definition(recipe, row)) return {};
        const auto step = quests.step->GetPropertyValueInContainer(row);
        const auto final = quests.final->GetPropertyValueInContainer(recipe);
        if (step < report.before || report.before >= final || report.increment > final - report.before) return {};
        return PhotoObjective{std::string{reference}, *key, step, final, report.increment, report.required,
            report.once, false, row};
    }

    std::optional<PhotoObjective> photo_objective(U::UObject* component, U::UObject* save, QuestMap& quests)
    {
        auto* tracked = field<U::FStructProperty>(component, STR("TrackedQuest"));
        auto* handle = tracked ? tracked->GetStruct().Get() : nullptr;
        auto* name = field<U::FNameProperty>(handle, STR("RowName"));
        auto* source = field<U::FObjectProperty>(handle, STR("DataTable"));
        auto* required = field<U::FIntProperty>(component, STR("Target_QuestStep"));
        auto* increment = field<U::FIntProperty>(component, STR("Add_QuestStep"));
        auto* once = field<U::FBoolProperty>(component, STR("Only_Proc_once"));
        auto* distance = field<U::FDoubleProperty>(component, STR("MaxVisibleDistance"));
        auto* threshold = field<U::FDoubleProperty>(component, STR("SuccessThreshold"));
        if (!handle || handle != find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle")) ||
            !name || !source || !required || !increment || !once || !distance || !threshold)
            return {};

        const auto range = distance->GetPropertyValueInContainer(component);
        const auto score = threshold->GetPropertyValueInContainer(component);
        if (!std::isfinite(range) || !std::isfinite(score) || range <= 0 || range > 100000 || score <= 0 || score > 1)
            return {};
        const auto* value = tracked->ContainerPtrToValuePtr<void>(component);
        const auto key = name->GetPropertyValueInContainer(value);
        if (key.IsNone())
        {
            // The stock shutter awards these flags on each qualifying photo.
            // Its one-shot destruction is part of applying a quest step.
            return PhotoObjective{std::string{photo_flag_reference}, key};
        }
        auto* configured = source->GetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(value));
        auto* table = live(configured) ? U::Cast<U::UDataTable>(configured) : nullptr;
        if (!table || table->GetRowStruct().Get() != quests.type) return {};
        auto reference = wire_id(key);
        const auto* recipe = reference.empty() ? nullptr : table->FindRowUnchecked(key);
        auto* row = recipe ? quests.entries.find_value(quests.entries.data(save), key) : nullptr;
        if (!photo_definition(quests, recipe)) return {};
        auto* stock = stock_table(quests);
        if (table != stock)
        {
            const auto path = RC::to_utf8_string(table->GetPathName());
            if (!valid_table_path(path)) return {};
            reference += '#';
            reference += path;
        }
        const auto final = quests.final->GetPropertyValueInContainer(recipe);
        return PhotoObjective{std::move(reference), key, row ? quests.step->GetPropertyValueInContainer(row) : 0,
            final, increment->GetPropertyValueInContainer(component), required->GetPropertyValueInContainer(component),
            once->GetPropertyValueInContainer(component), row && !quests.same_definition(recipe, row), row};
    }

    bool exact_shutter(U::UFunction* function)
    {
        static const U::FName shutter(STR("TakePhoto"), U::FNAME_Add);
        return function && function->GetFName() == shutter && function == find<U::UFunction>(photo_fn);
    }

    U::AActor* stock_photo_actor(U::UObject* component, U::UWorld* world)
    {
        auto* type = find<U::UClass>(photo_class);
        if (!live(component) || !type || !component->IsA(type) ||
            !exact_shutter(component->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("TakePhoto")})))
            return nullptr;
        auto* actor = U::Cast<U::AActor>(reflected::owner(component));
        auto* destroying = field<U::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        return live(actor) && actor->HasAnyFlags(U::RF_WasLoaded) &&
            silverfish::native_zone::visible_actor_level(actor, world) &&
            destroying && !destroying->GetPropertyValueInContainer(actor) &&
            component->GetOuterPrivate() == actor ? actor : nullptr;
    }

    bool repair_quarry_photo(U::UWorld* world, U::UObject* component, U::AActor* actor)
    {
        if (!live(world) || world->GetPathName() != quarry_world || !exact(actor, STR("/Script/Engine.StaticMeshActor")) ||
            actor->GetPathName() != quarry_actor) return false;
        auto* targets = field<U::FArrayProperty>(component, STR("Targets"));
        auto* points = field<U::FArrayProperty>(component, STR("TargetPoints"));
        auto* element = targets ? U::CastField<U::FObjectProperty>(targets->GetInner()) : nullptr;
        auto* point = points ? U::CastField<U::FStructProperty>(points->GetInner()) : nullptr;
        auto* point_type = point ? point->GetStruct().Get() : nullptr;
        auto* primitive = field<U::FStrProperty>(point_type, STR("Primitive_6_8BEB66464DF62A10BABD8A9ECF81CFDE"));
        auto* bone = field<U::FNameProperty>(point_type, STR("Bone_5_72242274417DBE90A274A88BB32BC0A1"));
        auto* weight = field<U::FDoubleProperty>(point_type, STR("Weight_9_10321D2441683E2EC000A9BBFCDFAB5E"));
        auto* total = field<U::FDoubleProperty>(component, STR("SumOfWeights"));
        auto* mesh = object(actor, STR("StaticMeshComponent"));
        auto* asset = object(mesh, STR("StaticMesh"));
        if (!point || !element || !primitive || !bone || !weight || !total ||
            total->GetPropertyValueInContainer(component) != 1.0 ||
            !exact(mesh, STR("/Script/Engine.StaticMeshComponent")) || reflected::owner(mesh) != actor ||
            object(actor, STR("RootComponent")) != mesh || !live(asset) ||
            asset->GetPathName() != STR("/Game/Assets/StaticMeshes/Mesh_Environment/SM_CliffTop_2.SM_CliffTop_2"))
            return false;

        U::FScriptArrayHelper target_entries(targets, targets->ContainerPtrToValuePtr<void>(component));
        U::FScriptArrayHelper point_entries(points, points->ContainerPtrToValuePtr<void>(component));
        if (target_entries.Num() != 1 || point_entries.Num() != 1) return false;
        const auto* entry = point_entries.GetRawPtr(0);
        const auto& mesh_name = primitive->GetPropertyValueInContainer(entry);
        constexpr std::wstring_view stale = STR("SM_Prop_Whale_Skeleton_01_Head_01");
        if (mesh_name.Len() != stale.size() || !*mesh_name || std::wstring_view{*mesh_name} != stale ||
            !bone->GetPropertyValueInContainer(entry).IsNone() || weight->GetPropertyValueInContainer(entry) != 1.0)
            return false;
        auto* bound = element->GetObjectPropertyValue(target_entries.GetRawPtr(0));
        if (live(bound)) return bound == mesh;
        reflected::Call material{mesh, STR("/Script/Engine.MeshComponent:GetMaterial"), 2, 2 * sizeof(void*)};
        auto* index = material.param<U::FIntProperty>(STR("ElementIndex"), 0, sizeof(int));
        if (!index || !material.object(STR("ReturnValue"), sizeof(void*), STR("/Script/Engine.MaterialInterface"), true) ||
            !element->GetPropertyClass().Get() || !mesh->IsA(element->GetPropertyClass().Get())) return false;
        index->SetPropertyValueInContainer(material.data.data(), 0);
        material.invoke(mesh);
        auto* bronze = material.output(sizeof(void*));
        if (!live(bronze) || bronze->GetPathName() != STR("/Game/Assets/Materials/M_LivingBronze_Small.M_LivingBronze_Small"))
            return false;
        element->SetObjectPropertyValue(target_entries.GetRawPtr(0), mesh);
        return element->GetObjectPropertyValue(target_entries.GetRawPtr(0)) == mesh;
    }

    struct StreamedPhoto
    {
        std::string reference;
        PhotoReport report;
        double threshold{};
        std::vector<journal::DialogueFlag> before_flags;
    };

    struct PhotoCapture
    {
        U::UObject* component{};
        int channel{};
        U::FName key;
        int expected{}, final{};
        bool once{};
        std::string body;
        std::vector<journal::DialogueFlag> expected_flags;
        bool flag_write_observed{};
        std::optional<StreamedPhoto> streamed;
    };

    struct DialogueActivation
    {
        journal::DialogueQuest quest;
        std::chrono::steady_clock::time_point expires;
        std::uint64_t sequence{};
    };

    struct DocumentActivation
    {
        U::FWeakObjectPtr item;
        journal::DialogueQuest quest;
        int channel;
        bool started{};
    };

    struct DialogueEffectCapture
    {
        U::FWeakObjectPtr card;
        journal::DialogueEffects effects;
        std::chrono::steady_clock::time_point expires;
        int channel{-1};
        int script_channel{-1}, mutation_channel{-1};
    };

    struct QuestTriggerCapture
    {
        U::FWeakObjectPtr actor;
        U::FName quest;
        int channel{}, after{}, final{};
        std::string report;
        bool rewards{};
        bool forced{};
        std::string table;
        bool mounted_completion{};
        std::vector<U::FName> reward_flags;
        PropertyValue flags_before;
    };

    struct PhotoGuest
    {
        U::FWeakObjectPtr world, save;
        std::string session, visit, scope, map, pawn;
        std::optional<PhotoCapture> capture;
        std::deque<std::string> pending;
        std::uint64_t serial{};
        std::deque<DialogueActivation> dialogue;
        std::optional<DocumentActivation> document;
        struct DialogueTurnIn
        {
            U::FWeakObjectPtr card;
            std::vector<std::string> targets;
            std::vector<journal::DialogueQuest> activations;
            std::chrono::steady_clock::time_point expires;
        };
        std::optional<DialogueTurnIn> turnin;
        int narrative_channel{-1};
        DialogueEffectCapture effects;
        std::optional<QuestTriggerCapture> trigger;
        struct AggressionCapture
        {
            U::FWeakObjectPtr trigger;
            int channel{};
        };
        std::optional<AggressionCapture> aggression;
    } photo_guest;

    struct PhotoReceipt
    {
        std::string operation, actor, component, reference;
    };

    struct PhotoHost
    {
        U::FWeakObjectPtr world, save, pawn, controller, driver;
        std::deque<PhotoReceipt> receipts;
        std::optional<PhotoCapture> capture;
        std::uint64_t visit{};
        struct DialogueReceipt
        {
            std::string operation, body;
            std::string_view replay{"already-applied"};
        };
        std::deque<DialogueReceipt> dialogue_receipts;
        std::deque<DialogueActivation> dialogue;
        std::optional<DocumentActivation> document;
        DialogueEffectCapture effects;
        std::optional<QuestTriggerCapture> trigger;
        std::deque<std::string> trigger_occurrences;
    } photo_host;
    std::uint64_t photo_host_visit{};

    bool photo_component_name(std::string_view name)
    {
        return valid_id(name) && name.find('.') == name.npos;
    }

    bool valid_photo_reference(std::string_view reference)
    {
        if (reference == photo_flag_reference) return true;
        const auto source = reference.find('#');
        return valid_id(reference.substr(0, source)) &&
            (source == reference.npos || valid_table_path(reference.substr(source + 1)));
    }

    std::array<photo_hook::GlobalCallbackId, 6> photo_hooks{
        photo_hook::ERROR_ID, photo_hook::ERROR_ID, photo_hook::ERROR_ID,
        photo_hook::ERROR_ID, photo_hook::ERROR_ID, photo_hook::ERROR_ID};

    struct PhotoMarker
    {
        RC::StringType flag;

        explicit PhotoMarker(std::string_view source)
            : flag(RC::to_wstring(std::format("SilverfishCoop_Photo_Once_{}", source)))
        {}

        bool spent(const DialogueFlagMap& flags) const
        {
            return flags.read(U::FName{flag.c_str(), U::FNAME_Find}) == 1;
        }

        bool mark(const DialogueFlagMap& flags, U::FScriptMap* entries) const
        {
            if (!entries) return false;
            const U::FName key{flag.c_str(), U::FNAME_Add};
            if (key.IsNone()) return false;
            auto* entry = flags.flags.find_value(entries, key);
            if (!entry && entries->GetMaxIndex() < flag_limit)
                entry = flags.flags.add(entries, key, flags.value);
            if (!entry) return false;
            flags.value->SetPropertyValue(entry, 1);
            return flags.value->GetPropertyValue(entry) == 1;
        }
    };

    U::UObject* current_photo_host_save(U::UWorld* world)
    {
        auto* driver = photo_host.driver.Get();
        return world && photo_host.visit && photo_host.world.Get() == world &&
            live(driver) && object(world, STR("NetDriver")) == driver && object(driver, STR("World")) == world &&
            !object(driver, STR("ServerConnection")) &&
            current_save(world, U::Cast<U::AActor>(photo_host.pawn.Get()), photo_host.controller.Get(),
                photo_host.save.Get()) ? photo_host.save.Get() : nullptr;
    }

    U::FDoubleProperty* photo_visibility(U::UFunction* function)
    {
        auto* visibility = field<U::FDoubleProperty>(function, STR("Visibility"));
        if (!visibility || !visibility->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) ||
            visibility->GetSize() != sizeof(double) || visibility->GetOffset_Internal() < 0 ||
            visibility->GetOffset_Internal() + visibility->GetSize() > function->GetParmsSize()) return nullptr;
        return visibility;
    }

    std::optional<double> read_photo_visibility(U::UFunction* function, const void* args, U::FFrame* frame)
    {
        auto* visibility = photo_visibility(function);
        if (!visibility) return {};
        if (!frame) return args ? std::optional{visibility->GetPropertyValueInContainer(args)} : std::nullopt;
        for (auto [out, remaining] = std::pair{frame->OutParms(), 8}; out && remaining > 0;
             out = out->NextOutParm, --remaining)
            if (out->Property == visibility && out->PropAddr)
                return visibility->GetPropertyValue(out->PropAddr);
        return {};
    }

    bool begin_photo(U::UObject* component, U::UFunction* function, int channel)
    {
        if (!exact_shutter(function)) return false;
        const bool guest = !photo_guest.session.empty();
        auto& capture = guest ? photo_guest.capture : photo_host.capture;
        if (capture || (guest && photo_guest.pending.size() >= photo_queue_limit)) return false;
        auto* world = U::Cast<U::UWorld>(guest ? photo_guest.world.Get() : photo_host.world.Get());
        if (!world) return false;
        auto* actor = stock_photo_actor(component, world);
        if (!actor) return false;
        auto* save = guest ? guest_save(world, photo_guest.visit, photo_guest.map) : current_photo_host_save(world);
        QuestMap quests;
        if (!save || (guest && save != photo_guest.save.Get()) || !quests.bind(save)) return false;
        const auto objective = photo_objective(component, save, quests);
        if (!objective) return false;
        // Stock progress is keyed by row name. A nearby target can use the
        // same name from a different table than the active quest.
        if (objective->wrong_definition) return true;
        auto path = RC::to_utf8_string(actor->GetPathName());
        auto name = RC::to_utf8_string(component->GetName());
        if (path.size() > 384 || !photo_component_name(name)) return false;
        auto body = std::format("{}|{}|{}", path, name, objective->reference);
        DialogueFlagMap flags;
        if (objective->once && !guest && flags.bind(save) && PhotoMarker{body}.spent(flags)) return true;
        if (!objective->flag_only() && !objective->can_advance()) return false;
        if (objective->reference == "Photo_BrnzQuarry") repair_quarry_photo(world, component, actor);
        const auto authored = photo_flags(component);
        if (!authored || (objective->flag_only() && authored->rewards.empty())) return false;
        std::vector<journal::DialogueFlag> expected;
        if (!authored->prerequisites.empty() || !authored->rewards.empty())
        {
            if (!flags.live && !flags.bind(save)) return false;
            auto results = authored->expected(flags);
            if (!results) return false;
            expected = std::move(*results);
        }
        std::optional<StreamedPhoto> streamed;
        if (guest && actor->GetLevel() != object(world, STR("PersistentLevel")))
        {
            const auto report = photo_report(*objective, *authored);
            // Leave space for the scoped input record and the guest's exact pawn.
            if (objective->reference.size() + report.size() <= photo_reference_limit &&
                body.size() + report.size() + photo_guest.map.size() + photo_guest.pawn.size() <= 1370)
            {
                body += report;
                if (!objective->flag_only() && photo_visibility(function))
                {
                    auto* threshold = field<U::FDoubleProperty>(component, STR("SuccessThreshold"));
                    auto before_flags = authored->rewards;
                    for (auto& reward : before_flags)
                        reward.points = flags.read(U::FName{RC::to_wstring(reward.name).c_str(), U::FNAME_Find});
                    streamed.emplace(objective->reference,
                        PhotoReport{objective->step, objective->increment, objective->required_step, objective->once, *authored},
                        threshold->GetPropertyValueInContainer(component), std::move(before_flags));
                }
            }
        }
        capture = PhotoCapture{component, channel, objective->key, objective->step + objective->increment,
            objective->final, objective->once, std::move(body), std::move(expected), false, std::move(streamed)};
        return false;
    }

    void complete_photo(U::UObject* component, U::UFunction* function, const void* parameters, U::FFrame* frame,
        int channel, bool ran, bool flag_write)
    {
        const bool guest = !photo_guest.session.empty();
        auto& active = guest ? photo_guest.capture : photo_host.capture;
        if (!active) return;
        auto* world = U::Cast<U::UWorld>(guest ? photo_guest.world.Get() : photo_host.world.Get());
        if (active->key.IsNone() && flag_write && ran &&
            component == object(world, STR("OwningGameInstance")))
            active->flag_write_observed = true;
        if (active->channel != channel || active->component != component || !exact_shutter(function)) return;
        auto capture = std::exchange(active, std::nullopt);
        if (!ran) return;
        auto* save = guest ? guest_save(world, photo_guest.visit, photo_guest.map) : current_photo_host_save(world);
        if (!save || (guest && save != photo_guest.save.Get())) return;
        QuestMap quests;
        void* local_step{};
        DialogueFlagMap flags;
        if (capture->key.IsNone())
        {
            if (!capture->flag_write_observed) return;
        }
        else
        {
            if (!quests.bind(save)) return;
            auto* row = quests.entries.find_value(quests.entries.data(save), capture->key);
            if (!row || quests.final->GetPropertyValueInContainer(row) != capture->final) return;
            if (quests.step->GetPropertyValueInContainer(row) != capture->expected)
            {
                // Some streamed targets return a qualified shot without advancing the local journal.
                // Only recover the exact direct step captured before the stock shutter ran.
                if (!capture->streamed) return;
                const auto& streamed = *capture->streamed;
                const auto score = read_photo_visibility(function, parameters, frame);
                if (!score || !std::isfinite(*score) || *score < streamed.threshold || *score > 1.) return;
                const auto& report = streamed.report;
                const auto objective = reported_photo(quests, save, streamed.reference, report);
                if (!objective || !objective->can_advance() || objective->row != row || objective->step != report.before) return;
                if (!report.flags.prerequisites.empty() || !report.flags.rewards.empty())
                {
                    if (!flags.bind(save) || !flags.matches(streamed.before_flags) ||
                        report.flags.expected(flags) != std::optional{capture->expected_flags}) return;
                }
                local_step = row;
            }
        }
        if (!local_step && !capture->expected_flags.empty() && (!flags.bind(save) || !flags.matches(capture->expected_flags))) return;
        if (guest)
        {
            photo_guest.pending.emplace_back(std::format("native-resident-stock-photo\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                photo_guest.session, photo_guest.visit, photo_guest.scope, photo_guest.map, photo_guest.pawn,
                ++photo_guest.serial, capture->body));
            if (local_step)
            {
                // The shared receipt applies campaign rewards. Only preview the guest's journal step here.
                quests.step->SetPropertyValueInContainer(local_step, capture->expected);
            }
        }
        else if (capture->once || !capture->expected_flags.empty())
        {
            if (!flags.live && !flags.bind(save)) return;
            // A missing flag stays missing when stock overwrites only higher values.
            std::erase_if(capture->expected_flags, [](const auto& row) { return !row.points; });
            const auto staged = capture->expected_flags.empty() ? flags.copy() :
                flags.stage(capture->expected_flags, FlagUpdate::observe);
            if (staged && (!capture->once || PhotoMarker{capture->body}.mark(flags, static_cast<U::FScriptMap*>(staged.get()))))
                flags.commit(staged);
        }
    }
