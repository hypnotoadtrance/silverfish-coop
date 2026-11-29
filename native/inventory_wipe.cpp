#include "inventory_wipe.hpp"

#include "content_paths.hpp"
#include "resident_party_view.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWorldContext.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;
    using Guid = std::array<std::uint32_t, 4>;

    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto item_base_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto row_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto guid_path = STR("/Script/CoreUObject.Guid");
    constexpr auto payload_path = STR("/Script/StructUtils.InstancedStruct");
    constexpr std::array guid_names{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr int max_array_rows = 4096;
    constexpr int max_items = 2 * max_array_rows + 2;
    constexpr auto wipe_screen_path =
        STR("/Game/Classes/GUI/GameOver_RespawnPenalties_Widget.GameOver_RespawnPenalties_Widget_C");
    constexpr std::array protected_screen_functions{
        STR("BndEvt__GameOver_RespawnPenalties_Widget_Button_Continue_K2Node_ComponentBoundEvent_1_Pressed__DelegateSignature"),
        STR("Manage_InventorySlots"),
        STR("Compile Data and Respawn"),
        STR("ExitFade"),
        STR("BndEvt__GameOver_RespawnPenalties_Widget_Button_DebugCam_K2Node_ComponentBoundEvent_0_Pressed__DelegateSignature"),
    };

    struct ScreenScope
    {
        Unreal::FWeakObjectPtr widget;
        std::array<Unreal::UFunction*, protected_screen_functions.size()> functions{};
        unsigned pending{};
    };

    std::atomic<bool> screen_hooks_installed{};
    std::atomic<Unreal::UClass*> guarded_screen_class{};
    thread_local std::array<ScreenScope, 8> screens;
    std::array<Hook::GlobalCallbackId, 3> screen_callbacks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};

    template <typename T>
    T* find(const Unreal::TCHAR* name)
    {
        return Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, name);
    }

    template <typename T>
    T* field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* result = owner ? Unreal::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return result && result->GetArrayDim() == 1 ? result : nullptr;
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool flag(const char* key)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), key) == 0 &&
               size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return flag("SILVERFISH_COOP_NATIVE_ZONE");
    }

    void intercept_screen(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* widget, Unreal::UFunction* callee)
    {
        auto* type = guarded_screen_class.load(std::memory_order_acquire);
        if (!type || !widget || !callee || widget->GetClassPrivate() != type ||
            !Unreal::IsInGameThreadRaw() || iteration.OriginalFunctionCallPrevented()) return;
        for (auto& screen : screens)
        {
            if (widget != screen.widget.Get()) continue;
            const auto found = std::ranges::find(screen.functions, callee);
            if (found == screen.functions.end()) return;
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented())
                screen.pending |= 1U << (found - screen.functions.begin());
            return;
        }
    }

    void intercept_screen_event(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* widget,
                                Unreal::UFunction* callee, void*)
    {
        intercept_screen(iteration, widget, callee);
    }

    void intercept_screen_script(Hook::TCallbackIterationData<void>& iteration, Unreal::UObject* widget,
                                 Unreal::FFrame& frame, void*)
    {
        intercept_screen(iteration, widget, frame.Node());
    }

    bool bind_screen(Unreal::UObject* widget)
    {
        auto* type = find<Unreal::UClass>(wipe_screen_path);
        if (!live(widget) || !type || widget->GetClassPrivate() != type) return false;

        auto position = screens.end();
        for (auto entry = screens.begin(); entry != screens.end(); ++entry)
        {
            if (entry->widget.Get() == widget) return true;
            if (position == screens.end() && !entry->widget.Get()) position = entry;
        }
        if (position == screens.end()) return false;

        ScreenScope scope{};
        scope.widget = widget;
        for (std::size_t index = 0; index < protected_screen_functions.size(); ++index)
        {
            auto* function = widget->GetFunctionByNameInChain(Unreal::FName(protected_screen_functions[index]));
            if (!function || function->GetOuterPrivate() != type || function->GetNumParms() ||
                function->GetParmsSize() || function->GetReturnProperty() ||
                function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return false;
            scope.functions[index] = function;
        }
        // Keep the guard active until Unreal destroys the widget so a deferred
        // callback cannot start the stock respawn after the menu is removed.
        *position = scope;
        guarded_screen_class.store(type, std::memory_order_release);
        return true;
    }

    bool bind_legacy_screen(Address address)
    {
        Unreal::UObject* widget = nullptr;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (reinterpret_cast<Address>(object) != address) return RC::LoopAction::Continue;
            widget = object;
            return RC::LoopAction::Break;
        });
        return bind_screen(widget);
    }

    unsigned take_actions(const Unreal::UObject* widget)
    {
        for (auto& screen : screens)
        {
            if (!widget || screen.widget.Get() != widget) continue;
            return std::exchange(screen.pending, 0);
        }
        return 0;
    }

    int arm_screen(const Lua& lua)
    {
        bool armed = false;
        if (screen_hooks_installed.load(std::memory_order_acquire) && Unreal::IsInGameThreadRaw() &&
            lua.get_stack_size() == 1 && lua.is_integer(1))
        {
            const auto address = lua.get_integer();
            armed = address > 0 && bind_legacy_screen(static_cast<Address>(address));
        }
        lua.set_bool(armed);
        return 1;
    }

    int take_screen_actions(const Lua& lua)
    {
        unsigned pending = 0;
        if (screen_hooks_installed.load(std::memory_order_acquire) && Unreal::IsInGameThreadRaw() &&
            lua.get_stack_size() == 1 && lua.is_integer(1))
        {
            const auto address = lua.get_integer();
            if (address > 0) pending = take_actions(reinterpret_cast<const Unreal::UObject*>(static_cast<Address>(address)));
        }
        lua.set_integer(pending);
        return 1;
    }

    int result(const Lua& lua, bool ok, std::string_view message)
    {
        lua.set_bool(ok);
        lua.set_string(message);
        return 2;
    }

    template <std::size_t Count>
    bool exact_addresses(const Lua& lua, std::array<Address, Count>& addresses)
    {
        for (auto& address : addresses)
        {
            if (!lua.is_integer(1)) return false;
            const auto value = lua.get_integer();
            if (value <= 0 || std::ranges::find(addresses, static_cast<Address>(value)) != addresses.end())
                return false;
            address = static_cast<Address>(value);
        }
        return true;
    }

    template <std::size_t Count>
    bool resolve_saves(const std::array<Address, Count>& addresses, std::array<Unreal::UObject*, Count>& saves)
    {
        auto* type = find<Unreal::UClass>(save_path);
        auto* instance = find<Unreal::UClass>(instance_path);
        auto* pawn = find<Unreal::UClass>(pawn_path);
        auto* canonical = field<Unreal::FObjectProperty>(instance, STR("SaveSlot_Ref"));
        auto* assigned = field<Unreal::FObjectProperty>(pawn, STR("Save"));
        if (!type || !canonical || !assigned || canonical->GetPropertyClass().Get() != type ||
            assigned->GetPropertyClass().Get() != type) return false;

        bool attached = false;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (!live(object)) return RC::LoopAction::Continue;
            auto* candidate_type = object->GetClassPrivate();
            auto* link = candidate_type == instance ? canonical : candidate_type == pawn ? assigned : nullptr;
            if (link)
            {
                const auto ref = reinterpret_cast<Address>(link->GetObjectPropertyValue(link->ContainerPtrToValuePtr<void>(object)));
                if (std::ranges::find(addresses, ref) != addresses.end())
                {
                    attached = true;
                    return RC::LoopAction::Break;
                }
            }
            if (candidate_type == type)
            {
                const auto match = std::ranges::find(addresses, reinterpret_cast<Address>(object));
                if (match != addresses.end()) saves[match - addresses.begin()] = object;
            }
            return RC::LoopAction::Continue;
        });
        return !attached && std::ranges::all_of(saves, [](Unreal::UObject* save) {
            auto* outer = save ? save->GetOuterPrivate() : nullptr;
            return outer && outer->GetPathName() == STR("/Engine/Transient");
        });
    }

    struct Dispose
    {
        Unreal::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, Dispose>;

    Value new_value(Unreal::FProperty* property, const void* original = nullptr)
    {
        Value value(property->AllocateAndInitializeValue(), {property});
        if (value && original) property->CopyCompleteValue(value.get(), original);
        return value;
    }

    struct Inventory
    {
        Unreal::UClass* base = find<Unreal::UClass>(item_base_path);
        Unreal::UScriptStruct* type = find<Unreal::UScriptStruct>(row_path);
        Unreal::FClassProperty* item_class = field<Unreal::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        Unreal::FStructProperty* guid = field<Unreal::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        Unreal::FStructProperty* payload = field<Unreal::FStructProperty>(type, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        std::array<Unreal::FIntProperty*, 4> words{};
        Unreal::FArrayProperty* backpack{};
        Unreal::FArrayProperty* equipment{};
        Unreal::FStructProperty* armor{};
        Unreal::FStructProperty* helmet{};
        Unreal::FStructProperty* row{};

        bool same_type(Unreal::FProperty* property) const
        {
            auto* structure = Unreal::CastField<Unreal::FStructProperty>(property);
            return structure && structure->GetArrayDim() == 1 && structure->GetStruct().Get() == type;
        }

        bool bind(Unreal::UObject* source)
        {
            auto* guid_type = find<Unreal::UScriptStruct>(guid_path);
            auto* payload_type = find<Unreal::UScriptStruct>(payload_path);
            backpack = field<Unreal::FArrayProperty>(source, STR("PlayerBackpack"));
            equipment = field<Unreal::FArrayProperty>(source, STR("PlayerEquipment"));
            armor = field<Unreal::FStructProperty>(source, STR("PlayerArmor"));
            helmet = field<Unreal::FStructProperty>(source, STR("PlayerHelmet"));
            row = backpack ? Unreal::CastField<Unreal::FStructProperty>(backpack->GetInner()) : nullptr;
            if (!base || !type || !item_class || item_class->GetMetaClass().Get() != base ||
                !guid_type || !guid || guid->GetStruct().Get() != guid_type ||
                !payload_type || !payload || payload->GetStruct().Get() != payload_type ||
                !equipment || !same_type(row) || !same_type(equipment->GetInner()) ||
                !same_type(armor) || !same_type(helmet)) return false;
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                auto* part = field<Unreal::FIntProperty>(guid_type, guid_names[index]);
                if (!part || part->GetOffset_Internal() != static_cast<int>(index * sizeof(std::uint32_t))) return false;
                words[index] = part;
            }
            return true;
        }

        Guid id(const void* item) const
        {
            Guid id{};
            const auto* data = guid->ContainerPtrToValuePtr<void>(item);
            for (std::size_t index = 0; index < id.size(); ++index)
                id[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(data));
            return id;
        }

        Unreal::UObject* klass(const void* item) const
        {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(item));
        }

        bool blank(const void* item) const { return !klass(item) && id(item) == Guid{}; }

        bool identical(const void* first, const void* second) const
        {
            return row->Identical(first, second) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        }

        bool matches_array(Unreal::FArrayProperty* property, const void* first, const void* second, int maximum) const
        {
            Unreal::FScriptArrayHelper left(property, first);
            Unreal::FScriptArrayHelper right(property, second);
            if (left.Num() < 0 || left.Num() > maximum || left.Num() != right.Num()) return false;
            if (left.Num() && left.GetRawPtr(0) == right.GetRawPtr(0)) return false;
            for (int index = 0; index < left.Num(); ++index)
                if (!identical(left.GetRawPtr(index), right.GetRawPtr(index))) return false;
            return true;
        }
    };

    enum class Disposition : std::size_t { Keep, Drop, Discard };

    struct Choice
    {
        Disposition action;
        bool seen{};
    };

    Guid parse_guid(std::string_view text)
    {
        if (text.size() != 32 || !std::ranges::all_of(text, [](char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F');
            })) return {};
        Guid result{};
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            const auto* start = text.data() + index * 8;
            const auto [end, error] = std::from_chars(start, start + 8, result[index], 16);
            if (error != std::errc{} || end != start + 8) return {};
        }
        return result;
    }

    struct Partition
    {
        const Inventory& inventory;
        std::map<Guid, Choice> choices;
        std::array<int, 3> counts{};
        std::vector<const void*> bag_rows;

        bool parse(std::string_view text, Disposition action)
        {
            if (text.size() > max_items * 33 || (!text.empty() && (text.size() + 1) % 33 != 0)) return false;
            while (!text.empty())
            {
                const auto id = parse_guid(text.substr(0, 32));
                if (id == Guid{} || choices.size() == max_items || !choices.emplace(id, Choice{action}).second) return false;
                if (text.size() == 32) break;
                if (text[32] != ',') return false;
                text.remove_prefix(33);
            }
            return true;
        }

        bool read_row(const void* row, bool& kept)
        {
            kept = true;
            if (inventory.blank(row)) return true;
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.klass(row));
            const auto choice = choices.find(inventory.id(row));
            if (!live(type) || !type->IsChildOf(inventory.base) || choice == choices.end() || choice->second.seen)
                return false;
            const auto action = choice->second.action;
            choice->second.seen = true;
            ++counts[static_cast<std::size_t>(action)];
            kept = action == Disposition::Keep;
            if (action == Disposition::Drop) bag_rows.push_back(row);
            return true;
        }

        bool complete() const
        {
            return std::ranges::all_of(choices, [](const auto& entry) { return entry.second.seen; });
        }
    };

    bool verify_rows(const Inventory& inventory, Unreal::FScriptArrayHelper& array, const std::vector<const void*>& expected)
    {
        if (array.Num() != static_cast<int>(expected.size())) return false;
        for (int index = 0; index < array.Num(); ++index)
            if (array.GetRawPtr(index) == expected[index] || !inventory.identical(array.GetRawPtr(index), expected[index])) return false;
        return true;
    }

    struct PreparedStore
    {
        Unreal::FProperty* property;
        const void* frozen;
        void* destination;
        Value original;
        Value projected;
    };

    PreparedStore store(Unreal::FProperty* property, const Unreal::UObject* source, Unreal::UObject* candidate)
    {
        return {property, property->ContainerPtrToValuePtr<void>(source), property->ContainerPtrToValuePtr<void>(candidate)};
    }

    bool stage_source(PreparedStore& store)
    {
        store.original = new_value(store.property, store.frozen);
        if (!store.original) return false;
        store.projected = new_value(store.property, store.frozen);
        return bool(store.projected);
    }

    bool project_array(PreparedStore& store, const Inventory& inventory, Partition& partition, const void* blank, bool compact)
    {
        auto* property = Unreal::CastField<Unreal::FArrayProperty>(store.property);
        if (!inventory.matches_array(property, store.frozen, store.destination, max_array_rows) || !stage_source(store) ||
            !inventory.matches_array(property, store.frozen, store.original.get(), max_array_rows) ||
            !inventory.matches_array(property, store.frozen, store.projected.get(), max_array_rows)) return false;
        Unreal::FScriptArrayHelper frozen(property, store.frozen);
        Unreal::FScriptArrayHelper projected(property, store.projected.get());
        std::vector<int> erase;
        std::vector<const void*> expected;
        expected.reserve(frozen.Num());
        for (int index = 0; index < frozen.Num(); ++index)
        {
            const void* row = frozen.GetRawPtr(index);
            bool kept{};
            if (!partition.read_row(row, kept)) return false;
            if (kept) expected.push_back(row);
            else if (compact) erase.push_back(index);
            else
            {
                inventory.row->CopyCompleteValue(projected.GetRawPtr(index), blank);
                expected.push_back(blank);
            }
        }
        for (auto index = erase.rbegin(); index != erase.rend(); ++index) projected.RemoveValues(*index, 1);
        return verify_rows(inventory, projected, expected);
    }

    bool project_scalar(PreparedStore& store, const Inventory& inventory, Partition& partition, const void* blank)
    {
        bool kept{};
        if (!inventory.identical(store.frozen, store.destination) || !partition.read_row(store.frozen, kept) ||
            !stage_source(store) || !inventory.identical(store.frozen, store.original.get()) ||
            !inventory.identical(store.frozen, store.projected.get())) return false;
        if (!kept) store.property->CopyCompleteValue(store.projected.get(), blank);
        return inventory.identical(store.projected.get(), kept ? store.frozen : blank);
    }

    bool bag_gear_empty(const Inventory& inventory, Unreal::UObject* bag)
    {
        Unreal::FScriptArrayHelper loadout(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(bag));
        if (loadout.Num() < 0 || loadout.Num() > max_array_rows ||
            !inventory.blank(inventory.armor->ContainerPtrToValuePtr<void>(bag)) ||
            !inventory.blank(inventory.helmet->ContainerPtrToValuePtr<void>(bag))) return false;
        for (int index = 0; index < loadout.Num(); ++index)
            if (!inventory.blank(loadout.GetRawPtr(index))) return false;
        return true;
    }

    bool blank_bag(const Inventory& inventory, Unreal::UObject* bag)
    {
        Unreal::FScriptArrayHelper contents(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(bag));
        return contents.Num() == 0 && bag_gear_empty(inventory, bag);
    }

    int prepare(const Lua& lua)
    {
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 6)
            return result(lua, false, "native_inventory_wipe_scope_unavailable");
        std::array<Address, 3> addresses{};
        if (!exact_addresses(lua, addresses)) return result(lua, false, "native_inventory_wipe_exact_saves_required");
        std::array<Unreal::UObject*, 3> saves{};
        if (!resolve_saves(addresses, saves)) return result(lua, false, "native_inventory_wipe_exact_isolated_saves_required");
        const auto [source, candidate, bag] = saves;
        Inventory inventory;
        if (!inventory.bind(source)) return result(lua, false, "native_inventory_wipe_stock_schema_unavailable");
        Partition partition{inventory};
        for (const auto action : {Disposition::Keep, Disposition::Drop, Disposition::Discard})
        {
            if (!lua.is_string(1) || !partition.parse(lua.get_string(), action))
                return result(lua, false, "native_inventory_wipe_invalid_partition");
        }
        const auto blank = new_value(inventory.row);
        if (!blank || !inventory.blank(blank.get()) || !blank_bag(inventory, bag))
            return result(lua, false, "native_inventory_wipe_blank_stock_bag_required");

        auto backpack = store(inventory.backpack, source, candidate);
        auto equipment = store(inventory.equipment, source, candidate);
        auto armor = store(inventory.armor, source, candidate);
        auto helmet = store(inventory.helmet, source, candidate);
        if (!project_array(backpack, inventory, partition, blank.get(), true) ||
            !project_array(equipment, inventory, partition, blank.get(), false) ||
            !project_scalar(armor, inventory, partition, blank.get()) ||
            !project_scalar(helmet, inventory, partition, blank.get()) || !partition.complete())
            return result(lua, false, "native_inventory_wipe_partition_or_source_copy_unverified");

        auto staged_bag = new_value(inventory.backpack);
        if (!staged_bag) return result(lua, false, "native_inventory_wipe_stock_bag_allocation_failed");
        Unreal::FScriptArrayHelper bag_rows(inventory.backpack, staged_bag.get());
        for (const auto* row : partition.bag_rows)
            inventory.row->CopyCompleteValue(bag_rows.GetRawPtr(bag_rows.AddValue()), row);
        if (!verify_rows(inventory, bag_rows, partition.bag_rows))
            return result(lua, false, "native_inventory_wipe_stock_bag_payload_unverified");

        // Only the isolated candidate and scratch bag are written. Any failure
        // after this point requires discarding both generations without saving.
        for (auto* entry : {&backpack, &equipment, &armor, &helmet})
            entry->property->CopyCompleteValue(entry->destination, entry->projected.get());
        auto* bag_destination = inventory.backpack->ContainerPtrToValuePtr<void>(bag);
        inventory.backpack->CopyCompleteValue(bag_destination, staged_bag.get());

        const auto arrays_verified = [&] {
            for (auto* entry : {&backpack, &equipment})
            {
                auto* array = Unreal::CastField<Unreal::FArrayProperty>(entry->property);
                if (!inventory.matches_array(array, entry->original.get(), entry->frozen, max_array_rows) ||
                    !inventory.matches_array(array, entry->projected.get(), entry->destination, max_array_rows)) return false;
            }
            return inventory.matches_array(inventory.backpack, staged_bag.get(), bag_destination, max_items);
        };
        const auto scalars_verified = [&] {
            for (auto* entry : {&armor, &helmet})
                if (!inventory.identical(entry->original.get(), entry->frozen) ||
                    !inventory.identical(entry->projected.get(), entry->destination)) return false;
            return true;
        };
        if (!arrays_verified() || !scalars_verified())
            return result(lua, false, "native_inventory_wipe_discard_prepared_generations");

        result(lua, true, "prepared");
        for (auto count : partition.counts) lua.set_integer(count);
        return 5;
    }

    Unreal::UObject* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool authoritative_actor(Unreal::UObject* object, Unreal::UClass* exact_class, Unreal::UWorld* world)
    {
        if (!live(object) || object->GetClassPrivate() != exact_class) return false;
        auto* role = field<Unreal::FByteProperty>(object, STR("Role"));
        auto* tearing_down = field<Unreal::FBoolProperty>(object, STR("bActorIsBeingDestroyed"));
        return role && role->GetPropertyValueInContainer(object) == 3 &&
            tearing_down && !tearing_down->GetPropertyValueInContainer(object) &&
            static_cast<Unreal::AActor*>(object)->GetWorld() == world;
    }

    bool enrolled_connection(Unreal::UObject* driver, Unreal::UObject* player, Unreal::UObject* controller)
    {
        constexpr int max_remote_players = 4;
        auto* type = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        if (!type || !player->IsA(type) || object_field(player, STR("Driver")) != driver ||
            object_field(player, STR("PlayerController")) != controller || object_field(player, STR("OwningActor")) != controller)
            return false;

        auto* property = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        auto* entry = property ? Unreal::CastField<Unreal::FObjectProperty>(property->GetInner()) : nullptr;
        if (!entry || entry->GetArrayDim() != 1) return false;
        Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(driver));
        if (rows.Num() < 1 || rows.Num() > max_remote_players) return false;
        int matches = 0;
        for (int index = 0; index < rows.Num(); ++index)
            matches += entry->GetObjectPropertyValue(rows.GetRawPtr(index)) == player;
        return matches == 1;
    }

    Unreal::UObject* qualified_live_save(Address pawn_address, Address save_address)
    {
        auto* pawn_class = find<Unreal::UClass>(pawn_path);
        auto* save_class = find<Unreal::UClass>(save_path);
        auto* instance_class = find<Unreal::UClass>(instance_path);
        auto* controller_class = find<Unreal::UClass>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
        auto* local_class = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        if (!pawn_class || !save_class || !instance_class || !controller_class || !local_class) return nullptr;

        Unreal::UObject* pawn = nullptr;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (reinterpret_cast<Address>(object) != pawn_address) return RC::LoopAction::Continue;
            if (live(object) && object->GetClassPrivate() == pawn_class) pawn = object;
            return RC::LoopAction::Break;
        });
        auto* world = pawn ? static_cast<Unreal::AActor*>(pawn)->GetWorld() : nullptr;
        if (!live(world) || !authoritative_actor(pawn, pawn_class, world)) return nullptr;
        auto* controller = object_field(pawn, STR("Controller"));
        if (!authoritative_actor(controller, controller_class, world) || object_field(controller, STR("Pawn")) != pawn)
            return nullptr;

        auto* driver = object_field(world, STR("NetDriver"));
        auto* server = field<Unreal::FObjectProperty>(driver, STR("ServerConnection"));
        auto* instance = object_field(world, STR("OwningGameInstance"));
        if (!live(driver) || object_field(driver, STR("World")) != world || !server ||
            server->GetObjectPropertyValue(server->ContainerPtrToValuePtr<void>(driver)) ||
            !live(instance) || instance->GetClassPrivate() != instance_class) return nullptr;

        auto* target = object_field(pawn, STR("Save"));
        auto* canonical = object_field(instance, STR("SaveSlot_Ref"));
        auto* player = object_field(controller, STR("Player"));
        if (!live(target) || target->GetClassPrivate() != save_class || reinterpret_cast<Address>(target) != save_address ||
            !live(canonical) || canonical->GetClassPrivate() != save_class || !live(player)) return nullptr;

        auto* local_players = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* local_entry = local_players ? Unreal::CastField<Unreal::FObjectProperty>(local_players->GetInner()) : nullptr;
        if (!local_entry || local_entry->GetArrayDim() != 1) return nullptr;
        Unreal::FScriptArrayHelper players(local_players, local_players->ContainerPtrToValuePtr<void>(instance));
        if (players.Num() != 1) return nullptr;
        auto* local = local_entry->GetObjectPropertyValue(players.GetRawPtr(0));
        if (!live(local) || !local->IsA(local_class)) return nullptr;
        auto* host_controller = object_field(local, STR("PlayerController"));
        auto* host = object_field(host_controller, STR("Pawn"));
        if (!authoritative_actor(host_controller, controller_class, world) || object_field(host_controller, STR("Player")) != local ||
            !authoritative_actor(host, pawn_class, world) || object_field(host, STR("Controller")) != host_controller ||
            object_field(host, STR("Save")) != canonical) return nullptr;

        if (pawn == host)
        {
            if (player != local || target != canonical) return nullptr;
        }
        else if (target == canonical || !enrolled_connection(driver, player, controller))
        {
            return nullptr;
        }

        bool shared = false;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (!live(object)) return RC::LoopAction::Continue;
            auto* kind = object->GetClassPrivate();
            if ((kind == pawn_class && object != pawn && object_field(object, STR("Save")) == target) ||
                (kind == instance_class && (target != canonical || object != instance) &&
                 object_field(object, STR("SaveSlot_Ref")) == target))
            {
                shared = true;
                return RC::LoopAction::Break;
            }
            return RC::LoopAction::Continue;
        });
        return shared ? nullptr : target;
    }

    bool matches_store(const Inventory& inventory, Unreal::FProperty* property, const void* left, const void* right)
    {
        if (left == right) return false;
        auto* array = Unreal::CastField<Unreal::FArrayProperty>(property);
        return array ? inventory.matches_array(array, left, right, max_array_rows) : inventory.identical(left, right);
    }

    bool independent_store(Unreal::FProperty* property, const void* left, const void* right)
    {
        if (left == right) return false;
        auto* array = Unreal::CastField<Unreal::FArrayProperty>(property);
        if (!array) return true;
        Unreal::FScriptArrayHelper first(array, left);
        Unreal::FScriptArrayHelper second(array, right);
        return first.Num() >= 0 && first.Num() <= max_array_rows && second.Num() >= 0 && second.Num() <= max_array_rows &&
            (!first.Num() || !second.Num() || first.GetRawPtr(0) != second.GetRawPtr(0));
    }

    int apply_prepared(const Lua& lua)
    {
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 4)
            return result(lua, false, "native_inventory_wipe_apply_scope_unavailable");
        std::array<Address, 4> addresses{};
        if (!exact_addresses(lua, addresses)) return result(lua, false, "native_inventory_wipe_apply_exact_addresses_required");
        const std::array frames{addresses[0], addresses[1]};
        std::array<Unreal::UObject*, 2> saves{};
        if (!resolve_saves(frames, saves)) return result(lua, false, "native_inventory_wipe_exact_isolated_saves_required");
        const auto [source, prepared] = saves;
        auto* target = qualified_live_save(addresses[3], addresses[2]);
        if (!target) return result(lua, false, "native_inventory_wipe_authoritative_owner_unavailable");
        Inventory inventory;
        if (!inventory.bind(source)) return result(lua, false, "native_inventory_wipe_stock_schema_unavailable");
        std::array stores{store(inventory.backpack, source, target), store(inventory.equipment, source, target),
                          store(inventory.armor, source, target), store(inventory.helmet, source, target)};
        bool unchanged = true;
        bool already_applied = true;
        for (const auto& entry : stores)
        {
            auto* property = entry.property;
            const auto* projected = property->ContainerPtrToValuePtr<void>(prepared);
            if (!independent_store(property, entry.frozen, projected) || !independent_store(property, entry.frozen, entry.destination) ||
                !independent_store(property, projected, entry.destination))
                return result(lua, false, "native_inventory_wipe_apply_inventory_alias_or_bounds");
            unchanged &= matches_store(inventory, property, entry.frozen, entry.destination);
            already_applied &= matches_store(inventory, property, projected, entry.destination);
        }
        if (already_applied) return result(lua, true, "already_applied");
        if (!unchanged) return result(lua, false, "native_inventory_wipe_live_inventory_changed");

        // Capture both shadows before any live write. Reflected copies do not
        // dispatch Blueprint or touch state outside the four inventory stores.
        for (auto& entry : stores)
        {
            const auto* projected = entry.property->ContainerPtrToValuePtr<void>(prepared);
            entry.original = new_value(entry.property, entry.destination);
            entry.projected = new_value(entry.property, projected);
            if (!entry.original || !entry.projected ||
                !matches_store(inventory, entry.property, entry.original.get(), entry.destination) ||
                !matches_store(inventory, entry.property, entry.projected.get(), projected))
                return result(lua, false, "native_inventory_wipe_apply_shadow_unverified");
        }
        for (const auto& entry : stores)
            entry.property->CopyCompleteValue(entry.destination, entry.projected.get());

        const auto verify_frame = [&](bool projected) {
            return std::ranges::all_of(stores, [&](const auto& entry) {
                auto* property = entry.property;
                return matches_store(inventory, property, entry.original.get(), entry.frozen) &&
                    matches_store(inventory, property, entry.projected.get(), property->ContainerPtrToValuePtr<void>(prepared)) &&
                    matches_store(inventory, property, projected ? entry.projected.get() : entry.original.get(), entry.destination);
            });
        };
        if (qualified_live_save(addresses[3], addresses[2]) == target)
        {
            if (verify_frame(true)) return result(lua, true, "applied");
            for (const auto& entry : stores)
                entry.property->CopyCompleteValue(entry.destination, entry.original.get());
            if (verify_frame(false)) return result(lua, false, "native_inventory_wipe_apply_rolled_back");
        }
        return result(lua, false, "mutation_unverified_native_inventory_wipe_apply_rollback");
    }

    bool read_recovery_guid(const Inventory& inventory, const void* row, Guid& guid)
    {
        guid = inventory.id(row);
        auto* object = inventory.klass(row);
        if (!object) return guid == Guid{};
        auto* type = Unreal::Cast<Unreal::UClass>(object);
        return live(type) && type->IsChildOf(inventory.base) && guid != Guid{};
    }

    std::string_view recovery_target_guids(const Inventory& inventory, Unreal::UObject* target, std::set<Guid>& seen)
    {
        const auto check_row = [&](const void* row) -> std::string_view {
            Guid guid{};
            if (!read_recovery_guid(inventory, row, guid)) return "native_inventory_wipe_recovery_live_inventory_invalid";
            if (guid != Guid{} && !seen.insert(guid).second) return "native_inventory_wipe_recovery_guid_collision";
            return {};
        };
        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(target));
            if (rows.Num() < 0 || rows.Num() > max_array_rows) return "native_inventory_wipe_recovery_inventory_bounds";
            for (int index = 0; index < rows.Num(); ++index)
                if (const auto failure = check_row(rows.GetRawPtr(index)); !failure.empty()) return failure;
        }
        const auto armor = check_row(inventory.armor->ContainerPtrToValuePtr<void>(target));
        return armor.empty() ? check_row(inventory.helmet->ContainerPtrToValuePtr<void>(target)) : armor;
    }

    silverfish::inventory_wipe::BagRecovery commit_stock_bag(Unreal::UObject* pool, Unreal::UObject* target,
        int expected_count, const std::function<bool()>& owner_current, bool allow_present)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(pool) || !live(target) || pool == target || !owner_current())
            return {"native_inventory_wipe_authoritative_owner_unavailable"};
        if (pool->GetClassPrivate() != target->GetClassPrivate() ||
            pool->GetClassPrivate() != find<Unreal::UClass>(save_path))
            return {"native_inventory_wipe_stock_schema_unavailable"};
        Inventory inventory;
        if (!inventory.bind(pool)) return {"native_inventory_wipe_stock_schema_unavailable"};
        if (!bag_gear_empty(inventory, pool)) return {"native_inventory_wipe_recovery_bag_invalid"};

        auto* backpack = inventory.backpack;
        auto* pool_data = backpack->ContainerPtrToValuePtr<void>(pool);
        auto* target_data = backpack->ContainerPtrToValuePtr<void>(target);
        Unreal::FScriptArrayHelper bag_rows(backpack, pool_data);
        Unreal::FScriptArrayHelper target_rows(backpack, target_data);
        const auto count = bag_rows.Num();
        const auto carried = target_rows.Num();
        if (count < 1 || count > max_items || (expected_count >= 0 && count != expected_count)) return {"native_inventory_wipe_recovery_bag_invalid"};
        if (carried < 0 || carried > max_array_rows)
            return {"native_inventory_wipe_recovery_backpack_capacity"};
        auto* loadout = inventory.equipment->ContainerPtrToValuePtr<void>(target);
        if (!independent_store(backpack, pool_data, target_data) || !independent_store(backpack, target_data, loadout))
            return {"native_inventory_wipe_recovery_inventory_alias_or_bounds"};

        std::set<Guid> seen;
        const auto duplicate = [&](const void* bag_row) {
            const auto guid = inventory.id(bag_row);
            for (int index = 0; index < carried; ++index)
            {
                const auto* current = target_rows.GetRawPtr(index);
                if (inventory.id(current) == guid && inventory.identical(current, bag_row)) return true;
            }
            return false;
        };
        if (allow_present)
        {
            bool present = true;
            for (int index = 0; index < count; ++index)
            {
                const auto* bag_row = bag_rows.GetRawPtr(index);
                Guid guid;
                if (!read_recovery_guid(inventory, bag_row, guid) || guid == Guid{} || !seen.insert(guid).second)
                    return {"native_inventory_wipe_recovery_bag_invalid"};
                present &= duplicate(bag_row);
            }
            if (present)
            {
                seen.clear();
                if (const auto failure = recovery_target_guids(inventory, target, seen); !failure.empty())
                    return {failure};
                return {"present", count, true};
            }
            seen.clear();
        }
        if (count > max_array_rows - carried) return {"native_inventory_wipe_recovery_backpack_capacity"};
        std::vector<const void*> expected;
        expected.reserve(static_cast<std::size_t>(carried + count));
        for (int index = 0; index < carried; ++index) expected.push_back(target_rows.GetRawPtr(index));
        for (int index = 0; index < count; ++index)
        {
            const auto* row = bag_rows.GetRawPtr(index);
            Guid guid{};
            if (!read_recovery_guid(inventory, row, guid) || guid == Guid{} || !seen.insert(guid).second)
                return {"native_inventory_wipe_recovery_bag_invalid"};
            expected.push_back(row);
        }
        if (const auto failure = recovery_target_guids(inventory, target, seen); !failure.empty())
            return {failure};

        auto original = new_value(backpack, target_data);
        auto projected = new_value(backpack, target_data);
        auto bag_shadow = new_value(backpack, pool_data);
        if (!original || !projected || !bag_shadow ||
            !matches_store(inventory, backpack, original.get(), target_data) ||
            !matches_store(inventory, backpack, projected.get(), target_data) ||
            !matches_store(inventory, backpack, bag_shadow.get(), pool_data))
            return {"native_inventory_wipe_recovery_shadow_unverified"};
        std::array gear{store(inventory.equipment, target, target), store(inventory.armor, target, target),
                        store(inventory.helmet, target, target)};
        for (auto& slot : gear)
        {
            slot.original = new_value(slot.property, slot.frozen);
            if (!slot.original || !matches_store(inventory, slot.property, slot.original.get(), slot.frozen))
                return {"native_inventory_wipe_recovery_shadow_unverified"};
        }

        Unreal::FScriptArrayHelper staged(backpack, projected.get());
        for (int index = 0; index < count; ++index)
            inventory.row->CopyCompleteValue(staged.GetRawPtr(staged.AddValue()), bag_rows.GetRawPtr(index));
        if (!verify_rows(inventory, staged, expected))
            return {"native_inventory_wipe_recovery_payload_unverified"};

        // Only the current owner's backpack is written, in a single game-thread
        // copy. The durable bag generation and the surrounding gear stay read-only.
        if (!owner_current() || !matches_store(inventory, backpack, original.get(), target_data))
            return {"native_inventory_wipe_authoritative_owner_unavailable"};
        backpack->CopyCompleteValue(target_data, projected.get());
        const auto verify_recovery = [&](const Value& expected_backpack) {
            return matches_store(inventory, backpack, expected_backpack.get(), target_data) &&
                matches_store(inventory, backpack, bag_shadow.get(), pool_data) &&
                std::ranges::all_of(gear, [&](const auto& slot) {
                    return matches_store(inventory, slot.property, slot.original.get(), slot.frozen);
                });
        };
        if (owner_current())
        {
            if (verify_recovery(projected))
            {
                return {"recovered", count, true};
            }
            backpack->CopyCompleteValue(target_data, original.get());
            if (verify_recovery(original)) return {"native_inventory_wipe_recovery_rolled_back"};
        }
        return {"mutation_unverified_native_inventory_wipe_recovery_rollback"};
    }

    int recover_bag(const Lua& lua)
    {
        if (!enabled() || !Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3)
            return result(lua, false, "native_inventory_wipe_recovery_scope_unavailable");
        std::array<Address, 3> addresses{};
        if (!exact_addresses(lua, addresses)) return result(lua, false, "native_inventory_wipe_recovery_exact_addresses_required");
        const std::array pool_address{addresses[0]};
        std::array<Unreal::UObject*, 1> pools{};
        if (!resolve_saves(pool_address, pools)) return result(lua, false, "native_inventory_wipe_exact_isolated_bag_required");
        auto* pool = pools.front();
        auto* target = qualified_live_save(addresses[2], addresses[1]);
        if (!target) return result(lua, false, "native_inventory_wipe_authoritative_owner_unavailable");
        const auto recovered = commit_stock_bag(pool, target, -1, [&] {
            return qualified_live_save(addresses[2], addresses[1]) == target;
        }, false);
        result(lua, recovered.accepted, recovered.status);
        if (!recovered.accepted) return 2;
        lua.set_integer(recovered.count);
        return 3;
    }

    int verify_prepared(const Lua& lua)
    {
        std::array<Address, 2> addresses{};
        std::array<Unreal::UObject*, 2> saves{};
        bool confirmed = false;
        if (enabled() && Unreal::IsInGameThreadRaw() && lua.get_stack_size() == 2 &&
            exact_addresses(lua, addresses) && resolve_saves(addresses, saves))
        {
            const auto [left, right] = saves;
            Inventory inventory;
            if (inventory.bind(left))
            {
                const auto matches_array = [&](Unreal::FArrayProperty* property, int maximum) {
                    return inventory.matches_array(property, property->ContainerPtrToValuePtr<void>(left),
                        property->ContainerPtrToValuePtr<void>(right), maximum);
                };
                const auto matches_scalar = [&](Unreal::FStructProperty* property) {
                    return inventory.identical(property->ContainerPtrToValuePtr<void>(left),
                        property->ContainerPtrToValuePtr<void>(right));
                };
                confirmed = matches_array(inventory.backpack, max_items) && matches_array(inventory.equipment, max_array_rows) &&
                    matches_scalar(inventory.armor) && matches_scalar(inventory.helmet);
            }
        }
        lua.set_bool(confirmed);
        return 1;
    }
}

