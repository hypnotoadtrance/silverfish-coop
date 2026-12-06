#include "shop_view.hpp"
#include "interaction_input.hpp"
#include "finite_shop.hpp"
#include "content_paths.hpp"
#include "guest_join.hpp"
#include "session_observation.hpp"
#include "stock_alert.hpp"
#include "stock_trade_menu.hpp"
#include "transport_items.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <optional>
#include <utility>
#include <vector>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FText.hpp>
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
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;

    constexpr auto owner = STR("SilverfishCoopNative");
    struct Merchant
    {
        const Unreal::TCHAR* world;
        const Unreal::TCHAR* actor;
        const Unreal::TCHAR* data;
        const Unreal::TCHAR* barter_replacement{};
        bool smuggler{};
    };

    constexpr std::array merchants{
        Merchant{
            STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.Shop_BP_C_2"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/Observitory_ShopData.Observitory_ShopData"),
        },
        Merchant{
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P:PersistentLevel.Shop_BP_C_2"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/ScavBar_ShopData.ScavBar_ShopData"),
        },
        Merchant{
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_BlackMarket_01.Shop_BlackMarket_01:PersistentLevel.Shop_BP_C_1"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/BlacMarket_ShopData.BlacMarket_ShopData"),
        },
        Merchant{
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.Shop_BP_C_2"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/Science_ShopData.Science_ShopData"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.Barter_BP_C_107"),
        },
        Merchant{
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P.Shop_Gunsmith_P"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P.Shop_Gunsmith_P:PersistentLevel.Shop_BP_C_1"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/AmmoShopData.AmmoShopData"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Gunsmith_P.Shop_Gunsmith_P:PersistentLevel.Barter_BP_C_1"),
        },
        Merchant{
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P.Shop_Smuggler_P"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P.Shop_Smuggler_P:PersistentLevel.Shop_BP_C_1"),
            STR("/Game/Classes/Libraries/DataAssets/Merchants/SmugglerShopData.SmugglerShopData"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P.Shop_Smuggler_P:PersistentLevel.Barter_BP_C_2"),
            true,
        },
    };
    constexpr auto shop_class = STR("/Game/Classes/Actors/Shop_BP.Shop_BP_C");
    constexpr auto action_path = STR("/Game/Classes/Actors/Shop_BP.Shop_BP_C:SendInteractionToActor");
    constexpr auto pawn_class = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_class = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto lease = std::chrono::milliseconds(1500);
    constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;

    struct Scope
    {
        std::uint64_t generation{};
        bool host{};
        bool accepting{};
        bool requires_cash_mode{};
        bool smuggler{};
        Unreal::FWeakObjectPtr pawn, controller, player, instance, world, driver, connection, shop, box, data;
        Unreal::FWeakObjectPtr barter_replacement;
        Unreal::UClass* pawn_type{};
        Unreal::UClass* controller_type{};
        Unreal::UClass* connection_type{};
        Unreal::UFunction* action{};
        Unreal::FObjectProperty* player_arg{};
        Unreal::FObjectProperty* component_arg{};
        Clock::time_point expires{};
        Clock::time_point request_expires{};
        std::uint64_t pending{};
    };

    std::atomic<bool> installed{};
    std::atomic<std::uint64_t> generation{1};
    std::array<Hook::GlobalCallbackId, 2> callbacks{Hook::ERROR_ID, Hook::ERROR_ID};
    thread_local Scope scope;
    thread_local std::uint64_t sequence{};

    bool flag(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 &&
            size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return flag("SILVERFISH_COOP_NATIVE_ZONE") && flag("SILVERFISH_COOP_NATIVE_SHOP_VIEW");
    }

    template<typename T>
    T* find(const Unreal::TCHAR* path)
    {
        return Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template<typename T>
    T* field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = object ? Unreal::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    Unreal::UObject* read(Unreal::FObjectProperty* property, const void* data)
    {
        return property && data ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(data)) : nullptr;
    }

    Unreal::UObject* object_field(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        return read(field<Unreal::FObjectProperty>(object, name), object);
    }

    bool is_false(Unreal::UObject* object, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FBoolProperty>(object, name);
        return property && !property->GetPropertyValueInContainer(object);
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(Unreal::UObject* object, Unreal::UClass* type)
    {
        return type && live(object) && object->GetClassPrivate() == type;
    }

    bool actor_in_world(Unreal::UObject* object, Unreal::UObject* world)
    {
        return live(object) && is_false(object, STR("bActorIsBeingDestroyed")) &&
            static_cast<Unreal::AActor*>(object)->GetWorld() == world;
    }

    bool role(Unreal::UObject* object, std::uint8_t expected)
    {
        auto* value = field<Unreal::FByteProperty>(object, STR("Role"));
        return value && value->GetPropertyValueInContainer(object) == expected;
    }

    Address address(Unreal::UObject* object) { return reinterpret_cast<Address>(object); }

    bool live_scope(const Scope& binding)
    {
        auto* pawn = binding.pawn.Get();
        auto* controller = binding.controller.Get();
        auto* player = binding.player.Get();
        auto* instance = binding.instance.Get();
        auto* world = binding.world.Get();
        auto* driver = binding.driver.Get();
        auto* shop = binding.shop.Get();
        auto* box = binding.box.Get();
        auto* data = binding.data.Get();
        const auto expected_role = binding.host ? 3 : 2;
        if (!live(world) || !live(instance) || !live(player) || !live(driver) || !live(box) || !live(data) ||
            !actor_in_world(pawn, world) || !actor_in_world(controller, world) || !actor_in_world(shop, world) ||
            !role(pawn, expected_role) || !role(controller, expected_role) ||
            static_cast<Unreal::AActor*>(shop)->GetLevel() != object_field(world, STR("PersistentLevel")) ||
            box->GetOuterPrivate() != shop || object_field(shop, STR("Box")) != box ||
            object_field(shop, STR("MerchantData")) != data || !is_false(shop, STR("IsCheatShop")) ||
            object_field(world, STR("OwningGameInstance")) != instance ||
            object_field(world, STR("NetDriver")) != driver || object_field(driver, STR("World")) != world ||
            object_field(controller, STR("Player")) != player || object_field(player, STR("PlayerController")) != controller ||
            object_field(controller, STR("Pawn")) != pawn || object_field(pawn, STR("Controller")) != controller ||
            !field<Unreal::FObjectProperty>(driver, STR("ServerConnection"))) return false;
        if (binding.requires_cash_mode)
        {
            auto* replacement = binding.barter_replacement.Get();
            auto* save = object_field(instance, STR("SaveSlot_Ref"));
            if (!actor_in_world(replacement, world) || object_field(shop, STR("BarterReplacement")) != replacement ||
                object_field(replacement, STR("MerchantData")) != data ||
                ((save || binding.host) && !is_false(save, STR("BarterOnly")))) return false;
            if (binding.smuggler)
            {
                auto* finite = field<Unreal::FBoolProperty>(shop, STR("NoInfiniteStock"));
                auto* accepts_cash = field<Unreal::FBoolProperty>(replacement, STR("AcceptCash"));
                auto* faction = field<Unreal::FByteProperty>(shop, STR("Rep Faction"));
                if (!finite || !accepts_cash || !accepts_cash->GetPropertyValueInContainer(replacement) ||
                    !faction || faction->GetPropertyValueInContainer(shop) != 0) return false;
            }
        }
        auto* local = field<Unreal::FArrayProperty>(instance, STR("LocalPlayers"));
        auto* entry = local ? Unreal::CastField<Unreal::FObjectProperty>(local->GetInner()) : nullptr;
        if (!entry) return false;
        Unreal::FScriptArrayHelper local_players(local, local->ContainerPtrToValuePtr<void>(instance));
        if (local_players.Num() != 1 || read(entry, local_players.GetRawPtr()) != player) return false;
        auto* server = object_field(driver, STR("ServerConnection"));
        if (binding.host) return !server;
        return live(server) && server == binding.connection.Get() && server->IsA(binding.connection_type) &&
            object_field(server, STR("Driver")) == driver;
    }

    bool current()
    {
        return installed.load(std::memory_order_acquire) && Unreal::IsInGameThreadRaw() &&
            scope.generation == generation.load(std::memory_order_acquire) && scope.action && live_scope(scope);
    }

    bool configure(Address pawn_address, bool host, bool accepting)
    {
        const auto epoch = generation.load(std::memory_order_acquire);
        if (scope.generation == epoch && scope.host == host && address(scope.pawn.Get()) == pawn_address && live_scope(scope))
        {
            scope.accepting = accepting;
            if (!accepting) scope.pending = 0;
            scope.expires = Clock::now() + lease;
            return true;
        }
        Scope next;
        next.host = host;
        next.pawn_type = find<Unreal::UClass>(pawn_class);
        next.controller_type = find<Unreal::UClass>(controller_class);
        next.connection_type = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        auto* local_player_type = find<Unreal::UClass>(STR("/Script/Engine.LocalPlayer"));
        auto* scene_type = find<Unreal::UClass>(STR("/Script/Engine.SceneComponent"));
        auto* shop_type = find<Unreal::UClass>(shop_class);
        if (!next.pawn_type || !next.controller_type || !next.connection_type || !local_player_type ||
            !scene_type || !shop_type) return false;
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* object, int, int) {
            if (address(object) != pawn_address) return RC::LoopAction::Continue;
            if (exact(object, next.pawn_type)) next.pawn = object;
            return RC::LoopAction::Break;
        });
        auto* pawn = next.pawn.Get();
        if (!live(pawn)) return false;
        auto* world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        if (!live(world)) return false;

        const Merchant* profile = nullptr;
        const auto world_name = world->GetPathName();
        for (const auto& merchant : merchants)
        {
            if (world_name == merchant.world)
            {
                profile = &merchant;
                break;
            }
        }
        if (!profile || find<Unreal::UWorld>(profile->world) != world) return false;
        auto* shop = find<Unreal::UObject>(profile->actor);
        auto* data = find<Unreal::UObject>(profile->data);
        auto* box = object_field(shop, STR("Box"));
        if (!exact(shop, shop_type) || !live(data) ||
            !exact(box, find<Unreal::UClass>(STR("/Script/Engine.BoxComponent")))) return false;
        if (profile->barter_replacement)
        {
            auto* replacement = find<Unreal::UObject>(profile->barter_replacement);
            if (!exact(replacement, find<Unreal::UClass>(STR("/Game/Classes/Actors/Barter_BP.Barter_BP_C")))) return false;
            next.requires_cash_mode = true;
            next.barter_replacement = replacement;
            next.smuggler = profile->smuggler;
        }
        auto* controller = object_field(pawn, STR("Controller"));
        auto* player = object_field(controller, STR("Player"));
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* driver = object_field(world, STR("NetDriver"));
        if (!exact(controller, next.controller_type) || !live(player) || !player->IsA(local_player_type) ||
            !exact(instance, find<Unreal::UClass>(instance_class)) || !live(driver)) return false;

        next.world = world;
        next.shop = shop;
        next.box = box;
        next.data = data;
        next.controller = controller;
        next.player = player;
        next.instance = instance;
        next.driver = driver;
        next.connection = object_field(driver, STR("ServerConnection"));
        next.action = find<Unreal::UFunction>(action_path);
        next.player_arg = field<Unreal::FObjectProperty>(next.action, STR("Player"));
        next.component_arg = field<Unreal::FObjectProperty>(next.action, STR("HitComponent"));
        const auto input = [](Unreal::FObjectProperty* property, Unreal::UClass* type, int offset) {
            return property && property->GetPropertyClass().Get() == type && property->GetOffset_Internal() == offset &&
                property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                !property->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm);
        };
        if (!next.action || next.action->GetOuterPrivate() != shop_type || next.action->GetNumParms() != 2 ||
            next.action->GetParmsSize() != 2 * sizeof(void*) || next.action->GetReturnProperty() ||
            !input(next.player_arg, next.pawn_type, 0) || !input(next.component_arg, scene_type, sizeof(void*)) ||
            !live_scope(next)) return false;

        next.generation = epoch;
        next.accepting = accepting;
        next.expires = Clock::now() + lease;
        scope = next;
        return true;
    }

    bool remote_guest(Unreal::UObject* pawn)
    {
        auto* world = scope.world.Get();
        if (!exact(pawn, scope.pawn_type) || pawn == scope.pawn.Get() || !actor_in_world(pawn, world) || !role(pawn, 3))
            return false;
        auto* controller = object_field(pawn, STR("Controller"));
        auto* connection = object_field(controller, STR("Player"));
        auto* driver = scope.driver.Get();
        if (!exact(controller, scope.controller_type) || !actor_in_world(controller, world) || !role(controller, 3) ||
            object_field(controller, STR("Pawn")) != pawn || !live(connection) || !connection->IsA(scope.connection_type) ||
            object_field(connection, STR("Driver")) != driver || object_field(connection, STR("PlayerController")) != controller ||
            object_field(connection, STR("OwningActor")) != controller) return false;
        auto* array = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        auto* entry = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        if (!entry) return false;
        Unreal::FScriptArrayHelper clients(array, array->ContainerPtrToValuePtr<void>(driver));
        if (clients.Num() < 1 || clients.Num() > 4) return false;
        int matches = 0;
        for (int i = 0; i < clients.Num(); ++i)
            if (read(entry, clients.GetRawPtr(i)) == connection) ++matches;
        return matches == 1;
    }

    void intercept(Iteration& iteration, Unreal::UObject* actor, Unreal::UFunction* action, const void* parameters)
    {
        if (!Unreal::IsInGameThreadRaw() || !actor || !action || iteration.OriginalFunctionCallPrevented()) return;
        namespace access = silverfish::stock_trade_menu;
        if (actor == access::listening.controller.Get() && parameters &&
            action->GetFName() == Unreal::FName{STR("AddMenu"), Unreal::FNAME_Find} &&
            action == find<Unreal::UFunction>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:AddMenu")) &&
            action->GetNumParms() == 1 && action->GetParmsSize() == sizeof(void*) && !action->GetReturnProperty())
        {
            auto* argument = field<Unreal::FObjectProperty>(action, STR("Menu"));
            auto* pawn = argument && argument->GetOffset_Internal() == 0 && argument->HasAnyPropertyFlags(Unreal::CPF_Parm)
                ? access::blocked_host_pawn(actor, read(argument, parameters)) : nullptr;
            if (pawn)
            {
                iteration.PreventOriginalFunctionCall();
                if (iteration.OriginalFunctionCallPrevented())
                    silverfish::stock_alert::show(pawn, access::busy_message);
                return;
            }
        }
        silverfish::finite_shop::observe_stock_save(actor, action);
        if (actor != scope.shop.Get() || action != scope.action || !parameters || !current()) return;
        auto* pawn = read(scope.player_arg, parameters);
        if (!pawn || (scope.host ? !remote_guest(pawn) : pawn != scope.pawn.Get())) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented() || scope.host) return;

        // A handled shop press must never become a second sidecar interact.
        const bool from_input = silverfish::native_interaction_input::consume_current_press(pawn);
        const auto now = Clock::now();
        auto* box = scope.box.Get();
        if (!from_input || !scope.accepting || now >= scope.expires || sequence == max_sequence ||
            read(scope.component_arg, parameters) != box || object_field(pawn, STR("InteractionTarget_Component")) != box)
            return;
        scope.pending = ++sequence;
        scope.request_expires = now + lease;
    }

    void event_pre(Iteration& iteration, Unreal::UObject* actor, Unreal::UFunction* action, void* parameters)
    {
        intercept(iteration, actor, action, parameters);
    }

    void script_pre(Iteration& iteration, Unreal::UObject* actor, Unreal::FFrame& frame, void*)
    {
        intercept(iteration, actor, frame.Node(), frame.Locals());
    }

    int set_scope(const Lua& lua)
    {
        bool accepted = false;
        if (Unreal::IsInGameThreadRaw() && installed.load(std::memory_order_acquire) &&
            lua.get_stack_size() == 3 && lua.is_integer(1) && lua.is_bool(2) && lua.is_bool(3))
        {
            const auto pawn = lua.get_integer();
            const bool host = lua.get_bool(), accepting = lua.get_bool();
            accepted = pawn > 0 && configure(static_cast<Address>(pawn), host, !host && accepting);
        }
        lua.set_bool(accepted);
        return 1;
    }

    int take(const Lua& lua)
    {
        if (lua.get_stack_size() != 1 || !lua.is_integer(1) || !current() || scope.host ||
            static_cast<Address>(lua.get_integer()) != address(scope.pawn.Get())) return 0;
        const auto now = Clock::now();
        if (!scope.accepting || !scope.pending || now >= scope.request_expires || now >= scope.expires) return 0;
        lua.set_integer(static_cast<std::int64_t>(scope.pending));
        scope.pending = 0;
        return 1;
    }

    int clear(const Lua&)
    {
        silverfish::native_shop_view::clear_scope();
        return 0;
    }
}

