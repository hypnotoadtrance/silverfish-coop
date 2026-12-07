#include "loot_escrow.hpp"
#include "content_paths.hpp"
#include "stock_enemy_drops.hpp"
#include "enemy_loot.hpp"
#include "guest_item.hpp"
#include "loaded_object.hpp"
#include "resident_wallet.hpp"
#include "shared_loot.hpp"
#include "stock_cash.hpp"
#include "stock_wallet.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;
    using Guid = std::array<std::uint32_t, 4>;
    using Owner = silverfish::shared_loot::EscrowOwner;
    using silverfish::shared_loot::ContainerActors;
    using silverfish::shared_loot::ContainerAddresses;
    using silverfish::shared_loot::max_container_slots;

    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto item_base_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto mushroom_patch_path = STR("/Game/Assets/PCG_Brushes/MushroomPatch_BP.MushroomPatch_BP_C");
    constexpr auto library_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C");
    constexpr auto converter_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:ItemActorToStruct");
    constexpr auto stack_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.FL_Items_C:StackItem_Stats");
    constexpr auto stack_library = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.Default__FL_Items_C");
    constexpr auto item_struct_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto guid_struct_path = STR("/Script/CoreUObject.Guid");
    constexpr auto payload_struct_path = STR("/Script/StructUtils.InstancedStruct");
    constexpr auto sealed_package_path = STR("/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C");
    constexpr std::array guid_names{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr int max_inventory = 4096;
    constexpr int max_escrow = 2;
    constexpr int max_party = 5;
    constexpr std::size_t parameter_capacity = 256;
    constexpr std::size_t max_item_text = 8192;
    std::array<Unreal::FWeakObjectPtr, 64> qualified_escrows{};
    std::size_t next_qualified_escrow{};

    using silverfish::loaded_objects::find;

    template<typename T>
    T* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* prop = object ? Unreal::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return prop && prop->GetArrayDim() == 1 ? prop : nullptr;
    }

    template<typename T>
    T* parameter(Unreal::UFunction* fn, const Unreal::TCHAR* name, int offset, bool output)
    {
        auto* prop = field<T>(fn, name);
        return prop && prop->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
               prop->HasAnyPropertyFlags(Unreal::CPF_OutParm) == output &&
               !prop->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) &&
               (!output || !prop->HasAnyPropertyFlags(Unreal::CPF_ConstParm)) &&
               prop->GetOffset_Internal() == offset && offset + prop->GetSize() <= fn->GetParmsSize() ? prop : nullptr;
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool env_flag(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
               size == value.size() && value[0] == '1';
    }

    bool enabled() { return env_flag("SILVERFISH_COOP_NATIVE_LOOT"); }

    int result(const Lua& lua, bool ok, std::string_view status)
    {
        lua.set_bool(ok);
        lua.set_string(status);
        return 2;
    }

    std::string print_guid(const Guid& guid)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    Guid parse_guid(std::string_view text)
    {
        if (text.size() != 32 || !std::ranges::all_of(text, [](char value) {
                return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'F');
            })) return {};
        Guid guid{};
        for (std::size_t index = 0; index < guid.size(); ++index)
        {
            const auto* start = text.data() + index * 8;
            const auto [end, error] = std::from_chars(start, start + 8, guid[index], 16);
            if (error != std::errc{} || end != start + 8) return {};
        }
        return guid;
    }

    bool read_addresses(const Lua& lua, std::span<Address> addresses, std::size_t required)
    {
        for (std::size_t index = 0; index < addresses.size(); ++index)
        {
            if (!lua.is_integer(1)) return false;
            const auto value = lua.get_integer();
            if (value < 0 || (!value && index < required)) return false;
            addresses[index] = static_cast<Address>(value);
        }
        return true;
    }

    struct DestroyValue
    {
        Unreal::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, DestroyValue>;

    Value copy_value(Unreal::FProperty* property, const void* source)
    {
        Value copy(property->AllocateAndInitializeValue(), {property});
        if (copy) property->CopyCompleteValue(copy.get(), source);
        return copy;
    }

    struct Inventory
    {
        Unreal::UClass* save_class = find<Unreal::UClass>(save_path);
        Unreal::UClass* item_base = find<Unreal::UClass>(item_base_path);
        Unreal::UScriptStruct* type = find<Unreal::UScriptStruct>(item_struct_path);
        Unreal::FArrayProperty* backpack = field<Unreal::FArrayProperty>(save_class, STR("PlayerBackpack"));
        Unreal::FArrayProperty* equipment = field<Unreal::FArrayProperty>(save_class, STR("PlayerEquipment"));
        Unreal::FStructProperty* armor = field<Unreal::FStructProperty>(save_class, STR("PlayerArmor"));
        Unreal::FStructProperty* helmet = field<Unreal::FStructProperty>(save_class, STR("PlayerHelmet"));
        Unreal::FStructProperty* row = backpack ? Unreal::CastField<Unreal::FStructProperty>(backpack->GetInner()) : nullptr;
        Unreal::FClassProperty* item_class = field<Unreal::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        Unreal::FIntProperty* ammo = field<Unreal::FIntProperty>(type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        Unreal::FDoubleProperty* weight = field<Unreal::FDoubleProperty>(type, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
        Unreal::FIntProperty* value = field<Unreal::FIntProperty>(type, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
        Unreal::FNameProperty* tag = field<Unreal::FNameProperty>(type, STR("DataTag_22_F7E8E22945F4F943ADE1AE85C4A2B99D"));
        Unreal::FStructProperty* payload = field<Unreal::FStructProperty>(type, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        Unreal::FBoolProperty* never_drop = field<Unreal::FBoolProperty>(type, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
        Unreal::FStructProperty* guid = field<Unreal::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        std::array<Unreal::FIntProperty*, 4> words{};

        bool same_type(Unreal::FProperty* prop) const
        {
            auto* structure = Unreal::CastField<Unreal::FStructProperty>(prop);
            return structure && structure->GetArrayDim() == 1 && structure->GetStruct().Get() == type;
        }

        bool bind()
        {
            auto* guid_type = find<Unreal::UScriptStruct>(guid_struct_path);
            auto* instanced = find<Unreal::UScriptStruct>(payload_struct_path);
            if (!save_class || !item_base || !type || !backpack || !equipment || !same_type(row) ||
                !same_type(equipment->GetInner()) || !same_type(armor) || !same_type(helmet) ||
                !item_class || item_class->GetMetaClass().Get() != item_base || !ammo || !weight ||
                !value || !tag || !payload || !instanced || payload->GetStruct().Get() != instanced ||
                !never_drop || !guid || !guid_type || guid->GetStruct().Get() != guid_type) return false;
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                words[index] = field<Unreal::FIntProperty>(guid_type, guid_names[index]);
                if (!words[index] || words[index]->GetOffset_Internal() != static_cast<int>(index * sizeof(std::uint32_t)))
                    return false;
            }
            return true;
        }

        Guid identity(const void* item) const
        {
            const auto* data = guid->ContainerPtrToValuePtr<void>(item);
            Guid result{};
            for (std::size_t index = 0; index < result.size(); ++index)
                result[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(data));
            return result;
        }

        Unreal::UObject* klass(const void* item) const
        {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(item));
        }

        bool identical(const void* first, const void* second) const
        {
            return row->Identical(first, second) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        }
    };

    struct StackTotals
    {
        int unit_value{};
        double unit_weight{};
        int preset_quantity{};

        bool safe(int quantity) const
        {
            return quantity > 0 && (unit_value == 0 || quantity <= (std::numeric_limits<int>::max)() / unit_value) &&
                std::isfinite(quantity * unit_weight);
        }

        bool matches(const Inventory& inventory, const void* row, int quantity) const
        {
            if (!safe(quantity)) return false;
            const auto value = inventory.value->GetPropertyValueInContainer(row);
            const auto weight = inventory.weight->GetPropertyValueInContainer(row);
            const auto near_weight = [&](double expected) { return std::abs(weight - expected) <= 1e-9; };
            return (value == quantity * unit_value && near_weight(quantity * unit_weight)) ||
                (quantity == preset_quantity && value == unit_value && near_weight(unit_weight));
        }
    };

    struct StackPickup
    {
        Value row{};
        Guid guid{};
        int index{};
        int before{};
        int units{};
    };

    StackPickup propose_stack(const Inventory& inventory, Unreal::UClass* type, const void* incoming,
                              Unreal::FScriptArrayHelper& destination)
    {
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        auto* value = field<Unreal::FIntProperty>(defaults, STR("Value"));
        auto* weight = field<Unreal::FDoubleProperty>(defaults, STR("Weight"));
        auto* preset = field<Unreal::FIntProperty>(defaults, STR("Ammo"));
        if (!stacks || !value || !weight || !preset || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            defaults->GetClassPrivate() != type || !stacks->GetPropertyValueInContainer(defaults)) return {};
        const StackTotals totals{value->GetPropertyValueInContainer(defaults),
            weight->GetPropertyValueInContainer(defaults), preset->GetPropertyValueInContainer(defaults)};
        const auto units = inventory.ammo->GetPropertyValueInContainer(incoming);
        if (totals.unit_value < 0 || totals.unit_weight < 0 || !totals.matches(inventory, incoming, units)) return {};

        auto row = copy_value(inventory.row, incoming);
        if (!row) return {};
        for (int index = 0; index < destination.Num(); ++index)
        {
            const auto* current = destination.GetRawPtr(index);
            if (inventory.klass(current) != type) continue;
            const auto guid = inventory.identity(current);
            const auto before = inventory.ammo->GetPropertyValueInContainer(current);
            if (guid == Guid{} || !totals.matches(inventory, current, before) ||
                before > (std::numeric_limits<int>::max)() - units || !totals.safe(before + units)) continue;

            // Compare the full typed row after normalizing the fields that change when stock stacks.
            inventory.guid->CopyCompleteValue(inventory.guid->ContainerPtrToValuePtr<void>(row.get()),
                                              inventory.guid->ContainerPtrToValuePtr<void>(current));
            inventory.ammo->SetPropertyValueInContainer(row.get(), before);
            inventory.value->SetPropertyValueInContainer(row.get(), inventory.value->GetPropertyValueInContainer(current));
            inventory.weight->SetPropertyValueInContainer(row.get(), inventory.weight->GetPropertyValueInContainer(current));
            if (!inventory.identical(row.get(), current)) continue;

            const auto after = before + units;
            inventory.ammo->SetPropertyValueInContainer(row.get(), after);
            inventory.value->SetPropertyValueInContainer(row.get(), after * totals.unit_value);
            inventory.weight->SetPropertyValueInContainer(row.get(), after * totals.unit_weight);
            return {std::move(row), guid, index, before, units};
        }
        return {};
    }

    Unreal::UObject* isolated_save(Address address, const Inventory& inventory, std::string_view& failure)
    {
        auto* instance = find<Unreal::UClass>(instance_path);
        auto* pawn = find<Unreal::UClass>(pawn_path);
        auto* canonical = field<Unreal::FObjectProperty>(instance, STR("SaveSlot_Ref"));
        auto* assigned = field<Unreal::FObjectProperty>(pawn, STR("Save"));
        if (!canonical || !assigned || canonical->GetPropertyClass().Get() != inventory.save_class ||
            assigned->GetPropertyClass().Get() != inventory.save_class)
        {
            failure = "native_loot_save_attachment_schema_unavailable";
            return nullptr;
        }
        bool attached = false;
        Unreal::UObject* result = nullptr;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            auto* type = object->GetClassPrivate();
            auto* link = type == instance ? canonical : type == pawn ? assigned : nullptr;
            if (link && live(object) &&
                reinterpret_cast<Address>(link->GetObjectPropertyValue(link->ContainerPtrToValuePtr<void>(object))) == address)
            {
                attached = true;
                return RC::LoopAction::Break;
            }
            if (reinterpret_cast<Address>(object) == address && type == inventory.save_class && live(object))
                result = object;
            return RC::LoopAction::Continue;
        });
        if (attached)
        {
            failure = "native_loot_escrow_save_attached_to_owner";
            return nullptr;
        }
        if (!result)
        {
            failure = "native_loot_live_stock_escrow_save_missing";
            return nullptr;
        }
        auto* outer = result->GetOuterPrivate();
        if (!outer || outer->GetPathName() != STR("/Engine/Transient"))
        {
            failure = "native_loot_escrow_save_outer_unqualified";
            return nullptr;
        }
        if (std::ranges::none_of(qualified_escrows, [result](const auto& reference) { return reference.Get() == result; }))
        {
            qualified_escrows[next_qualified_escrow] = Unreal::FWeakObjectPtr(result);
            next_qualified_escrow = (next_qualified_escrow + 1) % qualified_escrows.size();
        }
        return result;
    }

    bool qualified_escrow(const Inventory& inventory, Unreal::UObject* save, Unreal::FScriptArrayHelper& rows,
                          int capacity = max_escrow)
    {
        auto* defaults = inventory.save_class->GetClassDefaultObject().Get();
        if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) || rows.Num() < 0 || rows.Num() > capacity)
            return false;
        for (auto* prop : std::array<Unreal::FProperty*, 3>{inventory.equipment, inventory.armor, inventory.helmet})
        {
            if (!prop->Identical(prop->ContainerPtrToValuePtr<void>(save), prop->ContainerPtrToValuePtr<void>(defaults)))
                return false;
        }
        std::array<Guid, max_container_slots> seen{};
        for (int index = 0; index < rows.Num(); ++index)
        {
            const void* row = rows.GetRawPtr(index);
            const auto id = inventory.identity(row);
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(row));
            if (!live(type) || !type->IsChildOf(inventory.item_base) || id == Guid{} ||
                std::find(seen.begin(), seen.begin() + index, id) != seen.begin() + index) return false;
            seen[index] = id;
        }
        return true;
    }

    template<typename T>
    bool matches_actor(T* row_property, const void* row, Unreal::UObject* actor, const Unreal::TCHAR* name)
    {
        auto* actor_property = field<T>(actor, name);
        return actor_property && row_property->GetPropertyValueInContainer(row) == actor_property->GetPropertyValueInContainer(actor);
    }

    Value convert(const Inventory& inventory, Unreal::UObject* pawn, Unreal::UObject* actor)
    {
        auto* fn = find<Unreal::UFunction>(converter_path);
        auto* library = find<Unreal::UObject>(library_path);
        auto* object = parameter<Unreal::FObjectProperty>(fn, STR("ItemActor"), 0, false);
        auto* context = parameter<Unreal::FObjectProperty>(fn, STR("__WorldContext"), sizeof(void*), false);
        auto* output = parameter<Unreal::FStructProperty>(fn, STR("Item"), 2 * sizeof(void*), true);
        auto* actor_payload = field<Unreal::FStructProperty>(actor, STR("DataStruct"));
        if (!fn || !library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            fn->GetOuterPrivate() != library->GetClassPrivate() || fn->GetNumParms() != 3 || fn->GetReturnProperty() ||
            fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || fn->GetParmsSize() > parameter_capacity ||
            !object || object->GetPropertyClass().Get() != inventory.item_base || !actor->IsA(inventory.item_base) ||
            !context || !context->GetPropertyClass().Get() || !pawn->IsA(context->GetPropertyClass().Get()) ||
            !inventory.same_type(output) || !actor_payload || actor_payload->GetStruct().Get() != inventory.payload->GetStruct().Get())
            return {};

        alignas(std::max_align_t) std::array<std::byte, parameter_capacity> params{};
        auto* storage = params.data();
        output->InitializeValue_InContainer(storage);
        const auto clean = [output](std::byte* address) { output->DestroyValue_InContainer(address); };
        const std::unique_ptr<std::byte, decltype(clean)> output_lifetime(storage, clean);
        object->SetObjectPropertyValue(object->ContainerPtrToValuePtr<void>(storage), actor);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(storage), pawn);
        library->ProcessEvent(fn, storage);
        const auto* generated = output->ContainerPtrToValuePtr<void>(storage);
        if (inventory.klass(generated) != actor->GetClassPrivate() || inventory.identity(generated) == Guid{} ||
            !matches_actor(inventory.ammo, generated, actor, STR("Ammo")) ||
            !matches_actor(inventory.weight, generated, actor, STR("Weight")) ||
            !matches_actor(inventory.value, generated, actor, STR("Value")) ||
            !matches_actor(inventory.tag, generated, actor, STR("DataTag")) ||
            !matches_actor(inventory.never_drop, generated, actor, STR("NeverDrop")) ||
            !inventory.payload->Identical(inventory.payload->ContainerPtrToValuePtr<void>(generated),
                                          actor_payload->ContainerPtrToValuePtr<void>(actor))) return {};
        auto proof = copy_value(inventory.row, generated);
        if (!proof || !inventory.identical(generated, proof.get())) return {};
        return proof;
    }

    struct AddedRows
    {
        Unreal::FScriptArrayHelper& rows;
        int before = rows.Num();
        bool committed{};
        ~AddedRows()
        {
            if (!committed && rows.Num() > before) rows.RemoveValues(before, rows.Num() - before);
        }
    };

    std::string item_text(const Inventory& inventory, Unreal::UObject* escrow, const void* row)
    {
        Unreal::FString text;
        inventory.row->ExportTextItem_Direct(text, row, nullptr, escrow, Unreal::PPF_Delimited);
        if (text.Len() <= 0 || static_cast<std::size_t>(text.Len()) > max_item_text) return {};
        auto encoded = RC::to_utf8_string(*text);
        if (encoded.size() > max_item_text || !encoded.starts_with('(') || !encoded.ends_with(')') ||
            std::ranges::any_of(encoded, [](unsigned char value) { return value < 32; })) return {};
        return encoded;
    }

    bool export_row(const Inventory& inventory, Unreal::UObject* context, const void* row,
                    silverfish::loot_escrow::StockRow& item)
    {
        item.guid = print_guid(inventory.identity(row));
        item.class_path = RC::to_utf8_string(inventory.klass(row)->GetPathName());
        item.text = item_text(inventory, context, row);
        return !item.text.empty() && silverfish::content_paths::item_class(std::string_view{item.class_path});
    }

    std::string_view import_row(const Inventory& inventory, Unreal::UObject* context, void* row,
                                const silverfish::loot_escrow::StockRow& item)
    {
        const auto& [identity, class_path, text] = item;
        const auto guid = parse_guid(identity);
        if (guid == Guid{} || class_path.size() > 512 ||
            !silverfish::content_paths::item_class(std::string_view{class_path}) ||
            text.empty() || text.size() > max_item_text || !text.starts_with('(') || !text.ends_with(')') ||
            std::ranges::any_of(text, [](unsigned char value) { return value < 32; }))
            return "native_loot_import_payload_unqualified";

        try
        {
            auto* expected = find<Unreal::UClass>(RC::to_wstring(class_path).c_str());
            if (!live(expected) || !expected->IsChildOf(inventory.item_base)) return "native_loot_import_class_unavailable";
            const auto decoded = RC::to_wstring(text);
            const auto* tail = inventory.row->ImportText_Direct(decoded.c_str(), row, context, Unreal::PPF_Delimited, nullptr);
            if (tail != decoded.data() + decoded.size() || inventory.klass(row) != expected ||
                inventory.identity(row) != guid || !std::isfinite(inventory.weight->GetPropertyValueInContainer(row)) ||
                inventory.ammo->GetPropertyValueInContainer(row) < -1 || item_text(inventory, context, row) != text)
                return "native_loot_import_payload_mismatch";
        }
        catch (const std::exception&)
        {
            return "native_loot_import_encoding";
        }
        return {};
    }

    int export_escrow(const Lua& lua)
    {
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1))
            return result(lua, false, "native_loot_export_arguments");
        const auto requested = lua.get_integer();
        Unreal::UObject* escrow{};
        for (const auto& reference : qualified_escrows)
        {
            auto* entry = reference.Get();
            if (requested > 0 && reinterpret_cast<Address>(entry) == static_cast<Address>(requested) && live(entry))
            {
                escrow = entry;
                break;
            }
        }
        Inventory inventory;
        if (!escrow || !inventory.bind() || escrow->GetClassPrivate() != inventory.save_class)
            return result(lua, false, "native_loot_export_escrow_unavailable");
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(escrow));
        if (!qualified_escrow(inventory, escrow, rows, max_container_slots))
            return result(lua, false, "native_loot_export_escrow_unqualified");
        std::array<silverfish::loot_escrow::StockRow, max_container_slots> items;
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            auto& item = items[index];
            if (!export_row(inventory, escrow, row, item))
                return result(lua, false, "native_loot_export_payload_unavailable");
        }
        result(lua, true, "exported");
        auto* stack = lua.get_lua_state();
        lua_createtable(stack, rows.Num(), 0);
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto& item = items[index];
            lua_createtable(stack, 0, 3);
            lua.set_string(item.guid);
            lua_setfield(stack, -2, "guid");
            lua.set_string(item.class_path);
            lua_setfield(stack, -2, "class_path");
            lua.set_string(item.text);
            lua_setfield(stack, -2, "text");
            lua_rawseti(stack, -2, index + 1);
        }
        return 3;
    }

    int import_escrow(const Lua& lua)
    {
        const auto argc = lua.get_stack_size();
        std::array<Address, 1> arguments{};
        if (!enabled() || !Unreal::IsInGameThreadRaw() || argc < 2 || (argc - 2) % 3 ||
            argc > 2 + 3 * max_container_slots || !read_addresses(lua, arguments, 1) || !lua.is_integer(1))
            return result(lua, false, "native_loot_import_arguments");
        const auto capacity = lua.get_integer();
        const auto count = (argc - 2) / 3;
        if (capacity < 1 || capacity > max_container_slots || count > capacity)
            return result(lua, false, "native_loot_import_capacity");
        std::array<silverfish::loot_escrow::StockRow, max_container_slots> items;
        for (int index = 0; index < count; ++index)
        {
            if (!lua.is_string(1) || !lua.is_string(2) || !lua.is_string(3))
                return result(lua, false, "native_loot_import_arguments");
            items[index] = {std::string(lua.get_string()), std::string(lua.get_string()), std::string(lua.get_string())};
        }
        const auto failure = silverfish::loot_escrow::import_stock_rows(
            reinterpret_cast<Unreal::UObject*>(arguments[0]), static_cast<std::size_t>(capacity),
            std::span{items}.first(static_cast<std::size_t>(count)));
        return result(lua, failure.empty(), failure.empty() ? "imported" : failure);
    }

    std::string_view import_rows(Address requested, std::size_t capacity,
                                 std::span<const silverfish::loot_escrow::StockRow> items)
    {
        Inventory inventory;
        if (!inventory.bind()) return "native_loot_inventory_schema_unavailable";
        std::string_view failure;
        auto* scratch = isolated_save(requested, inventory, failure);
        if (!scratch) return failure;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() || !qualified_escrow(inventory, scratch, rows, static_cast<int>(capacity)))
            return "native_loot_blank_escrow_required";
        AddedRows append{rows};
        for (const auto& item : items)
        {
            auto* row = rows.GetRawPtr(rows.AddValue());
            if (const auto failure = import_row(inventory, scratch, row, item); !failure.empty()) return failure;
        }
        if (rows.Num() != static_cast<int>(items.size()) ||
            !qualified_escrow(inventory, scratch, rows, static_cast<int>(capacity)))
            return "native_loot_import_identity_conflict";
        append.committed = true;
        return {};
    }

    bool sealed_package_row(const Inventory& inventory, const void* row)
    {
        auto* type = find<Unreal::UClass>(sealed_package_path);
        if (!type || inventory.klass(row) != type || inventory.identity(row) == Guid{}) return false;
        const auto amount = inventory.ammo->GetPropertyValueInContainer(row);
        return (amount == 0 || amount == 1) && inventory.weight->GetPropertyValueInContainer(row) == 1.0 &&
            inventory.value->GetPropertyValueInContainer(row) == 50;
    }

    template <bool enemy>
    int capture(const Lua& lua)
    {
        std::array<Address, 2> arguments{};
        ContainerAddresses addresses{};
        const auto argc = lua.get_stack_size();
        if (!enabled() || !Unreal::IsInGameThreadRaw() || argc < 3 || argc > 2 + max_container_slots ||
            (enemy && argc != 2 + max_escrow)) return result(lua, false, "native_loot_escrow_capture_unavailable");
        const auto slots = static_cast<std::size_t>(argc - 2);
        if (!read_addresses(lua, arguments, 2) ||
            !read_addresses(lua, std::span{addresses}.first(slots), 0))
            return result(lua, false, "native_loot_escrow_capture_unavailable");
        Owner owner;
        ContainerActors actors{};
        const auto ticket = [&](bool consume) {
            if constexpr (enemy)
                return !addresses[1] && silverfish::native_enemy_loot::verified_ammo_roll(
                    arguments[0], addresses[0], owner, actors[0], consume);
            return silverfish::shared_loot::verified_escrow_roll(arguments[0], addresses, slots, owner, actors, consume);
        };
        if (!ticket(false))
            return result(lua, false, "native_loot_verified_roll_unavailable");
        Inventory inventory;
        if (!inventory.bind()) return result(lua, false, "native_loot_inventory_schema_unavailable");
        std::string_view failure;
        auto* scratch = isolated_save(arguments[1], inventory, failure);
        if (!scratch) return result(lua, false, failure);
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 0 || !qualified_escrow(inventory, scratch, rows))
            return result(lua, false, "native_loot_blank_escrow_required");

        std::array<Value, max_container_slots> items;
        std::array<std::string, max_container_slots> ids;
        int count = 0;
        for (std::size_t index = 0; index < actors.size(); ++index)
        {
            if (!actors[index]) continue;
            items[index] = convert(inventory, owner.pawn, actors[index]);
            if (!items[index]) return result(lua, false, "native_loot_stock_actor_conversion_unverified");
            ids[index] = print_guid(inventory.identity(items[index].get()));
            if (std::find(ids.begin(), ids.begin() + index, ids[index]) != ids.begin() + index)
                return result(lua, false, "native_loot_escrow_guid_conflict");
            ++count;
        }

        AddedRows append{rows};
        for (const auto& item : items)
        {
            if (!item) continue;
            const auto expected = rows.Num();
            const auto index = rows.AddValue();
            if (index != expected || rows.Num() != expected + 1)
                return result(lua, false, "native_loot_escrow_append_unverified");
            auto* destination = rows.GetRawPtr(index);
            inventory.row->CopyCompleteValue(destination, item.get());
            if (!inventory.identical(destination, item.get()))
                return result(lua, false, "native_loot_escrow_payload_unverified");
        }
        // Revalidate the live ticket after conversion. Consuming it is the
        // final non-Lua step so the same crate cannot produce a second escrow.
        if (rows.Num() != count || !qualified_escrow(inventory, scratch, rows, static_cast<int>(slots)) ||
            !ticket(true))
            return result(lua, false, "native_loot_escrow_roll_changed");
        append.committed = true;
        result(lua, true, "captured");
        lua.set_integer(count);
        for (std::size_t index = 0; index < slots; ++index) lua.set_string(ids[index]);
        return static_cast<int>(3 + slots);
    }

    int verify_escrow(const Lua& lua)
    {
        std::array<Address, 2> arguments{};
        const auto argc = lua.get_stack_size();
        if (!enabled() || !Unreal::IsInGameThreadRaw() || (argc != 2 && argc != 3) ||
            !read_addresses(lua, arguments, 2) || arguments[0] == arguments[1])
            return result(lua, false, "native_loot_escrow_verify_unavailable");
        int capacity = max_escrow;
        if (argc == 3)
        {
            std::array<Address, 1> container{};
            if (read_addresses(lua, container, 1)) capacity = silverfish::shared_loot::qualified_container_capacity(container[0]);
            else capacity = 0;
            if (!capacity) return result(lua, false, "native_loot_escrow_container_source_unqualified");
        }
        Inventory inventory;
        if (!inventory.bind()) return result(lua, false, "native_loot_inventory_schema_unavailable");
        std::string_view failure;
        auto* captured = isolated_save(arguments[0], inventory, failure);
        if (!captured) return result(lua, false, failure);
        auto* reloaded = isolated_save(arguments[1], inventory, failure);
        if (!reloaded) return result(lua, false, failure);
        Unreal::FScriptArrayHelper first(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(captured));
        Unreal::FScriptArrayHelper second(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(reloaded));
        if (!qualified_escrow(inventory, captured, first, capacity) ||
            !qualified_escrow(inventory, reloaded, second, capacity) || first.Num() != second.Num())
            return result(lua, false, "native_loot_escrow_shape_changed");
        for (int index = 0; index < first.Num(); ++index)
        {
            const auto* a = first.GetRawPtr(index);
            const auto* b = second.GetRawPtr(index);
            if (a == b || !inventory.identical(a, b)) return result(lua, false, "native_loot_reopened_escrow_payload_changed");
        }
        return result(lua, true, "identical");
    }

    int capture_stock_enemy_drop(const Lua& lua)
    {
        std::array<Address, 4> args{};
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != args.size() ||
            !read_addresses(lua, args, args.size())) return result(lua, false, "stock_enemy_escrow_capture_unavailable");
        Owner owner;
        Unreal::UObject* actor{};
        if (!silverfish::stock_enemy_drops::verify_live_drop(args[0], args[2], args[3], owner, actor))
            return result(lua, false, "stock_enemy_escrow_actor_unverified");
        Inventory inventory;
        if (!inventory.bind()) return result(lua, false, "native_loot_inventory_schema_unavailable");
        std::string_view failure;
        auto* scratch = isolated_save(args[1], inventory, failure);
        if (!scratch) return result(lua, false, failure);
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 0 || !qualified_escrow(inventory, scratch, rows, 1))
            return result(lua, false, "native_loot_blank_escrow_required");
        auto item = convert(inventory, owner.pawn, actor);
        if (!item) return result(lua, false, "native_loot_stock_actor_conversion_unverified");
        AddedRows append{rows};
        const auto index = rows.AddValue();
        if (index != 0 || rows.Num() != 1) return result(lua, false, "native_loot_escrow_append_unverified");
        auto* destination = rows.GetRawPtr(index);
        inventory.row->CopyCompleteValue(destination, item.get());
        Unreal::UObject* confirmed{};
        if (!inventory.identical(destination, item.get()) || !qualified_escrow(inventory, scratch, rows, 1) ||
            !silverfish::stock_enemy_drops::verify_live_drop(args[0], args[2], args[3], owner, confirmed) || confirmed != actor)
            return result(lua, false, "native_loot_escrow_payload_unverified");
        append.committed = true;
        result(lua, true, "captured");
        lua.set_string(print_guid(inventory.identity(item.get())));
        lua.set_integer(inventory.ammo->GetPropertyValueInContainer(item.get()));
        return 4;
    }

    struct MushroomChildren
    {
        const Unreal::FScriptMap* map;
        Unreal::FObjectProperty* key;
        Unreal::FStructProperty* value;
        Unreal::FScriptMapLayout layout;
    };

    MushroomChildren mushroom_children(Unreal::UObject* patch, Unreal::UClass* item_base)
    {
        auto* property = field<Unreal::FMapProperty>(patch, STR("SpawnedShrooms"));
        auto* key = property ? Unreal::CastField<Unreal::FObjectProperty>(property->GetKeyProp()) : nullptr;
        auto* value = property ? Unreal::CastField<Unreal::FStructProperty>(property->GetValueProp()) : nullptr;
        if (!item_base || !key || key->GetPropertyClass().Get() != item_base ||
            key->GetOffset_Internal() != 0 || !value || value->GetSize() != sizeof(Guid) ||
            value->GetStruct().Get() != find<Unreal::UScriptStruct>(guid_struct_path)) return {};
        const auto layout = Unreal::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return {};
        const auto* map = property->ContainerPtrToValuePtr<Unreal::FScriptMap>(patch);
        if (map->Num() < 0 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 256) return {};
        return {map, key, value, layout};
    }

    Unreal::UObject* persistent_level(Unreal::UObject* world)
    {
        const auto* level = field<Unreal::FObjectProperty>(world, STR("PersistentLevel"));
        return level ? level->GetObjectPropertyValue(level->ContainerPtrToValuePtr<void>(world)) : nullptr;
    }

    Unreal::UObject* mushroom_source(const Owner& owner, const std::wstring& patch_path,
                                    const std::wstring& actor_path, const Guid& expected)
    {
        auto* patch = find<Unreal::UObject>(patch_path.c_str());
        auto* actor = find<Unreal::UObject>(actor_path.c_str());
        auto* persistent = persistent_level(owner.world);
        auto* item_base = find<Unreal::UClass>(item_base_path);
        if (!live(patch) || !live(actor) || !live(persistent) || patch->GetPathName() != patch_path ||
            actor->GetPathName() != actor_path || patch->GetOuterPrivate() != persistent || actor->GetOuterPrivate() != persistent ||
            !patch->HasAnyFlags(Unreal::RF_WasLoaded) || actor->HasAnyFlags(Unreal::RF_WasLoaded) ||
            patch->GetClassPrivate() != find<Unreal::UClass>(mushroom_patch_path) ||
            !item_base || !actor->IsA(item_base)) return nullptr;

        const auto [map, key, value, layout] = mushroom_children(patch, item_base);
        if (!map) return nullptr;
        for (int index = 0; index < map->GetMaxIndex(); ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* entry = map->GetData(index, layout);
            if (!entry || key->GetObjectPropertyValue(entry) != actor) continue;
            if (expected == *value->ContainerPtrToValuePtr<Guid>(entry)) return actor;
        }
        return nullptr;
    }

    bool mushroom_authority(Unreal::UObject* actor)
    {
        auto* role = field<Unreal::FByteProperty>(actor, STR("Role"));
        auto* destroying = field<Unreal::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        return role && role->GetPropertyValueInContainer(actor) == 3 &&
            destroying && !destroying->GetPropertyValueInContainer(actor);
    }

    template <bool status_rows>
    int sample_mushroom_patch(const Lua& lua)
    {
        const auto arguments = lua.get_stack_size();
        constexpr int headers = 4;
        if (!Unreal::IsInGameThreadRaw() || arguments < headers || arguments > headers + max_party * 3 ||
            (arguments - headers) % 3 || !lua.is_integer(1) || !lua.is_string(2) ||
            !lua.is_string(3) || !lua.is_number(4)) return 0;
        const auto world_address = static_cast<Address>(lua.get_integer());
        const std::string path_text{lua.get_string()};
        const std::string map_name{lua.get_string()};
        const auto radius_squared = lua.get_number();
        const auto has_control = [](std::string_view value) {
            return std::ranges::any_of(value, [](unsigned char character) { return character < 32 || character == 127; });
        };
        if (!world_address || path_text.size() > 256 || !map_name.starts_with("/Game/Classes/Maps/") ||
            map_name.size() >= path_text.size() || !path_text.starts_with(map_name) ||
            path_text[map_name.size()] != '.' || has_control(path_text) ||
            !std::isfinite(radius_squared) || radius_squared <= 0) return 0;
        const auto path = RC::to_generic_string(path_text);
        std::array<std::array<double, 3>, max_party> roster{};
        const auto count = (arguments - headers) / 3;
        for (auto& player : std::span{roster}.first(count))
        {
            for (auto& coordinate : player)
            {
                if (!lua.is_number()) return 0;
                coordinate = lua.get_number();
                if (!std::isfinite(coordinate)) return 0;
            }
        }

        auto* patch = find<Unreal::AActor>(path.c_str());
        if (!live(patch) || patch->GetClassPrivate() != find<Unreal::UClass>(mushroom_patch_path) ||
            patch->GetPathName() != path || !mushroom_authority(patch)) return 0;
        auto* world = patch->GetWorld();
        if (!live(world) || reinterpret_cast<Address>(world) != world_address) return 0;
        auto* level = persistent_level(world);
        if (!live(level) || patch->GetOuterPrivate() != level) return 0;
        auto* item_base = find<Unreal::UClass>(item_base_path);
        const auto [map, key, value, layout] = mushroom_children(patch, item_base);
        if (!map || map->Num() > 128) return 0;

        std::string rows;
        for (int index = 0; index < map->GetMaxIndex(); ++index)
        {
            if (!map->IsValidIndex(index)) continue;
            const auto* entry = map->GetData(index, layout);
            auto* object = entry ? key->GetObjectPropertyValue(entry) : nullptr;
            if (!live(object) || object->GetOuterPrivate() != level || !object->IsA(item_base) ||
                !mushroom_authority(object)) continue;
            auto* actor = static_cast<Unreal::AActor*>(object);
            if (actor->GetWorld() != world) continue;
            const auto& guid = *value->ContainerPtrToValuePtr<Guid>(entry);
            // Stock regrowth can emit zero IDs. The existing Lua path pairs
            // them with the saved rows before either copy may be published.
            if (guid == Guid{}) return 0;
            const auto point = actor->K2_GetActorLocation();
            double distance = std::numeric_limits<double>::infinity();
            for (const auto& position : std::span{roster}.first(count))
            {
                const auto dx = point.X() - position[0], dy = point.Y() - position[1], dz = point.Z() - position[2];
                distance = std::min(distance, dx * dx + dy * dy + dz * dz);
            }
            if (distance > radius_squared) continue;
            const auto item = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
            const auto name = RC::to_utf8_string(actor->GetPathName());
            auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
            if (!ammo || !silverfish::content_paths::item_class(std::string_view{item}) || !name.starts_with("/Game/") ||
                has_control(name))
                continue;
            const auto angle = actor->K2_GetActorRotation();
            const auto scale = actor->GetActorScale3D();
            auto out = std::format_to(std::back_inserter(rows), "{}\t", distance);
            if constexpr (status_rows)
                out = std::format_to(out, "native-mushroom\t{}\t{}\t", map_name, path_text);
            std::format_to(out, "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                print_guid(guid), name, item, ammo->GetPropertyValueInContainer(actor), point.X(), point.Y(), point.Z(),
                angle.GetPitch(), angle.GetYaw(), angle.GetRoll(), scale.X(), scale.Y(), scale.Z());
        }
        lua.set_string(rows);
        return 1;
    }

    int capture_mushroom(const Lua& lua)
    {
        std::array<Address, 4> args{};
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 7 || !lua.is_string(5) ||
            !lua.is_string(6) || !lua.is_string(7) || !read_addresses(lua, args, args.size()))
            return result(lua, false, "native_mushroom_escrow_scope_unavailable");
        const auto patch_path = RC::to_generic_string(lua.get_string());
        const auto actor_path = RC::to_generic_string(lua.get_string());
        const auto expected = parse_guid(lua.get_string());
        if (patch_path.size() > 256 || actor_path.size() > 256 || expected == Guid{} ||
            !patch_path.starts_with(STR("/Game/Classes/Maps/")) || !actor_path.starts_with(STR("/Game/Classes/Maps/")))
            return result(lua, false, "native_mushroom_escrow_scope_unavailable");
        Owner owner;
        auto* actor = silverfish::shared_loot::qualify_escrow_owner(args[0], args[1], args[2], owner) ?
            mushroom_source(owner, patch_path, actor_path, expected) : nullptr;
        if (!actor) return result(lua, false, "native_mushroom_escrow_source_unverified");

        Inventory inventory;
        if (!inventory.bind()) return result(lua, false, "native_loot_inventory_schema_unavailable");
        std::string_view failure;
        auto* scratch = isolated_save(args[3], inventory, failure);
        if (!scratch) return result(lua, false, failure);
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 0 || !qualified_escrow(inventory, scratch, rows, 1))
            return result(lua, false, "native_loot_blank_escrow_required");
        const auto item = convert(inventory, owner.pawn, actor);
        if (!item || mushroom_source(owner, patch_path, actor_path, expected) != actor)
            return result(lua, false, "native_loot_stock_actor_conversion_unverified");

        AddedRows append{rows};
        const auto index = rows.AddValue();
        if (index != 0 || rows.Num() != 1) return result(lua, false, "native_loot_escrow_append_unverified");
        auto* destination = rows.GetRawPtr(index);
        inventory.row->CopyCompleteValue(destination, item.get());
        if (!inventory.identical(destination, item.get()) || !qualified_escrow(inventory, scratch, rows, 1))
            return result(lua, false, "native_loot_escrow_payload_unverified");
        append.committed = true;
        result(lua, true, "captured");
        lua.set_string(print_guid(inventory.identity(item.get())));
        lua.set_integer(inventory.ammo->GetPropertyValueInContainer(item.get()));
        return 4;
    }

    struct Match
    {
        int count{};
        const void* row{};
        Unreal::FProperty* storage{};
        int index{-1};
    };

    bool inspect_owner(const Inventory& inventory, Unreal::UObject* save, const Guid& guid, Match& match)
    {
        const auto inspect = [&](const void* row, Unreal::FProperty* storage, int index = -1) {
            if (inventory.identity(row) != guid) return;
            ++match.count;
            match.row = row;
            match.storage = storage;
            match.index = index;
        };
        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() < 0 || rows.Num() > max_inventory) return false;
            for (int index = 0; index < rows.Num(); ++index) inspect(rows.GetRawPtr(index), property, index);
        }
        inspect(inventory.armor->ContainerPtrToValuePtr<void>(save), inventory.armor);
        inspect(inventory.helmet->ContainerPtrToValuePtr<void>(save), inventory.helmet);
        return true;
    }

    bool other_saves(const Owner& owner, const Inventory& inventory,
                     std::array<Unreal::UObject*, max_party>& saves)
    {
        auto* pawn_type = owner.pawn->GetClassPrivate();
        auto* property = field<Unreal::FObjectProperty>(pawn_type, STR("Save"));
        if (!property || property->GetPropertyClass().Get() != inventory.save_class) return false;
        std::size_t count = 0;
        if (owner.stock != owner.save) saves[count++] = owner.stock;
        std::vector<Unreal::AActor*> pawns;
        Unreal::UGameplayStatics::GetAllActorsOfClass(owner.world, pawn_type, pawns);
        if (std::ranges::find(pawns, owner.pawn) == pawns.end()) return false;
        for (auto* object : pawns)
        {
            if (object == owner.pawn || !live(object) || object->GetClassPrivate() != pawn_type ||
                object->GetWorld() != owner.world) continue;
            auto* save = property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object));
            if (!live(save) || std::ranges::find(saves, save) != saves.end()) continue;
            if (save == owner.save && save == owner.stock) continue;
            if (save->GetClassPrivate() != inventory.save_class || save == owner.save || count == saves.size()) return false;
            saves[count++] = save;
        }
        return true;
    }

    Unreal::UObject* claim_escrow(Address address, const Inventory& inventory, const Owner& owner,
                                std::span<Unreal::UObject* const> protected_saves, std::string_view& failure)
    {
        const auto matches_address = [address](const Unreal::UObject* object) {
            return reinterpret_cast<Address>(object) == address;
        };
        if (matches_address(owner.save) || matches_address(owner.stock) ||
            std::ranges::any_of(protected_saves, matches_address))
        {
            failure = "native_loot_escrow_save_attached_to_owner";
            return nullptr;
        }
        // A released cache entry cannot recognize a recycled UObject address. Cold loads
        // still prove the stock save class, ownership and transient outer before caching.
        for (const auto& reference : qualified_escrows)
        {
            auto* save = reference.Get();
            if (matches_address(save) && live(save) && save->GetClassPrivate() == inventory.save_class &&
                save->GetOuterPrivate() && save->GetOuterPrivate()->GetPathName() == STR("/Engine/Transient"))
                return save;
        }
        return isolated_save(address, inventory, failure);
    }

    Unreal::UObject* canonical_game_instance(const Owner& owner)
    {
        auto* instance_link = field<Unreal::FObjectProperty>(owner.world, STR("OwningGameInstance"));
        auto* instance = instance_link ? instance_link->GetObjectPropertyValue(instance_link->ContainerPtrToValuePtr<void>(owner.world)) : nullptr;
        auto* save_link = field<Unreal::FObjectProperty>(instance, STR("SaveSlot_Ref"));
        if (!live(instance) || instance->GetClassPrivate() != find<Unreal::UClass>(instance_path) ||
            !save_link || save_link->GetObjectPropertyValue(save_link->ContainerPtrToValuePtr<void>(instance)) != owner.stock) return nullptr;
        return instance;
    }

    Unreal::UFunction* stock_carry_refresh(Unreal::UObject* instance)
    {
        auto* refresh = find<Unreal::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"));
        return instance && refresh && refresh->GetOuterPrivate() == instance->GetClassPrivate() &&
            instance->GetFunctionByNameInChain(Unreal::FName{STR("Calc_CarryWeight")}) == refresh &&
            !refresh->GetNumParms() && !refresh->GetParmsSize() && !refresh->GetReturnProperty() &&
            !refresh->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ? refresh : nullptr;
    }

    bool valid_drop_pickup_flag(Unreal::UWorld* world, Unreal::UClass* type, std::string_view flag)
    {
        if (!world || !type || flag.empty() || flag.size() > 384) return false;
        const auto prefix = RC::to_utf8_string(type->GetName()) + "_";
        const auto suffix = "-" + RC::to_utf8_string(world->GetName()) + "-";
        if (!flag.starts_with(prefix) || !flag.ends_with(suffix) || flag.size() <= prefix.size() + suffix.size()) return false;
        const auto index = flag.substr(prefix.size(), flag.size() - prefix.size() - suffix.size());
        return index.size() <= 10 && std::ranges::all_of(index, [](char ch) { return ch >= '0' && ch <= '9'; });
    }

    template <bool enemy, bool merge_only, typename Qualify>
    silverfish::loot_escrow::ClaimResult claim_row(const Qualify& qualify, Address scratch, Address container,
                                                 const Guid& guid, bool include_row, std::string_view pickup_flag = {},
                                                 int detached_capacity = max_escrow)
    {
        using silverfish::loot_escrow::ClaimResult;
        const auto refuse = [](std::string_view status) -> ClaimResult {
            return {false, status};
        };
        Owner owner;
        if (!qualify(owner)) return refuse("native_loot_exact_claimant_unavailable");
        const int capacity = container
            ? silverfish::shared_loot::qualified_container_capacity(container, owner.world) : detached_capacity;
        if (!capacity) return refuse("native_loot_escrow_container_source_unqualified");
        Inventory inventory;
        if (!inventory.bind()) return refuse("native_loot_inventory_schema_unavailable");
        std::array<Unreal::UObject*, max_party> protected_saves{};
        if (!other_saves(owner, inventory, protected_saves)) return refuse("native_loot_save_ownership_conflict");
        std::string_view failure;
        auto* escrow = claim_escrow(scratch, inventory, owner, protected_saves, failure);
        if (!escrow) return refuse(failure);
        Unreal::FScriptArrayHelper source(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(escrow));
        if (!qualified_escrow(inventory, escrow, source, capacity)) return refuse("native_loot_escrow_shape_changed");
        const void* item = nullptr;
        for (int index = 0; index < source.Num(); ++index)
        {
            const void* row = source.GetRawPtr(index);
            if (inventory.identity(row) == guid) item = row;
        }
        if (!item) return refuse("native_loot_escrow_item_unavailable");
        if constexpr (enemy)
        {
            auto* shell = find<Unreal::UClass>(STR("/Game/Classes/Items/Ammo_ShotgunShells_BP.Ammo_ShotgunShells_BP_C"));
            const auto count = inventory.ammo->GetPropertyValueInContainer(item);
            if (!shell || source.Num() != 1 || inventory.klass(item) != shell || count < 3 || count > 9)
                return refuse("native_enemy_escrow_ammunition_unqualified");
        }

        auto* item_type = Unreal::Cast<Unreal::UClass>(inventory.klass(item));
        const bool cash = !enemy && silverfish::stock_cash::is_family(item_type);
        const int amount = cash ? inventory.value->GetPropertyValueInContainer(item) : 0;
        if (cash && !silverfish::stock_cash::qualified_value(item_type, amount))
            return refuse("native_loot_cash_payload_unqualified");

        const auto capture = [&](ClaimResult& receipt, const void* row) {
            return !include_row || export_row(inventory, owner.save, row, receipt.inventory.emplace());
        };

        Match recipient;
        if (!inspect_owner(inventory, owner.save, guid, recipient) || recipient.count > 1 ||
            (recipient.row && !inventory.identical(item, recipient.row)))
            return refuse("native_loot_claimant_guid_conflict");
        silverfish::resident_wallet::detail::Flags flags;
        Unreal::FName pickup_key{};
        if (!pickup_flag.empty())
        {
            if (cash || !valid_drop_pickup_flag(owner.world, item_type, pickup_flag) || !flags.bind(owner.stock))
                return refuse("native_buried_pickup_flag_unqualified");
            pickup_key = Unreal::FName{RC::to_wstring(pickup_flag).c_str()};
            if (pickup_key.IsNone()) return refuse("native_buried_pickup_flag_unqualified");
            if (recipient.row ? flags.read(pickup_key) != 1 : flags.read(pickup_key).has_value())
                return refuse("native_buried_pickup_flag_conflict");
        }
        const auto mark_pickup = [&]() -> std::string_view {
            if (pickup_key.IsNone()) return {};
            if (flags.read(pickup_key)) return "native_buried_pickup_flag_conflict";
            if (flags.write(pickup_key, 1)) return {};
            return flags.write(pickup_key, std::nullopt) ? "native_buried_pickup_flag_rolled_back"
                                                        : "mutation_unverified_native_buried_pickup_flag";
        };
        auto* backpack = inventory.backpack;
        auto* target = backpack->ContainerPtrToValuePtr<void>(owner.save);
        Unreal::FScriptArrayHelper destination(backpack, target);
        if (destination.Num() && source.GetRawPtr(0) == destination.GetRawPtr(0))
            return refuse("native_loot_escrow_backpack_alias");
        auto stack = cash || recipient.row ? StackPickup{} : propose_stack(inventory, item_type, item, destination);
        if constexpr (merge_only)
        {
            if (cash || recipient.row) return refuse("native_loot_ground_merge_already_owned_or_cash");
            if (!stack.row) return {true, "append"};
        }
        std::array<Value, max_party> protected_backpacks;
        for (std::size_t index = 0; index < protected_saves.size() && protected_saves[index]; ++index)
        {
            auto* save = protected_saves[index];
            Match other;
            if (!inspect_owner(inventory, save, guid, other) || other.count)
                return refuse("native_loot_other_owner_guid_conflict");
            auto* data = backpack->ContainerPtrToValuePtr<void>(save);
            Unreal::FScriptArrayHelper rows(backpack, data);
            if (data == target || (rows.Num() && destination.Num() && rows.GetRawPtr(0) == destination.GetRawPtr(0)))
                return refuse("native_loot_save_backpack_alias");
            if (!recipient.row) protected_backpacks[index] = copy_value(backpack, data);
            if (!recipient.row && !protected_backpacks[index]) return refuse("native_loot_save_snapshot_unavailable");
        }
        if (recipient.row)
        {
            if (cash) return refuse("native_loot_cash_inventory_conflict");
            ClaimResult receipt{true, "already_claimed"};
            return capture(receipt, recipient.row) ? std::move(receipt) : refuse("native_loot_claim_payload_unavailable");
        }
        auto before = copy_value(backpack, target);
        auto escrow_before = copy_value(backpack, backpack->ContainerPtrToValuePtr<void>(escrow));
        if (!before || !escrow_before) return refuse("native_loot_save_snapshot_unavailable");

        const auto same_owner_and_escrow = [&] {
            Owner current;
            return backpack->Identical(escrow_before.get(), backpack->ContainerPtrToValuePtr<void>(escrow)) &&
                qualify(current) && current.world == owner.world && current.pawn == owner.pawn &&
                current.save == owner.save && current.stock == owner.stock;
        };
        const auto protected_inventories_unchanged = [&] {
            for (std::size_t index = 0; index < protected_saves.size() && protected_saves[index]; ++index)
            {
                if (!backpack->Identical(protected_backpacks[index].get(),
                        backpack->ContainerPtrToValuePtr<void>(protected_saves[index]))) return false;
            }
            return true;
        };
        if (cash)
        {
            auto* instance = canonical_game_instance(owner);
            silverfish::stock_wallet::Wallet wallet;
            if (!instance || !wallet.bind(instance)) return refuse("native_loot_cash_schema_unavailable");
            const auto balance = wallet.amount(instance);
            if (balance < 0 || balance > (std::numeric_limits<int>::max)() - amount)
                return refuse("native_loot_cash_wallet_out_of_range");

            // Give_PlayerCash is the same stock call used by Money_Master's Interact.
            wallet.change(instance, amount, false);
            const auto [updated, found] = wallet.flag_value(instance, STR("Player_Cash"));
            if (!found || updated != balance + amount || !same_owner_and_escrow() ||
                canonical_game_instance(owner) != instance || !backpack->Identical(before.get(), target) ||
                !protected_inventories_unchanged())
                return refuse("mutation_unverified_native_loot_cash_readback");
            return {true, "cash_credited", amount, balance, updated};
        }

        if (stack.row)
        {
            const auto* current = destination.GetRawPtr(stack.index);
            Match existing;
            if (!inspect_owner(inventory, owner.save, stack.guid, existing) || existing.count != 1 || existing.row != current)
                return refuse("native_loot_claimant_stack_guid_conflict");
            for (auto* save : protected_saves)
            {
                if (!save) break;
                Match other;
                if (!inspect_owner(inventory, save, stack.guid, other) || other.count)
                    return refuse("native_loot_other_owner_stack_guid_conflict");
            }
            const std::array<Unreal::FProperty*, 3> gear{inventory.equipment, inventory.armor, inventory.helmet};
            std::array<Value, gear.size()> gear_before;
            for (std::size_t index = 0; index < gear.size(); ++index)
            {
                gear_before[index] = copy_value(gear[index], gear[index]->ContainerPtrToValuePtr<void>(owner.save));
                if (!gear_before[index]) return refuse("native_loot_save_snapshot_unavailable");
            }
            const auto gear_unchanged = [&] {
                for (std::size_t index = 0; index < gear.size(); ++index)
                    if (!gear[index]->Identical(gear_before[index].get(), gear[index]->ContainerPtrToValuePtr<void>(owner.save)))
                        return false;
                return true;
            };
            const bool stock_agrees = silverfish::loot_escrow::stock_stack_matches(
                owner.pawn, inventory.row, current, stack.row.get(), stack.units);
            if (!same_owner_and_escrow() || !backpack->Identical(before.get(), target) ||
                !gear_unchanged() || !protected_inventories_unchanged())
                return refuse("mutation_unverified_native_loot_stock_stack_calculation");
            if (stock_agrees)
            {
                ClaimResult receipt{true, "merged", stack.units, stack.before, stack.before + stack.units,
                                    print_guid(stack.guid)};
                if (!capture(receipt, stack.row.get())) return refuse("native_loot_claim_payload_unavailable");
                auto proposed = copy_value(backpack, before.get());
                if (!proposed) return refuse("native_loot_save_snapshot_unavailable");
                Unreal::FScriptArrayHelper staged(backpack, proposed.get());
                inventory.row->CopyCompleteValue(staged.GetRawPtr(stack.index), stack.row.get());
                backpack->CopyCompleteValue(target, proposed.get());
                if (!same_owner_and_escrow() || !gear_unchanged() || !protected_inventories_unchanged() ||
                    !backpack->Identical(proposed.get(), target) ||
                    !inventory.identical(destination.GetRawPtr(stack.index), stack.row.get()))
                {
                    if (same_owner_and_escrow()) backpack->CopyCompleteValue(target, before.get());
                    return refuse("mutation_unverified_native_loot_stack_readback");
                }
                if (const auto failure = mark_pickup(); !failure.empty())
                {
                    backpack->CopyCompleteValue(target, before.get());
                    return refuse(backpack->Identical(before.get(), target) ? failure
                        : "mutation_unverified_native_buried_pickup_backpack");
                }
                return receipt;
            }
        }
        if constexpr (merge_only) return {true, "append"};

        if (destination.Num() >= max_inventory) return refuse("native_loot_claimant_backpack_full");
        ClaimResult receipt{true, "claimed"};
        if (!capture(receipt, item)) return refuse("native_loot_claim_payload_unavailable");
        AddedRows append{destination};
        const auto index = destination.AddValue();
        if (index != append.before || destination.Num() != append.before + 1)
            return refuse("native_loot_claim_append_unverified");
        auto* new_row = destination.GetRawPtr(index);
        inventory.row->CopyCompleteValue(new_row, item);
        if (!inventory.identical(new_row, item) || !same_owner_and_escrow())
            return refuse("native_loot_claim_payload_or_owner_unverified");
        Unreal::FScriptArrayHelper old(backpack, before.get());
        for (int i = 0; i < append.before; ++i)
        {
            if (!inventory.identical(old.GetRawPtr(i), destination.GetRawPtr(i)))
                return refuse("native_loot_claim_backpack_changed");
        }
        if (!protected_inventories_unchanged())
            return refuse("native_loot_other_owner_backpack_changed");
        if (const auto failure = mark_pickup(); !failure.empty()) return refuse(failure);
        append.committed = true;
        return receipt;
    }

    template <bool enemy, bool merge_only = false>
    int claim(const Lua& lua)
    {
        std::array<Address, 4> arguments{};
        const auto argc = lua.get_stack_size();
        if (!enabled() || !Unreal::IsInGameThreadRaw() || (argc != 5 && (enemy || merge_only || argc != 6)) ||
            !lua.is_string(5) || !read_addresses(lua, arguments, 4))
            return result(lua, false, "native_loot_escrow_claim_unavailable");
        const auto guid = parse_guid(lua.get_string());
        if (guid == Guid{}) return result(lua, false, "native_loot_exact_escrow_guid_required");
        std::array<Address, 1> container{};
        if (argc == 6 && !read_addresses(lua, container, 1))
            return result(lua, false, "native_loot_escrow_container_source_unqualified");
        const auto qualify = [&](Owner& owner) {
            if constexpr (enemy)
                return silverfish::native_enemy_loot::qualify_escrow_claimant(arguments[0], arguments[1], arguments[2], owner);
            return silverfish::shared_loot::qualify_escrow_owner(arguments[0], arguments[1], arguments[2], owner);
        };
        const auto receipt = claim_row<enemy, merge_only>(qualify, arguments[3], container[0], guid, false);
        result(lua, receipt.accepted, receipt.status);
        if (receipt.status != "cash_credited" && receipt.status != "merged") return 2;
        lua.set_integer(receipt.amount);
        lua.set_integer(receipt.before);
        lua.set_integer(receipt.after);
        if (receipt.status == "cash_credited") return 5;
        lua.set_string(receipt.inventory_guid);
        return 6;
    }
}

