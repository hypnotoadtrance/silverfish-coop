#include "transport_items.hpp"
#include "loaded_object.hpp"
#include "stock_enemy_drops.hpp"
#include "authored_pickup.hpp"
#include "interaction_input.hpp"
#include "drop_item_class.hpp"
#include "guest_drop_maps.hpp"
#include "guest_consumable.hpp"
#include "guest_item.hpp"
#include "guest_drop_projection.hpp"
#include "host_resume.hpp"
#include "host_travel.hpp"
#include "loot_escrow.hpp"
#include "guest_join.hpp"
#include "guest_meal_profiles.hpp"
#include "guest_weapon_registry.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    using silverfish::loaded_objects::find;
    namespace Hook = Unreal::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;

    constexpr auto mod_name = STR("SilverfishCoopNative");
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto manager_path = STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C");
    constexpr auto card_path = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
    constexpr auto panel_path = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C");
    constexpr auto equipment_slot_path = STR("/Game/Classes/GUI/New/Components/ItemSlot.ItemSlot_C");
    constexpr auto context_menu_path = STR("/Game/Classes/GUI/New/Components/ItemContextMenu.ItemContextMenu_C");
    constexpr auto split_popup_path = STR("/Game/Classes/GUI/New/Components/SplitStackPopup.SplitStackPopup_C");
    constexpr auto inventory_screen_path = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C");
    constexpr auto stash_screen_path = STR("/Game/Classes/GUI/New/StashScreen.StashScreen_C");
    constexpr auto stash_actor_path = STR("/Game/Classes/Actors/Stash_Master_BP.Stash_Master_BP_C");
    constexpr auto shop_screen_path = STR("/Game/Classes/GUI/New/ShopScreen.ShopScreen_C");
    constexpr auto shop_panel_path = STR("/Game/Classes/GUI/New/Components/ShopPanel.ShopPanel_C");
    constexpr auto shop_actor_path = STR("/Game/Classes/Actors/Shop_BP.Shop_BP_C");
    constexpr auto item_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto consumable_path = STR("/Game/Classes/Items/Consumable_Master_BP.Consumable_Master_BP_C");
    constexpr auto health_item_path = STR("/Game/Classes/Items/HealthItem_Master_BP.HealthItem_Master_BP_C");
    constexpr auto blueprint_item_path = STR("/Game/Classes/Items/Item_BluePrint_Master.Item_BluePrint_Master_C");
    constexpr auto blueprint_widget_path = STR("/Game/Classes/GUI/BluePrint_Widget.BluePrint_Widget_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto guid_path = STR("/Script/CoreUObject.Guid");
    constexpr auto item_class_name = STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81");
    constexpr auto item_guid_name = STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A");
    constexpr auto item_ammo_name = STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788");
    constexpr auto item_never_drop_name = STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D");
    constexpr auto item_weight_name = STR("Weight_12_11AB9ED547504E78A849A692A36DC938");
    constexpr auto item_value_name = STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9");
    constexpr std::array guid_names{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr auto scope_lease = std::chrono::seconds(2);
    constexpr auto request_lease = std::chrono::seconds(2);
    constexpr auto host_drop_settlement_lease = std::chrono::seconds(45);
    constexpr std::int32_t max_drop_ammo = 200;
    constexpr std::int64_t max_drop_sequence = (std::int64_t{1} << 53) - 1;
    constexpr int inventory_limit = 4096;
    using Guid = std::array<std::uint32_t, guid_names.size()>;

    struct Artifact
    {
        const Unreal::TCHAR* class_path;
        std::string_view name;
    };

    constexpr std::array artifacts{
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_DreamDust.Art_DreamDust_C"), "stardust"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Green.Art_Tesseract_Green_C"), "green"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Blue.Art_Tesseract_Blue_C"), "blue"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Red.Art_Tesseract_Red_C"), "red"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Gold.Art_Tesseract_Gold_C"), "gold"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_FruitingDreamDust.Art_FruitingDreamDust_C"), "fruiting-stardust"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_Tesseract_Purple.Art_Tesseract_Purple_C"), "purple"},
        Artifact{STR("/Game/Classes/Items/Artifacts/Art_TeleportCube.Art_TeleportCube_C"), "teleport-cube"},
    };
    constexpr const auto& green = artifacts[1];
    constexpr const auto& blue = artifacts[2];
    constexpr const auto& red = artifacts[3];
    constexpr const auto& gold = artifacts[4];
    constexpr const auto& stardust = artifacts.front();
    constexpr const auto& fruiting_stardust = artifacts[5];
    constexpr const auto& purple = artifacts[6];
    constexpr const auto& teleport_cube = artifacts.back();

    enum class TransportKind { Gold, Blue, Stardust, Red, Green, FruitingStardust, Purple, Matrix };
    // Equipment input uses the Matrix-specific path and never enters the ItemManager consumable queue.
    constexpr std::array transport_artifacts{&gold, &blue, &stardust, &red, &green, &fruiting_stardust, &purple};

    [[nodiscard]] constexpr const Artifact& transport_artifact(TransportKind kind)
    {
        return *transport_artifacts[static_cast<std::size_t>(kind)];
    }

    [[nodiscard]] constexpr std::string_view transport_status(TransportKind kind, std::string_view gold_status,
                                                               std::string_view blue_status, std::string_view stardust_status,
                                                               std::string_view red_status, std::string_view green_status,
                                                               std::string_view fruiting_status, std::string_view purple_status)
    {
        return std::array{gold_status, blue_status, stardust_status, red_status, green_status, fruiting_status,
                          purple_status}[static_cast<std::size_t>(kind)];
    }

    [[nodiscard]] constexpr bool stackable_transport(TransportKind kind)
    {
        return kind == TransportKind::Stardust || kind == TransportKind::FruitingStardust;
    }

    [[nodiscard]] constexpr std::string_view stack_status(TransportKind kind, std::string_view stardust_status,
                                                          std::string_view fruiting_status)
    {
        return kind == TransportKind::FruitingStardust ? fruiting_status : stardust_status;
    }

    [[nodiscard]] constexpr std::string_view queued_status(TransportKind kind)
    {
        return transport_status(kind, "gold_request_queued", "blue_request_queued", "stardust_request_queued",
                                "red_request_queued", "green_request_queued", "fruiting_stardust_request_queued", "purple_request_queued");
    }

    [[nodiscard]] constexpr std::string_view owned_backpack_required(TransportKind kind)
    {
        return stackable_transport(kind) ? stack_status(kind, "owned_backpack_stardust_required", "owned_backpack_fruiting_stardust_required") :
                                           "owned_backpack_cube_required";
    }

    struct Entries
    {
        Unreal::FName drop_item{STR("DropItem")};
        Unreal::FName action_drop{STR("ActionDrop")};
        Unreal::FName action_equip{STR("ActionEquip")};
        Unreal::FName action_unequip{STR("ActionUnequip")};
        Unreal::FName equip_to_slot{STR("EquipToNumberSlot")};
        Unreal::FName insert_item{STR("InsertItem")};
        Unreal::FName action_use{STR("ActionUse")};
        Unreal::FName sort_items{STR("SortItems")};
        Unreal::FName begin_split{STR("BeginSplitStack")};
        Unreal::FName final_split{STR("FinalSplitStack")};
        Unreal::FName cancel_split{STR("CancelSplitStack")};
        Unreal::FName move_to_cursor{STR("MoveItemToCursor")};
        Unreal::FName position_split{STR("PositionSplitStackPopup")};
        Unreal::FName action_pickup{STR("ActionPickup")};
        Unreal::FName action_split{STR("ActionSplitStack")};
        Unreal::FName action_quick_move{STR("ActionQuickMove")};
        Unreal::FName quick_move{STR("QuickMove")};
        Unreal::FName backpack_quick_split{STR("QuickSplitStack")};
        Unreal::FName backpack_quick_stack{STR("QuickStack")};
        Unreal::FName interact_stash{STR("SendInteractionToActor")};
        Unreal::FName stash_owner{STR("Stash_Master_BP_C")};
        Unreal::FName save_stash{STR("Save_StashToGI")};
        Unreal::FName save_shop{STR("SaveInventory")};
        Unreal::FName begin_take{STR("InitiateItemTake")};
        Unreal::FName finish_take{STR("FinalTakeItem")};
        Unreal::FName cancel_take{STR("CancelTakeItem")};
        Unreal::FName return_item{STR("ReturnItem")};
        Unreal::FName clear_held{STR("ClearHeldItem")};
        std::array<Unreal::FName, 13> stash_mutations{
            Unreal::FName{STR("AddItem")}, Unreal::FName{STR("InsertItem")}, Unreal::FName{STR("RemoveItem")},
            Unreal::FName{STR("TakeCard")}, Unreal::FName{STR("TakeItem")}, Unreal::FName{STR("SplitCardStack")},
            Unreal::FName{STR("QuickStack")}, Unreal::FName{STR("TryStackItem")}, Unreal::FName{STR("SplitStack")},
            Unreal::FName{STR("SortItems")}, Unreal::FName{STR("ReturnItem")}, Unreal::FName{STR("SetItemAtIndex")},
            Unreal::FName{STR("QuickSplitStack")},
        };
        Unreal::FName use_held{STR("UseHeldItem")};
        Unreal::FName confirm_use{STR("ConfirmUseItem")};
        Unreal::FName use_primary{STR("Use_Item_Primary")};
        Unreal::FName use_secondary{STR("Use_Item_Secondary")};
        Unreal::FName teleport{STR("Teleport")};
        Unreal::FName matrix_script{STR("ExecuteUbergraph_Art_TeleportCube")};
        Unreal::FName apply_effects{STR("ApplyItemEffects")};
        Unreal::FName begin_play{STR("ReceiveBeginPlay")};
        std::array<Unreal::FName, 8> guarded_inventory_actions{
            Unreal::FName{STR("ActionUnequip")}, Unreal::FName{STR("PickUpAction")},
            Unreal::FName{STR("InitiateItemTake")}, Unreal::FName{STR("FinalTakeItem")},
            Unreal::FName{STR("EquipToNumberSlot")}, Unreal::FName{STR("QuickSplitStack")},
            Unreal::FName{STR("InsertItem")}, Unreal::FName{STR("CashHeldMoney")},
        };
    };

    struct Scope
    {
        std::uintptr_t address{};
        std::uint64_t generation{};
        Clock::time_point expires{};
        bool host{};
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr controller;
        Unreal::FWeakObjectPtr local_player;
        Unreal::FWeakObjectPtr world;
        Unreal::FWeakObjectPtr driver;
        Unreal::FWeakObjectPtr server;
        Unreal::FWeakObjectPtr instance;
        Unreal::FObjectProperty* pawn_controller{};
        Unreal::FObjectProperty* controller_pawn{};
        Unreal::FObjectProperty* controller_player{};
        Unreal::FObjectProperty* world_driver{};
        Unreal::FObjectProperty* world_instance{};
        Unreal::FObjectProperty* server_connection{};
        Unreal::FArrayProperty* local_players{};
        Unreal::FByteProperty* pawn_role{};
    };

    struct Receipt
    {
        std::int64_t count{};
        std::string_view role;
        std::string_view item;
        std::string_view entry;
        std::string_view reason;
    };

    struct TransportRequest
    {
        TransportKind kind;
        Guid guid;
        std::uint64_t generation;
        Clock::time_point expires;
        Unreal::FWeakObjectPtr pawn;
        Unreal::FWeakObjectPtr save;
        std::string_view entry;
        Clock::time_point ready_after{};
        Unreal::FWeakObjectPtr equipped_actor{};
    };

    struct ResidentTransportScope
    {
        std::string scope, session, visit, map;
        Unreal::FWeakObjectPtr save;
        std::optional<silverfish::native_transport::ResidentTransportIntent> intent;
    };

    struct MatrixInput
    {
        std::uint64_t generation{};
        Unreal::FWeakObjectPtr equipment;
    };

    struct HostDropScope
    {
        std::array<char, 32> epoch{};
        Unreal::FWeakObjectPtr pawn, world, save;
        std::uint64_t generation{};
        Clock::time_point expires{};
        bool stock_inventory{};
    };

    struct HostSplitDrag
    {
        Unreal::FWeakObjectPtr manager, save;
        Guid portion{};
        int quantity{};
    };

    struct HostDropRequest
    {
        Guid guid;
        std::int32_t count;
        std::int64_t sequence;
        bool taken;
        Clock::time_point expires;
        Unreal::FWeakObjectPtr manager, screen, panel;
        std::string_view entry;
        std::int32_t expected{};
        Unreal::FWeakObjectPtr prior_held{};
        bool previewed{};
        Guid merge_destination{};
    };

    struct PersonalPreview
    {
        Unreal::UObject* manager;
        Unreal::UClass* item_class;
        Unreal::UObject* pawn;
        Unreal::UWorld* world;
        Unreal::UFunction* stock_begin;
        Unreal::UFunction* item_begin;
        Unreal::FWeakObjectPtr actor;
        bool applied{};
    };

    struct StashSplit
    {
        Guid source{};
        int amount{};
        int expected{};
    };

    struct ShopUnload
    {
        Guid guid;
        int rounds;
    };

    struct StashScreen
    {
        Unreal::FWeakObjectPtr screen, actor, manager, backpack, storage;
        std::uint64_t generation{};
        bool accepting{};
        Guid item{};
        bool deposit{};
        Unreal::FWeakObjectPtr backup;
        Unreal::FWeakObjectPtr drag_source;
        Guid drag_item{};
        Guid taking_item{};
        bool merchant{}, resident{};
        int value{};
        Guid popup_item{};
        int quantity{};
        std::array<Unreal::FWeakObjectPtr, 3> shop_backups;
        std::optional<Guid> reorder_before;
        StashSplit dragged_split;
        int split_expected{};
        std::optional<ShopUnload> unload;
    };

    struct GuestUseCursor
    {
        Unreal::FWeakObjectPtr manager;
        Guid taking{};
        Guid held{};
        Unreal::FWeakObjectPtr source;
        std::optional<int> source_slot;
        bool nearby{};
        Unreal::FWeakObjectPtr confirmation;
    };

    std::optional<Entries> entries;
    std::array<Hook::GlobalCallbackId, 3> hooks{};
    std::atomic<bool> hooks_ready{};
    std::atomic<std::uint64_t> generation{1};
    thread_local Scope scope;
    thread_local Receipt receipt;
    thread_local std::optional<TransportRequest> transport_request;
    thread_local ResidentTransportScope resident_transport;
    thread_local std::uint64_t resident_transport_sequence{};
    thread_local std::array<MatrixInput, 2> matrix_inputs;
    thread_local HostDropScope host_drop_scope;
    thread_local HostSplitDrag host_split_drag;
    thread_local std::optional<HostDropRequest> host_drop_request;
    thread_local std::int64_t host_drop_sequence{};
    thread_local StashScreen stash_screen;
    thread_local GuestUseCursor guest_use_cursor;
    thread_local Unreal::UObject* opening_package_confirmation{};
    thread_local PersonalPreview* personal_preview{};

    constexpr std::string_view personal_use = "use-personal-consumable";

    [[nodiscard]] bool enabled()
    {
        std::array<char, 2> flag{};
        std::size_t size{};
        return getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_NATIVE_TRANSPORT") == 0 &&
               size == flag.size() && flag[0] == '1';
    }

    [[nodiscard]] bool fixtures_enabled()
    {
        std::array<char, 2> flag{};
        std::size_t size{};
        return getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_NATIVE_FIXTURES") == 0 &&
               size == flag.size() && flag[0] == '1';
    }

    [[nodiscard]] bool host_drop_enabled()
    {
        std::array<char, 2> flag{};
        std::size_t size{};
        return getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_NATIVE_GUEST_SAVE") == 0 &&
               size == flag.size() && flag[0] == '1';
    }

    void clear_host_drop()
    {
        host_drop_scope = {};
        host_split_drag = {};
        host_drop_request.reset();
    }

    template <typename T>
    [[nodiscard]] T* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* value = object ? Unreal::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return value && value->GetArrayDim() == 1 ? value : nullptr;
    }

    [[nodiscard]] Unreal::UObject* object_value(Unreal::FObjectProperty* property, const void* owner)
    {
        return property && owner ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    [[nodiscard]] Unreal::UObject* object_field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        return object_value(field<Unreal::FObjectProperty>(owner, name), owner);
    }

    [[nodiscard]] bool live(Unreal::UObject* object)
    {
        constexpr auto flags = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject | Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(flags) && !object->IsUnreachable();
    }

    [[nodiscard]] bool exact_class(Unreal::UObject* object, const Unreal::TCHAR* path)
    {
        return object && object->GetClassPrivate() && object->GetClassPrivate()->GetPathName() == path;
    }

    [[nodiscard]] Unreal::UObject* find_object(std::uintptr_t address, const Unreal::TCHAR* class_path)
    {
        Unreal::UObject* result = nullptr;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (reinterpret_cast<std::uintptr_t>(object) != address)
            {
                return RC::LoopAction::Continue;
            }
            if (exact_class(object, class_path) && live(object))
            {
                result = object;
            }
            return RC::LoopAction::Break;
        });
        return result;
    }

    [[nodiscard]] Unreal::UObject* only_local_player(const Scope& current, Unreal::UObject* instance)
    {
        const auto* inner = current.local_players ? Unreal::CastField<Unreal::FObjectProperty>(current.local_players->GetInner()) : nullptr;
        if (!inner)
        {
            return nullptr;
        }
        Unreal::FScriptArrayHelper players(current.local_players, current.local_players->ContainerPtrToValuePtr<void>(instance));
        return players.Num() == 1 ? inner->GetObjectPropertyValue(players.GetRawPtr()) : nullptr;
    }

    [[nodiscard]] bool current_player(const Scope& current)
    {
        auto* pawn = current.pawn.Get();
        auto* world = current.world.Get();
        auto* controller = current.controller.Get();
        auto* local = current.local_player.Get();
        auto* driver = current.driver.Get();
        auto* instance = current.instance.Get();
        auto* server = current.server.Get();
        const auto expected_role = current.host ? 3 : 2;
        return pawn && world && controller && local && driver && instance && current.pawn_role &&
               (current.host || server) && static_cast<Unreal::AActor*>(pawn)->GetWorld() == world &&
               current.pawn_role->GetPropertyValueInContainer(pawn) == expected_role &&
               object_value(current.pawn_controller, pawn) == controller &&
               object_value(current.controller_pawn, controller) == pawn &&
               object_value(current.controller_player, controller) == local &&
               object_value(current.world_driver, world) == driver &&
               object_value(current.world_instance, world) == instance &&
               object_value(current.server_connection, driver) == server && only_local_player(current, instance) == local;
    }

    void clear_matrix_input()
    {
        matrix_inputs = {};
        if (transport_request && transport_request->kind == TransportKind::Matrix) transport_request.reset();
    }

    [[nodiscard]] bool enroll_pawn(Unreal::UObject* pawn, bool host)
    {
        if (!live(pawn) || !exact_class(pawn, pawn_path)) return false;
        const auto address = reinterpret_cast<std::uintptr_t>(pawn);
        const auto now = Clock::now();
        const auto epoch = generation.load(std::memory_order_acquire);
        if (scope.address == address && scope.host == host && scope.generation == epoch)
        {
            if (!current_player(scope))
            {
                return false;
            }
            if (now >= scope.expires) clear_matrix_input();
            scope.expires = now + scope_lease;
            return true;
        }

        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        if (!world)
        {
            return false;
        }
        Scope next;
        next.pawn_controller = field<Unreal::FObjectProperty>(pawn, STR("Controller"));
        auto* controller = object_value(next.pawn_controller, pawn);
        if (!live(controller) || !exact_class(controller, controller_path))
        {
            return false;
        }
        next.controller_pawn = field<Unreal::FObjectProperty>(controller, STR("Pawn"));
        next.controller_player = field<Unreal::FObjectProperty>(controller, STR("Player"));
        auto* local = object_value(next.controller_player, controller);
        next.world_driver = field<Unreal::FObjectProperty>(world, STR("NetDriver"));
        next.world_instance = field<Unreal::FObjectProperty>(world, STR("OwningGameInstance"));
        auto* driver = object_value(next.world_driver, world);
        auto* instance = object_value(next.world_instance, world);
        if (!live(local) || !live(driver) || !live(instance))
        {
            return false;
        }
        next.local_players = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
        next.server_connection = field<Unreal::FObjectProperty>(driver, STR("ServerConnection"));
        next.pawn_role = field<Unreal::FByteProperty>(pawn, STR("Role"));
        auto* server = object_value(next.server_connection, driver);
        if (!next.server_connection || (host ? server != nullptr : !live(server)))
        {
            return false;
        }
        next.address = address;
        next.host = host;
        next.generation = epoch;
        next.expires = now + scope_lease;
        next.pawn = pawn;
        next.controller = controller;
        next.local_player = local;
        next.world = world;
        next.driver = driver;
        next.server = server;
        next.instance = instance;
        if (!current_player(next))
        {
            return false;
        }
        clear_matrix_input();
        scope = next;
        return true;
    }

    [[nodiscard]] bool enroll(std::uintptr_t address, bool host)
    {
        return enroll_pawn(scope.address == address ? scope.pawn.Get() : find_object(address, pawn_path), host);
    }

    [[nodiscard]] const Artifact* identify(Unreal::UObject* type)
    {
        if (!type)
        {
            return nullptr;
        }
        const auto path = type->GetPathName();
        for (const auto& artifact : artifacts)
        {
            if (path == artifact.class_path)
            {
                return &artifact;
            }
        }
        return nullptr;
    }

    struct ItemView
    {
        const Artifact* artifact{};
        Unreal::UScriptStruct* structure{};
        const void* value{};
        Unreal::UObject* panel{};
    };

    [[nodiscard]] ItemView inventory_item(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* item = field<Unreal::FStructProperty>(owner, name);
        auto* type = item ? item->GetStruct().Get() : nullptr;
        if (!type || type->GetPathName() != item_path)
        {
            return {};
        }
        const auto* value = item->ContainerPtrToValuePtr<void>(owner);
        return {identify(object_value(field<Unreal::FClassProperty>(type, item_class_name), value)), type, value};
    }

    [[nodiscard]] ItemView card_item(Unreal::UObject* card)
    {
        if (!exact_class(card, card_path))
        {
            return {};
        }
        auto item = inventory_item(card, STR("Item"));
        item.panel = object_field(card, STR("InventoryWidget"));
        return item;
    }

    [[nodiscard]] ItemView manager_item(Unreal::UObject* manager, const Unreal::FName& name)
    {
        if (name == entries->action_use)
        {
            auto* menu = object_field(manager, STR("ItemContextMenu"));
            return exact_class(menu, context_menu_path) ? card_item(object_field(menu, STR("Item Card"))) : ItemView{};
        }
        if (name == entries->quick_move)
        {
            auto item = card_item(object_field(manager, STR("HoveredCard")));
            auto* quick_use = field<Unreal::FBoolProperty>(item.panel, STR("Can Quick Use Items"));
            return quick_use && !quick_use->GetPropertyValueInContainer(item.panel) ? ItemView{} : item;
        }
        return inventory_item(manager, STR("HeldItem"));
    }

    struct GuidFields
    {
        Unreal::FStructProperty* property{};
        std::array<Unreal::FIntProperty*, guid_names.size()> words{};

        explicit GuidFields(Unreal::UScriptStruct* item)
        {
            property = field<Unreal::FStructProperty>(item, item_guid_name);
            auto* structure = property ? property->GetStruct().Get() : nullptr;
            if (structure && structure->GetPathName() == guid_path)
            {
                for (std::size_t i = 0; i < words.size(); ++i)
                {
                    words[i] = field<Unreal::FIntProperty>(structure, guid_names[i]);
                }
            }
        }

        [[nodiscard]] bool valid() const { return std::ranges::all_of(words, [](const auto* word) { return word; }); }

        [[nodiscard]] Guid read(const void* item) const
        {
            const auto* value = property->ContainerPtrToValuePtr<void>(item);
            Guid result{};
            for (std::size_t i = 0; i < words.size(); ++i)
            {
                result[i] = static_cast<std::uint32_t>(words[i]->GetPropertyValueInContainer(value));
            }
            return result;
        }

        void write(void* item, const Guid& guid) const
        {
            auto* value = property->ContainerPtrToValuePtr<void>(item);
            for (std::size_t i = 0; i < words.size(); ++i)
            {
                words[i]->SetPropertyValueInContainer(value, static_cast<std::int32_t>(guid[i]));
            }
        }
    };

    [[nodiscard]] bool parse_guid(std::string_view input, Guid& guid)
    {
        if (input.size() != 32 || !std::ranges::all_of(input, [](char value) {
                return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'F');
            }))
        {
            return false;
        }
        for (std::size_t i = 0; i < guid.size(); ++i)
        {
            const auto* start = input.data() + i * 8;
            const auto parsed = std::from_chars(start, start + 8, guid[i], 16);
            if (parsed.ec != std::errc{} || parsed.ptr != start + 8)
            {
                return false;
            }
        }
        return guid != Guid{};
    }

    [[nodiscard]] auto format_guid(const Guid& guid)
    {
        constexpr std::string_view digits = "0123456789ABCDEF";
        std::array<char, 32> text{};
        for (std::size_t i = 0; i < guid.size(); ++i)
        {
            for (std::size_t digit = 0; digit < 8; ++digit)
            {
                text[i * 8 + digit] = digits[(guid[i] >> ((7 - digit) * 4)) & 0xF];
            }
        }
        return text;
    }

    [[nodiscard]] bool same_widget_player(Unreal::UObject* manager, Unreal::UObject* expected_controller,
                                          Unreal::UObject* expected_pawn)
    {
        auto* function = find<Unreal::UFunction>(STR("/Script/UMG.Widget:GetOwningPlayer"));
        auto* result = function ? Unreal::CastField<Unreal::FObjectProperty>(function->GetReturnProperty()) : nullptr;
        if (!result || !function->HasAnyFunctionFlags(Unreal::FUNC_Native) || function->GetNumParms() != 1 ||
            function->GetParmsSize() != sizeof(Unreal::UObject*) || result->GetOffset_Internal() != 0)
        {
            return false;
        }
        Unreal::UObject* controller = nullptr;
        manager->ProcessEvent(function, &controller);
        auto* cached_pawn = object_field(manager, STR("Player_FP"));
        return controller && controller == expected_controller && (!cached_pawn || cached_pawn == expected_pawn);
    }

    [[nodiscard]] bool same_widget_player(Unreal::UObject* manager)
    {
        return same_widget_player(manager, scope.controller.Get(), scope.pawn.Get());
    }

    [[nodiscard]] bool same_actor_player(Unreal::UObject* actor)
    {
        auto* pawn = scope.pawn.Get();
        if (static_cast<Unreal::AActor*>(actor)->GetWorld() != scope.world.Get())
        {
            return false;
        }
        if (object_field(pawn, STR("EquipedItem")) == actor || object_field(pawn, STR("HeldObject")) == actor ||
            object_field(pawn, STR("OffhandEquipment")) == actor)
        {
            return true;
        }
        return object_field(actor, STR("Player_Ref")) == pawn &&
               (object_field(actor, STR("Instigator")) == pawn || object_field(actor, STR("Owner")) == pawn);
    }

    [[nodiscard]] bool active_scope()
    {
        if (scope.generation != generation.load(std::memory_order_acquire) || Clock::now() >= scope.expires ||
            !current_player(scope)) return false;
        if (resident_transport.scope.empty()) return true;
        return scope.host ? silverfish::native_host_resume::ordinary_active() :
            silverfish::native_guest_join::ordinary_visit_matches(static_cast<Unreal::UWorld*>(scope.world.Get()),
                resident_transport.session, resident_transport.visit, resident_transport.map, resident_transport.scope);
    }

    [[nodiscard]] Unreal::UObject* canonical_host_save()
    {
        auto* pawn = scope.pawn.Get();
        auto* instance = scope.instance.Get();
        auto* slot = exact_class(instance, instance_path) ? object_field(instance, STR("SaveSlot_Ref")) : nullptr;
        return live(slot) && exact_class(slot, save_path) && object_field(pawn, STR("Save")) == slot ? slot : nullptr;
    }

    [[nodiscard]] bool current_host_argument(std::int64_t address)
    {
        return address > 0 && scope.address == static_cast<std::uintptr_t>(address) && scope.host &&
               hooks_ready.load(std::memory_order_acquire) && active_scope();
    }

    struct TransportInventory
    {
        Unreal::UObject* save{};
        Unreal::FArrayProperty* backpack{};
        Unreal::UScriptStruct* item{};
        Unreal::FClassProperty* item_class{};
        Unreal::FIntProperty* ammo{};
        Unreal::UClass* transport_class{};
        Unreal::UObject* defaults{};
        void* record{};
        int index{-1};
        std::int32_t quantity{};
    };

    [[nodiscard]] bool item_struct(Unreal::FProperty* property, const Unreal::UScriptStruct* item)
    {
        const auto* structure = Unreal::CastField<Unreal::FStructProperty>(property);
        return structure && structure->GetArrayDim() == 1 && structure->GetStruct().Get() == item;
    }

    [[nodiscard]] std::string_view locate_transport(Unreal::UObject* save, TransportKind kind, const Guid& guid, TransportInventory& match)
    {
        if (!save)
        {
            return "canonical_host_save_required";
        }
        match.save = save;
        match.backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        const auto* backpack_row = match.backpack ? Unreal::CastField<Unreal::FStructProperty>(match.backpack->GetInner()) : nullptr;
        match.item = backpack_row ? backpack_row->GetStruct().Get() : nullptr;
        if (!match.item || match.item->GetPathName() != item_path || backpack_row->GetArrayDim() != 1 ||
            !equipment || !item_struct(equipment->GetInner(), match.item) ||
            !item_struct(helmet, match.item) || !item_struct(armor, match.item))
        {
            return "stock_backpack_schema_unavailable";
        }
        const GuidFields fields(match.item);
        match.item_class = field<Unreal::FClassProperty>(match.item, item_class_name);
        match.ammo = field<Unreal::FIntProperty>(match.item, item_ammo_name);
        auto* item_base = match.item_class ? match.item_class->GetMetaClass().Get() : nullptr;
        const bool stackable = stackable_transport(kind);
        const auto missing_schema = stackable ?
            stack_status(kind, "stock_stardust_stack_schema_unavailable", "stock_fruiting_stardust_stack_schema_unavailable") :
            "stock_single_cube_schema_unavailable";
        if (!fields.valid() || !item_base || !match.ammo) return missing_schema;

        match.transport_class = find<Unreal::UClass>(transport_artifact(kind).class_path);
        if (match.transport_class)
        {
            match.defaults = match.transport_class->GetClassDefaultObject().Get();
            auto* stacks = field<Unreal::FBoolProperty>(match.defaults, STR("Stacks"));
            auto* expected_ammo = field<Unreal::FIntProperty>(match.defaults, STR("Ammo"));
            if (!stacks || !expected_ammo || !match.transport_class->IsChildOf(item_base) ||
                stacks->GetPropertyValueInContainer(match.defaults) != stackable ||
                expected_ammo->GetPropertyValueInContainer(match.defaults) != (stackable ? 1 : -1))
                return missing_schema;
        }
        // A committed debit can leave the class unloaded on resume. Prove GUID
        // absence from every stock store before accepting that newer save.
        Unreal::FScriptArrayHelper backpack(match.backpack, match.backpack->ContainerPtrToValuePtr<void>(save));
        Unreal::FScriptArrayHelper loadout(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (backpack.Num() > inventory_limit || loadout.Num() > inventory_limit)
        {
            return "stock_inventory_size_out_of_range";
        }
        for (int index = 0; index < backpack.Num(); ++index)
        {
            auto* row = backpack.GetRawPtr(index);
            if (fields.read(row) != guid)
            {
                continue;
            }
            const auto ammo = match.ammo->GetPropertyValueInContainer(row);
            if (match.record || !match.transport_class || object_value(match.item_class, row) != match.transport_class ||
                (stackable ? ammo <= 0 : ammo != -1))
            {
                return "host_backpack_guid_conflict";
            }
            match.index = index;
            match.record = row;
            match.quantity = stackable ? ammo : 1;
        }
        for (int index = 0; index < loadout.Num(); ++index)
        {
            if (fields.read(loadout.GetRawPtr(index)) == guid)
            {
                return "host_equipment_guid_conflict";
            }
        }
        return fields.read(helmet->ContainerPtrToValuePtr<void>(save)) == guid ||
               fields.read(armor->ContainerPtrToValuePtr<void>(save)) == guid ? "host_equipment_guid_conflict" : "";
    }

    struct MatrixInventory
    {
        Unreal::UClass* type{};
        Unreal::UScriptStruct* row_type{};
        Unreal::FArrayProperty* backpack{};
        Unreal::FArrayProperty* equipment{};
        const void* row{};
        int backpack_index{-1};
        int equipped_index{-1};
    };

    [[nodiscard]] std::string_view bind_matrix_inventory(Unreal::UObject* save, MatrixInventory& inventory)
    {
        if (!save) return "canonical_host_save_required";
        auto* backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* structure = backpack ? Unreal::CastField<Unreal::FStructProperty>(backpack->GetInner()) : nullptr;
        auto* row_type = structure ? structure->GetStruct().Get() : nullptr;
        auto* matrix_class = find<Unreal::UClass>(teleport_cube.class_path);
        if (!row_type || row_type->GetPathName() != item_path || structure->GetArrayDim() != 1 ||
            !equipment || !item_struct(equipment->GetInner(), row_type) || !matrix_class)
            return "stock_matrix_inventory_schema_unavailable";

        inventory.type = matrix_class;
        inventory.row_type = row_type;
        inventory.backpack = backpack;
        inventory.equipment = equipment;
        return {};
    }

    [[nodiscard]] std::string_view locate_matrix(Unreal::UObject* save, const Guid& guid, MatrixInventory& inventory)
    {
        if (const auto error = bind_matrix_inventory(save, inventory); !error.empty()) return error;
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        auto* item_class = field<Unreal::FClassProperty>(inventory.row_type, item_class_name);
        const GuidFields fields(inventory.row_type);
        if (!item_class || !item_struct(helmet, inventory.row_type) || !item_struct(armor, inventory.row_type) || !fields.valid())
            return "stock_matrix_inventory_schema_unavailable";

        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(save));
            if (rows.Num() > inventory_limit) return "stock_inventory_size_out_of_range";
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* row = rows.GetRawPtr(index);
                if (fields.read(row) != guid) continue;
                if (inventory.row || object_value(item_class, row) != inventory.type) return "host_matrix_guid_conflict";

                inventory.row = row;
                if (property == inventory.equipment) inventory.equipped_index = index;
                else inventory.backpack_index = index;
            }
        }
        if (fields.read(helmet->ContainerPtrToValuePtr<void>(save)) == guid ||
            fields.read(armor->ContainerPtrToValuePtr<void>(save)) == guid)
            return "host_matrix_guid_conflict";
        return {};
    }

    [[nodiscard]] std::string_view equipped_matrix_guid(Unreal::UObject* save, Unreal::UObject* actor, Guid& guid)
    {
        auto* pawn = scope.pawn.Get();
        if (!live(actor) || !exact_class(actor, teleport_cube.class_path) ||
            object_field(pawn, STR("EquipedItem")) != actor || object_field(actor, STR("Player_Ref")) != pawn ||
            object_field(actor, STR("Owner")) != pawn || object_field(actor, STR("Instigator")) != pawn ||
            static_cast<Unreal::AActor*>(actor)->GetWorld() != scope.world.Get())
            return "stock_equipped_matrix_required";

        MatrixInventory inventory;
        if (const auto error = bind_matrix_inventory(save, inventory); !error.empty()) return error;
        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        const auto index = selected ? selected->GetPropertyValueInContainer(save) : -1;
        Unreal::FScriptArrayHelper equipment(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(save));
        if (index < 0 || index >= equipment.Num() || equipment.Num() > inventory_limit)
            return "stock_equipped_matrix_required";

        const GuidFields fields(inventory.row_type);
        auto* item_class = field<Unreal::FClassProperty>(inventory.row_type, item_class_name);
        const auto* row = equipment.GetRawPtr(index);
        if (!fields.valid() || !item_class || object_value(item_class, row) != actor->GetClassPrivate())
            return "stock_equipped_matrix_required";
        guid = fields.read(row);
        if (guid == Guid{}) return "owned_equipped_matrix_guid_required";

        MatrixInventory unique;
        if (const auto error = locate_matrix(save, guid, unique); !error.empty()) return error;
        return unique.row == row && unique.equipped_index == index ? "" : "owned_equipped_matrix_guid_required";
    }

    [[nodiscard]] bool exact_backpack_panel(Unreal::UObject* panel, Unreal::UObject* manager)
    {
        auto* index = exact_class(panel, panel_path) ? field<Unreal::FIntProperty>(panel, STR("InventoryIndex")) : nullptr;
        return index && index->GetPropertyValueInContainer(panel) == 0 &&
               object_field(panel, STR("Target")) == scope.instance.Get() && object_field(panel, STR("ItemManager")) == manager;
    }

    [[nodiscard]] bool array_has_widget(Unreal::UObject* owner, const Unreal::TCHAR* name, Unreal::UObject* widget,
                                        bool top_only)
    {
        auto* array = field<Unreal::FArrayProperty>(owner, name);
        auto* element = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        if (!element || element->GetArrayDim() != 1 || !live(widget)) return false;
        Unreal::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(owner));
        if (rows.Num() < 1 || rows.Num() > inventory_limit) return false;
        for (int index = top_only ? rows.Num() - 1 : 0; index < rows.Num(); ++index)
        {
            if (object_value(element, rows.GetRawPtr(index)) == widget) return true;
        }
        return false;
    }

    [[nodiscard]] bool exact_drop_screen(Unreal::UObject* manager, Unreal::UObject* screen, Unreal::UObject* panel,
                                         bool top_only = true)
    {
        auto* floor = object_field(screen, STR("FloorPanel"));
        return live(manager) && exact_class(manager, manager_path) && live(screen) &&
               exact_class(screen, inventory_screen_path) && live(panel) && exact_backpack_panel(panel, manager) &&
               live(floor) && exact_class(floor, panel_path) && floor != panel &&
               object_field(manager, STR("ParentScreen")) == screen && object_field(screen, STR("ItemManager")) == manager &&
               object_field(screen, STR("BackpackPanel")) == panel && object_field(manager, STR("DropLocation")) == floor &&
               array_has_widget(scope.controller.Get(), STR("MenuStack"), screen, top_only) &&
               same_widget_player(manager) && same_widget_player(screen) && same_widget_player(panel);
    }

    [[nodiscard]] Unreal::UObject* top_stock_menu(Unreal::UObject* controller)
    {
        auto* menus = field<Unreal::FArrayProperty>(controller, STR("MenuStack"));
        auto* element = menus ? Unreal::CastField<Unreal::FObjectProperty>(menus->GetInner()) : nullptr;
        if (!element || element->GetArrayDim() != 1) return nullptr;
        Unreal::FScriptArrayHelper stack(menus, menus->ContainerPtrToValuePtr<void>(controller));
        return stack.Num() > 0 && stack.Num() <= inventory_limit ? object_value(element, stack.GetRawPtr(stack.Num() - 1))
                                                               : nullptr;
    }

    [[nodiscard]] Unreal::UObject* top_stock_menu()
    {
        return top_stock_menu(scope.controller.Get());
    }

    bool stash_seat()
    {
        return !scope.host && Clock::now() < scope.expires &&
               scope.generation == generation.load(std::memory_order_acquire) && current_player(scope);
    }

    Unreal::FArrayProperty* stash_rows(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* array = field<Unreal::FArrayProperty>(object, name);
        auto* rows = array ? Unreal::CastField<Unreal::FStructProperty>(array->GetInner()) : nullptr;
        auto* structure = rows ? rows->GetStruct().Get() : nullptr;
        return structure && structure->GetPathName() == item_path ? array : nullptr;
    }

    constexpr std::array shop_arrays{STR("StockInventory"), STR("FiniteInventory"), STR("BuyBackInventory")};

    void restore_preview(Unreal::UObject* actor, const Unreal::TCHAR* name, Unreal::UObject* backup)
    {
        if (!backup) return;
        auto* from = stash_rows(backup, STR("PlayerBackpack"));
        auto* to = stash_rows(actor, name);
        if (from && to)
            to->CopyCompleteValue(to->ContainerPtrToValuePtr<void>(actor), from->ContainerPtrToValuePtr<void>(backup));
        backup->ClearRootSet();
    }

    void clear_stash_screen()
    {
        auto* actor = stash_screen.actor.Get();
        restore_preview(actor, STR("Inventory"), stash_screen.backup.Get());
        for (std::size_t i = 0; i < shop_arrays.size(); ++i)
            restore_preview(actor, shop_arrays[i], stash_screen.shop_backups[i].Get());
        stash_screen = {};
    }

    bool enroll_stash_screen(std::uintptr_t address, bool ready, bool merchant)
    {
        auto* screen = top_stock_menu();
        if (reinterpret_cast<std::uintptr_t>(screen) != address ||
            !exact_class(screen, merchant ? shop_screen_path : stash_screen_path) ||
            !stash_seat() || !same_widget_player(screen)) return false;
        const auto current = scope.generation;
        if (stash_screen.screen.Get() == screen && stash_screen.generation == current)
        {
            stash_screen.accepting = ready;
            return true;
        }

        auto* manager = object_field(screen, STR("ItemManager"));
        auto* backpack = object_field(screen, STR("BackpackPanel"));
        auto* storage = object_field(screen, merchant ? STR("ShopPanel") : STR("StashPanel"));
        auto* actor = object_field(screen, merchant ? STR("Shop") : STR("Stash"));
        auto* actor_class = find<Unreal::UClass>(merchant ? shop_actor_path : stash_actor_path);
        auto* stash_index = exact_class(storage, panel_path) ? field<Unreal::FIntProperty>(storage, STR("InventoryIndex")) : nullptr;
        const bool stock_panel = merchant ? exact_class(storage, shop_panel_path)
                                          : stash_index && stash_index->GetPropertyValueInContainer(storage) == 0;
        if (!live(actor) || !actor_class || !actor->IsA(actor_class) || static_cast<Unreal::AActor*>(actor)->GetWorld() != scope.world.Get() ||
            !exact_class(manager, manager_path) || !same_widget_player(manager) || !exact_backpack_panel(backpack, manager) ||
            !stock_panel ||
            object_field(storage, STR("Target")) != actor || object_field(storage, STR("ItemManager")) != manager ||
            object_field(manager, STR("ParentScreen")) != screen) return false;
        clear_stash_screen();
        stash_screen = {screen, actor, manager, backpack, storage, current, ready};
        stash_screen.merchant = merchant;
        return true;
    }

    template<bool Merchant>
    int lua_set_stash_screen(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw() && hooks_ready.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_bool(2))
        {
            const auto address = lua.get_integer();
            const auto ready = lua.get_bool();
            accepted = address > 0 && enroll_stash_screen(static_cast<std::uintptr_t>(address), ready, Merchant);
        }
        lua.set_bool(accepted);
        return 1;
    }

    int lua_take_stash_move(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1) || stash_screen.item == Guid{})
            return 0;
        const auto address = lua.get_integer();
        auto* screen = stash_screen.screen.Get();
        if (address <= 0 || reinterpret_cast<std::uintptr_t>(screen) != static_cast<std::uintptr_t>(address) ||
            stash_screen.generation != scope.generation || !stash_seat() || top_stock_menu() != screen)
            return 0;
        const auto guid = format_guid(stash_screen.item);
        lua.set_string(std::string_view{guid.data(), guid.size()});
        lua.set_bool(stash_screen.deposit);
        lua.set_integer(stash_screen.value);
        lua.set_integer(stash_screen.quantity);
        const auto before = std::exchange(stash_screen.reorder_before, std::nullopt);
        const auto expected = std::exchange(stash_screen.split_expected, 0);
        stash_screen.item = {};
        stash_screen.quantity = 0;
        if (expected)
        {
            lua.set_nil();
            lua.set_integer(expected);
            return 6;
        }
        if (before)
        {
            if (*before == Guid{}) lua.set_string("-");
            else
            {
                const auto anchor = format_guid(*before);
                lua.set_string(std::string_view{anchor.data(), anchor.size()});
            }
            return 5;
        }
        return 4;
    }

    int lua_take_shop_unload(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            !stash_screen.merchant || !stash_screen.unload) return 0;
        const auto address = lua.get_integer();
        auto* screen = stash_screen.screen.Get();
        if (address <= 0 || reinterpret_cast<std::uintptr_t>(screen) != static_cast<std::uintptr_t>(address) ||
            stash_screen.generation != scope.generation || !stash_seat() || top_stock_menu() != screen) return 0;
        const auto selected = *std::exchange(stash_screen.unload, std::nullopt);
        const auto guid = format_guid(selected.guid);
        lua.set_string({guid.data(), guid.size()});
        lua.set_integer(selected.rounds);
        return 2;
    }

    bool local_preview(Unreal::UObject* candidate)
    {
        auto* outer = candidate ? candidate->GetOuterPrivate() : nullptr;
        return outer && outer->GetPathName() == STR("/Engine/Transient") && candidate != canonical_host_save();
    }

    int lua_replace_stash_preview(const Lua& lua)
    {
        const auto refuse = [&] { lua.set_bool(false); return 1; };
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_integer(2) || !lua.is_integer(3) || stash_screen.merchant || !stash_seat()) return refuse();
        const auto screen = lua.get_integer();
        const auto rows = lua.get_integer();
        const auto original = lua.get_integer();
        if (screen <= 0 || rows <= 0 || original < 0 ||
            reinterpret_cast<std::uintptr_t>(stash_screen.screen.Get()) != static_cast<std::uintptr_t>(screen) ||
            stash_screen.generation != scope.generation || top_stock_menu() != stash_screen.screen.Get()) return refuse();
        auto* actor = stash_screen.actor.Get();
        auto* source = find_object(static_cast<std::uintptr_t>(rows), save_path);
        auto* backup = original > 0 ? find_object(static_cast<std::uintptr_t>(original), save_path) : stash_screen.backup.Get();
        if (!local_preview(source) || !local_preview(backup) || source == backup ||
            (original > 0 && (stash_screen.backup.Get() || backup->IsRootSet()))) return refuse();
        auto* inventory = stash_rows(actor, STR("Inventory"));
        auto* from = stash_rows(source, STR("PlayerBackpack"));
        auto* saved = stash_rows(backup, STR("PlayerBackpack"));
        if (!inventory || !from || !saved) return refuse();
        auto* destination = inventory->ContainerPtrToValuePtr<void>(actor);
        const auto* available = from->ContainerPtrToValuePtr<void>(source);
        Unreal::FScriptArrayHelper count(from, available);
        if (count.Num() < 0 || count.Num() > inventory_limit) return refuse();
        if (original > 0)
        {
            // Retain the exact stock rows while the menu owns the displayed copy.
            saved->CopyCompleteValue(saved->ContainerPtrToValuePtr<void>(backup), destination);
            backup->SetRootSet();
            stash_screen.backup = backup;
        }
        inventory->CopyCompleteValue(destination, available);
        lua.set_bool(true);
        return 1;
    }

    bool current_shop_screen(Unreal::UObject* screen)
    {
        return screen && stash_screen.merchant && stash_seat() && stash_screen.screen.Get() == screen &&
            stash_screen.generation == scope.generation && top_stock_menu() == screen;
    }

    bool replace_shop_preview(Unreal::UObject* screen, const std::array<Unreal::UObject*, 3>& sources,
                              const std::array<Unreal::UObject*, 3>& backups)
    {
        if (!current_shop_screen(screen)) return false;
        auto* actor = stash_screen.actor.Get();
        struct Projection
        {
            Unreal::UObject* backup{};
            Unreal::FArrayProperty* target{};
            Unreal::FArrayProperty* copy{};
            const void* contents{};
            bool fresh{};
        };
        std::array<Projection, shop_arrays.size()> projections;
        for (std::size_t i = 0; i < projections.size(); ++i)
        {
            auto* source = sources[i];
            const bool fresh = backups[i] != nullptr;
            auto* backup = fresh ? backups[i] : stash_screen.shop_backups[i].Get();
            if (!exact_class(source, save_path) || !exact_class(backup, save_path) ||
                !local_preview(source) || !local_preview(backup) ||
                std::ranges::find(sources, backup) != sources.end() ||
                (fresh && (stash_screen.shop_backups[i].Get() || backup->IsRootSet())) ||
                std::ranges::any_of(projections, [&](const Projection& existing) { return existing.backup == backup; }))
                return false;
            auto* source_rows = stash_rows(source, STR("PlayerBackpack"));
            auto* target_rows = stash_rows(actor, shop_arrays[i]);
            auto* backup_rows = stash_rows(backup, STR("PlayerBackpack"));
            if (!source_rows || !target_rows || !backup_rows) return false;
            const auto* contents = source_rows->ContainerPtrToValuePtr<void>(source);
            Unreal::FScriptArrayHelper count(source_rows, contents);
            if (count.Num() < 0 || count.Num() > inventory_limit) return false;
            projections[i] = {backup, target_rows, backup_rows, contents, fresh};
        }
        for (std::size_t i = 0; i < projections.size(); ++i)
        {
            const auto& row = projections[i];
            auto* destination = row.target->ContainerPtrToValuePtr<void>(actor);
            if (row.fresh)
            {
                row.copy->CopyCompleteValue(row.copy->ContainerPtrToValuePtr<void>(row.backup), destination);
                row.backup->SetRootSet();
                stash_screen.shop_backups[i] = row.backup;
            }
            row.target->CopyCompleteValue(destination, row.contents);
        }
        return true;
    }

    int lua_replace_shop_preview(const Lua& lua)
    {
        const auto refuse = [&] { lua.set_bool(false); return 1; };
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 7 || !lua.is_integer(1) ||
            !stash_screen.merchant || !stash_seat()) return refuse();
        const auto screen = lua.get_integer();
        if (screen <= 0 || reinterpret_cast<std::uintptr_t>(stash_screen.screen.Get()) != static_cast<std::uintptr_t>(screen) ||
            stash_screen.generation != scope.generation || top_stock_menu() != stash_screen.screen.Get()) return refuse();
        std::array<std::uintptr_t, shop_arrays.size() * 2> addresses{};
        std::array<Unreal::UObject*, addresses.size()> objects{};
        std::size_t remaining{};
        for (std::size_t i = 0; i < addresses.size(); ++i)
        {
            if (!lua.is_integer(1)) return refuse();
            const auto address = lua.get_integer();
            if (address < 0 || (address == 0 && i % 2 == 0)) return refuse();
            if (!address) continue;
            const auto key = static_cast<std::uintptr_t>(address);
            if (std::ranges::find(addresses, key) != addresses.end()) return refuse();
            addresses[i] = key;
            ++remaining;
        }
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            const auto found = std::ranges::find(addresses, reinterpret_cast<std::uintptr_t>(object));
            if (found != addresses.end() && live(object) && exact_class(object, save_path))
            {
                objects[static_cast<std::size_t>(found - addresses.begin())] = object;
                if (--remaining == 0) return RC::LoopAction::Break;
            }
            return RC::LoopAction::Continue;
        });
        if (remaining) return refuse();

        std::array<Unreal::UObject*, shop_arrays.size()> sources{}, backups{};
        for (std::size_t i = 0; i < sources.size(); ++i)
        {
            sources[i] = objects[i * 2];
            backups[i] = objects[i * 2 + 1];
        }
        lua.set_bool(replace_shop_preview(stash_screen.screen.Get(), sources, backups));
        return 1;
    }

    int lua_clear_stash(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw()) clear_stash_screen();
        return 0;
    }

    [[nodiscard]] bool qualified_drop_seat(bool host)
    {
        return (!host || host_drop_enabled()) && scope.host == host &&
               scope.generation == generation.load(std::memory_order_acquire) && current_player(scope) &&
               silverfish::native_guest_drop_maps::stock_map(static_cast<Unreal::UWorld*>(scope.world.Get()), false);
    }

    [[nodiscard]] bool host_drop_scope_matches(Unreal::UObject* save)
    {
        return live(save) && host_drop_scope.save.Get() == save && host_drop_scope.pawn.Get() == scope.pawn.Get() &&
               host_drop_scope.world.Get() == scope.world.Get() && host_drop_scope.generation == scope.generation;
    }

    [[nodiscard]] bool drop_epoch_valid(std::string_view epoch)
    {
        return epoch.size() == host_drop_scope.epoch.size() &&
               std::ranges::all_of(epoch, [](char digit) {
                   return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
               });
    }

    [[nodiscard]] bool drop_argument(std::int64_t pawn, std::string_view epoch, bool host)
    {
        return drop_epoch_valid(epoch) && std::ranges::equal(epoch, host_drop_scope.epoch) &&
               pawn > 0 && scope.address == static_cast<std::uintptr_t>(pawn) &&
               hooks_ready.load(std::memory_order_acquire) && qualified_drop_seat(host) && Clock::now() < scope.expires &&
               host_drop_scope_matches(canonical_host_save()) &&
               Clock::now() < host_drop_scope.expires;
    }

    [[nodiscard]] const void* exact_canonical_drop_row(Unreal::UObject* save, const ItemView& card,
                                                const Guid& guid, std::int32_t saved_ammo, Unreal::UObject* item_class,
                                                std::optional<int> equipped_index = {}, bool require_droppable = true)
    {
        auto* backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* count_field = field<Unreal::FIntProperty>(card.structure, item_ammo_name);
        auto* class_field = field<Unreal::FClassProperty>(card.structure, item_class_name);
        auto* never_drop = field<Unreal::FBoolProperty>(card.structure, item_never_drop_name);
        const GuidFields fields(card.structure);
        if (!backpack || !equipment || !item_struct(backpack->GetInner(), card.structure) ||
            !item_struct(equipment->GetInner(), card.structure) || !item_struct(armor, card.structure) ||
            !item_struct(helmet, card.structure) || !fields.valid() || !count_field || !class_field || !never_drop ||
            (require_droppable && never_drop->GetPropertyValueInContainer(card.value)))
            return nullptr;

        Unreal::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        Unreal::FScriptArrayHelper loadout(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (pack.Num() < 0 || pack.Num() > inventory_limit || loadout.Num() < 0 || loadout.Num() > inventory_limit)
            return nullptr;

        const auto source = equipped_index.value_or(-1);
        const bool quick_slot = source >= 0 && source < 8;
        const void* found{};
        const auto matches = [&](const void* row) {
            return object_value(class_field, row) == item_class &&
                count_field->GetPropertyValueInContainer(row) == saved_ammo &&
                (!require_droppable || !never_drop->GetPropertyValueInContainer(row));
        };
        const auto verify_rows = [&](Unreal::FScriptArrayHelper& rows, bool equipped) {
            for (int index = 0; index < rows.Num(); ++index)
            {
                const auto* row = rows.GetRawPtr(index);
                if (fields.read(row) != guid) continue;
                if (found || (equipped ? !quick_slot || index != source : source != -1) || !matches(row))
                    return false;
                found = row;
            }
            return true;
        };
        if (!verify_rows(pack, false) || !verify_rows(loadout, true)) return nullptr;
        const auto* body = armor->ContainerPtrToValuePtr<void>(save);
        const auto* head = helmet->ContainerPtrToValuePtr<void>(save);
        if (source == 8) return !found && fields.read(head) == guid && fields.read(body) != guid && matches(head) ? head : nullptr;
        if (source == 9) return !found && fields.read(body) == guid && fields.read(head) != guid && matches(body) ? body : nullptr;
        return fields.read(body) != guid && fields.read(head) != guid ? found : nullptr;
    }

    [[nodiscard]] Unreal::UFunction* stock_no_args(Unreal::UObject* object, const Unreal::FName& name);
    std::optional<bool> stock_use_is_quest_objective(Unreal::UObject* save, Unreal::FMapProperty* map, Unreal::UClass* item);

    [[nodiscard]] std::optional<int> stock_equipment_source_slot(Unreal::UObject* manager, Unreal::UObject* screen,
        Unreal::UObject* slot, Unreal::UObject* controller, Unreal::UObject* pawn, Unreal::UObject* instance)
    {
        if (!exact_class(slot, equipment_slot_path) || !same_widget_player(slot, controller, pawn) ||
            object_field(slot, STR("ItemManager")) != manager || !array_has_widget(manager, STR("EquipSlots"), slot, false))
            return {};
        auto* index = field<Unreal::FIntProperty>(slot, STR("ItemIndex"));
        auto* inventory = field<Unreal::FIntProperty>(slot, STR("InventoryIndex"));
        if (!inventory || !index) return {};
        const auto value = index->GetPropertyValueInContainer(slot);
        const auto kind = inventory->GetPropertyValueInContainer(slot);
        auto* target = object_field(slot, STR("Target"));
        if (kind == 0 && target == pawn && value >= 0 && value < 8) return value;
        if (kind != 1 || !screen || !instance || target != instance) return {};
        if (value == 0 && object_field(screen, STR("ItemSlot_H")) == slot) return 8;
        if (value == 1 && object_field(screen, STR("ItemSlot_B")) == slot) return 9;
        return {};
    }

    [[nodiscard]] std::optional<int> drop_equipment_index(Unreal::UObject* manager, Unreal::UObject* slot)
    {
        return stock_equipment_source_slot(manager, nullptr, slot, scope.controller.Get(), scope.pawn.Get(), nullptr);
    }

    [[nodiscard]] std::optional<int> unequip_source_slot(Unreal::UObject* manager, Unreal::UObject* screen, Unreal::UObject* slot)
    {
        return stock_equipment_source_slot(manager, screen, slot, scope.controller.Get(), scope.pawn.Get(),
            object_field(scope.world.Get(), STR("OwningGameInstance")));
    }

    [[nodiscard]] std::optional<int> unequip_worn_slot(Unreal::UObject* manager, Unreal::UObject* screen, Unreal::UObject* slot)
    {
        const auto index = unequip_source_slot(manager, screen, slot);
        return index && *index >= 8 ? index : std::nullopt;
    }

    [[nodiscard]] std::optional<int> worn_destination(Unreal::UObject* item_class)
    {
        auto* type = Unreal::Cast<Unreal::UClass>(item_class);
        if (!type) return {};
        const auto inherits = [&](const auto* path) {
            auto* base = find<Unreal::UClass>(path);
            return base && type != base && type->IsChildOf(base);
        };
        if (inherits(STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C"))) return 8;
        if (inherits(STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C"))) return 9;
        return {};
    }

    Unreal::UObject* selected_unequip_actor(Unreal::UObject* save, Unreal::UObject* item_class, int slot)
    {
        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (slot >= 8 || !selected || selected->GetPropertyValueInContainer(save) != slot) return nullptr;
        auto* actor = object_field(scope.pawn.Get(), STR("EquipedItem"));
        return live(actor) && actor->GetClassPrivate() == item_class ? actor : nullptr;
    }

    [[nodiscard]] bool pack_equipment_drop(Unreal::UObject* manager, Unreal::UObject* pack, Unreal::UObject* slot,
                                           const Guid& guid, Unreal::UObject* item_class)
    {
        auto* insert = manager->GetClassPrivate()->GetFunctionByNameInChain(entries->insert_item);
        auto* widget = field<Unreal::FObjectProperty>(insert, STR("InventoryWidget"));
        auto* index = field<Unreal::FIntProperty>(insert, STR("Index"));
        const auto held = inventory_item(manager, STR("HeldItem"));
        const GuidFields fields(held.structure);
        if (!insert || insert->GetOuterPrivate() != manager->GetClassPrivate() || insert->GetNumParms() != 2 ||
            insert->GetReturnProperty() || insert->GetParmsSize() > 16 ||
            insert->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !widget || widget->GetOffset_Internal() != 0 || !index || index->GetOffset_Internal() != 8 ||
            !fields.valid() || fields.read(held.value) != guid || object_field(manager, STR("ActiveReturnLocation")) != slot ||
            object_value(field<Unreal::FClassProperty>(held.structure, item_class_name), held.value) != item_class)
            return false;
        alignas(void*) std::array<std::byte, 16> arguments{};
        widget->SetObjectPropertyValue(widget->ContainerPtrToValuePtr<void>(arguments.data()), pack);
        index->SetPropertyValueInContainer(arguments.data(), -1);
        manager->ProcessEvent(insert, arguments.data());
        const auto after = inventory_item(manager, STR("HeldItem"));
        return after.structure == held.structure &&
               !object_value(field<Unreal::FClassProperty>(after.structure, item_class_name), after.value);
    }

    void observe_host_split_cursor(Unreal::UObject* manager, Unreal::UFunction* function)
    {
        if (!qualified_drop_seat(true) || !exact_class(manager, manager_path) ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || function->GetNumParms() != 1 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        host_split_drag = {};
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* save = canonical_host_save();
        auto* splitting = field<Unreal::FBoolProperty>(manager, STR("IsSplittingStack"));
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        if (!exact_drop_screen(manager, screen, panel) || !host_drop_scope_matches(save) ||
            !splitting || !splitting->GetPropertyValueInContainer(manager) ||
            !exact_class(popup, split_popup_path) || !same_widget_player(popup)) return;
        auto* card = object_field(popup, STR("ItemCard"));
        if (!exact_class(card, card_path) || !same_widget_player(card) ||
            object_field(card, STR("ItemManager")) != manager ||
            !array_has_widget(panel, STR("Cards"), card, false)) return;

        // FinalSplitStack puts the new row on the cursor after reducing the original card.
        const auto source = card_item(card);
        const auto held = inventory_item(manager, STR("HeldItem"));
        const GuidFields fields(held.structure);
        auto* item_class = field<Unreal::FClassProperty>(held.structure, item_class_name);
        auto* units = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
        auto* count = field<Unreal::FIntProperty>(popup, STR("Count"));
        auto* type = object_value(item_class, held.value);
        auto stacks = silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(type));
        if (source.panel != panel || source.structure != held.structure || !fields.valid() || !units ||
            !count || !stacks.value_or(false) || object_value(item_class, source.value) != type) return;
        const auto source_guid = fields.read(source.value);
        const auto portion_guid = fields.read(held.value);
        const auto remaining = units->GetPropertyValueInContainer(source.value);
        const auto quantity = units->GetPropertyValueInContainer(held.value);
        if (source_guid == Guid{} || portion_guid == Guid{} || source_guid == portion_guid || remaining <= 0 ||
            quantity <= 0 || quantity > max_drop_ammo || count->GetPropertyValueInContainer(popup) != quantity ||
            !exact_canonical_drop_row(save, source, source_guid, remaining, type)) return;
        host_split_drag = {manager, save, portion_guid, quantity};
    }

    bool stage_host_split_drop(Unreal::UObject* save, const ItemView& held, const Guid& guid)
    {
        auto* backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* row = backpack ? Unreal::CastField<Unreal::FStructProperty>(backpack->GetInner()) : nullptr;
        const GuidFields fields(held.structure);
        if (!item_struct(row, held.structure) || !equipment || !item_struct(equipment->GetInner(), held.structure) ||
            !item_struct(armor, held.structure) || !item_struct(helmet, held.structure) || !fields.valid() ||
            fields.read(armor->ContainerPtrToValuePtr<void>(save)) == guid ||
            fields.read(helmet->ContainerPtrToValuePtr<void>(save)) == guid) return false;
        Unreal::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        Unreal::FScriptArrayHelper loadout(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        for (auto* items : {&pack, &loadout})
        {
            if (items->Num() < 0 || items->Num() >= inventory_limit) return false;
            for (int index = 0; index < items->Num(); ++index)
                if (fields.read(items->GetRawPtr(index)) == guid) return false;
        }
        // Using ReturnItem would pass through the stock AddItem auto-stack and
        // lose the split GUID. Stage the exact typed row for the normal drop debit.
        const auto index = pack.AddValue();
        auto* staged = pack.GetRawPtr(index);
        row->CopyCompleteValue(staged, held.value);
        if (row->Identical(staged, held.value)) return true;
        pack.RemoveValues(index, 1);
        return false;
    }

    void intercept_drag_drop(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function,
                             const void* parameters)
    {
        if (!parameters || !live(manager) || !exact_class(manager, manager_path) || !qualified_drop_seat(true) ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || function->GetNumParms() != 2 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* floor = object_field(screen, STR("FloorPanel"));
        auto* origin = object_field(manager, STR("ActiveReturnLocation"));
        const auto worn_index = unequip_worn_slot(manager, screen, origin);
        const auto equipped_index = worn_index ? worn_index : drop_equipment_index(manager, origin);
        if (!exact_drop_screen(manager, screen, panel) ||
            object_value(field<Unreal::FObjectProperty>(function, STR("InventoryWidget")), parameters) != floor) return;
        const bool tracked_split = host_split_drag.manager.Get() == manager &&
                                   host_split_drag.save.Get() == canonical_host_save();
        if (!tracked_split && origin != panel && !equipped_index) return;

        const auto held = inventory_item(manager, STR("HeldItem"));
        auto* item_class = object_value(field<Unreal::FClassProperty>(held.structure, item_class_name), held.value);
        const auto stacks = silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(item_class));
        if (!stacks) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        const auto now = Clock::now();
        auto* save = canonical_host_save();
        auto* allow = field<Unreal::FBoolProperty>(manager, STR("CanDropItems"));
        auto* dead = field<Unreal::FBoolProperty>(scope.pawn.Get(), STR("Dead"));
        const GuidFields fields(held.structure);
        auto* count_field = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
        auto* never_drop = field<Unreal::FBoolProperty>(held.structure, item_never_drop_name);
        auto* restore = manager->GetClassPrivate()->GetFunctionByNameInChain(Unreal::FName(STR("ReturnItem")));
        auto* clear = stock_no_args(manager, Unreal::FName(STR("ClearHeldItem")));
        auto* item = field<Unreal::FStructProperty>(restore, STR("Item"));
        auto* success = field<Unreal::FBoolProperty>(restore, STR("Success"));
        if (!host_drop_scope_matches(save) || now >= host_drop_scope.expires ||
            (host_drop_request && now < host_drop_request->expires) || host_drop_sequence >= max_drop_sequence ||
            !allow || !allow->GetPropertyValueInContainer(manager) || !dead || dead->GetPropertyValueInContainer(scope.pawn.Get()) ||
            !fields.valid() || !count_field || !never_drop || never_drop->GetPropertyValueInContainer(held.value) ||
            !clear) return;

        const Guid guid = fields.read(held.value);
        const auto saved_ammo = count_field->GetPropertyValueInContainer(held.value);
        if (guid == Guid{} || (*stacks && (saved_ammo < 1 || saved_ammo > max_drop_ammo))) return;
        if (tracked_split && *stacks && guid == host_split_drag.portion && saved_ammo == host_split_drag.quantity)
        {
            auto* instance = scope.instance.Get();
            auto* recalculate = stock_no_args(instance, Unreal::FName(STR("Calc_CarryWeight")));
            if (!recalculate || !stage_host_split_drop(save, held, guid)) return;
            manager->ProcessEvent(clear, nullptr);
            instance->ProcessEvent(recalculate, nullptr);
            host_drop_request = HostDropRequest{guid, saved_ammo, ++host_drop_sequence, false, now + request_lease,
                                               manager, screen, panel, "split_drag_to_floor"};
            return;
        }
        if ((origin != panel && !equipped_index) || !restore || restore->GetOuterPrivate() != manager->GetClassPrivate() ||
            restore->GetNumParms() != 2 || restore->GetReturnProperty() || restore->GetParmsSize() > 96 ||
            restore->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !item_struct(item, held.structure) || item->GetOffset_Internal() != 0 || item->GetSize() != 0x50 ||
            !success || success->GetOffset_Internal() != 0x50) return;
        if (equipped_index && !*stacks && pack_equipment_drop(manager, panel, origin, guid, item_class))
        {
            if (exact_canonical_drop_row(save, held, guid, saved_ammo, item_class))
                host_drop_request = HostDropRequest{guid, 1, ++host_drop_sequence, false,
                    now + request_lease, manager, screen, panel, "equipped_drag_to_floor"};
            return;
        }
        if (equipped_index) return;
        // Stock drag has already taken the item from the backpack. Restore that
        // stock row before the coordinator captures and debits its exact GUID.
        alignas(std::max_align_t) std::array<std::byte, 96> arguments{};
        item->InitializeValue(arguments.data());
        item->CopyCompleteValue(arguments.data(), held.value);
        manager->ProcessEvent(restore, arguments.data());
        const bool returned = success->GetPropertyValueInContainer(arguments.data());
        const ItemView original{held.artifact, held.structure, arguments.data()};
        const bool exact_return = returned && exact_canonical_drop_row(save, original, guid, saved_ammo, item_class);
        item->DestroyValue(arguments.data());
        if (!returned) return;
        manager->ProcessEvent(clear, nullptr);
        if (!exact_return) return;
        host_drop_request = HostDropRequest{guid, *stacks ? saved_ammo : 1, ++host_drop_sequence, false,
                                           now + request_lease, manager, screen, panel, "drag_to_floor"};
    }

    constexpr std::string_view missing_contact_use = "use-missing-contact-package";
    constexpr auto confirmation_path = STR("/Game/Classes/GUI/New/ConfirmationScreen.ConfirmationScreen_C");

    std::optional<bool> stock_use_is_quest_objective(Unreal::UObject* save, Unreal::FMapProperty* map, Unreal::UClass* item);
    bool start_stock_cursor(Unreal::UObject* manager, const ItemView& selected, bool partial = false);
    void clear_stash_cursor(Unreal::UObject* manager);

    // Return true if handling must stop here, either for the stock confirmation
    // or because the current stock quest state could not be verified.
    bool show_missing_contact_confirmation(Unreal::UObject* manager, Unreal::UObject* save, const ItemView& item,
                                           Unreal::UClass* type, const Guid& guid, bool held)
    {
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* important = field<Unreal::FBoolProperty>(defaults, STR("Important"));
        if (!category || category->GetPropertyValueInContainer(defaults) != 1 || !important ||
            !important->GetPropertyValueInContainer(defaults)) return true;
        const auto matched = stock_use_is_quest_objective(save, field<Unreal::FMapProperty>(save, STR("ActiveQuests")), type);
        if (!matched) return true;
        if (!*matched) return false;
        auto* use = stock_no_args(manager, entries->use_held);
        if (!use || (!held && !start_stock_cursor(manager, item, true))) return true;
        if (!held)
        {
            guest_use_cursor = {manager, {}, guid, item.panel};
            if (auto* close = stock_no_args(manager, Unreal::FName{STR("CloseContextMenu")}))
                manager->ProcessEvent(close, nullptr);
        }
        // The exact stock quest classifier will open the game's warning.
        // The cursor is a copy and the confirm and cancel handlers consume it.
        opening_package_confirmation = manager;
        manager->ProcessEvent(use, nullptr);
        opening_package_confirmation = nullptr;
        auto* modal = top_stock_menu();
        if (exact_class(modal, confirmation_path)) guest_use_cursor.confirmation = modal;
        else clear_stash_cursor(manager);
        return true;
    }

    [[nodiscard]] std::string_view stock_backpack_use(Unreal::UObject* item_class)
    {
        if (!item_class) return {};
        const auto path = item_class->GetPathName();
        if (path == STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C")) return "use-bandage";
        if (path == STR("/Game/Classes/Items/Random_GearBag_Starter.Random_GearBag_Starter_C") ||
            path == STR("/Game/Classes/Items/HyperRandom_GearBag_Starter.HyperRandom_GearBag_Starter_C"))
            return "use-starter-bag";
        if (silverfish::native_guest_consumable::qualifies_mail_package(Unreal::Cast<Unreal::UClass>(item_class)))
            return "use-mail-package";
        if (silverfish::native_guest_consumable::qualifies_missing_contact_package(Unreal::Cast<Unreal::UClass>(item_class)))
            return missing_contact_use;
        if (silverfish::native_guest_consumable::qualifies_stock_container(Unreal::Cast<Unreal::UClass>(item_class)))
            return "use-stock-container";
        for (const auto& consumable : silverfish::native_guest_consumable::consumables)
            if (path == consumable.path) return consumable.entry;
        return silverfish::native_guest_consumable::qualifies_personal_consumable(Unreal::Cast<Unreal::UClass>(item_class))
            ? personal_use : std::string_view{};
    }

    void intercept_backpack_sort(Iteration& iteration, Unreal::UObject* instance, Unreal::UFunction* function)
    {
        if (instance != scope.instance.Get() || !qualified_drop_seat(false) || !exact_class(instance, instance_path) ||
            function->GetOuterPrivate() != instance->GetClassPrivate() || function->GetNumParms() != 1 ||
            function->GetParmsSize() != 1 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        auto* kind = field<Unreal::FByteProperty>(function, STR("SortType"));
        if (!kind || kind->GetOffset_Internal() != 0 || !kind->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            kind->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm)) return;
        if (!host_drop_scope_matches(canonical_host_save())) return;
        // The widget can request auto-sort while it is still being constructed.
        if (host_drop_scope.stock_inventory) iteration.PreventOriginalFunctionCall();
        auto* screen = top_stock_menu();
        auto* manager = object_field(screen, STR("ItemManager"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        if (!exact_drop_screen(manager, screen, panel)) return;

        iteration.PreventOriginalFunctionCall();
        const auto now = Clock::now();
        auto* dead = field<Unreal::FBoolProperty>(scope.pawn.Get(), STR("Dead"));
        const auto held = inventory_item(manager, STR("HeldItem"));
        auto* held_class = field<Unreal::FClassProperty>(held.structure, item_class_name);
        if (!iteration.OriginalFunctionCallPrevented() || now >= host_drop_scope.expires ||
            (host_drop_request && now < host_drop_request->expires) || host_drop_sequence >= max_drop_sequence ||
            !dead || dead->GetPropertyValueInContainer(scope.pawn.Get()) || !held_class ||
            object_value(held_class, held.value)) return;
        // The cooked GameInstance uses its category sort for every SortType.
        host_drop_request = HostDropRequest{{}, 0, ++host_drop_sequence, false, now + request_lease,
                                            manager, screen, panel, "sort"};
    }

    void intercept_backpack_split(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function,
                                  const void* parameters)
    {
        if (!qualified_drop_seat(scope.host) || !exact_class(manager, manager_path) ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* save = canonical_host_save();
        if (!exact_drop_screen(manager, screen, panel) || !host_drop_scope_matches(save)) return;

        if (function->GetNamePrivate() == entries->position_split)
        {
            std::array<char, 2> flag{};
            std::size_t size{};
            if (function->GetNumParms() == 0 &&
                getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_HEADLESS") == 0 &&
                size == flag.size() && flag[0] == '1') iteration.PreventOriginalFunctionCall();
            return;
        }

        if (scope.host) return;
        auto* amount = field<Unreal::FIntProperty>(function, STR("AmountToTake"));
        if (function->GetNumParms() != 1 || function->GetParmsSize() != sizeof(std::int32_t) || !amount ||
            amount->GetOffset_Internal() != 0 || !amount->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            amount->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm)) return;
        iteration.PreventOriginalFunctionCall();
        const auto now = Clock::now();
        auto* dead = field<Unreal::FBoolProperty>(scope.pawn.Get(), STR("Dead"));
        auto* splitting = field<Unreal::FBoolProperty>(manager, STR("IsSplittingStack"));
        const auto held = inventory_item(manager, STR("HeldItem"));
        auto* held_class = field<Unreal::FClassProperty>(held.structure, item_class_name);
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        if (!iteration.OriginalFunctionCallPrevented() || !parameters || now >= host_drop_scope.expires ||
            (host_drop_request && now < host_drop_request->expires) || host_drop_sequence >= max_drop_sequence ||
            !dead || dead->GetPropertyValueInContainer(scope.pawn.Get()) || !splitting ||
            !splitting->GetPropertyValueInContainer(manager) || !held_class || object_value(held_class, held.value) ||
            !exact_class(popup, split_popup_path) || !same_widget_player(popup)) return;

        const auto take = amount->GetPropertyValueInContainer(parameters);
        auto* count = field<Unreal::FIntProperty>(popup, STR("Count"));
        auto* card = object_field(popup, STR("ItemCard"));
        if (take < 1 || !count || count->GetPropertyValueInContainer(popup) != take ||
            !exact_class(card, card_path) || !same_widget_player(card) ||
            object_field(card, STR("ItemManager")) != manager || !array_has_widget(panel, STR("Cards"), card, false)) return;
        const auto candidate = card_item(card);
        const GuidFields fields(candidate.structure);
        auto* units = field<Unreal::FIntProperty>(candidate.structure, item_ammo_name);
        auto* type = object_value(field<Unreal::FClassProperty>(candidate.structure, item_class_name), candidate.value);
        if (candidate.panel != panel || !fields.valid() || !units || !type) return;
        if (!silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(type)).value_or(false)) return;
        const auto guid = fields.read(candidate.value);
        const auto expected = units->GetPropertyValueInContainer(candidate.value);
        if (guid == Guid{} || take >= expected || !exact_canonical_drop_row(save, candidate, guid, expected, type)) return;
        host_drop_request = HostDropRequest{guid, take, ++host_drop_sequence, false, now + request_lease,
                                            manager, screen, panel, "split", expected};
    }

    void intercept_backpack_action(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function,
                                   bool from_menu, std::string_view action = {}, std::optional<int> target_slot = {})
    {
        if (function->GetNumParms() != (target_slot ? 1 : 0) || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !live(manager) || !exact_class(manager, manager_path) ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || !qualified_drop_seat(scope.host)) return;

        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        if (!exact_drop_screen(manager, screen, panel)) return;

        auto* save = canonical_host_save();
        const auto now = Clock::now();
        const bool matches = host_drop_scope_matches(save);
        const bool bound = matches && now < host_drop_scope.expires;
        // A guest scope always routes drops through the host, including a
        // refused card. No stock mutation may proceed on the projected save.
        if (!scope.host)
        {
            if (!matches) return;
            iteration.PreventOriginalFunctionCall();
            if (!iteration.OriginalFunctionCallPrevented()) return;
        }
        auto* card = object_field(manager, STR("HoveredCard"));
        Unreal::UObject* menu = nullptr;
        if (from_menu)
        {
            menu = object_field(manager, STR("ItemContextMenu"));
            if (!live(menu) || !exact_class(menu, context_menu_path)) return;
            card = object_field(menu, STR("Item Card"));
        }
        if (!exact_class(card, card_path)) return;
        const auto candidate = card_item(card);
        const bool unequipping = action == "unequip";
        const bool unload = action == "take-ammo";
        const auto worn_drop = action.empty() && (scope.host || host_drop_scope.stock_inventory)
            ? unequip_worn_slot(manager, screen, candidate.panel) : std::nullopt;
        const auto equipped_index = worn_drop ? worn_drop : unequipping
            ? unequip_source_slot(manager, screen, candidate.panel) : drop_equipment_index(manager, candidate.panel);
        const bool quick_drop = !scope.host && host_drop_scope.stock_inventory && action.empty() &&
            equipped_index && *equipped_index < 8;
        const bool guest_slot_drop = !scope.host && (worn_drop || quick_drop);
        auto* item_class = object_value(field<Unreal::FClassProperty>(candidate.structure, item_class_name), candidate.value);
        if ((candidate.panel != panel && !equipped_index) || !item_class) return;
        const auto stacks = action.empty() ? silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(item_class))
                                        : std::optional<bool>{false};
        if (!stacks) return;
        const bool stack = *stacks;

        // Suppress stock TakeCard even when the selected row is stale or a request is already pending.
        if (scope.host)
        {
            iteration.PreventOriginalFunctionCall();
            if (!iteration.OriginalFunctionCallPrevented()) return;
        }

        auto* allow = field<Unreal::FBoolProperty>(manager, STR("CanDropItems"));
        auto* dead = field<Unreal::FBoolProperty>(scope.pawn.Get(), STR("Dead"));
        const bool using_item = action.starts_with("use-");
        auto* underwater = using_item ? field<Unreal::FBoolProperty>(scope.pawn.Get(), STR("HeadUnderWater")) : nullptr;
        const auto held = inventory_item(manager, STR("HeldItem"));
        auto* held_class = field<Unreal::FClassProperty>(held.structure, item_class_name);
        if (!bound || (!scope.host && equipped_index && !unequipping && !unload && !guest_slot_drop) ||
            ((worn_drop || quick_drop) && stack) ||
            (unequipping && (scope.host || !equipped_index)) ||
            (host_drop_request && now < host_drop_request->expires) || host_drop_sequence >= max_drop_sequence ||
            (action.empty() && (!allow || !allow->GetPropertyValueInContainer(manager))) ||
            (using_item && (!underwater || underwater->GetPropertyValueInContainer(scope.pawn.Get()))) ||
            !dead || dead->GetPropertyValueInContainer(scope.pawn.Get()) ||
            (from_menu && (object_field(menu, STR("ItemManager")) != manager || !same_widget_player(menu))) ||
            !held_class || object_value(held_class, held.value) ||
            !live(card) || !same_widget_player(card) || object_field(card, STR("ItemManager")) != manager ||
            (equipped_index ? object_field(candidate.panel, STR("ItemCard")) != card :
             !array_has_widget(panel, STR("Cards"), card, false)))
            return;

        const GuidFields fields(candidate.structure);
        auto* count_field = field<Unreal::FIntProperty>(candidate.structure, item_ammo_name);
        if (!fields.valid() || !count_field) return;
        const Guid guid = fields.read(candidate.value);
        const auto saved_ammo = count_field->GetPropertyValueInContainer(candidate.value);
        if (guid == Guid{} || (stack && (saved_ammo < 1 || saved_ammo > max_drop_ammo)) ||
            (unload && !silverfish::native_guest_item::take_ammo_supported(item_class, saved_ammo)) ||
            !exact_canonical_drop_row(save, candidate, guid, saved_ammo, item_class, equipped_index,
                                      !using_item && action != "equip" && !unequipping && !unload)) return;
        if (action == missing_contact_use && show_missing_contact_confirmation(
                manager, save, candidate, Unreal::Cast<Unreal::UClass>(item_class), guid, false)) return;
        Unreal::UObject* prior_held{};
        if (unequipping || quick_drop) prior_held = selected_unequip_actor(save, item_class, *equipped_index);
        else if (!unload && equipped_index && !guest_slot_drop)
        {
            auto* hover = field<Unreal::FObjectProperty>(manager, STR("HoveredCard"));
            auto* begin = stock_no_args(manager, Unreal::FName(STR("InitiateItemTake")));
            auto* take = stock_no_args(manager, Unreal::FName(STR("FinalTakeItem")));
            if (stack || !hover || !begin || !take) return;
            hover->SetObjectPropertyValue(hover->ContainerPtrToValuePtr<void>(manager), card);
            manager->ProcessEvent(begin, nullptr);
            manager->ProcessEvent(take, nullptr);
            if (!pack_equipment_drop(manager, panel, candidate.panel, guid, item_class) ||
                !exact_canonical_drop_row(save, candidate, guid, saved_ammo, item_class)) return;
        }
        const auto count = (stack || unload) ? saved_ammo : 1;
        const auto entry = !action.empty() ? action :
            worn_drop && !scope.host ? (from_menu ? "worn_drop_context_menu" : "worn_drop_ctrl_click") :
            quick_drop ? (from_menu ? "quick_drop_context_menu" : "quick_drop_ctrl_click") :
            equipped_index ? (from_menu ? "equipped_context_menu" : "equipped_ctrl_click") :
                             (from_menu ? "context_menu" : "ctrl_click");
        const auto worn = action == "equip" ? worn_destination(item_class) : std::optional<int>{};
        if (worn && target_slot && worn != target_slot) return;
        const auto destination = worn ? worn : target_slot;
        host_drop_request = HostDropRequest{guid, count, ++host_drop_sequence, false, now + request_lease, manager,
            screen, panel, entry, unequipping || guest_slot_drop || worn_drop ? *equipped_index + 1 :
                destination ? *destination + 1 : unload ? saved_ammo : 0,
            prior_held};
    }

    [[nodiscard]] bool request_current(const TransportRequest& request, Unreal::UObject* save)
    {
        return save && request.save.Get() == save && request.pawn.Get() == scope.pawn.Get() &&
               request.generation == scope.generation && Clock::now() < request.expires;
    }

    [[nodiscard]] std::string_view pending_conflict(const TransportRequest& pending, TransportKind kind)
    {
        if (pending.kind != kind)
        {
            return stackable_transport(pending.kind) || stackable_transport(kind) ?
                "another_transport_request_pending" : "another_cube_request_pending";
        }
        return transport_status(kind, "another_gold_request_pending", "another_blue_request_pending",
                                "another_stardust_request_pending", "another_red_request_pending", "another_green_request_pending",
                                "another_fruiting_stardust_request_pending", "another_purple_request_pending");
    }

    [[nodiscard]] bool transport_use_eligible(Unreal::UObject* pawn)
    {
        auto* submerged = field<Unreal::FBoolProperty>(pawn, STR("HeadUnderWater"));
        auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        return submerged && dead && !submerged->GetPropertyValueInContainer(pawn) && !dead->GetPropertyValueInContainer(pawn);
    }

    [[nodiscard]] std::string_view return_resident_transport_cursor(Unreal::UObject* manager, TransportKind kind,
        const ItemView& candidate, const Guid& guid, TransportInventory& match)
    {
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
        auto* held = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        if (!exact_class(screen, inventory_screen_path) || object_field(screen, STR("ItemManager")) != manager ||
            !array_has_widget(scope.controller.Get(), STR("MenuStack"), screen, true) ||
            !exact_backpack_panel(panel, manager) || object_field(manager, STR("ActiveReturnLocation")) != panel ||
            !holding || !holding->GetPropertyValueInContainer(manager) || !item_struct(held, candidate.structure) ||
            held->ContainerPtrToValuePtr<void>(manager) != candidate.value)
            return "canonical_backpack_cursor_required";

        auto* save = match.save;
        const auto before = silverfish::loot_escrow::export_stock_inventory_row(save, held, candidate.value);
        auto* finish = stock_no_args(manager, match.record ? entries->clear_held : entries->return_item);
        if (!before || !finish || (match.record && !held->Identical(match.record, candidate.value)))
            return "stock_transport_cursor_row_unavailable";
        if (!match.record && stackable_transport(kind))
        {
            Unreal::FScriptArrayHelper rows(match.backpack, match.backpack->ContainerPtrToValuePtr<void>(save));
            for (int index = 0; index < rows.Num(); ++index)
                if (object_value(match.item_class, rows.GetRawPtr(index)) == match.transport_class)
                    return "stock_transport_cursor_stack_conflict";
        }

        const Unreal::FWeakObjectPtr saved_manager{manager};
        // A drag may temporarily remove the source row from the real backpack.
        // Return the item through the stock inventory before requesting a trip.
        manager->ProcessEvent(finish, nullptr);
        if (saved_manager.Get() != manager || !active_scope() || canonical_host_save() != save ||
            holding->GetPropertyValueInContainer(manager)) return "stock_transport_cursor_return_unverified";
        match = {};
        if (!locate_transport(save, kind, guid, match).empty() || !match.record)
            return "stock_transport_cursor_return_unverified";
        const auto restored = silverfish::loot_escrow::export_stock_inventory_row(save, held, match.record);
        if (!restored || restored->guid != before->guid || restored->class_path != before->class_path ||
            restored->text != before->text) return "stock_transport_cursor_return_unverified";
        return {};
    }

    [[nodiscard]] std::string_view queue_transport(TransportKind kind, const ItemView& candidate, std::string_view entry,
                                              Unreal::UObject* manager)
    {
        if (entry != "use_held_item" &&
            ((entry != "action_use" && entry != "quick_move") || !exact_backpack_panel(candidate.panel, manager)))
        {
            return "canonical_backpack_source_required";
        }
        const GuidFields fields(candidate.structure);
        const auto guid = fields.valid() ? fields.read(candidate.value) : Guid{};
        if (guid == Guid{})
        {
            return "coordinated_route_required";
        }
        auto* pawn = scope.pawn.Get();
        if (!transport_use_eligible(pawn))
        {
            return "stock_transport_use_ineligible";
        }
        auto* save = canonical_host_save();
        TransportInventory match;
        if (const auto error = locate_transport(save, kind, guid, match); !error.empty())
        {
            return error;
        }
        if (!resident_transport.scope.empty() && entry == "use_held_item")
        {
            if (const auto error = return_resident_transport_cursor(manager, kind, candidate, guid, match); !error.empty())
                return error;
        }
        if (!match.record || match.item != candidate.structure)
        {
            return owned_backpack_required(kind);
        }
        if (!scope.host) return "host_activation_required";
        if (transport_request && request_current(*transport_request, save))
        {
            return transport_request->kind == kind && transport_request->guid == guid ?
                transport_status(kind, "gold_request_pending", "blue_request_pending", "stardust_request_pending",
                                 "red_request_pending", "green_request_pending", "fruiting_stardust_request_pending",
                                 "purple_request_pending") :
                pending_conflict(*transport_request, kind);
        }
        transport_request = TransportRequest{kind, guid, scope.generation, Clock::now() + request_lease, pawn, save, entry};
        return queued_status(kind);
    }

    [[nodiscard]] std::string_view queue_matrix(Unreal::UObject* actor, bool record_anchor, std::optional<bool> held)
    {
        if (!held) return "stock_matrix_input_unavailable";
        auto& input = matrix_inputs[record_anchor ? 1 : 0];
        const std::string_view action = record_anchor ? "record" : "activate";
        const auto now = Clock::now();
        const bool same_press = input.generation == scope.generation && input.equipment.Get() == actor;
        if (!*held)
        {
            if (same_press) input = {};
            if (transport_request && transport_request->kind == TransportKind::Matrix &&
                transport_request->generation == scope.generation && transport_request->equipped_actor.Get() == actor &&
                transport_request->entry == action && now < transport_request->ready_after)
                transport_request.reset();
            return "matrix_input_released";
        }
        if (same_press) return "matrix_input_already_held";

        auto* pawn = scope.pawn.Get();
        if (!transport_use_eligible(pawn)) return "stock_transport_use_ineligible";

        auto* save = canonical_host_save();
        Guid guid{};
        if (const auto error = equipped_matrix_guid(save, actor, guid); !error.empty()) return error;
        input = {scope.generation, actor};
        if (transport_request && request_current(*transport_request, save)) return "another_transport_request_pending";

        const auto ready_after = now + (record_anchor ? std::chrono::seconds(1) : std::chrono::milliseconds(300));
        transport_request = TransportRequest{TransportKind::Matrix, guid, scope.generation, ready_after + request_lease,
                                             pawn, save, action, ready_after, actor};
        return record_anchor ? "matrix_record_queued" : "matrix_activate_queued";
    }

    void record(const Artifact& item, const ItemView& candidate, std::string_view entry, Unreal::UObject* context,
                bool widget, std::optional<bool> held)
    {
        const bool qualified = active_scope() &&
                               (widget ? same_widget_player(context) : same_actor_player(context));
        const std::string_view role = !qualified ? "unverified" : scope.host ? "host" : "guest";
        std::string_view reason = !qualified ? "current_local_owner_unverified" :
            !scope.host ? "host_activation_required" : "coordinated_route_required";
        if (qualified && widget && (scope.host || (!resident_transport.scope.empty() && entry == "use_held_item")))
        {
            const auto found = std::ranges::find(transport_artifacts, &item);
            if (found != transport_artifacts.end())
            {
                const auto kind = static_cast<TransportKind>(found - transport_artifacts.begin());
                reason = queue_transport(kind, candidate, entry, context);
            }
        }
        if (qualified && scope.host && &item == &teleport_cube && !widget &&
            (entry == "use_item_primary" || entry == "use_item_secondary"))
        {
            reason = queue_matrix(context, entry == "use_item_secondary", held);
        }
        if (receipt.role != role || receipt.item != item.name || receipt.entry != entry || receipt.reason != reason)
        {
            RC::Output::send<RC::LogLevel::Verbose>(STR("[SilverfishCoopNative] Transport item denied for {}: {} via {} ({})\n"),
                RC::ensure_str(role), RC::ensure_str(item.name), RC::ensure_str(entry), RC::ensure_str(reason));
        }
        receipt = {receipt.count + 1, role, item.name, entry, reason};
    }

    Unreal::UObject* selected_floor_card(Unreal::UObject* manager, bool context_menu,
        Unreal::UObject* controller, Unreal::UObject* pawn)
    {
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* floor = object_field(screen, STR("FloorPanel"));
        auto* menu = context_menu ? object_field(manager, STR("ItemContextMenu")) : nullptr;
        if (context_menu && (!exact_class(menu, context_menu_path) || !same_widget_player(menu, controller, pawn) ||
                             object_field(menu, STR("ItemManager")) != manager)) return nullptr;
        auto* card = context_menu ? object_field(menu, STR("Item Card")) : object_field(manager, STR("HoveredCard"));
        return exact_class(card, card_path) && object_field(card, STR("InventoryWidget")) == floor &&
               same_widget_player(card, controller, pawn) && object_field(card, STR("ItemManager")) == manager &&
               array_has_widget(floor, STR("Cards"), card, false) ? card : nullptr;
    }

    Unreal::UObject* selected_floor_card(Unreal::UObject* manager, bool context_menu)
    {
        return selected_floor_card(manager, context_menu, scope.controller.Get(), scope.pawn.Get());
    }

    struct StashCard
    {
        ItemView item;
        Guid guid;
    };

    bool stash_panel(Unreal::UObject* panel)
    {
        return panel && (panel == stash_screen.backpack.Get() || panel == stash_screen.storage.Get());
    }

    std::optional<StashCard> stash_card(Unreal::UObject* card, Unreal::UObject* manager)
    {
        if (!live(card) || !exact_class(card, card_path) || !same_widget_player(card) ||
            object_field(card, STR("ItemManager")) != manager) return {};
        const auto item = card_item(card);
        const GuidFields fields(item.structure);
        if (!stash_panel(item.panel) || !fields.valid() ||
            !live(object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value))) return {};
        const bool present = stash_screen.merchant && item.panel == stash_screen.storage.Get()
            ? array_has_widget(item.panel, STR("Cards_Infinite"), card, false) ||
              array_has_widget(item.panel, STR("Cards_Limited"), card, false) ||
              array_has_widget(item.panel, STR("Cards_BuyBack"), card, false)
            : array_has_widget(item.panel, STR("Cards"), card, false);
        if (!present) return {};
        const auto guid = fields.read(item.value);
        return guid == Guid{} ? std::nullopt : std::optional{StashCard{item, guid}};
    }

    void show_resident_shop_backpack_action(Unreal::UObject* manager, Unreal::UFunction* function)
    {
        namespace engine = silverfish::weather_reflection;
        if (!stash_screen.resident || !stash_screen.accepting || !manager ||
            stash_screen.manager.Get() != manager || !function || !current_shop_screen(stash_screen.screen.Get()))
            return;
        static const Unreal::FName open_name{STR("OpenContextMenu")};
        if (function->GetFName() != open_name ||
            function->GetOuterPrivate() != manager->GetClassPrivate()) return;
        auto* menu = object_field(manager, STR("ItemContextMenu"));
        if (!exact_class(menu, context_menu_path) || object_field(menu, STR("ItemManager")) != manager ||
            engine::read_bool(menu, STR("/Script/UMG.Widget:IsVisible")) != true) return;
        const auto selected = stash_card(object_field(menu, STR("Item Card")), manager);
        if (!selected || selected->item.panel != stash_screen.backpack.Get()) return;
        const auto& item = selected->item;
        auto* type = object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value);
        auto* amount = field<Unreal::FIntProperty>(item.structure, item_ammo_name);
        if (!amount) return;
        const auto units = amount->GetPropertyValueInContainer(item.value);
        const bool unload = silverfish::native_guest_item::take_ammo_supported(type, units);
        const bool split = units > 1 && silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(type)).value_or(false);
        if (!unload && !split) return;
        auto* button = object_field(menu, STR("Button_SplitStack"));
        if (!exact_class(button, STR("/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C")))
            return;
        const auto size = Unreal::FText::StaticSize();
        if (size <= 0 || size > Unreal::FText::MaxStorageSize) return;
        auto* update = engine::find<Unreal::UFunction>(
            STR("/Game/Classes/GUI/SubWidgets/Button_Default_Widget.Button_Default_Widget_C:UpdateText"));
        auto* text = field<Unreal::FTextProperty>(update, STR("ButtonText"));
        engine::Call visible{button, STR("/Script/UMG.Widget:SetVisibility"), 1, 1};
        auto* tag = visible.param<Unreal::FEnumProperty>(STR("InVisibility"), 0, 1);
        auto* visibility = tag ? tag->GetEnum().Get() : nullptr;
        if (!visibility || visibility->GetPathName() != STR("/Script/UMG.ESlateVisibility") ||
            !tag->GetUnderlyingProperty() || tag->GetUnderlyingProperty()->GetSize() != 1 ||
            !text || !text->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            text->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm) ||
            text->GetOffset_Internal() != 0 || text->GetSize() != size ||
            update->GetOuterPrivate() != button->GetClassPrivate() ||
            update->GetNumParms() != 1 || update->GetParmsSize() != size ||
            update->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
        alignas(16) std::array<std::byte, Unreal::FText::MaxStorageSize> arguments{};
        const Unreal::FText label{unload ? STR("TAKE AMMO") : STR("SPLIT STACK")};
        label.CopyBorrowedTo(arguments.data());
        button->ProcessEvent(update, arguments.data());
        visible.copy_at(0, std::uint8_t{0});
        visible.invoke(button);
    }

    bool shop_quantity_card(Unreal::UObject* card, const StashCard& selected)
    {
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(
            field<Unreal::FClassProperty>(selected.item.structure, item_class_name), selected.item.value));
        auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        auto* infinite = field<Unreal::FBoolProperty>(card, STR("IsInfinite"));
        auto* units = field<Unreal::FIntProperty>(selected.item.structure, item_ammo_name);
        return stacks && stacks->GetPropertyValueInContainer(defaults) && infinite && units &&
            (infinite->GetPropertyValueInContainer(card) || units->GetPropertyValueInContainer(selected.item.value) > 1);
    }

    void queue_stash_move(const Guid& guid, Unreal::UObject* origin, const ItemView& item)
    {
        auto* value = field<Unreal::FIntProperty>(item.structure, item_value_name);
        if (!value) return;
        stash_screen.accepting = false;
        stash_screen.item = guid;
        stash_screen.deposit = origin == stash_screen.backpack.Get();
        stash_screen.value = value->GetPropertyValueInContainer(item.value);
        stash_screen.quantity = 0;
    }

    void queue_stash_reorder(const ItemView& held, Unreal::UObject* panel, Unreal::UFunction* function,
                             const void* parameters)
    {
        auto* index = field<Unreal::FIntProperty>(function, STR("Index"));
        auto* sort = field<Unreal::FBoolProperty>(panel, STR("AutoSort"));
        auto* filter = field<Unreal::FTextProperty>(panel, STR("ItemFilter"));
        auto* item_type = Unreal::Cast<Unreal::UClass>(object_value(
            field<Unreal::FClassProperty>(held.structure, item_class_name), held.value));
        auto* defaults = item_type ? item_type->GetClassDefaultObject().Get() : nullptr;
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        if (!parameters || !index || index->GetOffset_Internal() != 0x50 || function->GetParmsSize() < 0x55 ||
            !index->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            index->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm) ||
            !sort || sort->GetPropertyValueInContainer(panel) ||
            !filter || !filter->ContainerPtrToValuePtr<const Unreal::FText>(panel)->ToString().empty() ||
            !stacks || stacks->GetPropertyValueInContainer(defaults))
            return;
        const int preferred = index->GetPropertyValueInContainer(parameters);
        if (preferred < 0) return; // The stock return action uses -1 rather than an explicit grid slot.

        auto* actor = stash_screen.actor.Get();
        auto* property = stash_rows(actor, STR("Inventory"));
        if (!property || !item_struct(property->GetInner(), held.structure))
            return;
        Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(actor));
        if (rows.Num() < 2 || rows.Num() > inventory_limit) return;
        const GuidFields fields(held.structure);
        int source = -1;
        for (int row = 0; row < rows.Num(); ++row)
        {
            if (fields.read(rows.GetRawPtr(row)) != stash_screen.drag_item) continue;
            if (source >= 0) return;
            source = row;
        }
        // The projection keeps the held row in the stock placeholder's grid slot.
        // The stock AddItem index counts rows after removing the held item.
        const int destination = std::min(preferred, rows.Num() - 1);
        if (source < 0 || source == destination) return;
        Guid anchor{};
        if (destination < rows.Num() - 1)
        {
            anchor = fields.read(rows.GetRawPtr(destination + (source < destination ? 1 : 0)));
            if (anchor == Guid{}) return;
        }
        queue_stash_move(stash_screen.drag_item, panel, held);
        if (stash_screen.item != Guid{}) stash_screen.reorder_before = anchor;
    }

    bool qualified_stash_action(Unreal::UObject* screen, Unreal::UObject* object, Unreal::UFunction* function, int parameters)
    {
        return stash_screen.accepting && stash_seat() && stash_screen.generation == scope.generation &&
               top_stock_menu() == screen && function->GetOuterPrivate() == object->GetClassPrivate() &&
               function->GetNumParms() == parameters && !function->GetReturnProperty() &&
               !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net);
    }

    bool queue_shop_unload(Iteration& call, Unreal::UObject* manager, const StashCard& selected)
    {
        if (!stash_screen.merchant || selected.item.panel != stash_screen.backpack.Get() ||
            stash_screen.taking_item != Guid{} || stash_screen.item != Guid{} || stash_screen.unload) return false;
        auto* save = canonical_host_save();
        auto* type = object_value(field<Unreal::FClassProperty>(selected.item.structure, item_class_name), selected.item.value);
        auto* quantity = field<Unreal::FIntProperty>(selected.item.structure, item_ammo_name);
        const int rounds = quantity ? quantity->GetPropertyValueInContainer(selected.item.value) : 0;
        auto* close = stock_no_args(manager, Unreal::FName(STR("CloseContextMenu")));
        if (!close || !save || !silverfish::native_guest_item::take_ammo_supported(type, rounds) ||
            !exact_canonical_drop_row(save, selected.item, selected.guid, rounds, type, {}, false)) return false;
        call.PreventOriginalFunctionCall();
        if (!call.OriginalFunctionCallPrevented()) return true;
        stash_screen.accepting = false;
        stash_screen.unload = ShopUnload{selected.guid, rounds};
        manager->ProcessEvent(close, nullptr);
        return true;
    }

    void clear_stash_cursor(Unreal::UObject* manager)
    {
        if (auto* clear = stock_no_args(manager, entries->clear_held)) manager->ProcessEvent(clear, nullptr);
    }

    bool start_stock_cursor(Unreal::UObject* manager, const ItemView& selected, bool partial)
    {
        auto* taking = field<Unreal::FBoolProperty>(manager, STR("IsTakingItem"));
        auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
        auto* held = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        auto* move = manager->GetClassPrivate()->GetFunctionByNameInChain(Unreal::FName(STR("MoveItemToCursor")));
        auto* animate = field<Unreal::FBoolProperty>(move, STR("Anim"));
        if (!taking || taking->GetPropertyValueInContainer(manager) == partial || !holding ||
            holding->GetPropertyValueInContainer(manager) || !item_struct(held, selected.structure) ||
            !move || move->GetOuterPrivate() != manager->GetClassPrivate() || move->GetNumParms() != 1 ||
            move->GetReturnProperty() || move->GetParmsSize() != 1 || !animate || animate->GetOffset_Internal() != 0 ||
            move->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return false;

        // Show the stock held-item widget while leaving both source arrays untouched.
        held->CopyCompleteValue(held->ContainerPtrToValuePtr<void>(manager), selected.value);
        taking->SetPropertyValueInContainer(manager, false);
        std::byte parameters{};
        animate->SetPropertyValueInContainer(&parameters, false);
        manager->ProcessEvent(move, &parameters);
        if (holding->GetPropertyValueInContainer(manager)) return true;
        clear_stash_cursor(manager);
        return false;
    }

    struct ResidentLooseCursor
    {
        Unreal::FWeakObjectPtr manager, screen, pawn, box;
        Guid guid{};
        bool held{};
    };

    thread_local ResidentLooseCursor resident_loose_cursor;

    void intercept_resident_nearby(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function,
        const void* parameters)
    {
        if (!entries || !function || iteration.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetFName();
        const bool context = name == entries->action_pickup || name == entries->action_quick_move;
        const bool quick = name == entries->quick_move;
        const bool begin = name == entries->begin_take;
        const bool finish = name == entries->finish_take;
        const bool insert = name == entries->insert_item;
        const bool cancel = name == entries->return_item || name == entries->use_held || name == entries->confirm_use;
        if ((!context && !quick && !begin && !finish && !insert && !cancel) || !exact_class(manager, manager_path) ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || function->GetNumParms() != (insert ? 2 : 0) ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;

        namespace input = silverfish::native_interaction_input;
        namespace pickup = silverfish::native_authored_pickup;
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* pawn = object_field(screen, STR("PlayerFP"));
        auto* controller = object_field(pawn, STR("Controller"));
        if (!input::resident_loose_pickup_active(pawn) || !exact_class(screen, inventory_screen_path) ||
            object_field(screen, STR("ItemManager")) != manager ||
            !array_has_widget(controller, STR("MenuStack"), screen, true) || !same_widget_player(manager, controller, pawn)) return;

        auto& cursor = resident_loose_cursor;
        const bool owns_cursor = cursor.manager.Get() == manager && cursor.screen.Get() == screen &&
            cursor.pawn.Get() == pawn && cursor.guid != Guid{};
        if (insert || cancel)
        {
            if (!owns_cursor) return;
            const auto selected = std::exchange(cursor, {});
            if (!selected.held) return;
            iteration.PreventOriginalFunctionCall();
            if (!iteration.OriginalFunctionCallPrevented()) return;

            auto* panel = object_field(screen, STR("BackpackPanel"));
            auto* target = insert ? field<Unreal::FObjectProperty>(function, STR("InventoryWidget")) : nullptr;
            const auto held = inventory_item(manager, STR("HeldItem"));
            const GuidFields keys(held.structure);
            if (insert && parameters && exact_backpack_panel(panel, manager) && object_value(target, parameters) == panel &&
                held.value && keys.valid() && keys.read(held.value) == selected.guid)
                input::queue_resident_loose_pickup(pawn, selected.box.Get());
            clear_stash_cursor(manager);
            return;
        }

        auto* card = selected_floor_card(manager, context, controller, pawn);
        const auto item = card_item(card);
        const GuidFields keys(item.structure);
        const auto guid = item.value && keys.valid() ? keys.read(item.value) : Guid{};
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        const auto source = guid != Guid{} ? pickup::resident_nearby_source(world, screen, pawn, guid) : std::nullopt;
        if (begin)
        {
            if (!owns_cursor || !cursor.held)
                cursor = source ? ResidentLooseCursor{manager, screen, pawn, source->box, guid} : ResidentLooseCursor{};
            return; // Let the stock drag timer run.
        }
        if (finish)
        {
            if (!owns_cursor || cursor.held) return;
            iteration.PreventOriginalFunctionCall();
            if (!iteration.OriginalFunctionCallPrevented()) return;
            if (source && source->box == cursor.box.Get() && guid == cursor.guid)
                cursor.held = start_stock_cursor(manager, item);
            if (!cursor.held) cursor = {};
            return;
        }
        if (!source) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        if (input::queue_resident_loose_pickup(pawn, source->box) && context)
        {
            if (auto* close = stock_no_args(manager, Unreal::FName(STR("CloseContextMenu"))))
                manager->ProcessEvent(close, nullptr);
        }
    }

    void start_stash_cursor(Unreal::UObject* manager, const StashCard& selected)
    {
        stash_screen.drag_source = selected.item.panel;
        stash_screen.drag_item = selected.guid;
        if (!start_stock_cursor(manager, selected.item))
        {
            stash_screen.drag_source = Unreal::FWeakObjectPtr{};
            stash_screen.drag_item = {};
        }
    }

    void finish_stash_cursor(Unreal::UObject* manager, Unreal::UObject* target,
                             Unreal::UFunction* function, const void* parameters)
    {
        const auto held = inventory_item(manager, STR("HeldItem"));
        const GuidFields fields(held.structure);
        auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
        auto* origin = stash_screen.drag_source.Get();
        if (!holding || !holding->GetPropertyValueInContainer(manager) ||
            !stash_panel(origin) || stash_screen.drag_item == Guid{} || !fields.valid() ||
            fields.read(held.value) != stash_screen.drag_item) return;
        if (const auto split = stash_screen.dragged_split; split.source != Guid{})
        {
            auto* units = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
            if (target != origin && units && units->GetPropertyValueInContainer(held.value) == split.amount)
            {
                queue_stash_move(split.source, origin, held);
                if (stash_screen.item != Guid{})
                {
                    stash_screen.split_expected = split.expected;
                    stash_screen.quantity = split.amount;
                }
            }
        }
        else if (target != origin) queue_stash_move(stash_screen.drag_item, origin, held);
        else if (!stash_screen.merchant && target == stash_screen.storage.Get())
            queue_stash_reorder(held, target, function, parameters);
        clear_stash_cursor(manager);
    }

    std::optional<int> confirmed_split(Unreal::UObject* screen, Unreal::UObject* manager,
                                       Unreal::UFunction* function, const void* parameters, Unreal::UObject* popup)
    {
        auto* splitting = field<Unreal::FBoolProperty>(manager, STR("IsSplittingStack"));
        auto* parameter = field<Unreal::FIntProperty>(function, STR("AmountToTake"));
        auto* count = field<Unreal::FIntProperty>(popup, STR("Count"));
        auto* maximum = field<Unreal::FIntProperty>(popup, STR("Max"));
        if (!parameters || !qualified_stash_action(screen, manager, function, 1) ||
            function->GetParmsSize() != sizeof(std::int32_t) || !parameter || parameter->GetOffset_Internal() != 0 ||
            !parameter->HasAnyPropertyFlags(Unreal::CPF_Parm) || parameter->HasAnyPropertyFlags(Unreal::CPF_OutParm) ||
            !exact_class(popup, split_popup_path) || !same_widget_player(popup) ||
            !splitting || !splitting->GetPropertyValueInContainer(manager) || !count || !maximum) return {};
        const int take = parameter->GetPropertyValueInContainer(parameters);
        return take > 0 && take == count->GetPropertyValueInContainer(popup) &&
            take <= maximum->GetPropertyValueInContainer(popup) ? std::optional{take} : std::nullopt;
    }

    void finish_stash_split(Unreal::UObject* screen, Unreal::UObject* manager, Unreal::UFunction* function,
                            const void* parameters)
    {
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        const auto selected = stash_card(object_field(popup, STR("ItemCard")), manager);
        const auto take = confirmed_split(screen, manager, function, parameters, popup);
        if (!selected || selected->guid != stash_screen.popup_item || !take || stash_screen.drag_item != Guid{}) return;
        const auto& source = selected->item;
        auto* klass = field<Unreal::FClassProperty>(source.structure, item_class_name);
        auto* units = field<Unreal::FIntProperty>(source.structure, item_ammo_name);
        auto* property = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(klass, source.value));
        if (!units || !item_struct(property, source.structure) ||
            !silverfish::drop_item_class::stacks(type).value_or(false)) return;
        const int expected = units->GetPropertyValueInContainer(source.value);
        if (*take >= expected) return;

        const auto deleter = [property](void* value) { property->DestroyAndFreeValue(value); };
        std::unique_ptr<void, decltype(deleter)> portion(property->AllocateAndInitializeValue(), deleter);
        std::unique_ptr<void, decltype(deleter)> remainder(property->AllocateAndInitializeValue(), deleter);
        if (!portion || !remainder || !silverfish::native_guest_item::split_stock_stack(scope.pawn.Get(), property,
                source.value, *take, portion.get(), remainder.get())) return;
        const GuidFields fields(source.structure);
        const auto guid = fields.read(portion.get());
        if (guid == Guid{} || guid == selected->guid || fields.read(remainder.get()) != selected->guid ||
            object_value(klass, portion.get()) != type || units->GetPropertyValueInContainer(portion.get()) != *take) return;
        auto preview = source;
        preview.value = portion.get();
        if (start_stock_cursor(manager, preview, true))
        {
            stash_screen.drag_item = guid;
            stash_screen.drag_source = source.panel;
            stash_screen.dragged_split = {selected->guid, *take, expected};
        }
    }

    void finish_shop_split(Unreal::UObject* screen, Unreal::UObject* manager, Unreal::UFunction* function,
                           const void* parameters)
    {
        auto* popup = object_field(manager, STR("SplitStackPopup"));
        auto* card = object_field(popup, STR("ItemCard"));
        const auto selected = stash_card(card, manager);
        const auto take = confirmed_split(screen, manager, function, parameters, popup);
        auto* markup = field<Unreal::FDoubleProperty>(card, STR("ShopMarkup"));
        if (!take || !selected || selected->item.panel != stash_screen.storage.Get() ||
            selected->guid != stash_screen.popup_item || !markup) return;
        const auto portion = inventory_item(popup, STR("Item"));
        auto* units = field<Unreal::FIntProperty>(portion.structure, item_ammo_name);
        auto* value = field<Unreal::FIntProperty>(portion.structure, item_value_name);
        if (!portion.value || !units || !value || units->GetPropertyValueInContainer(portion.value) != *take ||
            object_value(field<Unreal::FClassProperty>(portion.structure, item_class_name), portion.value) !=
                object_value(field<Unreal::FClassProperty>(selected->item.structure, item_class_name), selected->item.value)) return;
        const double price = std::ceil(markup->GetPropertyValueInContainer(card) * value->GetPropertyValueInContainer(portion.value));
        if (!std::isfinite(price) || price < 0 || price > std::numeric_limits<std::int32_t>::max()) return;
        queue_stash_move(selected->guid, selected->item.panel, selected->item);
        stash_screen.value = static_cast<int>(price);
        stash_screen.quantity = *take;
    }

    bool intercept_stash(Iteration& call, Unreal::UObject* context, Unreal::UFunction* function, const Unreal::FName& name,
                         const void* parameters)
    {
        auto* screen = stash_screen.screen.Get();
        if (!screen) return false;
        // The widget reads the projected rows through the regular stash actor.
        // Keep its stock save callback from persisting that temporary inventory.
        if (name == (stash_screen.merchant ? entries->save_shop : entries->save_stash) && context == stash_screen.actor.Get())
        {
            call.PreventOriginalFunctionCall();
            return true;
        }
        const bool shop_buy = stash_screen.merchant && name == entries->action_pickup;
        const bool quick = name == entries->quick_move || name == entries->action_quick_move || shop_buy;
        const bool mutation = std::ranges::find(entries->stash_mutations, name) != entries->stash_mutations.end();
        auto* manager = stash_screen.manager.Get();
        if (context != manager)
        {
            if (!mutation || (context != stash_screen.actor.Get() && context != stash_screen.backpack.Get() &&
                              context != stash_screen.storage.Get() && context != scope.instance.Get() &&
                              (!exact_class(context, equipment_slot_path) || object_field(context, STR("ItemManager")) != manager)) ||
                !array_has_widget(scope.controller.Get(), STR("MenuStack"), screen, false))
                return false;
            call.PreventOriginalFunctionCall();
            if (call.OriginalFunctionCallPrevented() && name == entries->insert_item && stash_panel(context) &&
                manager && stash_screen.drag_item != Guid{} && qualified_stash_action(screen, context, function, 3))
                finish_stash_cursor(manager, context, function, parameters);
            return true;
        }

        if (name == entries->clear_held)
        {
            stash_screen.drag_item = {};
            stash_screen.drag_source.Reset();
            stash_screen.taking_item = {};
            stash_screen.dragged_split = {};
            return false;
        }
        if (name == entries->cancel_take)
        {
            stash_screen.taking_item = {};
            return false;
        }
        if (name == entries->cancel_split)
        {
            stash_screen.popup_item = {};
            return false;
        }
        if (name == entries->position_split && stash_screen.popup_item != Guid{})
        {
            std::array<char, 2> flag{};
            std::size_t size{};
            if (!stash_screen.merchant && getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_HEADLESS") == 0 &&
                size == flag.size() && flag[0] == '1') call.PreventOriginalFunctionCall();
            return call.OriginalFunctionCallPrevented();
        }
        // Middle-click goes straight to BeginSplitStack. The shop's Buy button
        // sets HoveredCard from its context menu and then calls the same event.
        const bool begin_shop_split = stash_screen.merchant && name == entries->begin_split;
        if (name == entries->action_split || begin_shop_split)
        {
            auto* menu = begin_shop_split ? nullptr : object_field(manager, STR("ItemContextMenu"));
            auto* card = begin_shop_split ? object_field(manager, STR("HoveredCard")) : object_field(menu, STR("Item Card"));
            const auto selected = stash_card(card, manager);
            auto* splitting = field<Unreal::FBoolProperty>(manager, STR("IsSplittingStack"));
            if (qualified_stash_action(screen, manager, function, 0) && splitting &&
                !splitting->GetPropertyValueInContainer(manager) &&
                stash_screen.drag_item == Guid{} && selected &&
                (begin_shop_split || (exact_class(menu, context_menu_path) && same_widget_player(menu) &&
                                      object_field(menu, STR("ItemManager")) == manager)))
            {
                if (queue_shop_unload(call, manager, *selected)) return true;
                if (!shop_quantity_card(card, *selected))
                {
                    call.PreventOriginalFunctionCall();
                    return true;
                }
                stash_screen.popup_item = selected->guid;
                if (begin_shop_split) return false;
                std::array<char, 2> flag{};
                std::size_t size{};
                const bool shop_backpack = stash_screen.merchant && selected->item.panel == stash_screen.backpack.Get();
                if (shop_backpack || (getenv_s(&size, flag.data(), flag.size(), "SILVERFISH_COOP_HEADLESS") == 0 &&
                    size == flag.size() && flag[0] == '1'))
                {
                    auto* hovered = field<Unreal::FObjectProperty>(manager, STR("HoveredCard"));
                    auto* close = stock_no_args(manager, Unreal::FName(STR("CloseContextMenu")));
                    auto* begin = stock_no_args(manager, entries->begin_split);
                    call.PreventOriginalFunctionCall();
                    if (call.OriginalFunctionCallPrevented() && hovered && close && begin)
                    {
                        hovered->SetObjectPropertyValue(hovered->ContainerPtrToValuePtr<void>(manager), card);
                        manager->ProcessEvent(close, nullptr);
                        manager->ProcessEvent(begin, nullptr);
                    }
                    return true;
                }
                return false;
            }
            call.PreventOriginalFunctionCall();
            return true;
        }
        if (name == entries->final_split)
        {
            call.PreventOriginalFunctionCall();
            if (call.OriginalFunctionCallPrevented() && stash_screen.popup_item != Guid{})
            {
                const auto selected = stash_card(object_field(object_field(manager, STR("SplitStackPopup")),
                    STR("ItemCard")), manager);
                if (stash_screen.merchant && selected && selected->item.panel == stash_screen.storage.Get())
                    finish_shop_split(screen, manager, function, parameters);
                else finish_stash_split(screen, manager, function, parameters);
                stash_screen.popup_item = {};
                if (auto* cancel = stock_no_args(manager, entries->cancel_split)) manager->ProcessEvent(cancel, nullptr);
            }
            return true;
        }
        if (name == entries->begin_take)
        {
            if (qualified_stash_action(screen, manager, function, 0) && stash_screen.drag_item == Guid{})
            {
                if (const auto selected = stash_card(object_field(manager, STR("HoveredCard")), manager))
                {
                    stash_screen.taking_item = selected->guid;
                    return false;
                }
            }
            call.PreventOriginalFunctionCall();
            return true;
        }
        const bool finish_take = name == entries->finish_take;
        const bool insert = name == entries->insert_item;
        // Let the stock manager choose the destination widget. Its panel's
        // InsertItem call is where the transfer becomes a host request.
        if (insert && stash_screen.drag_item != Guid{} && qualified_stash_action(screen, manager, function, 2)) return false;
        if (!quick && !finish_take && !insert && !mutation && name != entries->drop_item && name != entries->action_drop &&
            name != entries->action_equip && name != entries->action_use && name != entries->action_pickup &&
            name != entries->use_held && name != entries->confirm_use && name != entries->final_split &&
            name != entries->position_split &&
            std::ranges::find(entries->guarded_inventory_actions, name) == entries->guarded_inventory_actions.end())
            return false;
        call.PreventOriginalFunctionCall();
        if (!call.OriginalFunctionCallPrevented()) return true;
        if (name == entries->return_item && stash_screen.drag_item != Guid{})
        {
            clear_stash_cursor(manager);
            return true;
        }
        if ((!quick && !finish_take) || stash_screen.drag_item != Guid{} || stash_screen.popup_item != Guid{} ||
            !qualified_stash_action(screen, manager, function, 0)) return true;

        const bool from_menu = name == entries->action_quick_move || shop_buy;
        auto* menu = from_menu ? object_field(manager, STR("ItemContextMenu")) : nullptr;
        if (from_menu && (!exact_class(menu, context_menu_path) || !same_widget_player(menu) ||
                          object_field(menu, STR("ItemManager")) != manager)) return true;
        auto* card = from_menu ? object_field(menu, STR("Item Card")) : object_field(manager, STR("HoveredCard"));
        const auto selected = stash_card(card, manager);
        if (finish_take)
        {
            const auto expected = stash_screen.taking_item;
            stash_screen.taking_item = {};
            if (selected && selected->guid == expected) start_stash_cursor(manager, *selected);
            auto* taking = field<Unreal::FBoolProperty>(manager, STR("IsTakingItem"));
            if (taking && taking->GetPropertyValueInContainer(manager))
            {
                if (auto* cancel = stock_no_args(manager, entries->cancel_take))
                    manager->ProcessEvent(cancel, nullptr);
            }
            return true;
        }
        if (!selected || (shop_buy && (selected->item.panel != stash_screen.storage.Get() || shop_quantity_card(card, *selected))))
            return true;
        queue_stash_move(selected->guid, selected->item.panel, selected->item);
        if (from_menu)
        {
            if (auto* close = stock_no_args(manager, Unreal::FName(STR("CloseContextMenu"))))
                manager->ProcessEvent(close, nullptr);
        }
        return true;
    }

    Unreal::UObject* exact_guest_cursor_item(Unreal::UObject* save, const ItemView& item, Guid& guid,
                                            std::optional<int> source_slot = {})
    {
        const GuidFields fields(item.structure);
        auto* quantity = field<Unreal::FIntProperty>(item.structure, item_ammo_name);
        auto* item_class = object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value);
        if (!live(item_class) || !fields.valid() || !quantity) return nullptr;
        guid = fields.read(item.value);
        if (guid == Guid{} || !exact_canonical_drop_row(save, item, guid,
                quantity->GetPropertyValueInContainer(item.value), item_class, source_slot, false)) return {};
        return item_class;
    }

    bool stock_blueprint_recipe(Unreal::UObject* widget_defaults, int index)
    {
        auto* handle = field<Unreal::FStructProperty>(widget_defaults, STR("CraftingRecipie"));
        auto* schema = handle ? handle->GetStruct().Get() : nullptr;
        if (!schema || schema->GetPathName() != STR("/Script/Engine.DataTableRowHandle") || index < 0) return false;
        auto* table_field = field<Unreal::FObjectProperty>(schema, STR("DataTable"));
        auto* row_name = field<Unreal::FNameProperty>(schema, STR("RowName"));
        const auto* reference = handle->ContainerPtrToValuePtr<void>(widget_defaults);
        auto* table_object = object_value(table_field, reference);
        if (!row_name || !live(table_object) || !exact_class(table_object, STR("/Script/Engine.DataTable"))) return false;
        auto* table = static_cast<Unreal::UDataTable*>(table_object);
        auto* row_type = table->GetRowStruct().Get();
        if (!row_type || row_type->GetPathName() != STR("/Game/Classes/Libraries/Structs/Trade_Inventory_Struct.Trade_Inventory_Struct"))
            return false;
        const auto* row = table->FindRowUnchecked(row_name->GetPropertyValueInContainer(reference));
        auto* offers = field<Unreal::FArrayProperty>(row_type, STR("TradeOffers_6_AAB7177E4D8899D984DE8F8674A7990F"));
        return row && offers && index < Unreal::FScriptArrayHelper(offers, offers->ContainerPtrToValuePtr<void>(row)).Num();
    }

    template <typename Finish>
    bool open_guest_blueprint(Unreal::UObject* manager, Unreal::UObject* save, Unreal::UObject* item_class, bool cursor,
        Unreal::UObject* world, Unreal::UObject* pawn, Unreal::UObject* controller, Iteration& iteration, Finish&& finish)
    {
        auto* type = Unreal::Cast<Unreal::UClass>(item_class);
        auto* base = find<Unreal::UClass>(blueprint_item_path);
        if (!type || !base || !type->IsChildOf(base) || !live(world) || !live(pawn) || !live(controller)) return false;
        auto* use = base->GetFunctionByNameInChain(entries->use_primary);
        // Opening the recipe never spawns the item actor, whose BeginPlay may be authored by a child.
        if (!use || use->GetOuterPrivate() != base || type->GetFunctionByNameInChain(entries->use_primary) != use ||
            stock_use_is_quest_objective(save, field<Unreal::FMapProperty>(save, STR("ActiveQuests")), type) != false)
            return false;
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        auto* recipe = field<Unreal::FIntProperty>(defaults, STR("Crafting Index"));
        auto* title = field<Unreal::FTextProperty>(defaults, STR("Title"));
        auto* notes = field<Unreal::FTextProperty>(defaults, STR("Notes"));
        auto* widget = find<Unreal::UClass>(blueprint_widget_path);
        auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        auto* submerged = field<Unreal::FBoolProperty>(pawn, STR("HeadUnderWater"));
        if (!category || category->GetPropertyValueInContainer(defaults) != 9 || !stacks ||
            stacks->GetPropertyValueInContainer(defaults) || !recipe || !title || !notes || !widget ||
            !dead || dead->GetPropertyValueInContainer(pawn) || !submerged || submerged->GetPropertyValueInContainer(pawn))
            return false;
        const int index = recipe->GetPropertyValueInContainer(defaults);
        if (!stock_blueprint_recipe(widget->GetClassDefaultObject().Get(), index)) return false;

        auto* library = find<Unreal::UObject>(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        auto* create = find<Unreal::UFunction>(STR("/Script/UMG.WidgetBlueprintLibrary:Create"));
        const auto menu_name = Unreal::FName{STR("AddMenu")};
        auto* add = controller ? controller->GetFunctionByNameInChain(menu_name) : nullptr;
        auto* close = cursor ? nullptr : stock_no_args(manager, Unreal::FName{STR("CloseContextMenu")});
        struct CreateArgs { Unreal::UObject* world; Unreal::UClass* type; Unreal::UObject* controller; Unreal::UObject* result{}; };
        const auto param = [](auto* property, std::size_t offset) {
            return property && property->GetOffset_Internal() == offset && property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                !property->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
        };
        auto* output = field<Unreal::FObjectProperty>(create, STR("ReturnValue"));
        if (!library || !create || create->GetOuterPrivate() != library->GetClassPrivate() ||
            !create->HasAllFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Static) ||
            create->GetNumParms() != 4 || create->GetParmsSize() != sizeof(CreateArgs) ||
            !param(field<Unreal::FObjectProperty>(create, STR("WorldContextObject")), offsetof(CreateArgs, world)) ||
            !param(field<Unreal::FClassProperty>(create, STR("WidgetType")), offsetof(CreateArgs, type)) ||
            !param(field<Unreal::FObjectProperty>(create, STR("OwningPlayer")), offsetof(CreateArgs, controller)) ||
            !output || output != create->GetReturnProperty() || output->GetOffset_Internal() != offsetof(CreateArgs, result) ||
            !add || add->GetOuterPrivate() != controller->GetClassPrivate() || add->GetNumParms() != 1 ||
            add->GetParmsSize() != sizeof(Unreal::UObject*) || add->GetReturnProperty() ||
            add->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !param(field<Unreal::FObjectProperty>(add, STR("Menu")), 0) || (!cursor && !close)) return false;

        // Stock blueprints only display a recipe and return the backpack row.
        // Open that stock page without spawning a transient item or taking its card.
        if (!iteration.OriginalFunctionCallPrevented()) iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return true;
        const Unreal::FWeakObjectPtr inventory_manager{manager};
        CreateArgs args{world, widget, controller};
        library->ProcessEvent(create, &args);
        if (!live(args.result) || args.result->GetClassPrivate() != widget || !same_widget_player(args.result, controller, pawn) ||
            inventory_manager.Get() != manager) return false;
        const Unreal::FWeakObjectPtr page{args.result};
        auto* page_index = field<Unreal::FIntProperty>(args.result, STR("CraftingIndex"));
        auto* page_title = field<Unreal::FTextProperty>(args.result, STR("Title"));
        auto* page_text = field<Unreal::FTextProperty>(args.result, STR("Page_Text"));
        if (!page_index || !page_title || !page_text) return false;
        page_index->SetPropertyValueInContainer(args.result, index);
        page_title->CopyCompleteValue(page_title->ContainerPtrToValuePtr<void>(args.result), title->ContainerPtrToValuePtr<void>(defaults));
        page_text->CopyCompleteValue(page_text->ContainerPtrToValuePtr<void>(args.result), notes->ContainerPtrToValuePtr<void>(defaults));
        if (!cursor) manager->ProcessEvent(close, nullptr);
        if (inventory_manager.Get() == manager && finish() && page.Get() == args.result)
            controller->ProcessEvent(add, &args.result);
        return true;
    }

    bool read_guest_blueprint(Unreal::UObject* manager, Unreal::UObject* save, Unreal::UObject* item_class, bool cursor,
                              Iteration& iteration)
    {
        if (Clock::now() >= host_drop_scope.expires) return false;
        auto* controller = scope.controller.Get();
        return open_guest_blueprint(manager, save, item_class, cursor, scope.world.Get(), scope.pawn.Get(),
            controller, iteration, [&] {
                if (cursor)
                {
                    guest_use_cursor = {};
                    clear_stash_cursor(manager);
                }
                if (scope.controller.Get() != controller || canonical_host_save() != save || !qualified_drop_seat(false))
                    return false;
                auto* screen = object_field(manager, STR("ParentScreen"));
                return exact_drop_screen(manager, screen, object_field(screen, STR("BackpackPanel")));
            });
    }

    void queue_guest_stack_merge(Unreal::UObject* manager, Unreal::UObject* screen, Unreal::UObject* panel,
                                 Unreal::UObject* save, const ItemView& held, Unreal::UFunction* function,
                                 const void* parameters, Clock::time_point now)
    {
        auto* index = field<Unreal::FIntProperty>(function, STR("Index"));
        auto* cards = field<Unreal::FArrayProperty>(panel, STR("Cards"));
        auto* element = cards ? Unreal::CastField<Unreal::FObjectProperty>(cards->GetInner()) : nullptr;
        auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
        if (!parameters || !index || index->GetOffset_Internal() != 8 || function->GetParmsSize() < 12 ||
            !index->HasAnyPropertyFlags(Unreal::CPF_Parm) || index->HasAnyPropertyFlags(Unreal::CPF_OutParm) ||
            !element || !holding || !holding->GetPropertyValueInContainer(manager)) return;
        const int slot = index->GetPropertyValueInContainer(parameters);
        Unreal::FScriptArrayHelper widgets(cards, cards->ContainerPtrToValuePtr<void>(panel));
        if (slot < 0 || slot >= widgets.Num() || widgets.Num() > inventory_limit) return;
        auto* card = object_value(element, widgets.GetRawPtr(slot));
        if (!exact_class(card, card_path) || !same_widget_player(card) ||
            object_field(card, STR("ItemManager")) != manager) return;
        const auto target = card_item(card);
        if (target.panel != panel) return;
        Guid source{}, destination{};
        auto* source_type = Unreal::Cast<Unreal::UClass>(exact_guest_cursor_item(save, held, source));
        if (source != guest_use_cursor.held || !source_type || !silverfish::drop_item_class::stacks(source_type).value_or(false) ||
            exact_guest_cursor_item(save, target, destination) != source_type || source == destination) return;
        auto* units = field<Unreal::FIntProperty>(held.structure, item_ammo_name);
        if (!units || held.structure != target.structure) return;
        const int count = units->GetPropertyValueInContainer(held.value);
        const int before = units->GetPropertyValueInContainer(target.value);
        if (count < 1 || before < 1 || before > INT32_MAX - count) return;
        host_drop_request = HostDropRequest{source, count, ++host_drop_sequence, false, now + request_lease,
                                            manager, screen, panel, "merge", before};
        host_drop_request->merge_destination = destination;
    }

    bool intercept_guest_use_cursor(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function,
                                    const void* parameters, const Unreal::FName& name, bool guarded)
    {
        const bool held_here = guest_use_cursor.held != Guid{} && guest_use_cursor.manager.Get() == manager;
        const bool landing = name == entries->insert_item || name == entries->use_held || name == entries->confirm_use;
        if (held_here && (name == entries->return_item || (landing && !guarded)) &&
            exact_class(manager, manager_path) && function->GetOuterPrivate() == manager->GetClassPrivate())
        {
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented())
            {
                guest_use_cursor = {};
                clear_stash_cursor(manager);
            }
            return true;
        }
        if (!guarded || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return false;
        const bool begin = name == entries->begin_take;
        const bool finish = name == entries->finish_take;
        const bool insert = name == entries->insert_item && held_here;
        const bool use = (name == entries->use_held || name == entries->confirm_use) && held_here;
        if (!(begin || finish || insert || use) || function->GetNumParms() != (insert ? 2 : 0)) return false;

        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* save = canonical_host_save();
        auto* pawn = scope.pawn.Get();
        auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
        auto* underwater = field<Unreal::FBoolProperty>(pawn, STR("HeadUnderWater"));
        const auto now = Clock::now();
        const auto ready = [&] {
            return now < host_drop_scope.expires && host_drop_sequence < max_drop_sequence &&
                   (!host_drop_request || now >= host_drop_request->expires) &&
                   dead && !dead->GetPropertyValueInContainer(pawn) && underwater &&
                   !underwater->GetPropertyValueInContainer(pawn);
        };
        if (begin || finish)
        {
            auto* card = object_field(manager, STR("HoveredCard"));
            const auto item = card_item(card);
            const auto source_slot = unequip_source_slot(manager, screen, item.panel);
            const bool nearby = card && selected_floor_card(manager, false) == card;
            Guid guid{};
            const bool source_card = source_slot ? object_field(item.panel, STR("ItemCard")) == card
                : item.panel == panel && array_has_widget(panel, STR("Cards"), card, false);
            const GuidFields fields(item.structure);
            if (nearby && fields.valid() &&
                live(object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value)))
                guid = fields.read(item.value);
            const bool selectable = !held_here && ready() && (nearby ? guid != Guid{} :
                source_card && same_widget_player(card) && object_field(card, STR("ItemManager")) == manager &&
                    exact_guest_cursor_item(save, item, guid, source_slot));
            if (begin && selectable)
            {
                guest_use_cursor = {manager, guid, {}, item.panel, source_slot, nearby};
                return true; // The stock hold timer is UI-only until FinalTakeItem.
            }
            iteration.PreventOriginalFunctionCall();
            if (finish && selectable && guest_use_cursor.manager.Get() == manager && guest_use_cursor.taking == guid &&
                guest_use_cursor.source.Get() == item.panel && guest_use_cursor.source_slot == source_slot)
            {
                guest_use_cursor.taking = {};
                guest_use_cursor.held = guid;
                if (!start_stock_cursor(manager, item)) guest_use_cursor = {};
            }
            else if (!held_here && guest_use_cursor.manager.Get() == manager)
            {
                guest_use_cursor = {};
                if (auto* cancel = stock_no_args(manager, entries->cancel_take)) manager->ProcessEvent(cancel, nullptr);
            }
            return true;
        }

        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return true;
        const auto item = inventory_item(manager, STR("HeldItem"));
        auto* target_field = insert ? field<Unreal::FObjectProperty>(function, STR("InventoryWidget")) : nullptr;
        auto* target = object_value(target_field, parameters);
        if (guest_use_cursor.nearby)
        {
            const auto guid = guest_use_cursor.held;
            const GuidFields fields(item.structure);
            if (ready() && target == panel && fields.valid() && fields.read(item.value) == guid)
                silverfish::native_authored_pickup::queue_nearby_pickup(screen, pawn, guid);
            guest_use_cursor = {};
            clear_stash_cursor(manager);
            return true;
        }
        if (insert && target == panel && !guest_use_cursor.source_slot)
        {
            if (ready() && guest_use_cursor.source.Get() == panel)
                queue_guest_stack_merge(manager, screen, panel, save, item, function, parameters, now);
            guest_use_cursor = {};
            clear_stash_cursor(manager);
            return true;
        }
        if (const auto source_slot = guest_use_cursor.source_slot)
        {
            const auto parm = [](auto* property, int offset) {
                return property && property->GetOffset_Internal() == offset &&
                    property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                    !property->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
            };
            auto* index = insert ? field<Unreal::FIntProperty>(function, STR("Index")) : nullptr;
            auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
            auto* allow = field<Unreal::FBoolProperty>(manager, STR("CanDropItems"));
            const bool to_floor = target && target == object_field(screen, STR("FloorPanel")) &&
                same_widget_player(target) && allow && allow->GetPropertyValueInContainer(manager);
            Guid guid{};
            auto* item_class = ready() && (target == panel || to_floor) && parm(target_field, 0) && parm(index, 8) &&
                holding && holding->GetPropertyValueInContainer(manager) &&
                function->GetParmsSize() >= 12 && function->GetParmsSize() <= 16 &&
                unequip_source_slot(manager, screen, guest_use_cursor.source.Get()) == source_slot
                ? exact_guest_cursor_item(save, item, guid, source_slot) : nullptr;
            auto* never_drop = field<Unreal::FBoolProperty>(item.structure, item_never_drop_name);
            const bool can_drop = to_floor && item_class && never_drop && !never_drop->GetPropertyValueInContainer(item.value) &&
                silverfish::drop_item_class::stacks(Unreal::Cast<Unreal::UClass>(item_class)) == false;
            if (item_class && guid == guest_use_cursor.held && (!to_floor || can_drop))
                host_drop_request = HostDropRequest{guid, 1, ++host_drop_sequence, false, now + request_lease, manager,
                    screen, panel, to_floor ? (*source_slot < 8 ? "quick_drop_drag_to_floor" : "worn_drop_drag_to_floor") : "unequip",
                    *source_slot + 1, selected_unequip_actor(save, item_class, *source_slot)};
            guest_use_cursor = {};
            clear_stash_cursor(manager);
            return true;
        }
        const auto target_slot = unequip_source_slot(manager, screen, target);
        const bool matches_player = !insert || (target && target == object_field(screen, STR("PlayerCard")) &&
                                                    same_widget_player(target));
        Guid guid{};
        auto* item_class = ready() && (matches_player || target_slot) ? exact_guest_cursor_item(save, item, guid) : nullptr;
        const auto worn = worn_destination(item_class);
        const auto destination = worn ? ((matches_player || target_slot == worn) ? worn : std::nullopt)
            : (target_slot && *target_slot < 8 ? target_slot : std::nullopt);
        const auto action = destination ? std::string_view{"equip"}
            : item_class && matches_player && !worn ? stock_backpack_use(item_class) : std::string_view{};
        if (action.empty() && !worn && matches_player && guid == guest_use_cursor.held && guest_use_cursor.source.Get() == panel &&
            read_guest_blueprint(manager, save, item_class, true, iteration)) return true;
        if (action == missing_contact_use && guid == guest_use_cursor.held &&
            show_missing_contact_confirmation(manager, save, item, Unreal::Cast<Unreal::UClass>(item_class), guid, true))
        {
            if (!guest_use_cursor.confirmation.Get()) clear_stash_cursor(manager);
            return true;
        }
        if (!action.empty() && guid == guest_use_cursor.held)
            host_drop_request = HostDropRequest{guid, 1, ++host_drop_sequence, false, now + request_lease,
                                                manager, screen, panel, action, destination ? *destination + 1 : 0};
        guest_use_cursor = {};
        clear_stash_cursor(manager);
        return true;
    }

    bool intercept_package_confirmation(Iteration& iteration, Unreal::UObject* manager, Unreal::UFunction* function)
    {
        static const Unreal::FName abort_use{STR("AbortUseItem")};
        const auto name = function->GetNamePrivate();
        if ((name != entries->confirm_use && name != abort_use) || scope.host ||
            guest_use_cursor.manager.Get() != manager || !guest_use_cursor.confirmation.Get() ||
            stock_no_args(manager, name) != function) return false;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return true;
        const auto now = Clock::now();
        auto* screen = object_field(manager, STR("ParentScreen"));
        auto* panel = object_field(screen, STR("BackpackPanel"));
        auto* save = canonical_host_save();
        if (name == entries->confirm_use && top_stock_menu() == guest_use_cursor.confirmation.Get() &&
            exact_drop_screen(manager, screen, panel, false) && qualified_drop_seat(false) &&
            host_drop_scope_matches(save) && now < host_drop_scope.expires && host_drop_sequence < max_drop_sequence &&
            (!host_drop_request || now >= host_drop_request->expires))
        {
            const auto item = inventory_item(manager, STR("HeldItem"));
            Guid guid{};
            auto* type = Unreal::Cast<Unreal::UClass>(exact_guest_cursor_item(save, item, guid));
            auto* pawn = scope.pawn.Get();
            auto* dead = field<Unreal::FBoolProperty>(pawn, STR("Dead"));
            auto* underwater = field<Unreal::FBoolProperty>(pawn, STR("HeadUnderWater"));
            if (guid == guest_use_cursor.held && silverfish::native_guest_consumable::qualifies_missing_contact_package(type) &&
                dead && !dead->GetPropertyValueInContainer(pawn) && underwater && !underwater->GetPropertyValueInContainer(pawn))
                host_drop_request = HostDropRequest{guid, 1, ++host_drop_sequence, false, now + request_lease,
                    manager, screen, panel, missing_contact_use, 1};
        }
        clear_stash_cursor(manager);
        guest_use_cursor = {};
        return true;
    }

    void intercept(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, const void* parameters)
    {
        if (!scope.address || !context || !function || !entries || iteration.OriginalFunctionCallPrevented())
        {
            return;
        }
        const auto name = function->GetNamePrivate();
        if (!scope.host && !resident_transport.scope.empty() &&
            (name == entries->save_stash || name == entries->interact_stash) &&
            function->GetOuterPrivate() && function->GetOuterPrivate()->GetFName() == entries->stash_owner)
        {
            namespace items = silverfish::native_guest_item;
            auto* owner = find<Unreal::UClass>(stash_actor_path);
            auto* pawn = scope.pawn.Get();
            if (owner && function->GetOuterPrivate() == owner && context->IsA(owner) &&
                silverfish::native_interaction_input::resident_loose_pickup_active(pawn))
            {
                if (name == entries->save_stash && !function->GetNumParms() && !function->GetReturnProperty())
                    items::note_resident_stash_save(context);
                else if (parameters && function->GetNumParms() == 2 && function->GetParmsSize() == 2 * sizeof(void*) &&
                    !function->GetReturnProperty())
                {
                    auto* player = field<Unreal::FObjectProperty>(function, STR("Player"));
                    auto* focus = field<Unreal::FObjectProperty>(function, STR("HitComponent"));
                    auto* component = object_value(focus, parameters);
                    if (object_value(player, parameters) == pawn && component && object_field(pawn, STR("InteractionTarget_Component")) == component &&
                        component->GetOuterPrivate() == context)
                        items::open_resident_stash(pawn, resident_transport.save.Get(), context);
                }
            }
        }
        if (!scope.host && !resident_transport.scope.empty() && (
            name == entries->action_equip || name == entries->action_unequip || name == entries->equip_to_slot ||
            std::ranges::find(entries->stash_mutations, name) != entries->stash_mutations.end()))
        {
            auto* manager = exact_class(context, manager_path) ? context :
                exact_class(context, equipment_slot_path) ? object_field(context, STR("ItemManager")) : nullptr;
            auto* screen = object_field(manager, STR("ParentScreen"));
            if (exact_class(screen, stash_screen_path) && manager == object_field(screen, STR("ItemManager")) &&
                same_widget_player(manager) && same_widget_player(screen) && (
                    context != manager || name == entries->action_equip || name == entries->action_unequip ||
                    name == entries->equip_to_slot))
            {
                iteration.PreventOriginalFunctionCall();
                return;
            }
        }
        if (!scope.host && !resident_transport.scope.empty() && (
            name == entries->begin_take || name == entries->finish_take || name == entries->final_split ||
            name == entries->quick_move || name == entries->backpack_quick_split || name == entries->backpack_quick_stack))
        {
            auto* screen = object_field(context, STR("ParentScreen"));
            auto* panel = object_field(screen, STR("BackpackPanel"));
            auto* pawn = scope.pawn.Get();
            if (exact_drop_screen(context, screen, panel, false) && function->GetOuterPrivate() == context->GetClassPrivate() &&
                silverfish::native_interaction_input::resident_loose_pickup_active(pawn))
            {
                auto* card = name == entries->final_split ?
                    object_field(object_field(context, STR("SplitStackPopup")), STR("ItemCard")) :
                    object_field(context, STR("HoveredCard"));
                if (exact_class(card, card_path) && same_widget_player(card) &&
                    object_field(card, STR("InventoryWidget")) == panel && object_field(card, STR("ItemManager")) == context)
                {
                    const auto row = card_item(card);
                    auto* type = Unreal::Cast<Unreal::UClass>(
                        object_value(field<Unreal::FClassProperty>(row.structure, item_class_name), row.value));
                    auto* defaults = type ? type->GetClassDefaultObject().Get() : nullptr;
                    auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
                    if (stacks && stacks->GetPropertyValueInContainer(defaults))
                        silverfish::native_guest_item::begin_resident_backpack(pawn, resident_transport.save.Get());
                }
            }
        }
        if (context == opening_package_confirmation && name == entries->use_held) return;
        if (intercept_package_confirmation(iteration, context, function)) return;
        if (personal_preview)
        {
            auto& preview = *personal_preview;
            if (context == preview.manager) return;
            if ((name == entries->begin_play || name == entries->apply_effects) && live(context) &&
                context->GetClassPrivate() == preview.item_class && !context->HasAnyFlags(Unreal::RF_WasLoaded) &&
                static_cast<Unreal::AActor*>(context)->GetWorld() == preview.world &&
                object_field(context, STR("Owner")) == preview.pawn && object_field(context, STR("Instigator")) == preview.pawn)
            {
                if (name == entries->begin_play && function == preview.item_begin && function != preview.stock_begin)
                {
                    // The native deferred spawn sets Owner and Instigator before
                    // Blueprint BeginPlay. Keep derived world setup out of the
                    // temporary item while preserving the stock initializer.
                    iteration.PreventOriginalFunctionCall();
                    if (iteration.OriginalFunctionCallPrevented() && !preview.actor.Get())
                    {
                        preview.actor = context;
                        context->ProcessEvent(preview.stock_begin, nullptr);
                    }
                    return;
                }
                if (name == entries->apply_effects && object_field(context, STR("Player_Ref")) == preview.pawn &&
                    (preview.stock_begin == preview.item_begin || preview.actor.Get() == context))
                    preview.applied = true;
            }
        }
        if (intercept_stash(iteration, context, function, name, parameters)) return;
        const bool resident = !resident_transport.scope.empty();
        const auto guarded_inventory = [&] {
            if (resident) return false;
            if (!host_drop_scope.stock_inventory || !qualified_drop_seat(false) || !exact_class(context, manager_path) ||
                function->GetOuterPrivate() != context->GetClassPrivate() ||
                !host_drop_scope_matches(canonical_host_save())) return false;
            auto* screen = object_field(context, STR("ParentScreen"));
            return exact_drop_screen(context, screen, object_field(screen, STR("BackpackPanel")));
        };
        if (!resident)
        {
            if (name == entries->action_split && guarded_inventory())
            {
                auto* menu = object_field(context, STR("ItemContextMenu"));
                const auto selected = card_item(object_field(menu, STR("Item Card")));
                auto* item = object_value(field<Unreal::FClassProperty>(selected.structure, item_class_name), selected.value);
                auto* ammo = field<Unreal::FIntProperty>(selected.structure, item_ammo_name);
                if (selected.value && ammo && silverfish::native_guest_item::take_ammo_supported(
                        item, ammo->GetPropertyValueInContainer(selected.value)))
                {
                    intercept_backpack_action(iteration, context, function, true, "take-ammo");
                    return;
                }
            }
            if ((name == entries->return_item || name == entries->begin_take || name == entries->finish_take ||
                 name == entries->insert_item || name == entries->use_held || name == entries->confirm_use) &&
                intercept_guest_use_cursor(iteration, context, function, parameters, name, guarded_inventory())) return;
            const bool context_pickup = name == entries->action_pickup || name == entries->action_quick_move;
            if ((context_pickup || name == entries->quick_move) && guarded_inventory())
            {
                auto* card = selected_floor_card(context, context_pickup);
                if (context_pickup || card)
                {
                    iteration.PreventOriginalFunctionCall();
                    if (!iteration.OriginalFunctionCallPrevented() || !card || Clock::now() >= host_drop_scope.expires ||
                        function->GetNumParms() != 0 || function->GetReturnProperty() ||
                        function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return;
                    const auto item = card_item(card);
                    const GuidFields fields(item.structure);
                    if (fields.valid() && silverfish::native_authored_pickup::queue_nearby_pickup(
                            object_field(context, STR("ParentScreen")), scope.pawn.Get(), fields.read(item.value)) && context_pickup)
                    {
                        if (auto* close = stock_no_args(context, Unreal::FName(STR("CloseContextMenu"))))
                            context->ProcessEvent(close, nullptr);
                    }
                    return;
                }
            }
            if (name == entries->equip_to_slot && guarded_inventory() && parameters)
            {
                auto* slot = field<Unreal::FIntProperty>(function, STR("Slot"));
                if (slot && slot->GetOffset_Internal() == 0 && function->GetParmsSize() == sizeof(std::int32_t) &&
                    slot->HasAnyPropertyFlags(Unreal::CPF_Parm) && !slot->HasAnyPropertyFlags(Unreal::CPF_OutParm))
                {
                    const auto index = slot->GetPropertyValueInContainer(parameters);
                    if (index >= 0 && index < 8)
                    {
                        intercept_backpack_action(iteration, context, function, false, "equip", index);
                        return;
                    }
                }
            }
            if (name == entries->action_unequip && guarded_inventory())
            {
                intercept_backpack_action(iteration, context, function, true, "unequip");
                if (!iteration.OriginalFunctionCallPrevented()) iteration.PreventOriginalFunctionCall();
                return;
            }
            if (host_drop_scope.stock_inventory &&
                std::ranges::find(entries->guarded_inventory_actions, name) != entries->guarded_inventory_actions.end() &&
                guarded_inventory())
            {
                iteration.PreventOriginalFunctionCall();
                return;
            }
            if (name == entries->move_to_cursor && scope.host)
            {
                observe_host_split_cursor(context, function);
                return;
            }
            if (name == entries->clear_held && host_split_drag.manager.Get() == context)
                host_split_drag = {};
            if (name == entries->clear_held && guest_use_cursor.manager.Get() == context)
                guest_use_cursor = {};
            if (name == entries->insert_item)
            {
                intercept_drag_drop(iteration, context, function, parameters);
                return;
            }
            if (name == entries->drop_item || name == entries->action_drop)
            {
                intercept_backpack_action(iteration, context, function, name == entries->action_drop);
                return;
            }
            if (name == entries->action_equip)
            {
                if (!scope.host) intercept_backpack_action(iteration, context, function, true, "equip");
                return;
            }
            if (name == entries->sort_items)
            {
                intercept_backpack_sort(iteration, context, function);
                return;
            }
            if (name == entries->final_split || name == entries->position_split)
            {
                intercept_backpack_split(iteration, context, function, parameters);
                return;
            }
        }
        // Dropping a travel item on the character card can enter through
        // InsertItem directly, without a subsequent UseHeldItem callback.
        if (resident && scope.host && name == entries->insert_item && parameters &&
            exact_class(context, manager_path) && function->GetOuterPrivate() == context->GetClassPrivate() &&
            function->GetNumParms() == 2 && !function->GetReturnProperty() &&
            !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net))
        {
            auto* screen = object_field(context, STR("ParentScreen"));
            auto* card = object_field(screen, STR("PlayerCard"));
            auto* target = field<Unreal::FObjectProperty>(function, STR("InventoryWidget"));
            if (!card || !target || target->GetOffset_Internal() != 0 || object_value(target, parameters) != card ||
                !same_widget_player(card) || !exact_class(screen, inventory_screen_path) ||
                object_field(context, STR("ActiveReturnLocation")) != object_field(screen, STR("BackpackPanel"))) return;
            const auto cursor = manager_item(context, entries->use_held);
            if (!cursor.artifact || std::ranges::find(transport_artifacts, cursor.artifact) == transport_artifacts.end()) return;
            iteration.PreventOriginalFunctionCall();
            if (iteration.OriginalFunctionCallPrevented())
                record(*cursor.artifact, cursor, "use_held_item", context, true, {});
            return;
        }
        const bool manager = name == entries->action_use || name == entries->quick_move ||
                             name == entries->use_held || name == entries->confirm_use;
        const bool primary = name == entries->use_primary;
        const bool secondary = name == entries->use_secondary;
        const bool teleport = name == entries->teleport;
        const bool matrix_script = name == entries->matrix_script;
        const bool effects = name == entries->apply_effects;
        if (!(manager || primary || secondary || teleport || matrix_script || effects) || function->GetReturnProperty() ||
            function->GetNumParms() != (primary ? 2 : (secondary || matrix_script) ? 1 : 0) ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native) || function->HasAnyFunctionFlags(Unreal::FUNC_Net))
        {
            return;
        }

        const Artifact* artifact;
        ItemView candidate;
        std::string_view entry;
        std::optional<bool> held;
        if (manager)
        {
            if (!exact_class(context, manager_path) || function->GetOuterPrivate() != context->GetClassPrivate())
            {
                return;
            }
            candidate = manager_item(context, name);
            artifact = candidate.artifact;
            if (!resident && !artifact && !scope.host && name == entries->action_use)
            {
                auto* item_class = object_value(field<Unreal::FClassProperty>(candidate.structure, item_class_name), candidate.value);
                if (const auto use = stock_backpack_use(item_class); !use.empty())
                {
                    intercept_backpack_action(iteration, context, function, true, use);
                    return;
                }
                if (item_class && guarded_inventory())
                {
                    auto* menu = object_field(context, STR("ItemContextMenu"));
                    auto* card = object_field(menu, STR("Item Card"));
                    auto* screen = object_field(context, STR("ParentScreen"));
                    auto* panel = object_field(screen, STR("BackpackPanel"));
                    Guid guid{};
                    auto* save = canonical_host_save();
                    if (exact_class(menu, context_menu_path) && same_widget_player(menu) &&
                        object_field(menu, STR("ItemManager")) == context && same_widget_player(card) &&
                        object_field(card, STR("ItemManager")) == context && candidate.panel == panel &&
                        array_has_widget(panel, STR("Cards"), card, false) &&
                        exact_guest_cursor_item(save, candidate, guid) == item_class &&
                        read_guest_blueprint(context, save, item_class, false, iteration)) return;
                }
            }
            entry = name == entries->action_use ? "action_use" : name == entries->quick_move ? "quick_move" :
                name == entries->use_held ? "use_held_item" : "confirm_use_item";
            if (!artifact && guarded_inventory())
            {
                iteration.PreventOriginalFunctionCall();
                return;
            }
        }
        else
        {
            artifact = identify(context->GetClassPrivate());
            if (!artifact)
            {
                return;
            }
            if ((secondary || teleport || matrix_script) && artifact != &teleport_cube)
            {
                return;
            }
            auto* owner = function->GetOuterPrivate();
            const bool inherited = primary && (artifact == &stardust || artifact == &fruiting_stardust) &&
                                   owner && owner->GetPathName() == consumable_path;
            if (!inherited && owner != context->GetClassPrivate())
            {
                return;
            }
            if (matrix_script)
            {
                auto* script_entry = field<Unreal::FIntProperty>(function, STR("EntryPoint"));
                if (!parameters || !script_entry || script_entry->GetOffset_Internal() != 0) return;
                constexpr std::array blocked_entries{901, 2077, 2842, 4456, 4637};
                const auto number = script_entry->GetPropertyValueInContainer(parameters);
                if (std::ranges::find(blocked_entries, number) == blocked_entries.end()) return;
            }
            if (artifact == &teleport_cube && (primary || secondary))
            {
                auto* held_parameter = field<Unreal::FBoolProperty>(function, STR("Held"));
                if (parameters && held_parameter && held_parameter->GetOffset_Internal() == 0)
                    held = held_parameter->GetPropertyValueInContainer(parameters);
            }
            entry = primary ? "use_item_primary" : secondary ? "use_item_secondary" : teleport ? "teleport" :
                matrix_script ? "matrix_stock_script" : "apply_item_effects";
        }
        if (!artifact || !active_scope() ||
            (resident && (manager ? !same_widget_player(context) : !same_actor_player(context))))
        {
            return;
        }
        iteration.PreventOriginalFunctionCall();
        if (iteration.OriginalFunctionCallPrevented())
        {
            record(*artifact, candidate, entry, context, manager, held);
        }
    }

    int lua_enroll(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw())
        {
            if (hooks_ready.load(std::memory_order_acquire) && lua.get_stack_size() == 2 && lua.is_integer(1) && lua.is_bool(2))
            {
                const auto host = lua.get_bool(2);
                const auto address = lua.get_integer(1);
                accepted = address > 0 && enroll(static_cast<std::uintptr_t>(address), host);
            }
            if (!accepted)
            {
                scope = {};
                transport_request.reset();
                matrix_inputs = {};
                clear_host_drop();
            }
        }
        lua.set_bool(accepted);
        return 1;
    }

    int lua_clear(const Lua&)
    {
        silverfish::native_transport::clear_scope();
        return 0;
    }

    int lua_status(const Lua& lua)
    {
        const bool game_thread = Unreal::IsInGameThreadRaw();
        const Receipt observed = game_thread ? receipt : Receipt{};
        lua.set_bool(game_thread && hooks_ready.load(std::memory_order_acquire));
        lua.set_integer(observed.count);
        lua.set_string(observed.role);
        lua.set_string(observed.item);
        lua.set_string(observed.entry);
        lua.set_string(observed.reason);
        return 6;
    }

    int probe_result(const Lua& lua, bool ok, std::string_view detail)
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        return 2;
    }

    int report_transport_request(const Lua& lua, bool ok, std::string_view detail, std::string_view entry = {})
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        lua.set_string(entry);
        return 3;
    }

    int lua_take_matrix_request(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            !current_host_argument(lua.get_integer(1)))
            return report_transport_request(lua, false, "current_transport_host_required");
        if (!transport_request || transport_request->kind != TransportKind::Matrix)
            return report_transport_request(lua, false, "no_matrix_request");

        const auto request = *transport_request;
        auto* save = canonical_host_save();
        if (!request_current(request, save))
        {
            transport_request.reset();
            return report_transport_request(lua, false, "stale_matrix_request");
        }
        if (Clock::now() < request.ready_after)
            return report_transport_request(lua, false, "matrix_input_waiting");

        transport_request.reset();
        if (!transport_use_eligible(scope.pawn.Get()))
            return report_transport_request(lua, false, "stock_transport_use_ineligible");
        Guid current_guid{};
        const auto error = equipped_matrix_guid(save, request.equipped_actor.Get(), current_guid);
        if (!error.empty()) return report_transport_request(lua, false, error);
        if (current_guid != request.guid)
            return report_transport_request(lua, false, "equipped_matrix_guid_changed");

        const auto guid = format_guid(request.guid);
        return report_transport_request(lua, true, {guid.data(), guid.size()}, request.entry);
    }

    int lua_inspect_matrix(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_string(2))
            return probe_result(lua, false, "host_and_matrix_guid_required_on_game_thread");
        const auto address = lua.get_integer();
        Guid guid{};
        if (!parse_guid(lua.get_string(), guid)) return probe_result(lua, false, "invalid_matrix_guid");
        if (!current_host_argument(address)) return probe_result(lua, false, "current_transport_host_required");

        MatrixInventory inventory;
        const auto error = locate_matrix(canonical_host_save(), guid, inventory);
        if (!error.empty()) return probe_result(lua, false, error);
        return inventory.row ? probe_result(lua, true, "present") : probe_result(lua, false, "owned_matrix_guid_required");
    }

    template <TransportKind kind>
    int lua_take_transport_request(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            !current_host_argument(lua.get_integer(1)))
        {
            return report_transport_request(lua, false, "current_transport_host_required");
        }
        if (!transport_request || transport_request->kind != kind)
        {
            return report_transport_request(lua, false, transport_status(kind, "no_gold_request", "no_blue_request",
                                                                         "no_stardust_request", "no_red_request", "no_green_request",
                                                                         "no_fruiting_stardust_request", "no_purple_request"));
        }
        const auto request = *transport_request;
        transport_request.reset();
        auto* save = canonical_host_save();
        if (!request_current(request, save))
        {
            return report_transport_request(lua, false, transport_status(kind, "stale_gold_request", "stale_blue_request",
                                                                         "stale_stardust_request", "stale_red_request", "stale_green_request",
                                                                         "stale_fruiting_stardust_request", "stale_purple_request"));
        }
        TransportInventory match;
        if (const auto error = locate_transport(save, kind, request.guid, match); !error.empty())
        {
            return report_transport_request(lua, false, error);
        }
        if (!match.record)
        {
            return report_transport_request(lua, false, owned_backpack_required(kind));
        }
        const auto guid = format_guid(request.guid);
        return report_transport_request(lua, true, {guid.data(), guid.size()}, request.entry);
    }

    [[nodiscard]] std::string_view transport_inventory_argument(const Lua& lua, TransportKind kind, Guid& guid, TransportInventory& match)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_string(2))
        {
            return transport_status(kind, "host_and_gold_guid_required_on_game_thread", "host_and_blue_guid_required_on_game_thread",
                                    "host_and_stardust_guid_required_on_game_thread", "host_and_red_guid_required_on_game_thread",
                                    "host_and_green_guid_required_on_game_thread", "host_and_fruiting_stardust_guid_required_on_game_thread",
                                    "host_and_purple_guid_required_on_game_thread");
        }
        if (!parse_guid(lua.get_string(2), guid))
        {
            return transport_status(kind, "invalid_gold_guid", "invalid_blue_guid", "invalid_stardust_guid",
                                    "invalid_red_guid", "invalid_green_guid", "invalid_fruiting_stardust_guid", "invalid_purple_guid");
        }
        if (!current_host_argument(lua.get_integer(1)))
        {
            return "current_transport_host_required";
        }
        return locate_transport(canonical_host_save(), kind, guid, match);
    }

    [[nodiscard]] Unreal::UFunction* stock_no_args(Unreal::UObject* object, const Unreal::FName& name)
    {
        auto* function = object->GetFunctionByNameInChain(name);
        return function && function->GetOuterPrivate() == object->GetClassPrivate() && function->GetNumParms() == 0 &&
               !function->GetReturnProperty() && !function->HasAnyFunctionFlags(Unreal::FUNC_Native) &&
               !function->HasAnyFunctionFlags(Unreal::FUNC_Net) ? function : nullptr;
    }

    template <bool host>
    int lua_set_drop(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw())
        {
            const bool stock = !host && lua.get_stack_size() == 4 && lua.is_bool(4);
            if ((stock || lua.get_stack_size() == (host ? 2 : 3)) && lua.is_integer(1) && lua.is_string(2) &&
                (host || lua.is_integer(3)))
            {
                // LuaMadeSimple getters remove the value, so take arguments from the top down.
                const bool stock_inventory = stock && lua.get_bool(4);
                const auto view_address = host ? 0 : lua.get_integer(3);
                const std::string epoch{lua.get_string(2)};
                const auto pawn = lua.get_integer(1);
                auto* save = canonical_host_save();
                if (save && drop_epoch_valid(epoch) && pawn > 0 && scope.address == static_cast<std::uintptr_t>(pawn) &&
                    hooks_ready.load(std::memory_order_acquire) && qualified_drop_seat(host) && Clock::now() < scope.expires &&
                    (host || (view_address > 0 && reinterpret_cast<std::uintptr_t>(save) == static_cast<std::uintptr_t>(view_address))))
                {
                    if (!host_drop_scope_matches(save) || !std::ranges::equal(epoch, host_drop_scope.epoch))
                        clear_host_drop();
                    std::ranges::copy(epoch, host_drop_scope.epoch.begin());
                    host_drop_scope.pawn = scope.pawn.Get();
                    host_drop_scope.world = scope.world.Get();
                    host_drop_scope.save = save;
                    host_drop_scope.generation = scope.generation;
                    host_drop_scope.expires = Clock::now() + scope_lease;
                    host_drop_scope.stock_inventory = stock_inventory;
                    accepted = true;
                }
            }
            if (!accepted) clear_host_drop();
        }
        lua.set_bool(accepted);
        return 1;
    }

    int lua_clear_host_drop(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw()) clear_host_drop();
        return 0;
    }

    Unreal::UObject* make_personal_preview_save(Unreal::UClass* save_class)
    {
        auto* statics = find<Unreal::UObject>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* create = find<Unreal::UFunction>(STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"));
        auto* input = field<Unreal::FClassProperty>(create, STR("SaveGameClass"));
        auto* output = field<Unreal::FObjectProperty>(create, STR("ReturnValue"));
        struct Arguments { Unreal::UClass* type; Unreal::UObject* result{}; } args{save_class};
        if (!statics || !create || !create->HasAnyFunctionFlags(Unreal::FUNC_Native) || create->GetNumParms() != 2 ||
            create->GetParmsSize() != sizeof(args) || !input || input->GetOffset_Internal() != 0 ||
            !output || output != create->GetReturnProperty() || output->GetOffset_Internal() != offsetof(Arguments, result))
            return nullptr;
        statics->ProcessEvent(create, &args);
        return live(args.result) && args.result->GetClassPrivate() == save_class ? args.result : nullptr;
    }

    std::optional<bool> stock_use_is_quest_objective(Unreal::UObject* save, Unreal::FMapProperty* map, Unreal::UClass* item)
    {
        auto* key = map ? Unreal::CastField<Unreal::FNameProperty>(map->GetKeyProp()) : nullptr;
        auto* row = map ? Unreal::CastField<Unreal::FStructProperty>(map->GetValueProp()) : nullptr;
        auto* type = row ? row->GetStruct().Get() : nullptr;
        auto* objectives = field<Unreal::FArrayProperty>(type, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
        auto* objective = objectives ? Unreal::CastField<Unreal::FClassProperty>(objectives->GetInner()) : nullptr;
        if (!key || !row || !objective || key->GetOffset_Internal() != 0 || objective->GetOffset_Internal() != 0)
            return {};
        const auto layout = Unreal::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), row->GetSize(), row->GetMinAlignment());
        if (row->GetOffset_Internal() != layout.ValueOffset) return {};
        const auto* quests = map->ContainerPtrToValuePtr<Unreal::FScriptMap>(save);
        const int extent = quests->GetMaxIndex();
        if (quests->Num() < 0 || quests->Num() > extent || extent > inventory_limit) return {};
        for (int index = 0; index < extent; ++index)
        {
            if (!quests->IsValidIndex(index)) continue;
            const auto* entry = quests->GetData(index, layout);
            if (!entry) return {};
            const auto* quest = row->ContainerPtrToValuePtr<void>(entry);
            Unreal::FScriptArrayHelper requested(objectives, objectives->ContainerPtrToValuePtr<void>(quest));
            if (requested.Num() < 0 || requested.Num() > inventory_limit) return {};
            for (int position = 0; position < requested.Num(); ++position)
                if (objective->GetObjectPropertyValue(requested.GetRawPtr(position)) == item) return true;
        }
        return false;
    }

    std::optional<std::array<int, 3>> personal_flag_deltas(Unreal::FMapProperty* flags,
        Unreal::FScriptMap* before, Unreal::FScriptMap* after, std::string& reason)
    {
        if (flags->Identical(before, after)) return std::array{0, 0, 0};
        auto* key = Unreal::CastField<Unreal::FNameProperty>(flags->GetKeyProp());
        auto* number = Unreal::CastField<Unreal::FIntProperty>(flags->GetValueProp());
        if (!key || !number || key->GetOffset_Internal() != 0 || !key->HasAnyPropertyFlags(Unreal::CPF_HasGetValueTypeHash) ||
            before->Num() < 0 || before->Num() > before->GetMaxIndex() || before->GetMaxIndex() > inventory_limit ||
            after->Num() < before->Num() || after->Num() > before->Num() + 5 ||
            after->Num() > after->GetMaxIndex() || after->GetMaxIndex() > inventory_limit)
        {
            reason = std::format("flag count {} to {}", before->Num(), after->Num());
            return {};
        }
        const auto layout = Unreal::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), number->GetSize(), number->GetMinAlignment());
        if (number->GetOffset_Internal() != layout.ValueOffset) return {};

        const Unreal::FName fatigue{STR("Player_Fatigue")}, intox{STR("Player_Intox")}, sickness{STR("Sickness")};
        const Unreal::FName artifact_value{STR("Artifact_Value")}, gear_level{STR("Gear_Level")};
        const auto find = [&](Unreal::FScriptMap* entries, const Unreal::FName& name) {
            return entries->FindValue(&name, layout,
                [&](const void* value) { return key->GetValueTypeHash(value); },
                [&](const void* first, const void* second) { return key->Identical(first, second); });
        };
        // The stock graph may add an explicit zero to an absent personal flag.
        // Every unrelated flag must still have its original key and value.
        int preserved = 0;
        std::array<int, 3> differences{};
        for (int index = 0; index < after->GetMaxIndex(); ++index)
        {
            if (!after->IsValidIndex(index)) continue;
            const auto* entry = after->GetData(index, layout);
            if (!entry) return {};
            const auto name = key->GetPropertyValue(entry);
            const auto actual = number->GetPropertyValueInContainer(entry);
            const auto* previous = find(before, name);
            preserved += previous != nullptr;
            const int original = previous ? number->GetPropertyValue(previous) : 0;
            if (name == fatigue || name == intox)
            {
                if (original < 0 || original > 100 || actual < 0 || actual > 100)
                {
                    reason = std::format("personal value {} to {}", original, actual);
                    return {};
                }
                differences[name == fatigue ? 0 : 1] = actual - original;
            }
            else if (name == sickness)
            {
                const auto delta = static_cast<std::int64_t>(actual) - original;
                if (delta < -120 || delta > 120) return {};
                differences[2] = static_cast<int>(delta);
            }
            // Stock inventory compilation recalculates these two values from
            // the scratch inventory. They are not consumable effects to replay.
            else if (name == artifact_value || name == gear_level)
                continue;
            else if (!previous || actual != original)
            {
                reason = RC::to_utf8_string(name.ToString());
                return {};
            }
        }
        if (preserved != before->Num()) return {};
        return differences;
    }

    enum class StockCall { event, internal, script };

    struct ResidentUseProperty
    {
        Unreal::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };

    using ResidentUseValue = std::unique_ptr<void, ResidentUseProperty>;

    ResidentUseValue copy_use_property(Unreal::FProperty* property, Unreal::UObject* save)
    {
        ResidentUseValue copy(property->AllocateAndInitializeValue(), ResidentUseProperty{property});
        if (copy) property->CopyCompleteValue(copy.get(), property->ContainerPtrToValuePtr<void>(save));
        return copy;
    }

    struct ResidentUseContinuation
    {
        Unreal::FWeakObjectPtr actor, callback;
        int entry{};
        Clock::time_point expires;
    };

    struct ResidentUseAttempt
    {
        StockCall call{};
        const Unreal::FFrame* frame{};
        Unreal::UFunction* trigger{};
        Unreal::UFunction* effects{};
        Unreal::FWeakObjectPtr manager, type;
        Guid guid{};
        std::string path;
        int depth{}, count{}, pack_size{};
        std::array<Unreal::FDoubleProperty*, 4> vitals{};
        std::array<double, 4> before{};
        Unreal::FMapProperty* flags{};
        ResidentUseValue initial_flags;
        ResidentUseValue initial_timed_effects;
        Unreal::FWeakObjectPtr packet_actor;
        std::vector<ResidentUseContinuation> continuations;
        int packet_raw_count{};
        bool packet{};
        bool mail{};
        bool applied{};
    };

    struct ResidentUseEffects
    {
        std::array<double, 4> vitals{};
        std::array<int, 3> flags{};
        std::map<std::string, std::string> timed;
    };

    struct DelayedResidentUse
    {
        ResidentUseAttempt used;
        ResidentUseEffects effects;
    };

    struct ResidentUseRecord
    {
        std::uint64_t sequence;
        std::string body;
        std::optional<DelayedResidentUse> delayed{};
    };

    struct ResidentUseCallback
    {
        std::uint64_t sequence;
        Unreal::FWeakObjectPtr actor, function;
        StockCall call;
        const Unreal::FFrame* frame{};
        int depth{};
    };

    struct ResidentUseDrag
    {
        Unreal::FWeakObjectPtr manager, item_class;
        Guid guid{};
        int count{};
    };

    struct ResidentPacketUse
    {
        Unreal::FWeakObjectPtr actor, type;
        Clock::time_point expires;
        Guid guid{};
        std::string path;
        int raw_count{};
    };

    struct ResidentPacketGrant
    {
        ResidentPacketUse opened;
        StockCall call{};
        const Unreal::FFrame* frame{};
        int depth{};
        ResidentUseValue backpack;
        std::array<Unreal::FWeakObjectPtr, 16> rewards;
    };

    struct ResidentUseScope
    {
        Unreal::FWeakObjectPtr world, pawn, controller, instance, save, screen, manager, panel;
        std::uintptr_t manager_address{}; // Reject unrelated callbacks without resolving a weak pointer.
        std::string session, visit, map, scope;
        std::optional<ResidentUseAttempt> attempt;
        ResidentUseDrag drag;
        Unreal::UFunction* packet_callback{};
        std::deque<ResidentPacketUse> packets;
        std::optional<ResidentPacketGrant> packet_grant;
        std::deque<ResidentUseRecord> pending;
        std::optional<ResidentUseCallback> use_callback;
        std::uint64_t latest_vitals_use{};
        Clock::time_point next_delay_lookup{};
    };

    constexpr std::size_t max_pending_resident_uses = 64;
    thread_local ResidentUseScope resident_use;
    thread_local std::uint64_t resident_use_sequence{};
    std::array<Hook::GlobalCallbackId, 3> resident_use_posts{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};
    bool resident_use_hooks_ready{};
    struct ResidentDelayHook
    {
        Unreal::FWeakObjectPtr function;
        Unreal::CallbackId id{Unreal::InvalidCallbackId};
    };
    std::array<ResidentDelayHook, 2> resident_delay_hooks;

    bool current_resident_use()
    {
        auto* world = static_cast<Unreal::UWorld*>(resident_use.world.Get());
        auto* save = resident_use.save.Get();
        auto* pawn = resident_use.pawn.Get();
        auto* instance = resident_use.instance.Get();
        return world && live(save) && live(pawn) && live(instance) &&
            silverfish::native_guest_join::ordinary_visit_matches(world, resident_use.session,
                resident_use.visit, resident_use.map, resident_use.scope) &&
            static_cast<Unreal::AActor*>(pawn)->GetWorld() == world &&
            object_field(pawn, STR("Controller")) == resident_use.controller.Get() &&
            object_field(pawn, STR("Save")) == save && object_field(instance, STR("SaveSlot_Ref")) == save;
    }

    bool exact_resident_use_menu(Unreal::UObject* manager, bool top_only = true)
    {
        auto* screen = resident_use.screen.Get();
        auto* panel = resident_use.panel.Get();
        auto* controller = resident_use.controller.Get();
        auto* pawn = resident_use.pawn.Get();
        auto* index = field<Unreal::FIntProperty>(panel, STR("InventoryIndex"));
        return manager == resident_use.manager.Get() && live(screen) && live(panel) && live(controller) &&
            object_field(manager, STR("ParentScreen")) == screen &&
            object_field(screen, STR("ItemManager")) == manager && object_field(screen, STR("BackpackPanel")) == panel &&
            object_field(panel, STR("ItemManager")) == manager &&
            object_field(panel, STR("Target")) == resident_use.instance.Get() &&
            index && index->GetPropertyValueInContainer(panel) == 0 &&
            array_has_widget(controller, STR("MenuStack"), screen, top_only) &&
            same_widget_player(manager, controller, pawn);
    }

    struct ResidentUseRow
    {
        int pack_size;
        std::optional<int> ammo;
        const void* value{}; // Borrowed until stock code changes the backpack.
    };

    std::optional<ResidentUseRow> resident_use_row(Unreal::UObject* save, Unreal::UScriptStruct* type,
        Unreal::UClass* item, const Guid& guid)
    {
        auto* backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        if (!backpack || !equipment || !item_struct(backpack->GetInner(), type) ||
            !item_struct(equipment->GetInner(), type) || !item_struct(helmet, type) || !item_struct(armor, type))
            return {};

        const GuidFields identity(type);
        auto* classes = field<Unreal::FClassProperty>(type, item_class_name);
        auto* ammo = field<Unreal::FIntProperty>(type, item_ammo_name);
        if (!identity.valid() || !classes || !ammo || identity.read(helmet->ContainerPtrToValuePtr<void>(save)) == guid ||
            identity.read(armor->ContainerPtrToValuePtr<void>(save)) == guid) return {};

        Unreal::FScriptArrayHelper pack(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        Unreal::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (pack.Num() < 0 || pack.Num() > inventory_limit || slots.Num() < 0 || slots.Num() > inventory_limit) return {};
        for (int index = 0; index < slots.Num(); ++index)
            if (identity.read(slots.GetRawPtr(index)) == guid) return {};

        ResidentUseRow found{pack.Num(), {}};
        for (int index = 0; index < pack.Num(); ++index)
        {
            const auto* row = pack.GetRawPtr(index);
            if (identity.read(row) != guid) continue;
            if (found.ammo || object_value(classes, row) != item) return {};
            found.ammo = ammo->GetPropertyValueInContainer(row);
            found.value = row;
        }
        return found;
    }

#include "resident_stock_drop.inc"
#include "resident_sealed_package.inc"

    struct ResidentInventoryInsert
    {
        Unreal::UObject* widget;
        std::int32_t index;
    };

    Unreal::UFunction* resident_inventory_insert(Unreal::UObject* manager)
    {
        auto* function = manager->GetClassPrivate()->GetFunctionByNameInChain(entries->insert_item);
        auto* target = field<Unreal::FObjectProperty>(function, STR("InventoryWidget"));
        auto* index = field<Unreal::FIntProperty>(function, STR("Index"));
        const auto input = [](Unreal::FProperty* parameter, int offset) {
            return parameter && parameter->GetOffset_Internal() == offset && parameter->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                !parameter->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
        };
        if (!function || function->GetOuterPrivate() != manager->GetClassPrivate() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            function->GetNumParms() != 2 || function->GetReturnProperty() ||
            function->GetParmsSize() < offsetof(ResidentInventoryInsert, index) + sizeof(std::int32_t) ||
            function->GetParmsSize() > sizeof(ResidentInventoryInsert) ||
            !input(target, offsetof(ResidentInventoryInsert, widget)) ||
            !input(index, offsetof(ResidentInventoryInsert, index))) return nullptr;
        return function;
    }

    bool resident_use_avatar_slot(Unreal::UObject* manager, Unreal::UFunction* function, const void* parameters)
    {
        if (!parameters || function != resident_inventory_insert(manager)) return false;
        auto* card = object_value(field<Unreal::FObjectProperty>(function, STR("InventoryWidget")), parameters);
        return live(card) && card == object_field(resident_use.screen.Get(), STR("PlayerCard")) &&
            same_widget_player(card, resident_use.controller.Get(), resident_use.pawn.Get());
    }

    bool resident_blueprint_type(Unreal::UClass* type)
    {
        auto* base = find<Unreal::UClass>(blueprint_item_path);
        return type && base && type->IsChildOf(base);
    }

    bool resident_read_blueprint(Iteration& iteration, Unreal::UObject* manager, Unreal::UObject* save,
        const ItemView& item, Unreal::UClass* type, const Guid& guid, std::optional<ResidentUseRow> row, int count, bool cursor)
    {
        const auto drag = resident_use.drag;
        if (!row || (row->ammo && *row->ammo != count) ||
            (cursor ? drag.manager.Get() != manager || drag.item_class.Get() != type || drag.guid != guid ||
                drag.count != count : !row->ammo)) return false;
        const bool restore = cursor && !row->ammo;
        auto* finish_cursor = !cursor ? nullptr : restore ? resident_inventory_insert(manager) :
            stock_no_args(manager, entries->clear_held);
        if (cursor && !finish_cursor) return false;
        auto* panel = resident_use.panel.Get();
        if (restore)
        {
            auto* target = field<Unreal::FObjectProperty>(finish_cursor, STR("InventoryWidget"));
            if (!panel || !target || !target->GetPropertyClass().Get() ||
                !panel->IsA(target->GetPropertyClass().Get())) return false;
        }

        auto* controller = resident_use.controller.Get();
        return open_guest_blueprint(manager, save, type, cursor, resident_use.world.Get(), resident_use.pawn.Get(),
            controller, iteration, [&] {
                const auto current = [&] {
                    return current_resident_use() && resident_use.save.Get() == save &&
                        resident_use.controller.Get() == controller && exact_resident_use_menu(manager);
                };
                if (!current()) return false;
                if (cursor)
                {
                    resident_use.drag = {};
                    // A stock drag can move the real row to the cursor. Return
                    // it by the inventory's normal route before opening Read.
                    ResidentInventoryInsert placement{panel, -1};
                    manager->ProcessEvent(finish_cursor, restore ? &placement : nullptr);
                    if (!current()) return false;
                    auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
                    if (!holding || holding->GetPropertyValueInContainer(manager)) return false;
                }
                const auto retained = resident_use_row(save, item.structure, type, guid);
                return retained && retained->ammo == count;
            });
    }

    bool resident_use_class_path(std::string_view path)
    {
        const auto separator = path.find('.');
        const auto name_character = [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        };
        return path.size() <= 256 && path.starts_with('/') && path.ends_with("_C") &&
            separator != std::string_view::npos && separator > 1 &&
            std::ranges::all_of(path.substr(1, separator - 1), [name_character](char c) { return c == '/' || name_character(c); }) &&
            std::ranges::all_of(path.substr(separator + 1), name_character);
    }

    bool use_map_bound(Unreal::FMapProperty* property, Unreal::UObject* save)
    {
        if (!property) return false;
        const auto* entries = property->ContainerPtrToValuePtr<Unreal::FScriptMap>(save);
        return entries->Num() >= 0 && entries->Num() <= entries->GetMaxIndex() && entries->GetMaxIndex() <= inventory_limit;
    }

    // A full starter roll can contain eight typed rows within one action.
    constexpr std::size_t max_resident_packet_bytes = 31'600;
    constexpr std::size_t max_resident_packet_outputs = 8;
    constexpr std::size_t max_resident_packet_row_bytes = 1800;

    std::string resident_packet_row_text(Unreal::FStructProperty* row, const void* value, Unreal::UObject* save)
    {
        Unreal::FString text;
        row->ExportTextItem_Direct(text, value, nullptr, save, Unreal::PPF_Delimited);
        if (text.Len() <= 0 || static_cast<std::size_t>(text.Len()) > max_resident_packet_row_bytes) return {};
        auto result = RC::to_utf8_string(*text);
        if (result.size() > max_resident_packet_row_bytes || result.find_first_of("\t\r\n") != std::string::npos)
            return {};
        return result;
    }

    std::optional<std::string> resident_packet_payload(Unreal::UObject* save, Unreal::FArrayProperty* bag,
        Unreal::FStructProperty* row, const ResidentPacketGrant& grant)
    {
        const auto& used = grant.opened;
        auto* structure = row->GetStruct().Get();
        const GuidFields identity(structure);
        auto* classes = field<Unreal::FClassProperty>(structure, item_class_name);
        auto* ammo = field<Unreal::FIntProperty>(structure, item_ammo_name);
        if (!identity.valid() || !classes || !ammo || grant.backpack.get_deleter().property != bag)
            return {};

        Unreal::FScriptArrayHelper before(bag, grant.backpack.get());
        Unreal::FScriptArrayHelper after(bag, bag->ContainerPtrToValuePtr<void>(save));
        if (before.Num() < 0 || before.Num() > inventory_limit || after.Num() < 0 ||
            after.Num() > inventory_limit) return {};

        std::map<Guid, const void*> previous;
        for (int index = 0; index < before.Num(); ++index)
        {
            const auto* value = before.GetRawPtr(index);
            const auto guid = identity.read(value);
            if (guid == Guid{} || !previous.emplace(guid, value).second) return {};
        }
        if (previous.contains(used.guid)) return {};

        const auto source = format_guid(used.guid);
        std::string result = std::format("kit|{}|{}|{}|", std::string_view(source.data(), source.size()),
            used.path, used.raw_count);
        std::set<Guid> observed;
        std::size_t outputs{};
        constexpr std::string_view hex = "0123456789ABCDEF";
        for (int index = 0; index < after.Num(); ++index)
        {
            const auto* value = after.GetRawPtr(index);
            const auto guid = identity.read(value);
            if (guid == Guid{} || guid == used.guid || !observed.emplace(guid).second) return {};
            auto original = previous.extract(guid);
            if (original && row->Identical(original.mapped(), value)) continue;

            auto* output_class = Unreal::Cast<Unreal::UClass>(object_value(classes, value));
            if (!live(output_class) || ++outputs > max_resident_packet_outputs) return {};
            if (std::ranges::none_of(grant.rewards, [output_class](const auto& reward) {
                    return reward.Get() == output_class;
                })) return {};
            const int count = ammo->GetPropertyValueInContainer(value);
            std::string prior{"-"};
            if (original)
            {
                const int old_count = ammo->GetPropertyValueInContainer(original.mapped());
                if (old_count < 0 || count <= old_count || object_value(classes, original.mapped()) != output_class ||
                    !silverfish::drop_item_class::stacks(output_class).value_or(false)) return {};
                prior = std::to_string(old_count);
            }
            else if (count < -1) return {};

            const auto path = RC::to_utf8_string(output_class->GetPathName());
            const auto typed = resident_packet_row_text(row, value, save);
            if (!resident_use_class_path(path) || typed.empty()) return {};
            const auto name = format_guid(guid);
            result += std::format("{}{},{},{},{},", outputs == 1 ? "" : ";",
                std::string_view(name.data(), name.size()), path, prior, count);
            if (result.size() + 2 * typed.size() > max_resident_packet_bytes) return {};
            for (const unsigned char byte : typed)
            {
                result.push_back(hex[byte >> 4]);
                result.push_back(hex[byte & 0xF]);
            }
        }
        if (!outputs || !previous.empty()) return {};
        return result;
    }

    void bind_resident_packet(ResidentUseAttempt& used)
    {
        auto* actor = used.packet_actor.Get();
        auto* type = Unreal::Cast<Unreal::UClass>(used.type.Get());
        static const Unreal::FName graph{STR("ExecuteUbergraph_Container_Item_Master")};
        auto* callback = type ? type->GetFunctionByNameInChain(graph) : nullptr;
        auto* entry = field<Unreal::FIntProperty>(callback, STR("EntryPoint"));
        auto* use_time = field<Unreal::FFloatProperty>(actor, STR("UseTime"));
        if (!live(actor) || !callback || callback->GetOuterPrivate() != used.effects->GetOuterPrivate() ||
            callback->GetNumParms() != 1 || callback->GetParmsSize() != sizeof(int) || callback->GetReturnProperty() ||
            callback->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || !entry ||
            entry->GetOffset_Internal() != 0 || !entry->HasAnyPropertyFlags(Unreal::CPF_Parm) || !use_time) return;
        const double seconds = use_time->GetPropertyValueInContainer(actor);
        if (!std::isfinite(seconds) || seconds < 0 || seconds > 60.0) return;
        resident_use.packet_callback = callback;
        resident_use.packets.push_back({used.packet_actor, used.type,
            Clock::now() + std::chrono::milliseconds{static_cast<int>((seconds + 15.0) * 1000)},
            used.guid, std::move(used.path), used.packet_raw_count});
    }

    bool resident_packet_pre(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame)
    {
        if (auto& active = resident_use.packet_grant; active)
        {
            if (function == resident_use.packet_callback && active->opened.actor.Get() == context &&
                active->call == call && active->frame == frame) ++active->depth;
            return true;
        }
        if (resident_use.packets.empty() || function != resident_use.packet_callback ||
            iteration.OriginalFunctionCallPrevented()) return false;
        const auto waiting = std::ranges::find_if(resident_use.packets, [context](const auto& packet) {
            return packet.actor.Get() == context;
        });
        if (waiting == resident_use.packets.end()) return false;
        auto packet = std::move(*waiting);
        resident_use.packets.erase(waiting);
        if (Clock::now() >= packet.expires || !current_resident_use() || !live(context) ||
            context->GetClassPrivate() != packet.type.Get() ||
            static_cast<Unreal::AActor*>(context)->GetWorld() != resident_use.world.Get()) return true;

        auto* save = resident_use.save.Get();
        auto* bag = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = bag ? Unreal::CastField<Unreal::FStructProperty>(bag->GetInner()) : nullptr;
        auto* structure = row ? row->GetStruct().Get() : nullptr;
        if (!structure || structure->GetPathName() != item_path) return true;
        auto* contents = field<Unreal::FArrayProperty>(context, STR("Contents"));
        auto* entry = contents ? Unreal::CastField<Unreal::FClassProperty>(contents->GetInner()) : nullptr;
        if (!entry) return true;
        Unreal::FScriptArrayHelper choices(contents, contents->ContainerPtrToValuePtr<void>(context));
        std::array<Unreal::FWeakObjectPtr, 16> rewards;
        if (choices.Num() < 1 || choices.Num() > static_cast<int>(rewards.size())) return true;
        for (int index = 0; index < choices.Num(); ++index)
            rewards[index] = object_value(entry, choices.GetRawPtr(index));
        Unreal::FScriptArrayHelper rows(bag, bag->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() < 0 || rows.Num() > inventory_limit) return true;
        auto snapshot = copy_use_property(bag, save);
        if (snapshot) resident_use.packet_grant.emplace(ResidentPacketGrant{std::move(packet), call, frame, 0,
            std::move(snapshot), std::move(rewards)});
        return true;
    }

    bool resident_packet_post(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame)
    {
        auto& active = resident_use.packet_grant;
        if (!active || function != resident_use.packet_callback || active->opened.actor.Get() != context ||
            active->call != call || active->frame != frame) return false;
        if (active->depth > 0)
        {
            --active->depth;
            return true;
        }
        auto grant = std::move(*active);
        active.reset();
        if (iteration.OriginalFunctionCallPrevented() || !current_resident_use() ||
            resident_use_sequence >= static_cast<std::uint64_t>(max_drop_sequence)) return true;
        auto* save = resident_use.save.Get();
        auto* bag = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row = bag ? Unreal::CastField<Unreal::FStructProperty>(bag->GetInner()) : nullptr;
        auto* structure = row ? row->GetStruct().Get() : nullptr;
        if (!structure || structure->GetPathName() != item_path) return true;
        if (auto payload = resident_packet_payload(save, bag, row, grant))
            resident_use.pending.push_back({++resident_use_sequence, std::move(*payload)});
        return true;
    }

    bool resident_use_actor(const ResidentUseAttempt& attempt, Unreal::UObject* context, Unreal::UFunction* function)
    {
        auto* pawn = resident_use.pawn.Get();
        return function == attempt.effects && live(context) && pawn &&
            context->GetClassPrivate() == attempt.type.Get() && !context->HasAnyFlags(Unreal::RF_WasLoaded) &&
            static_cast<Unreal::AActor*>(context)->GetWorld() == resident_use.world.Get() &&
            object_field(context, STR("Owner")) == pawn && object_field(context, STR("Instigator")) == pawn &&
            object_field(context, STR("Player_Ref")) == pawn;
    }

    ResidentUseAttempt* active_resident_consumable()
    {
        if (resident_use.use_callback)
        {
            const auto row = std::ranges::find(resident_use.pending, resident_use.use_callback->sequence,
                &ResidentUseRecord::sequence);
            return row != resident_use.pending.end() && row->delayed ? &row->delayed->used : nullptr;
        }
        return resident_use.attempt ? &*resident_use.attempt : nullptr;
    }

    bool sample_resident_use(ResidentUseAttempt& use)
    {
        auto* save = resident_use.save.Get();
        if (!save) return false;
        use.vitals = {field<Unreal::FDoubleProperty>(save, STR("PlayerFood")),
            field<Unreal::FDoubleProperty>(save, STR("PlayerHealth")),
            field<Unreal::FDoubleProperty>(save, STR("PlayerRegen")),
            field<Unreal::FDoubleProperty>(save, STR("PlayerStim"))};
        if (std::ranges::find(use.vitals, nullptr) != use.vitals.end()) return false;
        for (std::size_t index = 0; index < use.vitals.size(); ++index)
        {
            use.before[index] = use.vitals[index]->GetPropertyValueInContainer(save);
            if (!std::isfinite(use.before[index])) return false;
        }
        use.flags = field<Unreal::FMapProperty>(save, STR("Flags"));
        auto* timed = field<Unreal::FMapProperty>(save, STR("PlayerTempEffects"));
        if (!use_map_bound(use.flags, save) || !use_map_bound(timed, save)) return false;
        use.initial_flags = copy_use_property(use.flags, save);
        use.initial_timed_effects = copy_use_property(timed, save);
        return use.initial_flags && use.initial_timed_effects;
    }

    bool accumulate_resident_use(const ResidentUseAttempt& used, ResidentUseEffects& accumulated)
    {
        auto* save = resident_use.save.Get();
        const auto timed = silverfish::native_guest_consumable::observed_timed_effects(save,
            used.initial_timed_effects.get());
        if (!timed) return false;
        std::string reason;
        const auto flags = personal_flag_deltas(used.flags,
            static_cast<Unreal::FScriptMap*>(used.initial_flags.get()),
            used.flags->ContainerPtrToValuePtr<Unreal::FScriptMap>(save), reason);
        if (!flags) return false;

        constexpr std::array limits{200.0, 1'000'000.0, 1'000'000.0, 1'000'000.0};
        auto merged = accumulated;
        for (std::size_t index = 0; index < limits.size(); ++index)
        {
            merged.vitals[index] += used.vitals[index]->GetPropertyValueInContainer(save) - used.before[index];
            if (!std::isfinite(merged.vitals[index]) || std::abs(merged.vitals[index]) > limits[index]) return false;
        }
        constexpr std::array flag_limits{100, 100, 120};
        for (std::size_t index = 0; index < flag_limits.size(); ++index)
        {
            merged.flags[index] += (*flags)[index];
            if (std::abs(merged.flags[index]) > flag_limits[index]) return false;
        }
        auto rows = std::string_view{*timed};
        while (!rows.empty())
        {
            const auto end = rows.find(';');
            const auto row = rows.substr(0, end);
            const auto colon = row.find(':');
            if (colon == row.npos) return false;
            merged.timed.insert_or_assign(std::string{row.substr(0, colon)}, std::string{row.substr(colon + 1)});
            if (end == rows.npos) break;
            rows.remove_prefix(end + 1);
        }
        if (merged.timed.size() > silverfish::native_guest_consumable::max_timed_effect_changes) return false;
        accumulated = std::move(merged);
        return true;
    }

    std::string resident_use_body(const ResidentUseAttempt& used, const ResidentUseEffects& effects)
    {
        const auto& [food, health, regen, stim] = effects.vitals;
        const auto& [fatigue, intox, sickness] = effects.flags;
        const auto guid = format_guid(used.guid);
        auto payload = std::format("{}|{}|{}|{:.17g},{:.17g},{:.17g},{:.17g},{},{},{}",
            std::string_view(guid.data(), guid.size()), used.path, used.count, food, health, regen, stim, fatigue, intox, sickness);
        std::string deadlines;
        for (const auto& [name, expiry] : effects.timed)
        {
            if (!deadlines.empty()) deadlines.push_back(';');
            deadlines.append(name).append(":").append(expiry);
        }
        if (!deadlines.empty())
        {
            // Each save has its own stock clock. Keep absolute deadlines only within that save.
            const auto remaining = silverfish::native_guest_consumable::remaining_timed_effects(
                resident_use.save.Get(), resident_use.visit, deadlines);
            if (!remaining) return {};
            payload.append("|").append(*remaining);
        }
        if (payload.size() > silverfish::native_guest_consumable::max_personal_use_body) return {};
        return payload;
    }

    void complete_resident_use(ResidentUseRecord& record)
    {
        auto& delayed = record.delayed;
        record.body = resident_use_body(delayed->used, delayed->effects);
        delayed.reset();
    }

    void observe_resident_use_delay(ResidentDelayHook& hook, const Unreal::TCHAR* path)
    {
        auto* fn = find<Unreal::UFunction>(path);
        if (!fn || fn->GetOuterPrivate() != find<Unreal::UClass>(STR("/Script/Engine.KismetSystemLibrary")) ||
            !fn->HasAllFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Static) || !fn->GetFunc() ||
            fn->GetNumParms() != 3 || fn->GetReturnProperty()) return;
        auto* duration = field<Unreal::FFloatProperty>(fn, STR("Duration"));
        auto* latent = field<Unreal::FStructProperty>(fn, STR("LatentInfo"));
        auto* schema = latent ? latent->GetStruct().Get() : nullptr;
        auto* target = field<Unreal::FObjectProperty>(schema, STR("CallbackTarget"));
        auto* name = field<Unreal::FNameProperty>(schema, STR("ExecutionFunction"));
        auto* link = field<Unreal::FIntProperty>(schema, STR("Linkage"));
        if (!duration || !latent || !schema || schema != find<Unreal::UScriptStruct>(STR("/Script/Engine.LatentActionInfo")) ||
            !target || !name || !link || !duration->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            !latent->HasAnyPropertyFlags(Unreal::CPF_Parm)) return;
        hook.id = fn->RegisterPreHook([fn, duration, latent, target, name, link](
            Unreal::UnrealScriptFunctionCallableContext& call, void*) {
            if (!Unreal::IsInGameThreadRaw() || (call.TheStack.Node() != fn && call.TheStack.CurrentNativeFunction() != fn))
                return;
            auto* used = active_resident_consumable();
            auto* args = call.TheStack.Locals();
            if (!used || used->packet || used->mail || !args) return;
            const auto seconds = duration->GetPropertyValueInContainer(args);
            const auto* data = latent->ContainerPtrToValuePtr<void>(args);
            auto* actor = object_value(target, data);
            if (!std::isfinite(seconds) || seconds < 0. || seconds > 60. ||
                !resident_use_actor(*used, actor, used->effects) || !current_resident_use()) return;
            const auto entry = link->GetPropertyValueInContainer(data);
            auto* callback = actor->GetFunctionByNameInChain(name->GetPropertyValueInContainer(data));
            auto* parameter = field<Unreal::FIntProperty>(callback, STR("EntryPoint"));
            if (!callback || !parameter || !parameter->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
                callback->GetNumParms() != 1 || callback->GetParmsSize() != sizeof(int) || callback->GetReturnProperty() ||
                callback->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || parameter->GetOffset_Internal() ||
                entry < 0 || entry >= callback->GetScript().Num()) return;

            const auto expires = Clock::now() + std::chrono::milliseconds{static_cast<int>((seconds + 15.) * 1000)};
            const auto existing = std::ranges::find_if(used->continuations, [&](const ResidentUseContinuation& pending) {
                return pending.actor.Get() == actor && pending.callback.Get() == callback && pending.entry == entry;
            });
            if (existing != used->continuations.end()) existing->expires = expires;
            else if (used->continuations.size() < max_pending_resident_uses)
                used->continuations.push_back({actor, callback, entry, expires});
        }, nullptr);
        if (hook.id != Unreal::InvalidCallbackId) hook.function = fn;
    }

    bool resident_delayed_pre(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const void* parameters, const Unreal::FFrame* frame)
    {
        if (auto& active = resident_use.use_callback; active)
        {
            if (active->function.Get() == function && active->actor.Get() == context &&
                active->call == call && active->frame == frame) ++active->depth;
            return true;
        }
        if (resident_use.pending.empty() || !parameters || function->GetNumParms() != 1 ||
            function->GetParmsSize() != sizeof(int) || iteration.OriginalFunctionCallPrevented()) return false;
        for (auto& row : resident_use.pending)
        {
            if (!row.delayed) continue;
            auto& used = row.delayed->used;
            const auto waiting = std::ranges::find_if(used.continuations, [&](const ResidentUseContinuation& pending) {
                return pending.actor.Get() == context && pending.callback.Get() == function &&
                    pending.entry == *static_cast<const int*>(parameters);
            });
            if (waiting == used.continuations.end()) continue;
            const auto expires = waiting->expires;
            used.continuations.erase(waiting);
            if (Clock::now() >= expires || !current_resident_use() || !resident_use_actor(used, context, used.effects) ||
                !sample_resident_use(used))
            {
                if (used.continuations.empty()) complete_resident_use(row);
                return true;
            }
            resident_use.use_callback.emplace(ResidentUseCallback{row.sequence, context, function, call, frame});
            return true;
        }
        return false;
    }

    bool resident_delayed_post(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame)
    {
        auto& active = resident_use.use_callback;
        if (!active || function != active->function.Get() || context != active->actor.Get() ||
            active->frame != frame || active->call != call) return false;
        if (active->depth > 0)
        {
            --active->depth;
            return true;
        }
        const auto sequence = active->sequence;
        active.reset();
        const auto row = std::ranges::find(resident_use.pending, sequence, &ResidentUseRecord::sequence);
        if (row == resident_use.pending.end() || !row->delayed) return true;
        auto& delayed = *row->delayed;
        if (!iteration.OriginalFunctionCallPrevented() && current_resident_use())
            accumulate_resident_use(delayed.used, delayed.effects);
        if (delayed.used.continuations.empty()) complete_resident_use(*row);
        return true;
    }

    void resident_use_pre(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const void* parameters, const Unreal::FFrame* frame = nullptr)
    {
        if (!function || !context || resident_packet_pre(iteration, context, function, call, frame) ||
            resident_delayed_pre(iteration, context, function, call, parameters, frame)) return;
        if (auto& running = resident_use.attempt; running)
        {
            // Mail generates shared world actors. Let the stock menu and local use
            // animation run, then let the admitted host execute the spawn once.
            if (running->mail && !iteration.OriginalFunctionCallPrevented() &&
                resident_use_actor(*running, context, function))
            {
                iteration.PreventOriginalFunctionCall();
                running->applied = true;
                return;
            }
            if (running->call == call && running->frame == frame && running->trigger == function &&
                running->manager.Get() == context) ++running->depth;
            return;
        }
        if (reinterpret_cast<std::uintptr_t>(context) != resident_use.manager_address || !entries ||
            iteration.OriginalFunctionCallPrevented()) return;
        const auto name = function->GetNamePrivate();
        const bool menu_use = name == entries->action_use;
        const bool quick_use = name == entries->quick_move;
        const bool taking = name == entries->finish_take;
        const bool inserting = name == entries->insert_item;
        const bool confirming = name == entries->confirm_use;
        if ((!menu_use && !quick_use && !taking && !inserting && !confirming && name != entries->use_held) ||
            !current_resident_use() || !exact_resident_use_menu(context, !confirming)) return;
        if (inserting ? !resident_use_avatar_slot(context, function, parameters) :
            stock_no_args(context, name) != function) return;

        auto* save = resident_use.save.Get();
        auto* hovered = taking || quick_use ? object_field(context, STR("HoveredCard")) : nullptr;
        const auto item = taking ? card_item(hovered) : manager_item(context, name);
        const GuidFields identity(item.structure);
        if (taking) resident_use.drag = {};
        if (!identity.valid() || !item.value || item.artifact) return;
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value));
        const bool blueprint = !quick_use && resident_blueprint_type(type);
        const bool packet = !blueprint && (silverfish::native_guest_consumable::qualifies_stock_container(type) ||
            silverfish::native_guest_consumable::qualifies_starter_bag(type));
        const bool mail = !blueprint && !packet && silverfish::native_guest_consumable::qualifies_mail_package(type);
        if (!blueprint && resident_use.pending.size() + resident_use.packets.size() >= max_pending_resident_uses)
            return;
        if (!blueprint && !packet && !mail &&
            !silverfish::native_guest_consumable::qualifies_resident_personal_consumable(type)) return;
        if (menu_use || taking || quick_use)
        {
            auto* menu = menu_use ? object_field(context, STR("ItemContextMenu")) : nullptr;
            auto* card = menu_use ? object_field(menu, STR("Item Card")) : hovered;
            auto* controller = resident_use.controller.Get();
            auto* pawn = resident_use.pawn.Get();
            if ((menu_use && (!live(menu) || object_field(menu, STR("ItemManager")) != context ||
                !same_widget_player(menu, controller, pawn))) || !live(card) || item.panel != resident_use.panel.Get() ||
                object_field(card, STR("ItemManager")) != context || !same_widget_player(card, controller, pawn) ||
                !array_has_widget(item.panel, STR("Cards"), card, false)) return;
        }
        else if (!confirming)
        {
            auto* holding = field<Unreal::FBoolProperty>(context, STR("HoldingItem"));
            if (!holding || !holding->GetPropertyValueInContainer(context)) return;
        }
        const auto guid = identity.read(item.value);
        if (guid == Guid{}) return;
        const auto row = resident_use_row(save, item.structure, type, guid);
        auto* card_ammo = field<Unreal::FIntProperty>(item.structure, item_ammo_name);
        if (!card_ammo || !row) return;
        const int raw = card_ammo->GetPropertyValueInContainer(item.value);
        if (taking)
        {
            if (row->ammo == raw)
                resident_use.drag = {context, type, guid, raw};
            return;
        }
        if (blueprint)
        {
            resident_read_blueprint(iteration, context, save, item, type, guid, row, raw, !menu_use);
            return;
        }
        const auto drag = resident_use.drag;
        const bool from_cursor = !menu_use && !quick_use;
        const bool held = from_cursor && drag.manager.Get() == context &&
            drag.item_class.Get() == type && drag.guid == guid && drag.count == raw;
        if (from_cursor ? !held : !row->ammo) return;
        if (row->ammo && *row->ammo != raw) return;
        auto path = RC::to_utf8_string(type->GetPathName());
        if (!resident_use_class_path(path) ||
            stock_use_is_quest_objective(save, field<Unreal::FMapProperty>(save, STR("ActiveQuests")), type) != false) return;

        ResidentUseAttempt attempt;
        attempt.call = call;
        attempt.frame = frame;
        attempt.trigger = function;
        attempt.effects = type->GetFunctionByNameInChain(entries->apply_effects);
        attempt.manager = context;
        attempt.type = type;
        attempt.guid = guid;
        attempt.path = std::move(path);
        // FinalTakeItem may already have moved the source row to the cursor.
        // Compare the stock result to the backpack including that source row.
        attempt.pack_size = row->pack_size + (row->ammo ? 0 : 1);
        if (!attempt.effects) return;
        if (packet || mail)
        {
            if (raw < -1 || raw > 1) return;
            attempt.packet = packet;
            attempt.mail = mail;
            attempt.packet_raw_count = raw;
            resident_use.attempt.emplace(std::move(attempt));
            return;
        }

        const auto stacks = silverfish::drop_item_class::stacks(type);
        if (!stacks) return;
        const int count = raw == 0 || (raw == -1 && !*stacks) ? 1 : raw;
        if (count < 1 || (!*stacks && count != 1)) return;
        attempt.count = count;
        if (sample_resident_use(attempt)) resident_use.attempt.emplace(std::move(attempt));
    }

    void resident_use_post(Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function,
        StockCall call, const Unreal::FFrame* frame = nullptr)
    {
        if (resident_packet_post(iteration, context, function, call, frame) ||
            resident_delayed_post(iteration, context, function, call, frame)) return;
        auto& running = resident_use.attempt;
        if (!running || !function || !context) return;
        if (!running->mail && !iteration.OriginalFunctionCallPrevented() && resident_use_actor(*running, context, function))
        {
            running->applied = true;
            if (running->packet) running->packet_actor = context;
            return;
        }
        if (running->call != call || running->frame != frame ||
            function != running->trigger || context != running->manager.Get()) return;
        if (running->depth > 0)
        {
            --running->depth;
            return;
        }
        auto consumed = std::move(*running);
        running.reset();
        if (iteration.OriginalFunctionCallPrevented() || !current_resident_use() ||
            resident_use_sequence >= static_cast<std::uint64_t>(max_drop_sequence)) return;
        if (!consumed.applied)
        {
            // The avatar slot can leave a personal consumable on the cursor.
            // Use the stock held-item action if the original drop left it there.
            if (consumed.packet || consumed.mail || function->GetNamePrivate() != entries->insert_item ||
                !exact_resident_use_menu(context)) return;
            const auto held = manager_item(context, entries->use_held);
            const GuidFields identity(held.structure);
            auto* holding = field<Unreal::FBoolProperty>(context, STR("HoldingItem"));
            if (!holding || !holding->GetPropertyValueInContainer(context) || !held.value || !identity.valid() ||
                identity.read(held.value) != consumed.guid ||
                object_value(field<Unreal::FClassProperty>(held.structure, item_class_name), held.value) != consumed.type.Get())
                return;
            if (auto* use = stock_no_args(context, entries->use_held)) context->ProcessEvent(use, nullptr);
            return;
        }

        auto* save = resident_use.save.Get();
        auto* type = Unreal::Cast<Unreal::UClass>(consumed.type.Get());
        auto* bag = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* row_field = bag ? Unreal::CastField<Unreal::FStructProperty>(bag->GetInner()) : nullptr;
        auto* structure = row_field ? row_field->GetStruct().Get() : nullptr;
        if (!type || !structure || structure->GetPathName() != item_path) return;
        const auto remaining = resident_use_row(save, structure, type, consumed.guid);
        if (consumed.mail)
        {
            if (remaining && !remaining->ammo)
            {
                resident_use.drag = {};
                const auto guid = format_guid(consumed.guid);
                auto payload = std::format("mail|{}|{}|{}|-", std::string_view(guid.data(), guid.size()),
                    consumed.path, consumed.packet_raw_count);
                resident_use.pending.push_back({++resident_use_sequence, std::move(payload)});
            }
            return;
        }
        if (consumed.packet)
        {
            if (remaining && !remaining->ammo)
            {
                resident_use.drag = {};
                // ApplyItemEffects arms the stock latent grant. Measure its inventory
                // changes when that exact actor resumes, after any intervening actions.
                bind_resident_packet(consumed);
            }
            return;
        }
        const int expected = consumed.count - 1;
        resident_use.drag = {};
        const auto expected_ammo = expected > 0 ? std::optional<int>{expected} : std::nullopt;
        if (!remaining || remaining->pack_size != consumed.pack_size - (expected == 0 ? 1 : 0) ||
            remaining->ammo != expected_ammo) return;

        ResidentUseEffects effects;
        if (!accumulate_resident_use(consumed, effects)) return;
        auto body = resident_use_body(consumed, effects);
        if (body.empty()) return;
        const auto sequence = ++resident_use_sequence;
        resident_use.latest_vitals_use = sequence;
        if (consumed.continuations.empty()) resident_use.pending.push_back({sequence, std::move(body)});
        else resident_use.pending.push_back({sequence, {}, DelayedResidentUse{std::move(consumed), std::move(effects)}});
    }

    int lua_preview_personal_consumable(const Lua& lua)
    {
        const auto refuse = [&](std::string_view status) { return probe_result(lua, false, status); };
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_string(2) ||
            !lua.is_integer(3) || personal_preview) return refuse("personal_preview_scope");
        const auto sequence = lua.get_integer(3);
        const std::string epoch{lua.get_string(2)};
        const auto address = lua.get_integer(1);
        if (!drop_argument(address, epoch, false) || !host_drop_request || !host_drop_request->taken ||
            host_drop_request->sequence != sequence || host_drop_request->entry != personal_use ||
            host_drop_request->previewed || Clock::now() >= host_drop_request->expires)
            return refuse("personal_preview_request");

        auto& request = *host_drop_request;
        auto* manager = request.manager.Get();
        auto* screen = request.screen.Get();
        auto* panel = request.panel.Get();
        auto* pawn = scope.pawn.Get();
        auto* instance = scope.instance.Get();
        auto* save = canonical_host_save();
        if (!save || !exact_drop_screen(manager, screen, panel)) return refuse("personal_preview_screen");
        auto* menu = object_field(manager, STR("ItemContextMenu"));
        auto* card = object_field(menu, STR("Item Card"));
        const auto item = card_item(card);
        auto* type = Unreal::Cast<Unreal::UClass>(object_value(field<Unreal::FClassProperty>(item.structure, item_class_name), item.value));
        auto* ammo = field<Unreal::FIntProperty>(item.structure, item_ammo_name);
        auto* action = stock_no_args(manager, entries->action_use);
        const GuidFields identity(item.structure);
        if (!action || !exact_class(menu, context_menu_path) || !same_widget_player(menu) || !same_widget_player(card) ||
            object_field(menu, STR("ItemManager")) != manager || object_field(card, STR("ItemManager")) != manager ||
            item.panel != panel || !array_has_widget(panel, STR("Cards"), card, false) ||
            !identity.valid() || identity.read(item.value) != request.guid || !ammo ||
            !silverfish::native_guest_consumable::qualifies_personal_consumable(type))
            return refuse("personal_preview_item");

        const auto raw = ammo->GetPropertyValueInContainer(item.value);
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
        const bool stackable = stacks && stacks->GetPropertyValueInContainer(defaults);
        const auto source_count = raw == 0 || (raw == -1 && !stackable) ? 1 : raw;
        if (!stacks || source_count < 1 || (!stackable && source_count != 1) ||
            !exact_canonical_drop_row(save, item, request.guid, raw, type, {}, false))
            return refuse("personal_preview_quantity");
        for (const auto name : {STR("Dead"), STR("UsingItem"), STR("IsWeaponBlocked"), STR("HeadUnderWater")})
        {
            auto* field_value = field<Unreal::FBoolProperty>(pawn, name);
            if (!field_value || field_value->GetPropertyValueInContainer(pawn)) return refuse("personal_preview_busy");
        }

        auto* pawn_slot = field<Unreal::FObjectProperty>(pawn, STR("Save"));
        auto* instance_slot = field<Unreal::FObjectProperty>(instance, STR("SaveSlot_Ref"));
        auto* backpack = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
        auto* flags = field<Unreal::FMapProperty>(save, STR("Flags"));
        auto* quests = field<Unreal::FMapProperty>(save, STR("ActiveQuests"));
        auto* equipment = field<Unreal::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* helmet = field<Unreal::FStructProperty>(save, STR("PlayerHelmet"));
        auto* armor = field<Unreal::FStructProperty>(save, STR("PlayerArmor"));
        auto* known = field<Unreal::FArrayProperty>(save, STR("KnownInventory"));
        auto* character = field<Unreal::FStructProperty>(save, STR("Character"));
        auto* timed_effects = field<Unreal::FMapProperty>(save, STR("PlayerTempEffects"));
        auto* passives = field<Unreal::FArrayProperty>(instance, STR("PassiveEffects"));
        auto* weight = field<Unreal::FDoubleProperty>(pawn, STR("Inventory_CarryWeight"));
        auto* intox = field<Unreal::FIntProperty>(pawn, STR("Intoxication"));
        const std::array vitals{
            field<Unreal::FDoubleProperty>(save, STR("PlayerFood")), field<Unreal::FDoubleProperty>(save, STR("PlayerHealth")),
            field<Unreal::FDoubleProperty>(save, STR("PlayerRegen")), field<Unreal::FDoubleProperty>(save, STR("PlayerStim")),
        };
        const std::array<Unreal::FProperty*, 6> unchanged{quests, equipment, helmet, armor, character, timed_effects};
        if (!pawn_slot || !instance_slot || !backpack || !flags || !known || !passives || !weight || !intox ||
            std::ranges::find(unchanged, nullptr) != unchanged.end() || std::ranges::find(vitals, nullptr) != vitals.end())
            return refuse("personal_preview_schema");
        // This stock branch opens a later ConfirmUseItem action instead of
        // applying the effect on the current stack. Leave it outside this preview.
        if (stock_use_is_quest_objective(save, quests, type) != false) return refuse("personal_preview_quest_objective");

        auto* scratch = make_personal_preview_save(save->GetClassPrivate());
        if (!scratch || scratch == save) return refuse("personal_preview_save");
        const auto copy = [&](Unreal::FProperty* property) {
            property->CopyCompleteValue(property->ContainerPtrToValuePtr<void>(scratch),
                                        property->ContainerPtrToValuePtr<void>(save));
        };
        for (auto* property : unchanged) copy(property);
        for (auto* property : vitals) copy(property);
        copy(backpack);
        copy(flags);
        copy(known);
        auto* passive_cache = passives->ContainerPtrToValuePtr<void>(instance);
        const auto free_passives = [passives](void* value) { passives->DestroyAndFreeValue(value); };
        const std::unique_ptr<void, decltype(free_passives)> saved_passives(passives->AllocateAndInitializeValue(), free_passives);
        if (!saved_passives) return refuse("personal_preview_passives");
        passives->CopyCompleteValue(saved_passives.get(), passive_cache);

        auto* health_item = find<Unreal::UClass>(health_item_path);
        auto* stock_begin = health_item ? health_item->GetFunctionByNameInChain(entries->begin_play) : nullptr;
        auto* item_begin = type->GetFunctionByNameInChain(entries->begin_play);
        if (!stock_begin || !item_begin) return refuse("personal_preview_begin_play");
        PersonalPreview preview{manager, type, pawn, static_cast<Unreal::UWorld*>(scope.world.Get()), stock_begin, item_begin, {}};
        request.previewed = true;
        {
            // Stock TakeCard and the inherited effect run synchronously. Confine
            // their save changes to this disposable save and restore both references
            // before the host can receive or project the measured deltas.
            struct Restore
            {
                Unreal::FObjectProperty* pawn_slot;
                Unreal::FObjectProperty* instance_slot;
                Unreal::UObject* pawn;
                Unreal::UObject* instance;
                Unreal::UObject* save;
                Unreal::FDoubleProperty* weight;
                Unreal::FIntProperty* intox;
                Unreal::FArrayProperty* passives;
                void* passive_cache;
                const void* saved_passives;
                double old_weight;
                int old_intox;
                ~Restore()
                {
                    personal_preview = nullptr;
                    pawn_slot->SetObjectPropertyValue(pawn_slot->ContainerPtrToValuePtr<void>(pawn), save);
                    instance_slot->SetObjectPropertyValue(instance_slot->ContainerPtrToValuePtr<void>(instance), save);
                    weight->SetPropertyValueInContainer(pawn, old_weight);
                    intox->SetPropertyValueInContainer(pawn, old_intox);
                    passives->CopyCompleteValue(passive_cache, saved_passives);
                }
            } restore{pawn_slot, instance_slot, pawn, instance, save, weight, intox, passives, passive_cache,
                saved_passives.get(), weight->GetPropertyValueInContainer(pawn), intox->GetPropertyValueInContainer(pawn)};
            pawn_slot->SetObjectPropertyValue(pawn_slot->ContainerPtrToValuePtr<void>(pawn), scratch);
            instance_slot->SetObjectPropertyValue(instance_slot->ContainerPtrToValuePtr<void>(instance), scratch);
            personal_preview = &preview;
            manager->ProcessEvent(action, nullptr);
        }
        if (canonical_host_save() != save || !drop_argument(address, epoch, false))
            return refuse("personal_preview_restore");
        if (!preview.applied) return refuse("personal_preview_no_effect");
        std::string flag_reason;
        const auto flags_delta = personal_flag_deltas(flags, flags->ContainerPtrToValuePtr<Unreal::FScriptMap>(save),
            flags->ContainerPtrToValuePtr<Unreal::FScriptMap>(scratch), flag_reason);
        if (!flags_delta)
            return refuse(flag_reason.empty() ? "personal_preview_unhandled_flags" :
                std::string("personal_preview_unhandled_flags: ").append(flag_reason));
        for (auto* property : unchanged)
            if (!property->Identical(property->ContainerPtrToValuePtr<void>(save), property->ContainerPtrToValuePtr<void>(scratch)))
                return refuse("personal_preview_unhandled_effect");

        auto* row_type = backpack->GetInner();
        auto* class_field = field<Unreal::FClassProperty>(item.structure, item_class_name);
        Unreal::FScriptArrayHelper before(backpack, backpack->ContainerPtrToValuePtr<void>(save));
        Unreal::FScriptArrayHelper after(backpack, backpack->ContainerPtrToValuePtr<void>(scratch));
        const int remaining = source_count - 1;
        if (after.Num() != before.Num() - (remaining == 0 ? 1 : 0)) return refuse("personal_preview_debit");
        std::map<Guid, const void*> other_rows;
        for (int index = 0; index < before.Num(); ++index)
        {
            const auto* row = before.GetRawPtr(index);
            const auto guid = identity.read(row);
            if (guid != request.guid && !other_rows.emplace(guid, row).second) return refuse("personal_preview_debit");
        }
        bool source_present = false;
        for (int index = 0; index < after.Num(); ++index)
        {
            const auto* row = after.GetRawPtr(index);
            const auto guid = identity.read(row);
            if (guid == request.guid)
            {
                if (source_present || remaining == 0 || object_value(class_field, row) != type ||
                    ammo->GetPropertyValueInContainer(row) != remaining) return refuse("personal_preview_debit");
                source_present = true;
                continue;
            }
            const auto match = other_rows.find(guid);
            if (match == other_rows.end() || !row_type->Identical(row, match->second)) return refuse("personal_preview_debit");
            other_rows.erase(match);
        }
        if (!other_rows.empty() || source_present != (remaining > 0)) return refuse("personal_preview_debit");

        std::array<double, vitals.size()> deltas{};
        for (std::size_t index = 0; index < vitals.size(); ++index)
        {
            auto* property = vitals[index];
            deltas[index] = property->GetPropertyValueInContainer(scratch) - property->GetPropertyValueInContainer(save);
            if (!std::isfinite(deltas[index])) return refuse("personal_preview_vitals");
        }
        probe_result(lua, true, "previewed");
        lua.set_string(RC::to_string(type->GetPathName()));
        lua.set_integer(source_count);
        lua.set_integer(remaining);
        for (const auto delta : deltas) lua.set_number(delta);
        for (const auto delta : *flags_delta) lua.set_integer(delta);
        return 12;
    }

    template <bool host>
    int lua_take_drop(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_string(2))
            return 0;
        if (!host_drop_request || host_drop_request->taken || Clock::now() >= host_drop_request->expires)
            return 0;
        const std::string epoch{lua.get_string(2)};
        const auto pawn = lua.get_integer(1);
        if (!drop_argument(pawn, epoch, host)) return 0;

        auto& request = *host_drop_request;
        request.taken = true;
        request.expires = Clock::now() + host_drop_settlement_lease;
        const auto guid = format_guid(request.guid);
        lua.set_integer(request.sequence);
        lua.set_string({guid.data(), guid.size()});
        lua.set_integer(request.count);
        lua.set_string(request.entry);
        if (request.entry == "merge")
        {
            const auto destination = format_guid(request.merge_destination);
            lua.set_integer(request.expected);
            lua.set_string({destination.data(), destination.size()});
            return 6;
        }
        if (request.entry == "split" || request.entry == "take-ammo" || request.entry == "equip" || request.entry == "unequip" ||
            request.entry == missing_contact_use ||
            request.entry.starts_with("worn_drop_") || request.entry.starts_with("quick_drop_"))
        {
            lua.set_integer(request.expected);
            return 5;
        }
        return 4;
    }

    int lua_release_guest_layout(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_string(2) || !lua.is_integer(3)) return 0;
        const auto sequence = lua.get_integer(3);
        const std::string epoch{lua.get_string(2)};
        const auto pawn = lua.get_integer(1);
        if (!drop_argument(pawn, epoch, false) || !host_drop_scope.stock_inventory || !host_drop_request ||
            !host_drop_request->taken || host_drop_request->sequence != sequence ||
            Clock::now() >= host_drop_request->expires) return 0;
        const auto entry = host_drop_request->entry;
        if (entry != "equip" && entry != "unequip" && entry != "sort" && entry != "split") return 0;
        host_drop_request.reset();
        lua.set_bool(true);
        return 1;
    }

    template <bool host>
    int lua_finish_drop(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        if (!Unreal::IsInGameThreadRaw() || (count != 3 && (host || count != 4 || !lua.is_integer(4))) ||
            !lua.is_integer(1) || !lua.is_string(2) || !lua.is_integer(3))
            return probe_result(lua, false, "scope_changed");
        // LuaMadeSimple removes each argument as it reads it.
        const auto rounds = count == 4 ? lua.get_integer(4) : 0;
        const auto sequence = lua.get_integer(3);
        const std::string epoch{lua.get_string(2)};
        const auto pawn = lua.get_integer(1);
        if (!drop_argument(pawn, epoch, host) || !host_drop_request || !host_drop_request->taken ||
            host_drop_request->sequence != sequence || Clock::now() >= host_drop_request->expires)
            return probe_result(lua, false, "scope_changed");

        const auto completed = *host_drop_request;
        const bool slot_drop = completed.entry.starts_with("worn_drop_") || completed.entry.starts_with("quick_drop_");
        // FullRefresh can invoke automatic sorting. Keep the settled request
        // occupied until the stock panel has finished rebuilding its cards.
        const auto finish = [&](bool ok, std::string_view status) {
            host_drop_request.reset();
            return probe_result(lua, ok, status);
        };
        if (count == 4)
        {
            if (slot_drop ? rounds != 0 : completed.entry != "unequip" || rounds < -1 || rounds > INT32_MAX)
                return finish(false, "unequip_projection_unavailable");
            const auto guid = format_guid(completed.guid);
            const auto returned_rounds = slot_drop ? std::nullopt : std::optional{static_cast<int>(rounds)};
            if (const auto failure = silverfish::native_guest_item::finish_local_removal(scope.pawn.Get(), canonical_host_save(),
                    completed.prior_held.Get(), completed.expected - 1, {guid.data(), guid.size()}, returned_rounds);
                !failure.empty()) return finish(false, failure);
        }
        auto* manager = completed.manager.Get();
        auto* panel = completed.panel.Get();
        if (!exact_drop_screen(manager, completed.screen.Get(), panel))
            return finish(true, "screen_closed");
        if (completed.entry == "split")
        {
            auto* cancel = stock_no_args(manager, Unreal::FName(STR("CancelSplitStack")));
            if (!cancel) return finish(false, "refresh_unavailable");
            manager->ProcessEvent(cancel, nullptr);
        }
        if (completed.entry == "context_menu" || completed.entry == "equipped_context_menu" || completed.entry == "equip" ||
            completed.entry == "worn_drop_context_menu" || completed.entry == "quick_drop_context_menu" ||
            completed.entry == "unequip" ||
            completed.entry == "take-ammo" ||
            completed.entry.starts_with("use-"))
        {
            const Unreal::FName close_name{STR("CloseContextMenu")};
            auto* close = stock_no_args(manager, close_name);
            if (!close) return finish(false, "refresh_unavailable");
            manager->ProcessEvent(close, nullptr);
            if (!exact_drop_screen(manager, completed.screen.Get(), panel))
                return finish(true, "screen_closed");
        }
        const Unreal::FName refresh_name{STR("FullRefresh")};
        auto* refresh = stock_no_args(panel, refresh_name);
        if (!refresh) return finish(false, "refresh_unavailable");
        panel->ProcessEvent(refresh, nullptr);
        if (completed.entry == "equip" || completed.entry == "unequip" || completed.entry == "take-ammo" || slot_drop)
        {
            auto* slots = field<Unreal::FArrayProperty>(manager, STR("EquipSlots"));
            auto* slot_property = slots ? Unreal::CastField<Unreal::FObjectProperty>(slots->GetInner()) : nullptr;
            if (!slot_property) return finish(false, "refresh_unavailable");
            Unreal::FScriptArrayHelper widgets(slots, slots->ContainerPtrToValuePtr<void>(manager));
            if (widgets.Num() < 8 || widgets.Num() > 16) return finish(false, "refresh_unavailable");
            const auto last = completed.entry != "take-ammo" && completed.expected > 8 ? 10 : 8;
            if (widgets.Num() < last) return finish(false, "refresh_unavailable");
            for (int index = 0; index < last; ++index)
            {
                auto* slot = object_value(slot_property, widgets.GetRawPtr(index));
                if (!exact_class(slot, equipment_slot_path) || !same_widget_player(slot) ||
                    object_field(slot, STR("ItemManager")) != manager) return finish(false, "refresh_unavailable");
                if (index >= 8 && unequip_worn_slot(manager, completed.screen.Get(), slot) != index)
                    return finish(false, "refresh_unavailable");
                auto* refresh_slot = stock_no_args(slot, refresh_name);
                if (!refresh_slot) return finish(false, "refresh_unavailable");
                slot->ProcessEvent(refresh_slot, nullptr);
            }
        }
        // A co-op drop changes both the source panel and the stock floor list.
        // Rebuild the floor cards from the live actors instead of keeping their old entries.
        auto* screen = completed.screen.Get();
        if (exact_drop_screen(manager, screen, panel))
        {
            auto* floor = object_field(screen, STR("FloorPanel"));
            auto* refresh_floor = stock_no_args(floor, refresh_name);
            if (!refresh_floor) return finish(false, "refresh_unavailable");
            floor->ProcessEvent(refresh_floor, nullptr);
        }
        return finish(true, "refreshed");
    }

    class RestoreItem
    {
    public:
        static bool supports(Unreal::FStructProperty* property, const Unreal::UScriptStruct* type)
        {
            return item_struct(property, type) && property->GetSize() > 0 && property->GetSize() <= capacity &&
                   property->GetMinAlignment() <= alignof(std::max_align_t);
        }

        RestoreItem(Unreal::FStructProperty* property, void* value) : property(property), value(value)
        {
            property->InitializeValue(original.data());
            property->CopyCompleteValue(original.data(), value);
        }

        ~RestoreItem()
        {
            property->CopyCompleteValue(value, original.data());
            property->DestroyValue(original.data());
        }

        RestoreItem(const RestoreItem&) = delete;
        RestoreItem& operator=(const RestoreItem&) = delete;

    private:
        static constexpr int capacity = 256;
        Unreal::FStructProperty* property;
        void* value;
        alignas(std::max_align_t) std::array<std::byte, capacity> original{};
    };

    template <TransportKind kind>
    int lua_inspect_cube(const Lua& lua)
    {
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
        {
            return probe_result(lua, false, error);
        }
        return probe_result(lua, true, match.record ? "present" : "absent");
    }

    silverfish::native_transport::TransportResult debit_transport_cube(TransportKind kind,
        const Guid& guid, const TransportInventory& match)
    {
        if (!match.record) return {true, "absent"};
        auto* instance = scope.instance.Get();
        const Unreal::FName carry_name{STR("Calc_CarryWeight")};
        auto* recalculate = stock_no_args(instance, carry_name);
        if (!recalculate) return {false, "stock_carry_weight_function_unavailable"};
        Unreal::FScriptArrayHelper backpack(match.backpack, match.backpack->ContainerPtrToValuePtr<void>(match.save));
        backpack.RemoveValues(match.index, 1);
        instance->ProcessEvent(recalculate, nullptr);
        TransportInventory current;
        if (canonical_host_save() != match.save || !locate_transport(match.save, kind, guid, current).empty() || current.record)
            return {false, "mutation_unverified_cube_debit"};
        return {true, "removed"};
    }

    template <TransportKind kind>
    int lua_commit_cube(const Lua& lua)
    {
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
            return probe_result(lua, false, error);
        const auto result = debit_transport_cube(kind, guid, match);
        return probe_result(lua, result.accepted, result.status);
    }

    constexpr auto max_stack_quantity = std::numeric_limits<std::int32_t>::max();
    constexpr std::string_view stock_stardust_payload = "stock-default-v1";
    constexpr std::string_view stock_fruiting_payload = "stock-fruiting-default-v1";

    [[nodiscard]] constexpr std::string_view stack_recovery_payload(TransportKind kind)
    {
        return stack_status(kind, stock_stardust_payload, stock_fruiting_payload);
    }

    [[nodiscard]] constexpr std::string_view quantity_required(TransportKind kind)
    {
        return stack_status(kind, "positive_stardust_quantity_required_on_game_thread",
                            "positive_fruiting_stardust_quantity_required_on_game_thread");
    }

    struct StackTotals
    {
        Unreal::FDoubleProperty* weight{};
        Unreal::FIntProperty* value{};
        double total_weight{};
        std::int32_t total_value{};

        [[nodiscard]] bool matches(const void* item) const
        {
            return weight->GetPropertyValueInContainer(item) == total_weight && value->GetPropertyValueInContainer(item) == total_value;
        }

        void write(void* item) const
        {
            weight->SetPropertyValueInContainer(item, total_weight);
            value->SetPropertyValueInContainer(item, total_value);
        }
    };

    [[nodiscard]] bool calculate_totals(const TransportInventory& match, std::int32_t quantity, StackTotals& totals)
    {
        auto* stock_weight = field<Unreal::FDoubleProperty>(match.defaults, STR("Weight"));
        auto* stock_value = field<Unreal::FIntProperty>(match.defaults, STR("Value"));
        totals.weight = field<Unreal::FDoubleProperty>(match.item, item_weight_name);
        totals.value = field<Unreal::FIntProperty>(match.item, item_value_name);
        if (!stock_weight || !stock_value || !totals.weight || !totals.value || quantity <= 0)
        {
            return false;
        }
        const auto weight = stock_weight->GetPropertyValueInContainer(match.defaults) * quantity;
        const auto value = static_cast<std::int64_t>(stock_value->GetPropertyValueInContainer(match.defaults)) * quantity;
        if (!std::isfinite(weight) || weight < 0 || value < 0 || value > max_stack_quantity)
        {
            return false;
        }
        totals.total_weight = weight;
        totals.total_value = static_cast<std::int32_t>(value);
        return true;
    }

    int stack_result(const Lua& lua, bool ok, std::string_view detail, std::int32_t quantity = 0)
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        lua.set_integer(quantity);
        return 3;
    }

    [[nodiscard]] std::optional<std::int32_t> stack_quantity_argument(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(3))
        {
            return std::nullopt;
        }
        const auto quantity = lua.get_integer(3);
        if (quantity <= 0 || quantity > max_stack_quantity)
        {
            return std::nullopt;
        }
        return static_cast<std::int32_t>(quantity);
    }

    silverfish::native_transport::TransportResult debit_transport_stack(TransportKind kind,
        const Guid& guid, const TransportInventory& match, std::int32_t before)
    {
        const auto remaining = before - 1;
        if (match.quantity == remaining) return {true, "already_debited", remaining};
        if (match.quantity != before)
        {
            const auto status = match.record ?
                stack_status(kind, "stardust_stack_quantity_mismatch", "fruiting_stardust_stack_quantity_mismatch") :
                stack_status(kind, "stardust_stack_missing", "fruiting_stardust_stack_missing");
            return {false, status, match.quantity};
        }
        auto* instance = scope.instance.Get();
        const Unreal::FName carry_name{STR("Calc_CarryWeight")};
        auto* recalculate = stock_no_args(instance, carry_name);
        if (!recalculate) return {false, "stock_carry_weight_function_unavailable", match.quantity};
        if (remaining == 0)
        {
            Unreal::FScriptArrayHelper backpack(match.backpack, match.backpack->ContainerPtrToValuePtr<void>(match.save));
            backpack.RemoveValues(match.index, 1);
        }
        else
        {
            StackTotals totals;
            if (!calculate_totals(match, remaining, totals))
                return {false, stack_status(kind, "stock_stardust_stack_totals_unavailable",
                    "stock_fruiting_stardust_stack_totals_unavailable"), match.quantity};
            match.ammo->SetPropertyValueInContainer(match.record, remaining);
            totals.write(match.record);
        }
        instance->ProcessEvent(recalculate, nullptr);
        TransportInventory current;
        if (canonical_host_save() != match.save || !locate_transport(match.save, kind, guid, current).empty() ||
            current.quantity != remaining) return {false, "mutation_unverified_stardust_debit"};
        return {true, remaining > 0 ? "decremented" : "removed", remaining};
    }

    template <TransportKind kind>
    int lua_commit_stack(const Lua& lua)
    {
        const auto before = stack_quantity_argument(lua);
        if (!before) return stack_result(lua, false, quantity_required(kind));
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
            return stack_result(lua, false, error);
        const auto result = debit_transport_stack(kind, guid, match, *before);
        return stack_result(lua, result.accepted, result.status, result.quantity);
    }

    struct StockItemMetadata
    {
        Unreal::UObject* defaults;
        Unreal::FNameProperty* stock_tag;
        Unreal::FStructProperty* stock_data;
        Unreal::FBoolProperty* stock_never_drop;
        Unreal::FNameProperty* item_tag;
        Unreal::FStructProperty* item_data;
        Unreal::FBoolProperty* item_never_drop;

        explicit StockItemMetadata(const TransportInventory& match) :
            defaults(match.defaults), stock_tag(field<Unreal::FNameProperty>(defaults, STR("DataTag"))),
            stock_data(field<Unreal::FStructProperty>(defaults, STR("DataStruct"))),
            stock_never_drop(field<Unreal::FBoolProperty>(defaults, STR("NeverDrop"))),
            item_tag(field<Unreal::FNameProperty>(match.item, STR("DataTag_22_F7E8E22945F4F943ADE1AE85C4A2B99D"))),
            item_data(field<Unreal::FStructProperty>(match.item, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"))),
            item_never_drop(field<Unreal::FBoolProperty>(match.item, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"))) {}

        [[nodiscard]] bool available() const
        {
            auto* data_type = item_data ? item_data->GetStruct().Get() : nullptr;
            return stock_tag && stock_data && stock_never_drop && item_tag && item_never_drop && data_type &&
                stock_data->GetStruct().Get() == data_type && data_type->GetPathName() == STR("/Script/StructUtils.InstancedStruct");
        }

        [[nodiscard]] bool matches(const void* item) const
        {
            return item_never_drop->GetPropertyValueInContainer(item) == stock_never_drop->GetPropertyValueInContainer(defaults) &&
                   item_tag->Identical(item_tag->ContainerPtrToValuePtr<void>(item), stock_tag->ContainerPtrToValuePtr<void>(defaults)) &&
                   item_data->Identical(item_data->ContainerPtrToValuePtr<void>(item), stock_data->ContainerPtrToValuePtr<void>(defaults));
        }

        void copy_to(void* item) const
        {
            item_never_drop->SetPropertyValueInContainer(item, stock_never_drop->GetPropertyValueInContainer(defaults));
            item_tag->CopyCompleteValue(item_tag->ContainerPtrToValuePtr<void>(item), stock_tag->ContainerPtrToValuePtr<void>(defaults));
            item_data->CopyCompleteValue(item_data->ContainerPtrToValuePtr<void>(item), stock_data->ContainerPtrToValuePtr<void>(defaults));
        }
    };

    [[nodiscard]] bool stock_stack(const TransportInventory& match)
    {
        const StockItemMetadata metadata(match);
        StackTotals totals;
        return match.record && metadata.available() && calculate_totals(match, match.quantity, totals) &&
               metadata.matches(match.record) && totals.matches(match.record);
    }

    [[nodiscard]] std::string_view append_stock_transport(TransportKind kind, const TransportInventory& match,
                                                         const Guid& guid, std::int32_t ammo)
    {
        const StockItemMetadata metadata(match);
        if (!metadata.available())
        {
            return kind == TransportKind::Matrix ? "stock_matrix_defaults_unavailable" :
                transport_status(kind, "stock_gold_defaults_unavailable", "stock_blue_defaults_unavailable",
                                 "stock_stardust_defaults_unavailable", "stock_red_defaults_unavailable",
                                 "stock_green_defaults_unavailable", "stock_fruiting_stardust_defaults_unavailable",
                                 "stock_purple_defaults_unavailable");
        }
        StackTotals totals;
        if (!calculate_totals(match, stackable_transport(kind) ? ammo : 1, totals))
        {
            return kind == TransportKind::Matrix ? "invalid_stock_matrix_defaults" :
                transport_status(kind, "invalid_stock_gold_defaults", "invalid_stock_blue_defaults",
                                 "invalid_stock_stardust_defaults", "invalid_stock_red_defaults", "invalid_stock_green_defaults",
                                 "invalid_stock_fruiting_stardust_defaults", "invalid_stock_purple_defaults");
        }
        auto* instance = scope.instance.Get();
        const Unreal::FName carry_name{STR("Calc_CarryWeight")};
        auto* recalculate = stock_no_args(instance, carry_name);
        if (!recalculate)
        {
            return "stock_carry_weight_function_unavailable";
        }
        const GuidFields fields(match.item);
        Unreal::FScriptArrayHelper backpack(match.backpack, match.backpack->ContainerPtrToValuePtr<void>(match.save));
        if (backpack.Num() >= inventory_limit)
        {
            return "stock_inventory_size_out_of_range";
        }
        auto* item = backpack.GetRawPtr(backpack.AddValue());
        match.item_class->SetObjectPropertyValue(match.item_class->ContainerPtrToValuePtr<void>(item), match.transport_class);
        match.ammo->SetPropertyValueInContainer(item, ammo);
        totals.write(item);
        metadata.copy_to(item);
        fields.write(item, guid);
        instance->ProcessEvent(recalculate, nullptr);
        return {};
    }

    [[nodiscard]] std::string_view matrix_fixture_arguments(const Lua& lua, Guid& guid, bool* record_anchor = nullptr)
    {
        if (!fixtures_enabled()) return "native_matrix_fixtures_disabled";
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != (record_anchor ? 3 : 2) ||
            !lua.is_integer(1) || !lua.is_string(2))
            return "matrix_fixture_pawn_and_guid_required";
        if (record_anchor && !lua.is_string(3)) return "matrix_fixture_action_required";

        // LuaMadeSimple removes each argument as it reads it, so consume from the front.
        const auto address = lua.get_integer();
        if (!parse_guid(lua.get_string(), guid)) return "invalid_matrix_guid";
        if (record_anchor)
        {
            const auto action = lua.get_string();
            if (action != "record" && action != "activate") return "matrix_fixture_action_required";
            *record_anchor = action == "record";
        }
        return current_host_argument(address) ? "" : "current_transport_host_required";
    }

    int lua_seed_matrix(const Lua& lua)
    {
        Guid guid{};
        if (const auto error = matrix_fixture_arguments(lua, guid); !error.empty()) return probe_result(lua, false, error);

        auto* save = canonical_host_save();
        MatrixInventory inventory;
        if (const auto error = locate_matrix(save, guid, inventory); !error.empty()) return probe_result(lua, false, error);
        if (inventory.row) return probe_result(lua, true, "present");

        TransportInventory stock;
        stock.save = save;
        stock.backpack = inventory.backpack;
        stock.item = inventory.row_type;
        stock.item_class = field<Unreal::FClassProperty>(stock.item, item_class_name);
        stock.ammo = field<Unreal::FIntProperty>(stock.item, item_ammo_name);
        stock.transport_class = inventory.type;
        stock.defaults = stock.transport_class->GetClassDefaultObject().Get();
        auto* default_ammo = field<Unreal::FIntProperty>(stock.defaults, STR("Ammo"));
        auto* stacks = field<Unreal::FBoolProperty>(stock.defaults, STR("Stacks"));
        if (!stock.item_class || !stock.ammo || !default_ammo || !stacks || stacks->GetPropertyValueInContainer(stock.defaults))
            return probe_result(lua, false, "stock_matrix_defaults_unavailable");

        const auto ammo = default_ammo->GetPropertyValueInContainer(stock.defaults);
        if (const auto error = append_stock_transport(TransportKind::Matrix, stock, guid, ammo); !error.empty())
            return probe_result(lua, false, error);

        MatrixInventory check;
        const StockItemMetadata metadata(stock);
        StackTotals totals;
        const bool intact = canonical_host_save() == save && locate_matrix(save, guid, check).empty() &&
                            check.backpack_index >= 0 && check.row && metadata.matches(check.row) &&
                            stock.ammo->GetPropertyValueInContainer(check.row) == ammo &&
                            calculate_totals(stock, 1, totals) && totals.matches(check.row);
        return probe_result(lua, intact, intact ? "seeded" : "stock_matrix_fixture_seed_unverified");
    }

    int lua_equip_matrix(const Lua& lua)
    {
        Guid guid{};
        if (const auto error = matrix_fixture_arguments(lua, guid); !error.empty()) return probe_result(lua, false, error);

        auto* save = canonical_host_save();
        auto* pawn = scope.pawn.Get();
        auto* equipped = object_field(pawn, STR("EquipedItem"));
        Guid actual{};
        if (equipped_matrix_guid(save, equipped, actual).empty() && actual == guid)
            return probe_result(lua, true, "equipped");

        MatrixInventory inventory;
        if (const auto error = locate_matrix(save, guid, inventory); !error.empty()) return probe_result(lua, false, error);
        if (!inventory.row || !transport_use_eligible(pawn)) return probe_result(lua, false, "stock_matrix_fixture_equip_ineligible");

        const Unreal::FName equip_name{STR("Equip_NextItem")};
        auto* equip = pawn->GetFunctionByNameInChain(equip_name);
        if (!equip || equip->GetOuterPrivate() != pawn->GetClassPrivate())
            return probe_result(lua, false, "stock_matrix_fixture_equip_function_unavailable");

        struct EquipParameters
        {
            std::int32_t index{};
            bool prev{};
        } parameters;
        auto* index = field<Unreal::FIntProperty>(equip, STR("Index"));
        auto* prev = field<Unreal::FBoolProperty>(equip, STR("Prev"));
        if (!index || !index->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            index->HasAnyPropertyFlags(Unreal::CPF_OutParm) || index->GetOffset_Internal() != offsetof(EquipParameters, index))
            return probe_result(lua, false, "stock_matrix_fixture_equip_index_unavailable");
        if (!prev || !prev->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            prev->HasAnyPropertyFlags(Unreal::CPF_OutParm) || prev->GetOffset_Internal() != offsetof(EquipParameters, prev))
            return probe_result(lua, false, "stock_matrix_fixture_equip_prev_unavailable");
        if (equip->GetNumParms() != 2 || equip->GetReturnProperty() ||
            equip->GetParmsSize() < offsetof(EquipParameters, prev) + sizeof(bool) || equip->GetParmsSize() > sizeof(EquipParameters))
            return probe_result(lua, false, "stock_matrix_fixture_equip_parameter_layout_unavailable");

        auto* selected = field<Unreal::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (!selected) return probe_result(lua, false, "stock_matrix_fixture_selected_slot_unavailable");
        const Unreal::FName carry_name{STR("Calc_CarryWeight")};
        auto* instance = scope.instance.Get();
        auto* recalculate = stock_no_args(instance, carry_name);
        if (!recalculate) return probe_result(lua, false, "stock_carry_weight_function_unavailable");

        const auto old_slot = selected->GetPropertyValueInContainer(save);
        auto new_slot = inventory.equipped_index;
        if (new_slot < 0)
        {
            auto* item = Unreal::CastField<Unreal::FStructProperty>(inventory.equipment->GetInner());
            auto* item_class = field<Unreal::FClassProperty>(inventory.row_type, item_class_name);
            const GuidFields fields(inventory.row_type);
            if (!item || !item_class || !fields.valid()) return probe_result(lua, false, "stock_matrix_inventory_schema_unavailable");

            Unreal::FScriptArrayHelper equipment(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(save));
            for (int slot = 0; slot < equipment.Num(); ++slot)
            {
                const auto* row = equipment.GetRawPtr(slot);
                if (slot != old_slot && !object_value(item_class, row) && fields.read(row) == Guid{})
                {
                    new_slot = slot;
                    break;
                }
            }
            if (new_slot < 0) return probe_result(lua, false, "stock_matrix_fixture_empty_slot_required");

            Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(save));
            item->CopyCompleteValue(equipment.GetRawPtr(new_slot), inventory.row);
            backpack.RemoveValues(inventory.backpack_index, 1);
        }
        else if (new_slot == old_slot && live(equipped))
        {
            return probe_result(lua, false, "stock_matrix_fixture_equipped_slot_conflict");
        }

        index->SetPropertyValueInContainer(&parameters, new_slot);
        prev->SetPropertyValueInContainer(&parameters, false);
        pawn->ProcessEvent(equip, &parameters);
        instance->ProcessEvent(recalculate, nullptr);
        const bool verified = canonical_host_save() == save &&
            equipped_matrix_guid(save, object_field(pawn, STR("EquipedItem")), actual).empty() && actual == guid;
        return probe_result(lua, verified, verified ? "equipped" : "stock_matrix_fixture_equip_unverified");
    }

    int lua_probe_matrix(const Lua& lua)
    {
        Guid guid{};
        bool record_anchor = false;
        if (const auto error = matrix_fixture_arguments(lua, guid, &record_anchor); !error.empty())
            return probe_result(lua, false, error);
        const std::string_view action = record_anchor ? "record" : "activate";

        auto* save = canonical_host_save();
        auto* actor = object_field(scope.pawn.Get(), STR("EquipedItem"));
        Guid exact{};
        if (const auto error = equipped_matrix_guid(save, actor, exact); !error.empty()) return probe_result(lua, false, error);
        if (exact != guid) return probe_result(lua, false, "owned_equipped_matrix_guid_required");
        if (transport_request && request_current(*transport_request, save))
            return probe_result(lua, false, "another_transport_request_pending");

        auto* use = actor->GetFunctionByNameInChain(record_anchor ? entries->use_secondary : entries->use_primary);
        auto* held = field<Unreal::FBoolProperty>(use, STR("Held"));
        auto* variance = field<Unreal::FDoubleProperty>(use, STR("VarianceScaler"));
        struct UseParameters
        {
            bool held{};
            double variance{};
        } parameters;
        if (!held || use->GetOuterPrivate() != actor->GetClassPrivate() || use->GetReturnProperty() ||
            held->GetOffset_Internal() != offsetof(UseParameters, held) ||
            (record_anchor ? use->GetNumParms() != 1 || use->GetParmsSize() != sizeof(bool) :
                             use->GetNumParms() != 2 || use->GetParmsSize() != sizeof(UseParameters) ||
                                 !variance || variance->GetOffset_Internal() != offsetof(UseParameters, variance)))
            return probe_result(lua, false, "stock_matrix_fixture_use_schema_unavailable");

        // A prior completed probe may still own this input's pressed state.
        actor->ProcessEvent(use, &parameters);
        const auto count = receipt.count;
        held->SetPropertyValueInContainer(&parameters, true);
        actor->ProcessEvent(use, &parameters);
        const std::string_view queued = record_anchor ? "matrix_record_queued" : "matrix_activate_queued";
        const bool verified = receipt.count == count + 1 && receipt.role == "host" && receipt.item == teleport_cube.name &&
            receipt.reason == queued && transport_request && transport_request->kind == TransportKind::Matrix &&
            transport_request->entry == action && transport_request->guid == guid && request_current(*transport_request, save) &&
            transport_request->equipped_actor.Get() == actor && canonical_host_save() == save;
        if (!verified)
        {
            clear_matrix_input();
            return probe_result(lua, false, "stock_matrix_fixture_use_did_not_queue");
        }
        return probe_result(lua, true, queued);
    }

    template <TransportKind kind>
    int lua_seed_cube(const Lua& lua)
    {
        if (!fixtures_enabled())
        {
            return probe_result(lua, false, transport_status(kind, "native_gold_fixtures_disabled", "native_blue_fixtures_disabled",
                                                             "native_stardust_fixtures_disabled", "native_red_fixtures_disabled",
                                                             "native_green_fixtures_disabled", "native_fruiting_stardust_fixtures_disabled",
                                                             "native_purple_fixtures_disabled"));
        }
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
        {
            return probe_result(lua, false, error);
        }
        if (match.record)
        {
            return probe_result(lua, true, "present");
        }
        const auto error = append_stock_transport(kind, match, guid, -1);
        return error.empty() ? probe_result(lua, true, "seeded") : probe_result(lua, false, error);
    }

    template <TransportKind kind>
    int lua_inspect_stack(const Lua& lua)
    {
        Guid guid{};
        TransportInventory match;
        const auto error = transport_inventory_argument(lua, kind, guid, match);
        if (!error.empty())
        {
            stack_result(lua, false, error);
            lua.set_string("");
            return 4;
        }
        stack_result(lua, true, match.record ? "present" : "absent", match.quantity);
        lua.set_string(stock_stack(match) ? stack_recovery_payload(kind) : std::string_view{});
        return 4;
    }

    template <TransportKind kind>
    int lua_seed_stack(const Lua& lua)
    {
        if (!fixtures_enabled())
        {
            return stack_result(lua, false, stack_status(kind, "native_stardust_fixtures_disabled",
                                                         "native_fruiting_stardust_fixtures_disabled"));
        }
        const auto quantity = stack_quantity_argument(lua);
        if (!quantity)
        {
            return stack_result(lua, false, quantity_required(kind));
        }
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
        {
            return stack_result(lua, false, error);
        }
        if (match.record)
        {
            return match.quantity == *quantity ? stack_result(lua, true, "present", match.quantity) :
                stack_result(lua, false, stack_status(kind, "stardust_seed_quantity_mismatch", "fruiting_stardust_seed_quantity_mismatch"),
                             match.quantity);
        }
        const auto error = append_stock_transport(kind, match, guid, *quantity);
        return error.empty() ? stack_result(lua, true, "seeded", *quantity) : stack_result(lua, false, error);
    }

    silverfish::native_transport::TransportResult restore_transport_stack(TransportKind kind,
        const Guid& guid, const TransportInventory& match, std::int32_t quantity)
    {
        if (match.record)
            return match.quantity == quantity && stock_stack(match)
                ? silverfish::native_transport::TransportResult{true, "present", match.quantity}
                : silverfish::native_transport::TransportResult{false,
                    stack_status(kind, "stardust_recovery_item_conflict", "fruiting_stardust_recovery_item_conflict"),
                    match.quantity};
        const auto error = append_stock_transport(kind, match, guid, quantity);
        if (!error.empty()) return {false, error};
        TransportInventory current;
        if (canonical_host_save() != match.save || !locate_transport(match.save, kind, guid, current).empty() ||
            current.quantity != quantity || !stock_stack(current))
            return {false, "mutation_unverified_stardust_restore"};
        return {true, "restored", quantity};
    }

    template <TransportKind kind>
    int lua_restore_stack(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 4 || !lua.is_string(4) ||
            lua.get_string(4) != stack_recovery_payload(kind))
        {
            return stack_result(lua, false, stack_status(kind, "stock_stardust_recovery_payload_required_on_game_thread",
                                                         "stock_fruiting_stardust_recovery_payload_required_on_game_thread"));
        }
        const auto quantity = stack_quantity_argument(lua);
        if (!quantity)
        {
            return stack_result(lua, false, quantity_required(kind));
        }
        Guid guid{};
        TransportInventory match;
        if (const auto error = transport_inventory_argument(lua, kind, guid, match); !error.empty())
        {
            return stack_result(lua, false, error);
        }
        const auto result = restore_transport_stack(kind, guid, match, *quantity);
        return stack_result(lua, result.accepted, result.status, result.quantity);
    }

    template <TransportKind kind>
    int lua_probe_transport(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !fixtures_enabled() || lua.get_stack_size() != 3 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3))
        {
            return probe_result(lua, false, transport_status(kind, "gold_probe_fixture_required_on_game_thread",
                                                              "blue_probe_fixture_required_on_game_thread",
                                                              "stardust_probe_fixture_required_on_game_thread",
                                                              "red_probe_fixture_required_on_game_thread",
                                                              "green_probe_fixture_required_on_game_thread",
                                                              "fruiting_stardust_probe_fixture_required_on_game_thread",
                                                              "purple_probe_fixture_required_on_game_thread"));
        }
        Guid guid{};
        if (!parse_guid(lua.get_string(3), guid))
        {
            return probe_result(lua, false, transport_status(kind, "invalid_gold_guid", "invalid_blue_guid",
                                                             "invalid_stardust_guid", "invalid_red_guid", "invalid_green_guid",
                                                             "invalid_fruiting_stardust_guid", "invalid_purple_guid"));
        }
        const auto manager_address = lua.get_integer(2);
        if (manager_address <= 0 || !current_host_argument(lua.get_integer(1)))
        {
            return probe_result(lua, false, "current_transport_host_and_manager_required");
        }
        auto* manager = find_object(static_cast<std::uintptr_t>(manager_address), manager_path);
        if (!manager || !same_widget_player(manager))
        {
            return probe_result(lua, false, "current_local_item_manager_required");
        }
        auto* save = canonical_host_save();
        TransportInventory match;
        if (const auto error = locate_transport(save, kind, guid, match); !error.empty())
        {
            return probe_result(lua, false, error);
        }
        if (!match.record)
        {
            return probe_result(lua, false, owned_backpack_required(kind));
        }
        if (transport_request && request_current(*transport_request, save))
        {
            return probe_result(lua, false, pending_conflict(*transport_request, kind));
        }
        auto* held = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        const GuidFields fields(match.item);
        auto* function = stock_no_args(manager, entries->use_held);
        if (!RestoreItem::supports(held, match.item) || !function)
        {
            return probe_result(lua, false, "stock_held_item_schema_unavailable");
        }
        auto* value = held->ContainerPtrToValuePtr<void>(manager);
        if (object_value(match.item_class, value) || fields.read(value) != Guid{})
        {
            return probe_result(lua, false, "local_item_manager_is_holding_an_item");
        }
        const RestoreItem restore(held, value);

        // First prove this instance's stock entry is intercepted while the GUID is unusable.
        match.item_class->SetObjectPropertyValue(match.item_class->ContainerPtrToValuePtr<void>(value), match.transport_class);
        const auto before = receipt.count;
        manager->ProcessEvent(function, nullptr);
        if (receipt.count != before + 1 || receipt.role != "host" || receipt.item != transport_artifact(kind).name ||
            receipt.entry != "use_held_item" || receipt.reason != "coordinated_route_required")
        {
            return probe_result(lua, false, "stock_scratch_held_use_did_not_report_expected_denial");
        }
        held->CopyCompleteValue(value, match.record);
        manager->ProcessEvent(function, nullptr);
        TransportInventory after;
        const bool intact = locate_transport(canonical_host_save(), kind, guid, after).empty() && after.record &&
                            after.save == save && held->Identical(value, after.record);
        const bool queued = receipt.count == before + 2 && receipt.reason == queued_status(kind) && transport_request &&
                            transport_request->kind == kind && transport_request->guid == guid && request_current(*transport_request, save);
        if (!intact || !queued)
        {
            transport_request.reset();
            return probe_result(lua, false, intact ? transport_status(kind, "stock_gold_use_did_not_queue", "stock_blue_use_did_not_queue",
                                                                      "stock_stardust_use_did_not_queue", "stock_red_use_did_not_queue",
                                                                      "stock_green_use_did_not_queue", "stock_fruiting_stardust_use_did_not_queue",
                                                                      "stock_purple_use_did_not_queue") :
                                                    "stock_backpack_item_was_changed");
        }
        return probe_result(lua, true, transport_status(kind, "stock_gold_use_queued", "stock_blue_use_queued",
                                                        "stock_stardust_use_queued", "stock_red_use_queued", "stock_green_use_queued",
                                                        "stock_fruiting_stardust_use_queued", "stock_purple_use_queued"));
    }

    int lua_probe_gold_action(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !fixtures_enabled() || lua.get_stack_size() != 5 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) || !lua.is_integer(4) || !lua.is_string(5))
        {
            return probe_result(lua, false, "gold_action_probe_widgets_required_on_game_thread");
        }
        Guid guid{};
        if (!parse_guid(lua.get_string(5), guid))
        {
            return probe_result(lua, false, "invalid_gold_guid");
        }
        const auto card_address = lua.get_integer(4);
        const auto panel_address = lua.get_integer(3);
        const auto manager_address = lua.get_integer(2);
        if (card_address <= 0 || panel_address <= 0 || manager_address <= 0 || !current_host_argument(lua.get_integer(1)))
        {
            return probe_result(lua, false, "current_transport_host_and_widgets_required");
        }

        auto* manager = find_object(static_cast<std::uintptr_t>(manager_address), manager_path);
        auto* panel = find_object(static_cast<std::uintptr_t>(panel_address), panel_path);
        auto* card = find_object(static_cast<std::uintptr_t>(card_address), card_path);
        auto* menu = object_field(manager, STR("ItemContextMenu"));
        if (!manager || !panel || !card || !live(menu) || !exact_class(menu, context_menu_path) ||
            !same_widget_player(manager) || !same_widget_player(panel) || !same_widget_player(card))
        {
            return probe_result(lua, false, "owned_stock_inventory_widgets_required");
        }

        auto* save = canonical_host_save();
        constexpr auto kind = TransportKind::Gold;
        TransportInventory match;
        if (const auto error = locate_transport(save, kind, guid, match); !error.empty())
        {
            return probe_result(lua, false, error);
        }
        if (!match.record)
        {
            return probe_result(lua, false, "owned_backpack_cube_required");
        }
        if (transport_request && request_current(*transport_request, save))
        {
            return probe_result(lua, false, pending_conflict(*transport_request, kind));
        }

        auto* choose_card = field<Unreal::FObjectProperty>(menu, STR("Item Card"));
        auto* card_panel = field<Unreal::FObjectProperty>(card, STR("InventoryWidget"));
        auto* panel_target = field<Unreal::FObjectProperty>(panel, STR("Target"));
        auto* panel_manager = field<Unreal::FObjectProperty>(panel, STR("ItemManager"));
        auto* panel_index = field<Unreal::FIntProperty>(panel, STR("InventoryIndex"));
        auto* item = field<Unreal::FStructProperty>(card, STR("Item"));
        auto* function = stock_no_args(manager, entries->action_use);
        if (!choose_card || !card_panel || !panel_target || !panel_manager || !panel_index ||
            !RestoreItem::supports(item, match.item) || !function || panel_index->GetPropertyValueInContainer(panel) != 0)
        {
            return probe_result(lua, false, "stock_inventory_action_schema_unavailable");
        }

        const GuidFields fields(match.item);
        auto* value = item->ContainerPtrToValuePtr<void>(card);
        if (object_value(match.item_class, value) || fields.read(value) != Guid{} || object_value(choose_card, menu) ||
            object_value(card_panel, card) || object_value(panel_target, panel) || object_value(panel_manager, panel))
        {
            return probe_result(lua, false, "empty_scratch_inventory_widgets_required");
        }

        struct ScratchLinks
        {
            struct Link
            {
                Unreal::FObjectProperty* property;
                void* address;
                Unreal::UObject* target;
            };

            explicit ScratchLinks(std::array<Link, 4> links) : links(links)
            {
                for (const auto& link : links)
                {
                    link.property->SetObjectPropertyValue(link.address, link.target);
                }
            }

            ~ScratchLinks()
            {
                for (const auto& link : links)
                {
                    link.property->SetObjectPropertyValue(link.address, nullptr);
                }
            }

            std::array<Link, 4> links;
        };
        const ScratchLinks links(std::array{
            ScratchLinks::Link{panel_target, panel_target->ContainerPtrToValuePtr<void>(panel), scope.instance.Get()},
            ScratchLinks::Link{panel_manager, panel_manager->ContainerPtrToValuePtr<void>(panel), manager},
            ScratchLinks::Link{card_panel, card_panel->ContainerPtrToValuePtr<void>(card), panel},
            ScratchLinks::Link{choose_card, choose_card->ContainerPtrToValuePtr<void>(menu), card},
        });
        const RestoreItem restore(item, value);

        // Stock TakeCard looks up even zero GUIDs. Prove this hook using a GUID checked absent.
        auto unowned_guid = guid;
        unowned_guid.front() ^= 0x80000000U;
        if (unowned_guid == Guid{})
        {
            unowned_guid.back() = 1;
        }
        TransportInventory unowned;
        if (!locate_transport(save, kind, unowned_guid, unowned).empty() || unowned.record)
        {
            return probe_result(lua, false, "gold_action_canary_guid_not_absent");
        }
        match.item_class->SetObjectPropertyValue(match.item_class->ContainerPtrToValuePtr<void>(value), match.transport_class);
        fields.write(value, unowned_guid);
        const auto before = receipt.count;
        manager->ProcessEvent(function, nullptr);
        if (receipt.count != before + 1 || receipt.role != "host" || receipt.item != gold.name ||
            receipt.entry != "action_use" || receipt.reason != "owned_backpack_cube_required")
        {
            return probe_result(lua, false, "stock_scratch_inventory_action_did_not_report_expected_denial");
        }

        item->CopyCompleteValue(value, match.record);
        manager->ProcessEvent(function, nullptr);
        TransportInventory after;
        const bool intact = locate_transport(canonical_host_save(), kind, guid, after).empty() && after.record &&
                            after.save == save && item->Identical(value, after.record);
        const bool queued = receipt.count == before + 2 && receipt.reason == queued_status(kind) && transport_request &&
                            transport_request->kind == kind && transport_request->entry == "action_use" && transport_request->guid == guid &&
                            request_current(*transport_request, save);
        if (!intact || !queued)
        {
            transport_request.reset();
            return probe_result(lua, false, intact ? "stock_gold_action_use_did_not_queue" : "stock_backpack_item_was_changed");
        }
        return probe_result(lua, true, "stock_gold_action_use_queued");
    }

    int lua_probe_held_item(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || !hooks_ready.load(std::memory_order_acquire) ||
            lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_string(2) ||
            scope.generation != generation.load(std::memory_order_acquire) || Clock::now() >= scope.expires ||
            !current_player(scope))
        {
            return probe_result(lua, false, "current_local_transport_scope_required");
        }
        const auto item_id = lua.get_string(2);
        const auto address = lua.get_integer(1);
        const Artifact* item = nullptr;
        for (const auto& candidate : artifacts)
        {
            if (candidate.name == item_id)
            {
                item = &candidate;
                break;
            }
        }
        if (address <= 0 || !item)
        {
            return probe_result(lua, false, "exact_transport_probe_input_required");
        }
        auto* manager = find_object(static_cast<std::uintptr_t>(address), manager_path);
        if (!manager || !same_widget_player(manager))
        {
            return probe_result(lua, false, "current_local_item_manager_required");
        }

        auto* item_class = find<Unreal::UClass>(item->class_path);
        auto* held = field<Unreal::FStructProperty>(manager, STR("HeldItem"));
        auto* type = held ? held->GetStruct().Get() : nullptr;
        auto* class_property = field<Unreal::FClassProperty>(type, item_class_name);
        const GuidFields fields(type);
        auto* function = manager->GetFunctionByNameInChain(entries->use_held);
        auto* item_base = class_property ? class_property->GetMetaClass().Get() : nullptr;
        if (!item_class || !type || type->GetPathName() != item_path || !item_base || !item_class->IsChildOf(item_base) ||
            !fields.valid() || !function ||
            function->GetOuterPrivate() != manager->GetClassPrivate() || function->GetNumParms() != 0 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native) ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Net))
        {
            return probe_result(lua, false, "stock_held_item_schema_unavailable");
        }
        auto* record = held->ContainerPtrToValuePtr<void>(manager);
        auto* class_record = class_property->ContainerPtrToValuePtr<void>(record);
        if (class_property->GetObjectPropertyValue(class_record))
        {
            return probe_result(lua, false, "local_item_manager_is_holding_an_item");
        }
        if (fields.read(record) != Guid{})
        {
            return probe_result(lua, false, "local_held_item_guid_is_not_empty");
        }

        // Stock ItemIsValid rejects the zero GUID even with a valid class.
        // This exercises the real entry with no owned consumable or item row.
        struct RestoreClass
        {
            Unreal::FClassProperty* property;
            void* address;
            ~RestoreClass() { property->SetObjectPropertyValue(address, nullptr); }
        } restore{class_property, class_record};
        class_property->SetObjectPropertyValue(class_record, item_class);
        const auto before = receipt.count;
        manager->ProcessEvent(function, nullptr);
        const bool denied = receipt.count == before + 1 && receipt.item == item->name &&
                            receipt.entry == "use_held_item" && receipt.role == (scope.host ? "host" : "guest");
        return probe_result(lua, denied, denied ? "stock_held_use_denied" : "stock_held_use_did_not_report_expected_denial");
    }
}