namespace silverfish::native_shop_view
{
    void install_hooks()
    {
        const bool resident = flag("SILVERFISH_COOP_NATIVE_ZONE") &&
            (flag("SILVERFISH_COOP_EMBEDDED_ENGINE") || flag("SILVERFISH_COOP_INSTALLED_TITLE"));
        if ((!enabled() && !resident) || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            event_pre, {false, false, owner, STR("Guard exact stock guest merchant")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            script_pre, {false, false, owner, STR("Capture exact stock guest merchant interaction")});
        if (callbacks[0] == Hook::ERROR_ID || callbacks[1] == Hook::ERROR_ID)
        {
            uninstall_hooks();
            return;
        }
        installed.store(true, std::memory_order_release);
    }

    bool observes_stock_saves()
    {
        return installed.load(std::memory_order_acquire);
    }

    void uninstall_hooks()
    {
        installed.store(false, std::memory_order_release);
        clear_ordinary();
        clear_scope();
        for (auto& callback : callbacks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        if (!enabled()) return;
        clear_scope();
        lua.register_function("SilverfishSetNativeShopViewScope", set_scope);
        lua.register_function("SilverfishTakeNativeShopViewPress", take);
        lua.register_function("SilverfishClearNativeShopViewScope", clear);
    }

    void clear_scope()
    {
        generation.fetch_add(1, std::memory_order_acq_rel);
        if (Unreal::IsInGameThreadRaw()) scope = {};
    }
}

namespace
{
    namespace engine = silverfish::weather_reflection;
    namespace guest = silverfish::native_guest_join;
    namespace transport = silverfish::native_transport;
    namespace observation = silverfish::session_observation;
    using UO = Unreal::UObject;
    using World = Unreal::UWorld;
    using Guid = std::array<std::uint32_t, 4>;

    constexpr auto stock_screen = STR("/Game/Classes/GUI/New/ShopScreen.ShopScreen_C");
    constexpr auto shop_panel = STR("/Game/Classes/GUI/New/Components/ShopPanel.ShopPanel_C");
    constexpr auto backpack_panel = STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C");
    constexpr auto item_manager = STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C");
    constexpr auto item_card = STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_schema = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto item_base = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto object_class = STR("/Script/CoreUObject.Object");
    constexpr auto user_widget = STR("/Script/UMG.UserWidget");
    constexpr std::array card_groups{STR("Cards_Infinite"), STR("Cards_Limited"), STR("Cards_BuyBack")};
    constexpr std::array stock_sources{"shelf", "limited", "buyback"};
    constexpr std::string_view render_command = "native-shop-view-render-stock";
    constexpr std::string_view refresh_command = "native-shop-view-refresh-stock";
    constexpr std::string_view unavailable_command = "native-shop-view-unavailable";
    constexpr std::string_view unload_command = "native-shop-view-finish-unload";
    constexpr auto request_timeout = std::chrono::seconds{12};
    constexpr auto max_catalog = 90000;
    constexpr auto max_cards = 128;

    struct Offer
    {
        Guid guid{};
        std::string path;
        int price{}, value{}, ammo{};
        double weight{};
        bool protected_item{};
        std::optional<double> markup;
    };
    using Catalog = std::array<std::vector<Offer>, card_groups.size()>;

    struct Transaction
    {
        std::string guid;
        int amount{};
    };

    struct ShopSession
    {
        Unreal::FWeakObjectPtr world, pawn, controller, driver, connection, merchant, save, screen;
        std::string map, visit, pawn_name, shop_name;
        std::uint64_t opened{}, pending{}, painted{};
        std::string_view state{"pending"};
        std::optional<Transaction> selected;
        Clock::time_point expires, next_renew;
        Catalog offers;
        int wallet{}, count{};
        bool enrolled{}, hidden{}, previous_enabled{};
        float previous_opacity{};
    };

    thread_local std::optional<ShopSession> shop;
    thread_local Unreal::FWeakObjectPtr retired_screen;
    thread_local std::string shop_event;
    thread_local std::uint64_t shop_sequence{}, event_sequence{};

    bool text_field(std::string_view value, std::size_t limit = 512)
    {
        return !value.empty() && value.size() <= limit && std::ranges::all_of(value,
            [](unsigned char ch) { return ch >= 32 && ch != 127; });
    }

    bool exact_path(UO* value, const Unreal::TCHAR* path)
    {
        return exact(value, find<Unreal::UClass>(path));
    }

    template <typename T>
    std::optional<T> parse_number(std::string_view text, T low, T high)
    {
        T value{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(static_cast<double>(value)) ||
            value < low || value > high) return {};
        return value;
    }

    std::optional<Guid> parse_guid(std::string_view value)
    {
        if (value.size() != 32 || !std::ranges::all_of(value, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F');
        })) return {};
        Guid words{};
        for (std::size_t index = 0; index < words.size(); ++index)
        {
            const auto begin = value.data() + index * 8;
            const auto parsed = std::from_chars(begin, begin + 8, words[index], 16);
            if (parsed.ec != std::errc{} || parsed.ptr != begin + 8) return {};
        }
        return words == Guid{} ? std::nullopt : std::optional{words};
    }

    std::optional<Catalog> parse_catalog(std::string_view body, int expected)
    {
        if (body.size() > max_catalog || (!body.empty() && !body.ends_with('\n'))) return {};
        Catalog groups;
        std::vector<Guid> seen;
        while (!body.empty())
        {
            const auto end = body.find('\n');
            auto line = body.substr(0, end);
            body.remove_prefix(end + 1);
            std::array<std::string_view, 9> columns;
            std::size_t count = 0;
            while (count < columns.size())
            {
                const auto tab = line.find('\t');
                columns[count++] = line.substr(0, tab);
                if (tab == line.npos) break;
                if (count == columns.size()) return {};
                line.remove_prefix(tab + 1);
            }
            if (count < 8 || seen.size() >= static_cast<std::size_t>(expected)) return {};
            const auto guid = parse_guid(columns[0]);
            const auto source = std::ranges::find(stock_sources, columns[2]);
            const auto price = parse_number(columns[3], 0, INT32_MAX), value = parse_number(columns[4], 0, INT32_MAX);
            const auto ammo = parse_number(columns[5], INT32_MIN, INT32_MAX);
            const auto weight = parse_number(columns[6], 0.0, 100000.0);
            if (!guid || std::ranges::find(seen, *guid) != seen.end() || source == stock_sources.end() ||
                !silverfish::content_paths::item_class(columns[1], 512) || !price || !value || !ammo || !weight ||
                (columns[7] != "0" && columns[7] != "1")) return {};
            Offer offer{*guid, std::string(columns[1]), *price, *value, *ammo, *weight, columns[7] == "1"};
            if (count == 9)
            {
                offer.markup = parse_number(columns[8], 0.0, 1e8);
                if (!offer.markup || *offer.markup >= 1e8 || std::ceil(*offer.markup * offer.value) != offer.price) return {};
            }
            seen.push_back(*guid);
            groups[static_cast<std::size_t>(source - stock_sources.begin())].push_back(std::move(offer));
        }
        return seen.size() == static_cast<std::size_t>(expected) ? std::optional{std::move(groups)} : std::nullopt;
    }

    Unreal::UFunction* blueprint(UO* value, const Unreal::TCHAR* path, int count, std::size_t bytes)
    {
        if (!live(value)) return nullptr;
        auto* fn = find<Unreal::UFunction>(path);
        auto* type = fn ? Unreal::Cast<Unreal::UClass>(fn->GetOuterPrivate()) : nullptr;
        if (!type || !value->IsA(type) || value->GetClassPrivate()->GetFunctionByNameInChain(fn->GetFName()) != fn ||
            fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net | Unreal::FUNC_Static) ||
            fn->GetNumParms() != count || fn->GetParmsSize() != bytes) return nullptr;
        return fn;
    }

