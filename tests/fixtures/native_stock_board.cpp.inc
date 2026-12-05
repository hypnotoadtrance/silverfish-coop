// Included only in the private stock zone verification translation unit.
#include "stock_board_contract.hpp"
#include "stock_board_view.hpp"
#include "stock_door.hpp"
#include "stock_wallet.hpp"
#include "weather_reflection.hpp"
#include <Unreal/FText.hpp>
#include <Unreal/SoftObjectPtr.hpp>
#include <Unreal/Property/FTextProperty.hpp>

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
    std::string_view press_host(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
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
    constexpr auto stock_simmi_path = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.NPC_Simmi_C_1");
    constexpr auto stock_simmi_class = STR("/Game/Classes/NPCs/NPC_Characters/NPC_Simmi.NPC_Simmi_C");
    constexpr std::string_view stock_simmi_board =
        "BountyBoard_BP_C /Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.BountyBoard_BP_C_0";
    constexpr std::string_view stock_simmi_quest = "Clt_Brandy";
    constexpr auto stock_dialogue_menu = STR("/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C");
    constexpr auto stock_dialogue_response = STR("/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C");
    constexpr auto stock_dialogue_click = STR("/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C:"
        "BndEvt__PlayerResponce_Widget_Button_0_K2Node_ComponentBoundEvent_1_OnButtonClickedEvent__DelegateSignature");

    bool stock_board_fixture_enabled()
    {
        static const bool allowed = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_BOARD_PROOF");
        return allowed;
    }

    std::optional<std::array<std::string_view, 8>> stock_board_state(std::string_view frame, std::string_view expected,
        std::string_view area = stock_board_map, std::string_view board = stock_board_actor)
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
        if (fields[0] != "native-wire-board-stock" || fields[1] != area || fields[3] != board ||
            fields[5] != expected || fields[6].empty() || fields[7].empty()) return {};
        return fields;
    }

    bool stock_board_widget_owner(const Seat& seat, U::UObject* widget)
    {
        if (!live(widget) || widget->GetWorld() != seat.world.Get() || !mounted(widget)) return false;
        board_calls::Call owner{widget, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        owner.invoke(widget);
        return owner.output(0) == seat.pawn.Get();
    }

    U::UObject* stock_board_widget(const Seat& seat, U::AActor* board)
    {
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        if (stack.size() < 1 || stack.size() > 16) return nullptr;
        auto* menu = stack.at(stack.size() - 1);
        return exact(menu, stock_board_menu) && object_field(menu, STR("BountyBoard_Ref")) == board &&
            bool_field(menu, STR("BountyBoard"), true) && stock_board_widget_owner(seat, menu) ? menu : nullptr;
    }

    U::UFunction* stock_board_button(U::UObject* widget, const U::TCHAR* path)
    {
        auto* callback = find<U::UFunction>(path);
        return live(widget) && callback && callback->GetOuterPrivate() == widget->GetClassPrivate() &&
            callback->GetNumParms() == 0 && callback->GetParmsSize() == 0 && !callback->GetReturnProperty() &&
            !callback->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? callback : nullptr;
    }

    std::string stock_board_click(const Seat& seat, U::AActor* board, bool redeem,
        std::string_view preferred = stock_board_preferred_quest, bool require_preferred = false,
        bool (*check_offer)(U::UObject*) = nullptr)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        if (!live(board)) return "board_fixture_exact_board_unavailable";
        const auto area = session::world_package(world);
        const auto identity = RC::to_utf8_string(board->GetFullName());
        const auto current = silverfish::stock_board_view::rows(world);
        const auto shown = stock_board_state(current, "visible", area, identity);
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
            if (!chosen || id < quest || id == preferred)
            {
                chosen = widget;
                quest = std::move(id);
                key = name;
            }
            if (quest == preferred) break;
        }
        if (require_preferred && quest != preferred) return "board_fixture_exact_preferred_quest_unavailable";
        if (check_offer && !check_offer(chosen)) return "board_fixture_stock_offer_content_unverified";
        if (redeem)
        {
            auto* click = stock_board_button(chosen, stock_board_turnin_click);
            if (!click || quest != preferred) return "board_fixture_stock_turnin_unavailable";
            chosen->ProcessEvent(click, nullptr);
            const auto after = silverfish::stock_board_view::rows(world);
            const auto clicked = stock_board_state(after, "redeeming", area, identity);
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
        const auto clicked = stock_board_state(after, "starting", area, identity);
        if (!clicked || (*clicked)[4] != quest || (*clicked)[7] != (*shown)[7] || (*clicked)[6] == (*shown)[6])
            return "board_fixture_stock_accept_unobserved";
        return std::format("stock-board-accept-pressed\t{}\t{}\t{}", quest, (*shown)[7], (*clicked)[6]);
    }

    std::optional<void*> stock_board_active_quest(U::UObject* save, U::UScriptStruct* schema, const U::TCHAR* id)
    {
        auto* quests = field<U::FMapProperty>(save, STR("ActiveQuests"));
        auto* tags = quests ? U::CastField<U::FNameProperty>(quests->GetKeyProp()) : nullptr;
        auto* rows = quests ? U::CastField<U::FStructProperty>(quests->GetValueProp()) : nullptr;
        if (!tags || !rows || !schema || rows->GetStruct().Get() != schema || tags->GetSize() != sizeof(U::FName) ||
            tags->GetOffset_Internal() != 0 || !tags->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return {};
        const auto layout = U::FScriptMap::GetScriptLayout(tags->GetSize(), tags->GetMinAlignment(), rows->GetSize(), rows->GetMinAlignment());
        if (layout.ValueOffset != rows->GetOffset_Internal()) return {};
        auto* map = quests->ContainerPtrToValuePtr<U::FScriptMap>(save);
        const U::FName quest{id, U::FNAME_Find};
        if (quest.IsNone() || map->Num() < 0 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 4096) return {};
        return map->FindValue(&quest, layout,
            [&](const void* key) { return tags->GetValueTypeHash(key); },
            [&](const void* a, const void* b) { return tags->Identical(a, b); });
    }

    std::string stock_board_mark_photo(const Seat& seat)
    {
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
        if (!exact(canonical, save_type) || object_field(seat.pawn.Get(), STR("Save")) != canonical)
            return "board_fixture_canonical_quest_save_unavailable";
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        const auto found = stock_board_active_quest(canonical, schema, STR("Photo_BrnzQuarry"));
        if (!found) return "board_fixture_canonical_quest_schema_unavailable";
        auto* row = *found;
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

    std::string stock_board_approach(const Seat& seat, const ZoneFixtureRequest& request, U::AActor* target,
        const FixtureVector& point, std::string_view tag = "stock-board-approach", std::size_t* next = nullptr)
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* local = static_cast<U::AActor*>(seat.pawn.Get());
        auto* pawn = local;
        if (request.pawn != "local" || !next)
        {
            const auto roster = session::observe_host_roster(world, stock_board_map, seat.controller.Get(), local, 1);
            if (!roster.roster || roster.roster->guests.size() != 1) return "board_fixture_roster_unavailable";
            const auto& guest = roster.roster->guests.front();
            pawn = guest.pawn;
            if (!pawn || guest.pawn_name != request.pawn || guest.state != session::RosterMemberState::ready ||
                !bool_field(pawn, STR("Dead"), false)) return "board_fixture_exact_guest_unavailable";
        }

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
        const auto start = next ? *next : 0;
        for (std::size_t index = 0; index < offsets.size(); ++index)
        {
            const auto candidate = (start + index) % offsets.size();
            const auto& offset = offsets[candidate];
            const auto x = point[0] + offset[0], y = point[1] + offset[1];
            const auto ground = floor.ground(pawn, local, target, x, y, point[2] + 250, point[2] - 380);
            if (!ground) continue;
            const auto z = *ground + capsule_height + 2;
            if (std::hypot(125., z - point[2]) > 205. || !pawn->K2_TeleportTo(U::FVector{x, y, z}, pawn->K2_GetActorRotation()))
                continue;
            auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
            if (update && update->GetNumParms() == 0 && update->GetParmsSize() == 0 && update->HasAnyFunctionFlags(U::FUNC_Native))
                pawn->ProcessEvent(update, nullptr);
            if (next) *next = (candidate + 1) % offsets.size();
            const auto actual = pawn->K2_GetActorLocation();
            return std::format("{}\t{:.4f}\t{:.4f}\t{:.4f}", tag, actual.X(), actual.Y(), actual.Z());
        }
        return "board_fixture_exact_floor_unavailable";
#else
        return "board_fixture_floor_probe_not_compiled";
#endif
    }

    struct SimmiConversation
    {
        U::FWeakObjectPtr world, pawn, dialogue;
        bool introduced{}, chose_jobs{};
    };
    SimmiConversation simmi_conversation;

    std::string stock_simmi_stage(const Seat& seat, const ZoneFixtureRequest& request, U::AActor* simmi,
        const FixtureVector& point)
    {
        auto* instance = seat.instance.Get();
        auto* save = object_field(instance, STR("SaveSlot_Ref"));
        constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
        auto* schema = find<U::UScriptStruct>(stock_board_quest_schema);
        if (!exact(save, save_type) || object_field(seat.pawn.Get(), STR("Save")) != save ||
            ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
            return "simmi_fixture_host_save_or_menu_unavailable";
        const auto active = stock_board_active_quest(save, schema, STR("Clt_Brandy"));
        if (!active || *active) return "simmi_fixture_fine_vintage_already_active_or_schema_unavailable";
        silverfish::stock_wallet::Wallet reader;
        if (!reader.bind(instance)) return "simmi_fixture_xp_read_unavailable";
        constexpr auto xp_key = STR("Player_Xp");
        const int before = reader.flag_value(instance, xp_key).first;
        if (before < 0) return "simmi_fixture_xp_unqualified";
        if (before < 3)
        {
            auto* give = find<U::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:GivePlayer_XP"));
            auto* amount = field<U::FIntProperty>(give, STR("Ammount"));
            if (!amount || amount->GetOffset_Internal() != 0 || !amount->HasAnyPropertyFlags(U::CPF_Parm) ||
                amount->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) ||
                give->GetOuterPrivate() != instance->GetClassPrivate() || give->GetNumParms() != 1 ||
                give->GetParmsSize() != sizeof(std::int32_t) || give->GetReturnProperty() ||
                give->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return "simmi_fixture_stock_xp_grant_unavailable";
            std::int32_t needed = 3 - before;
            instance->ProcessEvent(give, &needed);
        }
        const int after = reader.flag_value(instance, xp_key).first;
        if (after != std::max(3, before) || object_field(instance, STR("SaveSlot_Ref")) != save)
            return "simmi_fixture_stock_xp_grant_unverified";
        static U::FWeakObjectPtr position_world;
        static std::size_t next{};
        if (position_world.Get() != seat.world.Get())
        {
            position_world = seat.world.Get();
            next = 0;
        }
        auto position = stock_board_approach(seat, request, simmi, point, "stock-simmi-approach", &next);
        if (!position.starts_with("stock-simmi-approach\t")) return position;
        return std::format("{}\t{}\t{}", position, before, after);
    }

    template <typename Key, typename Schema, typename Value>
    bool stock_fixture_effect(Schema* schema, void* object, const U::TCHAR* field_name, Value key_value, int points)
    {
        auto* property = field<U::FMapProperty>(schema, field_name);
        auto* key = property ? U::CastField<Key>(property->GetKeyProp()) : nullptr;
        auto* value = property ? U::CastField<U::FIntProperty>(property->GetValueProp()) : nullptr;
        if (!key || !value || key->GetSize() != sizeof(Value) || value->GetSize() != sizeof(int) ||
            key->GetOffset_Internal() != 0 || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return false;
        auto* rows = property->template ContainerPtrToValuePtr<U::FScriptMap>(object);
        auto* entry = rows->FindOrAdd(&key_value, layout,
            [key](const void* item) { return key->GetValueTypeHash(item); },
            [key](const void* left, const void* right) { return key->Identical(left, right); },
            [&](void* name, void* points_value) {
                key->InitializeValue(name);
                key->SetPropertyValue(name, key_value);
                value->InitializeValue(points_value);
            });
        if (!entry) return false;
        value->SetPropertyValue(entry, points);
        return true;
    }

    constexpr auto narrative_test_heading = STR("Co-op Field Record");

    bool stock_simmi_narrative(U::UScriptStruct* schema, void* response)
    {
        auto* property = field<U::FArrayProperty>(schema, STR("Add_JournalEntries_17_E77934214DFD7B85991F729C59678191"));
        auto* item = property ? U::CastField<U::FStructProperty>(property->GetInner()) : nullptr;
        auto* type = item ? item->GetStruct().Get() : nullptr;
        auto* header = field<U::FTextProperty>(type, STR("Header_2_F519DEE247621F4BFF89E2BF92B4DE49"));
        auto* body = field<U::FArrayProperty>(type, STR("Body_6_0085FFB14DEABEFA900A46A1A53AC532"));
        auto* text = body ? U::CastField<U::FTextProperty>(body->GetInner()) : nullptr;
        if (!text || !header || type != find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/JournalEntry_Struct.JournalEntry_Struct")) ||
            text->GetSize() != U::FText::StaticSize() || header->GetSize() != U::FText::StaticSize()) return false;
        U::FScriptArrayHelper notes(property, property->ContainerPtrToValuePtr<void>(response));
        const auto set = [](U::FProperty* member, void* slot, const U::TCHAR* content) {
            const U::FText value{content};
            alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
            value.CopyBorrowedTo(buffer.data());
            member->CopyCompleteValue(slot, buffer.data());
        };
        const std::wstring extended = std::wstring{STR("Second entry ")} + std::wstring(1700, L'x');
        for (const auto* content : {STR("First entry @ the relay, recorded."), extended.c_str()})
        {
            auto* row = notes.GetRawPtr(notes.AddValues(1));
            U::FScriptArrayHelper paragraphs(body, body->ContainerPtrToValuePtr<void>(row));
            set(header, header->ContainerPtrToValuePtr<void>(row), narrative_test_heading);
            set(text, paragraphs.GetRawPtr(paragraphs.AddValues(1)), narrative_test_heading);
            set(text, paragraphs.GetRawPtr(paragraphs.AddValues(1)), content);
        }
        return true;
    }

    struct SimmiClueFixture
    {
        U::FWeakObjectPtr receiver, clue;
        ~SimmiClueFixture()
        {
            for (auto* value : {receiver.Get(), clue.Get()})
                if (live(value)) static_cast<U::AActor*>(value)->K2_DestroyActor();
        }
    };

    U::UClass* load_simmi_script_class(const U::TCHAR* path)
    {
        if (auto* loaded = find<U::UClass>(path)) return loaded;
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        board_calls::Call make{library, STR("/Script/Engine.KismetSystemLibrary:MakeSoftClassPath"), 2, 48, true};
        board_calls::Call convert{library, STR("/Script/Engine.KismetSystemLibrary:Conv_SoftClassPathToSoftClassRef"), 2, 72, true};
        board_calls::Call load{library, STR("/Script/Engine.KismetSystemLibrary:LoadClassAsset_Blocking"), 2, 48, true};
        auto* text = make.param<U::FStrProperty>(STR("PathString"), 0, 16);
        auto* made = make.param<U::FStructProperty>(STR("ReturnValue"), 16, 32, true);
        auto* input = convert.param<U::FStructProperty>(STR("SoftClassPath"), 0, 32);
        auto* converted = convert.param<U::FSoftClassProperty>(STR("ReturnValue"), 32, 40, true);
        auto* reference = load.param<U::FSoftClassProperty>(STR("AssetClass"), 0, 40);
        auto* result = load.param<U::FClassProperty>(STR("ReturnValue"), 40, sizeof(void*), true);
        if (!text || !made || !input || !converted || !reference || !result ||
            made->GetStruct().Get() != input->GetStruct().Get()) return nullptr;

        struct Argument
        {
            U::FProperty* property;
            void* value;
            Argument(U::FProperty* field, board_calls::Call& call)
                : property(field), value(field->ContainerPtrToValuePtr<void>(call.data.data()))
            {
                property->InitializeValue(value);
            }
            ~Argument() { property->DestroyValue(value); }
        };
        const Argument path_text{text, make}, soft_path{made, make};
        const Argument conversion_path{input, convert}, soft_reference{converted, convert};
        const Argument load_reference{reference, load};
        text->SetPropertyValue(path_text.value, U::FString{path});
        make.invoke(library);
        input->CopyCompleteValue(conversion_path.value, soft_path.value);
        convert.invoke(library);
        reference->CopyCompleteValue(load_reference.value, soft_reference.value);
        load.invoke(library);
        auto* type = U::Cast<U::UClass>(load.output(40));
        return type && type->GetPathName() == path ? type : nullptr;
    }

    std::string_view stock_simmi_clue(const Seat& seat, U::UScriptStruct* schema, void* response, SimmiClueFixture& spawned)
    {
        constexpr auto ping = STR("CoopFixtureClue");
        constexpr auto receiver_path = STR("/Game/Classes/ScriptingActors/GlobalPing_ScriptingReciver_BP.GlobalPing_ScriptingReciver_BP_C");
        constexpr auto clue_path = STR("/Game/Classes/ScriptingActors/Clue_Updater_BP.Clue_Updater_BP_C");
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* receiver_type = load_simmi_script_class(receiver_path);
        auto* clue_type = load_simmi_script_class(clue_path);
        auto* pings = field<U::FArrayProperty>(schema, STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"));
        auto* entry = pings ? U::CastField<U::FStrProperty>(pings->GetInner()) : nullptr;
        if (!entry || entry->GetSize() != 16 || !live(pawn)) return "simmi_fixture_clue_context_unavailable";
        if (!receiver_type) return "simmi_fixture_ping_receiver_class_unavailable";
        if (!clue_type) return "simmi_fixture_clue_class_unavailable";
        std::string_view diagnostic;
        const auto location = pawn->K2_GetActorLocation();
        auto* clue = stock_weather_spawn(world, pawn, clue_type, location, 1, [](U::AActor* actor) {
            auto* topic = field<U::FNameProperty>(actor, STR("Clue_Topic_Flag"));
            auto* header = field<U::FTextProperty>(actor, STR("JournalEntry_Header"));
            if (!topic || !header || header->GetSize() != U::FText::StaticSize()) return false;
            topic->SetPropertyValueInContainer(actor, U::FName{STR("DialogueFixture_Clue"), U::FNAME_Add});
            const U::FText empty{STR("")};
            alignas(8) std::array<std::byte, U::FText::MaxStorageSize> buffer{};
            empty.CopyBorrowedTo(buffer.data());
            header->CopyCompleteValue(header->ContainerPtrToValuePtr<void>(actor), buffer.data());
            return true;
        }, nullptr, &diagnostic);
        if (!clue) return diagnostic;
        spawned.clue = clue;
        auto* receiver = stock_weather_spawn(world, pawn, receiver_type, location, 1, [&](U::AActor* actor) {
            auto* label = field<U::FStrProperty>(actor, STR("Ping_ID"));
            auto* linked = field<U::FArrayProperty>(actor, STR("ActorsToPower"));
            auto* object_type = linked ? U::CastField<U::FObjectProperty>(linked->GetInner()) : nullptr;
            if (!label || !object_type || !object_type->GetPropertyClass().Get() ||
                !clue->IsA(object_type->GetPropertyClass().Get())) return false;
            label->SetPropertyValueInContainer(actor, U::FString{ping});
            U::FScriptArrayHelper targets(linked, linked->ContainerPtrToValuePtr<void>(actor));
            targets.EmptyValues();
            object_type->SetObjectPropertyValue(targets.GetRawPtr(targets.AddValues(1)), clue);
            return true;
        }, nullptr, &diagnostic);
        if (!receiver) return diagnostic;
        spawned.receiver = receiver;
        U::FScriptArrayHelper events(pings, pings->ContainerPtrToValuePtr<void>(response));
        entry->SetPropertyValue(events.GetRawPtr(events.AddValues(1)), U::FString{ping});
        return {};
    }

    std::string stock_mission_document(const Seat& seat, std::string_view action)
    {
        constexpr auto path = STR("/Game/Classes/Items/Key_Items/MissionDoc_Data_01.MissionDoc_Data_01_C");
        constexpr auto use = STR("/Game/Classes/Items/Key_Items/MissionDoc_Master.MissionDoc_Master_C:Use_Item_Primary");
        const bool mounted = action != "mission-document";
        const std::string_view id = action == "mission-document-stock-id" ? "Photo_DB_Turrets" :
            mounted ? "SFCoop_MountedMissionDocument" : "QPO_Data_01";
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* type = load_simmi_script_class(path);
        auto* save = object_field(pawn, STR("Save"));
        if (!type || !live(pawn) || !live(save)) return "mission_document_fixture_unavailable";
        const int before = silverfish::native_stock_quest_journal::active_step(save, id).value_or(0);
        auto* document = stock_weather_spawn(world, pawn, type, pawn->K2_GetActorLocation(), 1, [](U::AActor*) { return true; });
        if (!document) return "mission_document_fixture_spawn_unavailable";
        const auto destroy = [](U::AActor* actor) { if (live(actor)) actor->K2_DestroyActor(); };
        const std::unique_ptr<U::AActor, decltype(destroy)> cleanup(document, destroy);
        auto* property = field<U::FStructProperty>(document, STR("QuestID"));
        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table_field = field<U::FObjectProperty>(handle, STR("DataTable"));
        auto* row = field<U::FNameProperty>(handle, STR("RowName"));
        const U::FName key{RC::to_wstring(id).c_str(), U::FNAME_Find};
        auto* read = find<U::UFunction>(use);
        auto* held = field<U::FBoolProperty>(read, STR("Held"));
        auto* variance = field<U::FDoubleProperty>(read, STR("VarianceScaler"));
        if (!property || !handle || property->GetStruct().Get() != handle || !table_field || !row || key.IsNone() ||
            !read || read->GetNumParms() != 2 || read->GetParmsSize() != 16 || read->GetReturnProperty() ||
            read->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !held || held->GetOffset_Internal() != 0 || !held->HasAnyPropertyFlags(U::CPF_Parm) ||
            !variance || variance->GetOffset_Internal() != 8 || !variance->HasAnyPropertyFlags(U::CPF_Parm))
            return "mission_document_fixture_schema_unavailable";
        auto* value = property->ContainerPtrToValuePtr<void>(document);
        auto* table = mounted ? find<U::UObject>(action == "mission-document-stock-id"
            ? STR("/Game/Classes/Libraries/DataTables/Quests_DT.SFCoopShadowMissionFixture")
            : STR("/Game/Classes/Libraries/DataTables/Quests_DT.SFCoop-MountedQuestFixture"))
            : table_field->GetObjectPropertyValue(table_field->ContainerPtrToValuePtr<void>(value));
        if (!exact(table, STR("/Script/Engine.DataTable")) ||
            !silverfish::native_stock_quest_journal::loaded_template(find<U::UScriptStruct>(stock_board_quest_schema), id,
                RC::to_utf8_string(table->GetPathName())) || (!mounted && row->GetPropertyValueInContainer(value) != key))
            return "mission_document_fixture_template_unavailable";
        if (mounted)
        {
            table_field->SetObjectPropertyValue(table_field->ContainerPtrToValuePtr<void>(value), table);
            row->SetPropertyValueInContainer(value, key);
        }
        alignas(8) std::array<std::byte, 16> args{};
        variance->SetPropertyValueInContainer(args.data(), 1.0);
        held->SetPropertyValueInContainer(args.data(), true);
        document->ProcessEvent(read, args.data());
        if (live(document))
        {
            held->SetPropertyValueInContainer(args.data(), false);
            document->ProcessEvent(read, args.data());
        }
        const int after = silverfish::native_stock_quest_journal::active_step(save, id).value_or(0);
        return std::format("stock-mission-document\t{}\t{}\t{}", id, before, after);
    }

    std::string stock_simmi_quest_response(const Seat& seat, U::UObject* response, U::UObject* menu, bool redeem)
    {
        auto* entry = field<U::FStructProperty>(response, STR("Entry"));
        auto* schema = entry ? entry->GetStruct().Get() : nullptr;
        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table = find<U::UObject>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.SFCoop-MountedQuestFixture"));
        auto* activate = field<U::FArrayProperty>(schema, redeem
            ? STR("Check_TurnIn_Quests_20_4B851D164A4A4164B7B74D80DE4EED23")
            : STR("Activate_Quests_22_323EA585468EFFDA9A12A188EBDF5022"));
        auto* item = activate ? U::CastField<U::FStructProperty>(activate->GetInner()) : nullptr;
        auto* terminate = field<U::FBoolProperty>(schema, STR("Terminate_Convo_5_BAA128604982D7FC877B498C6500026C"));
        auto* source = field<U::FObjectProperty>(handle, STR("DataTable"));
        auto* row = field<U::FNameProperty>(handle, STR("RowName"));
        auto* click = stock_board_button(response, stock_dialogue_click);
        if (!exact(response, stock_dialogue_response) || object_field(response, STR("ParentWidget_Ref")) != menu ||
            !click || !schema || !handle || !exact(table, STR("/Script/Engine.DataTable")) ||
            !item || item->GetStruct().Get() != handle || !terminate || !source || !row)
            return "simmi_fixture_stock_activation_unavailable";
        const auto destroy = [entry](void* data) { entry->DestroyAndFreeValue(data); };
        const std::unique_ptr<void, decltype(destroy)> original(entry->AllocateAndInitializeValue(), destroy);
        const std::unique_ptr<void, decltype(destroy)> prepared(entry->AllocateAndInitializeValue(), destroy);
        if (!original || !prepared) return "simmi_fixture_stock_activation_staging";
        auto* destination = entry->ContainerPtrToValuePtr<void>(response);
        entry->CopyCompleteValue(original.get(), destination);
        terminate->SetPropertyValueInContainer(prepared.get(), true);
        U::FScriptArrayHelper list(activate, activate->ContainerPtrToValuePtr<void>(prepared.get()));
        constexpr std::array names{STR("SFCoop_MountedQuestFixture"), STR("SFCoop_MountedQuestFollowup"),
            STR("SFCoop_MountedQuestCompanion")};
        constexpr std::array activation_names{names[0], names[1], STR("Sab_Fuel_01")};
        for (const auto* name : redeem ? names : activation_names)
        {
            const U::FName key{name, U::FNAME_Find};
            if (key.IsNone()) return "simmi_fixture_stock_activation_template_unavailable";
            auto* value = list.GetRawPtr(list.AddValues(1));
            source->SetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(value), table);
            row->SetPropertyValueInContainer(value, key);
        }
        SimmiClueFixture clue;
        if (redeem)
        {
            if (const auto failure = stock_simmi_clue(seat, schema, prepared.get(), clue); !failure.empty())
                return std::string{failure};
            if (!stock_simmi_narrative(schema, prepared.get()) ||
                !stock_fixture_effect<U::FNameProperty>(schema, prepared.get(),
                    STR("Add_SaveFlags_13_0FEB9B204B1F6F013B6309BF12311EF7"),
                    U::FName{STR("DialogueFixture_Heard"), U::FNAME_Add}, 7) ||
                !stock_fixture_effect<U::FByteProperty>(schema, prepared.get(),
                    STR("Rep_Effect_33_CA3AB131482DEE2637F973B7480AA04F"), std::uint8_t{2}, 9))
                return "simmi_fixture_stock_effects_unavailable";
            auto* starts = field<U::FArrayProperty>(schema, STR("Activate_Quests_22_323EA585468EFFDA9A12A188EBDF5022"));
            auto* started = starts ? U::CastField<U::FStructProperty>(starts->GetInner()) : nullptr;
            auto* stock = find<U::UObject>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT"));
            if (!started || started->GetStruct().Get() != handle || !exact(stock, STR("/Script/Engine.DataTable")))
                return "simmi_fixture_stock_activation_schema_unavailable";
            U::FScriptArrayHelper activations(starts, starts->ContainerPtrToValuePtr<void>(prepared.get()));
            for (const auto& [origin, name] : std::array{std::pair{table, STR("SFCoop_MountedQuestDialogueStart")},
                    std::pair{stock, STR("Photo_BrnzQuarry")}})
            {
                const U::FName key{name, U::FNAME_Find};
                if (key.IsNone()) return "simmi_fixture_stock_activation_template_unavailable";
                auto* value = activations.GetRawPtr(activations.AddValues(1));
                source->SetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(value), origin);
                row->SetPropertyValueInContainer(value, key);
            }
        }
        const U::FWeakObjectPtr live_response{response};
        entry->CopyCompleteValue(destination, prepared.get());
        namespace broker = silverfish::native_broker_input;
        namespace journal = silverfish::native_stock_quest_journal;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        const auto observed = broker::selected_quest_response(world, pawn, menu, response, false);
        response->ProcessEvent(click, nullptr);
        if (auto* current = live_response.Get(); live(current) && field<U::FStructProperty>(current, STR("Entry")) == entry)
            entry->CopyCompleteValue(entry->ContainerPtrToValuePtr<void>(current), original.get());
        auto* save = object_field(seat.pawn.Get(), STR("Save"));
        if (redeem)
        {
            auto result = std::format("stock-simmi-turnins-pressed\t{}\t{}\t{}\t{}\t{}\t{}\t{}", observed.turnins.size(),
                journal::active_step(save, "SFCoop_MountedQuestFixture").value_or(0),
                journal::active_step(save, "SFCoop_MountedQuestCompanion").value_or(0),
                journal::active_step(save, "SFCoop_MountedQuestDialogueStart").value_or(0),
                journal::active_step(save, "Photo_BrnzQuarry").value_or(0),
                journal::save_flag(save, "DialogueFixture_Heard").value_or(0),
                journal::save_flag(save, "DialogueFixture_Clue").value_or(0));
            for (const auto& target : observed.turnins) result.append("\t").append(target);
            return result;
        }
        return std::format("stock-simmi-activation-pressed\t{}\t{}\t{}\t{}", observed.activations.size(),
            journal::active_step(save, "SFCoop_MountedQuestFixture").value_or(0),
            journal::active_step(save, "SFCoop_MountedQuestFollowup").value_or(0),
            journal::active_step(save, "Sab_Fuel_01").value_or(0));
    }

    std::string stock_simmi_advance(const Seat& seat, U::UObject* simmi, U::AActor* board, std::string_view fixture_action)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto& conversation = simmi_conversation;
        if (conversation.world.Get() != world || conversation.pawn.Get() != seat.pawn.Get())
            return "simmi_fixture_no_stock_interact";
        if (conversation.chose_jobs && stock_board_widget(seat, board))
        {
            const auto rows = silverfish::stock_board_view::rows(world);
            const auto shown = stock_board_state(rows, "visible", stock_board_map, stock_simmi_board);
            return shown ? std::format("stock-simmi-board\t{}\t{}", (*shown)[7], stock_simmi_board)
                         : "stock-simmi-waiting-dialogue";
        }
        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        if (stack.size() < 1 || stack.size() > 16 || conversation.chose_jobs) return "stock-simmi-waiting-dialogue";
        auto* menu = stack.at(stack.size() - 1);
        if (!exact(menu, stock_dialogue_menu) || object_field(menu, STR("Speaking_NPC")) != simmi ||
            !stock_board_widget_owner(seat, menu)) return "stock-simmi-waiting-dialogue";
        conversation.dialogue = menu;
        auto* responses = object_field(menu, STR("VerticalBox_PlayerResponces"));
        if (!exact(responses, STR("/Script/UMG.VerticalBox"))) return "simmi_fixture_stock_responses_unavailable";
        board_calls::Call count{responses, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        board_calls::Call child{responses, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true))
            return "simmi_fixture_stock_response_panel_schema";
        count.invoke(responses);
        const int size = length->GetPropertyValueInContainer(count.data.data());
        if (size <= 0 || size > 8) return "stock-simmi-waiting-dialogue";
        if (fixture_action == "activate-quests" || fixture_action == "turn-in-quest")
        {
            child.copy_at(0, 0);
            child.invoke(responses);
            return stock_simmi_quest_response(seat, child.output(8), menu, fixture_action == "turn-in-quest");
        }

        auto* schema = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/DialogueResponce_Struct.DialogueResponce_Struct"));
        auto* handle = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* pings = field<U::FArrayProperty>(schema, STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"));
        auto* signal = pings ? U::CastField<U::FStrProperty>(pings->GetInner()) : nullptr;
        auto* next = field<U::FStructProperty>(schema, STR("NextConvo_8_59FA977C44DA6739371CD9992F385F4F"));
        auto* row = field<U::FNameProperty>(handle, STR("RowName"));
        if (!schema || !handle || !signal || !next || next->GetStruct().Get() != handle || !row)
            return "simmi_fixture_stock_response_schema";
        U::UObject *introduction{}, *jobs{};
        for (int index = 0; index < size; ++index)
        {
            child.copy_at(0, index);
            child.invoke(responses);
            auto* response = child.output(8);
            if (!exact(response, stock_dialogue_response) || object_field(response, STR("ParentWidget_Ref")) != menu) continue;
            auto* entry = field<U::FStructProperty>(response, STR("Entry"));
            if (!entry || entry->GetStruct().Get() != schema) return "simmi_fixture_stock_response_entry_schema";
            const auto* data = entry->ContainerPtrToValuePtr<void>(response);
            U::FScriptArrayHelper signals(pings, pings->ContainerPtrToValuePtr<void>(data));
            if (signals.Num() == 1)
            {
                const auto& value = signal->GetPropertyValue(signals.GetRawPtr(0));
                constexpr std::wstring_view want = STR("Simmi_Contracts");
                if (value.Len() == static_cast<int>(want.size()) && std::wstring_view{*value, want.size()} == want)
                {
                    if (jobs) return "simmi_fixture_ambiguous_jobs_response";
                    jobs = response;
                }
            }
            else if (!signals.Num() && !conversation.introduced &&
                     row->GetPropertyValueInContainer(next->ContainerPtrToValuePtr<void>(data)).ToString() == STR("Simmi_Root"))
            {
                if (introduction) return "simmi_fixture_ambiguous_introduction";
                introduction = response;
            }
        }
        auto* selected = jobs ? jobs : introduction;
        if (!selected) return "stock-simmi-waiting-dialogue";
        auto* click = stock_board_button(selected, stock_dialogue_click);
        if (!click) return "simmi_fixture_stock_response_callback_unavailable";
        if (jobs) conversation.chose_jobs = true;
        else conversation.introduced = true;
        selected->ProcessEvent(click, nullptr);
        return jobs ? "stock-simmi-jobs-pressed" : "stock-simmi-introduction-pressed";
    }

    std::string stock_simmi_close(const Seat& seat, U::UObject* simmi, U::AActor* board)
    {
        auto* controller = seat.controller.Get();
        ObjectArray original(controller, STR("MenuStack"));
        if (original.size() == 0)
        {
            simmi_conversation = {};
            return "stock-simmi-closed";
        }
        auto* close = controller->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("CloseMenu"), U::FNAME_Find});
        auto* success = field<U::FBoolProperty>(close, STR("Success"));
        if (!success || close->GetOuterPrivate() != controller->GetClassPrivate() || close->GetNumParms() != 1 ||
            close->GetParmsSize() != 1 || success->GetOffset_Internal() != 0 ||
            !success->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm))
            return "simmi_fixture_stock_close_unavailable";
        for (int index = 0; index < 4; ++index)
        {
            ObjectArray stack(controller, STR("MenuStack"));
            if (stack.size() == 0)
            {
                simmi_conversation = {};
                return "stock-simmi-closed";
            }
            if (stack.size() < 1 || stack.size() > 16) return "simmi_fixture_stock_menu_stack_unavailable";
            auto* menu = stack.at(stack.size() - 1);
            if (!live(menu)) return "simmi_fixture_stock_menu_stack_unavailable";
            const bool dialogue = exact(menu, stock_dialogue_menu) && stock_board_widget_owner(seat, menu) &&
                (object_field(menu, STR("Speaking_NPC")) == simmi || menu == simmi_conversation.dialogue.Get());
            if (!dialogue && stock_board_widget(seat, board) != menu) return "simmi_fixture_unrelated_stock_menu";
            bool closed{};
            controller->ProcessEvent(close, &closed);
            ObjectArray after(controller, STR("MenuStack"));
            if (after.size() < 0 || (after.size() > 0 && after.at(after.size() - 1) == menu))
                return "simmi_fixture_stock_close_unverified";
        }
        return "simmi_fixture_stock_menu_stack_not_empty";
    }

    std::string stock_simmi_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        if (request.action == 68 && (request.pawn == "mission-document" || request.pawn == "mission-document-mounted" ||
                                   request.pawn == "mission-document-stock-id"))
            return stock_mission_document(seat, request.pawn);
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* simmi = find<U::AActor>(stock_simmi_path);
        auto* board = silverfish::stock_board_contract::resolve_board(world, stock_simmi_board);
        if (!exact(simmi, stock_simmi_class) || simmi->GetWorld() != world || !board)
            return "simmi_fixture_exact_stock_actors_unavailable";
        if (request.action == 73) return stock_simmi_close(seat, simmi, board);
        if (!bool_field(simmi, STR("Alive"), true)) return "simmi_fixture_stock_speaker_unavailable";
        if (request.action == 68) return stock_simmi_advance(seat, simmi, board, request.pawn);
        if (request.action == 69)
        {
            if (!simmi_conversation.chose_jobs || simmi_conversation.world.Get() != world ||
                simmi_conversation.pawn.Get() != seat.pawn.Get()) return "simmi_fixture_stock_jobs_not_selected";
            return stock_board_click(seat, board, false, stock_simmi_quest, true);
        }
        auto* sphere = object_field(simmi, STR("Sphere_Interact"));
        if (!exact(sphere, STR("/Script/Engine.SphereComponent")) || sphere->GetOuterPrivate() != simmi)
            return "simmi_fixture_stock_sphere_unavailable";
        const auto point = zone_fixture_vector(sphere, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "simmi_fixture_stock_sphere_location_unavailable";
        if (request.action == 66 && role == Role::host) return stock_simmi_stage(seat, request, simmi, *point);
        if (request.action != 67) return "simmi_fixture_stock_role_unavailable";
        if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0) return "simmi_fixture_stock_menu_busy";
        const auto press = role == Role::host ? silverfish::stock_door_fixture::press_host : silverfish::stock_door_fixture::press;
        const auto pressed = press(seat.pawn.Get(), sphere, *point, stock_board_flag);
        if (pressed != "stock_interact_pressed") return std::string(pressed);
        simmi_conversation = {world, seat.pawn.Get()};
        return "stock-simmi-interact";
    }

    std::optional<DockDoorStream> quest_trigger_stream;
    constexpr auto wall_tape_quest = "QPO_WallTape";
    std::string_view trigger_fixture_quest = wall_tape_quest;

    std::string wall_alarm_fixture(U::UObject* stream, std::string_view operation, Role role)
    {
        const auto current = read_dock_door_stream(stream);
        if (operation == "alarm-hidden")
            return current && current->loaded && !current->visible ? "stock-alarm-hidden" : "stock-alarm-waiting";
        if (operation == "alarm-hide" && role == Role::host)
        {
            board_calls::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, false)) return "stock-alarm-hide-failed";
            visible.invoke(stream);
            return "stock-alarm-hide-queued";
        }
        if (!current || !current->loaded || !current->visible || !live(current->level)) return "stock-alarm-waiting";
        const auto level = current->level->GetPathName();
        auto* door = find<U::AActor>((level + STR(".GarageDoor_01_BP_C_0")).c_str());
        auto* direct = find<U::AActor>((level + STR(".AlarmLight_BP_C_4744")).c_str());
        auto* locker = find<U::AActor>((level + STR(".ElectronicLocker_01_BP_C_1")).c_str());
        if (!exact(door, STR("/Game/Assets/StaticMeshes/Doors/GarageDoor_01_BP.GarageDoor_01_BP_C")) ||
            !exact(locker, STR("/Game/Classes/Actors/Lootables/ElectronicLocker_01_BP.ElectronicLocker_01_BP_C")) ||
            door->GetLevel() != current->level || locker->GetLevel() != current->level) return "stock-alarm-owner-missing";
        auto* mount = object_field(locker, STR("AlarmLight_BP"));
        auto* child = U::Cast<U::AActor>(object_field(mount, STR("ChildActor")));
        constexpr auto alarm_class = STR("/Game/Classes/DynamicLights/AlarmLight_BP.AlarmLight_BP_C");
        if (!exact(direct, alarm_class) || !exact(child, alarm_class) || direct->GetLevel() != current->level ||
            child->GetLevel() != current->level) return "stock-alarm-missing";
        if (operation == "alarm-ready")
            return std::format("stock-alarm-ready\t{}\t{}",
                RC::to_utf8_string(direct->GetFullName()), RC::to_utf8_string(locker->GetFullName()));
        if (operation == "alarm-read-door" || operation == "alarm-read-locker")
        {
            auto* alarm = operation == "alarm-read-door" ? direct : child;
            auto* light = object_field(alarm, STR("PointLight"));
            auto* audio = object_field(alarm, STR("Audio"));
            if (!live(light) || !live(audio) || light->GetOuterPrivate() != alarm ||
                audio->GetOuterPrivate() != alarm || !live(object_field(audio, STR("Sound"))))
                return "stock-alarm-output-missing";
            const auto playing = board_calls::read_bool(audio, STR("/Script/Engine.ActorComponent:IsActive"));
            if (!playing) return "stock-alarm-audio-state-missing";
            return std::format("stock-alarm-state\t{}\t{}\t{}",
                int(bool_field(alarm, STR("Looping"), true)), int(bool_field(light, STR("bVisible"), true)), int(*playing));
        }
        if (role != Role::host) return "stock-alarm-guest-read-only";
        if (operation == "alarm-start-locker")
        {
            auto* start = child->GetFunctionByNameInChain(U::FName{STR("SoundAlarm")});
            if (!live(start) || start->GetOuterPrivate() != child->GetClassPrivate() ||
                start->GetNumParms() || start->GetParmsSize()) return "stock-alarm-locker-method-missing";
            child->ProcessEvent(start, nullptr);
            return bool_field(child, STR("Looping"), true) ? "stock-alarm-started" : "stock-alarm-start-failed";
        }
        if (operation != "alarm-start-door") return "stock-alarm-unknown-operation";
        auto* wires = field<U::FArrayProperty>(door, STR("Power_WhenActivated"));
        auto* target = wires ? U::CastField<U::FObjectProperty>(wires->GetInner()) : nullptr;
        if (!target) return "stock-alarm-door-wiring-missing";
        U::FScriptArrayHelper linked(wires, wires->ContainerPtrToValuePtr<void>(door));
        if (linked.Num() != 1 || target->GetObjectPropertyValue(linked.GetRawPtr(0)) != direct)
            return "stock-alarm-door-wiring-changed";
        auto* close = door->GetFunctionByNameInChain(U::FName{STR("Open_Close")});
        auto* desired = field<U::FBoolProperty>(close, STR("Open"));
        if (!live(close) || close->GetOuterPrivate() != door->GetClassPrivate() ||
            close->GetNumParms() != 1 || close->GetParmsSize() != 1 ||
            !desired || desired->GetOffset_Internal() != 0 || !desired->HasAnyPropertyFlags(U::CPF_Parm))
            return "stock-alarm-door-method-missing";
        std::uint8_t args{};
        desired->SetPropertyValueInContainer(&args, !bool_field(door, STR("Open"), true));
        door->ProcessEvent(close, &args);
        return bool_field(direct, STR("Looping"), true) ? "stock-alarm-started" : "stock-alarm-start-failed";
    }

    std::string stock_mounted_journal_fixture(U::UObject* save, std::string_view action, Role role);
    bool trigger_fixture_mounted{};

    std::string stock_trigger_fixture(const Seat& seat, std::string_view operation, Role role)
    {
        auto* world = seat.world.Get();
        auto* save = object_field(seat.pawn.Get(), STR("Save"));
        namespace journal = silverfish::native_stock_quest_journal;
        if (operation == "load" || operation.starts_with("load-forced-"))
        {
            if (quest_trigger_stream) return "quest_trigger_fixture_already_loaded";
            trigger_fixture_mounted = operation.starts_with("load-forced-mounted-");
            const bool guest = operation.ends_with("-guest");
            const bool host = operation.ends_with("-host");
            if (operation != "load" && !guest && !host) return "quest_trigger_fixture_load_unavailable";
            auto* stream = load_proof_level(world, STR("/Game/Classes/Maps/Maps_OverWorld/TheWall_01_P"),
                guest ? (trigger_fixture_mounted ? STR("CoopMountedGuestTrigger") : STR("CoopForcedGuestTrigger")) :
                host ? (trigger_fixture_mounted ? STR("CoopMountedHostTrigger") : STR("CoopForcedHostTrigger")) :
                STR("CoopQuestTriggerSublevel"));
            if (!stream) return "quest_trigger_fixture_load_failed";
            trigger_fixture_quest = guest ? (trigger_fixture_mounted ? "SFCoop_MountedForcedGuest" : "Raid_Refinery") :
                host ? (trigger_fixture_mounted ? "Photo_DB_Turrets" : "Sab_Alter_01") : wall_tape_quest;
            quest_trigger_stream.emplace(DockDoorStream{seat.world, seat.driver, U::FWeakObjectPtr{stream}});
            return "stock-quest-trigger-loading";
        }
        if (!quest_trigger_stream || !quest_trigger_stream->current(seat)) return "quest_trigger_fixture_wrong_scope";
        auto* stream = quest_trigger_stream->stream.Get();
        if (operation.starts_with("alarm-")) return wall_alarm_fixture(stream, operation, role);
        if (operation == "unload")
        {
            board_calls::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            board_calls::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, false) ||
                !loaded.set_bool(STR("bInShouldBeLoaded"), 0, false)) return "quest_trigger_fixture_unload_failed";
            visible.invoke(stream);
            loaded.invoke(stream);
            quest_trigger_stream.reset();
            return "stock-quest-trigger-unloading";
        }
        const auto read = read_dock_door_stream(stream);
        if (!read || !read->loaded || !read->visible || !live(read->level)) return "stock-quest-trigger-waiting";
        const auto level = read->level->GetPathName();
        auto* trigger = find<U::AActor>((level + STR(".Quest_Trigger_BP_C_1")).c_str());
        auto* uploader = find<U::AActor>((level + STR(".DataTape_Uploader_BP_C_1")).c_str());
        auto* branch = find<U::AActor>((level + STR(".BasicBranch_BP_C_1")).c_str());
        if (!exact(trigger, STR("/Game/Classes/ScriptingActors/Quest_Trigger_BP.Quest_Trigger_BP_C")) ||
            !exact(uploader, STR("/Game/Classes/Actors/DataTape_Uploader_BP.DataTape_Uploader_BP_C")) ||
            !live(branch) || branch->GetLevel() != read->level ||
            trigger->GetLevel() != read->level || uploader->GetLevel() != read->level ||
            !trigger->HasAnyFlags(U::RF_WasLoaded)) return "quest_trigger_fixture_actors_missing";
        if (operation == "ready") return "stock-quest-trigger-ready\t" + RC::to_utf8_string(trigger->GetPathName());
        const auto step = journal::active_step(save, trigger_fixture_quest);
        if (operation == "step") return std::format("stock-quest-trigger-step\t{}", step.value_or(0));
        if (operation == "rewards")
            return std::format("stock-quest-trigger-rewards\t{}\t{}\t{}",
                journal::save_flag(save, "WallTapeFixture_Flag").value_or(0),
                journal::save_flag(save, "Rep_Commune").value_or(0),
                journal::save_flag(save, "Adv_Commune").value_or(0));
        if (operation == "xp")
        {
            const auto xp = silverfish::stock_board_contract::read_quest_xp(save);
            return xp ? std::format("stock-quest-trigger-xp\t{}\t{}", xp->balance, xp->earned)
                : "quest_trigger_fixture_xp_unavailable";
        }
        if (operation == "configure-rewards")
        {
            auto* forced = field<U::FBoolProperty>(trigger, STR("ForceComplete"));
            auto* overwrite = field<U::FBoolProperty>(trigger, STR("Overwrite"));
            if (!forced || !overwrite ||
                !stock_fixture_effect<U::FNameProperty>(trigger, trigger, STR("Set_SaveFlags"),
                    U::FName{STR("WallTapeFixture_Flag"), U::FNAME_Add}, 7) ||
                !stock_fixture_effect<U::FByteProperty>(trigger, trigger, STR("Rep_OnComplete"), std::uint8_t{2}, 9) ||
                !stock_fixture_effect<U::FByteProperty>(trigger, trigger, STR("Adv_OnComplete"), std::uint8_t{2}, 5))
                return "quest_trigger_fixture_rewards_schema";
            forced->SetPropertyValueInContainer(trigger, true);
            overwrite->SetPropertyValueInContainer(trigger, false);
            if (trigger_fixture_quest != wall_tape_quest)
            {
                auto* xp = field<U::FIntProperty>(trigger, STR("XP_IfForced"));
                auto* cached = field<U::FNameProperty>(trigger, STR("QuestName"));
                auto* tracked = field<U::FStructProperty>(trigger, STR("TrackedQuest"));
                auto* handle = tracked ? tracked->GetStruct().Get() : nullptr;
                auto* row = field<U::FNameProperty>(handle, STR("RowName"));
                const U::FName quest{RC::to_wstring(trigger_fixture_quest).c_str(),
                    trigger_fixture_mounted ? U::FNAME_Add : U::FNAME_Find};
                if (!xp || !cached || !row || quest.IsNone()) return "quest_trigger_fixture_force_schema";
                auto* destination = tracked->ContainerPtrToValuePtr<void>(trigger);
                if (trigger_fixture_mounted)
                {
                    if (stock_mounted_journal_fixture(save, "mounted-ensure", role) != "stock-mounted-journal-mounted")
                        return "quest_trigger_fixture_mounted_table_missing";
                    auto* table = find<U::UObject>(STR("/Game/Classes/Libraries/DataTables/Quests_DT.SFCoop-MountedQuestFixture"));
                    auto* source = field<U::FObjectProperty>(handle, STR("DataTable"));
                    if (!table || !source || !journal::loaded_template(find<U::UScriptStruct>(stock_board_quest_schema),
                        trigger_fixture_quest, RC::to_utf8_string(table->GetPathName())))
                        return "quest_trigger_fixture_mounted_row_missing";
                    source->SetObjectPropertyValue(source->ContainerPtrToValuePtr<void>(destination), table);
                }
                xp->SetPropertyValueInContainer(trigger, 3);
                cached->SetPropertyValueInContainer(trigger, quest);
                row->SetPropertyValueInContainer(destination, quest);
            }
            return "stock-quest-trigger-configured";
        }
        if (operation == "seed" && role == Role::host && !step)
        {
            auto* instance = object_field(world, STR("OwningGameInstance"));
            auto* start = find<U::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:AddQuest_ByName"));
            auto* name = field<U::FNameProperty>(start, STR("Quest_ID"));
            if (!live(instance) || !name || start->GetOuterPrivate() != instance->GetClassPrivate() ||
                start->GetNumParms() != 1 || start->GetParmsSize() != sizeof(U::FName) ||
                !name->HasAnyPropertyFlags(U::CPF_Parm) || name->GetOffset_Internal() != 0)
                return "quest_trigger_fixture_seed_schema";
            U::FName quest{STR("QPO_WallTape"), U::FNAME_Find};
            instance->ProcessEvent(start, &quest);
            return journal::active_step(save, wall_tape_quest) == 1 ? "stock-quest-trigger-seeded"
                : "quest_trigger_fixture_seed_failed";
        }
        if (operation != "insert" || (trigger_fixture_quest == wall_tape_quest ? step != 1 : step.has_value()))
            return "quest_trigger_fixture_step_unavailable";
        auto* outputs = field<U::FMapProperty>(uploader, STR("Tape_OutPuts"));
        auto* key = outputs ? U::CastField<U::FClassProperty>(outputs->GetKeyProp()) : nullptr;
        auto* value = outputs ? U::CastField<U::FObjectProperty>(outputs->GetValueProp()) : nullptr;
        if (!key || !value || key->GetSize() != sizeof(void*) || value->GetSize() != sizeof(void*))
            return "quest_trigger_fixture_uploader_schema";
        const auto layout = U::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
        auto* map = outputs->ContainerPtrToValuePtr<U::FScriptMap>(uploader);
        if (value->GetOffset_Internal() != layout.ValueOffset || map->Num() <= 0 || map->GetMaxIndex() > 16)
            return "quest_trigger_fixture_uploader_outputs";
        U::UClass* tape{};
        for (int index = 0; index < map->GetMaxIndex(); ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* entry = static_cast<const std::byte*>(map->GetData(index, layout));
            if (value->GetObjectPropertyValue(entry + layout.ValueOffset) == branch)
            {
                if (tape) return "quest_trigger_fixture_ambiguous_tape";
                tape = U::Cast<U::UClass>(key->GetObjectPropertyValue(entry));
            }
        }
        auto* insert = find<U::UFunction>(STR("/Game/Classes/Actors/DataTape_Uploader_BP.DataTape_Uploader_BP_C:Insert_Tape"));
        auto* parameter = field<U::FClassProperty>(insert, STR("DataTape"));
        auto* base = parameter ? parameter->GetMetaClass().Get() : nullptr;
        if (!tape || !base || !tape->IsChildOf(base) || insert->GetOuterPrivate() != uploader->GetClassPrivate() ||
            insert->GetNumParms() != 1 || insert->GetParmsSize() != sizeof(void*) || parameter->GetOffset_Internal() != 0)
            return "quest_trigger_fixture_stock_insert_unavailable";
        uploader->ProcessEvent(insert, &tape);
        return "stock-quest-trigger-inserted";
    }

    std::optional<DockDoorStream> aggression_stream;

    std::string stock_aggression_fixture(const Seat& seat, std::string_view operation)
    {
        auto* world = seat.world.Get();
        if (operation == "aggro-load")
        {
            if (aggression_stream) return "scripted_aggression_fixture_already_loaded";
            auto* stream = load_proof_level(world, STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P"),
                STR("CoopScriptedAggression"));
            if (!stream) return "scripted_aggression_fixture_load_failed";
            aggression_stream.emplace(DockDoorStream{seat.world, seat.driver, U::FWeakObjectPtr{stream}});
            return "stock-scripted-aggression-loading";
        }
        if (!aggression_stream || !aggression_stream->current(seat)) return "scripted_aggression_fixture_wrong_scope";
        auto* stream = aggression_stream->stream.Get();
        if (operation == "aggro-unload")
        {
            board_calls::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            board_calls::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, false) ||
                !loaded.set_bool(STR("bInShouldBeLoaded"), 0, false)) return "scripted_aggression_fixture_unload_failed";
            visible.invoke(stream);
            loaded.invoke(stream);
            aggression_stream.reset();
            return "stock-scripted-aggression-unloading";
        }
        const auto read = read_dock_door_stream(stream);
        if (!read || !read->loaded || !read->visible || !live(read->level)) return "stock-scripted-aggression-waiting";
        const auto level = read->level->GetPathName();
        auto* receiver = find<U::AActor>((level + STR(".GlobalPing_ScriptingReciver_BP_C_1")).c_str());
        auto* trigger = find<U::AActor>((level + STR(".NPC_AgroTrigger_BP_C_1")).c_str());
        auto* npc = find<U::AActor>((level + STR(".NPC_BaronLongmont_C_1")).c_str());
        constexpr auto receiver_type = STR("/Game/Classes/ScriptingActors/GlobalPing_ScriptingReciver_BP.GlobalPing_ScriptingReciver_BP_C");
        if (!exact(receiver, receiver_type) ||
            !exact(trigger, STR("/Game/Classes/ScriptingActors/NPC_AgroTrigger_BP.NPC_AgroTrigger_BP_C")) ||
            !live(npc) || npc->GetLevel() != read->level || !npc->HasAnyFlags(U::RF_WasLoaded))
            return "scripted_aggression_fixture_actors_missing";
        if (operation == "aggro-ready")
            return "stock-scripted-aggression-ready\t" + RC::to_utf8_string(trigger->GetPathName());
        if (operation == "aggro-read")
        {
            auto* target = object_field(npc, STR("CombatTarget"));
            auto* level = field<U::FIntProperty>(npc, STR("Aggro_Level"));
            if (!level) return "scripted_aggression_fixture_npc_schema";
            return std::format("stock-scripted-aggression\t{}\t{}", level->GetPropertyValueInContainer(npc),
                live(target) ? RC::to_utf8_string(target->GetFullName()) : "-");
        }
        if (operation != "aggro-ping") return "scripted_aggression_fixture_unknown_action";
        auto* ping = receiver->GetFunctionByNameInChain(U::FName{STR("Send_GlobalPing_ToActor")});
        auto* key = field<U::FStrProperty>(ping, STR("Ping_ID"));
        auto* sending_actor = field<U::FObjectProperty>(ping, STR("SendingActor"));
        auto* pawn = seat.pawn.Get();
        if (!key || !sending_actor || !live(pawn) || !pawn->IsA(sending_actor->GetPropertyClass().Get()) ||
            key->GetSize() != sizeof(U::FString) || key->GetOffset_Internal() != 0 ||
            !key->HasAnyPropertyFlags(U::CPF_Parm) || sending_actor->GetSize() != sizeof(void*) ||
            sending_actor->GetOffset_Internal() != 16 || !sending_actor->HasAnyPropertyFlags(U::CPF_Parm) ||
            ping->GetOuterPrivate() != receiver->GetClassPrivate() || ping->GetNumParms() != 2 ||
            ping->GetParmsSize() != 24 || ping->GetReturnProperty()) return "scripted_aggression_fixture_ping_schema";
        alignas(8) std::array<std::byte, 24> args{};
        key->InitializeValue_InContainer(args.data());
        key->SetPropertyValueInContainer(args.data(), U::FString{STR("Baron_Agro")});
        sending_actor->SetObjectPropertyValue(sending_actor->ContainerPtrToValuePtr<void>(args.data()), pawn);
        receiver->ProcessEvent(ping, args.data());
        key->DestroyValue_InContainer(args.data());
        return "stock-scripted-aggression-pinged";
    }

    std::optional<DockDoorStream> power_proof_stream;

    struct GarageAudioWitness
    {
        U::FWeakObjectPtr door, component, cue;
        U::UFunction *activate{}, *fade{}, *play{}, *stop{};
        std::array<int, 4> calls{};
    };
    GarageAudioWitness garage_witness;

    bool watch_garage_audio(U::AActor* door)
    {
        auto* audio = object_field(door, STR("RollingWheels_Loop_01_Cue"));
        auto* cue = find<U::UObject>(STR("/Game/Assets/Sounds/CUEs/Mechanical_Cues/Lift_S_End_Cue.Lift_S_End_Cue"));
        auto* activate = find<U::UFunction>(STR("/Script/Engine.ActorComponent:Activate"));
        auto* fade = find<U::UFunction>(STR("/Script/Engine.AudioComponent:FadeOut"));
        auto* play = find<U::UFunction>(STR("/Script/Engine.GameplayStatics:PlaySoundAtLocation"));
        auto* stop = find<U::UFunction>(STR("/Script/Engine.AudioComponent:Stop"));
        if (!exact(audio, STR("/Script/Engine.AudioComponent")) || audio->GetOuterPrivate() != door ||
            !live(cue) || !activate || !fade || !play || !stop) return false;
        static const auto hook = Hooks::RegisterProcessEventPreCallback(
            [](auto&, U::UObject* receiver, U::UFunction* function, void* args) {
                auto& witness = garage_witness;
                if (!U::IsInGameThreadRaw()) return;
                if (function == witness.play && args)
                {
                    const auto value = [&](const U::TCHAR* name) {
                        auto* property = field<U::FObjectProperty>(function, name);
                        return property && property->HasAnyPropertyFlags(U::CPF_Parm)
                            ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(args)) : nullptr;
                    };
                    if (witness.door.Get() == value(STR("WorldContextObject")) &&
                        witness.cue.Get() == value(STR("Sound"))) ++witness.calls[2];
                }
                else if ((function == witness.activate || function == witness.fade || function == witness.stop) &&
                    witness.component.Get() == receiver)
                {
                    ++witness.calls[function == witness.activate ? 0 : function == witness.fade ? 1 : 3];
                }
            }, {false, true, STR("SilverfishCoopNative"), STR("Observe stock garage audio calls")});
        if (hook == Hooks::ERROR_ID) return false;
        garage_witness = {door, audio, cue, activate, fade, play, stop};
        return true;
    }

    std::string forge_light_fixture(U::UObject* level, U::AActor* first, std::string_view operation, Role role)
    {
        constexpr auto lever_class = STR("/Game/Classes/ScriptingActors/Switch_Lever_Toggle_01_BP.Switch_Lever_Toggle_01_BP_C");
        constexpr auto lamp_class = STR("/Game/Classes/DynamicLights/HangingLight_02_BP.HangingLight_02_BP_C");
        auto* second = find<U::AActor>((level->GetPathName() + STR(".Switch_Lever_Toggle_01_BP_C_4")).c_str());
        auto* bulb = find<U::AActor>((level->GetPathName() + STR(".HangingLight_02_BP_C_2")).c_str());
        if (!exact(second, lever_class) || !exact(bulb, lamp_class) ||
            second->GetLevel() != level || bulb->GetLevel() != level) return "stock-forge-switch-endpoints-missing";

        auto* wires = field<U::FArrayProperty>(first, STR("ActorsToPower"));
        auto* target = wires ? U::CastField<U::FObjectProperty>(wires->GetInner()) : nullptr;
        if (!target) return "stock-forge-switch-wiring-schema";
        U::FScriptArrayHelper linked(wires, wires->ContainerPtrToValuePtr<void>(first));
        if (linked.Num() != 1 || target->GetObjectPropertyValue(linked.GetRawPtr(0)) != bulb)
            return "stock-forge-switch-original-link-missing";
        if (operation == "share-light")
        {
            U::FScriptArrayHelper other(wires, wires->ContainerPtrToValuePtr<void>(second));
            if (other.Num() != 1) return "stock-forge-switch-other-link-missing";
            target->SetObjectPropertyValue(other.GetRawPtr(0), bulb);
            return "stock-forge-switch-shared\t" + RC::to_utf8_string(second->GetFullName()) +
                "\t" + RC::to_utf8_string(bulb->GetFullName());
        }
        if (operation != "break-light" || role != Role::host) return "stock-forge-switch-unknown-action";
        auto* method = bulb->GetFunctionByNameInChain(U::FName{STR("BreakLight")});
        auto* stock = find<U::UFunction>(STR("/Game/Classes/DynamicLights/DynamicLight_Master_BP.DynamicLight_Master_BP_C:BreakLight"));
        auto* broken = field<U::FBoolProperty>(bulb, STR("Broken"));
        if (!live(method) || method != stock || method->GetNumParms() || method->GetParmsSize() ||
            !broken || broken->GetPropertyValueInContainer(bulb)) return "stock-forge-switch-break-unavailable";
        bulb->ProcessEvent(method, nullptr);
        return broken->GetPropertyValueInContainer(bulb) ? "stock-forge-switch-light-broken" : "stock-forge-switch-break-unverified";
    }

    std::string power_stream_fixture(const Seat& seat, std::string_view operation, bool perdition, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const std::string_view prefix = perdition ? "perdition-power-" : "forge-switch-";
        operation.remove_prefix(prefix.size());
        const auto result = [&](std::string_view status) { return std::format("stock-{}{}", prefix, status); };
        if (operation == "load")
        {
            if (power_proof_stream) return result("already-loaded");
            auto* stream = load_proof_level(world, perdition ? STR("/Game/Classes/Maps/Maps_Dungeons/Perdition_01_P")
                : STR("/Game/Classes/Maps/Maps_SafeZones/ArtifactForge_P"),
                perdition ? STR("CoopPerditionPower") : STR("CoopForgeSwitches"));
            if (!stream) return result("load-failed");
            power_proof_stream.emplace(DockDoorStream{seat.world, seat.driver, U::FWeakObjectPtr{stream}});
            return result("loading");
        }
        if (!power_proof_stream || !power_proof_stream->current(seat)) return result("wrong-scope");
        auto* stream = power_proof_stream->stream.Get();
        if (perdition && (operation == "hide" || operation == "show"))
        {
            board_calls::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, operation == "show")) return result("visibility-failed");
            visible.invoke(stream);
            return result(operation == "show" ? "show-queued" : "hide-queued");
        }
        if (operation == "unload")
        {
            if (perdition) garage_witness = {};
            board_calls::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            board_calls::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, false) ||
                !loaded.set_bool(STR("bInShouldBeLoaded"), 0, false)) return result("unload-failed");
            visible.invoke(stream);
            loaded.invoke(stream);
            power_proof_stream.reset();
            return result("unloading");
        }
        const auto current = read_dock_door_stream(stream);
        if (perdition && operation == "hidden")
            return result(current && current->loaded && !current->visible ? "hidden" : "waiting");
        if (perdition && operation == "reset-local" && role == Role::client)
        {
            if (!current || !current->loaded || !current->visible || !live(current->level)) return result("not-visible");
            const auto path = current->level->GetPathName() + STR(".GarageDoor_01_BP_C_2");
            auto* door = find<U::AActor>(path.c_str());
            if (!exact(door, STR("/Game/Assets/StaticMeshes/Doors/GarageDoor_01_BP.GarageDoor_01_BP_C")) ||
                door->GetLevel() != current->level) return result("door-missing");
            auto* open = field<U::FBoolProperty>(door, STR("Open"));
            auto* panel = object_field(door, STR("Door_A"));
            auto* links = field<U::FArrayProperty>(door, STR("Power_WhenActivated"));
            if (!open || !exact(panel, STR("/Script/Engine.StaticMeshComponent")) ||
                !links || U::FScriptArrayHelper(links, links->ContainerPtrToValuePtr<void>(door)).Num() ||
                !silverfish::native_stock_door::animate_owned_component(door, panel, STR("Trans_Close"), .25f))
                return result("door-reset-unavailable");
            open->SetPropertyValueInContainer(door, false);
            return result("local-door-reset");
        }
        if (!current || !current->loaded || !current->visible || !live(current->level)) return result("waiting");
        const auto level = current->level->GetPathName();
        if (perdition && (operation == "sound-arm" || operation == "sound-arm-host" || operation == "sound-read"))
        {
            auto* door = operation == "sound-read" ? U::Cast<U::AActor>(garage_witness.door.Get()) :
                find<U::AActor>((level + (operation == "sound-arm-host" ?
                    STR(".GarageDoor_01_BP_C_1") : STR(".GarageDoor_01_BP_C_2"))).c_str());
            if (!exact(door, STR("/Game/Assets/StaticMeshes/Doors/GarageDoor_01_BP.GarageDoor_01_BP_C")) ||
                door->GetLevel() != current->level) return result("sound-door-missing");
            if (operation != "sound-read")
            {
                if (!watch_garage_audio(door)) return result("sound-unavailable");
                auto* audio = garage_witness.component.Get();
                board_calls::Call activate{audio, STR("/Script/Engine.ActorComponent:Activate"), 1, 1};
                if (!activate.set_bool(STR("bReset"), 0, false)) return result("sound-activate-schema-unavailable");
                activate.invoke(audio);
                if (!board_calls::invoke_empty(audio, STR("/Script/Engine.AudioComponent:Stop")) ||
                    garage_witness.calls != std::array{1, 0, 0, 1})
                    return result("sound-witness-did-not-see-calibration");
                garage_witness.calls = {};
                return result("sound-armed");
            }
            const auto& counts = garage_witness.calls;
            return result("sound\t") + std::format("{}\t{}\t{}\t{}", counts[0], counts[1], counts[2], counts[3]);
        }
        if (perdition) return operation == "ready" ? result("ready\t") + RC::to_utf8_string(level) : result("unknown-action");
        auto* lever = find<U::AActor>((level + STR(".Switch_Lever_Toggle_01_BP_C_3")).c_str());
        if (!exact(lever, STR("/Game/Classes/ScriptingActors/Switch_Lever_Toggle_01_BP.Switch_Lever_Toggle_01_BP_C")) ||
            lever->GetLevel() != current->level || !lever->HasAnyFlags(U::RF_WasLoaded)) return result("lever-missing");
        return operation == "ready" ? result("ready\t") + RC::to_utf8_string(lever->GetFullName()) :
            forge_light_fixture(current->level, lever, operation, role);
    }

    std::string stock_board_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        if (!stock_board_fixture_enabled() || session::world_package(world) != stock_board_map ||
            !bool_field(pawn, STR("Dead"), false)) return "board_fixture_wrong_stock_world";
        if (request.action == 212)
        {
            if (request.pawn.starts_with("forge-switch-")) return power_stream_fixture(seat, request.pawn, false, role);
            if (request.pawn.starts_with("perdition-power-")) return power_stream_fixture(seat, request.pawn, true, role);
            return request.pawn.starts_with("aggro-") ? stock_aggression_fixture(seat, request.pawn) :
                stock_trigger_fixture(seat, request.pawn, role);
        }
        if ((request.action >= 66 && request.action <= 69) || request.action == 73)
            return stock_simmi_fixture_run(seat, request, role);
        auto* board = silverfish::stock_board_contract::resolve_board(world, stock_board_actor);
        if (!board) return "board_fixture_exact_board_unavailable";
        if ((request.action == 50 || request.action == 53) && role == Role::client)
            return request.pawn.empty() ? stock_board_click(seat, board, request.action == 53)
                : stock_board_click(seat, board, request.action == 53, request.pawn, true);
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
