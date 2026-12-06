// Included after the private stock placed pickup fixture.
#include <charconv>
#include <map>
#if defined(SILVERFISH_PRIVATE_DROP_MATERIALIZE)
namespace silverfish::stock_drop_fixture
{
    loot_escrow::StockDropBody materialize(RC::Unreal::UWorld*, RC::Unreal::UObject*, RC::Unreal::UObject*,
        std::string_view, const std::array<double, 9>&);
    unsigned publish(RC::Unreal::UWorld*, RC::Unreal::AActor*);
    RC::Unreal::AActor* resolve(RC::Unreal::UWorld*, unsigned);
}
#endif
namespace
{
    constexpr auto stock_drop_screen_class = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C");
    constexpr auto stock_drop_ammo_class = STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C");
    constexpr auto stock_drop_ammo_asset = STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP");
    constexpr auto stock_drop_campfire = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.SavePoint_BP_C_3");
    constexpr int stock_drop_ammo_units = 9;

    bool stock_inventory_drop_fixture_enabled()
    {
        return zone_fixture_enabled() && stock_inventory_fixture_enabled() && stock_crate_fixture_enabled() &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_INVENTORY_DROP_PROOF");
    }

    struct StockDropKind
    {
        bool stack;
        const U::TCHAR *klass, *asset;
        int rounds;
        int slot{-1}; // Stock equipment array, followed by head and body.
        int split_units{};
    };

