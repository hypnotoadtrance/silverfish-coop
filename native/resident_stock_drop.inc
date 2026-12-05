    // Shared by stock context Drop, Ctrl-click, and dragging rows or split portions to Nearby.
    constexpr auto stock_drop_take = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C:TakeCard");
    constexpr auto stock_slot_drop_take = STR("/Game/Classes/GUI/New/Components/ItemSlot.ItemSlot_C:TakeCard");
    constexpr auto stock_drop_insert = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C:InsertItem");
    constexpr auto stock_drop_add = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C:AddItem");
    constexpr std::size_t max_stock_drop_records = 64;
    constexpr std::size_t max_stock_drop_actors = 256;

    struct StockDropEquipment
    {
        Unreal::FWeakObjectPtr held;
        Guid guid;
        int slot;
    };

    struct StockDropSource
    {
        Unreal::FWeakObjectPtr screen, type;
        Guid guid{};
        silverfish::loot_escrow::StockRow stock;
        Guid split_source{};
        int split_remaining{};
        std::optional<StockDropEquipment> equipment;
    };

    struct StockDropAttempt
    {
        StockCall call;
        const Unreal::FFrame* frame;
        Unreal::FWeakObjectPtr screen;
        Unreal::FStructProperty* item;
        Unreal::FObjectProperty* birth;
        Unreal::FBoolProperty* success;
        Unreal::FIntProperty* index;
    };

    struct StockDropActor
    {
        Unreal::FWeakObjectPtr actor;
        std::string name;
    };

    struct StockDropRecord
    {
        std::uint64_t sequence;
        std::string body;
        std::optional<StockDropEquipment> equipment;
    };

    struct ResidentDropScope
    {
        Unreal::FWeakObjectPtr world, driver, instance, pawn, controller, save;
        std::string scope, session, visit, map;
        bool host{};
        StockDropSource source;
        std::optional<StockDropAttempt> attempt;
        std::deque<StockDropRecord> records;
        std::map<Unreal::UObject*, StockDropActor> actors;
    };

    thread_local ResidentDropScope resident_drop;
    thread_local std::uint64_t resident_drop_sequence{};

    bool resident_drop_current()
    {
        const auto& scope = resident_drop;
        auto* world = static_cast<Unreal::UWorld*>(scope.world.Get());
        auto* driver = scope.driver.Get();
        auto* pawn = scope.pawn.Get();
        auto* controller = scope.controller.Get();
        auto* instance = scope.instance.Get();
        auto* save = scope.save.Get();
        if (!live(world) || !live(driver) || !live(pawn) || !live(controller) || !live(instance) || !live(save) ||
            object_field(world, STR("NetDriver")) != driver || object_field(world, STR("OwningGameInstance")) != instance ||
            object_field(pawn, STR("Controller")) != controller || object_field(controller, STR("Pawn")) != pawn ||
            object_field(pawn, STR("Save")) != save || object_field(instance, STR("SaveSlot_Ref")) != save ||
            static_cast<Unreal::AActor*>(pawn)->GetWorld() != world) return false;
        return scope.host ? silverfish::native_host_resume::ordinary_active() :
            silverfish::native_guest_join::ordinary_visit_matches(world, scope.session, scope.visit, scope.map, scope.scope);
    }

    bool resident_drop_menu(Unreal::UObject* screen)
    {
        auto* pawn = resident_drop.pawn.Get();
        auto* controller = resident_drop.controller.Get();
        auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        auto* manager = object_field(screen, STR("ItemManager"));
        return exact_class(screen, inventory_screen_path) && exact_class(manager, manager_path) && dead &&
            !dead->GetPropertyValueInContainer(pawn) && object_field(screen, STR("PlayerFP")) == pawn &&
            object_field(screen, STR("GameInstanceFP")) == resident_drop.instance.Get() &&
            object_field(manager, STR("ParentScreen")) == screen &&
            array_has_widget(controller, STR("MenuStack"), screen, true) &&
            same_widget_player(manager, controller, pawn);
    }

    template<class T>
    bool stock_drop_parameter(T* property, Unreal::UFunction* function, int offset, bool output = false)
    {
        return property && property->GetArrayDim() == 1 && property->GetOffset_Internal() == offset &&
            offset + property->GetSize() <= function->GetParmsSize() &&
            property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
            property->HasAnyPropertyFlags(Unreal::CPF_OutParm) == output &&
            !property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm);
    }

    void* stock_drop_output(Unreal::FFrame& frame, const Unreal::FProperty* property)
    {
        int remaining = frame.Node()->GetNumParms();
        for (auto* entry = frame.OutParms(); entry && remaining > 0; --remaining, entry = entry->NextOutParm)
            if (entry->Property == property) return entry->PropAddr;
        return nullptr;
    }

    void resident_drop_take_pre(Iteration& iteration, Unreal::UObject* panel, Unreal::UFunction* function, const void* args)
    {
        static const Unreal::FName take{STR("TakeCard")};
        if (resident_drop.scope.empty() || !function || function->GetFName() != take || !args ||
            iteration.OriginalFunctionCallPrevented() || !live(panel) ||
            function->GetOuterPrivate() != panel->GetClassPrivate() || function->GetNumParms() != 3 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;

        const bool backpack = function == find<Unreal::UFunction>(stock_drop_take);
        if (!backpack && function != find<Unreal::UFunction>(stock_slot_drop_take)) return;
        auto* manager = object_field(panel, STR("ItemManager"));
        auto* screen = object_field(manager, STR("ParentScreen"));
        if (!resident_drop_current() || !resident_drop_menu(screen)) return;
        auto* pawn = resident_drop.pawn.Get();
        auto* controller = resident_drop.controller.Get();
        auto* instance = resident_drop.instance.Get();
        const auto slot = backpack ? std::nullopt : stock_equipment_source_slot(manager, screen, panel, controller, pawn, instance);
        if (backpack ? (object_field(screen, STR("BackpackPanel")) != panel || !exact_backpack_panel(panel, manager) ||
                        object_field(panel, STR("Target")) != instance) : !slot) return;

        resident_drop.source = {};
        auto* input = field<Unreal::FObjectProperty>(function, STR("ItemCard"));
        if (!stock_drop_parameter(input, function, 0)) return;
        auto* card = object_value(input, args);
        const auto item = card_item(card);
        const GuidFields identity(item.structure);
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(
            field<Unreal::FClassProperty>(item.structure, item_class_name), item.value));
        auto* never_drop = field<Unreal::FBoolProperty>(item.structure, item_never_drop_name);
        auto* card_row = field<Unreal::FStructProperty>(card, STR("Item"));
        auto* ammo = field<Unreal::FIntProperty>(item.structure, item_ammo_name);
        if (!type || !item.value || !identity.valid() || !never_drop || !card_row || !ammo || item.panel != panel ||
            never_drop->GetPropertyValueInContainer(item.value) || object_field(card, STR("ItemManager")) != manager ||
            !same_widget_player(card, controller, pawn) ||
            (backpack ? !array_has_widget(panel, STR("Cards"), card, false) : object_field(panel, STR("ItemCard")) != card)) return;

        const auto guid = identity.read(item.value);
        auto* save = resident_drop.save.Get();
        const auto rounds = ammo->GetPropertyValueInContainer(item.value);
        const auto* row = guid != Guid{} ? exact_canonical_drop_row(save, item, guid, rounds, type, slot) : nullptr;
        if (!row || !card_row->Identical(row, item.value)) return;
        auto stock = silverfish::loot_escrow::export_stock_inventory_row(save, card_row, row);
        if (!stock) return;
        resident_drop.source = {screen, type, guid, std::move(*stock)};
        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (slot && *slot < 8 && selected && selected->GetPropertyValueInContainer(save) == *slot)
        {
            auto* held = object_field(pawn, STR("EquipedItem"));
            if (live(held) && held->GetClassPrivate() == type)
                resident_drop.source.equipment = StockDropEquipment{held, guid, *slot};
        }
    }

    void resident_drop_split_cursor(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function)
    {
        if (!entries || resident_drop.scope.empty() || !function || !live(manager) ||
            function->GetFName() != entries->move_to_cursor || iteration.OriginalFunctionCallPrevented() ||
            !exact_class(manager, manager_path) || function->GetOuterPrivate() != manager->GetClassPrivate() ||
            function->GetNumParms() != 1 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || !resident_drop_current()) return;

        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        auto* splitting = field<Unreal::FBoolProperty>(manager, STR("IsSplittingStack"));
        if (!resident_drop_menu(screen) || !exact_backpack_panel(panel, manager) ||
            object_field(panel, STR("Target")) != resident_drop.instance.Get() ||
            !splitting || !splitting->GetPropertyValueInContainer(manager) ||
            !exact_class(popup, split_popup_path) || !same_widget_player(popup)) return;

        auto* card = object_field(popup, STR("ItemCard"));
        if (!exact_class(card, card_path) || !same_widget_player(card) ||
            object_field(card, STR("ItemManager")) != manager || !array_has_widget(panel, STR("Cards"), card, false)) return;
        const auto original = card_item(card);
        const auto held = inventory_item(manager, STR("HeldItem"));
        const GuidFields fields(held.structure);
        auto* held_row = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        auto* classes = field<Unreal::FClassProperty>(held.structure, item_class_name);
        auto* units = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
        auto* never_drop = field<Unreal::FBoolProperty>(held.structure, item_never_drop_name);
        auto* count = field<Unreal::FIntProperty>(popup, STR("Count"));
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(classes, held.value));
        if (original.panel != panel || !original.value || !held.value || original.structure != held.structure ||
            !fields.valid() || !held_row || !units || !never_drop || !count ||
            object_value(classes, original.value) != type ||
            !silverfish::drop_item_class::stacks(type).value_or(false) ||
            never_drop->GetPropertyValueInContainer(held.value)) return;

        const auto source = fields.read(original.value);
        const auto portion = fields.read(held.value);
        const int remaining = units->GetPropertyValueInContainer(original.value);
        const int quantity = units->GetPropertyValueInContainer(held.value);
        auto* save = resident_drop.save.Get();
        if (source == Guid{} || portion == Guid{} || source == portion || remaining < 1 || quantity < 1 ||
            remaining > std::numeric_limits<int>::max() - quantity ||
            count->GetPropertyValueInContainer(popup) != quantity ||
            !exact_canonical_drop_row(save, original, source, remaining, type)) return;
        const auto in_inventory = resident_use_row(save, held.structure, type, portion);
        if (!in_inventory || in_inventory->value) return;
        if (auto stock = silverfish::loot_escrow::export_stock_inventory_row(save, held_row, held.value))
            resident_drop.source = {screen, type, portion, std::move(*stock), source, remaining};
    }

    void resident_drop_source_pre(Iteration& iteration, Unreal::UObject* object, Unreal::UFunction* function, const void* args)
    {
        if (resident_drop.scope.empty() || !function || !entries) return;
        static const Unreal::FName take{STR("TakeCard")};
        const auto name = function->GetFName();
        if (name == entries->move_to_cursor)
            resident_drop_split_cursor(iteration, object, function);
        else if (name == entries->clear_held && resident_drop.source.split_source != Guid{} &&
                 object_field(resident_drop.source.screen.Get(), STR("ItemManager")) == object && !resident_drop.attempt)
            resident_drop.source = {};
        else if (name == take)
            resident_drop_take_pre(iteration, object, function, args);
    }

    void resident_drop_floor_pre(Iteration& iteration, Unreal::UObject* screen, StockCall call, Unreal::FFrame& frame)
    {
        const auto& source = resident_drop.source;
        auto* function = frame.Node();
        static const Unreal::FName add{STR("AddItem")};
        if (source.guid == Guid{} || resident_drop.attempt || !function || function->GetFName() != add ||
            screen != source.screen.Get() || iteration.OriginalFunctionCallPrevented() ||
            function->GetOuterPrivate() != screen->GetClassPrivate() || function->GetNumParms() != 6 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !frame.Locals() || !resident_drop_current() || !resident_drop_menu(screen)) return;

        auto* manager = object_field(screen, STR("ItemManager"));
        auto* floor = object_field(screen, STR("FloorPanel"));
        auto* floor_index = field<Unreal::FIntProperty>(floor, STR("InventoryIndex"));
        auto* parent = frame.PreviousFrame();
        if (!exact_class(floor, panel_path) || object_field(manager, STR("DropLocation")) != floor ||
            object_field(floor, STR("Target")) != screen || object_field(floor, STR("ItemManager")) != manager ||
            !floor_index || floor_index->GetPropertyValueInContainer(floor) != 0 || !parent || parent->Object() != floor ||
            parent->Node() != find<Unreal::UFunction>(stock_drop_insert) ||
            function != find<Unreal::UFunction>(stock_drop_add)) return;

        auto* item = field<Unreal::FStructProperty>(function, STR("Item"));
        auto* inventory = field<Unreal::FIntProperty>(function, STR("Inventory"));
        auto* success = field<Unreal::FBoolProperty>(function, STR("Success"));
        auto* index = field<Unreal::FIntProperty>(function, STR("Index"));
        auto* stacked = field<Unreal::FBoolProperty>(function, STR("ItemWasStacked"));
        auto* birth = field<Unreal::FObjectProperty>(function, STR("CallFunc_SpawnItemActor_Actor"));
        if (!stock_drop_parameter(item, function, 0) || item->GetSize() != 0x50 ||
            !stock_drop_parameter(inventory, function, 0x50) || inventory->GetPropertyValueInContainer(frame.Locals()) != 0 ||
            !stock_drop_parameter(success, function, 0x58, true) || !stock_drop_parameter(index, function, 0x5C, true) ||
            !stock_drop_parameter(stacked, function, 0x60, true) || !birth || birth->GetOffset_Internal() != 0x190 ||
            birth->HasAnyPropertyFlags(Unreal::CPF_Parm)) return;

        auto* schema = item->GetStruct().Get();
        const auto held = inventory_item(manager, STR("HeldItem"));
        const GuidFields identity(schema);
        const auto* value = item->ContainerPtrToValuePtr<void>(frame.Locals());
        auto* type = Unreal::Cast<Unreal::UClass>(source.type.Get());
        auto* saved_class = field<Unreal::FClassProperty>(schema, item_class_name);
        if (!type || !item_struct(item, held.structure) || !identity.valid() || identity.read(value) != source.guid ||
            object_value(saved_class, value) != type || !item->Identical(value, held.value)) return;
        auto* save = resident_drop.save.Get();
        const auto row = resident_use_row(save, schema, type, source.guid);
        if (!row || row->value) return;

        auto& actors = resident_drop.actors;
        std::erase_if(actors, [](const auto& entry) { return !live(entry.second.actor.Get()); });
        if (resident_drop.records.size() >= max_stock_drop_records || actors.size() >= max_stock_drop_actors ||
            resident_drop_sequence >= static_cast<std::uint64_t>(max_drop_sequence))
        {
            auto* success_value = stock_drop_output(frame, success);
            auto* index_value = stock_drop_output(frame, index);
            auto* stacked_value = stock_drop_output(frame, stacked);
            if (!success_value || !index_value || !stacked_value) return;
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented())
            {
                success->SetPropertyValue(success_value, false);
                index->SetPropertyValue(index_value, -1);
                stacked->SetPropertyValue(stacked_value, false);
            }
            return;
        }

        resident_drop.attempt.emplace(StockDropAttempt{call, &frame, screen, item, birth, success, index});
    }

    bool resident_drop_floor_contains(Unreal::UObject* screen, Unreal::UObject* actor, int index)
    {
        auto* floor = field<Unreal::FArrayProperty>(screen, STR("FloorActors"));
        auto* property = floor ? Unreal::CastField<Unreal::FObjectProperty>(floor->GetInner()) : nullptr;
        if (!property || index < 0) return false;
        Unreal::FScriptArrayHelper actors(floor, floor->ContainerPtrToValuePtr<void>(screen));
        return index < actors.Num() && property->GetObjectPropertyValue(actors.GetRawPtr(index)) == actor;
    }

    void resident_drop_floor_post(Iteration& iteration, Unreal::UObject* screen, StockCall call, Unreal::FFrame& frame)
    {
        auto& attempt = resident_drop.attempt;
        if (!attempt || attempt->call != call || attempt->frame != &frame || attempt->screen.Get() != screen) return;
        const auto completed = *std::exchange(attempt, std::nullopt);
        auto source = std::exchange(resident_drop.source, {});
        if (iteration.OriginalFunctionCallPrevented() || !resident_drop_current() || !frame.Locals()) return;
        const auto* success = stock_drop_output(frame, completed.success);
        const auto* index = stock_drop_output(frame, completed.index);
        auto* actor = object_value(completed.birth, frame.Locals());
        auto* world = static_cast<Unreal::UWorld*>(resident_drop.world.Get());
        if (!success || !completed.success->GetPropertyValue(success) || !index ||
            !live(actor) || actor->GetClassPrivate() != source.type.Get() ||
            !silverfish::native_guest_drop_maps::persistent_actor(static_cast<Unreal::AActor*>(actor), world) ||
            object_field(actor, STR("Owner")) != resident_drop.pawn.Get() ||
            !resident_drop_floor_contains(screen, actor, completed.index->GetPropertyValue(index))) return;

        auto* mode = field<Unreal::FByteProperty>(actor, STR("Item_RespawnMode"));
        auto* replicates = field<Unreal::FBoolProperty>(actor, STR("bReplicates"));
        auto* stacks = field<Unreal::FBoolProperty>(actor, STR("Stacks"));
        if (!mode || mode->GetPropertyValueInContainer(actor) != 0 || !replicates ||
            replicates->GetPropertyValueInContainer(actor) || !stacks) return;

        auto* save = resident_drop.save.Get();
        const auto* value = completed.item->ContainerPtrToValuePtr<void>(frame.Locals());
        auto row = silverfish::loot_escrow::export_stock_drop(save, completed.item, value, actor);
        if (!row || row->row.guid != source.stock.guid || row->row.class_path != source.stock.class_path ||
            row->row.text != source.stock.text) return;
        const auto count = stacks->GetPropertyValueInContainer(actor) ? row->ammo : 1;
        if (count < 1) return;
        constexpr std::array limits{1e7, 1e7, 1e7, 360., 360., 360., 100., 100., 100.};
        for (std::size_t axis = 0; axis < row->transform.size(); ++axis)
            if (std::abs(row->transform[axis]) > limits[axis] || (axis >= 6 && row->transform[axis] == 0)) return;

        std::string body = std::format("{}\t{}\t{}\t{}\t{}", row->actor_name, row->row.guid, row->row.class_path,
                                       count, row->ammo);
        for (const auto value : row->transform) body.append(std::format("\t{:.17g}", value));
        body.push_back('\t');
        body.append(row->row.text);
        if (source.split_source != Guid{})
        {
            const auto source_name = format_guid(source.split_source);
            body.push_back('\t');
            body.append(source_name.data(), source_name.size());
            body.push_back('\t');
            body.append(std::to_string(source.split_remaining));
        }
        const auto inserted = resident_drop.actors.try_emplace(actor, StockDropActor{actor, std::move(row->actor_name)});
        if (inserted.second)
        {
            if (source.equipment && source.equipment->held.Get() == actor) source.equipment.reset();
            resident_drop.records.push_back({++resident_drop_sequence, std::move(body), source.equipment});
        }
    }

    void resident_drop_guard(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, const void* args)
    {
        if ((resident_drop.actors.empty() && !silverfish::stock_enemy_drops::has_ordinary_drops()) ||
            !function || iteration.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetFName();
        static const Unreal::FName interact{STR("SendInteractionToActor")};
        static const Unreal::FName store{STR("PutInInventory")};
        static const Unreal::FName pickup{STR("PickUp_Object")};
        static const Unreal::FName add{STR("AddItemToInventory")};
        if (name == interact || name == store || name == pickup)
        {
            if (silverfish::native_transport::resident_drop_waiting_for_adoption(context))
                iteration.PreventOriginalFunctionCall();
            return;
        }
        if (name != add || context != resident_drop.instance.Get() || !args) return;
        auto* item = field<Unreal::FObjectProperty>(function, STR("Item"));
        if (stock_drop_parameter(item, function, 0) &&
            silverfish::native_transport::resident_drop_waiting_for_adoption(object_value(item, args)))
            iteration.PreventOriginalFunctionCall();
    }