#include "resident_wipe_inventory.inc"

namespace
{
    namespace wipe = silverfish::inventory_wipe;
    namespace party = silverfish::native_resident_party_view;
    namespace engine = silverfish::weather_reflection;
    using Object = Unreal::UObject;

    constexpr auto chooser_controller = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto chooser_asset =
        STR("/Game/Classes/GUI/GameOver_RespawnPenalties_Widget.GameOver_RespawnPenalties_Widget");
    constexpr auto chooser_panel = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C");
    constexpr auto chooser_manager = STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C");
    constexpr auto chooser_card = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
    constexpr auto chooser_pawn_type = STR("/Script/Engine.Pawn");
    constexpr auto chooser_controller_type = STR("/Script/Engine.PlayerController");
    constexpr auto chooser_widget_type = STR("/Script/UMG.UserWidget");
    constexpr auto chooser_widget_base = STR("/Script/UMG.Widget");
    constexpr std::string_view chooser_black_stone =
        "/Game/Classes/Items/Artifacts/Art_BlackStone.Art_BlackStone_C";
    constexpr std::uint64_t chooser_serial_limit = (std::uint64_t{1} << 53) - 1;

    enum class WipeStore { backpack, equipment, armor, helmet };
    struct Preview
    {
        std::string guid, class_path;
        WipeStore source;
        int index, quantity;
        bool stackable;
        wipe::KeepPolicy policy;
    };