    std::optional<StockDropKind> stock_drop_kind(std::string_view name)
    {
        if (name == "rifle" || name == "rifle-grip-host" || name == "rifle-grip-guest")
            return StockDropKind{false, stock_merchant_obrez, stock_merchant_obrez_asset, stock_merchant_rounds};
        if (name == "ammo" || name == "ammo-retire-host" || name == "ammo-retire-guest")
            return StockDropKind{true, stock_drop_ammo_class, stock_drop_ammo_asset, stock_drop_ammo_units};
        if (name == "ammo-large") return StockDropKind{true, stock_drop_ammo_class, stock_drop_ammo_asset, 203};
        if (name == "ammo-split-guest")
            return StockDropKind{true, stock_drop_ammo_class, stock_drop_ammo_asset, 207, -1, 201};
        if (name == "ammo-split-host")
            return StockDropKind{true, stock_drop_ammo_class, stock_drop_ammo_asset, stock_drop_ammo_units, -1, 3};
        if (name == "rifle-quick") return StockDropKind{false, stock_merchant_obrez, stock_merchant_obrez_asset, stock_merchant_rounds, 0};
        if (name == "sidearm-held-host" || name == "sidearm-held-guest")
            return StockDropKind{false, STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"),
                STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol"), 4, 1};
        if (name == "utility") return StockDropKind{false, STR("/Game/Classes/Equipment/Eqp_Flashlight.Eqp_Flashlight_C"),
            STR("/Game/Classes/Equipment/Eqp_Flashlight.Eqp_Flashlight"), 0, 5};
        if (name == "head") return StockDropKind{false, STR("/Game/Classes/Armor_Items/Helm_FaceMask.Helm_FaceMask_C"),
            STR("/Game/Classes/Armor_Items/Helm_FaceMask.Helm_FaceMask"), 0, 8};
        if (name == "body") return StockDropKind{false, STR("/Game/Classes/Armor_Items/Armor_Contractor.Armor_Contractor_C"),
            STR("/Game/Classes/Armor_Items/Armor_Contractor.Armor_Contractor"), 0, 9};
        return {};
    }

    void* stock_drop_slot_row(U::UObject* save, const MerchantItems& items, int slot)
    {
        if (slot < 0) return nullptr;
        if (slot >= 8)
        {
            auto* row = field<U::FStructProperty>(save, slot == 8 ? STR("PlayerHelmet") : STR("PlayerArmor"));
            return row && row->GetStruct().Get() == items.row ? row->ContainerPtrToValuePtr<void>(save) : nullptr;
        }
        auto* equipment = items.array(save, STR("PlayerEquipment"));
        if (!equipment) return nullptr;
        U::FScriptArrayHelper rows(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        return slot < rows.Num() && rows.Num() <= stock_merchant_row_limit ? rows.GetRawPtr(slot) : nullptr;
    }

    std::optional<std::string> stock_drop_inventory(U::UObject* save, const StockDropKind& kind, const MerchantItems& items)
    {
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* type = load_fixture_item_class(kind.klass, kind.asset);
        if (!backpack || !type) return {};
        U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() > stock_merchant_row_limit) return {};
        std::map<std::string, int> matching;
        const auto capture = [&](const void* row) {
            if (items.type(row) != type) return true;
            const auto guid = items.identity(row);
            const auto stored_rounds = items.rounds->GetPropertyValueInContainer(row);
            // Non-ammunition equipment can carry the stock no-magazine sentinel.
            const auto rounds = kind.rounds == 0 && stored_rounds == -1 ? 0 : stored_rounds;
            return guid != MerchantGuid{} && rounds >= 0 && rounds <= 1000000 &&
                matching.try_emplace(stock_merchant_identity(guid), rounds).second;
        };
        for (int index = 0; index < rows.Num(); ++index)
            if (!capture(rows.GetRawPtr(index))) return {};
        if (kind.slot >= 0)
        {
            const auto* equipped = stock_drop_slot_row(save, items, kind.slot);
            if (!equipped || !capture(equipped)) return {};
        }
        std::string result;
        for (const auto& [guid, rounds] : matching)
        {
            if (!result.empty()) result += ',';
            result += std::format("{}:{}", guid, rounds);
        }
        return result.empty() ? "-" : result;
    }

    bool stock_drop_seed(U::UObject* save, U::AActor* pawn, const MerchantItems& items,
        const StockDropKind& kind, const MerchantGuid& guid)
    {
        if (!kind.stack && kind.slot < 0)
            return stock_merchant_seed_rifle(save, pawn, items, guid) == guid;
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* row = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
        auto* type = load_fixture_item_class(kind.klass, kind.asset);
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        if (!row || !merchant_calls::valid(defaults) || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            defaults->GetClassPrivate() != type ||
            !bool_field(defaults, STR("Stacks"), kind.stack)) return false;
        U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() >= stock_merchant_row_limit) return false;
        for (int index = 0; index < rows.Num(); ++index)
            if (items.identity(rows.GetRawPtr(index)) == guid) return false;
        const auto destroy = [row](void* value) { row->DestroyAndFreeValue(value); };
        const std::unique_ptr<void, decltype(destroy)> value(row->AllocateAndInitializeValue(), destroy);
        if (!value || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, value.get()) || items.type(value.get()) != type ||
            (kind.stack && items.rounds->GetPropertyValueInContainer(value.get()) != stock_drop_ammo_units))
            return false;
        if (kind.stack && kind.rounds != stock_drop_ammo_units)
        {
            auto* unit_value = field<U::FIntProperty>(defaults, STR("Value"));
            auto* unit_weight = field<U::FDoubleProperty>(defaults, STR("Weight"));
            auto* total_value = field<U::FIntProperty>(items.row, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
            auto* total_weight = field<U::FDoubleProperty>(items.row, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
            if (!unit_value || !unit_weight || !total_value || !total_weight) return false;
            total_value->SetPropertyValueInContainer(value.get(), kind.rounds * unit_value->GetPropertyValueInContainer(defaults));
            total_weight->SetPropertyValueInContainer(value.get(), kind.rounds * unit_weight->GetPropertyValueInContainer(defaults));
        }
        items.rounds->SetPropertyValueInContainer(value.get(), kind.rounds);
        std::memcpy(items.guid->ContainerPtrToValuePtr<void>(value.get()), guid.data(), sizeof(guid));
        if (kind.slot >= 0)
        {
            auto* slot = stock_drop_slot_row(save, items, kind.slot);
            if (!slot || items.identity(slot) == guid) return false;
            // Stage a saved loadout. Preserve any starter gear in the test backpack.
            if (items.type(slot)) row->CopyCompleteValue(rows.GetRawPtr(rows.AddValue()), slot);
            row->CopyCompleteValue(slot, value.get());
            return row->Identical(slot, value.get());
        }
        const int index = rows.AddValue();
        row->CopyCompleteValue(rows.GetRawPtr(index), value.get());
        if (row->Identical(rows.GetRawPtr(index), value.get())) return true;
        rows.RemoveValues(index, 1);
        return false;
    }

    bool stock_drop_menu(const Seat& seat, MerchantMenu& menu)
    {
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        menu.screen = stack.at(0);
        if (stack.size() != 1 || !exact(menu.screen, stock_drop_screen_class) ||
            menu.screen->GetWorld() != seat.world.Get() || !mounted(menu.screen)) return false;
        merchant_calls::Call owner{menu.screen, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        owner.invoke(menu.screen);
        if (owner.output(0) != seat.pawn.Get()) return false;
        menu.manager = object_field(menu.screen, STR("ItemManager"));
        menu.backpack = object_field(menu.screen, STR("BackpackPanel"));
        menu.panel = object_field(menu.screen, STR("FloorPanel"));
        return exact(menu.manager, stock_merchant_manager) && live(menu.backpack) && live(menu.panel) &&
            object_field(menu.backpack, STR("Target")) == seat.instance.Get() &&
            object_field(menu.manager, STR("ParentScreen")) == menu.screen &&
            object_field(menu.backpack, STR("ItemManager")) == menu.manager &&
            object_field(menu.panel, STR("ItemManager")) == menu.manager;
    }

    U::UObject* stock_drop_card(const MerchantMenu& menu, U::UObject* panel, const MerchantItems& items,
        const MerchantGuid& guid, const U::UClass* type, int rounds)
    {
        ObjectArray cards(panel, STR("Cards"));
        if (guid == MerchantGuid{} || !type || cards.size() < 1 || cards.size() > stock_merchant_row_limit) return nullptr;
        U::UObject* found{};
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* card = cards.at(index);
            if (!exact(card, stock_merchant_card) || object_field(card, STR("InventoryWidget")) != panel ||
                object_field(card, STR("ItemManager")) != menu.manager) continue;
            auto* item = field<U::FStructProperty>(card, STR("Item"));
            if (!item || item->GetStruct().Get() != items.row) continue;
            const auto* row = item->ContainerPtrToValuePtr<void>(card);
            if (items.identity(row) != guid) continue;
            if (found || items.type(row) != type ||
                (rounds >= 0 && items.rounds->GetPropertyValueInContainer(row) != rounds)) return nullptr;
            found = card;
        }
        return found;
    }

    bool stock_drop_context(const MerchantMenu& menu, U::UObject* card, const U::TCHAR* action)
    {
        auto* open = stock_merchant_method(menu.manager, STR("OpenContextMenu"), 1, sizeof(void*));
        auto* input = field<U::FObjectProperty>(open, STR("ItemCard"));
        auto* invoke = stock_merchant_method(menu.manager, action, 0, 0);
        if (!card || !input || input->GetOffset_Internal() != 0 || !input->HasAnyPropertyFlags(U::CPF_Parm) ||
            input->GetPropertyClass().Get() != find<U::UClass>(stock_merchant_card) || !invoke) return false;
        menu.manager->ProcessEvent(open, &card);
        auto* context = object_field(menu.manager, STR("ItemContextMenu"));
        if (!exact(context, stock_merchant_context) || object_field(context, STR("Item Card")) != card ||
            object_field(context, STR("ItemManager")) != menu.manager ||
            merchant_calls::read_bool(context, STR("/Script/UMG.Widget:IsVisible")) != true) return false;
        menu.manager->ProcessEvent(invoke, nullptr);
        return true;
    }

    U::AActor* stock_drop_actor(U::UWorld* world, std::string_view name)
    {
        const auto space = name.find(' ');
        if (space == name.npos) return nullptr;
        auto* actor = stock_placed_actor(world, name.substr(space + 1));
        return actor && RC::to_utf8_string(actor->GetFullName()) == name ? actor : nullptr;
    }

    std::string stock_drop_menu_state(const Seat& seat, std::string_view verb)
    {
        const ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        MerchantMenu menu;
        const bool open = stock_drop_menu(seat, menu);
        if ((verb == "open" && open) || (verb == "close" && stack.size() == 0))
            return std::format("stock-drop-menu\t{}", verb);
        if ((verb != "open" || stack.size() != 0) && (verb != "close" || !open))
            return stack.size() == 1 && exact(menu.screen, stock_drop_screen_class)
                ? "stock_drop_waiting_inventory_view" : "stock_drop_fixture_menu_unqualified";
        if (silverfish::stock_door_fixture::press_stock_inventory_tab(seat.pawn.Get()) != "stock_inventory_tab_invoked")
            return "stock_drop_waiting_inventory_input";
        return "stock_drop_waiting_inventory_view";
    }

    std::optional<MerchantGuid> stock_drop_split_to_floor(const MerchantMenu& menu, U::UObject* card,
        const MerchantItems& items, const MerchantGuid& original, int amount)
    {
        auto* confirm = stock_merchant_method(menu.manager, STR("FinalSplitStack"), 1, 4);
        auto* units = field<U::FIntProperty>(confirm, STR("AmountToTake"));
        auto* insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 12);
        if (!insert) insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 16);
        auto* widget = field<U::FObjectProperty>(insert, STR("InventoryWidget"));
        auto* index = field<U::FIntProperty>(insert, STR("Index"));
        auto* held = field<U::FStructProperty>(menu.manager, STR("HeldItem"));
        if (!units || units->GetOffset_Internal() || !widget || widget->GetOffset_Internal() ||
            !widget->GetPropertyClass().Get() || !menu.panel->IsA(widget->GetPropertyClass().Get()) ||
            !index || index->GetOffset_Internal() != 8 || !held || held->GetStruct().Get() != items.row ||
            !stock_drop_context(menu, card, STR("ActionSplitStack"))) return {};

