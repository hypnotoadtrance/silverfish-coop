// Included after the merchant and NPC identity fixtures in the private stock zone build.
#include "campaign_npc.hpp"
#include "npc_barter.hpp"
#include "npc_barter_view.hpp"
#include "resident_wallet.hpp"
#include "stock_alert.hpp"

#include <DynamicOutput/DynamicOutput.hpp>

namespace
{
    namespace stock_barter = silverfish::npc_barter;
    namespace barter_calls = silverfish::weather_reflection;
    constexpr auto stock_npc_barter_flag = L"SILVERFISH_COOP_NATIVE_STOCK_NPC_BARTER_PROOF";
    constexpr auto stock_npc_barter_item = STR("/Game/Classes/Items/Item_Jewely.Item_Jewely_C");
    constexpr auto stock_npc_barter_asset = STR("/Game/Classes/Items/Item_Jewely.Item_Jewely");
    constexpr auto stock_npc_barter_popup = STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C");
    constexpr int barter_source_units = 8, barter_wanted_units = 3, barter_remainder = 5;
    constexpr int barter_guest_gives = 1, barter_guest_remainder = barter_source_units - barter_guest_gives;
    // The stock 350-per-unit jewelry split can cost over 5,000 at a Loner trader's cash rate.
    constexpr int stock_barter_wallet_budget = 6000;
    constexpr std::uint8_t stock_barter_loner_faction = 7;
    constexpr int stock_barter_approved_reputation = 1100;
    const U::FName& stock_barter_loner_rep()
    {
        static const U::FName name{STR("Rep_Loner")};
        return name;
    }
    using StockBarterFlags = silverfish::resident_wallet::detail::Flags;

    struct StockBarterWitness
    {
        U::FWeakObjectPtr world, detached, controller, screen, reputation_save;
        MerchantGuid source{}, guest_source{};
        U::FString host_pack;
        int cash_before{}, price{};
        std::optional<int> reputation_before;
        bool reputation_staged{};
    };
    StockBarterWitness stock_barter_witness;

    bool stock_npc_barter_fixture_enabled()
    {
        static const bool allowed = stock_npc_identity_fixture_enabled() && enabled(stock_npc_barter_flag);
        return allowed;
    }

    struct StockBarterRow
    {
        MerchantGuid id{};
        int units{};
    };

    std::optional<StockBarterRow> stock_barter_row(const MerchantItems& items, U::UObject* owner, const U::TCHAR* name,
                                                 std::optional<MerchantGuid> id = {}, MerchantGuid excluded = {})
    {
        auto* property = items.array(owner, name);
        auto* type = find<U::UClass>(stock_npc_barter_item);
        if (!items.valid() || !property || !type) return {};
        U::FScriptArrayHelper entries(property, property->ContainerPtrToValuePtr<void>(owner));
        if (entries.Num() < 0 || entries.Num() > stock_merchant_row_limit) return {};
        StockBarterRow result;
        for (int i = 0; i < entries.Num(); ++i)
        {
            auto* row = entries.GetRawPtr(i);
            const auto found = items.identity(row);
            if ((id && *id != found) || found == excluded) continue;
            if (items.type(row) != type)
            {
                if (id) return {};
                continue;
            }
            const auto units = items.rounds->GetPropertyValueInContainer(row);
            if (result.units || found == MerchantGuid{} || units < 1 || units > 1000000) return {};
            result = {found, units};
        }
        return result;
    }

    std::optional<U::FString> stock_barter_pack(const MerchantItems& items, U::UObject* save)
    {
        auto* property = items.array(save, STR("PlayerBackpack"));
        if (!property) return {};
        auto* value = property->ContainerPtrToValuePtr<void>(save);
        U::FScriptArrayHelper rows(property, value);
        if (rows.Num() < 0 || rows.Num() > stock_merchant_row_limit) return {};
        U::FString text;
        property->ExportTextItem_Direct(text, value, nullptr, save, U::PPF_Delimited);
        return text;
    }

    struct StockBarterParams
    {
        alignas(16) std::array<std::byte, 0x60> data{};
        U::FStructProperty* item;
        explicit StockBarterParams(U::FStructProperty* property) : item(property)
        {
            item->InitializeValue_InContainer(data.data());
        }
        ~StockBarterParams() { item->DestroyValue_InContainer(data.data()); }
    };

    std::optional<MerchantGuid> stock_barter_seed(U::UObject* trader, U::UClass* type, const MerchantItems& items,
        U::UObject* owner, const U::TCHAR* name, std::optional<MerchantGuid> existing_id = {})
    {
        auto* inventory = items.array(owner, name);
        auto* call = stock_merchant_method(trader, STR("GenerateItem"), 3, 0x60);
        auto* klass = field<U::FClassProperty>(call, STR("Class"));
        auto* count = field<U::FIntProperty>(call, STR("ItemStackSize"));
        auto* entry = field<U::FStructProperty>(call, STR("Item"));
        if (!inventory || !klass || klass->GetOffset_Internal() || !klass->GetMetaClass().Get() ||
            !type->IsChildOf(klass->GetMetaClass().Get()) || !klass->HasAnyPropertyFlags(U::CPF_Parm) ||
            !count || count->GetOffset_Internal() != 8 || !count->HasAnyPropertyFlags(U::CPF_Parm) ||
            !entry || entry->GetStruct().Get() != items.row || entry->GetOffset_Internal() != 0x10 ||
            entry->GetSize() != 0x50 || !entry->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return {};
        U::FScriptArrayHelper rows(inventory, inventory->ContainerPtrToValuePtr<void>(owner));
        if (rows.Num() < 0 || rows.Num() >= 120) return {};
        StockBarterParams args(entry);
        klass->SetObjectPropertyValue(args.data.data(), type);
        count->SetPropertyValueInContainer(args.data.data(), barter_source_units);
        trader->ProcessEvent(call, args.data.data());
        auto* item = entry->ContainerPtrToValuePtr<void>(args.data.data());
        if (existing_id)
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(item), existing_id->data(), sizeof(*existing_id));
        const auto guid = items.identity(item);
        if (guid == MerchantGuid{} || items.type(item) != type ||
            items.rounds->GetPropertyValueInContainer(item) != barter_source_units) return {};
        U::CastField<U::FStructProperty>(inventory->GetInner())->CopyCompleteValue(rows.GetRawPtr(rows.AddValue()), item);
        return guid;
    }

