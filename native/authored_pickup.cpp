#include "authored_pickup.hpp"
#include "loaded_object.hpp"
#include "anomaly_fields.hpp"
#include "stock_host_guest_prop.hpp"
#include "stock_prop_motion.hpp"
#include "content_paths.hpp"
#include "world_path.hpp"
#include "guest_drop_projection.hpp"
#include "transport_items.hpp"
#include "guest_regen.hpp"
#include "guest_weapon_registry.hpp"
#include "interaction_input.hpp"
#include "loot_escrow.hpp"
#include "mindcore.hpp"
#include "stock_cash.hpp"
#include "stock_temporary_activations.hpp"
#include "stock_quest_journal.hpp"
#include "quest_rewards.hpp"
#include "resident_wallet.hpp"
#include "stock_wallet.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <tuple>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaUObject.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FURL.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Iteration = Hook::TCallbackIterationData<void>;
    using Clock = std::chrono::steady_clock;
    using Address = std::uintptr_t;
    using Guid = std::array<std::uint32_t, 4>;

    struct Profile
    {
        std::string_view source;
        const U::TCHAR* world;
        const U::TCHAR* actor;
        const U::TCHAR* item_class;
        double x, y, z;
        int item_type;
        std::optional<int> stack_units{};
        bool physics{};
        const silverfish::guest_weapon_profiles::StockAmmo* stock_ammo{};
        double stack_weight{};
        int stack_value{};
        bool stock_cash{};
        const U::TCHAR* dead_drop{};
        bool stock_bandage{};
        bool discovered{};
        std::string_view quest_id{};

        bool stacked_supply() const { return stock_ammo || stock_bandage; }
    };

    constexpr Profile dead_drop_profile{
        .source = "crossroads-dead-drop-bag",
        .world = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"),
        .actor = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.Bag_DeadDrop_CrossRoads_C_1"),
        .item_class = STR("/Game/Classes/Items/Key_Items/Bag_DeadDrop_CrossRoads.Bag_DeadDrop_CrossRoads_C"),
        .item_type = 1, .dead_drop = STR("DeadDrop_CrossRoads"),
    };

    constexpr Profile metro_drop_profile{
        .source = "metro-dead-drop-bag",
        .world = STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P"),
        .actor = STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P:PersistentLevel.Bag_DeadDrop_Metro_C_1"),
        .item_class = STR("/Game/Classes/Items/Key_Items/Bag_DeadDrop_Metro.Bag_DeadDrop_Metro_C"),
        .item_type = 1, .dead_drop = STR("DeadDrop_Metro"),
    };

    constexpr Profile flood_town_drop_profile{
        .source = "flood-town-dead-drop-bag",
        .world = STR("/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P.RuinFeilds_P"),
        .actor = STR("/Game/Classes/Maps/Maps_OverWorld/RuinFeilds_P.RuinFeilds_P:PersistentLevel.Bag_DeadDrop_FloodVillage_C_1"),
        .item_class = STR("/Game/Classes/Items/Key_Items/Bag_DeadDrop_FloodVillage.Bag_DeadDrop_FloodVillage_C"),
        .item_type = 1, .dead_drop = STR("DeadDrop_FloodTown"),
    };

    constexpr std::string_view drill_head_source = "scientist-tunnel-drill-head";
    constexpr std::string_view lab_blank_tape_source = "lab-e206-blank-data-tape";
    constexpr std::string_view crossroads_lockpick_source = "crossroads-lockpick";

    constexpr std::array profiles{
        dead_drop_profile,
        metro_drop_profile,
        flood_town_drop_profile,
        Profile{
            "observatory-comp-board",
            STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/Observitory_P.Observitory_P:PersistentLevel.Item_CompBoard_C_2"),
            STR("/Game/Classes/Items/Item_CompBoard.Item_CompBoard_C"),
            -5680.476689, -849.040347, 128.496287, 11,
        },
        Profile{
            "city-copper-wire",
            STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P:PersistentLevel.Item_CopperWire_C_3"),
            STR("/Game/Classes/Items/Item_CopperWire.Item_CopperWire_C"),
            1299.7165908306, 3418.79597614179, 1239.49197257439, 11,
        },
        Profile{
            "dead-end-coup-report",
            STR("/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P.DeadEnd_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P.DeadEnd_01_P:PersistentLevel.Note_DeadEnd_01_C_1"),
            STR("/Game/Classes/Items/Key_Items/Note_DeadEnd_01.Note_DeadEnd_01_C"),
            63519.2477725694, 36406.1978875462, 849.5514682383, 9,
        },
        Profile{
            "scav-bar-gold-bag",
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P:PersistentLevel.Bag_GoldRush_C_1"),
            STR("/Game/Classes/Items/Key_Items/Bag_GoldRush.Bag_GoldRush_C"),
            -6300.0, -2150.0, -179.9237181486, 1,
        },
        Profile{
            "railyard-depot-documents",
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P:PersistentLevel.Documents_DepotOffice_BP_C_1"),
            STR("/Game/Classes/Items/Key_Items/Documents_DepotOffice_BP.Documents_DepotOffice_BP_C"),
            3297.7888314760, -24282.0923970261, 990.5693125502, 9,
        },
        Profile{
            "city-paladin-brandy",
            STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/City_01_P.City_01_P:PersistentLevel.Item_VintageWine_C_1"),
            STR("/Game/Classes/Items/Item_VintageWine.Item_VintageWine_C"),
            -571.3226728526, -8316.4123004860, -199.9998970174, 1,
        },
        Profile{
            "scientist-blank-data-tape",
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.DataTape_Blank_C_3"),
            STR("/Game/Classes/Items/DataTapes/DataTape_Blank.DataTape_Blank_C"),
            7580.6051850203, 5202.1434900782, -642.6426753447, 9,
        },
        Profile{
            .source = lab_blank_tape_source,
            .world = STR("/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P"),
            .actor = STR("/Game/Classes/Maps/Maps_Dungeons/Lab_E206_P.Lab_E206_P:PersistentLevel.DataTape_Blank_C_1"),
            .item_class = STR("/Game/Classes/Items/DataTapes/DataTape_Blank.DataTape_Blank_C"),
            .x = 9789.311919064377, .y = 465.9586029091134, .z = 677.8869114598496,
            .item_type = 9, .physics = true,
        },
        Profile{
            drill_head_source,
            STR("/Game/Classes/Maps/Maps_Dungeons/Sci_Tunnel_01_P.Sci_Tunnel_01_P"),
            STR("/Game/Classes/Maps/Maps_Dungeons/Sci_Tunnel_01_P.Sci_Tunnel_01_P:PersistentLevel.Art_DrillHead_C_1"),
            STR("/Game/Classes/Items/Artifacts/Art_DrillHead.Art_DrillHead_C"),
            57699.99999938153, -10649.999999703614, -3036.2649490925587, 0,
        },
        Profile{
            "crossroads-pocket-watch",
            STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.Item_PocketWatch_C_1"),
            STR("/Game/Classes/Items/Item_PocketWatch.Item_PocketWatch_C"),
            9338.318763111682, 8669.320108298598, 391.93632416768173, 11, 1, true,
        },
        Profile{
            "crossroads-old-pipe",
            STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.MeleeWep_OldPipe_C_1"),
            STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C"),
            -5145.994939851458, 1711.4458331043368, 31.917839181893726, 2,
        },
        Profile{
            .source = crossroads_lockpick_source,
            .world = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P"),
            .actor = STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.Eqp_LockPick_C_1"),
            .item_class = STR("/Game/Classes/Equipment/Eqp_LockPick.Eqp_LockPick_C"),
            .x = -17194.406526906052, .y = -2545.1588886940604, .z = -61.61132574006076,
            .item_type = 5, .stack_units = 2, .stack_weight = 0.04, .stack_value = 14,
        },
        Profile{
            "savlo-estate-evil-eye-ring",
            STR("/Game/Classes/Maps/Maps_OverWorld/SavloEstate_P.SavloEstate_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/SavloEstate_P.SavloEstate_P:PersistentLevel.Art_EvilEyeRing_C_1"),
            STR("/Game/Classes/Items/Artifacts/Art_EvilEyeRing.Art_EvilEyeRing_C"),
            125.08236158222627, 2704.0395701013076, 474.9005913197349, 0,
        },
        Profile{
            "railyard-dust-filter",
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P:PersistentLevel.Helm_DustFilter_C_1"),
            STR("/Game/Classes/Armor_Items/Helm_DustFilter.Helm_DustFilter_C"),
            -8423.943177033869, -30074.58542281168, 264.03804398884085, 6,
        },
        Profile{
            "northeast-rail-molasses",
            STR("/Game/Classes/Maps/Maps_OverWorld/NorthEast_Rail_P.NorthEast_Rail_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/NorthEast_Rail_P.NorthEast_Rail_P:PersistentLevel.Item_Molasis_C_1"),
            STR("/Game/Classes/Items/Item_Molasis.Item_Molasis_C"),
            -16087.482435820171, 5321.0489255090415, 982.4550416480851, 0, std::nullopt, true,
        },
        Profile{
            "trench-savlo-keycard",
            STR("/Game/Classes/Maps/Maps_OverWorld/Trench_01_P.Trench_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/Trench_01_P.Trench_01_P:PersistentLevel.KeyCard_Savlo_BP_C_1"),
            STR("/Game/Classes/Items/Key_Items/KeyCard_Savlo_BP.KeyCard_Savlo_BP_C"),
            30714.073646980298, -137718.5051940477, 2043.691163490359, 0,
        },
        Profile{
            "cistern-old-nfta-keycard",
            STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P.Cistern_P"),
            STR("/Game/Classes/Maps/Maps_Dungeons/Cistern_P.Cistern_P:PersistentLevel.KeyCard_Refinery_Sec_BP_C_1"),
            STR("/Game/Classes/Items/Key_Items/KeyCard_NFTA_Old_BP.KeyCard_NFTA_Old_BP_C"),
            5092.807753005069, 11380.813008214138, -2153.364919590843, 0,
        },
        Profile{
            "fort-leto-locker-key-543",
            STR("/Game/Classes/Maps/Maps_Dungeons/FortLeto_01_P.FortLeto_01_P"),
            STR("/Game/Classes/Maps/Maps_Dungeons/FortLeto_01_P.FortLeto_01_P:PersistentLevel.LockerKey_543_C_1"),
            STR("/Game/Classes/Items/Key_Items/LockerKey_543.LockerKey_543_C"),
            -2411.2730396058255, -28557.413414035567, 542.1560096044024, 0,
        },
        Profile{
            "gorge-insurrectionist-recorder",
            STR("/Game/Classes/Maps/Maps_OverWorld/Gorge_01_P.Gorge_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/Gorge_01_P.Gorge_01_P:PersistentLevel.Item_InniRadio_01_C_3"),
            STR("/Game/Classes/Items/Key_Items/Item_InniRadio_01.Item_InniRadio_01_C"),
            3656.771352378591, 2466.248841434704, 3590.8622264942896, 11,
        },
        Profile{
            "forest-brokers-artifacts-bag",
            STR("/Game/Classes/Maps/Maps_OverWorld/Forest_01_P.Forest_01_P"),
            STR("/Game/Classes/Maps/Maps_OverWorld/Forest_01_P.Forest_01_P:PersistentLevel.Brokers_ArtifactsBag_C_1"),
            STR("/Game/Classes/Items/Key_Items/Brokers_ArtifactsBag.Brokers_ArtifactsBag_C"),
            -8042.335612722819, 25100.7873570329, 898.6314940223217, 1,
        },
#include "authored_cash_profiles.inc"
#include "authored_supply_profiles.inc"
    };
    constexpr auto base_class = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto quest_container_class = STR("/Game/Classes/Items/Container_Item_Master.Container_Item_Master_C");
    constexpr auto interact_path = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:SendInteractionToActor");
    constexpr auto money_base = STR("/Game/Classes/Items/Item_Money_Master.Item_Money_Master_C");
    constexpr auto money_interact = STR("/Game/Classes/Items/Item_Money_Master.Item_Money_Master_C:SendInteractionToActor");
    constexpr auto resolve_save_mode = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:ResolveSaveMode");
    constexpr auto code_library = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C");
    constexpr auto stock_actor_id = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:Calc_UniqueID");
    constexpr auto secure_locker_class = STR("/Game/Classes/Actors/Lootables/LootLocker_Secure_BP.LootLocker_Secure_BP_C");
    constexpr auto secure_locker_input =
        STR("/Game/Classes/Actors/Lootables/LootLocker_Secure_BP.LootLocker_Secure_BP_C:SendInteractionToActor");
    constexpr auto trench_savlo_locker =
        STR("/Game/Classes/Maps/Maps_OverWorld/Trench_01_P.Trench_01_P:PersistentLevel.LootLocker_Secure_BP_C_16");
    struct CabinetInput
    {
        std::string_view source;
        const U::TCHAR* actor;
        const U::TCHAR* actor_class;
        const U::TCHAR* callback;
        int salt;
    };
    constexpr std::array cabinet_inputs{
        CabinetInput{
            "railyard-dust-filter",
            STR("/Game/Classes/Maps/Maps_OverWorld/RailYard_P.RailYard_P:PersistentLevel.LootCabnet_Small_BP_C_36"),
            STR("/Game/Classes/Actors/Lootables/LootCabnet_Small_BP.LootCabnet_Small_BP_C"),
            STR("/Game/Classes/Actors/Lootables/LootCabnet_Small_BP.LootCabnet_Small_BP_C:SendInteractionToActor"),
            -1540208128,
        },
        CabinetInput{
            "northeast-rail-molasses",
            STR("/Game/Classes/Maps/Maps_OverWorld/NorthEast_Rail_P.NorthEast_Rail_P:PersistentLevel.LootCabnet_Large_BP_C_4"),
            STR("/Game/Classes/Actors/Lootables/LootCabnet_Large_BP.LootCabnet_Large_BP_C"),
            STR("/Game/Classes/Actors/Lootables/LootCabnet_Large_BP.LootCabnet_Large_BP_C:SendInteractionToActor"),
            -1439313920,
        },
    };
    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto pawn_script = STR("/Game/Classes/Player/Player_FP.Player_FP_C:ExecuteUbergraph_Player_FP");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto add_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:AddItemToInventory");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto inventory_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto converter_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:ItemActorToStruct");
    constexpr auto default_item_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:MakeDefaultItem");
    constexpr auto library_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C");
    constexpr auto tape_station_class = STR("/Game/Classes/Actors/DataTape_DownloadStation_BP.DataTape_DownloadStation_BP_C");
    constexpr auto blank_tape_path = STR("/Game/Classes/Items/DataTapes/DataTape_Blank.DataTape_Blank_C");
    struct TapeExchangeProfile
    {
        const U::TCHAR* world;
        const U::TCHAR* station;
        const U::TCHAR* product;
        std::string_view reason_prefix{"stone_maze"};
    };
    constexpr TapeExchangeProfile stone_maze_tape{
        STR("/Game/Classes/Maps/Maps_OverWorld/StoneMaze_P.StoneMaze_P"),
        STR("/Game/Classes/Maps/Maps_OverWorld/StoneMaze_P.StoneMaze_P:PersistentLevel.DataTape_DownloadStation_BP_C_1"),
        STR("/Game/Classes/Items/DataTapes/DataTape_StoneMaze_01.DataTape_StoneMaze_01_C"),
    };
    constexpr TapeExchangeProfile eather_pump_tape{
        STR("/Game/Classes/Maps/Maps_Dungeons/UtilityTunnels_01_P.UtilityTunnels_01_P"),
        STR("/Game/Classes/Maps/Maps_Dungeons/UtilityTunnels_01_P.UtilityTunnels_01_P:PersistentLevel.DataTape_DownloadStation_BP_C_1"),
        STR("/Game/Classes/Items/DataTapes/DataTape_EatherPumps.DataTape_EatherPumps_C"),
        "eather_pump",
    };
    constexpr TapeExchangeProfile drill_test_results_tape{
        STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01"),
        STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Scientist_01.Shop_Scientist_01:PersistentLevel.DataTape_DownloadStation_BP_C_1"),
        STR("/Game/Classes/Items/DataTapes/DataTape_DrillTestResults.DataTape_DrillTestResults_C"),
        "drill_test_results",
    };
    constexpr TapeExchangeProfile drill_instructions_tape{
        STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P"),
        STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P:PersistentLevel.DataTape_DownloadStation_BP_C_1"),
        STR("/Game/Classes/Items/DataTapes/DataTape_DrillInstructions.DataTape_DrillInstructions_C"),
        "drill_instructions",
    };
    const TapeExchangeProfile* tape_profile(std::string_view name)
    {
        constexpr std::array profiles{&stone_maze_tape, &eather_pump_tape, &drill_test_results_tape, &drill_instructions_tape};
        for (const auto* profile : profiles)
            if (profile->reason_prefix == name) return profile;
        return nullptr;
    }
    constexpr std::array guid_members{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr std::size_t parameter_capacity = 256;
    constexpr double maximum_range_squared = 250.0 * 250.0;

    using silverfish::loaded_objects::find;

    template <class T> T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    Address address(U::UObject* value) { return reinterpret_cast<Address>(value); }

    template <class T> T* parameter(U::UFunction* fn, const U::TCHAR* name, int offset, bool output = false)
    {
        auto* property = field<T>(fn, name);
        return property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            property->HasAnyPropertyFlags(U::CPF_OutParm) == output && !property->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            property->GetOffset_Internal() == offset && offset + property->GetSize() <= fn->GetParmsSize() ? property : nullptr;
    }

    U::UObject* read(U::FObjectProperty* property, const void* container)
    {
        return property && container ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(container)) : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        return read(field<U::FObjectProperty>(owner, name), owner);
    }

    bool boolean(U::UObject* owner, const U::TCHAR* name, bool expected)
    {
        auto* property = field<U::FBoolProperty>(owner, name);
        return property && property->GetPropertyValueInContainer(owner) == expected;
    }

    int role(U::UObject* actor)
    {
        auto* property = field<U::FByteProperty>(actor, STR("Role"));
        return property ? property->GetPropertyValueInContainer(actor) : -1;
    }

    bool live(U::UObject* value)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
            U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return value && !value->HasAnyFlags(excluded) && !value->IsUnreachable();
    }

    bool exact(U::UObject* value, const U::TCHAR* type)
    {
        return live(value) && value->GetClassPrivate() == find<U::UClass>(type);
    }

    bool env(const char* variable)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), variable) == 0 && size == value.size() && value[0] == '1';
    }

    bool headless() { return env("SILVERFISH_COOP_HEADLESS"); }

    bool quest_placement_enabled()
    {
        static const bool enabled = env("SILVERFISH_COOP_NATIVE_GUEST_SAVE");
        return enabled;
    }

    struct Observation
    {
        Clock::time_point expires{};
        std::uint64_t sequence{};
        bool fixture{}, input_pending{};
    };

    struct Scope
    {
        U::FWeakObjectPtr world, pawn, actor, box, controller, driver;
        const Profile* profile{};
        bool host{}, claimed{}, original_collision{}, original_hidden{};
        Observation observed{};
        Guid merged_source{};
        std::optional<U::FVector> hidden_at;
        bool restore_simulation{};
    };

    std::array<Scope, profiles.size()> scopes{};
    using DropPose = std::array<double, 9>;
    struct QuestPlacementView
    {
        DropPose baseline{};
        std::optional<DropPose> applied;
        Clock::time_point expires{};
    };

    struct LooseSource
    {
        RC::StringType world, actor, item_class;
        std::string item_class_utf8, quest_id;
        Profile profile{};
        Scope scope{};
        U::UObject* indexed_actor{};
        std::optional<U::FVector> static_position;
        std::optional<QuestPlacementView> quest_view;
        bool carry_candidate{}, carry_enrolled{};
    };
    std::map<std::string, LooseSource, std::less<>> loose_sources;
    std::map<U::UObject*, LooseSource*> loose_by_actor;
    std::set<std::string, std::less<>> loose_carry_pending;
    std::vector<U::FWeakObjectPtr> loose_candidates;
    std::vector<U::FWeakObjectPtr> quest_placements, pending_quest_placements;
    Clock::time_point quest_placements_at{};
    std::set<LooseSource*> guest_quest_sources;
    std::string guest_quest_epoch;
    std::size_t next_loose_candidate{};
    std::set<std::string, std::less<>> loose_hidden;
    std::uint64_t loose_generation{};
    U::FWeakObjectPtr loose_pawn{}, loose_world{};
    bool loose_host{};
    Clock::time_point loose_rescan{};
    constexpr auto loose_scan_interval = std::chrono::seconds(5);
    constexpr auto loose_scan_budget = std::chrono::microseconds(1500);
    constexpr std::size_t loose_scan_limit = 64;
    constexpr std::size_t quest_placement_snapshot_limit = 96;
    constexpr std::size_t quest_placement_batch_limit = 32;

    std::uint64_t sequence{};
    Scope* fixture_scope{};
    struct DropProjection
    {
        Scope scope{};
        std::string epoch;
        Clock::time_point expires{};
        DropPose pose{};
    };
    struct ResidentQuestPlacement
    {
        Scope seat;
        std::string visit;
        bool guest_retired{};
    };
    ResidentQuestPlacement resident_quest_placement;
    struct RetainedQuestStock
    {
        silverfish::loot_escrow::PlacedStockRow item;
        U::FWeakObjectPtr item_class;
        U::FName quest;
        std::string room;
        DropPose pose;
    };
    struct ResidentAuthoredQuestActor
    {
        U::FWeakObjectPtr actor, box;
        std::string class_path, quest;
        DropPose baseline{}, applied{};
        Clock::time_point expires{};
        bool original_hidden{}, original_collision{}, projected{}, retired{};
        std::uint32_t lease{};
        std::optional<RetainedQuestStock> stock;
        Clock::time_point next_capture{};
    };

    struct ResidentAuthoredQuests
    {
        RC::StringType world_path;
        Profile profile{};
        Scope seat;
        U::FWeakObjectPtr save;
        std::string visit, rows, maintenance_after;
        std::vector<U::FWeakObjectPtr> candidates;
        std::deque<U::FWeakObjectPtr> awaiting_level;
        std::map<std::string, ResidentAuthoredQuestActor, std::less<>> sources;
        std::size_t next_candidate{};
        Clock::time_point next_sample{}, next_maintenance{}, next_level_retry{};
        bool indexed{}, overflow{};
    } resident_authored_quests;
    std::uint32_t resident_quest_lease_serial{};
    constexpr std::size_t resident_authored_quest_source_limit = 1024;
    constexpr std::size_t resident_authored_quest_row_limit = 256;
    constexpr std::size_t resident_authored_quest_renewal_batch = 32;
    constexpr auto resident_authored_quest_sampling = std::chrono::milliseconds(500);
    constexpr auto resident_authored_quest_lease = std::chrono::milliseconds(2500);
    DropProjection drop_projection{};
    U::FWeakObjectPtr drop_settled_actor{};
    Clock::time_point drop_settles_at{};
    constexpr auto drop_lease = std::chrono::milliseconds(1800);
    constexpr auto quest_placement_lease = std::chrono::milliseconds(2600);
    constexpr auto drop_settle = std::chrono::milliseconds(750);
    std::atomic<bool> installed{};
    std::array callbacks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID,
        Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};

    bool ready() { return U::IsInGameThreadRaw() && installed.load(std::memory_order_acquire); }

    bool local_player(U::UObject* controller, U::UObject* player)
    {
        auto* type = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
        return live(player) && type && player->IsA(type) && object(player, STR("PlayerController")) == controller;
    }

    bool connection(U::UObject* driver, U::UObject* player)
    {
        auto* type = find<U::UClass>(STR("/Script/Engine.NetConnection"));
        return live(player) && type && player->IsA(type) && object(player, STR("Driver")) == driver;
    }

    bool local_scope(const Scope& state)
    {
        auto* world = state.world.Get();
        auto* pawn = state.pawn.Get();
        auto* controller = state.controller.Get();
        auto* driver = state.driver.Get();
        if (!live(world) || !state.profile || world->GetPathName() != state.profile->world ||
            !exact(pawn, pawn_path) || !exact(controller, controller_path) || !live(driver) ||
            object(world, STR("NetDriver")) != driver || object(driver, STR("World")) != world ||
            !exact(object(world, STR("OwningGameInstance")), instance_path) ||
            static_cast<U::AActor*>(pawn)->GetWorld() != world || static_cast<U::AActor*>(controller)->GetWorld() != world ||
            object(pawn, STR("Controller")) != controller || object(controller, STR("Pawn")) != pawn ||
            !local_player(controller, object(controller, STR("Player"))) || role(pawn) != (state.host ? 3 : 2)) return false;
        auto* server_prop = field<U::FObjectProperty>(driver, STR("ServerConnection"));
        auto* server = read(server_prop, driver);
        return server_prop && (state.host ? !server && role(controller) == 3 : connection(driver, server));
    }

    bool same_pickup_seat(const Scope& state, const Scope& seat)
    {
        // The caller has already resolved the current seat. Match both parts
        // of each saved weak handle without repeating the object lookups.
        const auto same = [](const U::FWeakObjectPtr& a, const U::FWeakObjectPtr& b) {
            return a.ObjectIndex == b.ObjectIndex && a.ObjectSerialNumber == b.ObjectSerialNumber;
        };
        return state.host == seat.host && same(state.world, seat.world) && same(state.pawn, seat.pawn) &&
            same(state.controller, seat.controller) && same(state.driver, seat.driver);
    }

    Scope* select_source(std::string_view source, bool authored_only = false)
    {
        if (source == "crossroads-old-pipe" && !(env("SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY") &&
            env("SILVERFISH_COOP_NATIVE_FIXTURES") && env("SILVERFISH_COOP_HEADLESS"))) return nullptr;
        const auto match = std::ranges::find_if(profiles, [&source](const Profile& profile) { return profile.source == source; });
        if (match != profiles.end()) return &scopes[static_cast<std::size_t>(match - profiles.begin())];
        if (authored_only) return nullptr;
        const auto loose = loose_sources.find(source);
        return loose == loose_sources.end() ? nullptr : &loose->second.scope;
    }

    Scope* select_source(const Lua& lua)
    {
        return lua.is_string() ? select_source(lua.get_string()) : nullptr;
    }

    bool stock_ammo_matches(U::UObject* actor, const Profile& profile)
    {
        const auto& ammo = *profile.stock_ammo;
        auto* handle_type = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* handle = field<U::FStructProperty>(actor, STR("AmmoType"));
        auto* caliber = field<U::FByteProperty>(actor, STR("Caliber"));
        auto* table = field<U::FObjectProperty>(handle_type, STR("DataTable"));
        auto* name = field<U::FNameProperty>(handle_type, STR("RowName"));
        auto* expected_table = find<U::UObject>(STR("/Game/Classes/Libraries/DataTables/AmmoTypes_DT.AmmoTypes_DT"));
        auto* weight = field<U::FDoubleProperty>(actor, STR("Weight"));
        auto* value = field<U::FIntProperty>(actor, STR("Value"));
        const U::FName expected{ammo.row, U::FNAME_Find};
        if (!actor->HasAnyFlags(U::RF_WasLoaded) || actor->GetClassPrivate() != find<U::UClass>(ammo.item) ||
            !handle_type || !handle || handle->GetStruct().Get() != handle_type ||
            !caliber || caliber->GetPropertyValueInContainer(actor) != ammo.caliber ||
            !table || !name || !expected_table || expected.IsNone() || !weight || !value ||
            std::abs(weight->GetPropertyValueInContainer(actor) - profile.stack_weight) > 1e-9 ||
            !std::isfinite(weight->GetPropertyValueInContainer(actor)) ||
            value->GetPropertyValueInContainer(actor) != profile.stack_value) return false;
        const auto* row = handle->ContainerPtrToValuePtr<void>(actor);
        return read(table, row) == expected_table && name->GetPropertyValueInContainer(row) == expected;
    }

    const char* stock_bandage_fault(U::UObject* actor, const Profile& profile)
    {
        auto* type = find<U::UClass>(STR("/Game/Classes/Items/Item_Bandage.Item_Bandage_C"));
        if (!type || actor->GetClassPrivate() != type || !actor->HasAnyFlags(U::RF_WasLoaded))
            return "authored_pickup_stock_bandage_identity_unqualified";
        auto* defaults = type->GetClassDefaultObject().Get();
        constexpr auto destroyed = static_cast<U::EObjectFlags>(U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        if (!defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            defaults->HasAnyFlags(destroyed) || defaults->IsUnreachable())
            return "authored_pickup_stock_bandage_defaults_unqualified";
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        if (!mode || mode->GetPropertyValueInContainer(actor) != 2 || mode->GetPropertyValueInContainer(defaults) != 2 ||
            !boolean(actor, STR("DespawnIfPlayerOwns"), false) || !boolean(actor, STR("bReplicates"), false))
            return "authored_pickup_stock_bandage_persistence_unqualified";
        auto* units = field<U::FIntProperty>(actor, STR("Ammo"));
        auto* weight = field<U::FDoubleProperty>(actor, STR("Weight"));
        auto* value = field<U::FIntProperty>(actor, STR("Value"));
        const auto stock_weight = [&](U::UObject* item) {
            return std::abs(weight->GetPropertyValueInContainer(item) - profile.stack_weight) <= 1e-9;
        };
        if (!units || units->GetPropertyValueInContainer(defaults) != 1 || !weight ||
            !stock_weight(actor) || !stock_weight(defaults) || !value ||
            value->GetPropertyValueInContainer(actor) != profile.stack_value ||
            value->GetPropertyValueInContainer(defaults) != profile.stack_value)
            return "authored_pickup_stock_bandage_payload_unqualified";
        auto* picked_up = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        if (!picked_up || picked_up->GetSize() != sizeof(U::FMulticastScriptDelegate) ||
            picked_up->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor)->IsBound())
            return "authored_pickup_stock_bandage_delegate_unqualified";
        return nullptr;
    }

    int loose_cash_value(U::UObject* actor)
    {
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        if (!mode || mode->GetArrayDim() != 1 ||
            mode->GetPropertyValueInContainer(actor) != 2 || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !boolean(actor, STR("bReplicates"), false)) return 0;
        return silverfish::stock_cash::placed_value(actor);
    }

    bool drill_head_payload(U::UObject* actor)
    {
        auto* weight = field<U::FDoubleProperty>(actor, STR("Weight"));
        auto* value = field<U::FIntProperty>(actor, STR("Value"));
        auto* units = field<U::FIntProperty>(actor, STR("Ammo"));
        auto* effects = field<U::FArrayProperty>(actor, STR("PassiveEffects"));
        auto* name = effects ? U::CastField<U::FStrProperty>(effects->GetInner()) : nullptr;
        auto* pickup = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        if (!actor->HasAnyFlags(U::RF_WasLoaded) || !weight || weight->GetPropertyValueInContainer(actor) != 10.0 ||
            !value || value->GetPropertyValueInContainer(actor) != 32000 || !units || units->GetPropertyValueInContainer(actor) != 0 ||
            !name || !pickup || pickup->GetSize() != sizeof(U::FMulticastScriptDelegate) ||
            pickup->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor)->IsBound()) return false;
        U::FScriptArrayHelper passives(effects, effects->ContainerPtrToValuePtr<void>(actor));
        if (passives.Num() != 1) return false;
        const auto passive = name->GetPropertyValue(passives.GetRawPtr(0));
        return passive.Len() == 14 && std::wstring_view{*passive} == STR("EatherAffinity");
    }

    bool lab_blank_tape_payload(U::UObject* actor)
    {
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        auto* units = field<U::FIntProperty>(actor, STR("Ammo"));
        auto* weight = field<U::FDoubleProperty>(actor, STR("Weight"));
        auto* value = field<U::FIntProperty>(actor, STR("Value"));
        auto* handle = field<U::FStructProperty>(actor, STR("TableRowName"));
        auto* handle_type = find<U::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table = field<U::FObjectProperty>(handle_type, STR("DataTable"));
        auto* row = field<U::FNameProperty>(handle_type, STR("RowName"));
        auto* stock_table = find<U::UObject>(STR("/Game/Classes/Libraries/DataTables/DataTapes_DT.DataTapes_DT"));
        const U::FName blank{STR("EmptyTape"), U::FNAME_Find};
        auto* pickup = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        if (!actor->HasAnyFlags(U::RF_WasLoaded) || !mode || mode->GetPropertyValueInContainer(actor) != 2 ||
            !boolean(actor, STR("DespawnIfPlayerOwns"), false) || !boolean(actor, STR("bReplicates"), false) ||
            !units || units->GetPropertyValueInContainer(actor) != 0 || !weight ||
            !(std::abs(weight->GetPropertyValueInContainer(actor) - 0.3) <= 1e-9) ||
            !value || value->GetPropertyValueInContainer(actor) != 30 ||
            !handle_type || !handle || handle->GetStruct().Get() != handle_type ||
            !table || !row || !stock_table || blank.IsNone() || !pickup ||
            pickup->GetSize() != sizeof(U::FMulticastScriptDelegate) ||
            pickup->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor)->IsBound()) return false;
        const auto* payload = handle->ContainerPtrToValuePtr<void>(actor);
        return read(table, payload) == stock_table && row->GetPropertyValueInContainer(payload) == blank;
    }

    U::FByteProperty* loose_respawn_mode(U::UObject* actor)
    {
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        return mode && mode->GetPropertyValueInContainer(actor) <= 2 ? mode : nullptr;
    }

    bool carryable_placed_item(U::UObject* actor)
    {
        return actor && actor->HasAnyFlags(U::RF_WasLoaded) && boolean(actor, STR("Physics"), true)
            && boolean(actor, STR("bNetLoadOnClient"), true);
    }

    bool remotely_hidden_loose(U::UObject* actor)
    {
        return role(actor) == 1 && carryable_placed_item(actor)
            && boolean(actor, STR("bReplicateMovement"), true) && boolean(actor, STR("bHidden"), true);
    }

    const U::FMulticastScriptDelegate* pickup_delegate(U::UObject* actor)
    {
        auto* property = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        return property && property->GetSize() == sizeof(U::FMulticastScriptDelegate)
            ? property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor) : nullptr;
    }

    const char* generic_payload_fault(U::UObject* actor, bool cash, bool allow_pickup_listener = false)
    {
        auto* base = find<U::UClass>(base_class);
        if (!base || !actor->IsA(base) || !actor->HasAnyFlags(U::RF_WasLoaded)) return "not_placed_stock_item";
        if (!boolean(actor, STR("bReplicates"), false) &&
            (cash || !carryable_placed_item(actor) || !boolean(actor, STR("bReplicateMovement"), true)))
            return "replicated_item";
        auto* held = field<U::FBoolProperty>(actor, STR("HeldByPlayer"));
        if ((held && held->GetPropertyValueInContainer(actor)) || exact(object(actor, STR("Owner")), pawn_path))
            return "held_item";
        auto* item_type = field<U::FByteProperty>(actor, STR("ItemType"));
        if (!item_type || item_type->GetPropertyValueInContainer(actor) > 11 || !loose_respawn_mode(actor))
            return "unqualified_item_type_or_respawn";
        const auto* pickup = pickup_delegate(actor);
        if (!pickup || (!allow_pickup_listener && pickup->IsBound()))
            return "custom_pickup_delegate";
        auto* type = actor->GetClassPrivate();
        if (type->GetFunctionByNameInChain(U::FName{STR("SendInteractionToActor")}) !=
                find<U::UFunction>(cash ? money_interact : interact_path)
            || type->GetFunctionByNameInChain(U::FName{STR("ResolveSaveMode")}) != find<U::UFunction>(resolve_save_mode)
            || (!cash && type->GetFunctionByNameInChain(U::FName{STR("PutInInventory")}) !=
                find<U::UFunction>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:PutInInventory"))))
            return "custom_pickup_function";
        return cash && loose_cash_value(actor) <= 0 ? "unqualified_stock_cash" : nullptr;
    }

    bool in_loose_level(U::AActor* actor, U::UObject* world)
    {
        if (!live(actor) || !live(world)) return false;
        if (actor->GetLevel() == object(world, STR("PersistentLevel"))) return actor->GetWorld() == world;
        return silverfish::native_zone::visible_actor_level(actor, static_cast<U::UWorld*>(world));
    }

    // Stream instances may use a different package leaf and World export name.
    // Keep the owning campaign in the claim key so the same sublevel can be reused in another map.
    std::string_view loose_actor_path(std::string_view source, std::string_view world)
    {
        constexpr std::string_view level_marker{":PersistentLevel."};
        if (source.size() > 568) return {};
        const auto separator = source.find('|');
        const auto path = separator == source.npos ? source : source.substr(separator + 1);
        const auto level = path.find(level_marker);
        const auto owner = path.substr(0, level);
        const auto dot = owner.find('.');
        if (level == path.npos || dot == owner.npos || path.size() > 384) return {};
        const auto token = [](std::string_view value, bool actor = false) {
            return !value.empty() && std::ranges::all_of(value, [actor](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '_' || (actor && c == '-');
            });
        };
        if (!token(path.substr(level + level_marker.size()), true)) return {};
        if (separator == source.npos) return owner == world ? path : std::string_view{};
        const auto map = world.substr(0, world.find('.'));
        const auto package = owner.substr(0, dot);
        return source.substr(0, separator) == map && package != map && silverfish::world_path::package(package) &&
            token(owner.substr(dot + 1)) ? path : std::string_view{};
    }

    std::string loose_source_key(RC::StringViewType path, RC::StringViewType world, bool streamed)
    {
        std::string source;
        if (streamed) source = RC::to_utf8_string(world.substr(0, world.find(STR('.')))) + '|';
        source += RC::to_utf8_string(path);
        return source;
    }

    const char* source_fault(U::UObject* actor, U::UObject* world, const Profile& profile, bool require_placement = true)
    {
        if (!exact(actor, profile.item_class) || actor->GetPathName() != profile.actor ||
            !boolean(actor, STR("bActorIsBeingDestroyed"), false)) return "authored_pickup_stock_actor_identity_unqualified";
        if (profile.discovered)
        {
            auto* item = static_cast<U::AActor*>(actor);
            return in_loose_level(item, world)
                && !generic_payload_fault(actor, profile.stock_cash) ? nullptr : "loose_pickup_stock_actor_changed";
        }
        if (!boolean(actor, STR("Physics"), profile.physics)) return "authored_pickup_stock_physics_unqualified";
        if (!boolean(actor, STR("Stacks"), profile.stock_cash || profile.stack_units.has_value()))
            return "authored_pickup_stock_stacking_unqualified";
        if (profile.stack_units)
        {
            auto* count = field<U::FIntProperty>(actor, STR("Ammo"));
            if (!count || count->GetPropertyValueInContainer(actor) != *profile.stack_units)
                return "authored_pickup_stock_amount_unqualified";
        }
        auto* item = static_cast<U::AActor*>(actor);
        auto* category = field<U::FByteProperty>(actor, STR("ItemType"));
        if (item->GetWorld() != world || item->GetLevel() != object(world, STR("PersistentLevel")))
            return "authored_pickup_stock_world_unqualified";
        if (!category || category->GetPropertyValueInContainer(actor) != profile.item_type)
            return "authored_pickup_stock_category_unqualified";
        if (profile.source == drill_head_source && !drill_head_payload(actor))
            return "authored_pickup_stock_drill_head_payload_unqualified";
        if (profile.source == lab_blank_tape_source && !lab_blank_tape_payload(actor))
            return "authored_pickup_stock_lab_blank_tape_payload_unqualified";
        if (profile.source == crossroads_lockpick_source)
        {
            auto* weight = field<U::FDoubleProperty>(actor, STR("Weight"));
            auto* value = field<U::FIntProperty>(actor, STR("Value"));
            if (!actor->HasAnyFlags(U::RF_WasLoaded) || !weight || !value ||
                !(std::abs(weight->GetPropertyValueInContainer(actor) - profile.stack_weight) <= 1e-9) ||
                value->GetPropertyValueInContainer(actor) != profile.stack_value)
                return "authored_pickup_stock_lockpick_payload_unqualified";
        }
        if (profile.stock_ammo && !stock_ammo_matches(actor, profile))
            return "authored_pickup_stock_ammo_profile_unqualified";
        if (const auto* fault = profile.stock_bandage ? stock_bandage_fault(actor, profile) : nullptr) return fault;
        if (profile.stock_cash && !loose_cash_value(actor)) return "authored_pickup_stock_cash_profile_unqualified";
        // Physics-enabled items can settle below their authored placement under vanilla simulation.
        // A claimed item may fall when collision is disabled. Its exact scoped object stays hidden.
        // The stock randomizer chooses the Dead Drop transform on each map load.
        if (profile.dead_drop || (profile.physics && !require_placement)) return nullptr;
        auto position = item->K2_GetActorLocation();
        const auto dx = position.GetX() - profile.x;
        const auto dy = position.GetY() - profile.y;
        const auto dz = position.GetZ() - profile.z;
        const auto horizontal = dx * dx + dy * dy;
        const bool located = profile.physics ?
            horizontal <= 75.0 * 75.0 && dz >= -100.0 && dz <= 12.0 :
            horizontal + dz * dz <= 25.0;
        return located ? nullptr : "authored_pickup_stock_placement_unqualified";
    }

    bool exact_source(U::UObject* actor, U::UObject* world, const Profile& profile, bool require_placement = true)
    {
        return source_fault(actor, world, profile, require_placement) == nullptr;
    }

    U::UObject* source_box(U::UObject* actor)
    {
        auto* value = object(actor, STR("Box"));
        return exact(value, STR("/Script/Engine.BoxComponent")) && value->GetOuterPrivate() == actor &&
            value == object(actor, STR("RootComponent")) ? value : nullptr;
    }

    std::optional<U::FName> quest_placement_id(U::UObject* actor)
    {
        if (!quest_placement_enabled()) return {};
        static U::FWeakObjectPtr container_ref, transform_ref;
        auto* container = static_cast<U::UClass*>(container_ref.Get());
        if (!container)
        {
            container = find<U::UClass>(quest_container_class);
            if (container) container_ref = container;
        }
        if (!container || !actor->IsA(container)) return {};
        auto* quest = field<U::FNameProperty>(actor, STR("Quest_ID"));
        auto* original = field<U::FStructProperty>(actor, STR("OriginalTrans"));
        if (!quest || !original) return {};
        auto* transform = static_cast<U::UScriptStruct*>(transform_ref.Get());
        if (!transform)
        {
            transform = find<U::UScriptStruct>(STR("/Script/CoreUObject.Transform"));
            if (transform) transform_ref = transform;
        }
        if (!transform || original->GetStruct().Get() != transform || !field<U::FBoolProperty>(actor, STR("Stacks")) ||
            !boolean(actor, STR("bReplicates"), false) || !boolean(actor, STR("Physics"), false)) return {};
        const auto id = quest->GetPropertyValueInContainer(actor);
        if (id.IsNone()) return {};
        const auto name = id.ToString();
        return silverfish::content_paths::quest_id(RC::StringViewType{name}) ? std::optional{id} : std::nullopt;
    }

    bool quest_placement_identity(const Scope& scope)
    {
        auto* actor = static_cast<U::AActor*>(scope.actor.Get());
        auto* world = scope.world.Get();
        if (!live(actor) || !live(world) || !scope.profile || scope.profile->quest_id.empty() ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || !boolean(actor, STR("bActorIsBeingDestroyed"), false) ||
            !in_loose_level(actor, world) ||
            !live(scope.box.Get()) || source_box(actor) != scope.box.Get() ||
            actor->GetPathName() != scope.profile->actor) return false;
        auto* type = actor->GetClassPrivate();
        if (!type || type->GetPathName() != scope.profile->item_class) return false;
        const auto id = quest_placement_id(actor);
        return id && RC::to_utf8_string(id->ToString()) == scope.profile->quest_id;
    }

    const Profile* dead_drop_in_world(U::UObject* world)
    {
        if (!live(world)) return nullptr;
        const auto path = world->GetPathName();
        const auto match = std::ranges::find_if(profiles, [&](const auto& profile) {
            return profile.dead_drop && path == profile.world;
        });
        return match == profiles.end() ? nullptr : &*match;
    }

    const char* placed_drop_fault(U::UObject* actor, U::UObject* world, const Profile& profile)
    {
        if (!live(actor)) return "actor_not_live";
        if (actor->GetClassPrivate()->GetPathName() != profile.item_class || actor->GetPathName() != profile.actor)
            return "actor_identity";
        if (!actor->HasAnyFlags(U::RF_WasLoaded)) return "actor_not_loaded";
        if (!boolean(actor, STR("bActorIsBeingDestroyed"), false)) return "actor_being_destroyed";
        if (!live(world) || world->GetPathName() != profile.world) return "world_identity";
        auto* item = static_cast<U::AActor*>(actor);
        if (item->GetWorld() != world || item->GetLevel() != object(world, STR("PersistentLevel"))) return "persistent_level";
        return nullptr;
    }

    const char* drop_identity_fault(U::UObject* actor, U::UObject* world, const Profile& profile)
    {
        if (const auto* fault = placed_drop_fault(actor, world, profile)) return fault;
        if (!boolean(actor, STR("bReplicates"), false)) return "replication";
        if (!boolean(actor, STR("Stacks"), false)) return "stacking";
        if (!source_box(actor)) return "root_box";
        auto* quest = field<U::FNameProperty>(actor, STR("Quest_ID"));
        const U::FName key{profile.dead_drop, U::FNAME_Find};
        if (!quest || key.IsNone() || quest->GetPropertyValueInContainer(actor) != key) return "quest_id";
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        if (!mode || mode->GetPropertyValueInContainer(actor) != 0) return "respawn_mode";
        if (!boolean(actor, STR("DespawnIfPlayerOwns"), true)) return "owned_despawn";
        if (!boolean(actor, STR("Physics"), false)) return "physics";
        return nullptr;
    }

    bool dead_drop_identity(const Scope& state)
    {
        return state.profile && !drop_identity_fault(state.actor.Get(), state.world.Get(), *state.profile);
    }

    U::FName dead_drop_pickup_flag(const Profile& profile)
    {
        return U::FName{(RC::StringType{STR("SilverfishCoop_Collected_")} + profile.dead_drop).c_str(), U::FNAME_Add};
    }

    const Profile* qualified_drop_profile(U::UWorld* world, U::UObject* actor)
    {
        if (!live(actor)) return nullptr;
        const auto* profile = dead_drop_in_world(world);
        return profile && !drop_identity_fault(actor, world, *profile) ? profile : nullptr;
    }

    bool exact_drop_source(const Profile& profile, std::string_view source, std::string_view class_path)
    {
        return RC::to_generic_string(source) == profile.actor && RC::to_generic_string(class_path) == profile.item_class;
    }

    bool finite_drop_pose(const DropPose& pose)
    {
        for (std::size_t axis = 0; axis < pose.size(); ++axis)
        {
            const double limit = axis < 3 ? 1e7 : axis < 6 ? 360.0 : 100.0;
            if (!std::isfinite(pose[axis]) || std::abs(pose[axis]) > limit || (axis >= 6 && pose[axis] == 0))
                return false;
        }
        return true;
    }

    bool valid_drop_pose(const DropPose& pose)
    {
        return finite_drop_pose(pose) &&
            (std::abs(pose[0]) > 1.0 || std::abs(pose[1]) > 1.0 || std::abs(pose[2] - 9999.0) > 1.0);
    }

    DropPose read_drop_pose(U::AActor* actor)
    {
        const auto point = actor->K2_GetActorLocation();
        const auto angle = actor->K2_GetActorRotation();
        const auto scale = actor->GetActorScale3D();
        return {point.X(), point.Y(), point.Z(), angle.GetPitch(), angle.GetYaw(), angle.GetRoll(),
            scale.X(), scale.Y(), scale.Z()};
    }

    bool same_placement_pose(const DropPose& actual, const DropPose& expected)
    {
        if (!finite_drop_pose(actual) || !finite_drop_pose(expected)) return false;
        for (std::size_t axis = 0; axis < actual.size(); ++axis)
        {
            const double delta = actual[axis] - expected[axis];
            const double difference = axis >= 3 && axis < 6 ? std::remainder(delta, 360.0) : delta;
            if (std::abs(difference) > (axis < 6 ? .1 : .005)) return false;
        }
        return true;
    }

    bool same_drop_pose(const DropPose& actual, const DropPose& expected)
    {
        return valid_drop_pose(actual) && valid_drop_pose(expected) && same_placement_pose(actual, expected);
    }

    bool set_quest_placement_pose(U::AActor* actor, const DropPose& pose)
    {
        if (same_placement_pose(read_drop_pose(actor), pose)) return true;
        const U::FWeakObjectPtr witness{actor};
        if (!silverfish::native_actor_pose::set_location_rotation(
            actor, {pose[0], pose[1], pose[2]}, {pose[3], pose[4], pose[5]}) || witness.Get() != actor) return false;
        actor->SetActorScale3D(U::FVector{pose[6], pose[7], pose[8]});
        return witness.Get() == actor && same_placement_pose(read_drop_pose(actor), pose);
    }

    bool hidden_drop(U::AActor* actor)
    {
        return boolean(actor, STR("bHidden"), true);
    }

    bool present_drop(const Scope& state)
    {
        auto* actor = static_cast<U::AActor*>(state.actor.Get());
        return dead_drop_identity(state) && state.box.Get() == source_box(actor) &&
            exact_source(actor, state.world.Get(), *state.profile) &&
            boolean(actor, STR("bHidden"), false) && actor->GetActorEnableCollision();
    }

    bool drop_gate(const Scope& state)
    {
        if (!state.profile || !state.profile->dead_drop) return true;
        if (!local_scope(state)) return false;
        if (state.host)
        {
            auto* save = object(object(state.world.Get(), STR("OwningGameInstance")), STR("SaveSlot_Ref"));
            auto* actor = state.actor.Get();
            return env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") && actor &&
                drop_settled_actor.Get() == actor && Clock::now() >= drop_settles_at &&
                object(state.pawn.Get(), STR("Save")) == save &&
                silverfish::native_quest_rewards::active_dead_drop(save, actor);
        }
        const auto& bound = drop_projection.scope;
        return Clock::now() < drop_projection.expires && state.actor.Get() == bound.actor.Get() &&
            state.world.Get() == bound.world.Get() && state.pawn.Get() == bound.pawn.Get() &&
            state.controller.Get() == bound.controller.Get() && state.driver.Get() == bound.driver.Get();
    }

    bool networked_placement_world(U::UObject* world)
    {
        auto* driver = object(world, STR("NetDriver"));
        auto* field_server = field<U::FObjectProperty>(driver, STR("ServerConnection"));
        auto* server = read(field_server, driver);
        return live(driver) && object(driver, STR("World")) == world &&
            exact(object(world, STR("OwningGameInstance")), instance_path) &&
            field_server && (server ? connection(driver, server) : env("SILVERFISH_COOP_NATIVE_GUEST_SAVE"));
    }

    bool drop_fence(U::UObject* actor)
    {
        auto* type = live(actor) ? actor->GetClassPrivate() : nullptr;
        if (!type) return false;
        constexpr auto count = std::ranges::count_if(profiles, [](const Profile& profile) { return profile.dead_drop != nullptr; });
        static const auto classes = [] {
            std::array<std::pair<U::FName, const Profile*>, count> result{};
            std::size_t index = 0;
            for (const auto& profile : profiles)
            {
                if (!profile.dead_drop) continue;
                const RC::StringViewType path{profile.item_class};
                const auto name = path.substr(path.find_last_of(STR('.')) + 1);
                result[index++] = {U::FName{name.data(), U::FNAME_Add}, &profile};
            }
            return result;
        }();
        const auto match = std::ranges::find(classes, type->GetFName(), [](const auto& entry) { return entry.first; });
        if (match == classes.end() || type->GetPathName() != match->second->item_class) return false;
        auto* world = static_cast<U::AActor*>(actor)->GetWorld();
        if (placed_drop_fault(actor, world, *match->second)) return false;
        return networked_placement_world(world);
    }

    bool authored_path(std::basic_string_view<U::TCHAR> path);

    U::UObject* quest_placement_fence(U::UObject* source)
    {
        if (!live(source) || !source->HasAnyFlags(U::RF_WasLoaded) || !quest_placement_id(source)) return nullptr;
        auto* actor = static_cast<U::AActor*>(source);
        U::UObject* world = actor->GetWorld();
        if (auto* active = loose_world.Get(); active != world && in_loose_level(actor, active)) world = active;
        if (!in_loose_level(actor, world) ||
            !boolean(actor, STR("bActorIsBeingDestroyed"), false) || !networked_placement_world(world) ||
            authored_path(actor->GetPathName()) || !source_box(actor)) return nullptr;
        return generic_payload_fault(actor, false) ? nullptr : world;
    }

    bool settle_drop_projection()
    {
        drop_projection.expires = {};
        auto* actor = static_cast<U::AActor*>(drop_projection.scope.actor.Get());
        auto* world = drop_projection.scope.world.Get();
        const auto* profile = drop_projection.scope.profile;
        if (profile) scopes[profile - profiles.data()].observed = {};
        if (profile && !placed_drop_fault(actor, world, *profile))
        {
            actor->SetActorHiddenInGame(true);
            U::FHitResult ignored{};
            actor->K2_SetActorLocation(U::FVector{0.0, 0.0, 9999.0}, false, ignored, true);
            if (!hidden_drop(actor)) return false;
        }
        drop_projection = {};
        return true;
    }

    Scope* loose_actor_scope(U::UObject* actor);

    Scope* actor_scope(U::UObject* actor)
    {
        if (!actor) return nullptr;
        const auto match = std::ranges::find_if(scopes, [actor](const Scope& scope) { return scope.actor.Get() == actor; });
        if (match == scopes.end()) return loose_actor_scope(actor);
        if (!local_scope(*match)) return nullptr;
        if ((match->profile->stacked_supply() || match->profile->stock_cash || match->profile->dead_drop) &&
            (!exact_source(actor, match->world.Get(), *match->profile, !match->claimed) ||
             source_box(actor) != match->box.Get())) return nullptr;
        return &*match;
    }

    bool in_range(U::UObject* pawn, U::UObject* source)
    {
        auto player = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        auto item = static_cast<U::AActor*>(source)->K2_GetActorLocation();
        const auto dx = player.GetX() - item.GetX();
        const auto dy = player.GetY() - item.GetY();
        const auto dz = player.GetZ() - item.GetZ();
        const auto squared = dx * dx + dy * dy + dz * dz;
        return std::isfinite(squared) && squared <= maximum_range_squared;
    }

    U::UFunction* interaction(bool cash = false)
    {
        auto* function = find<U::UFunction>(cash ? money_interact : interact_path);
        auto* passed_player = parameter<U::FObjectProperty>(function, STR("Player"), 0);
        auto* hit = parameter<U::FObjectProperty>(function, STR("HitComponent"), sizeof(void*));
        if (!function || function->GetOuterPrivate() != find<U::UClass>(cash ? money_base : base_class) || function->GetNumParms() != 2 ||
            function->GetParmsSize() != 2 * sizeof(void*) || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !passed_player || passed_player->GetPropertyClass().Get() != find<U::UClass>(pawn_path) ||
            !hit || hit->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.SceneComponent"))) return nullptr;
        return function;
    }

    bool quest_placement_active(const Scope& scope)
    {
        if (scope.profile->quest_id.empty()) return true;
        if (loose_hidden.contains(scope.profile->source) || !quest_placement_identity(scope)) return false;
        if (scope.host)
        {
            auto* save = object(object(scope.world.Get(), STR("OwningGameInstance")), STR("SaveSlot_Ref"));
            return live(save) && object(scope.pawn.Get(), STR("Save")) == save &&
                valid_drop_pose(read_drop_pose(static_cast<U::AActor*>(scope.actor.Get()))) &&
                silverfish::native_quest_rewards::active_dead_drop(save, scope.actor.Get());
        }
        const auto found = loose_sources.find(scope.profile->source);
        const auto* view = found != loose_sources.end() && found->second.quest_view ? &*found->second.quest_view : nullptr;
        return view && view->applied && Clock::now() < view->expires &&
            same_placement_pose(read_drop_pose(static_cast<U::AActor*>(scope.actor.Get())), *view->applied);
    }

    bool available_source(const Scope& scope)
    {
        auto* actor = scope.actor.Get();
        return drop_gate(scope) && quest_placement_active(scope) &&
            (!scope.profile->dead_drop || present_drop(scope)) && exact_source(actor, scope.world.Get(), *scope.profile) &&
            source_box(actor) == scope.box.Get() && static_cast<U::AActor*>(actor)->GetActorEnableCollision() &&
            boolean(actor, STR("bHidden"), false);
    }

    bool available(const Scope& scope)
    {
        return !scope.claimed && local_scope(scope) && available_source(scope);
    }

    bool restore_loose_location(Scope& scope, U::AActor* actor)
    {
        if (!scope.hidden_at) return true;
        auto saved = *scope.hidden_at;
        auto current = actor->K2_GetActorLocation();
        const auto dx = current.GetX() - saved.GetX(), dy = current.GetY() - saved.GetY(), dz = current.GetZ() - saved.GetZ();
        U::FHitResult ignored{};
        if (dx * dx + dy * dy + dz * dz > 1.0 && !actor->K2_SetActorLocation(saved, false, ignored, true))
            return false;
        scope.hidden_at.reset();
        return true;
    }

    std::optional<bool> loose_simulating(const Scope& scope)
    {
        static auto* query = find<U::UFunction>(STR("/Script/Engine.SceneComponent:IsAnySimulatingPhysics"));
        static auto* result = field<U::FBoolProperty>(query, STR("ReturnValue"));
        auto* box = scope.box.Get();
        if (!live(box) || !result || query->GetNumParms() != 1 || query->GetParmsSize() != 1 ||
            result->GetOffset_Internal() != 0 || !result->HasAnyPropertyFlags(U::CPF_ReturnParm) ||
            !query->HasAnyFunctionFlags(U::FUNC_Native)) return {};
        std::uint8_t value{};
        box->ProcessEvent(query, &value);
        return result->GetPropertyValueInContainer(&value);
    }

    bool set_loose_simulation(Scope& scope, bool simulate)
    {
        static auto* function = find<U::UFunction>(STR("/Script/Engine.PrimitiveComponent:SetSimulatePhysics"));
        static auto* enabled = parameter<U::FBoolProperty>(function, STR("bSimulate"), 0);
        auto* box = scope.box.Get();
        if (!live(box) || !enabled || function->GetNumParms() != 1 || function->GetParmsSize() != 1 ||
            !function->HasAnyFunctionFlags(U::FUNC_Native)) return false;
        std::uint8_t value{};
        enabled->SetPropertyValueInContainer(&value, simulate);
        box->ProcessEvent(function, &value);
        return loose_simulating(scope) == simulate;
    }

    bool set_visibility(Scope& scope, bool claimed)
    {
        auto* actor = static_cast<U::AActor*>(scope.actor.Get());
        if (!local_scope(scope) || (!scope.host && !scope.profile->quest_id.empty()) ||
            (scope.profile->dead_drop && (!scope.host || !claimed || !drop_gate(scope))) ||
            !exact_source(actor, scope.world.Get(), *scope.profile, !scope.claimed || !claimed))
            return false;
        if (claimed && !scope.claimed && scope.profile->discovered)
        {
            if (carryable_placed_item(actor))
            {
                const auto simulating = loose_simulating(scope);
                if (!simulating || (*simulating && !set_loose_simulation(scope, false))) return false;
                scope.restore_simulation = *simulating;
            }
            if (!scope.host || scope.restore_simulation) scope.hidden_at = actor->K2_GetActorLocation();
        }
        if (!claimed && !restore_loose_location(scope, actor)) return false;
        const bool hidden = claimed || scope.original_hidden;
        const bool collision = !claimed && scope.original_collision;
        actor->SetActorHiddenInGame(hidden);
        actor->SetActorEnableCollision(collision);
        if (actor->GetActorEnableCollision() != collision || !boolean(actor, STR("bHidden"), hidden)) return false;
        if (!claimed && scope.restore_simulation)
        {
            if (!set_loose_simulation(scope, true)) return false;
            scope.restore_simulation = false;
        }
        scope.claimed = claimed;
        if (claimed)
        {
            scope.observed = {};
            if (scope.host && scope.profile->discovered &&
                (scope.profile->source.contains('|') || !scope.profile->quest_id.empty()))
                loose_hidden.emplace(scope.profile->source);
        }
        return true;
    }

    using ResidentSource = silverfish::native_authored_pickup::ResidentSource;
    using silverfish::stock_activations::TemporaryActivations;
    struct ResidentPreview
    {
        U::FWeakObjectPtr world;
        Scope visibility;
        Clock::time_point expires;
    };
    std::array<std::optional<ResidentPreview>, 16> resident_previews;

    struct StreamedClaim
    {
        std::string class_path;
        std::unique_ptr<ResidentPreview> timed_visibility;
        bool permanent{};
    };

    struct ResidentStreamedClaims
    {
        U::FWeakObjectPtr world;
        std::map<std::string, StreamedClaim, std::less<>> retired;
    } resident_streamed_claims;
    constexpr std::size_t max_resident_streamed_claims = 4096;

    auto preview_for(U::UWorld* world, U::UObject* actor)
    {
        return std::ranges::find_if(resident_previews, [&](const auto& item) {
            return item && item->world.Get() == world && item->visibility.actor.Get() == actor;
        });
    }

    int resident_respawn_mode(U::UObject* item)
    {
        auto* mode = loose_respawn_mode(item);
        return mode ? mode->GetPropertyValueInContainer(item) : -1;
    }

    bool authored_scripted_path(std::basic_string_view<U::TCHAR> path);
    struct PickupListener;
    const PickupListener* pickup_listener(U::UObject* actor);

    std::optional<U::FName> resident_authored_quest_id(U::UWorld* world, U::UObject* item, bool visible_level = true)
    {
        if (!live(world) || !live(item)) return {};
        const auto quest = quest_placement_id(item);
        if (!quest || !item->HasAnyFlags(U::RF_WasLoaded) ||
            !boolean(item, STR("bActorIsBeingDestroyed"), false) ||
            !boolean(item, STR("bNetLoadOnClient"), true) || !source_box(item) ||
            authored_scripted_path(item->GetPathName()) || authored_path(item->GetPathName())) return {};
        if (generic_payload_fault(item, false)) return {};
        auto* actor = static_cast<U::AActor*>(item);
        auto* level = actor->GetLevel();
        if (!live(level) || item->GetOuterPrivate() != level) return {};
        if (level == object(world, STR("PersistentLevel")))
        {
            if (actor->GetWorld() != world) return {};
        }
        else
        {
            // An active item objective is single-claim even when the stock actor
            // normally resets with its level. Timed respawns use separate accounting.
            const auto mode = resident_respawn_mode(item);
            if ((mode != 0 && mode != 2) || !(visible_level
                    ? silverfish::native_zone::visible_actor_level(actor, world)
                    : silverfish::native_zone::loaded_actor_level(actor, world))) return {};
        }
        auto* type = field<U::FByteProperty>(item, STR("ItemType"));
        if (!type) return {};
        const auto category = type->GetPropertyValueInContainer(item);
        return category <= 1 || (category >= 6 && category <= 11) ? quest : std::nullopt;
    }

    bool resident_placement(U::UWorld* world, U::UObject* item, bool visible_level = true)
    {
        if (resident_quest_placement.seat.world.Get() == world &&
            resident_quest_placement.seat.actor.Get() == item && qualified_drop_profile(world, item)) return true;
        auto* base = find<U::UClass>(base_class);
        if (!live(world) || !live(item) || !base || !item->IsA(base) ||
            !boolean(item, STR("bActorIsBeingDestroyed"), false) ||
            !boolean(item, STR("bNetLoadOnClient"), true) || !source_box(item) ||
            authored_scripted_path(item->GetPathName())) return false;
        auto* actor = static_cast<U::AActor*>(item);
        auto* level = actor->GetLevel();
        if (!live(level) || item->GetOuterPrivate() != level) return false;
        const bool streamed = level != object(world, STR("PersistentLevel"));
        if (streamed)
        {
            if (!item->HasAnyFlags(U::RF_WasLoaded) || !(visible_level
                    ? silverfish::native_zone::visible_actor_level(actor, world)
                    : silverfish::native_zone::loaded_actor_level(actor, world))) return false;
        }
        else if (actor->GetWorld() != world) return false;
        const bool cash = silverfish::stock_cash::is_family(item->GetClassPrivate());
        // Visibility still needs to reconcile after a listener retires or changes itself.
        // The input and commit paths independently qualify the live callback.
        if (generic_payload_fault(item, cash, !cash)) return false;
        const auto mode = resident_respawn_mode(item);
        auto* type = field<U::FByteProperty>(item, STR("ItemType"));
        auto* quest = field<U::FNameProperty>(item, STR("Quest_ID"));
        if (mode < 0 || !type || (streamed && cash && mode != 2)) return false;
        if (quest && !quest->GetPropertyValueInContainer(item).IsNone() && !pickup_listener(item))
            return resident_authored_quest_id(world, item, visible_level).has_value();
        if (streamed && mode == 0) return false;
        const auto category = type->GetPropertyValueInContainer(item);
        if (!cash && category >= 2 && category <= 5)
        {
            auto* klass = item->GetClassPrivate();
            const auto inherited = [&](const wchar_t* name, const wchar_t* path) {
                const auto* stock = find<U::UFunction>(path);
                return stock && klass->GetFunctionByNameInChain(U::FName{name}) == stock;
            };
            return inherited(STR("Try_AutoEquip"),
                STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:Try_AutoEquip")) &&
                inherited(STR("EquipToSlot"), STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:EquipToSlot"));
        }
        return cash || category <= 11;
    }

    bool resident_visible(U::UObject* item)
    {
        return boolean(item, STR("bHidden"), false) && static_cast<U::AActor*>(item)->GetActorEnableCollision();
    }

    bool resident_retired(U::UObject* item)
    {
        return boolean(item, STR("bHidden"), true) && !static_cast<U::AActor*>(item)->GetActorEnableCollision();
    }

    std::optional<ResidentSource> resident_binding(U::UWorld* world, U::UObject* item, bool visible_level = true)
    {
        if (!resident_placement(world, item, visible_level)) return {};
        const auto world_path = world->GetPathName();
        auto source = loose_source_key(item->GetPathName(), world_path,
            static_cast<U::AActor*>(item)->GetLevel() != object(world, STR("PersistentLevel")));
        auto class_path = RC::to_utf8_string(item->GetClassPrivate()->GetPathName());
        if (loose_actor_path(source, RC::to_utf8_string(world_path)).empty() ||
            !silverfish::content_paths::item_class(std::string_view{class_path})) return {};
        return ResidentSource{item, source_box(item), std::move(source), std::move(class_path)};
    }

    std::optional<ResidentSource> lookup_resident(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        if (!ready() || !U::UnrealInitializer::ShouldUseHashTables() || !live(world) ||
            !silverfish::content_paths::item_class(class_path)) return {};
        const auto path = loose_actor_path(source, RC::to_utf8_string(world->GetPathName()));
        if (path.empty()) return {};
        auto* actor = silverfish::native_zone::find_level_actor(world, path);
        auto binding = resident_binding(world, actor);
        if (!binding || binding->source != source || binding->class_path != class_path) return {};
        return binding;
    }

    bool restore_resident_visibility(ResidentPreview& saved, bool visible_level = true)
    {
        auto* world = U::Cast<U::UWorld>(saved.world.Get());
        auto* actor = U::Cast<U::AActor>(saved.visibility.actor.Get());
        if (!resident_placement(world, actor, visible_level) || source_box(actor) != saved.visibility.box.Get()) return false;
        if (!restore_loose_location(saved.visibility, actor) || saved.visibility.actor.Get() != actor) return false;
        actor->SetActorHiddenInGame(false);
        if (saved.visibility.actor.Get() != actor) return false;
        actor->SetActorEnableCollision(true);
        if (saved.visibility.actor.Get() != actor || !resident_visible(actor)) return false;
        if (saved.visibility.restore_simulation && !set_loose_simulation(saved.visibility, true)) return false;
        saved.visibility.restore_simulation = false;
        return true;
    }

    bool hide_resident_actor(U::UWorld* world, U::UObject* item, ResidentPreview& saved, bool visible_level = true)
    {
        if (!resident_placement(world, item, visible_level) || !resident_visible(item)) return false;
        auto* actor = static_cast<U::AActor*>(item);
        saved.world = world;
        saved.visibility.actor = actor;
        saved.visibility.box = source_box(item);
        if (carryable_placed_item(item))
        {
            const auto simulation = loose_simulating(saved.visibility);
            if (!simulation || saved.visibility.actor.Get() != actor) return false;
            if (*simulation)
            {
                saved.visibility.hidden_at = actor->K2_GetActorLocation();
                saved.visibility.restore_simulation = true;
                if (!set_loose_simulation(saved.visibility, false))
                {
                    (void)restore_resident_visibility(saved, visible_level);
                    return false;
                }
            }
        }
        if (saved.visibility.actor.Get() != actor) return false;
        actor->SetActorHiddenInGame(true);
        if (saved.visibility.actor.Get() != actor) return false;
        actor->SetActorEnableCollision(false);
        if (saved.visibility.actor.Get() == actor && resident_retired(actor)) return true;
        (void)restore_resident_visibility(saved, visible_level);
        return false;
    }

    bool retire_resident_actor(U::UWorld* world, U::UObject* item, bool visible_level = true)
    {
        if (!resident_placement(world, item, visible_level)) return false;
        auto pending = preview_for(world, item);
        if (!resident_retired(item))
        {
            ResidentPreview current;
            if (!hide_resident_actor(world, item, current, visible_level)) return false;
        }
        if (pending != resident_previews.end()) pending->reset();
        return true;
    }

    U::UObject* resident_quest_save(U::UWorld* world, U::UObject* pawn)
    {
        auto* save = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        return exact(save, save_path) && object(pawn, STR("Save")) == save ? save : nullptr;
    }

    bool resident_authored_quest_scope(U::UWorld* world, U::UObject* pawn, bool host)
    {
        const auto& state = resident_authored_quests;
        return world && state.seat.world.Get() == world && state.seat.pawn.Get() == pawn &&
            state.seat.host == host && local_scope(state.seat) && state.save.Get() &&
            state.save.Get() == resident_quest_save(world, pawn);
    }

    std::optional<U::FName> resident_quest_identity(U::UWorld* world, const ResidentAuthoredQuestActor& entry,
        bool visible_level = false)
    {
        auto* actor = entry.actor.Get();
        const auto quest = resident_authored_quest_id(world, actor, visible_level);
        if (!quest || source_box(actor) != entry.box.Get() || RC::to_utf8_string(quest->ToString()) != entry.quest ||
            RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()) != entry.class_path) return {};
        return quest;
    }

    bool hide_resident_authored_quest(U::UWorld* world, ResidentAuthoredQuestActor& entry)
    {
        if (!resident_quest_identity(world, entry)) return false;
        auto* actor = static_cast<U::AActor*>(entry.actor.Get());
        const U::FWeakObjectPtr witness{actor};
        entry.expires = {};
        entry.lease = 0;
        // Stock initialization can set these independently. Make the actor inert even after a partial projection.
        if (!hidden_drop(actor)) actor->SetActorHiddenInGame(true);
        if (witness.Get() != actor) return false;
        if (actor->GetActorEnableCollision()) actor->SetActorEnableCollision(false);
        if (witness.Get() != actor || !resident_retired(actor)) return false;
        if (auto pending = preview_for(world, actor); pending != resident_previews.end()) pending->reset();
        if (entry.projected && !set_quest_placement_pose(actor, entry.baseline)) return false;
        entry.projected = false;
        return true;
    }

    bool show_resident_authored_quest(U::UWorld* world, ResidentAuthoredQuestActor& entry, const DropPose& pose)
    {
        const auto witness = entry.actor;
        auto* actor = U::Cast<U::AActor>(witness.Get());
        if (!actor || !set_quest_placement_pose(actor, pose) || witness.Get() != actor) return false;
        if (!actor->GetActorEnableCollision()) actor->SetActorEnableCollision(true);
        if (witness.Get() != actor) return false;
        if (hidden_drop(actor)) actor->SetActorHiddenInGame(false);
        return witness.Get() == actor && resident_quest_identity(world, entry, true) && resident_visible(actor) &&
            same_placement_pose(read_drop_pose(actor), pose);
    }

    void clear_resident_authored_quests()
    {
        auto& state = resident_authored_quests;
        if (!state.seat.host)
        {
            auto* world = U::Cast<U::UWorld>(state.seat.world.Get());
            for (auto& [source, entry] : state.sources)
            {
                if (!hide_resident_authored_quest(world, entry)) continue;
                auto* actor = static_cast<U::AActor*>(entry.actor.Get());
                if (!actor) continue;
                if (actor->GetActorEnableCollision() != entry.original_collision)
                    actor->SetActorEnableCollision(entry.original_collision);
                if (entry.actor.Get() == actor && hidden_drop(actor) != entry.original_hidden)
                    actor->SetActorHiddenInGame(entry.original_hidden);
            }
        }
        state = {};
    }

    ResidentAuthoredQuestActor* bind_resident_authored_quest(U::UWorld* world, U::UObject* item)
    {
        auto& state = resident_authored_quests;
        const auto quest = resident_authored_quest_id(world, item, false);
        if (!quest) return nullptr;
        auto* actor = static_cast<U::AActor*>(item);
        const auto source = loose_source_key(item->GetPathName(), state.world_path,
            actor->GetLevel() != object(world, STR("PersistentLevel")));
        const auto class_path = RC::to_utf8_string(item->GetClassPrivate()->GetPathName());
        const auto quest_name = RC::to_utf8_string(quest->ToString());
        auto* box = source_box(item);
        if (loose_actor_path(source, RC::to_utf8_string(state.world_path)).empty() ||
            !silverfish::content_paths::item_class(std::string_view{class_path})) return nullptr;
        const auto existing = state.sources.find(source);
        if (existing != state.sources.end())
        {
            const auto& entry = existing->second;
            if (entry.class_path != class_path || entry.quest != quest_name) return nullptr;
            if (entry.actor.Get() == item) return entry.box.Get() == box ? &existing->second : nullptr;
            // A reload can replace a streamed level instance within the same visit.
            if (!source.contains('|') || resident_quest_identity(world, entry)) return nullptr;
        }
        else if (state.sources.size() >= resident_authored_quest_source_limit)
        {
            state.overflow = true;
            return nullptr;
        }
        const auto pose = read_drop_pose(actor);
        if (!finite_drop_pose(pose)) return nullptr;
        const auto claim = resident_streamed_claims.retired.find(source);
        const bool retired = (existing != state.sources.end() && existing->second.retired) ||
            (resident_streamed_claims.world.Get() == world && claim != resident_streamed_claims.retired.end() &&
                claim->second.class_path == class_path);
        auto& entry = state.sources.insert_or_assign(source, ResidentAuthoredQuestActor{item, box, class_path,
            quest_name, pose, {}, {}, hidden_drop(actor), actor->GetActorEnableCollision(), false, retired}).first->second;
        state.next_sample = {};
        return &entry;
    }

    bool active_resident_authored_quest(U::UWorld* world, const ResidentAuthoredQuestActor& entry)
    {
        auto* actor = U::Cast<U::AActor>(entry.actor.Get());
        if (entry.retired || !actor) return false;
        const auto quest = resident_quest_identity(world, entry, true);
        return quest && role(actor) == 3 && silverfish::native_stock_quest_journal::active_item_objective(
            resident_authored_quests.save.Get(), *quest, actor->GetClassPrivate());
    }

    std::string_view streamed_quest_room(std::string_view source)
    {
        const auto split = source.find('|');
        if (split == source.npos) return {};
        const auto actor = source.substr(split + 1);
        return actor.substr(0, actor.find('.'));
    }

    bool retained_quest_objective(U::UWorld* world, const ResidentAuthoredQuestActor& entry)
    {
        if (entry.retired || !entry.stock) return false;
        const auto& stock = *entry.stock;
        if (!silverfish::native_stock_quest_journal::active_item_objective(resident_authored_quests.save.Get(),
                stock.quest, U::Cast<U::UClass>(stock.item_class.Get()))) return false;
        auto* actor = U::Cast<U::AActor>(entry.actor.Get());
        return !actor || !silverfish::native_zone::loaded_actor_level(actor, world) ||
            (resident_quest_identity(world, entry) && role(actor) == 3);
    }

    ResidentAuthoredQuestActor* current_resident_authored_quest(U::UWorld* world, const ResidentSource& binding)
    {
        auto& state = resident_authored_quests;
        if (state.seat.world.Get() != world) return nullptr;
        const auto found = state.sources.find(binding.source);
        return found != state.sources.end() && found->second.actor.Get() == binding.actor &&
            found->second.box.Get() == binding.box && found->second.class_path == binding.class_path ? &found->second : nullptr;
    }

    bool authored_quest_level_pending(U::UWorld* world, U::UObject* item)
    {
        auto* actor = live(item) ? U::Cast<U::AActor>(item) : nullptr;
        auto* level = actor ? actor->GetLevel() : nullptr;
        return live(level) && actor->GetOuterPrivate() == level &&
            level != object(world, STR("PersistentLevel")) && object(level, STR("OwningWorld")) == world &&
            !silverfish::native_zone::loaded_actor_level(actor, world);
    }

    void defer_resident_quest_actor(U::UWorld* world, U::UObject* item)
    {
        auto& pending = resident_authored_quests.awaiting_level;
        if (pending.size() >= resident_authored_quest_source_limit || !authored_quest_level_pending(world, item) ||
            std::ranges::any_of(pending, [item](const U::FWeakObjectPtr& actor) { return actor.Get() == item; })) return;
        // BeginPlay can precede the parent's streaming-level registration.
        pending.emplace_back(item);
    }

    void discover_resident_quest_actor(U::UWorld* world, U::UObject* item)
    {
        const auto& state = resident_authored_quests;
        if (auto* entry = bind_resident_authored_quest(world, item))
        {
            if ((entry->retired || (!state.seat.host && !entry->projected)) && !resident_retired(item))
                (void)hide_resident_authored_quest(world, *entry);
        }
        else defer_resident_quest_actor(world, item);
    }

    void discover_resident_authored_quests(U::UWorld* world)
    {
        auto& state = resident_authored_quests;
        if (!state.indexed)
        {
            auto* level = object(world, STR("PersistentLevel"));
            if (!live(level) || !U::UnrealInitializer::ShouldUseHashTables() || !U::FUObjectHashTables::IsAvailable()) return;
            auto* container = find<U::UClass>(quest_container_class);
            // An unloaded class has no loaded instances. Exact view requests can bind later through the level index.
            if (container)
                U::FUObjectHashTables::Get().ForEachObjectOfClassIncludingDerived(container, [&](U::UObjectBase* candidate) {
                    auto* item = static_cast<U::UObject*>(candidate);
                    if (!live(item) || !item->HasAnyFlags(U::RF_WasLoaded)) return;
                    auto* owner = item->GetOuterPrivate();
                    if (owner != level && (!live(owner) || object(owner, STR("OwningWorld")) != world)) return;
                    auto* quest = field<U::FNameProperty>(item, STR("Quest_ID"));
                    if (!quest || quest->GetPropertyValueInContainer(item).IsNone()) return;
                    if (state.candidates.size() < resident_authored_quest_source_limit) state.candidates.emplace_back(item);
                    else state.overflow = true;
                });
            state.indexed = true;
        }
        const auto limit = std::min(state.candidates.size(), state.next_candidate + loose_scan_limit);
        const auto cutoff = Clock::now() + loose_scan_budget;
        while (state.next_candidate < limit)
        {
            discover_resident_quest_actor(world, state.candidates[state.next_candidate++].Get());
            if (Clock::now() >= cutoff) break;
        }

        if (state.awaiting_level.empty() || Clock::now() < state.next_level_retry) return;
        state.next_level_retry = Clock::now() + std::chrono::milliseconds{250};
        const auto attempts = std::min(state.awaiting_level.size(), loose_scan_limit);
        for (std::size_t index = 0; index < attempts && Clock::now() < cutoff; ++index)
        {
            auto* item = state.awaiting_level.front().Get();
            state.awaiting_level.pop_front();
            discover_resident_quest_actor(world, item);
        }
    }

    void maintain_resident_authored_quests(U::UWorld* world, Clock::time_point now)
    {
        auto& state = resident_authored_quests;
        auto next = state.sources.upper_bound(state.maintenance_after);
        const auto cutoff = Clock::now() + loose_scan_budget;
        for (std::size_t count = 0; next != state.sources.end() && count < loose_scan_limit; ++count, ++next)
        {
            auto& [source, entry] = *next;
            auto* actor = entry.actor.Get();
            state.maintenance_after = source;
            if (actor && (entry.retired || (!state.seat.host && (!entry.projected || now >= entry.expires))) &&
                (entry.projected || !resident_retired(actor))) (void)hide_resident_authored_quest(world, entry);
            if (Clock::now() >= cutoff) break;
        }
        if (next == state.sources.end()) state.maintenance_after.clear();
    }

    void complete_resident_quest_stock_reveal(U::UObject* item, U::UFunction* function)
    {
        static const U::FName ping{STR("Send_GlobalPing_ToActor")};
        static const U::FName begin_play{STR("ReceiveBeginPlay")};
        auto& state = resident_authored_quests;
        if (!state.seat.profile || !function || (function->GetFName() != ping && function->GetFName() != begin_play) ||
            !ready() || !live(item) || !item->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* world = U::Cast<U::UWorld>(state.seat.world.Get());
        if (!world || !quest_placement_id(item) ||
            !resident_authored_quest_scope(world, state.seat.pawn.Get(), state.seat.host) ||
            item->GetClassPrivate()->GetFunctionByNameInChain(function->GetFName()) != function) return;
        auto* entry = bind_resident_authored_quest(world, item);
        if (!entry)
        {
            defer_resident_quest_actor(world, item);
            return;
        }
        if (state.seat.host && !entry->retired)
        {
            // A stock reinitialization can change the placed item's payload.
            if (entry->stock && silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(item), world))
            {
                entry->stock.reset();
                state.next_sample = {};
            }
            return;
        }
        if (!entry->retired && entry->projected && Clock::now() < entry->expires &&
            preview_for(world, item) == resident_previews.end() &&
            show_resident_authored_quest(world, *entry, entry->applied)) return;
        if (!entry->projected || preview_for(world, item) == resident_previews.end())
            (void)hide_resident_authored_quest(world, *entry);
    }

    bool track_resident_streamed_claim(U::UWorld* world, std::string_view source, std::string_view class_path,
        bool committed)
    {
        if (!live(world) || !source.contains('|') ||
            loose_actor_path(source, RC::to_utf8_string(world->GetPathName())).empty() ||
            !silverfish::content_paths::item_class(class_path)) return false;
        if (resident_streamed_claims.world.Get() != world)
            resident_streamed_claims = {world, {}};
        auto& retired = resident_streamed_claims.retired;
        if (const auto prior = retired.find(source); prior != retired.end())
            return prior->second.class_path == class_path;
        if (retired.size() >= max_resident_streamed_claims) return false;
        if (committed) retired.emplace(source, StreamedClaim{std::string{class_path}});
        return true;
    }

    bool apply_streamed_retirement(U::UWorld* world, U::AActor* actor, StreamedClaim& claim, bool visible_level)
    {
        if (resident_respawn_mode(actor) != 1)
        {
            if (resident_authored_quests.seat.world.Get() == world &&
                resident_authored_quest_id(world, actor, visible_level))
            {
                auto* entry = bind_resident_authored_quest(world, actor);
                if (!entry || !hide_resident_authored_quest(world, *entry)) return false;
                entry->retired = true;
            }
            else if (!retire_resident_actor(world, actor, visible_level)) return false;
            claim.permanent = true;
            return true;
        }
        if (claim.permanent || !resident_placement(world, actor, visible_level)) return false;
        if (auto preview = preview_for(world, actor); preview != resident_previews.end() && resident_retired(actor))
        {
            claim.timed_visibility = std::make_unique<ResidentPreview>(std::move(**preview));
            preview->reset();
        }
        if (resident_retired(actor)) return true;
        auto saved = std::make_unique<ResidentPreview>();
        if (!hide_resident_actor(world, actor, *saved, visible_level)) return false;
        claim.timed_visibility = std::move(saved);
        return true;
    }

    void reapply_resident_streamed_claim(U::UWorld* world, U::AActor* actor, std::string_view source)
    {
        const auto known = resident_streamed_claims.retired.find(source);
        if (known == resident_streamed_claims.retired.end() ||
            known->second.class_path != RC::to_utf8_string(actor->GetClassPrivate()->GetPathName())) return;
        (void)apply_streamed_retirement(world, actor, known->second, false);
    }

    void clear(Scope& scope)
    {
        auto* actor = static_cast<U::AActor*>(scope.actor.Get());
        if (scope.claimed && scope.profile && !scope.profile->dead_drop &&
            live(actor) && boolean(actor, STR("bActorIsBeingDestroyed"), false))
        {
            restore_loose_location(scope, actor);
            actor->SetActorHiddenInGame(scope.original_hidden);
            actor->SetActorEnableCollision(scope.original_collision);
            if (scope.restore_simulation) set_loose_simulation(scope, true);
        }
        if (fixture_scope == &scope) fixture_scope = nullptr;
        scope = {};
    }

    bool retire_quest_view(LooseSource& source, bool teardown = false)
    {
        auto& scope = source.scope;
        auto& view = *source.quest_view;
        view.expires = {};
        scope.observed = {};
        auto* actor = static_cast<U::AActor*>(scope.actor.Get());
        if (!live(actor) || (!teardown && !view.applied && !actor->GetActorEnableCollision() &&
            boolean(actor, STR("bHidden"), true))) return true;
        if (!quest_placement_identity(scope)) return true;
        if (!boolean(actor, STR("bHidden"), true)) actor->SetActorHiddenInGame(true);
        if (actor->GetActorEnableCollision()) actor->SetActorEnableCollision(false);
        if (view.applied && !set_quest_placement_pose(actor, view.baseline)) return false;
        view.applied.reset();
        if (teardown)
        {
            actor->SetActorHiddenInGame(scope.original_hidden);
            actor->SetActorEnableCollision(scope.original_collision);
        }
        return actor->GetActorEnableCollision() == (teardown && scope.original_collision) &&
            boolean(actor, STR("bHidden"), !teardown || scope.original_hidden);
    }

    void clear_loose()
    {
        for (auto* loose : guest_quest_sources)
        {
            retire_quest_view(*loose, true);
            loose->scope.claimed = false;
        }
        guest_quest_sources.clear();
        guest_quest_epoch.clear();
        for (auto& [_, loose] : loose_sources) clear(loose.scope);
        loose_sources.clear();
        loose_by_actor.clear();
        loose_candidates.clear();
        quest_placements.clear();
        pending_quest_placements.clear();
        quest_placements_at = {};
        loose_carry_pending.clear();
        next_loose_candidate = 0;
        loose_hidden.clear();
        loose_pawn.Reset();
        loose_world.Reset();
        loose_rescan = {};
    }

    void clear()
    {
        settle_drop_projection();
        resident_quest_placement = {};
        clear_resident_authored_quests();
        drop_settled_actor.Reset();
        drop_settles_at = {};
        for (auto& scope : scopes) clear(scope);
        clear_loose();
    }

    bool admit_input(const Scope& scope, U::UObject* pawn, U::UObject* hit)
    {
        return pawn && pawn == scope.pawn.Get() && hit && hit == scope.box.Get() && available(scope) &&
            boolean(pawn, STR("Dead"), false) && in_range(pawn, scope.actor.Get());
    }

    struct PickupListener
    {
        std::string_view source;
        const U::TCHAR* script_class;
        const U::TCHAR* callback_name;
        const U::TCHAR* receiver;
        const U::TCHAR* receiver_class;
        bool gold_bag;
    };

    constexpr std::array pickup_listeners{
        PickupListener{"dead-end-coup-report",
            STR("/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P.DeadEnd_01_P_C"), STR("PickedUp_Note"),
            STR("/Game/Classes/Maps/Maps_OverWorld/DeadEnd_01_P.DeadEnd_01_P:PersistentLevel.NPC_CoupOfficer_02_C_1"),
            STR("/Game/Classes/NPCs/NPC_Characters/NPC_CoupOfficer_02.NPC_CoupOfficer_02_C"), false},
        PickupListener{"scav-bar-gold-bag",
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P_C"), STR("PickedUp_Bag"),
            STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P:PersistentLevel.Dialogue_Controler_BP_C_1"),
            STR("/Game/Classes/ScriptingActors/Dialogue_Controler_BP.Dialogue_Controler_BP_C"), true},
    };

    bool authored_scripted_path(std::basic_string_view<U::TCHAR> path)
    {
        return std::ranges::any_of(profiles, [path](const Profile& profile) {
            return path == profile.actor && (profile.dead_drop || !profile.quest_id.empty());
        });
    }

    const PickupListener* pickup_listener(U::UObject* actor)
    {
        const auto path = actor->GetPathName();
        const auto profile = std::ranges::find(profiles, path, &Profile::actor);
        if (profile == profiles.end()) return nullptr;
        const auto match = std::ranges::find(pickup_listeners, profile->source, &PickupListener::source);
        return match != pickup_listeners.end() && exact(actor, profile->item_class) ? &*match : nullptr;
    }

    U::UFunction* local_pickup_function(const U::FScriptDelegate& binding, U::UWorld* world,
        U::UObject* source_level, bool host)
    {
        auto* receiver = binding.GetUObject();
        if (!live(source_level) || !live(receiver)) return nullptr;
        auto* owner = U::Cast<U::AActor>(receiver);
        if (!owner)
        {
            auto* component = find<U::UClass>(STR("/Script/Engine.ActorComponent"));
            if (component && receiver->IsA(component)) owner = U::Cast<U::AActor>(receiver->GetOuterPrivate());
        }
        auto* level = live(owner) ? owner->GetLevel() : nullptr;
        if (!live(level) || owner->GetOuterPrivate() != level ||
            (!owner->HasAnyFlags(U::RF_WasLoaded) && owner != object(level, STR("LevelScriptActor"))) ||
            boolean(owner, STR("bActorIsBeingDestroyed"), true) || (host && role(owner) != 3)) return nullptr;
        // The caller has already qualified the item's level. Other levels must be active in this world too.
        if (level != source_level && !in_loose_level(owner, world)) return nullptr;
        auto* function = receiver->GetFunctionByNameInChain(binding.GetFunctionName());
        return live(function) && !function->GetNumParms() && !function->GetParmsSize() &&
            !function->GetReturnProperty() && !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)
            ? function : nullptr;
    }

    bool inspect_pickup_callbacks(U::AActor* actor, U::UWorld* world, bool host,
        std::vector<U::FScriptDelegate>* bindings = nullptr)
    {
        const auto* delegate = pickup_delegate(actor);
        if (!delegate) return false;
        if (!delegate->IsBound()) return true;
        auto* property = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        auto* signature = find<U::UFunction>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:Item_PickedUp__DelegateSignature"));
        if (!signature || property->GetSignatureFunction().Get() != signature ||
            signature->GetNumParms() || signature->GetParmsSize() || signature->GetReturnProperty()) return false;
        auto* level = actor->GetLevel();
        for (const auto& binding : delegate->InvocationList)
        {
            if (binding.GetFunctionName().IsNone() || !live(binding.GetUObject())) continue;
            if (!local_pickup_function(binding, world, level, host)) return false;
            if (bindings) bindings->push_back(binding);
        }
        return true;
    }

    struct PickupBroadcast
    {
        U::UObject* script{};
        U::UFunction* listener{};
        U::UObject* receiver{};
        U::UObject* host{};
        bool gold_bag{}, entered{}, reaction{}, ping{};
    };

    PickupBroadcast* active_pickup_broadcast{};

    void observe_pickup_broadcast(U::UObject* target, U::UFunction* function, const void* args)
    {
        auto* broadcast = active_pickup_broadcast;
        if (!broadcast) return;
        if (target == broadcast->script && function == broadcast->listener) broadcast->entered = true;
        if (!broadcast->entered || !args) return;
        const auto is = [&](const U::TCHAR* name, U::UObject* expected) {
            return read(field<U::FObjectProperty>(function, name), args) == expected;
        };
        if (broadcast->gold_bag && target == find<U::UObject>(code_library) &&
            function == find<U::UFunction>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C:GlobalPing")))
        {
            auto* key = field<U::FStrProperty>(function, STR("Ping_ID"));
            if (!key || !is(STR("Sending_Actor"), broadcast->host) || !is(STR("__WorldContext"), broadcast->script)) return;
            const auto id = key->GetPropertyValue(key->ContainerPtrToValuePtr<void>(args));
            broadcast->ping |= std::basic_string_view<U::TCHAR>{*id} == STR("PickedUp_GoldBag");
        }
        if (target != broadcast->receiver) return;
        if (broadcast->gold_bag)
        {
            auto* powered = field<U::FBoolProperty>(function, STR("Powered"));
            if (function == find<U::UFunction>(STR("/Game/Classes/ScriptingActors/Dialogue_Controler_BP.Dialogue_Controler_BP_C:Send_PowerSignal"))
                && powered && powered->GetPropertyValueInContainer(args) && is(STR("Instigator"), broadcast->host))
                broadcast->reaction = true;
        }
        else
        {
            auto* level = field<U::FIntProperty>(function, STR("Aggro_Level"));
            if (function == find<U::UFunction>(STR("/Game/Classes/NPCs/NPC_Assets/NPC_Master_BP.NPC_Master_BP_C:Set Agro on Target"))
                && level && level->GetPropertyValueInContainer(args) == 1 && is(STR("AgroSource"), broadcast->host))
                broadcast->reaction = true;
        }
    }

    U::UObject* cabinet_client_pawn(U::UObject* actor, U::UFunction* function, const void* args)
    {
        if (!args || !live(actor)) return nullptr;
        static const U::FName small_cabinet{STR("LootCabnet_Small_BP_C")};
        static const U::FName large_cabinet{STR("LootCabnet_Large_BP_C")};
        auto* type = actor->GetClassPrivate();
        if (!type || function->GetOuterPrivate() != type ||
            (type->GetFName() != small_cabinet && type->GetFName() != large_cabinet)) return nullptr;
        const auto path = actor->GetPathName();
        const auto entry = std::ranges::find_if(cabinet_inputs, [&](const CabinetInput& value) {
            return path == value.actor;
        });
        if (entry == cabinet_inputs.end() || !env("SILVERFISH_COOP_NATIVE_INTERACT_INPUT") || !exact(actor, entry->actor_class) ||
            function != find<U::UFunction>(entry->callback) ||
            function->GetNumParms() != 2 || function->GetParmsSize() != 2 * sizeof(void*) ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || !boolean(actor, STR("bReplicates"), false) ||
            !boolean(actor, STR("bActorIsBeingDestroyed"), false)) return nullptr;

        auto* salt = field<U::FIntProperty>(actor, STR("SpawnSalt"));
        auto* player = parameter<U::FObjectProperty>(function, STR("Player"), 0);
        auto* hit = parameter<U::FObjectProperty>(function, STR("HitComponent"), sizeof(void*));
        auto* box = object(actor, STR("Box"));
        if (!salt || salt->GetPropertyValueInContainer(actor) != entry->salt || !player || !hit ||
            player->GetPropertyClass().Get() != find<U::UClass>(pawn_path) ||
            hit->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.SceneComponent")) ||
            !exact(box, STR("/Script/Engine.BoxComponent")) || box->GetOuterPrivate() != actor ||
            read(hit, args) != box) return nullptr;
        auto* pawn = read(player, args);
        auto* placed = static_cast<U::AActor*>(actor);
        for (const auto& scope : scopes)
        {
            auto* world = scope.world.Get();
            if (scope.profile && scope.profile->source == entry->source && !scope.host && scope.pawn.Get() == pawn &&
                local_scope(scope) && placed->GetWorld() == world && placed->GetLevel() == object(world, STR("PersistentLevel")))
                return pawn;
        }
        return nullptr;
    }

    void intercept_floor_pickup(Iteration& call, U::UObject* screen, U::UFunction* function, const void* args);

    void intercept(Iteration& call, U::UObject* context, U::UFunction* function, const void* args, U::FFrame* frame)
    {
        if (!ready() || !context || !function || call.OriginalFunctionCallPrevented()) return;
        observe_pickup_broadcast(context, function, args);
        static const U::FName interact_name{STR("SendInteractionToActor")};
        static const U::FName put_name{STR("PutInInventory")};
        static const U::FName pickup_name{STR("PickUp_Object")};
        static const U::FName add_name{STR("AddItemToInventory")};
        static const U::FName remove_name{STR("RemoveItem")};
        const auto name = function->GetFName();
        if (name == remove_name)
        {
            intercept_floor_pickup(call, context, function, args);
            return;
        }
        if (name != interact_name && name != put_name && name != pickup_name && name != add_name) return;
        if (name == interact_name)
        {
            static const U::FName item_owner{STR("Item_Master_BP_C")};
            auto* function_owner = function->GetOuterPrivate();
            if (args && function_owner && function_owner->GetFName() == item_owner && function == interaction(false))
            {
                auto* pawn = read(field<U::FObjectProperty>(function, STR("Player")), args);
                auto* hit = read(field<U::FObjectProperty>(function, STR("HitComponent")), args);
                if (silverfish::native_interaction_input::resident_loose_pickup_active(pawn) && exact(pawn, pawn_path) &&
                    source_box(context) == hit && silverfish::native_authored_pickup::resident_source(
                        static_cast<U::AActor*>(pawn)->GetWorld(), hit))
                    return;
            }
            if (auto* pawn = cabinet_client_pawn(context, function, args))
            {
                call.PreventOriginalFunctionCall();
                if (call.OriginalFunctionCallPrevented()) silverfish::native_interaction_input::consume_current_press(pawn);
                return;
            }
            static const U::FName locker_owner{STR("LootLocker_Secure_BP_C")};
            if (function_owner && function_owner == context->GetClassPrivate() && function_owner->GetFName() == locker_owner &&
                context->GetPathName() == trench_savlo_locker && exact(context, secure_locker_class) &&
                function == find<U::UFunction>(secure_locker_input))
            {
                for (const auto& scope : scopes)
                {
                    if (scope.profile && scope.profile->source == "trench-savlo-keycard" && !scope.host && local_scope(scope) &&
                        static_cast<U::AActor*>(context)->GetWorld() == scope.world.Get())
                    {
                        call.PreventOriginalFunctionCall();
                        return;
                    }
                }
            }
        }
        if (name == add_name)
        {
            if (function != find<U::UFunction>(add_path)) return;
            auto* item = read(parameter<U::FObjectProperty>(function, STR("Item"), 0), args);
            const auto* scope = actor_scope(item);
            auto* world = scope ? scope->world.Get() : quest_placement_fence(item);
            if (!world && drop_fence(item)) world = static_cast<U::AActor*>(item)->GetWorld();
            if (world && context == object(world, STR("OwningGameInstance")))
                call.PreventOriginalFunctionCall();
            return;
        }
        auto* scope = actor_scope(context);
        if (!scope)
        {
            // Stock waits half a second before hiding a dormant bag. Veto its exact
            // placed pickup callbacks even before Lua has a qualified input lease.
            if (function->GetOuterPrivate() == find<U::UClass>(base_class) &&
                (drop_fence(context) || quest_placement_fence(context)))
                call.PreventOriginalFunctionCall();
            return;
        }
        const bool cash_callback = scope->profile->stock_cash && name == interact_name && function == interaction(true);
        if (!cash_callback && function->GetOuterPrivate() != find<U::UClass>(base_class)) return;
        call.PreventOriginalFunctionCall();
        if (!call.OriginalFunctionCallPrevented() || name != interact_name || function != interaction(scope->profile->stock_cash)) return;

        auto* pawn = read(field<U::FObjectProperty>(function, STR("Player")), args);
        auto* hit = read(field<U::FObjectProperty>(function, STR("HitComponent")), args);
        if (!admit_input(*scope, pawn, hit)) return;
        auto* caller = frame ? frame->PreviousFrame() : nullptr;
        const bool fixture = !frame && fixture_scope == scope;
        const bool valid_caller = !frame ||
            (caller && caller->Object() == pawn && caller->Node() == find<U::UFunction>(pawn_script));
        const bool stock = !fixture && valid_caller && object(pawn, STR("InteractionTarget_Component")) == hit &&
            boolean(pawn, STR("Holding_Interact"), true) &&
            silverfish::native_interaction_input::consume_current_press(pawn);
        if (fixture || stock) scope->observed = {Clock::now() + std::chrono::seconds(4), ++sequence, fixture, stock};
    }

    U::UObject* live_address(Address pointer, U::UClass* type)
    {
        U::UObject* result{};
        if (!pointer || !type) return nullptr;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (address(candidate) != pointer) return RC::LoopAction::Continue;
            if (live(candidate) && candidate->GetClassPrivate() == type) result = candidate;
            return RC::LoopAction::Break;
        });
        return result;
    }

    U::UObject* local_pickup_pawn(Address pointer, bool host)
    {
        // Loose pickup discovery already qualified this local seat. Callers still check their live scope.
        auto* type = find<U::UClass>(pawn_path);
        auto* pawn = loose_pawn.Get();
        auto* world = loose_world.Get();
        if (loose_host == host && address(pawn) == pointer && live(pawn) && live(world) &&
            pawn->GetClassPrivate() == type && static_cast<U::AActor*>(pawn)->GetWorld() == world)
            return pawn;
        return live_address(pointer, type);
    }

    bool authorized(const Scope& scope, U::UObject* pawn, U::UObject* target)
    {
        if (!scope.host || !available(scope) || !exact(pawn, pawn_path) || role(pawn) != 3 ||
            !exact(target, save_path) || object(pawn, STR("Save")) != target || !boolean(pawn, STR("Dead"), false) ||
            role(scope.actor.Get()) != 3 || !in_range(pawn, scope.actor.Get())) return false;
        auto* world = scope.world.Get();
        auto* controller = object(pawn, STR("Controller"));
        auto* canonical = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        if (!exact(canonical, save_path) || !exact(controller, controller_path) || role(controller) != 3 ||
            object(controller, STR("Pawn")) != pawn || static_cast<U::AActor*>(pawn)->GetWorld() != world ||
            static_cast<U::AActor*>(controller)->GetWorld() != world) return false;
        if (pawn == scope.pawn.Get()) return target == canonical && controller == scope.controller.Get();
        auto* player = object(controller, STR("Player"));
        return target != canonical && connection(scope.driver.Get(), player) && object(player, STR("PlayerController")) == controller;
    }

    struct RowSchema
    {
        U::UClass* save = find<U::UClass>(save_path);
        U::UScriptStruct* type = find<U::UScriptStruct>(inventory_path);
        U::FArrayProperty* array = field<U::FArrayProperty>(save, STR("PlayerBackpack"));
        U::FStructProperty* row = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        U::FClassProperty* klass = field<U::FClassProperty>(type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        U::FStructProperty* payload = field<U::FStructProperty>(type, STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59"));
        U::FStructProperty* guid = field<U::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        U::FIntProperty* ammo = field<U::FIntProperty>(type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        std::array<U::FIntProperty*, 4> words{};

        bool bind()
        {
            auto* guid_type = find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
            if (!type || !row || row->GetStruct().Get() != type || !guid || !guid_type || guid->GetStruct().Get() != guid_type ||
                !klass || klass->GetMetaClass().Get() != find<U::UClass>(base_class) || !payload ||
                payload->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"))) return false;
            for (std::size_t index = 0; index < words.size(); ++index)
            {
                words[index] = field<U::FIntProperty>(guid_type, guid_members[index]);
                if (!words[index] || words[index]->GetOffset_Internal() != static_cast<int>(index * 4)) return false;
            }
            return true;
        }

        static bool same(U::FProperty* property, const void* first, const void* second)
        {
            return property->Identical(property->ContainerPtrToValuePtr<void>(first),
                                       property->ContainerPtrToValuePtr<void>(second));
        }

        bool identical(const void* first, const void* second) const
        {
            return row->Identical(first, second) && same(payload, first, second);
        }

        Guid read_guid(const void* data) const
        {
            Guid result{};
            for (std::size_t index = 0; index < words.size(); ++index)
                result[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(data));
            return result;
        }

        Guid identity(const void* value) const
        {
            return read_guid(guid->ContainerPtrToValuePtr<void>(value));
        }

        void set_identity(void* value, const Guid& identity) const
        {
            auto* data = guid->ContainerPtrToValuePtr<void>(value);
            for (std::size_t index = 0; index < words.size(); ++index)
                words[index]->SetPropertyValueInContainer(data, std::bit_cast<std::int32_t>(identity[index]));
        }

        bool authored(const void* value, U::UClass* item_class) const
        {
            return item_class && read(klass, value) == item_class && identity(value) != Guid{};
        }

        template<class T>
        bool matches(const void* value, U::UObject* actor, const U::TCHAR* row_name, const U::TCHAR* actor_name) const
        {
            auto* left = field<T>(type, row_name);
            auto* right = field<T>(actor, actor_name);
            return left && right && left->GetPropertyValueInContainer(value) == right->GetPropertyValueInContainer(actor);
        }

        template<class T>
        bool copy_actor_field(void* row_value, U::UObject* actor, const U::TCHAR* row_name, const U::TCHAR* actor_name) const
        {
            auto* target = field<T>(type, row_name);
            auto* source = field<T>(actor, actor_name);
            if (!target || !source) return false;
            target->SetPropertyValueInContainer(row_value, source->GetPropertyValueInContainer(actor));
            return true;
        }

        bool matches_actor(const void* value, U::UObject* actor, std::optional<int> display_count = {}) const
        {
            auto* actor_payload = field<U::FStructProperty>(actor, STR("DataStruct"));
            return authored(value, actor->GetClassPrivate()) && actor_payload && actor_payload->GetStruct().Get() == payload->GetStruct().Get() &&
                (display_count ? ammo && ammo->GetPropertyValueInContainer(value) == *display_count :
                    matches<U::FIntProperty>(value, actor, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"), STR("Ammo"))) &&
                matches<U::FDoubleProperty>(value, actor, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"), STR("Weight")) &&
                matches<U::FIntProperty>(value, actor, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"), STR("Value")) &&
                matches<U::FNameProperty>(value, actor, STR("DataTag_22_F7E8E22945F4F943ADE1AE85C4A2B99D"), STR("DataTag")) &&
                matches<U::FBoolProperty>(value, actor, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"), STR("NeverDrop")) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(value), actor_payload->ContainerPtrToValuePtr<void>(actor));
        }
    };

    U::UObject* isolated(Address pointer, const RowSchema& rows)
    {
        auto* save = live_address(pointer, rows.save);
        if (!save || !save->GetOuterPrivate() || save->GetOuterPrivate()->GetPathName() != STR("/Engine/Transient")) return nullptr;
        auto* instance = find<U::UClass>(instance_path);
        auto* pawn = find<U::UClass>(pawn_path);
        if (!instance || !pawn) return nullptr;
        bool attached = false;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* object_ptr, int, int) {
            if (!live(object_ptr)) return RC::LoopAction::Continue;
            const auto* kind = object_ptr->GetClassPrivate();
            attached = (kind == pawn && object(object_ptr, STR("Save")) == save) ||
                (kind == instance && object(object_ptr, STR("SaveSlot_Ref")) == save);
            return attached ? RC::LoopAction::Break : RC::LoopAction::Continue;
        });
        return attached ? nullptr : save;
    }

    struct FloorSelection
    {
        U::UObject* actor{};
        bool matching_row{};
    };

    constexpr auto inventory_screen = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C");

    bool make_projected_floor_row(const RowSchema& rows, void* item, U::UObject* actor, std::optional<int> count)
    {
        auto* library = find<U::UObject>(STR("/Script/Engine.Default__KismetGuidLibrary"));
        auto* fn = find<U::UFunction>(STR("/Script/Engine.KismetGuidLibrary:NewGuid"));
        auto* guid_output = fn ? U::CastField<U::FStructProperty>(fn->GetReturnProperty()) : nullptr;
        auto* payload = field<U::FStructProperty>(actor, STR("DataStruct"));
        if (!library || !guid_output || !payload || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            !fn->HasAnyFunctionFlags(U::FUNC_Native) || fn->GetNumParms() != 1 || fn->GetParmsSize() != sizeof(Guid) ||
            guid_output->GetOffset_Internal() != 0 || guid_output->GetStruct().Get() != rows.guid->GetStruct().Get() ||
            payload->GetStruct().Get() != rows.payload->GetStruct().Get()) return false;
        Guid key{};
        library->ProcessEvent(fn, key.data());
        if (key == Guid{}) return false;

        rows.set_identity(item, key);
        rows.klass->SetObjectPropertyValue(rows.klass->ContainerPtrToValuePtr<void>(item), actor->GetClassPrivate());
        rows.ammo->SetPropertyValueInContainer(item, count.value_or(0));
        rows.payload->CopyCompleteValue(rows.payload->ContainerPtrToValuePtr<void>(item), payload->ContainerPtrToValuePtr<void>(actor));
        return rows.copy_actor_field<U::FDoubleProperty>(item, actor, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"), STR("Weight")) &&
            rows.copy_actor_field<U::FIntProperty>(item, actor, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"), STR("Value")) &&
            rows.copy_actor_field<U::FNameProperty>(item, actor, STR("DataTag_22_F7E8E22945F4F943ADE1AE85C4A2B99D"), STR("DataTag")) &&
            rows.copy_actor_field<U::FBoolProperty>(item, actor, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"), STR("NeverDrop")) &&
            rows.matches_actor(item, actor, count);
    }

    void complete_floor_projection(U::UObject* screen, U::UFunction* function)
    {
        static const U::FName find_items{STR("FindFloorItems")};
        if (!function || function->GetFName() != find_items || !ready() || !live(screen) ||
            !exact(screen, inventory_screen) || function->GetOuterPrivate() != screen->GetClassPrivate() ||
            function->GetNumParms() != 0 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        auto* pawn = object(screen, STR("PlayerFP"));
        namespace input = silverfish::native_interaction_input;
        if (!pawn || (input::current_local_pawn(address(pawn)) != pawn &&
                      !input::resident_loose_pickup_active(pawn))) return;
        auto* items_property = field<U::FArrayProperty>(screen, STR("FloorItems"));
        auto* actors_property = field<U::FArrayProperty>(screen, STR("FloorActors"));
        auto* item_property = items_property ? U::CastField<U::FStructProperty>(items_property->GetInner()) : nullptr;
        auto* actor_property = actors_property ? U::CastField<U::FObjectProperty>(actors_property->GetInner()) : nullptr;
        if (!item_property || !actor_property) return;
        U::FScriptArrayHelper items(items_property, items_property->ContainerPtrToValuePtr<void>(screen));
        U::FScriptArrayHelper actors(actors_property, actors_property->ContainerPtrToValuePtr<void>(screen));
        if (items.Num() != actors.Num() || items.Num() > 2048) return;
        RowSchema rows;
        if (item_property->GetStruct().Get() != rows.type || !rows.ammo || !rows.bind()) return;
        std::vector<U::UObject*> shown;
        shown.reserve(actors.Num());
        for (int i = 0; i < items.Num(); ++i)
        {
            auto* actor = actor_property->GetObjectPropertyValue(actors.GetRawPtr(i));
            shown.push_back(actor);
            const auto count = silverfish::native_guest_drop_projection::nearby_ammo_count(actor, pawn);
            auto* item = items.GetRawPtr(i);
            if (count && rows.matches_actor(item, actor))
                rows.ammo->SetPropertyValueInContainer(item, *count);
        }
        // Some projected weapons do not enter stock FindFloorItems because their display
        // mesh has no collision. Add only in-reach projections with clear stock visibility.
        for (auto* actor : silverfish::native_guest_drop_projection::visible_nearby_actors(pawn, shown))
        {
            if (items.Num() >= 2048) break;
            const auto count = silverfish::native_guest_drop_projection::nearby_ammo_count(actor, pawn);
            const auto index = items.AddValue();
            if (make_projected_floor_row(rows, items.GetRawPtr(index), actor, count))
                actor_property->SetObjectPropertyValue(actors.GetRawPtr(actors.AddValue()), actor);
            else
                items.RemoveValues(index, 1);
        }
    }

    FloorSelection nearby_selection(U::UObject* screen, const RowSchema& rows, const Guid& wanted)
    {
        if (wanted == Guid{}) return {};

        auto* items_property = field<U::FArrayProperty>(screen, STR("FloorItems"));
        auto* actors_property = field<U::FArrayProperty>(screen, STR("FloorActors"));
        auto* item_property = items_property ? U::CastField<U::FStructProperty>(items_property->GetInner()) : nullptr;
        auto* actor_property = actors_property ? U::CastField<U::FObjectProperty>(actors_property->GetInner()) : nullptr;
        if (!item_property || item_property->GetStruct().Get() != rows.type || !actor_property) return {};
        U::FScriptArrayHelper items(items_property, items_property->ContainerPtrToValuePtr<void>(screen));
        U::FScriptArrayHelper actors(actors_property, actors_property->ContainerPtrToValuePtr<void>(screen));
        if (items.Num() != actors.Num() || items.Num() > 2048) return {};

        for (int i = 0; i < items.Num(); ++i)
        {
            if (rows.identity(items.GetRawPtr(i)) != wanted) continue;
            auto* actor = actor_property->GetObjectPropertyValue(actors.GetRawPtr(i));
            const auto count = silverfish::native_guest_drop_projection::nearby_ammo_count(
                actor, object(screen, STR("PlayerFP")));
            return {actor, live(actor) && rows.matches_actor(items.GetRawPtr(i), actor, count)};
        }
        return {};
    }

    U::UObject* nearby_viewer(U::UObject* screen)
    {
        auto* pawn = object(screen, STR("PlayerFP"));
        auto* controller = object(pawn, STR("Controller"));
        auto* property = field<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* element = property ? U::CastField<U::FObjectProperty>(property->GetInner()) : nullptr;
        if (!element) return nullptr;
        U::FScriptArrayHelper stack(property, property->ContainerPtrToValuePtr<void>(controller));
        return stack.Num() && element->GetObjectPropertyValue(stack.GetRawPtr(stack.Num() - 1)) == screen ? pawn : nullptr;
    }

    Scope* loose_floor_scope(U::UObject* actor, U::UObject* pawn)
    {
        auto* scope = actor_scope(actor);
        return scope && scope->pawn.Get() == pawn && scope->profile->discovered && !scope->profile->stock_cash
            ? scope : nullptr;
    }

    bool enqueue_nearby(Scope& scope, U::UObject* pawn)
    {
        if (!admit_input(scope, pawn, scope.box.Get())) return false;
        scope.observed = {Clock::now() + std::chrono::seconds(4), ++sequence, false, true};
        return true;
    }

    void intercept_floor_pickup(Iteration& call, U::UObject* screen, U::UFunction* function, const void* args)
    {
        constexpr auto remove_path = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C:RemoveItem");
        if (!args || !live(screen) || !exact(screen, inventory_screen) || function != find<U::UFunction>(remove_path) ||
            function->GetOuterPrivate() != screen->GetClassPrivate() || function->GetNumParms() != 4 ||
            function->GetReturnProperty() || function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;

        auto* key = parameter<U::FStructProperty>(function, STR("ItemGuid"), 0);
        auto* inventory = parameter<U::FIntProperty>(function, STR("Inventory"), 0x10);
        if (!key || key->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")) ||
            !inventory || inventory->GetPropertyValueInContainer(args) != 0) return;

        RowSchema rows;
        if (!rows.bind()) return;
        const auto selected = nearby_selection(screen, rows, rows.read_guid(key->ContainerPtrToValuePtr<void>(args)));
        if (silverfish::native_transport::resident_drop_waiting_for_adoption(selected.actor))
        {
            call.PreventOriginalFunctionCall();
            return;
        }
        const bool projected = silverfish::native_guest_drop_projection::owns_actor(selected.actor);
        auto* pawn = nearby_viewer(screen);
        if (!projected && selected.matching_row && exact(pawn, pawn_path) &&
            silverfish::native_interaction_input::resident_loose_pickup_active(pawn))
        {
            auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
            if (const auto binding = silverfish::native_authored_pickup::resident_source(world, source_box(selected.actor));
                binding && in_range(pawn, binding->actor) &&
                silverfish::native_interaction_input::queue_resident_loose_pickup(pawn, binding->box))
            {
                call.PreventOriginalFunctionCall();
                return;
            }
            if (qualified_drop_profile(world, selected.actor) || resident_authored_quest_id(world, selected.actor))
            {
                call.PreventOriginalFunctionCall();
                return;
            }
        }
        auto* scope = !projected && pawn ? loose_floor_scope(selected.actor, pawn) : nullptr;
        if (!projected && !scope) return;
        call.PreventOriginalFunctionCall();
        if (!call.OriginalFunctionCallPrevented() || !selected.matching_row || !pawn) return;
        if (projected) silverfish::native_guest_drop_projection::queue_nearby_pickup(selected.actor, pawn);
        else enqueue_nearby(*scope, pawn);
    }

    const char* convert(const RowSchema& rows, U::UObject* pawn, U::UObject* actor, U::UObject* scratch, Guid& guid)
    {
        auto* fn = find<U::UFunction>(converter_path);
        auto* library = find<U::UObject>(library_path);
        auto* item = parameter<U::FObjectProperty>(fn, STR("ItemActor"), 0);
        auto* context = parameter<U::FObjectProperty>(fn, STR("__WorldContext"), sizeof(void*));
        auto* output = parameter<U::FStructProperty>(fn, STR("Item"), 2 * sizeof(void*), true);
        if (!fn || !library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            fn->GetNumParms() != 3 || fn->GetReturnProperty() || fn->GetParmsSize() > parameter_capacity ||
            fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !item ||
            item->GetPropertyClass().Get() != find<U::UClass>(base_class) || !context || !context->GetPropertyClass().Get() ||
            !pawn->IsA(context->GetPropertyClass().Get()) || !output || output->GetStruct().Get() != rows.type)
            return "stock_item_conversion_schema_unavailable";
        U::FScriptArrayHelper array(rows.array, rows.array->ContainerPtrToValuePtr<void>(scratch));
        if (array.Num() != 0) return "empty_pickup_escrow_required";

        alignas(std::max_align_t) std::array<std::byte, parameter_capacity> buffer{};
        auto* storage = buffer.data();
        output->InitializeValue_InContainer(storage);
        const auto destroy = [output](std::byte* memory) { output->DestroyValue_InContainer(memory); };
        const std::unique_ptr<std::byte, decltype(destroy)> lifetime(storage, destroy);
        item->SetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(storage), actor);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(storage), pawn);
        library->ProcessEvent(fn, storage);
        const auto* generated = output->ContainerPtrToValuePtr<void>(storage);
        if (array.Num() != 0 || !rows.matches_actor(generated, actor)) return "stock_item_row_unverified";
        const auto index = array.AddValue();
        if (index != 0 || array.Num() != 1) return "stock_item_escrow_append_unverified";
        auto* row = array.GetRawPtr(0);
        rows.row->CopyCompleteValue(row, generated);
        if (!rows.identical(row, generated))
        {
            array.RemoveValues(0, 1);
            return "stock_item_escrow_payload_unverified";
        }
        guid = rows.identity(row);
        return "captured";
    }

    int result(const Lua& lua, bool ok, std::string_view detail)
    {
        lua.set_bool(ok);
        lua.set_string(detail);
        return 2;
    }

    bool parse_guid(std::string_view text, Guid& identity)
    {
        if (text.size() != 32 || text.find_first_not_of("0123456789ABCDEF") != std::string_view::npos) return false;
        for (std::size_t index = 0; index < identity.size(); ++index)
        {
            const auto* part = text.data() + index * 8;
            const auto parsed = std::from_chars(part, part + 8, identity[index], 16);
            if (parsed.ec != std::errc{} || parsed.ptr != part + 8) return false;
        }
        return identity != Guid{};
    }

    struct TapeStores
    {
        const RowSchema& rows;
        U::FArrayProperty* equipment = field<U::FArrayProperty>(rows.save, STR("PlayerEquipment"));
        U::FStructProperty* armor = field<U::FStructProperty>(rows.save, STR("PlayerArmor"));
        U::FStructProperty* helmet = field<U::FStructProperty>(rows.save, STR("PlayerHelmet"));

        bool valid() const
        {
            auto* equipment_row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
            return equipment_row && equipment_row->GetStruct().Get() == rows.type &&
                armor && armor->GetStruct().Get() == rows.type && helmet && helmet->GetStruct().Get() == rows.type;
        }

        struct Found
        {
            int count{};
            void* backpack_row{};
        };

        bool scan(U::UObject* save, const Guid& id, Found& found) const
        {
            found = {};
            for (auto* property : {rows.array, equipment})
            {
                U::FScriptArrayHelper items(property, property->ContainerPtrToValuePtr<void>(save));
                if (items.Num() < 0 || items.Num() > 1024) return false;
                for (int index = 0; index < items.Num(); ++index)
                {
                    auto* row = items.GetRawPtr(index);
                    if (rows.identity(row) != id) continue;
                    ++found.count;
                    if (property == rows.array) found.backpack_row = row;
                }
            }
            for (auto* property : {armor, helmet})
                if (rows.identity(property->ContainerPtrToValuePtr<void>(save)) == id) ++found.count;
            return true;
        }
    };

    constexpr int max_supply_backpack = 1024;

    struct FreeValue
    {
        U::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using StackValue = std::unique_ptr<void, FreeValue>;

    StackValue copy_value(U::FProperty* property, const void* original)
    {
        StackValue value(property->AllocateAndInitializeValue(), {property});
        if (value) property->CopyCompleteValue(value.get(), original);
        return value;
    }

    bool same_backpack(const RowSchema& rows, const void* first, const void* second)
    {
        U::FScriptArrayHelper a(rows.array, first);
        U::FScriptArrayHelper b(rows.array, second);
        if (a.Num() < 0 || a.Num() > max_supply_backpack || a.Num() != b.Num() ||
            (a.Num() && a.GetRawPtr(0) == b.GetRawPtr(0))) return false;
        for (int index = 0; index < a.Num(); ++index)
            if (!rows.identical(a.GetRawPtr(index), b.GetRawPtr(index))) return false;
        return true;
    }

    struct StockStackValues
    {
        U::FIntProperty* quantity{};
        U::FIntProperty* value{};
        U::FDoubleProperty* weight{};
        int unit_value{};
        double unit_weight{};

        bool bind(const RowSchema& rows, U::UClass* type, const Profile& profile)
        {
            auto* defaults = type->GetClassDefaultObject().Get();
            auto* stock_value = field<U::FIntProperty>(defaults, STR("Value"));
            auto* stock_weight = field<U::FDoubleProperty>(defaults, STR("Weight"));
            quantity = field<U::FIntProperty>(rows.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
            value = field<U::FIntProperty>(rows.type, STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9"));
            weight = field<U::FDoubleProperty>(rows.type, STR("Weight_12_11AB9ED547504E78A849A692A36DC938"));
            if (!stock_value || !stock_weight || !quantity || !value || !weight ||
                !defaults->HasAnyFlags(U::RF_ClassDefaultObject) || defaults->GetClassPrivate() != type ||
                !boolean(defaults, STR("Stacks"), true)) return false;
            unit_value = stock_value->GetPropertyValueInContainer(defaults);
            unit_weight = stock_weight->GetPropertyValueInContainer(defaults);
            return unit_value > 0 && unit_weight > 0 && std::isfinite(unit_weight) &&
                units_safe(*profile.stack_units) && unit_value * *profile.stack_units == profile.stack_value &&
                std::abs(unit_weight * *profile.stack_units - profile.stack_weight) <= 1e-9;
        }

        bool units_safe(int units) const
        {
            return units > 0 && units <= (std::numeric_limits<int>::max)() / unit_value &&
                std::isfinite(units * unit_weight);
        }

        bool matches(const void* row, int units) const
        {
            return units_safe(units) && quantity->GetPropertyValueInContainer(row) == units &&
                value->GetPropertyValueInContainer(row) == units * unit_value &&
                std::abs(weight->GetPropertyValueInContainer(row) - units * unit_weight) <= 1e-9;
        }

        void write(void* row, int units) const
        {
            quantity->SetPropertyValueInContainer(row, units);
            value->SetPropertyValueInContainer(row, units * unit_value);
            weight->SetPropertyValueInContainer(row, units * unit_weight);
        }
    };

    int merge_supply(const Lua& lua)
    {
        const auto fail = [&](std::string_view reason) { return result(lua, false, reason); };
        if (!ready() || lua.get_stack_size() != 5 || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_integer(3) || !lua.is_string(4) || !lua.is_string(5)) return fail("authored_supply_merge_arguments");
        const auto pawn_address = static_cast<Address>(lua.get_integer());
        const auto save_address = static_cast<Address>(lua.get_integer());
        const auto escrow_address = static_cast<Address>(lua.get_integer());
        auto* scope = select_source(lua);
        Guid source_id{};
        if (!parse_guid(lua.get_string(), source_id)) return fail("authored_supply_merge_source_guid_unqualified");
        RowSchema rows;
        TapeStores stores{rows};
        auto* pawn = live_address(pawn_address, find<U::UClass>(pawn_path));
        auto* target = object(pawn, STR("Save"));
        if (!scope || !scope->profile || !scope->profile->stacked_supply() || !scope->profile->stack_units ||
            address(target) != save_address || !authorized(*scope, pawn, target))
            return fail("authored_supply_merge_authority_unavailable");
        const auto& profile = *scope->profile;
        if (scope->merged_source != Guid{}) return fail("mutation_unverified_authored_supply_merge_reentered");
        auto* world = scope->world.Get();
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* canonical = object(instance, STR("SaveSlot_Ref"));
        const auto owner_current = [&] {
            return authorized(*scope, pawn, target) && object(world, STR("OwningGameInstance")) == instance &&
                object(instance, STR("SaveSlot_Ref")) == canonical &&
                (target == canonical || silverfish::native_guest_regen::qualifies_detached_guest(pawn, target, canonical));
        };
        if (!owner_current() || !rows.bind() || !stores.valid())
            return fail("authored_supply_merge_inventory_unqualified");
        auto* escrow = isolated(escrow_address, rows);
        auto* actor = scope->actor.Get();
        if (!escrow || escrow == target || !actor) return fail("authored_supply_merge_escrow_unavailable");
        auto* type = actor->GetClassPrivate();
        auto* original_data = rows.array->ContainerPtrToValuePtr<void>(target);
        auto* escrow_data = rows.array->ContainerPtrToValuePtr<void>(escrow);
        U::FScriptArrayHelper carried(rows.array, original_data);
        U::FScriptArrayHelper source(rows.array, escrow_data);
        if (carried.Num() < 0 || carried.Num() > max_supply_backpack || source.Num() != 1 ||
            (carried.Num() && source.GetRawPtr(0) == carried.GetRawPtr(0)) ||
            rows.identity(source.GetRawPtr(0)) != source_id || !rows.matches_actor(source.GetRawPtr(0), actor))
            return fail("authored_supply_merge_escrow_unqualified");

        int index = 0;
        while (index < carried.Num() && read(rows.klass, carried.GetRawPtr(index)) != type) ++index;
        if (index == carried.Num())
        {
            U::FScriptArrayHelper equipment(stores.equipment, stores.equipment->ContainerPtrToValuePtr<void>(target));
            if (equipment.Num() < 0 || equipment.Num() > max_supply_backpack)
                return fail("authored_supply_merge_inventory_unqualified");
            for (int slot = 0; slot < equipment.Num(); ++slot)
                if (read(rows.klass, equipment.GetRawPtr(slot)) == type)
                    return fail("authored_supply_merge_equipped_stack_unqualified");
            return result(lua, true, "append");
        }

        auto* selected = carried.GetRawPtr(index);
        const auto stack_id = rows.identity(selected);
        TapeStores::Found incoming, owned;
        if (stack_id == Guid{} || stack_id == source_id ||
            !stores.scan(target, source_id, incoming) || incoming.count != 0 ||
            !stores.scan(target, stack_id, owned) || owned.count != 1 || owned.backpack_row != selected)
            return fail("authored_supply_merge_guid_conflict");
        StockStackValues stats;
        if (!stats.bind(rows, type, profile)) return fail("authored_supply_merge_stock_values_unqualified");
        const int before = stats.quantity->GetPropertyValueInContainer(selected);
        const int difference = *profile.stack_units;
        if (!stats.matches(selected, before) || !stats.matches(source.GetRawPtr(0), difference) ||
            before > (std::numeric_limits<int>::max)() - difference || !stats.units_safe(before + difference))
            return fail("authored_supply_merge_stack_size_unqualified");
        const int after = before + difference;

        std::array<U::UObject*, 4> protected_saves{};
        std::size_t count = 0;
        if (target != canonical) protected_saves[count++] = canonical;
        bool distinct = true;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (candidate == pawn || !exact(candidate, pawn_path) || role(candidate) != 3 ||
                static_cast<U::AActor*>(candidate)->GetWorld() != world) return RC::LoopAction::Continue;
            auto* other = object(candidate, STR("Save"));
            if (!exact(other, save_path) || other == target || other == escrow)
            {
                distinct = false;
                return RC::LoopAction::Break;
            }
            if (std::ranges::find(protected_saves, other) != protected_saves.end()) return RC::LoopAction::Continue;
            if (count == protected_saves.size())
            {
                distinct = false;
                return RC::LoopAction::Break;
            }
            protected_saves[count++] = other;
            return RC::LoopAction::Continue;
        });
        if (!distinct) return fail("authored_supply_merge_save_alias");

        std::array<StackValue, 4> frozen_saves{};
        for (std::size_t position = 0; position < count; ++position)
        {
            auto* other = protected_saves[position];
            auto* other_data = rows.array->ContainerPtrToValuePtr<void>(other);
            U::FScriptArrayHelper other_rows(rows.array, other_data);
            TapeStores::Found other_id;
            if (!stores.scan(other, stack_id, other_id) || other_id.count ||
                !stores.scan(other, source_id, other_id) || other_id.count ||
                other_rows.Num() < 0 || other_rows.Num() > max_supply_backpack ||
                (other_rows.Num() && (other_rows.GetRawPtr(0) == carried.GetRawPtr(0) ||
                                      other_rows.GetRawPtr(0) == source.GetRawPtr(0))))
                return fail("authored_supply_merge_other_owner_conflict");
            frozen_saves[position] = copy_value(rows.array, other_data);
            if (!frozen_saves[position] || !same_backpack(rows, frozen_saves[position].get(), other_data))
                return fail("authored_supply_merge_snapshot_unavailable");
        }
        auto frozen = copy_value(rows.array, original_data);
        auto proposed = copy_value(rows.array, original_data);
        auto frozen_escrow = copy_value(rows.array, escrow_data);
        auto* equipment = stores.equipment->ContainerPtrToValuePtr<void>(target);
        auto frozen_equipment = copy_value(stores.equipment, equipment);
        auto* armor = stores.armor->ContainerPtrToValuePtr<void>(target);
        auto frozen_armor = copy_value(stores.armor, armor);
        auto* helmet = stores.helmet->ContainerPtrToValuePtr<void>(target);
        auto frozen_helmet = copy_value(stores.helmet, helmet);
        if (!frozen || !proposed || !frozen_escrow || !frozen_equipment || !frozen_armor || !frozen_helmet ||
            !same_backpack(rows, frozen.get(), original_data) || !same_backpack(rows, proposed.get(), original_data))
            return fail("authored_supply_merge_snapshot_unavailable");
        const auto unchanged = [&] {
            return same_backpack(rows, frozen_escrow.get(), escrow_data) &&
                stores.equipment->Identical(frozen_equipment.get(), equipment) &&
                rows.identical(frozen_armor.get(), armor) && rows.identical(frozen_helmet.get(), helmet) &&
                [&] {
                    for (std::size_t position = 0; position < count; ++position)
                        if (!same_backpack(rows, frozen_saves[position].get(),
                                           rows.array->ContainerPtrToValuePtr<void>(protected_saves[position]))) return false;
                    return true;
                }();
        };
        if (!unchanged()) return fail("authored_supply_merge_snapshot_unavailable");
        U::FScriptArrayHelper staged(rows.array, proposed.get());
        auto* staged_row = staged.GetRawPtr(index);
        stats.write(staged_row, after);
        const bool stock_agrees = silverfish::loot_escrow::stock_stack_matches(pawn, rows.row, selected, staged_row, difference);
        if (!unchanged() || !same_backpack(rows, frozen.get(), original_data))
            return fail("mutation_unverified_authored_supply_stock_calculation");
        if (!stock_agrees || !owner_current()) return fail("authored_supply_merge_stock_calculation_unqualified");
        rows.array->CopyCompleteValue(original_data, proposed.get());
        if (!owner_current() || !unchanged() || !same_backpack(rows, proposed.get(), original_data))
        {
            if (owner_current())
            {
                rows.array->CopyCompleteValue(original_data, frozen.get());
                if (unchanged() && same_backpack(rows, frozen.get(), original_data))
                    return fail("authored_supply_merge_rolled_back");
            }
            return fail("mutation_unverified_authored_supply_merge");
        }
        scope->merged_source = source_id;
        result(lua, true, "merged");
        lua.set_string(std::format("{:08X}{:08X}{:08X}{:08X}", stack_id[0], stack_id[1], stack_id[2], stack_id[3]));
        lua.set_integer(before);
        lua.set_integer(after);
        return 5;
    }

    U::UWorld* tape_owner_world(U::UObject* pawn, U::UObject* target, U::UObject* canonical,
                              const TapeExchangeProfile& profile)
    {
        if (!pawn || !target || !canonical || !boolean(pawn, STR("Dead"), false) ||
            !boolean(pawn, STR("bActorIsBeingDestroyed"), false) || role(pawn) != 3 || object(pawn, STR("Save")) != target)
            return nullptr;
        auto* world = static_cast<U::AActor*>(pawn)->GetWorld();
        auto* controller = object(pawn, STR("Controller"));
        auto* instance = object(world, STR("OwningGameInstance"));
        auto* driver = object(world, STR("NetDriver"));
        if (!live(world) || world->GetPathName() != profile.world ||
            !exact(instance, instance_path) || object(instance, STR("SaveSlot_Ref")) != canonical ||
            !exact(controller, controller_path) || !boolean(controller, STR("bActorIsBeingDestroyed"), false) ||
            role(controller) != 3 || object(controller, STR("Pawn")) != pawn ||
            static_cast<U::AActor*>(controller)->GetWorld() != world || !live(driver) || object(driver, STR("World")) != world ||
            !field<U::FObjectProperty>(driver, STR("ServerConnection")) || object(driver, STR("ServerConnection")))
            return nullptr;
        auto* player = object(controller, STR("Player"));
        const bool owned = target == canonical ? local_player(controller, player) :
            connection(driver, player) && object(player, STR("PlayerController")) == controller &&
            object(player, STR("OwningActor")) == controller;
        return owned ? world : nullptr;
    }

    bool drill_station_unlocked(U::UObject* canonical, U::UObject* station)
    {
        const U::FName flag{STR("Mosby_DrillTest"), U::FNAME_Find};
        auto* flags = field<U::FMapProperty>(canonical, STR("Flags"));
        auto* key = flags ? U::CastField<U::FNameProperty>(flags->GetKeyProp()) : nullptr;
        auto* value = flags ? U::CastField<U::FIntProperty>(flags->GetValueProp()) : nullptr;
        if (flag.IsNone() || !key || !value || key->GetOffset_Internal() != 0 ||
            key->GetSize() != sizeof(U::FName) || value->GetSize() != sizeof(std::int32_t) ||
            !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
        const auto layout = U::FScriptMap::GetScriptLayout(
            key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return false;
        auto* map = flags->ContainerPtrToValuePtr<U::FScriptMap>(canonical);
        if (!map || map->Num() < 1 || map->Num() > map->GetMaxIndex() || map->GetMaxIndex() > 4096) return false;
        const auto* found = map->FindValue(&flag, layout, [&](const void* raw) { return key->GetValueTypeHash(raw); },
            [&](const void* a, const void* b) { return key->Identical(a, b); });
        if (!found) return false;
        const auto stage = value->GetPropertyValue(found);
        if (stage < 1 || stage > 3) return false;

        auto* product = find<U::UClass>(drill_test_results_tape.product);
        auto* database = field<U::FArrayProperty>(station, STR("Tapes_DataBase"));
        auto* entry = database ? U::CastField<U::FClassProperty>(database->GetInner()) : nullptr;
        if (!product || !entry || !entry->GetMetaClass().Get() || !product->IsChildOf(entry->GetMetaClass().Get())) return false;
        U::FScriptArrayHelper items(database, database->ContainerPtrToValuePtr<void>(station));
        if (items.Num() < 1 || items.Num() > 16) return false;
        int matches = 0;
        for (int index = 0; index < items.Num(); ++index)
            if (entry->GetObjectPropertyValue(items.GetRawPtr(index)) == product) ++matches;
        return matches == 1;
    }

    bool tape_station_reachable(U::UWorld* world, U::UObject* pawn, U::UObject* canonical, const TapeExchangeProfile& profile)
    {
        auto* station = find<U::UObject>(profile.station);
        auto* box = object(station, STR("Box"));
        auto* access = &profile == &drill_instructions_tape
            ? silverfish::native_mindcore::qualified_instructions_cradle(world, canonical, station) : station;
        return exact(station, tape_station_class) && role(station) == 3 &&
            boolean(station, STR("bActorIsBeingDestroyed"), false) && exact(box, STR("/Script/Engine.BoxComponent")) &&
            box->GetOuterPrivate() == station && static_cast<U::AActor*>(station)->GetWorld() == world &&
            static_cast<U::AActor*>(station)->GetLevel() == object(world, STR("PersistentLevel")) && access && in_range(pawn, access) &&
            (&profile != &drill_test_results_tape || drill_station_unlocked(canonical, station));
    }

    bool exclusive_tape_ids(const TapeStores& stores, U::UWorld* world, U::UObject* pawn, U::UObject* target,
                            U::UObject* canonical, const Guid& blank, const Guid& filled)
    {
        const auto free = [&](U::UObject* save) {
            TapeStores::Found left, right;
            return stores.scan(save, blank, left) && stores.scan(save, filled, right) &&
                left.count == 0 && right.count == 0;
        };
        if (target != canonical && !free(canonical)) return false;
        auto* pawn_type = pawn->GetClassPrivate();
        bool unique = true;
        U::UObjectGlobals::ForEachUObject([&](U::UObject* other, int, int) {
            if (other == pawn || !live(other) || other->GetClassPrivate() != pawn_type || role(other) != 3 ||
                static_cast<U::AActor*>(other)->GetWorld() != world) return RC::LoopAction::Continue;
            auto* controller = object(other, STR("Controller"));
            if (!exact(controller, controller_path) || object(controller, STR("Pawn")) != other)
                return RC::LoopAction::Continue;
            auto* save = object(other, STR("Save"));
            unique = save != target && (!exact(save, save_path) || save == canonical || free(save));
            return unique ? RC::LoopAction::Continue : RC::LoopAction::Break;
        });
        return unique;
    }

    struct TapeMutation { bool accepted{}; std::string status; };

    TapeMutation exchange_stock_tape(const TapeExchangeProfile& profile, U::UObject* pawn, U::UObject* target,
        U::UObject* canonical, const RowSchema& rows, const Guid& blank, const Guid& filled, U::UWorld* guest_world = nullptr)
    {
        const auto fail = [&](std::string_view reason) {
            if (const auto at = reason.find("stone_maze"); &profile != &stone_maze_tape && at != reason.npos)
                return TapeMutation{false, std::format("{}{}{}", reason.substr(0, at),
                    profile.reason_prefix, reason.substr(at + 10))};
            return TapeMutation{false, std::string{reason}};
        };
        TapeStores stores{rows};
        if (!stores.valid()) return fail("stone_maze_tape_inventory_schema_unavailable");
        auto* world = guest_world ? guest_world : tape_owner_world(pawn, target, canonical, profile);
        if (!world || (!guest_world && ((&profile == &drill_instructions_tape && target == canonical) ||
            !tape_station_reachable(world, pawn, canonical, profile) ||
            !exclusive_tape_ids(stores, world, pawn, target, canonical, blank, filled))))
            return fail("stone_maze_exact_tape_owner_unavailable");

        auto* blank_class = find<U::UClass>(blank_tape_path);
        auto* filled_class = find<U::UClass>(profile.product);
        auto* base = find<U::UClass>(base_class);
        auto* filled_cdo = filled_class ? filled_class->GetClassDefaultObject().Get() : nullptr;
        auto* blank_cdo = blank_class ? blank_class->GetClassDefaultObject().Get() : nullptr;
        auto* quantity = field<U::FIntProperty>(rows.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        const auto stock_tape = [&](U::UObject* cdo, U::UClass* type) {
            auto* category = field<U::FByteProperty>(cdo, STR("ItemType"));
            return cdo && base && cdo->HasAnyFlags(U::RF_ClassDefaultObject) && cdo->GetClassPrivate() == type &&
                type->IsChildOf(base) && category && category->GetPropertyValueInContainer(cdo) == 9 &&
                boolean(cdo, STR("Stacks"), false);
        };
        TapeStores::Found old, replacement;
        if (!quantity || !stock_tape(blank_cdo, blank_class) || !stock_tape(filled_cdo, filled_class) ||
            !stores.scan(target, blank, old) || !stores.scan(target, filled, replacement))
            return fail("stock_stone_maze_tapes_unavailable");

        if (old.count == 0 && replacement.count == 1 && replacement.backpack_row &&
            rows.matches_actor(replacement.backpack_row, filled_cdo)) return {true, "already_exchanged"};
        if (old.count != 1 || !old.backpack_row || !rows.authored(old.backpack_row, blank_class) ||
            quantity->GetPropertyValueInContainer(old.backpack_row) != 0 || replacement.count != 0)
            return fail("stone_maze_exact_blank_tape_required");

        auto* fn = find<U::UFunction>(default_item_path);
        auto* library = find<U::UObject>(library_path);
        auto* type = parameter<U::FClassProperty>(fn, STR("Item_Class"), 0);
        auto* context = parameter<U::FObjectProperty>(fn, STR("__WorldContext"), sizeof(void*));
        auto* output = parameter<U::FStructProperty>(fn, STR("Item"), 2 * sizeof(void*), true);
        if (!fn || !library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            fn->GetNumParms() != 3 || fn->GetReturnProperty() || fn->GetParmsSize() > parameter_capacity ||
            fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !type || type->GetMetaClass().Get() != base ||
            !context || !context->GetPropertyClass().Get() || !pawn->IsA(context->GetPropertyClass().Get()) ||
            !output || output->GetStruct().Get() != rows.type) return fail("stock_tape_conversion_schema_unavailable");
        alignas(std::max_align_t) std::array<std::byte, parameter_capacity> buffer{};
        output->InitializeValue_InContainer(buffer.data());
        const auto release_output = [output](std::byte* memory) { output->DestroyValue_InContainer(memory); };
        const std::unique_ptr<std::byte, decltype(release_output)> initialized(buffer.data(), release_output);
        type->SetObjectPropertyValue(type->ContainerPtrToValuePtr<void>(buffer.data()), filled_class);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(buffer.data()), pawn);
        library->ProcessEvent(fn, buffer.data());
        auto* generated = output->ContainerPtrToValuePtr<void>(buffer.data());
        if (!rows.matches_actor(generated, filled_cdo) ||
            (!guest_world && (tape_owner_world(pawn, target, canonical, profile) != world ||
            !tape_station_reachable(world, pawn, canonical, profile))) ||
            (guest_world && (!live(pawn) || object(pawn, STR("Save")) != target ||
                static_cast<U::AActor*>(pawn)->GetWorld() != world)) ||
            !stores.scan(target, blank, old) || old.count != 1 || !old.backpack_row ||
            !rows.authored(old.backpack_row, blank_class) || quantity->GetPropertyValueInContainer(old.backpack_row) != 0 ||
            !stores.scan(target, filled, replacement) || replacement.count != 0)
            return fail("stock_filled_tape_unverified");
        rows.set_identity(generated, filled);

        const auto destroy_row = [&rows](void* value) { rows.row->DestroyAndFreeValue(value); };
        const std::unique_ptr<void, decltype(destroy_row)> original(rows.row->AllocateAndInitializeValue(), destroy_row);
        if (!original) return fail("stock_blank_tape_backup_unavailable");
        auto* slot = old.backpack_row;
        rows.row->CopyCompleteValue(original.get(), slot);
        if (!rows.identical(original.get(), slot)) return fail("stock_blank_tape_backup_unavailable");
        rows.row->CopyCompleteValue(slot, generated);
        if (stores.scan(target, blank, old) && old.count == 0 && stores.scan(target, filled, replacement) &&
            replacement.count == 1 && replacement.backpack_row == slot && rows.identical(slot, generated))
            return {true, "exchanged"};
        rows.row->CopyCompleteValue(slot, original.get());
        return fail(rows.identical(slot, original.get()) ? "stock_filled_tape_copy_rolled_back" :
            "mutation_unverified_stone_maze_tape_copy");
    }

    template<const TapeExchangeProfile& Profile>
    int exchange_tape(const Lua& lua)
    {
        const auto bad = [&](std::string_view suffix) {
            return result(lua, false, std::format("{}_tape_{}", Profile.reason_prefix, suffix));
        };
        if (!ready() || !env("SILVERFISH_COOP_NATIVE_ZONE") ||
            ((&Profile == &drill_test_results_tape || &Profile == &drill_instructions_tape) &&
                !env("SILVERFISH_COOP_NATIVE_GUEST_SAVE")) || lua.get_stack_size() != 5 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_integer(3) ||
            !lua.is_string(4) || !lua.is_string(5)) return bad("arguments");
        const auto pawn_address = lua.get_integer(), target_address = lua.get_integer(), canonical_address = lua.get_integer();
        Guid blank, filled;
        if (pawn_address <= 0 || target_address <= 0 || canonical_address <= 0 || !parse_guid(lua.get_string(), blank))
            return bad("arguments");
        const auto supplied = lua.get_string();
        if (!parse_guid(supplied, filled) || blank == filled) return bad("arguments");
        RowSchema rows;
        if (!rows.bind()) return bad("inventory_schema_unavailable");
        const auto outcome = exchange_stock_tape(Profile, live_address(static_cast<Address>(pawn_address), find<U::UClass>(pawn_path)),
            live_address(static_cast<Address>(target_address), rows.save), live_address(static_cast<Address>(canonical_address), rows.save),
            rows, blank, filled);
        result(lua, outcome.accepted, outcome.status);
        if (!outcome.accepted) return 2;
        lua.set_string(supplied);
        return 3;
    }

    bool authored_path(std::basic_string_view<U::TCHAR> path)
    {
        if (path == STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.MeleeWep_Spade_C_3") &&
            (env("SILVERFISH_COOP_NATIVE_FIXTURES") || env("SILVERFISH_COOP_NATIVE_HOST_DIG_LIVE_FIXTURES")) &&
            env("SILVERFISH_COOP_HEADLESS"))
            return true;
        return std::ranges::any_of(profiles, [path](const Profile& profile) {
            if (profile.source == "crossroads-old-pipe" && !(env("SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY") &&
                env("SILVERFISH_COOP_NATIVE_FIXTURES") && env("SILVERFISH_COOP_HEADLESS"))) return false;
            return path == profile.actor;
        });
    }

    enum class RespawnSeat { Inactive, Host, Guest };

    struct RespawnLoad
    {
        U::FWorldContext* context{};
        std::wstring package;
        U::FWeakObjectPtr driver, server;
        RespawnSeat seat{};
    } respawn_load;

    U::FWeakObjectPtr respawn_world;
    std::map<std::string, RC::StringType, std::less<>> pending_host_respawns;
    std::set<std::string> host_respawn_hidden;
    constexpr std::size_t maximum_resident_respawns = 2048;
    struct ResidentRespawn
    {
        U::FWeakObjectPtr actor;
        std::string class_path;
        bool available{};
        U::FWeakObjectPtr captured_for;
        std::optional<silverfish::loot_escrow::PlacedStockRow> item;
    };
    std::map<std::string, ResidentRespawn, std::less<>> resident_respawns;
    std::map<U::AActor*, U::FWeakObjectPtr> pending_streamed_respawns;
    std::uint64_t resident_respawn_revision{1};
    bool resident_respawns_dirty{};

    void reset_respawns()
    {
        pending_host_respawns.clear();
        host_respawn_hidden.clear();
        resident_respawns.clear();
        pending_streamed_respawns.clear();
        resident_respawn_revision = 1;
        resident_respawns_dirty = false;
    }

    bool established_server(U::UObject* driver, U::UObject* connection)
    {
        return live(driver) && live(connection) && connection == object(driver, STR("ServerConnection")) &&
            object(connection, STR("Driver")) == driver;
    }

    void begin_respawn_load(U::FWorldContext& context, const U::FURL& url, U::UPendingNetGame* pending)
    {
        respawn_load = {};
        respawn_world.Reset();
        reset_respawns();
        if (url.Map.IsEmpty() || !silverfish::world_path::package(RC::StringViewType{*url.Map})) return;
        if (pending)
        {
            auto* request = reinterpret_cast<U::UObject*>(pending);
            if (!exact(request, STR("/Script/Engine.PendingNetGame"))) return;
            auto* driver = object(request, STR("NetDriver"));
            auto* server = object(driver, STR("ServerConnection"));
            if (established_server(driver, server))
                respawn_load = {&context, *url.Map, driver, server, RespawnSeat::Guest};
        }
        else if (std::ranges::any_of(url.Op, [](const auto& option) { return std::wstring_view{*option} == STR("listen"); }))
        {
            respawn_load = {&context, *url.Map, {}, {}, RespawnSeat::Host};
        }
    }

    RespawnSeat respawn_seat(U::UObject* world, std::wstring_view path)
    {
        auto* driver = object(world, STR("NetDriver"));
        const auto package = path.substr(0, path.rfind(L'.'));
        if (respawn_load.context && respawn_load.package == package)
        {
            if (respawn_load.seat == RespawnSeat::Host) return RespawnSeat::Host;
            auto* pending_driver = respawn_load.driver.Get();
            if ((!driver || driver == pending_driver) && established_server(pending_driver, respawn_load.server.Get()))
                return RespawnSeat::Guest;
        }
        if (!live(driver) || object(driver, STR("World")) != world) return RespawnSeat::Inactive;
        auto* server = object(driver, STR("ServerConnection"));
        if (established_server(driver, server)) return RespawnSeat::Guest;
        return server ? RespawnSeat::Inactive : RespawnSeat::Host;
    }

    void remember_resident_respawn(U::UWorld* world, U::AActor* actor, std::string source, std::string class_path,
        bool available = false)
    {
        if (respawn_world.Get() != world)
        {
            respawn_world = world;
            reset_respawns();
        }
        if (const auto prior = resident_respawns.find(source); prior != resident_respawns.end())
        {
            prior->second = ResidentRespawn{actor, std::move(class_path), available};
        }
        else if (resident_respawns.size() < maximum_resident_respawns)
            resident_respawns.emplace(std::move(source), ResidentRespawn{actor, std::move(class_path), available});
        else return;
        ++resident_respawn_revision;
        resident_respawns_dirty = true;
    }

    std::wstring streamed_temporary_key(std::string_view source)
    {
        // Keep stock daily replenishment, with an identity that includes the streamed package.
        return STR("SFCoopPickup|") + RC::to_wstring(source);
    }

    std::pair<int, int> temporary_activation_state(const TemporaryActivations& temporary, U::UObject* save,
        std::wstring_view key)
    {
        auto rows = temporary.rows(save);
        const int count = rows.Num();
        if (count < 0 || count > TemporaryActivations::max_count) return {-1, -2};
        const int found = temporary.find(rows, key);
        if (found >= 0 && temporary.find(rows, key, found + 1) >= 0) return {count, -2};
        return {count, found};
    }

    void observe_streamed_respawn(U::UWorld* world, U::AActor* actor)
    {
        if (resident_respawn_mode(actor) != 1 || respawn_seat(world, world->GetPathName()) != RespawnSeat::Host) return;
        auto source = resident_binding(world, actor, false);
        if (!source || !source->source.contains('|')) return;
        auto* save = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        if (!exact(save, save_path)) return;
        const TemporaryActivations activations{field<U::FArrayProperty>(save, STR("TempActivations"))};
        if (!activations) return;
        auto rows = activations.rows(save);
        if (rows.Num() < 0 || rows.Num() > TemporaryActivations::max_count) return;
        if (rows.Num() && activations.find(rows, streamed_temporary_key(source->source)) >= 0)
        {
            const U::FWeakObjectPtr observed{actor};
            if (!retire_resident_actor(world, actor, false) || observed.Get() != actor) return;
        }
        remember_resident_respawn(world, actor, std::move(source->source), std::move(source->class_path),
            resident_visible(actor));
    }

    void begin_loose_respawn(Iteration& call, U::UObject* context, U::UFunction* function)
    {
        static const U::FName respawn_name{STR("HandleRespawn")};
        if (!ready() || !function || function->GetFName() != respawn_name ||
            call.OriginalFunctionCallPrevented() || !live(context) || !context->HasAnyFlags(U::RF_WasLoaded)) return;
        auto* base = find<U::UClass>(base_class);
        if (!base || function->GetOuterPrivate() != base || function->GetNumParms() ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !context->IsA(base)) return;
        auto* actor = static_cast<U::AActor*>(context);
        auto* mode = loose_respawn_mode(actor);
        if (!mode || (mode->GetPropertyValueInContainer(actor) == 0 &&
            !boolean(actor, STR("DespawnIfPlayerOwns"), true))) return;
        if (mode->GetPropertyValueInContainer(actor) == 1)
        {
            auto* level = actor->GetLevel();
            auto* world = U::Cast<U::UWorld>(object(level, STR("OwningWorld")));
            if (live(world) && level != object(world, STR("PersistentLevel")))
            {
                const auto seat = respawn_seat(world, world->GetPathName());
                if (seat != RespawnSeat::Inactive && resident_binding(world, actor, false))
                {
                    call.PreventOriginalFunctionCall();
                    if (call.OriginalFunctionCallPrevented() && seat == RespawnSeat::Host)
                        pending_streamed_respawns.insert_or_assign(actor, U::FWeakObjectPtr{actor});
                    return;
                }
            }
        }
        if (auto* resident_world = U::Cast<U::UWorld>(resident_streamed_claims.world.Get());
            resident_world && mode->GetPropertyValueInContainer(actor) == 2 &&
            actor->GetLevel() != object(resident_world, STR("PersistentLevel")) &&
            resident_placement(resident_world, actor, false))
        {
            const auto source = loose_source_key(actor->GetPathName(), resident_world->GetPathName(), true);
            if (!loose_actor_path(source, RC::to_utf8_string(resident_world->GetPathName())).empty())
            {
                // Stock actor-name save flags cannot distinguish this instance from the parent map.
                call.PreventOriginalFunctionCall();
                if (call.OriginalFunctionCallPrevented()) reapply_resident_streamed_claim(resident_world, actor, source);
                return;
            }
        }
        U::UObject* world = actor->GetWorld();
        if (auto* active = loose_world.Get(); active != world && in_loose_level(actor, active)) world = active;
        if (!in_loose_level(actor, world) || !exact(object(world, STR("OwningGameInstance")), instance_path)) return;
        const auto world_path = world->GetPathName();
        if (!silverfish::world_path::object(RC::StringViewType{world_path})) return;
        const auto seat = respawn_seat(world, world_path);
        if (seat == RespawnSeat::Inactive) return;
        const auto path = actor->GetPathName();
        const auto source = loose_source_key(path, world_path, actor->GetLevel() != object(world, STR("PersistentLevel")));
        const auto scope_path = RC::to_utf8_string(world_path);
        const auto item = actor->GetClassPrivate()->GetPathName();
        if (authored_path(path) || loose_actor_path(source, scope_path).empty() || !source_box(actor) ||
            !silverfish::content_paths::item_class(std::basic_string_view{item.data(), item.size()}) ||
            generic_payload_fault(actor, silverfish::stock_cash::is_family(actor->GetClassPrivate()))) return;

        if (source.contains('|') && mode->GetPropertyValueInContainer(actor) != 0)
        {
            // Stock placement keys use the World name and actor leaf, which can be identical
            // for a persistent item and a streamed copy. Apply that copy's co-op ledger instead.
            call.PreventOriginalFunctionCall();
            return;
        }
        if (seat == RespawnSeat::Guest)
        {
            // This stock function only removes placed items. Let the host resolve its
            // ownership and save flags before projecting availability to this guest.
            call.PreventOriginalFunctionCall();
            return;
        }
        if (respawn_world.Get() != world)
        {
            respawn_world = world;
            reset_respawns();
        }
        pending_host_respawns.emplace(source, path);
        if (mode->GetPropertyValueInContainer(actor) == 1 && !source.contains('|') &&
            resident_placement(static_cast<U::UWorld*>(world), actor) &&
            !resident_authored_quest_id(static_cast<U::UWorld*>(world), actor))
        {
            // HandleRespawn can destroy this actor before the current map becomes playable.
            // Keep the qualified occurrence, never the raw object.
            remember_resident_respawn(static_cast<U::UWorld*>(world), actor, source, RC::to_utf8_string(item));
        }
    }

    int read_host_respawn_hidden(const Lua& lua)
    {
        if (!ready() || !loose_host || lua.get_stack_size() != 0) return 0;
        auto* world = loose_world.Get();
        if (!live(world) || respawn_world.Get() != world) return 0;
        // Read after the engine has finished placing actors and retiring any that
        // stock removed during BeginPlay. This also catches pending-kill actors.
        for (const auto& [key, path] : pending_host_respawns)
        {
            auto* actor = find<U::UObject>(path.c_str());
            if (!live(actor) || !boolean(actor, STR("bActorIsBeingDestroyed"), false))
                host_respawn_hidden.insert(key);
            else host_respawn_hidden.erase(key);
        }
        pending_host_respawns.clear();
        std::string paths;
        for (const auto& path : host_respawn_hidden) paths.append(path).append(1, '\n');
        lua.set_string(paths);
        return 1;
    }

    bool apply_loose_view(std::string_view path, Scope& scope)
    {
        auto* actor = static_cast<U::AActor*>(scope.actor.Get());
        const bool hidden = loose_hidden.contains(path);
        if (!scope.host && !scope.profile->quest_id.empty())
        {
            auto found = loose_sources.find(path);
            if (found == loose_sources.end() || !found->second.quest_view) return false;
            auto& loose = found->second;
            scope.claimed = hidden;
            if (!hidden && Clock::now() < loose.quest_view->expires &&
                (!path.contains('|') || (live(actor) && boolean(actor->GetLevel(), STR("bIsVisible"), true)))) return true;
            return retire_quest_view(loose);
        }
        if (!live(actor) || (scope.host && !path.contains('|') && !hidden)) return true;
        if (scope.claimed != hidden ||
            (hidden && (actor->GetActorEnableCollision() || !boolean(actor, STR("bHidden"), true))))
            set_visibility(scope, hidden);
        return true;
    }

    LooseSource* enrolled_loose_actor(U::UObject* actor)
    {
        auto found = loose_by_actor.find(actor);
        return found != loose_by_actor.end() && found->second->scope.actor.Get() == actor ? found->second : nullptr;
    }

    bool immutable_loose_root(U::UObject* actor, U::UObject* box)
    {
        if (!boolean(actor, STR("Physics"), false) || object(box, STR("AttachParent"))) return false;
        if (auto* value = field<U::FByteProperty>(box, STR("Mobility")))
            return value->GetPropertyValueInContainer(box) == 0; // EComponentMobility::Static
        auto* mobility = field<U::FEnumProperty>(box, STR("Mobility"));
        auto* byte = mobility ? U::CastField<U::FByteProperty>(mobility->GetUnderlyingProperty()) : nullptr;
        return byte && byte->GetPropertyValue(mobility->ContainerPtrToValuePtr<void>(box)) == 0;
    }

    LooseSource* enroll_loose_actor(U::AActor* actor, U::UClass* base, const Scope& seat)
    {
        auto* world = seat.world.Get();
        if (!live(actor) || !actor->IsA(base) || !in_loose_level(actor, world) ||
            !actor->HasAnyFlags(U::RF_WasLoaded) || !boolean(actor, STR("bActorIsBeingDestroyed"), false)) return nullptr;
        if (auto* existing = enrolled_loose_actor(actor))
        {
            if (existing->carry_candidate && !existing->carry_enrolled)
                loose_carry_pending.emplace(existing->profile.source);
            if (seat.host && !existing->profile.quest_id.empty())
                apply_loose_view(existing->profile.source, existing->scope);
            return existing;
        }
        auto* box = source_box(actor);
        if (!box) return nullptr;
        const auto path = actor->GetPathName();
        const bool streamed = actor->GetLevel() != object(world, STR("PersistentLevel"));
        const auto source = loose_source_key(path, seat.profile->world, streamed);
        if (loose_actor_path(source, RC::to_utf8_string(seat.profile->world)).empty()) return nullptr;
        const auto quest = quest_placement_id(actor);
        const bool collision = actor->GetActorEnableCollision();
        const bool hidden = boolean(actor, STR("bHidden"), true);
        if (!quest && (!collision || !boolean(actor, STR("bHidden"), false)) &&
            (seat.host || (!loose_hidden.contains(source) && !remotely_hidden_loose(actor)))) return nullptr;
        const auto class_path = actor->GetClassPrivate()->GetPathName();
        if (authored_path(path) ||
            !silverfish::content_paths::item_class(std::basic_string_view{class_path.data(), class_path.size()})) return nullptr;
        const bool cash = silverfish::stock_cash::is_family(actor->GetClassPrivate());
        if (generic_payload_fault(actor, cash)) return nullptr;
        std::optional<QuestPlacementView> view;
        if (quest && !seat.host)
        {
            const auto pose = read_drop_pose(actor);
            if (!finite_drop_pose(pose)) return nullptr;
            view.emplace(QuestPlacementView{.baseline = pose});
        }

        auto [entry, _] = loose_sources.try_emplace(source);
        auto& loose = entry->second;
        if (loose.quest_view)
        {
            retire_quest_view(loose, true);
            guest_quest_sources.erase(&loose);
        }
        if (auto stale = loose_by_actor.find(loose.indexed_actor); stale != loose_by_actor.end() && stale->second == &loose)
            loose_by_actor.erase(stale);
        loose.world = seat.profile->world;
        loose.actor = path;
        loose.item_class = class_path;
        loose.item_class_utf8 = RC::to_utf8_string(class_path);
        loose.quest_id = quest ? RC::to_utf8_string(quest->ToString()) : std::string{};
        loose.profile = {.source = entry->first, .world = loose.world.c_str(), .actor = loose.actor.c_str(),
            .item_class = loose.item_class.c_str(), .stock_cash = cash, .discovered = true, .quest_id = loose.quest_id};
        loose.scope = {seat.world.Get(), seat.pawn.Get(), actor, box, seat.controller.Get(), seat.driver.Get(), &loose.profile,
            seat.host, false, quest ? collision : true, quest && hidden};
        loose.quest_view = view;
        loose.indexed_actor = actor;
        loose_by_actor.insert_or_assign(actor, &loose);
        if (view) guest_quest_sources.insert(&loose);
        loose.static_position = immutable_loose_root(actor, box) ? std::optional{actor->K2_GetActorLocation()} : std::nullopt;
        loose.carry_candidate = seat.host && !cash && carryable_placed_item(actor);
        loose.carry_enrolled = false;
        if (loose.carry_candidate) loose_carry_pending.emplace(entry->first);
        apply_loose_view(source, loose.scope);
        return &loose;
    }

    Scope* loose_actor_scope(U::UObject* actor)
    {
        auto* world = loose_world.Get();
        if (!world || !live(actor) || !actor->HasAnyFlags(U::RF_WasLoaded)) return nullptr;
        auto* loose = enrolled_loose_actor(actor);
        if (!loose)
        {
            // A player can reach an authored item before its part of the
            // discovery sweep runs. Qualify that exact stock actor on demand.
            auto* base = find<U::UClass>(base_class);
            auto* pawn = loose_pawn.Get();
            if (!base || !pawn || !actor->IsA(base)) return nullptr;
            const auto world_path = world->GetPathName();
            const Profile seat_profile{.world = world_path.c_str()};
            const Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
                object(world, STR("NetDriver")), &seat_profile, loose_host};
            if (!local_scope(seat)) return nullptr;
            loose = enroll_loose_actor(static_cast<U::AActor*>(actor), base, seat);
        }
        if (!loose) return nullptr;
        auto& scope = loose->scope;
        return local_scope(scope) && exact_source(actor, scope.world.Get(), *scope.profile) &&
            source_box(actor) == scope.box.Get() ? &scope : nullptr;
    }

    int set_guest_loose_view(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        if (!ready() || count < 3 || count > 66 || !lua.is_integer(1) || !lua.is_bool(2))
            return result(lua, false, "loose_pickup_projection_arguments");
        const auto generation = lua.get_integer();
        const bool hidden = lua.get_bool();
        auto* world = loose_world.Get();
        auto* pawn = loose_pawn.Get();
        if (generation <= 0 || static_cast<std::uint64_t>(generation) != loose_generation ||
            !live(world) || !live(pawn))
            return result(lua, false, "loose_pickup_projection_scope_changed");
        const auto world_path = world->GetPathName();
        const Profile seat_profile{.world = world_path.c_str()};
        const Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), &seat_profile, loose_host};
        if (!local_scope(seat)) return result(lua, false, "loose_pickup_projection_scope_changed");

        const auto area = RC::to_utf8_string(world_path);
        std::vector<std::string> paths;
        paths.reserve(count - 2);
        for (int index = 3; index <= count; ++index)
        {
            if (!lua.is_string()) return result(lua, false, "loose_pickup_projection_arguments");
            std::string path{lua.get_string()};
            if (loose_actor_path(path, area).empty())
                return result(lua, false, "loose_pickup_projection_source");
            paths.push_back(std::move(path));
        }

        for (const auto& path : paths)
        {
            bool was_hidden{};
            if (hidden) loose_hidden.insert(path);
            else was_hidden = loose_hidden.erase(path) != 0;
            if (auto found = loose_sources.find(path); found != loose_sources.end())
            {
                auto& scope = found->second.scope;
                if (was_hidden && scope.host && !path.contains('|') && scope.claimed)
                    set_visibility(scope, false);
                else if (!apply_loose_view(path, scope))
                    return result(lua, false, "quest_placement_visibility_unverified");
            }
        }
        return result(lua, true, "loose_pickup_projection_applied");
    }

    int discover_loose(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_bool(2)) return 0;
        const auto requested = static_cast<Address>(lua.get_integer());
        auto* pawn = address(loose_pawn.Get()) == requested ? loose_pawn.Get() : live_address(requested, find<U::UClass>(pawn_path));
        const bool host = lua.get_bool();
        auto* world = pawn ? static_cast<U::AActor*>(pawn)->GetWorld() : nullptr;
        if (!live(world)) return 0;
        const auto world_path = world->GetPathName();
        if (!silverfish::world_path::object(RC::StringViewType{world_path})) return 0;
        const Profile seat_profile{.world = world_path.c_str()};
        Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), &seat_profile, host};
        if (!local_scope(seat)) return 0;
        if (loose_pawn.Get() != pawn || loose_world.Get() != world || loose_host != host)
        {
            clear_loose();
            ++loose_generation;
            loose_pawn = pawn;
            loose_world = world;
            loose_host = host;
        }
        for (auto* loose : guest_quest_sources)
            apply_loose_view(loose->profile.source, loose->scope);
        const auto now = Clock::now();
        auto* base = find<U::UClass>(base_class);
        if (!base) return 0;
        const bool rescan = next_loose_candidate == loose_candidates.size() && now >= loose_rescan;
        if (rescan)
        {
            loose_rescan = now + loose_scan_interval;
            loose_candidates.clear();
            next_loose_candidate = 0;
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, base, actors);
            loose_candidates.reserve(actors.size());
            for (auto* actor : actors)
                if (live(actor) && actor->HasAnyFlags(U::RF_WasLoaded))
                    loose_candidates.emplace_back(actor);
        }
        const auto cutoff = Clock::now() + loose_scan_budget;
        const auto first = next_loose_candidate;
        const auto limit = std::min(loose_candidates.size(), first + loose_scan_limit);
        while (next_loose_candidate < limit)
        {
            auto* actor = static_cast<U::AActor*>(loose_candidates[next_loose_candidate++].Get());
            auto* loose = enroll_loose_actor(actor, base, seat);
            if (host && loose && !loose->profile.quest_id.empty())
                pending_quest_placements.emplace_back(actor);
            if (Clock::now() >= cutoff) break;
        }
        if (host && next_loose_candidate == loose_candidates.size() && (rescan || first != next_loose_candidate))
        {
            quest_placements.swap(pending_quest_placements);
            pending_quest_placements.clear();
            quest_placements_at = Clock::now();
        }

        std::string carry_paths;
        for (int count = 0; count < 8 && !loose_carry_pending.empty(); ++count)
        {
            auto next = loose_carry_pending.begin();
            if (const auto found = loose_sources.find(*next); found != loose_sources.end())
                carry_paths += RC::to_utf8_string(found->second.actor);
            carry_paths += '\n';
            loose_carry_pending.erase(next);
        }

        lua.set_integer(static_cast<std::int64_t>(loose_sources.size()));
        lua.set_string(carry_paths);
        lua.set_integer(static_cast<std::int64_t>(loose_generation));
        return 3;
    }

    int read_quest_placements(const Lua& lua)
    {
        if (!ready() || !loose_host || !quest_placement_enabled() || quest_placements_at == Clock::time_point{} ||
            Clock::now() - quest_placements_at >= loose_scan_interval * 2 ||
            lua.get_stack_size() != 1 || !lua.is_integer()) return 0;
        const auto pointer = static_cast<Address>(lua.get_integer());
        auto* pawn = loose_pawn.Get();
        auto* world = loose_world.Get();
        if (!live(pawn) || address(pawn) != pointer || !live(world)) return 0;
        const auto world_path = world->GetPathName();
        const Profile seat_profile{.world = world_path.c_str()};
        const Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), &seat_profile, true};
        if (!local_scope(seat)) return 0;
        auto* save = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        if (!live(save) || object(pawn, STR("Save")) != save) return 0;
        const auto world_utf8 = RC::to_utf8_string(world_path);
        std::string rows;
        std::size_t published = 0;
        for (const auto& candidate : quest_placements)
        {
            auto* loose = enrolled_loose_actor(candidate.Get());
            if (!loose || loose->profile.quest_id.empty() || loose_hidden.contains(loose->profile.source) ||
                loose->scope.claimed || !same_pickup_seat(loose->scope, seat) ||
                !available_source(loose->scope)) continue;
            // An incomplete census would retire still-active placements on the guest.
            if (++published > quest_placement_snapshot_limit) return 0;
            const auto pose = read_drop_pose(static_cast<U::AActor*>(loose->scope.actor.Get()));
            std::format_to(std::back_inserter(rows),
                "native-authored-quest-placement\t{}\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.4f}\t{:.6f}\t{:.6f}\t{:.6f}\n",
                world_utf8, loose->profile.source, loose->profile.quest_id, loose->item_class_utf8,
                pose[0], pose[1], pose[2], pose[3], pose[4], pose[5], pose[6], pose[7], pose[8]);
        }
        lua.set_string(rows);
        return 1;
    }

    int acknowledge_loose_carry(const Lua& lua)
    {
        if (!ready() || !loose_host || lua.get_stack_size() != 2 || !lua.is_string() || !lua.is_integer(2)) return 0;
        const auto pointer = static_cast<Address>(lua.get_integer(2));
        const auto path = RC::to_wstring(lua.get_string());
        auto* actor = find<U::UObject>(path.c_str());
        if (address(actor) == pointer && live(actor))
        {
            auto* loose = enrolled_loose_actor(actor);
            if (loose && loose->carry_candidate && local_scope(loose->scope) &&
                boolean(actor, STR("bReplicates"), true) && boolean(actor, STR("bReplicateMovement"), true))
                loose->carry_enrolled = true;
        }
        return 0;
    }

    int describe_loose(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 1 || !lua.is_string()) return 0;
        const auto requested = lua.get_string();
        auto* world = loose_world.Get();
        if (!live(world)) return 0;
        // Claims carried across visits can arrive before the actor is live.
        // Discovery and stock input provide qualified weak references for both level types.
        const auto found = loose_sources.find(requested);
        if (found == loose_sources.end()) return 0;
        const auto& scope = found->second.scope;
        auto* actor = scope.actor.Get();
        if (!live(actor) || !scope.profile || scope.profile->source != requested || !scope.profile->discovered ||
            (scope.claimed ? !local_scope(scope) || !in_loose_level(static_cast<U::AActor*>(actor), world) : !available(scope)))
            return 0;
        auto* mode = loose_respawn_mode(actor);
        if (!mode) return 0;
        lua.set_string(found->second.item_class_utf8);
        lua.set_integer(scope.profile->quest_id.empty() ? mode->GetPropertyValueInContainer(actor) : 2);
        lua.set_bool(scope.claimed);
        lua.set_bool(scope.profile->stock_cash);
        if (scope.profile->quest_id.empty()) lua.set_nil();
        else lua.set_string(scope.profile->quest_id);
        RC::LuaType::auto_construct_object(lua, actor);
        return 6;
    }

    int diagnose_loose(const Lua& lua)
    {
        if (!ready() || !headless() || lua.get_stack_size() != 1 || !lua.is_string()) return 0;
        auto* world = loose_world.Get();
        if (!live(world)) return 0;
        const auto raw = loose_actor_path(lua.get_string(), RC::to_utf8_string(world->GetPathName()));
        if (raw.empty()) return 0;
        const auto path = RC::to_wstring(raw);
        auto* source = find<U::UObject>(path.c_str());
        auto* actor_type = find<U::UClass>(STR("/Script/Engine.Actor"));
        const auto report = [&](const char* fault) { lua.set_string(fault); return 1; };
        if (!live(source) || !actor_type || !source->IsA(actor_type) || !boolean(source, STR("bActorIsBeingDestroyed"), false))
            return report("actor_absent");
        auto* actor = static_cast<U::AActor*>(source);
        if (!in_loose_level(actor, world))
            return report("different_level");
        if (authored_path(path)) return report("dedicated_pickup_route");
        if (!source_box(actor)) return report("unqualified_root");
        if (!actor->GetActorEnableCollision() || !boolean(actor, STR("bHidden"), false)) return report("hidden_or_disabled");
        if (const auto* reason = generic_payload_fault(actor, silverfish::stock_cash::is_family(actor->GetClassPrivate())))
            return report(reason);
        return report("stock_item_available");
    }

    int nearby_loose_status_rows(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 3 || !lua.is_string(1) ||
            !lua.is_integer(2) || !lua.is_integer(3)) return 0;
        const auto map = lua.get_string();
        const auto requested_pawn = static_cast<Address>(lua.get_integer());
        const auto generation = lua.get_integer();
        auto* pawn = loose_pawn.Get();
        auto* world = loose_world.Get();
        if (!live(pawn) || address(pawn) != requested_pawn || !live(world) || generation <= 0 ||
            static_cast<std::uint64_t>(generation) != loose_generation || !silverfish::world_path::package(map)) return 0;
        const auto expected = RC::to_wstring(std::string{map} + '.' + std::string{map.substr(map.rfind('/') + 1)});
        const Profile seat_profile{.world = expected.c_str()};
        const Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), &seat_profile, loose_host};
        if (!local_scope(seat)) return 0;

        auto center = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
        struct Nearby
        {
            double distance;
            const LooseSource* source;
            U::FVector position;
        };
        std::vector<Nearby> nearby;
        for (auto& [path, loose] : loose_sources)
        {
            auto& scope = loose.scope;
            auto* actor = static_cast<U::AActor*>(scope.actor.Get());
            if (!live(actor) || !same_pickup_seat(scope, seat) ||
                (path.contains('|') && !boolean(actor->GetLevel(), STR("bIsVisible"), true))) continue;
            // The ledger stays active even when the source is outside the reported nearby list.
            apply_loose_view(path, scope);
            auto at = scope.hidden_at ? *scope.hidden_at :
                loose.static_position ? *loose.static_position : actor->K2_GetActorLocation();
            const auto dx = at.GetX() - center.GetX(), dy = at.GetY() - center.GetY(), dz = at.GetZ() - center.GetZ();
            const auto distance = dx * dx + dy * dy + dz * dz;
            if (std::isfinite(distance) && distance <= 1800.0 * 1800.0)
                nearby.push_back({distance, &loose, at});
        }
        std::ranges::sort(nearby, {}, &Nearby::distance);
        std::string rows;
        int remaining = 48;
        for (auto& [_, source, at] : nearby)
        {
            if (remaining == 0) break;
            const auto& scope = source->scope;
            auto* actor = scope.actor.Get();
            auto* mode = loose_respawn_mode(actor);
            if (!mode) continue;
            // Unreal can deliver the host's hidden flag ahead of the pickup ledger.
            // Keep the registered replica eligible for the local visibility update.
            const bool awaiting_claim = !scope.host && remotely_hidden_loose(actor);
            if (!scope.claimed && !available_source(scope) && !awaiting_claim) continue;
            // Dormant or unavailable actors do not use the published row budget.
            --remaining;
            if (!rows.empty()) rows.push_back('\n');
            std::format_to(std::back_inserter(rows), "native-loose-pickup\t{}\t{}\t{}\t{}\t{}\t{:.3f}\t{:.3f}\t{:.3f}",
                map, scope.profile->source, source->item_class_utf8,
                scope.profile->quest_id.empty() ? mode->GetPropertyValueInContainer(actor) : 2,
                scope.claimed ? "claimed" : "available", at.GetX(), at.GetY(), at.GetZ());
        }
        lua.set_string(rows);
        return 1;
    }

    Scope pickup_seat(Address pointer, bool host)
    {
        auto* pawn = local_pickup_pawn(pointer, host);
        auto* world = pawn ? static_cast<U::AActor*>(pawn)->GetWorld() : nullptr;
        return {world, pawn, nullptr, nullptr, object(pawn, STR("Controller")), object(world, STR("NetDriver")), nullptr, host};
    }

    std::string bind_source(Scope& scope, Scope seat, const Profile& profile, U::AActor* actor)
    {
        if (const auto* fault = source_fault(actor, seat.world.Get(), profile))
        {
            if (live(actor) && std::string_view(fault) == "authored_pickup_stock_placement_unqualified")
            {
                auto point = actor->K2_GetActorLocation();
                return std::format("{}:{:.1f},{:.1f},{:.1f}", fault, point.GetX(), point.GetY(), point.GetZ());
            }
            return fault;
        }
        auto* box = source_box(actor);
        if (!box) return "authored_pickup_stock_root_box_unqualified";
        if (!interaction(profile.stock_cash)) return "authored_pickup_stock_interaction_unqualified";
        if (!actor->GetActorEnableCollision() || !boolean(actor, STR("bHidden"), false))
            return "authored_pickup_stock_visibility_unqualified";
        seat.profile = &profile;
        seat.actor = actor;
        seat.box = box;
        seat.original_collision = true;
        seat.original_hidden = false;
        if (profile.dead_drop && (!present_drop(seat) || !drop_gate(seat)))
            return "authored_pickup_dead_drop_inactive";
        scope = seat;
        return {};
    }

    int set_scope(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_bool(2))
            return result(lua, false, "authored_pickup_scope_arguments");
        const auto ptr = static_cast<Address>(lua.get_integer());
        const auto host = lua.get_bool();
        auto* selected = select_source(lua);
        if (!selected || (selected->profile && selected->profile->discovered))
            return result(lua, false, "authored_pickup_source_unknown");
        auto& scope = *selected;
        if (address(scope.pawn.Get()) == ptr && host == scope.host && local_scope(scope))
            return result(lua, true, "authored_pickup_scope_bound");
        clear(scope);
        const auto& profile = profiles[static_cast<std::size_t>(selected - scopes.data())];
        auto* actor = find<U::AActor>(profile.actor);
        // An absent stock actor cannot bind. Revisit it when it respawns.
        if (!live(actor))
            return result(lua, false, "authored_pickup_stock_actor_identity_unqualified");
        auto seat = pickup_seat(ptr, host);
        auto* world = seat.world.Get();
        if (!live(world) || world->GetPathName() != profile.world)
            return result(lua, false, "authored_pickup_source_world_unavailable");
        seat.profile = &profile;
        if (!local_scope(seat)) return result(lua, false, "authored_pickup_local_controller_unavailable");
        const auto fault = bind_source(scope, seat, profile, actor);
        return result(lua, fault.empty(), fault.empty() ? "authored_pickup_scope_bound" : fault);
    }

    int take_press(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 1 || !lua.is_integer()) return 0;
        const auto pawn = static_cast<Address>(lua.get_integer());
        const auto now = Clock::now();
        Scope* selected{};
        const auto consider = [&](Scope& scope) {
            if (!scope.observed.input_pending || now >= scope.observed.expires || address(scope.pawn.Get()) != pawn ||
                !available(scope)) return;
            if (!selected || scope.observed.sequence < selected->observed.sequence) selected = &scope;
        };
        for (auto& scope : scopes) consider(scope);
        for (auto& [_, loose] : loose_sources) consider(loose.scope);
        if (!selected) return 0;
        selected->observed.input_pending = false;
        lua.set_string(selected->profile->source);
        return 1;
    }

    int project(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 2 || !lua.is_bool()) return result(lua, false, "authored_pickup_project_arguments");
        const auto claimed = lua.get_bool();
        auto* scope = select_source(lua);
        const bool verified = scope && set_visibility(*scope, claimed);
        return result(lua, verified, verified ? "authored_pickup_projected" : "authored_pickup_projection_unverified");
    }

    void push_status(const Lua& lua, Scope* scope)
    {
        const bool active = scope && (scope->claimed || (drop_gate(*scope) && quest_placement_active(*scope))) &&
            exact_source(scope->actor.Get(), scope->world.Get(), *scope->profile, !scope->claimed) &&
            (scope->claimed || !scope->profile->dead_drop || present_drop(*scope));
        const bool emitted = active && Clock::now() < scope->observed.expires;
        lua.set_bool(active);
        lua.set_bool(active && scope->claimed);
        lua.set_integer(emitted ? static_cast<std::int64_t>(scope->observed.sequence) : 0);
        lua.set_bool(emitted && scope->observed.fixture);
        lua.set_integer(active && scope->host && scope->profile->stock_cash ? loose_cash_value(scope->actor.Get()) : 0);
    }

    int status(const Lua& lua)
    {
        auto* scope = ready() && lua.get_stack_size() == 1 ? select_source(lua) : nullptr;
        push_status(lua, scope && local_scope(*scope) ? scope : nullptr);
        return 5;
    }

    int sample_authored(const Lua& lua)
    {
        const auto count = lua.get_stack_size() - 2;
        if (!ready() || count <= 0 || static_cast<std::size_t>(count) > scopes.size() ||
            !lua.is_integer(1) || !lua.is_bool(2) || !lua_checkstack(lua.get_lua_state(), count * 6)) return 0;
        const auto pointer = static_cast<Address>(lua.get_integer());
        const bool host = lua.get_bool();
        std::array<Scope*, profiles.size()> requested{};
        for (int index = 0; index < count; ++index)
        {
            if (!lua.is_string()) return 0;
            requested[index] = select_source(lua.get_string(), true);
        }
        auto seat = pickup_seat(pointer, host);
        auto* world = seat.world.Get();
        if (!live(world)) return 0;
        const auto path = world->GetPathName();
        const Profile seat_profile{.world = path.c_str()};
        seat.profile = &seat_profile;
        if (!local_scope(seat)) return 0;
        // Every row observes the same verified seat in this game-thread call.
        for (int index = 0; index < count; ++index)
        {
            auto* scope = requested[index];
            std::string fault;
            if (!scope)
                fault = "authored_pickup_source_unknown";
            else
            {
                const auto& profile = profiles[static_cast<std::size_t>(scope - scopes.data())];
                if (path != profile.world)
                    fault = "authored_pickup_source_world_unavailable";
                else if (scope->world.Get() != world || scope->pawn.Get() != seat.pawn.Get() ||
                    scope->controller.Get() != seat.controller.Get() || scope->driver.Get() != seat.driver.Get() ||
                    scope->host != host || scope->profile != &profile)
                {
                    clear(*scope);
                    fault = bind_source(*scope, seat, profile, find<U::AActor>(profile.actor));
                }
            }
            lua.set_string(fault);
            push_status(lua, fault.empty() ? scope : nullptr);
        }
        return count * 6;
    }

    Scope dead_drop_seat(Address address_value, bool host)
    {
        auto* pawn = local_pickup_pawn(address_value, host);
        auto* world = pawn ? static_cast<U::AActor*>(pawn)->GetWorld() : nullptr;
        const auto* profile = dead_drop_in_world(world);
        if (!profile) return {};
        auto* actor = find<U::AActor>(profile->actor);
        Scope candidate{world, pawn, actor, source_box(actor), object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), profile, host};
        return local_scope(candidate) ? candidate : Scope{};
    }

    int drop_diagnostic(const Lua& lua, std::string_view reason, U::AActor* actor = nullptr)
    {
        lua.set_string("diagnostic");
        lua.set_string("-");
        if (!live(actor))
        {
            lua.set_string(reason);
        }
        else
        {
            auto point = actor->K2_GetActorLocation();
            auto facing = actor->K2_GetActorRotation();
            auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
            const int mode_value = mode ? mode->GetPropertyValueInContainer(actor) : -1;
            lua.set_string(std::format("{}:position={:.2f},{:.2f},{:.2f}:rotation={:.2f},{:.2f},{:.2f}:hidden={}:collision={}:mode={}",
                reason, point.GetX(), point.GetY(), point.GetZ(), facing.GetPitch(), facing.GetYaw(), facing.GetRoll(),
                boolean(actor, STR("bHidden"), true), actor->GetActorEnableCollision(), mode_value));
        }
        return 3;
    }

    int observe_drop(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 2 || !lua.is_integer() || !lua.is_bool(2)) return 0;
        const auto address_value = static_cast<Address>(lua.get_integer());
        const bool host = lua.get_bool();
        auto state = dead_drop_seat(address_value, host);
        if (!state.profile) return drop_diagnostic(lua, "local_seat");
        const auto now = Clock::now();
        auto* actor = static_cast<U::AActor*>(state.actor.Get());
        if (!host && drop_projection.scope.profile &&
            (!drop_gate(state) || !present_drop(state)) && !settle_drop_projection())
            return drop_diagnostic(lua, "projection_retirement", actor);
        if (!host && actor && !drop_gate(state) && !hidden_drop(actor) && dead_drop_identity(state))
        {
            // Vanilla may show its independently placed copy before the host's view arrives.
            drop_projection.scope = state;
            if (!settle_drop_projection()) return drop_diagnostic(lua, "stock_pose_retirement", actor);
        }
        std::string_view shown;
        std::string_view epoch = "-";
        const auto* fault = actor ? drop_identity_fault(actor, state.world.Get(), *state.profile) : nullptr;
        const auto& bound = scopes[state.profile - profiles.data()];
        if (!actor) shown = "absent";
        else if (fault) return drop_diagnostic(lua, fault, actor);
        else if (host && bound.actor.Get() == actor && bound.claimed)
            shown = "claimed";
        else if (hidden_drop(actor)) shown = "hidden";
        else if (host)
        {
            if (drop_settled_actor.Get() != actor)
            {
                drop_settled_actor = actor;
                drop_settles_at = now + drop_settle;
            }
            if (now < drop_settles_at) return 0;
            if (!drop_gate(state)) return drop_diagnostic(lua, "canonical_quest_inactive", actor);
            else if (const auto* fault = source_fault(actor, state.world.Get(), *state.profile))
                return drop_diagnostic(lua, fault, actor);
            else if (!present_drop(state)) return drop_diagnostic(lua, "stock_world_visibility_or_box", actor);
            else shown = "stock-active";
        }
        else if (drop_gate(state) && present_drop(state))
        {
            shown = "projected";
            epoch = drop_projection.epoch;
        }
        if (shown.empty()) return drop_diagnostic(lua, host ? "stock_pose_or_quest_inactive" : "client_stock_pose", actor);
        if (shown == "stock-active" || shown == "projected")
        {
            const auto pose = read_drop_pose(actor);
            if (!valid_drop_pose(pose)) return drop_diagnostic(lua, "stock_objective_transform_unavailable", actor);
            lua.set_string(shown);
            lua.set_string(epoch);
            for (const auto axis : pose) lua.set_number(axis);
            return 11;
        }
        lua.set_string(shown);
        lua.set_string(epoch);
        return 2;
    }

    bool valid_drop_epoch(std::string_view epoch)
    {
        return epoch.size() == 32 && epoch != "00000000000000000000000000000000" &&
            std::ranges::all_of(epoch, [](char digit) { return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'); });
    }

    std::string guest_quest_world(Address pointer, std::string_view epoch)
    {
        auto* pawn = loose_pawn.Get();
        auto* world = loose_world.Get();
        if (loose_host || !live(pawn) || address(pawn) != pointer || !live(world) ||
            !valid_drop_epoch(epoch) || (!guest_quest_epoch.empty() && guest_quest_epoch != epoch))
            return {};
        const auto path = world->GetPathName();
        const Profile profile{.world = path.c_str()};
        const Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), &profile, false};
        return local_scope(seat) ? RC::to_utf8_string(path) : std::string{};
    }

    bool guest_quest_request(Address pointer, std::string_view source, std::string_view epoch)
    {
        const auto world = guest_quest_world(pointer, epoch);
        return !world.empty() && !loose_actor_path(source, world).empty();
    }

    int project_quest_placement(const Lua& lua)
    {
        if (!ready() || !quest_placement_enabled() || lua.get_stack_size() != 14 || !lua.is_integer(1))
            return result(lua, false, "quest_placement_projection_arguments");
        const auto pointer = static_cast<Address>(lua.get_integer());
        std::array<std::string, 4> request;
        for (auto& field : request)
        {
            if (!lua.is_string()) return result(lua, false, "quest_placement_projection_arguments");
            field = lua.get_string();
        }
        const auto& [source, quest, type, epoch] = request;
        DropPose pose{};
        for (auto& axis : pose)
        {
            if (!lua.is_number()) return result(lua, false, "quest_placement_projection_arguments");
            axis = lua.get_number();
        }
        if (!valid_drop_pose(pose) || !silverfish::content_paths::quest_id(std::string_view{quest}) ||
            !silverfish::content_paths::item_class(std::string_view{type}))
            return result(lua, false, "quest_placement_projection_arguments");
        if (!guest_quest_request(pointer, source, epoch))
            return result(lua, false, "quest_placement_scope_unavailable");
        if (loose_hidden.contains(source))
            return result(lua, false, "quest_placement_already_claimed");
        auto found = loose_sources.find(source);
        if (found == loose_sources.end()) return result(lua, false, "quest_placement_source_unavailable");
        auto& loose = found->second;
        const auto& scope = loose.scope;
        if (!loose.quest_view || scope.claimed || loose.item_class_utf8 != type ||
            loose.profile.quest_id != quest || !local_scope(scope) || !quest_placement_identity(scope))
            return result(lua, false, "quest_placement_source_unavailable");
        auto* placed = static_cast<U::AActor*>(scope.actor.Get());
        auto& view = *loose.quest_view;
        const bool renewing = view.applied && Clock::now() < view.expires &&
            same_placement_pose(read_drop_pose(placed), pose) && boolean(placed, STR("bHidden"), false) &&
            placed->GetActorEnableCollision();
        if (!renewing)
        {
            view.applied = pose;
            if (set_quest_placement_pose(placed, pose))
            {
                placed->SetActorEnableCollision(true);
                placed->SetActorHiddenInGame(false);
            }
            if (!same_placement_pose(read_drop_pose(placed), pose) ||
                !boolean(placed, STR("bHidden"), false) || !placed->GetActorEnableCollision())
            {
                const bool restored = retire_quest_view(loose);
                return result(lua, false, restored ? "quest_placement_projection_refused" :
                    "mutation_unverified_quest_placement_projection");
            }
        }
        view.expires = Clock::now() + quest_placement_lease;
        guest_quest_epoch = epoch;
        return result(lua, true, renewing ? "renewed" : "projected");
    }

    int renew_quest_placements(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        if (!ready() || !quest_placement_enabled() || count < 4 ||
            static_cast<std::size_t>(count - 3) > quest_placement_batch_limit || !lua.is_integer(1) ||
            !lua.is_string(2) || !lua.is_integer(3))
            return result(lua, false, "quest_placement_renew_arguments");
        const auto pointer = static_cast<Address>(lua.get_integer());
        const std::string epoch{lua.get_string()};
        const auto generation = lua.get_integer();
        const auto world = guest_quest_world(pointer, epoch);
        if (world.empty() || guest_quest_epoch != epoch || generation <= 0 ||
            static_cast<std::uint64_t>(generation) != loose_generation)
            return result(lua, false, "quest_placement_scope_unavailable");

        const auto now = Clock::now();
        std::string renewed(count - 3, '0');
        for (int index = 4; index <= count; ++index)
        {
            if (!lua.is_string()) break;
            const std::string source{lua.get_string()};
            if (loose_actor_path(source, world).empty() || loose_hidden.contains(source)) continue;
            const auto found = loose_sources.find(source);
            if (found == loose_sources.end()) continue;
            auto& loose = found->second;
            auto& view = loose.quest_view;
            const auto& scope = loose.scope;
            if (!view || !view->applied || now >= view->expires || scope.claimed ||
                scope.world.Get() != loose_world.Get() || scope.pawn.Get() != loose_pawn.Get() ||
                !quest_placement_identity(scope)) continue;
            auto* placed = static_cast<U::AActor*>(scope.actor.Get());
            if (!same_placement_pose(read_drop_pose(placed), *view->applied) ||
                !boolean(placed, STR("bHidden"), false) || !placed->GetActorEnableCollision()) continue;
            view->expires = now + quest_placement_lease;
            renewed[index - 4] = '1';
        }
        return result(lua, true, renewed);
    }

    int clear_quest_placement(const Lua& lua)
    {
        if (!ready() || !quest_placement_enabled() || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_string(2) || !lua.is_string(3))
            return result(lua, false, "quest_placement_clear_arguments");
        const auto pointer = static_cast<Address>(lua.get_integer());
        const std::string source{lua.get_string()};
        const std::string epoch{lua.get_string()};
        if (!guest_quest_request(pointer, source, epoch))
            return result(lua, false, "quest_placement_scope_unavailable");
        auto found = loose_sources.find(source);
        const bool cleared = found == loose_sources.end() || !found->second.quest_view || retire_quest_view(found->second);
        return result(lua, cleared, cleared ? "cleared" : "mutation_unverified_quest_placement_clear");
    }

    std::string_view apply_drop_projection(const Scope& state, std::string_view epoch, const DropPose& pose)
    {
        if (!valid_drop_pose(pose)) return "dead_drop_projection_transform_unavailable";
        if (!valid_drop_epoch(epoch) || !dead_drop_identity(state))
            return "dead_drop_projection_scope_unavailable";
        auto* actor = static_cast<U::AActor*>(state.actor.Get());
        const auto now = Clock::now();
        const bool renewing = drop_projection.epoch == epoch && drop_gate(state) && present_drop(state);
        if (renewing && same_drop_pose(read_drop_pose(actor), pose))
        {
            drop_projection.pose = pose;
            drop_projection.expires = now + drop_lease;
            return "renewed";
        }
        if (!renewing)
        {
            if (!settle_drop_projection()) return "dead_drop_projection_stock_pose_unavailable";
            if (!hidden_drop(actor))
            {
                drop_projection.scope = state;
                if (!settle_drop_projection()) return "dead_drop_projection_stock_pose_unavailable";
            }
        }
        if (!actor->GetActorEnableCollision()) return "dead_drop_projection_stock_pose_unavailable";
        drop_projection = {state, std::string{epoch}, {}, pose};
        const bool moved = set_quest_placement_pose(actor, pose);
        if (moved) actor->SetActorHiddenInGame(false);
        if (!moved || !present_drop(state) || !same_drop_pose(read_drop_pose(actor), pose))
        {
            const bool restored = settle_drop_projection();
            return restored ? "dead_drop_projection_not_applied" : "mutation_unverified_dead_drop_projection";
        }
        drop_projection.expires = now + drop_lease;
        return "projected";
    }

    int project_drop(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 11 || !lua.is_integer() || !lua.is_string(2))
            return result(lua, false, "dead_drop_projection_arguments");
        const auto address_value = static_cast<Address>(lua.get_integer());
        const std::string epoch{lua.get_string()};
        DropPose pose{};
        for (auto& axis : pose)
        {
            if (!lua.is_number()) return result(lua, false, "dead_drop_projection_arguments");
            axis = lua.get_number();
        }
        const auto status = apply_drop_projection(dead_drop_seat(address_value, false), epoch, pose);
        return result(lua, status == "renewed" || status == "projected", status);
    }

    int clear_drop(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 0) return result(lua, false, "dead_drop_clear_unavailable");
        const bool cleared = settle_drop_projection();
        return result(lua, cleared, cleared ? "cleared" : "mutation_unverified_dead_drop_projection_reset");
    }

    std::string stock_actor_save_flag(U::UObject* actor, U::UObject* world)
    {
        auto* library = find<U::UObject>(code_library);
        auto* function = find<U::UFunction>(stock_actor_id);
        auto* item = parameter<U::FObjectProperty>(function, STR("Actor"), 0);
        auto* world_context = parameter<U::FObjectProperty>(function, STR("__WorldContext"), sizeof(void*));
        auto* identity = parameter<U::FStrProperty>(function, STR("ID"), 2 * sizeof(void*), true);
        alignas(std::max_align_t) std::array<std::byte, 32> buffer{};
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !function ||
            function->GetOuterPrivate() != library->GetClassPrivate() || function->GetNumParms() != 3 ||
            function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || function->GetReturnProperty() ||
            function->GetParmsSize() != buffer.size() || !item || !world_context || !identity ||
            item->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.Actor"))) return {};
        identity->InitializeValue_InContainer(buffer.data());
        const auto destroy = [&identity](std::byte* memory) { identity->DestroyValue_InContainer(memory); };
        const std::unique_ptr<std::byte, decltype(destroy)> initialized(buffer.data(), destroy);
        item->SetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(buffer.data()), actor);
        world_context->SetObjectPropertyValue(world_context->ContainerPtrToValuePtr<void>(buffer.data()), actor);
        library->ProcessEvent(function, buffer.data());
        const auto& key = identity->GetPropertyValue(identity->ContainerPtrToValuePtr<void>(buffer.data()));
        const auto expected = actor->GetName() + STR("-") + world->GetName() + STR("-");
        if (key.Len() != static_cast<int>(expected.size()) || expected != *key) return {};
        return RC::to_utf8_string(expected);
    }

    U::UFunction* stock_resolve_save_mode()
    {
        auto* mark = find<U::UFunction>(resolve_save_mode);
        return mark && mark->GetOuterPrivate() == find<U::UClass>(base_class) && mark->GetNumParms() == 0 &&
            mark->GetParmsSize() == 0 && !mark->GetReturnProperty() &&
            !mark->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? mark : nullptr;
    }

    int claim_cash(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_integer(2))
            return result(lua, false, "authored_cash_claim_arguments");
        const auto pawn_address = lua.get_integer();
        const auto target_address = lua.get_integer();
        auto* scope = select_source(lua);
        auto* pawn = pawn_address > 0 ? live_address(static_cast<Address>(pawn_address), find<U::UClass>(pawn_path)) : nullptr;
        auto* target = object(pawn, STR("Save"));
        if (!scope || !scope->profile || !scope->profile->stock_cash || target_address <= 0 ||
            address(target) != static_cast<Address>(target_address) || !authorized(*scope, pawn, target))
            return result(lua, false, "authored_cash_exact_claimant_unavailable");
        auto* actor = scope->actor.Get();
        auto* instance = object(scope->world.Get(), STR("OwningGameInstance"));
        auto* canonical = object(instance, STR("SaveSlot_Ref"));
        auto* mark = stock_resolve_save_mode();
        silverfish::stock_wallet::Wallet wallet;
        const auto amount = loose_cash_value(actor);
        const bool streamed = scope->profile->source.contains('|');
        const auto flag = streamed ? std::string{"-"} : stock_actor_save_flag(actor, scope->world.Get());
        if (!amount || flag.empty() || !wallet.bind(instance) ||
            object(pawn, STR("As Game Instance FP")) != instance || !mark)
            return result(lua, false, "authored_cash_stock_schema_unqualified");
        const auto key = RC::to_wstring(flag);
        const auto before = wallet.amount(instance);
        if (!streamed && wallet.flag_value(instance, key.c_str()).second)
            return result(lua, false, "authored_cash_stock_flag_already_recorded");
        if (before < 0 || before > (std::numeric_limits<int>::max)() - amount)
            return result(lua, false, "authored_cash_stock_wallet_out_of_range");

        // Persistent items keep the cooked save flag. Streamed copies use their own co-op claim.
        if (!streamed)
        {
            actor->ProcessEvent(mark, nullptr);
            if (wallet.flag_value(instance, key.c_str()) != std::pair{1, true} || wallet.amount(instance) != before ||
                object(instance, STR("SaveSlot_Ref")) != canonical || !authorized(*scope, pawn, target))
                return result(lua, false, "mutation_unverified_authored_cash_flag_readback");
        }
        wallet.change(instance, amount, false);
        const auto after = wallet.amount(instance);
        if (after != before + amount || (!streamed && wallet.flag_value(instance, key.c_str()) != std::pair{1, true}) ||
            object(instance, STR("SaveSlot_Ref")) != canonical || !authorized(*scope, pawn, target) || !set_visibility(*scope, true))
            return result(lua, false, "mutation_unverified_authored_cash_settlement");
        result(lua, true, "cash_credited");
        lua.set_integer(amount);
        lua.set_integer(before);
        lua.set_integer(after);
        lua.set_string(flag);
        return 6;
    }

    std::pair<bool, std::string_view> run_stock_pickup_callback(U::UObject* actor, U::UObject* host,
        U::UObject* world, const PickupListener& match, bool broadcast)
    {
        if (active_pickup_broadcast || !live(actor) || !exact(host, pawn_path) ||
            role(actor) != 3 || role(host) != 3 || pickup_listener(actor) != &match ||
            static_cast<U::AActor*>(actor)->GetWorld() != world || static_cast<U::AActor*>(host)->GetWorld() != world)
            return {false, "authored_pickup_callback_authority_unqualified"};

        auto* level = object(world, STR("PersistentLevel"));
        auto* script = object(level, STR("LevelScriptActor"));
        auto* script_class = find<U::UClass>(match.script_class);
        if (!live(script) || !script_class || script->GetClassPrivate() != script_class ||
            role(script) != 3 || static_cast<U::AActor*>(script)->GetWorld() != world ||
            static_cast<U::AActor*>(script)->GetLevel() != level)
            return {false, "authored_pickup_level_script_unqualified"};
        const U::FName listener_name{match.callback_name, U::FNAME_Find};
        auto* listener = script_class->GetFunctionByNameInChain(listener_name);
        auto* signature = find<U::UFunction>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C:Item_PickedUp__DelegateSignature"));
        auto* property = field<U::FMulticastInlineDelegateProperty>(actor, STR("Item_PickedUp"));
        if (listener_name.IsNone() || !listener || listener->GetOuterPrivate() != script_class ||
            listener->GetNumParms() != 0 || listener->GetReturnProperty() ||
            listener->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !signature || signature->GetNumParms() != 0 ||
            !property || property->GetSize() != sizeof(U::FMulticastScriptDelegate) ||
            property->GetSignatureFunction().Get() != signature)
            return {false, "authored_pickup_callback_layout_unqualified"};
        const auto* delegate = property->ContainerPtrToValuePtr<U::FMulticastScriptDelegate>(actor);
        if (delegate->Num() != 1 || !delegate->Contains(script, listener_name))
            return {false, "authored_pickup_exact_callback_unavailable"};

        auto* receiver = find<U::UObject>(match.receiver);
        if (live(receiver) && (!exact(receiver, match.receiver_class) || role(receiver) != 3 ||
            static_cast<U::AActor*>(receiver)->GetWorld() != world || static_cast<U::AActor*>(receiver)->GetLevel() != level))
            return {false, "authored_pickup_callback_receiver_unqualified"};
        if (match.gold_bag && !live(receiver))
            return {false, "authored_pickup_callback_receiver_unavailable"};
        if (!broadcast) return {true, "verified"};

        PickupBroadcast receipt{script, listener, live(receiver) ? receiver : nullptr, host, match.gold_bag};
        active_pickup_broadcast = &receipt;
        struct ClearBroadcast
        {
            ~ClearBroadcast() { active_pickup_broadcast = nullptr; }
        } clear;
        try
        {
            delegate->ProcessMulticastDelegate<U::UObject>(nullptr);
        }
        catch (const std::exception&)
        {
            return {false, "mutation_unverified_authored_pickup_callback"};
        }
        if (!receipt.entered || (receipt.receiver && !receipt.reaction) || (receipt.gold_bag && !receipt.ping))
            return {false, "mutation_unverified_authored_pickup_callback"};
        return {true, receipt.gold_bag ? "gold_bag_conversation" :
            receipt.receiver ? "officer_reaction" : "officer_absent"};
    }

    int stock_pickup_callback(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 4 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_bool(3))
            return result(lua, false, "authored_pickup_callback_arguments_unqualified");
        const auto pawn_address = static_cast<Address>(lua.get_integer());
        const auto save_address = static_cast<Address>(lua.get_integer());
        const bool broadcast = lua.get_bool();
        auto* scope = select_source(lua);
        auto* pawn = live_address(pawn_address, find<U::UClass>(pawn_path));
        auto* save = object(pawn, STR("Save"));
        if (!scope || !scope->profile || !save_address || address(save) != save_address || !authorized(*scope, pawn, save))
            return result(lua, false, "authored_pickup_callback_authority_unqualified");
        auto* actor = scope->actor.Get();
        const auto* listener = pickup_listener(actor);
        if (!listener) return result(lua, false, "authored_pickup_callback_source_unknown");
        const auto [accepted, status] = run_stock_pickup_callback(actor, scope->pawn.Get(), scope->world.Get(), *listener, broadcast);
        return result(lua, accepted, status);
    }

    int capture(const Lua& lua)
    {
        std::array<Address, 3> supplied{};
        if (!ready() || lua.get_stack_size() != supplied.size() + 1)
            return result(lua, false, "authored_pickup_capture_arguments");
        for (auto& pointer : supplied)
        {
            if (!lua.is_integer()) return result(lua, false, "authored_pickup_capture_arguments");
            pointer = static_cast<Address>(lua.get_integer());
            if (!pointer) return result(lua, false, "authored_pickup_capture_arguments");
        }
        const auto* scope = select_source(lua);
        RowSchema rows;
        auto* pawn = live_address(supplied[0], find<U::UClass>(pawn_path));
        auto* target = object(pawn, STR("Save"));
        if (!scope || scope->profile->stock_cash || address(target) != supplied[1] || !authorized(*scope, pawn, target))
            return result(lua, false, "authored_pickup_exact_claimant_unavailable");
        if (!rows.bind()) return result(lua, false, "authored_pickup_inventory_schema_unavailable");
        if (scope->profile->stack_units && !scope->profile->stacked_supply())
        {
            auto* equipment = field<U::FArrayProperty>(target, STR("PlayerEquipment"));
            auto* equipment_row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
            if (!equipment_row || equipment_row->GetStruct().Get() != rows.type)
                return result(lua, false, "authored_pickup_inventory_schema_unavailable");
            auto* item_class = scope->actor.Get()->GetClassPrivate();
            for (auto* property : {rows.array, equipment})
            {
                U::FScriptArrayHelper items(property, property->ContainerPtrToValuePtr<void>(target));
                if (items.Num() < 0 || items.Num() > 1024)
                    return result(lua, false, "authored_pickup_inventory_schema_unavailable");
                for (int index = 0; index < items.Num(); ++index)
                    if (read(rows.klass, items.GetRawPtr(index)) == item_class)
                        return result(lua, false, "authored_pickup_stock_stack_merge_unqualified");
            }
        }
        auto* scratch = isolated(supplied[2], rows);
        if (!scratch || scratch == target) return result(lua, false, "authored_pickup_isolated_escrow_required");
        Guid guid{};
        const std::string_view detail = convert(rows, pawn, scope->actor.Get(), scratch, guid);
        if (detail != "captured") return result(lua, false, detail);
        result(lua, true, detail);
        lua.set_string(std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]));
        return 3;
    }

    int verify_escrow(const Lua& lua)
    {
        if (!ready() || lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_integer(2))
            return result(lua, false, "authored_pickup_verify_arguments");
        const auto initial = static_cast<Address>(lua.get_integer());
        const auto reloaded = static_cast<Address>(lua.get_integer());
        const auto* scope = select_source(lua);
        RowSchema rows;
        if (!scope || scope->profile->stock_cash || initial == reloaded || !available(*scope) || !scope->host || !rows.bind())
            return result(lua, false, "authored_pickup_verify_schema_unavailable");
        auto* item_class = find<U::UClass>(scope->profile->item_class);
        auto* first = isolated(initial, rows);
        auto* second = isolated(reloaded, rows);
        if (!first || !second) return result(lua, false, "authored_pickup_isolated_escrow_required");
        U::FScriptArrayHelper a(rows.array, rows.array->ContainerPtrToValuePtr<void>(first));
        U::FScriptArrayHelper b(rows.array, rows.array->ContainerPtrToValuePtr<void>(second));
        const bool ok = a.Num() == 1 && b.Num() == 1 && a.GetRawPtr(0) != b.GetRawPtr(0) &&
            rows.authored(a.GetRawPtr(0), item_class) && rows.identical(a.GetRawPtr(0), b.GetRawPtr(0));
        return result(lua, ok, ok ? "identical" : "authored_pickup_escrow_payload_changed");
    }

    int probe(const Lua& lua)
    {
        auto* scope = ready() && lua.get_stack_size() == 1 ? select_source(lua) : nullptr;
        if (!scope || fixture_scope || !headless() || (scope->host && !env("SILVERFISH_COOP_NATIVE_FIXTURES")) ||
            !admit_input(*scope, scope->pawn.Get(), scope->box.Get()))
            return result(lua, false, "authored_pickup_fixture_unavailable");
        auto* fn = interaction(scope && scope->profile && scope->profile->stock_cash);
        if (!fn) return result(lua, false, "authored_pickup_fixture_schema_unavailable");
        auto* actor = scope->actor.Get();
        const auto before = sequence;
        std::array arguments{scope->pawn.Get(), scope->box.Get()};
        fixture_scope = scope;
        actor->ProcessEvent(fn, arguments.data());
        fixture_scope = nullptr;
        const bool ok = sequence == before + 1 && scope->observed.fixture && available(*scope);
        return result(lua, ok, ok ? "authored_pickup_stock_event_vetoed" : "authored_pickup_fixture_unverified");
    }

    int reset(const Lua&)
    {
        if (U::IsInGameThreadRaw()) clear();
        return 0;
    }
}