        auto* popup = object_field(menu.manager, STR("SplitStackPopup"));
        auto* choose = stock_merchant_method(popup, STR("SetCount"), 1, 4);
        auto* input = field<U::FIntProperty>(choose, STR("Count"));
        auto* selected = field<U::FIntProperty>(popup, STR("Count"));
        if (!exact(popup, STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C")) ||
            object_field(popup, STR("ItemCard")) != card || !bool_field(menu.manager, STR("IsSplittingStack"), true) ||
            !selected || !input || input->GetOffset_Internal()) return {};
        std::int32_t quantity = amount;
        popup->ProcessEvent(choose, &quantity);
        if (selected->GetPropertyValueInContainer(popup) != quantity) return {};
        menu.manager->ProcessEvent(confirm, &quantity);
        const auto* row = held->ContainerPtrToValuePtr<void>(menu.manager);
        const auto portion = items.identity(row);
        if (!bool_field(menu.manager, STR("HoldingItem"), true) || portion == MerchantGuid{} || portion == original ||
            items.rounds->GetPropertyValueInContainer(row) != quantity) return {};
        struct { U::UObject* panel; std::int32_t position; } target{menu.panel, -1};
        menu.manager->ProcessEvent(insert, &target);
        return bool_field(menu.manager, STR("HoldingItem"), false) ? std::optional{portion} : std::nullopt;
    }

