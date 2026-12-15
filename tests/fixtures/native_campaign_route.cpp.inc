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
        // Synthetic empty-inventory branch on a disposable copy only. Do not
        // change debt, check results, scripting actors or either ending widget.
        if (action == "empty" && map == dock)
        {
            auto* equip = reflection::member<U::FArrayProperty>(save, STR("PlayerEquipment"));
            auto* pack = reflection::member<U::FArrayProperty>(save, STR("PlayerBackpack"));
            auto* row = equip ? U::CastField<U::FStructProperty>(equip->GetInner()) : nullptr;
            auto* item = pack ? U::CastField<U::FStructProperty>(pack->GetInner()) : nullptr;
            if (!row || !item || row->GetStruct().Get() != item->GetStruct().Get() ||
                row->GetStruct().Get() != reflection::find<U::UScriptStruct>(
                    STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct")))
                return reject("route_inventory_schema");
            U::FScriptArrayHelper slots(equip, equip->ContainerPtrToValuePtr<void>(save));
            U::FScriptArrayHelper bag(pack, pack->ContainerPtrToValuePtr<void>(save));
            if (slots.Num()>16 || bag.Num()>500) return reject("route_wrong_inventory");
            auto* blank = row->AllocateAndInitializeValue();
            if (!blank) return reject("route_blank_row_unavailable");
            for (int i=0; i<slots.Num(); ++i) row->CopyCompleteValue(slots.GetRawPtr(i), blank);
            row->DestroyAndFreeValue(blank);
            if (bag.Num()) bag.RemoveValues(0, bag.Num());
            return {true, true, "empty"};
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
        // Exercise the Boatman's final dialogue output, including the game's
        // contraband gate. Never call the ending controller or create a widget.
        if (action == "boat" && host && map == dock)
        {
            auto* lib = reflection::find<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C"));
            auto* fn = reflection::find<U::UFunction>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:GlobalPing"));
            auto* ping = fn ? reflection::field<U::FStrProperty>(fn, STR("Ping_ID")) : nullptr;
            auto* sender = fn ? reflection::field<U::FObjectProperty>(fn, STR("Sending_Actor")) : nullptr;
            auto* context = fn ? reflection::field<U::FObjectProperty>(fn, STR("__WorldContext")) : nullptr;
            if (!lib || !ping || !sender || !context || fn->GetNumParms()!=3 || fn->GetParmsSize()!=32 ||
                ping->GetOffset_Internal()!=0 || sender->GetOffset_Internal()!=16 || context->GetOffset_Internal()!=24)
                return reject("route_dialogue_unavailable");
            alignas(8) std::array<std::byte, 32> args{};
            ping->InitializeValue_InContainer(args.data());
            ping->SetPropertyValueInContainer(args.data(), U::FString{STR("Ping_CheckContraband")});
            sender->SetObjectPropertyValue(sender->ContainerPtrToValuePtr<void>(args.data()), pawn);
            context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(args.data()), pawn);
            lib->ProcessEvent(fn, args.data());
            ping->DestroyValue_InContainer(args.data());
            return {true, true, "boatman-check"};
        }
        const bool cross = action.starts_with("enter-");
        if ((!cross && !action.starts_with("stage-") && !action.starts_with("guest-")) || !host) return reject("invalid_route_action");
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
        const double offset = (side(normal) < 0 ? -1 : 1) * (cross ? std::max(0., depth - 135.) : depth + 210.);
        const auto z = cross ? pawn->K2_GetActorLocation().Z() :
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
                return {true, true, cross ? "entered" : "positioned"};
            }
        }
        return reject("route_no_position");
    }
}