namespace silverfish::native_authored_pickup
{
    std::string pickup_flag(U::UObject* actor, U::UWorld* world)
    {
        return U::IsInGameThreadRaw() && live(actor) && live(world) ? stock_actor_save_flag(actor, world) : std::string{};
    }

    std::uint64_t resident_stock_respawn_revision(U::UWorld* world)
    {
        return respawn_world.Get() == world ? resident_respawn_revision : 1;
    }

    std::optional<StockRespawnFrame> resident_stock_respawns(U::UWorld* world, U::UObject* pawn, U::UObject* canonical,
        std::uint64_t known_revision)
    {
        if (!ready() || !live(world) || !exact(pawn, pawn_path) || !exact(canonical, save_path) ||
            object(pawn, STR("Save")) != canonical ||
            object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref")) != canonical ||
            respawn_seat(world, world->GetPathName()) != RespawnSeat::Host) return {};
        if (respawn_world.Get() != world)
            return StockRespawnFrame{1, {}};
        bool more_to_capture = false;
        if (resident_respawns_dirty)
        {
            std::size_t captures = 0;
            for (auto& [source, stock] : resident_respawns)
            {
                auto* actor = U::Cast<U::AActor>(stock.actor.Get());
                if (source.contains('|'))
                {
                    // The guest may still have this room loaded. Its last stock outcome
                    // remains valid while the host cannot observe the streamed instance.
                    if (live(actor) && silverfish::native_zone::visible_actor_level(actor, world))
                    {
                        stock.available = boolean(actor, STR("bActorIsBeingDestroyed"), false) && resident_visible(actor);
                        if (!stock.available)
                        {
                            stock.item.reset();
                            stock.captured_for.Reset();
                        }
                        else if (stock.captured_for.Get() != canonical)
                        {
                            if (captures == 24)
                            {
                                more_to_capture = true;
                                continue;
                            }
                            ++captures;
                            stock.captured_for = canonical;
                            stock.item.reset();
                            // Scripted pickups still need their live actor to run the authored callback.
                            auto* quest = field<U::FNameProperty>(actor, STR("Quest_ID"));
                            if ((!quest || quest->GetPropertyValueInContainer(actor).IsNone()) &&
                                !pickup_listener(actor) && !generic_payload_fault(actor, false))
                            {
                                auto captured = loot_escrow::capture_placed_stock_item(pawn, canonical, actor);
                                if (captured && captured->item.class_path == stock.class_path) stock.item = std::move(captured);
                            }
                        }
                    }
                }
                else stock.available = live(actor) && boolean(actor, STR("bActorIsBeingDestroyed"), false);
            }
            resident_respawns_dirty = more_to_capture;
        }
        StockRespawnFrame frame{resident_respawn_revision, {}};
        if (known_revision != frame.revision)
        {
            frame.rows.reserve(resident_respawns.size());
            for (const auto& [source, stock] : resident_respawns)
                frame.rows.push_back({source, stock.class_path, stock.available});
        }
        if (more_to_capture) ++resident_respawn_revision;
        return frame;
    }