#include "transport_matrix.inc"

bool silverfish::native_transport::resident_consumable_damage(RC::Unreal::UObject* pawn, RC::Unreal::UObject* source)
{
    const auto* attempt = Unreal::IsInGameThreadRaw() ? active_resident_consumable() : nullptr;
    return attempt && source && !attempt->packet && !attempt->mail &&
        resident_use.pawn.Get() == pawn && current_resident_use() && resident_use_actor(*attempt, source, attempt->effects);
}

std::optional<silverfish::native_transport::ResidentPersonalUse> silverfish::native_transport::observe_resident_personal_use(
    const session_observation::Snapshot& snapshot, Unreal::UObject* save, Unreal::UObject* screen)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_use_hooks_ready) return {};
    const auto visit = native_guest_join::ordinary_visit(snapshot);
    if (!visit || visit->save != save)
    {
        retire_resident_personal_use();
        return {};
    }
    auto* pawn = snapshot.pawns.front().actor;
    if (resident_use.world.Get() != snapshot.world || resident_use.pawn.Get() != pawn ||
        resident_use.controller.Get() != snapshot.controller || resident_use.save.Get() != save ||
        resident_use.session != visit->session || resident_use.visit != visit->visit ||
        resident_use.map != visit->map || resident_use.scope != visit->scope)
    {
        resident_use = {};
        resident_use.world = snapshot.world;
        resident_use.pawn = pawn;
        resident_use.controller = snapshot.controller;
        resident_use.instance = object_field(snapshot.world, STR("OwningGameInstance"));
        resident_use.save = save;
        resident_use.session = visit->session;
        resident_use.visit = visit->visit;
        resident_use.map = visit->map;
        resident_use.scope = visit->scope;
    }
    if (!screen && resident_use.drag.guid != Guid{})
    {
        auto* modal = top_stock_menu(snapshot.controller);
        // Keep the qualified inventory underneath its stock use confirmation.
        if (exact_class(modal, confirmation_path) && same_widget_player(modal, snapshot.controller, pawn) &&
            exact_resident_use_menu(resident_use.drag.manager.Get(), false))
            screen = resident_use.screen.Get();
    }
    resident_use.screen = screen;
    auto* manager = object_field(screen, STR("ItemManager"));
    if (manager && Clock::now() >= resident_use.next_delay_lookup &&
        std::ranges::any_of(resident_delay_hooks, [](const auto& hook) { return !hook.function.Get(); }))
    {
        resident_use.next_delay_lookup = Clock::now() + std::chrono::milliseconds{250};
        // Engine Blueprint libraries can be unavailable when UE4SS registers the mod.
        try
        {
            if (!resident_delay_hooks[0].function.Get())
                observe_resident_use_delay(resident_delay_hooks[0], STR("/Script/Engine.KismetSystemLibrary:Delay"));
            if (!resident_delay_hooks[1].function.Get())
                observe_resident_use_delay(resident_delay_hooks[1], STR("/Script/Engine.KismetSystemLibrary:RetriggerableDelay"));
        }
        catch (const std::exception&) {}
    }
    resident_use.manager = manager;
    resident_use.manager_address = reinterpret_cast<std::uintptr_t>(manager);
    resident_use.panel = object_field(screen, STR("BackpackPanel"));
    if (!resident_use.packets.empty())
    {
        const auto now = Clock::now();
        std::erase_if(resident_use.packets, [now](const auto& packet) {
            return packet.expires <= now || !packet.actor.Get();
        });
    }
    if (resident_use.pending.empty()) return {};
    auto& record = resident_use.pending.front();
    if (auto& delayed = record.delayed; delayed && !resident_use.use_callback)
    {
        const auto now = Clock::now();
        std::erase_if(delayed->used.continuations, [now](const auto& continuation) {
            return continuation.expires <= now || !continuation.actor.Get() || !continuation.callback.Get();
        });
        if (delayed->used.continuations.empty()) complete_resident_use(record);
    }
    if (record.delayed) return {};
    if (record.body.empty())
    {
        resident_use.pending.pop_front();
        return {};
    }
    return ResidentPersonalUse{record.sequence, record.body};
}