namespace silverfish::loot_escrow
{
    std::string_view export_stock_roll(Unreal::UObject* crate, const ContainerAddresses& outputs,
                                      std::size_t slots, std::vector<RollRow>& rows)
    {
        if (!Unreal::IsInGameThreadRaw() || !crate || !slots || slots > max_container_slots)
            return "native_loot_escrow_capture_unavailable";
        const auto requested = reinterpret_cast<Address>(crate);
        Owner owner;
        ContainerActors actors{};
        if (!shared_loot::verified_escrow_roll(requested, outputs, slots, owner, actors, false))
            return "native_loot_verified_roll_unavailable";
        Inventory inventory;
        if (!inventory.bind()) return "native_loot_inventory_schema_unavailable";
        std::vector<RollRow> candidate;
        try
        {
            candidate.reserve(slots);
            for (auto* actor : std::span{actors}.first(slots))
            {
                if (!actor) continue;
                if (!live(actor) || !actor->IsA(inventory.item_base))
                    return "native_loot_stock_actor_conversion_unverified";
                const auto stock = convert(inventory, owner.pawn, actor);
                if (!stock) return "native_loot_stock_actor_conversion_unverified";
                RollRow item{actor};
                if (!export_row(inventory, owner.save, stock.get(), item.row))
                    return "native_loot_export_payload_unavailable";
                if (std::ranges::any_of(candidate, [&](const RollRow& prior) {
                        return prior.row.guid == item.row.guid;
                    })) return "native_loot_escrow_guid_conflict";
                auto* placed = static_cast<Unreal::AActor*>(actor);
                const auto location = placed->K2_GetActorLocation();
                const auto rotation = placed->K2_GetActorRotation();
                const auto scale = placed->GetActorScale3D();
                item.transform = {location.X(), location.Y(), location.Z(), rotation.GetPitch(), rotation.GetYaw(),
                                  rotation.GetRoll(), scale.X(), scale.Y(), scale.Z()};
                item.actor_name = RC::to_utf8_string(actor->GetFullName());
                item.ammo = inventory.ammo->GetPropertyValueInContainer(stock.get());
                if (item.actor_name.empty() || item.actor_name.size() > 512 || item.ammo < -1 ||
                    !std::ranges::all_of(item.transform, [](double value) { return std::isfinite(value); }))
                    return "native_loot_result_item_unavailable";
                candidate.push_back(std::move(item));
            }
        }
        catch (const std::exception&)
        {
            return "native_loot_export_payload_unavailable";
        }
        // Consume only after every typed row and stock pose is verified.
        if (!shared_loot::verified_escrow_roll(requested, outputs, slots, owner, actors, true))
            return "native_loot_escrow_roll_changed";
        rows = std::move(candidate);
        return {};
    }

