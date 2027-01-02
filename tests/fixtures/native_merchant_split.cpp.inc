// Appended to shop_view.cpp only in the isolated merchant pair.
namespace
{
    std::string pair_split(std::string_view action)
    {
        if (!Unreal::IsInGameThreadRaw() || !shop || !shop->enrolled || shop->state != "ready" ||
            !stock_ui(*shop) || menus(shop->controller.Get(), shop->screen.Get()).top != shop->screen.Get())
            return "error|shop_not_ready";
        const bool selecting = action == "select";
        if (!selecting && action != "buy") return "error|unknown_action";
        auto* panel = object_field(shop->screen.Get(), STR("ShopPanel"));
        auto* manager = object_field(shop->screen.Get(), STR("ItemManager"));
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        InventoryFields inventory;
        if (!inventory.bind() || !exact_path(popup, STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C")) ||
            engine::flag(manager, STR("IsSplittingStack")) != !selecting) return "error|wrong_popup_state";

        // Prefer a finite offer so the observer can verify the original stack's remainder.
        constexpr int quantity = 2;
        for (const std::size_t section : {1u, 0u, 2u})
        {
            auto* group = widgets(panel, card_groups[section]);
            if (!group) return "error|missing_cards";
            auto* element = Unreal::CastField<Unreal::FObjectProperty>(group->GetInner());
            Unreal::FScriptArrayHelper cards(group, group->ContainerPtrToValuePtr<void>(panel));
            if (cards.Num() != static_cast<int>(shop->offers[section].size())) return "error|card_count_changed";
            for (int index = 0; index < cards.Num(); ++index)
            {
                auto* card = read(element, cards.GetRawPtr(index));
                if (!selecting && object_field(popup, STR("ItemCard")) != card) continue;
                auto* item = field<Unreal::FStructProperty>(card, STR("Item"));
                if (!exact_path(card, item_card) || object_field(card, STR("InventoryWidget")) != panel ||
                    !item || item->GetStruct().Get() != inventory.schema) return "error|invalid_card";
                const auto* row = item->ContainerPtrToValuePtr<void>(card);
                const auto id = inventory.identity(row);
                const auto* offer = offer_for(*shop, id);
                if (!offer || !offer->path.starts_with("/Game/Classes/Items/Ammo_") || !offer->markup ||
                    offer->ammo <= quantity || offer->value <= 0 ||
                    std::ceil(*offer->markup * offer->value * quantity / offer->ammo) > shop->wallet) continue;
                const auto guid = std::format("{:08X}{:08X}{:08X}{:08X}", id[0], id[1], id[2], id[3]);
                if (selecting)
                {
                    // The unmodified middle button bypasses the context menu's ActionSplitStack.
                    auto* hover = blueprint(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:StartHoverCard"),
                        1, sizeof(card));
                    auto* input = field<Unreal::FObjectProperty>(hover, STR("Card"));
                    if (!input || input->GetOffset_Internal() != 0 || !input->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
                        input->GetPropertyClass().Get() != card->GetClassPrivate()) return "error|hover_unavailable";
                    manager->ProcessEvent(hover, &card);
                    if (object_field(manager, STR("HoveredCard")) != card ||
                        !invoke_empty(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:BeginSplitStack")) ||
                        engine::flag(manager, STR("IsSplittingStack")) != true ||
                        object_field(popup, STR("ItemCard")) != card) return "error|popup_did_not_open";
                    return std::format("select|{}|{}|{}|{}|{}", offer->path, guid, stock_sources[section], offer->ammo, shop->wallet);
                }

                auto* set = blueprint(popup, STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C:SetCount"), 1, 4);
                auto* finish = blueprint(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:FinalSplitStack"), 1, 4);
                auto* count = field<Unreal::FIntProperty>(popup, STR("Count"));
                auto* portion = field<Unreal::FStructProperty>(popup, STR("Item"));
                if (!set || !finish || !count || !portion || portion->GetStruct().Get() != inventory.schema)
                    return "error|quantity_controls_unavailable";
                int chosen = quantity;
                popup->ProcessEvent(set, &chosen);
                const auto* selected = portion->ContainerPtrToValuePtr<void>(popup);
                if (count->GetPropertyValueInContainer(popup) != quantity ||
                    inventory.ammo->GetPropertyValueInContainer(selected) != quantity ||
                    read(inventory.klass, selected) != read(inventory.klass, row)) return "error|quantity_mismatch";
                const auto cost = std::ceil(*offer->markup * inventory.value->GetPropertyValueInContainer(selected));
                if (!std::isfinite(cost) || cost <= 0 || cost > shop->wallet) return "error|invalid_price";
                const auto result = std::format("buy|{}|{}|{}|{}|{}", offer->path, guid, quantity, static_cast<int>(cost), shop->wallet);
                manager->ProcessEvent(finish, &chosen);
                if (!is_false(manager, STR("IsSplittingStack"))) return "error|confirmation_ignored";
                return result;
            }
        }
        return "error|no_matching_ammo";
    }
}
