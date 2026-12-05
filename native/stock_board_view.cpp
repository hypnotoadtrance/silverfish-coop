#include "stock_board_view.hpp"

#include "content_paths.hpp"
#include "guest_join.hpp"
#include "session_observation.hpp"
#include "stock_board_contract.hpp"
#include "stock_quest_journal.hpp"
#include "weather_reflection.hpp"

#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace
{
    namespace U = RC::Unreal;
    namespace engine = silverfish::weather_reflection;
    namespace guest = silverfish::native_guest_join;
    namespace observation = silverfish::session_observation;
    namespace board = silverfish::stock_board_contract;
    namespace journal = silverfish::native_stock_quest_journal;
    using Clock = std::chrono::steady_clock;
    using engine::field;
    using engine::find;
    using engine::member;
    using engine::exact;
    using engine::flag;
    using engine::live;
    using engine::object_field;
    constexpr auto log_type = STR("/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C");
    constexpr auto pawn_type = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_type = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto details_type = STR("/Game/Classes/GUI/SubWidgets/Quest_DetailsWindow_Widget.Quest_DetailsWindow_Widget_C");
    constexpr auto listed_type = STR("/Game/Classes/GUI/SubWidgets/Quest_Listed_Widget.Quest_Listed_Widget_C");
    constexpr auto turnin_type = STR("/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C");
    constexpr auto open_stock = STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C:Send_PowerSignal");
    constexpr auto add_quests = STR("/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C:Add_Contracts");
    constexpr auto validate_turnins = STR("/Game/Classes/Actors/BountyBoard_BP.BountyBoard_BP_C:TurnIn_Contracts");
    constexpr auto accept = STR("/Game/Classes/GUI/SubWidgets/Quest_DetailsWindow_Widget.Quest_DetailsWindow_Widget_C:AddQuest");
    constexpr auto accept_button = STR("/Game/Classes/GUI/SubWidgets/Quest_DetailsWindow_Widget.Quest_DetailsWindow_Widget_C:"
        "BndEvt__Quest_DetailsWindow_Widget_Button_Clear_Accept_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
    constexpr auto turnin = STR("/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C:TurnIn");
    constexpr auto setup_turnin = STR("/Game/Classes/GUI/SubWidgets/Quest_TurnIn_Widget.Quest_TurnIn_Widget_C:SetUp_Data");
    constexpr auto close_stock = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu");
    constexpr auto quest_schema = STR("/Game/Classes/Libraries/Structs/Quest_Struct.Quest_Struct");
    constexpr auto quest_table = STR("/Game/Classes/Libraries/DataTables/Quests_DT.Quests_DT");
    constexpr std::string_view open_command = "native-wire-board-stock-open";
    constexpr std::string_view result_command = "native-wire-board-stock-result";
    constexpr auto timeout = std::chrono::seconds{12};
    constexpr auto max_quests = 128;
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;
    constexpr auto stack_bound = 16;

    struct Selected
    {
        std::uint64_t sequence{};
        Clock::time_point expires;
        std::string id;
        bool redeem{}, sent{};
    };

    struct Screen
    {
        U::FWeakObjectPtr world, pawn, controller, driver, connection, save, board, menu;
        std::string visit, map, pawn_name, board_name;
        std::vector<U::FName> offers, turnins;
        std::optional<Selected> selection;
        Clock::time_point expires{};
        std::uint64_t opened{}, press{};
        unsigned validations{};
        bool host{}, visible{}, rendering{}, hidden{}, previous_enabled{};
        float previous_opacity{};
    };

    std::optional<Screen> current;
    U::FWeakObjectPtr retired_widget;
    std::uint64_t last_sequence{};

    bool valid_id(std::string_view visit)
    {
        return visit.size() == 32 && std::ranges::all_of(visit,
            [](char value) { return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'); });
    }

    bool safe_field(std::string_view value, std::size_t max = 512)
    {
        return !value.empty() && value.size() <= max && std::ranges::all_of(value,
            [](unsigned char c) { return c >= 32 && c != 127; });
    }

    std::optional<std::uint64_t> number(std::string_view value)
    {
        std::uint64_t result{};
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
            result == 0 || result > max_sequence) return {};
        return result;
    }

    U::UObject* top_menu(U::UObject* controller)
    {
        auto* stack = member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr;
        if (!entry || entry->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.UserWidget"))) return nullptr;
        U::FScriptArrayHelper rows(stack, stack->ContainerPtrToValuePtr<void>(controller));
        return rows.Num() > 0 && rows.Num() <= stack_bound ? entry->GetObjectPropertyValue(rows.GetRawPtr(rows.Num() - 1)) : nullptr;
    }

    std::optional<bool> is_in_stack(U::UObject* controller, U::UObject* widget)
    {
        auto* stack = member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = stack ? U::CastField<U::FObjectProperty>(stack->GetInner()) : nullptr;
        if (!entry || entry->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.UserWidget"))) return {};
        U::FScriptArrayHelper rows(stack, stack->ContainerPtrToValuePtr<void>(controller));
        if (rows.Num() < 0 || rows.Num() > stack_bound) return {};
        for (int index = 0; index < rows.Num(); ++index)
            if (entry->GetObjectPropertyValue(rows.GetRawPtr(index)) == widget) return true;
        return false;
    }

    bool owned_log(U::UObject* menu, U::UObject* pawn)
    {
        engine::Call call{menu, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!call.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        call.invoke(menu);
        return call.output(0) == pawn;
    }

    bool stock_menu(const Screen& screen, U::UObject* menu)
    {
        auto* board = screen.board.Get();
        return exact(menu, log_type) && menu->GetWorld() == screen.world.Get() &&
            live(board) && flag(menu, STR("BountyBoard")) == true && object_field(menu, STR("BountyBoard_Ref")) == board &&
            owned_log(menu, screen.pawn.Get());
    }

    U::UFunction* blueprint(U::UObject* value, const U::TCHAR* path, int parameters, std::size_t size)
    {
        if (!live(value)) return nullptr;
        auto* fn = find<U::UFunction>(path);
        auto* type = fn ? U::Cast<U::UClass>(fn->GetOuterPrivate()) : nullptr;
        if (!type || !value->IsA(type) || value->GetClassPrivate()->GetFunctionByNameInChain(fn->GetFName()) != fn ||
            fn->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native | U::FUNC_Static) || fn->GetNumParms() != parameters ||
            fn->GetParmsSize() != size) return nullptr;
        return fn;
    }

    void close_menu(const Screen& screen)
    {
        auto* menu = screen.menu.Get();
        auto* controller = screen.controller.Get();
        if (!menu || !stock_menu(screen, menu) || top_menu(controller) != menu) return;
        auto* fn = blueprint(controller, close_stock, 1, 1);
        auto* result = field<U::FBoolProperty>(fn, STR("Success"));
        if (!result || !result->HasAnyPropertyFlags(U::CPF_Parm) || !result->HasAnyPropertyFlags(U::CPF_ReturnParm | U::CPF_OutParm) ||
            result->GetOffset_Internal() != 0 || result->GetSize() != 1) return;
        bool succeeded{};
        controller->ProcessEvent(fn, &succeeded);
    }

    bool renderer(U::UObject* menu, bool enabled, float opacity)
    {
        engine::Call enable{menu, STR("/Script/UMG.Widget:SetIsEnabled"), 1, 1};
        engine::Call fade{menu, STR("/Script/UMG.Widget:SetRenderOpacity"), 1, 4};
        if (!enable.set_bool(STR("bInIsEnabled"), 0, enabled) ||
            !fade.param<U::FFloatProperty>(STR("InOpacity"), 0, 4)) return false;
        fade.copy_at(0, opacity);
        fade.invoke(menu);
        enable.invoke(menu);
        return true;
    }

    bool hide(Screen& screen)
    {
        auto* menu = screen.menu.Get();
        if (!stock_menu(screen, menu)) return false;
        if (screen.hidden) return true;
        engine::Call opacity{menu, STR("/Script/UMG.Widget:GetRenderOpacity"), 1, 4};
        auto* output = opacity.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        const auto enabled = engine::read_bool(menu, STR("/Script/UMG.Widget:GetIsEnabled"));
        if (!output || !enabled) return false;
        opacity.invoke(menu);
        const auto previous = output->GetPropertyValueInContainer(opacity.data.data());
        if (!std::isfinite(previous) || previous <= 0.0f || previous > 1.0f) return false;
        screen.previous_enabled = *enabled;
        screen.previous_opacity = previous;
        screen.hidden = renderer(menu, false, 0.0f);
        return screen.hidden;
    }

    bool reveal(Screen& screen)
    {
        if (!screen.hidden) return true;
        auto* menu = screen.menu.Get();
        if (!stock_menu(screen, menu) || !renderer(menu, screen.previous_enabled, screen.previous_opacity)) return false;
        screen.hidden = false;
        return true;
    }

    void release(bool close = false)
    {
        if (!current) return;
        auto previous = std::move(*current);
        current.reset();
        if (auto* menu = previous.menu.Get())
        {
            retired_widget = menu;
            if (close) close_menu(previous);
            // A different modal may have covered the menu during retirement.
            if (is_in_stack(previous.controller.Get(), menu) == true) reveal(previous);
        }
    }

    std::string board_name(U::UWorld* world, U::UObject* actor)
    {
        if (!live(actor)) return {};
        auto name = RC::to_utf8_string(actor->GetFullName());
        if (actor->GetOuterPrivate() != object_field(world, STR("PersistentLevel"))) name.insert(0, "stream:");
        return safe_field(name) && board::resolve_board(world, name) == actor ? name : std::string{};
    }

    bool seat_current(const Screen& screen, U::UWorld* world)
    {
        auto* pawn = screen.pawn.Get();
        auto* controller = screen.controller.Get();
        auto* driver = screen.driver.Get();
        if (!world || screen.world.Get() != world || !live(driver) || object_field(world, STR("NetDriver")) != driver ||
            object_field(driver, STR("World")) != world || !exact(pawn, pawn_type) ||
            !exact(controller, controller_type) || !engine::live_actor(pawn, world) ||
            !engine::live_actor(controller, world) || object_field(pawn, STR("Controller")) != controller ||
            object_field(controller, STR("Pawn")) != pawn || flag(controller, STR("Loading")) != false ||
            flag(pawn, STR("Dead")) != false || object_field(pawn, STR("Save")) != screen.save.Get()) return false;
        auto* server = object_field(driver, STR("ServerConnection"));
        if (screen.host) return !server;
        return guest::clock_visit_matches(world, screen.visit, screen.map) && live(server) && server == screen.connection.Get() &&
            object_field(server, STR("Driver")) == driver;
    }

    bool refresh(U::UWorld* world)
    {
        if (!current) return false;
        auto& screen = *current;
        const auto now = Clock::now();
        auto* menu = screen.menu.Get();
        auto* owner = screen.board.Get();
        const bool qualified = seat_current(screen, world) && live(owner) &&
            board::resolve_board(world, screen.board_name) == owner;
        const bool present = menu && stock_menu(screen, menu) && is_in_stack(screen.controller.Get(), menu) == true;
        if (!qualified || (!screen.visible && screen.expires <= now) || (menu && !present) || (screen.visible && !present))
        {
            release(qualified);
            return false;
        }
        if (screen.selection && screen.selection->expires <= now) screen.selection.reset();
        return true;
    }

    std::string state_row(const Screen& screen, std::string_view id, std::string_view state, std::uint64_t sequence)
    {
        return std::format("native-wire-board-stock\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", screen.map, screen.pawn_name,
            screen.board_name, id, state, sequence, screen.opened);
    }

    std::string event(const Screen& screen, std::string_view kind, std::string_view id, std::uint64_t sequence)
    {
        return std::format("wire-board\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", sequence, screen.opened, kind, screen.map,
            screen.pawn_name, screen.board_name, id);
    }

    std::string reply(std::string_view nonce, std::string_view phase, std::string_view map,
        std::string_view message, std::string_view row = {})
    {
        auto result = std::format("native-board-menu-reply\t1\t{}\t{}\t{}\t{}\t{}\n",
            nonce, phase, map, row.empty() ? "refused" : "accepted", message);
        result.append(row);
        return result;
    }

    std::string canonical(U::FName key)
    {
        if (key.IsNone()) return {};
        auto id = RC::to_utf8_string(key.ToString());
        if (id == "Note_FarmHouse") return "Note_Farmhouse";
        return silverfish::content_paths::quest_id(std::string_view{id}) ? std::move(id) : std::string{};
    }

    struct Tag
    {
        U::FName key;
        std::string_view id, table, preview;
    };

    std::optional<std::vector<Tag>> parse_tags(std::string_view wire, bool permit_source, std::vector<std::string>& seen)
    {
        std::vector<Tag> tags;
        if (wire == "-") return tags;
        if (wire.empty() || wire.size() > journal::body_limit) return {};
        while (true)
        {
            const auto comma = wire.find(',');
            const auto option = wire.substr(0, comma);
            const auto split = option.find('|');
            const auto id = option.substr(0, split);
            const auto source = split == option.npos ? std::string_view{} : option.substr(split + 1);
            const auto [table, preview] = journal::split_source(source);
            if (tags.size() >= max_quests || !silverfish::content_paths::quest_id(id) ||
                (split != option.npos && (!permit_source || source.empty())) ||
                (!table.empty() && !journal::valid_template_table(table)) ||
                preview.size() > journal::runtime_row_limit) return {};
            std::string lower(id);
            std::ranges::transform(lower, lower.begin(), [](char c) {
                return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
            });
            if (std::ranges::find(seen, lower) != seen.end()) return {};
            seen.push_back(std::move(lower));
            const auto name = std::wstring{id.begin(), id.end()};
            auto key = U::FName{name.c_str(), U::FNAME_Find};
            if (canonical(key) != id) key = U::FName{};
            tags.push_back({key, id, table, preview});
            if (comma == wire.npos) break;
            wire.remove_prefix(comma + 1);
        }
        return tags;
    }

    struct Cleanup
    {
        U::FProperty* property{};
        void operator()(void* data) const { property->DestroyAndFreeValue(data); }
    };

    using Value = std::unique_ptr<void, Cleanup>;
    Value allocate(U::FProperty* property)
    {
        return Value{property->AllocateAndInitializeValue(), Cleanup{property}};
    }

    struct NativeRows
    {
        U::FMapProperty* map{};
        U::FArrayProperty* array{};
        U::FNameProperty* key{};
        U::FNameProperty* redeemed{};
        U::FStructProperty* value{};
        U::UScriptStruct* schema{};
        U::FScriptMapLayout layout{};

        bool bind(U::UObject* stock_board)
        {
            map = member<U::FMapProperty>(stock_board, STR("Contracts"));
            array = member<U::FArrayProperty>(stock_board, STR("Validated Quests"));
            key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
            value = map ? U::CastField<U::FStructProperty>(map->GetValueProp()) : nullptr;
            redeemed = array ? U::CastField<U::FNameProperty>(array->GetInner()) : nullptr;
            schema = find<U::UScriptStruct>(quest_schema);
            if (!key || !value || !redeemed || !schema || value->GetStruct().Get() != schema ||
                key->GetOffset_Internal() != 0 || key->GetSize() != sizeof(U::FName) ||
                redeemed->GetOffset_Internal() != 0 || redeemed->GetSize() != sizeof(U::FName)) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            return value->GetOffset_Internal() == layout.ValueOffset;
        }

        auto hash() const
        {
            return [this](const void* entry) { return key->GetValueTypeHash(entry); };
        }

        auto equal() const
        {
            return [this](const void* left, const void* right) { return key->Identical(left, right); };
        }

        void insert(U::FScriptMap& target, U::FName name, const void* stock_row) const
        {
            target.FindOrAdd(&name, layout, hash(), equal(), [&](void* entry, void* destination) {
                key->InitializeValue(entry);
                key->SetPropertyValue(entry, name);
                value->InitializeValue(destination);
                value->CopyCompleteValue(destination, stock_row);
            });
        }
    };

    // The stock row widgets copy their QuestStruct_Ref during Add_Contracts.
    // Restore the underlying board within that same synchronous render.
    struct Repaint
    {
        U::FWeakObjectPtr board;
        NativeRows native;
        Value contracts, validated;
        bool changed{};

        ~Repaint() { restore(); }

        bool restore()
        {
            if (!changed) return true;
            changed = false;
            auto* target = board.Get();
            if (!live(target) || member<U::FMapProperty>(target, STR("Contracts")) != native.map ||
                member<U::FArrayProperty>(target, STR("Validated Quests")) != native.array) return false;
            auto* map = native.map->ContainerPtrToValuePtr<void>(target);
            auto* array = native.array->ContainerPtrToValuePtr<void>(target);
            native.map->CopyCompleteValue(map, contracts.get());
            native.array->CopyCompleteValue(array, validated.get());
            return native.map->Identical(map, contracts.get()) && native.array->Identical(array, validated.get());
        }

        bool install(U::UObject* target, Screen& screen, const std::vector<Tag>& offers, const std::vector<Tag>& ready)
        {
            if (!native.bind(target)) return false;
            auto* original = native.map->ContainerPtrToValuePtr<U::FScriptMap>(target);
            auto* original_array = native.array->ContainerPtrToValuePtr<void>(target);
            if (original->Num() < 0 || original->Num() > max_quests ||
                original->GetMaxIndex() < original->Num() || original->GetMaxIndex() > 4 * max_quests ||
                U::FScriptArrayHelper(native.array, original_array).Num() > max_quests) return false;
            board = target;
            contracts = allocate(native.map);
            validated = allocate(native.array);
            auto proposed_contracts = allocate(native.map);
            auto proposed_validated = allocate(native.array);
            if (!contracts || !validated || !proposed_contracts || !proposed_validated) return false;
            native.map->CopyCompleteValue(contracts.get(), original);
            native.array->CopyCompleteValue(validated.get(), original_array);

            auto* table = find<U::UDataTable>(quest_table);
            if (!exact(table, STR("/Script/Engine.DataTable")) || table->GetRowStruct().Get() != native.schema) table = nullptr;
            auto* proposed_map = static_cast<U::FScriptMap*>(proposed_contracts.get());
            for (const auto& offer : offers)
            {
                auto key = offer.key;
                const void* data{};
                Value runtime{nullptr, Cleanup{native.value}};
                if (!offer.table.empty()) data = journal::loaded_template(native.schema, offer.id, offer.table);
                else if (offer.preview.empty() && !key.IsNone())
                {
                    data = original->FindValue(&key, native.layout, native.hash(), native.equal());
                    if (!data && table) data = table->FindRowUnchecked(key);
                }
                if (!data && !offer.preview.empty())
                {
                    runtime = allocate(native.value);
                    if (!runtime || !journal::paint_runtime_offer(native.schema, runtime.get(), offer.preview)) continue;
                    const auto name = RC::to_wstring(offer.id);
                    key = U::FName{name.c_str(), U::FNAME_Add};
                    if (canonical(key) != offer.id) continue;
                    data = runtime.get();
                }
                if (!data) continue;
                native.insert(*proposed_map, key, data);
                screen.offers.push_back(key);
            }

            U::FScriptArrayHelper proposed_array(native.array, proposed_validated.get());
            for (const auto& turnin : ready)
            {
                const auto key = turnin.key;
                if (key.IsNone() || !journal::active_step(screen.save.Get(), turnin.id)) continue;
                native.redeemed->SetPropertyValue(proposed_array.GetRawPtr(proposed_array.AddValues(1)), key);
                screen.turnins.push_back(key);
            }
            if (proposed_map->Num() != static_cast<int>(screen.offers.size()) ||
                proposed_array.Num() != static_cast<int>(screen.turnins.size())) return false;
            changed = true;
            native.map->CopyCompleteValue(original, proposed_map);
            native.array->CopyCompleteValue(original_array, proposed_validated.get());
            return native.map->Identical(original, proposed_map) && native.array->Identical(original_array, proposed_validated.get());
        }
    };

    bool paint_turnin(U::UObject* row, U::UObject* save, U::FNameProperty* identity, U::FStructProperty* payload)
    {
        const auto key = identity->GetPropertyValueInContainer(row);
        auto* data = payload->ContainerPtrToValuePtr<void>(row);
        const auto changed = journal::copy_turnin_preview(save, key, payload, data);
        if (!changed.has_value() || !*changed) return changed.has_value();
        auto* setup = blueprint(row, setup_turnin, 0, 0);
        auto* table = find<U::UDataTable>(quest_table);
        auto* consumes = field<U::FBoolProperty>(payload->GetStruct().Get(),
            STR("ObjectiveItemsAreConsumed_61_4669760345DABF3B531CBF8AFABA6333"));
        if (!setup || setup->GetReturnProperty() || !exact(table, STR("/Script/Engine.DataTable")) ||
            table->GetRowStruct().Get() != payload->GetStruct().Get() || table->FindRowUnchecked(U::FName{}) || !consumes)
            return false;
        auto* warning = object_field(row, STR("ScrollBox_TurnIn_Warning"));
        engine::Call visibility{warning, STR("/Script/UMG.Widget:SetVisibility"), 1, 1};
        const auto* input = visibility.param<U::FEnumProperty>(STR("InVisibility"), 0, 1);
        const auto* type = input ? input->GetEnum().Get() : nullptr;
        if (!type || type->GetPathName() != STR("/Script/UMG.ESlateVisibility")) return false;
        if (consumes->GetPropertyValueInContainer(data))
        {
            visibility.copy_at(0, std::uint8_t{0});
            visibility.invoke(warning);
        }
        // Stock setup keeps the supplied struct when its table lookup misses.
        // Only this hidden widget temporarily has no ID. The table and journal stay intact.
        identity->SetPropertyValueInContainer(row, U::FName{});
        try { row->ProcessEvent(setup, nullptr); }
        catch (...) { identity->SetPropertyValueInContainer(row, key); throw; }
        identity->SetPropertyValueInContainer(row, key);
        return identity->GetPropertyValueInContainer(row) == key &&
            journal::copy_turnin_preview(save, key, payload, data) == std::optional{false};
    }

    bool read_rows(U::UObject* menu, const U::TCHAR* list_name, const U::TCHAR* row_type,
        const std::vector<U::FName>& expected, U::UObject* save = nullptr)
    {
        auto* list = object_field(menu, list_name);
        if (!exact(list, STR("/Script/UMG.VerticalBox"))) return false;
        engine::Call count{list, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        auto* length = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        engine::Call child{list, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        if (!length || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true)) return false;
        count.invoke(list);
        if (length->GetPropertyValueInContainer(count.data.data()) != static_cast<int>(expected.size())) return false;
        auto* schema = find<U::UScriptStruct>(quest_schema);
        if (!schema) return false;
        std::vector<U::FName> seen;
        seen.reserve(expected.size());
        for (int index = 0; index < static_cast<int>(expected.size()); ++index)
        {
            child.copy_at(0, index);
            child.invoke(list);
            auto* row = child.output(8);
            if (!exact(row, row_type) || object_field(row, STR("QuestLog_MenuRef")) != menu) return false;
            auto* id = member<U::FNameProperty>(row, STR("Quest_IDTag"));
            auto* payload = member<U::FStructProperty>(row, STR("QuestStruct_Ref"));
            if (!id || !payload || payload->GetStruct().Get() != schema) return false;
            const auto key = id->GetPropertyValueInContainer(row);
            if (std::ranges::find(expected, key) == expected.end() || std::ranges::find(seen, key) != seen.end()) return false;
            if (save && !paint_turnin(row, save, id, payload)) return false;
            seen.push_back(key);
        }
        return true;
    }

    bool open_native(Screen& screen)
    {
        auto* target = screen.board.Get();
        auto* pawn = screen.pawn.Get();
        const auto* controller = screen.controller.Get();
        if (top_menu(screen.controller.Get())) return false;
        auto* fn = blueprint(target, open_stock, 2, 16);
        auto* powered = field<U::FBoolProperty>(fn, STR("Powered"));
        auto* instigator = field<U::FObjectProperty>(fn, STR("Instigator"));
        if (!fn || fn->GetReturnProperty() || !powered || !powered->HasAnyPropertyFlags(U::CPF_Parm) ||
            powered->GetOffset_Internal() != 0 || powered->GetSize() != 1 ||
            !instigator || !instigator->HasAnyPropertyFlags(U::CPF_Parm) || instigator->GetOffset_Internal() != 8 ||
            instigator->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor"))) return false;
        alignas(8) std::array<std::byte, 16> args{};
        powered->SetPropertyValueInContainer(args.data(), true);
        instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(args.data()), pawn);
        target->ProcessEvent(fn, args.data());
        if (screen.controller.Get() != controller) return false;
        auto* menu = top_menu(screen.controller.Get());
        if (!stock_menu(screen, menu)) return false;
        screen.menu = menu;
        return hide(screen);
    }

    bool draw(Screen& screen, const std::vector<Tag>& offers, const std::vector<Tag>& ready)
    {
        if (!screen.menu.Get() && !open_native(screen)) return false;
        auto* menu = screen.menu.Get();
        auto* target = screen.board.Get();
        if (!stock_menu(screen, menu) || top_menu(screen.controller.Get()) != menu) return false;
        auto* fn = blueprint(menu, add_quests, 0, 0);
        if (!fn || fn->GetReturnProperty()) return false;
        Repaint repaint;
        if (!repaint.install(target, screen, offers, ready)) return false;
        screen.rendering = true;
        screen.validations = 0;
        menu->ProcessEvent(fn, nullptr);
        screen.rendering = false;
        const bool restored = repaint.restore();
        return restored && screen.validations == 1 && stock_menu(screen, menu) &&
            top_menu(screen.controller.Get()) == menu &&
            read_rows(menu, STR("VerticalBox_ContractsList"), listed_type, screen.offers) &&
            read_rows(menu, STR("VerticalBox_CompletedList"), turnin_type, screen.turnins, screen.save.Get()) &&
            reveal(screen);
    }

    bool scoped_open(Screen& screen, U::UWorld* world, U::UObject* pawn, U::UObject* actor,
        std::string_view visit, std::uint64_t press, U::UObject* widget)
    {
        if (!world || !exact(pawn, pawn_type) || !valid_id(visit)) return false;
        const auto map = observation::world_package(world);
        if (!safe_field(map) || !live(world)) return false;
        auto* driver = object_field(world, STR("NetDriver"));
        auto* server = object_field(driver, STR("ServerConnection"));
        if (!live(driver) || object_field(driver, STR("World")) != world) return false;
        screen.host = !server;
        if (screen.host)
        {
            const auto host = observation::observe(world, observation::Seat::host, map, false);
            if (!host || host->pawns.empty() || host->pawns.front().actor != pawn || host->driver != driver) return false;
            screen.controller = host->controller;
            screen.save = host->pawns.front().save;
        }
        else
        {
            const auto seat = guest::clock_seat(world, visit, map);
            if (!seat || seat->pawn != pawn || seat->driver != driver || seat->connection != server) return false;
            screen.controller = seat->controller;
            screen.save = seat->save;
        }
        screen.world = world;
        screen.pawn = pawn;
        screen.driver = driver;
        screen.connection = server;
        screen.board = actor;
        screen.menu = widget;
        screen.map = map;
        screen.visit = visit;
        screen.pawn_name = RC::to_utf8_string(pawn->GetFullName());
        screen.board_name = board_name(world, actor);
        screen.press = press;
        if (!safe_field(screen.pawn_name) || screen.board_name.empty() || !seat_current(screen, world)) return false;
        if (!widget) return !top_menu(screen.controller.Get());
        return top_menu(screen.controller.Get()) == widget && stock_menu(screen, widget);
    }

    std::string apply(U::UWorld* world, std::span<const std::string_view> fields, std::string_view body)
    {
        constexpr auto stale = "wire_board_stock_scope_stale";
        if (fields.size() != 7 || !refresh(world))
            return reply(fields[0], "-", "-", stale);
        auto& screen = *current;
        const std::string_view phase = screen.host ? "hosting" : "connected";
        const auto sequence = number(fields[2]);
        if (!sequence || fields[3] != screen.map || fields[4] != screen.pawn_name)
            return reply(fields[0], phase, screen.map, stale);
        if (fields[1] == open_command)
        {
            if (*sequence != screen.opened || screen.visible)
                return reply(fields[0], phase, screen.map, "wire_board_stock_open_stale");
            auto offered = fields[5], completed = fields[6];
            if (!body.empty())
            {
                if (offered != "@" || completed != "@" || !body.ends_with('\n') || body.size() > silverfish::stock_board_view::catalog_body_limit)
                    return reply(fields[0], phase, screen.map, "wire_board_catalog_invalid");
                body.remove_suffix(1);
                const auto tab = body.find('\t');
                if (tab == body.npos) return reply(fields[0], phase, screen.map, "wire_board_catalog_invalid");
                offered = body.substr(0, tab);
                completed = body.substr(tab + 1);
            }
            std::vector<std::string> seen;
            const auto offers = parse_tags(offered, true, seen), ready = parse_tags(completed, false, seen);
            if (!offers || !ready) return reply(fields[0], phase, screen.map, "wire_board_catalog_invalid");
            if (!draw(screen, *offers, *ready))
            {
                const auto response = reply(fields[0], phase, screen.map, "wire_board_stock_menu_unverified");
                release(true);
                return response;
            }
            screen.visible = true;
            return reply(fields[0], phase, screen.map, "verified the host options in the native bounty board menu",
                state_row(screen, "-", "visible", screen.opened));
        }
        if (fields[1] != result_command || !screen.visible || !screen.selection || !screen.selection->sent ||
            screen.selection->sequence != *sequence || screen.selection->id != fields[5] ||
            (fields[6] != "unavailable" && fields[6] != (screen.selection->redeem ? "completed" : "accepted")))
            return reply(fields[0], phase, screen.map, "wire_board_stock_result_stale");
        if (top_menu(screen.controller.Get()) != screen.menu.Get())
            return reply(fields[0], phase, screen.map, "wire_board_stock_result_menu_missing");
        auto response = reply(fields[0], phase, screen.map, "verified stock bounty action result",
            state_row(screen, fields[5], fields[6], *sequence));
        screen.selection.reset();
        if (fields[6] != "unavailable") release(true);
        return response;
    }
}

namespace silverfish::stock_board_view
{
    std::string begin(U::UWorld* world, U::UObject* pawn, U::UObject* actor, std::string_view visit,
        std::uint64_t press, U::UObject* widget)
    {
        if (!U::IsInGameThreadRaw() || last_sequence >= max_sequence) return {};
        // The normal bridge may see the same stock surface on successive status polls.
        if (current && current->world.Get() == world && current->pawn.Get() == pawn &&
            current->board.Get() == actor && current->visit == visit &&
            ((widget && current->menu.Get() == widget) || (!widget && press && current->press == press))) return {};
        if (widget && retired_widget.Get() == widget) return {};
        try
        {
            Screen pending;
            if (!scoped_open(pending, world, pawn, actor, visit, press, widget)) return {};
            release();
            pending.opened = ++last_sequence;
            pending.expires = Clock::now() + timeout;
            current = std::move(pending);
            if (widget && !hide(*current))
            {
                release(true);
                return {};
            }
            return event(*current, "stock-view", "-", current->opened);
        }
        catch (const std::exception&) { release(true); return {}; }
    }

    std::string apply_ordinary(U::UWorld* world, std::span<const std::string_view> fields, std::string_view body)
    {
        if (!U::IsInGameThreadRaw() || fields.empty()) return {};
        try { return apply(world, fields, body); }
        catch (const std::exception&)
        {
            release(true);
            return reply(fields[0], "-", "-", "wire_board_stock_menu_unverified");
        }
    }

    std::string rows(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw()) return {};
        try
        {
            if (!refresh(world)) return {};
            const auto& screen = *current;
            if (screen.selection)
            {
                const auto& selection = *screen.selection;
                return state_row(screen, selection.id, selection.redeem ? "redeeming" : "starting", selection.sequence);
            }
            return state_row(screen, "-", screen.visible ? "visible" : "loading", screen.opened);
        }
        catch (const std::exception&) { release(true); return {}; }
    }

    std::string take_event(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !current || !current->selection || current->selection->sent) return {};
        try
        {
            if (!refresh(world) || !current->selection || top_menu(current->controller.Get()) != current->menu.Get()) return {};
            auto& selection = *current->selection;
            auto row = event(*current, selection.redeem ? "stock-turnin" : "stock-start", selection.id, selection.sequence);
            selection.sent = true;
            return row;
        }
        catch (const std::exception&) { release(true); return {}; }
    }

    void intercept(U::Hook::TCallbackIterationData<void>& call, U::UObject* receiver, U::UFunction* function)
    {
        if (!current || !receiver || !function || !U::IsInGameThreadRaw() || call.OriginalFunctionCallPrevented()) return;
        static const auto validate_name = U::FName{STR("TurnIn_Contracts"), U::FNAME_Add};
        static const auto accept_name = U::FName{STR("AddQuest"), U::FNAME_Add};
        static const auto accept_button_name = U::FName{STR(
            "BndEvt__Quest_DetailsWindow_Widget_Button_Clear_Accept_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"), U::FNAME_Add};
        static const auto turnin_name = U::FName{STR("TurnIn"), U::FNAME_Add};
        const auto name = function->GetFName();
        if (name != validate_name && name != accept_name && name != accept_button_name && name != turnin_name) return;
        try
        {
            auto& screen = *current;
            if (name == validate_name)
            {
                if (screen.rendering && receiver == screen.board.Get() &&
                    top_menu(screen.controller.Get()) == screen.menu.Get() &&
                    blueprint(receiver, validate_turnins, 0, 0) == function && !function->GetReturnProperty())
                {
                    call.PreventOriginalFunctionCall();
                    if (call.OriginalFunctionCallPrevented()) ++screen.validations;
                }
                return;
            }
            const bool redeem = name == turnin_name;
            auto* command = accept;
            if (redeem) command = turnin;
            if (name == accept_button_name) command = accept_button;
            auto* menu = screen.menu.Get();
            if (!menu || !exact(receiver, redeem ? turnin_type : details_type) ||
                object_field(receiver, STR("QuestLog_MenuRef")) != menu ||
                blueprint(receiver, command, redeem ? 1 : 0, redeem ? 1 : 0) != function ||
                function->GetReturnProperty()) return;

            // The stock button can reject a guest's local copy before AddQuest runs.
            // Use the verified shared offer and let the host check the current quest rules.
            call.PreventOriginalFunctionCall();
            auto* world = static_cast<U::UWorld*>(screen.world.Get());
            if (!call.OriginalFunctionCallPrevented() || !screen.visible || screen.rendering ||
                (screen.selection && screen.selection->expires > Clock::now()) || last_sequence >= max_sequence ||
                receiver->GetWorld() != world || top_menu(screen.controller.Get()) != menu ||
                !seat_current(screen, world) || !stock_menu(screen, menu)) return;
            auto* id = member<U::FNameProperty>(receiver, redeem ? STR("Quest_IDTag") : STR("Quest_ID"));
            if (!id) return;
            const auto key = id->GetPropertyValueInContainer(receiver);
            const auto& known = redeem ? screen.turnins : screen.offers;
            if (std::ranges::find(known, key) == known.end()) return;
            auto quest = canonical(key);
            if (quest.empty()) return;
            screen.selection = Selected{++last_sequence, Clock::now() + timeout, std::move(quest), redeem, false};
        }
        catch (const std::exception&) {}
    }

    void clear(U::UWorld* world)
    {
        if (U::IsInGameThreadRaw() && current && (!world || current->world.Get() == world)) release(true);
    }
}
