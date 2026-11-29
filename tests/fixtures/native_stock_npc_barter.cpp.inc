// Included after the merchant and NPC identity fixtures in the private stock zone build.
#include "npc_barter.hpp"
#include "npc_barter_view.hpp"
#include "resident_wallet.hpp"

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

    struct StockBarterWitness
    {
        U::FWeakObjectPtr world, detached, screen;
        MerchantGuid source{};
        U::FString host_pack;
        int cash_before{}, price{};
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
                                                 std::optional<MerchantGuid> id = {})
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
            if (id && *id != found) continue;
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

    std::optional<MerchantGuid> stock_barter_seed(U::UObject* trader, U::UClass* type, const MerchantItems& items)
    {
        auto* inventory = items.array(trader, STR("Inventory"));
        auto* call = stock_merchant_method(trader, STR("GenerateItem"), 3, 0x60);
        auto* klass = field<U::FClassProperty>(call, STR("Class"));
        auto* count = field<U::FIntProperty>(call, STR("ItemStackSize"));
        auto* entry = field<U::FStructProperty>(call, STR("Item"));
        if (!inventory || !klass || klass->GetOffset_Internal() || !klass->GetMetaClass().Get() ||
            !type->IsChildOf(klass->GetMetaClass().Get()) || !klass->HasAnyPropertyFlags(U::CPF_Parm) ||
            !count || count->GetOffset_Internal() != 8 || !count->HasAnyPropertyFlags(U::CPF_Parm) ||
            !entry || entry->GetStruct().Get() != items.row || entry->GetOffset_Internal() != 0x10 ||
            entry->GetSize() != 0x50 || !entry->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return {};
        U::FScriptArrayHelper rows(inventory, inventory->ContainerPtrToValuePtr<void>(trader));
        if (rows.Num() < 0 || rows.Num() >= 120) return {};
        StockBarterParams args(entry);
        klass->SetObjectPropertyValue(args.data.data(), type);
        count->SetPropertyValueInContainer(args.data.data(), barter_source_units);
        trader->ProcessEvent(call, args.data.data());
        auto* item = entry->ContainerPtrToValuePtr<void>(args.data.data());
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
        return target > 0 && target < .9 && factor > 0 && std::isfinite(price) && price >= 1 && price <= 1200
            ? std::optional{static_cast<int>(price)} : std::nullopt;
    }

    constexpr auto stock_barter_factions = STR("/Game/Classes/Libraries/Enums_Lib/Factions_Enum.Factions_Enum");
    constexpr auto stock_barter_relations = STR("/Game/Classes/Libraries/Enums_Lib/FactionRelations_Enum.FactionRelations_Enum");
    constexpr std::uint8_t stock_barter_neutral = 2;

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

    std::optional<std::uint8_t> stock_barter_recognized_faction(U::UObject* npc, U::AActor* pawn)
    {
        auto* call = stock_merchant_method(pawn, STR("Identify_Faction"), 6, 0x20);
        auto* asking = field<U::FByteProperty>(call, STR("MyFaction"));
        auto* asker = field<U::FObjectProperty>(call, STR("WhoAsking"));
        auto* transgression = field<U::FBoolProperty>(call, STR("Transgression"));
        auto* recognized = field<U::FByteProperty>(call, STR("TargetFaction"));
        auto* relation = field<U::FByteProperty>(call, STR("Relationship"));
        auto* visibility = field<U::FDoubleProperty>(call, STR("Visibility"));
        auto* faction = field<U::FByteProperty>(npc, STR("Faction"));
        if (!stock_barter_enum(faction, stock_barter_factions) || !stock_barter_parameter(asking, 0) ||
            !stock_barter_parameter(asker, 8) || !asker->GetPropertyClass().Get() || !npc->IsA(asker->GetPropertyClass().Get()) ||
            !stock_barter_parameter(transgression, 0x10) || !stock_barter_parameter(recognized, 0x11, true) ||
            !stock_barter_parameter(relation, 0x12, true) || !stock_barter_parameter(visibility, 0x18, true) ||
            !stock_barter_enum(asking, stock_barter_factions) || !stock_barter_enum(recognized, stock_barter_factions) ||
            !stock_barter_enum(relation, stock_barter_relations)) return {};
        alignas(8) std::array<std::byte, 0x20> parameters{};
        asking->SetPropertyValueInContainer(parameters.data(), faction->GetPropertyValueInContainer(npc));
        asker->SetObjectPropertyValue(asker->ContainerPtrToValuePtr<void>(parameters.data()), npc);
        transgression->SetPropertyValueInContainer(parameters.data(), false);
        pawn->ProcessEvent(call, parameters.data());
        const auto result = recognized->GetPropertyValueInContainer(parameters.data());
        return recognized->GetEnum().Get()->GetNameByValue(result).IsNone() ? std::nullopt : std::optional{result};
    }

    struct ScopedBarterResponse
    {
        U::FWeakObjectPtr npc;
        U::FMapProperty* property{};
        U::FByteProperty *key{}, *value{};
        U::FScriptMapLayout layout{};
        std::optional<std::uint8_t> original;
        std::uint8_t faction{};
        bool changed{};

        auto hash() const { return [this](const void* entry) { return key->GetValueTypeHash(entry); }; }
        auto equal() const { return [this](const void* left, const void* right) { return key->Identical(left, right); }; }

        bool stage(U::UObject* actor, std::uint8_t recognized)
        {
            property = field<U::FMapProperty>(actor, STR("FactionResponce_Override"));
            key = property ? U::CastField<U::FByteProperty>(property->GetKeyProp()) : nullptr;
            value = property ? U::CastField<U::FByteProperty>(property->GetValueProp()) : nullptr;
            if (!stock_barter_enum(key, stock_barter_factions) || !stock_barter_enum(value, stock_barter_relations) ||
                key->GetOffset_Internal() || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash) ||
                value->GetEnum().Get()->GetNameByValue(stock_barter_neutral).IsNone()) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
            auto* map = property->ContainerPtrToValuePtr<U::FScriptMap>(actor);
            if (value->GetOffset_Internal() != layout.ValueOffset || map->Num() < 0 || map->Num() > 16) return false;
            npc = actor;
            faction = recognized;
            if (auto* current = map->FindValue(&faction, layout, hash(), equal()))
            {
                original = value->GetPropertyValue(current);
                value->SetPropertyValue(current, stock_barter_neutral);
            }
            else
            {
                map->FindOrAdd(&faction, layout, hash(), equal(), [&](void* new_key, void* new_value) {
                    key->InitializeValue(new_key);
                    value->InitializeValue(new_value);
                    key->SetPropertyValue(new_key, faction);
                    value->SetPropertyValue(new_value, stock_barter_neutral);
                });
            }
            changed = true;
            const auto* stored = map->FindValue(&faction, layout, hash(), equal());
            return stored && value->GetPropertyValue(stored) == stock_barter_neutral;
        }

        bool restore()
        {
            if (!changed) return true;
            auto* actor = npc.Get();
            if (!live(actor)) return false;
            auto* map = property->ContainerPtrToValuePtr<U::FScriptMap>(actor);
            auto* current = map->FindValue(&faction, layout, hash(), equal());
            if (!current || value->GetPropertyValue(current) != stock_barter_neutral) return false;
            if (original) value->SetPropertyValue(current, *original);
            else
            {
                const auto index = map->FindPairIndex(&faction, layout, hash(), equal());
                if (index == U::INDEX_NONE) return false;
                map->RemoveAt(index, layout);
            }
            changed = false;
            const auto* restored = map->FindValue(&faction, layout, hash(), equal());
            return original ? restored && value->GetPropertyValue(restored) == *original : !restored;
        }

        ~ScopedBarterResponse() { restore(); }
    };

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
        U::UObject *screen{}, *manager{}, *inventory{}, *offer{};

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
            if (!exact(manager, stock_merchant_manager) || object_field(manager, STR("ParentScreen")) != screen)
                return "stock_npc_barter_item_manager_unqualified";
            if (!exact(inventory, stock_merchant_backpack) || object_field(inventory, STR("ItemManager")) != manager ||
                object_field(inventory, STR("Target")) != trader)
                return "stock_npc_barter_inventory_panel_unqualified";
            if (!exact(offer, stock_merchant_backpack) || object_field(offer, STR("ItemManager")) != manager ||
                object_field(offer, STR("Target")) != screen)
                return "stock_npc_barter_offer_panel_unqualified";
            return {};
        }
    };

    std::string_view stock_barter_select(const StockNpcBarterMenu& menu, const MerchantItems& items,
                                        const MerchantGuid& source, U::UObject* trader)
    {
        ObjectArray cards(menu.inventory, STR("Cards"));
        if (cards.size() < 1 || cards.size() > 128) return "stock_npc_barter_cards_unavailable";
        U::UObject* card{};
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* candidate = cards.at(index);
            auto* item = field<U::FStructProperty>(candidate, STR("Item"));
            if (!exact(candidate, stock_merchant_card) || !item || item->GetStruct().Get() != items.row ||
                object_field(candidate, STR("InventoryWidget")) != menu.inventory ||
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
            !target->GetPropertyClass().Get() || !menu.offer->IsA(target->GetPropertyClass().Get()) ||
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
        std::int32_t units = barter_wanted_units;
        popup->ProcessEvent(set_count, &units);
        if (selected->GetPropertyValueInContainer(popup) != units) return "stock_npc_barter_split_count_unverified";
        menu.manager->ProcessEvent(finish, &units);
        const auto* item = held->ContainerPtrToValuePtr<void>(menu.manager);
        if (!bool_field(menu.manager, STR("HoldingItem"), true) || items.identity(item) == source ||
            items.rounds->GetPropertyValueInContainer(item) != units) return "stock_npc_barter_held_portion_unverified";
        struct { U::UObject* panel; std::int32_t position; } arguments{menu.offer, -1};
        menu.manager->ProcessEvent(insert, &arguments);
        const auto remaining = stock_barter_row(items, trader, STR("Inventory"), source);
        const auto offered = stock_barter_row(items, menu.screen, STR("TraderOffer"));
        return bool_field(menu.manager, STR("HoldingItem"), false) && remaining && remaining->units == barter_remainder &&
            offered && offered->units == barter_wanted_units && offered->id != source ? std::string_view{} :
            "stock_npc_barter_staged_portion_unverified";
    }

    std::string stock_npc_barter_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        std::string_view key = request.pawn;
        const auto delimiter = key.find('|');
        const auto expected = delimiter == key.npos ? std::optional<MerchantGuid>{} :
            stock_merchant_identity(key.substr(delimiter + 1));
        if (delimiter != key.npos) key = key.substr(0, delimiter);
        if (!stock_npc_barter_fixture_enabled() || !world || world != stock_identity_witness.world.Get() ||
            key != stock_identity_witness.key || !stock_identity_number(key) || stock_identity_witness.retirement_requested)
            return "stock_npc_barter_wrong_identity";
        auto* npc = npc_identity::resolve_resident_npc(world, key);
        auto* trader = object_field(npc, STR("BarterRef"));
        MerchantItems items;
        if (!npc || npc != stock_identity_witness.actor.Get() || stock_barter::linked_npc(trader, world) != npc ||
            !items.valid()) return "stock_npc_barter_waiting_stock_link";
        auto& witness = stock_barter_witness;
        if (witness.world.Get() != world)
        {
            witness = {};
            witness.world = world;
        }

        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* controller = seat.controller.Get();
        auto* instance = seat.instance.Get();
        if (!exact(save, stock_merchant_save) || !bool_field(pawn, STR("Dead"), false))
            return "stock_npc_barter_save_unqualified";

        if (role == Role::host && (request.action == 79 || request.action == 82))
        {
            auto* remote = stock_merchant_remote(seat, {});
            auto* detached = object_field(remote, STR("Save"));
            silverfish::stock_wallet::Wallet wallet;
            if (!remote || !exact(detached, stock_merchant_save) || !wallet.bind(instance))
                return "stock_npc_barter_host_state_unavailable";
            const auto guest = stock_barter_row(items, detached, STR("PlayerBackpack"));
            const auto pack = stock_barter_pack(items, save);
            if (!guest || !pack) return "stock_npc_barter_host_pack_unavailable";
            if (request.action == 82)
            {
                if (witness.detached.Get() != detached || witness.source == MerchantGuid{} || *pack != witness.host_pack)
                    return "stock_npc_barter_host_state_changed";
                const auto stock = stock_barter_row(items, trader, STR("Inventory"), witness.source);
                if (!stock || stock->units != barter_remainder || guest->units != barter_wanted_units ||
                    guest->id == witness.source || wallet.amount(instance) >= witness.cash_before)
                    return "stock_npc_barter_waiting_host_commit";
                return std::format("stock-npc-barter-host\t{}\t{}\t{}\t{}\t{}", stock_merchant_identity(witness.source),
                    stock->units, stock_merchant_identity(guest->id), guest->units, wallet.amount(instance));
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
            stock_barter_log_disposition(npc, remote, instance, true, stock_barter_disposition(npc, remote));
            const auto guid = stock_barter_seed(trader, item, items);
            if (!guid) return "stock_npc_barter_seed_item_unverified";
            const int before = wallet.amount(instance);
            if (before < 1200) wallet.change(instance, 1200 - before, false);
            const int cash = wallet.amount(instance);
            if (cash != std::max(1200, before)) return "stock_npc_barter_seed_cash_unverified";
            witness.detached = detached;
            witness.source = *guid;
            witness.host_pack = *pack;
            witness.cash_before = cash;
            const auto where = remote->K2_GetActorLocation();
            return std::format("stock-npc-barter-staged\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}", stock_merchant_identity(*guid),
                cash, where.X(), where.Y(), where.Z());
        }

        if (role != Role::client || !expected) return "stock_npc_barter_wrong_action";
        if (request.action == 80)
        {
            const auto bag = stock_barter_row(items, save, STR("PlayerBackpack"));
            auto* box = object_field(trader, STR("Box"));
            auto* open = stock_merchant_method(trader, STR("SendInteractionToActor"), 2, 16);
            auto* player = field<U::FObjectProperty>(open, STR("Player"));
            auto* component = field<U::FObjectProperty>(open, STR("HitComponent"));
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
            if (!point || !range) return "stock_npc_barter_interact_focus_unqualified";
            const auto where = pawn->K2_GetActorLocation();
            const auto distance = std::hypot(where.X() - (*point)[0], where.Y() - (*point)[1], where.Z() - (*point)[2]);
            if (!std::isfinite(distance) || distance >= range->GetPropertyValueInContainer(pawn))
                return "stock_npc_barter_waiting_approach";
            if (!bag || bag->units || witness.source != MerchantGuid{} || ObjectArray(controller, STR("MenuStack")).size() != 0 ||
                !exact(box, STR("/Script/Engine.BoxComponent")) || !player || player->GetOffset_Internal() ||
                !player->GetPropertyClass().Get() || !pawn->IsA(player->GetPropertyClass().Get()) ||
                !component || component->GetOffset_Internal() != 8 || !component->GetPropertyClass().Get() ||
                !box->IsA(component->GetPropertyClass().Get())) return "stock_npc_barter_interact_schema_unqualified";
            const auto disposition = stock_barter_disposition(npc, pawn);
            stock_barter_log_disposition(npc, pawn, instance, false, disposition);
            ScopedBarterResponse neutral;
            if (disposition && *disposition > stock_barter_neutral)
            {
                // The actor is the exact guest replica of the private fixture NPC.
                // An ordinary stock disposition override leaves both saves alone.
                const auto recognized = stock_barter_recognized_faction(npc, pawn);
                if (!recognized || !bool_field(npc, STR("HighSecurity"), false) || !neutral.stage(npc, *recognized) ||
                    stock_barter_disposition(npc, pawn) != stock_barter_neutral)
                    return "stock_npc_barter_neutral_fixture_disposition_unverified";
            }
            struct { U::AActor* pawn; U::UObject* component; } args{pawn, box};
            trader->ProcessEvent(open, &args);
            if (!neutral.restore()) return "stock_npc_barter_fixture_disposition_restore_failed";
            auto* created = stock_barter_screen(seat, trader);
            if (!created) return std::string{stock_barter_open_failure(seat, trader)};
            witness.screen = created;
            witness.source = *expected;
            return std::format("stock-npc-barter-opened\t{}", stock_merchant_identity(*expected));
        }

        auto* screen = stock_barter_screen(seat, trader);
        if (!screen || screen != witness.screen.Get() || witness.source != *expected)
            return "stock_npc_barter_screen_changed";
        const auto state = silverfish::native_npc_barter_view::rows(world);
        if (!state.starts_with("native-npc-barter-session\tready\t") || !bool_field(trader, STR("Save"), false) ||
            barter_calls::read_bool(screen, STR("/Script/UMG.Widget:GetIsEnabled")) != true)
            return "stock_npc_barter_waiting_catalog";
        StockNpcBarterMenu menu{screen};
        if (const auto failure = menu.bind(seat, trader); !failure.empty()) return std::string{failure};
        const auto wallet = silverfish::resident_wallet::Wallet::read_balances(save);
        const auto stock = stock_barter_row(items, trader, STR("Inventory"), *expected);
        if (!wallet || !stock) return "stock_npc_barter_local_state_unavailable";

        if (request.action == 83)
        {
            const auto guest = stock_barter_row(items, save, STR("PlayerBackpack"));
            const auto offer = stock_barter_row(items, menu.screen, STR("TraderOffer"));
            if (!witness.price || !guest || guest->units != barter_wanted_units || guest->id == *expected ||
                stock->units != barter_remainder || !offer || offer->units ||
                wallet->cash != witness.cash_before - witness.price) return "stock_npc_barter_waiting_guest_commit";
            return std::format("stock-npc-barter-guest\t{}\t{}\t{}\t{}\t{}", stock_merchant_identity(*expected),
                stock->units, stock_merchant_identity(guest->id), guest->units, wallet->cash);
        }

        if (request.action != 81 || witness.price || stock->units != barter_source_units)
            return "stock_npc_barter_selection_unavailable";
        if (const auto failure = stock_barter_select(menu, items, *expected, trader); !failure.empty())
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
