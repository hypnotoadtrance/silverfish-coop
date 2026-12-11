// Included only in the isolated stock zone verification translation unit.
#include "finite_shop.hpp"
#include "shop_view.hpp"
#include "stock_wallet.hpp"
#include "weather_reflection.hpp"

#include <Unreal/FText.hpp>
#include <Unreal/Property/FTextProperty.hpp>

namespace silverfish::stock_door_fixture
{
    std::string_view press(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
    std::string_view press_host(RC::Unreal::UObject*, RC::Unreal::UObject*, const std::array<double, 3>&, const char*);
}

namespace
{
    namespace merchant_calls = silverfish::weather_reflection;
    using MerchantGuid = std::array<std::uint32_t, 4>;
    constexpr auto stock_merchant_flag = "SILVERFISH_COOP_NATIVE_STOCK_MERCHANT_PROOF";
    constexpr std::string_view stock_merchant_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_merchant_path = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.Shop_BP_C_2");
    constexpr auto stock_merchant_class = STR("/Game/Classes/Actors/Shop_BP.Shop_BP_C");
    constexpr auto stock_merchant_data = STR("/Game/Classes/Libraries/DataAssets/Merchants/Observitory_ShopData.Observitory_ShopData");
    constexpr auto stock_merchant_screen = STR("/Game/Classes/GUI/New/ShopScreen.ShopScreen_C");
    constexpr auto stock_merchant_panel = STR("/Game/Classes/GUI/New/Components/ShopPanel.ShopPanel_C");
    constexpr auto stock_merchant_backpack = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C");
    constexpr auto stock_merchant_manager = STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C");
    constexpr auto stock_merchant_context = STR("/Game/Classes/GUI/New/Components/ItemContextMenu.ItemContextMenu_C");
    constexpr auto stock_merchant_card = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
    constexpr auto stock_merchant_button = STR("/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C");
    constexpr auto stock_merchant_item = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto stock_merchant_save = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto stock_merchant_obrez = STR("/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C");
    constexpr auto stock_merchant_obrez_asset = STR("/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01");
    constexpr auto stock_merchant_ammo = STR("/Game/Classes/Items/Ammo_FullRifle_BP.Ammo_FullRifle_BP_C");
    constexpr int stock_merchant_rounds = 4;
    constexpr int stock_merchant_row_limit = 1024;

    struct MerchantSeed
    {
        U::FWeakObjectPtr world, pawn, detached_save;
        MerchantGuid rifle;
        std::size_t next_approach{};
    };
    MerchantSeed stock_merchant_seed;

    bool stock_merchant_fixture_enabled()
    {
        static const bool allowed = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_MERCHANT_PROOF");
        return allowed;
    }

    std::optional<MerchantGuid> stock_merchant_identity(std::string_view encoded)
    {
        if (encoded.size() != 32 || !std::ranges::all_of(encoded, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F');
        })) return {};
        MerchantGuid guid{};
        for (std::size_t part = 0; part < guid.size(); ++part)
        {
            const auto* begin = encoded.data() + 8 * part;
            const auto parsed = std::from_chars(begin, begin + 8, guid[part], 16);
            if (parsed.ec != std::errc{} || parsed.ptr != begin + 8) return {};
        }
        return guid == MerchantGuid{} ? std::nullopt : std::optional{guid};
    }