    std::string_view import_stock_rows(Unreal::UObject* scratch, std::size_t capacity, std::span<const StockRow> rows)
    {
        if (!Unreal::IsInGameThreadRaw() || !scratch) return "native_loot_import_arguments";
        if (!capacity || capacity > max_container_slots || rows.size() > capacity) return "native_loot_import_capacity";
        return import_rows(reinterpret_cast<Address>(scratch), capacity, rows);
    }

    ClaimResult claim_stock_row(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
                                Unreal::UObject* stock, Unreal::UObject* scratch, Unreal::UObject* crate,
                                std::string_view identity, std::size_t detached_capacity)
    {
        if (!Unreal::IsInGameThreadRaw() || !world || !pawn || !save || !stock || !scratch ||
            (crate ? detached_capacity != 0 : !detached_capacity || detached_capacity > max_container_slots))
            return {false, "native_loot_escrow_claim_unavailable"};
        const auto guid = parse_guid(identity);
        if (guid == Guid{}) return {false, "native_loot_exact_escrow_guid_required"};
        const auto qualify = [&](Owner& owner) {
            return shared_loot::qualify_escrow_owner_in_world(world, reinterpret_cast<Address>(pawn),
                reinterpret_cast<Address>(save), reinterpret_cast<Address>(stock), owner);
        };
        bool refresh_required = false;
        try
        {
            Owner owner;
            Unreal::UObject* instance{};
            Unreal::UFunction* refresh{};
            if (save == stock)
            {
                if (!qualify(owner)) return {false, "native_loot_claim_owner_unavailable"};
                instance = canonical_game_instance(owner);
                refresh = stock_carry_refresh(instance);
                if (!refresh) return {false, "native_loot_claim_carry_schema"};
            }

            auto result = claim_row<false, false>(qualify, reinterpret_cast<Address>(scratch),
                reinterpret_cast<Address>(crate), guid, true, {}, static_cast<int>(detached_capacity));
            refresh_required = refresh && result.accepted && result.status != "already_claimed" &&
                result.status != "cash_credited";
            if (!refresh_required) return result;
            if (!qualify(owner) || canonical_game_instance(owner) != instance)
                return {false, "mutation_unverified_native_loot_carry_scope"};
            instance->ProcessEvent(refresh, nullptr);
            if (!qualify(owner) || canonical_game_instance(owner) != instance)
                return {false, "mutation_unverified_native_loot_carry_scope"};
            return result;
        }
        catch (const std::exception&)
        {
            return {false, refresh_required ? "mutation_unverified_native_loot_carry_refresh"
                                           : "native_loot_claim_payload_unavailable"};
        }
    }