    std::string stock_drop_press(const MerchantMenu& menu, U::UObject* save, const MerchantItems& items,
        const StockDropKind& kind, const MerchantGuid& guid)
    {
        auto* type = load_fixture_item_class(kind.klass, kind.asset);
        auto* card = kind.slot < 0 ? stock_drop_card(menu, menu.backpack, items, guid, type, kind.rounds) : nullptr;
        if (kind.slot >= 0)
        {
            auto* slot = kind.slot < 8 ? ObjectArray(menu.manager, STR("EquipSlots")).at(kind.slot) :
                object_field(menu.screen, kind.slot == 8 ? STR("ItemSlot_H") : STR("ItemSlot_B"));
            const auto* saved = stock_drop_slot_row(save, items, kind.slot);
            card = object_field(slot, STR("ItemCard"));
            auto* card_row = field<U::FStructProperty>(card, STR("Item"));
            if (!saved || !exact(card, stock_merchant_card) || !card_row || card_row->GetStruct().Get() != items.row ||
                object_field(card, STR("InventoryWidget")) != slot || object_field(card, STR("ItemManager")) != menu.manager ||
                items.identity(saved) != guid)
                return "stock_drop_waiting_equipped_card";
            const auto* card_value = card_row->ContainerPtrToValuePtr<void>(card);
            if (items.identity(card_value) != guid || items.type(card_value) != type ||
                items.rounds->GetPropertyValueInContainer(card_value) != kind.rounds)
                return "stock_drop_waiting_equipped_card";
        }
        ObjectArray original(menu.screen, STR("FloorActors"));
        if (!card || original.size() < 0 || original.size() > stock_merchant_row_limit)
            return "stock_drop_waiting_backpack_card";
        std::vector<U::FWeakObjectPtr> before;
        for (int index = 0; index < original.size(); ++index) before.emplace_back(original.at(index));
        auto dropped = guid;
        if (kind.split_units)
        {
            const auto portion = stock_drop_split_to_floor(menu, card, items, guid, kind.split_units);
            if (!portion) return "stock_drop_fixture_split_drag_unverified";
            dropped = *portion;
        }
        else if (!stock_drop_context(menu, card, STR("ActionDrop"))) return "stock_drop_fixture_context_drop_unverified";
        const auto inventory = stock_drop_inventory(save, kind, items);
        if (!inventory || inventory->find(stock_merchant_identity(dropped)) != inventory->npos)
            return "stock_drop_fixture_debit_unverified";
        ObjectArray after(menu.screen, STR("FloorActors"));
        if (after.size() < 1 || after.size() > stock_merchant_row_limit) return "stock_drop_fixture_floor_unavailable";
        U::UObject* born{};
        for (int index = 0; index < after.size(); ++index)
        {
            auto* actor = after.at(index);
            if (!live(actor) || actor->GetClassPrivate() != type ||
                std::ranges::any_of(before, [actor](const auto& prior) { return prior.Get() == actor; })) continue;
            if (born) return "stock_drop_fixture_ambiguous_birth";
            born = actor;
        }
        if (!born) return "stock_drop_fixture_stock_birth_unavailable";
        auto* ammo = field<U::FIntProperty>(born, STR("Ammo"));
        if (!ammo || ammo->GetPropertyValueInContainer(born) != (kind.split_units ? kind.split_units : kind.rounds))
            return "stock_drop_fixture_birth_ammo_mismatch";
        const auto position = static_cast<U::AActor*>(born)->K2_GetActorLocation();
        return std::format("stock-drop-pressed\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}", stock_merchant_identity(dropped),
            RC::to_utf8_string(born->GetFullName()), position.X(), position.Y(), position.Z());
    }

    std::string stock_drop_observe(const Seat& seat, const MerchantItems& items, U::UWorld* world,
        std::string_view verb, std::string_view name)
    {
        auto* actor = stock_drop_actor(world, name);
        if (verb == "pickup-collision")
        {
            if (!actor || !bool_field(actor, STR("bHidden"), false)) return "stock_drop_waiting_visible_actor";
            return actor->GetActorEnableCollision() ? "stock-drop-collision\tclaimable" : "stock-drop-collision\theld";
        }
        if (verb == "world")
        {
            if (!actor || bool_field(actor, STR("bHidden"), true) || !actor->GetActorEnableCollision())
                return "stock-drop-world\tabsent";
            const auto location = actor->K2_GetActorLocation();
            return std::format("stock-drop-world\tvisible\t{:.4f}\t{:.4f}\t{:.4f}",
                location.X(), location.Y(), location.Z());
        }
        MerchantMenu menu;
        if (!stock_drop_menu(seat, menu)) return "stock_drop_waiting_nearby_view";
        if (verb == "backpack")
        {
            const auto separator = name.find('|');
            if (separator == name.npos) return "stock_drop_fixture_backpack_arguments";
            const auto kind = stock_drop_kind(name.substr(0, separator));
            const auto guid = stock_merchant_identity(name.substr(separator + 1));
            if (!kind || !guid) return "stock_drop_fixture_backpack_arguments";
            auto* card = stock_drop_card(menu, menu.backpack, items, *guid, find<U::UClass>(kind->klass), -1);
            auto* item = field<U::FStructProperty>(card, STR("Item"));
            return item ? std::format("stock-drop-backpack-card\t{}\t{}", stock_merchant_identity(*guid),
                items.rounds->GetPropertyValueInContainer(item->ContainerPtrToValuePtr<void>(card)))
                : "stock_drop_waiting_backpack_card";
        }
        if (!actor) return "stock_drop_waiting_nearby_replica";
        ObjectArray displayed(menu.screen, STR("FloorActors"));
        auto* array = items.array(menu.screen, STR("FloorItems"));
        if (!array || displayed.size() < 0 || displayed.size() > stock_merchant_row_limit)
            return "stock_drop_fixture_floor_schema_unavailable";
        U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(menu.screen));
        if (rows.Num() != displayed.size())
            return std::format("stock_drop_waiting_nearby_rows\t{}\t{}", displayed.size(), rows.Num());
        for (int index = 0; index < rows.Num(); ++index)
        {
            if (displayed.at(index) != actor) continue;
            const auto* row = rows.GetRawPtr(index);
            const auto guid = items.identity(row);
            const int rounds = items.rounds->GetPropertyValueInContainer(row);
            auto* card = stock_drop_card(menu, menu.panel, items, guid, actor->GetClassPrivate(), rounds);
            if (!card)
                return std::format("stock_drop_waiting_nearby_card_mismatch\t{}\t{}\t{}",
                    index, stock_merchant_identity(guid), rounds);
            if (verb == "nearby")
                return std::format("stock-drop-nearby\t{}\t{}", stock_merchant_identity(guid), rounds);
            if (verb != "pickup" || !stock_drop_context(menu, card, STR("ActionPickup")))
                return "stock_drop_fixture_context_pickup_unverified";
            return "stock-drop-pickup-pressed";
        }
        return std::format("stock_drop_waiting_nearby_floor_actor\t{}", displayed.size());
    }