    std::string stock_merchant_identity(const MerchantGuid& guid)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    struct MerchantItems
    {
        U::UScriptStruct* row = find<U::UScriptStruct>(stock_merchant_item);
        U::FStructProperty* guid = field<U::FStructProperty>(row, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        U::FClassProperty* klass = field<U::FClassProperty>(row, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        U::FIntProperty* rounds = field<U::FIntProperty>(row, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        U::FIntProperty* value = field<U::FIntProperty>(row, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
        U::FStructProperty* payload = field<U::FStructProperty>(row, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));

        bool valid() const
        {
            return row && klass && rounds && value && guid && guid->GetSize() == sizeof(MerchantGuid) &&
                guid->GetStruct().Get() == find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")) &&
                payload && payload->GetStruct().Get() == find<U::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
        }

        MerchantGuid identity(const void* entry) const
        {
            MerchantGuid id{};
            std::memcpy(id.data(), guid->ContainerPtrToValuePtr<void>(entry), sizeof(id));
            return id;
        }

        U::UObject* type(const void* entry) const
        {
            return klass->GetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(entry));
        }

        U::FArrayProperty* array(U::UObject* owner, const U::TCHAR* name) const
        {
            auto* property = field<U::FArrayProperty>(owner, name);
            auto* entry = property ? U::CastField<U::FStructProperty>(property->GetInner()) : nullptr;
            return entry && entry->GetStruct().Get() == row ? property : nullptr;
        }

        struct Scan
        {
            int count{}, rounds{-1}, reserve{};
        };

        std::optional<Scan> scan(U::UObject* owner, const U::TCHAR* name, const MerchantGuid& wanted) const
        {
            auto* property = array(owner, name);
            if (!property || !valid()) return {};
            U::FScriptArrayHelper items(property, property->ContainerPtrToValuePtr<void>(owner));
            if (items.Num() < 0 || items.Num() > stock_merchant_row_limit) return {};
            auto* rifle = find<U::UClass>(stock_merchant_obrez);
            auto* ammo = find<U::UClass>(stock_merchant_ammo);
            Scan result;
            for (int index = 0; index < items.Num(); ++index)
            {
                const auto* item = items.GetRawPtr(index);
                const auto quantity = rounds->GetPropertyValueInContainer(item);
                auto* item_class = type(item);
                if (ammo && item_class == ammo)
                {
                    if (quantity < 0 || quantity > 1000000) return {};
                    result.reserve += quantity;
                }
                if (identity(item) != wanted) continue;
                if (!rifle || item_class != rifle) return {};
                ++result.count;
                result.rounds = quantity;
            }
            return result;
        }
    };

    std::optional<MerchantGuid> stock_merchant_seed_rifle(U::UObject* save, U::AActor* pawn,
        const MerchantItems& items, std::optional<MerchantGuid> identity = {})
    {
        auto* type = load_fixture_item_class(stock_merchant_obrez, stock_merchant_obrez_asset);
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        auto* backpack = items.array(save, STR("PlayerBackpack"));
        auto* library = find<U::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/"
            "FL_Inventory.Default__FL_Inventory_C"));
        auto* convert = find<U::UFunction>(STR("/Game/Classes/Libraries/Fuctions_Lib/"
            "FL_Inventory.FL_Inventory_C:ItemActorToStruct"));
        auto* actor = field<U::FObjectProperty>(convert, STR("ItemActor"));
        auto* context = field<U::FObjectProperty>(convert, STR("__WorldContext"));
        auto* out = field<U::FStructProperty>(convert, STR("Item"));
        auto* defaults_payload = field<U::FStructProperty>(defaults, STR("DataStruct"));
        if (!items.valid() || !defaults || !backpack || !library || !library->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !convert || convert->GetOuterPrivate() != library->GetClassPrivate() ||
            !convert->HasAnyFunctionFlags(U::FUNC_Static) || convert->HasAnyFunctionFlags(U::FUNC_Net | U::FUNC_Native) ||
            convert->GetNumParms() != 3 || convert->GetParmsSize() != 96 || convert->GetReturnProperty() ||
            !actor || actor->GetOffset_Internal() != 0 || !actor->GetPropertyClass().Get() ||
            !defaults->IsA(actor->GetPropertyClass().Get()) || !context || context->GetOffset_Internal() != 8 ||
            context->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/CoreUObject.Object")) ||
            !out || out->GetOffset_Internal() != 16 || out->GetSize() != 80 || out->GetStruct().Get() != items.row ||
            !out->HasAnyPropertyFlags(U::CPF_OutParm) || !defaults_payload ||
            defaults_payload->GetStruct().Get() != items.payload->GetStruct().Get()) return {};
        U::FScriptArrayHelper bag(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        if (bag.Num() < 0 || bag.Num() >= stock_merchant_row_limit) return {};
        struct Parameters
        {
            alignas(16) std::array<std::byte, 96> data{};
            U::FStructProperty* output;
            ~Parameters() { output->DestroyValue_InContainer(data.data()); }
        } args{{}, out};
        out->InitializeValue_InContainer(args.data.data());
        actor->SetObjectPropertyValue(actor->ContainerPtrToValuePtr<void>(args.data.data()), defaults);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(args.data.data()), pawn);
        library->ProcessEvent(convert, args.data.data());
        auto* result = out->ContainerPtrToValuePtr<void>(args.data.data());
        if (items.type(result) != type || items.value->GetPropertyValueInContainer(result) <= 0 ||
            !silverfish::native_guest_item::take_ammo_supported(type, stock_merchant_rounds)) return {};
        items.rounds->SetPropertyValueInContainer(result, stock_merchant_rounds);
        items.payload->CopyCompleteValue(items.payload->ContainerPtrToValuePtr<void>(result),
            defaults_payload->ContainerPtrToValuePtr<void>(defaults));
        if (identity)
            std::memcpy(items.guid->ContainerPtrToValuePtr<void>(result), identity->data(), sizeof(*identity));
        const auto id = items.identity(result);
        const auto before = items.scan(save, STR("PlayerBackpack"), id);
        if (id == MerchantGuid{} || !before || before->count != 0) return {};
        const auto index = bag.AddValues(1);
        out->CopyCompleteValue(bag.GetRawPtr(index), result);
        const auto check = items.scan(save, STR("PlayerBackpack"), id);
        if (check && check->count == 1 && check->rounds == stock_merchant_rounds) return id;
        bag.RemoveValues(index, 1);
        return {};
    }