bool silverfish::native_transport::resident_consumable_waiting()
{
    return Unreal::IsInGameThreadRaw() && !resident_use.pending.empty();
}

void silverfish::native_transport::consume_resident_personal_use(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && !resident_use.pending.empty() &&
        resident_use.pending.front().sequence == sequence) resident_use.pending.pop_front();
}

std::uint64_t silverfish::native_transport::resident_vitals_use_sequence(std::string_view session, std::string_view visit)
{
    return Unreal::IsInGameThreadRaw() && !session.empty() && resident_use.session == session && resident_use.visit == visit
        ? resident_use.latest_vitals_use : 0;
}

void silverfish::native_transport::retire_resident_personal_use()
{
    if (Unreal::IsInGameThreadRaw() && !resident_use.session.empty()) resident_use = {};
}

std::optional<silverfish::native_transport::ResidentInventoryDrop>
silverfish::native_transport::observe_resident_inventory_drop(const session_observation::Snapshot& snapshot,
    Unreal::UObject* save, std::string_view host_scope)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_use_hooks_ready) return {};
    const auto guest = host_scope.empty() ? native_guest_join::ordinary_visit(snapshot) : std::nullopt;
    const bool host = !host_scope.empty() && native_host_resume::ordinary_active() && !snapshot.server_connection;
    if ((!host && (!guest || guest->save != save)) || !snapshot.world || !snapshot.driver || !snapshot.controller ||
        !live(save) || snapshot.pawns.empty())
    {
        retire_resident_inventory_drops();
        return {};
    }

    const auto& local = snapshot.pawns.front();
    const auto scope_name = host ? host_scope : guest->scope;
    const auto session = host ? std::string_view{} : guest->session;
    const auto visit = host ? std::string_view{} : guest->visit;
    auto& drop = resident_drop;
    if (drop.world.Get() != snapshot.world || drop.driver.Get() != snapshot.driver ||
        drop.pawn.Get() != local.actor || drop.controller.Get() != snapshot.controller ||
        drop.save.Get() != save || drop.scope != scope_name || drop.session != session ||
        drop.visit != visit || drop.map != snapshot.map)
    {
        drop = {};
        drop.world = snapshot.world;
        drop.driver = snapshot.driver;
        drop.pawn = local.actor;
        drop.controller = snapshot.controller;
        drop.save = save;
        drop.instance = object_field(snapshot.world, STR("OwningGameInstance"));
        drop.scope = scope_name;
        drop.session = session;
        drop.visit = visit;
        drop.map = snapshot.map;
        drop.host = host;
    }
    if (!resident_drop_current())
    {
        retire_resident_inventory_drops();
        return {};
    }
    if (drop.records.empty()) return {};
    auto& record = drop.records.front();
    const auto sequence = record.sequence;
    if (const auto equipment = std::exchange(record.equipment, std::nullopt))
    {
        // Let the stock widget finish moving the row before touching its held actor.
        const auto guid = format_guid(equipment->guid);
        const auto failure = silverfish::native_guest_item::finish_stock_drop_removal(drop.pawn.Get(), save,
            equipment->held.Get(), host, equipment->slot, {guid.data(), guid.size()});
        if (!failure.empty())
            RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] Held drop cleanup skipped: {}\n"),
                RC::to_wstring(failure));
        if (drop.records.empty() || drop.records.front().sequence != sequence || !resident_drop_current()) return {};
    }
    return ResidentInventoryDrop{sequence, drop.records.front().body};
}

