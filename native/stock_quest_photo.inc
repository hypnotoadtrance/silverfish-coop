    namespace photo_hook = U::Hook;
    namespace reflected = silverfish::weather_reflection;
    constexpr auto photo_class = STR("/Game/Classes/Actors/ActorAssets/CameraTarget_BP.CameraTarget_BP_C");
    constexpr auto photo_fn = STR("/Game/Classes/Actors/ActorAssets/CameraTarget_BP.CameraTarget_BP_C:TakePhoto");
    constexpr auto quarry_world = STR("/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P.Quarry_01_P");
    constexpr auto quarry_actor =
        STR("/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P.Quarry_01_P:PersistentLevel.StaticMeshActor_1147");
    constexpr std::size_t photo_queue_limit = 16;
    constexpr std::size_t photo_receipt_limit = 128;

    struct PhotoObjective
    {
        std::string reference;
        U::FName key;
        int step{}, final{}, increment{};
        bool once{};
        void* row{};
    };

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
        auto* kind = field<U::FByteProperty>(quests.type, STR("QuestType_47_1031681D471E9929E30B17985E174BBE"));
        auto* objectives = field<U::FArrayProperty>(quests.type, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
        auto* required_flags = field<U::FMapProperty>(component, STR("ReqiredFlags"));
        auto* set_flags = field<U::FMapProperty>(component, STR("SetFlags"));
        if (!handle || handle != find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle")) ||
            !name || !source || !required || !increment || !once || !kind || !objectives ||
            !distance || !threshold || !required_flags || !set_flags ||
            required_flags->ContainerPtrToValuePtr<U::FScriptMap>(component)->Num() != 0 ||
            set_flags->ContainerPtrToValuePtr<U::FScriptMap>(component)->Num() != 0)
            return {};

        const auto range = distance->GetPropertyValueInContainer(component);
        const auto score = threshold->GetPropertyValueInContainer(component);
        if (!std::isfinite(range) || !std::isfinite(score) || range <= 0 || range > 100000 || score <= 0 || score > 1)
            return {};
        const auto* value = tracked->ContainerPtrToValuePtr<void>(component);
        auto* configured = source->GetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(value));
        auto* table = live(configured) ? U::Cast<U::UDataTable>(configured) : nullptr;
        if (!table || table->GetRowStruct().Get() != quests.type) return {};
        const auto key = name->GetPropertyValueInContainer(value);
        auto reference = wire_id(key);
        const auto* recipe = reference.empty() ? nullptr : table->FindRowUnchecked(key);
        auto* row = recipe ? quests.entries.find_value(quests.entries.data(save), key) : nullptr;
        if (!row || kind->GetPropertyValueInContainer(recipe) != 2 ||
            !quests.track->GetPropertyValueInContainer(recipe).IsNone()) return {};
        auto* stock = stock_table(quests);
        if (table != stock)
        {
            const auto path = RC::to_utf8_string(table->GetPathName());
            // The campaign stores one active row per quest name. Require the
            // authored definition to match that row before relaying its progress.
            if (!valid_table_path(path) || (stock && stock->FindRowUnchecked(key)) ||
                !quests.track->GetPropertyValueInContainer(row).IsNone() ||
                !quests.bind_display() || !quests.same_display(recipe, row)) return {};
            reference += '#';
            reference += path;
        }
        const U::FScriptArrayHelper items(objectives, objectives->ContainerPtrToValuePtr<void>(recipe));
        if (items.Num() != 0) return {};
        const auto step = quests.step->GetPropertyValueInContainer(row);
        const auto final = quests.final->GetPropertyValueInContainer(row);
        const auto amount = increment->GetPropertyValueInContainer(component);
        const auto wanted = required->GetPropertyValueInContainer(component);
        if (step < 1 || step >= final || amount < 1 || amount > final - step ||
            final != quests.final->GetPropertyValueInContainer(recipe) || (wanted != -1 && step != wanted))
            return {};
        return PhotoObjective{std::move(reference), key, step, final, amount, once->GetPropertyValueInContainer(component), row};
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

    struct PhotoCapture
    {
        U::UObject* component{};
        int channel{};
        U::FName key;
        int expected{}, final{};
        bool once{};
        std::string body;
    };

    struct DialogueActivation
    {
        journal::DialogueQuest quest;
        std::chrono::steady_clock::time_point expires;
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
        const auto source = reference.find('#');
        return valid_id(reference.substr(0, source)) &&
            (source == reference.npos || valid_table_path(reference.substr(source + 1)));
    }

    std::array<photo_hook::GlobalCallbackId, 6> photo_hooks{
        photo_hook::ERROR_ID, photo_hook::ERROR_ID, photo_hook::ERROR_ID,
        photo_hook::ERROR_ID, photo_hook::ERROR_ID, photo_hook::ERROR_ID};

    struct PhotoMarker
    {
        NameMap flags;
        U::FIntProperty* value{};
        U::FScriptMap* entries{};
        U::FName key;
        RC::StringType flag;

        PhotoMarker(U::UObject* save, std::string_view source)
            : flag(RC::to_wstring(std::format("SilverfishCoop_Photo_Once_{}", source)))
        {
            auto* map = field<U::FMapProperty>(save, STR("Flags"));
            value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
            if (value && value->GetSize() == sizeof(int) && flags.bind(save, STR("Flags"), value, flag_limit))
            {
                entries = flags.data(save);
                key = U::FName(flag.c_str(), U::FNAME_Find);
            }
        }

        bool spent() const
        {
            const auto* entry = entries && !key.IsNone() ? flags.find_value(entries, key) : nullptr;
            return entry && value->GetPropertyValue(entry) == 1;
        }

        bool mark(bool captured)
        {
            if (!entries) return false;
            if (key.IsNone()) key = U::FName(flag.c_str(), U::FNAME_Add);
            auto* entry = key.IsNone() ? nullptr : flags.find_value(entries, key);
            if (!entry && !key.IsNone() && entries->GetMaxIndex() < flag_limit)
                entry = flags.add(entries, key, value);
            if (!entry) return false;
            value->SetPropertyValue(entry, captured ? 1 : 0);
            return spent() == captured;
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
        if (objective->reference == "Photo_BrnzQuarry") repair_quarry_photo(world, component, actor);
        auto path = RC::to_utf8_string(actor->GetPathName());
        auto name = RC::to_utf8_string(component->GetName());
        if (path.size() > 384 || !photo_component_name(name)) return false;
        auto body = std::format("{}|{}|{}", path, name, objective->reference);
        if (!guest && objective->once && PhotoMarker{save, body}.spent()) return true;
        capture = PhotoCapture{component, channel, objective->key, objective->step + objective->increment,
            objective->final, objective->once, std::move(body)};
        return false;
    }

    void complete_photo(U::UObject* component, U::UFunction* function, int channel, bool ran)
    {
        const bool guest = !photo_guest.session.empty();
        auto& active = guest ? photo_guest.capture : photo_host.capture;
        if (!active || active->channel != channel || active->component != component || !exact_shutter(function)) return;
        auto capture = std::exchange(active, std::nullopt);
        if (!ran) return;
        auto* world = U::Cast<U::UWorld>(guest ? photo_guest.world.Get() : photo_host.world.Get());
        auto* save = guest ? guest_save(world, photo_guest.visit, photo_guest.map) : current_photo_host_save(world);
        QuestMap quests;
        if (!save || (guest && save != photo_guest.save.Get()) || !quests.bind(save)) return;
        const auto* row = quests.entries.find_value(quests.entries.data(save), capture->key);
        if (!row || quests.step->GetPropertyValueInContainer(row) != capture->expected ||
            quests.final->GetPropertyValueInContainer(row) != capture->final) return;
        if (guest)
            photo_guest.pending.emplace_back(std::format("native-resident-stock-photo\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                photo_guest.session, photo_guest.visit, photo_guest.scope, photo_guest.map, photo_guest.pawn,
                ++photo_guest.serial, capture->body));
        else if (capture->once)
            PhotoMarker{save, capture->body}.mark(true);
    }