    std::string_view adopt_stock_drop(Unreal::UWorld* world, Unreal::UObject* pawn,
        Unreal::UObject* save, Unreal::UObject* stock, Unreal::UObject* scratch,
        std::string_view identity, int quantity, int ammo, std::string_view split_source, int split_remaining)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(scratch) || quantity <= 0)
            return "native_drop_escrow_unavailable";
        const auto guid = parse_guid(identity);
        Inventory inventory;
        if (guid == Guid{} || !inventory.bind() || scratch->GetClassPrivate() != inventory.save_class)
            return "native_drop_escrow_schema";
        const auto qualify = [&](Owner& owner) {
            return shared_loot::qualify_escrow_owner_in_world(world, reinterpret_cast<Address>(pawn),
                reinterpret_cast<Address>(save), reinterpret_cast<Address>(stock), owner);
        };
        Owner owner;
        if (!qualify(owner) || scratch == save || scratch == stock) return "native_drop_owner_unavailable";
        std::array<Unreal::UObject*, max_party> others{};
        if (!other_saves(owner, inventory, others)) return "native_drop_owner_conflict";
        for (auto* other : others)
        {
            if (!other) break;
            Match match;
            if (other == scratch || !inspect_owner(inventory, other, guid, match) || match.count)
                return "native_drop_other_owner_conflict";
        }
        auto* backpack = inventory.backpack;
        Unreal::FScriptArrayHelper source(backpack, backpack->ContainerPtrToValuePtr<void>(scratch));
        if (source.Num() != 1 || !qualified_escrow(inventory, scratch, source, 1))
            return "native_drop_escrow_shape";
        const auto* dropped = source.GetRawPtr(0);
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(dropped));
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        auto* stackable = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        if (!stackable || stock_cash::is_family(type) || inventory.identity(dropped) != guid ||
            inventory.never_drop->GetPropertyValueInContainer(dropped) ||
            inventory.ammo->GetPropertyValueInContainer(dropped) != ammo ||
            quantity != (stackable->GetPropertyValueInContainer(defaults) ? ammo : 1))
            return "native_drop_escrow_item";

        Match match;
        if (!inspect_owner(inventory, save, guid, match) || match.count > 1)
            return "native_drop_owner_conflict";
        if (!split_source.empty())
        {
            const auto original_guid = parse_guid(split_source);
            if (original_guid == Guid{} || original_guid == guid || match.count ||
                !stackable->GetPropertyValueInContainer(defaults) || split_remaining < 1 ||
                split_remaining > (std::numeric_limits<int>::max)() - quantity)
                return "native_drop_split_source_unqualified";
            // The host's own stock action already divided the original backpack row.
            if (save == stock) return {};

            Match original;
            if (!inspect_owner(inventory, save, original_guid, original) || original.count != 1 ||
                original.storage != backpack || inventory.klass(original.row) != type)
                return "native_drop_split_source_unqualified";
            const int current = inventory.ammo->GetPropertyValueInContainer(original.row);
            if (current == split_remaining) return {};
            if (current > split_remaining + quantity) return "native_drop_split_waiting_source";
            if (current != split_remaining + quantity) return "native_drop_split_quantity_changed";

            auto* target = backpack->ContainerPtrToValuePtr<void>(save);
            auto before = copy_value(backpack, target);
            auto after = before ? copy_value(backpack, before.get()) : Value{};
            auto portion = copy_value(inventory.row, dropped);
            auto remainder = copy_value(inventory.row, original.row);
            if (!after || !portion || !remainder) return "native_drop_debit_snapshot";
            if (!silverfish::native_guest_item::split_stock_stack(pawn, inventory.row, original.row, quantity,
                    portion.get(), remainder.get()) ||
                inventory.identity(remainder.get()) != original_guid ||
                inventory.ammo->GetPropertyValueInContainer(remainder.get()) != split_remaining)
                return "native_drop_split_stock_unverified";
            inventory.guid->CopyCompleteValue(inventory.guid->ContainerPtrToValuePtr<void>(portion.get()),
                inventory.guid->ContainerPtrToValuePtr<void>(dropped));
            if (!qualify(owner) || !backpack->Identical(before.get(), target))
                return "native_drop_split_stock_unverified";
            if (!inventory.identical(portion.get(), dropped))
            {
                // The received row has passed through Unreal's text round trip.
                // Compare the same representation before rejecting a stock split.
                const auto expected = item_text(inventory, scratch, portion.get());
                if (expected.empty() || expected != item_text(inventory, scratch, dropped))
                    return "native_drop_split_portion_mismatch";
            }

            Unreal::FScriptArrayHelper staged(backpack, after.get());
            inventory.row->CopyCompleteValue(staged.GetRawPtr(original.index), remainder.get());
            backpack->CopyCompleteValue(target, after.get());
            Unreal::FScriptArrayHelper applied(backpack, target);
            if (qualify(owner) && backpack->Identical(after.get(), target) &&
                inventory.identical(applied.GetRawPtr(original.index), remainder.get())) return {};
            if (qualify(owner) && backpack->Identical(after.get(), target))
                backpack->CopyCompleteValue(target, before.get());
            return qualify(owner) && backpack->Identical(before.get(), target)
                ? "native_drop_debit_rolled_back" : "mutation_unverified_native_drop_split";
        }
        if (!match.count) return {};
        if (save == stock || inventory.klass(match.row) != type)
            return "native_drop_debit_unverified";

        auto* storage = match.storage;
        auto* target = storage->ContainerPtrToValuePtr<void>(save);
        auto before = copy_value(storage, target);
        auto after = before ? copy_value(storage, before.get()) : Value{};
        if (!after) return "native_drop_debit_snapshot";
        if (storage == backpack)
        {
            Unreal::FScriptArrayHelper staged(backpack, after.get());
            staged.RemoveValues(match.index, 1);
        }
        else
        {
            // An equipped slot keeps its index. Apply the owner's stock
            // removal to the detached save with a default empty item row.
            const auto empty = Value{inventory.row->AllocateAndInitializeValue(), DestroyValue{inventory.row}};
            if (!empty || inventory.klass(empty.get()) || inventory.identity(empty.get()) != Guid{})
                return "native_drop_debit_empty_slot_unavailable";
            auto* slot = after.get();
            if (storage == inventory.equipment)
            {
                Unreal::FScriptArrayHelper staged(inventory.equipment, after.get());
                slot = staged.GetRawPtr(match.index);
            }
            inventory.row->CopyCompleteValue(slot, empty.get());
        }
        storage->CopyCompleteValue(target, after.get());
        Match remaining;
        if (qualify(owner) && storage->Identical(after.get(), target) &&
            inspect_owner(inventory, save, guid, remaining) && !remaining.count) return {};
        if (qualify(owner) && storage->Identical(after.get(), target))
            storage->CopyCompleteValue(target, before.get());
        return qualify(owner) && storage->Identical(before.get(), target)
            ? "native_drop_debit_rolled_back" : "mutation_unverified_native_drop_debit";
    }

    StockDropBody materialize_stock_drop(Unreal::UWorld* world, Unreal::UObject* pawn,
        Unreal::UObject* stock, Unreal::UObject* scratch, std::string_view identity,
        const std::array<double, 9>& pose)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(stock) || !live(scratch) || scratch == stock)
            return {{}, "stock_drop_materialization_scope"};
        const auto scope_current = [&] {
            Owner owner;
            return shared_loot::qualify_escrow_owner_in_world(world, reinterpret_cast<Address>(pawn),
                reinterpret_cast<Address>(stock), reinterpret_cast<Address>(stock), owner);
        };
        const auto guid = parse_guid(identity);
        Inventory inventory;
        if (guid == Guid{} || !scope_current() || !inventory.bind() || scratch->GetClassPrivate() != inventory.save_class ||
            !std::ranges::all_of(std::span{pose}.first(3), [](double value) { return std::abs(value) <= 1e7; }) ||
            !std::ranges::all_of(std::span{pose}.subspan(3, 3), [](double value) { return std::abs(value) <= 360.; }) ||
            !std::ranges::all_of(std::span{pose}.last(3), [](double value) { return value != 0. && std::abs(value) <= 100.; }))
            return {{}, "stock_drop_materialization_input"};

        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 1 || !qualified_escrow(inventory, scratch, rows, 1))
            return {{}, "stock_drop_materialization_escrow_shape"};
        const auto* row = rows.GetRawPtr(0);
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(row));
        if (!type || inventory.identity(row) != guid || stock_cash::is_family(type) ||
            inventory.never_drop->GetPropertyValueInContainer(row))
            return {{}, "stock_drop_materialization_escrow_item"};
        const auto stock_item = export_stock_inventory_row(scratch, inventory.row, row);
        auto original = copy_value(inventory.row, row);
        if (!stock_item || !original) return {{}, "stock_drop_materialization_escrow_snapshot"};

        const auto object = [](Unreal::UObject* value, const Unreal::TCHAR* name) -> Unreal::UObject* {
            auto* property = field<Unreal::FObjectProperty>(value, name);
            return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(value)) : nullptr;
        };
        auto* game = object(world, STR("OwningGameInstance"));
        auto* spawn = find<Unreal::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:SpawnItemActor"));
        auto* item = parameter<Unreal::FStructProperty>(spawn, STR("Item"), 0, false);
        auto* transform = parameter<Unreal::FStructProperty>(spawn, STR("SpawnTransform"), 0x50, false);
        auto* collision = parameter<Unreal::FEnumProperty>(spawn, STR("CollisionHandlingOverride"), 0xB0, false);
        auto* mode = parameter<Unreal::FByteProperty>(spawn, STR("Item_RespawnMode"), 0xB1, false);
        auto* instigator = parameter<Unreal::FObjectProperty>(spawn, STR("Instigator"), 0xB8, false);
        auto* owner = parameter<Unreal::FObjectProperty>(spawn, STR("Owner"), 0xC0, false);
        auto* output = parameter<Unreal::FObjectProperty>(spawn, STR("Actor"), 0xC8, true);
        auto* collision_byte = collision ? Unreal::CastField<Unreal::FByteProperty>(collision->GetUnderlyingProperty()) : nullptr;
        auto* actor_class = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        if (!live(game) || !spawn || spawn->GetOuterPrivate() != game->GetClassPrivate() ||
            spawn->GetNumParms() != 7 || spawn->GetParmsSize() != 0xD0 || spawn->GetReturnProperty() ||
            spawn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !inventory.same_type(item) || item->GetSize() != 0x50 || !transform || transform->GetSize() != sizeof(Unreal::FTransform) ||
            transform->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Transform")) ||
            !collision_byte || collision_byte->GetSize() != 1 ||
            collision->GetEnum().Get() != find<Unreal::UEnum>(STR("/Script/Engine.ESpawnActorCollisionHandlingMethod")) ||
            !mode || !instigator || !owner || owner->GetPropertyClass().Get() != actor_class || !output ||
            !output->GetPropertyClass().Get() || !type->IsChildOf(output->GetPropertyClass().Get()))
            return {{}, "stock_drop_materialization_spawn_schema"};

        alignas(16) std::array<std::byte, parameter_capacity> arguments{};
        item->InitializeValue_InContainer(arguments.data());
        const auto destroy = [item](std::byte* data) { item->DestroyValue_InContainer(data); };
        const std::unique_ptr<std::byte, decltype(destroy)> prepared(arguments.data(), destroy);
        item->CopyCompleteValue(item->ContainerPtrToValuePtr<void>(arguments.data()), original.get());
        const Unreal::FTransform exact_pose{Unreal::FRotator(pose[3], pose[4], pose[5]).Quaternion(),
            Unreal::FVector(pose[0], pose[1], pose[2]), Unreal::FVector(pose[6], pose[7], pose[8])};
        std::memcpy(transform->ContainerPtrToValuePtr<void>(arguments.data()), &exact_pose, sizeof(exact_pose));
        collision_byte->SetPropertyValue(collision->ContainerPtrToValuePtr<void>(arguments.data()), 1); // AlwaysSpawn.
        mode->SetPropertyValueInContainer(arguments.data(), 0);
        owner->SetObjectPropertyValue(owner->ContainerPtrToValuePtr<void>(arguments.data()), pawn);
        const Unreal::FWeakObjectPtr retained{scratch};
        game->ProcessEvent(spawn, arguments.data());

        auto* actor = Unreal::Cast<Unreal::AActor>(output->GetObjectPropertyValue(
            output->ContainerPtrToValuePtr<void>(arguments.data())));
        if (!live(actor) || actor->GetWorld() != world || actor->GetClassPrivate() != type ||
            actor->HasAnyFlags(Unreal::RF_WasLoaded)) return {{}, "stock_drop_materialization_spawn_unqualified"};
        auto* physics = field<Unreal::FBoolProperty>(actor, STR("Physics"));
        auto* replication = field<Unreal::FBoolProperty>(actor, STR("bReplicates"));
        auto* box = object(actor, STR("Box"));
        const auto location = actor->K2_GetActorLocation();
        std::string_view error = "stock_drop_materialization_body_unqualified";
        if (retained.Get() == scratch && scope_current() && live(box) && box->GetOuterPrivate() == actor &&
            object(actor, STR("RootComponent")) == box && object(actor, STR("Owner")) == pawn && physics &&
            physics->GetPropertyValueInContainer(actor) && replication && !replication->GetPropertyValueInContainer(actor))
        {
            error = "stock_drop_materialization_pose_changed";
            if (std::hypot(location.X() - pose[0], location.Y() - pose[1], location.Z() - pose[2]) <= 5.)
            {
                error = "stock_drop_materialization_item_changed";
                Unreal::FScriptArrayHelper retained_rows(inventory.backpack,
                    inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
                auto restored = export_stock_drop(scratch, inventory.row, original.get(), actor);
                if (restored && restored->row.guid == stock_item->guid && restored->row.text == stock_item->text &&
                    retained_rows.Num() == 1 && inventory.identical(retained_rows.GetRawPtr(0), original.get()))
                    return {std::move(restored), {}};
            }
        }
        actor->SetActorEnableCollision(false);
        actor->SetActorHiddenInGame(true);
        actor->K2_DestroyActor();
        return {{}, error};
    }

    ClaimResult claim_dropped_stock_row(Unreal::UWorld* world, Unreal::UObject* pawn,
        Unreal::UObject* save, Unreal::UObject* stock, Unreal::UObject* scratch, std::string_view identity,
        std::string_view pickup_flag)
    {
        if (!Unreal::IsInGameThreadRaw() || !world || !pawn || !save || !stock || !scratch)
            return {false, "native_drop_claim_unavailable"};
        const auto guid = parse_guid(identity);
        if (guid == Guid{}) return {false, "native_loot_exact_escrow_guid_required"};
        const auto qualify = [&](Owner& owner) {
            return shared_loot::qualify_escrow_owner_in_world(world, reinterpret_cast<Address>(pawn),
                reinterpret_cast<Address>(save), reinterpret_cast<Address>(stock), owner);
        };
        try
        {
            Owner owner;
            if (!qualify(owner)) return {false, "native_drop_claim_unavailable"};
            auto* instance = save == stock ? canonical_game_instance(owner) : nullptr;
            auto* refresh = save == stock ? stock_carry_refresh(instance) : nullptr;
            if (save == stock && !refresh) return {false, "native_drop_stock_carry_schema"};

            auto result = claim_row<false, false>(qualify, reinterpret_cast<Address>(scratch), 0, guid, true, pickup_flag);
            if (!refresh || !result.accepted || result.status == "already_claimed") return result;
            if (!qualify(owner) || canonical_game_instance(owner) != instance)
                return {false, "mutation_unverified_native_drop_carry_scope"};
            // Stock pickup recalculates carry weight and the passive effects derived from this backpack.
            instance->ProcessEvent(refresh, nullptr);
            if (!qualify(owner) || canonical_game_instance(owner) != instance)
                return {false, "mutation_unverified_native_drop_carry_scope"};
            return result;
        }
        catch (const std::exception&)
        {
            return {false, "mutation_unverified_native_drop_claim"};
        }
    }

    static ClaimResult claim_placed_item(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
        Unreal::UObject* canonical, Unreal::UObject* actor, const PlacedSourceChange& source, Unreal::UClass* defaults,
        bool auto_equip, const PlacedStockRow* retained = nullptr)
    {
        constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        const bool qualified_item = retained || (defaults ? live(defaults) && actor && actor->GetClassPrivate() == defaults &&
            defaults->GetClassDefaultObject().Get() == actor && actor->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            !actor->HasAnyFlags(destroyed) && !actor->IsUnreachable() : live(actor));
        if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(pawn) || !live(save) ||
            !live(canonical) || !qualified_item || !source.apply || !source.settled || !source.restore)
            return {false, "native_placed_pickup_owner_unavailable"};
        const Unreal::FWeakObjectPtr saved_world{world}, saved_pawn{pawn}, saved_save{save},
            saved_canonical{canonical}, saved_actor{actor};
        const auto current_item = [&] { return retained || saved_actor.Get() == actor; };
        const auto current_owner = [&](Owner& owner) {
            return saved_world.Get() == world && saved_pawn.Get() == pawn && saved_save.Get() == save &&
                saved_canonical.Get() == canonical &&
                shared_loot::qualify_escrow_owner_in_world(world, reinterpret_cast<Address>(pawn),
                    reinterpret_cast<Address>(save), reinterpret_cast<Address>(canonical), owner);
        };
        Owner owner;
        if (!current_owner(owner)) return {false, "native_placed_pickup_owner_unavailable"};
        if (actor && !defaults && stock_cash::is_family(actor->GetClassPrivate()))
        {
            auto* instance = canonical_game_instance(owner);
            stock_wallet::Wallet wallet;
            const auto amount = stock_cash::placed_value(actor);
            if (!amount || !instance || !wallet.bind(instance))
                return {false, "native_placed_cash_schema_unavailable"};
            const auto balance = wallet.flag_value(instance, STR("Player_Cash"));
            if (balance.first < 0 || balance.first > (std::numeric_limits<int>::max)() - amount)
                return {false, "native_placed_cash_wallet_out_of_range"};
            const auto owns_source = [&] {
                return saved_actor.Get() == actor && current_owner(owner) && canonical_game_instance(owner) == instance;
            };
            bool credit_started = false;
            try
            {
                // Settle the source before the stock wallet helper credits the campaign.
                // The caller uses the co-op ledger for streamed placements.
                if (owns_source() && source.apply() && owns_source() && source.settled() &&
                    wallet.flag_value(instance, STR("Player_Cash")) == balance)
                {
                    credit_started = true;
                    wallet.change(instance, amount, false);
                    const auto after = balance.first + amount;
                    if (owns_source() && source.settled() &&
                        wallet.flag_value(instance, STR("Player_Cash")) == std::pair{after, true})
                        return {true, "cash_credited", amount, balance.first, after};
                }
                if (!credit_started && owns_source() && wallet.flag_value(instance, STR("Player_Cash")) == balance &&
                    source.restore())
                    return {false, "native_placed_cash_not_committed"};
            }
            catch (const std::exception&) {}
            // A second claim must never credit a potentially consumed source.
            return {false, "mutation_unverified_native_placed_cash"};
        }
        Unreal::UObject* instance{};
        Unreal::UFunction* refresh{};
        if (save == canonical)
        {
            instance = canonical_game_instance(owner);
            refresh = stock_carry_refresh(instance);
            if (!refresh) return {false, "native_placed_pickup_carry_schema"};
        }
        Inventory inventory;
        if (!inventory.bind()) return {false, "native_placed_pickup_inventory_schema"};
        std::array<Unreal::UObject*, max_party> protected_saves{};
        if (!other_saves(owner, inventory, protected_saves)) return {false, "native_placed_pickup_owner_conflict"};

        auto* storage = inventory.backpack;
        auto* target = storage->ContainerPtrToValuePtr<void>(save);
        auto before = copy_value(storage, target);
        if (!before) return {false, "native_placed_pickup_snapshot_unavailable"};
        Value item;
        if (retained)
        {
            item = Value(inventory.row->AllocateAndInitializeValue(), {inventory.row});
            if (item && !import_row(inventory, save, item.get(), retained->item).empty()) item.reset();
        }
        else item = convert(inventory, pawn, actor);
        if (!item || !current_item() || !current_owner(owner) || !storage->Identical(before.get(), target))
            return {false, "native_placed_pickup_payload_unverified"};
        const auto guid = inventory.identity(item.get());
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(item.get()));
        if (!type || guid == Guid{} || silverfish::stock_cash::is_family(type))
            return {false, "native_placed_pickup_payload_unverified"};
        const auto exclusive = [&](const Guid& id, const void* expected) {
            Match local;
            if (!inspect_owner(inventory, save, id, local) ||
                (expected ? local.count != 1 || local.row != expected : local.count != 0)) return false;
            for (auto* other : protected_saves)
            {
                if (!other) break;
                Match remote;
                if (!inspect_owner(inventory, other, id, remote) || remote.count) return false;
            }
            return true;
        };
        if (!exclusive(guid, nullptr)) return {false, "native_placed_pickup_guid_conflict"};

        auto* source_stacks = retained ? nullptr : field<Unreal::FBoolProperty>(actor, STR("Stacks"));
        if (!retained && !source_stacks) return {false, "native_placed_pickup_stack_schema"};
        const bool stacks = retained ? retained->stacks : source_stacks->GetPropertyValueInContainer(actor);
        StackPickup stack;
        if (stacks)
        {
            if (auto_equip)
            {
                auto* loadout = inventory.equipment->ContainerPtrToValuePtr<void>(save);
                Unreal::FScriptArrayHelper slots(inventory.equipment, loadout);
                stack = propose_stack(inventory, type, item.get(), slots);
                if (stack.row)
                {
                    storage = inventory.equipment;
                    target = loadout;
                    before = copy_value(storage, target);
                    if (!before) return {false, "native_placed_pickup_snapshot_unavailable"};
                }
            }
            Unreal::FScriptArrayHelper rows(storage, target);
            if (!stack.row) stack = propose_stack(inventory, type, item.get(), rows);
            if (stack.row)
            {
                const auto* current = rows.GetRawPtr(stack.index);
                if (!exclusive(stack.guid, current)) return {false, "native_placed_pickup_stack_guid_conflict"};
                if (!stock_stack_matches(pawn, inventory.row, current, stack.row.get(), stack.units))
                    return {false, "native_placed_pickup_stack_unverified"};
                if (!current_item() || !current_owner(owner) || !storage->Identical(before.get(), target))
                    return {false, "native_placed_pickup_stack_unverified"};
            }
        }

        auto proposed = copy_value(storage, before.get());
        if (!proposed) return {false, "native_placed_pickup_snapshot_unavailable"};
        Unreal::FScriptArrayHelper staged(storage, proposed.get());
        if (!stack.row && staged.Num() >= max_inventory) return {false, "native_placed_pickup_backpack_full"};
        const auto index = stack.row ? stack.index : staged.AddValue();
        const auto* expected = stack.row ? stack.row.get() : item.get();
        inventory.row->CopyCompleteValue(staged.GetRawPtr(index), expected);
        if (!inventory.identical(staged.GetRawPtr(index), expected)) return {false, "native_placed_pickup_row_unverified"};
        ClaimResult receipt{true, stack.row ? "merged" : "claimed", stack.units, stack.before, stack.before + stack.units,
                            print_guid(stack.row ? stack.guid : guid)};
        if (!export_row(inventory, save, expected, receipt.inventory.emplace()) ||
            receipt.inventory->guid != receipt.inventory_guid)
            return {false, "native_placed_pickup_export_unverified"};

        bool refresh_attempted = false;
        const auto rollback = [&]() -> ClaimResult {
            bool inventory_restored = false;
            bool source_restored = false;
            try
            {
                if (saved_save.Get() == save && storage->Identical(proposed.get(), target))
                    storage->CopyCompleteValue(target, before.get());
                inventory_restored = saved_save.Get() == save && storage->Identical(before.get(), target);
            }
            catch (const std::exception&) {}
            try { source_restored = source.restore(); }
            catch (const std::exception&) {}
            if (refresh_attempted && inventory_restored)
            {
                try
                {
                    if (current_owner(owner) && canonical_game_instance(owner) == instance)
                    {
                        instance->ProcessEvent(refresh, nullptr);
                        inventory_restored = current_owner(owner) && storage->Identical(before.get(), target);
                    }
                    else inventory_restored = false;
                }
                catch (const std::exception&) { inventory_restored = false; }
            }
            return inventory_restored && source_restored
                ? ClaimResult{false, "native_placed_pickup_not_committed"}
                : ClaimResult{false, "mutation_unverified_native_placed_pickup"};
        };
        try
        {
            storage->CopyCompleteValue(target, proposed.get());
            if (storage->Identical(proposed.get(), target) && current_owner(owner) && current_item() &&
                source.apply() && current_owner(owner) && (!refresh || canonical_game_instance(owner) == instance))
            {
                if (refresh)
                {
                    refresh_attempted = true;
                    instance->ProcessEvent(refresh, nullptr);
                }
                if (current_owner(owner) && storage->Identical(proposed.get(), target) && source.settled()) return receipt;
            }
        }
        catch (const std::exception&) {}
        return rollback();
    }

    ClaimResult claim_placed_stock_item(Unreal::UWorld* world, Unreal::UObject* pawn,
        Unreal::UObject* save, Unreal::UObject* canonical, Unreal::UObject* actor, const PlacedSourceChange& source, bool auto_equip)
    {
        return claim_placed_item(world, pawn, save, canonical, actor, source, nullptr, auto_equip);
    }

    std::optional<PlacedStockRow> capture_placed_stock_item(Unreal::UObject* pawn,
        Unreal::UObject* save, Unreal::UObject* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(pawn) || !live(save) || !live(actor)) return {};
        Inventory inventory;
        if (!inventory.bind() || save->GetClassPrivate() != inventory.save_class) return {};
        const Unreal::FWeakObjectPtr instance{actor}, owner{pawn}, scoped_save{save};
        auto* field_stacks = field<Unreal::FBoolProperty>(actor, STR("Stacks"));
        if (!field_stacks) return {};
        const bool stacks = field_stacks->GetPropertyValueInContainer(actor);
        auto row = convert(inventory, pawn, actor);
        if (!row || instance.Get() != actor || owner.Get() != pawn || scoped_save.Get() != save ||
            field_stacks->GetPropertyValueInContainer(actor) != stacks) return {};
        PlacedStockRow item{{}, stacks};
        if (!export_row(inventory, save, row.get(), item.item)) return {};
        return item;
    }

    ClaimResult claim_retained_placed_stock_item(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
        Unreal::UObject* canonical, const PlacedStockRow& item, const PlacedSourceChange& source, bool auto_equip)
    {
        return claim_placed_item(world, pawn, save, canonical, nullptr, source, nullptr, auto_equip, &item);
    }

    ClaimResult claim_placed_stock_defaults(Unreal::UWorld* world, Unreal::UObject* pawn, Unreal::UObject* save,
        Unreal::UObject* canonical, Unreal::UClass* type, const PlacedSourceChange& source)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(type)) return {false, "native_placed_pickup_owner_unavailable"};
        return claim_placed_item(world, pawn, save, canonical, type->GetClassDefaultObject().Get(), source, type, false);
    }

    template <typename Receive>
    static bool with_stock_stack(Unreal::UObject* pawn, Unreal::FStructProperty* row,
                                 const void* previous, int difference, Receive receive)
    {
        auto* fn = find<Unreal::UFunction>(stack_path);
        auto* library = find<Unreal::UObject>(stack_library);
        auto* input = field<Unreal::FStructProperty>(fn, STR("InventoryItem_Struct"));
        auto* delta = parameter<Unreal::FIntProperty>(fn, STR("Difference"), 0x50, false);
        auto* context = parameter<Unreal::FObjectProperty>(fn, STR("__WorldContext"), 0x58, false);
        auto* output = parameter<Unreal::FStructProperty>(fn, STR("StackedStruct"), 0x60, true);
        if (!fn || !library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            fn->GetOuterPrivate() != library->GetClassPrivate() || fn->GetNumParms() != 4 ||
            fn->GetReturnProperty() || fn->GetParmsSize() > parameter_capacity ||
            fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || !input || !delta || !context || !output ||
            !input->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm | Unreal::CPF_ReferenceParm | Unreal::CPF_ConstParm) ||
            input->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) || input->GetOffset_Internal() != 0 ||
            output->HasAnyPropertyFlags(Unreal::CPF_ReferenceParm) || input->GetSize() != 0x50 || output->GetSize() != 0x50 ||
            input->GetStruct().Get() != row->GetStruct().Get() || output->GetStruct().Get() != row->GetStruct().Get() ||
            context->GetPropertyClass().Get() != find<Unreal::UClass>(STR("/Script/CoreUObject.Object"))) return false;

        alignas(std::max_align_t) std::array<std::byte, parameter_capacity> buffer{};
        auto* storage = buffer.data();
        input->InitializeValue_InContainer(storage);
        output->InitializeValue_InContainer(storage);
        auto release = [input, output](std::byte* data) {
            output->DestroyValue_InContainer(data);
            input->DestroyValue_InContainer(data);
        };
        const std::unique_ptr<std::byte, decltype(release)> lifetime(storage, release);
        input->CopyCompleteValue(input->ContainerPtrToValuePtr<void>(storage), previous);
        delta->SetPropertyValueInContainer(storage, difference);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(storage), pawn);
        library->ProcessEvent(fn, storage);
        return receive(output->ContainerPtrToValuePtr<void>(storage));
    }

    bool stock_stack_matches(Unreal::UObject* pawn, Unreal::FStructProperty* row,
                             const void* previous, const void* expected, int difference)
    {
        auto* payload = field<Unreal::FStructProperty>(row->GetStruct().Get(), STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        return payload && with_stock_stack(pawn, row, previous, difference, [&](const void* calculated) {
            return row->Identical(calculated, expected) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(calculated),
                                   payload->ContainerPtrToValuePtr<void>(expected));
        });
    }

    bool calculate_stock_stack(Unreal::UObject* pawn, Unreal::FStructProperty* row,
                               const void* previous, void* calculated, int difference)
    {
        return with_stock_stack(pawn, row, previous, difference, [&](const void* value) {
            row->CopyCompleteValue(calculated, value);
            return true;
        });
    }

    std::optional<StockRow> export_stock_inventory_row(Unreal::UObject* save,
        Unreal::FStructProperty* schema, const void* value)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(save) || !value) return {};
        Inventory inventory;
        if (!inventory.bind() || save->GetClassPrivate() != inventory.save_class || !inventory.same_type(schema) ||
            !live(inventory.klass(value)) || inventory.identity(value) == Guid{}) return {};
        StockRow result;
        if (!export_row(inventory, save, value, result)) return {};
        return result;
    }

    std::optional<RollRow> export_stock_drop(Unreal::UObject* save, Unreal::FStructProperty* schema,
        const void* value, Unreal::UObject* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(save) || !live(actor) || !value) return {};
        Inventory inventory;
        if (!inventory.bind() || save->GetClassPrivate() != inventory.save_class || !inventory.same_type(schema) ||
            !actor->IsA(inventory.item_base) || inventory.klass(value) != actor->GetClassPrivate() ||
            inventory.identity(value) == Guid{}) return {};
        auto* actor_payload = field<Unreal::FStructProperty>(actor, STR("DataStruct"));
        if (!actor_payload || actor_payload->GetStruct().Get() != inventory.payload->GetStruct().Get() ||
            !matches_actor(inventory.ammo, value, actor, STR("Ammo")) ||
            !matches_actor(inventory.weight, value, actor, STR("Weight")) ||
            !matches_actor(inventory.value, value, actor, STR("Value")) ||
            !matches_actor(inventory.tag, value, actor, STR("DataTag")) ||
            !matches_actor(inventory.never_drop, value, actor, STR("NeverDrop")) ||
            !inventory.payload->Identical(inventory.payload->ContainerPtrToValuePtr<void>(value),
                                          actor_payload->ContainerPtrToValuePtr<void>(actor))) return {};

        RollRow result{actor};
        if (!export_row(inventory, save, value, result.row)) return {};
        auto* dropped = static_cast<Unreal::AActor*>(actor);
        const auto location = dropped->K2_GetActorLocation();
        const auto rotation = dropped->K2_GetActorRotation();
        const auto scale = dropped->GetActorScale3D();
        result.transform = {location.X(), location.Y(), location.Z(), rotation.GetPitch(), rotation.GetYaw(),
                            rotation.GetRoll(), scale.X(), scale.Y(), scale.Z()};
        result.actor_name = RC::to_utf8_string(actor->GetFullName());
        result.ammo = inventory.ammo->GetPropertyValueInContainer(value);
        if (result.actor_name.empty() || result.actor_name.size() > 512 ||
            result.actor_name.find_first_of("\t\r\n") != std::string::npos || result.ammo < -1 ||
            !std::ranges::all_of(result.transform, [](double coordinate) { return std::isfinite(coordinate); })) return {};
        return result;
    }

    bool convert_stock_item(Unreal::UObject* pawn, Unreal::UObject* actor, void* initialized_row)
    {
        Inventory inventory;
        if (!pawn || !actor || !initialized_row || !inventory.bind()) return false;
        const auto row = convert(inventory, pawn, actor);
        if (!row) return false;
        inventory.row->CopyCompleteValue(initialized_row, row.get());
        return inventory.identical(initialized_row, row.get());
    }

    std::optional<RollRow> export_stock_actor_drop(Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(pawn) || !live(save) || !live(actor)) return {};
        Inventory inventory;
        if (!inventory.bind() || save->GetClassPrivate() != inventory.save_class) return {};
        const Unreal::FWeakObjectPtr pawn_ref{pawn}, save_ref{save}, original{actor};
        const auto row = convert(inventory, pawn, actor);
        if (!row || pawn_ref.Get() != pawn || save_ref.Get() != save || original.Get() != actor) return {};
        return export_stock_drop(save, inventory.row, row.get(), actor);
    }
    bool backpack_has_class(Unreal::UObject* save, Unreal::UClass* item_class)
    {
        Inventory inventory;
        if (!Unreal::IsInGameThreadRaw() || !live(save) || save->GetClassPrivate() != inventory.save_class ||
            !inventory.bind() || !live(item_class) || !item_class->IsChildOf(inventory.item_base)) return false;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() > max_inventory) return false;
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            if (inventory.klass(row) != item_class) continue;
            const auto id = inventory.identity(row);
            Match identity;
            if (id != Guid{} && inspect_owner(inventory, save, id, identity) && identity.count == 1 && identity.row == row)
                return true;
        }
        return false;
    }

    bool selected_tool_guid(Unreal::UObject* save, Unreal::UClass* type, std::string& guid)
    {
        Inventory inventory;
        if (!Unreal::IsInGameThreadRaw() || !live(save) || save->GetClassPrivate() != inventory.save_class ||
            !inventory.bind()) return false;
        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (!selected || !live(type) || !type->IsChildOf(inventory.item_base)) return false;
        const auto index = selected->GetPropertyValueInContainer(save);
        Unreal::FScriptArrayHelper rows(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(save));
        if (index < 0 || index >= rows.Num() || rows.Num() > max_inventory) return false;
        const auto* row = rows.GetRawPtr(index);
        const auto id = inventory.identity(row);
        if (inventory.klass(row) != type || inventory.ammo->GetPropertyValueInContainer(row) != -1 || id == Guid{}) return false;
        Match identity;
        if (!inspect_owner(inventory, save, id, identity) || identity.count != 1 || identity.row != row) return false;
        guid = print_guid(id);
        return true;
    }

    bool sealed_package_guid(Unreal::UObject* save, std::string& guid)
    {
        Inventory inventory;
        auto* type = find<Unreal::UClass>(sealed_package_path);
        if (!Unreal::IsInGameThreadRaw() || !type || !live(save) || save->GetClassPrivate() != inventory.save_class ||
            !inventory.bind()) return false;
        Guid id{};
        const void* assigned{};
        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() < 0 || rows.Num() > max_inventory) return false;
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* row = rows.GetRawPtr(index);
                if (inventory.klass(row) != type) continue;
                if (assigned || property != inventory.backpack || !sealed_package_row(inventory, row)) return false;
                assigned = row;
                id = inventory.identity(row);
            }
        }
        if (inventory.klass(inventory.armor->ContainerPtrToValuePtr<void>(save)) == type ||
            inventory.klass(inventory.helmet->ContainerPtrToValuePtr<void>(save)) == type) return false;
        if (assigned)
        {
            Match identity;
            if (!inspect_owner(inventory, save, id, identity) || identity.count != 1 || identity.row != assigned) return false;
            guid = print_guid(id);
        }
        else guid.clear();
        return true;
    }

    bool capture_sealed_package(Unreal::UObject* pawn, Unreal::UObject* package, Address scratch_address, std::string& guid)
    {
        Inventory inventory;
        auto* type = find<Unreal::UClass>(sealed_package_path);
        if (!Unreal::IsInGameThreadRaw() || !type || !live(package) || package->GetClassPrivate() != type ||
            !live(pawn) || !inventory.bind()) return false;
        std::string_view failure;
        auto* scratch = isolated_save(scratch_address, inventory, failure);
        if (!scratch) return false;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 0 || !qualified_escrow(inventory, scratch, rows, 1)) return false;
        const auto item = convert(inventory, pawn, package);
        if (!item || !sealed_package_row(inventory, item.get())) return false;
        AddedRows append{rows};
        const auto index = rows.AddValue();
        if (index != 0 || rows.Num() != 1) return false;
        inventory.row->CopyCompleteValue(rows.GetRawPtr(0), item.get());
        if (!inventory.identical(rows.GetRawPtr(0), item.get()) || !qualified_escrow(inventory, scratch, rows, 1)) return false;
        guid = print_guid(inventory.identity(item.get()));
        append.committed = true;
        return true;
    }

    bool verify_sealed_package(Address scratch_address, std::string_view guid, Unreal::UObject* pawn, Unreal::UObject* package)
    {
        Inventory inventory;
        const auto id = parse_guid(guid);
        if (!Unreal::IsInGameThreadRaw() || id == Guid{} || !inventory.bind()) return false;
        std::string_view failure;
        auto* scratch = isolated_save(scratch_address, inventory, failure);
        if (!scratch) return false;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(scratch));
        if (rows.Num() != 1 || !qualified_escrow(inventory, scratch, rows, 1)) return false;
        const auto* stored = rows.GetRawPtr(0);
        if (inventory.identity(stored) != id || !sealed_package_row(inventory, stored)) return false;
        if (!package) return pawn == nullptr;
        if (!live(pawn) || !live(package) || package->GetClassPrivate() != inventory.klass(stored)) return false;
        const auto actual = convert(inventory, pawn, package);
        if (!actual) return false;
        // ItemActorToStruct assigns a fresh GUID on every conversion. Only the
        // scratch copy is normalized before comparing all other stock fields.
        inventory.guid->CopyCompleteValue(inventory.guid->ContainerPtrToValuePtr<void>(actual.get()),
                                          inventory.guid->ContainerPtrToValuePtr<void>(stored));
        return inventory.identical(stored, actual.get());
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishCaptureNativeLootEscrow", capture<false>);
        lua.register_function("SilverfishVerifyNativeLootEscrow", verify_escrow);
        lua.register_function("SilverfishExportNativeLootEscrow", export_escrow);
        lua.register_function("SilverfishImportNativeLootEscrow", import_escrow);
        lua.register_function("SilverfishClaimNativeLootEscrow", claim<false>);
        lua.register_function("SilverfishMergeNativeGroundStack", claim<false, true>);
        lua.register_function("SilverfishCaptureNativeEnemyLootEscrow", capture<true>);
        lua.register_function("SilverfishCaptureStockEnemyDrop", capture_stock_enemy_drop);
        lua.register_function("SilverfishCaptureNativeMushroom", capture_mushroom);
        lua.register_function("SilverfishSampleNativeMushroomRows", sample_mushroom_patch<true>);
        if (env_flag("SILVERFISH_COOP_HEADLESS") && env_flag("SILVERFISH_COOP_TITLE_FIXTURES"))
            lua.register_function("SilverfishSampleNativeMushroomPatchRaw", sample_mushroom_patch<false>);
        lua.register_function("SilverfishClaimNativeEnemyLootEscrow", claim<true>);
    }
}