bool silverfish::native_transport::resident_inventory_drop_pending()
{
    return Unreal::IsInGameThreadRaw() && !resident_drop.records.empty();
}

void silverfish::native_transport::consume_resident_inventory_drop(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && !resident_drop.records.empty() &&
        resident_drop.records.front().sequence == sequence)
        resident_drop.records.pop_front();
}

void silverfish::native_transport::retire_resident_inventory_drops()
{
    if (Unreal::IsInGameThreadRaw()) resident_drop = {};
}

Unreal::UObject* silverfish::native_transport::find_resident_dropped_actor(Unreal::UWorld* world,
    Unreal::UObject* pawn, std::string_view full_name)
{
    if (!Unreal::IsInGameThreadRaw() || resident_drop.world.Get() != world || resident_drop.pawn.Get() != pawn ||
        !resident_drop_current()) return nullptr;
    const auto actor = std::ranges::find_if(resident_drop.actors, [&](const auto& entry) {
        return entry.second.name == full_name && entry.second.actor.Get() == entry.first;
    });
    return actor != resident_drop.actors.end() && live(actor->first) ? actor->first : nullptr;
}

bool silverfish::native_transport::release_resident_dropped_actor(Unreal::UWorld* world,
    Unreal::UObject* pawn, std::string_view full_name)
{
    if (full_name.starts_with(stock_enemy_drops::ordinary_drop_prefix))
        return stock_enemy_drops::release_ordinary_drop(world, pawn,
            full_name.substr(stock_enemy_drops::ordinary_drop_prefix.size()));
    if (!Unreal::IsInGameThreadRaw() || resident_drop.world.Get() != world || resident_drop.pawn.Get() != pawn ||
        !resident_drop_current()) return false;
    const auto found = std::ranges::find_if(resident_drop.actors, [&](const auto& entry) {
        return entry.second.name == full_name;
    });
    if (found == resident_drop.actors.end()) return true;
    if (auto* actor = found->second.actor.Get(); actor && native_guest_drop_projection::owns_actor(actor)) return false;
    resident_drop.actors.erase(found);
    return true;
}