    std::string observe_resident_quest_placement(U::UWorld* world, U::UObject* pawn,
        std::string_view map, std::string_view visit, bool host)
    {
        const auto* profile = ready() && valid_drop_epoch(visit) ? dead_drop_in_world(world) : nullptr;
        if (!profile || !exact(pawn, pawn_path)) return {};
        auto* actor = silverfish::native_zone::find_level_actor(world, RC::to_utf8_string(profile->actor));
        Scope state{world, pawn, actor, source_box(actor), object(pawn, STR("Controller")),
            object(world, STR("NetDriver")), profile, host};
        if (!local_scope(state)) return {};

        auto& placement = resident_quest_placement;
        if (placement.visit != visit || !same_pickup_seat(placement.seat, state))
        {
            if (drop_projection.scope.profile && !settle_drop_projection()) return {};
            placement = {state, std::string{visit}};
        }
        else placement.seat = state;
        if (!dead_drop_identity(state)) return {};

        if (!host)
        {
            // The Blueprint can initialize its own random position. A current
            // host projection is the sole position from which this seat can interact.
            if (drop_gate(state) && present_drop(state) &&
                same_drop_pose(read_drop_pose(actor), drop_projection.pose)) return {};
            if (drop_projection.scope.profile && !settle_drop_projection()) return {};
            if (!hidden_drop(actor))
            {
                drop_projection.scope = state;
                (void)settle_drop_projection();
            }
            return {};
        }

        if (!resident_visible(actor)) return {};
        auto* save = object(object(world, STR("OwningGameInstance")), STR("SaveSlot_Ref"));
        if (!exact(save, save_path) || object(pawn, STR("Save")) != save) return {};
        resident_wallet::detail::Flags flags;
        if (!flags.bind(save)) return {};
        if (flags.read(dead_drop_pickup_flag(*profile)))
        {
            (void)retire_resident_actor(world, actor);
            return {};
        }

        if (drop_settled_actor.Get() != actor)
        {
            drop_settled_actor = actor;
            drop_settles_at = Clock::now() + drop_settle;
        }
        if (!drop_gate(state) || !present_drop(state)) return {};
        const auto pose = read_drop_pose(actor);
        if (!valid_drop_pose(pose)) return {};
        std::string row = std::format("native-dead-drop\tstock-active\t{}\t{}\t{}\t-", map,
            RC::to_utf8_string(actor->GetFullName()), RC::to_utf8_string(pawn->GetFullName()));
        for (const double axis : pose) std::format_to(std::back_inserter(row), "\t{:.6f}", axis);
        row.push_back('\n');
        return row;
    }