    struct Chooser
    {
        Unreal::FWeakObjectPtr world, driver, connection, pawn, controller, save, screen;
        std::string scope, visit, map, id, owner;
        party::Seat seat;
        int limit{}, locked{};
        Inventory inventory;
        std::map<Guid, Preview> items;
        std::vector<Guid> order;
        std::optional<std::vector<std::string>> confirmed;
        std::optional<wipe::ChooserSubmission> submission;
        std::optional<std::pair<std::uint64_t, bool>> last_result;
        bool mounted{}, closing{};
    };

    std::optional<Chooser> chooser;
    std::uint64_t chooser_sequence{};
    bool ensure_screen_hooks();

    std::optional<WipeStore> wipe_store(std::string_view field)
    {
        if (field == "backpack") return WipeStore::backpack;
        if (field == "equipment") return WipeStore::equipment;
        if (field == "armor") return WipeStore::armor;
        if (field == "helmet") return WipeStore::helmet;
        return {};
    }

    bool lower_hex(char value)
    {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    }

    bool chooser_owner(std::string_view owner, const party::Target& target)
    {
        if (target.seat == party::Seat::host) return owner == "host";
        if (target.seat != party::Seat::guest || owner.size() != 36 || target.scope.size() != 32) return false;
        std::size_t offset{};
        for (std::size_t i = 0; i < owner.size(); ++i)
        {
            if (i == 8 || i == 13 || i == 18 || i == 23)
            {
                if (owner[i] != '-') return false;
            }
            else if (!lower_hex(owner[i]) || owner[i] != target.scope[offset++]) return false;
        }
        return true;
    }