#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
    std::string stock_runtime_crate_nearby(const Seat& seat, U::UWorld* world,
        std::string_view verb, std::string_view actor)
    {
        if (verb != "pickup") return stock_drop_menu_state(seat, verb);
        const MerchantItems items;
        if (!items.valid()) return "runtime_crate_fixture_nearby_item_schema_unavailable";
        constexpr std::string_view nearby_row{"stock-drop-nearby\t"};
        const auto visible = stock_drop_observe(seat, items, world, "nearby", actor);
        if (!visible.starts_with(nearby_row)) return visible;
        const auto result = stock_drop_observe(seat, items, world, "pickup", actor);
        return result == "stock-drop-pickup-pressed"
            ? std::format("runtime-crate-nearby-pickup\t{}", std::string_view{visible}.substr(nearby_row.size())) : result;
    }
#endif

    std::string stock_drop_grip(U::AActor* pawn, U::AActor* actor, bool release)
    {
        auto* box = object_field(actor, STR("Box"));
        auto* handle = object_field(pawn, STR("PhysicsHandle"));
        const auto held = [&] {
            return object_field(pawn, STR("HeldObject")) == actor &&
                object_field(handle, STR("GrabbedComponent")) == box;
        };
        if (!box || !handle) return "stock_drop_fixture_grip_schema_unavailable";
        if (release)
            return held() && stock_host_prop_grab(pawn, true) && !held()
                ? "stock-drop-grip-released" : "stock_drop_fixture_release_unverified";
        if (object_field(pawn, STR("HeldObject")) || object_field(handle, STR("GrabbedComponent")))
            return "stock_drop_fixture_grip_hands_busy";
        auto* focus = field<U::FObjectProperty>(pawn, STR("ActorBeingLookedAt"));
        auto* component = field<U::FObjectProperty>(pawn, STR("InteractionTarget_Component"));
        auto* distance = field<U::FDoubleProperty>(pawn, STR("ActorLookedAt_Distance"));
        auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        const auto eye = zone_fixture_vector(object_field(pawn, STR("Camera")), host_prop_location);
        if (!focus || !component || !distance || !range || !eye) return "stock_drop_fixture_grip_focus_unavailable";
        const auto location = actor->K2_GetActorLocation();
        const auto separation = std::hypot(location.X() - (*eye)[0], location.Y() - (*eye)[1], location.Z() - (*eye)[2]);
        if (!std::isfinite(separation) || separation <= 1. || separation >= range->GetPropertyValueInContainer(pawn))
            return "stock_drop_fixture_grip_out_of_reach";
        const U::FWeakObjectPtr previous_target{object_field(pawn, STR("ActorBeingLookedAt"))};
        const U::FWeakObjectPtr previous_component{object_field(pawn, STR("InteractionTarget_Component"))};
        const auto previous_distance = distance->GetPropertyValueInContainer(pawn);
        const auto put = [pawn](U::FObjectProperty* property, U::UObject* value) {
            property->SetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(pawn), value);
        };
        put(focus, actor);
        put(component, box);
        distance->SetPropertyValueInContainer(pawn, separation);
        const bool grabbed = stock_host_prop_grab(pawn, false, false) && held();
        put(focus, previous_target.Get());
        put(component, previous_component.Get());
        distance->SetPropertyValueInContainer(pawn, previous_distance);
        return grabbed ? "stock-drop-grip-held" : "stock_drop_fixture_grip_unverified";
    }