    std::string_view observe_resident_authored_quests(U::UWorld* world, U::UObject* pawn,
        std::string_view visit, bool host)
    {
        if (!ready() || !quest_placement_enabled() || !valid_drop_epoch(visit) || !live(world) || !live(pawn)) return {};
        auto& state = resident_authored_quests;
        const auto world_path = world->GetPathName();
        const Profile profile{.world = world_path.c_str()};
        Scope seat{world, pawn, nullptr, nullptr, object(pawn, STR("Controller")), object(world, STR("NetDriver")), &profile, host};
        auto* save = resident_quest_save(world, pawn);
        if (!save || !local_scope(seat)) return {};
        if (state.visit != visit || state.save.Get() != save || !same_pickup_seat(state.seat, seat))
        {
            clear_resident_authored_quests();
            state.world_path = world_path;
            state.profile.world = state.world_path.c_str();
            state.seat = seat;
            state.seat.profile = &state.profile;
            state.save = save;
            state.visit = visit;
        }
        discover_resident_authored_quests(world);
        const auto now = Clock::now();
        if (!host || !state.indexed || state.next_candidate != state.candidates.size() || state.overflow) return {};
        if (now < state.next_sample) return state.rows;
        state.next_sample = now + resident_authored_quest_sampling;
        state.rows = "native-authored-quest-sources\t1\n";
        std::array<ResidentAuthoredQuestActor*, resident_authored_quest_row_limit> published{};
        std::size_t count = 0;
        std::size_t captures = 0;
        const auto world_utf8 = RC::to_utf8_string(state.world_path);
        std::string_view last_room;
        bool visible = true;
        for (auto& [source, entry] : state.sources)
        {
            if (entry.retired) continue;
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            if (!actor && !entry.stock) continue;
            const auto room = streamed_quest_room(source);
            if (room != last_room)
            {
                last_room = room;
                visible = room.empty() || silverfish::native_zone::streamed_level_visible(world, room);
            }
            DropPose pose{};
            if (visible)
            {
                if (!actor || !resident_visible(actor) || !active_resident_authored_quest(world, entry) ||
                    !valid_drop_pose(pose = read_drop_pose(actor)))
                {
                    entry.stock.reset();
                    continue;
                }
                if (!room.empty() && !entry.stock && now >= entry.next_capture && captures < 4)
                {
                    ++captures;
                    entry.next_capture = now + resident_authored_quest_lease;
                    auto captured = loot_escrow::capture_placed_stock_item(pawn, save, actor);
                    if (captured && captured->item.class_path == entry.class_path)
                    {
                        if (const auto objective = resident_quest_identity(world, entry, true))
                        {
                            entry.stock = RetainedQuestStock{std::move(*captured), actor->GetClassPrivate(), *objective,
                                std::string{room}, pose};
                            entry.next_capture = {};
                        }
                    }
                }
                if (entry.stock) entry.stock->pose = pose;
            }
            else
            {
                if (!retained_quest_objective(world, entry)) continue;
                pose = entry.stock->pose;
            }
            if (count == published.size())
            {
                // An incomplete census could retire still-active placements on guests.
                state.rows.clear();
                return {};
            }
            std::format_to(std::back_inserter(state.rows), "native-authored-quest-placement\t{}\t{}\t{}\t{}",
                world_utf8, source, entry.quest, entry.class_path);
            for (const double axis : pose) std::format_to(std::back_inserter(state.rows), "\t{:.6f}", axis);
            state.rows.push_back('\n');
            published[count++] = visible ? &entry : nullptr;
        }
        for (std::size_t i = 0; i < count; ++i)
            if (published[i]) published[i]->expires = now + resident_authored_quest_lease;
        return state.rows;
    }