    bool same_chooser(const Chooser& bound, const party::Target& target)
    {
        return bound.world.Get() == target.world && bound.driver.Get() == target.driver &&
            bound.connection.Get() == target.server_connection && bound.pawn.Get() == target.pawn &&
            bound.controller.Get() == target.controller && bound.save.Get() == target.save &&
            bound.scope == target.scope && bound.visit == target.visit && bound.map == target.map && bound.seat == target.seat;
    }

    bool chooser_target(const party::Target& target)
    {
        return (target.seat == party::Seat::host || target.seat == party::Seat::guest) && party::downed(target);
    }

    bool read_draft(Chooser& bound, const wipe::ChooserDraft& draft)
    {
        if (draft.items.size() > max_items || draft.limit < 0 || draft.limit > 10) return false;
        if (draft.limit == 0)
        {
            if (draft.confirmed && !draft.confirmed->empty()) return false;
            if (draft.confirmed) bound.confirmed.emplace();
            return true;
        }
        std::set<std::pair<WipeStore, int>> positions;
        for (const auto& item : draft.items)
        {
            const auto id = parse_guid(item.guid);
            const auto store = wipe_store(item.source);
            if (id == Guid{} || !store || !silverfish::content_paths::item_class(item.class_path, 512) ||
                item.index < 0 || item.index >= max_array_rows || item.quantity < 1 || (!item.stackable && item.quantity != 1) ||
                ((*store == WipeStore::armor || *store == WipeStore::helmet) && item.index != 0) ||
                !positions.emplace(*store, item.index).second)
                return false;
            if (item.policy == wipe::KeepPolicy::locked)
            {
                if (*store != WipeStore::backpack || item.class_path != chooser_black_stone || ++bound.locked > 1) return false;
            }
            else if (item.policy == wipe::KeepPolicy::excluded)
            {
                if (*store != WipeStore::backpack || item.class_path == chooser_black_stone) return false;
            }
            else if (item.policy != wipe::KeepPolicy::selectable ||
                (*store == WipeStore::backpack && item.class_path == chooser_black_stone)) return false;

            if (!bound.items.emplace(id, Preview{std::string{item.guid}, std::string{item.class_path}, *store,
                    item.index, item.quantity, item.stackable, item.policy}).second) return false;
            bound.order.push_back(id);
        }
        if (!draft.confirmed) return true;

        if (draft.confirmed->size() > static_cast<std::size_t>(std::max(0, bound.limit - bound.locked))) return false;
        auto& selected = bound.confirmed.emplace();
        for (const auto guid : *draft.confirmed)
        {
            const auto choice = bound.items.find(parse_guid(guid));
            if (choice == bound.items.end() || choice->second.policy != wipe::KeepPolicy::selectable ||
                std::ranges::find(selected, guid) != selected.end()) return false;
            selected.emplace_back(guid);
        }
        std::ranges::sort(selected);
        return true;
    }