#if defined(SILVERFISH_PRIVATE_DROP_MATERIALIZE)
    U::FWeakObjectPtr materialized_drop;

    std::string stock_drop_replica_fixture(const Seat& seat, U::UWorld* world, U::AActor* pawn,
        const ZoneFixtureRequest& request, std::string_view action, std::string_view id)
    {
        unsigned reference{};
        const auto parsed = std::from_chars(id.data(), id.data() + id.size(), reference);
        if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || !reference)
            return "stock_drop_fixture_replica_reference_unqualified";
        auto* actor = silverfish::stock_drop_fixture::resolve(world, reference);
        if (!actor) return "stock_drop_waiting_body_replica";
        auto* box = object_field(actor, STR("Box"));
        auto* ammo = field<U::FIntProperty>(actor, STR("Ammo"));
        if (!box || box->GetOuterPrivate() != actor || object_field(actor, STR("RootComponent")) != box || !ammo)
            return "stock_drop_fixture_replica_shape_unqualified";
        if (action == "approach-body")
        {
            const auto location = actor->K2_GetActorLocation();
            ZoneFixtureRequest position{request.token, "local", request.action, request.serial};
            std::size_t next{};
            return stock_board_approach(seat, position, actor, {location.X(), location.Y(), location.Z()},
                "stock-drop-positioned", &next);
        }
        if (action == "inspect-body")
            return std::format("stock-drop-replica\t{}\t{}\t{}\t{}\t{}\t{}",
                RC::to_utf8_string(actor->GetFullName()),
                RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()),
                ammo->GetPropertyValueInContainer(actor), bool_field(actor, STR("Physics"), true),
                !bool_field(actor, STR("bHidden"), false), actor->GetActorEnableCollision());
        if (action == "grab-body" || action == "release-body")
            return stock_drop_grip(pawn, actor, action == "release-body");
        return "stock_drop_fixture_replica_action_unqualified";
    }

    std::string stock_drop_body_fixture(U::UWorld* world, U::AActor* pawn, U::UObject* save,
        std::string_view action, std::string_view name)
    {
        auto* current = U::Cast<U::AActor>(materialized_drop.Get());
        if (action == "build-body")
        {
            if (current) return "stock_drop_fixture_body_exists";
            const auto position = pawn->K2_GetActorLocation();
            const auto body = silverfish::stock_drop_fixture::materialize(world, pawn, save, name,
                {position.X() + 100., position.Y(), position.Z(), 0., 0., 0., 1., 1., 1.});
            if (!body.item) return std::string(body.error);
            materialized_drop = body.item->actor;
            return std::format("stock-drop-body\t{}\t{}\t{}\t{}", body.item->actor_name, body.item->row.guid,
                body.item->row.class_path, body.item->ammo);
        }
        if (!current || current->GetWorld() != world || object_field(current, STR("Owner")) != pawn ||
            RC::to_utf8_string(current->GetFullName()) != name) return "stock_drop_fixture_body_unqualified";
        if (action == "grab-body" || action == "release-body")
            return stock_drop_grip(pawn, current, action == "release-body");
        if (action == "share-body")
        {
            const auto reference = silverfish::stock_drop_fixture::publish(world, current);
            return reference ? std::format("stock-drop-reference\t{}", reference)
                             : "stock_drop_fixture_body_publish_failed";
        }
        if (action == "destroy-body")
        {
            if (object_field(pawn, STR("HeldObject")) == current && !stock_host_prop_grab(pawn, true))
                return "stock_drop_fixture_body_release_failed";
            current->SetActorEnableCollision(false);
            current->SetActorHiddenInGame(true);
            current->K2_DestroyActor();
            materialized_drop.Reset();
            return "stock-drop-body-destroyed";
        }
        return "stock_drop_fixture_body_action_unqualified";
    }