    U::AActor* stock_merchant_remote(const Seat& seat, std::string_view name)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        const auto roster = session::observe_host_roster(world, stock_merchant_map, seat.controller.Get(),
            static_cast<U::AActor*>(seat.pawn.Get()));
        if (!roster.roster) return nullptr;
        const auto& guests = roster.roster->guests;
        const auto remote = name.empty() && guests.size() == 1 ? guests.begin() :
            std::ranges::find_if(guests, [&](const auto& member) {
                return name.empty() ? member.pawn && member.pawn == stock_merchant_seed.pawn.Get() :
                    member.pawn_name == name;
            });
        if (remote == guests.end() || remote->state != session::RosterMemberState::ready || !remote->pawn)
            return nullptr;
        auto* detached = object_field(remote->pawn, STR("Save"));
        auto* canonical = object_field(seat.instance.Get(), STR("SaveSlot_Ref"));
        return detached != canonical && exact(detached, stock_merchant_save) &&
            bool_field(remote->pawn, STR("Dead"), false) ? remote->pawn : nullptr;
    }

    bool stock_merchant_approach(const Seat& seat, U::AActor* pawn, U::AActor* shop, const FixtureVector& point,
        bool retry, std::size_t& next, double floor_trace_height = 300., U::AActor* other_shopper = nullptr)
    {
#ifdef SILVERFISH_PRIVATE_STOCK_CRATE
        auto* capsule = object_field(pawn, STR("CapsuleComponent"));
        auto* range = field<U::FDoubleProperty>(pawn, STR("InteractionRange"));
        merchant_calls::Call height{capsule, STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"), 1, 4};
        auto* result = height.param<U::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        CrateFixtureFloor floor;
        if (!exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != pawn ||
            !range || !result || !floor.qualified()) return false;
        height.invoke(capsule);
        const auto half_height = result->GetPropertyValueInContainer(height.data.data());
        const auto reach = range->GetPropertyValueInContainer(pawn);
        if (!std::isfinite(half_height) || half_height < 20 || half_height > 150 ||
            !std::isfinite(reach) || reach < 65. || reach > 1000.) return false;
        constexpr std::array offsets{
            std::array{0., -110.}, std::array{110., 0.}, std::array{0., 110.}, std::array{-110., 0.},
            std::array{70., 70.}, std::array{-70., -70.}, std::array{140., 70.}, std::array{-140., -70.},
            std::array{95., -110.}, std::array{-95., -110.}, std::array{0., -195.},
        };
        const auto occupied = other_shopper ? other_shopper->K2_GetActorLocation() : U::FVector{};
        const auto trace_top = other_shopper ? occupied.Z() - half_height + 45. : point[2] + floor_trace_height;
        const auto original = pawn->K2_GetActorLocation();
        const auto facing = pawn->K2_GetActorRotation();
        for (std::size_t attempt = 0; attempt < offsets.size(); ++attempt)
        {
            const auto candidate = (next + attempt) % offsets.size();
            const auto& offset = offsets[candidate];
            const auto x = point[0] + offset[0], y = point[1] + offset[1];
            if (retry && std::hypot(x - original.X(), y - original.Y()) < 65.) continue;
            if (other_shopper && std::hypot(x - occupied.X(), y - occupied.Y()) < 78.) continue;
            const auto ground = floor.ground(pawn, seat.pawn.Get(), shop, x, y, trace_top,
                point[2] - 380.);
            if (!ground) continue;
            const auto z = *ground + half_height + 2.;
            if (other_shopper && std::abs(z - occupied.Z()) > 24.) continue;
            if (std::hypot(offset[0], offset[1], z - point[2]) >= reach - 10. ||
                !pawn->K2_TeleportTo(U::FVector{x, y, z}, facing)) continue;
            const auto actual = pawn->K2_GetActorLocation();
            if (std::hypot(actual.X() - x, actual.Y() - y, actual.Z() - z) > 25. ||
                std::hypot(actual.X() - point[0], actual.Y() - point[1], actual.Z() - point[2]) >= reach) continue;
            merchant_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
            next = (candidate + 1) % offsets.size();
            return true;
        }
        if (pawn->K2_TeleportTo(original, facing))
            merchant_calls::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
#endif
        return false;
    }

    U::UFunction* stock_merchant_method(U::UObject* target, const U::TCHAR* name, int count, int bytes)
    {
        auto* call = live(target) ? target->GetClassPrivate()->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find}) : nullptr;
        if (!call || call->GetOuterPrivate() != target->GetClassPrivate() || call->GetNumParms() != count ||
            call->GetParmsSize() != bytes || call->GetReturnProperty() ||
            call->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return nullptr;
        return call;
    }

    struct MerchantMenu
    {
        U::UObject *screen{}, *manager{}, *backpack{}, *panel{};
        bool bind(const Seat& seat, U::UObject* shop)
        {
            ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
            if (stack.size() < 1 || stack.size() > 32) return false;
            screen = stack.at(stack.size() - 1);
            if (!exact(screen, stock_merchant_screen) || screen->GetWorld() != seat.world.Get() ||
                object_field(screen, STR("Shop")) != shop || !mounted(screen)) return false;
            merchant_calls::Call owner{screen, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
            if (!owner.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
            owner.invoke(screen);
            if (owner.output(0) != seat.pawn.Get()) return false;
            manager = object_field(screen, STR("ItemManager"));
            backpack = object_field(screen, STR("BackpackPanel"));
            panel = object_field(screen, STR("ShopPanel"));
            return exact(manager, stock_merchant_manager) && exact(backpack, stock_merchant_backpack) &&
                exact(panel, stock_merchant_panel) && object_field(manager, STR("ParentScreen")) == screen &&
                object_field(backpack, STR("ItemManager")) == manager && object_field(panel, STR("ItemManager")) == manager &&
                object_field(panel, STR("Target")) == shop;
        }

        U::UObject* card(const MerchantItems& items, const MerchantGuid& wanted, int expected_rounds,
            bool buyback = false) const
        {
            auto* source = buyback ? panel : backpack;
            ObjectArray cards(source, buyback ? STR("Cards_BuyBack") : STR("Cards"));
            if (cards.size() < 1 || cards.size() > stock_merchant_row_limit) return nullptr;
            U::UObject* found{};
            for (int index = 0; index < cards.size(); ++index)
            {
                auto* card = cards.at(index);
                auto* row = field<U::FStructProperty>(card, STR("Item"));
                if (!exact(card, stock_merchant_card) || !row || row->GetStruct().Get() != items.row ||
                    object_field(card, STR("InventoryWidget")) != source || object_field(card, STR("ItemManager")) != manager)
                    return nullptr;
                const auto* item = row->ContainerPtrToValuePtr<void>(card);
                if (items.identity(item) != wanted) continue;
                if (found || items.type(item) != find<U::UClass>(stock_merchant_obrez) ||
                    items.rounds->GetPropertyValueInContainer(item) != expected_rounds) return nullptr;
                found = card;
            }
            return found;
        }
    };

    std::optional<std::array<std::string_view, 13>> stock_merchant_state(std::string_view rows,
        std::string_view state)
    {
        const auto newline = rows.find('\n');
        if (newline == rows.npos) return {};
        auto first = rows.substr(0, newline);
        std::array<std::string_view, 13> fields;
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const auto tab = first.find('\t');
            if ((tab == first.npos) != (index == fields.size() - 1)) return {};
            fields[index] = first.substr(0, tab);
            if (tab != first.npos) first.remove_prefix(tab + 1);
        }
        if (fields[0] != "native-shop-view" || fields[1] != state || fields[3] != stock_merchant_map ||
            fields[12] != "stock") return {};
        return fields;
    }

    bool stock_merchant_take_label(U::UObject* button)
    {
        auto* block = object_field(button, STR("TextBlock_0"));
        if (!exact(block, STR("/Script/UMG.TextBlock"))) return false;
        const int size = U::FText::StaticSize();
        if (size <= 0 || size > U::FText::MaxStorageSize) return false;
        merchant_calls::Call read{block, STR("/Script/UMG.TextBlock:GetText"), 1, static_cast<std::size_t>(size)};
        auto* text = read.param<U::FTextProperty>(STR("ReturnValue"), 0, size, true);
        if (!text) return false;

        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetTextLibrary"));
        constexpr auto path = STR("/Script/Engine.KismetTextLibrary:EqualEqual_TextText");
        auto* function = find<U::UFunction>(path);
        const auto result_offset = 2 * static_cast<std::size_t>(size);
        if (!function || function->GetParmsSize() < result_offset + 1 || function->GetParmsSize() > result_offset + 8)
            return false;
        merchant_calls::Call equal{library, path, 3, function->GetParmsSize(), true};
        auto* result = equal.param<U::FBoolProperty>(STR("ReturnValue"), result_offset, 1, true);
        if (!result || !equal.param<U::FTextProperty>(STR("A"), 0, size) ||
            !equal.param<U::FTextProperty>(STR("B"), size, size)) return false;

        text->InitializeValue_InContainer(read.data.data());
        read.invoke(block);
        const auto displayed = U::FText::StealFromBuffer(read.data.data());
        if (!displayed.GetTextData()) return false;
        const U::FText expected{STR("TAKE AMMO")};
        displayed.CopyBorrowedTo(equal.data.data());
        expected.CopyBorrowedTo(equal.data.data() + size);
        equal.invoke(library);
        return result->GetPropertyValueInContainer(equal.data.data());
    }

    std::string_view stock_merchant_take(const MerchantMenu& menu, U::UObject* card)
    {
        auto* open = stock_merchant_method(menu.manager, STR("OpenContextMenu"), 1, sizeof(void*));
        auto* input = field<U::FObjectProperty>(open, STR("ItemCard"));
        if (!input || input->GetPropertyClass().Get() != find<U::UClass>(stock_merchant_card) ||
            input->GetOffset_Internal() != 0 || !input->HasAnyPropertyFlags(U::CPF_Parm))
            return "stock_shop_fixture_context_open_unavailable";
        menu.manager->ProcessEvent(open, &card);
        auto* context = object_field(menu.manager, STR("ItemContextMenu"));
        if (!exact(context, stock_merchant_context) || object_field(context, STR("Item Card")) != card ||
            object_field(context, STR("ItemManager")) != menu.manager)
            return "stock_shop_fixture_context_card_unverified";
        auto* button = object_field(context, STR("Button_SplitStack"));
        if (!exact(button, stock_merchant_button) ||
            merchant_calls::read_bool(button, STR("/Script/UMG.Widget:IsVisible")) != true)
            return "stock_shop_fixture_take_ammo_button_hidden";
        if (!stock_merchant_take_label(button)) return "stock_shop_fixture_take_ammo_label_unverified";
        auto* pressed = stock_merchant_method(context, STR(
            "BndEvt__ItemContextMenu_Button_SplitStack_K2Node_ComponentBoundEvent_7_Pressed__DelegateSignature"), 0, 0);
        if (!pressed) return "stock_shop_fixture_take_ammo_press_unavailable";
        context->ProcessEvent(pressed, nullptr);
        if (merchant_calls::read_bool(context, STR("/Script/UMG.Widget:IsVisible")) != false)
            return "stock_shop_fixture_take_ammo_context_still_visible";
        return {};
    }

    bool stock_merchant_drag(const MerchantMenu& menu, U::UObject* card, const MerchantItems& items,
        const MerchantGuid& wanted, U::UObject* target)
    {
        auto* hover = stock_merchant_method(menu.manager, STR("StartHoverCard"), 1, 8);
        auto* unhover = stock_merchant_method(menu.manager, STR("EndHoverCard"), 1, 8);
        auto* begin = stock_merchant_method(menu.manager, STR("InitiateItemTake"), 0, 0);
        auto* finish = stock_merchant_method(menu.manager, STR("FinalTakeItem"), 0, 0);
        auto* insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 12);
        if (!insert) insert = stock_merchant_method(menu.manager, STR("InsertItem"), 2, 16);
        const auto card_in = [&](U::UFunction* method) {
            auto* argument = field<U::FObjectProperty>(method, STR("Card"));
            return argument && argument->GetOffset_Internal() == 0 && argument->HasAnyPropertyFlags(U::CPF_Parm) &&
                argument->GetPropertyClass().Get() == find<U::UClass>(stock_merchant_card);
        };
        auto* destination = field<U::FObjectProperty>(insert, STR("InventoryWidget"));
        auto* index = field<U::FIntProperty>(insert, STR("Index"));
        auto* held = field<U::FStructProperty>(menu.manager, STR("HeldItem"));
        if (!card_in(hover) || !card_in(unhover) || !begin || !finish || !insert ||
            !destination || !destination->GetPropertyClass().Get() || !target->IsA(destination->GetPropertyClass().Get()) ||
            destination->GetOffset_Internal() != 0 || !destination->HasAnyPropertyFlags(U::CPF_Parm) ||
            !index || index->GetOffset_Internal() != sizeof(void*) || !index->HasAnyPropertyFlags(U::CPF_Parm) ||
            !held || held->GetStruct().Get() != items.row || !bool_field(menu.manager, STR("HoldingItem"), false)) return false;
        menu.manager->ProcessEvent(hover, &card);
        menu.manager->ProcessEvent(begin, nullptr);
        if (bool_field(menu.manager, STR("IsTakingItem"), true) && bool_field(menu.manager, STR("HoldingItem"), false))
            menu.manager->ProcessEvent(finish, nullptr);
        menu.manager->ProcessEvent(unhover, &card);
        if (!bool_field(menu.manager, STR("HoldingItem"), true) ||
            items.identity(held->ContainerPtrToValuePtr<void>(menu.manager)) != wanted) return false;
        struct { U::UObject* panel; std::int32_t index; } parameters{target, -1};
        menu.manager->ProcessEvent(insert, &parameters);
        return bool_field(menu.manager, STR("HoldingItem"), false);
    }

    std::optional<int> stock_merchant_card_price(U::UObject* card)
    {
        auto* label = object_field(card, STR("Value"));
        const auto size = U::FText::StaticSize();
        if (!exact(label, STR("/Script/UMG.TextBlock")) || size <= 0 || size > U::FText::MaxStorageSize) return {};
        merchant_calls::Call get_text{label, STR("/Script/UMG.TextBlock:GetText"), 1, static_cast<std::size_t>(size)};
        auto* result = get_text.param<U::FTextProperty>(STR("ReturnValue"), 0, size, true);
        if (!result) return {};
        result->InitializeValue_InContainer(get_text.data.data());
        get_text.invoke(label);
        const auto value = U::FText::StealFromBuffer(get_text.data.data());
        if (!value.GetTextData()) return {};
        const auto shown = value.ToFString();
        const std::wstring_view text{*shown, static_cast<std::size_t>(shown.Len())};
        if (text.size() < 2 || text.size() > 11 || text.front() != L'$') return {};
        std::int64_t amount{};
        for (auto digit : text.substr(1))
        {
            if (digit < L'0' || digit > L'9') return {};
            amount = amount * 10 + (digit - L'0');
        }
        return amount <= std::numeric_limits<int>::max() ? std::optional{static_cast<int>(amount)} : std::nullopt;
    }

    std::optional<int> stock_merchant_catalog_cards(const MerchantMenu& menu, std::string* quotes = nullptr)
    {
        constexpr std::array names{STR("Cards_Infinite"), STR("Cards_Limited"), STR("Cards_BuyBack")};
        std::optional<MerchantItems> items;
        std::vector<MerchantGuid> seen;
        if (quotes)
        {
            items.emplace();
            if (!items->valid()) return {};
        }
        int count{};
        for (const auto* name : names)
        {
            ObjectArray cards(menu.panel, name);
            if (cards.size() < 0 || cards.size() > 128) return {};
            for (int index = 0; index < cards.size(); ++index)
            {
                auto* card = cards.at(index);
                if (!exact(card, stock_merchant_card) || object_field(card, STR("InventoryWidget")) != menu.panel)
                    return {};
                if (!quotes) continue;
                auto* item = field<U::FStructProperty>(card, STR("Item"));
                if (!item || item->GetStruct().Get() != items->row) return {};
                const auto id = items->identity(item->ContainerPtrToValuePtr<void>(card));
                const auto price = stock_merchant_card_price(card);
                if (id == MerchantGuid{} || !price || std::ranges::find(seen, id) != seen.end()) return {};
                seen.push_back(id);
                quotes->append(std::format("{}\t{}\n", stock_merchant_identity(id), *price));
            }
            count += cards.size();
            if (count > 128) return {};
        }
        return count;
    }

    std::string close_stock_merchant_menu(const Seat& seat)
    {
        auto* controller = seat.controller.Get();
        auto* close = live(controller) ? controller->GetClassPrivate()->GetFunctionByNameInChain(
            U::FName{STR("CloseMenu"), U::FNAME_Find}) : nullptr;
        auto* result = field<U::FBoolProperty>(close, STR("Success"));
        if (!result || close->GetOuterPrivate() != controller->GetClassPrivate() || close->GetNumParms() != 1 ||
            close->GetParmsSize() != 1 || result->GetOffset_Internal() != 0 ||
            !result->HasAnyPropertyFlags(U::CPF_Parm) || !result->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm))
            return "stock_shop_fixture_close_unavailable";
        bool closed{};
        controller->ProcessEvent(close, &closed);
        ObjectArray stack(controller, STR("MenuStack"));
        return stack.size() == 0 ? "stock-shop-closed" : "stock_shop_fixture_close_unverified";
    }

    std::string stock_merchant_fixture_action(const Seat& seat, const ZoneFixtureRequest& request)
    {
        const auto role = seat.connection.Get() ? Role::client : Role::host;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        auto* instance = seat.instance.Get();
        if (!stock_merchant_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !bool_field(pawn, STR("Dead"), false) || !exact(save, stock_merchant_save) ||
            object_field(instance, STR("SaveSlot_Ref")) != save) return "stock_shop_fixture_scope_unavailable";
        auto* actor = find<U::UObject>(stock_merchant_path);
        if (!exact(actor, stock_merchant_class) || actor->GetPathName() != stock_merchant_path ||
            !silverfish::finite_shop::supports_stock_counter(world, actor) ||
            object_field(actor, STR("MerchantData")) != find<U::UObject>(stock_merchant_data))
            return "stock_shop_fixture_vendor_unavailable";
        auto* counter = static_cast<U::AActor*>(actor);
        auto* box = object_field(actor, STR("Box"));
        if (!exact(box, stock_box_type) || box->GetOuterPrivate() != actor) return "stock_shop_fixture_box_unavailable";
        const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "stock_shop_fixture_box_geometry_unavailable";
        const MerchantItems items;
        if (!items.valid()) return "stock_shop_fixture_item_schema";

        if (request.action == 57 && role == Role::host)
        {
            std::string_view remote_name = request.pawn;
            U::AActor* shopper = nullptr;
            const bool returning = remote_name.starts_with("rejoin|");
            if (returning)
            {
                remote_name.remove_prefix(std::string_view{"rejoin|"}.size());
                const auto separator = remote_name.find('|');
                if (separator == remote_name.npos || remote_name.substr(0, separator) == remote_name.substr(separator + 1))
                    return "stock_shop_fixture_distinct_shoppers_required";
                const auto shopper_name = remote_name.substr(separator + 1);
                shopper = shopper_name.empty() ? nullptr : stock_merchant_remote(seat, shopper_name);
                if (!shopper) return "stock_shop_fixture_exact_remote_unavailable";
                remote_name = remote_name.substr(0, separator);
            }
            if (remote_name.empty()) return "stock_shop_fixture_exact_remote_name_required";
            auto* remote = stock_merchant_remote(seat, remote_name);
            if (!remote) return "stock_shop_fixture_exact_remote_unavailable";
            if (returning)
            {
                std::size_t next{};
                if (!stock_merchant_approach(seat, remote, counter, *point, false, next, 300., shopper))
                    return "stock_shop_fixture_floor_unavailable";
                const auto where = remote->K2_GetActorLocation();
                return std::format("stock-shop-return-positioned\t{:.4f}\t{:.4f}\t{:.4f}",
                    where.X(), where.Y(), where.Z());
            }
            auto* detached = object_field(remote, STR("Save"));
            const bool retry = stock_merchant_seed.world.Get() == world && stock_merchant_seed.pawn.Get() == remote &&
                stock_merchant_seed.detached_save.Get() == detached;
            auto* previous = stock_merchant_seed.world.Get() == world ?
                static_cast<U::AActor*>(stock_merchant_seed.pawn.Get()) : nullptr;
            auto next = retry ? stock_merchant_seed.next_approach : 0;
            if (!stock_merchant_approach(seat, remote, counter, *point, retry, next, 300.,
                    previous != remote ? previous : nullptr))
                return "stock_shop_fixture_floor_unavailable";
            if (!retry)
            {
                const auto rifle = stock_merchant_seed_rifle(detached, remote, items);
                if (!rifle) return "stock_shop_fixture_stock_rifle_seed_unverified";
                stock_merchant_seed = {world, remote, detached, *rifle};
            }
            stock_merchant_seed.next_approach = next;
            const auto where = remote->K2_GetActorLocation();
            return std::format("stock-shop-positioned\t{}\t{:.4f}\t{:.4f}\t{:.4f}",
                stock_merchant_identity(stock_merchant_seed.rifle), where.X(), where.Y(), where.Z());
        }
        if ((request.action == 58 || request.action == 63) && role == Role::host)
        {
            MerchantMenu menu;
            if (request.action == 63)
                return menu.bind(seat, actor) ? close_stock_merchant_menu(seat) : "stock_shop_fixture_host_menu_unavailable";
            if (request.pawn == "observe")
            {
                if (menu.bind(seat, actor)) return "stock-shop-host-open";
                return ObjectArray(seat.controller.Get(), STR("MenuStack")).size() == 0 ?
                    "stock-shop-host-closed" : "stock_shop_fixture_unrelated_host_menu";
            }
            if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0)
                return "stock_shop_fixture_host_menu_busy";
            if (request.pawn == "stage")
            {
                static std::size_t approach = 2;
                return stock_merchant_approach(seat, pawn, counter, *point, true, approach)
                    ? "stock-shop-host-staged" : "stock_shop_fixture_host_floor_unavailable";
            }
            if (request.pawn != "open") return "stock_shop_fixture_host_action_unavailable";
            const auto pressed = silverfish::stock_door_fixture::press_host(pawn, box, *point, stock_merchant_flag);
            return pressed == "stock_interact_pressed" ? "stock-shop-host-interact-pressed" : std::string(pressed);
        }
        if (request.action == 58 && role == Role::client)
        {
            if (ObjectArray(seat.controller.Get(), STR("MenuStack")).size() != 0) return "stock_shop_fixture_guest_menu_busy";
            const auto pressed = silverfish::stock_door_fixture::press(pawn, box, *point, stock_merchant_flag);
            return pressed == "stock_interact_pressed" ? "stock-shop-interact-pressed" : std::string(pressed);
        }
        if (request.action == 62 && role == Role::host)
        {
            const auto rifle = stock_merchant_identity(request.pawn);
            auto* remote = stock_merchant_remote(seat, {});
            auto* detached = object_field(remote, STR("Save"));
            if (!rifle || !remote || stock_merchant_seed.world.Get() != world || stock_merchant_seed.pawn.Get() != remote ||
                stock_merchant_seed.detached_save.Get() != detached || stock_merchant_seed.rifle != *rifle)
                return "stock_shop_fixture_exact_seed_unavailable";
            const auto guest = items.scan(detached, STR("PlayerBackpack"), *rifle);
            const auto vendor = items.scan(actor, STR("BuyBackInventory"), *rifle);
            const auto host = items.scan(save, STR("PlayerBackpack"), *rifle);
            silverfish::stock_wallet::Wallet wallet;
            if (!guest || !vendor || !host || !wallet.bind(instance)) return "stock_shop_fixture_host_readback_unavailable";
            return std::format("stock-shop-host\t{}\t{}\t{}\t{}\t{}\t{}\t{}", guest->count, guest->rounds,
                guest->reserve, vendor->count, vendor->rounds, wallet.amount(instance), host->count);
        }
        if (role != Role::client || !silverfish::native_guest_item::inventory_bootstrap_ready(save))
            return "stock_shop_fixture_exact_guest_required";
        if (request.action == 64)
        {
            const auto guid = stock_merchant_identity(request.pawn);
            if (!guid || stock_merchant_seed_rifle(save, pawn, items, guid) != guid)
                return "stock_shop_fixture_local_rifle_seed_unverified";
            return std::format("stock-shop-local-seed\t{}", stock_merchant_identity(*guid));
        }
        MerchantMenu menu;
        const auto projection = silverfish::native_shop_view::rows(world);
        const auto state = stock_merchant_state(projection, "ready");
        if (!state || !menu.bind(seat, actor) || (*state)[4] != RC::to_utf8_string(pawn->GetFullName()) ||
            (*state)[5] != RC::to_utf8_string(actor->GetFullName())) return "stock_shop_fixture_waiting_for_exact_screen";
        if (request.action == 63) return close_stock_merchant_menu(seat);
        const auto rifle = stock_merchant_identity(request.pawn);
        const auto before = rifle ? items.scan(save, STR("PlayerBackpack"), *rifle) : std::nullopt;
        if (!before || before->count > 1) return "stock_shop_fixture_guest_rifle_readback_unavailable";
        if (request.action == 59)
        {
            const auto shown = stock_merchant_catalog_cards(menu);
            if (!shown || *shown < 1 || std::to_string(*shown) != (*state)[8] ||
                (before->count == 1 && !menu.card(items, *rifle, before->rounds))) return "stock_shop_fixture_widget_rows_unverified";
            return std::format("stock-shop-ready\t{}\t{}\t{}\t{}\t{}\t{}", (*state)[2], (*state)[6],
                *shown, before->count, before->rounds, before->reserve);
        }
        if (request.action == 65)
        {
            auto* card = before->count == 0 ? menu.card(items, *rifle, 0, true) : nullptr;
            if (!card || !stock_merchant_drag(menu, card, items, *rifle, menu.backpack))
                return "stock_shop_fixture_buyback_drag_unverified";
            const auto after = items.scan(save, STR("PlayerBackpack"), *rifle);
            if (!after || after->count != 0 || after->reserve != before->reserve)
                return "stock_shop_fixture_guest_mutated_before_settlement";
            return std::format("stock-shop-buyback-pressed\t{}", request.pawn);
        }
        if (request.action != 60 && request.action != 61) return "stock_shop_fixture_action_unavailable";
        const auto rounds = request.action == 60 ? stock_merchant_rounds : 0;
        auto* card = before->count == 1 && before->rounds == rounds ? menu.card(items, *rifle, rounds) : nullptr;
        if (!card) return "stock_shop_fixture_exact_rifle_card_unavailable";
        if (request.action == 60)
        {
            if (const auto error = stock_merchant_take(menu, card); !error.empty()) return std::string{error};
        }
        if (request.action == 61 && !stock_merchant_drag(menu, card, items, *rifle, menu.panel)) return "stock_shop_fixture_sell_drag_unverified";
        const auto after = items.scan(save, STR("PlayerBackpack"), *rifle);
        if (!after || after->count != 1 || after->rounds != rounds || after->reserve != before->reserve)
            return "stock_shop_fixture_guest_mutated_before_settlement";
        return std::format("{}\t{}", request.action == 60 ? "stock-shop-take-ammo-pressed" :
            "stock-shop-sell-pressed", request.pawn);
    }
}

