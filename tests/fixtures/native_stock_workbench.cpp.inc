// This private fixture follows the stock workbench's Interact and Confirm menu callbacks.
#include "borough_barter.hpp"

#include <map>

namespace
{
    bool seed_scripted_item(U::AActor*, U::UObject*, U::UClass*, const MerchantItems&, const MerchantGuid&, int);

    constexpr auto bench_proof_flag = "SILVERFISH_COOP_NATIVE_STOCK_WORKBENCH_PROOF";
    constexpr auto stock_bench_instance = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.StaticMeshActor_51");
    constexpr auto stock_bench_type = STR("/Game/Assets/StaticMeshes/Mesh_Props/Furnature/CraftingBench_BP.CraftingBench_BP_C");
    constexpr auto stock_bench_screen = STR("/Game/Classes/GUI/Menu_Trade_Widget.Menu_Trade_Widget_C");
    constexpr auto stock_bench_board = STR("/Game/Classes/Items/Item_CompBoard.Item_CompBoard_C");
    constexpr auto stock_bench_scrap = STR("/Game/Classes/Items/Item_ElectronicScrap.Item_ElectronicScrap_C");
    constexpr auto stock_bench_suit = STR("/Game/Classes/Armor_Items/Armor_HazzardSuit.Armor_HazzardSuit_C");
    constexpr auto stock_bench_suit_id = "5573BEB1B66F4A3F80234E14E983F883";

    struct BenchWitness
    {
        U::FWeakObjectPtr save;
        MerchantGuid board{}, previous_armor{};
        std::size_t approach{};
        bool pressed{}, confirmed{};
    };
    BenchWitness bench_host, bench_guest;

    bool stock_workbench_fixture_enabled()
    {
        return stock_merchant_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_WORKBENCH_PROOF");
    }

    struct BenchRows
    {
        int boards{};
        std::map<std::string, int> scrap;

        std::string text() const
        {
            std::string encoded;
            for (const auto& [guid, units] : scrap)
            {
                if (!encoded.empty()) encoded.push_back(',');
                encoded.append(std::format("{}:{}", guid, units));
            }
            return std::format("{}\t{}", boards, encoded.empty() ? "-" : encoded);
        }
    };