bool silverfish::native_transport::resident_drop_waiting_for_adoption(Unreal::UObject* actor)
{
    if (!actor || !Unreal::IsInGameThreadRaw()) return false;
    const auto found = resident_drop.actors.find(actor);
    const bool own_drop = found != resident_drop.actors.end() && found->second.actor.Get() == actor && resident_drop_current();
    return (own_drop || stock_enemy_drops::waiting_for_ordinary_adoption(actor)) &&
        !native_guest_drop_projection::owns_actor(actor);
}

bool silverfish::native_transport::configure_resident_transport(const session_observation::Snapshot& snapshot,
    Unreal::UObject* save, std::string_view host_scope)
{
    if (!Unreal::IsInGameThreadRaw()) return false;
    const auto guest = host_scope.empty() ? native_guest_join::ordinary_visit(snapshot) : std::nullopt;
    const bool host = !host_scope.empty() && native_host_resume::ordinary_active() && !snapshot.server_connection;
    if (!hooks_ready.load(std::memory_order_acquire) || (!host && (!guest || guest->save != save)) ||
        !live(save) || snapshot.pawns.empty())
    {
        retire_resident_transport();
        return false;
    }
    const auto name = host ? host_scope : guest->scope;
    const auto session = host ? std::string_view{} : guest->session;
    const auto visit = host ? std::string_view{} : guest->visit;
    auto* pawn = snapshot.pawns.front().actor;
    if (resident_transport.scope != name || resident_transport.session != session ||
        resident_transport.visit != visit || resident_transport.map != snapshot.map || resident_transport.save.Get() != save ||
        scope.pawn.Get() != pawn || scope.driver.Get() != snapshot.driver || scope.host != host)
    {
        retire_resident_transport();
        resident_transport.scope = name;
        resident_transport.session = session;
        resident_transport.visit = visit;
        resident_transport.map = snapshot.map;
        resident_transport.save = save;
    }
    if (enroll_pawn(pawn, host) && scope.world.Get() == snapshot.world && scope.controller.Get() == snapshot.controller &&
        scope.driver.Get() == snapshot.driver && scope.server.Get() == snapshot.server_connection && canonical_host_save() == save)
        return true;
    retire_resident_transport();
    return false;
}