    std::optional<int> stock_barter_price(U::UObject* screen, U::UObject* trader, const MerchantItems& items, const void* offered)
    {
        auto* method = stock_merchant_method(trader, STR("ValueItem"), 2, 0x58);
        auto* item = field<U::FStructProperty>(method, STR("Item"));
        auto* value = field<U::FDoubleProperty>(method, STR("TraderValue"));
        auto* minimum = field<U::FDoubleProperty>(screen, STR("MinBalance"));
        auto* data = object_field(trader, STR("MerchantData"));
        auto* cash_factor = field<U::FDoubleProperty>(data, STR("CashValueMod"));
        if (!item || item->GetStruct().Get() != items.row || item->GetSize() != 0x50 ||
            item->GetOffset_Internal() || !item->HasAnyPropertyFlags(U::CPF_Parm) || !value ||
            value->GetOffset_Internal() != 0x50 || !value->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) ||
            !minimum || !cash_factor) return {};
        StockBarterParams args(item);
        item->CopyCompleteValue(args.data.data(), offered);
        trader->ProcessEvent(method, args.data.data());
        const auto target = minimum->GetPropertyValueInContainer(screen) + .02;
        const auto factor = cash_factor->GetPropertyValueInContainer(data);
        const auto price = std::ceil(value->GetPropertyValueInContainer(args.data.data()) * target / ((1. - target) * factor));
        return target > 0 && target < .9 && factor > 0 && std::isfinite(price) && price >= 1 &&
            price <= stock_barter_wallet_budget
            ? std::optional{static_cast<int>(price)} : std::nullopt;
    }

    constexpr auto stock_barter_factions = STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum");
    constexpr auto stock_barter_relations = STR("/Game/Classes/Libraries/Enums_Lib/FactionRelations_Enum.FactionRelations_Enum");
    constexpr std::uint8_t stock_barter_max_trade_disposition = 2;

    bool stock_barter_enum(U::FByteProperty* field, const U::TCHAR* type)
    {
        auto* schema = find<U::UEnum>(type);
        return field && schema && field->GetEnum().Get() == schema && field->GetSize() == 1;
    }

    bool stock_barter_parameter(U::FProperty* property, int offset, bool output = false)
    {
        return property && property->GetOffset_Internal() == offset && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            property->HasAnyPropertyFlags(U::CPF_OutParm) == output && !property->HasAnyPropertyFlags(U::CPF_ReturnParm);
    }

    std::optional<std::uint8_t> stock_barter_disposition(U::UObject* npc, U::AActor* pawn)
    {
        constexpr auto path = STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:IdentifyRelation");
        auto* call = find<U::UFunction>(path);
        auto* target = field<U::FObjectProperty>(call, STR("Enemy"));
        auto* transgression = field<U::FBoolProperty>(call, STR("Transgression"));
        auto* relationship = field<U::FByteProperty>(call, STR("Relationship"));
        auto* visibility = field<U::FDoubleProperty>(call, STR("Visibility"));
        if (!live(npc) || !live(pawn) || !call || call->GetOuterPrivate() != find<U::UClass>(stock_barter::npc_class) ||
            call->GetNumParms() != 4 || call->GetParmsSize() != 0x18 || call->GetReturnProperty() ||
            call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !stock_barter_parameter(target, 0) ||
            !target->GetPropertyClass().Get() || !pawn->IsA(target->GetPropertyClass().Get()) ||
            !stock_barter_parameter(transgression, 8) || !stock_barter_parameter(relationship, 9, true) ||
            !stock_barter_parameter(visibility, 0x10, true) || !stock_barter_enum(relationship, stock_barter_relations))
            return {};
        alignas(8) std::array<std::byte, 0x18> parameters{};
        target->SetObjectPropertyValue(parameters.data(), pawn);
        transgression->SetPropertyValueInContainer(parameters.data(), false);
        npc->ProcessEvent(call, parameters.data());
        const auto result = relationship->GetPropertyValueInContainer(parameters.data());
        return result <= 6 ? std::optional{result} : std::nullopt;
    }

    void stock_barter_log_disposition(U::UObject* npc, U::AActor* pawn, U::UObject* instance,
                                      bool hosting, std::optional<std::uint8_t> disposition)
    {
        auto* faction = field<U::FByteProperty>(npc, STR("Faction"));
        auto* disguise = field<U::FByteProperty>(pawn, STR("Disguise"));
        auto* query = stock_merchant_method(instance, STR("Find_PlayerReputation"), 4, 8);
        auto* asking = field<U::FByteProperty>(query, STR("Faction"));
        auto* points = field<U::FIntProperty>(query, STR("Points"));
        if (!stock_barter_enum(faction, stock_barter_factions) || !stock_barter_enum(disguise, stock_barter_factions) ||
            !stock_barter_enum(asking, stock_barter_factions) || !stock_barter_parameter(asking, 0) ||
            !stock_barter_parameter(points, 4, true)) return;
        const auto id = faction->GetPropertyValueInContainer(npc);
        alignas(4) std::array<std::byte, 8> parameters{};
        asking->SetPropertyValueInContainer(parameters.data(), id);
        instance->ProcessEvent(query, parameters.data());
        RC::Output::send<RC::LogLevel::Warning>(
            STR("[SilverfishCoopNative] Stock barter fixture seat={} faction={} disguise={} reputation={} disposition={}\n"),
            hosting ? STR("host") : STR("guest"), static_cast<unsigned>(id),
            static_cast<unsigned>(disguise->GetPropertyValueInContainer(pawn)),
            points->GetPropertyValueInContainer(parameters.data()), disposition ? static_cast<int>(*disposition) : -1);
    }

    U::UObject* stock_barter_screen(const Seat& seat, U::UObject* trader)
    {
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        auto* screen = stack.size() == 1 ? stack.at(0) : nullptr;
        return exact(screen, stock_barter::screen_class) && object_field(screen, STR("Trader")) == trader &&
            screen->GetWorld() == seat.world.Get() ? screen : nullptr;
    }

    std::string stock_barter_close(const Seat& seat, const StockBarterWitness& witness)
    {
        auto* controller = seat.controller.Get();
        auto* screen = witness.screen.Get();
        ObjectArray stack(controller, STR("MenuStack"));
        if (!screen)
            return stack.size() == 0 ? "stock-npc-barter-closed\tno-screen" : "stock_npc_barter_close_unowned_stack";
        if (controller != witness.controller.Get() || !exact(screen, stock_barter::screen_class) ||
            screen->GetWorld() != seat.world.Get() || stack.size() < 0 || stack.size() > 16)
            return "stock_npc_barter_close_scope_changed";
        if (stack.count(screen) == 0) return "stock-npc-barter-closed\talready-closed";
        if (stack.at(0) != screen || stack.size() > 2) return "stock_npc_barter_close_unowned_stack";

        auto* close = stock_merchant_method(controller, STR("CloseMenu"), 1, sizeof(bool));
        auto* success = field<U::FBoolProperty>(close, STR("Success"));
        if (!success || success->GetOffset_Internal() != 0 || success->GetSize() != sizeof(bool) ||
            !success->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return "stock_npc_barter_close_unavailable";
        bool closed{};
        if (stack.size() == 2)
        {
            auto* top = stack.at(1);
            if (!exact(top, STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C")))
                return "stock_npc_barter_close_unowned_stack";
            auto* tree = top->GetOuterPrivate();
            if (!exact(tree, STR("/Script/UMG.WidgetTree")) || tree->GetOuterPrivate() != screen)
                return "stock_npc_barter_close_unowned_stack";
            controller->ProcessEvent(close, &closed);
            ObjectArray after_confirmation(controller, STR("MenuStack"));
            if (after_confirmation.size() != 1 || after_confirmation.at(0) != screen)
                return "stock_npc_barter_close_confirmation_unverified";
        }

        closed = false;
        controller->ProcessEvent(close, &closed);
        ObjectArray after_close(controller, STR("MenuStack"));
        return after_close.size() == 0 ? "stock-npc-barter-closed\tclosed" : "stock_npc_barter_close_screen_unverified";
    }

    std::string stock_barter_waiting_catalog(const Seat& seat, U::AActor* npc, U::UObject* trader,
                                            U::UObject* screen, std::string_view state, std::optional<bool> enabled)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        const auto flag = [](std::optional<bool> value) { return value ? (*value ? "true" : "false") : "unavailable"; };
        barter_calls::Call owner{screen, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, sizeof(void*)};
        std::optional<bool> owning_pawn;
        if (owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true))
        {
            owner.invoke(screen);
            owning_pawn = owner.output(0) == pawn;
        }

        if (const auto first = state.find('\t'); first != state.npos)
        {
            state.remove_prefix(first + 1);
            state = state.substr(0, state.find('\t'));
        }
        auto* save = field<U::FBoolProperty>(trader, STR("Save"));
        const auto save_flag = save ? std::optional{save->GetPropertyValueInContainer(trader)} : std::nullopt;
        const auto contact = silverfish::native_guest_item::shared_contact_identity(npc);
        return std::format("stock_npc_barter_waiting_catalog\tphase={}\tsave={}\tenabled={}\tin_viewport={}"
            "\towner_pawn={}\twidget_pawn={}\twidget_instance={}\tstock_npc_visible={}\tcontact={}",
            state.empty() ? "absent" : state, flag(save_flag), flag(enabled),
            flag(barter_calls::read_bool(screen, STR("/Script/UMG.Widget:IsInViewport"))), flag(owning_pawn),
            object_field(screen, STR("PlayerFP")) == pawn,
            object_field(screen, STR("GameInstanceFP")) == object_field(world, STR("OwningGameInstance")),
            silverfish::campaign_npc::is_actor_in_visible_world(npc, world),
            contact.empty() ? "absent" : contact);
    }

    std::string_view stock_barter_open_failure(const Seat& seat, U::UObject* trader)
    {
        if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
            return "stock_npc_barter_unexpected_stock_screen";
        if (object_field(trader, STR("Player")) != seat.pawn.Get())
            return "stock_npc_barter_stock_interaction_not_observed";

        // Stock SendInteractionToActor only creates the widget when this
        // predicate allows trade. Read it on the empty-stack diagnostic path.
        auto* gate = stock_merchant_method(trader, STR("CheckFaction"), 1, 1);
        auto* allowed = field<U::FBoolProperty>(gate, STR("CanTrade"));
        if (!allowed || allowed->GetOffset_Internal() ||
            !allowed->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm))
            return "stock_npc_barter_faction_result_unavailable";
        std::uint8_t result{};
        trader->ProcessEvent(gate, &result);
        return allowed->GetPropertyValueInContainer(&result) ? "stock_npc_barter_stock_screen_missing_after_faction" :
            "stock_npc_barter_faction_refused";
    }

    struct StockNpcBarterMenu
    {
        U::UObject *screen{}, *manager{}, *inventory{}, *offer{}, *backpack{}, *player_offer{};

        std::string_view bind(const Seat& seat, U::UObject* trader)
        {
            if (!mounted(screen)) return "stock_npc_barter_screen_not_mounted";
            barter_calls::Call owner{screen, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
            if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true))
                return "stock_npc_barter_screen_owner_schema_unavailable";
            owner.invoke(screen);
            if (owner.output(0) != seat.pawn.Get()) return "stock_npc_barter_screen_owner_mismatch";
            manager = object_field(screen, STR("ItemManager"));
            inventory = object_field(screen, STR("TraderInventoryPanel"));
            offer = object_field(screen, STR("TraderOfferPanel"));
            backpack = object_field(screen, STR("BackpackPanel"));
            player_offer = object_field(screen, STR("PlayerOfferPanel"));
            if (!exact(manager, stock_merchant_manager) || object_field(manager, STR("ParentScreen")) != screen)
                return "stock_npc_barter_item_manager_unqualified";
            if (!exact(inventory, stock_merchant_backpack) || object_field(inventory, STR("ItemManager")) != manager ||
                object_field(inventory, STR("Target")) != trader)
                return "stock_npc_barter_inventory_panel_unqualified";
            if (!exact(offer, stock_merchant_backpack) || object_field(offer, STR("ItemManager")) != manager ||
                object_field(offer, STR("Target")) != screen)
                return "stock_npc_barter_offer_panel_unqualified";
            if (!exact(backpack, stock_merchant_backpack) || object_field(backpack, STR("ItemManager")) != manager ||
                !exact(player_offer, stock_merchant_backpack) || object_field(player_offer, STR("ItemManager")) != manager ||
                object_field(player_offer, STR("Target")) != screen)
                return "stock_npc_barter_player_panels_unqualified";
            return {};
        }
    };

    std::string_view stock_barter_select(const StockNpcBarterMenu& menu, const MerchantItems& items,
        const MerchantGuid& source, U::UObject* owner, bool selling)
    {
        auto* inventory_panel = selling ? menu.backpack : menu.inventory;
        auto* offer_panel = selling ? menu.player_offer : menu.offer;
        const int wanted_units = selling ? barter_guest_gives : barter_wanted_units;
        ObjectArray cards(inventory_panel, STR("Cards"));
        if (cards.size() < 1 || cards.size() > 128) return "stock_npc_barter_cards_unavailable";
        U::UObject* card{};
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* candidate = cards.at(index);
            auto* item = field<U::FStructProperty>(candidate, STR("Item"));
            if (!exact(candidate, stock_merchant_card) || !item || item->GetStruct().Get() != items.row ||
                object_field(candidate, STR("InventoryWidget")) != inventory_panel ||
                object_field(candidate, STR("ItemManager")) != menu.manager)
                return "stock_npc_barter_card_unqualified";
            const auto* row = item->ContainerPtrToValuePtr<void>(candidate);
            if (items.identity(row) != source) continue;
            if (card || items.type(row) != find<U::UClass>(stock_npc_barter_item) ||
                items.rounds->GetPropertyValueInContainer(row) != barter_source_units)
                return "stock_npc_barter_source_card_changed";
            card = candidate;
        }
        auto* open = stock_merchant_method(menu.manager, STR("OpenContextMenu"), 1, 8);
        auto* input = field<U::FObjectProperty>(open, STR("ItemCard"));
        auto* split = stock_merchant_method(menu.manager, STR("ActionSplitStack"), 0, 0);
        auto* finish = stock_merchant_method(menu.manager, STR("FinalSplitStack"), 1, 4);
        auto* amount = field<U::FIntProperty>(finish, STR("AmountToTake"));
        auto* insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 12);
        if (!insert) insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 16);
        auto* target = field<U::FObjectProperty>(insert, STR("InventoryWidget"));
        auto* index = field<U::FIntProperty>(insert, STR("Index"));
        auto* held = field<U::FStructProperty>(menu.manager, STR("HeldItem"));
        if (!card || !input || input->GetOffset_Internal() || input->GetPropertyClass().Get() != card->GetClassPrivate() ||
            !split || !amount || amount->GetOffset_Internal() || !target || target->GetOffset_Internal() ||
            !target->GetPropertyClass().Get() || !offer_panel->IsA(target->GetPropertyClass().Get()) ||
            !index || index->GetOffset_Internal() != 8 || !held || held->GetStruct().Get() != items.row ||
            !bool_field(menu.manager, STR("HoldingItem"), false) ||
            !bool_field(menu.manager, STR("IsSplittingStack"), false)) return "stock_npc_barter_split_schema_unavailable";
        menu.manager->ProcessEvent(open, &card);
        auto* context = object_field(menu.manager, STR("ItemContextMenu"));
        if (!exact(context, stock_merchant_context) || object_field(context, STR("Item Card")) != card ||
            object_field(context, STR("ItemManager")) != menu.manager) return "stock_npc_barter_context_missed";
        menu.manager->ProcessEvent(split, nullptr);
        auto* popup = object_field(menu.manager, STR("SplitStackPopup"));
        auto* set_count = stock_merchant_method(popup, STR("SetCount"), 1, 4);
        auto* count = field<U::FIntProperty>(set_count, STR("Count"));
        auto* selected = field<U::FIntProperty>(popup, STR("Count"));
        if (!exact(popup, stock_npc_barter_popup) || object_field(popup, STR("ItemCard")) != card ||
            !bool_field(menu.manager, STR("IsSplittingStack"), true) || !count || count->GetOffset_Internal() ||
            !selected) return "stock_npc_barter_split_popup_unavailable";
        std::int32_t units = wanted_units;
        popup->ProcessEvent(set_count, &units);
        if (selected->GetPropertyValueInContainer(popup) != units) return "stock_npc_barter_split_count_unverified";
        menu.manager->ProcessEvent(finish, &units);
        const auto* item = held->ContainerPtrToValuePtr<void>(menu.manager);
        if (!bool_field(menu.manager, STR("HoldingItem"), true) || items.identity(item) == source ||
            items.rounds->GetPropertyValueInContainer(item) != units) return "stock_npc_barter_held_portion_unverified";
        struct { U::UObject* panel; std::int32_t position; } arguments{offer_panel, -1};
        menu.manager->ProcessEvent(insert, &arguments);
        const auto remaining = stock_barter_row(items, owner, selling ? STR("PlayerBackpack") : STR("Inventory"), source);
        const auto offered = stock_barter_row(items, menu.screen, selling ? STR("PlayerOffer") : STR("TraderOffer"));
        return bool_field(menu.manager, STR("HoldingItem"), false) && remaining &&
            remaining->units == barter_source_units - wanted_units && offered && offered->units == wanted_units &&
            offered->id != source ? std::string_view{} :
            "stock_npc_barter_staged_portion_unverified";
    }

    std::string stock_barter_rep_text(std::optional<int> value)
    {
        return value ? std::to_string(*value) : "-";
    }

    std::string stock_barter_read_busy_alert(const Seat& seat, StockBarterWitness& witness)
    {
        namespace alert = silverfish::stock_alert;
        auto* controller = seat.controller.Get();
        auto* closed = witness.screen.Get();
        ObjectArray stack(controller, STR("MenuStack"));
        if (witness.controller.Get() != controller || witness.source == MerchantGuid{})
            return "stock_npc_barter_busy_scope_unavailable";
        if (stack.size() != 0 || alert::reflect::read_bool(closed, STR("/Script/UMG.Widget:IsInViewport")) == true)
            return "stock_npc_barter_waiting_busy_alert";

        U::UObject* found{};
        auto* world = seat.world.Get();
        auto* alert_type = find<U::UClass>(alert::alert);
        if (!alert_type) return "stock_npc_barter_waiting_busy_alert";
        U::UObjectGlobals::ForEachUObject([&](U::UObject* popup, int, int) {
            if (!live(popup) || popup->GetClassPrivate() != alert_type || popup->GetWorld() != world || !alert::visible(popup))
                return RC::LoopAction::Continue;
            barter_calls::Call owner{popup, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
            auto* text = field<U::FTextProperty>(popup, STR("Messaage"));
            const int size = U::FText::StaticSize();
            if (!owner.object(STR("ReturnValue"), 0, alert::player_controller, true) ||
                !text || size <= 0 || size > U::FText::MaxStorageSize || text->GetSize() != size)
                return RC::LoopAction::Continue;
            owner.invoke(popup);
            if (owner.output(0) != controller) return RC::LoopAction::Continue;
            alignas(std::max_align_t) std::array<std::byte, U::FText::MaxStorageSize> copy{};
            text->InitializeValue(copy.data());
            text->CopyCompleteValue(copy.data(), text->ContainerPtrToValuePtr<void>(popup));
            if (U::FText::StealFromBuffer(copy.data()).ToString() != STR("This trader is busy with another player."))
                return RC::LoopAction::Continue;
            found = popup;
            return RC::LoopAction::Break;
        });
        if (!found) return "stock_npc_barter_waiting_busy_alert";
        witness.screen.Reset();
        witness.source = {};
        return "stock-npc-barter-busy\t" + RC::to_utf8_string(found->GetPathName());
    }

    std::string stock_barter_restore_reputation(const Seat& seat, StockBarterWitness& witness)
    {
        auto* save = witness.reputation_save.Get();
        if (!save) return "stock_npc_barter_reputation_not_staged";
        StockBarterFlags flags;
        if (object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save ||
            object_field(seat.pawn.Get(), STR("Save")) != save || !flags.bind(save))
            return "stock_npc_barter_reputation_restore_owner_changed";
        if (witness.reputation_staged && !flags.write(stock_barter_loner_rep(), witness.reputation_before))
            return "stock_npc_barter_reputation_restore_unverified";
        if (flags.read(stock_barter_loner_rep()) != witness.reputation_before)
            return "stock_npc_barter_reputation_restore_unverified";
        witness.reputation_staged = false;
        return "stock-npc-barter-reputation-restored\t" + stock_barter_rep_text(witness.reputation_before);
    }

    std::string stock_npc_barter_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        std::string_view key = request.pawn;
        const auto delimiter = key.find('|');
        const auto argument = delimiter == key.npos ? std::string_view{} : key.substr(delimiter + 1);
        if (delimiter != key.npos) key = key.substr(0, delimiter);
        if (!stock_npc_barter_fixture_enabled() || !world || world != stock_identity_witness.world.Get() ||
            key != stock_identity_witness.key || !stock_identity_number(key) || stock_identity_witness.retirement_requested ||
            stock_barter_loner_rep().IsNone()) return "stock_npc_barter_wrong_identity";
        auto& witness = stock_barter_witness;
        if (witness.world.Get() != world)
        {
            witness = {};
            witness.world = world;
        }
        if (role == Role::host && request.action == 82 && argument == "restore")
            return stock_barter_restore_reputation(seat, witness);
        if (request.action == 83 && argument == "close")
            return stock_barter_close(seat, witness);
        if (role == Role::client && request.action == 83 && argument == "busy")
            return stock_barter_read_busy_alert(seat, witness);

        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* controller = seat.controller.Get();
        auto* instance = seat.instance.Get();
        StockBarterFlags flags;
        if (!exact(save, stock_merchant_save) || object_field(instance, STR("SaveSlot_Ref")) != save ||
            !bool_field(pawn, STR("Dead"), false) || !flags.bind(save))
            return "stock_npc_barter_save_unqualified";
        if (role == Role::client && request.action == 83 && argument.starts_with("restored|"))
        {
            const auto restored = stock_barter_rep_text(flags.read(stock_barter_loner_rep()));
            return restored == argument.substr(9) ? "stock-npc-barter-reputation-restored\t" + restored :
                "stock_npc_barter_waiting_reputation_restore";
        }
        if (role == Role::client && request.action == 83 && argument == "closed-settled")
        {
            MerchantItems items;
            if (!items.valid()) return "stock_npc_barter_save_unqualified";
            const auto acquired = stock_barter_row(items, save, STR("PlayerBackpack"), {}, witness.guest_source);
            const auto kept = stock_barter_row(items, save, STR("PlayerBackpack"), witness.guest_source);
            const auto wallet = silverfish::resident_wallet::Wallet::read_balances(save);
            if (ObjectArray(controller, STR("MenuStack")).size() != 0)
                return "stock_npc_barter_close_unowned_stack";
            if (!witness.price || !acquired || acquired->units != barter_wanted_units || !kept ||
                kept->units != barter_guest_remainder || acquired->id == witness.source ||
                !wallet || wallet->cash != witness.cash_before - witness.price)
                return "stock_npc_barter_waiting_guest_commit";
            return std::format("stock-npc-barter-closed-settled\t{}\t{}\t{}\t{}", stock_merchant_identity(acquired->id),
                acquired->units, wallet->cash, kept->units);
        }

        constexpr std::string_view seed_player = "seed-player|";
        const auto expected = stock_merchant_identity(argument.starts_with(seed_player) ?
            argument.substr(seed_player.size()) : argument);
        auto* npc = npc_identity::resolve_resident_npc(world, key);
        auto* trader = object_field(npc, STR("BarterRef"));
        MerchantItems items;
        if (!npc || npc != stock_identity_witness.actor.Get() || stock_barter::linked_npc(trader, world) != npc ||
            !items.valid()) return "stock_npc_barter_waiting_stock_link";
        auto* faction = field<U::FByteProperty>(npc, STR("Faction"));
        if (!stock_barter_enum(faction, stock_barter_factions) ||
            faction->GetPropertyValueInContainer(npc) != stock_barter_loner_faction)
            return "stock_npc_barter_unexpected_loner_faction";

        if (role == Role::client && request.action == 79)
        {
            const auto bag = stock_barter_row(items, save, STR("PlayerBackpack"));
            auto* type = load_fixture_item_class(stock_npc_barter_item, stock_npc_barter_asset);
            if (!argument.starts_with(seed_player) || !expected || witness.guest_source != MerchantGuid{} || !bag || bag->units || !type ||
                !silverfish::native_guest_item::inventory_bootstrap_ready(save) ||
                ObjectArray(controller, STR("MenuStack")).size() != 0)
                return "stock_npc_barter_guest_seed_context_unqualified";
            const auto seeded = stock_barter_seed(trader, type, items, save, STR("PlayerBackpack"), expected);
            if (seeded != expected) return "stock_npc_barter_guest_seed_unverified";
            witness.guest_source = *seeded;
            return "stock-npc-barter-guest-seeded\t" + stock_merchant_identity(*seeded);
        }

        if (role == Role::host && (request.action == 79 || request.action == 82))
        {
            auto* remote = stock_merchant_remote(seat, {});
            auto* detached = object_field(remote, STR("Save"));
            silverfish::stock_wallet::Wallet wallet;
            if (!remote || !exact(detached, stock_merchant_save) || !wallet.bind(instance))
                return "stock_npc_barter_host_state_unavailable";
            const auto guest = stock_barter_row(items, detached, STR("PlayerBackpack"), {}, witness.guest_source);
            const auto pack = stock_barter_pack(items, save);
            if (!guest || !pack) return "stock_npc_barter_host_pack_unavailable";
            if (request.action == 82)
            {
                if (witness.detached.Get() != detached) return "stock_npc_barter_host_save_changed";
                if (argument == "baseline")
                {
                    if (ObjectArray(controller, STR("MenuStack")).size() != 0 || witness.source == MerchantGuid{} ||
                        !witness.reputation_staged) return "stock_npc_barter_host_baseline_unqualified";
                    witness.host_pack = *pack;
                    return "stock-npc-barter-baseline";
                }
                if (witness.source == MerchantGuid{}) return "stock_npc_barter_host_source_missing";
                if (*pack != witness.host_pack) return "stock_npc_barter_host_backpack_changed";
                if (!witness.reputation_staged || flags.read(stock_barter_loner_rep()) != stock_barter_approved_reputation)
                    return "stock_npc_barter_host_reputation_changed";
                const auto stock = stock_barter_row(items, trader, STR("Inventory"), witness.source);
                const auto kept = stock_barter_row(items, detached, STR("PlayerBackpack"), witness.guest_source);
                const auto sold = stock_barter_row(items, trader, STR("Inventory"), {}, witness.source);
                if (!stock || stock->units != barter_remainder || guest->units != barter_wanted_units ||
                    !kept || kept->units != barter_guest_remainder || !sold || sold->units != barter_guest_gives ||
                    sold->id == witness.guest_source || guest->id == witness.source ||
                    wallet.amount(instance) >= witness.cash_before)
                    return "stock_npc_barter_waiting_host_commit";
                return std::format("stock-npc-barter-host\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                    stock_merchant_identity(witness.source), stock->units, stock_merchant_identity(guest->id),
                    guest->units, wallet.amount(instance), kept->units, stock_merchant_identity(sold->id));
            }
            auto* box = object_field(trader, STR("Box"));
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            auto* item = load_fixture_item_class(stock_npc_barter_item, stock_npc_barter_asset);
            if (!exact(box, STR("/Script/Engine.BoxComponent")) || !point || !item || guest->units ||
                witness.source != MerchantGuid{} || ObjectArray(controller, STR("MenuStack")).size() != 0 ||
                !bool_field(trader, STR("AcceptCash"), true)) return "stock_npc_barter_seed_context_unqualified";
            std::size_t next{};
            if (!stock_merchant_approach(seat, remote, static_cast<U::AActor*>(trader), *point, false, next))
                return "stock_npc_barter_approach_unavailable";
            const auto guid = stock_barter_seed(trader, item, items, trader, STR("Inventory"));
            const auto guest_guid = stock_barter_seed(trader, item, items, detached, STR("PlayerBackpack"));
            if (!guid || !guest_guid || guid == guest_guid) return "stock_npc_barter_seed_item_unverified";
            witness.guest_source = *guest_guid;
            const int before = wallet.amount(instance);
            if (before < stock_barter_wallet_budget) wallet.change(instance, stock_barter_wallet_budget - before, false);
            const int cash = wallet.amount(instance);
            if (cash != std::max(stock_barter_wallet_budget, before)) return "stock_npc_barter_seed_cash_unverified";
            witness.reputation_save = save;
            witness.reputation_before = flags.read(stock_barter_loner_rep());
            witness.reputation_staged = true;
            stock_barter_log_disposition(npc, remote, instance, true, stock_barter_disposition(npc, remote));
            if (!flags.write(stock_barter_loner_rep(), stock_barter_approved_reputation))
                return "stock_npc_barter_reputation_stage_unverified";
            const auto disposition = stock_barter_disposition(npc, remote);
            if (!disposition || *disposition > stock_barter_max_trade_disposition)
                return "stock_npc_barter_host_reputation_disposition_unverified";

            witness.detached = detached;
            witness.source = *guid;
            witness.host_pack = *pack;
            witness.cash_before = cash;
            const auto where = remote->K2_GetActorLocation();
            return std::format("stock-npc-barter-staged\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}\t{}\t{}\t{}", stock_merchant_identity(*guid),
                cash, where.X(), where.Y(), where.Z(), stock_barter_rep_text(witness.reputation_before),
                stock_barter_approved_reputation, stock_merchant_identity(*guest_guid));
        }

        if (!expected) return "stock_npc_barter_wrong_action";
        if (request.action == 80)
        {
            const bool hosting = role == Role::host;
            const auto bag = stock_barter_row(items, save, STR("PlayerBackpack"), witness.guest_source);
            auto* box = object_field(trader, STR("Box"));
            auto* open = stock_merchant_method(trader, STR("SendInteractionToActor"), 2, 16);
            auto* player = field<U::FObjectProperty>(open, STR("Player"));
            auto* component = field<U::FObjectProperty>(open, STR("HitComponent"));
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
            if (!point || !range) return "stock_npc_barter_interact_focus_unqualified";
            std::size_t next{};
            if (hosting && (witness.source != *expected ||
                !stock_merchant_approach(seat, pawn, static_cast<U::AActor*>(trader), *point, false, next)))
                return "stock_npc_barter_approach_unavailable";
            const auto where = pawn->K2_GetActorLocation();
            const auto distance = std::hypot(where.X() - (*point)[0], where.Y() - (*point)[1], where.Z() - (*point)[2]);
            if (!std::isfinite(distance) || distance >= range->GetPropertyValueInContainer(pawn))
                return "stock_npc_barter_waiting_approach";
            if ((!hosting && (!bag || bag->units != barter_source_units || witness.source != MerchantGuid{})) ||
                ObjectArray(controller, STR("MenuStack")).size() != 0 ||
                !exact(box, STR("/Script/Engine.BoxComponent")) || !player || player->GetOffset_Internal() ||
                !player->GetPropertyClass().Get() || !pawn->IsA(player->GetPropertyClass().Get()) ||
                !component || component->GetOffset_Internal() != 8 || !component->GetPropertyClass().Get() ||
                !box->IsA(component->GetPropertyClass().Get())) return "stock_npc_barter_interact_schema_unqualified";
            const auto reputation = flags.read(stock_barter_loner_rep());
            if (reputation != stock_barter_approved_reputation) return "stock_npc_barter_waiting_reputation";
            const auto disposition = stock_barter_disposition(npc, pawn);
            stock_barter_log_disposition(npc, pawn, instance, hosting, disposition);
            if (!disposition || *disposition > stock_barter_max_trade_disposition)
                return "stock_npc_barter_guest_reputation_disposition_unverified";
            struct { U::AActor* pawn; U::UObject* component; } args{pawn, box};
            trader->ProcessEvent(open, &args);
            auto* created = stock_barter_screen(seat, trader);
            if (!created) return std::string{stock_barter_open_failure(seat, trader)};
            witness.controller = controller;
            witness.screen = created;
            witness.source = *expected;
            return std::format("stock-npc-barter-opened\t{}\t{}\t{}\t{}\t{}", stock_merchant_identity(*expected),
                *reputation, static_cast<unsigned>(*disposition), RC::to_utf8_string(save->GetPathName()),
                RC::to_utf8_string(created->GetPathName()));
        }

        if (role != Role::client) return "stock_npc_barter_wrong_action";
        auto* screen = stock_barter_screen(seat, trader);
        if (!screen || screen != witness.screen.Get() || witness.source != *expected)
            return "stock_npc_barter_screen_changed";
        const auto state = silverfish::native_npc_barter_view::rows(world);
        const auto screen_enabled = barter_calls::read_bool(screen, STR("/Script/UMG.Widget:GetIsEnabled"));
        if (!state.starts_with("native-npc-barter-session\tready\t") || !bool_field(trader, STR("Save"), false) ||
            screen_enabled != true)
            return stock_barter_waiting_catalog(seat, npc, trader, screen, state, screen_enabled);
        StockNpcBarterMenu menu{screen};
        if (const auto failure = menu.bind(seat, trader); !failure.empty()) return std::string{failure};
        const auto wallet = silverfish::resident_wallet::Wallet::read_balances(save);
        const auto stock = stock_barter_row(items, trader, STR("Inventory"), *expected);
        if (!wallet || !stock) return "stock_npc_barter_local_state_unavailable";

        if (request.action == 83)
        {
            const auto guest = stock_barter_row(items, save, STR("PlayerBackpack"), {}, witness.guest_source);
            const auto kept = stock_barter_row(items, save, STR("PlayerBackpack"), witness.guest_source);
            const auto offer = stock_barter_row(items, menu.screen, STR("TraderOffer"));
            if (!witness.price || !guest || guest->units != barter_wanted_units || guest->id == *expected ||
                !kept || kept->units != barter_guest_remainder || stock->units != barter_remainder || !offer || offer->units ||
                wallet->cash != witness.cash_before - witness.price) return "stock_npc_barter_waiting_guest_commit";
            return std::format("stock-npc-barter-guest\t{}\t{}\t{}\t{}\t{}\t{}", stock_merchant_identity(*expected),
                stock->units, stock_merchant_identity(guest->id), guest->units, wallet->cash, kept->units);
        }

        if (request.action != 81 || witness.price || stock->units != barter_source_units)
            return "stock_npc_barter_selection_unavailable";
        if (const auto failure = stock_barter_select(menu, items, *expected, trader, false); !failure.empty())
            return std::string{failure};
        if (const auto failure = stock_barter_select(menu, items, witness.guest_source, save, true); !failure.empty())
            return std::string{failure};
        auto* offer = items.array(menu.screen, STR("TraderOffer"));
        auto* cash = field<U::FIntProperty>(menu.screen, STR("PlayerCashOffer"));
        auto* update = stock_merchant_method(menu.screen, STR("UpdateBalance"), 0, 0);
        auto* confirm = stock_merchant_method(menu.screen,
            STR("BndEvt__BarterScreen_Button_Confirm_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"), 0, 0);
        auto* button = object_field(menu.screen, STR("Button_Confirm"));
        if (!offer || !cash || !update || !confirm || !exact(button, stock_merchant_button))
            return "stock_npc_barter_confirm_schema_unqualified";
        U::FScriptArrayHelper selection(offer, offer->ContainerPtrToValuePtr<void>(menu.screen));
        const auto price = selection.Num() == 1 ? stock_barter_price(menu.screen, trader, items, selection.GetRawPtr(0)) : std::nullopt;
        if (!price || *price > wallet->cash) return "stock_npc_barter_quote_unavailable";
        cash->SetPropertyValueInContainer(menu.screen, *price);
        menu.screen->ProcessEvent(update, nullptr);
        if (barter_calls::read_bool(button, STR("/Script/UMG.Widget:GetIsEnabled")) != true)
            return "stock_npc_barter_confirm_disabled";
        witness.cash_before = wallet->cash;
        witness.price = *price;
        menu.screen->ProcessEvent(confirm, nullptr);
        return std::format("stock-npc-barter-confirmed\t{}\t{}\t{}", stock_merchant_identity(*expected), wallet->cash, *price);
    }
}