    std::string_view present_resident_authored_quest(U::UWorld* world, U::UObject* pawn, std::string_view visit,
        std::string_view source, std::string_view class_path, std::string_view quest, bool host,
        const std::array<double, 9>* pose, std::uint32_t* lease)
    {
        auto& state = resident_authored_quests;
        if (!ready() || !quest_placement_enabled() || !resident_authored_quest_scope(world, pawn, host) ||
            state.visit != visit) return "native_quest_placement_scope_changed";
        const auto path = loose_actor_path(source, RC::to_utf8_string(state.world_path));
        if (path.empty() || !silverfish::content_paths::item_class(class_path) ||
            !silverfish::content_paths::quest_id(quest)) return "native_quest_placement_identity_unqualified";
        if (pose && (host || !valid_drop_pose(*pose))) return "native_quest_placement_transform_unqualified";
        if (!U::UnrealInitializer::ShouldUseHashTables() || !U::FUObjectHashTables::IsAvailable())
            return "native_quest_placement_actor_pending";
        auto* item = source.contains('|') && !pose
            ? silverfish::native_zone::find_streamed_level_actor(world, path, false)
            : silverfish::native_zone::find_level_actor(world, path);
        if (!live(item))
        {
            if (!host && !pose)
            {
                const auto known = state.sources.find(source);
                if (known == state.sources.end()) return "cleared";
                auto& entry = known->second;
                if (entry.class_path != class_path || entry.quest != quest)
                    return "native_quest_placement_identity_unqualified";
                // A streamed actor can remain alive after its level unloads. End its lease
                // so a reused instance is hidden and restored when its level returns.
                auto* previous = U::Cast<U::AActor>(entry.actor.Get());
                if (!live(previous) || (source.contains('|') && !silverfish::native_zone::loaded_actor_level(previous, world)))
                {
                    entry.expires = {};
                    return "cleared";
                }
            }
            return "native_quest_placement_actor_pending";
        }
        if (RC::to_utf8_string(item->GetPathName()) != path ||
            RC::to_utf8_string(item->GetClassPrivate()->GetPathName()) != class_path)
            return "native_quest_placement_identity_unqualified";
        const auto id = resident_authored_quest_id(world, item, pose != nullptr);
        if (!id || RC::to_utf8_string(id->ToString()) != quest) return "native_quest_placement_identity_unqualified";
        auto* entry = bind_resident_authored_quest(world, item);
        if (!entry) return "native_quest_placement_capacity_unavailable";
        if (!pose)
        {
            const bool streamed_claim = host && source.contains('|');
            if (streamed_claim && !track_resident_streamed_claim(world, source, class_path, false))
                return "native_quest_placement_capacity_unavailable";
            if (!hide_resident_authored_quest(world, *entry)) return "native_quest_placement_view_unverified";
            if (!host) return "cleared";
            if (streamed_claim) (void)track_resident_streamed_claim(world, source, class_path, true);
            entry->retired = true;
            state.rows.clear();
            state.next_sample = {};
            return "retired";
        }
        if (entry->retired) return "native_quest_placement_retired";
        if (lease && resident_quest_lease_serial == (std::numeric_limits<std::uint32_t>::max)())
            return "native_quest_placement_capacity_unavailable";
        if (preview_for(world, item) != resident_previews.end()) return "native_quest_placement_actor_pending";
        auto* actor = static_cast<U::AActor*>(item);
        if (!entry->projected) entry->baseline = read_drop_pose(actor);
        entry->projected = true;
        if (!show_resident_authored_quest(world, *entry, *pose))
        {
            (void)hide_resident_authored_quest(world, *entry);
            return "native_quest_placement_view_unverified";
        }
        entry->applied = *pose;
        entry->expires = Clock::now() + resident_authored_quest_lease;
        if (lease) *lease = entry->lease = ++resident_quest_lease_serial;
        return "placed";
    }