    bool invoke_empty(UO* value, const Unreal::TCHAR* path)
    {
        auto* fn = blueprint(value, path, 0, 0);
        if (!fn || fn->GetReturnProperty()) return false;
        value->ProcessEvent(fn, nullptr);
        return true;
    }

    UO* make_frame()
    {
        auto* game_api = find<UO>(STR("/Script/Engine.Default__GameplayStatics"));
        auto* type = find<Unreal::UClass>(save_class);
        engine::Call call{game_api, STR("/Script/Engine.GameplayStatics:CreateSaveGameObject"), 2, 16, true};
        auto* argument = call.param<Unreal::FClassProperty>(STR("SaveGameClass"), 0, 8);
        if (!type || !argument || argument->GetMetaClass().Get() != find<Unreal::UClass>(STR("/Script/Engine.SaveGame")) ||
            !call.object(STR("ReturnValue"), 8, STR("/Script/Engine.SaveGame"), true)) return nullptr;
        call.copy_at(0, type);
        call.invoke(game_api);
        auto* frame = call.output(8);
        auto* outer = frame ? frame->GetOuterPrivate() : nullptr;
        return exact(frame, type) && outer && outer->GetPathName() == STR("/Engine/Transient") && !frame->IsRootSet()
            ? frame : nullptr;
    }