namespace
{
bool resident_cursor_stable(const Unreal::TCHAR* stock_screen)
{
    auto* controller = scope.controller.Get();
    auto* menus = field<Unreal::FArrayProperty>(controller, STR("MenuStack"));
    auto* element = menus ? Unreal::CastField<Unreal::FObjectProperty>(menus->GetInner()) : nullptr;
    if (!element || element->GetArrayDim() != 1) return false;
    Unreal::FScriptArrayHelper stack(menus, menus->ContainerPtrToValuePtr<void>(controller));
    if (stack.Num() > inventory_limit) return false;
    for (int index = stack.Num() - 1; index >= 0; --index)
    {
        auto* menu = object_value(element, stack.GetRawPtr(index));
        if (!exact_class(menu, stock_screen)) continue;
        auto* manager = object_field(menu, STR("ItemManager"));
        auto* holding = field<Unreal::FBoolProperty>(manager, STR("HoldingItem"));
        auto* taking = field<Unreal::FBoolProperty>(manager, STR("IsTakingItem"));
        return holding && taking && !holding->GetPropertyValueInContainer(manager) &&
            !taking->GetPropertyValueInContainer(manager);
    }
    return true;
}

}

bool silverfish::native_transport::resident_stash_stable() { return resident_cursor_stable(stash_screen_path); }
bool silverfish::native_transport::resident_backpack_stable() { return resident_cursor_stable(inventory_screen_path); }