    std::optional<std::vector<std::uint32_t>> renew_resident_authored_quests(U::UWorld* world, U::UObject* pawn,
        std::string_view visit, std::span<const std::uint32_t> leases)
    {
        auto& state = resident_authored_quests;
        if (!ready() || !quest_placement_enabled() || !resident_authored_quest_scope(world, pawn, false) ||
            state.visit != visit || leases.empty() || leases.size() > resident_authored_quest_renewal_batch) return {};
        const auto now = Clock::now();
        std::vector<std::uint32_t> renewed;
        renewed.reserve(leases.size());
        for (auto& [source, entry] : state.sources)
        {
            if (!entry.lease || !entry.projected || entry.retired || now >= entry.expires ||
                !std::ranges::binary_search(leases, entry.lease) || !resident_quest_identity(world, entry, true))
                continue;
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            if (!actor || !resident_visible(actor) || !same_placement_pose(read_drop_pose(actor), entry.applied))
                continue;
            entry.expires = now + resident_authored_quest_lease;
            renewed.push_back(entry.lease);
            if (renewed.size() == leases.size()) break;
        }
        return renewed;
    }

    bool project_resident_quest_placement(U::UWorld* world, U::UObject* pawn, std::string_view visit,
        std::string_view source, std::string_view class_path, const std::array<double, 9>& pose)
    {
        const auto& placement = resident_quest_placement;
        const auto& seat = placement.seat;
        if (!ready() || seat.host || placement.guest_retired || placement.visit != visit ||
            seat.world.Get() != world || seat.pawn.Get() != pawn || !seat.profile || !local_scope(seat) ||
            !exact_drop_source(*seat.profile, source, class_path)) return false;
        const auto result = apply_drop_projection(seat, visit, pose);
        return result == "projected" || result == "renewed";
    }

