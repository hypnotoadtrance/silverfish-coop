// One private headless witness through the real Observatory stash and ItemManager.
#include "resident_stash_schema.hpp"

namespace
{
    namespace stash_schema = silverfish::resident_stash;
    constexpr auto stock_stash_flag = "SILVERFISH_COOP_NATIVE_STOCK_STASH_PROOF";
    constexpr auto stock_stash_actor = STR(
        "/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.Stash_Large_BP_C_2");
    constexpr auto stock_stash_kind = STR("/Game/Classes/Actors/Stash_Large_BP.Stash_Large_BP_C");
    constexpr auto stock_stash_screen = STR("/Game/Classes/GUI/New/StashScreen.StashScreen_C");
    constexpr stash_schema::Guid stock_stash_id{0x248DE493, 0x40F13D2C, 0x5060A1BB, 0x4D0491C8};

    bool stock_stash_fixture_enabled()
    {
        return zone_fixture_enabled() && stock_reload_fixture_enabled() &&
            enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STASH_PROOF");
    }

    std::string stock_stash_read(U::UObject* save, std::string_view identity, int expected_units = 0)
    {
        const auto wanted = stock_merchant_identity(identity);
        MerchantItems items;
        auto* bag = items.valid() ? items.array(save, STR("PlayerBackpack")) : nullptr;
        auto* row = bag ? U::CastField<U::FStructProperty>(bag->GetInner()) : nullptr;
        stash_schema::Schema stashes;
        if (!wanted || !stashes.bind(save, row)) return "stock_stash_fixture_read_unavailable";
        U::FScriptArrayHelper stores(stashes.stores, stashes.stores->ContainerPtrToValuePtr<void>(save));
        U::FScriptArrayHelper backpack(bag, bag->ContainerPtrToValuePtr<void>(save));
        if (stores.Num() < 0 || stores.Num() > 128 || backpack.Num() < 0 || backpack.Num() > 4096)
            return "stock_stash_fixture_read_bounds";
        unsigned carried{}, stored{};
        unsigned long long digest = 14695981039346656037ULL;
        const auto hash = [&](std::string_view text) {
            for (const unsigned char byte : text) digest = (digest ^ byte) * 1099511628211ULL;
        };
        for (int index = 0; index < backpack.Num(); ++index)
            carried += items.identity(backpack.GetRawPtr(index)) == *wanted;
        for (int site = 0; site < stores.Num(); ++site)
        {
            const auto* entry = stores.GetRawPtr(site);
            const auto id = stashes.identity(entry);
            hash(stock_merchant_identity(id));
            auto rows = stashes.items(entry);
            if (rows.Num() < 0 || rows.Num() > 4096) return "stock_stash_fixture_read_bounds";
            hash(std::to_string(rows.Num()));
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* item = rows.GetRawPtr(index);
                const auto guid = items.identity(item);
                if (guid == *wanted)
                {
                    if (!(stashes.combined->GetPropertyValueInContainer(save) ? site == 0 : id == stock_stash_id) ||
                        (expected_units && items.rounds->GetPropertyValueInContainer(item) != expected_units))
                        return "stock_stash_fixture_wrong_site";
                    ++stored;
                }
                if (guid == MerchantGuid{} && items.type(item) == nullptr) continue;
                const auto exported = silverfish::loot_escrow::export_stock_inventory_row(save, row, item);
                if (!exported) return "stock_stash_fixture_typed_row_unavailable";
                hash(exported->text);
            }
        }
        return std::format("stock-stash-state\t{}\t{}\t{:016X}", carried, stored, digest);
    }

    std::string stock_stash_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        static U::FWeakObjectPtr stash_world, stash_stream;
        if (stash_world.Get() != world)
        {
            stash_world = world;
            stash_stream.Reset();
        }
        auto* stash = find<U::AActor>(stock_stash_actor);
        const bool stream_check = request.action == 173 && request.pawn == "stream";
        if (stream_check && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_STREAMED_STASH_PROOF") &&
            stock_stash_fixture_enabled() && session::world_package(world) == stock_merchant_map)
        {
            if (!stash_stream.Get())
                stash_stream = load_proof_level(world, STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P"),
                    STR("Coop-Observatory-Stash-Room"), {30000., 30000., 4000.});
            if (!stash_stream.Get()) return "stock-stash-stream-load-unavailable";
        }
        if (auto* stream = stash_stream.Get(); stream && (stream_check || request.action != 173))
        {
            const auto state = read_dock_door_stream(stream);
            if (!state || !state->visible || !live(state->level)) return "stock-stash-stream-waiting";
            const auto path = state->level->GetPathName() + STR(".Stash_Large_BP_C_2");
            stash = find<U::AActor>(path.c_str());
            if (!exact(stash, stock_stash_kind) || stash->GetLevel() != state->level ||
                !silverfish::native_zone::visible_actor_level(stash, world)) return "stock-stash-stream-actor-unavailable";
            if (stream_check)
                return std::format("stock-stash-stream-ready\t{}\t{}", int(stash->GetWorld() == world), RC::to_utf8_string(path));
        }
        auto* box = object_field(stash, STR("Box"));
        auto* site = field<U::FStructProperty>(stash, STR("Stash_ID"));
        const bool host = role == Role::host;
        if (!stock_stash_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !stock_actor(pawn, world, host ? 3 : 2) || !exact(save, stock_merchant_save) ||
            object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save ||
            !exact(stash, stock_stash_kind) || !silverfish::native_zone::visible_actor_level(stash, world) ||
            !exact(box, stock_box_type) ||
            box->GetOuterPrivate() != stash || !site || site->GetSize() != sizeof(stock_stash_id) ||
            std::memcmp(site->ContainerPtrToValuePtr<void>(stash), stock_stash_id.data(), sizeof(stock_stash_id)))
            return "stock_stash_fixture_scope_unavailable";
        if (request.action == 173) return stock_stash_read(save, request.pawn);
        if (request.action == 170 || request.action == 171)
        {
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            ObjectArray menus(seat.controller.Get(), STR("MenuStack"));
            if (!point || menus.size() != 0) return "stock_stash_fixture_input_unavailable";
            if (host && request.action == 170)
            {
                static std::size_t next{};
                return stock_board_approach(seat, request, stash, *point, "stock-stash-approach", &next);
            }
            if (!host && request.action == 171)
                return std::string(silverfish::stock_door_fixture::press(pawn, box, *point, stock_stash_flag));
            return "stock_stash_fixture_input_owner";
        }
        if (host || request.action != 172) return "stock_stash_fixture_input_owner";
        auto* controller = seat.controller.Get();
        ObjectArray menus(controller, STR("MenuStack"));
        auto* screen = menus.size() == 1 ? menus.at(0) : nullptr;
        if (!exact(screen, stock_stash_screen) || object_field(screen, STR("Stash")) != stash ||
            object_field(screen, STR("PlayerFP")) != pawn) return "stock_stash_fixture_exact_ui_unavailable";
        if (request.pawn == "close")
        {
            auto* fn = controller->GetFunctionByNameInChain(U::FName{STR("CloseMenu")});
            auto* result = field<U::FBoolProperty>(fn, STR("Success"));
            if (!fn || fn->GetOuterPrivate() != controller->GetClassPrivate() || fn->GetNumParms() != 1 ||
                fn->GetParmsSize() != 1 || !result || result->GetOffset_Internal() != 0 ||
                !result->HasAnyPropertyFlags(U::CPF_OutParm) || fn->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native))
                return "stock_stash_fixture_close_unavailable";
            std::uint8_t closed{};
            controller->ProcessEvent(fn, &closed);
            return result->GetPropertyValueInContainer(&closed) ? "stock-stash-closed" : "stock_stash_fixture_close_refused";
        }

        const auto argument = std::string_view{request.pawn};
        const bool splitting = argument.starts_with("split|");
        const auto wanted = stock_merchant_identity(splitting ? argument.substr(6) : argument);
        auto* manager = object_field(screen, STR("ItemManager"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* hovered = field<U::FObjectProperty>(manager, STR("HoveredCard"));
        auto* move = manager ? manager->GetFunctionByNameInChain(U::FName{STR("QuickMove")}) : nullptr;
        MerchantItems items;
        if (!wanted || !items.valid() || !exact(manager, stock_merchant_manager) || !exact(panel, stock_merchant_backpack) ||
            object_field(manager, STR("ParentScreen")) != screen || object_field(panel, STR("ItemManager")) != manager ||
            !bool_field(manager, STR("HoldingItem"), false) || !bool_field(manager, STR("IsTakingItem"), false) ||
            !hovered || !move || move->GetOuterPrivate() != manager->GetClassPrivate() || move->GetNumParms() ||
            move->GetParmsSize() || move->GetReturnProperty() || move->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native))
            return "stock_stash_fixture_quick_move_unavailable";
        ObjectArray cards(panel, STR("Cards"));
        if (cards.size() < 1 || cards.size() > 4096) return "stock_stash_fixture_no_cards";
        U::UObject* card{};
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* candidate = cards.at(index);
            if (!exact(candidate, stock_merchant_card) || object_field(candidate, STR("ItemManager")) != manager ||
                object_field(candidate, STR("InventoryWidget")) != panel) continue;
            auto* item = field<U::FStructProperty>(candidate, STR("Item"));
            if (!item || item->GetStruct().Get() != items.row ||
                items.identity(item->ContainerPtrToValuePtr<void>(candidate)) != *wanted) continue;
            if (card) return "stock_stash_fixture_duplicate_card";
            card = candidate;
        }
        if (!card) return "stock_stash_fixture_exact_card_unavailable";
        hovered->SetObjectPropertyValue(hovered->ContainerPtrToValuePtr<void>(manager), card);
        if (splitting)
        {
            auto* destination = object_field(screen, STR("StashPanel"));
            auto* begin = stock_merchant_method(manager, STR("BeginSplitStack"), 0, 0);
            auto* confirm = stock_merchant_method(manager, STR("FinalSplitStack"), 1, 4);
            auto* amount = field<U::FIntProperty>(confirm, STR("AmountToTake"));
            auto* place = stock_merchant_method(manager, STR("InsertItem"), 2, 12);
            if (!place) place = stock_merchant_method(manager, STR("InsertItem"), 2, 16);
            auto* widget = field<U::FObjectProperty>(place, STR("InventoryWidget"));
            auto* index = field<U::FIntProperty>(place, STR("Index"));
            auto* held = field<U::FStructProperty>(manager, STR("HeldItem"));
            if (!exact(destination, stock_merchant_backpack) || destination == panel ||
                object_field(destination, STR("ItemManager")) != manager ||
                !begin || !amount || amount->GetOffset_Internal() || !widget || widget->GetOffset_Internal() ||
                !widget->GetPropertyClass().Get() || !destination->IsA(widget->GetPropertyClass().Get()) ||
                !index || index->GetOffset_Internal() != 8 || !held || held->GetStruct().Get() != items.row)
                return "stock_stash_fixture_split_schema_unavailable";
            manager->ProcessEvent(begin, nullptr);
            auto* popup = object_field(manager, STR("SplitStackPopup"));
            auto* choose = stock_merchant_method(popup, STR("SetCount"), 1, 4);
            auto* selected = field<U::FIntProperty>(popup, STR("Count"));
            auto* count = field<U::FIntProperty>(choose, STR("Count"));
            if (!exact(popup, STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C")) ||
                object_field(popup, STR("ItemCard")) != card || !bool_field(manager, STR("IsSplittingStack"), true) ||
                !selected || !count || count->GetOffset_Internal()) return "stock_stash_fixture_split_popup_unavailable";
            std::int32_t units = 6;
            popup->ProcessEvent(choose, &units);
            if (selected->GetPropertyValueInContainer(popup) != units) return "stock_stash_fixture_split_count_unverified";
            manager->ProcessEvent(confirm, &units);
            const auto* row = held->ContainerPtrToValuePtr<void>(manager);
            const auto portion = items.identity(row);
            if (!bool_field(manager, STR("HoldingItem"), true) || portion == *wanted || portion == MerchantGuid{} ||
                items.rounds->GetPropertyValueInContainer(row) != units)
                return "stock_stash_fixture_split_cursor_unverified";
            struct { U::UObject* panel; std::int32_t position; } arguments{destination, -1};
            manager->ProcessEvent(place, &arguments);
            const auto id = stock_merchant_identity(portion);
            if (!bool_field(manager, STR("HoldingItem"), false) ||
                !stock_stash_read(save, id, units).starts_with("stock-stash-state\t0\t1\t"))
                return "stock_stash_fixture_split_destination_unverified";
            return "stock-stash-split\t" + id;
        }
        manager->ProcessEvent(move, nullptr);
        return stock_stash_read(save, request.pawn);
    }
}