    std::optional<BenchRows> bench_rows(const MerchantItems& items, U::UObject* save, const MerchantGuid& payment)
    {
        auto* pack = items.array(save, STR("PlayerBackpack"));
        auto* board = find<U::UClass>(stock_bench_board);
        auto* scrap = find<U::UClass>(stock_bench_scrap);
        if (!pack || !board || !scrap) return {};
        U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() > stock_merchant_row_limit) return {};
        BenchRows found;
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            const auto guid = items.identity(row);
            const auto units = items.rounds->GetPropertyValueInContainer(row);
            if (guid == payment)
            {
                if (items.type(row) != board || found.boards) return {};
                found.boards = 1;
            }
            if (items.type(row) == scrap && (guid == MerchantGuid{} || units < 1 || units > 1000000 ||
                !found.scrap.emplace(stock_merchant_identity(guid), units).second)) return {};
        }
        return found;
    }

    bool bench_armor(const Seat& seat, U::UObject* save, const MerchantItems& items, bool equip)
    {
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* body = field<U::FStructProperty>(save, STR("PlayerArmor"));
        auto* pack = items.array(save, STR("PlayerBackpack"));
        auto* recalculate = stock_merchant_method(seat.instance.Get(), STR("Calc_CarryWeight"), 0, 0);
        const auto suit = stock_merchant_identity(stock_bench_suit_id);
        if (!body || body->GetStruct().Get() != items.row || !pack || !suit || !recalculate) return false;
        auto* worn = body->ContainerPtrToValuePtr<void>(save);
        if (equip && items.identity(worn) == *suit) return true;
        if (!equip && items.identity(worn) != *suit) return false;
        auto* type = load_fixture_item_class(stock_bench_suit,
            STR("/Game/Classes/Armor_Items/Armor_HazzardSuit.Armor_HazzardSuit"));
        if (!type || (equip && !seed_scripted_item(pawn, save, type, items, *suit, 1))) return false;
        U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(save));
        const auto key = equip ? *suit : bench_guest.previous_armor;
        if (equip) bench_guest.previous_armor = items.identity(worn);
        void* restore{};
        int index{};
        if (key != MerchantGuid{})
        {
            for (; index < rows.Num() && items.identity(rows.GetRawPtr(index)) != key; ++index) {}
            if (index >= rows.Num()) return false;
            restore = rows.GetRawPtr(index);
        }
        else
        {
            auto* defaults = save->GetClassPrivate()->GetClassDefaultObject().Get();
            if (!merchant_calls::valid(defaults) || !defaults->HasAnyFlags(U::RF_ClassDefaultObject)) return false;
            restore = body->ContainerPtrToValuePtr<void>(defaults);
        }
        const auto destroy = [body](void* row) { body->DestroyAndFreeValue(row); };
        const std::unique_ptr<void, decltype(destroy)> original(body->AllocateAndInitializeValue(), destroy);
        if (!original) return false;
        body->CopyCompleteValue(original.get(), worn);
        body->CopyCompleteValue(worn, restore);
        if (key != MerchantGuid{})
        {
            if (equip && bench_guest.previous_armor != MerchantGuid{})
                body->CopyCompleteValue(restore, original.get());
            else rows.RemoveValues(index, 1);
        }
        seat.instance.Get()->ProcessEvent(recalculate, nullptr);
        return object_field(pawn, STR("Save")) == save && items.identity(worn) == key;
    }

    U::UObject* bench_menu(const Seat& seat, U::UObject* bench)
    {
        ObjectArray menus(seat.controller.Get(), STR("MenuStack"));
        auto* screen = menus.size() == 1 ? menus.at(0) : nullptr;
        auto* child = object_field(object_field(bench, STR("TradePost_BP")), STR("ChildActor"));
        if (!exact(screen, stock_bench_screen) || !live(child) || object_field(screen, STR("Shop")) != child ||
            screen->GetWorld() != seat.world.Get() || !mounted(screen)) return nullptr;
        merchant_calls::Call owner{screen, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return nullptr;
        owner.invoke(screen);
        return owner.output(0) == seat.pawn.Get() ? screen : nullptr;
    }

    U::UObject* bench_confirm_card(const Seat& seat, U::UObject* screen)
    {
        auto* panel = object_field(screen, STR("ScrollBox_Inventory"));
        if (!exact(panel, STR("/Script/UMG.ScrollBox"))) return nullptr;
        merchant_calls::Call count{panel, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        merchant_calls::Call child{panel, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        auto* result = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        if (!result || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true)) return nullptr;
        count.invoke(panel);
        const auto length = result->GetPropertyValueInContainer(count.data.data());
        if (length < 1 || length > 40) return nullptr;
        U::UObject* match{};
        for (int index = 0; index < length; ++index)
        {
            child.copy_at(0, index);
            child.invoke(panel);
            auto* card = child.output(8);
            if (object_field(card, STR("ParentWidget")) != screen ||
                !silverfish::borough_barter::stock_workbench_offer(
                    static_cast<U::UWorld*>(seat.world.Get()), seat.pawn.Get(), card)) continue;
            auto* button = object_field(card, STR("Button_ConfirmTrade"));
            if (match || !live(button) ||
                merchant_calls::read_bool(button, STR("/Script/UMG.Widget:GetIsEnabled")) != true) return nullptr;
            match = card;
        }
        return match;
    }

    std::string stock_workbench_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* bench = U::Cast<U::AActor>(find<U::UObject>(stock_bench_instance));
        const MerchantItems items;
        if (!stock_workbench_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !exact(bench, stock_bench_type) || bench->GetWorld() != world ||
            !bool_field(pawn, STR("Dead"), false) || !items.valid() || !exact(save, stock_merchant_save) ||
            object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save) return "stock_workbench_scope_unavailable";
        auto* box = object_field(bench, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != bench) return "stock_workbench_box_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "stock_workbench_box_geometry_unavailable";
        const bool host = role == Role::host;
        const auto separator = request.pawn.rfind('|');
        const auto payment = stock_merchant_identity(host && separator != request.pawn.npos
            ? std::string_view{request.pawn}.substr(separator + 1) : std::string_view{request.pawn});
        if (!payment) return "stock_workbench_board_unavailable";
        auto* board = load_fixture_item_class(stock_bench_board, STR("/Game/Classes/Items/Item_CompBoard.Item_CompBoard"));
        auto* scrap = load_fixture_item_class(stock_bench_scrap,
            STR("/Game/Classes/Items/Item_ElectronicScrap.Item_ElectronicScrap"));
        if (!board || !scrap) return "stock_workbench_item_schema_unavailable";
        if (host)
        {
            if (separator == request.pawn.npos || !separator) return "stock_workbench_exact_remote_required";
            auto* remote = stock_merchant_remote(seat, std::string_view{request.pawn}.substr(0, separator));
            auto* detached = object_field(remote, STR("Save"));
            const bool staged = bench_host.save.Get() == detached && bench_host.board == *payment;
            if (!remote || !exact(detached, stock_merchant_save)) return "stock_workbench_waiting_remote";
            if (request.action == 183 && staged)
            {
                const auto current = bench_rows(items, detached, *payment);
                return current && current->boards == 0 ? "stock-workbench-mirror\t" + current->text()
                    : "stock_workbench_waiting_mirror";
            }
            if (request.action != 180) return "stock_workbench_host_action_unavailable";
            // The remote save already owns the stock payment when Confirm publishes the mirror.
            auto next = staged ? bench_host.approach : 0;
            if (!stock_merchant_approach(seat, remote, bench, *point, staged, next))
                return "stock_workbench_approach_unavailable";
            if (!staged && !seed_scripted_item(remote, detached, board, items, *payment, 1))
                return "stock_workbench_board_seed_unverified";
            bench_host = {detached, *payment, {}, next};
            const auto where = remote->K2_GetActorLocation();
            const auto rows = bench_rows(items, detached, *payment);
            if (!rows || !rows->boards) return "stock_workbench_board_row_unavailable";
            return std::format("stock-workbench-staged\t{:.4f}\t{:.4f}\t{:.4f}\t{}",
                where.X(), where.Y(), where.Z(), rows->text());
        }

        const bool staged = bench_guest.save.Get() == save && bench_guest.board == *payment;
        if (request.action == 181)
        {
            if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
                return "stock_workbench_guest_menu_busy";
            if (!staged)
            {
                const auto rows = bench_rows(items, save, *payment);
                if (!rows || (!rows->boards && !seed_scripted_item(pawn, save, board, items, *payment, 1)) ||
                    !bench_armor(seat, save, items, true)) return "stock_workbench_guest_seed_unverified";
                bench_guest.save = save;
                bench_guest.board = *payment;
                bench_guest.pressed = bench_guest.confirmed = false;
            }
            const auto pressed = silverfish::stock_door_fixture::press(pawn, box, *point, bench_proof_flag);
            if (pressed != "stock_interact_pressed") return std::string{pressed};
            bench_guest.pressed = true;
            return "stock-workbench-interact";
        }
        if (!staged) return request.action == 183 ? "stock-workbench-closed" : "stock_workbench_guest_scope_changed";
        auto* screen = bench_menu(seat, bench);
        if (request.action == 183)
        {
            if (screen)
            {
                auto* close = stock_merchant_method(seat.controller.Get(), STR("CloseMenu"), 1, sizeof(bool));
                auto* success = field<U::FBoolProperty>(close, STR("Success"));
                if (!success || success->GetOffset_Internal() != 0 ||
                    !success->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return "stock_workbench_close_unavailable";
                bool closed{};
                seat.controller.Get()->ProcessEvent(close, &closed);
                if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
                    return "stock_workbench_close_unverified";
            }
            if (!bench_armor(seat, save, items, false)) return "stock_workbench_armor_restore_unverified";
            bench_guest = {};
            return "stock-workbench-closed";
        }
        if (request.action != 182 || !bench_guest.pressed || bench_guest.confirmed)
            return "stock_workbench_guest_action_unavailable";
        if (!screen) return "stock_workbench_waiting_screen";
        auto* card = bench_confirm_card(seat, screen);
        if (!card) return "stock_workbench_waiting_recipe";
        const auto before = bench_rows(items, save, *payment);
        auto* confirm = stock_merchant_method(card,
            STR("BndEvt__TradeOffer_Widget_Button_ConfirmTrade_K2Node_ComponentBoundEvent_0_Pressed__DelegateSignature"), 0, 0);
        if (!confirm || !before || !before->boards) return "stock_workbench_exact_confirm_unavailable";
        bench_guest.confirmed = true;
        card->ProcessEvent(confirm, nullptr);
        const auto after = bench_rows(items, save, *payment);
        return after && after->boards == 0 ? "stock-workbench-confirmed\t" + before->text() + "\t" + after->text()
            : "stock_workbench_guest_result_unverified";
    }
}