    std::optional<ResidentSource> resident_source(U::UWorld* world, U::UObject* focus, bool ordinary_persistent)
    {
        if (!ready() || !exact(focus, STR("/Script/Engine.BoxComponent"))) return {};
        auto source = resident_binding(world, focus->GetOuterPrivate());
        if (!source || focus != source->box || (!resident_visible(source->actor) &&
            preview_for(world, source->actor) == resident_previews.end())) return {};
        const auto quest_drop = qualified_drop_profile(world, source->actor);
        const bool authored_quest = !quest_drop && resident_authored_quest_id(world, source->actor).has_value();
        const auto* delegate = pickup_delegate(source->actor);
        const bool scripted = delegate && delegate->IsBound();
        const auto* listener = scripted || ordinary_persistent ? pickup_listener(source->actor) : nullptr;
        if (ordinary_persistent && (source->source.contains('|') || quest_drop || authored_quest || scripted || listener ||
            silverfish::stock_cash::is_family(source->actor->GetClassPrivate()))) return {};
        if (scripted && !listener && !inspect_pickup_callbacks(static_cast<U::AActor*>(source->actor), world, false))
            return {};
        if (quest_drop)
        {
            const auto& placement = resident_quest_placement;
            if ((placement.seat.host ? !drop_gate(placement.seat) :
                placement.guest_retired || !drop_gate(placement.seat) ||
                !same_drop_pose(read_drop_pose(static_cast<U::AActor*>(source->actor)), drop_projection.pose))) return {};
        }
        if (authored_quest)
        {
            const auto& state = resident_authored_quests;
            const auto* entry = current_resident_authored_quest(world, *source);
            if (!entry || entry->retired || !resident_authored_quest_scope(world, state.seat.pawn.Get(), state.seat.host) ||
                (state.seat.host ? !active_resident_authored_quest(world, *entry) :
                    !entry->projected || Clock::now() >= entry->expires || !resident_quest_identity(world, *entry) ||
                    !same_placement_pose(read_drop_pose(static_cast<U::AActor*>(source->actor)), entry->applied))) return {};
        }
        return source;
    }

    std::optional<ResidentSource> resident_nearby_source(U::UWorld* world, U::UObject* screen, U::UObject* pawn,
        const std::array<std::uint32_t, 4>& guid)
    {
        if (!ready() || !exact(screen, inventory_screen) || !exact(pawn, pawn_path) ||
            nearby_viewer(screen) != pawn || static_cast<U::AActor*>(pawn)->GetWorld() != world) return {};
        RowSchema rows;
        if (!rows.bind()) return {};
        const auto selected = nearby_selection(screen, rows, guid);
        if (!selected.matching_row) return {};
        auto source = resident_source(world, source_box(selected.actor));
        return source && in_range(pawn, source->actor) ? std::move(source) : std::nullopt;
    }

    static loot_escrow::ClaimResult claim_unloaded_timed_pickup(U::UWorld* world, U::UObject* pawn,
        U::UObject* save, U::UObject* canonical, std::string_view source, std::string_view class_path,
        int& respawn_mode, bool auto_equip)
    {
        constexpr auto unavailable = "native_placed_pickup_source_unavailable";
        if (!ready() || !live(world) || !source.contains('|') || save == canonical ||
            respawn_world.Get() != world || !exact(canonical, save_path)) return {false, unavailable};
        const auto path = loose_actor_path(source, RC::to_utf8_string(world->GetPathName()));
        if (path.empty()) return {false, unavailable};
        const auto package = path.substr(0, path.find('.'));
        auto* instance = object(world, STR("OwningGameInstance"));
        if (!exact(instance, instance_path)) return {false, unavailable};
        const U::FWeakObjectPtr current_world{world}, canonical_save{canonical}, game_instance{instance};
        const auto same_save = [&] {
            return current_world.Get() == world && respawn_world.Get() == world && canonical_save.Get() == canonical &&
                game_instance.Get() == instance && object(world, STR("OwningGameInstance")) == instance &&
                object(instance, STR("SaveSlot_Ref")) == canonical;
        };
        const auto current = [&]() -> ResidentRespawn* {
            if (!same_save() || silverfish::native_zone::streamed_level_loaded(world, package)) return nullptr;
            const auto found = resident_respawns.find(source);
            if (found == resident_respawns.end()) return nullptr;
            auto& stock = found->second;
            return stock.captured_for.Get() == canonical && stock.available && stock.item &&
                stock.class_path == class_path ? &stock : nullptr;
        };
        const auto* stock = current();
        if (!stock) return {false, unavailable};
        const auto item = *stock->item;
        const TemporaryActivations temporary{field<U::FArrayProperty>(canonical, STR("TempActivations"))};
        if (!temporary) return {false, "native_placed_pickup_temp_activation_schema"};
        const auto key = streamed_temporary_key(source);
        const auto [before, existing] = temporary_activation_state(temporary, canonical, key);
        if (before < 0 || before >= TemporaryActivations::max_count || existing == -2)
            return {false, "native_placed_pickup_temp_activation_schema"};
        if (existing != -1) return {false, "native_placed_pickup_already_claimed"};
        const auto marked = [&] {
            const auto [count, index] = temporary_activation_state(temporary, canonical, key);
            return count == before + 1 && index >= 0;
        };
        bool attempted = false;
        const loot_escrow::PlacedSourceChange change{
            .apply = [&] {
                const auto* entry = current();
                if (!entry || entry->item->item.guid != item.item.guid ||
                    temporary_activation_state(temporary, canonical, key) != std::pair{before, -1}) return false;
                attempted = true;
                auto rows = temporary.rows(canonical);
                temporary.item->SetPropertyValue(rows.GetRawPtr(rows.AddValues(1)), U::FString{key});
                return marked();
            },
            .settled = [&] {
                auto* entry = current();
                if (!entry || entry->item->item.guid != item.item.guid || !marked()) return false;
                entry->available = false;
                entry->item.reset();
                ++resident_respawn_revision;
                return true;
            },
            .restore = [&] {
                if (!attempted) return true;
                if (!same_save()) return false;
                const auto [count, index] = temporary_activation_state(temporary, canonical, key);
                if (count == before + 1 && index >= 0)
                {
                    auto rows = temporary.rows(canonical);
                    rows.RemoveValues(index, 1);
                }
                return temporary_activation_state(temporary, canonical, key) == std::pair{before, -1};
            },
        };
        auto result = loot_escrow::claim_retained_placed_stock_item(world, pawn, save, canonical, item, change, auto_equip);
        if (result.accepted) respawn_mode = 1;
        return result;
    }

    static std::optional<loot_escrow::ClaimResult> claim_retained_quest_pickup(U::UWorld* world, U::UObject* pawn,
        U::UObject* save, U::UObject* canonical, std::string_view source, std::string_view class_path,
        int& respawn_mode, std::string& quest)
    {
        auto& state = resident_authored_quests;
        const auto current = [&]() -> ResidentAuthoredQuestActor* {
            if (state.save.Get() != canonical || !resident_authored_quest_scope(world, state.seat.pawn.Get(), true))
                return nullptr;
            const auto found = state.sources.find(source);
            if (found == state.sources.end() || found->second.class_path != class_path ||
                !retained_quest_objective(world, found->second) ||
                silverfish::native_zone::streamed_level_visible(world, found->second.stock->room)) return nullptr;
            return &found->second;
        };
        const auto* entry = current();
        if (!entry) return {};
        if (!track_resident_streamed_claim(world, source, class_path, false))
            return loot_escrow::ClaimResult{false, "native_placed_pickup_streamed_claim_scope_unavailable"};
        if (resident_streamed_claims.retired.contains(source))
            return loot_escrow::ClaimResult{false, "native_placed_pickup_already_claimed"};
        const auto item = entry->stock->item;
        auto quest_id = entry->quest;
        const auto unchanged = [&]() -> ResidentAuthoredQuestActor* {
            auto* row = current();
            return row && row->quest == quest_id && row->stock->item.item.guid == item.item.guid &&
                !resident_streamed_claims.retired.contains(source) ? row : nullptr;
        };
        // Inventory readback precedes the retirement of this exact world occurrence.
        const loot_escrow::PlacedSourceChange change{
            .apply = [&] { return unchanged() != nullptr; },
            .settled = [&] {
                auto* row = unchanged();
                if (!row || !track_resident_streamed_claim(world, source, class_path, true)) return false;
                row->retired = true;
                row->stock.reset();
                state.rows.clear();
                state.next_sample = {};
                return true;
            },
            .restore = [] { return true; },
        };
        auto result = loot_escrow::claim_retained_placed_stock_item(world, pawn, save, canonical, item, change, false);
        if (result.accepted)
        {
            respawn_mode = 2;
            quest = std::move(quest_id);
        }
        return result;
    }