    Unreal::UClass* item_type(std::string_view name)
    {
        const auto path = RC::to_wstring(name);
        auto* type = find<Unreal::UClass>(path.c_str());
        if (!type)
        {
            auto* registry = Unreal::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            if (!registry || registry->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl")))
                return nullptr;
            const auto object_path = path.substr(0, path.size() - 2);
            auto data = static_cast<Unreal::UAssetRegistry*>(registry)->GetAssetByObjectPath(Unreal::FName{object_path.c_str(), Unreal::FNAME_Add});
            if (data.PackageName().IsNone()) return nullptr;
            Unreal::UAssetRegistryHelpers::GetAsset(data);
            type = find<Unreal::UClass>(path.c_str());
        }
        auto* base = find<Unreal::UClass>(item_base);
        return live(type) && base && type != base && type->IsChildOf(base) && type->GetPathName() == path ? type : nullptr;
    }

    struct InventoryFields
    {
        Unreal::UScriptStruct* schema = find<Unreal::UScriptStruct>(item_schema);
        Unreal::FStructProperty* guid{};
        Unreal::FClassProperty* klass{};
        Unreal::FIntProperty *ammo{}, *value{};
        Unreal::FDoubleProperty* weight{};
        Unreal::FBoolProperty* protected_item{};
        std::array<Unreal::FIntProperty*, 4> words{};

        bool bind()
        {
            auto* uuid = find<Unreal::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            if (!schema || !uuid) return false;
            guid = field<Unreal::FStructProperty>(schema, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
            klass = field<Unreal::FClassProperty>(schema, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
            ammo = field<Unreal::FIntProperty>(schema, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
            value = field<Unreal::FIntProperty>(schema, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
            weight = field<Unreal::FDoubleProperty>(schema, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
            protected_item = field<Unreal::FBoolProperty>(schema, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
            if (!guid || guid->GetStruct().Get() != uuid || !klass || klass->GetMetaClass().Get() != find<Unreal::UClass>(item_base) ||
                !ammo || !value || !weight || !protected_item) return false;
            constexpr std::array names{STR("A"), STR("B"), STR("C"), STR("D")};
            for (std::size_t index = 0; index < names.size(); ++index)
            {
                words[index] = field<Unreal::FIntProperty>(uuid, names[index]);
                if (!words[index] || words[index]->GetSize() != 4 ||
                    words[index]->GetOffset_Internal() != static_cast<int>(4 * index)) return false;
            }
            return true;
        }

        Unreal::FArrayProperty* backpack(UO* save) const
        {
            auto* array = field<Unreal::FArrayProperty>(save, STR("PlayerBackpack"));
            auto* row = array ? Unreal::CastField<Unreal::FStructProperty>(array->GetInner()) : nullptr;
            return row && row->GetStruct().Get() == schema ? array : nullptr;
        }

        bool write(UO* frame, const std::vector<Offer>& items) const
        {
            auto* property = backpack(frame);
            if (!property) return false;
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(frame));
            rows.EmptyValues();
            for (const auto& item : items)
            {
                auto* type = item_type(item.path);
                if (!type) return false;
                auto* row = rows.GetRawPtr(rows.AddValues(1));
                auto* identity = guid->ContainerPtrToValuePtr<void>(row);
                for (std::size_t index = 0; index < words.size(); ++index)
                    words[index]->SetPropertyValueInContainer(identity, static_cast<std::int32_t>(item.guid[index]));
                klass->SetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(row), type);
                ammo->SetPropertyValueInContainer(row, item.ammo);
                value->SetPropertyValueInContainer(row, item.value);
                weight->SetPropertyValueInContainer(row, item.weight);
                protected_item->SetPropertyValueInContainer(row, item.protected_item);
            }
            return rows.Num() == static_cast<int>(items.size());
        }

        Guid identity(const void* row) const
        {
            Guid item{};
            const auto* data = guid->ContainerPtrToValuePtr<void>(row);
            for (std::size_t index = 0; index < words.size(); ++index)
                item[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(data));
            return item;
        }
    };

    Unreal::FArrayProperty* widgets(UO* parent, const Unreal::TCHAR* name)
    {
        auto* array = field<Unreal::FArrayProperty>(parent, name);
        auto* entry = array ? Unreal::CastField<Unreal::FObjectProperty>(array->GetInner()) : nullptr;
        auto* type = entry ? entry->GetPropertyClass().Get() : nullptr;
        auto* widget = find<Unreal::UClass>(STR("/Script/UMG.Widget"));
        return type && widget && type->IsChildOf(widget) ? array : nullptr;
    }

    struct MenuState
    {
        UO* top{};
        bool valid{}, present{};
    };

    MenuState menus(UO* controller, UO* screen)
    {
        MenuState state;
        auto* array = widgets(controller, STR("MenuStack"));
        if (!array) return state;
        auto* entry = Unreal::CastField<Unreal::FObjectProperty>(array->GetInner());
        Unreal::FScriptArrayHelper stack(array, array->ContainerPtrToValuePtr<void>(controller));
        if (stack.Num() < 0 || stack.Num() > 32) return state;
        state.valid = true;
        for (int index = 0; index < stack.Num(); ++index)
        {
            state.top = read(entry, stack.GetRawPtr(index));
            state.present |= screen && state.top == screen;
        }
        return state;
    }

    bool owned_widget(UO* widget, UO* pawn)
    {
        engine::Call call{widget, STR("/Script/UMG.UserWidget:GetOwningPlayerPawn"), 1, 8};
        if (!call.object(STR("ReturnValue"), 0, STR("/Script/Engine.Pawn"), true)) return false;
        call.invoke(widget);
        return call.output(0) == pawn;
    }

    bool same_screen(const ShopSession& session, UO* screen)
    {
        auto* actor = session.merchant.Get();
        return live(actor) && exact_path(screen, stock_screen) && screen->GetWorld() == session.world.Get() &&
            object_field(screen, STR("Shop")) == actor && owned_widget(screen, session.pawn.Get());
    }

    bool stock_ui(const ShopSession& session)
    {
        auto* screen = session.screen.Get();
        auto* panel = object_field(screen, STR("ShopPanel"));
        auto* backpack = object_field(screen, STR("BackpackPanel"));
        auto* manager = object_field(screen, STR("ItemManager"));
        return same_screen(session, screen) && exact_path(panel, shop_panel) && exact_path(backpack, backpack_panel) &&
            exact_path(manager, item_manager) && object_field(panel, STR("Target")) == session.merchant.Get() &&
            object_field(panel, STR("ItemManager")) == manager &&
            object_field(backpack, STR("ItemManager")) == manager &&
            object_field(manager, STR("ParentScreen")) == screen;
    }

    bool set_visibility(UO* screen, float opacity, bool enabled)
    {
        engine::Call fade{screen, STR("/Script/UMG.Widget:SetRenderOpacity"), 1, 4};
        engine::Call toggle{screen, STR("/Script/UMG.Widget:SetIsEnabled"), 1, 1};
        if (!fade.param<Unreal::FFloatProperty>(STR("InOpacity"), 0, 4) ||
            !toggle.set_bool(STR("bInIsEnabled"), 0, enabled)) return false;
        fade.copy_at(0, opacity);
        fade.invoke(screen);
        toggle.invoke(screen);
        return true;
    }

    bool hide(ShopSession& session)
    {
        auto* screen = session.screen.Get();
        if (!same_screen(session, screen)) return false;
        const auto enabled = engine::read_bool(screen, STR("/Script/UMG.Widget:GetIsEnabled"));
        engine::Call opacity{screen, STR("/Script/UMG.Widget:GetRenderOpacity"), 1, 4};
        auto* result = opacity.param<Unreal::FFloatProperty>(STR("ReturnValue"), 0, 4, true);
        if (!enabled || !result) return false;
        opacity.invoke(screen);
        const auto value = result->GetPropertyValueInContainer(opacity.data.data());
        if (!std::isfinite(value) || value <= 0.0f || value > 1.0f) return false;
        session.previous_enabled = *enabled;
        session.previous_opacity = value;
        session.hidden = set_visibility(screen, 0.0f, false);
        return session.hidden;
    }

    bool reveal(ShopSession& session)
    {
        if (!session.hidden) return true;
        auto* screen = session.screen.Get();
        if (!same_screen(session, screen) || !set_visibility(screen, session.previous_opacity, session.previous_enabled)) return false;
        session.hidden = false;
        return true;
    }

    bool open_widget(ShopSession& session)
    {
        auto* pawn = session.pawn.Get();
        auto* controller = session.controller.Get();
        const auto previous = menus(controller, nullptr);
        if (!previous.valid || previous.top) return false;
        auto* library = find<UO>(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        auto* type = find<Unreal::UClass>(stock_screen);
        engine::Call create{library, STR("/Script/UMG.WidgetBlueprintLibrary:Create"), 4, 32, true};
        auto* kind = create.param<Unreal::FClassProperty>(STR("WidgetType"), 8, 8);
        auto* add = blueprint(controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:AddMenu"), 1, 8);
        auto* menu = field<Unreal::FObjectProperty>(add, STR("Menu"));
        if (!type || !create.object(STR("WorldContextObject"), 0, object_class) || !kind ||
            kind->GetMetaClass().Get() != find<Unreal::UClass>(user_widget) ||
            !create.object(STR("OwningPlayer"), 16, STR("/Script/Engine.PlayerController")) ||
            !create.object(STR("ReturnValue"), 24, user_widget, true) ||
            !menu || menu->GetOffset_Internal() != 0 || !menu->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            menu->GetPropertyClass().Get() != find<Unreal::UClass>(user_widget)) return false;
        create.copy_at(0, pawn);
        create.copy_at(8, type);
        create.copy_at(16, controller);
        create.invoke(library);
        auto* screen = create.output(24);
        auto* actor = session.merchant.Get();
        auto* vendor = field<Unreal::FObjectProperty>(screen, STR("Shop"));
        if (!exact(screen, type) || !owned_widget(screen, pawn) || !live(actor) || !vendor ||
            vendor->GetPropertyClass().Get() != find<Unreal::UClass>(shop_class)) return false;
        vendor->SetObjectPropertyValue(vendor->ContainerPtrToValuePtr<void>(screen), actor);
        session.screen = screen;
        if (!hide(session)) return false;
        controller->ProcessEvent(add, &screen);
        return menus(controller, screen).top == screen && stock_ui(session);
    }

    void close_widget(const ShopSession& session)
    {
        auto* screen = session.screen.Get();
        auto* controller = session.controller.Get();
        if (!same_screen(session, screen) || menus(controller, screen).top != screen) return;
        auto* fn = blueprint(controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"), 1, 1);
        auto* done = field<Unreal::FBoolProperty>(fn, STR("Success"));
        if (!done || !done->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            !done->HasAnyPropertyFlags(Unreal::CPF_ReturnParm | Unreal::CPF_OutParm) || done->GetOffset_Internal() != 0) return;
        bool success{};
        controller->ProcessEvent(fn, &success);
    }

    std::string event(const ShopSession& session, std::uint64_t id, std::string_view kind,
        std::string_view guid = "-", std::string_view price = "-")
    {
        return std::format("shop-view\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", id, session.opened, kind,
            session.map, session.pawn_name, session.shop_name, guid, price);
    }

    void release(bool close, bool publish)
    {
        if (!shop) return;
        auto previous = std::move(*shop);
        shop.reset();
        auto* screen = previous.screen.Get();
        retired_screen = screen;
        if (close) close_widget(previous);
        if (previous.enrolled) transport::retire_resident_shop(screen);
        if (screen && menus(previous.controller.Get(), screen).present) reveal(previous);
        if (publish && event_sequence < max_sequence)
            shop_event = event(previous, ++event_sequence, "close");
    }

    std::optional<observation::Snapshot> current_snapshot(const ShopSession& session)
    {
        auto* world = static_cast<World*>(session.world.Get());
        auto observed = observation::observe(world, observation::Seat::guest, session.map, false);
        if (!observed || observed->pawns.empty() || observed->pawns.front().actor != session.pawn.Get() ||
            object_field(observed->pawns.front().actor, STR("Save")) != session.save.Get() ||
            observed->controller != session.controller.Get() ||
            observed->driver != session.driver.Get() || observed->server_connection != session.connection.Get()) return {};
        return observed;
    }

    bool qualified(const ShopSession& session, World* world)
    {
        if (!world || session.world.Get() != world) return false;
        const auto seat = guest::clock_seat(world, session.visit, session.map);
        return seat && seat->pawn == session.pawn.Get() && seat->save == session.save.Get() &&
            seat->controller == session.controller.Get() && seat->driver == session.driver.Get() &&
            seat->connection == session.connection.Get() && is_false(seat->controller, STR("Loading")) &&
            is_false(seat->pawn, STR("Dead")) &&
            (session.screen.Get() ? silverfish::finite_shop::supports_mounted_shop(world, session.merchant.Get())
                                  : silverfish::finite_shop::supports_stock_counter(world, session.merchant.Get()));
    }

    bool current_shop(World* world)
    {
        if (!shop) return false;
        auto* screen = shop->screen.Get();
        if (!qualified(*shop, world))
        {
            release(true, false);
            return false;
        }
        const auto state = menus(shop->controller.Get(), screen);
        if (!state.valid || (screen && (!state.present || !same_screen(*shop, screen))) ||
            (!screen && shop->enrolled))
        {
            release(false, true);
            return false;
        }
        if (shop->pending && Clock::now() >= shop->expires)
        {
            release(true, true);
            return false;
        }
        return true;
    }

    bool ready_for_refresh(const ShopSession& session)
    {
        auto* screen = session.screen.Get();
        auto* manager = object_field(screen, STR("ItemManager"));
        auto* context = object_field(manager, STR("ItemContextMenu"));
        return stock_ui(session) && menus(session.controller.Get(), screen).top == screen &&
            is_false(manager, STR("HoldingItem")) && is_false(manager, STR("IsTakingItem")) &&
            is_false(manager, STR("IsSplittingStack")) &&
            (!live(context) || engine::read_bool(context, STR("/Script/UMG.Widget:IsVisible")) == false);
    }

    void request(ShopSession& session, std::string_view kind, std::string_view state,
        std::string_view guid = "-", std::string_view price = "-")
    {
        session.pending = ++event_sequence;
        session.expires = Clock::now() + request_timeout;
        session.state = state;
        shop_event = event(session, session.pending, kind, guid, price);
    }

    std::string status(const ShopSession& session)
    {
        return std::format("native-shop-view\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t0\t{}\t{}\tstock\n"
            "native-shop-view-request\t{}\t{}\t{}\t{}\t{}\t{}\n",
            session.state, session.opened, session.map, session.pawn_name, session.shop_name,
            session.painted ? std::to_string(session.wallet) : "-", session.count, session.screen.Get() ? session.count : 0,
            session.selected ? session.selected->guid : "-", session.selected ? std::to_string(session.selected->amount) : "-",
            session.opened, session.map, session.pawn_name, session.shop_name, session.pending, session.painted);
    }

    std::string reply(std::string_view nonce, std::string_view map,
        std::string_view message, bool accepted, std::string_view status = {})
    {
        auto output = std::format("native-shop-view-reply\t1\t{}\tconnected\t{}\t{}\t{}\n", nonce, map,
            accepted ? "accepted" : "refused", message);
        output.append(status);
        return output;
    }

    bool quote_label(UO* label, int price)
    {
        if (!exact_path(label, STR("/Script/UMG.TextBlock"))) return false;
        const auto size = Unreal::FText::StaticSize();
        if (size <= 0 || size > Unreal::FText::MaxStorageSize) return false;
        engine::Call write{label, STR("/Script/UMG.TextBlock:SetText"), 1, static_cast<std::size_t>(size)};
        engine::Call read_text{label, STR("/Script/UMG.TextBlock:GetText"), 1, static_cast<std::size_t>(size)};
        auto* result = read_text.param<Unreal::FTextProperty>(STR("ReturnValue"), 0, size, true);
        if (!result || !write.param<Unreal::FTextProperty>(STR("InText"), 0, size)) return false;
        const auto display = L"$" + std::to_wstring(price);
        const Unreal::FText expected{display.c_str()};
        expected.CopyBorrowedTo(write.data.data());
        write.invoke(label);
        result->InitializeValue_InContainer(read_text.data.data());
        read_text.invoke(label);
        const auto actual = Unreal::FText::StealFromBuffer(read_text.data.data());
        if (!actual.GetTextData()) return false;
        const auto value = actual.ToFString();
        return std::wstring_view{*value, static_cast<std::size_t>(value.Len())} == display;
    }

    bool update_quote(UO* card, const Offer& offer, int wallet)
    {
        auto* markup = field<Unreal::FDoubleProperty>(card, STR("ShopMarkup"));
        if (!markup) return false;
        const auto existing = markup->GetPropertyValueInContainer(card);
        if (const auto desired = offer.markup.value_or(
                offer.price > 0 && offer.value > 0 ? (offer.price - 0.25) / offer.value : 0.0);
            offer.markup ? existing != desired : std::ceil(existing * offer.value) != offer.price)
        {
            markup->SetPropertyValueInContainer(card, desired);
            if (!invoke_empty(card, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C:FillInContents"))) return false;
        }
        auto* fn = blueprint(card, STR("/Game/Classes/GUI/New/Components/ItemCard.ItemCard_C:PriceCheck"), 1, 4);
        auto* balance = field<Unreal::FIntProperty>(fn, STR("PlayerCash"));
        if (!balance || balance->GetOffset_Internal() != 0 || !balance->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            !quote_label(object_field(card, STR("Value")), offer.price)) return false;
        card->ProcessEvent(fn, &wallet);
        return std::ceil(markup->GetPropertyValueInContainer(card) * offer.value) == offer.price;
    }

    bool paint_panels(ShopSession& session, const InventoryFields& inventory, const Catalog& offers, int wallet)
    {
        auto* screen = session.screen.Get();
        if (!stock_ui(session)) return false;
        auto* panel = object_field(screen, STR("ShopPanel"));
        auto* backpack = object_field(screen, STR("BackpackPanel"));
        auto* layout = blueprint(panel, STR("/Game/Classes/GUI/New/Components/ShopPanel.ShopPanel_C:LayoutCards"), 1, 4);
        auto* slot = field<Unreal::FIntProperty>(layout, STR("Index"));
        if (!slot || slot->GetOffset_Internal() != 0 || !slot->HasAnyPropertyFlags(Unreal::CPF_Parm)) return false;
        for (std::size_t column = 0; column < card_groups.size(); ++column)
        {
            auto* group = widgets(panel, card_groups[column]);
            if (!group) return false;
            Unreal::FScriptArrayHelper cards(group, group->ContainerPtrToValuePtr<void>(panel));
            if (cards.Num() < 0 || cards.Num() > max_cards) return false;
            cards.EmptyValues();
            auto index = static_cast<int>(column);
            panel->ProcessEvent(layout, &index);
        }
        if (!invoke_empty(panel, STR("/Game/Classes/GUI/New/Components/ShopPanel.ShopPanel_C:FullRefresh")) ||
            !invoke_empty(backpack, STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C:FullRefresh")))
            return false;

        for (std::size_t column = 0; column < card_groups.size(); ++column)
        {
            auto* group = widgets(panel, card_groups[column]);
            if (!group) return false;
            auto* element = Unreal::CastField<Unreal::FObjectProperty>(group->GetInner());
            Unreal::FScriptArrayHelper cards(group, group->ContainerPtrToValuePtr<void>(panel));
            if (cards.Num() != static_cast<int>(offers[column].size())) return false;
            std::vector<Guid> seen;
            for (int index = 0; index < cards.Num(); ++index)
            {
                auto* card = read(element, cards.GetRawPtr(index));
                if (!exact_path(card, item_card) || object_field(card, STR("InventoryWidget")) != panel) return false;
                auto* item = field<Unreal::FStructProperty>(card, STR("Item"));
                if (!item || item->GetStruct().Get() != inventory.schema) return false;
                const auto* row = item->ContainerPtrToValuePtr<void>(card);
                const auto id = inventory.identity(row);
                const auto offer = std::ranges::find(offers[column], id, &Offer::guid);
                if (offer == offers[column].end() || std::ranges::find(seen, id) != seen.end()) return false;
                auto* type = read(inventory.klass, row);
                if (!live(type) || RC::to_utf8_string(type->GetPathName()) != offer->path ||
                    inventory.ammo->GetPropertyValueInContainer(row) != offer->ammo ||
                    inventory.value->GetPropertyValueInContainer(row) != offer->value || !update_quote(card, *offer, wallet))
                    return false;
                seen.push_back(id);
            }
        }
        return true;
    }

    bool enroll(ShopSession& session, bool ready)
    {
        const auto snapshot = current_snapshot(session);
        if (!snapshot || !stock_ui(session) ||
            !transport::enroll_resident_shop(*snapshot, session.save.Get(), session.screen.Get(), ready)) return false;
        session.enrolled = true;
        session.next_renew = Clock::now() + std::chrono::milliseconds{500};
        return true;
    }

    std::string_view paint(ShopSession& session, const Catalog& catalog, int wallet)
    {
        InventoryFields inventory;
        if (!inventory.bind()) return "native_stock_shop_item_schema_unavailable";
        const bool first = !session.painted;
        std::array<UO*, card_groups.size()> frames{}, backups{};
        for (std::size_t column = 0; column < frames.size(); ++column)
        {
            frames[column] = make_frame();
            if (!frames[column] || !inventory.write(frames[column], catalog[column]) ||
                (first && !(backups[column] = make_frame()))) return "native_stock_shop_preview_frame_unavailable";
        }
        if (!session.screen.Get() && !open_widget(session)) return "native_stock_shop_widget_unavailable";
        if (!enroll(session, false)) return "native_stock_shop_input_unavailable";
        auto* screen = session.screen.Get();
        auto* manager = object_field(screen, STR("ItemManager"));
        if (engine::flag(manager, STR("IsSplittingStack")) == true &&
            !invoke_empty(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:CancelSplitStack")))
            return "native_stock_shop_quantity_menu_unavailable";
        if (!transport::replace_resident_shop_preview(screen, frames, backups))
            return "native_stock_shop_preview_unavailable";
        if (!paint_panels(session, inventory, catalog, wallet)) return "native_stock_shop_cards_unverified";
        return enroll(session, true) && reveal(session) ? std::string_view{} : "native_stock_shop_screen_unverified";
    }

    const Offer* offer_for(const ShopSession& session, const Guid& id)
    {
        for (const auto& section : session.offers)
        {
            const auto offer = std::ranges::find(section, id, &Offer::guid);
            if (offer != section.end()) return &*offer;
        }
        return nullptr;
    }

    void capture_action(ShopSession& session)
    {
        auto* screen = session.screen.Get();
        if (!screen || session.state != "ready" || menus(session.controller.Get(), screen).top != screen ||
            event_sequence >= max_sequence) return;
        if (const auto unload = transport::take_resident_shop_unload(screen))
        {
            const auto guid = parse_guid(unload->guid);
            if (!guid || unload->rounds <= 0 || offer_for(session, *guid))
            {
                enroll(session, true);
                return;
            }
            session.selected = Transaction{unload->guid, unload->rounds};
            request(session, "unload", "unloading", unload->guid, std::to_string(unload->rounds));
            return;
        }

        const auto move = transport::take_resident_shop_move(screen);
        if (!move) return;
        const auto guid = parse_guid(move->guid);
        const auto* quote = guid ? offer_for(session, *guid) : nullptr;
        const int price = move->sell || move->quantity > 0 ? move->value : quote ? quote->price : -1;
        if (!guid || price < 0 || move->quantity < 0 || (move->sell ? quote != nullptr :
            (!quote || price > session.wallet || (move->quantity > 0 && !quote->markup))))
        {
            enroll(session, true);
            return;
        }
        session.selected = Transaction{move->guid, price};
        const auto cost = move->quantity > 0 ? std::format("{}/{}", price, move->quantity) : std::to_string(price);
        request(session, move->sell ? "sell" : "buy", move->sell ? "selling" : "buying", move->guid, cost);
    }

    bool finish_unload(ShopSession& session, std::string_view ammo_guid)
    {
        if (session.state != "unloading" || !session.selected) return false;
        const auto source = parse_guid(session.selected->guid);
        const auto reserve = parse_guid(ammo_guid);
        const bool empty = ammo_guid == "-";
        if (!source || (!empty && !reserve) || source == reserve) return false;
        InventoryFields inventory;
        auto* save = session.save.Get();
        if (!inventory.bind()) return false;
        auto* array = inventory.backpack(save);
        if (!array) return false;
        Unreal::FScriptArrayHelper items(array, array->ContainerPtrToValuePtr<void>(save));
        if (items.Num() < 0 || items.Num() > 1024) return false;
        bool source_empty = false, reserve_present = empty;
        for (int index = 0; index < items.Num(); ++index)
        {
            const auto* row = items.GetRawPtr(index);
            const auto guid = inventory.identity(row);
            if (guid == *source) source_empty = inventory.ammo->GetPropertyValueInContainer(row) == 0;
            if (reserve && guid == *reserve) reserve_present = inventory.ammo->GetPropertyValueInContainer(row) >= session.selected->amount;
        }
        return source_empty && reserve_present &&
            invoke_empty(object_field(session.screen.Get(), STR("BackpackPanel")),
                STR("/Game/Classes/GUI/New/Components/InventoryPanel.InventoryPanel_C:FullRefresh")) &&
            enroll(session, true);
    }

    std::string apply(World* world, std::span<const std::string_view> fields, std::string_view body)
    {
        constexpr auto stale = "native_stock_shop_scope_unavailable";
        if (fields.size() < 4 || !current_shop(world)) return reply(fields[0], "-", stale, false);
        auto& session = *shop;
        const auto opened = parse_number(fields[2], std::uint64_t{1}, max_sequence);
        if (!opened || *opened != session.opened) return reply(fields[0], session.map, stale, false);
        if (fields[1] == refresh_command)
        {
            if (!body.empty() || fields.size() != 4 || fields[3] != session.map ||
                session.state != "ready" || event_sequence >= max_sequence)
                return reply(fields[0], session.map, stale, false);
            if (!ready_for_refresh(session)) return reply(fields[0], session.map, "stock shop refresh deferred", true, status(session));
            if (!enroll(session, false)) return reply(fields[0], session.map, "native_stock_shop_input_unavailable", false);
            request(session, "open", "pending");
            return reply(fields[0], session.map, "stock shop refresh queued", true, status(session));
        }

        if (fields.size() < 5 || fields[4] != session.map) return reply(fields[0], session.map, stale, false);
        const auto event = parse_number(fields[3], std::uint64_t{1}, max_sequence);
        if (!event || *event != session.pending) return reply(fields[0], session.map, stale, false);
        if (fields[1] == unavailable_command && body.empty())
        {
            const bool busy = fields.size() == 6 && fields[5] == "busy";
            if (fields.size() != 5 && !busy) return reply(fields[0], session.map, stale, false);
            const Unreal::FWeakObjectPtr pawn = session.pawn;
            session.state = "closed";
            session.pending = 0;
            session.selected.reset();
            auto response = reply(fields[0], session.map, "stock shop closed after rejected trade", true, status(session));
            release(true, true);
            if (busy) silverfish::stock_alert::show(pawn.Get(), silverfish::stock_trade_menu::busy_message);
            return response;
        }
        if (fields[1] == unload_command && fields.size() == 6 && body.empty())
        {
            if (!finish_unload(session, fields[5]))
                return reply(fields[0], session.map, "native_stock_shop_unload_unverified", false);
            session.state = "ready";
            session.pending = 0;
            session.selected.reset();
            return reply(fields[0], session.map, "verified stock merchant Take Ammo", true, status(session));
        }
        if (fields[1] != render_command || fields.size() != 8 || fields[5] != session.shop_name || session.state == "unloading")
            return reply(fields[0], session.map, stale, false);
        const auto wallet = parse_number(fields[6], 0, INT32_MAX);
        const auto count = parse_number(fields[7], 0, max_cards);
        auto catalog = count ? parse_catalog(body, *count) : std::nullopt;
        if (!wallet || !catalog) return reply(fields[0], session.map, "native_stock_shop_catalog_invalid", false);
        if (const auto error = paint(session, *catalog, *wallet); !error.empty())
        {
            auto response = reply(fields[0], session.map, error, false);
            release(true, true);
            return response;
        }
        session.state = "ready";
        session.painted = *event;
        session.pending = 0;
        session.selected.reset();
        session.wallet = *wallet;
        session.count = *count;
        session.offers = std::move(*catalog);
        return reply(fields[0], session.map, "verified stock shop screen", true, status(session));
    }

    bool initialize(ShopSession& session, World* world, UO* pawn, UO* merchant, std::string_view visit, UO* widget)
    {
        if (!world || !live(pawn) || !(widget ? silverfish::finite_shop::supports_mounted_shop(world, merchant)
            : silverfish::finite_shop::supports_stock_counter(world, merchant))) return false;
        const auto map = observation::world_package(world);
        if (!text_field(map)) return false;
        const auto seat = guest::clock_seat(world, visit, map);
        if (!seat || seat->pawn != pawn || !is_false(seat->controller, STR("Loading")) || !is_false(pawn, STR("Dead"))) return false;
        session.world = world;
        session.pawn = pawn;
        session.controller = seat->controller;
        session.driver = seat->driver;
        session.connection = seat->connection;
        session.merchant = merchant;
        session.save = seat->save;
        session.screen = widget;
        session.map = map;
        session.visit = visit;
        session.pawn_name = RC::to_utf8_string(pawn->GetFullName());
        session.shop_name = RC::to_utf8_string(merchant->GetFullName());
        const auto stack = menus(seat->controller, widget);
        return text_field(session.pawn_name) && text_field(session.shop_name) && stack.valid &&
            (widget ? stack.top == widget && stock_ui(session) : !stack.top);
    }
}

namespace silverfish::native_shop_view
{
    Unreal::UObject* resident_target(World* world, Unreal::UObject* focus)
    {
        if (!Unreal::IsInGameThreadRaw() || !exact_path(focus, STR("/Script/Engine.BoxComponent"))) return nullptr;
        auto* actor = focus->GetOuterPrivate();
        return object_field(actor, STR("Box")) == focus && silverfish::finite_shop::supports_stock_counter(world, actor)
            ? actor : nullptr;
    }

    std::string begin(World* world, Unreal::UObject* pawn, Unreal::UObject* merchant, std::string_view visit,
        Unreal::UObject* existing_screen)
    {
        if (!Unreal::IsInGameThreadRaw() || shop_sequence >= max_sequence || event_sequence >= max_sequence) return {};
        try
        {
            if (shop && shop->world.Get() == world && shop->pawn.Get() == pawn && shop->merchant.Get() == merchant &&
                shop->visit == visit)
            {
                if (!existing_screen || shop->screen.Get() == existing_screen) return {};
                if (!shop->screen.Get() && !shop->enrolled && !shop->painted && qualified(*shop, world) &&
                    same_screen(*shop, existing_screen) && menus(shop->controller.Get(), existing_screen).top == existing_screen)
                {
                    shop->screen = existing_screen;
                    if (!hide(*shop) || !enroll(*shop, false)) release(true, true);
                    return {};
                }
            }
            if (existing_screen && retired_screen.Get() == existing_screen) return {};
            ShopSession started;
            if (!initialize(started, world, pawn, merchant, visit, existing_screen)) return {};
            release(false, false);
            shop.emplace(std::move(started));
            shop->opened = ++shop_sequence;
            if (existing_screen && (!hide(*shop) || !enroll(*shop, false)))
            {
                release(true, false);
                return {};
            }
            request(*shop, "open", "pending");
            return std::exchange(shop_event, {});
        }
        catch (const std::exception&) { release(true, false); return {}; }
    }

    std::string apply_ordinary(World* world, std::span<const std::string_view> fields, std::string_view body)
    {
        if (!Unreal::IsInGameThreadRaw() || fields.empty()) return {};
        try { return apply(world, fields, body); }
        catch (const std::exception&)
        {
            release(true, true);
            return reply(fields[0], "-", "native_stock_shop_screen_unverified", false);
        }
    }

    std::string rows(World* world)
    {
        if (!Unreal::IsInGameThreadRaw()) return {};
        try { return current_shop(world) ? status(*shop) : std::string{}; }
        catch (const std::exception&) { release(true, true); return {}; }
    }

    std::string take_event(World* world)
    {
        if (!Unreal::IsInGameThreadRaw()) return {};
        try
        {
            if (current_shop(world))
            {
                capture_action(*shop);
                if (shop->enrolled && Clock::now() >= shop->next_renew &&
                    menus(shop->controller.Get(), shop->screen.Get()).top == shop->screen.Get() &&
                    !enroll(*shop, shop->state == "ready")) release(true, true);
            }
            return std::exchange(shop_event, {});
        }
        catch (const std::exception&) { release(true, true); return {}; }
    }

    void clear_ordinary(World* world)
    {
        if (!Unreal::IsInGameThreadRaw() || (world && shop && shop->world.Get() != world)) return;
        release(true, false);
        shop_event.clear();
    }
}