std::optional<silverfish::native_transport::ResidentTransportIntent> silverfish::native_transport::peek_resident_transport()
{
    if (!Unreal::IsInGameThreadRaw() || resident_transport.scope.empty() || !scope.host || !active_scope()) return {};
    auto* save = canonical_host_save();
    if (!save || save != resident_transport.save.Get()) return {};
    if (resident_transport.intent) return resident_transport.intent;
    if (!transport_request || !request_current(*transport_request, save) ||
        !transport_use_eligible(scope.pawn.Get()) || resident_transport_sequence >= static_cast<std::uint64_t>(max_drop_sequence))
        return {};
    const auto& request = *transport_request;
    if (Clock::now() < request.ready_after) return {};
    auto kind = std::string_view{};
    if (request.kind == TransportKind::Matrix)
    {
        Guid guid{};
        if (!equipped_matrix_guid(save, request.equipped_actor.Get(), guid).empty() || guid != request.guid) return {};
        kind = "matrix";
    }
    else
    {
        TransportInventory match;
        if (!locate_transport(save, request.kind, request.guid, match).empty() || !match.record) return {};
        kind = transport_artifact(request.kind).name;
    }
    const auto guid = format_guid(request.guid);
    resident_transport.intent.emplace(ResidentTransportIntent{
        ++resident_transport_sequence, kind, std::string{guid.data(), guid.size()}, request.entry});
    return resident_transport.intent;
}