    loot_escrow::ClaimResult claim_resident(U::UWorld* world, U::UObject* pawn, U::UObject* save,
        U::UObject* canonical, std::string_view source, std::string_view class_path, int& respawn_mode, std::string& quest, bool auto_equip)
    {
        respawn_mode = -1;
        quest.clear();
        if (!exact(pawn, pawn_path) || static_cast<U::AActor*>(pawn)->GetWorld() != world)
            return {false, "native_placed_pickup_source_unavailable"};
        const auto binding = lookup_resident(world, source, class_path);
        if (!binding && save != canonical && source.contains('|'))
        {
            if (auto retained = claim_retained_quest_pickup(world, pawn, save, canonical, source, class_path,
                    respawn_mode, quest)) return std::move(*retained);
            // A guest press can cross a room-visibility change. Keep the original
            // claim in flight within the publication lease while the room is hidden.
            auto& state = resident_authored_quests;
            const auto found = state.sources.find(source);
            if (found != state.sources.end() && !found->second.retired && state.save.Get() == canonical &&
                resident_authored_quest_scope(world, state.seat.pawn.Get(), true) &&
                found->second.class_path == class_path && Clock::now() < found->second.expires)
            {
                const auto& entry = found->second;
                auto* actor = U::Cast<U::AActor>(entry.actor.Get());
                if (actor && !silverfish::native_zone::visible_actor_level(actor, world))
                {
                    const auto objective = resident_quest_identity(world, entry);
                    if (objective && role(actor) == 3 && silverfish::native_stock_quest_journal::active_item_objective(
                        canonical, *objective, actor->GetClassPrivate()))
                        return {false, "native_placed_pickup_quest_room_hidden"};
                }
            }
        }
        if (!binding) return claim_unloaded_timed_pickup(world, pawn, save, canonical, source, class_path,
                                                        respawn_mode, auto_equip);
        if (role(binding->actor) != 3) return {false, "native_placed_pickup_source_unavailable"};

        auto* actor = binding->actor;
        const bool streamed = binding->source.contains('|');
        const auto mode = resident_respawn_mode(actor);
        const bool streamed_timed = streamed && mode == 1;
        if (streamed && !streamed_timed)
        {
            if (!track_resident_streamed_claim(world, source, class_path, false))
                return {false, "native_placed_pickup_streamed_claim_scope_unavailable"};
            if (resident_streamed_claims.retired.contains(source))
                return {false, "native_placed_pickup_already_claimed"};
        }
        if (auto* box = native_stock_prop_motion::authored_item_body(world, actor, true);
            box && (native_stock_prop_motion::ordinary_host_holds_item(world, actor, canonical) ||
                native_stock_host_guest_prop::ordinary_guest_holds_item(world, actor, canonical) ||
                native_anomaly_fields::ordinary_observer_holds_item(world, box)))
            return {false, "native_placed_pickup_source_held"};
        const auto* dead_drop = qualified_drop_profile(world, actor);
        if (dead_drop && (!resident_quest_placement.seat.host || !drop_gate(resident_quest_placement.seat)))
            return {false, "native_placed_pickup_source_unavailable"};
        const bool authored_quest = !dead_drop && resident_authored_quest_id(world, actor).has_value();
        const auto current_authored_quest = [&]() -> ResidentAuthoredQuestActor* {
            auto& state = resident_authored_quests;
            return state.save.Get() == canonical && resident_authored_quest_scope(world, state.seat.pawn.Get(), true)
                ? current_resident_authored_quest(world, *binding) : nullptr;
        };
        std::string authored_quest_id;
        if (authored_quest)
        {
            const auto* entry = current_authored_quest();
            if (!entry || !active_resident_authored_quest(world, *entry))
                return {false, "native_placed_pickup_source_unavailable"};
            authored_quest_id = entry->quest;
        }
        const auto preview = preview_for(world, actor);
        const bool previewed = preview != resident_previews.end();
        if (!(previewed ? resident_retired(actor) : resident_visible(actor)))
            return {false, "native_placed_pickup_already_claimed"};

        auto* instance = object(world, STR("OwningGameInstance"));
        if (!exact(instance, instance_path) || !exact(canonical, save_path) ||
            object(instance, STR("SaveSlot_Ref")) != canonical)
            return {false, "native_placed_pickup_owner_unavailable"};
        const U::FWeakObjectPtr saved_world{world}, saved_actor{actor}, saved_instance{instance},
            saved_canonical{canonical};
        const auto same_save = [&] {
            return saved_world.Get() == world && saved_instance.Get() == instance &&
                saved_canonical.Get() == canonical && object(world, STR("OwningGameInstance")) == instance &&
                object(instance, STR("SaveSlot_Ref")) == canonical;
        };
        const auto* listener = pickup_listener(actor);
        auto* callback_host = listener ? object(instance, STR("As Player FP")) : nullptr;
        const U::FWeakObjectPtr saved_callback_host{callback_host};
        const U::FWeakObjectPtr callback_level{static_cast<U::AActor*>(actor)->GetLevel()};
        std::vector<U::FScriptDelegate> callbacks;
        if (listener)
        {
            const auto [accepted, status] = run_stock_pickup_callback(actor, callback_host, world, *listener, false);
            if (!accepted) return {false, status};
        }
        else if (!inspect_pickup_callbacks(static_cast<U::AActor*>(actor), world, true, &callbacks))
            return {false, "native_placed_pickup_callback_scope_unavailable"};

        resident_wallet::detail::Flags flags;
        U::UFunction* mark{};
        U::FName key;
        const TemporaryActivations temporary{
            mode == 1 ? field<U::FArrayProperty>(canonical, STR("TempActivations")) : nullptr};
        std::wstring activation_key;
        int temporary_before{};
        const auto temporary_state = [&]() -> std::pair<int, int> {
            return temporary_activation_state(temporary, canonical, activation_key);
        };
        if (dead_drop)
        {
            key = dead_drop_pickup_flag(*dead_drop);
            if (key.IsNone() || !flags.bind(canonical)) return {false, "native_placed_pickup_save_flag_schema"};
            if (flags.read(key)) return {false, "native_placed_pickup_already_claimed"};
        }
        else if (mode == 1 && !authored_quest)
        {
            if (!streamed) mark = stock_resolve_save_mode();
            activation_key = streamed ? streamed_temporary_key(binding->source)
                                      : RC::to_wstring(stock_actor_save_flag(actor, world));
            if (!temporary || (!streamed && !mark) || activation_key.empty() ||
                saved_actor.Get() != actor || !same_save())
                return {false, "native_placed_pickup_temp_activation_schema"};
            const auto [count, index] = temporary_state();
            if (count < 0 || count >= TemporaryActivations::max_count)
                return {false, "native_placed_pickup_temp_activation_schema"};
            if (index != -1) return {false, "native_placed_pickup_already_claimed"};
            temporary_before = count;
        }
        else if (mode == 2 && !streamed && !authored_quest)
        {
            mark = stock_resolve_save_mode();
            const auto name = stock_actor_save_flag(actor, world);
            if (!mark || name.empty() || saved_actor.Get() != actor || !same_save())
                return {false, "native_placed_pickup_save_flag_schema"};
            key = U::FName{RC::to_wstring(name).c_str()};
            if (key.IsNone() || !flags.bind(canonical)) return {false, "native_placed_pickup_save_flag_schema"};
            if (flags.read(key)) return {false, "native_placed_pickup_already_claimed"};
        }

        const auto marked = [&] {
            if (authored_quest) return true;
            if (dead_drop) return flags.read(key) == 1;
            if (mode == 1)
            {
                const auto [count, index] = temporary_state();
                return count == temporary_before + 1 && index >= 0;
            }
            return streamed || (mode == 0 && !dead_drop) || flags.read(key) == 1;
        };
        bool attempted_flag = false;
        bool attempted_hide = false;
        ResidentPreview hidden;
        const loot_escrow::PlacedSourceChange change{
            .apply = [&] {
                if (!same_save() || saved_actor.Get() != actor || resident_respawn_mode(actor) != mode ||
                    !(previewed ? resident_retired(actor) : resident_visible(actor))) return false;
                if (authored_quest)
                {
                    const auto* entry = current_authored_quest();
                    if (!entry || entry->quest != authored_quest_id || !active_resident_authored_quest(world, *entry))
                        return false;
                }
                if (dead_drop)
                {
                    if (!drop_gate(resident_quest_placement.seat) || flags.read(key)) return false;
                    attempted_flag = true;
                    if (!flags.write(key, 1) || !marked()) return false;
                }
                if (mark)
                {
                    if (mode == 1 ? temporary_state() != std::pair{temporary_before, -1} : flags.read(key).has_value())
                        return false;
                    // The stock helper marks TempActivations or Flags in memory.
                    attempted_flag = true;
                    actor->ProcessEvent(mark, nullptr);
                    if (!same_save() || !marked() || saved_actor.Get() != actor) return false;
                }
                if (streamed_timed)
                {
                    if (temporary_state() != std::pair{temporary_before, -1}) return false;
                    attempted_flag = true;
                    auto rows = temporary.rows(canonical);
                    temporary.item->SetPropertyValue(rows.GetRawPtr(rows.AddValues(1)), U::FString{activation_key});
                    if (!marked() || saved_actor.Get() != actor) return false;
                }
                if (previewed) return true;
                attempted_hide = true;
                return hide_resident_actor(world, actor, hidden);
            },
            .settled = [&] {
                return same_save() && saved_actor.Get() == actor && resident_respawn_mode(actor) == mode &&
                    resident_retired(actor) && marked();
            },
            .restore = [&] {
                bool flag_restored = !attempted_flag;
                if (attempted_flag && same_save())
                {
                    if (mode == 1 && !dead_drop)
                    {
                        const auto [count, index] = temporary_state();
                        if (count == temporary_before + 1 && index >= 0)
                        {
                            auto rows = temporary.rows(canonical);
                            rows.RemoveValues(index, 1);
                        }
                        flag_restored = temporary_state() == std::pair{temporary_before, -1};
                    }
                    else
                    {
                        const auto observed = flags.read(key);
                        flag_restored = !observed || (observed == 1 && flags.write(key, std::nullopt));
                    }
                }
                const bool view_restored = !attempted_hide || (saved_actor.Get() == actor &&
                    ((resident_visible(actor) && !hidden.visibility.restore_simulation) || restore_resident_visibility(hidden)));
                return flag_restored && view_restored;
            },
        };
        auto* category = field<U::FByteProperty>(actor, STR("ItemType"));
        const int item_type = category ? category->GetPropertyValueInContainer(actor) : -1;
        auto receipt = loot_escrow::claim_placed_stock_item(world, pawn, save, canonical, actor, change,
            auto_equip && item_type >= 2 && item_type <= 5);
        if (receipt.accepted)
        {
            // Stock quest activation and ordinary save flags stay with the game.
            // The co-op occurrence ledger owns the permanent retirement of a collected objective.
            respawn_mode = dead_drop || authored_quest ? 2 : mode;
            if (authored_quest)
            {
                if (auto* entry = current_authored_quest()) entry->retired = true;
                resident_authored_quests.rows.clear();
                resident_authored_quests.next_sample = {};
                quest = std::move(authored_quest_id);
            }
            if (streamed_timed)
                remember_resident_respawn(world, static_cast<U::AActor*>(actor), binding->source, binding->class_path);
            else if (streamed) (void)track_resident_streamed_claim(world, source, class_path, true);
            if (previewed) preview->reset();
            if (listener)
            {
                // The item claim is already committed in memory. Report a stock
                // callback fault without repeating the pickup or ending the session.
                const auto [accepted, status] =
                    run_stock_pickup_callback(saved_actor.Get(), saved_callback_host.Get(), world, *listener, true);
                if (!accepted)
                    RC::Output::send<RC::LogLevel::Warning>(
                        STR("[SilverfishCoopNative] Stock pickup callback {} for {}\n"),
                        RC::to_generic_string(status), RC::to_generic_string(listener->source));
            }
            else if (!callbacks.empty())
            {
                // Dispatch the local bindings after the inventory and world claim succeed.
                // A retry only returns the stored receipt, even if a script changes the level.
                const auto callback_scope_current = [&] {
                    auto* source_actor = U::Cast<U::AActor>(saved_actor.Get());
                    return same_save() && live(source_actor) && source_actor->GetLevel() == callback_level.Get() &&
                        in_loose_level(source_actor, world);
                };
                const auto publish = [&] {
                    if (!callback_scope_current()) return false;
                    const auto* current = pickup_delegate(saved_actor.Get());
                    if (!current) return false;
                    auto planned = callbacks.begin();
                    for (const auto& entry : current->InvocationList)
                    {
                        if (entry.GetFunctionName().IsNone() || !live(entry.GetUObject())) continue;
                        if (planned == callbacks.end() || planned->GetUObject() != entry.GetUObject() ||
                            planned->GetFunctionName() != entry.GetFunctionName()) return false;
                        ++planned;
                    }
                    if (planned != callbacks.end()) return false;
                    try
                    {
                        for (const auto& binding : callbacks)
                        {
                            if (!callback_scope_current()) return false;
                            auto* callback = local_pickup_function(binding, world, callback_level.Get(), true);
                            if (!callback) return false;
                            binding.GetUObject()->ProcessEvent(callback, nullptr);
                        }
                    }
                    catch (const std::exception&) { return false; }
                    return true;
                };
                if (!publish())
                    RC::Output::send<RC::LogLevel::Warning>(
                        STR("[SilverfishCoopNative] Placed pickup callback could not finish for {}\n"),
                        RC::to_generic_string(binding->source));
            }
        }
        return receipt;
    }

    bool preview_resident(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        const auto binding = lookup_resident(world, source, class_path);
        if (!binding || qualified_drop_profile(world, binding->actor)) return false;
        if (const auto existing = preview_for(world, binding->actor); existing != resident_previews.end())
            return resident_retired(binding->actor);
        auto free = std::ranges::find_if(resident_previews, [](const auto& entry) { return !entry; });
        if (free == resident_previews.end()) return false;
        ResidentPreview saved;
        if (!hide_resident_actor(world, binding->actor, saved)) return false;
        saved.expires = Clock::now() + std::chrono::seconds{4};
        free->emplace(std::move(saved));
        return true;
    }

    bool restore_resident(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        const auto binding = lookup_resident(world, source, class_path);
        if (!binding) return false;
        const auto pending = preview_for(world, binding->actor);
        if (pending == resident_previews.end()) return false;
        if (!restore_resident_visibility(**pending)) return false;
        pending->reset();
        return true;
    }

    bool retire_resident(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        auto& placement = resident_quest_placement;
        const auto& seat = placement.seat;
        if (!seat.host && seat.world.Get() == world && seat.profile &&
            exact_drop_source(*seat.profile, source, class_path) && local_scope(seat))
        {
            if (drop_projection.scope.profile && !settle_drop_projection()) return false;
            auto* actor = static_cast<U::AActor*>(seat.actor.Get());
            if (dead_drop_identity(seat) && !hidden_drop(actor))
            {
                drop_projection.scope = seat;
                if (!settle_drop_projection()) return false;
            }
            placement.guest_retired = true;
            return true;
        }
        if (source.contains('|')) return retire_resident_streamed(world, source, class_path);
        const auto binding = lookup_resident(world, source, class_path);
        if (!binding) return false;
        if (resident_authored_quest_id(world, binding->actor))
        {
            auto& state = resident_authored_quests;
            if (!resident_authored_quest_scope(world, state.seat.pawn.Get(), false)) return false;
            auto* entry = bind_resident_authored_quest(world, binding->actor);
            if (!entry || !hide_resident_authored_quest(world, *entry)) return false;
            entry->retired = true;
            return true;
        }
        return retire_resident_actor(world, binding->actor);
    }

    bool retire_resident_streamed(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        if (!ready() || !U::UnrealInitializer::ShouldUseHashTables() || !U::FUObjectHashTables::IsAvailable() ||
            !track_resident_streamed_claim(world, source, class_path, false)) return false;
        const auto path = loose_actor_path(source, RC::to_utf8_string(world->GetPathName()));
        auto& retired = resident_streamed_claims.retired;
        auto [entry, inserted] = retired.try_emplace(std::string{source}, StreamedClaim{std::string{class_path}});
        if (auto* actor = silverfish::native_zone::find_streamed_level_actor(world, path, false))
        {
            const auto binding = resident_binding(world, actor, false);
            if (!binding || binding->source != source || binding->class_path != class_path ||
                !apply_streamed_retirement(world, actor, entry->second, false))
            {
                if (inserted) retired.erase(entry);
                return false;
            }
        }
        // Stock reinitialization reapplies the qualified claim when an absent occurrence loads.
        return true;
    }

    bool replenish_resident_streamed(U::UWorld* world, std::string_view source, std::string_view class_path)
    {
        if (!ready() || !live(world) || !source.contains('|') ||
            loose_actor_path(source, RC::to_utf8_string(world->GetPathName())).empty()) return false;
        if (resident_streamed_claims.world.Get() != world) return true;
        auto& retired = resident_streamed_claims.retired;
        const auto entry = retired.find(source);
        if (entry == retired.end()) return true;
        auto& claim = entry->second;
        if (claim.permanent || claim.class_path != class_path) return false;
        if (claim.timed_visibility)
        {
            auto& saved = *claim.timed_visibility;
            auto* actor = U::Cast<U::AActor>(saved.visibility.actor.Get());
            if (live(actor) && silverfish::native_zone::loaded_actor_level(actor, world) &&
                !restore_resident_visibility(saved, false)) return false;
        }
        retired.erase(entry);
        return true;
    }

    void maintain_resident_previews(U::UWorld* current)
    {
        if (!U::IsInGameThreadRaw()) return;
        if (!current || resident_streamed_claims.world.Get() != current)
            resident_streamed_claims = {current, {}};
        const auto now = Clock::now();
        auto& quests = resident_authored_quests;
        if (quests.seat.profile)
        {
            if (!current || quests.seat.world.Get() != current || !quests.seat.pawn.Get() || !quests.save.Get())
                clear_resident_authored_quests();
            else if (now >= quests.next_maintenance)
            {
                quests.next_maintenance = now + std::chrono::milliseconds(50);
                maintain_resident_authored_quests(current, now);
            }
        }
        if (resident_quest_placement.seat.profile &&
            (resident_quest_placement.seat.world.Get() != current || !local_scope(resident_quest_placement.seat)))
        {
            (void)settle_drop_projection();
            resident_quest_placement = {};
        }
        for (auto& item : resident_previews)
        {
            if (!item || (item->world.Get() == current && now < item->expires)) continue;
            if (item->visibility.actor.Get()) (void)restore_resident_visibility(*item);
            item.reset();
        }
    }

    bool queue_nearby_pickup(U::UObject* screen, U::UObject* pawn, const Guid& guid)
    {
        if (!ready() || !live(screen) ||
            !exact(screen, inventory_screen)) return false;
        RowSchema rows;
        if (!rows.bind()) return false;
        const auto selected = nearby_selection(screen, rows, guid);
        if (!selected.matching_row || nearby_viewer(screen) != pawn) return false;
        if (silverfish::native_guest_drop_projection::owns_actor(selected.actor))
            return silverfish::native_guest_drop_projection::queue_nearby_pickup(selected.actor, pawn);
        auto* scope = loose_floor_scope(selected.actor, pawn);
        return scope && !scope->host && enqueue_nearby(*scope, pawn);
    }

    U::UWorld* qualify_resident_mindcore_results(U::UObject* owner, U::UObject* saved, U::UObject* stock,
        std::string_view guid)
    {
        constexpr TapeExchangeProfile silo{
            STR("/Game/Classes/Maps/Maps_Dungeons/DataSilo_01_P.DataSilo_01_P"), nullptr, drill_test_results_tape.product};
        if (!ready() || saved == stock || !exact(owner, pawn_path) || !exact(saved, save_path) ||
            !exact(stock, save_path)) return nullptr;
        Guid identity;
        if (!parse_guid(guid, identity)) return nullptr;
        RowSchema rows;
        TapeStores stores{rows};
        if (!rows.bind() || !stores.valid()) return nullptr;
        auto* world = tape_owner_world(owner, saved, stock, silo);
        auto* tape = find<U::UClass>(silo.product);
        auto* cdo = tape ? tape->GetClassDefaultObject().Get() : nullptr;
        auto* raw_ammo = field<U::FIntProperty>(rows.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        TapeStores::Found owned;
        if (!world || !tape || !cdo || !raw_ammo || !stores.scan(saved, identity, owned) || owned.count != 1 ||
            !owned.backpack_row || !rows.matches_actor(owned.backpack_row, cdo) ||
            raw_ammo->GetPropertyValueInContainer(owned.backpack_row) != 0 ||
            !exclusive_tape_ids(stores, world, owner, saved, stock, identity, identity)) return nullptr;
        return world;
    }

    U::UWorld* qualify_mindcore_results(std::uintptr_t pawn, std::uintptr_t detached, std::uintptr_t canonical,
                                       std::string_view guid)
    {
        if (!ready() || !env("SILVERFISH_COOP_NATIVE_GUEST_SAVE")) return nullptr;
        auto* save_type = find<U::UClass>(save_path);
        return qualify_resident_mindcore_results(live_address(pawn, find<U::UClass>(pawn_path)),
            live_address(detached, save_type), live_address(canonical, save_type), guid);
    }

    std::string resident_mindcore_results_guid(U::UObject* pawn, U::UObject* detached, U::UObject* canonical)
    {
        RowSchema rows;
        auto* type = find<U::UClass>(drill_test_results_tape.product);
        if (!ready() || !exact(detached, save_path) || !rows.bind() || !type) return {};
        U::FScriptArrayHelper items(rows.array, rows.array->ContainerPtrToValuePtr<void>(detached));
        if (items.Num() < 0 || items.Num() > 1024) return {};
        for (int i = 0; i < items.Num(); ++i)
        {
            const auto* row = items.GetRawPtr(i);
            if (!rows.authored(row, type)) continue;
            const auto id = rows.identity(row);
            auto guid = std::format("{:08X}{:08X}{:08X}{:08X}", id[0], id[1], id[2], id[3]);
            if (qualify_resident_mindcore_results(pawn, detached, canonical, guid)) return guid;
        }
        return {};
    }

    TapeResult resident_tape(U::UWorld* world, U::UObject* pawn, U::UObject* save, U::UObject* canonical,
        std::string_view name, std::string_view blank, std::string_view replacement)
    {
        namespace journal = silverfish::native_stock_quest_journal;
        const auto refused = [](std::string status) { TapeResult result; result.status = std::move(status); return result; };
        const auto* profile = tape_profile(name);
        if (!ready() || !profile || !world || !exact(pawn, pawn_path) || !exact(save, save_path) || !exact(canonical, save_path) ||
            (save == canonical && profile != &drill_test_results_tape) ||
            tape_owner_world(pawn, save, canonical, *profile) != world || !tape_station_reachable(world, pawn, canonical, *profile))
            return refused("native_mosby_tape_resident_scope");
        auto* station = find<U::UObject>(profile->station);
        auto* item = find<U::UClass>(profile->product);
        auto* database = field<U::FArrayProperty>(station, STR("Tapes_DataBase"));
        auto* entry = database ? U::CastField<U::FClassProperty>(database->GetInner()) : nullptr;
        if (!item || !entry || !entry->GetMetaClass().Get() || !item->IsChildOf(entry->GetMetaClass().Get()))
            return refused("native_mosby_tape_stock_recipe");
        U::FScriptArrayHelper products(database, database->ContainerPtrToValuePtr<void>(station));
        if (products.Num() < 1 || products.Num() > 16) return refused("native_mosby_tape_stock_recipe");
        int matches{};
        for (int i = 0; i < products.Num(); ++i)
            if (entry->GetObjectPropertyValue(products.GetRawPtr(i)) == item) ++matches;
        if (matches != 1) return refused("native_mosby_tape_stock_recipe");

        TapeResult report;
        report.station = RC::to_utf8_string(station->GetFullName());
        const auto progress = [&]() -> std::pair<std::optional<int>, std::optional<int>>
        {
            if (profile == &stone_maze_tape) return {journal::active_step(canonical, "Clt_Tape_StoneMaze_01"), {}};
            if (profile == &eather_pump_tape) return {journal::active_step(canonical, "Clt_EatherPumpTape"), {}};
            if (profile == &drill_test_results_tape)
                return {journal::active_step(canonical, "Clt_DrillHead"), journal::save_flag(canonical, "Mosby_DrillTest")};
            return {{}, journal::save_flag(canonical, "MC_007_Console")};
        };
        std::tie(report.step, report.stage) = progress();
        const auto cash = journal::save_flag(canonical, "Player_Cash"), xp = journal::save_flag(canonical, "Player_Xp");
        if (!cash || !xp || (report.step && *report.step != 1 && *report.step != 2 && *report.step != -10) ||
            (profile == &stone_maze_tape && (report.step != 1 && report.step != 2)) ||
            (profile == &drill_test_results_tape && (report.step != -10 || !report.stage || *report.stage < 1 || *report.stage > 3)) ||
            (profile == &drill_instructions_tape && report.stage != 2))
            return refused("native_mosby_tape_stock_progress");
        report.cash = *cash;
        report.xp = *xp;
        RowSchema rows;
        if (!rows.bind()) return refused("native_mosby_tape_inventory_schema");
        Guid existing, filled;
        if (replacement != "-")
        {
            if (!parse_guid(blank, existing) || !parse_guid(replacement, filled) || existing == filled)
                return refused("native_mosby_tape_guid");
            const auto mutation = exchange_stock_tape(*profile, pawn, save, canonical, rows, existing, filled);
            if (!mutation.accepted) return refused(mutation.status);
            if (progress() != std::pair{report.step, report.stage} || journal::save_flag(canonical, "Player_Cash") != cash ||
                journal::save_flag(canonical, "Player_Xp") != xp)
                return refused("mutation_unverified_native_mosby_tape_progress");
            report.status = mutation.status;
            report.blank = blank;
            return report;
        }
        if (blank != "-" && !parse_guid(blank, existing)) return refused("native_mosby_tape_guid");
        auto* type = find<U::UClass>(blank_tape_path);
        auto* ammo = field<U::FIntProperty>(rows.type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        if (!type || !ammo) return refused("native_mosby_tape_stock_blank");
        TapeStores stores{rows};
        if (!stores.valid()) return refused("native_mosby_tape_inventory_schema");
        U::FScriptArrayHelper backpack(rows.array, rows.array->ContainerPtrToValuePtr<void>(save));
        if (backpack.Num() < 0 || backpack.Num() > 1024) return refused("native_mosby_tape_inventory_size");
        for (int i = 0; i < backpack.Num(); ++i)
        {
            const auto* row = backpack.GetRawPtr(i);
            const auto id = rows.identity(row);
            TapeStores::Found own;
            if (id == Guid{} || (blank != "-" && id != existing) || !rows.authored(row, type) ||
                ammo->GetPropertyValueInContainer(row) != 0 || !stores.scan(save, id, own) ||
                own.count != 1 || own.backpack_row != row) continue;
            report.blank = std::format("{:08X}{:08X}{:08X}{:08X}", id[0], id[1], id[2], id[3]);
            break;
        }
        report.status = "offer";
        return report;
    }

    std::string project_resident_tape(const native_stock_door::Seat& seat, std::string_view name,
        std::string_view blank, std::string_view replacement)
    {
        const auto* profile = tape_profile(name);
        Guid before, after;
        RowSchema rows;
        if (!ready() || !profile || !seat.world || !seat.server || !native_stock_door::qualified_seat(seat) ||
            seat.world->GetPathName() != profile->world || !exact(seat.save, save_path) ||
            !parse_guid(blank, before) || !parse_guid(replacement, after) || before == after || !rows.bind())
            return "native_mosby_tape_projection_scope";
        return exchange_stock_tape(*profile, seat.pawn, seat.save, nullptr, rows, before, after, seat.world).status;
    }

    void install_hooks()
    {
        if (!env("SILVERFISH_COOP_NATIVE_ZONE") || installed.load(std::memory_order_acquire)) return;
        callbacks[0] = Hook::RegisterProcessEventPreCallback(
            [](Iteration& call, U::UObject* context, U::UFunction* fn, void* parms) {
                begin_loose_respawn(call, context, fn);
                intercept(call, context, fn, parms, nullptr);
            }, {false, false, STR("SilverfishCoopNative"), STR("Qualify authored loose pickup event")});
        callbacks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            [](Iteration& call, U::UObject* context, U::FFrame& frame, void*) {
                begin_loose_respawn(call, context, frame.Node());
                intercept(call, context, frame.Node(), frame.Locals(), &frame);
            }, {false, false, STR("SilverfishCoopNative"), STR("Qualify authored loose pickup script")});
        callbacks[2] = Hook::RegisterProcessEventPostCallback(
            [](Iteration& call, U::UObject* context, U::UFunction* fn, void*) {
                if (call.OriginalFunctionCallPrevented()) return;
                complete_floor_projection(context, fn);
                complete_resident_quest_stock_reveal(context, fn);
            }, {false, false, STR("SilverfishCoopNative"), STR("Display host loot stack counts in the stock inventory")});
        callbacks[3] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            [](Iteration& call, U::UObject* context, U::FFrame& frame, void*) {
                if (call.OriginalFunctionCallPrevented()) return;
                complete_floor_projection(context, frame.Node());
                complete_resident_quest_stock_reveal(context, frame.Node());
            }, {false, false, STR("SilverfishCoopNative"), STR("Display host loot stack counts in the stock floor query")});
        callbacks[4] = Hook::RegisterProcessInternalPreCallback(
            [](Iteration& call, U::UObject* context, U::FFrame& frame, void*) {
                begin_loose_respawn(call, context, frame.Node());
            }, {false, false, STR("SilverfishCoopNative"), STR("Use host availability for placed stock pickups")});
        callbacks[5] = Hook::RegisterLoadMapPreCallback(
            [](Hook::TCallbackIterationData<bool>& call, U::UEngine*, U::FWorldContext& context,
               U::FURL url, U::UPendingNetGame* pending, U::FString&) {
                if (ready() && !call.OriginalFunctionCallPrevented()) begin_respawn_load(context, url, pending);
            }, {false, true, STR("SilverfishCoopNative"), STR("Qualify placed pickups during network map loading")});
        callbacks[6] = Hook::RegisterLoadMapPostCallback(
            [](Hook::TCallbackIterationData<bool>&, U::UEngine*, U::FWorldContext& context,
               U::FURL, U::UPendingNetGame*, U::FString&) {
                if (ready() && respawn_load.context == &context) respawn_load = {};
            }, {false, true, STR("SilverfishCoopNative"), STR("Release the placed pickup map-load scope")});
        callbacks[7] = Hook::RegisterBeginPlayPostCallback(
            [](Iteration&, U::AActor* actor) {
                auto& quests = resident_authored_quests;
                const bool ordinary = !pending_streamed_respawns.empty() || !resident_streamed_claims.retired.empty();
                if (!ready() || (!ordinary && !quests.seat.profile) || !live(actor) ||
                    !actor->HasAnyFlags(U::RF_WasLoaded) || (!ordinary && !quest_placement_id(actor))) return;
                auto* level = actor->GetLevel();
                auto* world = U::Cast<U::UWorld>(object(level, STR("OwningWorld")));
                if (!live(world) || level == object(world, STR("PersistentLevel"))) return;
                if (quests.seat.world.Get() == world && quest_placement_id(actor) &&
                    resident_authored_quest_scope(world, quests.seat.pawn.Get(), quests.seat.host))
                {
                    discover_resident_quest_actor(world, actor);
                }
                if (pending_streamed_respawns.empty() && resident_streamed_claims.retired.empty()) return;
                bool timed = false;
                if (const auto pending = pending_streamed_respawns.find(actor); pending != pending_streamed_respawns.end())
                {
                    timed = pending->second.Get() == actor;
                    pending_streamed_respawns.erase(pending);
                }
                if ((!timed && resident_streamed_claims.retired.empty()) || !live(actor)) return;
                if (resident_streamed_claims.world.Get() == world && !resident_streamed_claims.retired.empty())
                    reapply_resident_streamed_claim(world, actor,
                        loose_source_key(actor->GetPathName(), world->GetPathName(), true));
                if (timed) observe_streamed_respawn(world, actor);
            }, {false, false, STR("SilverfishCoopNative"), STR("Reapply claims after streamed pickup initialization")});
        const bool ok = std::ranges::all_of(callbacks, [](auto id) { return id != Hook::ERROR_ID; });
        if (!ok) uninstall_hooks();
        installed.store(ok, std::memory_order_release);
    }

    void uninstall_hooks()
    {
        clear_scope();
        respawn_load = {};
        respawn_world.Reset();
        reset_respawns();
        installed.store(false, std::memory_order_release);
        for (auto& id : callbacks)
        {
            if (id != Hook::ERROR_ID) Hook::UnregisterCallback(id);
            id = Hook::ERROR_ID;
        }
    }

    void register_lua(Lua& lua)
    {
        lua.register_function("SilverfishSetNativeAuthoredPickupScope", set_scope);
        lua.register_function("SilverfishSampleNativeAuthoredPickups", sample_authored);
        lua.register_function("SilverfishDiscoverLoosePickups", discover_loose);
        lua.register_function("SilverfishReadNativeAuthoredQuestPlacements", read_quest_placements);
        lua.register_function("SilverfishProjectNativeAuthoredQuestPlacement", project_quest_placement);
        lua.register_function("SilverfishRenewNativeAuthoredQuestPlacements", renew_quest_placements);
        lua.register_function("SilverfishClearNativeAuthoredQuestPlacement", clear_quest_placement);
        lua.register_function("SilverfishReadHostLooseRespawnHidden", read_host_respawn_hidden);
        lua.register_function("SilverfishAcknowledgeLooseCarry", acknowledge_loose_carry);
        lua.register_function("SilverfishSetGuestLoosePickupView", set_guest_loose_view);
        lua.register_function("SilverfishDescribeLoosePickup", describe_loose);
        lua.register_function("SilverfishNearbyLoosePickupStatusRows", nearby_loose_status_rows);
        lua.register_function("SilverfishTakeNativeAuthoredPickupPress", take_press);
        lua.register_function("SilverfishProjectNativeAuthoredPickup", project);
        lua.register_function("SilverfishReadNativeAuthoredPickup", status);
        lua.register_function("SilverfishObserveNativeDeadDrop", observe_drop);
        lua.register_function("SilverfishProjectNativeDeadDrop", project_drop);
        lua.register_function("SilverfishClearNativeDeadDrop", clear_drop);
        lua.register_function("SilverfishStockAuthoredPickupCallback", stock_pickup_callback);
        lua.register_function("SilverfishCaptureNativeAuthoredPickup", capture);
        lua.register_function("SilverfishClaimNativeAuthoredCash", claim_cash);
        lua.register_function("SilverfishVerifyNativeAuthoredPickup", verify_escrow);
        lua.register_function("SilverfishMergeNativeAuthoredSupply", merge_supply);
        lua.register_function("SilverfishExchangeStoneMazeTape", exchange_tape<stone_maze_tape>);
        lua.register_function("SilverfishExchangeEatherPumpTape", exchange_tape<eather_pump_tape>);
        lua.register_function("SilverfishExchangeDrillTestResultsTape", exchange_tape<drill_test_results_tape>);
        lua.register_function("SilverfishExchangeDrillInstructionsTape", exchange_tape<drill_instructions_tape>);
        lua.register_function("SilverfishClearNativeAuthoredPickup", reset);
        if (headless())
        {
            lua.register_function("SilverfishProbeNativeAuthoredPickup", probe);
            lua.register_function("SilverfishDiagnoseLoosePickup", diagnose_loose);
        }
    }

    void clear_scope()
    {
        if (!U::IsInGameThreadRaw()) return;
        maintain_resident_previews(nullptr);
        clear();
    }
}