#endif

    std::string stock_inventory_drop_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        auto* personal = object_field(local, STR("Save"));
        const MerchantItems items;
        if (!stock_inventory_drop_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !stock_actor(local, world, role == Role::host ? 3 : 2) || !bool_field(local, STR("Dead"), false) ||
            !exact(personal, stock_merchant_save) || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != personal ||
            !items.valid()) return "stock_drop_fixture_scope_unavailable";

        const std::string_view input = request.pawn;
        if (request.action == 116)
        {
            if (input == "select-sidearm")
            {
                if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
                    return "stock_drop_fixture_sidearm_input_requires_gameplay";
                return std::string(silverfish::stock_door_fixture::select_stock_sidearm(local));
            }
            return stock_drop_menu_state(seat, input);
        }
        if (request.action == 119 && input == "read")
        {
            const auto location = local->K2_GetActorLocation();
            return std::format("stock-drop-positioned\t{:.4f}\t{:.4f}\t{:.4f}", location.X(), location.Y(), location.Z());
        }
        const auto separator = input.find('|');
        if (separator == input.npos || !separator || separator + 1 == input.size())
            return "stock_drop_fixture_arguments";
        const auto first = input.substr(0, separator), rest = input.substr(separator + 1);
        if (request.action == 118)
        {
            if (first == "grab-original" || first == "release-original")
            {
                auto* actor = stock_drop_actor(world, rest);
                if (!actor || silverfish::native_transport::find_resident_dropped_actor(world, local, rest) != actor)
                    return "stock_drop_fixture_grip_original_unqualified";
                return stock_drop_grip(local, actor, first == "release-original");
            }
#if defined(SILVERFISH_PRIVATE_DROP_MATERIALIZE)
            if (first == "inspect-body" ||
                (role == Role::client && (first == "approach-body" || first == "grab-body" || first == "release-body")))
                return stock_drop_replica_fixture(seat, world, local, request, first, rest);
            if (role == Role::host && first.ends_with("-body"))
                return stock_drop_body_fixture(world, local, personal, first, rest);
#endif
            if (first == "destroy-original")
            {
                auto* actor = stock_drop_actor(world, rest);
                if (!actor || silverfish::native_transport::find_resident_dropped_actor(world, local, rest) != actor)
                    return "stock_drop_fixture_original_unqualified";
                actor->K2_DestroyActor();
                return "stock-drop-original-destroyed";
            }
            if (first == "selected" || first == "released")
            {
                const auto guid = stock_merchant_identity(rest);
                auto* index = field<U::FIntProperty>(personal, STR("PlayerEquipIndex"));
                const auto* row = stock_drop_slot_row(personal, items, 1);
                auto* held = object_field(local, STR("EquipedItem"));
                auto* pistol = find<U::UClass>(STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C"));
                if (!guid || !index || !row || !pistol)
                    return "stock_drop_fixture_sidearm_state_unavailable";
                if (first == "released")
                    return items.identity(row) != *guid && (!live(held) || held->GetClassPrivate() != pistol)
                        ? "stock-drop-sidearm-released" : "stock_drop_waiting_sidearm_release";
                auto* ammo = field<U::FIntProperty>(held, STR("Ammo"));
                if (items.identity(row) != *guid || items.type(row) != pistol ||
                    index->GetPropertyValueInContainer(personal) != 1 || !live(held) ||
                    held->GetClassPrivate() != pistol || !ammo ||
                    ammo->GetPropertyValueInContainer(held) != items.rounds->GetPropertyValueInContainer(row))
                    return "stock_drop_waiting_sidearm_selection";
                return std::format("stock-drop-sidearm-selected\t{}", RC::to_utf8_string(held->GetFullName()));
            }
            return stock_drop_observe(seat, items, world, first, rest);
        }
        if (request.action == 119)
        {
            const bool nearby = first.starts_with("nearby-");
            if (nearby && (first.size() != 8 || first.back() < '0' || first.back() > '3' || rest == "campfire"))
                return "stock_drop_fixture_position_arguments";
            const auto owner = nearby ? std::string_view{"local"} : first;
            auto* target = rest == "campfire" ? U::Cast<U::AActor>(find<U::UObject>(stock_drop_campfire))
                : stock_drop_actor(world, rest);
            const bool shared = role == Role::client && stock_actor(target, world, 1) &&
                silverfish::native_guest_drop_projection::owns_actor(target);
            if ((!shared && !stock_actor(target, world, role == Role::host ? 3 : 2) && !stock_actor(target, world, 3)) ||
                (owner != "local" && role != Role::host) ||
                (nearby && (bool_field(target, STR("bHidden"), true) || !target->GetActorEnableCollision())))
                return "stock_drop_waiting_position_target";
            const auto location = target->K2_GetActorLocation();
            ZoneFixtureRequest position{request.token, std::string{owner}, request.action, request.serial};
            std::size_t next = nearby ? first.back() - '0' : owner == "local" ? 0 : 2;
            return stock_board_approach(seat, position, target, {location.X(), location.Y(), location.Z()},
                "stock-drop-positioned", &next);
        }
        const auto kind = stock_drop_kind(first);
        if (!kind) return "stock_drop_fixture_item_kind";
        auto* owner = local;
        auto* save = personal;
        if (request.action == 114 || request.action == 115)
        {
            const auto delimiter = rest.find('|');
            const auto name = request.action == 114 ? rest.substr(delimiter == rest.npos ? rest.size() : delimiter + 1) : rest;
            if (name != "local")
            {
                if (role != Role::host || !(save = stock_placed_guest_save(seat, name, owner)))
                    return "stock_drop_waiting_detached_owner";
            }
            if (request.action == 114)
            {
                const auto guid = delimiter == rest.npos ? std::nullopt : stock_merchant_identity(rest.substr(0, delimiter));
                if (!guid || !stock_drop_seed(save, owner, items, *kind, *guid)) return "stock_drop_fixture_seed_unverified";
            }
            const auto view = stock_drop_inventory(save, *kind, items);
            return view ? std::format("stock-drop-backpack\t{}", *view) : "stock_drop_fixture_backpack_unavailable";
        }
        if (request.action != 117) return "stock_drop_fixture_action_unavailable";
        const auto guid = stock_merchant_identity(rest);
        MerchantMenu menu;
        if (!guid || !stock_drop_menu(seat, menu)) return "stock_drop_waiting_inventory_view";
        return stock_drop_press(menu, save, items, *kind, *guid);
    }

    bool stock_scripted_travel_fixture_enabled()
    {
        return zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_SCRIPTED_TRAVEL_PROOF");
    }

    struct ScriptedItem
    {
        std::string_view name;
        const U::TCHAR* path;
    };

    constexpr std::array scripted_items{
        ScriptedItem{"red", STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Red.Art_Tesseract_Red_C")},
        ScriptedItem{"blue", STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Blue.Art_Tesseract_Blue_C")},
        ScriptedItem{"green", STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Green.Art_Tesseract_Green_C")},
        ScriptedItem{"purple", STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Purple.Art_Tesseract_Purple_C")},
        ScriptedItem{"stardust", STR("/Game/Classes/Items/Artifacts/Art_DreamDust.Art_DreamDust_C")},
    };

    bool seed_scripted_item(U::AActor* pawn, U::UObject* save, U::UClass* type, const MerchantItems& items,
        const MerchantGuid& guid, int units)
    {
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* row = backpack ? U::CastField<U::FStructProperty>(backpack->GetInner()) : nullptr;
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* weight = field<U::FDoubleProperty>(items.row, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
        auto* stock_weight = field<U::FDoubleProperty>(defaults, STR("Weight"));
        auto* stock_value = field<U::FIntProperty>(defaults, STR("Value"));
        auto* stock_data = field<U::FStructProperty>(defaults, STR("DataStruct"));
        if (!row || !merchant_calls::valid(defaults) || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            defaults->GetClassPrivate() != type ||
            !weight || !stock_weight || !stock_value || !stock_data ||
            stock_data->GetStruct().Get() != items.payload->GetStruct().Get() ||
            (units > 1 && !bool_field(defaults, STR("Stacks"), true))) return false;
        const auto total_weight = stock_weight->GetPropertyValueInContainer(defaults) * units;
        const auto value = stock_value->GetPropertyValueInContainer(defaults);
        if (!std::isfinite(total_weight) || total_weight < 0. || value < 0 || value > INT32_MAX / units) return false;
        U::FScriptArrayHelper rows(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() >= stock_merchant_row_limit) return false;
        for (int index = 0; index < rows.Num(); ++index)
            if (items.identity(rows.GetRawPtr(index)) == guid) return false;
        const auto destroy = [row](void* value) { row->DestroyAndFreeValue(value); };
        const std::unique_ptr<void, decltype(destroy)> data(row->AllocateAndInitializeValue(), destroy);
        if (!data || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, data.get()) ||
            items.type(data.get()) != type || object_field(pawn, STR("Save")) != save) return false;
        std::memcpy(items.guid->ContainerPtrToValuePtr<void>(data.get()), guid.data(), sizeof(guid));
        if (units > 1) items.rounds->SetPropertyValueInContainer(data.get(), units);
        items.value->SetPropertyValueInContainer(data.get(), value * units);
        weight->SetPropertyValueInContainer(data.get(), total_weight);
        items.payload->CopyCompleteValue(items.payload->ContainerPtrToValuePtr<void>(data.get()),
            stock_data->ContainerPtrToValuePtr<void>(defaults));
        const int index = rows.AddValue();
        row->CopyCompleteValue(rows.GetRawPtr(index), data.get());
        if (row->Identical(rows.GetRawPtr(index), data.get())) return true;
        rows.RemoveValues(index, 1);
        return false;
    }

    std::string stock_scripted_travel_fixture_run(const Seat& seat, const ZoneFixtureRequest& request)
    {
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        if (!live(pawn) || !live(save) || pawn->GetWorld() != world ||
            object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save)
            return "stock_scripted_fixture_host_unavailable";
        if (request.action == 184)
        {
            if (session::world_package(world) != stock_board_map)
                return "stock_scripted_fixture_regroup_wrong_world";
            const auto observed = session::observe_host_roster(world, stock_board_map, seat.controller.Get(), pawn, 1);
            if (!observed.roster || observed.roster->guests.size() != 1 ||
                observed.roster->guests.front().pawn_name != request.pawn)
                return "stock_scripted_fixture_regroup_guest_unavailable";
            auto* guest = U::Cast<U::AActor>(observed.roster->guests.front().pawn);
            const auto point = pawn->K2_GetActorLocation();
            auto placed = stock_board_approach(seat, request, pawn, {point.X(), point.Y(), point.Z()},
                "stock-scripted-regroup");
            if (placed.starts_with("stock-scripted-regroup\t") && !stock_fixture_publish_guest_pose(seat, guest))
                return "stock_scripted_fixture_regroup_publish_unavailable";
            return placed;
        }
        if (request.action == 136)
        {
            constexpr auto type = STR("/Game/Classes/Actors/Dream_CountDown_BP.Dream_CountDown_BP_C");
            constexpr auto path = STR("/Game/Classes/Maps/Maps_Dungeons/Exchange_01_P.Exchange_01_P:"
                "PersistentLevel.Dream_CountDown_BP_C_1");
            auto* actor = U::Cast<U::AActor>(find<U::UObject>(path));
            auto* power = actor ? stock_merchant_method(actor, STR("Send_PowerSignal"), 2, 16) : nullptr;
            auto* powered = field<U::FBoolProperty>(power, STR("Powered"));
            auto* instigator = field<U::FObjectProperty>(power, STR("Instigator"));
            if (!request.pawn.empty() || !exact(actor, type) || actor->GetWorld() != world || !powered || !instigator ||
                powered->GetOffset_Internal() != 0 || instigator->GetOffset_Internal() != 8 || !instigator->GetPropertyClass().Get() ||
                !pawn->IsA(instigator->GetPropertyClass().Get())) return "stock_scripted_fixture_power_unavailable";
            alignas(void*) std::array<std::byte, 16> args{};
            powered->SetPropertyValueInContainer(args.data(), true);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), pawn);
            actor->ProcessEvent(power, args.data());
            return "stock-scripted-dream-power-pressed";
        }

        const auto input = std::string_view{request.pawn};
        const auto separator = input.find('|');
        if (separator == input.npos) return "stock_scripted_fixture_arguments";
        const auto spec = std::ranges::find(scripted_items, input.substr(0, separator), &ScriptedItem::name);
        const auto guid = stock_merchant_identity(input.substr(separator + 1));
        const MerchantItems items;
        if (spec == scripted_items.end() || !guid || !items.valid()) return "stock_scripted_fixture_arguments";
        RC::StringType asset{spec->path};
        asset.resize(asset.size() - 2);
        auto* type = load_fixture_item_class(spec->path, asset.c_str());
        if (!type) return "stock_scripted_fixture_class_unavailable";
        const int units = spec->name == "stardust" ? 2 : 1;
        if (request.action == 134)
        {
            // A same-map warp can retain the stock inventory from the previous item.
            if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
                return stock_drop_menu_state(seat, "close");
            if (!seed_scripted_item(pawn, save, type, items, *guid, units))
                return "stock_scripted_fixture_seed_unverified";
            return "stock-scripted-travel-seeded";
        }
        if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() == 0 &&
            silverfish::stock_door_fixture::press_stock_inventory_tab(pawn) != "stock_inventory_tab_invoked")
            return "stock_scripted_fixture_menu_unavailable";
        MerchantMenu menu;
        if (!stock_drop_menu(seat, menu)) return "stock_scripted_fixture_inventory_waiting";
        auto* card = stock_drop_card(menu, menu.backpack, items, *guid, type, units > 1 ? units : -1);
        if (!card) return "stock_scripted_fixture_card_waiting";
        return stock_drop_context(menu, card, STR("ActionUse")) ? "stock-scripted-travel-use-pressed"
            : "stock_scripted_fixture_context_unavailable";
    }
}
