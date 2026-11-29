// Included only in the private stock zone verification translation unit.
#include "stock_board_contract.hpp"
#include "stock_board_view.hpp"
#include "weather_reflection.hpp"

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
}

namespace
{
    namespace board_calls = silverfish::weather_reflection;
    constexpr auto stock_board_flag = "SILVERFISH_COOP_NATIVE_STOCK_BOARD_PROOF";
    constexpr std::string_view stock_board_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr std::string_view stock_board_actor =
        "BountyBoard_BP_C /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.BountyBoard_BP_C_2";
    constexpr std::string_view stock_board_preferred_quest = "Photo_BrnzQuarry";
    constexpr auto stock_board_menu = STR("/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C");
    constexpr auto stock_board_offer = STR("/Game/Classes/GUI/SubWidgets/Quest_Listed_Widget.Quest_Listed_Widget_C");
    constexpr auto stock_board_details = STR("/Game/Classes/GUI/SubWidgets/Quest_DetailsWindow_Widget.Quest_DetailsWindow_Widget_C");
    constexpr auto stock_board_turnin = STR("/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C");
    constexpr auto stock_board_quest_schema = STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct");
    constexpr auto stock_board_offer_click = STR("/Game/Classes/GUI/SubWidgets/Quest_Listed_Widget.Quest_Listed_Widget_C:"
        "BndEvt__Quest_Listed_Widget_Button_K2Node_ComponentBoundEvent_0_OnButtonPressedEvent__DelegateSignature");
    constexpr auto stock_board_accept_click = STR("/Game/Classes/GUI/SubWidgets/Quest_DetailsWindow_Widget.Quest_DetailsWindow_Widget_C:"
        "BndEvt__Quest_DetailsWindow_Widget_Button_Clear_Accept_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
    constexpr auto stock_board_turnin_click = STR("/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C:"
        "BndEvt__Quest_TurnIn_Widget_Button_K2Node_ComponentBoundEvent_2_OnButtonReleasedEvent__DelegateSignature");

    bool stock_board_fixture_enabled()
    {
        static const bool allowed = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_BOARD_PROOF");
        return allowed;
    }

    std::optional<std::array<std::string_view, 8>> stock_board_state(std::string_view frame, std::string_view expected)
    {
        if (!frame.ends_with('\n')) return {};
        frame.remove_suffix(1);
        std::array<std::string_view, 8> fields;
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const auto tab = frame.find('\t');
            if ((tab == frame.npos) != (index == fields.size() - 1)) return {};
            fields[index] = frame.substr(0, tab);
            if (tab != frame.npos) frame.remove_prefix(tab + 1);
        }
        if (fields[0] != "native-wire-board-stock" || fields[1] != stock_board_map || fields[3] != stock_board_actor ||
            fields[5] != expected || fields[6].empty() || fields[7].empty()) return {};
        return fields;
    }