namespace
{
    constexpr auto dialogue_shop_npc = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.NPC_Castaway_C_1");
    constexpr auto dialogue_shop_target = STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:"
        "PersistentLevel.Shop_BP_C_3");

    U::UObject* stock_trade_response(U::UObject* dialogue, std::wstring_view signal)
    {
        auto* panel = object_field(dialogue, STR("VerticalBox_PlayerResponces"));
        if (!exact(panel, STR("/Script/UMG.VerticalBox"))) return nullptr;
        merchant_calls::Call count{panel, STR("/Script/UMG.PanelWidget:GetChildrenCount"), 1, 4};
        merchant_calls::Call child{panel, STR("/Script/UMG.PanelWidget:GetChildAt"), 2, 16};
        auto* count_out = count.param<U::FIntProperty>(STR("ReturnValue"), 0, 4, true);
        auto* type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/DialogueResponce_Struct.DialogueResponce_Struct"));
        auto* pings = field<U::FArrayProperty>(type, STR("GlobalPings_38_DB12D37348CDE946D7BA20BD3DE97CDD"));
        auto* entry_text = pings ? U::CastField<U::FStrProperty>(pings->GetInner()) : nullptr;
        if (!count_out || !child.param<U::FIntProperty>(STR("Index"), 0, 4) ||
            !child.object(STR("ReturnValue"), 8, STR("/Script/UMG.Widget"), true) || !entry_text) return nullptr;
        count.invoke(panel);
        const auto length = count_out->GetPropertyValueInContainer(count.data.data());
        if (length <= 0 || length > 16) return nullptr;

        U::UObject* match{};
        for (int index = 0; index < length; ++index)
        {
            child.copy_at(0, index);
            child.invoke(panel);
            auto* response = child.output(8);
            auto* entry = field<U::FStructProperty>(response, STR("Entry"));
            if (!exact(response, stock_dialogue_response) || object_field(response, STR("ParentWidget_Ref")) != dialogue ||
                !entry || entry->GetStruct().Get() != type) continue;
            U::FScriptArrayHelper callbacks(pings,
                pings->ContainerPtrToValuePtr<void>(entry->ContainerPtrToValuePtr<void>(response)));
            if (callbacks.Num() != 1) continue;
            const auto& value = entry_text->GetPropertyValue(callbacks.GetRawPtr(0));
            if (value.Len() != static_cast<int>(signal.size()) || std::wstring_view{*value, signal.size()} != signal)
                continue;
            if (match) return nullptr;
            match = response;
        }
        return match;
    }

    std::string stock_dialogue_shop_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        auto* npc = find<U::AActor>(dialogue_shop_npc);
        auto* merchant = find<U::AActor>(dialogue_shop_target);
        auto* sphere = object_field(npc, STR("Sphere_Interact"));
        if (!stock_merchant_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !exact(npc, STR("/Game/Classes/NPCs/NPC_Characters/NPC_Castaway.NPC_Castaway_C")) ||
            npc->GetWorld() != world || !bool_field(npc, STR("Alive"), true) ||
            !exact(sphere, STR("/Script/Engine.SphereComponent")) || sphere->GetOuterPrivate() != npc ||
            !silverfish::finite_shop::supports_mounted_shop(world, merchant))
            return "stock_dialogue_shop_fixture_scope_unavailable";
        const auto point = zone_fixture_vector(sphere, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!point) return "stock_dialogue_shop_fixture_sphere_unavailable";

        if (request.action == 120 && role == Role::host)
        {
            auto* remote = stock_merchant_remote(seat, request.pawn);
            if (!remote) return "stock_dialogue_shop_fixture_guest_unavailable";
            const auto positioned = stock_board_approach(seat, request, npc, *point, "stock-dialogue-shop-staged");
            if (!positioned.starts_with("stock-dialogue-shop-staged\t")) return positioned;
            const auto box = zone_fixture_vector(object_field(merchant, STR("Box")), STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            auto* range = field<U::FDoubleProperty>(remote, STR("InteractionRange"));
            if (!box || !range) return "stock_dialogue_shop_fixture_direct_reach_unavailable";
            const auto origin = remote->K2_GetActorLocation();
            const auto reach = range->GetPropertyValueInContainer(remote);
            const auto distance = std::hypot(origin.X() - (*box)[0], origin.Y() - (*box)[1], origin.Z() - (*box)[2]);
            const bool direct = std::isfinite(reach) && distance < reach &&
                silverfish::finite_shop::supports_stock_counter(world, merchant);
            return std::format("{}\t{}\t{:.4f}\t{:.4f}", positioned, direct, distance, reach);
        }
        if (role != Role::client) return "stock_dialogue_shop_fixture_client_required";

        ObjectArray stack(seat.controller.Get(), STR("MenuStack"));
        if (request.action == 121)
        {
            if (stack.size() != 0) return "stock_dialogue_shop_fixture_menu_busy";
            const auto pressed = silverfish::stock_door_fixture::press(pawn, sphere, *point, stock_merchant_flag);
            return pressed == "stock_interact_pressed" ? "stock-dialogue-shop-interact" : std::string(pressed);
        }
        auto* top = stack.at(stack.size() - 1);
        const bool dialogue = exact(top, stock_dialogue_menu) && object_field(top, STR("Speaking_NPC")) == npc &&
            stock_board_widget_owner(seat, top);
        MerchantMenu menu;
        if (request.action == 122)
        {
            if (!dialogue) return "stock_dialogue_shop_waiting_dialogue";
            auto* response = stock_trade_response(top, STR("Trade_Cast"));
            auto* pressed = stock_board_button(response, stock_dialogue_click);
            if (!pressed) return "stock_dialogue_shop_waiting_response";
            response->ProcessEvent(pressed, nullptr);
            return "stock-dialogue-shop-choice";
        }
        if (request.action == 123)
        {
            if (stack.size() == 0) return "stock-dialogue-shop-closed";
            if (!dialogue && !menu.bind(seat, merchant)) return "stock_dialogue_shop_fixture_other_menu";
            auto* controller = seat.controller.Get();
            auto* close = controller->GetClassPrivate()->GetFunctionByNameInChain(
                U::FName{STR("CloseMenu"), U::FNAME_Find});
            auto* result = field<U::FBoolProperty>(close, STR("Success"));
            if (!result || close->GetOuterPrivate() != controller->GetClassPrivate() || close->GetNumParms() != 1 ||
                close->GetParmsSize() != 1 || result->GetOffset_Internal() != 0 ||
                !result->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm)) return "stock_dialogue_shop_fixture_close_unavailable";
            bool success{};
            controller->ProcessEvent(close, &success);
            ObjectArray after(controller, STR("MenuStack"));
            return after.size() == 0 ? "stock-dialogue-shop-closed" : "stock_dialogue_shop_waiting_close";
        }
        if (request.action != 124 || !menu.bind(seat, merchant)) return "stock_dialogue_shop_waiting_screen";
        const auto projection = silverfish::native_shop_view::rows(world);
        const auto view = stock_merchant_state(projection, "ready");
        if (!view || (*view)[4] != RC::to_utf8_string(pawn->GetFullName()) ||
            (*view)[5] != RC::to_utf8_string(merchant->GetFullName())) return "stock_dialogue_shop_waiting_stock";
        std::string quotes;
        const auto cards = stock_merchant_catalog_cards(menu, &quotes);
        if (!cards || *cards < 1 || std::to_string(*cards) != (*view)[8])
            return "stock_dialogue_shop_fixture_card_quotes_unavailable";
        return std::format("stock-dialogue-shop-ready\t{}\t{}\t{}\t{}\t{}\t{}\n{}", (*view)[2], (*view)[3],
            (*view)[4], (*view)[5], (*view)[6], *cards, quotes);
    }
}
