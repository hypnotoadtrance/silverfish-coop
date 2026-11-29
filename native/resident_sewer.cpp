#include "resident_sewer.hpp"

#include "borough_barter.hpp"
#include "content_paths.hpp"
#include "guest_item.hpp"
#include "guest_join.hpp"
#include "host_guest_save.hpp"
#include "host_resume.hpp"
#include "interaction_input.hpp"
#include "resident_party_view.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <format>
#include <optional>
#include <string>
#include <utility>

#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace silverfish::native_resident_sewer
{
    namespace
    {
        namespace e = weather_reflection;
        namespace U = RC::Unreal;
        namespace input_route = native_interaction_input;
        using Clock = std::chrono::steady_clock;
        constexpr auto dialogue_type = STR("/Game/Classes/GUI/Dialogue_Widget.Dialogue_Widget_C");
        constexpr auto response_type = STR("/Game/Classes/GUI/SubWidgets/PlayerResponce_Widget.PlayerResponce_Widget_C");
        constexpr auto trade_type = STR("/Game/Classes/GUI/Menu_Trade_Widget.Menu_Trade_Widget_C");
        constexpr auto post_type = STR("/Game/Classes/Actors/TradePost_BP.TradePost_BP_C");
        constexpr auto post_path = STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P.Cistern_P:PersistentLevel.TradePost_BP_C_1");
        constexpr auto dialogue_table = STR("/Game/Classes/Libraries/Tables_Dialogue/Dialogue_SewerThing_DT.Dialogue_SewerThing_DT");
        constexpr auto widget_type = STR("/Script/UMG.UserWidget");
        constexpr auto panel_type = STR("/Script/UMG.PanelWidget");
        constexpr auto player_controller_type = STR("/Script/Engine.PlayerController");
        constexpr auto button_type = STR("/Script/UMG.Button");
        constexpr auto text_type = STR("/Script/UMG.TextBlock");
        constexpr int offers_count = 26;

        struct Menu
        {
            U::FWeakObjectPtr pawn, controller, screen;
            std::uint64_t displayed{};
        };
        Menu menu;
        U::FWeakObjectPtr purchaser;
        std::uint64_t pending_purchase{};
        struct Lease
        {
            U::FWeakObjectPtr pawn, save;
            std::string visit, owner;
            Clock::time_point expires;
            bool shopping{};
        };
        struct Receipt
        {
            U::FWeakObjectPtr pawn, save;
            std::string visit, owner, operation, verb, ordinal, reply;
        };
        U::FWeakObjectPtr host_world, host_save;
        std::deque<Lease> leases;
        std::deque<Receipt> receipts;

        template <typename T> std::optional<T> number(std::string_view text)
        {
            T value{};
            const auto* const end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, value);
            if (result.ec != std::errc{} || result.ptr != end) return {};
            return value;
        }

        bool token(std::string_view text)
        {
            return text.size() == 32 && text != std::string_view{"00000000000000000000000000000000"} &&
                std::ranges::all_of(text, [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        std::vector<std::string_view> split(std::string_view text, char delimiter, std::size_t limit)
        {
            std::vector<std::string_view> fields;
            while (!text.empty() && fields.size() < limit)
            {
                const auto end = text.find(delimiter);
                fields.push_back(text.substr(0, end));
                if (end == text.npos) return fields;
                text.remove_prefix(end + 1);
            }
            return text.empty() ? fields : std::vector<std::string_view>{};
        }

        U::UObject* top(U::UObject* controller)
        {
            auto* stack = e::member<U::FArrayProperty>(controller, STR("MenuStack"));
            auto* item = stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr;
            if (!item || item->GetPropertyClass().Get() != e::find<U::UClass>(widget_type)) return nullptr;
            U::FScriptArrayHelper items(stack, stack->ContainerPtrToValuePtr<void>(controller));
            return items.Num() > 0 && items.Num() <= 16 ? item->GetObjectPropertyValue(items.GetRawPtr(items.Num() - 1)) : nullptr;
        }

        U::UFunction* script(U::UObject* owner, const U::TCHAR* name, int count, int bytes)
        {
            auto* fn = e::live(owner) ? owner->GetClassPrivate()->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find}) : nullptr;
            return fn && fn->GetOuterPrivate() == owner->GetClassPrivate() && fn->GetNumParms() == count &&
                fn->GetParmsSize() == bytes && !fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? fn : nullptr;
        }

        bool enabled(U::UObject* widget, bool value)
        {
            e::Call call{widget, STR("/Script/UMG.Widget:SetIsEnabled"), 1, 1};
            if (!call.set_bool(STR("bInIsEnabled"), 0, value)) return false;
            call.invoke(widget);
            return true;
        }

        bool set_text(U::UObject* block, const U::FText& text)
        {
            const auto bytes = U::FText::StaticSize();
            if (bytes <= 0 || bytes > U::FText::MaxStorageSize || !e::exact(block, text_type)) return false;
            e::Call call{block, STR("/Script/UMG.TextBlock:SetText"), 1, static_cast<std::size_t>(bytes)};
            if (!call.param<U::FTextProperty>(STR("InText"), 0, bytes)) return false;
            text.CopyBorrowedTo(call.data.data());
            call.invoke(block);
            return true;
        }

        U::UClass* widget_class(const U::TCHAR* path)
        {
            if (auto* type = e::find<U::UClass>(path)) return type;
            auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            if (!e::exact(registry, STR("/Script/AssetRegistry.AssetRegistryImpl"))) return nullptr;
            auto name = RC::StringType{path};
            name.resize(name.size() - 2);
            auto asset = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(U::FName{name.c_str(), U::FNAME_Add});
            if (!asset.PackageName().IsNone()) U::UAssetRegistryHelpers::GetAsset(asset);
            return e::find<U::UClass>(path);
        }

        U::UObject* create(U::UObject* pawn, U::UObject* controller, const U::TCHAR* path)
        {
            auto* library = e::find(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
            auto* type = widget_class(path);
            e::Call call{library, STR("/Script/UMG.WidgetBlueprintLibrary:Create"), 4, 4 * sizeof(void*), true};
            auto* kind = call.param<U::FClassProperty>(STR("WidgetType"), sizeof(void*), sizeof(void*));
            if (!type || !kind || kind->GetMetaClass().Get() != e::find<U::UClass>(widget_type) ||
                !call.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
                !call.object(STR("OwningPlayer"), 2 * sizeof(void*), player_controller_type) ||
                !call.object(STR("ReturnValue"), 3 * sizeof(void*), widget_type, true)) return nullptr;
            call.copy_at(0, pawn);
            call.copy_at(sizeof(void*), type);
            call.copy_at(2 * sizeof(void*), controller);
            call.invoke(library);
            auto* widget = call.output(3 * sizeof(void*));
            e::Call owning{widget, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
            if (!e::exact(widget, path) || !owning.object(STR("ReturnValue"), 0, player_controller_type, true)) return nullptr;
            owning.invoke(widget);
            return owning.output(0) == controller ? widget : nullptr;
        }

        bool mount(U::UObject* pawn, U::UObject* controller, U::UObject* widget)
        {
            auto* stack = e::member<U::FArrayProperty>(controller, STR("MenuStack"));
            if (!stack || U::FScriptArrayHelper(stack, stack->ContainerPtrToValuePtr<void>(controller)).Num() ||
                !e::live(widget) || !enabled(widget, false)) return false;
            auto* add = script(controller, STR("AddMenu"), 1, sizeof(void*));
            auto* item = e::field<U::FObjectProperty>(add, STR("Menu"));
            if (!item || item->GetOffset_Internal() != 0 || item->GetPropertyClass().Get() != e::find<U::UClass>(widget_type))
                return false;
            menu = {pawn, controller, widget};
            controller->ProcessEvent(add, &widget);
            return top(controller) == widget;
        }

        bool dismiss()
        {
            auto* widget = menu.screen.Get();
            auto* controller = menu.controller.Get();
            if (widget && top(controller) == widget)
            {
                auto* close = script(controller, STR("CloseMenu"), 1, 1);
                auto* success = e::field<U::FBoolProperty>(close, STR("Success"));
                if (!success || success->GetOffset_Internal() != 0) return false;
                bool result{};
                controller->ProcessEvent(close, &result);
                if (top(controller) == widget) return false;
            }
            menu = {};
            return true;
        }

        std::vector<U::UObject*> children(U::UObject* panel, int maximum)
        {
            auto* base = e::find<U::UClass>(panel_type);
            if (!e::live(panel) || !base || !panel->IsA(base)) return {};
            e::Call count{panel, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
            auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
            e::Call child{panel, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
            if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
                !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true)) return {};
            count.invoke(panel);
            const int total = length->GetPropertyValueInContainer(count.data.data());
            if (total < 0 || total > maximum) return {};
            std::vector<U::UObject*> result;
            for (int index = 0; index < total; ++index)
            {
                child.copy_at(0, index);
                child.invoke(panel);
                auto* choice = child.output(8);
                if (!e::live(choice)) return {};
                result.push_back(choice);
            }
            return result;
        }

        bool draw_dialogue(U::UObject* pawn, U::UObject* controller, bool first, std::uint64_t serial)
        {
            auto* table = e::find<U::UDataTable>(dialogue_table);
            auto* schema = table ? table->GetRowStruct().Get() : nullptr;
            auto* lines = e::field<U::FArrayProperty>(schema, STR("NPC_Dialogue_3_CE4B2EF741973F79EF3C89BB03B96687"));
            auto* choices = e::field<U::FArrayProperty>(schema, STR("PlayerResponces_6_DA452ED342AF8EEEC7BD299C134AF0F3"));
            auto* line_type = lines ? U::CastField<U::FStructProperty>(lines->GetInner()) : nullptr;
            auto* response = choices ? U::CastField<U::FStructProperty>(choices->GetInner()) : nullptr;
            auto* line_text = line_type ? e::field<U::FTextProperty>(line_type->GetStruct().Get(),
                STR("TextContent_5_E96526B44216FB838D11F08D14CD50BA")) : nullptr;
            auto* choice_text = response ? e::field<U::FTextProperty>(response->GetStruct().Get(),
                STR("TextContent_2_891360234FC305CA4D09FE9EA69C8936")) : nullptr;
            auto* pings = response ? e::field<U::FArrayProperty>(response->GetStruct().Get(),
                STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD")) : nullptr;
            auto* ping = pings ? U::CastField<U::FNameProperty>(pings->GetInner()) : nullptr;
            auto* row = table ? table->FindRowUnchecked(U::FName{first ? STR("FirstMeet") : STR("Greet"), U::FNAME_Find}) : nullptr;
            if (!line_text || !choice_text || !row || !ping) return false;
            U::FScriptArrayHelper authored_lines(lines, lines->ContainerPtrToValuePtr<void>(row));
            U::FScriptArrayHelper authored_choices(choices, choices->ContainerPtrToValuePtr<void>(row));
            if (authored_lines.Num() != (first ? 3 : 1) || authored_choices.Num() != 2) return false;
            std::wstring text;
            for (int index = 0; index < authored_lines.Num(); ++index)
            {
                const auto line = line_text->GetPropertyValue(line_text->ContainerPtrToValuePtr<void>(
                    authored_lines.GetRawPtr(index))).ToString();
                if (line.empty() || line.size() > 600) return false;
                if (!text.empty()) text.append(L"\n\n");
                text.append(line);
            }
            for (int index = 0; index < authored_choices.Num(); ++index)
            {
                U::FScriptArrayHelper effects(pings, pings->ContainerPtrToValuePtr<void>(authored_choices.GetRawPtr(index)));
                if (effects.Num() != (index == 0 ? 1 : 0) ||
                    (index == 0 && ping->GetPropertyValue(effects.GetRawPtr()).ToString() != STR("Trade_Sewer"))) return false;
            }

            if (!dismiss()) return false;
            auto* widget = create(pawn, controller, dialogue_type);
            if (!mount(pawn, controller, widget)) return false;
            auto* panel = e::object_field(widget, STR("VerticalBox_PlayerResponces"));
            auto* player_choices = e::member<U::FArrayProperty>(widget, STR("Player Responces"));
            auto* choice_row = player_choices ? U::CastField<U::FStructProperty>(player_choices->GetInner()) : nullptr;
            auto* display = script(widget, STR("Display_Responces"), 0, 0);
            auto* continued = e::object_field(widget, STR("ContinueButton"));
            e::Call hide{continued, STR("/Script/UMG.Widget:SetVisibility"), 1, 1};
            auto* visibility = hide.param<U::FEnumProperty>(STR("InVisibility"), 0, 1);
            if (!choice_row || choice_row->GetStruct().Get() != response->GetStruct().Get() || !display ||
                !e::invoke_empty(panel, STR("/Script/UMG.PanelWidget:ClearChildren")) || !visibility ||
                !set_text(e::object_field(widget, STR("TextBlock_NpcName")), U::FText{STR("Sewer Thing")}) ||
                !set_text(e::object_field(widget, STR("TextBlock_CurrentLine")), U::FText{text.c_str()})) return false;
            U::FScriptArrayHelper displayed(player_choices, player_choices->ContainerPtrToValuePtr<void>(widget));
            displayed.EmptyValues();
            for (int index = 0; index < 2; ++index)
            {
                auto* blank = displayed.GetRawPtr(displayed.AddValue());
                choice_text->CopyCompleteValue(choice_text->ContainerPtrToValuePtr<void>(blank),
                    choice_text->ContainerPtrToValuePtr<void>(authored_choices.GetRawPtr(index)));
            }
            hide.copy_at(0, std::uint8_t{1});
            hide.invoke(continued);
            widget->ProcessEvent(display, nullptr);
            const auto cards = children(panel, 2);
            return cards.size() == 2 && e::exact(cards[0], response_type) && e::exact(cards[1], response_type) &&
                input_route::bind_resident_sewer_menu(pawn, serial, widget, true, cards) && enabled(widget, true);
        }

        bool draw_trade(U::UWorld* world, U::UObject* pawn, U::UObject* controller,
            std::uint64_t serial, std::string_view mask)
        {
            if (mask.size() != offers_count || !std::ranges::all_of(mask, [](char bit) { return bit == '0' || bit == '1'; }))
                return false;
            auto* post = e::find(post_path);
            auto* source = e::member<U::FStructProperty>(post, STR("ShopInv"));
            if (!e::exact(post, post_type) || post->GetWorld() != world || !source || !dismiss()) return false;
            auto* widget = create(pawn, controller, trade_type);
            auto* stock = e::member<U::FStructProperty>(widget, STR("TradeInventory"));
            auto* refresh = script(widget, STR("RefreshInventoryList"), 0, 0);
            if (!stock || stock->GetStruct().Get() != source->GetStruct().Get() || !refresh ||
                e::object_field(widget, STR("Shop"))) return false;
            stock->CopyCompleteValue(stock->ContainerPtrToValuePtr<void>(widget), source->ContainerPtrToValuePtr<void>(post));
            if (!mount(pawn, controller, widget) || e::object_field(widget, STR("Shop"))) return false;
            widget->ProcessEvent(refresh, nullptr);
            auto* panel = e::object_field(widget, STR("ScrollBox_Inventory"));
            std::array<U::UObject*, offers_count> cards{};
            std::array<bool, offers_count> seen{};
            for (auto* card : children(panel, offers_count))
            {
                const int ordinal = borough_barter::stock_sewer_offer_ordinal(card);
                auto* button = e::object_field(card, STR("Button_ConfirmTrade"));
                if (ordinal <= 0 || ordinal > offers_count || seen[ordinal - 1] || !e::exact(button, button_type) ||
                    !enabled(button, mask[ordinal - 1] == '1')) return false;
                seen[ordinal - 1] = true;
                if (mask[ordinal - 1] == '1') cards[ordinal - 1] = card;
            }
            for (int index = 0; index < offers_count; ++index)
                if (mask[index] == '1' && !seen[index]) return false;
            return input_route::bind_resident_sewer_menu(pawn, serial, widget, false, cards) && enabled(widget, true);
        }

        using Change = borough_barter::SewerInventoryChange;
        std::vector<Change> inventory_changes(std::string_view body)
        {
            std::vector<Change> result;
            if (body.empty() || body.size() > maximum_body || body.back() != '\n') return result;
            for (const auto line : split(body, '\n', 33))
            {
                const auto fields = split(line, '\t', 6);
                if (fields.size() != 6 || fields[0] != "change" || fields[1].size() != 32 ||
                    !content_paths::item_class(fields[2])) return {};
                borough_barter::NpcBarterGuid guid{};
                for (std::size_t index = 0; index < guid.size(); ++index)
                {
                    const auto part = fields[1].substr(index * 8, 8);
                    const auto parsed = std::from_chars(part.data(), part.data() + part.size(), guid[index], 16);
                    if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size()) return {};
                }
                const auto before = number<int>(fields[3]);
                const auto after = number<int>(fields[4]);
                if (!before || !after || *before < 0 || *after < 0 || (*after == 0) != (fields[5] == "-")) return {};
                result.push_back({guid, std::string{fields[2]}, *after ? std::string{fields[5]} : "", *before, *after});
            }
            return result;
        }

        std::string authority(U::UWorld* world, std::span<const std::string_view> fields)
        {
            const auto scope = fields[2], visit = fields[3], owner = fields[4], name = fields[5];
            const auto operation = fields[6], verb = fields[7], ordinal = fields[8];
            const auto observed = native_host_resume::observe_ordinary(world, std::nullopt);
            if (!observed || observed->phase != session_observation::Phase::hosting || observed->map != area ||
                observed->scope != scope || !observed->roster || !observed->connection ||
                observed->connection->pawns.empty() || !token(visit) || !token(operation))
                return "sewer_trade_refused_visit";
            auto* canonical = observed->connection->pawns.front().save;
            if (host_world.Get() != world || host_save.Get() != canonical)
            {
                host_world = world;
                host_save = canonical;
                leases.clear();
                receipts.clear();
            }
            const auto guests = native_host_guest_save::live_guests(*observed->roster, canonical, scope);
            const auto guest = std::ranges::find_if(guests, [&](const auto& actor) {
                return actor.character == owner && actor.pawn_name == name;
            });
            if (guest == guests.end() || native_resident_party_view::downed(world, guest->pawn))
                return "sewer_trade_refused_owner";

            const auto previous = std::ranges::find_if(receipts, [&](const auto& row) {
                return row.owner == owner && row.operation == operation;
            });
            if (previous != receipts.end())
                return previous->pawn.Get() == guest->pawn && previous->save.Get() == guest->save &&
                    previous->visit == visit && previous->verb == verb && previous->ordinal == ordinal
                    ? previous->reply : "sewer_trade_refused_operation_conflict";

            const auto now = Clock::now();
            std::erase_if(leases, [&](const auto& lease) {
                return !lease.pawn.Get() || !lease.save.Get() || lease.expires <= now || lease.visit != visit;
            });
            auto lease = std::ranges::find(leases, owner, &Lease::owner);
            std::string body;
            if (verb == "enter" && ordinal == "-")
            {
                const auto report = borough_barter::resident_sewer_enter(world, guest->pawn, guest->save, canonical);
                if (report != "first" && report != "repeat") return std::string{report};
                if (lease != leases.end()) leases.erase(lease);
                leases.push_back({guest->pawn, guest->save, std::string{visit}, std::string{owner},
                    now + std::chrono::seconds{90}});
                body = report;
            }
            else
            {
                if (lease == leases.end() || lease->pawn.Get() != guest->pawn || lease->save.Get() != guest->save)
                    return "sewer_trade_refused_dialogue_expired";
                if (verb == "catalog" && ordinal == "-")
                {
                    const auto catalog = borough_barter::resident_sewer_trade(world, guest->pawn, guest->save, canonical, 0);
                    if (!catalog.accepted) return std::string{catalog.status};
                    std::string mask;
                    for (const auto line : split(catalog.body, '\n', offers_count))
                    {
                        const auto row = split(line, '|', 11);
                        if (row.size() < 7 || (row[1] != "0" && row[1] != "1")) return "sewer_trade_refused_catalog";
                        mask.append(row[1]);
                    }
                    if (mask.size() != offers_count) return "sewer_trade_refused_catalog";
                    lease->shopping = true;
                    body = std::move(mask);
                }
                else if (verb == "offer" && lease->shopping)
                {
                    const auto index = number<int>(ordinal);
                    if (!index || *index < 1 || *index > offers_count) return "sewer_trade_refused_ordinal";
                    if (!native_host_guest_save::retain(*observed->roster, canonical, scope, owner, name).accepted)
                        return "sewer_trade_refused_inventory_retention";
                    const auto trade = borough_barter::resident_sewer_trade(world, guest->pawn, guest->save, canonical, *index);
                    if (!trade.accepted)
                    {
                        body = trade.status;
                        if (!trade.status.starts_with("mutation_unverified_")) return body;
                    }
                    else
                    {
                        body = "exchanged";
                        for (const auto& row : trade.changes)
                            std::format_to(std::back_inserter(body), "\nchange\t{:08X}{:08X}{:08X}{:08X}\t{}\t{}\t{}\t{}",
                                row.guid[0], row.guid[1], row.guid[2], row.guid[3], row.item_class, row.before,
                                row.after, row.row.empty() ? "-" : row.row);
                        lease->shopping = false;
                    }
                }
                else return "sewer_trade_refused_dialogue_choice";
            }
            if (receipts.size() >= 64) receipts.pop_front();
            receipts.push_back({guest->pawn, guest->save, std::string{visit}, std::string{owner},
                std::string{operation}, std::string{verb}, std::string{ordinal}, body});
            return body;
        }

        std::string_view view(U::UWorld* world, std::span<const std::string_view> fields, std::string_view body)
        {
            const auto session = fields[2], visit = fields[3], scope = fields[4], pawn = fields[5];
            const auto serial = number<std::uint64_t>(fields[6]);
            if (!serial || *serial == 0 || *serial >= (1ull << 53) ||
                !native_guest_join::ordinary_visit_matches(world, session, visit, area, scope))
                return "sewer_trade_refused_view_scope";
            const auto seat = native_guest_join::clock_seat(world, visit, area);
            if (!seat || !seat->pawn || !native_guest_item::inventory_bootstrap_ready(seat->save) ||
                RC::to_utf8_string(seat->pawn->GetFullName()) != pawn) return "sewer_trade_refused_view_scope";
            if (fields[1] == settlement_action)
            {
                const auto rows = inventory_changes(body);
                if (rows.empty() || purchaser.Get() != seat->pawn || pending_purchase != *serial)
                    return "sewer_trade_refused_view_receipt";
                const native_guest_item::InventoryBootstrapVisit owner{session, visit, area, scope, pawn};
                return native_guest_item::apply_ordinary_sewer_exchange(world, owner, rows);
            }
            const auto mode = fields[7];
            if (mode == "close") return dismiss() ? "closed" : "sewer_trade_refused_view_close";
            if (menu.displayed == *serial && menu.pawn.Get() == seat->pawn && menu.screen.Get() == top(seat->controller))
                return "shown";
            const bool shown = (mode == "first" || mode == "repeat")
                ? draw_dialogue(seat->pawn, seat->controller, mode == "first", *serial)
                : draw_trade(world, seat->pawn, seat->controller, *serial, mode);
            if (!shown)
            {
                dismiss();
                return "sewer_trade_refused_view_schema";
            }
            menu.displayed = *serial;
            return "shown";
        }
    }

    void publish_input(const session_observation::Snapshot& snapshot, std::string_view session,
        std::string_view visit, std::string_view scope, bool (*send)(std::string))
    {
        if (snapshot.map != area || snapshot.pawns.empty() || !send) return;
        const auto& pawn = snapshot.pawns.front();
        if (const auto event = input_route::peek_resident_sewer(pawn.actor))
        {
            const auto kind = event->kind == input_route::SewerInput::enter ? "enter" :
                event->kind == input_route::SewerInput::response ? "response" : "offer";
            if (send(std::format("native-resident-sewer-input\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                    session, visit, scope, pawn.name, event->sequence, kind, event->ordinal)) &&
                input_route::consume_resident_sewer(event->sequence) && event->kind == input_route::SewerInput::offer)
            {
                purchaser = pawn.actor;
                pending_purchase = event->sequence;
            }
        }
    }

    void clear_guest()
    {
        purchaser.Reset();
        pending_purchase = 0;
        (void)dismiss();
    }

    std::string dispatch(U::UWorld* world, std::span<const std::string_view> fields,
        std::string_view body, bool host)
    {
        std::string result;
        try
        {
            result = host ? authority(world, fields) : std::string{view(world, fields, body)};
        }
        catch (const std::exception&)
        {
            result = host && fields[7] == "offer" ? "mutation_unverified_sewer_trade_exception" :
                "sewer_trade_refused_native_exception";
        }
        return std::format("native-resident-sewer-reply\t{}\t{}\t{}\n", fields[0], fields[1], result);
    }
}