    U::UObject* stock_board_widget(const Seat& seat, U::AActor* board)
    {
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        if (stack.size() < 1 || stack.size() > 16) return nullptr;
        auto* menu = stack.at(stack.size() - 1);
        if (!exact(menu, stock_board_menu) || menu->GetWorld() != seat.world.Get() ||
            object_field(menu, STR("BountyBoard_Ref")) != board || !bool_field(menu, STR("BountyBoard"), true) || !mounted(menu))
            return nullptr;
        board_calls::Call owner{menu, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return nullptr;
        owner.invoke(menu);
        return owner.output(0) == seat.pawn.Get() ? menu : nullptr;
    }

    U::UFunction* stock_board_button(U::UObject* widget, const U::TCHAR* path)
    {
        auto* callback = find<U::UFunction>(path);
        return live(widget) && callback && callback->GetOuterPrivate() == widget->GetClassPrivate() &&
            callback->GetNumParms() == 0 && callback->GetParmsSize() == 0 && !callback->GetReturnProperty() &&
            !callback->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? callback : nullptr;
    }

    std::string stock_board_click(const Seat& seat, U::AActor* board, bool redeem)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto current = silverfish::stock_board_view::rows(world);
        const auto shown = stock_board_state(current, "visible");
        auto* menu = stock_board_widget(seat, board);
        if (!shown || !menu || (*shown)[2] != RC::to_utf8_string(seat.pawn.Get()->GetFullName()))
            return "board_fixture_stock_menu_not_visible";

        auto* list = object_field(menu, redeem ? STR("VerticalBox_CompletedList") : STR("VerticalBox_ContractsList"));
        if (!exact(list, STR("/Script/UMG.VerticalBox"))) return "board_fixture_stock_offers_unavailable";
        board_calls::Call count{list, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        board_calls::Call child{list, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true)) return "board_fixture_stock_panel_schema";
        count.invoke(list);
        const auto size = length->GetPropertyValueInContainer(count.data.data());
        if (size <= 0 || size > 128) return "board_fixture_no_stock_offers";

        U::UObject* chosen{};
        std::string quest;
        U::FName key;
        for (int index = 0; index < size; ++index)
        {
            child.copy_at(0, index);
            child.invoke(list);
            auto* widget = child.output(8);
            auto* tag = field<U::FNameProperty>(widget, STR("Quest_IDTag"));
            if (!exact(widget, redeem ? stock_board_turnin : stock_board_offer) || !tag ||
                object_field(widget, STR("QuestLog_MenuRef")) != menu)
                return "board_fixture_stock_offer_identity";
            const auto name = tag->GetPropertyValueInContainer(widget);
            auto id = RC::to_utf8_string(name.ToString());
            if (name.IsNone() || id.empty()) return "board_fixture_stock_offer_tag";
            if (!chosen || id < quest || id == stock_board_preferred_quest)
            {
                chosen = widget;
                quest = std::move(id);
                key = name;
            }
            if (quest == stock_board_preferred_quest) break;
        }
        if (redeem)
        {
            auto* click = stock_board_button(chosen, stock_board_turnin_click);
            if (!click || quest != stock_board_preferred_quest) return "board_fixture_stock_turnin_unavailable";
            chosen->ProcessEvent(click, nullptr);
            const auto after = silverfish::stock_board_view::rows(world);
            const auto clicked = stock_board_state(after, "redeeming");
            if (!clicked || (*clicked)[4] != quest || (*clicked)[7] != (*shown)[7] || (*clicked)[6] == (*shown)[6])
                return "board_fixture_stock_turnin_unobserved";
            return std::format("stock-board-turnin-pressed\t{}\t{}\t{}", quest, (*shown)[7], (*clicked)[6]);
        }
        auto* select = stock_board_button(chosen, stock_board_offer_click);
        if (!select) return "board_fixture_stock_offer_button_unavailable";
        chosen->ProcessEvent(select, nullptr);

        auto* details = object_field(menu, STR("VerticalBox_Details"));
        if (!exact(details, STR("/Script/UMG.VerticalBox")) || stock_board_widget(seat, board) != menu)
            return "board_fixture_stock_details_unavailable";
        board_calls::Call first{details, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        if (!first.param<U::FIntProperty>(STR("Index"), 0, 4) || !first.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true))
            return "board_fixture_stock_details_schema";
        first.invoke(details);
        auto* selected = first.output(8);
        auto* tag = field<U::FNameProperty>(selected, STR("Quest_ID"));
        auto* click = stock_board_button(selected, stock_board_accept_click);
        if (!exact(selected, stock_board_details) || !tag || !click || object_field(selected, STR("QuestLog_MenuRef")) != menu ||
            tag->GetPropertyValueInContainer(selected) != key) return "board_fixture_stock_accept_button_unavailable";
        selected->ProcessEvent(click, nullptr);

        const auto after = silverfish::stock_board_view::rows(world);
        const auto clicked = stock_board_state(after, "starting");
        if (!clicked || (*clicked)[4] != quest || (*clicked)[7] != (*shown)[7] || (*clicked)[6] == (*shown)[6])
            return "board_fixture_stock_accept_unobserved";
        return std::format("stock-board-accept-pressed\t{}\t{}\t{}", quest, (*shown)[7], (*clicked)[6]);
    }

