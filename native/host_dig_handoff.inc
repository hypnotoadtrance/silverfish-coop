    namespace handoff_surface = silverfish::native_title_surface;
    namespace handoff_engine = silverfish::weather_reflection;
    namespace handoff_host_runtime = silverfish::native_host_resume;

    constexpr auto journal_class = STR("/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C");
    constexpr auto handoff_widget = STR("/Script/UMG.UserWidget");

    enum class HandoffPhase { idle, choosing, submitting, transferred, refused };
    constexpr std::array<std::string_view, 5> handoff_phases{"idle", "choosing", "submitting", "transferred", "refused"};
    enum class HandoffAction { open, give, next_guest, back };

    struct HandoffChoice
    {
        std::string character, pawn, name;
        bool operator==(const HandoffChoice&) const = default;
    };

    struct HandoffUi
    {
        U::FWeakObjectPtr world, controller, pawn, menu, panel;
        std::string scope, offer, guid, owned;
        std::uint64_t visit{};
        HandoffPhase phase{};
        std::vector<HandoffChoice> choices;
        std::array<U::FWeakObjectPtr, 3> buttons;
        std::array<HandoffAction, 3> actions{};
        std::optional<HandoffAction> pressed;
        std::size_t selected{};
        Clock::time_point expires{}, next_mount{}, next_inventory{};
        bool dirty{true};
    };

    struct HandoffReceipt
    {
        U::FWeakObjectPtr world, host;
        std::string scope, area, sender, journal, offer, character, recipient, guid;
        silverfish::native_host_dig::HandoffResult result;
    };

    HandoffUi handoff_ui;
    HandoffReceipt handoff_receipt;
    U::FWeakObjectPtr handoff_fixture_menu;
    std::uint64_t handoff_visit{};

    void clear_handoff_ui()
    {
        if (auto* panel = handoff_ui.panel.Get()) handoff_surface::remove_stock_notice(panel);
        handoff_ui = {};
    }

    void clear_handoff()
    {
        clear_handoff_ui();
        handoff_receipt = {};
        handoff_fixture_menu.Reset();
    }

    bool handoff_hex(std::string_view value, bool upper)
    {
        return value.size() == 32 && value.find_first_not_of('0') != value.npos &&
            std::ranges::all_of(value, [upper](char c) {
                return (c >= '0' && c <= '9') || (upper ? c >= 'A' && c <= 'F' : c >= 'a' && c <= 'f');
            });
    }

    struct HandoffMenuStack
    {
        U::FArrayProperty* stack;
        U::FObjectProperty* member;
        std::optional<U::FScriptArrayHelper> rows;

        explicit HandoffMenuStack(U::UObject* controller)
            : stack(field<U::FArrayProperty>(controller, STR("MenuStack"))),
              member(stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr)
        {
            if (member && member->GetPropertyClass().Get() == find<U::UClass>(handoff_widget))
                rows.emplace(stack, stack->ContainerPtrToValuePtr<void>(controller));
        }

        int size() const { return rows && rows->Num() <= 32 ? rows->Num() : -1; }
        U::UObject* at(int index) { return member->GetObjectPropertyValue(rows->GetRawPtr(index)); }
    };

    U::UObject* top_handoff_menu(U::UObject* controller)
    {
        HandoffMenuStack stack(controller);
        const auto count = stack.size();
        if (count <= 0) return nullptr;
        auto* menu = stack.at(count - 1);
        if (!exact(menu, journal_class)) return nullptr;
        for (int index = 0; index < count - 1; ++index)
            if (exact(stack.at(index), journal_class)) return nullptr;
        return menu;
    }

    bool handoff_menu_flag(U::UObject* menu, const U::TCHAR* path)
    {
        handoff_engine::Call call{menu, path, 1, 1};
        auto* result = call.param<U::FBoolProperty>(STR("ReturnValue"), 0, 1, true);
        if (!result) return false;
        call.invoke(menu);
        return result->GetPropertyValueInContainer(call.data.data());
    }

    U::UObject* handoff_menu(const Context& context, U::UObject* controller)
    {
        auto* menu = top_handoff_menu(controller);
        if (!menu || menu->GetOuterPrivate() != context.instance || menu->GetWorld() != context.world) return nullptr;
        handoff_engine::Call owner{menu, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.PlayerController"), true)) return nullptr;
        owner.invoke(menu);
        return owner.output(0) == controller && handoff_menu_flag(menu, STR("/Script/UMG.Widget:IsInViewport")) &&
            handoff_menu_flag(menu, STR("/Script/UMG.Widget:IsVisible")) ? menu : nullptr;
    }

    Context handoff_host(const handoff_host_runtime::OrdinaryObservation* host)
    {
        namespace session = silverfish::session_observation;
        if (!ordinary || !host || host->phase != session::Phase::hosting || !host->roster || host->scope.empty() ||
            !host->connection || host->connection->pawns.empty() || host->connection->server_connection) return {};
        const auto& scene = *host->connection;
        if (scene.map != "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P" &&
            scene.map != "/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01") return {};
        const auto ctx = qualify(address(scene.world), address(scene.pawns.front().actor), false, true, nullptr,
            scene.map.ends_with("/CrossRoads_P") ? world_path : black_market_world);
        return ctx.world && ctx.save == scene.pawns.front().save && ctx.driver == scene.driver &&
            scene.controller == object(ctx.pawn, STR("Controller")) && handoff_alive(ctx.pawn, ctx.save) &&
            !(live_context(ctx) && live_pending()) ? ctx : Context{};
    }

    std::string available_handoff_guid(const Context& context)
    {
        if (!silverfish::native_quest_rewards::active_missing_contact(context.save)) return {};
        std::string guid;
        const HandoffInventory inventory;
        return inventory.valid() && loot_escrow::sealed_package_guid(context.save, guid) &&
            handoff_hex(guid, true) && inventory.pickup_flags(context.save) ? guid : std::string{};
    }

    void advance_handoff_ui()
    {
        auto& active = handoff_ui;
        const auto now = Clock::now();
        if (active.phase != HandoffPhase::submitting && !active.offer.empty() && now >= active.expires)
        {
            active.offer.clear();
            active.guid.clear();
            active.choices.clear();
            if (active.phase == HandoffPhase::choosing) active.phase = HandoffPhase::idle;
            active.pressed.reset();
            active.dirty = true;
        }
        if (const auto action = std::exchange(active.pressed, {}))
        {
            if (*action == HandoffAction::open && active.phase == HandoffPhase::idle && !active.choices.empty())
            {
                active.selected = 0;
                active.phase = HandoffPhase::choosing;
            }
            else if (*action == HandoffAction::next_guest && active.phase == HandoffPhase::choosing)
                active.selected = (active.selected + 1) % active.choices.size();
            else if (*action == HandoffAction::give && active.phase == HandoffPhase::choosing)
                active.phase = HandoffPhase::submitting;
            else if (*action == HandoffAction::back && active.phase != HandoffPhase::submitting)
                active.phase = HandoffPhase::idle;
            active.dirty = true;
        }
        if (!active.dirty || now < active.next_mount) return;
        if (auto* panel = active.panel.Get()) handoff_surface::remove_stock_notice(panel);
        active.panel.Reset();
        active.buttons = {};
        std::array<std::string_view, 3> labels;
        std::size_t count = 0;
        const auto button = [&](HandoffAction action, std::string_view label) {
            labels[count] = label;
            active.actions[count++] = action;
        };
        std::string message;
        switch (active.phase)
        {
            case HandoffPhase::idle:
                if (!active.choices.empty()) button(HandoffAction::open, "Give the sealed package");
                break;
            case HandoffPhase::choosing:
                message = active.choices[active.selected].name;
                button(HandoffAction::give, "Give package");
                if (active.choices.size() > 1) button(HandoffAction::next_guest, "Next recipient");
                button(HandoffAction::back, "Back");
                break;
            case HandoffPhase::submitting:
                message = "Giving the sealed package...";
                break;
            case HandoffPhase::transferred:
                message = "Sealed package given.";
                button(HandoffAction::back, "Back");
                break;
            case HandoffPhase::refused:
                message = "Could not give the sealed package.";
                button(HandoffAction::back, "Back");
                break;
        }
        std::array<U::UObject*, 3> widgets{};
        if (count)
            active.panel = handoff_surface::show_stock_actions(active.controller.Get(), message, std::span{labels}.first(count),
                std::span{widgets}.first(count));
        else if (!message.empty()) active.panel = handoff_surface::show_stock_notice(active.controller.Get(), message);
        for (std::size_t i = 0; i < count; ++i) active.buttons[i] = widgets[i];
        active.dirty = (count || !message.empty()) && !active.panel.Get();
        active.next_mount = active.dirty ? now + std::chrono::milliseconds{500} : now;
    }

    void observe_handoff_press(U::UObject* receiver, U::UFunction* function)
    {
        auto& active = handoff_ui;
        if (active.pressed || active.phase == HandoffPhase::submitting) return;
        for (std::size_t i = 0; i < active.buttons.size(); ++i)
            if (active.buttons[i].Get() == receiver && active.menu.Get() == top_handoff_menu(active.controller.Get()) &&
                handoff_surface::is_stock_action_press(active.panel.Get(), active.controller.Get(), receiver, function))
            {
                active.pressed = active.actions[i];
                return;
            }
    }

    std::string_view handoff_fixture(const Context& context, U::UObject* controller, std::string_view action)
    {
        if (!enabled()) return "stock_missing_contact_handoff_fixture_unavailable";
        if (action == "open")
        {
            if (HandoffMenuStack(controller).size() != 0 || handoff_fixture_menu.Get()) return "stock_missing_contact_handoff_fixture_stack";
            auto* menu = find<U::UClass>(journal_class);
            auto* fn = find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:OpenMenu"));
            auto* type = field<U::FClassProperty>(fn, STR("MenuClass"));
            auto* created = field<U::FObjectProperty>(fn, STR("CreatedMenu"));
            auto* widget = find<U::UClass>(handoff_widget);
            if (!menu || !widget || !menu->IsChildOf(widget) || !fn || fn->GetOuterPrivate() != controller->GetClassPrivate() ||
                fn->GetNumParms() != 2 || fn->GetParmsSize() != 2 * sizeof(void*) || fn->GetReturnProperty() ||
                !type || type->GetMetaClass().Get() != widget || type->GetOffset_Internal() != 0 ||
                !type->HasAnyPropertyFlags(U::CPF_Parm) || type->HasAnyPropertyFlags(U::CPF_OutParm) ||
                !created || created->GetPropertyClass().Get() != widget || created->GetOffset_Internal() != sizeof(void*) ||
                !created->HasAnyPropertyFlags(U::CPF_OutParm)) return "stock_missing_contact_handoff_fixture_schema";
            std::array<U::UObject*, 2> args{menu, nullptr};
            controller->ProcessEvent(fn, args.data());
            if (!args[1] || args[1] != handoff_menu(context, controller)) return "stock_missing_contact_handoff_fixture_open";
            handoff_fixture_menu = args[1];
            return "shown";
        }
        auto* menu = handoff_fixture_menu.Get();
        if (!menu || menu != handoff_menu(context, controller)) return "stock_missing_contact_handoff_fixture_menu";
        if (action == "close")
        {
            auto* fn = find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"));
            auto* success = field<U::FBoolProperty>(fn, STR("Success"));
            if (!fn || fn->GetOuterPrivate() != controller->GetClassPrivate() || fn->GetNumParms() != 1 ||
                fn->GetParmsSize() != 1 || !success || success->GetOffset_Internal() != 0 ||
                !success->HasAnyPropertyFlags(U::CPF_OutParm)) return "stock_missing_contact_handoff_fixture_schema";
            std::uint8_t args{};
            controller->ProcessEvent(fn, &args);
            if (!success->GetPropertyValueInContainer(&args) || HandoffMenuStack(controller).size() != 0)
                return "stock_missing_contact_handoff_fixture_close";
            handoff_fixture_menu.Reset();
            clear_handoff_ui();
            return "shown";
        }
        std::optional<HandoffAction> button;
        if (action == "handoff-open") button = HandoffAction::open;
        else if (action == "handoff-next") button = HandoffAction::next_guest;
        else if (action == "handoff-confirm") button = HandoffAction::give;
        else if (action == "handoff-back") button = HandoffAction::back;
        if (button)
            for (std::size_t i = 0; i < handoff_ui.buttons.size(); ++i)
                if (handoff_ui.actions[i] == *button &&
                    handoff_surface::press_stock_action_fixture(handoff_ui.panel.Get(), controller, handoff_ui.buttons[i].Get()))
                {
                    const bool accepted = handoff_ui.pressed == button;
                    advance_handoff_ui();
                    return accepted ? "shown" : "stock_missing_contact_handoff_fixture_button";
                }
        return "stock_missing_contact_handoff_fixture_button";
    }

    silverfish::native_host_dig::HandoffResult resident_handoff_command(
        const handoff_host_runtime::OrdinaryObservation& host, std::span<const std::string_view> fields)
    {
        using Result = silverfish::native_host_dig::HandoffResult;
        if (host.phase != silverfish::session_observation::Phase::hosting || !host.connection ||
            host.connection->pawns.empty() || fields.size() < 5 || fields[0] != host.scope || fields[1] != host.map ||
            fields[2] != host.connection->pawns.front().name) return Result{"stock_missing_contact_handoff_host_unqualified"};
        const auto visit = fields[3], action = fields[4];
        if (action == "transfer" && fields.size() == 9)
        {
            const auto token = fields[5], guid = fields[6], character = fields[7], recipient = fields[8];
            const auto& previous = handoff_receipt;
            if (previous.world.Get() == host.connection->world && previous.host.Get() == host.connection->pawns.front().actor &&
                previous.scope == host.scope &&
                previous.area == host.map && previous.sender == fields[2] && previous.journal == visit && previous.offer == token &&
                previous.character == character && previous.recipient == recipient && previous.guid == guid)
                return previous.result;
        }
        const auto ctx = handoff_host(&host);
        if (!ctx.world) return Result{"stock_missing_contact_handoff_host_unqualified"};
        auto* controller = host.connection->controller;
        if (action == "fixture" && fields.size() == 6 && visit == "-") return Result{handoff_fixture(ctx, controller, fields[5])};
        auto& active = handoff_ui;
        const auto live_guest = [&](std::string_view character, std::string_view pawn) {
            return silverfish::native_host_guest_save::find_live(*host.roster, ctx.save, host.scope, character, pawn);
        };
        if (active.world.Get() != ctx.world || active.pawn.Get() != ctx.pawn || active.scope != host.scope ||
            active.visit == 0 || visit != std::to_string(active.visit) || !active.menu.Get() ||
            active.menu.Get() != handoff_menu(ctx, controller)) return Result{"stock_missing_contact_handoff_journal_changed"};

        if (action == "result" && fields.size() == 7 && fields[5] == active.offer &&
            (fields[6] == "transferred" || fields[6] == "refused"))
        {
            const auto phase = fields[6] == "transferred" ? HandoffPhase::transferred : HandoffPhase::refused;
            if (active.phase != HandoffPhase::submitting && active.phase != phase)
                return Result{"stock_missing_contact_handoff_journal_changed"};
            active.phase = phase;
            active.choices.clear();
            active.dirty = true;
            advance_handoff_ui();
            return Result{"shown"};
        }
        if (action == "transfer" && fields.size() == 9)
        {
            const auto token = fields[5], guid = fields[6], character = fields[7], recipient = fields[8];
            if (active.phase != HandoffPhase::submitting || active.offer != token ||
                active.guid != guid || active.selected >= active.choices.size() ||
                active.choices[active.selected].character != character || active.choices[active.selected].pawn != recipient)
                return Result{"stock_missing_contact_handoff_selection_changed"};
            auto* save = live_guest(character, recipient);
            const auto found = std::ranges::find(host.roster->guests, recipient, &silverfish::session_observation::RosterMember::pawn_name);
            if (!save || found == host.roster->guests.end() || !handoff_alive(found->pawn, save) ||
                !handoff_in_reach(ctx.pawn, found->pawn) || available_handoff_guid(ctx) != guid)
                return Result{"stock_missing_contact_handoff_recipient_unavailable"};
            HandoffReceipt receipt{ctx.world, ctx.pawn, std::string{host.scope}, host.map,
                std::string{fields[2]}, std::string{visit}, std::string{token}, std::string{character}, std::string{recipient}, std::string{guid}};
            loot_escrow::StockRow row;
            receipt.result.status = transfer_package_row(ctx, found->pawn, save, guid, true, &row);
            receipt.result.class_path = std::move(row.class_path);
            receipt.result.text = std::move(row.text);
            handoff_receipt = std::move(receipt);
            return handoff_receipt.result;
        }
        if (active.phase != HandoffPhase::idle && active.phase != HandoffPhase::choosing)
            return Result{"stock_missing_contact_handoff_journal_changed"};
        if (action == "clear" && fields.size() == 5)
        {
            active.expires = Clock::now();
            advance_handoff_ui();
            return Result{"shown"};
        }
        if (action != "offer" || fields.size() < 10 || (fields.size() - 7) % 3 != 0 ||
            (fields.size() - 7) / 3 > silverfish::session_observation::host_roster_limit ||
            !handoff_hex(fields[5], false) || !handoff_hex(fields[6], true) || available_handoff_guid(ctx) != fields[6])
            return Result{"stock_missing_contact_handoff_offer_unqualified"};
        std::vector<HandoffChoice> choices;
        for (std::size_t i = 7; i < fields.size(); i += 3)
        {
            if (fields[i + 2].empty() || fields[i + 2].size() > 128 || !live_guest(fields[i], fields[i + 1]) ||
                std::ranges::find(choices, fields[i], &HandoffChoice::character) != choices.end())
                return Result{"stock_missing_contact_handoff_offer_guest"};
            choices.push_back({std::string{fields[i]}, std::string{fields[i + 1]}, std::string{fields[i + 2]}});
        }
        if (active.offer != fields[5] || active.guid != fields[6] || active.choices != choices)
        {
            active.offer = fields[5];
            active.guid = fields[6];
            active.choices = std::move(choices);
            active.selected = 0;
            active.phase = HandoffPhase::idle;
            active.dirty = true;
        }
        active.expires = Clock::now() + std::chrono::seconds{5};
        advance_handoff_ui();
        return Result{"shown"};
    }