bool silverfish::native_transport::consume_resident_transport(std::uint64_t sequence)
{
    if (!Unreal::IsInGameThreadRaw() || !resident_transport.intent || resident_transport.intent->sequence != sequence)
        return false;
    resident_transport.intent.reset();
    transport_request.reset();
    return true;
}

void silverfish::native_transport::retire_resident_transport()
{
    if (!Unreal::IsInGameThreadRaw() || resident_transport.scope.empty()) return;
    resident_transport = {};
    sealed_confirmation.reset();
    sealed_request.reset();
    transport_request.reset();
    matrix_inputs = {};
    if (!stash_screen.resident) scope = {};
}

std::optional<silverfish::native_transport::ResidentPersonalUse> silverfish::native_transport::peek_resident_sealed_use()
{
    if (!Unreal::IsInGameThreadRaw() || resident_transport.scope.empty() || !active_scope() || !sealed_request) return {};
    return ResidentPersonalUse{sealed_request->sequence, sealed_request->body};
}

void silverfish::native_transport::consume_resident_sealed_use(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && sealed_request && sealed_request->sequence == sequence) sealed_request.reset();
}

silverfish::native_transport::TransportResult silverfish::native_transport::operate_resident_transport(
    const session_observation::Snapshot& snapshot, Unreal::UObject* save, std::string_view host_scope,
    std::string_view kind, std::string_view operation, std::string_view guid_text, std::int32_t quantity,
    std::string_view payload)
{
    if (host_scope.empty() || !configure_resident_transport(snapshot, save, host_scope))
        return {false, "current_transport_host_required"};
    Guid guid{};
    if (!parse_guid(guid_text, guid)) return {false, "invalid_transport_guid"};
    if (kind == "matrix")
    {
        if (operation != "inspect" || quantity || !payload.empty()) return {false, "invalid_matrix_operation"};
        MatrixInventory inventory;
        if (const auto error = locate_matrix(save, guid, inventory); !error.empty()) return {false, error};
        return inventory.row ? TransportResult{true, "present", 1} : TransportResult{false, "owned_matrix_guid_required"};
    }

    const auto artifact = std::ranges::find_if(transport_artifacts, [kind](const auto* row) { return row->name == kind; });
    if (artifact == transport_artifacts.end()) return {false, "invalid_transport_kind"};
    const auto transport = static_cast<TransportKind>(artifact - transport_artifacts.begin());
    const bool stack = stackable_transport(transport);
    TransportInventory match;
    if (const auto error = locate_transport(save, transport, guid, match); !error.empty()) return {false, error};
    if (operation == "inspect" && !quantity && payload.empty())
        return {true, match.record ? "present" : "absent", match.quantity,
            stack && stock_stack(match) ? stack_recovery_payload(transport) : std::string_view{}};
    if (operation == "debit" && payload.empty())
    {
        if (!stack && !quantity) return debit_transport_cube(transport, guid, match);
        if (stack && quantity > 0) return debit_transport_stack(transport, guid, match, quantity);
    }
    if (operation == "restore" && stack && quantity > 0 && payload == stack_recovery_payload(transport))
        return restore_transport_stack(transport, guid, match, quantity);
    return {false, "invalid_transport_operation"};
}

bool silverfish::native_transport::enroll_resident_shop(const session_observation::Snapshot& snapshot,
    Unreal::UObject* save, Unreal::UObject* screen, bool ready)
{
    if (!Unreal::IsInGameThreadRaw() || !hooks_ready.load(std::memory_order_acquire) || !screen || !save) return false;
    const auto visit = native_guest_join::ordinary_visit(snapshot);
    if (!visit || visit->save != save || snapshot.pawns.empty()) return false;
    auto* pawn = snapshot.pawns.front().actor;
    if (!enroll_pawn(pawn, false) || scope.world.Get() != snapshot.world ||
        scope.controller.Get() != snapshot.controller || scope.driver.Get() != snapshot.driver ||
        scope.server.Get() != snapshot.server_connection || canonical_host_save() != save ||
        !enroll_stash_screen(reinterpret_cast<std::uintptr_t>(screen), ready, true)) return false;
    stash_screen.resident = true;
    return true;
}

bool silverfish::native_transport::replace_resident_shop_preview(Unreal::UObject* screen,
    const std::array<Unreal::UObject*, 3>& sources, const std::array<Unreal::UObject*, 3>& backups)
{
    return Unreal::IsInGameThreadRaw() && stash_screen.resident && replace_shop_preview(screen, sources, backups);
}

std::optional<silverfish::native_transport::ResidentShopMove> silverfish::native_transport::take_resident_shop_move(
    Unreal::UObject* screen)
{
    if (!Unreal::IsInGameThreadRaw() || !stash_screen.resident || !current_shop_screen(screen) ||
        stash_screen.item == Guid{}) return {};
    const auto guid = format_guid(std::exchange(stash_screen.item, {}));
    const auto quantity = std::exchange(stash_screen.quantity, 0);
    stash_screen.reorder_before.reset();
    stash_screen.split_expected = 0;
    return ResidentShopMove{std::string{guid.data(), guid.size()}, stash_screen.deposit, stash_screen.value, quantity};
}

std::optional<silverfish::native_transport::ResidentShopUnload> silverfish::native_transport::take_resident_shop_unload(
    Unreal::UObject* screen)
{
    if (!Unreal::IsInGameThreadRaw() || !stash_screen.resident || !current_shop_screen(screen) || !stash_screen.unload)
        return {};
    const auto selected = *std::exchange(stash_screen.unload, std::nullopt);
    const auto guid = format_guid(selected.guid);
    return ResidentShopUnload{std::string{guid.data(), guid.size()}, selected.rounds};
}

void silverfish::native_transport::retire_resident_shop(Unreal::UObject* screen)
{
    if (!Unreal::IsInGameThreadRaw() || !stash_screen.resident ||
        (screen && screen != stash_screen.screen.Get())) return;
    clear_stash_screen();
    if (!scope.host && resident_transport.scope.empty()) scope = {};
}

void silverfish::native_transport::install_hooks()
{
    if (!enabled())
    {
        return;
    }
    entries.emplace();
    hooks[0] = Hook::RegisterProcessEventPreCallback(
        [](Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, void* parameters) {
            if (Unreal::IsInGameThreadRaw())
            {
                intercept_resident_nearby(iteration, context, function, parameters);
                capture_sealed_pre(iteration, context, function, StockCall::event);
                intercept(iteration, context, function, parameters);
                resident_drop_guard(iteration, context, function, parameters);
                resident_drop_source_pre(iteration, context, function, parameters);
                resident_use_pre(iteration, context, function, StockCall::event, parameters);
            }
        }, {false, false, mod_name, STR("Guard reflected transport use")});
    const auto before_stock_use = []<StockCall call>(Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*) {
        if (!Unreal::IsInGameThreadRaw()) return;
        auto* function = frame.Node();
        intercept_resident_nearby(iteration, context, function, frame.Locals());
        capture_sealed_pre(iteration, context, function, call, &frame);
        intercept(iteration, context, function, frame.Locals());
        resident_drop_guard(iteration, context, function, frame.Locals());
        resident_drop_source_pre(iteration, context, function, frame.Locals());
        resident_drop_floor_pre(iteration, context, call, frame);
        resident_use_pre(iteration, context, function, call, frame.Locals(), &frame);
    };
    hooks[1] = Hook::RegisterProcessInternalPreCallback(
        [before_stock_use](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void* result) {
            before_stock_use.template operator()<StockCall::internal>(iteration, context, frame, result);
        }, {false, false, mod_name, STR("Guard Blueprint transport dispatch")});
    hooks[2] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
        [before_stock_use](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void* result) {
            before_stock_use.template operator()<StockCall::script>(iteration, context, frame, result);
        }, {false, false, mod_name, STR("Guard Blueprint transport use")});
    resident_use_posts[0] = Hook::RegisterProcessEventPostCallback(
        [](Iteration& iteration, Unreal::UObject* context, Unreal::UFunction* function, void*) {
            if ((!sealed_confirmation && !resident_use.attempt && !resident_use.packet_grant && !resident_use.use_callback && !stash_screen.resident) ||
                !Unreal::IsInGameThreadRaw()) return;
            if (sealed_confirmation) capture_sealed_post(iteration, context, function, StockCall::event);
            if (resident_use.attempt || resident_use.packet_grant || resident_use.use_callback)
                resident_use_post(iteration, context, function, StockCall::event);
            if (stash_screen.resident) show_resident_shop_backpack_action(context, function);
        }, {false, false, mod_name, STR("Observe completed local stock item use")});
    resident_use_posts[1] = Hook::RegisterProcessInternalPostCallback(
        [](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*) {
            if ((!sealed_confirmation && !resident_drop.attempt && !resident_use.attempt && !resident_use.packet_grant && !resident_use.use_callback && !stash_screen.resident) ||
                !Unreal::IsInGameThreadRaw()) return;
            if (sealed_confirmation) capture_sealed_post(iteration, context, frame.Node(), StockCall::internal, &frame);
            if (resident_drop.attempt) resident_drop_floor_post(iteration, context, StockCall::internal, frame);
            if (resident_use.attempt || resident_use.packet_grant || resident_use.use_callback)
                resident_use_post(iteration, context, frame.Node(), StockCall::internal, &frame);
            if (stash_screen.resident) show_resident_shop_backpack_action(context, frame.Node());
        }, {false, false, mod_name, STR("Observe completed Blueprint item use")});
    resident_use_posts[2] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
        [](Iteration& iteration, Unreal::UObject* context, Unreal::FFrame& frame, void*) {
            if ((!sealed_confirmation && !resident_drop.attempt && !resident_use.attempt && !resident_use.packet_grant && !resident_use.use_callback && !stash_screen.resident) ||
                !Unreal::IsInGameThreadRaw()) return;
            if (sealed_confirmation) capture_sealed_post(iteration, context, frame.Node(), StockCall::script, &frame);
            if (resident_drop.attempt) resident_drop_floor_post(iteration, context, StockCall::script, frame);
            if (resident_use.attempt || resident_use.packet_grant || resident_use.use_callback)
                resident_use_post(iteration, context, frame.Node(), StockCall::script, &frame);
            if (stash_screen.resident) show_resident_shop_backpack_action(context, frame.Node());
        }, {false, false, mod_name, STR("Observe completed scripted item use")});
    resident_use_hooks_ready = std::ranges::all_of(hooks, [](auto id) { return id != Hook::ERROR_ID; }) &&
        std::ranges::all_of(resident_use_posts, [](auto id) { return id != Hook::ERROR_ID; });
    const bool ready = hooks[0] != Hook::ERROR_ID && hooks[2] != Hook::ERROR_ID;
    hooks_ready.store(ready, std::memory_order_release);
    if (!ready)
    {
        RC::Output::send<RC::LogLevel::Warning>(STR("[SilverfishCoopNative] Transport item guard is missing a required entry point.\n"));
    }
}

void silverfish::native_transport::clear_scope()
{
    generation.fetch_add(1, std::memory_order_release);
    if (Unreal::IsInGameThreadRaw())
    {
        scope = {};
        resident_loose_cursor = {};
        retire_resident_inventory_drops();
        retire_resident_transport();
        transport_request.reset();
        matrix_inputs = {};
        clear_host_drop();
        clear_stash_screen();
    }
}

void silverfish::native_transport::uninstall_hooks()
{
    hooks_ready.store(false, std::memory_order_release);
    resident_use_hooks_ready = false;
    retire_resident_personal_use();
    clear_scope();
    for (const auto id : resident_use_posts)
        if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
    resident_use_posts.fill(Hook::ERROR_ID);
    for (auto& hook : resident_delay_hooks)
    {
        auto* function = static_cast<Unreal::UFunction*>(hook.function.Get());
        if (function && hook.id != Unreal::InvalidCallbackId) function->UnregisterHook(hook.id);
        hook = {};
    }
    for (const auto id : hooks)
    {
        if (id != Hook::ERROR_ID)
        {
            Hook::UnregisterCallback(id);
        }
    }
}

void silverfish::native_transport::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    if (enabled())
    {
        lua.register_function("SilverfishSetNativeTransportScope", lua_enroll);
        lua.register_function("SilverfishClearNativeTransportScope", lua_clear);
        lua.register_function("SilverfishSetNativeStashScreen", lua_set_stash_screen<false>);
        lua.register_function("SilverfishSetNativeShopScreen", lua_set_stash_screen<true>);
        lua.register_function("SilverfishTakeNativeStashMove", lua_take_stash_move);
        lua.register_function("SilverfishTakeNativeShopUnload", lua_take_shop_unload);
        lua.register_function("SilverfishReplaceNativeStashPreview", lua_replace_stash_preview);
        lua.register_function("SilverfishReplaceNativeShopPreview", lua_replace_shop_preview);
        lua.register_function("SilverfishClearNativeStashScreen", lua_clear_stash);
        lua.register_function("SilverfishReadNativeTransportStatus", lua_status);
        lua.register_function("SilverfishSetNativeHostDropScope", lua_set_drop<true>);
        lua.register_function("SilverfishSetNativeGuestDropScope", lua_set_drop<false>);
        lua.register_function("SilverfishClearNativeHostDropScope", lua_clear_host_drop);
        lua.register_function("SilverfishTakeNativeHostDropRequest", lua_take_drop<true>);
        lua.register_function("SilverfishFinishNativeHostDropRequest", lua_finish_drop<true>);
        lua.register_function("SilverfishTakeNativeGuestDropRequest", lua_take_drop<false>);
        lua.register_function("SilverfishReleaseNativeGuestLayoutRequest", lua_release_guest_layout);
        lua.register_function("SilverfishPreviewNativeGuestPersonalConsumable", lua_preview_personal_consumable);
        lua.register_function("SilverfishFinishNativeGuestDropRequest", lua_finish_drop<false>);
        lua.register_function("SilverfishProbeNativeTransportHeldItem", lua_probe_held_item);
        lua.register_function("SilverfishTakeNativeGoldTransportRequest", lua_take_transport_request<TransportKind::Gold>);
        lua.register_function("SilverfishInspectNativeGoldTransport", lua_inspect_cube<TransportKind::Gold>);
        lua.register_function("SilverfishCommitNativeGoldTransport", lua_commit_cube<TransportKind::Gold>);
        lua.register_function("SilverfishTakeNativeBlueTransportRequest", lua_take_transport_request<TransportKind::Blue>);
        lua.register_function("SilverfishInspectNativeBlueTransport", lua_inspect_cube<TransportKind::Blue>);
        lua.register_function("SilverfishCommitNativeBlueTransport", lua_commit_cube<TransportKind::Blue>);
        lua.register_function("SilverfishTakeNativeStardustTransportRequest", lua_take_transport_request<TransportKind::Stardust>);
        lua.register_function("SilverfishInspectNativeStardustTransport", lua_inspect_stack<TransportKind::Stardust>);
        lua.register_function("SilverfishCommitNativeStardustTransport", lua_commit_stack<TransportKind::Stardust>);
        lua.register_function("SilverfishRestoreNativeStardustTransport", lua_restore_stack<TransportKind::Stardust>);
        lua.register_function("SilverfishTakeNativeFruitingStardustTransportRequest", lua_take_transport_request<TransportKind::FruitingStardust>);
        lua.register_function("SilverfishInspectNativeFruitingStardustTransport", lua_inspect_stack<TransportKind::FruitingStardust>);
        lua.register_function("SilverfishCommitNativeFruitingStardustTransport", lua_commit_stack<TransportKind::FruitingStardust>);
        lua.register_function("SilverfishRestoreNativeFruitingStardustTransport", lua_restore_stack<TransportKind::FruitingStardust>);
        lua.register_function("SilverfishTakeNativeRedTransportRequest", lua_take_transport_request<TransportKind::Red>);
        lua.register_function("SilverfishInspectNativeRedTransport", lua_inspect_cube<TransportKind::Red>);
        lua.register_function("SilverfishCommitNativeRedTransport", lua_commit_cube<TransportKind::Red>);
        lua.register_function("SilverfishTakeNativeGreenTransportRequest", lua_take_transport_request<TransportKind::Green>);
        lua.register_function("SilverfishInspectNativeGreenTransport", lua_inspect_cube<TransportKind::Green>);
        lua.register_function("SilverfishCommitNativeGreenTransport", lua_commit_cube<TransportKind::Green>);
        lua.register_function("SilverfishTakeNativePurpleTransportRequest", lua_take_transport_request<TransportKind::Purple>);
        lua.register_function("SilverfishInspectNativePurpleTransport", lua_inspect_cube<TransportKind::Purple>);
        lua.register_function("SilverfishCommitNativePurpleTransport", lua_commit_cube<TransportKind::Purple>);
        lua.register_function("SilverfishTakeNativeMatrixTransportRequest", lua_take_matrix_request);
        lua.register_function("SilverfishInspectNativeMatrixTransport", lua_inspect_matrix);
        if (fixtures_enabled())
        {
            lua.register_function("SilverfishSeedNativeGoldTransport", lua_seed_cube<TransportKind::Gold>);
            lua.register_function("SilverfishProbeNativeGoldTransport", lua_probe_transport<TransportKind::Gold>);
            lua.register_function("SilverfishProbeNativeGoldActionUse", lua_probe_gold_action);
            lua.register_function("SilverfishSeedNativeBlueTransport", lua_seed_cube<TransportKind::Blue>);
            lua.register_function("SilverfishProbeNativeBlueTransport", lua_probe_transport<TransportKind::Blue>);
            lua.register_function("SilverfishSeedNativeStardustTransport", lua_seed_stack<TransportKind::Stardust>);
            lua.register_function("SilverfishProbeNativeStardustTransport", lua_probe_transport<TransportKind::Stardust>);
            lua.register_function("SilverfishSeedNativeFruitingStardustTransport", lua_seed_stack<TransportKind::FruitingStardust>);
            lua.register_function("SilverfishProbeNativeFruitingStardustTransport", lua_probe_transport<TransportKind::FruitingStardust>);
            lua.register_function("SilverfishSeedNativeRedTransport", lua_seed_cube<TransportKind::Red>);
            lua.register_function("SilverfishProbeNativeRedTransport", lua_probe_transport<TransportKind::Red>);
            lua.register_function("SilverfishSeedNativeGreenTransport", lua_seed_cube<TransportKind::Green>);
            lua.register_function("SilverfishProbeNativeGreenTransport", lua_probe_transport<TransportKind::Green>);
            lua.register_function("SilverfishSeedNativePurpleTransport", lua_seed_cube<TransportKind::Purple>);
            lua.register_function("SilverfishProbeNativePurpleTransport", lua_probe_transport<TransportKind::Purple>);
            lua.register_function("SilverfishSeedNativeMatrixTransport", lua_seed_matrix);
            lua.register_function("SilverfishEquipNativeMatrixTransport", lua_equip_matrix);
            lua.register_function("SilverfishProbeNativeMatrixTransport", lua_probe_matrix);
        }
    }
}