    std::string stock_board_mark_photo(const Seat& seat)
    {
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
        if (!exact(canonical, save_type) || object_field(seat.pawn.Get(), STR("Save")) != canonical)
            return "board_fixture_canonical_quest_save_unavailable";
        auto* quests = field<U::FMapProperty>(canonical, STR("ActiveQuests"));
        auto* tags = quests ? U::CastField<U::FNameProperty>(quests->GetKeyProp()) : nullptr;
        auto* rows = quests ? U::CastField<U::FStructProperty>(quests->GetValueProp()) : nullptr;
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        if (!tags || !rows || !schema || rows->GetStruct().Get() != schema || tags->GetSize() != sizeof(U::FName) ||
            tags->GetOffset_Internal() != 0 || !tags->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash))
            return "board_fixture_canonical_quest_schema_unavailable";
        const auto layout = U::FScriptMap::GetScriptLayout(tags->GetSize(), tags->GetMinAlignment(), rows->GetSize(), rows->GetMinAlignment());
        if (layout.ValueOffset != rows->GetOffset_Internal()) return "board_fixture_canonical_quest_layout_changed";
        auto* map = quests->ContainerPtrToValuePtr<U::FScriptMap>(canonical);
        if (map->Num() < 1 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 4096)
            return "board_fixture_canonical_quest_extent";
        const U::FName quest{STR("Photo_BrnzQuarry"), U::FNAME_Find};
        auto* row = quest.IsNone() ? nullptr : map->FindValue(&quest, layout,
            [&](const void* key) { return tags->GetValueTypeHash(key); },
            [&](const void* a, const void* b) { return tags->Identical(a, b); });
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        auto* tracked = field<U::FNameProperty>(schema, STR("TrackFlag_ForStep_111_31112EA54B887C1D869E1291BC819774"));
        auto* cash = field<U::FIntProperty>(schema, STR("Reward_Cash_24_CDC8F5D24E1EBE65914E3B88621E50D0"));
        auto* xp = field<U::FIntProperty>(schema, STR("Reward_PlayerXp_44_8ED601354EEC8BFBAC19B8BE0F25C797"));
        if (!row || !step || !final || !tracked || !cash || !xp || !tracked->GetPropertyValueInContainer(row).IsNone() ||
            step->GetPropertyValueInContainer(row) != 1 || final->GetPropertyValueInContainer(row) != 2 ||
            cash->GetPropertyValueInContainer(row) != 100 || xp->GetPropertyValueInContainer(row) != 1)
            return "board_fixture_exact_photo_objective_not_active";
        // Reuse the real photo objective's 1-to-2 progression without moving the private pair to Bronze Quarry.
        step->SetPropertyValueInContainer(row, 2);
        if (step->GetPropertyValueInContainer(row) != 2) return "board_fixture_photo_step_unverified";
        return "stock-board-photo-ready\tPhoto_BrnzQuarry\t1\t2";
    }

    std::string stock_board_approach(const Seat& seat, const ZoneFixtureRequest& request, U::AActor* board,
                                    const FixtureVector& point)
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        const auto roster = session::observe_host_roster(world, stock_board_map, seat.controller.Get(), local, 1);
        if (!roster.roster || roster.roster->guests.size() != 1) return "board_fixture_roster_unavailable";
        const auto& guest = roster.roster->guests.front();
        auto* pawn = guest.pawn;
        if (!pawn || guest.pawn_name != request.pawn || guest.state != session::RosterMemberState::ready ||
            !bool_field(pawn, STR("Dead"), false)) return "board_fixture_exact_guest_unavailable";

        auto* capsule = object_field(pawn, STR("CapsuleComponent"));
        auto* height = find<U::UFunction>(STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"));
        auto* result = height ? U::CastField<U::FFloatProperty>(height->GetReturnProperty()) : nullptr;
        CrateFixtureFloor floor;
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != pawn ||
            !result || result->GetOffset_Internal() != 0 || height->GetNumParms() != 1 || height->GetParmsSize() != sizeof(float) ||
            !height->HasAnyFunctionFlags(U::FUNC_Native) || !floor.qualified()) return "board_fixture_floor_schema_unavailable";
        float capsule_height{};
        capsule->ProcessEvent(height, &capsule_height);
        if (!std::isfinite(capsule_height) || capsule_height < 20 || capsule_height > 150)
            return "board_fixture_capsule_height_unavailable";

        constexpr std::array offsets{std::array{0., -125.}, std::array{-125., 0.}, std::array{0., 125.}, std::array{125., 0.}};
        for (const auto& offset : offsets)
        {
            const auto x = point[0] + offset[0], y = point[1] + offset[1];
            const auto ground = floor.ground(pawn, local, board, x, y, point[2] + 250, point[2] - 380);
            if (!ground) continue;
            const auto z = *ground + capsule_height + 2;
            if (std::hypot(125., z - point[2]) > 205. || !pawn->K2_TeleportTo(U::FVector{x, y, z}, pawn->K2_GetActorRotation()))
                continue;
            auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
            if (update && update->GetNumParms() == 0 && update->GetParmsSize() == 0 && update->HasAnyFunctionFlags(U::FUNC_Native))
                pawn->ProcessEvent(update, nullptr);
            const auto actual = pawn->K2_GetActorLocation();
            return std::format("stock-board-approach\t{:.4f}\t{:.4f}\t{:.4f}", actual.X(), actual.Y(), actual.Z());
        }
        return "board_fixture_exact_floor_unavailable";
#else
        return "board_fixture_floor_probe_not_compiled";
#endif
    }

    std::string stock_board_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        if (!stock_board_fixture_enabled() || session::world_package(world) != stock_board_map ||
            !bool_field(pawn, STR("Dead"), false)) return "board_fixture_wrong_stock_world";
        auto* board = silverfish::stock_board_contract::resolve_board(world, stock_board_actor);
        if (!board) return "board_fixture_exact_board_unavailable";
        if ((request.action == 50 || request.action == 53) && role == Role::client)
            return stock_board_click(seat, board, request.action == 53);
        if (request.action == 52 && role == Role::host) return stock_board_mark_photo(seat);

        auto* box = object_field(board, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != board) return "board_fixture_exact_box_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "board_fixture_stock_box_location_unavailable";
        if (request.action == 51 && role == Role::host) return stock_board_approach(seat, request, board, *point);
        if (request.action != 49 || role != Role::client) return "board_fixture_wrong_role";
        const auto pressed = silverfish::stock_door_fixture::press(pawn, box, *point, stock_board_flag);
        return pressed == "stock_interact_pressed" ? "stock-board-interact\t" + std::string(stock_board_actor) : std::string(pressed);
    }
}
