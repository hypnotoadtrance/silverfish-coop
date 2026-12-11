#include "npc_barter_view.hpp"

#include "barter_row_text.hpp"
#include "borough_barter.hpp"
#include "campaign_npc.hpp"
#include "content_paths.hpp"
#include "guest_item.hpp"
#include "guest_join.hpp"
#include "npc_barter.hpp"
#include "resident_wallet.hpp"
#include "stock_alert.hpp"
#include "stock_trade_menu.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <exception>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    namespace U = RC::Unreal;
    namespace engine = silverfish::weather_reflection;
    namespace guest = silverfish::native_guest_join;
    namespace barter = silverfish::npc_barter;
    namespace catalog_api = silverfish::borough_barter;
    using Clock = std::chrono::steady_clock;
    using Guid = catalog_api::NpcBarterGuid;
    using engine::exact;
    using engine::field;
    using engine::find;
    using engine::flag;
    using engine::live;
    using engine::member;
    using engine::object_field;

    constexpr auto wait_for_catalog = std::chrono::seconds{12};
    constexpr auto wait_for_exchange = std::chrono::seconds{25};
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;
    constexpr auto menu_stack_limit = 16;
    constexpr auto confirmation_type = STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C");
    constexpr auto controller_type = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto close_stock = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu");
    constexpr auto complete_trade = STR("/Game/Classes/GUI/New/BarterScreen.BarterScreen_C:CompleteTrade");
    constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_schema = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto item_base = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto panel_type = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C");
    constexpr auto manager_type = STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C");
    constexpr auto card_type = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
    constexpr auto panel_refresh = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C:FullRefresh");
    constexpr auto widget_balance = STR("/Game/Classes/GUI/New/BarterScreen.BarterScreen_C:UpdateBalance");
    constexpr auto cash_box_type = STR("/Script/UMG.SizeBox");
    constexpr auto slate_visibility = STR("/Script/UMG.ESlateVisibility");
    constexpr std::size_t max_offers = 128, max_preferences = 256, max_backpack = 4096, max_selection = 12;
    constexpr int max_units = 1'000'000;
    constexpr std::size_t max_item_bytes = 8192, max_catalog_bytes = 128 * 1024;

    struct DestroyValue
    {
        U::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, DestroyValue>;

    Value allocate(U::FProperty* property)
    {
        return Value{property->AllocateAndInitializeValue(), {property}};
    }

    class StockFrame
    {
    public:
        StockFrame() = default;
        explicit StockFrame(U::UObject* object) : reference(object) {}
        StockFrame(StockFrame&& other) noexcept : reference(std::exchange(other.reference, U::FWeakObjectPtr{})) {}
        StockFrame& operator=(StockFrame&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                reference = std::exchange(other.reference, U::FWeakObjectPtr{});
            }
            return *this;
        }
        ~StockFrame() { reset(); }

        U::UObject* get() const { return reference.Get(); }
        explicit operator bool() const { return get() != nullptr; }

        void reset()
        {
            // A world or game instance teardown can invalidate even a rooted stock snapshot.
            if (U::IsInGameThreadRaw())
                if (auto* object = reference.Get(); live(object) && object->IsRootSet()) object->ClearRootSet();
            reference.Reset();
        }

    private:
        U::FWeakObjectPtr reference;
    };

    struct RenderBackup
    {
        StockFrame inventory;
        std::vector<catalog_api::NpcBarterPreference> preferences;
        int seed{};
        double minimum{}, widget_minimum{};
        std::uint8_t cash_visibility{};
        bool accepts_cash{};
    };

    struct Room
    {
        U::FWeakObjectPtr world, controller, pawn, connection, save, instance;
        std::string session, visit, map, scope, pawn_name;
    };

    struct Selected
    {
        Guid guid;
        std::string item_class;
        int taken, before, ammo;
        bool operator==(const Selected&) const = default;
    };

    struct Draft
    {
        std::uint64_t sequence;
        Clock::time_point expires;
        int cash;
        std::vector<Selected> give, receive;
        std::string wire;
    };

    struct Screen
    {
        Room room;
        U::FWeakObjectPtr widget, trader, npc;
        std::string identity;
        std::uint64_t sequence{};
        Clock::time_point expires{};
        bool stock_saving{}, hidden{}, enabled{}, announced{}, ready{}, retiring{};
        float opacity{};
        std::optional<RenderBackup> backup;
        StockFrame player_baseline, stock_baseline;
        Guid stock_id{};
        std::optional<Draft> pending;
    };

    struct Event
    {
        U::FWeakObjectPtr world;
        std::string row;
    };

    struct RetainedExchange
    {
        Room room;
        std::string identity;
        std::uint64_t opened;
        Guid stock_id;
        Draft draft;
        StockFrame player_baseline;
        bool settled{};
    };

    std::optional<Screen> screen;
    std::optional<RetainedExchange> retained_exchange;
    U::FWeakObjectPtr retired_menu;
    std::deque<Event> events;
    std::uint64_t sequence{};

    bool safe_field(std::string_view text)
    {
        return !text.empty() && text.size() <= 512 && std::ranges::all_of(text,
            [](unsigned char unit) { return unit >= 32 && unit != 127; });
    }

    struct MenuStack
    {
        U::UObject* top{};
        bool valid{}, present{};
    };

    MenuStack menus(U::UObject* controller, U::UObject* active)
    {
        auto* property = member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = property ? U::CastField<U::FObjectProperty>(property->GetInner()) : nullptr;
        if (!entry || entry->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.UserWidget"))) return {};
        U::FScriptArrayHelper stack(property, property->ContainerPtrToValuePtr<void>(controller));
        if (stack.Num() < 0 || stack.Num() > menu_stack_limit) return {};
        MenuStack result{nullptr, true, false};
        for (int index = 0; index < stack.Num(); ++index)
        {
            result.top = entry->GetObjectPropertyValue(stack.GetRawPtr(index));
            result.present |= active && result.top == active;
        }
        return result;
    }

    bool same_widget(const Screen& current)
    {
        auto* widget = current.widget.Get();
        return exact(widget, barter::screen_class) && current.room.world.Get() &&
            widget->GetWorld() == current.room.world.Get() && current.room.pawn.Get() && current.room.instance.Get() &&
            object_field(widget, STR("PlayerFP")) == current.room.pawn.Get() &&
            object_field(widget, STR("GameInstanceFP")) == current.room.instance.Get();
    }

    bool owned_menu(U::UObject* widget, U::UObject* pawn)
    {
        engine::Call owner{widget, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, sizeof(void*)};
        if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        owner.invoke(widget);
        return owner.output(0) == pawn && engine::read_bool(widget, STR("/Script/UMG.Widget:IsInViewport")) == true;
    }

    bool linked_menu(const Screen& current, U::UWorld* world)
    {
        auto* widget = current.widget.Get();
        auto* trader = current.trader.Get();
        auto* npc = current.npc.Get();
        return same_widget(current) && object_field(widget, STR("Trader")) == trader &&
            flag(trader, STR("Save")) == (!current.backup && current.stock_saving) && npc &&
            barter::linked_npc(trader, world) == npc &&
            silverfish::campaign_npc::is_actor_in_visible_world(static_cast<U::AActor*>(npc), world);
    }

    bool owned_confirmation(U::UObject* top, U::UObject* widget)
    {
        if (!exact(top, confirmation_type)) return false;
        auto* tree = top->GetOuterPrivate();
        return exact(tree, STR("/Script/UMG.WidgetTree")) && tree->GetOuterPrivate() == widget;
    }

    bool lease_matches(const Room& room, const silverfish::session_observation::Snapshot& snapshot,
        const guest::OrdinaryVisit& admitted)
    {
        return room.world.Get() == snapshot.world && room.controller.Get() == snapshot.controller &&
            room.pawn.Get() == snapshot.pawns.front().actor && room.connection.Get() == snapshot.server_connection &&
            room.save.Get() == admitted.save && room.instance.Get() == object_field(snapshot.world, STR("OwningGameInstance")) &&
            room.session == admitted.session && room.visit == admitted.visit && room.map == admitted.map &&
            room.scope == admitted.scope;
    }

    bool set_visibility(U::UObject* widget, float value, bool enabled)
    {
        engine::Call opacity{widget, STR("/Script/UMG.Widget:SetRenderOpacity"), 1, sizeof(float)};
        engine::Call toggle{widget, STR("/Script/UMG.Widget:SetIsEnabled"), 1, 1};
        if (!opacity.param<U::FFloatProperty>(STR("InOpacity"), 0, sizeof(float)) ||
            !toggle.set_bool(STR("bInIsEnabled"), 0, enabled)) return false;
        opacity.copy_at(0, value);
        opacity.invoke(widget);
        toggle.invoke(widget);
        return true;
    }

    std::optional<float> render_opacity(U::UObject* widget)
    {
        engine::Call opacity{widget, STR("/Script/UMG.Widget:GetRenderOpacity"), 1, sizeof(float)};
        auto* result = opacity.param<U::FFloatProperty>(STR("ReturnValue"), 0, sizeof(float), true);
        if (!result) return {};
        opacity.invoke(widget);
        const auto value = result->GetPropertyValueInContainer(opacity.data.data());
        return std::isfinite(value) && value >= 0.0f && value <= 1.0f ? std::optional{value} : std::nullopt;
    }

    bool freeze(Screen& current)
    {
        auto* widget = current.widget.Get();
        const auto enabled = engine::read_bool(widget, STR("/Script/UMG.Widget:GetIsEnabled"));
        const auto previous = render_opacity(widget);
        if (!enabled || !previous) return false;
        current.enabled = *enabled;
        current.opacity = *previous;
        current.hidden = true;
        if (set_visibility(widget, 0.0f, false)) return true;
        current.hidden = false;
        return false;
    }

    bool close_top(U::UObject* controller)
    {
        if (!exact(controller, controller_type)) return false;
        auto* close = find<U::UFunction>(close_stock);
        auto* success = field<U::FBoolProperty>(close, STR("Success"));
        if (!success || close->GetOuterPrivate() != controller->GetClassPrivate() ||
            controller->GetClassPrivate()->GetFunctionByNameInChain(close->GetFName()) != close ||
            close->GetNumParms() != 1 || close->GetParmsSize() != 1 || close->GetReturnProperty() ||
            close->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || success->GetOffset_Internal() != 0 ||
            success->GetSize() != 1 || !success->HasAnyPropertyFlags(U::CPF_Parm) ||
            !success->HasAnyPropertyFlags(U::CPF_ReturnParm | U::CPF_OutParm)) return false;
        bool closed{};
        controller->ProcessEvent(close, &closed);
        return closed;
    }

    StockFrame make_frame()
    {
        auto* api = find<U::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* type = find<U::UClass>(save_type);
        engine::Call create{api, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
        auto* parameter = create.param<U::FClassProperty>(STR("SaveGameClass"), 0, 8);
        if (!type || !parameter || parameter->GetMetaClass().Get() != find<U::UClass>(STR("/Script/Engine.SaveGame")) ||
            !create.object(STR("ReturnValue"), 8, STR("/Script/Engine.SaveGame"), true)) return {};
        create.copy_at(0, type);
        create.invoke(api);
        auto* frame = create.output(8);
        auto* outer = exact(frame, save_type) ? frame->GetOuterPrivate() : nullptr;
        if (!outer || outer->GetPathName() != STR("/Engine/Transient") || frame->IsRootSet()) return {};
        frame->SetRootSet();
        return StockFrame{frame};
    }

    U::UClass* resolve_item(std::string_view class_path, bool allow_base = false)
    {
        if (!silverfish::content_paths::item_class(class_path, 512)) return nullptr;
        const auto path = RC::to_wstring(class_path);
        auto* type = find<U::UClass>(path.c_str());
        if (!type)
        {
            auto* registry = U::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            if (!registry || registry->GetClassPrivate() != find<U::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
                return nullptr;
            const auto object_path = path.substr(0, path.size() - 2);
            auto data = static_cast<U::UAssetRegistry*>(registry)->GetAssetByObjectPath(U::FName{object_path.c_str(), U::FNAME_Add});
            if (data.PackageName().IsNone()) return nullptr;
            U::UAssetRegistryHelpers::GetAsset(data);
            type = find<U::UClass>(path.c_str());
        }
        auto* base = find<U::UClass>(item_base);
        return live(type) && base && (allow_base || type != base) && type->IsChildOf(base) &&
            type->GetPathName() == path ? type : nullptr;
    }

    struct ItemLayout
    {
        U::UScriptStruct* schema = find<U::UScriptStruct>(item_schema);
        U::FStructProperty* guid = field<U::FStructProperty>(schema, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        U::FClassProperty* type = field<U::FClassProperty>(schema, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        U::FIntProperty* ammo = field<U::FIntProperty>(schema, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        U::FIntProperty* value = field<U::FIntProperty>(schema, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
        U::FDoubleProperty* weight = field<U::FDoubleProperty>(schema, silverfish::barter_row_text::weight_name);
        U::FBoolProperty* never_drop = field<U::FBoolProperty>(schema, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
        U::FStructProperty* payload = field<U::FStructProperty>(schema, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        std::array<U::FIntProperty*, 4> words{};

        bool bind()
        {
            auto* uuid = find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            auto* data = find<U::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
            auto* base = find<U::UClass>(item_base);
            if (!schema || !uuid || !guid || guid->GetStruct().Get() != uuid || !base || !type ||
                type->GetMetaClass().Get() != base || !ammo || !value || !weight || !never_drop || !data || !payload ||
                payload->GetStruct().Get() != data) return false;
            constexpr std::array names{STR("A"), STR("B"), STR("C"), STR("D")};
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                words[index] = field<U::FIntProperty>(uuid, names[index]);
                if (!words[index] || words[index]->GetOffset_Internal() != index * sizeof(std::int32_t)) return false;
            }
            return true;
        }

        U::FStructProperty* row(U::FArrayProperty* inventory) const
        {
            auto* inner = inventory ? U::CastField<U::FStructProperty>(inventory->GetInner()) : nullptr;
            return inner && inner->GetStruct().Get() == schema && inner->GetSize() == schema->GetStructureSize() ? inner : nullptr;
        }

        Guid identity(const void* row_value) const
        {
            const auto* packed = guid->ContainerPtrToValuePtr<void>(row_value);
            Guid id{};
            for (std::size_t index = 0; index < id.size(); ++index)
                id[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(packed));
            return id;
        }

        bool identical(U::FStructProperty* property, const void* first, const void* second) const
        {
            return property->Identical(first, second) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        }

        struct Amount
        {
            U::UClass* item;
            const void* row;
            int units;
        };

        std::optional<std::map<Guid, Amount>> amounts(U::UObject* owner, const U::TCHAR* field_name,
            std::size_t limit, bool blanks = false) const
        {
            auto* items = member<U::FArrayProperty>(owner, field_name);
            if (!row(items)) return {};
            U::FScriptArrayHelper entries(items, items->ContainerPtrToValuePtr<void>(owner));
            if (entries.Num() < 0 || static_cast<std::size_t>(entries.Num()) > limit) return {};
            std::map<Guid, Amount> result;
            auto* base = type->GetMetaClass().Get();
            for (int index = 0; index < entries.Num(); ++index)
            {
                const auto* item = entries.GetRawPtr(index);
                const auto id = identity(item);
                auto* item_type = U::Cast<U::UClass>(type->GetObjectPropertyValue(type->ContainerPtrToValuePtr<void>(item)));
                if (blanks && !item_type && id == Guid{}) continue;
                if (!live(item_type) || item_type == base || !item_type->IsChildOf(base) || id == Guid{}) return {};
                auto* defaults = item_type->GetClassDefaultObject().Get();
                auto* stacks = defaults ? field<U::FBoolProperty>(defaults->GetClassPrivate(), STR("Stacks")) : nullptr;
                if (!stacks || defaults->GetClassPrivate() != item_type || !defaults->HasAnyFlags(U::RF_ClassDefaultObject))
                    return {};
                const auto units = stacks->GetPropertyValueInContainer(defaults) ? ammo->GetPropertyValueInContainer(item) : 1;
                if (units < 1 || units > max_units || !result.emplace(id, Amount{item_type, item, units}).second) return {};
            }
            return result;
        }

        bool import_payload(U::FStructProperty* property, U::UObject* owner, void* destination,
            const Guid& id, std::string_view class_path, int ammunition, std::string_view text) const
        {
            if (text.size() > max_item_bytes || !text.starts_with('(') || !text.ends_with(')') ||
                std::ranges::any_of(text, [](unsigned char unit) { return unit < 32 || unit == 127; }) ||
                id == Guid{} || ammunition < -1) return false;
            auto* expected = resolve_item(class_path);
            if (!expected) return false;
            const auto input = RC::to_wstring(text);
            const auto* end = property->ImportText_Direct(input.c_str(), destination, owner, U::PPF_Delimited, nullptr);
            const auto exact_weight = weight->GetPropertyValueInContainer(destination);
            if (end != input.data() + input.size() || identity(destination) != id ||
                type->GetObjectPropertyValue(type->ContainerPtrToValuePtr<void>(destination)) != expected ||
                ammo->GetPropertyValueInContainer(destination) != ammunition ||
                !std::isfinite(exact_weight)) return false;
            U::FString output;
            property->ExportTextItem_Direct(output, destination, nullptr, owner, U::PPF_Delimited);
            if (output.Len() < 2 || static_cast<std::size_t>(output.Len()) > max_item_bytes) return false;
            std::wstring corrected;
            std::wstring_view canonical{*output, static_cast<std::size_t>(output.Len())};
            return silverfish::barter_row_text::preserve_weight(canonical, corrected, exact_weight) && canonical == input;
        }

        bool import(U::FStructProperty* property, U::UObject* owner, void* destination,
            const catalog_api::NpcBarterOffer& offer) const
        {
            return offer.value >= 0 && std::isfinite(offer.weight) && offer.weight >= 0 && offer.weight <= 100'000 &&
                std::isfinite(offer.quote) && offer.quote >= 0 && offer.quote <= 1'000'000 &&
                import_payload(property, owner, destination, offer.guid, offer.item_class, offer.ammo, offer.row) &&
                value->GetPropertyValueInContainer(destination) == offer.value &&
                weight->GetPropertyValueInContainer(destination) == offer.weight &&
                never_drop->GetPropertyValueInContainer(destination) == offer.never_drop;
        }
    };

    struct Preferences
    {
        U::FMapProperty* property;
        U::FClassProperty* key;
        U::FDoubleProperty* value;
        U::FScriptMapLayout layout{};

        explicit Preferences(U::UObject* trader) :
            property(member<U::FMapProperty>(trader, STR("SpecificPreferences"))),
            key(property ? U::CastField<U::FClassProperty>(property->GetKeyProp()) : nullptr),
            value(property ? U::CastField<U::FDoubleProperty>(property->GetValueProp()) : nullptr) {}

        bool bind()
        {
            auto* base = find<U::UClass>(item_base);
            if (!key || !value || !base || key->GetMetaClass().Get() != base || key->GetArrayDim() != 1 ||
                value->GetArrayDim() != 1 || key->GetOffset_Internal() != 0 || value->GetSize() != sizeof(double) ||
                !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
            layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
                value->GetSize(), value->GetMinAlignment());
            return value->GetOffset_Internal() == layout.ValueOffset;
        }

        static bool bounded(const U::FScriptMap& map)
        {
            return map.Num() >= 0 && map.Num() <= static_cast<int>(max_preferences) &&
                map.Num() <= map.GetMaxIndex() && map.GetMaxIndex() <= 1024;
        }

        bool capture(U::UObject* actor, std::vector<catalog_api::NpcBarterPreference>& output) const
        {
            const auto* map = property->ContainerPtrToValuePtr<U::FScriptMap>(actor);
            if (!bounded(*map)) return false;
            std::set<std::string> encountered;
            for (int index = 0; index < map->GetMaxIndex(); ++index)
            {
                if (!map->IsValidIndex(index)) continue;
                const auto* entry = map->GetData(index, layout);
                auto* type = entry ? U::Cast<U::UClass>(key->GetObjectPropertyValue(entry)) : nullptr;
                if (!live(type) || !type->IsChildOf(key->GetMetaClass().Get())) return false;
                auto path = RC::to_utf8_string(type->GetPathName());
                const auto weight = value->GetPropertyValueInContainer(entry);
                if (!silverfish::content_paths::item_class(std::string_view{path}, 512) || !std::isfinite(weight) ||
                    weight <= 0 || weight > 100 || !encountered.emplace(path).second) return false;
                output.push_back({std::move(path), weight});
            }
            return output.size() == static_cast<std::size_t>(map->Num());
        }

        Value prepare(const std::vector<catalog_api::NpcBarterPreference>& stock) const
        {
            auto staged = allocate(property);
            if (!staged || stock.size() > max_preferences) return Value{nullptr, {property}};
            if (stock.empty()) return staged;
            auto lookup_key = allocate(key);
            if (!lookup_key) return Value{nullptr, {property}};
            auto* map = static_cast<U::FScriptMap*>(staged.get());
            const auto hash = [&](const void* data) { return key->GetValueTypeHash(data); };
            const auto equal = [&](const void* left, const void* right) { return key->Identical(left, right); };
            std::set<U::UClass*> seen;
            for (const auto& preference : stock)
            {
                auto* type = resolve_item(preference.item_class, true);
                if (!type || !std::isfinite(preference.weight) || preference.weight <= 0 ||
                    preference.weight > 100 || !seen.insert(type).second) return Value{nullptr, {property}};
                key->SetObjectPropertyValue(lookup_key.get(), type);
                const auto* weight = map->FindOrAdd(lookup_key.get(), layout, hash, equal,
                    [&](void* key_buffer, void* value_buffer) {
                        key->InitializeValue(key_buffer);
                        key->CopyCompleteValue(key_buffer, lookup_key.get());
                        value->InitializeValue(value_buffer);
                        value->SetPropertyValue(value_buffer, preference.weight);
                    });
                if (!weight || value->GetPropertyValue(weight) != preference.weight ||
                    map->FindValue(lookup_key.get(), layout, hash, equal) != weight) return Value{nullptr, {property}};
            }
            if (static_cast<std::size_t>(map->Num()) != stock.size()) return Value{nullptr, {property}};
            return staged;
        }
    };

    struct CatalogWidgets
    {
        U::UObject* panel{};
        U::UObject* cash{};
        U::FDoubleProperty* minimum{};
        U::UFunction* refresh{};
        U::UFunction* balance{};
    };

    U::UFunction* widget_method(U::UObject* widget, const U::TCHAR* path)
    {
        auto* function = find<U::UFunction>(path);
        if (!live(widget) || !function || function->GetOuterPrivate() != widget->GetClassPrivate() ||
            widget->GetClassPrivate()->GetFunctionByNameInChain(function->GetFName()) != function ||
            function->GetNumParms() || function->GetParmsSize() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static)) return nullptr;
        return function;
    }

    std::optional<CatalogWidgets> widget_layout(const Screen& current)
    {
        auto* widget = current.widget.Get();
        auto* panel = object_field(widget, STR("TraderInventoryPanel"));
        auto* box = object_field(widget, STR("SizeBox__AddCash"));
        auto* manager = object_field(widget, STR("ItemManager"));
        auto* minimum = member<U::FDoubleProperty>(widget, STR("Min Weapon Value"));
        auto* refresh = widget_method(panel, panel_refresh);
        auto* balance = widget_method(widget, widget_balance);
        if (!exact(panel, panel_type) || !exact(box, cash_box_type) || !exact(manager, manager_type) ||
            !minimum || !refresh || !balance || object_field(panel, STR("Target")) != current.trader.Get() ||
            object_field(panel, STR("ItemManager")) != manager || object_field(manager, STR("ParentScreen")) != widget)
            return {};
        return CatalogWidgets{panel, box, minimum, refresh, balance};
    }

    bool no_draft(U::UObject* widget, const ItemLayout& layout)
    {
        auto* cash = member<U::FIntProperty>(widget, STR("PlayerCashOffer"));
        auto* manager = object_field(widget, STR("ItemManager"));
        if (!cash || cash->GetPropertyValueInContainer(widget) != 0 || flag(manager, STR("HoldingItem")) != false ||
            flag(manager, STR("IsTakingItem")) != false || flag(manager, STR("IsSplittingStack")) != false) return false;
        for (const auto* name : {STR("PlayerOffer"), STR("TraderOffer")})
        {
            auto* list = member<U::FArrayProperty>(widget, name);
            if (!layout.row(list) || U::FScriptArrayHelper{list, list->ContainerPtrToValuePtr<void>(widget)}.Num() != 0)
                return false;
        }
        return true;
    }

    std::optional<std::vector<Selected>> selected(const ItemLayout& layout, U::UObject* baseline, U::UObject* live_owner,
        const U::TCHAR* store, U::UObject* widget, const U::TCHAR* offer_field, bool backpack)
    {
        const auto cap = backpack ? max_backpack : max_offers;
        const auto before = layout.amounts(baseline, STR("PlayerBackpack"), cap, backpack);
        const auto remaining = layout.amounts(live_owner, store, cap, backpack);
        const auto offered = layout.amounts(widget, offer_field, max_selection);
        auto* stock_row = layout.row(member<U::FArrayProperty>(baseline, STR("PlayerBackpack")));
        if (!before || !remaining || !offered || !stock_row) return {};

        // Stock splits use a fresh GUID in the offer and retain the source GUID
        // on the remainder. The exact source differences must add up to the offer.
        std::map<U::UClass*, int> quantities;
        for (const auto& [id, amount] : *offered)
        {
            if (remaining->contains(id)) return {};
            const auto source = before->find(id);
            if (source != before->end() &&
                (source->second.item != amount.item || amount.units < source->second.units ||
                 (source->second.units == amount.units && !layout.identical(stock_row, source->second.row, amount.row)))) return {};
            quantities[amount.item] += amount.units;
        }
        for (const auto& [id, amount] : *remaining)
        {
            const auto original = before->find(id);
            if (original == before->end() || original->second.item != amount.item || original->second.units < amount.units ||
                (original->second.units == amount.units && !layout.identical(stock_row, original->second.row, amount.row)))
                return {};
        }

        std::vector<Selected> result;
        for (const auto& [id, amount] : *before)
        {
            const auto rest = remaining->find(id);
            const int taken = amount.units - (rest == remaining->end() ? 0 : rest->second.units);
            if (!taken) continue;
            const auto total = quantities.find(amount.item);
            if (total == quantities.end() || taken > total->second || result.size() == max_selection ||
                layout.never_drop->GetPropertyValueInContainer(amount.row)) return {};
            auto name = RC::to_utf8_string(amount.item->GetPathName());
            if (!silverfish::content_paths::item_class(std::string_view{name}, 512)) return {};
            total->second -= taken;
            result.push_back({id, std::move(name), taken, amount.units, layout.ammo->GetPropertyValueInContainer(amount.row)});
        }
        if (std::ranges::any_of(quantities, [](const auto& entry) { return entry.second != 0; })) return {};
        return result;
    }

    std::optional<std::uint8_t> visibility(U::UObject* box)
    {
        engine::Call get{box, STR("/Script/UMG.Widget:GetVisibility"), 1, 1};
        auto* result = get.param<U::FEnumProperty>(STR("ReturnValue"), 0, 1, true);
        auto* type = result ? result->GetEnum().Get() : nullptr;
        if (!type || type->GetPathName() != slate_visibility) return {};
        get.invoke(box);
        const auto code = std::to_integer<std::uint8_t>(get.data[0]);
        return code <= 4 ? std::optional{code} : std::nullopt;
    }

    bool show_cash(U::UObject* box, std::uint8_t code)
    {
        engine::Call set{box, STR("/Script/UMG.Widget:SetVisibility"), 1, 1};
        auto* value = set.param<U::FEnumProperty>(STR("InVisibility"), 0, 1);
        auto* type = value ? value->GetEnum().Get() : nullptr;
        if (!type || type->GetPathName() != slate_visibility || code > 4) return false;
        set.copy_at(0, code);
        set.invoke(box);
        return visibility(box) == code;
    }

    bool widget_cards(const CatalogWidgets& widget, const ItemLayout& layout, U::FStructProperty* row_property,
        U::FScriptArrayHelper& projected)
    {
        auto* property = member<U::FArrayProperty>(widget.panel, STR("Cards"));
        auto* element = property ? U::CastField<U::FObjectProperty>(property->GetInner()) : nullptr;
        if (!element || element->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/UMG.Widget"))) return false;
        U::FScriptArrayHelper cards(property, property->ContainerPtrToValuePtr<void>(widget.panel));
        if (cards.Num() != projected.Num()) return false;
        std::map<Guid, const void*> expected;
        for (int index = 0; index < projected.Num(); ++index)
        {
            const auto* item = projected.GetRawPtr(index);
            if (!expected.emplace(layout.identity(item), item).second) return false;
        }
        for (int index = 0; index < cards.Num(); ++index)
        {
            auto* card = element->GetObjectPropertyValue(cards.GetRawPtr(index));
            auto* item = member<U::FStructProperty>(card, STR("Item"));
            if (!exact(card, card_type) || !item || item->GetStruct().Get() != layout.schema ||
                object_field(card, STR("InventoryWidget")) != widget.panel ||
                object_field(card, STR("ItemManager")) != object_field(widget.panel, STR("ItemManager"))) return false;
            const auto* shown = item->ContainerPtrToValuePtr<void>(card);
            const auto found = expected.find(layout.identity(shown));
            if (found == expected.end() || !layout.identical(row_property, found->second, shown)) return false;
            expected.erase(found);
        }
        return expected.empty();
    }

    bool restore_catalog(Screen& current)
    {
        if (!current.backup) return true;
        auto& backup = *current.backup;
        auto* trader = current.trader.Get();
        if (!exact(trader, barter::trader_class) || trader->GetWorld() != current.room.world.Get()) return false;
        auto* save_enabled = member<U::FBoolProperty>(trader, STR("Save"));
        auto* accepts = member<U::FBoolProperty>(trader, STR("AcceptCash"));
        auto* seed = member<U::FIntProperty>(trader, STR("RngSeed"));
        auto* minimum = member<U::FDoubleProperty>(trader, STR("MinWeaponValue"));
        auto* inventory = member<U::FArrayProperty>(trader, STR("Inventory"));
        auto* original = member<U::FArrayProperty>(backup.inventory.get(), STR("PlayerBackpack"));
        ItemLayout layout;
        Preferences preferences{trader};
        if (!save_enabled || !accepts || !seed || !minimum || !layout.bind() || !layout.row(inventory) || !layout.row(original) ||
            !preferences.bind() || save_enabled->GetPropertyValueInContainer(trader)) return false;
        Value old_tastes{nullptr, {preferences.property}};
        try { old_tastes = preferences.prepare(backup.preferences); }
        catch (const std::exception&) {}
        auto* actual_tastes = preferences.property->ContainerPtrToValuePtr<void>(trader);
        const auto* before = original->ContainerPtrToValuePtr<void>(backup.inventory.get());
        auto* items = inventory->ContainerPtrToValuePtr<void>(trader);
        inventory->CopyCompleteValue(items, before);
        if (old_tastes) preferences.property->CopyCompleteValue(actual_tastes, old_tastes.get());
        accepts->SetPropertyValueInContainer(trader, backup.accepts_cash);
        seed->SetPropertyValueInContainer(trader, backup.seed);
        minimum->SetPropertyValueInContainer(trader, backup.minimum);
        save_enabled->SetPropertyValueInContainer(trader, current.stock_saving);

        if (same_widget(current) && menus(current.room.controller.Get(), current.widget.Get()).present)
        {
            if (const auto widget = widget_layout(current))
            {
                widget->minimum->SetPropertyValueInContainer(current.widget.Get(), backup.widget_minimum);
                show_cash(widget->cash, backup.cash_visibility);
                widget->panel->ProcessEvent(widget->refresh, nullptr);
                current.widget.Get()->ProcessEvent(widget->balance, nullptr);
            }
        }
        return save_enabled->GetPropertyValueInContainer(trader) == current.stock_saving &&
            inventory->Identical(items, before) && old_tastes && preferences.property->Identical(actual_tastes, old_tastes.get());
    }

    std::string_view paint_catalog(Screen& current, const catalog_api::NpcBarterCatalog& catalog)
    {
        if (catalog.stock_id == Guid{} || (current.backup && current.stock_id != catalog.stock_id) ||
            catalog.cash < 0 || !std::isfinite(catalog.minimum_weapon_value) ||
            catalog.minimum_weapon_value < 0 || catalog.minimum_weapon_value > 1'000'000 ||
            catalog.items.size() > max_offers || catalog.preferences.size() > max_preferences)
            return "barter_view_catalog_bounds";
        const auto cash = silverfish::resident_wallet::Wallet::read_balances(current.room.save.Get());
        if (!cash || cash->cash != catalog.cash) return "barter_view_waiting_for_wallet";

        auto* trader = current.trader.Get();
        auto* widget = current.widget.Get();
        auto* inventory = member<U::FArrayProperty>(trader, STR("Inventory"));
        auto* save_enabled = member<U::FBoolProperty>(trader, STR("Save"));
        auto* seed = member<U::FIntProperty>(trader, STR("RngSeed"));
        auto* minimum = member<U::FDoubleProperty>(trader, STR("MinWeaponValue"));
        auto* accepts = member<U::FBoolProperty>(trader, STR("AcceptCash"));
        ItemLayout layout;
        if (!layout.bind()) return "barter_view_stock_item_schema";
        auto* row_property = layout.row(inventory);
        const auto ui = widget_layout(current);
        if (!row_property || !save_enabled || !seed || !minimum || !accepts || !ui || !no_draft(widget, layout))
            return "barter_view_stock_widget_or_draft_unavailable";
        const auto original_visibility = visibility(ui->cash);
        Preferences preferences{trader};
        if (!original_visibility || !preferences.bind()) return "barter_view_stock_preferences_or_cash_schema";

        auto imports = make_frame();
        auto* staged_rows = member<U::FArrayProperty>(imports.get(), STR("PlayerBackpack"));
        auto player = make_frame();
        auto* player_snapshot = member<U::FArrayProperty>(player.get(), STR("PlayerBackpack"));
        auto* player_backpack = member<U::FArrayProperty>(current.room.save.Get(), STR("PlayerBackpack"));
        if (!layout.row(staged_rows) || !layout.row(player_snapshot) || !layout.row(player_backpack))
            return "barter_view_stock_before_image_unavailable";
        auto* actual_inventory = inventory->ContainerPtrToValuePtr<void>(trader);
        U::FScriptArrayHelper stock(inventory, actual_inventory);
        if (stock.Num() < 0 || stock.Num() > static_cast<int>(max_offers)) return "barter_view_stock_before_image_bounds";
        const auto before_stock = allocate(inventory);
        if (!before_stock) return "barter_view_stock_before_image_unavailable";
        inventory->CopyCompleteValue(before_stock.get(), actual_inventory);
        std::optional<RenderBackup> original;
        if (!current.backup)
        {
            original.emplace();
            original->inventory = make_frame();
            auto* original_rows = member<U::FArrayProperty>(original->inventory.get(), STR("PlayerBackpack"));
            if (!layout.row(original_rows) || !preferences.capture(trader, original->preferences))
                return "barter_view_stock_before_image_unavailable";
            auto* stock_backup = original_rows->ContainerPtrToValuePtr<void>(original->inventory.get());
            original_rows->CopyCompleteValue(stock_backup, actual_inventory);
            if (!original_rows->Identical(stock_backup, actual_inventory)) return "barter_view_stock_before_image_unverified";
            original->seed = seed->GetPropertyValueInContainer(trader);
            original->minimum = minimum->GetPropertyValueInContainer(trader);
            original->widget_minimum = ui->minimum->GetPropertyValueInContainer(widget);
            original->accepts_cash = accepts->GetPropertyValueInContainer(trader);
            original->cash_visibility = *original_visibility;
            if (!std::isfinite(original->minimum) || !std::isfinite(original->widget_minimum))
                return "barter_view_stock_minimum_unqualified";
        }
        const auto* backpack = player_backpack->ContainerPtrToValuePtr<void>(current.room.save.Get());
        U::FScriptArrayHelper personal(player_backpack, backpack);
        if (personal.Num() < 0 || personal.Num() > static_cast<int>(max_backpack)) return "barter_view_player_before_image_bounds";
        auto* player_copy = player_snapshot->ContainerPtrToValuePtr<void>(player.get());
        player_snapshot->CopyCompleteValue(player_copy, backpack);
        if (!player_snapshot->Identical(player_copy, backpack)) return "barter_view_player_before_image_unverified";

        U::FScriptArrayHelper staged(staged_rows, staged_rows->ContainerPtrToValuePtr<void>(imports.get()));
        std::set<Guid> seen;
        std::size_t text_bytes{};
        for (const auto& offer : catalog.items)
        {
            if (offer.guid == Guid{} || !seen.insert(offer.guid).second || offer.row.size() > max_catalog_bytes - text_bytes)
                return "barter_view_stock_item_bounds";
            text_bytes += offer.row.size();
            if (!layout.import(row_property, trader, staged.GetRawPtr(staged.AddValue()), offer))
                return "barter_view_stock_item_unverified";
        }
        const auto tastes = preferences.prepare(catalog.preferences);
        if (!tastes) return "barter_view_stock_preferences_unverified";

        auto* world = static_cast<U::UWorld*>(current.room.world.Get());
        const auto& room = current.room;
        if (!guest::ordinary_visit_matches(world, room.session, room.visit, room.map, room.scope) ||
            !linked_menu(current, world) || menus(room.controller.Get(), widget).top != widget ||
            !inventory->Identical(actual_inventory, before_stock.get()) || !no_draft(widget, layout))
            return "barter_view_scope_changed";
        if (original) current.backup.emplace(std::move(*original));
        save_enabled->SetPropertyValueInContainer(trader, false);
        const auto* imported = staged_rows->ContainerPtrToValuePtr<void>(imports.get());
        auto* actual_tastes = preferences.property->ContainerPtrToValuePtr<void>(trader);
        inventory->CopyCompleteValue(actual_inventory, imported);
        preferences.property->CopyCompleteValue(actual_tastes, tastes.get());
        seed->SetPropertyValueInContainer(trader, catalog.seed);
        minimum->SetPropertyValueInContainer(trader, catalog.minimum_weapon_value);
        ui->minimum->SetPropertyValueInContainer(widget, catalog.minimum_weapon_value);
        accepts->SetPropertyValueInContainer(trader, catalog.accepts_cash);
        const auto desired = catalog.accepts_cash ? std::uint8_t{0} : std::uint8_t{1};
        if (!show_cash(ui->cash, desired)) return "barter_view_cash_control_unverified";
        ui->panel->ProcessEvent(ui->refresh, nullptr);
        widget->ProcessEvent(ui->balance, nullptr);
        if (!guest::ordinary_visit_matches(world, room.session, room.visit, room.map, room.scope) ||
            !linked_menu(current, world) || menus(room.controller.Get(), widget).top != widget ||
            !no_draft(widget, layout) || !inventory->Identical(actual_inventory, imported) ||
            !preferences.property->Identical(actual_tastes, tastes.get()) ||
            seed->GetPropertyValueInContainer(trader) != catalog.seed ||
            minimum->GetPropertyValueInContainer(trader) != catalog.minimum_weapon_value ||
            ui->minimum->GetPropertyValueInContainer(widget) != catalog.minimum_weapon_value ||
            accepts->GetPropertyValueInContainer(trader) != catalog.accepts_cash ||
            !player_snapshot->Identical(player_copy, backpack) ||
            !widget_cards(*ui, layout, row_property, staged) || !set_visibility(widget, 1.0f, true) ||
            render_opacity(widget) != 1.0f || engine::read_bool(widget, STR("/Script/UMG.Widget:GetIsEnabled")) != true)
            return "barter_view_stock_render_unverified";
        current.hidden = false;
        current.ready = true;
        current.player_baseline = std::move(player);
        current.stock_baseline = std::move(imports);
        current.stock_id = catalog.stock_id;
        return {};
    }

    std::string row(const Screen& current, std::string_view type, std::string_view state)
    {
        return std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", type, state, current.sequence,
            current.room.session, current.room.visit, current.room.map, current.room.pawn_name,
            current.identity.empty() ? "-" : current.identity);
    }

    void push_event(const Screen& current, std::string message)
    {
        constexpr std::size_t maximum = 4;
        if (events.size() >= maximum) events.pop_front();
        events.push_back({current.room.world, std::move(message)});
    }

    std::string guid_text(const Guid& id)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", id[0], id[1], id[2], id[3]);
    }

    std::string encode_selection(const std::vector<Selected>& rows)
    {
        if (rows.empty()) return "-";
        std::string result;
        for (const auto& line : rows)
        {
            if (!result.empty()) result.push_back(',');
            result.append(std::format("{}:{}", guid_text(line.guid), line.taken));
        }
        return result;
    }

    bool capture_draft(Screen& current)
    {
        if (!current.ready || current.retiring || current.pending || sequence >= max_sequence ||
            !current.player_baseline || !current.stock_baseline || current.stock_id == Guid{}) return false;
        auto* world = static_cast<U::UWorld*>(current.room.world.Get());
        auto* widget = current.widget.Get();
        const auto& room = current.room;
        if (!guest::ordinary_visit_matches(world, room.session, room.visit, room.map, room.scope) ||
            flag(current.room.pawn.Get(), STR("Dead")) != false || !linked_menu(current, world)) return false;
        auto* cash = member<U::FIntProperty>(widget, STR("PlayerCashOffer"));
        auto* manager = object_field(widget, STR("ItemManager"));
        if (!cash || flag(manager, STR("HoldingItem")) != false || flag(manager, STR("IsTakingItem")) != false ||
            flag(manager, STR("IsSplittingStack")) != false) return false;
        const auto paid = cash->GetPropertyValueInContainer(widget);
        const auto wallet = silverfish::resident_wallet::Wallet::read_balances(room.save.Get());
        if (!wallet || paid < 0 || paid > wallet->cash || (paid && flag(current.trader.Get(), STR("AcceptCash")) != true))
            return false;

        ItemLayout layout;
        if (!layout.bind()) return false;
        auto give = selected(layout, current.player_baseline.get(), room.save.Get(), STR("PlayerBackpack"),
            widget, STR("PlayerOffer"), true);
        auto receive = selected(layout, current.stock_baseline.get(), current.trader.Get(), STR("Inventory"),
            widget, STR("TraderOffer"), false);
        if (!give || !receive || (give->empty() && (receive->empty() || !paid))) return false;
        for (const auto& item : *give)
            if (std::ranges::find(*receive, item.guid, &Selected::guid) != receive->end()) return false;

        auto message = std::format("native-npc-barter-confirm\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            sequence + 1, current.sequence, room.session, room.visit, room.map, room.pawn_name, current.identity,
            guid_text(current.stock_id), paid, encode_selection(*give), encode_selection(*receive));
        if (!set_visibility(widget, 1.0f, false)) return false;
        current.pending.emplace(Draft{++sequence, Clock::now() + wait_for_exchange, paid,
            std::move(*give), std::move(*receive), std::move(message)});
        push_event(current, current.pending->wire);
        return true;
    }

    bool equipped(const ItemLayout& layout, U::UObject* save, const Guid& guid)
    {
        auto* slots = member<U::FArrayProperty>(save, STR("PlayerEquipment"));
        if (!layout.row(slots)) return true;
        U::FScriptArrayHelper rows(slots, slots->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() > 32) return true;
        for (int index = 0; index < rows.Num(); ++index)
            if (layout.identity(rows.GetRawPtr(index)) == guid) return true;
        for (const auto* name : {STR("PlayerArmor"), STR("PlayerHelmet")})
        {
            auto* item = member<U::FStructProperty>(save, name);
            if (!item || item->GetStruct().Get() != layout.schema ||
                layout.identity(item->ContainerPtrToValuePtr<void>(save)) == guid) return true;
        }
        return false;
    }

    bool stage_transfer(const ItemLayout& layout, U::FStructProperty* row_property, U::UObject* save,
        U::FScriptArrayHelper& rows, const catalog_api::NpcBarterTransfer& transfer, bool from_player,
        const std::map<Guid, ItemLayout::Amount>* restored)
    {
        const auto& guid = from_player ? transfer.source_guid : transfer.transferred_guid;
        const bool partial = transfer.units < transfer.source_units;
        int index = -1;
        for (int slot = 0; slot < rows.Num(); ++slot)
        {
            if (layout.identity(rows.GetRawPtr(slot)) != guid) continue;
            if (index != -1) return false;
            index = slot;
        }
        if (equipped(layout, save, guid)) return false;
        if (from_player && restored)
        {
            const auto original = restored->find(guid);
            if (index < 0 || original == restored->end() ||
                !layout.identical(row_property, rows.GetRawPtr(index), original->second.row)) return false;
        }
        if (from_player && !partial)
        {
            if (!transfer.guest_row.empty()) return false;
            if (!restored) return index == -1;
            rows.RemoveValues(index, 1);
            return true;
        }
        if (from_player ? index < 0 : index != -1 || rows.Num() >= static_cast<int>(max_backpack)) return false;
        const int ammunition = from_player ? transfer.source_units - transfer.units :
            partial ? transfer.units : transfer.source_ammo;
        auto typed = allocate(row_property);
        if (!typed || !layout.import_payload(row_property, save, typed.get(), guid, transfer.item_class,
                                            ammunition, transfer.guest_row)) return false;
        auto* target = rows.GetRawPtr(from_player ? index : rows.AddValue());
        row_property->CopyCompleteValue(target, typed.get());
        return layout.identical(row_property, target, typed.get());
    }

    bool valid_settlement(const Draft& draft, const catalog_api::NpcBarterResult& outcome)
    {
        return outcome.exchanged && outcome.wallet_after >= 0 &&
            static_cast<std::int64_t>(outcome.wallet_after) + draft.cash == outcome.wallet_before &&
            outcome.transfers.size() == draft.give.size() + draft.receive.size();
    }

    bool stage_exchange(const Draft& draft, const catalog_api::NpcBarterResult& outcome, const ItemLayout& layout,
        U::FArrayProperty* backpack, U::UObject* save, void* proposal,
        const std::map<Guid, ItemLayout::Amount>* restored = nullptr)
    {
        U::FScriptArrayHelper staged(backpack, proposal);
        auto* row_property = layout.row(backpack);
        std::set<Guid> seen, delivered;
        for (const auto& transfer : outcome.transfers)
        {
            const bool from_player = transfer.direction == catalog_api::NpcBarterDirection::from_guest;
            const auto& chosen = from_player ? draft.give : draft.receive;
            const auto item = std::ranges::find(chosen, transfer.source_guid, &Selected::guid);
            if (item == chosen.end() || transfer.item_class != item->item_class || transfer.units != item->taken ||
                transfer.source_units != item->before || transfer.source_ammo != item->ammo ||
                transfer.transferred_guid == Guid{} || !seen.insert(transfer.source_guid).second ||
                !delivered.insert(transfer.transferred_guid).second ||
                (transfer.transferred_guid == transfer.source_guid) != (item->taken == item->before) ||
                !stage_transfer(layout, row_property, save, staged, transfer, from_player, restored))
                return false;
        }
        return true;
    }

    bool dismiss_confirmation(const Screen& current)
    {
        auto* widget = current.widget.Get();
        auto* controller = current.room.controller.Get();
        auto stack = menus(controller, widget);
        if (stack.valid && owned_confirmation(stack.top, widget))
        {
            constexpr auto cancel = STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C:"
                "BndEvt__ConfirmationScreen_Button_Cancel_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature");
            auto* action = widget_method(stack.top, cancel);
            if (!action) return false;
            stack.top->ProcessEvent(action, nullptr);
            stack = menus(controller, widget);
        }
        return stack.valid && stack.top == widget;
    }

    void retain_exchange(Screen& current, bool settled)
    {
        retained_exchange.emplace(RetainedExchange{current.room, current.identity, current.sequence,
            current.stock_id, std::move(*current.pending), settled ? StockFrame{} : std::move(current.player_baseline),
            settled});
    }

    std::string_view settle(Screen& current, const catalog_api::NpcBarterResult& outcome)
    {
        const auto& draft = *current.pending;
        if (!valid_settlement(draft, outcome)) return "barter_view_exchange_receipt_invalid";
        auto* world = static_cast<U::UWorld*>(current.room.world.Get());
        auto* widget = current.widget.Get();
        auto* save = current.room.save.Get();
        auto* instance = current.room.instance.Get();
        const auto live_scope = [&] {
            return guest::ordinary_visit_matches(world, current.room.session, current.room.visit, current.room.map,
                current.room.scope) && linked_menu(current, world) &&
                menus(current.room.controller.Get(), widget).top == widget;
        };

        ItemLayout layout;
        auto* backpack = member<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* give = member<U::FArrayProperty>(widget, STR("PlayerOffer"));
        auto* receive = member<U::FArrayProperty>(widget, STR("TraderOffer"));
        auto* cash = member<U::FIntProperty>(widget, STR("PlayerCashOffer"));
        auto* carry = widget_method(instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"));
        auto* weight = member<U::FDoubleProperty>(current.room.pawn.Get(), STR("Inventory_CarryWeight"));
        auto* manager = object_field(widget, STR("ItemManager"));
        auto* backpack_panel = object_field(widget, STR("BackpackPanel"));
        auto* player_panel = object_field(widget, STR("PlayerOfferPanel"));
        auto* trader_panel = object_field(widget, STR("TraderOfferPanel"));
        const auto panels = {backpack_panel, player_panel, trader_panel};
        auto* refresh = widget_method(backpack_panel, panel_refresh);
        auto* unlock = widget_method(widget, STR("/Game/Classes/GUI/New/BarterScreen.BarterScreen_C:UnlockPanels"));
        if (!layout.bind() || !layout.row(backpack) || !layout.row(give) || !layout.row(receive) || !cash || !carry || !weight ||
            !exact(manager, manager_type) || std::ranges::any_of(panels, [&](auto* panel) {
                return !exact(panel, panel_type) || object_field(panel, STR("ItemManager")) != manager;
            }) ||
            !refresh || !unlock || !dismiss_confirmation(current) || !live_scope()) return "barter_view_exchange_stock_unavailable";
        const auto staged_give = selected(layout, current.player_baseline.get(), save, STR("PlayerBackpack"),
            widget, STR("PlayerOffer"), true);
        const auto staged_receive = selected(layout, current.stock_baseline.get(), current.trader.Get(), STR("Inventory"),
            widget, STR("TraderOffer"), false);
        if (!staged_give || *staged_give != draft.give || !staged_receive || *staged_receive != draft.receive ||
            cash->GetPropertyValueInContainer(widget) != draft.cash) return "barter_view_exchange_draft_changed";

        auto* bag = backpack->ContainerPtrToValuePtr<void>(save);
        auto* player_offer = give->ContainerPtrToValuePtr<void>(widget);
        auto* trader_offer = receive->ContainerPtrToValuePtr<void>(widget);
        const auto bag_before = allocate(backpack);
        const auto proposal = allocate(backpack);
        const auto give_before = allocate(give);
        const auto receive_before = allocate(receive);
        if (!bag_before || !proposal || !give_before || !receive_before) return "barter_view_exchange_storage_unavailable";
        backpack->CopyCompleteValue(bag_before.get(), bag);
        backpack->CopyCompleteValue(proposal.get(), bag);
        give->CopyCompleteValue(give_before.get(), player_offer);
        receive->CopyCompleteValue(receive_before.get(), trader_offer);
        if (!stage_exchange(draft, outcome, layout, backpack, save, proposal.get()))
            return "barter_view_exchange_item_unverified";
        if (!live_scope() || !backpack->Identical(bag, bag_before.get()) || !give->Identical(player_offer, give_before.get()) ||
            !receive->Identical(trader_offer, receive_before.get()) || cash->GetPropertyValueInContainer(widget) != draft.cash)
            return "barter_view_exchange_draft_changed";
        if (!set_visibility(widget, 0.0f, false)) return "barter_view_exchange_hide_unavailable";
        current.hidden = true;

        const auto update = [&] {
            instance->ProcessEvent(carry, nullptr);
            for (auto* panel : panels)
            {
                if (!live_scope()) return false;
                panel->ProcessEvent(refresh, nullptr);
            }
            if (!live_scope()) return false;
            widget->ProcessEvent(unlock, nullptr);
            const double mass = weight->GetPropertyValueInContainer(current.room.pawn.Get());
            return live_scope() && std::isfinite(mass) && mass >= 0;
        };
        try
        {
            // Retire the stock reservations first. Otherwise stock CloseMenu
            // would return a second copy of a settled player offer.
            U::FScriptArrayHelper(give, player_offer).EmptyValues();
            U::FScriptArrayHelper(receive, trader_offer).EmptyValues();
            cash->SetPropertyValueInContainer(widget, 0);
            backpack->CopyCompleteValue(bag, proposal.get());
            if (update() && backpack->Identical(bag, proposal.get()) && no_draft(widget, layout))
            {
                // The worker can retry this exact receipt after the widget closes.
                retain_exchange(current, true);
                current.pending.reset();
                current.ready = false;
                current.expires = Clock::now() + wait_for_catalog;
                return {};
            }
        }
        catch (const std::exception&) {}
        if (live_scope())
        {
            backpack->CopyCompleteValue(bag, bag_before.get());
            give->CopyCompleteValue(player_offer, give_before.get());
            receive->CopyCompleteValue(trader_offer, receive_before.get());
            cash->SetPropertyValueInContainer(widget, draft.cash);
            if (update() && backpack->Identical(bag, bag_before.get()) && give->Identical(player_offer, give_before.get()) &&
                receive->Identical(trader_offer, receive_before.get()) && cash->GetPropertyValueInContainer(widget) == draft.cash)
                return "barter_view_exchange_rolled_back";
        }
        return "mutation_unverified_barter_view_exchange";
    }

    std::string_view settle_retained(U::UWorld* world, RetainedExchange& transaction, const catalog_api::NpcBarterResult& outcome)
    {
        const auto& room = transaction.room;
        auto* pawn = room.pawn.Get();
        auto* save = room.save.Get();
        auto* instance = room.instance.Get();
        if (!live(pawn) || !live(save) || !live(instance)) return "barter_view_exchange_scope_unavailable";
        const auto live_scope = [&] {
            return room.world.Get() == world && room.pawn.Get() == pawn && room.save.Get() == save &&
                room.instance.Get() == instance && object_field(pawn, STR("Save")) == save &&
                guest::ordinary_visit_matches(world, room.session, room.visit, room.map, room.scope);
        };
        if (!live_scope()) return "barter_view_exchange_scope_unavailable";
        if (transaction.settled) return {};
        if (!valid_settlement(transaction.draft, outcome)) return "barter_view_exchange_receipt_invalid";

        ItemLayout layout;
        auto* backpack = member<U::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* carry = widget_method(instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"));
        auto* weight = member<U::FDoubleProperty>(pawn, STR("Inventory_CarryWeight"));
        if (!layout.bind() || !layout.row(backpack) || !carry || !weight) return "barter_view_exchange_stock_unavailable";
        const auto original = layout.amounts(transaction.player_baseline.get(), STR("PlayerBackpack"), max_backpack, true);
        if (!original) return "barter_view_exchange_draft_changed";
        auto* bag = backpack->ContainerPtrToValuePtr<void>(save);
        const auto before = allocate(backpack);
        const auto proposal = allocate(backpack);
        if (!before || !proposal) return "barter_view_exchange_storage_unavailable";
        backpack->CopyCompleteValue(before.get(), bag);
        backpack->CopyCompleteValue(proposal.get(), bag);
        // Stock CloseMenu returned the offered rows. Debit only those exact rows.
        if (!stage_exchange(transaction.draft, outcome, layout, backpack, save, proposal.get(), &*original))
            return "barter_view_exchange_item_unverified";
        if (!live_scope() || !backpack->Identical(bag, before.get())) return "barter_view_exchange_draft_changed";
        backpack->CopyCompleteValue(bag, proposal.get());
        try
        {
            instance->ProcessEvent(carry, nullptr);
            if (live_scope() && backpack->Identical(bag, proposal.get()))
            {
                const auto mass = weight->GetPropertyValueInContainer(pawn);
                if (std::isfinite(mass) && mass >= 0)
                {
                    transaction.settled = true;
                    transaction.player_baseline.reset();
                    return {};
                }
            }
        }
        catch (const std::exception&) {}
        if (live_scope() && backpack->Identical(bag, proposal.get()))
        {
            backpack->CopyCompleteValue(bag, before.get());
            instance->ProcessEvent(carry, nullptr);
            if (live_scope() && backpack->Identical(bag, before.get())) return "barter_view_exchange_rolled_back";
        }
        return "mutation_unverified_barter_view_exchange";
    }

    bool release(bool preserve_pending = true)
    {
        if (!screen) return true;
        auto previous = std::move(*screen);
        screen.reset();
        auto* widget = previous.widget.Get();
        auto* controller = previous.room.controller.Get();
        if (same_widget(previous))
        {
            retired_menu = widget;
            auto stack = menus(controller, widget);
            if (stack.present && owned_confirmation(stack.top, widget))
            {
                close_top(controller);
                stack = menus(controller, widget);
            }
            if (stack.top == widget)
            {
                close_top(controller);
                stack = menus(controller, widget);
            }
            // A visible stock menu may still hold player-offered rows. Stock CloseMenu
            // must finish returning its reservations before restoring the trader's stock.
            if (previous.ready && stack.present && same_widget(previous))
            {
                previous.retiring = true;
                screen.emplace(std::move(previous));
                return false;
            }
        }
        bool restored{};
        try { restored = restore_catalog(previous); }
        catch (const std::exception&) {}
        if (preserve_pending && previous.pending && previous.player_baseline &&
            Clock::now() < previous.pending->expires)
            retain_exchange(previous, false);
        if (previous.hidden && same_widget(previous)) set_visibility(widget, previous.opacity, previous.enabled);
        if (previous.announced)
        {
            try { push_event(previous, row(previous, "native-npc-barter-event", "close")); }
            catch (const std::exception&) {}
        }
        return restored;
    }

    void announce(Screen& current)
    {
        if (current.announced) return;
        auto identity = silverfish::native_guest_item::shared_contact_identity(current.npc.Get());
        if (!safe_field(identity) || identity == "-") return;
        current.identity = std::move(identity);
        push_event(current, row(current, "native-npc-barter-event", "open"));
        current.announced = true;
    }

    void observe_menu(const silverfish::session_observation::Snapshot& snapshot)
    {
        if (retained_exchange && (retained_exchange->room.world.Get() != snapshot.world ||
                                 Clock::now() >= retained_exchange->draft.expires))
            retained_exchange.reset();
        const auto admitted = snapshot.pawns.empty() || !live(snapshot.server_connection)
            ? std::nullopt : guest::ordinary_visit(snapshot);
        if (!admitted || !live(admitted->save) || !safe_field(admitted->map) ||
            !safe_field(snapshot.pawns.front().name) || flag(snapshot.controller, STR("Loading")) != false ||
            flag(snapshot.pawns.front().actor, STR("Dead")) != false)
        {
            release();
            return;
        }
        if (retained_exchange && !lease_matches(retained_exchange->room, snapshot, *admitted))
            retained_exchange.reset();

        auto stack = menus(snapshot.controller, screen ? screen->widget.Get() : nullptr);
        if (screen)
        {
            if (!screen->retiring && stack.valid && stack.present && lease_matches(screen->room, snapshot, *admitted) &&
                linked_menu(*screen, snapshot.world) && (screen->ready || Clock::now() < screen->expires) &&
                (!screen->pending || Clock::now() < screen->pending->expires) &&
                (stack.top == screen->widget.Get() || owned_confirmation(stack.top, screen->widget.Get())))
            {
                announce(*screen);
                return;
            }
            release();
            if (screen) return;
            stack = menus(snapshot.controller, nullptr);
        }

        auto* widget = stack.top;
        if (auto* retired = retired_menu.Get(); retired && retired != widget && stack.valid &&
            !menus(snapshot.controller, retired).present) retired_menu = U::FWeakObjectPtr{};
        if (!stack.valid || sequence >= max_sequence || !exact(widget, barter::screen_class)) return;
        if (widget == retired_menu.Get()) return;
        auto* trader = object_field(widget, STR("Trader"));
        auto* npc = barter::linked_npc(trader, snapshot.world, false);
        auto* pawn = snapshot.pawns.front().actor;
        if (npc && flag(npc, STR("Alive")) == false && owned_menu(widget, pawn))
        {
            const U::FWeakObjectPtr corpse_menu{widget};
            if (close_top(snapshot.controller)) retired_menu = corpse_menu;
            return;
        }
        const auto stock_saving = flag(trader, STR("Save"));
        // Replicated NPCs use stock non-saving barter. Preserve that policy through repaint and close.
        if (!npc || flag(npc, STR("Alive")) != true || !stock_saving ||
            !silverfish::campaign_npc::is_actor_in_visible_world(static_cast<U::AActor*>(npc), snapshot.world) ||
            !owned_menu(widget, pawn)) return;
        Room room{snapshot.world, snapshot.controller, pawn, snapshot.server_connection, admitted->save,
            object_field(snapshot.world, STR("OwningGameInstance")), std::string{admitted->session}, std::string{admitted->visit},
            std::string{admitted->map}, std::string{admitted->scope}, snapshot.pawns.front().name};
        screen.emplace(Screen{std::move(room), widget, trader, npc, {}, ++sequence, Clock::now() + wait_for_catalog, *stock_saving});
        if (!same_widget(*screen) || !freeze(*screen))
        {
            screen.reset();
            return;
        }
        announce(*screen);
    }
}

namespace silverfish::native_npc_barter_view
{
    void observe(const session_observation::Snapshot& snapshot)
    {
        if (!U::IsInGameThreadRaw()) return;
        try { observe_menu(snapshot); }
        catch (const std::exception&) { release(); }
    }

    static bool matches(U::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::string_view owner)
    {
        if (!U::IsInGameThreadRaw() || !world || !screen || screen->retiring) return false;
        const auto& room = screen->room;
        return room.world.Get() == world && room.session == session && room.visit == visit && room.scope == scope &&
            screen->sequence == opened && screen->announced && screen->identity == owner &&
            guest::ordinary_visit_matches(world, session, visit, room.map, scope);
    }

    std::string_view apply_catalog(U::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::string_view owner, const borough_barter::NpcBarterCatalog& catalog)
    {
        constexpr auto wrong_scope = "barter_view_catalog_scope_unavailable";
        if (!matches(world, session, visit, scope, opened, owner)) return wrong_scope;
        const auto& room = screen->room;
        if (screen->ready) return "barter_view_stock_already_rendered";
        if (Clock::now() >= screen->expires || !linked_menu(*screen, world) ||
            menus(room.controller.Get(), screen->widget.Get()).top != screen->widget.Get()) return wrong_scope;
        std::string_view result;
        try { result = paint_catalog(*screen, catalog); }
        catch (const std::exception&) { result = "barter_view_stock_render_exception"; }
        if (result.empty() || result == "barter_view_waiting_for_wallet") return result;
        return release() ? result : "barter_view_stock_restore_unverified";
    }

    std::string_view apply_exchange(U::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::uint64_t confirmation, std::string_view owner,
        std::string_view stock_id, const borough_barter::NpcBarterResult& result)
    {
        constexpr auto wrong_scope = "barter_view_exchange_scope_unavailable";
        if (!confirmation || !U::IsInGameThreadRaw()) return wrong_scope;
        try
        {
            if (retained_exchange && retained_exchange->room.session == session && retained_exchange->room.visit == visit &&
                retained_exchange->room.scope == scope && retained_exchange->opened == opened &&
                retained_exchange->identity == owner && retained_exchange->draft.sequence == confirmation &&
                Clock::now() < retained_exchange->draft.expires && guid_text(retained_exchange->stock_id) == stock_id)
                return settle_retained(world, *retained_exchange, result);
            if (!matches(world, session, visit, scope, opened, owner)) return wrong_scope;
            if (guid_text(screen->stock_id) != stock_id || !linked_menu(*screen, world)) return wrong_scope;
            if (!screen->pending || screen->pending->sequence != confirmation ||
                Clock::now() >= screen->pending->expires) return wrong_scope;
            return settle(*screen, result);
        }
        catch (const std::exception&) { return "barter_view_exchange_exception"; }
    }

    std::string_view refuse_exchange(U::UWorld* world, std::string_view session, std::string_view visit,
        std::string_view scope, std::uint64_t opened, std::uint64_t confirmation, std::string_view owner, bool busy)
    {
        if (!matches(world, session, visit, scope, opened, owner) ||
            (confirmation ? (!screen->pending || screen->pending->sequence != confirmation)
                          : (!busy || screen->pending || screen->ready)))
            return "barter_view_refusal_scope_unavailable";
        const auto pawn = screen->room.pawn;
        const auto area = screen->room.map;
        try
        {
            const bool closed = release(false);
            if (busy && guest::ordinary_visit_matches(world, session, visit, area, scope) &&
                !stock_alert::show(pawn.Get(), silverfish::stock_trade_menu::busy_message))
                return "barter_view_busy_alert_unavailable";
            return closed ? std::string_view{} : "barter_view_refusal_close_pending";
        }
        catch (const std::exception&) { return "barter_view_refusal_exception"; }
    }

    std::string rows(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !world || !screen || screen->retiring || screen->room.world.Get() != world) return {};
        const auto state = screen->pending ? "confirming" : screen->ready ? "ready" :
            screen->announced ? "opening" : "waiting-identity";
        auto result = row(*screen, "native-npc-barter-session", state);
        if (screen->pending) result += screen->pending->wire;
        return result;
    }

    std::string take_event(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || !world) return {};
        while (!events.empty())
        {
            auto event = std::move(events.front());
            events.pop_front();
            if (event.world.Get() == world) return std::move(event.row);
        }
        return {};
    }

    void intercept(U::Hook::TCallbackIterationData<void>& iteration, U::UObject* receiver, U::UFunction* function)
    {
        if (!screen || !receiver || !function || !U::IsInGameThreadRaw() || iteration.OriginalFunctionCallPrevented() ||
            receiver != screen->widget.Get()) return;
        static const U::FName name{STR("CompleteTrade"), U::FNAME_Add};
        if (function->GetFName() != name || !same_widget(*screen) || function != find<U::UFunction>(complete_trade) ||
            function->GetNumParms() || function->GetParmsSize() ||
            function->GetReturnProperty() || function->GetOuterPrivate() != receiver->GetClassPrivate() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        const auto stack = menus(screen->room.controller.Get(), receiver);
        if (!stack.valid || !stack.present || (stack.top != receiver && !owned_confirmation(stack.top, receiver))) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented() || !screen->ready || screen->pending || screen->retiring) return;
        try
        {
            if (!capture_draft(*screen)) screen->retiring = true;
        }
        catch (const std::exception&) { if (screen) screen->retiring = true; }
    }

    void clear_ordinary(U::UWorld* world)
    {
        if (!U::IsInGameThreadRaw() || (world && screen && screen->room.world.Get() != world)) return;
        release(false);
        if (!world || (retained_exchange && retained_exchange->room.world.Get() == world)) retained_exchange.reset();
    }
}