    Unreal::UClass* load_chooser_asset(const Unreal::TCHAR* class_path, const Unreal::TCHAR* asset_path)
    {
        if (auto* type = find<Unreal::UClass>(class_path)) return type;
        // UE4SS uses this asset resolver for a cold cooked widget class.
        auto* object = Unreal::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
        auto* registry_type = find<Unreal::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
        auto* registry_default = find<Object>(STR("/Script/AssetRegistry.Default__AssetRegistryImpl"));
        constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        if (!object || !registry_type || object->GetClassPrivate() != registry_type ||
            (!live(object) && !(object == registry_default && !object->IsUnreachable() &&
                object->HasAnyFlags(Unreal::RF_ClassDefaultObject) && !object->HasAnyFlags(destroyed))))
            return nullptr;
        auto* registry = static_cast<Unreal::UAssetRegistry*>(object);
        auto asset = registry->GetAssetByObjectPath(Unreal::FName{class_path, Unreal::FNAME_Add});
        if (asset.PackageName().IsNone() && asset_path)
            asset = registry->GetAssetByObjectPath(Unreal::FName{asset_path, Unreal::FNAME_Add});
        if (asset.PackageName().IsNone()) return nullptr;
        Unreal::UAssetRegistryHelpers::GetAsset(asset);
        return find<Unreal::UClass>(class_path);
    }

