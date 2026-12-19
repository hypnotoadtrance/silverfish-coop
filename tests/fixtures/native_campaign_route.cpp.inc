// Test-only. Place each local pawn at its end of a stock exit. The overlap,
// party distance gate, destination, arrival and checkpoint all belong to the game.
namespace campaign_route
{
    using Vec = std::array<double, 3>;
    std::optional<Vec> vector(U::UObject* component, const U::TCHAR* path)
    {
        auto* method = reflection::find<U::UFunction>(path);
        auto* result = method ? U::CastField<U::FStructProperty>(method->GetReturnProperty()) : nullptr;
        if (!reflection::live(component) || !result || result->GetOffset_Internal() ||
            result->GetStruct().Get() != reflection::find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            method->GetNumParms() != 1 || method->GetParmsSize() != sizeof(Vec) ||
            !method->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        Vec value{};
        component->ProcessEvent(method, value.data());
        for (auto x : value) if (!std::isfinite(x) || std::abs(x) > 2000000) return {};
        return value;
    }

    namespace board
    {
        namespace session = silverfish::session_observation;
        using reflection::find;
        using reflection::live;
        using reflection::exact;
        template<typename T> T* field(U::UObject* obj, const U::TCHAR* key)
        {
            return reflection::member<T>(obj,key);
        }
        bool mounted(U::UObject* menu)
        {
            return reflection::read_bool(menu, STR("/Script/UMG.Widget:IsInViewport")) == true;
        }
        bool bool_field(U::UObject* obj, const U::TCHAR* key, bool value)
        {
            return reflection::flag(obj,key) == value;
        }
        struct Seat { U::FWeakObjectPtr world, controller, pawn; };
        struct ObjectArray
        {
            U::FObjectProperty* inner{};
            std::optional<U::FScriptArrayHelper> data;
            ObjectArray(U::UObject* owner, const U::TCHAR* name)
            {
                auto* array = field<U::FArrayProperty>(owner,name);
                if (array && (inner = U::CastField<U::FObjectProperty>(array->GetInner())))
                    data.emplace(array,array->ContainerPtrToValuePtr<void>(owner));
            }
            int size() const { return data ? data->Num() : -1; }
            U::UObject* at(int i)
            {
                return i>=0 && i<size() ? inner->GetObjectPropertyValue(data->GetRawPtr(i)) : nullptr;
            }
        };
        #include "native_campaign_board.cpp.inc"
    }

    bool approach(U::AActor* pawn, const Vec& target, double radius, int start)
    {
        for (double dz : {55., 5., 130.})
            for (int i=0;i<8;++i)
            {
                double angle = (i + start) * .7853981634;
                if (pawn->K2_TeleportTo({target[0]+radius*std::cos(angle),target[1]+radius*std::sin(angle),target[2]+dz},
                                        pawn->K2_GetActorRotation())) return true;
            }
        return false;
    }

    struct Crossing
    {
        U::FWeakObjectPtr owner, pawn, movement;
        Vec direction, start;
        std::chrono::steady_clock::time_point deadline;
    };
    std::optional<Crossing> crossing;

    // Feed normal movement toward the entrance. No forced movement or direct travel calls.
    void step(U::UEngine* engine)
    {
        if (!crossing) return;
        const auto target = *crossing;
        auto* actor = static_cast<U::AActor*>(target.pawn.Get());
        auto* world = silverfish::native_title_startup::command_world(engine);
        auto* move = static_cast<U::UFunction*>(target.movement.Get());
        if (!world || world != target.owner.Get() || !reflection::live_actor(actor,world) ||
            !reflection::live(move) || std::chrono::steady_clock::now() >= target.deadline)
        {
            crossing.reset();
            return;
        }
        const auto pos = actor->K2_GetActorLocation();
        if (std::hypot(pos.X()-target.start[0],pos.Y()-target.start[1]) >= 385.)
        {
            crossing.reset();
            return;
        }
        struct Movement { Vec direction; float scale; std::uint32_t force; };
        Movement params{target.direction,1.f,0};
        actor->ProcessEvent(move,&params);
    }

    bool walk(U::UWorld* world,U::AActor* pawn,const Vec& normal,double side)
    {
        auto* base = reflection::find<U::UClass>(STR("/Script/Engine.Pawn"));
        auto* fn = reflection::find<U::UFunction>(STR("/Script/Engine.Pawn:AddMovementInput"));
        auto* vector = fn ? reflection::field<U::FStructProperty>(fn,STR("WorldDirection")) : nullptr;
        auto* scale = fn ? reflection::field<U::FFloatProperty>(fn,STR("ScaleValue")) : nullptr;
        auto* force = fn ? reflection::field<U::FBoolProperty>(fn,STR("bForce")) : nullptr;
        if (!vector || !scale || !force || fn->GetNumParms()!=3 || fn->GetReturnProperty() ||
            fn->GetParmsSize()<29 || fn->GetParmsSize()>32 || !fn->HasAnyFunctionFlags(U::FUNC_Native) ||
            !base || !pawn->IsA(base) ||
            vector->GetOffset_Internal()!=0 || vector->GetSize()!=sizeof(Vec) ||
            vector->GetStruct().Get()!=reflection::find<U::UScriptStruct>(STR("/Script/CoreUObject.Vector")) ||
            scale->GetOffset_Internal()!=24 || force->GetOffset_Internal()!=28) return false;
        const auto pos = pawn->K2_GetActorLocation();
        crossing = Crossing{world,pawn,fn,{normal[0]*side,normal[1]*side,0.},{pos.X(),pos.Y(),pos.Z()},
                            std::chrono::steady_clock::now()+std::chrono::seconds(4)};
        return true;
    }

    TitleResult run(U::UWorld* world, std::string_view scope, std::string_view action)
    {
        const bool host = action.starts_with("host-");
        if (!host && !action.starts_with("guest-")) return reject("invalid_route_role");
        action.remove_prefix(host ? 5 : 6);
        const auto map = observation::world_package(world);
        constexpr std::string_view hub = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
        constexpr std::string_view roads = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
        if (map != dock && map != hub && map != roads) return reject("route_other_world");
        const auto stock = observation::observe(world, host ? observation::Seat::host : observation::Seat::guest, map, false);
        if (!stock || stock->pawns.empty()) return reject("route_loading");
        auto* pawn = stock->pawns.front().actor;
        if (!reflection::live_actor(pawn, world)) return reject("route_no_pawn");
        auto* save = object_field(pawn, STR("Save"));
        U::AActor* peer{};
        U::UObject* peer_save{};
        if (host)
        {
            const auto session = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
            if (!session || session->scope != scope || !session->roster) return reject("route_party_not_bound");
            const auto members = silverfish::native_host_guest_save::live_guests(*session->roster, save, scope);
            if (members.size() != 1 || !reflection::live_actor(members.front().pawn, world)) return reject("route_party_not_bound");
            peer = members.front().pawn;
            peer_save = members.front().save;
        }
        else
        {
            const auto visit = silverfish::native_guest_join::ordinary_visit(*stock);
            if (!visit || visit->scope != scope || visit->save != save) return reject("route_guest_not_bound");
        }
        static std::string message;
        if (map == dock && action.starts_with("dock-"))
        {
            const board::Seat seat{world,stock->controller,pawn};
            auto* controller = stock->controller;
            board::ObjectArray stack(controller, STR("MenuStack"));
            if (stack.size()<0 || stack.size()>16) return reject("dock_stack");
            auto* menu = stack.at(stack.size()-1);
            constexpr auto inventory = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C");
            if (action == "dock-close")
            {
                if (!stack.size()) return {true,false,"closed"};
                if ((!reflection::exact(menu,inventory) && !reflection::exact(menu,board::stock_dialogue_menu)) ||
                    !board::stock_board_widget_owner(seat,menu)) return reject("dock_unrelated_menu");
                auto* close = stock_action(controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"),1,1);
                auto* result = close ? reflection::field<U::FBoolProperty>(close,STR("Success")) : nullptr;
                if (!result || result->GetOffset_Internal() || !result->HasAllPropertyFlags(U::CPF_Parm|U::CPF_OutParm))
                    return reject("dock_close_schema");
                bool ok{};
                controller->ProcessEvent(close,&ok);
                return {true,true,ok ? "closed" : "busy"};
            }
            if (action == "dock-inventory" && stack.size()==0)
            {
                constexpr auto screen = inventory;
                auto* widget = reflection::find<U::UClass>(STR("/Script/UMG.UserWidget"));
                auto* type = reflection::find<U::UClass>(screen);
                auto* fn = reflection::find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:OpenMenu"));
                auto* input = fn ? reflection::field<U::FClassProperty>(fn, STR("MenuClass")) : nullptr;
                auto* output = fn ? reflection::field<U::FObjectProperty>(fn, STR("CreatedMenu")) : nullptr;
                if (!widget || !type || !type->IsChildOf(widget) || !fn || fn->GetOuterPrivate() != controller->GetClassPrivate() ||
                    fn->GetNumParms() != 2 || fn->GetParmsSize() != 2 * sizeof(void*) || fn->GetReturnProperty() ||
                    !input || input->GetMetaClass().Get() != widget || input->GetOffset_Internal() ||
                    !input->HasAnyPropertyFlags(U::CPF_Parm) || input->HasAnyPropertyFlags(U::CPF_OutParm) ||
                    !output || output->GetPropertyClass().Get() != widget || output->GetOffset_Internal() != sizeof(void*) ||
                    !output->HasAnyPropertyFlags(U::CPF_OutParm)) return reject("inventory_schema");
                std::array<U::UObject*, 2> args{type, nullptr};
                controller->ProcessEvent(fn, args.data());

                return {true,true,"inventory"};
            }
            if (action == "dock-drop" || action == "dock-count")
            {
                auto* schema = reflection::find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct"));
                auto* klass = schema ? reflection::field<U::FClassProperty>(schema,STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81")) : nullptr;
                if (!klass) return reject("dock_item_schema");
                const auto type = [&](void* row){return klass->GetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(row));};
                int count = 0;
                for (auto key : {STR("PlayerEquipment"), STR("PlayerBackpack")})
                {
                    auto* array = reflection::member<U::FArrayProperty>(save,key);
                    auto* row = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
                    if (!row || row->GetStruct().Get()!=schema) return reject("dock_inventory_schema");
                    U::FScriptArrayHelper entries(array,array->ContainerPtrToValuePtr<void>(save));
                    if (entries.Num()<0 || entries.Num()>500) return reject("dock_inventory_size");
                    for (int i=0;i<entries.Num();++i) if (type(entries.GetRawPtr(i))) ++count;
                }
                message = std::to_string(count);
                if (!count || action == "dock-count") return {true,false,message};
                if (!reflection::exact(menu,inventory) || !board::stock_board_widget_owner(seat,menu))
                    return reject("dock_inventory_missing");
                auto* manager = object_field(menu,STR("ItemManager"));
                auto* pack = object_field(menu,STR("BackpackPanel"));
                if (!reflection::exact(manager,STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C")) ||
                    !reflection::live(pack) || object_field(manager,STR("ParentScreen"))!=menu) return reject("dock_manager");
                board::ObjectArray cards(pack,STR("Cards")), slots(manager,STR("EquipSlots"));
                if (cards.size()<0 || cards.size()>500 || slots.size()<0 || slots.size()>16) return reject("dock_card_count");
                constexpr auto card_type = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
                for (int i=0;i<cards.size()+slots.size();++i)
                {
                    auto* panel = i<cards.size() ? pack : slots.at(i-cards.size());
                    if (!reflection::live(panel)) continue;
                    auto* card = panel==pack ? cards.at(i) : object_field(panel, STR("ItemCard"));
                    if (!reflection::exact(card,card_type) || object_field(card,STR("ItemManager"))!=manager ||
                        object_field(card,STR("InventoryWidget"))!=panel) continue;
                    auto* item = reflection::member<U::FStructProperty>(card,STR("Item"));
                    if (!item || item->GetStruct().Get()!=schema) continue;
                    auto* current = type(item->ContainerPtrToValuePtr<void>(card));
                    if (!reflection::live(current)) continue;
                    auto* open = stock_action(manager,STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:OpenContextMenu"),1,sizeof(void*));
                    auto* input = open ? reflection::field<U::FObjectProperty>(open,STR("ItemCard")) : nullptr;
                    auto* drop = stock_action(manager,STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:ActionDrop"),0,0);
                    if (!input || input->GetOffset_Internal() || input->GetPropertyClass().Get()!=card->GetClassPrivate() ||
                        !input->HasAnyPropertyFlags(U::CPF_Parm) || !drop) return reject("dock_drop_schema");
                    message += "-" + RC::to_utf8_string(current->GetName());
                    manager->ProcessEvent(open,&card);
                    auto* context = object_field(manager,STR("ItemContextMenu"));
                    if (!reflection::exact(context,STR("/Game/Classes/GUI/New/Components/ItemContextMenu.ItemContextMenu_C")) ||
                        object_field(context,STR("Item Card"))!=card || object_field(context,STR("ItemManager"))!=manager ||
                        reflection::read_bool(context,STR("/Script/UMG.Widget:IsVisible"))!=true) return reject("dock_context");
                    manager->ProcessEvent(drop,nullptr);
                    return {true,true,message};
                }
                return reject("dock_no_cards");
            }
            if (!host) return reject("dock_host_required");
            auto* boat = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.NPC_BoatMan_C_1"));
            if (!reflection::live_actor(boat,world) || !reflection::exact(boat,STR("/Game/Classes/NPCs/NPC_Characters/NPC_BoatMan.NPC_BoatMan_C")))
                return reject("dock_no_boatman");
            const auto origin = boat->K2_GetActorLocation();
            Vec point{origin.X(),origin.Y(),origin.Z()};
            if (action.starts_with("dock-approach") && !stack.size())
            {
                int angle = action.back()-'0';
                if (angle < 0 || angle > 7 || !approach(pawn,point,122,angle)) return reject("dock_position");
                return {true,true,"near"};
            }
            if (!reflection::exact(menu,board::stock_dialogue_menu) || object_field(menu, STR("Speaking_NPC"))!=boat ||
                !board::stock_board_widget_owner(seat,menu)) return reject("dock_no_dialogue");
            auto* responses = object_field(menu, STR("VerticalBox_PlayerResponces"));
            if (!reflection::exact(responses, STR("/Script/UMG.VerticalBox"))) return reject("dock_responses_unavailable");
            reflection::Call count{responses, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
            reflection::Call child{responses, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
            auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
            if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
                !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true))
                return reject("dock_response_panel_schema");
            count.invoke(responses);
            const int size = length->GetPropertyValueInContainer(count.data.data());
            if (size < 0 || size>16) return reject("dock_choice_count");
            if (!size && action=="dock-next")
            {
                auto* button = object_field(menu,STR("ContinueButton"));
                auto* next = stock_action(menu,STR("/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C:"
                    "BndEvt__Dialogue_Widget_ContinueButton_K2Node_ComponentBoundEvent_0_OnButtonReleasedEvent__DelegateSignature"),0,0);
                if (!next || !reflection::live(button) ||
                    reflection::read_bool(button,STR("/Script/UMG.Widget:IsVisible"))!=true) return reject("dock_no_continue");
                menu->ProcessEvent(next,nullptr);
                return {true,true,"advanced"};
            }
            auto* schema = reflection::find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/DialogueResponce_Struct.DialogueResponce_Struct"));
            auto* handle = reflection::find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
            auto* pings = reflection::field<U::FArrayProperty>(schema, STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"));
            auto* signal = pings ? U::CastField<U::FStrProperty>(pings->GetInner()) : nullptr;
            auto* next = reflection::field<U::FStructProperty>(schema, STR("NextConvo_8_59FA977C44DA6739371CD9992F385F4F"));
            auto* row = reflection::field<U::FNameProperty>(handle, STR("RowName"));
            if (!schema || !handle || !signal || !next || next->GetStruct().Get() != handle || !row)
                return reject("dock_response_schema");
            U::UObject* selected{};
            message = "choices";
            for (int i=0;i<size;++i)
            {
                child.copy_at(0,i);
                child.invoke(responses);
                auto* option = child.output(8);
                if (!reflection::exact(option,board::stock_dialogue_response) || object_field(option,STR("ParentWidget_Ref"))!=menu)
                    return reject("dock_response_owner");
                auto* entry = reflection::member<U::FStructProperty>(option,STR("Entry"));
                if (!entry || entry->GetStruct().Get()!=schema) return reject("dock_response_entry");
                const auto* data = entry->ContainerPtrToValuePtr<void>(option);
                auto key = RC::to_utf8_string(row->GetPropertyValueInContainer(next->ContainerPtrToValuePtr<void>(data)).ToString());
                U::FScriptArrayHelper signals(pings,pings->ContainerPtrToValuePtr<void>(data));
                if (signals.Num()<0 || signals.Num()>12) return reject("dock_response_signals");
                for (int j=0;j<signals.Num();++j)
                    if (std::wstring_view{*signal->GetPropertyValue(signals.GetRawPtr(j))} == STR("Ping_CheckContraband"))
                        key = "check";
                message += "-" + key;
                if ((action=="dock-confirm" && key=="check") ||
                    (action=="dock-leave" && key=="BoatMna_Leave") ||
                    (action=="dock-root" && key=="BoatMan_Root"))
                {
                    if (selected) return reject("dock_ambiguous");
                    selected=option;
                }
            }
            if (!selected) return {true,false,message};
            auto* click = board::stock_board_button(selected,board::stock_dialogue_click);
            if (!click) return reject("dock_no_button");
            message = "pressed-" + std::string(action);
            selected->ProcessEvent(click,nullptr);
            return {true,true,message};
        }
        if (action == "journal")
        {
            auto* schema = reflection::find<U::UScriptStruct>(board::stock_board_quest_schema);
            const auto row = board::stock_board_active_quest(save, schema, STR("Jmr_CrossRoads"));
            if (!row) return reject("journal_schema_unavailable");
            if (!*row) return {true, false, "inactive"};
            auto* step = reflection::field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
            auto* final = reflection::field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
            if (!step || !final) return reject("journal_step_unavailable");
            message = std::format("{}/{}",step->GetPropertyValueInContainer(*row),final->GetPropertyValueInContainer(*row));
            return {true,false,message};
        }
        if (map == hub && action.starts_with("board-"))
        {
            auto* actor = silverfish::stock_board_contract::resolve_board(world, board::stock_board_actor);
            if (!reflection::live_actor(actor,world)) return reject("board_unavailable");
            auto* box = object_field(actor, STR("Box"));
            if (host && action == "board-approach")
            {
                auto center = vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
                if (!center || !approach(peer,*center,122,2) || !approach(pawn,*center,245,4))
                    return reject("board_position");
                return {true,true,"positioned"};
            }
            if (host) return reject("guest_board_required");
            const auto visit = silverfish::native_guest_join::ordinary_visit(*stock);
            if (!visit) return reject("board_visit_unavailable");
            if (action == "board-open")
            {
                static std::uint64_t presses = 800;
                const door::Seat seat{world,stock->driver,stock->server_connection,stock->controller,pawn,save};
                door_input::ResidentPress press{};
                press.sequence = ++presses;
                press.pawn = pawn;
                press.component = box;
                std::string open, shop;
                publish_resident_stock_presses(seat,*stock,*visit,open,shop,&press);
                if (open.empty() || !silverfish::local_bridge::queue_input(std::move(open))) return reject("board_press_not_sent");
                return {true,true,"requested"};
            }
            const board::Seat current{world,stock->controller,pawn};
            if (action == "board-close")
            {
                if (!board::stock_board_widget(current,actor)) return {true,false,"closed"};
                auto* close = reflection::find<U::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"));
                if (!close || close->GetOuterPrivate() != stock->controller->GetClassPrivate() ||
                    close->GetParmsSize()!=1 || close->GetNumParms()!=1) return reject("close_schema");
                bool ok{};
                stock->controller->ProcessEvent(close,&ok);
                return {true,true,ok ? "closed" : "busy"};
            }
            if (action == "board-accept" || action == "board-redeem")
            {
                message = board::stock_board_click(current,actor,action=="board-redeem","Jmr_CrossRoads",true);
                message.resize(message.find('\t') == message.npos ? message.size() : message.find('\t'));
                return {true,true,message};
            }
        }
        if (map == roads && action.starts_with("objective-"))
        {
            if (action=="objective-prepare")
            {
                auto* member = host ? peer : pawn;
                auto* profile = host ? peer_save : save;
                if (!reflection::live(profile) || (host && profile==save)) return reject("profile_unavailable");
                return encounter_slot(member,profile,true,host);
            }
            auto* target = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.SignalJammer_BP_C_1"));
            if (!reflection::live_actor(target,world)) return {true,false,"absent"};
            const auto p = target->K2_GetActorLocation();
            if (action == "objective-approach" && host)
            {
                const Vec center{p.X(),p.Y(),p.Z()};
                if (!approach(peer,center,405,0) || !approach(pawn,center,245,4)) return reject("objective_position");
                return {true,true,"positioned"};
            }
            if (action == "objective-input" && !host)
            {
                auto* held = object_field(pawn, STR("EquipedItem"));
                if (!reflection::exact(held,encounter_path)) return reject("encounter_equip_pending");
                auto id = silverfish::native_guest_item::local_equipped_identity(pawn,held);
                if (id.empty()) return reject("missing_identity");
                const auto shot = weapon_input::press_ordinary_fixture(pawn,save,id,target);
                if (!shot.accepted) return reject(shot.message);
                message = std::format("input|{}|{}|{}",shot.before,shot.after,shot.projectile_births);
                return {true,true,message};
            }
            if (action == "objective-read")
            {
                auto hidden = reflection::flag(target,STR("bHidden"));
                if (!hidden) return reject("objective_visibility_unavailable");
                message = std::format("{}|{}|{:.0f},{:.0f},{:.0f}",int(*hidden),int(target->GetActorEnableCollision()),p.X(),p.Y(),p.Z());
                return {true,false,message};
            }
        }
        // Private endgame setup on a disposable pair. Keep cash unchanged, and
        // let the ordinary wallet update the guest before talking to the Boatman.
        if (host && map == dock && action == "settle-debt")
        {
            wallets::detail::Flags flags;
            if (!flags.bind(save)) return reject("route_wallet_not_ready");
            const auto cash = flags.read(wallets::detail::cash_name());
            if (!wallets::detail::write_flags(flags, cash, cash.value_or(0), 0).empty())
                return reject("route_settlement_failed");
            return {true, true, "settled"};
        }
        if (action == "status")
        {
            const auto money = wallets::Wallet::read_balances(save);
            if (!money) return reject("route_wallet_not_ready");
            static std::string result;
            result = std::format("{}|{}|{}", map, money->cash, money->debt);
            return {true, false, result};
        }
        if (action == "distance" && peer)
        {
            const auto p = pawn->K2_GetActorLocation(), q = peer->K2_GetActorLocation();
            static std::string result;
            result = std::to_string(int(std::hypot(p.X()-q.X(), p.Y()-q.Y(), p.Z()-q.Z())));
            return {true, false, result};
        }
        if ((action == "ending" || action == "continue") && map == dock)
        {
            auto* type = reflection::find<U::UClass>(STR("/Game/Classes/GUI/Ending_EscapeZone_Screen_Widget.Ending_EscapeZone_Screen_Widget_C"));
            U::UObject* visible{};
            if (type) U::UObjectGlobals::ForEachUObject([&](U::UObject* value, int, int) {
                if (reflection::live(value) && value->IsA(type) && !value->HasAnyFlags(U::RF_ClassDefaultObject) &&
                    reflection::read_bool(value, STR("/Script/UMG.Widget:IsInViewport")) == true)
                    visible = value;
                return RC::LoopAction::Continue;
            });
            if (action == "continue")
            {
                if (!visible || visible->GetWorld() != world) return reject("no_visible_ending");
                auto* next = stock_action(visible, STR("/Game/Classes/GUI/Ending_EscapeZone_Screen_Widget.Ending_EscapeZone_Screen_Widget_C:"
                    "BndEvt__GameOver_RespawnPenalties_Widget_Button_Continue_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"), 0, 0);
                if (!next) return reject("ending_continue_schema");
                visible->ProcessEvent(next, nullptr);
                return {true, true, "pressed"};
            }
            return {true, false, visible ? "escaped" : "in-zone"};
        }
        const bool cross = action.starts_with("enter-");
        const bool check = action.starts_with("check-");
        if ((!cross && !check && !action.starts_with("stage-") && !action.starts_with("guest-")) || !host) return reject("invalid_route_action");
        const bool partner = action.starts_with("guest-");
        if (partner) pawn = peer;
        const auto destination = action.substr(6);
        const auto* index = map == dock && destination == "hub" ? STR("1") :
            map == hub && destination == "dock" ? STR("213") :
            map == hub && destination == "roads" ? STR("1") :
            map == roads && destination == "hub" ? STR("2") : nullptr;
        if (!index) return reject("route_wrong_source");
        const auto root = world->GetPathName() + STR(":PersistentLevel.");
        auto* exit = reflection::find<U::AActor>((root + STR("Level_Exit_BP_C_") + index).c_str());
        auto* spawn = reflection::find<U::AActor>((root + STR("LevelExit_Spawn_BP_C_") + index).c_str());
        if (!reflection::live_actor(exit, world) || !reflection::live_actor(spawn, world)) return reject("route_no_exit");
        auto* box = object_field(exit, STR("Box"));
        auto* arrow = object_field(spawn, STR("Arrow"));
        const auto* loc = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        auto center = vector(box, loc), anchor = vector(arrow, loc);
        auto extent = vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        auto forward = vector(box, STR("/Script/Engine.SceneComponent:GetForwardVector"));
        auto right = vector(box, STR("/Script/Engine.SceneComponent:GetRightVector"));
        if (!center || !anchor || !extent || !forward || !right) return reject("route_geometry");
        const bool along = (*extent)[0] <= (*extent)[1];
        const auto& normal = along ? *forward : *right;
        const auto& tangent = along ? *right : *forward;
        const auto side = [&](const Vec& axis) {
            return ((*anchor)[0]-(*center)[0])*axis[0] + ((*anchor)[1]-(*center)[1])*axis[1];
        };
        const auto depth = (*extent)[along ? 0 : 1], width = (*extent)[along ? 1 : 0];
        if (depth < 1 || width < 50 || (*extent)[2] < 30) return reject("route_bad_extent");
        if (check)
        {
            const auto p = pawn->K2_GetActorLocation();
            const double signed_distance = (p.X()-(*center)[0])*normal[0] + (p.Y()-(*center)[1])*normal[1];
            // Positive on the approach side of the exit, negative past its centre.
            message = std::to_string(int(side(normal) < 0 ? -signed_distance : signed_distance));
            return {true, false, message};
        }
        if (cross) return walk(world,pawn,normal,side(normal)<0 ? 1. : -1.)
            ? TitleResult{true,true,"walking"} : reject("route_walk_schema");
        const double offset = (side(normal) < 0 ? -1 : 1) * (depth + 210.);
        const auto z =
            std::clamp((*anchor)[2], (*center)[2]-(*extent)[2]+30, (*center)[2]+(*extent)[2]-30);
        for (double lane : {0., 125., -125.})
        {
            const auto across = std::clamp(side(tangent) + (partner ? -220. : 0.) + lane, 25.-width, width-25.);
            const U::FVector target{(*center)[0]+offset*normal[0]+across*tangent[0],
                                    (*center)[1]+offset*normal[1]+across*tangent[1], z};
            if (pawn->K2_TeleportTo(target, pawn->K2_GetActorRotation()))
            {
                auto* force = reflection::find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
                if (force && force->GetNumParms()==0 && force->GetParmsSize()==0 && force->HasAnyFunctionFlags(U::FUNC_Native))
                    pawn->ProcessEvent(force, nullptr);
                return {true, true, "positioned"};
            }
        }
        return reject("route_no_position");
    }
}