    Unreal::UFunction* chooser_script(Object* receiver, const Unreal::TCHAR* name, int count)
    {
        auto* fn = live(receiver) ?
            receiver->GetFunctionByNameInChain(Unreal::FName{name, Unreal::FNAME_Find}) : nullptr;
        return fn && fn->GetOuterPrivate() == receiver->GetClassPrivate() && fn->GetNumParms() == count &&
            !fn->GetReturnProperty() && !fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net | Unreal::FUNC_Static)
            ? fn : nullptr;
    }

    template<typename T>
    T* chooser_single_param(Unreal::UFunction* fn)
    {
        if (!fn) return nullptr;
        for (auto* property : Unreal::TFieldRange<Unreal::FProperty>(fn, Unreal::EFieldIterationFlags::None))
        {
            if (!property->HasAnyPropertyFlags(Unreal::CPF_Parm)) continue;
            auto* typed = Unreal::CastField<T>(property);
            return typed && typed->GetArrayDim() == 1 && typed->GetOffset_Internal() == 0 &&
                typed->GetSize() == fn->GetParmsSize() &&
                !typed->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) ? typed : nullptr;
        }
        return nullptr;
    }

    Unreal::FObjectProperty* widget_entries(Unreal::FArrayProperty* array)
    {
        auto* entry = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        auto* type = find<Unreal::UClass>(STR("/Script/UMG.Widget"));
        auto* klass = entry ? entry->GetPropertyClass().Get() : nullptr;
        return type && klass && klass->IsChildOf(type) && entry->GetArrayDim() == 1 ? entry : nullptr;
    }

    struct MenuTop
    {
        Object* widget{};
        int size{-1};
    };

    MenuTop chooser_top(Object* controller)
    {
        auto* stack = field<Unreal::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = widget_entries(stack);
        if (!entry || entry->GetPropertyClass().Get() != find<Unreal::UClass>(chooser_widget_type)) return {};
        Unreal::FScriptArrayHelper rows(stack, stack->ContainerPtrToValuePtr<void>(controller));
        if (rows.Num() < 0 || rows.Num() > 16) return {};
        return {rows.Num() ? entry->GetObjectPropertyValue(rows.GetRawPtr(rows.Num() - 1)) : nullptr, rows.Num()};
    }

    bool chooser_widget_owner(Object* widget, const Chooser& bound)
    {
        if (!live(widget) || widget->GetWorld() != bound.world.Get()) return false;
        engine::Call controller{widget, STR("/Script/UMG.Widget:GetOwningPlayer"), 1, sizeof(void*)};
        engine::Call pawn{widget, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, sizeof(void*)};
        if (!controller.object(STR("ReturnValue"), 0, chooser_controller_type, true) ||
            !pawn.object(STR("ReturnValue"), 0, chooser_pawn_type, true)) return false;
        controller.invoke(widget);
        pawn.invoke(widget);
        return controller.output(0) == bound.controller.Get() && pawn.output(0) == bound.pawn.Get();
    }

    bool close_stock_menu(Object* controller)
    {
        auto* close = chooser_script(controller, STR("CloseMenu"), 1);
        auto* done = chooser_single_param<Unreal::FBoolProperty>(close);
        if (!done || done->GetSize() != 1 || !done->HasAnyPropertyFlags(Unreal::CPF_OutParm)) return false;
        std::uint8_t output{};
        controller->ProcessEvent(close, &output);
        return done->GetPropertyValueInContainer(&output);
    }

    bool clear_chooser_blockers(const Chooser& bound)
    {
        auto* controller = bound.controller.Get();
        auto top = chooser_top(controller);
        while (top.size > 0)
        {
            auto* widget = top.widget;
            if ((!engine::exact(widget, STR("/Game/Classes/GUI/Menu_Pause_Widget.Menu_Pause_Widget_C")) &&
                 !engine::exact(widget, STR("/Game/Classes/GUI/Menu_QuestLog_Widget.Menu_QuestLog_Widget_C")) &&
                 !engine::exact(widget, STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C"))) ||
                !chooser_widget_owner(widget, bound) ||
                engine::read_bool(widget, STR("/Script/UMG.Widget:IsInViewport")) != true ||
                !close_stock_menu(controller)) return false;
            const auto after = chooser_top(controller);
            if (after.size != top.size - 1) return false;
            top = after;
        }
        return top.size == 0;
    }

    bool set_chooser_enabled(Object* widget, bool enabled)
    {
        engine::Call call{widget, STR("/Script/UMG.Widget:SetIsEnabled"), 1, 1};
        if (!call.set_bool(STR("bInIsEnabled"), 0, enabled)) return false;
        call.invoke(widget);
        return engine::read_bool(widget, STR("/Script/UMG.Widget:GetIsEnabled")) == enabled;
    }

    bool set_chooser_opacity(Object* widget, float value)
    {
        engine::Call call{widget, STR("/Script/UMG.Widget:SetRenderOpacity"), 1, sizeof(float)};
        if (!call.param<Unreal::FFloatProperty>(STR("InOpacity"), 0, sizeof(float))) return false;
        call.copy_at(0, value);
        call.invoke(widget);
        return true;
    }

    bool set_chooser_message(Object* button, const wchar_t* message)
    {
        auto* type = find<Unreal::UClass>(chooser_widget_base);
        if (!type || !live(button) || !button->IsA(type)) return false;
        auto* text = field<Unreal::FTextProperty>(button, STR("Button_Text"));
        const auto size = Unreal::FText::StaticSize();
        if (!text || size <= 0 || size > Unreal::FText::MaxStorageSize || text->GetSize() != size) return false;
        alignas(std::max_align_t) std::array<std::byte, Unreal::FText::MaxStorageSize> input{};
        const Unreal::FText value{message};
        value.CopyBorrowedTo(input.data());
        text->CopyCompleteValue(text->ContainerPtrToValuePtr<void>(button), input.data());
        return true;
    }

    bool close_chooser_screen(Chooser& bound)
    {
        auto* screen = bound.screen.Get();
        if (!screen || !chooser_widget_owner(screen, bound)) return true;
        if (bound.closing) return false;
        bound.closing = true;
        auto* controller = bound.controller.Get();
        if (chooser_top(controller).widget == screen)
        {
            if (!engine::write_flag(screen, STR("Is Unclosable"), false) || !close_stock_menu(controller))
            {
                bound.closing = false;
                return false;
            }
        }
        if (live(screen) && engine::read_bool(screen, STR("/Script/UMG.Widget:IsInViewport")) == true)
            engine::invoke_empty(screen, STR("/Script/UMG.Widget:RemoveFromParent"));
        bound.closing = false;
        return chooser_top(controller).widget != screen &&
            (!live(screen) || engine::read_bool(screen, STR("/Script/UMG.Widget:IsInViewport")) == false);
    }

    const void* stock_preview_source(const Inventory& inventory, Object* save, const Preview& item)
    {
        if (!live(save)) return nullptr;
        if (item.source == WipeStore::armor) return inventory.armor->ContainerPtrToValuePtr<void>(save);
        if (item.source == WipeStore::helmet) return inventory.helmet->ContainerPtrToValuePtr<void>(save);
        auto* property = item.source == WipeStore::backpack ? inventory.backpack : inventory.equipment;
        Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
        return rows.Num() <= max_array_rows && item.index < rows.Num() ? rows.GetRawPtr(item.index) : nullptr;
    }

    bool chooser_factory_row(const Chooser& bound, const Preview& item, void* destination)
    {
        constexpr auto factory = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:MakeDefaultItem");
        constexpr auto library_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C");
        const auto wide = RC::to_wstring(item.class_path);
        auto asset = wide;
        if (asset.ends_with(STR("_C"))) asset.resize(asset.size() - 2);
        auto* type = load_chooser_asset(wide.c_str(), asset.c_str());
        auto* library = find<Object>(library_path);
        auto* fn = find<Unreal::UFunction>(factory);
        auto* kind = field<Unreal::FClassProperty>(fn, STR("Item_Class"));
        auto* world_context = field<Unreal::FObjectProperty>(fn, STR("__WorldContext"));
        auto* output = field<Unreal::FStructProperty>(fn, STR("Item"));
        auto* pawn = bound.pawn.Get();
        constexpr std::size_t capacity = 256;
        if (!type || !type->IsChildOf(bound.inventory.base) || !live(pawn) || !engine::valid(library) ||
            !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !fn || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            fn->GetNumParms() != 3 || fn->GetReturnProperty() || fn->GetParmsSize() > capacity ||
            fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !kind || kind->GetMetaClass().Get() != bound.inventory.base || kind->GetOffset_Internal() != 0 ||
            !kind->HasAnyPropertyFlags(Unreal::CPF_Parm) || kind->HasAnyPropertyFlags(Unreal::CPF_OutParm) ||
            !world_context || !world_context->GetPropertyClass().Get() || !pawn->IsA(world_context->GetPropertyClass().Get()) ||
            world_context->GetOffset_Internal() != sizeof(void*) ||
            !world_context->HasAnyPropertyFlags(Unreal::CPF_Parm) || world_context->HasAnyPropertyFlags(Unreal::CPF_OutParm) ||
            !output || output->GetStruct().Get() != bound.inventory.type || output->GetOffset_Internal() != 2 * sizeof(void*) ||
            !output->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm) ||
            output->GetOffset_Internal() + output->GetSize() > fn->GetParmsSize()) return false;

        alignas(std::max_align_t) std::array<std::byte, capacity> parameters{};
        output->InitializeValue_InContainer(parameters.data());
        const auto release = [output](void* memory) { output->DestroyValue_InContainer(memory); };
        const std::unique_ptr<void, decltype(release)> owned(parameters.data(), release);
        kind->SetObjectPropertyValue(kind->ContainerPtrToValuePtr<void>(parameters.data()), type);
        world_context->SetObjectPropertyValue(world_context->ContainerPtrToValuePtr<void>(parameters.data()), pawn);
        library->ProcessEvent(fn, parameters.data());
        auto* row = output->ContainerPtrToValuePtr<void>(parameters.data());
        if (bound.inventory.klass(row) != type || bound.pawn.Get() != pawn) return false;
        bound.inventory.row->CopyCompleteValue(destination, row);
        return true;
    }

    bool preview_identity(const Inventory& inventory, const void* row, const Preview& item, const Guid& id)
    {
        auto* type = inventory.klass(row);
        return live(type) && inventory.id(row) == id && RC::to_utf8_string(type->GetPathName()) == item.class_path;
    }

    Unreal::FIntProperty* preview_quantity(const Inventory& inventory)
    {
        return field<Unreal::FIntProperty>(inventory.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
    }

    bool place_preview(const Chooser& bound, const Preview& item, const Guid& id, void* destination)
    {
        const auto& inventory = bound.inventory;
        const auto* original = stock_preview_source(inventory, bound.save.Get(), item);
        if (original && preview_identity(inventory, original, item, id))
            inventory.row->CopyCompleteValue(destination, original);
        else if (!chooser_factory_row(bound, item, destination)) return false;

        auto* data = inventory.guid->ContainerPtrToValuePtr<void>(destination);
        for (std::size_t i = 0; i < id.size(); ++i)
            inventory.words[i]->SetPropertyValueInContainer(data, std::bit_cast<std::int32_t>(id[i]));
        if (item.stackable)
        {
            auto* quantity = preview_quantity(inventory);
            if (!quantity) return false;
            quantity->SetPropertyValueInContainer(destination, item.quantity);
            if (quantity->GetPropertyValueInContainer(destination) != item.quantity) return false;
        }
        return preview_identity(inventory, destination, item, id);
    }

    struct StockChooserWidgets
    {
        Object *screen{}, *panel{}, *manager{}, *button{};
        Unreal::FArrayProperty *inventory{}, *kept{}, *slots{}, *cards{};
    };

    std::optional<StockChooserWidgets> chooser_widgets(const Chooser& bound)
    {
        StockChooserWidgets out;
        out.screen = bound.screen.Get();
        if (!engine::exact(out.screen, wipe_screen_path) || !chooser_widget_owner(out.screen, bound)) return {};
        out.panel = object_field(out.screen, STR("InventoryPanel"));
        out.manager = object_field(out.screen, STR("ItemManager"));
        out.button = object_field(out.screen, STR("Button_Continue"));
        out.inventory = field<Unreal::FArrayProperty>(out.screen, STR("PlayerInventory"));
        out.kept = field<Unreal::FArrayProperty>(out.screen, STR("ItemsToKeep"));
        out.slots = field<Unreal::FArrayProperty>(out.screen, STR("KeptItemSlots"));
        out.cards = field<Unreal::FArrayProperty>(out.panel, STR("Cards"));
        if (!engine::exact(out.panel, chooser_panel) || !engine::exact(out.manager, chooser_manager) ||
            !live(out.button) || !out.inventory || !out.kept ||
            !bound.inventory.same_type(out.inventory->GetInner()) || !bound.inventory.same_type(out.kept->GetInner()) ||
            !widget_entries(out.slots) || !widget_entries(out.cards)) return {};
        return out;
    }

    bool chooser_slots(const Chooser& bound, const StockChooserWidgets& ui)
    {
        auto* create = chooser_script(ui.screen, STR("CreateKeepSlot"), 1);
        auto* index = chooser_single_param<Unreal::FIntProperty>(create);
        auto* set_targets = chooser_script(ui.panel, STR("SetQuickMoveTargets"), 1);
        auto* targets = chooser_single_param<Unreal::FArrayProperty>(set_targets);
        auto* input = widget_entries(targets);
        auto* entry = widget_entries(ui.slots);
        if (!index || index->HasAnyPropertyFlags(Unreal::CPF_OutParm) || !input || !entry) return false;
        for (int slot = 0; slot < bound.limit; ++slot)
        {
            int args = slot;
            ui.screen->ProcessEvent(create, &args);
            if (bound.screen.Get() != ui.screen) return false;
        }

        Unreal::FScriptArrayHelper slots(ui.slots, ui.slots->ContainerPtrToValuePtr<void>(ui.screen));
        if (slots.Num() != bound.limit) return false;
        auto values = new_value(targets);
        if (!values) return false;
        Unreal::FScriptArrayHelper quick_move(targets, values.get());
        for (int i = 0; i < slots.Num(); ++i)
        {
            auto* widget = entry->GetObjectPropertyValue(slots.GetRawPtr(i));
            if (!live(widget) || !widget->IsA(input->GetPropertyClass().Get())) return false;
            if (i < bound.locked)
            {
                if (!set_chooser_enabled(widget, false)) return false;
            }
            else input->SetObjectPropertyValue(quick_move.GetRawPtr(quick_move.AddValue()), widget);
        }
        ui.panel->ProcessEvent(set_targets, values.get());
        return true;
    }

    bool chooser_controls(const Chooser& bound, const StockChooserWidgets& ui, bool selectable)
    {
        auto* entry = widget_entries(ui.slots);
        if (!entry) return false;
        Unreal::FScriptArrayHelper slots(ui.slots, ui.slots->ContainerPtrToValuePtr<void>(ui.screen));
        if (slots.Num() != bound.limit) return false;
        if (!set_chooser_enabled(ui.button, selectable) || !set_chooser_enabled(ui.panel, selectable) ||
            !set_chooser_enabled(ui.manager, selectable)) return false;
        for (int i = 0; i < slots.Num(); ++i)
        {
            auto* widget = entry->GetObjectPropertyValue(slots.GetRawPtr(i));
            if (!set_chooser_enabled(widget, selectable && i >= bound.locked)) return false;
        }
        const auto message = selectable ? L"Retry confirmation" : L"Waiting for the party";
        return set_chooser_message(ui.button, message);
    }

    bool render_chooser(Chooser& bound, const StockChooserWidgets& ui)
    {
        Unreal::FScriptArrayHelper rows(ui.inventory, ui.inventory->ContainerPtrToValuePtr<void>(ui.screen));
        Unreal::FScriptArrayHelper kept(ui.kept, ui.kept->ContainerPtrToValuePtr<void>(ui.screen));
        Unreal::FScriptArrayHelper slots(ui.slots, ui.slots->ContainerPtrToValuePtr<void>(ui.screen));
        if (rows.Num() || kept.Num() || slots.Num()) return false;

        for (int i = 0; i < bound.limit; ++i) kept.AddValue();
        auto staged_row = new_value(bound.inventory.row);
        if (!staged_row) return false;
        int next_kept = bound.locked;
        for (const auto& id : bound.order)
        {
            const auto& item = bound.items.at(id);
            if (item.policy == wipe::KeepPolicy::excluded) continue;
            if (!place_preview(bound, item, id, staged_row.get()) || bound.screen.Get() != ui.screen) return false;
            void* destination{};
            if (item.policy == wipe::KeepPolicy::locked) destination = kept.GetRawPtr(0);
            else if (bound.confirmed && std::ranges::find(*bound.confirmed, item.guid) != bound.confirmed->end())
                destination = kept.GetRawPtr(next_kept++);
            else destination = rows.GetRawPtr(rows.AddValue());
            bound.inventory.row->CopyCompleteValue(destination, staged_row.get());
            if (!preview_identity(bound.inventory, destination, item, id)) return false;
        }
        const auto cards_expected = rows.Num();
        auto* refresh = chooser_script(ui.panel, STR("FullRefresh"), 0);
        if (!refresh || refresh->GetParmsSize()) return false;
        ui.panel->ProcessEvent(refresh, nullptr);
        auto* entry = widget_entries(ui.cards);
        Unreal::FScriptArrayHelper cards(ui.cards, ui.cards->ContainerPtrToValuePtr<void>(ui.panel));
        if (!entry || cards.Num() != cards_expected) return false;
        std::set<Guid> checked;
        for (int i = 0; i < cards.Num(); ++i)
        {
            auto* card = entry->GetObjectPropertyValue(cards.GetRawPtr(i));
            if (!engine::exact(card, chooser_card)) return false;
            auto* item = field<Unreal::FStructProperty>(card, STR("Item"));
            if (!bound.inventory.same_type(item)) return false;
            const auto* row = item->ContainerPtrToValuePtr<void>(card);
            const auto id = bound.inventory.id(row);
            const auto found = bound.items.find(id);
            if (found == bound.items.end() || !checked.insert(id).second ||
                found->second.policy != wipe::KeepPolicy::selectable ||
                (bound.confirmed && std::ranges::find(*bound.confirmed, found->second.guid) != bound.confirmed->end()) ||
                !preview_identity(bound.inventory, row, found->second, id)) return false;
        }
        if (!chooser_slots(bound, ui)) return false;
        if (bound.confirmed && !chooser_controls(bound, ui, false)) return false;
        return true;
    }

    std::optional<std::vector<std::string>> read_chooser_choices(Chooser& bound, const StockChooserWidgets& ui)
    {
        if (engine::flag(ui.manager, STR("HoldingItem")) != false ||
            engine::flag(ui.manager, STR("IsSplittingStack")) != false) return {};
        auto* quantity = preview_quantity(bound.inventory);
        Unreal::FScriptArrayHelper kept(ui.kept, ui.kept->ContainerPtrToValuePtr<void>(ui.screen));
        if (!quantity || kept.Num() != bound.limit) return {};
        std::set<Guid> checked;
        std::vector<std::string> choices;
        for (int i = 0; i < kept.Num(); ++i)
        {
            const auto* row = kept.GetRawPtr(i);
            if (bound.inventory.blank(row))
            {
                if (i < bound.locked) return {};
                continue;
            }
            const auto id = bound.inventory.id(row);
            const auto found = bound.items.find(id);
            if (found == bound.items.end() || !checked.insert(id).second) return {};
            const auto& item = found->second;
            if (item.policy == wipe::KeepPolicy::excluded ||
                (item.policy == wipe::KeepPolicy::locked) != (i < bound.locked) ||
                !preview_identity(bound.inventory, row, item, id) ||
                (item.stackable && quantity->GetPropertyValueInContainer(row) != item.quantity)) return {};
            if (item.policy == wipe::KeepPolicy::selectable) choices.push_back(item.guid);
        }
        std::ranges::sort(choices);
        return choices;
    }

    std::string_view mount_chooser(Chooser& bound, const party::Target& target)
    {
        static const bool trace_enabled = flag("SILVERFISH_COOP_NATIVE_PARTY_WIPE_PROOF");
        static std::string last_traced_wipe;
        const bool trace = trace_enabled && last_traced_wipe != bound.id;
        if (trace) last_traced_wipe = bound.id;
        const auto phase = [trace](const Unreal::TCHAR* name) {
            if (trace) RC::Output::send(STR("[SilverfishCoopNative] Private wipe chooser {}\n"), name);
        };

        phase(STR("checking stock menu blockers"));
        auto* controller = bound.controller.Get();
        if (engine::flag(controller, STR("Loading")) != false || !clear_chooser_blockers(bound))
            return "party_wipe_stock_menu_busy";
        phase(STR("resolving cooked widget class"));
        auto* type = load_chooser_asset(wipe_screen_path, chooser_asset);
        phase(STR("checking widget creation schema"));
        auto* library = find<Object>(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        engine::Call create{library, STR("/Script/UMG.WidgetBlueprintLibrary:Create"), 4, 4 * sizeof(void*), true};
        auto* kind = create.param<Unreal::FClassProperty>(STR("WidgetType"), sizeof(void*), sizeof(void*));
        auto* add = chooser_script(controller, STR("AddMenu"), 1);
        auto* menu = chooser_single_param<Unreal::FObjectProperty>(add);
        auto* widget_type = find<Unreal::UClass>(chooser_widget_type);
        if (!widget_type || !type || !type->IsChildOf(widget_type) ||
            !create.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !kind || kind->GetMetaClass().Get() != widget_type ||
            !create.object(STR("OwningPlayer"), 2 * sizeof(void*), chooser_controller_type) ||
            !create.object(STR("ReturnValue"), 3 * sizeof(void*), chooser_widget_type, true) ||
            !menu || menu->GetPropertyClass().Get() != widget_type || !chooser_target(target))
            return "party_wipe_stock_widget_schema";

        create.copy_at(0, target.pawn);
        create.copy_at(sizeof(void*), type);
        create.copy_at(2 * sizeof(void*), controller);
        phase(STR("creating widget"));
        create.invoke(library);
        auto* screen = create.output(3 * sizeof(void*));
        if (!engine::exact(screen, wipe_screen_path) || !chooser_widget_owner(screen, bound) ||
            !chooser_target(target) || !bind_screen(screen))
            return "party_wipe_stock_widget_guard";
        bound.screen = screen;
        if (!set_chooser_opacity(screen, 0.0f) || !set_chooser_enabled(screen, false))
            return "party_wipe_stock_widget_presentation";

        phase(STR("adding widget to stock menu"));
        controller->ProcessEvent(add, &screen);
        const auto top = chooser_top(controller);
        if (bound.screen.Get() != screen || top.size != 1 || top.widget != screen || !chooser_target(target) ||
            engine::read_bool(screen, STR("/Script/UMG.Widget:IsInViewport")) != true || (take_actions(screen) & 2) != 2 ||
            !engine::write_flag(screen, STR("Is Unclosable"), true))
            return "party_wipe_stock_widget_stack";
        phase(STR("rendering frozen inventory"));
        const auto ui = chooser_widgets(bound);
        if (!ui || !render_chooser(bound, *ui) || !chooser_target(target))
            return "party_wipe_stock_inventory_projection";
        if (!set_chooser_opacity(screen, 1.0f) || !set_chooser_enabled(screen, true))
            return "party_wipe_stock_widget_presentation";
        phase(STR("mounted in viewport"));
        return {};
    }

    bool current_chooser(const party::Target& target, std::string_view id)
    {
        return chooser && chooser->mounted && !chooser->closing && chooser->id == id && same_chooser(*chooser, target) &&
            chooser_target(target) && chooser_top(target.controller).widget == chooser->screen.Get() &&
            engine::read_bool(chooser->screen.Get(), STR("/Script/UMG.Widget:IsInViewport")) == true;
    }

    bool ensure_screen_hooks()
    {
        if (screen_hooks_installed.load(std::memory_order_acquire)) return true;
        constexpr auto owner = STR("SilverfishCoopNative");
        screen_callbacks[0] = Hook::RegisterProcessEventPreCallback(
            intercept_screen_event, {false, false, owner, STR("Stock co-op wipe screen events")});
        screen_callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            intercept_screen_script, {false, false, owner, STR("Stock co-op wipe screen script")});
        screen_callbacks[2] = Hook::RegisterLoadMapPreCallback(
            [](auto& call, Unreal::UEngine*, Unreal::FWorldContext& context, Unreal::FURL, Unreal::UPendingNetGame*, Unreal::FString&) {
                if (!Unreal::IsInGameThreadRaw() || !chooser || call.OriginalFunctionCallPrevented()) return;
                try
                {
                    if (auto* world = context.GetThisCurrentWorld().Get()) wipe::clear_chooser(world);
                }
                catch (const std::exception&) {}
            }, {false, true, owner, STR("Close the co-op wipe chooser before stock travel")});
        if (std::ranges::any_of(screen_callbacks, [](auto id) { return id == Hook::ERROR_ID; }))
        {
            wipe::uninstall_screen_hooks();
            return false;
        }
        screen_hooks_installed.store(true, std::memory_order_release);
        return true;
    }

}

namespace silverfish::inventory_wipe
{
    BagRecovery recover_stock_bag(Unreal::UObject* pool, Unreal::UObject* save, int expected_count,
                                  const std::function<bool()>& owner_current)
    {
        return commit_stock_bag(pool, save, expected_count, owner_current, true);
    }

    std::string_view read_stock_bag_rows(Unreal::UObject* pool, int offset, int count,
                                        std::vector<loot_escrow::StockRow>& rows)
    {
        Inventory inventory;
        if (!Unreal::IsInGameThreadRaw() || !live(pool) || pool->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
            !inventory.bind(pool) || !bag_gear_empty(inventory, pool))
            return "native_inventory_wipe_recovery_bag_invalid";
        Unreal::FScriptArrayHelper typed(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(pool));
        if (offset < 0 || count <= 0 || typed.Num() > max_items || offset > typed.Num() - count)
            return "native_inventory_wipe_recovery_bag_page";
        for (int index = offset; index < offset + count; ++index)
        {
            auto row = loot_escrow::export_stock_inventory_row(pool, inventory.row, typed.GetRawPtr(index));
            if (!row) return "native_inventory_wipe_recovery_export_unverified";
            rows.push_back(std::move(*row));
        }
        return {};
    }

    BagRecovery apply_stock_bag(std::span<const loot_escrow::StockRow> rows, Unreal::UObject* save,
                                const std::function<bool()>& owner_current)
    {
        if (!Unreal::IsInGameThreadRaw() || !live(save) || !owner_current() || rows.empty() || rows.size() > max_array_rows)
            return {"native_inventory_wipe_recovery_bag_invalid"};
        auto* defaults = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        namespace reflection = silverfish::weather_reflection;
        reflection::Call create{defaults, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
        auto* input = create.param<Unreal::FClassProperty>(STR("SaveGameClass"), 0, sizeof(void*));
        auto* type = find<Unreal::UClass>(save_path);
        if (!input || !type || input->GetMetaClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.SaveGame")) ||
            !create.object(STR("ReturnValue"), sizeof(void*), STR("/Script/Engine.SaveGame"), true))
            return {"native_inventory_wipe_recovery_scratch_unavailable"};
        create.copy_at(0, type);
        create.invoke(defaults);
        auto* pool = create.output(sizeof(void*));
        Inventory inventory;
        if (!live(pool) || pool->GetClassPrivate() != type || !inventory.bind(pool) || !blank_bag(inventory, pool))
            return {"native_inventory_wipe_recovery_scratch_unavailable"};

        Unreal::FScriptArrayHelper projected(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(pool));
        std::set<Guid> seen;
        for (const auto& row : rows)
        {
            const auto guid = parse_guid(row.guid);
            if (guid == Guid{} || !seen.insert(guid).second ||
                !silverfish::content_paths::item_class(std::string_view{row.class_path}) ||
                row.text.size() > 8192 || !row.text.starts_with('(') || !row.text.ends_with(')') ||
                std::ranges::any_of(row.text, [](unsigned char byte) { return byte < 32; }))
                return {"native_inventory_wipe_recovery_bag_row_invalid"};
            const auto path = RC::to_wstring(row.class_path);
            auto* item_class = find<Unreal::UClass>(path.c_str());
            if (!live(item_class) || !item_class->IsChildOf(inventory.base))
                return {"native_inventory_wipe_recovery_bag_class_unavailable"};
            const auto decoded = RC::to_wstring(row.text);
            auto* storage = projected.GetRawPtr(projected.AddValue());
            const auto* tail = inventory.row->ImportText_Direct(decoded.c_str(), storage, pool, Unreal::PPF_Delimited, nullptr);
            const auto proof = loot_escrow::export_stock_inventory_row(pool, inventory.row, storage);
            if (tail != decoded.data() + decoded.size() || !proof ||
                proof->guid != row.guid || proof->class_path != row.class_path || proof->text != row.text)
                return {"native_inventory_wipe_recovery_bag_row_unverified"};
        }
        return commit_stock_bag(pool, save, static_cast<int>(rows.size()), owner_current, true);
    }

    ChooserResult show_chooser(const party::Target& target, const ChooserDraft& draft)
    {
        if (!chooser_target(target) || !chooser_owner(draft.owner, target))
            return {false, "party_wipe_local_posture_unavailable"};
        if (draft.id.size() != 32 || !std::ranges::all_of(draft.id, lower_hex) ||
            std::ranges::all_of(draft.id, [](char c) { return c == '0'; }))
            return {false, "party_wipe_invalid_id"};
        if (current_chooser(target, draft.id) && chooser->owner == draft.owner &&
            chooser->limit == draft.limit && (!draft.confirmed || (chooser->confirmed &&
                std::ranges::is_permutation(*draft.confirmed, *chooser->confirmed))))
            return {true, {}};
        if (chooser)
        {
            clear_chooser();
            if (chooser) return {false, "party_wipe_prior_chooser_close_unverified"};
        }

        Chooser next{
            target.world, target.driver, target.server_connection, target.pawn, target.controller, target.save, nullptr,
            std::string{target.scope}, std::string{target.visit}, std::string{target.map}, std::string{draft.id},
            std::string{draft.owner}, target.seat, draft.limit
        };
        if (!next.inventory.bind(target.save) || !read_draft(next, draft))
            return {false, "party_wipe_stock_inventory_scope"};
        if (!ensure_screen_hooks()) return {false, "party_wipe_stock_guard_unavailable"};
        const auto error = mount_chooser(next, target);
        if (!error.empty())
        {
            if (!close_chooser_screen(next)) chooser.emplace(std::move(next));
            return {false, error};
        }
        next.mounted = true;
        chooser.emplace(std::move(next));
        return {true, {}};
    }

    std::optional<ChooserSubmission> chooser_submission(const party::Target& target, std::string_view wipe_id)
    {
        if (!current_chooser(target, wipe_id) || chooser->confirmed) return {};
        auto& bound = *chooser;
        if (bound.submission) return bound.submission;
        if (!(take_actions(bound.screen.Get()) & 1) || chooser_sequence == chooser_serial_limit) return {};
        const auto ui = chooser_widgets(bound);
        if (!ui) return {};
        auto selected = read_chooser_choices(bound, *ui);
        if (!selected)
        {
            set_chooser_message(ui->button, L"Choose whole items or stacks");
            return {};
        }
        if (!chooser_controls(bound, *ui, false) || !current_chooser(target, wipe_id))
        {
            chooser_controls(bound, *ui, true);
            return {};
        }
        bound.submission.emplace(ChooserSubmission{++chooser_sequence, std::move(*selected)});
        return bound.submission;
    }

    bool chooser_result(const party::Target& target, std::string_view wipe_id, std::uint64_t sequence, bool accepted)
    {
        if (!current_chooser(target, wipe_id)) return false;
        if (!chooser->submission) return chooser->last_result == std::pair{sequence, accepted};
        if (chooser->submission->sequence != sequence) return false;
        const auto ui = chooser_widgets(*chooser);
        if (!ui || !chooser_controls(*chooser, *ui, !accepted)) return false;
        if (accepted) chooser->confirmed.emplace(std::move(chooser->submission->guids));
        chooser->submission.reset();
        chooser->last_result = {sequence, accepted};
        return true;
    }

    bool clear_chooser(Unreal::UWorld* world)
    {
        if (!chooser || (world && world != chooser->world.Get())) return true;
        if (!Unreal::IsInGameThreadRaw() || chooser->closing || !close_chooser_screen(*chooser)) return false;
        chooser.reset();
        return true;
    }

    void install_screen_hooks()
    {
        if (enabled() && flag("SILVERFISH_COOP_NATIVE_WIPE_VIEW")) ensure_screen_hooks();
    }

    void uninstall_screen_hooks()
    {
        clear_chooser();
        screen_hooks_installed.store(false, std::memory_order_release);
        guarded_screen_class.store(nullptr, std::memory_order_release);
        for (auto& callback : screen_callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void register_lua(RC::LuaMadeSimple::Lua& lua)
    {
        if (!enabled()) return;
        lua.register_function("SilverfishPrepareNativeInventoryWipe", prepare);
        lua.register_function("SilverfishVerifyPreparedNativeInventory", verify_prepared);
        lua.register_function("SilverfishApplyPreparedNativeInventory", apply_prepared);
        lua.register_function("SilverfishRecoverNativeInventoryBag", recover_bag);
        if (flag("SILVERFISH_COOP_NATIVE_WIPE_VIEW"))
        {
            lua.register_function("SilverfishArmNativeWipeScreen", arm_screen);
            lua.register_function("SilverfishTakeNativeWipeScreenActions", take_screen_actions);
        }
    }
}
