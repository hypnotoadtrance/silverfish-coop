#include "guest_item.hpp"
#include "anomaly_fields.hpp"
#include "borough_barter.hpp"
#include "campaign_npc.hpp"
#include "drop_item_class.hpp"
#include "guest_armor.hpp"
#include "guest_consumable.hpp"
#include "guest_join.hpp"
#include "guest_lightning.hpp"
#include "guest_melee.hpp"
#include "guest_weapon_registry.hpp"
#include "interaction_input.hpp"
#include "lenny_quest.hpp"
#include "loot_escrow.hpp"
#include "resident_stash_schema.hpp"
#include "save_scope.hpp"
#include "stock_board_contract.hpp"
#include "stock_prop_motion.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace Unreal = RC::Unreal;
    using Lua = RC::LuaMadeSimple::Lua;
    using Guid = std::array<std::uint32_t, 4>;
    using AimVector = silverfish::native_guest_item::ShotVector;
    using ShotView = silverfish::native_guest_item::ShotView;
    using ThrowablePose = silverfish::native_guest_item::ThrowablePose;
    namespace profiles = silverfish::guest_weapon_profiles;
    namespace Hook = Unreal::Hook;

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto smg_path = STR("/Game/Classes/Weapons/Wep_SMG_UBGL.Wep_SMG_UBGL_C");
    constexpr auto pistol_path = STR("/Game/Classes/Weapons/Wep_LightPistol.Wep_LightPistol_C");
    struct BoltProfile
    {
        const Unreal::TCHAR* path;
        const Unreal::TCHAR* primary;
        double fire_rate;
    };
    constexpr BoltProfile stock_bolts[]{
        {STR("/Game/Classes/Weapons/Wep_Nagant_Scoped.Wep_Nagant_Scoped_C"),
         STR("/Game/Classes/Weapons/Wep_Nagant_Scoped.Wep_Nagant_Scoped_C:Use_Item_Primary"), 1.0},
        {STR("/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C"),
         STR("/Game/Classes/Weapons/Wep_Obrez_01.Wep_Obrez_01_C:Use_Item_Primary"), 1.5},
    };
    constexpr auto rifle_fmj_path = profiles::thirty_06_fmj.item;
    constexpr auto rifle_incendiary_path = profiles::thirty_06_incendiary.item;
    constexpr auto rifle_fmj_projectile = profiles::thirty_06_fmj.projectile;
    constexpr auto rifle_incendiary_projectile = profiles::thirty_06_incendiary.projectile;
    constexpr auto ammo_table_path = STR("/Game/Classes/Libraries/DataTables/AmmoTypes_DT.AmmoTypes_DT");
    constexpr auto change_ammo_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:ChangeAmmoType");
    constexpr int bolt_magazine = profiles::bolt_action_magazine;
    constexpr int rifle_caliber = 3;
    constexpr auto camera_path = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C");
    constexpr auto blowtorch_path = STR("/Game/Classes/Equipment/Eqp_BlowTorch.Eqp_BlowTorch_C");
    constexpr auto crowbar_path = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Crowbar.MeleeWep_Crowbar_C");
    constexpr auto spade_path = STR("/Game/Classes/Equipment/MeleeWep_Spade.MeleeWep_Spade_C");
    constexpr std::int32_t blowtorch_capacity = 3;
    constexpr auto equipment_base_path = STR("/Game/Classes/Equipment/Equipment_Master_BP.Equipment_Master_BP_C");
    constexpr auto landmine_path = STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C");
    constexpr auto grenade_base_path = STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C");
    constexpr auto grenade_spawn_path = STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C:SpawnNade");
    constexpr auto grenade_throw_path = STR("/Game/Classes/Equipment/Grenade_Master_BP.Grenade_Master_BP_C:ThrowNade");
    constexpr auto grenade_projectile_base =
        STR("/Game/Classes/Equipment/Equipment_Assets/Equimpents_Projectiles/GrenadeProjectile_Master_BP.GrenadeProjectile_Master_BP_C");
    constexpr std::int32_t max_throwable_fuse_ms = 60000;
    struct ThrowableProfile
    {
        const Unreal::TCHAR* equipment;
        std::string_view fixture_kind;
        bool carries_fuse{};
    };
    constexpr ThrowableProfile throwables[]{
        {STR("/Game/Classes/Equipment/Eqp_Flare.Eqp_Flare_C"), "stock-flare"},
        {STR("/Game/Classes/Equipment/Eqp_Flare_Blue.Eqp_Flare_Blue_C"), "stock-flare-blue"},
        {STR("/Game/Classes/Equipment/Eqp_Flare_Yellow.Eqp_Flare_Yellow_C"), "stock-flare-yellow"},
        {STR("/Game/Classes/Equipment/Eqp_Bolt.Eqp_Bolt_C"), "stock-bolt"},
        {STR("/Game/Classes/Equipment/Gren_PipeBomb.Gren_PipeBomb_C"), "stock-pipe-bomb", true},
    };
    constexpr auto old_pipe_path = STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C");
    constexpr auto weapon_base_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C");
    constexpr auto ammo_master_path = STR("/Game/Classes/Items/Ammo_Master_BP.Ammo_Master_BP_C");
    constexpr auto ammo_type_path = STR("/Game/Classes/Libraries/Structs/AmmoType_Struct.AmmoType_Struct");
    constexpr auto projectile_path =
        STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/Wep_Projectile_Master_BP.Wep_Projectile_Master_BP_C");
    constexpr auto primary_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:Use_Item_Primary");
    constexpr auto update_mag_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:Update_Mag");
    constexpr auto loki_path = STR("/Game/Classes/Weapons/Wep_Assets/Weapon_UnderBarrel_Loki.Weapon_UnderBarrel_Loki_C");
    constexpr auto loki_base_update =
        STR("/Game/Classes/Weapons/Weapon_UnderBarrel_BP.Weapon_UnderBarrel_BP_C:Update_Mag");
    constexpr auto loki_change_ammo =
        STR("/Game/Classes/Weapons/Weapon_UnderBarrel_BP.Weapon_UnderBarrel_BP_C:ChangeAmmoType");
    constexpr profiles::Profile loki_magazine{
        "loki-underbarrel", loki_path, false, 4, 1, 1.0, true, &profiles::twelve_gauge_buck, true, false, nullptr, true};
    constexpr auto equip_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem");
    constexpr auto converter_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:ItemActorToStruct");
    constexpr auto sort_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:SortItemArray");
    constexpr auto library_path = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C");
    constexpr auto item_path = STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct");
    constexpr auto character_path = STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct");
    constexpr auto guid_path = STR("/Script/CoreUObject.Guid");
    constexpr auto class_name = STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81");
    constexpr auto ammo_name = STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788");
    constexpr auto weight_name = STR("Weight_12_11AB9ED547504E78A849A692A36DC938");
    constexpr auto payload_name = STR("DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59");
    constexpr auto loki_rounds_name = STR("UnderBarrelAmmo_8_D30DE28A473111BF8B86299C237C9831");
    constexpr auto loki_ammo_name = STR("UnderBarrelAmmoType_7_27EBD17F43ACB75947A05EA7056298CF");
    constexpr auto weapon_ammo_handle_name = STR("AmmoType_2_039B4A454BFB079ACA16C3836A743543");
    constexpr auto ammo_projectile_name = STR("Base_Projectile_6_619A2F0C42DB644A02A7B4B4594BC74A");
    constexpr auto ammo_projectile_count_name = STR("Projectile_Count_12_A3D51CC4418048DC7C98AB8023D0AF39");
    constexpr auto ammo_item_name = STR("Ammo_Item_9_DC1291D94AB26C3244B369B14FA38582");
    constexpr auto ammo_caliber_name = STR("Caliber_3_3C88B25D42998F32221AA0AA7E1B4537");
    constexpr auto value_name = STR("Value_15_5D96101F4BADB44D9DC5F0BD5F8A35C9");
    constexpr auto guid_name = STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A");
    constexpr std::array guid_names{STR("A"), STR("B"), STR("C"), STR("D")};
    constexpr std::int32_t magazine_fixture = 7;
    constexpr int max_inventory = 4096;
    constexpr std::size_t max_reload_debits = 64;
    constexpr int max_clients = 4;

    template <typename T>
    T* find(const Unreal::TCHAR* path)
    {
        return Unreal::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* prop = owner ? Unreal::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return prop && prop->GetArrayDim() == 1 ? prop : nullptr;
    }

    template <typename T>
    T* input(Unreal::UFunction* function, const Unreal::TCHAR* name, std::size_t offset)
    {
        auto* prop = field<T>(function, name);
        return prop && prop->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
               !prop->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm) &&
               prop->GetOffset_Internal() == static_cast<int>(offset) ? prop : nullptr;
    }

    bool live(Unreal::UObject* object)
    {
        constexpr auto excluded = static_cast<Unreal::EObjectFlags>(
            Unreal::RF_ClassDefaultObject | Unreal::RF_ArchetypeObject |
            Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    Unreal::UObject* object(Unreal::UObject* owner, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool boolean(Unreal::UObject* owner, const Unreal::TCHAR* name, bool expected)
    {
        auto* property = field<Unreal::FBoolProperty>(owner, name);
        return property && property->GetPropertyValueInContainer(owner) == expected;
    }

    bool authority(Unreal::UObject* actor)
    {
        auto* role = field<Unreal::FByteProperty>(actor, STR("Role"));
        return live(actor) && role && role->GetPropertyValueInContainer(actor) == 3;
    }

    const profiles::Profile* stock_magazine(Unreal::UClass* weapon);

    const Unreal::TCHAR* loki_mount(Unreal::UObject* receiver)
    {
        const auto* profile = receiver ? stock_magazine(receiver->GetClassPrivate()) : nullptr;
        return profile ? profile->underbarrel_mount : nullptr;
    }

    Unreal::UObject* mounted_loki(Unreal::UObject* receiver, Unreal::UObject* pawn)
    {
        const auto* mount_name = loki_mount(receiver);
        if (!mount_name || !live(receiver) || !live(pawn)) return nullptr;
        auto* mount = object(receiver, mount_name);
        auto* mount_class = find<Unreal::UClass>(STR("/Script/Engine.ChildActorComponent"));
        auto* child_class = find<Unreal::UClass>(loki_path);
        if (!mount_class || !live(mount) || mount->GetClassPrivate() != mount_class ||
            mount->GetOuterPrivate() != receiver || !child_class || object(mount, STR("ChildActorClass")) != child_class)
            return nullptr;
        auto* child = object(mount, STR("ChildActor"));
        if (!live(child) || child->GetClassPrivate() != child_class ||
            object(child, STR("ParentWeapon")) != receiver || object(child, STR("User")) != pawn ||
            object(child, STR("Player_Ref")) != pawn || !boolean(child, STR("HeldByPlayer"), true) ||
            static_cast<Unreal::AActor*>(child)->GetWorld() != static_cast<Unreal::AActor*>(receiver)->GetWorld())
            return nullptr;
        return child;
    }

    bool env(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t length{};
        return getenv_s(&length, value.data(), value.size(), name) == 0 && length == value.size() && value[0] == '1';
    }

    bool parse_guid(std::string_view text, Guid& guid)
    {
        if (text.size() != 32 || !std::ranges::all_of(text, [](char value) {
                return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'F');
            })) return false;
        for (std::size_t index = 0; index < guid.size(); ++index)
        {
            const auto* start = text.data() + index * 8;
            if (std::from_chars(start, start + 8, guid[index], 16).ec != std::errc{}) return false;
        }
        return guid != Guid{};
    }

    int result(const Lua& lua, bool ok, std::string_view status)
    {
        lua.set_bool(ok);
        lua.set_string(status);
        return 2;
    }

    int proof(const Lua& lua, bool ok, std::string_view status, std::int32_t first = -1, std::int32_t second = -1,
              int projectiles = -1)
    {
        result(lua, ok, status);
        lua.set_integer(first);
        lua.set_integer(second);
        if (projectiles < 0) return 4;
        lua.set_integer(projectiles);
        return 5;
    }

    int reload_proof(const Lua& lua, bool ok, std::string_view status, std::int32_t before = -1, std::int32_t after = -1,
                     std::int32_t reserve_before = -1, std::int32_t reserve_after = -1)
    {
        proof(lua, ok, status, before, after);
        lua.set_integer(reserve_before);
        lua.set_integer(reserve_after);
        return 6;
    }

    struct Context
    {
        Guid guid{};
        Unreal::UObject* pawn{};
        Unreal::UObject* save{};
        Unreal::UObject* stock{};
        Unreal::UObject* instance{};
        Unreal::UObject* controller{};
        Unreal::UObject* connection{};
        Unreal::UWorld* world{};
        Unreal::UClass* weapon{};
    };

    struct StackSplit
    {
        Guid created{};
        std::int32_t take{};
        std::int32_t expected{};
    };

    struct SeedSelection
    {
        const Unreal::TCHAR* path{smg_path};
        bool full_magazine{};
    };

    bool ownership_current(const Context& context)
    {
        if (!authority(context.pawn) || !authority(context.controller) || !live(context.connection) ||
            !boolean(context.pawn, STR("bActorIsBeingDestroyed"), false) ||
            !boolean(context.controller, STR("bActorIsBeingDestroyed"), false) ||
            static_cast<Unreal::AActor*>(context.pawn)->GetWorld() != context.world ||
            static_cast<Unreal::AActor*>(context.controller)->GetWorld() != context.world ||
            object(context.pawn, STR("Controller")) != context.controller ||
            object(context.controller, STR("Pawn")) != context.pawn ||
            object(context.controller, STR("Player")) != context.connection ||
            !live(context.save) || object(context.pawn, STR("Save")) != context.save ||
            !live(context.instance) || object(context.world, STR("OwningGameInstance")) != context.instance ||
            !live(context.stock) || object(context.instance, STR("SaveSlot_Ref")) != context.stock ||
            context.save == context.stock) return false;

        auto* driver = object(context.world, STR("NetDriver"));
        auto* clients = field<Unreal::FArrayProperty>(driver, STR("ClientConnections"));
        auto* connection = clients ? Unreal::CastField<Unreal::FObjectProperty>(clients->GetInner()) : nullptr;
        if (!live(driver) || !field<Unreal::FObjectProperty>(driver, STR("ServerConnection")) ||
            object(driver, STR("ServerConnection")) || object(driver, STR("World")) != context.world || !connection ||
            object(context.connection, STR("Driver")) != driver ||
            object(context.connection, STR("PlayerController")) != context.controller ||
            object(context.connection, STR("OwningActor")) != context.controller) return false;
        Unreal::FScriptArrayHelper list(clients, clients->ContainerPtrToValuePtr<void>(driver));
        if (list.Num() < 1 || list.Num() > max_clients) return false;
        std::array<Unreal::UObject*, max_clients> seen{};
        bool matched = false;
        for (int index = 0; index < list.Num(); ++index)
        {
            auto* candidate = connection->GetObjectPropertyValue(list.GetRawPtr(index));
            if (!live(candidate) || std::ranges::find(seen, candidate) != seen.end()) return false;
            seen[static_cast<std::size_t>(index)] = candidate;
            if (candidate == context.connection)
            {
                matched = true;
                continue;
            }
            // An assigned neighboring guest must not share this detached save.
            auto* controller = object(candidate, STR("PlayerController"));
            auto* pawn = object(controller, STR("Pawn"));
            if (!live(controller) || object(controller, STR("Player")) != candidate ||
                !authority(pawn) || pawn->GetClassPrivate() != context.pawn->GetClassPrivate() ||
                static_cast<Unreal::AActor*>(pawn)->GetWorld() != context.world ||
                object(pawn, STR("Controller")) != controller || object(pawn, STR("Save")) == context.save)
                return false;
        }
        return matched;
    }

    std::string_view bind_detached_owner(Context& context, Unreal::UObject* pawn, const Unreal::UObject* expected_save)
    {
        auto* pawn_class = find<Unreal::UClass>(pawn_path);
        auto* save_class = find<Unreal::UClass>(save_path);
        auto* instance_class = find<Unreal::UClass>(instance_path);
        auto* controller_class = find<Unreal::UClass>(controller_path);
        auto* connection_class = find<Unreal::UClass>(STR("/Script/Engine.NetConnection"));
        if (!pawn_class || !save_class || !instance_class || !controller_class || !connection_class)
            return "stock_guest_weapon_class_unavailable";

        if (!live(pawn) || pawn->GetClassPrivate() != pawn_class || !authority(pawn))
            return "authoritative_guest_pawn_required";
        context.pawn = pawn;
        context.save = object(context.pawn, STR("Save"));
        if (!live(context.save) || context.save->GetClassPrivate() != save_class ||
            context.save != expected_save)
            return "detached_guest_save_required";

        context.world = static_cast<Unreal::AActor*>(context.pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        context.stock = object(context.instance, STR("SaveSlot_Ref"));
        context.controller = object(context.pawn, STR("Controller"));
        context.connection = object(context.controller, STR("Player"));
        if (!context.world || !live(context.instance) || context.instance->GetClassPrivate() != instance_class ||
            !live(context.stock) || context.stock->GetClassPrivate() != save_class || context.stock == context.save ||
            !live(context.controller) || context.controller->GetClassPrivate() != controller_class ||
            !live(context.connection) || !context.connection->IsA(connection_class) || !ownership_current(context))
            return "authenticated_guest_detached_save_required";
        return {};
    }

    std::string_view resolve_owner(Context& context, std::int64_t pawn_address, std::int64_t save_address)
    {
        Unreal::UObject* pawn{};
        Unreal::UObjectGlobals::ForEachUObject([&](Unreal::UObject* candidate, int, int) {
            if (reinterpret_cast<std::uintptr_t>(candidate) != static_cast<std::uintptr_t>(pawn_address))
                return RC::LoopAction::Continue;
            pawn = candidate;
            return RC::LoopAction::Break;
        });
        const auto* expected_save = reinterpret_cast<const Unreal::UObject*>(static_cast<std::uintptr_t>(save_address));
        return bind_detached_owner(context, pawn, expected_save);
    }

    unsigned contact_number(std::string_view name)
    {
        constexpr std::string_view prefix = "npc:";
        if (!name.starts_with(prefix)) return 0;
        name.remove_prefix(prefix.size());
        if (name.empty() || name.size() > 5 || name.front() == '0') return 0;
        unsigned id{};
        const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), id);
        return error == std::errc{} && end == name.data() + name.size() && id <= 65535 ? id : 0;
    }

    bool valid_contact_path(std::string_view path)
    {
        return contact_number(path) || silverfish::world_path::level_actor(path).has_value();
    }

    bool shot_view_fields(const Lua& lua, int first, int count)
    {
        if (count != 3 && count != 9 && count != 12 && count != 16) return false;
        for (int index = 0; index < count; ++index)
            if (index == 12 ? !lua.is_string(first + index) : !lua.is_number(first + index)) return false;
        return true;
    }

    bool read_shot_view(const Lua& lua, int fields, ShotView& view)
    {
        for (auto& axis : view.direction) axis = lua.get_number();
        const auto length = std::hypot(view.direction[0], view.direction[1], view.direction[2]);
        if (!std::isfinite(length) || std::abs(length - 1.0) > .001) return false;
        for (auto& axis : view.direction) axis /= length;
        const auto position = [&]() -> std::optional<AimVector> {
            AimVector axes{};
            for (auto& axis : axes) axis = lua.get_number();
            if (!std::ranges::all_of(axes, [](double value) {
                return std::isfinite(value) && std::abs(value) <= 2000000;
            })) return {};
            return axes;
        };
        if (fields >= 9)
        {
            view.eye = position();
            view.target = position();
            if (!view.eye || !view.target) return false;
        }
        if (fields >= 12)
        {
            view.muzzle = position();
            if (!view.muzzle) return false;
        }
        if (fields == 16)
        {
            view.contact_actor = lua.get_string();
            if (!valid_contact_path(view.contact_actor)) return false;
            view.contact = position();
            if (!view.contact) return false;
        }
        return true;
    }

    std::string_view resolve(const Lua& lua, Context& context, SeedSelection* seed_selection,
                             std::int64_t* hold_duration = nullptr, StackSplit* split = nullptr, bool full_split = false,
                             int* requested_slot = nullptr, ShotView* shot_view = nullptr, std::string* reload_round = nullptr)
    {
        if (!env("SILVERFISH_COOP_NATIVE_GUEST_SAVE")) return "native_guest_weapon_scope_disabled";
        const auto count = lua.get_stack_size();
        const bool split_fields = split && count == 6 && lua.is_string(4) && lua.is_integer(5) && lua.is_integer(6);
        const int first_view = hold_duration ? 5 : 4;
        const int view_fields = count - first_view + 1;
        const bool shot_fields = shot_view && view_fields > 0 && !split && !seed_selection && !requested_slot;
        if (shot_fields && !shot_view_fields(lua, first_view, view_fields)) return "guest_weapon_view_unqualified";
        const bool legacy_fields = count == 3 || (count == 4 && (((seed_selection || reload_round) && lua.is_string(4)) ||
            ((hold_duration || requested_slot) && lua.is_integer(4))));
        if (!Unreal::IsInGameThreadRaw() || (split ? !split_fields : !legacy_fields && !shot_fields) ||
            (hold_duration && (!lua.is_integer(4) || (count != 4 && !shot_fields))) ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3)) return "guest_pawn_save_and_guid_required";
        const auto pawn_address = lua.get_integer();
        const auto save_address = lua.get_integer();
        if (pawn_address <= 0 || save_address <= 0 || !parse_guid(lua.get_string(), context.guid))
            return "guest_pawn_save_and_guid_required";
        if (hold_duration)
        {
            *hold_duration = lua.get_integer();
            if (*hold_duration < 250 || *hold_duration > 2400) return "native_guest_smg_hold_duration_unqualified";
        }
        if (shot_fields)
        {
            if (!read_shot_view(lua, view_fields, *shot_view)) return "guest_weapon_view_unqualified";
        }
        else if (split)
        {
            if (!parse_guid(lua.get_string(), split->created) || split->created == context.guid)
                return "native_inventory_split_refused_guid";
            const auto take = lua.get_integer();
            const auto expected = lua.get_integer();
            if (take < 1 || (full_split ? expected != take : expected <= take) || expected > INT32_MAX)
                return "native_inventory_split_refused_quantity";
            split->take = static_cast<std::int32_t>(take);
            split->expected = static_cast<std::int32_t>(expected);
        }
        else if (requested_slot && count == 4)
        {
            const auto slot = lua.get_integer();
            if (slot < 0 || slot >= 8) return "native_inventory_equip_refused_slot";
            *requested_slot = static_cast<int>(slot);
        }
        else if (count == 4 && reload_round)
            *reload_round = lua.get_string();
        else if (count == 4 && !hold_duration)
        {
            if (!env("SILVERFISH_COOP_HEADLESS")) return "stock_guest_weapon_fixture_profile_unqualified";
            const auto kind = lua.get_string();
            if (kind == "blowtorch") seed_selection->path = blowtorch_path;
            else if (kind == "crowbar") seed_selection->path = crowbar_path;
            else if (const auto throwable = std::ranges::find(throwables, kind, &ThrowableProfile::fixture_kind);
                     throwable != std::end(throwables))
                seed_selection->path = throwable->equipment;
            else
            {
                seed_selection->full_magazine = kind == "smg-standard-full";
                const std::string_view profile_kind = seed_selection->full_magazine ? "smg-standard" : kind;
                const auto profile = std::ranges::find(profiles::firearms, profile_kind, &profiles::Profile::kind);
                if (profile == profiles::firearms.end() || !profile->headless_seed)
                    return "stock_guest_weapon_fixture_profile_unqualified";
                seed_selection->path = profile->path;
            }
        }

        return resolve_owner(context, pawn_address, save_address);
    }

    struct Inventory
    {
        Unreal::FArrayProperty* backpack{};
        Unreal::FArrayProperty* equipment{};
        Unreal::FStructProperty* type{};
        Unreal::FStructProperty* armor{};
        Unreal::FStructProperty* helmet{};
        Unreal::FClassProperty* item_class{};
        Unreal::FIntProperty* ammo{};
        Unreal::FIntProperty* selected{};
        Unreal::FStructProperty* guid{};
        std::array<Unreal::FIntProperty*, 4> words{};
        void* item{};
        int backpack_index{-1};
        int equipment_index{-1};

        Guid identity(const void* row) const
        {
            Guid result{};
            const auto* value = guid->ContainerPtrToValuePtr<void>(row);
            for (std::size_t index = 0; index < words.size(); ++index)
                result[index] = static_cast<std::uint32_t>(words[index]->GetPropertyValueInContainer(value));
            return result;
        }

        void set_identity(void* row, const Guid& identity) const
        {
            auto* value = guid->ContainerPtrToValuePtr<void>(row);
            for (std::size_t index = 0; index < words.size(); ++index)
                words[index]->SetPropertyValueInContainer(value, static_cast<std::int32_t>(identity[index]));
        }

        Unreal::UObject* row_class(const void* row) const
        {
            return item_class->GetObjectPropertyValue(item_class->ContainerPtrToValuePtr<void>(row));
        }
    };

    std::string_view bind_inventory(const Context& context, Inventory& inventory)
    {
        inventory.backpack = field<Unreal::FArrayProperty>(context.save, STR("PlayerBackpack"));
        inventory.equipment = field<Unreal::FArrayProperty>(context.save, STR("PlayerEquipment"));
        inventory.type = inventory.backpack ? Unreal::CastField<Unreal::FStructProperty>(inventory.backpack->GetInner()) : nullptr;
        auto* equipment_row = inventory.equipment ?
            Unreal::CastField<Unreal::FStructProperty>(inventory.equipment->GetInner()) : nullptr;
        inventory.armor = field<Unreal::FStructProperty>(context.save, STR("PlayerArmor"));
        inventory.helmet = field<Unreal::FStructProperty>(context.save, STR("PlayerHelmet"));
        auto* row_type = find<Unreal::UScriptStruct>(item_path);
        auto* guid_type = find<Unreal::UScriptStruct>(guid_path);
        inventory.item_class = field<Unreal::FClassProperty>(row_type, class_name);
        inventory.ammo = field<Unreal::FIntProperty>(row_type, ammo_name);
        inventory.guid = field<Unreal::FStructProperty>(row_type, guid_name);
        inventory.selected = field<Unreal::FIntProperty>(context.save, STR("PlayerEquipIndex"));
        if (!row_type || !inventory.type || !equipment_row || !inventory.armor || !inventory.helmet ||
            inventory.type->GetStruct().Get() != row_type || equipment_row->GetStruct().Get() != row_type ||
            inventory.armor->GetStruct().Get() != row_type || inventory.helmet->GetStruct().Get() != row_type ||
            !inventory.item_class || !inventory.ammo || !inventory.selected || !inventory.guid ||
            !guid_type || inventory.guid->GetStruct().Get() != guid_type) return "guest_weapon_inventory_schema_unavailable";
        for (std::size_t index = 0; index < inventory.words.size(); ++index)
        {
            inventory.words[index] = field<Unreal::FIntProperty>(guid_type, guid_names[index]);
            if (!inventory.words[index]) return "guest_weapon_guid_schema_unavailable";
        }
        return {};
    }

    std::string_view locate(const Context& context, Inventory& inventory, Unreal::UClass* expected_class = nullptr)
    {
        if (const auto error = bind_inventory(context, inventory); !error.empty()) return error;
        if (!expected_class) expected_class = context.weapon;
        if (inventory.identity(inventory.armor->ContainerPtrToValuePtr<void>(context.save)) == context.guid ||
            inventory.identity(inventory.helmet->ContainerPtrToValuePtr<void>(context.save)) == context.guid)
            return "guest_weapon_guid_conflict";

        const auto scan = [&](Unreal::FArrayProperty* property, int& index) {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(context.save));
            if (rows.Num() > max_inventory) return false;
            for (int i = 0; i < rows.Num(); ++i)
            {
                auto* row = rows.GetRawPtr(i);
                if (inventory.identity(row) != context.guid) continue;
                if (inventory.item || (expected_class && inventory.row_class(row) != expected_class)) return false;
                inventory.item = row;
                index = i;
            }
            return true;
        };
        return scan(inventory.backpack, inventory.backpack_index) && scan(inventory.equipment, inventory.equipment_index)
            ? "" : "guest_weapon_guid_conflict";
    }

    const BoltProfile* stock_bolt(Unreal::UClass* weapon)
    {
        if (!weapon) return nullptr;
        for (const auto& profile : stock_bolts)
            if (weapon == find<Unreal::UClass>(profile.path)) return &profile;
        return nullptr;
    }

    bool stock_bolt_shape(Unreal::UObject* weapon, const BoltProfile& profile)
    {
        auto* magazine = field<Unreal::FIntProperty>(weapon, STR("MagSize"));
        auto* caliber = field<Unreal::FByteProperty>(weapon, STR("Caliber"));
        auto* cost = field<Unreal::FIntProperty>(weapon, STR("AmmoCost_PerShot"));
        auto* cycle = field<Unreal::FDoubleProperty>(weapon, STR("FireRate"));
        return magazine && magazine->GetPropertyValueInContainer(weapon) == bolt_magazine &&
            caliber && caliber->GetPropertyValueInContainer(weapon) == rifle_caliber &&
            cost && cost->GetPropertyValueInContainer(weapon) == 1 &&
            cycle && cycle->GetPropertyValueInContainer(weapon) == profile.fire_rate &&
            boolean(weapon, STR("Action_OnRelease"), true) && boolean(weapon, STR("SingleReload"), true) &&
            boolean(weapon, STR("UseEatherAsAmmo"), false);
    }

    const profiles::Profile* stock_firearm(Unreal::UClass* weapon)
    {
        if (!weapon) return nullptr;
        const auto path = weapon->GetPathName();
        const auto found = std::ranges::find_if(profiles::firearms, [&](const auto& profile) {
            return path == profile.path;
        });
        return found == profiles::firearms.end() ? nullptr : &*found;
    }

    const profiles::Profile* stock_magazine(Unreal::UClass* weapon)
    {
        const auto* profile = stock_firearm(weapon);
        return profile && profile->capacity > 0 ? profile : nullptr;
    }

    bool stock_magazine_shape(Unreal::UObject* weapon, const profiles::Profile& profile, int discovered_caliber = -1)
    {
        auto* magazine = field<Unreal::FIntProperty>(weapon, STR("MagSize"));
        auto* burst = field<Unreal::FIntProperty>(weapon, STR("BurstLength"));
        auto* caliber = field<Unreal::FByteProperty>(weapon, STR("Caliber"));
        auto* cost = field<Unreal::FIntProperty>(weapon, STR("AmmoCost_PerShot"));
        auto* rate = field<Unreal::FDoubleProperty>(weapon, STR("FireRate"));
        const auto expected_caliber = profile.ammo ? profile.ammo->caliber : discovered_caliber;
        return expected_caliber >= 0 && magazine && magazine->GetPropertyValueInContainer(weapon) == profile.capacity &&
            burst && burst->GetPropertyValueInContainer(weapon) == profile.burst_length &&
            caliber && caliber->GetPropertyValueInContainer(weapon) == expected_caliber &&
            cost && cost->GetPropertyValueInContainer(weapon) == 1 &&
            rate && rate->GetPropertyValueInContainer(weapon) == profile.fire_rate &&
            field<Unreal::FObjectProperty>(weapon, STR("InputIntercept")) && !object(weapon, STR("InputIntercept")) &&
            boolean(weapon, STR("Action_OnRelease"), profile.action_on_release) &&
            boolean(weapon, STR("SingleReload"), profile.single_reload) &&
            boolean(weapon, STR("UseEatherAsAmmo"), false);
    }

    bool mounted_payload_matches(Unreal::UObject* actor, const Inventory& inventory)
    {
        auto* actor_field = field<Unreal::FStructProperty>(actor, STR("DataStruct"));
        auto* row_field = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        auto* type = find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
        return type && actor_field && row_field && actor_field->GetStruct().Get() == type &&
            row_field->GetStruct().Get() == type && actor_field->Identical(actor_field->ContainerPtrToValuePtr<void>(actor),
                row_field->ContainerPtrToValuePtr<void>(inventory.item));
    }

    Unreal::UDataTable* stock_ammo_table()
    {
        auto* object = find<Unreal::UObject>(ammo_table_path);
        auto* klass = find<Unreal::UClass>(STR("/Script/Engine.DataTable"));
        auto* row = find<Unreal::UScriptStruct>(ammo_type_path);
        if (!live(object) || !klass || object->GetClassPrivate() != klass || !row) return nullptr;
        auto* table = static_cast<Unreal::UDataTable*>(object);
        return table->GetRowStruct().Get() == row ? table : nullptr;
    }

    struct AmmoRowHandle
    {
        Unreal::UDataTable* table{};
        Unreal::FName name{};
        const void* data{};
    };

    AmmoRowHandle ammo_row_handle(Unreal::FStructProperty* property, const void* owner)
    {
        auto* handle = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table_class = find<Unreal::UClass>(STR("/Script/Engine.DataTable"));
        auto* row_type = find<Unreal::UScriptStruct>(ammo_type_path);
        auto* table_field = field<Unreal::FObjectProperty>(handle, STR("DataTable"));
        auto* name_field = field<Unreal::FNameProperty>(handle, STR("RowName"));
        if (!owner || !property || !handle || property->GetStruct().Get() != handle ||
            !table_class || !row_type || !table_field || !name_field) return {};
        const auto* row = property->ContainerPtrToValuePtr<void>(owner);
        auto* table_object = table_field->GetObjectPropertyValue(table_field->ContainerPtrToValuePtr<void>(row));
        const auto name = name_field->GetPropertyValueInContainer(row);
        if (!live(table_object) || table_object->GetClassPrivate() != table_class || name.IsNone()) return {};
        auto* table = static_cast<Unreal::UDataTable*>(table_object);
        if (table->GetRowStruct().Get() != row_type) return {};
        return {table, name, table->FindRowUnchecked(name)};
    }

    bool ammo_item_row_matches(Unreal::UClass* ammo, const profiles::StockAmmo& profile)
    {
        auto* defaults = ammo ? ammo->GetClassDefaultObject().Get() : nullptr;
        auto* handle_type = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* handle = field<Unreal::FStructProperty>(defaults, STR("AmmoType"));
        auto* caliber = field<Unreal::FByteProperty>(defaults, STR("Caliber"));
        auto* table = field<Unreal::FObjectProperty>(handle_type, STR("DataTable"));
        auto* name = field<Unreal::FNameProperty>(handle_type, STR("RowName"));
        auto* expected_table = stock_ammo_table();
        const Unreal::FName expected{profile.row, Unreal::FNAME_Find};
        if (!defaults || defaults->GetClassPrivate() != ammo || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            !handle || !handle_type || handle->GetStruct().Get() != handle_type || !table || !name || !expected_table ||
            expected.IsNone() || !caliber || caliber->GetPropertyValueInContainer(defaults) != profile.caliber) return false;
        const auto* row = handle->ContainerPtrToValuePtr<void>(defaults);
        return table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(row)) == expected_table &&
            name->GetPropertyValueInContainer(row) == expected;
    }

    bool compatible_magazine_round(const profiles::StockAmmo& base, const profiles::StockAmmo& ammo)
    {
        return base.caliber == ammo.caliber;
    }

    const profiles::StockAmmo* magazine_round(const profiles::Profile& profile, Unreal::UClass* ammo)
    {
        if (!profile.ammo || !ammo) return nullptr;
        const auto path = ammo->GetPathName();
        const auto match = std::ranges::find_if(profiles::stock_ammo, [&](const profiles::StockAmmo* candidate) {
            return compatible_magazine_round(*profile.ammo, *candidate) && path == candidate->item;
        });
        return match == profiles::stock_ammo.end() ? nullptr : *match;
    }

    struct WeaponDataView
    {
        Unreal::UScriptStruct* type{};
        void* data{};
    };

    WeaponDataView weapon_data(Unreal::FStructProperty* property, const void* owner)
    {
        const auto* instanced = find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
        auto* type = find<Unreal::UScriptStruct>(
            STR("/Game/Classes/Libraries/Structs/WeaponData_Struct.WeaponData_Struct"));
        if (!owner || !property || !instanced || !type || property->GetStruct().Get() != instanced ||
            property->GetSize() != sizeof(WeaponDataView)) return {};
        // In the qualified cooked x64 build these are the reflected type and its data pointer.
        WeaponDataView view;
        std::memcpy(&view, property->ContainerPtrToValuePtr<void>(owner), sizeof(view));
        return view.type == type && view.data ? view : WeaponDataView{};
    }

    int loki_rounds(const Inventory& inventory)
    {
        auto* saved = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        const auto data = weapon_data(saved, inventory.item);
        auto* count = field<Unreal::FIntProperty>(data.type, loki_rounds_name);
        if (!count) return -1;
        const auto rounds = count->GetPropertyValueInContainer(data.data);
        return 0 <= rounds && rounds <= 4 ? rounds : -1;
    }

    const profiles::StockAmmo* round_from_handle(const profiles::Profile& profile, const WeaponDataView& loaded,
                                                const Unreal::TCHAR* member)
    {
        auto* selected = field<Unreal::FStructProperty>(loaded.type, member);
        auto* handle = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        auto* table = field<Unreal::FObjectProperty>(handle, STR("DataTable"));
        auto* name = field<Unreal::FNameProperty>(handle, STR("RowName"));
        auto* ammo_table = stock_ammo_table();
        if (!selected || !handle || selected->GetStruct().Get() != handle || !table || !name || !ammo_table)
            return nullptr;
        const auto* row = selected->ContainerPtrToValuePtr<void>(loaded.data);
        if (table->GetObjectPropertyValue(table->ContainerPtrToValuePtr<void>(row)) != ammo_table) return nullptr;
        const auto selected_name = name->GetPropertyValueInContainer(row);
        const auto match = std::ranges::find_if(profiles::stock_ammo, [&](const profiles::StockAmmo* candidate) {
            return compatible_magazine_round(*profile.ammo, *candidate) &&
                selected_name == Unreal::FName(candidate->row, Unreal::FNAME_Find);
        });
        return match == profiles::stock_ammo.end() || selected_name.IsNone() ? nullptr : *match;
    }

    const profiles::StockAmmo* saved_magazine_round(const profiles::Profile& profile, Unreal::UClass* weapon,
                                                    const Inventory& inventory, bool underbarrel = false)
    {
        if (!profile.ammo || !weapon) return nullptr;
        auto* defaults = weapon->GetClassDefaultObject().Get();
        const bool loki = profile.underbarrel_mount || (underbarrel && loki_mount(defaults));
        if (!loki && mounted_payload_matches(defaults, inventory)) return underbarrel ? nullptr : profile.ammo;
        auto* reference = field<Unreal::FStructProperty>(defaults, STR("DataStruct"));
        auto* saved = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        const auto stock = weapon_data(reference, defaults);
        const auto loaded = weapon_data(saved, inventory.item);
        if (!stock.type || stock.type != loaded.type || (underbarrel && !loki)) return nullptr;
        const auto* shell = loki && loki_rounds(inventory) >= 0 ? round_from_handle(loki_magazine, loaded, loki_ammo_name) : nullptr;
        if (loki && !shell) return nullptr;
        const auto* selected = field<Unreal::FStructProperty>(stock.type, weapon_ammo_handle_name);
        const auto* shell_count = loki ? field<Unreal::FIntProperty>(stock.type, loki_rounds_name) : nullptr;
        const auto* shell_type = loki ? field<Unreal::FStructProperty>(stock.type, loki_ammo_name) : nullptr;
        for (Unreal::TFieldIterator<Unreal::FProperty> member(stock.type); member; ++member)
        {
            if (*member != selected && *member != shell_count && *member != shell_type &&
                !member->Identical_InContainer(stock.data, loaded.data)) return nullptr;
        }
        return underbarrel ? shell : round_from_handle(profile, loaded, weapon_ammo_handle_name);
    }

    bool ordinary_magazine_payload(const profiles::Profile* profile, const Context& context, const Inventory& inventory,
                                    Unreal::UObject* actor = nullptr, const profiles::StockAmmo* pinned_round = nullptr)
    {
        if (!profile || !profile->require_default_payload) return true;
        const auto* selected = saved_magazine_round(*profile, context.weapon, inventory);
        if (pinned_round && selected != pinned_round) return false;
        if (!selected || !actor) return selected != nullptr;
        auto* ammo = field<Unreal::FStructProperty>(actor, STR("AmmoType"));
        auto* type = find<Unreal::UScriptStruct>(ammo_type_path);
        if (!type || !ammo || ammo->GetStruct().Get() != type || !mounted_payload_matches(actor, inventory)) return false;
        const void* expected = nullptr;
        if (selected == &profiles::nine_mm_ball)
            expected = ammo->ContainerPtrToValuePtr<void>(context.weapon->GetClassDefaultObject().Get());
        else
        {
            auto* table = stock_ammo_table();
            const Unreal::FName row{selected->row, Unreal::FNAME_Find};
            if (table && !row.IsNone()) expected = table->FindRowUnchecked(row);
        }
        return expected && ammo->Identical(ammo->ContainerPtrToValuePtr<void>(actor), expected);
    }

    Unreal::UClass* qualified_weapon(Unreal::UObject* item_class)
    {
        auto* weapon = Unreal::Cast<Unreal::UClass>(item_class);
        auto* base = find<Unreal::UClass>(weapon_base_path);
        if (!live(weapon) || !base || !weapon->IsChildOf(base)) return nullptr;
        if (weapon == find<Unreal::UClass>(smg_path) || weapon == find<Unreal::UClass>(pistol_path)) return weapon;
        if (const auto* profile = stock_magazine(weapon))
        {
            auto* defaults = weapon->GetClassDefaultObject().Get();
            return defaults && defaults->GetClassPrivate() == weapon && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
                stock_magazine_shape(defaults, *profile) ? weapon : nullptr;
        }
        const auto* bolt = stock_bolt(weapon);
        auto* defaults = bolt ? weapon->GetClassDefaultObject().Get() : nullptr;
        return defaults && defaults->GetClassPrivate() == weapon && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            stock_bolt_shape(defaults, *bolt) ? weapon : nullptr;
    }

    Unreal::UClass* qualified_camera(Unreal::UObject* item_class)
    {
        auto* camera = find<Unreal::UClass>(camera_path);
        auto* equipment = find<Unreal::UClass>(equipment_base_path);
        if (!camera || item_class != camera || !equipment || !camera->IsChildOf(equipment)) return nullptr;
        auto* defaults = camera->GetClassDefaultObject().Get();
        auto* item_type = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* ammo = field<Unreal::FIntProperty>(defaults, STR("Ammo"));
        return defaults && defaults->GetClassPrivate() == camera && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            item_type && item_type->GetPropertyValueInContainer(defaults) == 5 &&
            ammo && ammo->GetPropertyValueInContainer(defaults) == -1 && boolean(defaults, STR("Stacks"), false)
            ? camera : nullptr;
    }

    Unreal::UClass* qualified_blowtorch(Unreal::UObject* item_class)
    {
        auto* torch = find<Unreal::UClass>(blowtorch_path);
        auto* equipment = find<Unreal::UClass>(equipment_base_path);
        if (!torch || item_class != torch || !equipment || !torch->IsChildOf(equipment)) return nullptr;
        auto* defaults = torch->GetClassDefaultObject().Get();
        auto* item_type = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* ammo = field<Unreal::FIntProperty>(defaults, STR("Ammo"));
        return defaults && defaults->GetClassPrivate() == torch && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            item_type && item_type->GetPropertyValueInContainer(defaults) == 5 &&
            ammo && ammo->GetPropertyValueInContainer(defaults) == blowtorch_capacity && boolean(defaults, STR("Stacks"), false)
            ? torch : nullptr;
    }

    Unreal::UClass* qualified_melee_item(Unreal::UObject* item_class, const Unreal::TCHAR* path)
    {
        auto* melee = find<Unreal::UClass>(path);
        auto* base = find<Unreal::UClass>(STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_Master_BP.MeleeWep_Master_BP_C"));
        if (!melee || item_class != melee || !base || !melee->IsChildOf(base)) return nullptr;
        auto* defaults = melee->GetClassDefaultObject().Get();
        auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* ammo = field<Unreal::FIntProperty>(defaults, STR("Ammo"));
        return defaults && defaults->GetClassPrivate() == melee && defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) &&
            category && category->GetPropertyValueInContainer(defaults) == 2 && ammo &&
            ammo->GetPropertyValueInContainer(defaults) == -1 && boolean(defaults, STR("Stacks"), false) ? melee : nullptr;
    }

    Unreal::UClass* qualified_old_pipe(Unreal::UObject* item_class, const Context& context, bool fixture = false)
    {
        if (!env("SILVERFISH_COOP_NATIVE_ZONE") || !live(context.world)) return nullptr;
        if (fixture && (!env("SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY") || !env("SILVERFISH_COOP_NATIVE_FIXTURES") ||
                        !env("SILVERFISH_COOP_HEADLESS"))) return nullptr;
        const auto world = context.world->GetPathName();
        if (fixture ? (world != STR("/Game/Classes/Maps/Maps_OverWorld/DeadBridge_P.DeadBridge_P") &&
                       world != STR("/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P")) :
                      !silverfish::native_guest_melee::ordinary_world(context.world)) return nullptr;
        return qualified_melee_item(item_class, old_pipe_path);
    }

    bool ready_pawn(const Context& context)
    {
        auto* health = field<Unreal::FDoubleProperty>(context.save, STR("PlayerHealth"));
        const auto hp = health ? health->GetPropertyValueInContainer(context.save) : 0.0;
        return std::isfinite(hp) && hp > 0 && boolean(context.pawn, STR("Dead"), false) &&
            boolean(context.pawn, STR("IsWeaponBlocked"), false) && boolean(context.pawn, STR("UsingItem"), false) &&
            boolean(context.pawn, STR("Reloading"), false) && boolean(context.pawn, STR("HeadUnderWater"), false);
    }

    Unreal::UObject* equipped(const Context& context, const Inventory& inventory)
    {
        if (inventory.equipment_index < 0 ||
            inventory.selected->GetPropertyValueInContainer(context.save) != inventory.equipment_index) return nullptr;
        auto* actor = object(context.pawn, STR("EquipedItem"));
        return authority(actor) && actor->GetClassPrivate() == context.weapon &&
            static_cast<Unreal::AActor*>(actor)->GetWorld() == context.world &&
            object(actor, STR("Owner")) == context.pawn && object(actor, STR("Instigator")) == context.pawn &&
            object(actor, STR("Player_Ref")) == context.pawn && object(actor, STR("User")) == context.pawn &&
            object(actor, STR("As Game Instance FP")) == context.instance &&
            boolean(actor, STR("HeldByPlayer"), true) ? actor : nullptr;
    }

    bool camera_capture_ready(Unreal::UObject* camera)
    {
        auto* capture = object(camera, STR("SceneCaptureComponent2D"));
        if (!live(capture) || capture->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.SceneCaptureComponent2D")) ||
            capture->GetOuterPrivate() != camera) return false;
        auto* target = object(capture, STR("TextureTarget"));
        auto* fov = field<Unreal::FFloatProperty>(capture, STR("FOVAngle"));
        if (!live(target) || target != find<Unreal::UObject>(STR("/Game/Assets/Textures/VirtualTextures/VT_Camera.VT_Camera")) ||
            target->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.TextureRenderTarget2D")) || !fov) return false;
        const auto angle = fov->GetPropertyValueInContainer(capture);
        return std::isfinite(angle) && angle > 0.0f && angle < 179.0f;
    }

    bool camera_stock_ammo(std::int32_t value)
    {
        // The loose stock actor has -1; stock Shop.GenerateItem writes zero for non-ammo items.
        return value == -1 || value == 0;
    }

    enum class Operation { Seed, SeedAmmo, Equip, EquipOldPipe, Inspect, Fire, Disarm, Reload };

    struct AmmoStackSchema
    {
        Unreal::FIntProperty* value{};
        Unreal::FDoubleProperty* weight{};
        std::int32_t unit_value{};
        double unit_weight{};

        bool read(Unreal::UClass* item_class, const Inventory& inventory)
        {
            auto* base = find<Unreal::UClass>(ammo_master_path);
            if (!base || !item_class || !item_class->IsChildOf(base)) return false;
            auto* defaults = item_class->GetClassDefaultObject().Get();
            auto* base_value = field<Unreal::FIntProperty>(defaults, STR("Value"));
            auto* base_weight = field<Unreal::FDoubleProperty>(defaults, STR("Weight"));
            auto* row_type = inventory.type->GetStruct().Get();
            value = field<Unreal::FIntProperty>(row_type, value_name);
            weight = field<Unreal::FDoubleProperty>(row_type, weight_name);
            if (!defaults || defaults->GetClassPrivate() != item_class ||
                !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !boolean(defaults, STR("Stacks"), true) ||
                !base_value || !base_weight || !value || !weight) return false;
            unit_value = base_value->GetPropertyValueInContainer(defaults);
            unit_weight = base_weight->GetPropertyValueInContainer(defaults);
            return unit_value >= 0 && std::isfinite(unit_weight) && unit_weight >= 0.0;
        }

        bool qualifies(std::int32_t units) const
        {
            return units >= 0 && (unit_value == 0 || units <= INT32_MAX / unit_value) &&
                std::isfinite(units * unit_weight);
        }

        void set_totals(void* row, std::int32_t units) const
        {
            // Stock FL_Items.StackItem_Stats recomputes both totals from the ammo CDO.
            value->SetPropertyValueInContainer(row, units * unit_value);
            weight->SetPropertyValueInContainer(row, units * unit_weight);
        }

        bool totals_match(const void* row, std::int32_t units) const
        {
            return value->GetPropertyValueInContainer(row) == units * unit_value &&
                weight->GetPropertyValueInContainer(row) == units * unit_weight;
        }

    };

    int seed(const Lua& lua, const Context& context, const Inventory& inventory, Unreal::UClass* item_class,
             const profiles::StockAmmo* ammo_fixture, bool full_magazine)
    {
        if (inventory.item && !ammo_fixture) return result(lua, true, "present");
        auto* source = item_class->GetClassDefaultObject().Get();
        const bool blowtorch = item_class == find<Unreal::UClass>(blowtorch_path);
        const bool crowbar = item_class == find<Unreal::UClass>(crowbar_path);
        const auto class_path = item_class->GetPathName();
        const bool throwable = std::ranges::any_of(throwables, [&](const auto& profile) { return class_path == profile.equipment; });
        auto* quantity = field<Unreal::FIntProperty>(source, ammo_fixture || blowtorch || crowbar || throwable ? STR("Ammo") : STR("MagSize"));
        const auto capacity = quantity ? quantity->GetPropertyValueInContainer(source) : -1;
        const auto* magazine = ammo_fixture ? nullptr : stock_magazine(item_class);
        const auto units = ammo_fixture ? ammo_fixture->fixture_units : blowtorch ? blowtorch_capacity : crowbar ? -1 : throwable ? 2 :
            magazine ? (full_magazine ? magazine->capacity : std::min(magazine_fixture, magazine->capacity)) : magazine_fixture;
        if (!source || !source->HasAnyFlags(Unreal::RF_ClassDefaultObject) || source->GetClassPrivate() != item_class ||
            (magazine && capacity != magazine->capacity) ||
            (ammo_fixture ? capacity != units || !boolean(source, STR("Stacks"), true) :
                throwable ? !quantity || !boolean(source, STR("Stacks"), true) : capacity < units))
            return result(lua, false, "stock_guest_weapon_seed_schema_unavailable");
        AmmoStackSchema stack;
        if (ammo_fixture && (!stack.read(item_class, inventory) || !stack.qualifies(units)))
            return result(lua, false, "stock_guest_ammo_seed_schema_unavailable");
        if (inventory.item)
        {
            const bool present = inventory.backpack_index >= 0 &&
                inventory.ammo->GetPropertyValueInContainer(inventory.item) == units &&
                stack.totals_match(inventory.item, units);
            return result(lua, present, present ? "present" : "guest_ammo_fixture_guid_conflict");
        }
        auto* library = find<Unreal::UObject>(library_path);
        auto* converter = find<Unreal::UFunction>(converter_path);
        constexpr std::size_t buffer_size = 256;
        if (!library || !converter ||
            library->GetClassPrivate() != converter->GetOuterPrivate() || converter->GetNumParms() != 3 ||
            converter->GetParmsSize() > buffer_size) return result(lua, false, "stock_guest_weapon_seed_schema_unavailable");

        auto* item = input<Unreal::FObjectProperty>(converter, STR("ItemActor"), 0);
        auto* world = input<Unreal::FObjectProperty>(converter, STR("__WorldContext"), sizeof(void*));
        auto* out = field<Unreal::FStructProperty>(converter, STR("Item"));
        if (!item || !world || !out || !out->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm) ||
            out->GetStruct().Get() != inventory.type->GetStruct().Get() || out->GetOffset_Internal() != 2 * sizeof(void*) ||
            out->GetOffset_Internal() + out->GetSize() > converter->GetParmsSize())
            return result(lua, false, "stock_guest_weapon_converter_schema_unavailable");

        Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        if (backpack.Num() >= max_inventory) return result(lua, false, "guest_weapon_backpack_full");
        alignas(std::max_align_t) std::array<std::byte, buffer_size> parameters{};
        auto* storage = parameters.data();
        out->InitializeValue_InContainer(storage);
        item->SetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(storage), source);
        world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(storage), context.pawn);
        library->ProcessEvent(converter, storage);
        auto* generated = out->ContainerPtrToValuePtr<void>(storage);
        const bool valid = ownership_current(context) && inventory.row_class(generated) == item_class &&
            inventory.identity(generated) != Guid{} &&
            (!ammo_fixture || inventory.ammo->GetPropertyValueInContainer(generated) == units);
        if (valid)
        {
            inventory.set_identity(generated, context.guid);
            inventory.ammo->SetPropertyValueInContainer(generated, units);
            if (ammo_fixture) stack.set_totals(generated, units);
            inventory.type->CopyCompleteValue(backpack.GetRawPtr(backpack.AddValue()), generated);
        }
        out->DestroyValue_InContainer(storage);
        if (!valid) return result(lua, false, "stock_guest_weapon_conversion_unverified");

        Inventory after;
        const bool proof = locate(context, after, item_class).empty() && after.backpack_index >= 0 &&
            after.ammo->GetPropertyValueInContainer(after.item) == units &&
            (!ammo_fixture || stack.totals_match(after.item, units));
        return result(lua, proof, proof ? "seeded" : "mutation_unverified_guest_weapon_seed");
    }

    struct EquipCall
    {
        struct Parameters { std::int32_t index{}; bool prev{}; } parameters;
        Unreal::UFunction* action = find<Unreal::UFunction>(equip_path);
        Unreal::FIntProperty* index = input<Unreal::FIntProperty>(action, STR("Index"), offsetof(Parameters, index));
        Unreal::FBoolProperty* prev = input<Unreal::FBoolProperty>(action, STR("Prev"), offsetof(Parameters, prev));

        bool valid(Unreal::UObject* pawn) const
        {
            return index && prev && action->GetOuterPrivate() == pawn->GetClassPrivate() && action->GetNumParms() == 2 &&
                !action->GetReturnProperty() && action->GetParmsSize() >= offsetof(Parameters, prev) + 1 &&
                action->GetParmsSize() <= sizeof(Parameters);
        }

        void invoke(Unreal::UObject* pawn, int slot)
        {
            index->SetPropertyValueInContainer(&parameters, slot);
            prev->SetPropertyValueInContainer(&parameters, false);
            pawn->ProcessEvent(action, &parameters);
        }
    };

    struct MagazineMass
    {
        Unreal::FDoubleProperty *stored{}, *held{};
        double previous{}, previous_held{}, next{};

        void bind(const Inventory& inventory, Unreal::UObject* receiver, double change)
        {
            auto* weight = field<Unreal::FDoubleProperty>(inventory.type->GetStruct().Get(), weight_name);
            if (!weight) return;
            previous = weight->GetPropertyValueInContainer(inventory.item);
            next = previous + change;
            if (!std::isfinite(previous) || previous < 0 || !std::isfinite(next) || next < 0) return;
            stored = weight;
            held = field<Unreal::FDoubleProperty>(receiver, STR("Weight"));
            if (held) previous_held = held->GetPropertyValueInContainer(receiver);
        }

        bool apply(const Inventory& inventory, Unreal::UObject* receiver, bool rollback) const
        {
            if (!stored) return true;
            const auto mass = rollback ? previous : next;
            const auto held_mass = rollback ? previous_held : next;
            stored->SetPropertyValueInContainer(inventory.item, mass);
            if (held) held->SetPropertyValueInContainer(receiver, held_mass);
            return stored->GetPropertyValueInContainer(inventory.item) == mass &&
                (!held || held->GetPropertyValueInContainer(receiver) == held_mass);
        }
    };

    int equip(const Lua& lua, const Context& context, const Inventory& inventory)
    {
        const bool camera = context.weapon == find<Unreal::UClass>(camera_path);
        const bool old_pipe = context.weapon == find<Unreal::UClass>(old_pipe_path);
        const bool crowbar = context.weapon == find<Unreal::UClass>(crowbar_path);
        const bool spade = context.weapon == find<Unreal::UClass>(spade_path);
        const bool melee_tool = old_pipe || crowbar || spade;
        const auto melee_equipped = spade ? "spade_equipped" : crowbar ? "crowbar_equipped" : "old_pipe_equipped";
        const auto melee_refused = spade ? "stock_guest_spade_row_unqualified" : crowbar ?
            "stock_guest_crowbar_row_unqualified" : "stock_guest_old_pipe_row_unqualified";
        const bool blowtorch = context.weapon == find<Unreal::UClass>(blowtorch_path);
        const auto* magazine_profile = camera || blowtorch ? nullptr : stock_magazine(context.weapon);
        if (!ordinary_magazine_payload(magazine_profile, context, inventory))
            return result(lua, false, "guest_weapon_payload_unqualified");
        if (auto* actor = equipped(context, inventory))
        {
            if (!camera && !blowtorch && !melee_tool)
            {
                const bool verified = ordinary_magazine_payload(magazine_profile, context, inventory, actor);
                return result(lua, verified, verified ? "equipped" : "guest_weapon_payload_unqualified");
            }
            const auto stored = inventory.ammo->GetPropertyValueInContainer(inventory.item);
            auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
            if (blowtorch)
            {
                const bool verified = 0 <= stored && stored <= blowtorch_capacity && ammo &&
                    ammo->GetPropertyValueInContainer(actor) == stored;
                return result(lua, verified, verified ? "blowtorch_equipped" : "stock_guest_blowtorch_fuel_unqualified");
            }
            if (melee_tool)
            {
                const bool verified = stored == -1 && ammo && ammo->GetPropertyValueInContainer(actor) == stored;
                return result(lua, verified, verified ? melee_equipped : melee_refused);
            }
            const bool verified = camera_stock_ammo(stored) && ammo && ammo->GetPropertyValueInContainer(actor) == stored &&
                camera_capture_ready(actor);
            return result(lua, verified, verified ? "camera_equipped" : "stock_guest_camera_capture_unavailable");
        }
        if (!ready_pawn(context)) return result(lua, false, "guest_weapon_pawn_ineligible");

        EquipCall call;
        if (!call.valid(context.pawn)) return result(lua, false, "stock_guest_weapon_equip_schema_unavailable");
        const auto loaded = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        if (camera)
        {
            if (!camera_stock_ammo(loaded)) return result(lua, false, "guest_camera_row_unqualified");
        }
        else if (blowtorch)
        {
            if (loaded < 0 || loaded > blowtorch_capacity) return result(lua, false, "stock_guest_blowtorch_fuel_unqualified");
        }
        else if (melee_tool)
        {
            if (loaded != -1) return result(lua, false, melee_refused);
        }
        else
        {
            auto* defaults = context.weapon->GetClassDefaultObject().Get();
            auto* magazine = field<Unreal::FIntProperty>(defaults, STR("MagSize"));
            const auto minimum = (stock_bolt(context.weapon) || magazine_profile) ? 0 : 1;
            if (!magazine || loaded < minimum || loaded > magazine->GetPropertyValueInContainer(defaults))
                return result(lua, false, "guest_weapon_magazine_unqualified");
        }

        const auto previous = inventory.selected->GetPropertyValueInContainer(context.save);
        auto* old = object(context.pawn, STR("EquipedItem"));
        auto target = inventory.equipment_index;
        if (target == previous && live(old)) return result(lua, false, "guest_weapon_selected_actor_conflict");
        Unreal::FScriptArrayHelper equipment(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (live(old))
        {
            if (previous < 0 || previous >= equipment.Num() || !authority(old) ||
                object(old, STR("Owner")) != context.pawn || object(old, STR("Instigator")) != context.pawn ||
                inventory.row_class(equipment.GetRawPtr(previous)) != old->GetClassPrivate())
                return result(lua, false, "guest_weapon_previous_actor_conflict");
        }
        if (target < 0)
        {
            for (int slot = 0; slot < equipment.Num(); ++slot)
            {
                auto* row = equipment.GetRawPtr(slot);
                if (slot != previous && !inventory.row_class(row) && inventory.identity(row) == Guid{})
                {
                    target = slot;
                    break;
                }
            }
            if (target < 0) return result(lua, false, "guest_weapon_empty_slot_required");
            Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
            inventory.type->CopyCompleteValue(equipment.GetRawPtr(target), inventory.item);
            backpack.RemoveValues(inventory.backpack_index, 1);
        }
        call.invoke(context.pawn, target);

        Inventory after;
        auto* actor = ownership_current(context) && locate(context, after).empty() ? equipped(context, after) : nullptr;
        auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        const bool proven = ammo && after.equipment_index == target &&
            ammo->GetPropertyValueInContainer(actor) == loaded && after.ammo->GetPropertyValueInContainer(after.item) == loaded &&
            ordinary_magazine_payload(magazine_profile, context, after, actor);
        if (camera)
        {
            const bool verified = proven && camera_capture_ready(actor);
            return result(lua, verified, verified ? "camera_equipped" : "mutation_unverified_guest_camera_equip");
        }
        if (old_pipe)
            return result(lua, proven, proven ? "old_pipe_equipped" : "mutation_unverified_guest_old_pipe_equip");
        if (crowbar)
            return result(lua, proven, proven ? "crowbar_equipped" : "mutation_unverified_guest_crowbar_equip");
        if (spade)
            return result(lua, proven, proven ? "spade_equipped" : "mutation_unverified_guest_spade_equip");
        if (blowtorch)
            return result(lua, proven, proven ? "blowtorch_equipped" : "mutation_unverified_guest_blowtorch_equip");
        return result(lua, proven, proven ? "equipped" : "mutation_unverified_guest_weapon_equip");
    }

    int inspect(const Lua& lua, const Context& context, const Inventory& inventory)
    {
        const auto stored = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        const bool camera = context.weapon == find<Unreal::UClass>(camera_path);
        const bool old_pipe = context.weapon == find<Unreal::UClass>(old_pipe_path);
        const bool crowbar = context.weapon == find<Unreal::UClass>(crowbar_path);
        const bool spade = context.weapon == find<Unreal::UClass>(spade_path);
        const bool blowtorch = context.weapon == find<Unreal::UClass>(blowtorch_path);
        const auto melee_refused = spade ? "stock_guest_spade_row_unqualified" : crowbar ?
            "stock_guest_crowbar_row_unqualified" : "stock_guest_old_pipe_row_unqualified";
        if ((old_pipe || crowbar || spade) && stored != -1) return proof(lua, false, melee_refused);
        if (camera && !camera_stock_ammo(stored)) return proof(lua, false, "guest_camera_row_unqualified");
        if (blowtorch && (stored < 0 || stored > blowtorch_capacity))
            return proof(lua, false, "stock_guest_blowtorch_fuel_unqualified");
        const auto* magazine_profile = camera || blowtorch ? nullptr : stock_magazine(context.weapon);
        if (!ordinary_magazine_payload(magazine_profile, context, inventory))
            return proof(lua, false, "guest_weapon_payload_unqualified");
        if (inventory.backpack_index >= 0)
            return proof(lua, true, spade ? "spade_backpack" : old_pipe ? "old_pipe_backpack" : crowbar ? "crowbar_backpack" : camera ? "camera_backpack" :
                blowtorch ? "blowtorch_backpack" : "backpack", -1, stored);
        auto* actor = equipped(context, inventory);
        if (!actor)
            return proof(lua, true, spade ? "spade_stored_equipment" : old_pipe ? "old_pipe_stored_equipment" : crowbar ? "crowbar_stored_equipment" : camera ? "camera_stored_equipment" :
                blowtorch ? "blowtorch_stored_equipment" : "stored_equipment", -1, stored);
        if (!ordinary_magazine_payload(magazine_profile, context, inventory, actor))
            return proof(lua, false, "guest_weapon_payload_unqualified");
        auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        if (!ammo) return proof(lua, false, "stock_guest_weapon_ammo_unavailable");
        const auto observed = ammo->GetPropertyValueInContainer(actor);
        if (camera && (observed != stored || !camera_capture_ready(actor)))
            return proof(lua, false, "stock_guest_camera_capture_unavailable");
        if ((old_pipe || crowbar || spade) && observed != stored) return proof(lua, false, melee_refused);
        if (blowtorch && observed != stored) return proof(lua, false, "stock_guest_blowtorch_fuel_unqualified");
        return proof(lua, true, spade ? "spade_equipped" : old_pipe ? "old_pipe_equipped" : crowbar ? "crowbar_equipped" : camera ? "camera_equipped" :
            blowtorch ? "blowtorch_equipped" : "equipped", observed, stored);
    }

    Unreal::UClass* stock_projectile(Unreal::UObject* actor, int expected_count = 1)
    {
        auto* ammo = field<Unreal::FStructProperty>(actor, STR("AmmoType"));
        auto* type = ammo ? ammo->GetStruct().Get() : nullptr;
        auto* count = field<Unreal::FIntProperty>(type, ammo_projectile_count_name);
        auto* klass = field<Unreal::FClassProperty>(type, ammo_projectile_name);
        auto* projectile_base = find<Unreal::UClass>(projectile_path);
        if (!count || !klass || !projectile_base) return nullptr;
        auto* data = ammo->ContainerPtrToValuePtr<void>(actor);
        auto* projectile = static_cast<Unreal::UClass*>(klass->GetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(data)));
        return count->GetPropertyValueInContainer(data) == expected_count && projectile && projectile->IsChildOf(projectile_base)
            ? projectile : nullptr;
    }

    Unreal::UClass* mounted_ammo(Unreal::UObject* actor)
    {
        auto* ammo = field<Unreal::FStructProperty>(actor, STR("AmmoType"));
        auto* type = ammo ? ammo->GetStruct().Get() : nullptr;
        auto* item = field<Unreal::FClassProperty>(type, ammo_item_name);
        if (!type || type != find<Unreal::UScriptStruct>(ammo_type_path) || !item) return nullptr;
        const auto* data = ammo->ContainerPtrToValuePtr<void>(actor);
        return Unreal::Cast<Unreal::UClass>(item->GetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(data)));
    }

    bool stock_round_matches(Unreal::UObject* actor, Unreal::UClass* ammo, Unreal::UClass* projectile,
                          const profiles::StockAmmo* profile)
    {
        if (!profile || !ammo || ammo != find<Unreal::UClass>(profile->item) ||
            !projectile || projectile != find<Unreal::UClass>(profile->projectile)) return false;
        auto* data = field<Unreal::FStructProperty>(actor, STR("AmmoType"));
        auto* caliber = data ? field<Unreal::FByteProperty>(data->GetStruct().Get(), ammo_caliber_name) : nullptr;
        return caliber && caliber->GetPropertyValueInContainer(data->ContainerPtrToValuePtr<void>(actor)) == profile->caliber &&
            (profile == &profiles::nine_mm_ball || ammo_item_row_matches(ammo, *profile));
    }

    int inspect_underbarrel(const Lua& lua, const Context& context, const Inventory& inventory)
    {
        auto* receiver = equipped(context, inventory);
        auto* child = mounted_loki(receiver, context.pawn);
        auto* ammo = field<Unreal::FIntProperty>(child, STR("Ammo"));
        const auto* round = saved_magazine_round(loki_magazine, context.weapon, inventory, true);
        const auto stored = loki_rounds(inventory);
        if (!child || !ammo || !round || stored < 0 || ammo->GetPropertyValueInContainer(child) != stored ||
            !stock_round_matches(child, mounted_ammo(child), stock_projectile(child, round->projectile_count), round))
            return proof(lua, false, "guest_weapon_underbarrel_payload_unqualified");
        proof(lua, true, "underbarrel_equipped", stored, stored);
        lua.set_string(RC::to_utf8_string(round->item));
        return 5;
    }

    bool bolt_round(Unreal::UObject* actor, Unreal::UClass* ammo, Unreal::UClass* projectile)
    {
        if (!ammo || !projectile) return false;
        auto* data = field<Unreal::FStructProperty>(actor, STR("AmmoType"));
        auto* caliber = data ? field<Unreal::FByteProperty>(data->GetStruct().Get(), ammo_caliber_name) : nullptr;
        if (!caliber || caliber->GetPropertyValueInContainer(data->ContainerPtrToValuePtr<void>(actor)) != rifle_caliber) return false;
        return (ammo == find<Unreal::UClass>(rifle_fmj_path) && projectile == find<Unreal::UClass>(rifle_fmj_projectile)) ||
            (ammo == find<Unreal::UClass>(rifle_incendiary_path) && projectile == find<Unreal::UClass>(rifle_incendiary_projectile));
    }

    // These stock rounds use the direct kinetic/penetration contact in CalcDmg.
    // Rounds with additional scripted effects need their own equivalent relay.
    constexpr std::array resident_direct_ammo{
        &profiles::nine_mm_ball, &profiles::nine_mm_ap,
        &profiles::forty_five_ball, &profiles::forty_five_hollow_point,
        &profiles::five_six_fmj, &profiles::five_six_ap,
        &profiles::thirty_06_fmj, &profiles::thirty_06_tandem, &profiles::fifty_cal_fmj,
        &profiles::magnum_338_fmj, &profiles::magnum_338_ap,
        &profiles::five_seven_ap, &profiles::five_seven_hp,
        &profiles::twelve_gauge_slugs, &profiles::twelve_gauge_dsapi, &profiles::twelve_gauge_buck,
        &profiles::twelve_gauge_hyperball,
    };

    bool resident_direct_projectile(Unreal::UClass* projectile)
    {
        if (!live(projectile)) return false;
        const auto path = projectile->GetPathName();
        return std::ranges::any_of(resident_direct_ammo, [&](const auto* round) {
            return path == round->projectile;
        });
    }

    struct ResidentRound
    {
        Unreal::UClass* ammo;
        Unreal::UClass* projectile;
        int caliber;
        int projectile_count;
        AmmoRowHandle row{};
    };

    const profiles::StockAmmo* stock_ammo_class(Unreal::UClass* ammo)
    {
        if (!live(ammo)) return nullptr;
        const auto path = ammo->GetPathName();
        const auto found = std::ranges::find_if(profiles::stock_ammo, [&](const auto* round) {
            return path == round->item;
        });
        return found == profiles::stock_ammo.end() ? nullptr : *found;
    }

    AmmoRowHandle ammo_class_row(Unreal::UClass* ammo)
    {
        auto* base = find<Unreal::UClass>(ammo_master_path);
        if (!live(ammo) || !base || ammo == base || !ammo->IsChildOf(base)) return {};
        auto* defaults = ammo->GetClassDefaultObject().Get();
        constexpr auto destroying = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        if (!defaults || defaults->IsUnreachable() || defaults->HasAnyFlags(destroying) ||
            defaults->GetClassPrivate() != ammo || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject)) return {};
        return ammo_row_handle(field<Unreal::FStructProperty>(defaults, STR("AmmoType")), defaults);
    }

    std::optional<ResidentRound> reflected_ammo(const AmmoRowHandle& row)
    {
        if (!row.data) return {};
        auto* type = row.table->GetRowStruct().Get();
        auto* item_field = field<Unreal::FClassProperty>(type, ammo_item_name);
        auto* caliber_field = field<Unreal::FByteProperty>(type, ammo_caliber_name);
        auto* count_field = field<Unreal::FIntProperty>(type, ammo_projectile_count_name);
        auto* projectile_field = field<Unreal::FClassProperty>(type, ammo_projectile_name);
        auto* projectile_base = find<Unreal::UClass>(projectile_path);
        if (!item_field || !caliber_field || !count_field || !projectile_field || !projectile_base) return {};
        auto* ammo = Unreal::Cast<Unreal::UClass>(
            item_field->GetObjectPropertyValue(item_field->ContainerPtrToValuePtr<void>(row.data)));
        auto* projectile = Unreal::Cast<Unreal::UClass>(
            projectile_field->GetObjectPropertyValue(projectile_field->ContainerPtrToValuePtr<void>(row.data)));
        const auto count = count_field->GetPropertyValueInContainer(row.data);
        const auto caliber = caliber_field->GetPropertyValueInContainer(row.data);
        const auto declared = ammo_class_row(ammo);
        auto* item_caliber = ammo && declared.data ? field<Unreal::FByteProperty>(
            ammo->GetClassDefaultObject().Get(), STR("Caliber")) : nullptr;
        if (!item_caliber || declared.table != row.table || declared.name != row.name ||
            item_caliber->GetPropertyValueInContainer(ammo->GetClassDefaultObject().Get()) != caliber ||
            !live(projectile) || !projectile->IsChildOf(projectile_base) ||
            count < 1 || count > silverfish::native_guest_item::resident_projectile_limit) return {};
        return ResidentRound{ammo, projectile, caliber, count, row};
    }

    std::optional<ResidentRound> resident_stock_round(const profiles::StockAmmo* round)
    {
        if (!round || round->projectile_count < 1 ||
            round->projectile_count > silverfish::native_guest_item::resident_projectile_limit) return {};
        auto* ammo = find<Unreal::UClass>(round->item);
        auto* projectile = find<Unreal::UClass>(round->projectile);
        if (!live(ammo) || !live(projectile)) return {};
        return ResidentRound{ammo, projectile, round->caliber, round->projectile_count, ammo_class_row(ammo)};
    }

    struct ResidentFirearm
    {
        Unreal::UClass* weapon;
        std::optional<profiles::Profile> magazine;
        const BoltProfile* bolt;
        int caliber = -1;
    };

    std::optional<ResidentFirearm> resident_firearm(Unreal::UObject* item_class)
    {
        if (auto* registered = qualified_weapon(item_class))
        {
            const auto* profile = stock_magazine(registered);
            return ResidentFirearm{registered, profile ? std::optional{*profile} : std::nullopt,
                profile ? nullptr : stock_bolt(registered)};
        }
        // Discover the same stock behavior on content classes without adding their paths to the registry.
        auto* weapon = Unreal::Cast<Unreal::UClass>(item_class);
        auto* base = find<Unreal::UClass>(weapon_base_path);
        if (!live(weapon) || !base || weapon == base || !weapon->IsChildOf(base) || stock_firearm(weapon)) return {};
        auto* defaults = weapon->GetClassDefaultObject().Get();
        constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
        if (!defaults || defaults->IsUnreachable() || defaults->HasAnyFlags(destroyed) || defaults->GetClassPrivate() != weapon ||
            !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject)) return {};

        static const std::array inherited{
            Unreal::FName{STR("FireWeapon")}, Unreal::FName{STR("Update_Mag")},
            Unreal::FName{STR("SolveReloadSequence")}, Unreal::FName{STR("ChangeAmmoType")},
        };
        if (!std::ranges::all_of(inherited, [&](const auto& name) {
                auto* function = defaults->GetFunctionByNameInChain(name);
                return function && function->GetOuterPrivate() == base;
            })) return {};

        auto* magazine = field<Unreal::FIntProperty>(defaults, STR("MagSize"));
        auto* burst = field<Unreal::FIntProperty>(defaults, STR("BurstLength"));
        auto* rate = field<Unreal::FDoubleProperty>(defaults, STR("FireRate"));
        auto* ammo = mounted_ammo(defaults);
        const auto* stock_round = stock_ammo_class(ammo);
        const auto round = stock_round ? resident_stock_round(stock_round) : reflected_ammo(ammo_class_row(ammo));
        if (!magazine || !burst || !rate || !round || round->ammo != ammo) return {};
        const int capacity = magazine->GetPropertyValueInContainer(defaults);
        const int burst_size = burst->GetPropertyValueInContainer(defaults);
        const double interval = rate->GetPropertyValueInContainer(defaults);
        if (capacity < 1 || capacity > 4096 || burst_size < 0 || burst_size > 64 ||
            !std::isfinite(interval) || interval <= 0 ||
            (stock_round && stock_round != &profiles::nine_mm_ball && !ammo_item_row_matches(ammo, *stock_round))) return {};
        profiles::Profile profile{
            {}, nullptr, false, capacity, burst_size, interval, true, stock_round, false,
            boolean(defaults, STR("Action_OnRelease"), true), nullptr, boolean(defaults, STR("SingleReload"), true),
        };
        if (!stock_magazine_shape(defaults, profile, round->caliber)) return {};
        return ResidentFirearm{weapon, profile, nullptr, round->caliber};
    }

    // The same loaded-round proof is used before observing the local projectile
    // and before debiting the authoritative detached magazine.
    std::optional<ResidentRound> resident_loaded_round(Unreal::UObject* receiver, const ResidentFirearm& firearm,
                                                        bool class_defaults = false)
    {
        const bool own_default = class_defaults && receiver && receiver == firearm.weapon->GetClassDefaultObject().Get() &&
            !receiver->IsUnreachable();
        auto* cost = field<Unreal::FIntProperty>(receiver, STR("AmmoCost_PerShot"));
        auto* capacity = field<Unreal::FIntProperty>(receiver, STR("MagSize"));
        if ((!own_default && !live(receiver)) || receiver->GetClassPrivate() != firearm.weapon ||
            !cost || cost->GetPropertyValueInContainer(receiver) != 1 ||
            !capacity || capacity->GetPropertyValueInContainer(receiver) < 1 ||
            !field<Unreal::FObjectProperty>(receiver, STR("InputIntercept")) ||
            object(receiver, STR("InputIntercept")) || !boolean(receiver, STR("UseEatherAsAmmo"), false)) return {};
        auto* ammo = mounted_ammo(receiver);
        const auto& profile = firearm.magazine;
        const auto* stock_round = stock_ammo_class(ammo);
        const auto round = stock_round ? resident_stock_round(stock_round) : reflected_ammo(ammo_class_row(ammo));
        if (!round || round->ammo != ammo || stock_projectile(receiver, round->projectile_count) != round->projectile)
            return {};
        if (profile)
        {
            const auto caliber = profile->ammo ? profile->ammo->caliber : firearm.caliber;
            if (round->caliber != caliber || !stock_magazine_shape(receiver, *profile, caliber)) return {};
        }
        else if (const auto* bolt = firearm.bolt;
                 !bolt || !stock_round || !stock_bolt_shape(receiver, *bolt) ||
                 !bolt_round(receiver, ammo, round->projectile)) return {};

        if (stock_round)
            return stock_round_matches(receiver, ammo, round->projectile, stock_round) ? round : std::nullopt;
        auto* loaded = field<Unreal::FStructProperty>(receiver, STR("AmmoType"));
        if (!loaded || loaded->GetStruct().Get() != round->row.table->GetRowStruct().Get() ||
            !loaded->Identical(loaded->ContainerPtrToValuePtr<void>(receiver), round->row.data)) return {};
        return round;
    }

    std::optional<ResidentRound> resident_saved_round(const ResidentFirearm& firearm, const Inventory& inventory)
    {
        const auto& profile = firearm.magazine;
        const profiles::Profile fallback{
            {}, nullptr, false, 0, 0, 0.0, false,
            firearm.bolt ? &profiles::thirty_06_fmj : &profiles::nine_mm_ball, false,
        };
        if (const auto* round = saved_magazine_round(profile ? *profile : fallback, firearm.weapon, inventory))
            return resident_stock_round(round);
        if (!profile || profile->underbarrel_mount) return {};

        auto* defaults = firearm.weapon->GetClassDefaultObject().Get();
        if (mounted_payload_matches(defaults, inventory)) return resident_loaded_round(defaults, firearm, true);
        auto* reference = field<Unreal::FStructProperty>(defaults, STR("DataStruct"));
        auto* saved = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        const auto stock = weapon_data(reference, defaults);
        const auto loaded = weapon_data(saved, inventory.item);
        if (!stock.type || stock.type != loaded.type) return {};
        const auto* selected = field<Unreal::FStructProperty>(stock.type, weapon_ammo_handle_name);
        for (Unreal::TFieldIterator<Unreal::FProperty> member(stock.type); member; ++member)
            if (*member != selected && !member->Identical_InContainer(stock.data, loaded.data)) return {};
        const auto round = reflected_ammo(ammo_row_handle(field<Unreal::FStructProperty>(
            loaded.type, weapon_ammo_handle_name), loaded.data));
        const auto caliber = profile->ammo ? profile->ammo->caliber : firearm.caliber;
        return round && round->caliber == caliber ? round : std::nullopt;
    }

    // A round can hit and destroy its projectile during the same Blueprint call.
    // Count the exact actor when it starts play, before stock impact processing.
    std::string_view reconcile_projectile_contact(Unreal::AActor* projectile, Unreal::UObject* pawn,
                                                  const ShotView& view, bool single_projectile);
    struct ReportedNpcHit
    {
        Unreal::FWeakObjectPtr projectile;
        Unreal::FWeakObjectPtr target;
        AimVector direction{};
    };
    ReportedNpcHit reported_npc_hit(Unreal::AActor* projectile, Unreal::UObject* pawn, const ShotView& view);
    void commit_reported_npc_hit(const ReportedNpcHit& hit, Unreal::UObject* pawn);

    thread_local std::string_view fixture_shot_contact;

    bool fixture_shot_contact_enabled()
    {
        static const bool enabled = env("SILVERFISH_COOP_HEADLESS") &&
            (env("SILVERFISH_COOP_NATIVE_FIXTURES") || env("SILVERFISH_COOP_TITLE_FIXTURES"));
        return enabled;
    }

    int read_fixture_shot_contact(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 0) return 0;
        lua.set_string(fixture_shot_contact);
        return 1;
    }

    struct TapBirths
    {
        Unreal::UWorld* world;
        Unreal::UObject* pawn;
        Unreal::UClass* projectile;
        const ShotView* view;
        bool single_projectile{};
        int count{};
        bool owned{true};
        ReportedNpcHit hit;
    };

    thread_local TapBirths* active_tap{};
    auto tap_birth_hook = Hook::ERROR_ID;

    struct TapObservation
    {
        explicit TapObservation(TapBirths* shot) : previous(std::exchange(active_tap, shot)) {}
        ~TapObservation() { active_tap = previous; }

        TapBirths* previous;
    };

    void count_guest_projectile(Unreal::AActor* actor, Unreal::UObject* pawn, int& count, bool& owned,
                                const ShotView* view, bool single_projectile, ReportedNpcHit& pending)
    {
        if (!pawn) return;
        const auto* owner = object(actor, STR("Owner"));
        const auto* instigator = object(actor, STR("Instigator"));
        // Reactions inside the same Blueprint call can launch another actor's weapon.
        // A round with only one matching identity still invalidates the receipt.
        if (owner != pawn && instigator != pawn) return;
        ++count;
        owned = owned && authority(actor) && owner == pawn && instigator == pawn;
        std::string_view result = "no_contact";
        if (owned && view && view->contact)
        {
            if (single_projectile) pending = reported_npc_hit(actor, pawn, *view);
            result = pending.target.Get() ? "guest_npc_report_received" :
                reconcile_projectile_contact(actor, pawn, *view, single_projectile);
        }
        if (fixture_shot_contact_enabled()) fixture_shot_contact = result;
    }

    bool install_tap_birth_hook()
    {
        if (tap_birth_hook != Hook::ERROR_ID) return true;
        tap_birth_hook = Hook::RegisterBeginPlayPreCallback(
            [](Hook::TCallbackIterationData<void>&, Unreal::AActor* actor) {
                auto* shot = active_tap;
                if (!shot || !actor || actor->GetClassPrivate() != shot->projectile || actor->GetWorld() != shot->world) return;
                count_guest_projectile(actor, shot->pawn, shot->count, shot->owned, shot->view, shot->single_projectile, shot->hit);
            }, {false, false, STR("SilverfishCoopNative"), STR("Count stock guest tap projectiles before impact")});
        return tap_birth_hook != Hook::ERROR_ID;
    }

    constexpr auto aim_vector_type = STR("/Script/CoreUObject.Vector");
    constexpr auto aim_rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto aim_hit_type = STR("/Script/Engine.HitResult");
    constexpr auto scene_component_type = STR("/Script/Engine.SceneComponent");

    bool aim_vector_field(Unreal::FStructProperty* property, const Unreal::TCHAR* type)
    {
        return property && property->GetSize() == sizeof(AimVector) &&
            property->GetStruct().Get() == find<Unreal::UScriptStruct>(type);
    }

    std::optional<AimVector> read_aim_vector(Unreal::FStructProperty* property, const void* source)
    {
        AimVector result{};
        std::memcpy(result.data(), property->ContainerPtrToValuePtr<void>(source), sizeof(result));
        if (!std::ranges::all_of(result, [](double value) { return std::isfinite(value); })) return {};
        return result;
    }

    std::optional<AimVector> actor_aim_vector(Unreal::UObject* object, const Unreal::TCHAR* path,
                                              const Unreal::TCHAR* type = aim_vector_type)
    {
        auto* fn = find<Unreal::UFunction>(path);
        auto* result = fn ? Unreal::CastField<Unreal::FStructProperty>(fn->GetReturnProperty()) : nullptr;
        if (!fn || !fn->HasAnyFunctionFlags(Unreal::FUNC_Native) || fn->GetNumParms() != 1 ||
            fn->GetParmsSize() != sizeof(AimVector) || !aim_vector_field(result, type) ||
            result->GetOffset_Internal() != 0) return {};
        AimVector storage{};
        object->ProcessEvent(fn, storage.data());
        return read_aim_vector(result, storage.data());
    }

    Unreal::UObject* shot_component(Unreal::UObject* owner, const Unreal::TCHAR* name, const Unreal::TCHAR* type)
    {
        auto* component = object(owner, name);
        return live(component) && component->GetOuterPrivate() == owner &&
            component->GetClassPrivate() == find<Unreal::UClass>(type) ? component : nullptr;
    }

    constexpr auto component_location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
    constexpr auto component_forward = STR("/Script/Engine.SceneComponent:GetForwardVector");
    constexpr auto camera_component = STR("/Script/Engine.CameraComponent");
    constexpr auto muzzle_component = STR("/Script/Engine.ArrowComponent");

    struct AimParameters
    {
        alignas(16) std::array<std::byte, 512> data{};
        std::array<Unreal::FProperty*, 2> initialized{};
        std::size_t count{};

        void initialize(Unreal::FProperty* property)
        {
            property->InitializeValue_InContainer(data.data());
            initialized[count++] = property;
        }

        ~AimParameters()
        {
            while (count) initialized[--count]->DestroyValue_InContainer(data.data());
        }
    };

    struct AimContact
    {
        AimVector point;
        Unreal::UObject* actor{};
        bool hit{};
    };

    struct ContactHitResult
    {
        Unreal::UObject* actor;
        Unreal::FStructProperty* field;
        void* storage;
    };

    std::optional<AimContact> trace_shot(Unreal::UObject* context_object, const AimVector& origin,
                                        const AimVector& destination, std::uint8_t trace_channel,
                                        std::span<Unreal::UObject* const> exclusions, ContactHitResult* copy = nullptr)
    {
        auto* library = find<Unreal::UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* fn = find<Unreal::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        if (!library || !fn || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            !fn->HasAnyFunctionFlags(Unreal::FUNC_Native) || fn->GetNumParms() != 13 ||
            fn->GetParmsSize() > sizeof(AimParameters::data)) return {};
        auto* context = input<Unreal::FObjectProperty>(fn, STR("WorldContextObject"), 0);
        auto* start = input<Unreal::FStructProperty>(fn, STR("Start"), 8);
        auto* end = input<Unreal::FStructProperty>(fn, STR("End"), 0x20);
        auto* channel = input<Unreal::FByteProperty>(fn, STR("TraceChannel"), 0x38);
        auto* complex = input<Unreal::FBoolProperty>(fn, STR("bTraceComplex"), 0x39);
        auto* ignored = field<Unreal::FArrayProperty>(fn, STR("ActorsToIgnore"));
        auto* actor = ignored ? Unreal::CastField<Unreal::FObjectProperty>(ignored->GetInner()) : nullptr;
        auto* hit = field<Unreal::FStructProperty>(fn, STR("OutHit"));
        auto* hit_type = find<Unreal::UScriptStruct>(aim_hit_type);
        auto* impact = field<Unreal::FStructProperty>(hit_type, STR("ImpactPoint"));
        auto* ignore_self = field<Unreal::FBoolProperty>(fn, STR("bIgnoreSelf"));
        auto* found = Unreal::CastField<Unreal::FBoolProperty>(fn->GetReturnProperty());
        auto* hit_component = field<Unreal::FWeakObjectProperty>(hit_type, STR("Component"));
        if (!context || !aim_vector_field(start, aim_vector_type) || !aim_vector_field(end, aim_vector_type) ||
            !channel || !complex || !actor || actor->GetOffset_Internal() != 0 ||
            !hit || !hit_type || hit->GetStruct().Get() != hit_type || !hit->HasAnyPropertyFlags(Unreal::CPF_OutParm) ||
            !aim_vector_field(impact, STR("/Script/Engine.Vector_NetQuantize")) ||
            !ignore_self || !found) return {};

        AimParameters arguments;
        arguments.initialize(ignored);
        arguments.initialize(hit);
        auto* data = arguments.data.data();
        Unreal::FScriptArrayHelper actors(ignored, ignored->ContainerPtrToValuePtr<void>(data));
        for (auto* exclusion : exclusions)
            if (exclusion) actor->SetObjectPropertyValue(actors.GetRawPtr(actors.AddValue()), exclusion);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), context_object);
        std::memcpy(start->ContainerPtrToValuePtr<void>(data), origin.data(), sizeof(origin));
        std::memcpy(end->ContainerPtrToValuePtr<void>(data), destination.data(), sizeof(destination));
        channel->SetPropertyValueInContainer(data, trace_channel);
        complex->SetPropertyValueInContainer(data, true);
        ignore_self->SetPropertyValueInContainer(data, true);
        library->ProcessEvent(fn, data);
        if (!found->GetPropertyValueInContainer(data)) return AimContact{destination};
        const auto* result = hit->ContainerPtrToValuePtr<void>(data);
        const auto point = read_aim_vector(impact, result);
        if (!point) return {};
        auto* component = hit_component ? hit_component->GetPropertyValueInContainer(result).Get() : nullptr;
        auto* hit_actor = live(component) ? component->GetOuterPrivate() : nullptr;
        if (copy && hit_actor == copy->actor)
            copy->field->CopyCompleteValue(copy->field->ContainerPtrToValuePtr<void>(copy->storage), result);
        return AimContact{*point, hit_actor, true};
    }

    constexpr std::uint8_t visibility_trace = 1;
    constexpr std::uint8_t projectile_trace = 2; // Stock projectile MovementUpdate.
    constexpr std::size_t max_contact_barriers = 3;

    AimVector difference(const AimVector& left, const AimVector& right)
    {
        return {left[0] - right[0], left[1] - right[1], left[2] - right[2]};
    }

    AimVector ahead(const AimVector& point, const AimVector& forward, double distance)
    {
        return {point[0] + forward[0] * distance, point[1] + forward[1] * distance, point[2] + forward[2] * distance};
    }

    double squared_length(const AimVector& vector)
    {
        return vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2];
    }

    AimVector shot_axis(const AimVector& muzzle, const AimVector& target, const AimVector& view_forward)
    {
        const auto toward = difference(target, muzzle);
        const auto forward_distance = toward[0] * view_forward[0] + toward[1] * view_forward[1] +
            toward[2] * view_forward[2];
        // An obstruction between the eye and muzzle cannot make the round travel backward.
        if (forward_distance < 1.0) return view_forward;
        const double length = std::sqrt(squared_length(toward));
        return {toward[0] / length, toward[1] / length, toward[2] / length};
    }

    double stock_sight_range(Unreal::UObject* pawn)
    {
        auto* range = field<Unreal::FDoubleProperty>(pawn, STR("SightRange"));
        const double distance = range ? range->GetPropertyValueInContainer(pawn) : 0.0;
        return std::isfinite(distance) && distance > 0.0 ? distance : 0.0;
    }

    double projectile_real(Unreal::UObject* projectile, const Unreal::TCHAR* name)
    {
        auto* property = field<Unreal::FNumericProperty>(projectile, name);
        return property && property->IsFloatingPoint()
            ? property->GetFloatingPointPropertyValue(property->ContainerPtrToValuePtr<void>(projectile)) : 0.0;
    }

    std::optional<AimContact> guest_aim_point(Unreal::UObject* pawn, Unreal::UObject* weapon,
                                             const AimVector& eye, const AimVector& forward)
    {
        const auto distance = stock_sight_range(pawn);
        if (distance <= 0.0) return {};
        return trace_shot(pawn, eye, ahead(eye, forward, distance), visibility_trace, std::array{weapon});
    }

    bool available_projectile_target(Unreal::UObject* actor, Unreal::UWorld* world, bool allow_dead_replica = false)
    {
        auto* target = live(actor) ? Unreal::Cast<Unreal::AActor>(actor) : nullptr;
        if (!target || !silverfish::campaign_npc::is_actor_in_visible_world(target, world)) return false;
        // Characters expose Alive. Stock destructible props only expose Health.
        auto* alive = field<Unreal::FBoolProperty>(target, STR("Alive"));
        if (alive && !alive->GetPropertyValueInContainer(target) && !allow_dead_replica) return false;
        static const Unreal::FName player_name{STR("Player_FP_C")};
        for (const Unreal::UStruct* type = target->GetClassPrivate(); type; type = type->GetSuperStruct())
            if (type->GetFName() == player_name && type->GetPathName() == pawn_path) return false;
        return true;
    }

    constexpr auto physics_prop_damage =
        STR("/Game/Classes/Actors/PhysicsProp_Master_BP.PhysicsProp_Master_BP_C:DealDamage");

    const Unreal::TCHAR* placed_destructible_damage(Unreal::UObject* actor, Unreal::UWorld* world)
    {
        if (!live(actor) || !actor->HasAnyFlags(Unreal::RF_WasLoaded) ||
            !available_projectile_target(actor, world)) return nullptr;
        auto* health = field<Unreal::FDoubleProperty>(actor, STR("Health"));
        auto* destroying = field<Unreal::FBoolProperty>(actor, STR("bActorIsBeingDestroyed"));
        const double hp = health ? health->GetPropertyValueInContainer(actor) : 0.;
        if (!destroying || destroying->GetPropertyValueInContainer(actor) || !std::isfinite(hp) || hp <= 0.)
            return nullptr;
        constexpr std::array paths{
            STR("/Game/Classes/ScriptingActors/Simple_DestroyTarget_BP.Simple_DestroyTarget_BP_C:DealDamage"),
            STR("/Game/Assets/StaticMeshes/Destructable/Static_DestructableObject_Master_BP.Static_DestructableObject_Master_BP_C:DealDamage"),
            STR("/Game/Classes/Equipment/Eqp_LandMine.Eqp_LandMine_C:DealDamage"),
        };
        for (const auto* path : paths)
        {
            auto* method = find<Unreal::UFunction>(path);
            auto* base = method ? Unreal::Cast<Unreal::UClass>(method->GetOuterPrivate()) : nullptr;
            if (base && actor->IsA(base)) return path;
        }
        return nullptr;
    }

    bool takes_projectile_damage(Unreal::UObject* actor)
    {
        const Unreal::FName damage_function{STR("DealDamage"), Unreal::FNAME_Find};
        return actor->GetFunctionByNameInChain(damage_function) != nullptr;
    }

    struct ContactReference
    {
        Unreal::FWeakObjectPtr marker;
        unsigned number;
    };
    std::map<Unreal::UObject*, ContactReference> contact_references;

    unsigned contact_reference(Unreal::UObject* target)
    {
        auto bound = contact_references.find(target);
        if (bound == contact_references.end()) return 0;
        auto* marker = bound->second.marker.Get();
        if (live(marker) && object(marker, STR("Owner")) == target) return bound->second.number;
        contact_references.erase(bound);
        return 0;
    }

    int bind_contact_reference(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw()) return 0;
        if (lua.get_stack_size() == 0)
            silverfish::native_guest_item::clear_stock_npc_contact_references();
        else if (lua.is_string())
        {
            const auto path = RC::to_generic_string(lua.get_string());
            silverfish::native_guest_item::bind_stock_npc_contact_reference(find<Unreal::UObject>(path.c_str()));
        }
        return 0;
    }

    Unreal::UObject* resolve_npc_reference(std::string_view identity, Unreal::UWorld* world)
    {
        if (!valid_contact_path(identity)) return nullptr;
        const auto number = contact_number(identity);
        Unreal::UObject* target{};
        if (number)
        {
            for (const auto& [candidate, reference] : contact_references)
            {
                if (reference.number != number) continue;
                auto* marker = reference.marker.Get();
                if (live(marker) && object(marker, STR("Owner")) == candidate)
                {
                    target = candidate;
                    break;
                }
            }
        }
        else
        {
            auto* candidate = silverfish::native_zone::find_level_actor(world, identity);
            if (candidate && !silverfish::campaign_npc::is_spawned_stock_npc(candidate)) target = candidate;
        }
        return authority(target) && available_projectile_target(target, world) &&
            field<Unreal::FBoolProperty>(target, STR("Alive")) ? target : nullptr;
    }

    Unreal::UObject* resolve_shared_npc(std::string_view identity, Unreal::UWorld* world)
    {
        auto* target = resolve_npc_reference(identity, world);
        return target && takes_projectile_damage(target) ? target : nullptr;
    }

    ReportedNpcHit reported_npc_hit(Unreal::AActor* projectile, Unreal::UObject* pawn, const ShotView& view)
    {
        if (!view.contact || !view.muzzle || !view.target) return {};
        const auto origin = actor_aim_vector(projectile, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        auto* velocity_field = field<Unreal::FStructProperty>(projectile, STR("Velocity"));
        if (!origin || !aim_vector_field(velocity_field, aim_vector_type) ||
            squared_length(difference(*origin, *view.muzzle)) > 1.0) return {};
        const auto velocity = read_aim_vector(velocity_field, projectile);
        if (!velocity) return {};
        const auto offset = difference(*view.contact, *origin);
        const auto distance = std::sqrt(squared_length(offset));
        const auto speed = std::sqrt(squared_length(*velocity));
        const auto life = projectile_real(projectile, STR("Life"));
        const auto sight = stock_sight_range(pawn);
        const auto axis = shot_axis(*view.muzzle, *view.target, view.direction);
        if (!(distance >= 1.0 && speed >= 1.0 && life > 0.0 && distance <= std::min(sight, speed * life)) ||
            squared_length(difference(ahead(*origin, axis, distance), *view.contact)) > 1.0) return {};
        auto* target = resolve_shared_npc(view.contact_actor, projectile->GetWorld());
        if (!target) return {};
        return {Unreal::FWeakObjectPtr(projectile), Unreal::FWeakObjectPtr(target), axis};
    }

    void commit_reported_npc_hit(const ReportedNpcHit& hit, Unreal::UObject* pawn)
    {
        auto* projectile = Unreal::Cast<Unreal::AActor>(hit.projectile.Get());
        auto* target = hit.target.Get();
        if (!authority(projectile) || !authority(target) || !available_projectile_target(target, projectile->GetWorld()) ||
            object(projectile, STR("Instigator")) != pawn || object(projectile, STR("Owner")) != pawn) return;
        constexpr auto base = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/Wep_Projectile_Master_BP.Wep_Projectile_Master_BP_C");
        constexpr auto calc_path = STR("/Game/Classes/Weapons/Wep_Assets/Projectiles/Wep_Projectile_Master_BP.Wep_Projectile_Master_BP_C:CalcDmg");
        auto* projectile_class = find<Unreal::UClass>(base);
        auto* calc = find<Unreal::UFunction>(calc_path);
        auto* result = input<Unreal::FStructProperty>(calc, STR("Hit"), 0);
        if (!calc || !projectile_class || !projectile->IsA(projectile_class) ||
            calc->GetOuterPrivate() != projectile_class || projectile->GetFunctionByNameInChain(calc->GetFName()) != calc ||
            calc->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || calc->GetNumParms() != 1 ||
            calc->GetReturnProperty() || !result || result->GetStruct().Get() != find<Unreal::UScriptStruct>(aim_hit_type) ||
            calc->GetParmsSize() != result->GetSize() || calc->GetParmsSize() > sizeof(AimParameters::data)) return;

        // Find the current target's hit component locally. The original route
        // through the host's world cannot veto the guest's contact.
        const auto center = actor_aim_vector(target, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        if (!center) return;
        AimParameters arguments;
        arguments.initialize(result);
        ContactHitResult copy{target, result, arguments.data.data()};
        const std::array ignored{pawn, object(pawn, STR("EquipedItem"))};
        for (double height : {0.0, 35.0, -35.0, 70.0})
        {
            const auto point = ahead(*center, {0, 0, 1}, height);
            const auto start = ahead(point, hit.direction, -160.0);
            const auto end = ahead(point, hit.direction, 160.0);
            const auto contact = trace_shot(projectile, start, end, projectile_trace, ignored, &copy);
            if (!contact || contact->actor != target) continue;
            // The original shot has already spent its stock round. Resolve one
            // stock damage call and retire its projectile before it can hit again.
            projectile->SetActorTickEnabled(false);
            projectile->ProcessEvent(calc, arguments.data.data());
            if (auto* remaining = Unreal::Cast<Unreal::AActor>(hit.projectile.Get()); live(remaining))
                remaining->K2_DestroyActor();
            if (fixture_shot_contact_enabled()) fixture_shot_contact = "committed_guest_npc_contact";
            return;
        }
        if (fixture_shot_contact_enabled()) fixture_shot_contact = "guest_npc_component_unavailable";
    }

    template <typename T>
    T* resident_damage_parameter(Unreal::UFunction* function, const Unreal::TCHAR* name, bool output = false)
    {
        auto* property = field<T>(function, name);
        if (!property || !property->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm) ||
            property->HasAnyPropertyFlags(Unreal::CPF_OutParm) != output) return nullptr;
        const auto offset = property->GetOffset_Internal();
        return offset >= 0 && offset + property->GetSize() <= function->GetParmsSize() ? property : nullptr;
    }

    struct ResidentDamageCall
    {
        Unreal::UFunction* function{};
        Unreal::FStructProperty *damage{}, *hit{}, *force{};
        Unreal::FObjectProperty* instigator{};
        Unreal::FBoolProperty *breacher{}, *lethal{};
        Unreal::FDoubleProperty *total{}, *kinetic{}, *penetration{};

        bool bind(Unreal::UObject* target, Unreal::UObject* pawn, const Unreal::TCHAR* stock_damage)
        {
            const Unreal::FName name{STR("DealDamage"), Unreal::FNAME_Find};
            function = target->GetFunctionByNameInChain(name);
            if (!function || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
                function->GetNumParms() != 7 || function->GetReturnProperty() ||
                function->GetParmsSize() > sizeof(AimParameters::data)) return false;
            if (!stock_damage)
            {
                if (!silverfish::campaign_npc::is_stock_npc_damage_function(function)) return false;
            }
            else
            {
                auto* base = find<Unreal::UFunction>(stock_damage);
                if (!base) return false;
                auto* source = static_cast<Unreal::UStruct*>(function);
                while (source && source != base) source = source->GetSuperStruct();
                if (!source) return false;
            }
            damage = resident_damage_parameter<Unreal::FStructProperty>(function, STR("Damage"));
            hit = resident_damage_parameter<Unreal::FStructProperty>(function, STR("Hit"));
            force = resident_damage_parameter<Unreal::FStructProperty>(function, STR("ImpactForce"));
            instigator = resident_damage_parameter<Unreal::FObjectProperty>(function, STR("Instigator"));
            breacher = resident_damage_parameter<Unreal::FBoolProperty>(function, STR("BreacherDmg"));
            total = resident_damage_parameter<Unreal::FDoubleProperty>(function, STR("TotalDamage"), true);
            lethal = resident_damage_parameter<Unreal::FBoolProperty>(function, STR("IsLethal"), true);
            auto* damage_struct = find<Unreal::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/Damage_Struct.Damage_Struct"));
            auto* instigator_class = instigator ? instigator->GetPropertyClass().Get() : nullptr;
            if (!damage_struct || !damage || damage->GetStruct().Get() != damage_struct || damage->GetSize() != 88 ||
                !hit || hit->GetStruct().Get() != find<Unreal::UScriptStruct>(aim_hit_type) ||
                !aim_vector_field(force, aim_vector_type) || !instigator_class || !pawn->IsA(instigator_class) ||
                !breacher || !total || !lethal) return false;
            kinetic = field<Unreal::FDoubleProperty>(damage_struct, STR("Kenetic_2_47ECE93447043FC41017B8B98F2C7DE5"));
            penetration = field<Unreal::FDoubleProperty>(damage_struct,
                STR("ArmorPenitration_4_E48DD35840D3699D8F37E48678EF29E4"));
            return kinetic && penetration;
        }
    };

    Unreal::UObject* stock_owned_skeletal_mesh(Unreal::UObject* target)
    {
        auto* mesh = object(target, STR("Mesh"));
        auto* skeletal = find<Unreal::UClass>(STR("/Script/Engine.SkeletalMeshComponent"));
        return live(mesh) && skeletal && mesh->IsA(skeletal) && mesh->GetOuterPrivate() == target ? mesh : nullptr;
    }

    bool resident_contact_component(const Context& context, Unreal::UObject* target, const AimVector& impact,
        const AimVector& direction, Unreal::FStructProperty* hit, void* arguments, bool player, bool stock_npc)
    {
        ContactHitResult copy{target, hit, arguments};
        const std::array ignored{context.pawn, object(context.pawn, STR("EquipedItem"))};
        // Recover the hit structure at the reported actor, without tracing the
        // flight path through geometry that may differ on the host.
        const auto test = [&](const AimVector& point, double radius) {
            const auto contact = trace_shot(context.pawn, ahead(point, direction, -radius),
                ahead(point, direction, radius), projectile_trace, ignored, &copy);
            return contact && contact->actor == target;
        };
        if (test(impact, 12.0) || test(impact, 60.0)) return true;
        const auto center = actor_aim_vector(target, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        if (!center) return false;
        const bool nearby = squared_length(difference(*center, impact)) <= 350.0 * 350.0;
        if (!nearby && !player && !stock_npc) return false;
        // Player IDs and scoped NPC identities still resolve to the same combatant
        // after they move. Rebuild the hit at their current pose when it arrives late.
        const auto shifted = nearby
            ? ahead(*center, {0, 0, 1}, std::clamp(impact[2] - (*center)[2], -70.0, 70.0))
            : *center;
        if (test(shifted, 120.0) || test(*center, 120.0)) return true;

        // A host-side obstruction or pose can hide a component the guest hit.
        // The caller already qualified the target and requires authored targets
        // to be near the reported point before building this stock HitResult.
        namespace melee = silverfish::native_guest_melee;
        auto* component = player ? melee::player_contact_capsule(target)
                                 : stock_npc ? stock_owned_skeletal_mesh(target) : nullptr;
        if (!component && !player)
        {
            auto* primitive = find<Unreal::UClass>(STR("/Script/Engine.PrimitiveComponent"));
            auto* root = object(target, STR("RootComponent"));
            if (primitive && live(root) && root->IsA(primitive) && root->GetOuterPrivate() == target)
                component = root;
        }
        return component && silverfish::native_guest_melee::build_stock_contact_hit(
            target, component, nearby ? impact : *center, direction, hit, hit->ContainerPtrToValuePtr<void>(arguments));
    }

    void enrich_resident_projectile_bone(Unreal::UObject* target, Unreal::FStructProperty* hit, void* arguments,
        std::string_view name)
    {
        namespace items = silverfish::native_guest_item;
        auto* mesh = items::resident_projectile_mesh(target);
        auto* type = hit->GetStruct().Get();
        auto* component = field<Unreal::FWeakObjectProperty>(type, STR("Component"));
        auto* bone = field<Unreal::FNameProperty>(type, STR("BoneName"));
        Unreal::FName resolved{};
        if (!mesh || !component || !bone || !items::valid_resident_projectile_bone(name) ||
            !silverfish::native_guest_melee::resolve_contact_bone(mesh, name, resolved)) return;

        // Keep the host's qualified stock hit until both skeletal fields verify together.
        AimParameters staged;
        staged.initialize(hit);
        auto* original = hit->ContainerPtrToValuePtr<void>(arguments);
        auto* result = hit->ContainerPtrToValuePtr<void>(staged.data.data());
        hit->CopyCompleteValue(result, original);
        component->SetPropertyValueInContainer(result, Unreal::FWeakObjectPtr{mesh});
        bone->SetPropertyValueInContainer(result, resolved);
        if (component->GetPropertyValueInContainer(result).Get() == mesh &&
            bone->GetPropertyValueInContainer(result) == resolved)
            hit->CopyCompleteValue(original, result);
    }

    bool settle_reported_npc_defeat(Unreal::UObject* target, Unreal::UObject* pawn, Unreal::FDoubleProperty* health,
        double surviving_health)
    {
        if (!health || !live(pawn) || !authority(target) || !boolean(target, STR("Alive"), true)) return false;
        namespace npcs = silverfish::campaign_npc;
        const auto [die, kind] = npcs::stock_npc_death(target);
        if (!die || die->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || die->GetReturnProperty())
            return false;

        AimParameters arguments;
        void* inputs{};
        if (kind == npcs::StockDeathKind::turret)
        {
            auto* broken = resident_damage_parameter<Unreal::FBoolProperty>(die, STR("Droken"));
            auto* instigator = resident_damage_parameter<Unreal::FObjectProperty>(die, STR("Instigator"));
            auto* instigator_class = instigator ? instigator->GetPropertyClass().Get() : nullptr;
            if (die->GetNumParms() != 2 || die->GetParmsSize() > arguments.data.size() ||
                !broken || !instigator_class || !pawn->IsA(instigator_class)) return false;
            inputs = arguments.data.data();
            broken->SetPropertyValueInContainer(inputs, true);
            instigator->SetObjectPropertyValue(instigator->ContainerPtrToValuePtr<void>(inputs), pawn);
        }
        else if (die->GetNumParms() != 0 || die->GetParmsSize() != 0) return false;

        Unreal::FObjectProperty* credit{};
        Unreal::FWeakObjectPtr previous_killer;
        if (kind == npcs::StockDeathKind::character)
        {
            credit = field<Unreal::FObjectProperty>(target, STR("LastDamagedMe"));
            auto* killer_class = credit ? credit->GetPropertyClass().Get() : nullptr;
            if (!killer_class || !pawn->IsA(killer_class)) return false;
            previous_killer = Unreal::FWeakObjectPtr{object(target, STR("LastDamagedMe"))};
            credit->SetObjectPropertyValue(credit->ContainerPtrToValuePtr<void>(target), pawn);
        }

        // The admitted shooter reported a verified local defeat. The host's pose
        // and resistances can differ, so the host's damage roll can leave it alive.
        // Die owns the credited kill, stock loot and witness effects.
        const Unreal::FWeakObjectPtr lifetime{target};
        health->SetPropertyValueInContainer(target, 0.0);
        target->ProcessEvent(die, inputs);
        auto* remaining = lifetime.Get();
        if (!live(remaining) || boolean(remaining, STR("Alive"), false)) return true;
        if (health->GetPropertyValueInContainer(remaining) == 0.0)
        {
            health->SetPropertyValueInContainer(remaining, surviving_health);
            if (credit && object(remaining, STR("LastDamagedMe")) == pawn)
                credit->SetObjectPropertyValue(credit->ContainerPtrToValuePtr<void>(remaining), previous_killer.Get());
        }
        return false;
    }

    std::string_view apply_resident_contact(const Context& context, Unreal::UClass* projectile, std::string_view identity,
        const AimVector& impact, const AimVector& velocity, std::string_view bone, bool guest_defeat, double guest_loss)
    {
        const auto bounded = [](const AimVector& values) {
            return std::ranges::all_of(values, [](double value) {
                return std::isfinite(value) && std::abs(value) <= 2'000'000.0;
            });
        };
        if (!bounded(impact) || !bounded(velocity) || !resident_direct_projectile(projectile))
            return "native_weapon_contact_payload";
        const double speed = std::hypot(velocity[0], velocity[1], velocity[2]);
        auto* defaults = projectile->GetClassDefaultObject().Get();
        if (!defaults || defaults->GetClassPrivate() != projectile || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject))
            return "native_weapon_contact_projectile";
        auto* mass = field<Unreal::FDoubleProperty>(defaults, STR("Mass"));
        auto* ref = field<Unreal::FDoubleProperty>(defaults, STR("RefSpeed"));
        auto* kinetic = field<Unreal::FDoubleProperty>(defaults, STR("KeneticCof"));
        auto* pen = field<Unreal::FDoubleProperty>(defaults, STR("ArmorPenitration"));
        auto* breach = field<Unreal::FBoolProperty>(defaults, STR("Breacher Dmg"));
        if (!mass || !ref || !kinetic || !pen || !breach) return "native_weapon_contact_projectile";
        const double reference_speed = ref->GetPropertyValueInContainer(defaults);
        const double force_mass = mass->GetPropertyValueInContainer(defaults);
        if (!std::isfinite(reference_speed) || reference_speed < 1 || speed < 1 || speed > 4 * reference_speed ||
            !std::isfinite(force_mass) || force_mass < 0) return "native_weapon_contact_velocity";

        // CalcDmg's stock inputs. Use the contact's actual velocity and the
        // verified spent round's defaults, then let the stock target apply its own
        // resistances, critical components, reactions, and death handling.
        const double ratio = speed / reference_speed;
        const double kinetic_damage = kinetic->GetPropertyValueInContainer(defaults) * ratio;
        const double penetration_damage = pen->GetPropertyValueInContainer(defaults) * ratio;
        if (!std::isfinite(kinetic_damage) || !std::isfinite(penetration_damage) ||
            kinetic_damage < 0 || penetration_damage < 0 || kinetic_damage + penetration_damage <= 0)
            return "native_weapon_contact_damage_profile";
        const auto direction = ahead(AimVector{}, velocity, 1 / speed);
        const double force_magnitude = force_mass > 0 ? std::clamp(force_mass * .003 * speed, 50.0, 10'000.0) : 0.0;
        const auto impulse = ahead(AimVector{}, direction, force_magnitude);
        const bool player = identity.starts_with("player:");
        auto* target = player ? silverfish::native_guest_melee::player_contact_target(identity, context.world)
                              : resolve_shared_npc(identity, context.world);
        namespace props = silverfish::native_stock_prop_motion;
        Unreal::UObject* prop_body{};
        const Unreal::TCHAR* environment_damage{};
        if (!target && !player)
        {
            Unreal::UObject* candidate{};
            const bool runtime = identity.starts_with("runtime:");
            if (runtime)
            {
                const auto serial = identity.substr(8);
                if (serial.empty() || serial.size() > 5 || serial.front() == '0') return "native_weapon_contact_target";
                unsigned id{};
                const auto [end, error] = std::from_chars(serial.data(), serial.data() + serial.size(), id);
                if (error != std::errc{} || end != serial.data() + serial.size() || !id || id > 65535)
                    return "native_weapon_contact_target";
                candidate = props::resolve_runtime_reference(context.world, silverfish::native_save_scope::selected_id(), id);
            }
            else if (valid_contact_path(identity))
            {
                candidate = silverfish::native_zone::find_level_actor(context.world, identity);
                if (!candidate && silverfish::native_zone::registered_streamed_actor_unavailable(context.world, identity))
                    return "native_weapon_contact_room_pending";
            }
            if (authority(candidate))
            {
                prop_body = props::projectile_body(context.world, candidate, true);
                environment_damage = prop_body ? physics_prop_damage : placed_destructible_damage(candidate, context.world);
                if (environment_damage) target = candidate;
            }
        }
        if (!target) return "native_weapon_contact_target";
        if (player && !silverfish::native_death::friendly_fire_pair(context.pawn, target))
            return "native_weapon_contact_friendly_fire_disabled";
        auto* owner = player ? object(target, STR("Save")) : target;
        auto* health = field<Unreal::FDoubleProperty>(owner, player ? STR("PlayerHealth") : STR("Health"));
        const double before = health ? health->GetPropertyValueInContainer(owner) : 0.0;
        if (!std::isfinite(before) || before <= 0) return "native_weapon_contact_target";
        if ((player || environment_damage) && (!bone.empty() || guest_defeat || guest_loss > 0.)) return "native_weapon_contact_bone_unavailable";
        const auto* stock_damage = player ? STR("/Game/Classes/Player/Player_FP.Player_FP_C:DealDamage")
            : environment_damage;
        ResidentDamageCall call;
        if (!call.bind(target, context.pawn, stock_damage)) return "native_weapon_contact_stock_schema";
        AimParameters arguments;
        arguments.initialize(call.damage);
        arguments.initialize(call.hit);
        auto* data = arguments.data.data();
        if (prop_body)
        {
            const auto center = actor_aim_vector(target, STR("/Script/Engine.Actor:K2_GetActorLocation"));
            if (!center || squared_length(difference(*center, impact)) > 350.0 * 350.0 ||
                !silverfish::native_guest_melee::build_stock_contact_hit(target, prop_body, impact, direction,
                    call.hit, call.hit->ContainerPtrToValuePtr<void>(data))) return "native_weapon_contact_component";
        }
        else if (!resident_contact_component(context, target, impact, direction, call.hit, data,
            player, !player && !environment_damage))
        {
            if (guest_defeat && settle_reported_npc_defeat(target, context.pawn, health, before)) return "defeated";
            return "native_weapon_contact_component";
        }
        if (!bone.empty()) enrich_resident_projectile_bone(target, call.hit, data, bone);
        auto* channels = call.damage->ContainerPtrToValuePtr<void>(data);
        // The stock projectile sets every non-ballistic channel to zero.
        for (Unreal::TFieldIterator<Unreal::FProperty> member(call.damage->GetStruct().Get()); member; ++member)
        {
            auto* channel = Unreal::CastField<Unreal::FDoubleProperty>(*member);
            if (!channel || channel->GetArrayDim() != 1) return "native_weapon_contact_stock_schema";
            channel->SetPropertyValueInContainer(channels, 0.0);
        }
        call.kinetic->SetPropertyValueInContainer(channels, kinetic_damage);
        call.penetration->SetPropertyValueInContainer(channels, penetration_damage);
        std::memcpy(call.force->ContainerPtrToValuePtr<void>(data), impulse.data(), sizeof(impulse));
        call.instigator->SetObjectPropertyValue(call.instigator->ContainerPtrToValuePtr<void>(data), context.pawn);
        call.breacher->SetPropertyValueInContainer(data, breach->GetPropertyValueInContainer(defaults));
        Unreal::FWeakObjectPtr lifetime{target};
        Unreal::FWeakObjectPtr owner_lifetime{owner};
        const silverfish::native_lenny_quest::ResidentBallisticContact contact{target, context.pawn, projectile};
        target->ProcessEvent(call.function, data);
        auto* remaining = lifetime.Get();
        if (!live(remaining)) return "defeated";
        if (player && (owner_lifetime.Get() != owner || object(remaining, STR("Save")) != owner))
            return "mutation_unverified_guest_weapon_contact";
        double after = health->GetPropertyValueInContainer(player ? owner : remaining);
        if (!std::isfinite(after) || !std::isfinite(call.total->GetPropertyValueInContainer(data)))
            return "mutation_unverified_guest_weapon_contact";
        if (!player && !environment_damage)
        {
            if (boolean(remaining, STR("Alive"), false)) return "defeated";
            // The same contact can roll different damage on the two machines.
            // Keep stock reactions and credit. Apply only any missing loss to
            // the pre-contact baseline, preserving intervening players' hits.
            if (guest_loss > 0. && after > before - guest_loss)
            {
                if (guest_loss >= before) guest_defeat = true;
                else
                {
                    after = before - guest_loss;
                    health->SetPropertyValueInContainer(remaining, after);
                }
            }
            if (guest_defeat || after <= 0.0)
            {
                // DealDamage can report lethal Health before the stock death
                // graph runs. Confirm the exact NPC is dead before issuing a receipt.
                return settle_reported_npc_defeat(remaining, context.pawn, health, after) ? "defeated"
                    : "mutation_unverified_guest_weapon_contact_death";
            }
        }
        else if (after <= 0 || (environment_damage ? call.lethal->GetPropertyValueInContainer(data)
                                                   : boolean(remaining, STR("Dead"), true)))
            return "defeated";
        if (prop_body && force_magnitude > 0 && props::projectile_body(context.world, remaining, true) == prop_body)
        {
            props::apply_prop_impulse(remaining, prop_body, impact, impulse);
            if (after >= before) return "impacted";
        }
        return after < before ? "damaged" : "native_weapon_contact_no_damage";
    }

    struct HostShotLane
    {
        std::array<Unreal::UObject*, 2 + max_contact_barriers> ignored;
        std::size_t count{2};
        Unreal::UObject* target{};
        bool obstructed{};
    };

    HostShotLane host_shot_lane(Unreal::AActor* projectile, Unreal::UObject* pawn, const ShotView& view,
                               const AimVector& origin, const AimVector& end)
    {
        HostShotLane lane{{pawn, object(pawn, STR("EquipedItem"))}};
        const auto number = contact_number(view.contact_actor);
        const auto reported_actor = number ? RC::StringType{} : RC::to_generic_string(view.contact_actor);
        while (const auto hit = trace_shot(projectile, origin, end, projectile_trace, std::span{lane.ignored}.first(lane.count)))
        {
            auto* actor = hit->actor;
            if (!hit->hit) break;
            if (!live(actor) || !authority(actor))
            {
                lane.obstructed = true;
                break;
            }
            const bool damageable = takes_projectile_damage(actor);
            const bool matches = number ? contact_reference(actor) == number :
                actor->GetPathName() == reported_actor && !silverfish::campaign_npc::is_spawned_stock_npc(actor);
            if (matches && damageable && squared_length(difference(hit->point, *view.contact)) <= 100 * 100 &&
                available_projectile_target(actor, projectile->GetWorld()))
            {
                lane.target = actor;
                break;
            }
            // Preserve health-bearing cover and other targets in front of the reported hit.
            const auto ignored = std::span{lane.ignored}.first(lane.count);
            if (lane.count == lane.ignored.size() || damageable || std::ranges::find(ignored, actor) != ignored.end())
            {
                lane.obstructed = true;
                break;
            }
            lane.ignored[lane.count++] = actor;
        }
        return lane;
    }

    std::string_view reconcile_projectile_contact(Unreal::AActor* projectile, Unreal::UObject* pawn,
                                                  const ShotView& view, bool single_projectile)
    {
        if (!view.contact || view.contact_actor.empty()) return "no_contact";
        auto* velocity_field = field<Unreal::FStructProperty>(projectile, STR("Velocity"));
        if (!aim_vector_field(velocity_field, aim_vector_type)) return "velocity_schema";
        const auto origin = actor_aim_vector(projectile, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        const auto velocity = read_aim_vector(velocity_field, projectile);
        if (!origin || !velocity) return "velocity_unavailable";
        const auto offset = difference(*view.contact, *origin);
        const double speed = std::sqrt(squared_length(*velocity));
        const double distance = std::sqrt(squared_length(offset));
        const auto remaining_life = projectile_real(projectile, STR("Life"));
        const auto gravity = std::abs(projectile_real(projectile, STR("Gravity")));
        const auto sight = stock_sight_range(pawn);
        const auto flight_range = (speed + .5 * gravity * remaining_life) * remaining_life;
        if (speed < 1 || remaining_life <= 0.0 || !std::isfinite(flight_range) || !std::isfinite(distance) ||
            sight <= 0.0 || distance < 1 || distance > std::min(sight, flight_range)) return "outside_flight_range";

        const AimVector direction{(*velocity)[0] / speed, (*velocity)[1] / speed, (*velocity)[2] / speed};
        if (squared_length(difference(ahead(*origin, direction, distance), *view.contact)) > 75 * 75)
            return "outside_stock_spread";
        auto lane = host_shot_lane(projectile, pawn, view, *origin, ahead(*origin, direction, distance + 100));
        if (lane.obstructed) return "host_damageable_cover";
        if (lane.count == 2) return lane.target ? "stock_contact" : "stock_miss";

        std::optional<AimVector> corrected_velocity;
        if (!lane.target && single_projectile)
        {
            // The host's random spread can miss the exact actor seen on the guest's
            // centerline after a host-only obstacle. Require a real stock collision
            // with that same actor before aligning this round to the reported ray.
            const auto contact_end = ahead(*view.contact, offset, 100.0 / distance);
            auto contact_lane = host_shot_lane(projectile, pawn, view, *origin, contact_end);
            if (contact_lane.obstructed || !contact_lane.target) return "guest_contact_unmatched";
            // Keep exclusions for the final ray only, so its own collision stays intact.
            lane = contact_lane;
            corrected_velocity = ahead(AimVector{}, offset, speed / distance);
        }
        if (!lane.target) return "stock_spread_miss";
        auto* health = field<Unreal::FDoubleProperty>(lane.target, STR("Health"));
        const auto current_health = health ? health->GetPropertyValueInContainer(lane.target) : 0.0;
        if (!std::isfinite(current_health) || current_health <= 0) return "target_unavailable";

        auto* ignored = field<Unreal::FArrayProperty>(projectile, STR("Actors to Ignore"));
        auto* actor = ignored ? Unreal::CastField<Unreal::FObjectProperty>(ignored->GetInner()) : nullptr;
        if (!actor || actor->GetOffset_Internal() != 0) return "collision_schema";
        Unreal::FScriptArrayHelper actors(ignored, ignored->ContainerPtrToValuePtr<void>(projectile));
        for (auto* barrier : std::span{lane.ignored}.subspan(2, lane.count - 2))
        {
            bool present = false;
            for (int index = 0; index < actors.Num() && !present; ++index)
                present = actor->GetObjectPropertyValue(actors.GetRawPtr(index)) == barrier;
            if (!present) actor->SetObjectPropertyValue(actors.GetRawPtr(actors.AddValue()), barrier);
        }
        if (corrected_velocity)
            std::memcpy(velocity_field->ContainerPtrToValuePtr<void>(projectile), corrected_velocity->data(), sizeof(AimVector));
        return corrected_velocity ? "matched_guest_ray" : "matched_stock_ray";
    }

    struct GuestMuzzleAim
    {
        Unreal::FWeakObjectPtr component;
        AimVector previous{};
        std::optional<AimVector> previous_location;

        static bool set_pose(Unreal::UObject* muzzle, const AimVector& rotation, bool relative,
                             const std::optional<AimVector>& position)
        {
            const auto method = position
                ? (relative ? STR("/Script/Engine.SceneComponent:K2_SetRelativeLocationAndRotation")
                            : STR("/Script/Engine.SceneComponent:K2_SetWorldLocationAndRotation"))
                : (relative ? STR("/Script/Engine.SceneComponent:K2_SetRelativeRotation")
                            : STR("/Script/Engine.SceneComponent:K2_SetWorldRotation"));
            const int offset = position ? sizeof(AimVector) : 0;
            auto* fn = find<Unreal::UFunction>(method);
            auto* location = position ? input<Unreal::FStructProperty>(fn, STR("NewLocation"), 0) : nullptr;
            auto* value = input<Unreal::FStructProperty>(fn, STR("NewRotation"), offset);
            auto* sweep = input<Unreal::FBoolProperty>(fn, STR("bSweep"), offset + 0x18);
            auto* hit = field<Unreal::FStructProperty>(fn, STR("SweepHitResult"));
            auto* teleport = input<Unreal::FBoolProperty>(fn, STR("bTeleport"), offset + 0x118);
            if (!fn || fn->GetOuterPrivate() != find<Unreal::UClass>(scene_component_type) ||
                !fn->HasAnyFunctionFlags(Unreal::FUNC_Native) || fn->GetNumParms() != (position ? 5 : 4) ||
                fn->GetReturnProperty() || (position && !aim_vector_field(location, aim_vector_type)) ||
                fn->GetParmsSize() > sizeof(AimParameters::data) || !aim_vector_field(value, aim_rotator_type) ||
                !sweep || !hit || hit->GetOffset_Internal() != offset + 0x20 ||
                hit->GetStruct().Get() != find<Unreal::UScriptStruct>(aim_hit_type) ||
                !hit->HasAnyPropertyFlags(Unreal::CPF_OutParm) || !teleport) return false;
            AimParameters args;
            args.initialize(hit);
            auto* data = args.data.data();
            if (position) std::memcpy(location->ContainerPtrToValuePtr<void>(data), position->data(), sizeof(AimVector));
            std::memcpy(value->ContainerPtrToValuePtr<void>(data), rotation.data(), sizeof(rotation));
            sweep->SetPropertyValueInContainer(data, false);
            teleport->SetPropertyValueInContainer(data, true);
            muzzle->ProcessEvent(fn, data);
            return true;
        }

        bool apply(Unreal::UObject* pawn, Unreal::UObject* weapon, const ShotView& view = {},
                   Unreal::UObject* barrel = nullptr)
        {
            previous_location.reset();
            auto* muzzle = shot_component(barrel ? barrel : weapon, STR("Arrow_Muzzle"), muzzle_component);
            if (!muzzle) return false;
            auto* relative = field<Unreal::FStructProperty>(muzzle, STR("RelativeRotation"));
            if (!aim_vector_field(relative, aim_rotator_type)) return false;
            const auto old = read_aim_vector(relative, muzzle);
            if (!old) return false;

            auto position = view.muzzle;
            auto target = view.target;
            auto direction = view.direction;
            auto origin = position;
            if (!position || !target)
            {
                // Direction-only and eye-only inputs predate an exact guest muzzle capture.
                auto* camera = shot_component(pawn, STR("Camera"), camera_component);
                if (!camera) return false;
                const auto eye = actor_aim_vector(camera, component_location);
                origin = actor_aim_vector(muzzle, component_location);
                if (!eye || !origin) return false;
                if (direction == AimVector{})
                {
                    const auto forward = actor_aim_vector(camera, component_forward);
                    if (!forward) return false;
                    direction = *forward;
                }
                if (!target)
                {
                    const auto aim = guest_aim_point(pawn, weapon, view.eye.value_or(*eye), direction);
                    if (!aim) return false;
                    target = aim->point;
                }
                if (!position && view.eye) position = ahead(*view.eye, difference(*origin, *eye), 1.0);
            }
            if (std::abs(std::hypot(direction[0], direction[1], direction[2]) - 1.0) > 0.001) return false;
            if (position)
            {
                auto* relative_location = field<Unreal::FStructProperty>(muzzle, STR("RelativeLocation"));
                if (!aim_vector_field(relative_location, aim_vector_type)) return false;
                previous_location = read_aim_vector(relative_location, muzzle);
                if (!previous_location) return false;
            }
            const auto toward = shot_axis(position ? *position : *origin, *target, direction);
            constexpr double degrees = 180.0 / std::numbers::pi;
            const AimVector rotation{std::atan2(toward[2], std::hypot(toward[0], toward[1])) * degrees,
                                     std::atan2(toward[1], toward[0]) * degrees, 0.0};
            if (!set_pose(muzzle, rotation, false, position)) return false;
            component = muzzle;
            previous = *old;
            return true;
        }

        bool restore()
        {
            auto* muzzle = component.Get();
            if (!muzzle) return true;
            component.Reset();
            return live(muzzle) && set_pose(muzzle, previous, true, previous_location);
        }

        ~GuestMuzzleAim() { restore(); }
    };

    int fire(const Lua& lua, const Context& context, const Inventory& inventory, bool disarm,
             const ShotView& shot_view, bool underbarrel)
    {
        const auto report = [&](bool ok, std::string_view status, std::int32_t first = -1, std::int32_t second = -1,
                                int projectiles = 0) {
            return proof(lua, ok, status, first, second, disarm ? -1 : projectiles);
        };
        auto* receiver = equipped(context, inventory);
        if (!receiver) return report(false, "guest_weapon_actor_not_equipped");
        auto* actor = underbarrel ? mounted_loki(receiver, context.pawn) : receiver;
        if (!actor) return report(false, "guest_weapon_underbarrel_unavailable");

        const Unreal::FName use_name{STR("Use_Item_Primary")};
        const auto* bolt = underbarrel ? nullptr : stock_bolt(context.weapon);
        const auto* stock_profile = underbarrel ? &loki_magazine : stock_magazine(context.weapon);
        auto* base_action = find<Unreal::UFunction>(bolt ? bolt->primary : primary_path);
        auto* action = actor->GetFunctionByNameInChain(use_name);
        // Some registered firearms forward through a Blueprint override. Preserve that
        // stock dispatch, while checking the function still implements the audited input.
        const auto descends_from_input = [&] {
            if (!base_action || !action) return false;
            if (bolt || !stock_profile) return action == base_action;
            for (auto* inherited = static_cast<Unreal::UStruct*>(action); inherited; inherited = inherited->GetSuperStruct())
                if (inherited == base_action) return true;
            return false;
        };
        struct Parameters { bool held{}; double variance{}; } parameters;
        auto* held = input<Unreal::FBoolProperty>(action, STR("Held"), offsetof(Parameters, held));
        auto* variance = input<Unreal::FDoubleProperty>(action, STR("VarianceScaler"), offsetof(Parameters, variance));
        auto* proxy = field<Unreal::FObjectProperty>(actor, STR("InputIntercept"));
        if (!held || !variance || !proxy || object(actor, STR("InputIntercept")) ||
            !descends_from_input() || action->GetNumParms() != 2 ||
            action->GetReturnProperty() || action->GetParmsSize() != sizeof(Parameters) ||
            action->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            (bolt && action->GetOuterPrivate() != context.weapon))
            return report(false, "stock_guest_weapon_primary_schema_unavailable");

        const bool fires_on_release = bolt || (stock_profile && stock_profile->action_on_release);
        if (!boolean(actor, STR("Action_OnRelease"), fires_on_release) || (disarm && fires_on_release) ||
            (bolt && !stock_bolt_shape(actor, *bolt)) ||
            (stock_profile && !stock_magazine_shape(actor, *stock_profile)))
            return report(false, "guest_weapon_release_mode_unqualified");
        if (bolt && (!field<Unreal::FObjectProperty>(context.pawn, STR("OffhandEquipment")) ||
            live(object(context.pawn, STR("OffhandEquipment"))) || !boolean(actor, STR("ReloadInput"), false) ||
            !boolean(actor, STR("IsSeerOpen"), false)))
            return report(false, "guest_weapon_primary_ineligible");
        if (!disarm &&
            (!ready_pawn(context) || !boolean(context.pawn, STR("Wep_HeldAside"), false) ||
             !boolean(actor, STR("Reloading"), false) || !boolean(actor, STR("IsCycling"), false) ||
             !boolean(actor, STR("Holding_Primary"), false)))
            return report(false, "guest_weapon_primary_ineligible");

        auto* live_ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        auto* shot_cost = field<Unreal::FIntProperty>(actor, STR("AmmoCost_PerShot"));
        auto* magazine = field<Unreal::FIntProperty>(actor, STR("MagSize"));
        if (!live_ammo || !shot_cost || !magazine) return report(false, "stock_guest_weapon_ammo_unavailable");
        const auto before = live_ammo->GetPropertyValueInContainer(actor);
        const auto primary_before = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        const auto stored = underbarrel ? loki_rounds(inventory) : primary_before;
        // A factory-empty weapon can lack a resolved round payload. Its verified
        // empty trigger pull dispatches a click without entering the firing path.
        if (!disarm && before == 0 && stored == 0 && shot_cost->GetPropertyValueInContainer(actor) == 1)
            return report(false, "guest_weapon_preloaded_magazine_required", 0, 0);
        if (!ordinary_magazine_payload(stock_magazine(context.weapon), context, inventory, receiver))
            return report(false, "guest_weapon_payload_unqualified");
        auto* ammo_class = disarm ? nullptr : mounted_ammo(actor);
        const auto* round = stock_profile ? magazine_round(*stock_profile, ammo_class) : nullptr;
        if (underbarrel && round != saved_magazine_round(loki_magazine, context.weapon, inventory, true))
            return report(false, "guest_weapon_underbarrel_payload_unqualified");
        const auto expected_projectiles = round ? round->projectile_count : 1;
        auto* projectile = disarm ? nullptr : stock_projectile(actor, expected_projectiles);
        const auto minimum = bolt || stock_profile ? 1 : 2;
        if (!disarm && (before != stored || before < minimum || before > magazine->GetPropertyValueInContainer(actor) ||
                        shot_cost->GetPropertyValueInContainer(actor) != 1 || !projectile ||
                        (bolt && !bolt_round(actor, ammo_class, projectile)) ||
                        (stock_profile && !stock_round_matches(actor, ammo_class, projectile, round))))
            return report(false, "guest_weapon_preloaded_magazine_required");

        Unreal::FWeakObjectPtr held_actor;
        held_actor = actor;
        TapBirths projectiles{context.world, context.pawn, projectile, &shot_view, expected_projectiles == 1};
        // Pose the authoritative muzzle for the stock launch. The remote pawn's first-person
        // weapon animation does not run on this seat.
        GuestMuzzleAim aim;
        if (!disarm)
        {
            if (active_tap || !install_tap_birth_hook()) return report(false, "guest_weapon_projectile_scope_unavailable");
            if (!aim.apply(context.pawn, receiver, shot_view, actor)) return report(false, "guest_weapon_aim_unavailable");
        }
        {
            TapObservation observation(disarm ? nullptr : &projectiles);
            if (!disarm)
            {
                held->SetPropertyValueInContainer(&parameters, true);
                actor->ProcessEvent(action, &parameters);
            }
            if (held_actor.Get() != actor || !live(actor))
                return report(false, "mutation_unverified_guest_weapon_actor_lost", before);
            // Release the verified live actor before deciding whether the shot produced a valid receipt.
            held->SetPropertyValueInContainer(&parameters, false);
            actor->ProcessEvent(action, &parameters);
        }
        if (!aim.restore()) return report(false, "mutation_unverified_guest_weapon_muzzle_restore", before);

        Inventory after;
        if (!ownership_current(context) || !locate(context, after).empty() || equipped(context, after) != receiver ||
            (underbarrel && mounted_loki(receiver, context.pawn) != actor) ||
            !boolean(actor, STR("Holding_Primary"), false) || !boolean(actor, STR("IsSeerOpen"), false) ||
            !ordinary_magazine_payload(stock_magazine(context.weapon), context, after, receiver))
            return report(false, "mutation_unverified_guest_weapon_release", before);

        const auto remaining = live_ammo->GetPropertyValueInContainer(actor);
        if (disarm) return report(true, "disarmed", before, remaining);
        const auto primary_after = after.ammo->GetPropertyValueInContainer(after.item);
        const auto after_stored = underbarrel ? loki_rounds(after) : primary_after;
        if (projectiles.count == 0 && remaining == before && after_stored == stored && boolean(actor, STR("IsCycling"), false))
            return report(false, "guest_weapon_stock_shot_not_started", before, remaining);
        if (!projectiles.owned || projectiles.count != expected_projectiles)
            return report(false, "mutation_unverified_guest_weapon_projectile", before, remaining, projectiles.count);
        if (remaining != before - 1 || (after_stored != stored && after_stored != remaining) ||
            (bolt && (!boolean(actor, STR("IsCycling"), true) || !boolean(actor, STR("ChamberReady"), false))))
            return report(false, "mutation_unverified_guest_weapon_shot", before, remaining, projectiles.count);

        if (underbarrel)
        {
            const bool verified = primary_after == primary_before && after_stored == remaining &&
                saved_magazine_round(loki_magazine, context.weapon, after, true) == round;
            if (verified) commit_reported_npc_hit(projectiles.hit, context.pawn);
            return report(verified, verified ? "fired" : "mutation_unverified_guest_underbarrel_ammo",
                          before, remaining, projectiles.count);
        }
        after.ammo->SetPropertyValueInContainer(after.item, remaining);
        if (after.ammo->GetPropertyValueInContainer(after.item) != remaining)
            return report(false, "mutation_unverified_guest_weapon_ammo_commit", before, remaining, projectiles.count);
        commit_reported_npc_hit(projectiles.hit, context.pawn);
        return report(true, "fired", before, remaining, projectiles.count);
    }

    struct ReserveStack
    {
        Guid guid{};
        int index{};
        std::int32_t units{};
        std::int32_t debit{};
    };

    struct ReloadRevision
    {
        std::string session, visit, scope;
        std::uint64_t revision{};
        Unreal::FWeakObjectPtr connection, pawn, save;
        std::string receipt_key;
        bool verified{};
    };
    thread_local ReloadRevision projected_reload;

    std::string reload_debit_rows(std::span<const ReserveStack> stacks)
    {
        std::string receipt;
        std::size_t count{};
        for (const auto& stack : stacks)
        {
            if (!stack.debit) continue;
            if (count == max_reload_debits) return {};
            if (count++) receipt.push_back(';');
            const auto& guid = stack.guid;
            receipt.append(std::format("{:08X}{:08X}{:08X}{:08X},{},{}", guid[0], guid[1], guid[2], guid[3],
                stack.units, stack.units - stack.debit));
        }
        return count ? std::move(receipt) : std::string{};
    }

    bool snapshot_reserve(const Context& context, const Inventory& inventory, Unreal::UClass* ammo_class,
                          std::vector<ReserveStack>& stacks, std::int32_t& total)
    {
        Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        Unreal::FScriptArrayHelper equipment(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (backpack.Num() > max_inventory || equipment.Num() > max_inventory) return false;
        std::vector<Guid> identities;
        identities.reserve(static_cast<std::size_t>(backpack.Num() + equipment.Num() + 2));
        for (int index = 0; index < backpack.Num(); ++index)
        {
            const auto* row = backpack.GetRawPtr(index);
            const auto guid = inventory.identity(row);
            identities.push_back(guid);
            if (inventory.row_class(row) != ammo_class) continue;
            const auto units = inventory.ammo->GetPropertyValueInContainer(row);
            if (guid == Guid{} || units <= 0 || units > INT32_MAX - total) return false;
            stacks.push_back({guid, index, units});
            total += units;
        }
        for (int index = 0; index < equipment.Num(); ++index)
            identities.push_back(inventory.identity(equipment.GetRawPtr(index)));
        identities.push_back(inventory.identity(inventory.armor->ContainerPtrToValuePtr<void>(context.save)));
        identities.push_back(inventory.identity(inventory.helmet->ContainerPtrToValuePtr<void>(context.save)));
        std::ranges::sort(identities);
        return std::ranges::all_of(stacks, [&](const ReserveStack& stack) {
            const auto [first, last] = std::ranges::equal_range(identities, stack.guid);
            return last - first == 1;
        });
    }

    bool match_reload_debits(std::vector<ReserveStack>& stacks, const AmmoStackSchema& schema,
        std::span<const silverfish::native_guest_item::ReloadAmmoDebit> debits, int spent)
    {
        if (debits.empty() || debits.size() > max_reload_debits) return false;
        std::int64_t observed{};
        for (const auto& debit : debits)
        {
            Guid id{};
            if (!parse_guid(debit.guid, id) || debit.before <= debit.after || !schema.qualifies(debit.after))
                return false;
            const auto stack = std::ranges::find(stacks, id, &ReserveStack::guid);
            if (stack == stacks.end() || stack->debit || stack->units != debit.before) return false;
            stack->debit = debit.before - debit.after;
            observed += stack->debit;
        }
        return observed == spent;
    }

    void apply_reload_debits(Unreal::FScriptArrayHelper& rows, const Inventory& inventory,
        const AmmoStackSchema& schema, std::span<const ReserveStack> stacks)
    {
        for (const auto& stack : stacks | std::views::reverse)
        {
            if (!stack.debit) continue;
            const auto remaining = stack.units - stack.debit;
            if (!remaining)
                rows.RemoveValues(stack.index, 1);
            else
            {
                auto* row = rows.GetRawPtr(stack.index);
                inventory.ammo->SetPropertyValueInContainer(row, remaining);
                schema.set_totals(row, remaining);
            }
        }
    }

    bool select_stock_round(Unreal::UObject* actor, Unreal::UClass* ammo,
                            const profiles::StockAmmo& selected, bool underbarrel)
    {
        auto* fn = find<Unreal::UFunction>(underbarrel ? loki_change_ammo : change_ammo_path);
        auto* handle = input<Unreal::FStructProperty>(fn, STR("InputPin"), 0);
        auto* handle_type = find<Unreal::UScriptStruct>(STR("/Script/Engine.DataTableRowHandle"));
        const Unreal::FName change_name{STR("ChangeAmmoType")};
        if (!fn || actor->GetFunctionByNameInChain(change_name) != fn || fn->GetNumParms() != 1 || fn->GetReturnProperty() ||
            fn->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            !handle || !handle_type || handle->GetStruct().Get() != handle_type || fn->GetParmsSize() != handle->GetSize() ||
            !ammo_item_row_matches(ammo, selected)) return false;
        auto* defaults = ammo->GetClassDefaultObject().Get();
        auto* ammo_handle = field<Unreal::FStructProperty>(defaults, STR("AmmoType"));
        const auto* row = ammo_handle->ContainerPtrToValuePtr<void>(defaults);
        // Stock ChangeAmmoType writes only the held weapon and its owning pawn's selected equipment row.
        auto* params = handle->AllocateAndInitializeValue();
        if (!params) return false;
        handle->CopyCompleteValue(params, row);
        actor->ProcessEvent(fn, params);
        handle->DestroyAndFreeValue(params);
        return true;
    }

    int project_loki_round(const Lua& lua)
    {
        constexpr std::string_view refusal = "guest_underbarrel_round_projection_unavailable";
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 || !lua.is_integer(1) ||
            !lua.is_string(2) || !lua.is_string(3)) return result(lua, false, refusal);
        const auto address = lua.get_integer();
        Context context;
        if (address <= 0 || !parse_guid(lua.get_string(), context.guid)) return result(lua, false, refusal);
        const auto path = lua.get_string();
        const auto found = std::ranges::find_if(profiles::stock_ammo, [&](const auto* round) {
            return round->caliber == loki_magazine.ammo->caliber && path == RC::to_utf8_string(round->item);
        });
        if (found == profiles::stock_ammo.end()) return result(lua, false, refusal);
        const auto& round = **found;
        context.pawn = silverfish::native_interaction_input::current_guest_pawn(static_cast<std::uintptr_t>(address));
        if (!live(context.pawn)) return result(lua, false, refusal);
        context.world = static_cast<Unreal::AActor*>(context.pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        context.save = object(context.pawn, STR("Save"));
        if (!context.world || !live(context.save) || context.save->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
            object(context.instance, STR("SaveSlot_Ref")) != context.save) return result(lua, false, refusal);

        auto* held = object(context.pawn, STR("EquipedItem"));
        context.weapon = live(held) ? qualified_weapon(held->GetClassPrivate()) : nullptr;
        Inventory inventory;
        if (!context.weapon || !locate(context, inventory).empty() || equipped(context, inventory) != held)
            return result(lua, false, refusal);
        auto* child = mounted_loki(held, context.pawn);
        auto* ammo = find<Unreal::UClass>(round.item);
        auto* table = stock_ammo_table();
        const Unreal::FName name{round.row, Unreal::FNAME_Find};
        const auto* stock_row = table && !name.IsNone() ? table->FindRowUnchecked(name) : nullptr;
        auto* live_round = field<Unreal::FStructProperty>(child, STR("AmmoType"));
        if (!child || !ammo || !stock_magazine_shape(child, loki_magazine) || !stock_row ||
            !live_round || live_round->GetStruct().Get() != table->GetRowStruct().Get() ||
            !ammo_item_row_matches(ammo, round))
            return result(lua, false, refusal);

        // Use the resolved stock data for the local held actor. The stock child reads
        // its ammo selector through its parent, which can lag the guest's inventory view.
        auto* actor_payload = field<Unreal::FStructProperty>(held, STR("DataStruct"));
        auto* row_payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        auto* instanced = find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"));
        auto* defaults = context.weapon->GetClassDefaultObject().Get();
        const auto stock_data = weapon_data(actor_payload, defaults);
        auto* saved_handle = field<Unreal::FStructProperty>(stock_data.type, loki_ammo_name);
        auto* default_ammo = ammo->GetClassDefaultObject().Get();
        auto* stock_handle = field<Unreal::FStructProperty>(default_ammo, STR("AmmoType"));
        if (!saved_handle || !stock_handle || !row_payload || !instanced || row_payload->GetStruct().Get() != instanced ||
            row_payload->GetSize() != sizeof(WeaponDataView) ||
            saved_handle->GetStruct().Get() != stock_handle->GetStruct().Get())
            return result(lua, false, "guest_underbarrel_round_payload_unavailable");
        auto held_data = weapon_data(actor_payload, held);
        auto saved_data = weapon_data(row_payload, inventory.item);
        // The guest's generic inventory can construct a stock row without a typed payload.
        // Reuse the held payload when available, and use the exact receiver default for a fresh mirror.
        if (!held_data.data)
        {
            const auto* source = saved_data.data ? row_payload->ContainerPtrToValuePtr<void>(inventory.item)
                                                : actor_payload->ContainerPtrToValuePtr<void>(defaults);
            actor_payload->CopyCompleteValue(actor_payload->ContainerPtrToValuePtr<void>(held), source);
            held_data = weapon_data(actor_payload, held);
        }
        if (!saved_data.data && held_data.data)
        {
            row_payload->CopyCompleteValue(row_payload->ContainerPtrToValuePtr<void>(inventory.item),
                                           actor_payload->ContainerPtrToValuePtr<void>(held));
            saved_data = weapon_data(row_payload, inventory.item);
        }
        if (held_data.type != stock_data.type || saved_data.type != stock_data.type)
            return result(lua, false, "guest_underbarrel_round_payload_unavailable");
        const auto* handle = stock_handle->ContainerPtrToValuePtr<void>(default_ammo);
        saved_handle->CopyCompleteValue(saved_handle->ContainerPtrToValuePtr<void>(held_data.data), handle);
        if (saved_data.data != held_data.data)
            saved_handle->CopyCompleteValue(saved_handle->ContainerPtrToValuePtr<void>(saved_data.data), handle);
        live_round->CopyCompleteValue(live_round->ContainerPtrToValuePtr<void>(child), stock_row);
        const bool verified = stock_round_matches(child, mounted_ammo(child), stock_projectile(child, round.projectile_count), &round);
        return result(lua, verified, verified ? "stock underbarrel round projected" : "guest_underbarrel_round_projection_unverified");
    }

    struct PropertyDeleter
    {
        Unreal::FProperty* type;
        void operator()(void* storage) const { type->DestroyAndFreeValue(storage); }
    };

    std::unique_ptr<void, PropertyDeleter> make_returned_rounds(const Context& context, const Inventory& inventory,
                                                                  Unreal::UClass* ammo, int amount)
    {
        using Value = std::unique_ptr<void, PropertyDeleter>;
        auto* make = find<Unreal::UFunction>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:MakeItemStack"));
        auto* library = find<Unreal::UObject>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C"));
        auto* klass = input<Unreal::FClassProperty>(make, STR("Item_Class"), 0);
        auto* count = input<Unreal::FIntProperty>(make, STR("Count"), 8);
        auto* world = input<Unreal::FObjectProperty>(make, STR("__WorldContext"), 16);
        auto* out = field<Unreal::FStructProperty>(make, STR("Item"));
        alignas(std::max_align_t) std::array<std::byte, 256> parameters{};
        if (!library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !make ||
            make->GetOuterPrivate() != library->GetClassPrivate() || make->GetNumParms() != 4 || make->GetReturnProperty() ||
            make->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || !klass || !count || !world || !out ||
            klass->GetMetaClass().Get() != inventory.item_class->GetMetaClass().Get() ||
            !out->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm) || out->GetOffset_Internal() != 24 ||
            out->GetStruct().Get() != inventory.type->GetStruct().Get() || 24 + out->GetSize() > make->GetParmsSize() ||
            make->GetParmsSize() > parameters.size()) return Value(nullptr, {inventory.type});
        auto* output = out->ContainerPtrToValuePtr<void>(parameters.data());
        out->InitializeValue(output);
        const auto cleanup = [out](void* value) { out->DestroyValue(value); };
        std::unique_ptr<void, decltype(cleanup)> temporary(output, cleanup);
        klass->SetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(parameters.data()), ammo);
        count->SetPropertyValueInContainer(parameters.data(), amount);
        world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(parameters.data()), context.pawn);
        library->ProcessEvent(make, parameters.data());
        Value row(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (row) inventory.type->CopyCompleteValue(row.get(), temporary.get());
        return row;
    }

    const profiles::StockAmmo* selectable_round(std::string_view path, const profiles::Profile* magazine,
                                                  bool bolt, Unreal::UClass*& selected)
    {
        const auto match = std::ranges::find_if(profiles::stock_ammo, [&](const auto* candidate) {
            return path == RC::to_utf8_string(candidate->item);
        });
        if (match == profiles::stock_ammo.end()) return nullptr;
        auto* ammo = find<Unreal::UClass>((*match)->item);
        if (!ammo || (magazine ? !magazine_round(*magazine, ammo) :
            !bolt || (ammo != find<Unreal::UClass>(rifle_fmj_path) &&
                      ammo != find<Unreal::UClass>(profiles::thirty_06_incendiary.item))) ||
            !ammo_item_row_matches(ammo, **match)) return nullptr;
        selected = ammo;
        return *match;
    }

    std::optional<ResidentRound> resident_selectable_round(std::string_view path, const ResidentFirearm& firearm)
    {
        auto* ammo = find<Unreal::UClass>(RC::to_wstring(path).c_str());
        if (!live(ammo) || RC::to_utf8_string(ammo->GetPathName()) != path) return {};
        const auto& profile = firearm.magazine;
        const auto* stock = stock_ammo_class(ammo);
        if (!profile)
        {
            return firearm.bolt && (stock == &profiles::thirty_06_fmj || stock == &profiles::thirty_06_incendiary) &&
                ammo_item_row_matches(ammo, *stock) ? resident_stock_round(stock) : std::nullopt;
        }
        const auto caliber = profile->ammo ? profile->ammo->caliber : firearm.caliber;
        if (stock && stock->caliber == caliber && ammo_item_row_matches(ammo, *stock))
            return resident_stock_round(stock);
        if (stock || profile->underbarrel_mount) return {};
        auto round = reflected_ammo(ammo_class_row(ammo));
        return round && round->ammo == ammo && round->caliber == caliber ? round : std::nullopt;
    }

    auto reload_stock(const Context& context, Inventory inventory, bool underbarrel, std::string_view requested_round,
                      bool native_projection = false) -> silverfish::native_guest_item::DetachedReload
    {
        using Reload = silverfish::native_guest_item::DetachedReload;
        const auto report = [](bool accepted, std::string_view status, int before = -1, int after = -1,
                               int reserve_before = -1, int reserve_after = -1) {
            return Reload{accepted, status, {}, before, after, reserve_before, reserve_after};
        };
        const bool same_ammo_only = requested_round == "same-ammo";
        if (same_ammo_only) requested_round = {};
        auto* receiver = equipped(context, inventory);
        if (!receiver) return report(false, "guest_weapon_actor_not_equipped");
        auto* actor = underbarrel ? mounted_loki(receiver, context.pawn) : receiver;
        if (!actor) return report(false, "guest_weapon_underbarrel_unavailable");
        const auto* bolt = underbarrel ? nullptr : stock_bolt(context.weapon);
        const auto* receiver_profile = stock_magazine(context.weapon);
        const auto* stock_profile = underbarrel ? &loki_magazine : receiver_profile;
        if (!ordinary_magazine_payload(receiver_profile, context, inventory, receiver))
            return report(false, "guest_weapon_payload_unqualified");
        const bool single_reload = bolt || (stock_profile && stock_profile->single_reload);
        if (!ready_pawn(context) || !boolean(context.pawn, STR("Wep_HeldAside"), false) ||
            !boolean(actor, STR("Reloading"), false) || !boolean(actor, STR("IsCycling"), false) ||
            !boolean(actor, STR("Holding_Primary"), false) || !boolean(actor, STR("IsSeerOpen"), false) ||
            !boolean(actor, STR("SingleReload"), single_reload) ||
            !boolean(actor, STR("UseEatherAsAmmo"), false) ||
            (stock_profile && !stock_magazine_shape(actor, *stock_profile)) ||
            (bolt && (!stock_bolt_shape(actor, *bolt) || !boolean(actor, STR("ReloadInput"), false) ||
                !mounted_payload_matches(actor, inventory))))
            return report(false, "guest_weapon_reload_ineligible");

        auto* rounds = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        auto* capacity = field<Unreal::FIntProperty>(actor, STR("MagSize"));
        auto* update = find<Unreal::UFunction>(underbarrel ? loki_base_update : update_mag_path);
        const Unreal::FName update_name{STR("Update_Mag")};
        if (!rounds || !capacity || !update || actor->GetFunctionByNameInChain(update_name) != update ||
            update->GetNumParms() != 0 || update->GetParmsSize() != 0 || update->GetReturnProperty())
            return report(false, "stock_guest_weapon_reload_schema_unavailable");

        auto* ammo_class = mounted_ammo(actor);
        const auto* round = stock_profile ? magazine_round(*stock_profile, ammo_class) : nullptr;
        if (underbarrel && round != saved_magazine_round(loki_magazine, context.weapon, inventory, true))
            return report(false, "guest_weapon_underbarrel_payload_unqualified");
        AmmoStackSchema stack_schema;
        if (!stack_schema.read(ammo_class, inventory) ||
            (bolt && !bolt_round(actor, ammo_class, stock_projectile(actor))) ||
            (stock_profile && (!round || !stock_round_matches(actor, ammo_class,
                stock_projectile(actor, round->projectile_count), round))))
            return report(false, "stock_guest_weapon_reserve_schema_unavailable");

        const auto before = rounds->GetPropertyValueInContainer(actor);
        const auto cap = capacity->GetPropertyValueInContainer(actor);
        const auto primary_before = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        const auto stored_rounds = [&](const Inventory& view) {
            return underbarrel ? loki_rounds(view) : view.ammo->GetPropertyValueInContainer(view.item);
        };
        if (cap <= 0 || before < 0 || before > cap || before != stored_rounds(inventory))
            return report(false, "guest_weapon_magazine_unqualified", before, before);

        auto* old_ammo = ammo_class;
        const profiles::StockAmmo* changed_round = nullptr;
        if (!requested_round.empty() && requested_round != RC::to_utf8_string(ammo_class->GetPathName()))
        {
            changed_round = selectable_round(requested_round, stock_profile, bolt != nullptr, ammo_class);
            if (!changed_round || !stack_schema.read(ammo_class, inventory))
                return report(false, "guest_weapon_ammo_selection_unqualified");
        }

        std::int32_t reserve_before{};
        std::vector<ReserveStack> stacks;
        if (!snapshot_reserve(context, inventory, ammo_class, stacks, reserve_before))
            return report(false, "guest_weapon_reserve_unqualified", before, before);
        if (before == cap && !changed_round)
            return report(false, "magazine_full", before, before, reserve_before, reserve_before);
        if (!same_ammo_only && requested_round.empty() && before == 0 && reserve_before == 0)
        {
            // Stock FindAmmo_InInventory checks the Backpack in slot order
            // when an empty weapon has run out of its currently selected round.
            Unreal::FScriptArrayHelper backpack(inventory.backpack,
                inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
            auto* ammo_base = find<Unreal::UClass>(ammo_master_path);
            for (int index = 0; ammo_base && index < backpack.Num(); ++index)
            {
                auto* alternative = Unreal::Cast<Unreal::UClass>(inventory.row_class(backpack.GetRawPtr(index)));
                if (!alternative || alternative == ammo_class || !alternative->IsChildOf(ammo_base)) continue;
                const auto* candidate = stock_profile ? magazine_round(*stock_profile, alternative) : nullptr;
                if (bolt && ammo_class == find<Unreal::UClass>(rifle_fmj_path) &&
                    alternative == find<Unreal::UClass>(profiles::thirty_06_incendiary.item))
                    candidate = &profiles::thirty_06_incendiary;
                if (!candidate || !find<Unreal::UClass>(candidate->projectile)) continue;
                if (!snapshot_reserve(context, inventory, alternative, stacks, reserve_before))
                    return report(false, "guest_weapon_reserve_unqualified", before, before);
                if (reserve_before == 0) continue;
                if (!ammo_item_row_matches(alternative, *candidate) || !stack_schema.read(alternative, inventory) ||
                    (bolt && (stack_schema.unit_value != 12 || stack_schema.unit_weight != 0.014)))
                    return report(false, "stock_guest_weapon_reserve_schema_unavailable", before, before);
                ammo_class = alternative;
                changed_round = candidate;
                break;
            }
        }
        if (reserve_before == 0)
            return report(false, "no_matching_guest_ammo", before, before, 0, 0);

        // Stage the previous load before changing its type. The old rounds return
        // to the same detached guest backpack even when the magazine was full.
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value returned(nullptr, {inventory.type});
        if (changed_round && before > 0)
        {
            AmmoStackSchema old_schema;
            if (!old_schema.read(old_ammo, inventory) || !old_schema.qualifies(before) ||
                Unreal::FScriptArrayHelper(inventory.backpack,
                    inventory.backpack->ContainerPtrToValuePtr<void>(context.save)).Num() >= max_inventory)
                return report(false, "guest_weapon_previous_load_unqualified");
            returned = make_returned_rounds(context, inventory, old_ammo, before);
            auto check = context;
            check.guid = returned ? inventory.identity(returned.get()) : Guid{};
            Inventory collision;
            if (!returned || check.guid == Guid{} || inventory.row_class(returned.get()) != old_ammo ||
                !old_schema.totals_match(returned.get(), before) || !locate(check, collision).empty() || collision.item)
                return report(false, "guest_weapon_previous_load_unqualified");
        }

        const auto loaded_before = changed_round ? 0 : before;
        // These stock magazine reloads exit after debiting the first matching Backpack stack.
        const auto available = stock_profile && stock_profile->reload_first_stack ? stacks.front().units : reserve_before;
        const auto transferred = single_reload ? 1 : std::min(cap - loaded_before, available);
        auto needed = transferred;
        for (auto& stack : stacks)
        {
            stack.debit = std::min(needed, stack.units);
            needed -= stack.debit;
            if (stack.debit > 0 && !stack_schema.qualifies(stack.units - stack.debit))
                return report(false, "guest_weapon_reserve_unqualified", before, before, reserve_before, reserve_before);
        }
        if (needed != 0 || !ownership_current(context))
            return report(false, "guest_weapon_reload_precondition_changed", before, before, reserve_before, reserve_before);
        const bool project = native_projection || same_ammo_only;
        std::string debit_receipt;
        if (project)
        {
            const auto debits = reload_debit_rows(stacks);
            if (debits.empty())
                return report(false, "guest_weapon_reload_projection_unavailable", before, before, reserve_before, reserve_before);
            debit_receipt = std::format("{}@{}@{}", changed_round ? "switch" : "same",
                RC::to_utf8_string(ammo_class->GetPathName()), debits);
        }
        if (project && changed_round)
        {
            debit_receipt.append(std::format("@{}@{}@", RC::to_utf8_string(old_ammo->GetPathName()), before));
            if (returned)
            {
                const auto row = silverfish::loot_escrow::export_stock_inventory_row(context.save, inventory.type, returned.get());
                if (!row || row->text.find(char{127}) != std::string::npos)
                    return report(false, "guest_weapon_reload_projection_unavailable", before, before, reserve_before, reserve_before);
                debit_receipt.append(row->guid).append("@").append(row->text);
            }
            else debit_receipt.append("-@-");
        }

        if (changed_round)
        {
            const Unreal::FWeakObjectPtr held_actor{actor};
            if (!mounted_payload_matches(receiver, inventory) || !select_stock_round(actor, ammo_class, *changed_round, underbarrel))
                return report(false, "stock_guest_weapon_ammo_switch_unqualified", before, before, reserve_before);
            Inventory selected;
            std::vector<ReserveStack> selected_stacks;
            std::int32_t selected_total{};
            if (held_actor.Get() != actor || !ownership_current(context) || !locate(context, selected).empty() ||
                equipped(context, selected) != receiver || (underbarrel && mounted_loki(receiver, context.pawn) != actor) ||
                rounds->GetPropertyValueInContainer(actor) != before || stored_rounds(selected) != before ||
                mounted_ammo(actor) != ammo_class ||
                (bolt ? !bolt_round(actor, ammo_class, stock_projectile(actor))
                      : !stock_round_matches(actor, ammo_class, stock_projectile(actor, changed_round->projectile_count),
                                             changed_round) ||
                        !ordinary_magazine_payload(receiver_profile, context, selected, receiver)) ||
                !mounted_payload_matches(receiver, selected) ||
                !snapshot_reserve(context, selected, ammo_class, selected_stacks, selected_total) || selected_total != reserve_before ||
                !std::ranges::equal(stacks, selected_stacks, [](const ReserveStack& first, const ReserveStack& second) {
                    return first.guid == second.guid && first.index == second.index && first.units == second.units;
                }))
                return report(false, "mutation_unverified_guest_weapon_ammo_switch", before, -1, reserve_before);
            inventory = selected;
        }

        // Publish the verified detached reserve and magazine in one game-thread turn.
        const auto refilled = loaded_before + transferred;
        Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        apply_reload_debits(backpack, inventory, stack_schema, stacks);
        if (returned) inventory.type->CopyCompleteValue(backpack.GetRawPtr(backpack.AddValue()), returned.get());
        if (!underbarrel) inventory.ammo->SetPropertyValueInContainer(inventory.item, refilled);
        rounds->SetPropertyValueInContainer(actor, refilled);
        const Unreal::FWeakObjectPtr held_actor{actor};
        actor->ProcessEvent(update, nullptr);

        Inventory after;
        if (held_actor.Get() != actor || !ownership_current(context) || !locate(context, after).empty() ||
            equipped(context, after) != receiver || (underbarrel && mounted_loki(receiver, context.pawn) != actor))
            return report(false, "mutation_unverified_guest_weapon_reload_owner", before, -1, reserve_before);

        const auto observed = rounds->GetPropertyValueInContainer(actor);
        std::int32_t reserve_after{};
        std::vector<ReserveStack> remaining_stacks;
        if (observed != refilled || stored_rounds(after) != observed ||
            !ordinary_magazine_payload(receiver_profile, context, after, receiver) ||
            (underbarrel && (after.ammo->GetPropertyValueInContainer(after.item) != primary_before ||
                           saved_magazine_round(loki_magazine, context.weapon, after, true) !=
                               (changed_round ? changed_round : round))) ||
            ((bolt || changed_round) && (mounted_ammo(actor) != ammo_class || !mounted_payload_matches(receiver, after))) ||
            !snapshot_reserve(context, after, ammo_class, remaining_stacks, reserve_after) ||
            reserve_after != reserve_before - transferred)
            return report(false, "mutation_unverified_guest_weapon_reload_commit", before, observed, reserve_before);

        auto surviving = stacks | std::views::filter([](const ReserveStack& stack) { return stack.units != stack.debit; });
        const bool proven = std::ranges::equal(surviving, remaining_stacks,
            [&](const ReserveStack& expected, const ReserveStack& actual) {
                return expected.guid == actual.guid && expected.units - expected.debit == actual.units &&
                    (expected.debit == 0 || stack_schema.totals_match(backpack.GetRawPtr(actual.index), actual.units));
            });
        const bool returned_verified = !returned ||
            (backpack.Num() > 0 && inventory.type->Identical(returned.get(), backpack.GetRawPtr(backpack.Num() - 1)));
        const bool settled = proven && returned_verified;
        auto receipt = report(settled, settled ? "reloaded" : "mutation_unverified_guest_weapon_reload_stacks",
                              loaded_before, observed, reserve_before, reserve_after);
        if (settled && project)
        {
            receipt.transfer = debit_receipt;
            if (const auto* profile = stock_firearm(context.weapon)) receipt.kind = profile->kind;
            receipt.ammo_class = RC::to_utf8_string(ammo_class->GetPathName());
            receipt.primary_rounds = after.ammo->GetPropertyValueInContainer(after.item);
            if (auto* primary = mounted_ammo(receiver))
                receipt.primary_ammo_class = RC::to_utf8_string(primary->GetPathName());
        }
        return receipt;
    }

    int reload(const Lua& lua, const Context& context, Inventory inventory, bool underbarrel, std::string_view requested_round)
    {
        const auto receipt = reload_stock(context, inventory, underbarrel, requested_round);
        const auto fields = reload_proof(lua, receipt.accepted, receipt.status, receipt.before, receipt.after,
                                         receipt.reserve_before, receipt.reserve_after);
        if (receipt.transfer.empty()) return fields;
        lua.set_string(receipt.transfer);
        return fields + 1;
    }

    const profiles::StockAmmo* reserve_fixture_profile(const Context& context)
    {
        auto* held = object(context.pawn, STR("EquipedItem"));
        const auto* profile = held ? stock_magazine(held->GetClassPrivate()) : nullptr;
        if (!env("SILVERFISH_COOP_HEADLESS") || !profile || profile->ammo == &profiles::nine_mm_ball)
            return &profiles::nine_mm_ball;

        Context receiver = context;
        Inventory inventory;
        if (!locate(context, inventory).empty()) return nullptr;
        const auto slot = inventory.selected->GetPropertyValueInContainer(context.save);
        Unreal::FScriptArrayHelper equipment(
            inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (slot < 0 || slot >= equipment.Num()) return nullptr;
        receiver.guid = inventory.identity(equipment.GetRawPtr(slot));
        receiver.weapon = qualified_weapon(held->GetClassPrivate());
        Inventory selected;
        if (receiver.guid == Guid{} || !receiver.weapon || !locate(receiver, selected).empty() ||
            equipped(receiver, selected) != held || !ordinary_magazine_payload(profile, receiver, selected, held) ||
            !stock_round_matches(held, mounted_ammo(held), stock_projectile(held, profile->ammo->projectile_count), profile->ammo))
            return nullptr;
        return profile->ammo;
    }

    using HoldClock = std::chrono::steady_clock;
    using HoldHook = Hook::TCallbackIterationData<void>;
    constexpr auto fire_weapon_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:FireWeapon");
    constexpr auto end_cycle_path = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C:EndCycle");

    struct HoldParameters { bool held{}; double variance{}; };
    struct SmgHold
    {
        Unreal::FWeakObjectPtr pawn, save, stock, instance, controller, connection, world, weapon;
        Unreal::FWeakObjectPtr receiver, primary, fire, end_cycle, projectile;
        Guid guid{};
        HoldClock::time_point deadline{};
        profiles::Profile profile{};
        const profiles::StockAmmo* round{};
        GuestMuzzleAim aim;
        ShotView view;
        std::int64_t view_sequence{};
        std::string_view status{"inactive"};
        std::int64_t serial{};
        int before{-1}, after{-1}, shot_before{-1}, rounds{}, projectiles{}, shot_births{};
        bool active{}, closing{}, fenced{}, dirty{}, owned_birth{};
        ReportedNpcHit hit;

        Context context() const
        {
            return {guid, pawn.Get(), save.Get(), stock.Get(), instance.Get(), controller.Get(), connection.Get(),
                    static_cast<Unreal::UWorld*>(world.Get()), static_cast<Unreal::UClass*>(weapon.Get())};
        }
    };

    std::array<SmgHold, max_clients> smg_holds;
    SmgHold* shot_hold{};
    std::int64_t smg_hold_serial{};
    std::array hold_hooks{Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID,
                          Hook::ERROR_ID, Hook::ERROR_ID};

    bool hold_enabled()
    {
        return env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") && env("SILVERFISH_COOP_NATIVE_ZONE") &&
            (env("SILVERFISH_COOP_NATIVE_GUEST_HELD_FIRE") ||
                (env("SILVERFISH_COOP_NATIVE_FIXTURES") && env("SILVERFISH_COOP_HEADLESS")));
    }

    bool hold_primary_shape(Unreal::UObject* actor, Unreal::UFunction* action)
    {
        const Unreal::FName use_name{STR("Use_Item_Primary")};
        return actor && action && action->GetNumParms() == 2 && action->GetParmsSize() == sizeof(HoldParameters) &&
            !action->GetReturnProperty() && actor->GetFunctionByNameInChain(use_name) == action &&
            action->GetOuterPrivate() == find<Unreal::UClass>(weapon_base_path) &&
            !action->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) &&
            input<Unreal::FBoolProperty>(action, STR("Held"), offsetof(HoldParameters, held)) &&
            input<Unreal::FDoubleProperty>(action, STR("VarianceScaler"), offsetof(HoldParameters, variance)) &&
            field<Unreal::FObjectProperty>(actor, STR("InputIntercept")) && !object(actor, STR("InputIntercept")) &&
            boolean(actor, STR("Action_OnRelease"), false);
    }

    void hold_primary(Unreal::UObject* actor, Unreal::UFunction* action, bool pressed)
    {
        HoldParameters parameters{};
        input<Unreal::FBoolProperty>(action, STR("Held"), offsetof(HoldParameters, held))->
            SetPropertyValueInContainer(&parameters, pressed);
        actor->ProcessEvent(action, &parameters);
    }

    void hold_stop(SmgHold& smg_hold, std::string_view status, bool dirty = false)
    {
        if (!smg_hold.fenced) return;
        if (!smg_hold.dirty)
        {
            smg_hold.status = status;
            smg_hold.dirty = dirty;
        }
        smg_hold.active = false;
        smg_hold.closing = true;
    }

    void hold_release(SmgHold& smg_hold)
    {
        if (!smg_hold.closing || smg_hold.shot_before >= 0) return;
        smg_hold.closing = false;
        auto* actor = smg_hold.receiver.Get();
        auto* pawn = smg_hold.pawn.Get();
        auto* action = static_cast<Unreal::UFunction*>(smg_hold.primary.Get());
        if (authority(actor) && live(pawn) && actor->GetClassPrivate() == smg_hold.weapon.Get() &&
            smg_hold.world.Get() && static_cast<Unreal::AActor*>(actor)->GetWorld() == smg_hold.world.Get() &&
            object(actor, STR("Owner")) == pawn && object(actor, STR("Instigator")) == pawn &&
            boolean(actor, STR("bActorIsBeingDestroyed"), false) && hold_primary_shape(actor, action))
        {
            // The qualified stock release has no Action_OnRelease shot or SaveGame call.
            hold_primary(actor, action, false);
            if (smg_hold.receiver.Get() == actor && boolean(actor, STR("Holding_Primary"), false) &&
                boolean(actor, STR("IsSeerOpen"), false))
            {
                smg_hold.fenced = false;
                return;
            }
        }
        if (!smg_hold.dirty) smg_hold.status = "mutation_unverified_guest_smg_hold_release";
        smg_hold.dirty = true;
        // Keep the exact old receiver fenced if it survived an unqualified release.
        smg_hold.fenced = smg_hold.receiver.Get() != nullptr;
    }

    bool hold_locate(const SmgHold& smg_hold, Unreal::UObject* receiver, Context& context, Inventory& inventory)
    {
        context = smg_hold.context();
        return ownership_current(context) && locate(context, inventory).empty() &&
            equipped(context, inventory) == receiver && stock_magazine_shape(receiver, smg_hold.profile) &&
            ordinary_magazine_payload(&smg_hold.profile, context, inventory, receiver, smg_hold.round);
    }

    void hold_pre(HoldHook& iteration, Unreal::UObject* receiver, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw() || !receiver) return;
        const auto match = std::ranges::find_if(smg_holds, [&](const SmgHold& hold) {
            return hold.fenced && (frame.Node() == hold.fire.Get() || frame.Node() == hold.end_cycle.Get()) &&
                receiver == hold.receiver.Get();
        });
        if (match == smg_holds.end()) return;
        auto& smg_hold = *match;
        const bool firing = frame.Node() == smg_hold.fire.Get();
        if (smg_hold.active && HoldClock::now() >= smg_hold.deadline) hold_stop(smg_hold, "expired");
        if (smg_hold.active && smg_hold.after == 0) hold_stop(smg_hold, "empty");
        if (smg_hold.active && (!ready_pawn(smg_hold.context()) || !boolean(smg_hold.pawn.Get(), STR("Wep_HeldAside"), false)))
            hold_stop(smg_hold, "ineligible");
        if (smg_hold.active && firing)
        {
            Context context;
            Inventory inventory;
            auto* ammo = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
            if (iteration.OriginalFunctionCallPrevented() || shot_hold || !ammo ||
                !hold_locate(smg_hold, receiver, context, inventory) || smg_hold.after < 1 ||
                ammo->GetPropertyValueInContainer(receiver) != smg_hold.after ||
                inventory.ammo->GetPropertyValueInContainer(inventory.item) != smg_hold.after)
                hold_stop(smg_hold, "mutation_unverified_guest_smg_hold_shot_scope", true);
            else if (!smg_hold.aim.apply(context.pawn, receiver, smg_hold.view))
                hold_stop(smg_hold, "ineligible");
            else
            {
                shot_hold = &smg_hold;
                smg_hold.shot_before = smg_hold.after;
                smg_hold.shot_births = 0;
        smg_hold.hit = {};
                smg_hold.owned_birth = true;
            }
        }
        if (!smg_hold.active && !iteration.OriginalFunctionCallPrevented()) iteration.PreventOriginalFunctionCall();
    }

    void hold_birth(HoldHook&, Unreal::AActor* actor)
    {
        if (!Unreal::IsInGameThreadRaw() || !shot_hold || !actor) return;
        auto& smg_hold = *shot_hold;
        if (smg_hold.shot_before < 0 ||
            actor->GetClassPrivate() != smg_hold.projectile.Get() || actor->GetWorld() != smg_hold.world.Get()) return;
        count_guest_projectile(actor, smg_hold.pawn.Get(), smg_hold.shot_births, smg_hold.owned_birth,
                               &smg_hold.view, smg_hold.round->projectile_count == 1, smg_hold.hit);
    }

    void hold_post(HoldHook&, Unreal::UObject* receiver, Unreal::FFrame& frame, void*)
    {
        if (!Unreal::IsInGameThreadRaw() || !shot_hold) return;
        auto& smg_hold = *shot_hold;
        if (smg_hold.shot_before < 0 ||
            receiver != smg_hold.receiver.Get() || frame.Node() != smg_hold.fire.Get()) return;
        const auto remaining = smg_hold.shot_before - 1;
        shot_hold = nullptr;
        smg_hold.shot_before = -1;
        Context context;
        Inventory inventory;
        auto* ammo = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
        if (!smg_hold.aim.restore() || smg_hold.shot_births != smg_hold.round->projectile_count ||
            !smg_hold.owned_birth || !ammo ||
            !hold_locate(smg_hold, receiver, context, inventory) || ammo->GetPropertyValueInContainer(receiver) != remaining ||
            inventory.ammo->GetPropertyValueInContainer(inventory.item) != remaining)
        {
            hold_stop(smg_hold, "mutation_unverified_guest_smg_hold_shot_readback", true);
            return;
        }
        commit_reported_npc_hit(smg_hold.hit, context.pawn);
        smg_hold.after = remaining;
        ++smg_hold.rounds;
        smg_hold.projectiles += smg_hold.shot_births;
    }

    void remove_hold_hooks()
    {
        for (auto& callback : hold_hooks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    void tick_holds()
    {
        if (shot_hold)
        {
            shot_hold->aim.restore();
            shot_hold->shot_before = -1;
            hold_stop(*shot_hold, "mutation_unverified_guest_smg_hold_missing_post", true);
            shot_hold = nullptr;
        }
        const auto now = HoldClock::now();
        for (auto& smg_hold : smg_holds)
        {
            if (!smg_hold.fenced) continue;
            const auto context = smg_hold.context();
            if (smg_hold.active && now >= smg_hold.deadline) hold_stop(smg_hold, "expired");
            if (smg_hold.active && smg_hold.after == 0) hold_stop(smg_hold, "empty");
            if (smg_hold.active && (!ownership_current(context) || !ready_pawn(context)))
                hold_stop(smg_hold, "ineligible");
            hold_release(smg_hold);
        }
    }

    bool install_hold_hooks()
    {
        if (hold_hooks.front() != Hook::ERROR_ID) return true;
        constexpr auto owner = STR("SilverfishCoopNative");
        hold_hooks[0] = Hook::RegisterProcessLocalScriptFunctionPreCallback(
            hold_pre, {false, false, owner, STR("Fence the exact guest SMG stock cycle")});
        hold_hooks[1] = Hook::RegisterProcessLocalScriptFunctionPostCallback(
            hold_post, {false, false, owner, STR("Verify the exact guest SMG stock round")});
        hold_hooks[2] = Hook::RegisterBeginPlayPostCallback(
            hold_birth, {false, false, owner, STR("Verify the stock guest SMG projectile birth")});
        hold_hooks[3] = Hook::RegisterEngineTickPreCallback(
            [](HoldHook&, Unreal::UEngine*, float, bool) {
                if (Unreal::IsInGameThreadRaw()) tick_holds();
            }, {false, false, owner, STR("Expire the native guest SMG hold")});
        hold_hooks[4] = Hook::RegisterLoadMapPreCallback(
            [](Hook::TCallbackIterationData<bool>&, Unreal::UEngine*, Unreal::FWorldContext&, Unreal::FURL,
               Unreal::UPendingNetGame*, Unreal::FString&) {
                if (!Unreal::IsInGameThreadRaw()) return;
                for (auto& smg_hold : smg_holds)
                {
                    hold_stop(smg_hold, "mutation_unverified_guest_smg_hold_world", true);
                    hold_release(smg_hold);
                }
            }, {false, true, owner, STR("Release the held guest SMG before map invalidation")});
        hold_hooks[5] = Hook::RegisterEndPlayPreCallback(
            [](HoldHook&, Unreal::AActor* actor, Unreal::EEndPlayReason) {
                if (!Unreal::IsInGameThreadRaw() || !actor) return;
                for (auto& smg_hold : smg_holds)
                {
                    if (!smg_hold.fenced || (actor != smg_hold.receiver.Get() && actor != smg_hold.pawn.Get() &&
                        actor != smg_hold.controller.Get())) continue;
                    hold_stop(smg_hold, "mutation_unverified_guest_smg_hold_endplay", true);
                    hold_release(smg_hold);
                }
            }, {false, false, owner, STR("Invalidate the exact ending guest SMG scope")});
        if (std::ranges::find(hold_hooks, Hook::ERROR_ID) == hold_hooks.end()) return true;
        remove_hold_hooks();
        return false;
    }

    int hold_result(const Lua& lua, bool ok, std::string_view status, const SmgHold* hold = nullptr)
    {
        result(lua, ok, status);
        lua.set_integer(hold ? hold->serial : 0);
        lua.set_integer(hold ? hold->before : -1);
        lua.set_integer(hold ? hold->after : -1);
        lua.set_integer(hold ? hold->rounds : 0);
        lua.set_integer(hold ? hold->projectiles : 0);
        return 7;
    }

    int start_hold(const Lua& lua)
    {
        if (!hold_enabled()) return hold_result(lua, false, "native_guest_smg_hold_disabled");
        Context context;
        std::int64_t duration{};
        ShotView view;
        if (const auto error = resolve(lua, context, nullptr, &duration, nullptr, false, nullptr, &view); !error.empty())
            return hold_result(lua, false, error);
        auto seat = std::ranges::find_if(smg_holds, [&](const SmgHold& hold) { return hold.pawn.Get() == context.pawn; });
        if (seat == smg_holds.end())
        {
            seat = std::ranges::min_element(smg_holds, {}, [](const SmgHold& hold) {
                return hold.fenced || hold.dirty ? (std::int64_t{1} << 53) : hold.serial;
            });
        }
        auto& smg_hold = *seat;
        if (smg_hold.fenced || smg_hold.dirty || smg_hold_serial == (std::int64_t{1} << 53) - 1)
            return hold_result(lua, false, "native_guest_smg_hold_busy");

        Inventory inventory;
        if (const auto error = locate(context, inventory); !error.empty()) return hold_result(lua, false, error);
        if (!inventory.item) return hold_result(lua, false, "native_guest_smg_hold_exact_weapon_required");
        context.weapon = qualified_weapon(inventory.row_class(inventory.item));
        const auto* profile = stock_magazine(context.weapon);
        if (!profile || !profiles::stock_held_fire(profile->kind))
            return hold_result(lua, false, "native_guest_smg_hold_exact_weapon_required");
        auto* actor = equipped(context, inventory);
        auto* action = find<Unreal::UFunction>(primary_path);
        auto* fire = find<Unreal::UFunction>(fire_weapon_path);
        auto* end = find<Unreal::UFunction>(end_cycle_path);
        const auto* round = saved_magazine_round(*profile, context.weapon, inventory);
        auto* projectile = round ? stock_projectile(actor, round->projectile_count) : nullptr;
        auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        const auto loaded = ammo ? ammo->GetPropertyValueInContainer(actor) : -1;
        const auto exact_signal = [&](Unreal::UFunction* function) {
            return actor && function && function->GetOuterPrivate() == find<Unreal::UClass>(weapon_base_path) &&
                actor->GetFunctionByNameInChain(function->GetFName()) == function &&
                !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) &&
                function->GetNumParms() == 0 && function->GetParmsSize() == 0 && !function->GetReturnProperty();
        };
        if (!actor || !hold_primary_shape(actor, action) || !exact_signal(fire) || !exact_signal(end) ||
            !ready_pawn(context) || !boolean(context.pawn, STR("Wep_HeldAside"), false) ||
            !boolean(actor, STR("Holding_Primary"), false) || !boolean(actor, STR("IsSeerOpen"), false) ||
            !boolean(actor, STR("IsCycling"), false) || !boolean(actor, STR("Reloading"), false) ||
            !(boolean(actor, STR("HasSelectFire"), false) ||
              (boolean(actor, STR("HasSelectFire"), true) && boolean(actor, STR("SemiAutoSelected"), false))) ||
            !stock_magazine_shape(actor, *profile) ||
            !stock_round_matches(actor, mounted_ammo(actor), projectile, round) ||
            loaded < 1 || loaded > profile->capacity || loaded != inventory.ammo->GetPropertyValueInContainer(inventory.item))
            return hold_result(lua, false, "native_guest_smg_hold_ineligible");

        auto strict = *profile;
        strict.require_default_payload = true;
        if (!ordinary_magazine_payload(&strict, context, inventory, actor) || !install_hold_hooks())
            return hold_result(lua, false, "native_guest_smg_hold_scope_unavailable");
        smg_hold = {};
        smg_hold.pawn = context.pawn;
        smg_hold.save = context.save;
        smg_hold.stock = context.stock;
        smg_hold.instance = context.instance;
        smg_hold.controller = context.controller;
        smg_hold.connection = context.connection;
        smg_hold.world = context.world;
        smg_hold.weapon = context.weapon;
        smg_hold.receiver = actor;
        smg_hold.primary = action;
        smg_hold.fire = fire;
        smg_hold.end_cycle = end;
        smg_hold.projectile = projectile;
        smg_hold.guid = context.guid;
        smg_hold.profile = strict;
        smg_hold.round = round;
        smg_hold.view = view;
        smg_hold.serial = ++smg_hold_serial;
        smg_hold.before = smg_hold.after = loaded;
        smg_hold.status = "active";
        smg_hold.active = smg_hold.fenced = true;
        smg_hold.deadline = HoldClock::now() + std::chrono::milliseconds{duration};
        hold_primary(actor, action, true);
        if (smg_hold.rounds == 0 && !smg_hold.dirty && smg_hold.status == "ineligible")
        {
            hold_release(smg_hold);
            return hold_result(lua, false, "native_guest_smg_hold_ineligible");
        }
        if (smg_hold.rounds != 1)
        {
            if (shot_hold == &smg_hold)
            {
                smg_hold.aim.restore();
                shot_hold = nullptr;
            }
            smg_hold.shot_before = -1;
            hold_stop(smg_hold, "mutation_unverified_guest_smg_hold_begin", true);
            hold_release(smg_hold);
        }
        return hold_result(lua, !smg_hold.dirty, smg_hold.closing && !smg_hold.dirty ? "closing" : smg_hold.status, &smg_hold);
    }

    int update_hold_view(const Lua& lua)
    {
        const auto fields = lua.get_stack_size() - 2;
        if (!Unreal::IsInGameThreadRaw() || !hold_enabled() || !shot_view_fields(lua, 3, fields)
            || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        const auto serial = lua.get_integer();
        const auto sequence = lua.get_integer();
        const auto seat = std::ranges::find(smg_holds, serial, &SmgHold::serial);
        if (serial < 1 || seat == smg_holds.end() || !seat->active || sequence <= seat->view_sequence) return 0;
        ShotView view;
        if (!read_shot_view(lua, fields, view)) return 0;
        seat->view = view;
        seat->view_sequence = sequence;
        lua.set_bool(true);
        return 1;
    }

    enum class HoldAction { observe, stop, renew };

    template <HoldAction action>
    int read_hold(const Lua& lua)
    {
        constexpr bool renew = action == HoldAction::renew;
        if (!Unreal::IsInGameThreadRaw() || !hold_enabled() || lua.get_stack_size() != (renew ? 2 : 1) ||
            !lua.is_integer(1) || (renew && !lua.is_integer(2)))
            return hold_result(lua, false, "native_guest_smg_hold_exact_serial_required");
        const auto serial = lua.get_integer();
        const auto seat = std::ranges::find(smg_holds, serial, &SmgHold::serial);
        if (serial < 1 || seat == smg_holds.end())
            return hold_result(lua, false, "native_guest_smg_hold_exact_serial_required");
        auto& smg_hold = *seat;
        if constexpr (action == HoldAction::stop)
        {
            if (smg_hold.active) hold_stop(smg_hold, "released");
            hold_release(smg_hold);
        }
        if constexpr (renew)
        {
            const auto duration = lua.get_integer();
            if (duration < 250 || duration > 2400)
                return hold_result(lua, false, "native_guest_smg_hold_duration_unqualified");
            tick_holds();
            if (smg_hold.active) smg_hold.deadline = HoldClock::now() + std::chrono::milliseconds{duration};
        }
        return hold_result(lua, !smg_hold.dirty, smg_hold.closing && !smg_hold.dirty ? "closing" : smg_hold.status, &smg_hold);
    }

    bool accepts_stock_quick_slot(int index, Unreal::UClass* item_class, std::uint8_t item_type)
    {
        std::basic_string<Unreal::TCHAR> path{
            STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C:WidgetTree.ItemSlot_1")};
        path.back() += static_cast<Unreal::TCHAR>(index);
        auto* slot = find<Unreal::UObject>(path.c_str());
        if (!live(slot) || slot->GetClassPrivate() != find<Unreal::UClass>(
                STR("/Game/Classes/GUI/New/Components/ItemSlot.ItemSlot_C"))) return false;
        auto* inventory_index = field<Unreal::FIntProperty>(slot, STR("InventoryIndex"));
        auto* item_index = field<Unreal::FIntProperty>(slot, STR("ItemIndex"));
        auto* types = field<Unreal::FArrayProperty>(slot, STR("TypeFilters"));
        auto* classes = field<Unreal::FArrayProperty>(slot, STR("ClassFilters"));
        auto* type = types ? Unreal::CastField<Unreal::FByteProperty>(types->GetInner()) : nullptr;
        auto* cls = classes ? Unreal::CastField<Unreal::FClassProperty>(classes->GetInner()) : nullptr;
        if (!inventory_index || !item_index || inventory_index->GetPropertyValueInContainer(slot) != 0 ||
            item_index->GetPropertyValueInContainer(slot) != index || !type || !cls) return false;

        Unreal::FScriptArrayHelper type_filters(types, types->ContainerPtrToValuePtr<void>(slot));
        Unreal::FScriptArrayHelper class_filters(classes, classes->ContainerPtrToValuePtr<void>(slot));
        bool type_matches = type_filters.Num() == 0;
        for (int i = 0; i < type_filters.Num(); ++i)
            type_matches |= type->GetPropertyValue(type_filters.GetRawPtr(i)) == item_type;
        if (!type_matches) return false;
        if (class_filters.Num() == 0) return true;
        for (int i = 0; i < class_filters.Num(); ++i)
        {
            auto* allowed = Unreal::Cast<Unreal::UClass>(cls->GetObjectPropertyValue(class_filters.GetRawPtr(i)));
            if (allowed && item_class->IsChildOf(allowed)) return true;
        }
        return false;
    }

    constexpr int quick_slots = 8;

    const ThrowableProfile* throwable_fixture(Unreal::UClass* type)
    {
        if (!live(type)) return nullptr;
        const auto path = type->GetPathName();
        const auto match = std::ranges::find_if(throwables, [&](const auto& profile) { return path == profile.equipment; });
        return match != std::ranges::end(throwables) ? &*match : nullptr;
    }

    Unreal::UClass* throwable_projectile(Unreal::UClass* equipment, Unreal::UObject* item)
    {
        auto* grenade = find<Unreal::UClass>(grenade_base_path);
        if (!live(equipment) || !live(item) || !grenade || equipment == grenade || !equipment->IsChildOf(grenade) ||
            !boolean(item, STR("Stacks"), true)) return nullptr;
        auto* projectile = Unreal::Cast<Unreal::UClass>(object(item, STR("Projectile")));
        auto* base = find<Unreal::UClass>(grenade_projectile_base);
        return live(projectile) && base && projectile != base && projectile->IsChildOf(base) ? projectile : nullptr;
    }

    bool carries_throwable_fuse(Unreal::UObject* item)
    {
        if (const auto* fixture = throwable_fixture(item->GetClassPrivate())) return fixture->carries_fuse;
        auto* fuse = field<Unreal::FFloatProperty>(item, STR("FuseTime_Player"));
        return fuse && fuse->GetPropertyValueInContainer(item) >= 0;
    }

    bool supported_stack_equipment(Unreal::UClass* type, Unreal::UObject* defaults)
    {
        if (boolean(defaults, STR("Stacks"), false)) return true;
        const auto path = type->GetPathName();
        if (path == STR("/Game/Classes/Equipment/Eqp_LockPick.Eqp_LockPick_C") ||
            path == STR("/Game/Classes/Equipment/Eqp_LockPick_Hev.Eqp_LockPick_Hev_C"))
        {
            auto* base = find<Unreal::UClass>(equipment_base_path);
            auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
            return base && type->IsChildOf(base) && category &&
                category->GetPropertyValueInContainer(defaults) == 5 && boolean(defaults, STR("Stacks"), true);
        }
        // Quick slots only need the stock equipment schema. Networked throwing has its own dispatch.
        auto* grenade = find<Unreal::UClass>(grenade_base_path);
        auto* projectile = Unreal::Cast<Unreal::UClass>(object(defaults, STR("Projectile")));
        auto* actor = find<Unreal::UClass>(STR("/Script/Engine.Actor"));
        return grenade && type != grenade && type->IsChildOf(grenade) && boolean(defaults, STR("Stacks"), true) &&
            live(projectile) && actor && projectile != actor && projectile->IsChildOf(actor);
    }

    struct ThrowableCall
    {
        Unreal::UFunction* function{};
        Unreal::FBoolProperty* toss{};

        explicit ThrowableCall(const Unreal::TCHAR* path)
            : function(find<Unreal::UFunction>(path)), toss(input<Unreal::FBoolProperty>(function, STR("Toss"), 0)) {}

        bool valid() const
        {
            return function && toss && function->GetNumParms() == 1 && function->GetParmsSize() == 1 &&
                !function->GetReturnProperty() && function->GetOuterPrivate() == find<Unreal::UClass>(grenade_base_path);
        }

        void invoke(Unreal::UObject* actor, bool underhand) const
        {
            std::byte parameters{};
            toss->SetPropertyValueInContainer(&parameters, underhand);
            actor->ProcessEvent(function, &parameters);
        }
    };

    Unreal::UObject* throwable_marker(Unreal::UObject* pawn, bool toss)
    {
        auto* marker = object(pawn, toss ? STR("HoldArrow") : STR("Arrow_NadeThrow"));
        auto* scene = find<Unreal::UClass>(scene_component_type);
        return live(marker) && scene && marker->IsA(scene) && marker->GetOuterPrivate() == pawn ? marker : nullptr;
    }

    std::optional<ThrowablePose> throwable_pose(Unreal::UObject* marker)
    {
        if (!marker) return {};
        const auto location = actor_aim_vector(marker, component_location);
        const auto rotation = actor_aim_vector(marker,
            STR("/Script/Engine.SceneComponent:K2_GetComponentRotation"), aim_rotator_type);
        if (!location || !rotation || !std::ranges::all_of(*location, [](double x) { return std::abs(x) <= 1.0e7; }) ||
            !std::ranges::all_of(*rotation, [](double x) { return std::abs(x) <= 360.0; })) return {};
        return ThrowablePose{*location, *rotation};
    }

    struct ScopedThrowablePose
    {
        Unreal::FWeakObjectPtr marker;
        Unreal::FStructProperty *location{}, *rotation{};
        std::optional<ThrowablePose> previous, installed;

        std::optional<ThrowablePose> relative(Unreal::UObject* component) const
        {
            const auto point = read_aim_vector(location, component);
            const auto angle = read_aim_vector(rotation, component);
            if (!point || !angle) return {};
            return ThrowablePose{*point, *angle};
        }

        bool apply(Unreal::UObject* component, const ThrowablePose& pose)
        {
            if (!component) return false;
            location = field<Unreal::FStructProperty>(component, STR("RelativeLocation"));
            rotation = field<Unreal::FStructProperty>(component, STR("RelativeRotation"));
            if (!aim_vector_field(location, aim_vector_type) || !aim_vector_field(rotation, aim_rotator_type)) return false;
            previous = relative(component);
            if (!previous || !GuestMuzzleAim::set_pose(component, pose.rotation, false, pose.location)) return false;
            marker = component;
            installed = relative(component);
            if (installed) return true;
            GuestMuzzleAim::set_pose(component, previous->rotation, true, previous->location);
            return false;
        }

        void restore()
        {
            auto* component = marker.Get();
            marker.Reset();
            if (!live(component) || !installed) return;
            const auto current = relative(component);
            // The stock release may move its hand marker. Preserve that authored change.
            if (current && current->location == installed->location && current->rotation == installed->rotation)
                GuestMuzzleAim::set_pose(component, previous->rotation, true, previous->location);
        }

        ~ScopedThrowablePose() { restore(); }
    };

    struct LocalFlareIntent
    {
        Unreal::FWeakObjectPtr pawn, save, equipment;
        Guid guid{};
        std::uint64_t sequence{};
        bool toss{};
        std::int32_t fuse_ms{-1};
        HoldClock::time_point deadline{};
    };
    LocalFlareIntent local_flare;
    struct ResidentThrowable
    {
        Unreal::FWeakObjectPtr pawn, save, actor, type;
        std::string item_class;
        Guid guid{};
        std::uint64_t sequence{};
        int slot{}, before{}, fuse_ms{-1};
        bool toss{}, consumed{};
        HoldClock::time_point deadline{};
        std::optional<ThrowablePose> pose;
    };
    thread_local std::deque<ResidentThrowable> resident_throws;
    std::uint64_t flare_sequence{};
    std::array flare_hooks{Hook::ERROR_ID, Hook::ERROR_ID};

    void intercept_flare(HoldHook& iteration, Unreal::UObject* actor, Unreal::UFunction* function, void* parameters)
    {
        static const Unreal::FName spawn{STR("SpawnNade")};
        if (!function || function->GetFName() != spawn || !parameters || !live(actor) ||
            !Unreal::IsInGameThreadRaw()) return;
        auto* pawn = object(actor, STR("Player_Ref"));
        const bool resident = silverfish::native_interaction_input::is_resident_pawn(pawn, false);
        if (!pawn || (!resident && silverfish::native_interaction_input::current_guest_pawn(
                reinterpret_cast<std::uintptr_t>(pawn)) != pawn) ||
            object(pawn, STR("EquipedItem")) != actor || !throwable_projectile(actor->GetClassPrivate(), actor)) return;
        if (resident && (resident_throws.size() >= 16 || std::ranges::any_of(resident_throws, [&](const auto& entry) {
                return !entry.consumed && entry.actor.Get() == actor;
            })))
        {
            iteration.PreventOriginalFunctionCall();
            return;
        }
        ThrowableCall call{grenade_spawn_path};
        if (!call.valid() || call.function != function) return;
        const bool toss = call.toss->GetPropertyValueInContainer(parameters);
        const bool carries_fuse = carries_throwable_fuse(actor);
        std::int32_t fuse_ms = -1;
        if (carries_fuse)
        {
            auto* fuse = field<Unreal::FFloatProperty>(actor, STR("FuseTime_Player"));
            auto* cook = field<Unreal::FDoubleProperty>(actor, STR("CookTime"));
            if (fuse && cook)
            {
                const double stock_fuse = fuse->GetPropertyValueInContainer(actor);
                const double elapsed = cook->GetPropertyValueInContainer(actor);
                if (std::isfinite(stock_fuse) && stock_fuse >= 0 && stock_fuse <= max_throwable_fuse_ms / 1000.0 &&
                    std::isfinite(elapsed) && elapsed >= 0)
                    fuse_ms = static_cast<std::int32_t>(std::lround(std::max(0.0, stock_fuse - elapsed) * 1000));
            }
        }
        if (flare_sequence >= (1ULL << 53) - 1 || (carries_fuse && fuse_ms < 0)) return;
        Context context{};
        context.pawn = pawn;
        context.weapon = actor->GetClassPrivate();
        context.save = object(pawn, STR("Save"));
        context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        if (!live(context.save) || object(context.instance, STR("SaveSlot_Ref")) != context.save) return;
        Inventory inventory;
        if (!bind_inventory(context, inventory).empty()) return;
        inventory.equipment_index = inventory.selected->GetPropertyValueInContainer(context.save);
        Unreal::FScriptArrayHelper slots(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (inventory.equipment_index < 0 || inventory.equipment_index >= quick_slots ||
            inventory.equipment_index >= slots.Num() || equipped(context, inventory) != actor) return;
        const auto* row = slots.GetRawPtr(inventory.equipment_index);
        const auto guid = inventory.identity(row);
        const auto ammo = inventory.ammo->GetPropertyValueInContainer(row);
        auto* held_ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        if (guid == Guid{} || inventory.row_class(row) != context.weapon || ammo < 1 ||
            (resident && (!held_ammo || held_ammo->GetPropertyValueInContainer(actor) != ammo))) return;
        iteration.PreventOriginalFunctionCall();
        if (!iteration.OriginalFunctionCallPrevented()) return;
        const auto deadline = HoldClock::now() + std::chrono::seconds(3);
        if (resident)
            resident_throws.push_back({pawn, context.save, actor, context.weapon, RC::to_utf8_string(context.weapon->GetPathName()),
                guid, ++flare_sequence, inventory.equipment_index, ammo, fuse_ms, toss, false, deadline,
                throwable_pose(throwable_marker(pawn, toss))});
        else local_flare = {pawn, context.save, context.weapon, guid, ++flare_sequence, toss, fuse_ms, deadline};
        // With an empty ThrownNade, stock restores the hand pose without debiting inventory.
        ThrowableCall cleanup{grenade_throw_path};
        if (cleanup.valid() && !live(object(actor, STR("ThrownNade")))) cleanup.invoke(actor, toss);
    }

    void flare_script_pre(HoldHook& iteration, Unreal::UObject* actor, Unreal::FFrame& frame, void*)
    {
        intercept_flare(iteration, actor, frame.Node(), frame.Locals());
    }

    bool install_throw_hooks()
    {
        if (flare_hooks[0] == Hook::ERROR_ID)
            flare_hooks[0] = Hook::RegisterProcessEventPreCallback(intercept_flare,
                {false, false, STR("SilverfishCoopNative"), STR("Route the stock guest throwable spawn")});
        if (flare_hooks[1] == Hook::ERROR_ID)
            flare_hooks[1] = Hook::RegisterProcessLocalScriptFunctionPreCallback(flare_script_pre,
                {false, false, STR("SilverfishCoopNative"), STR("Route the stock guest throwable Blueprint call")});
        return std::ranges::all_of(flare_hooks, [](auto id) { return id != Hook::ERROR_ID; });
    }

    void retire_empty_throwable(Unreal::UObject* pawn, Unreal::UObject* actor, Unreal::FObjectProperty* held)
    {
        if (object(pawn, STR("EquipedItem")) != actor) return;
        if (live(actor) && boolean(actor, STR("bActorIsBeingDestroyed"), false))
            static_cast<Unreal::AActor*>(actor)->K2_DestroyActor();
        auto* value = held->ContainerPtrToValuePtr<void>(pawn);
        if (held->GetObjectPropertyValue(value) == actor) held->SetObjectPropertyValue(value, nullptr);
    }

    struct ThrowPreviewInput
    {
        Unreal::FWeakObjectPtr projectile, mesh;
        AimVector velocity;
        double seconds;
    };

    std::optional<ThrowPreviewInput> prepare_throw_preview(Unreal::UObject* pawn, Unreal::UObject* actor,
        Unreal::UClass* type, bool toss, const std::optional<ThrowablePose>& pose)
    {
        if (!pose) return {};
        auto* projectile = throwable_projectile(type, actor);
        auto* strength = field<Unreal::FNumericProperty>(actor, toss ? STR("TossVelocity") : STR("ThrowVelocity"));
        if (!projectile || !strength || !strength->IsFloatingPoint()) return {};
        const double speed = strength->GetFloatingPointPropertyValue(strength->ContainerPtrToValuePtr<void>(actor));
        if (!std::isfinite(speed) || speed <= 0 || speed > 10'000) return {};
        const auto component_class = find<Unreal::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        const auto mesh_class = find<Unreal::UClass>(STR("/Script/Engine.StaticMesh"));
        const auto template_mesh = [component_class, mesh_class](Unreal::UObject* component, Unreal::UObject* outer) {
            // Blueprint component templates are archetypes. Qualify the owner and class
            // and read the asset reference without treating the template as a live actor.
            constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
            if (!component_class || !mesh_class || !outer || !component || component->GetOuterPrivate() != outer ||
                component->GetClassPrivate() != component_class || component->IsUnreachable() || component->HasAnyFlags(destroyed))
                return static_cast<Unreal::UObject*>(nullptr);
            auto* mesh = object(component, STR("StaticMesh"));
            return live(mesh) && mesh->GetClassPrivate() == mesh_class ? mesh : nullptr;
        };
        Unreal::UObject* mesh = nullptr;
        for (auto* family = projectile; family && !mesh; family = family->GetSuperClass())
        {
            const auto path = family->GetPathName() + STR(":DisplayMesh_GEN_VARIABLE");
            mesh = template_mesh(find<Unreal::UObject>(path.c_str()), family);
            if (!mesh)
            {
                auto* defaults = family->GetClassDefaultObject().Get();
                mesh = template_mesh(object(defaults, STR("DisplayMesh")), defaults);
            }
            if (family->GetPathName() == grenade_projectile_base) break;
        }
        if (!mesh) return {};
        constexpr auto degrees = std::numbers::pi / 180.;
        const auto pitch = pose->rotation[0] * degrees;
        const auto yaw = pose->rotation[1] * degrees;
        const AimVector velocity{speed * std::cos(pitch) * std::cos(yaw),
                                 speed * std::cos(pitch) * std::sin(yaw), speed * std::sin(pitch)};
        double seconds = .3;
        auto end = ahead(pose->location, velocity, seconds);
        end[2] -= 490. * seconds * seconds;
        auto contact = trace_shot(pawn, pose->location, end, visibility_trace, std::array{actor});
        if (!contact) return {};
        if (contact->hit)
        {
            const auto length = difference(end, pose->location);
            const auto hit = difference(contact->point, pose->location);
            const auto range = std::hypot(length[0], length[1], length[2]);
            const auto usable = std::hypot(hit[0], hit[1], hit[2]) - 4.;
            if (range <= 0 || usable <= 0) return {};
            seconds *= std::min(usable / range, 1.);
        }
        return ThrowPreviewInput{projectile, mesh, velocity, seconds};
    }

    bool consume_local_throwable(ResidentThrowable& record, Unreal::UObject* pawn, Unreal::UObject* save)
    {
        auto* actor = record.actor.Get();
        auto* type = Unreal::Cast<Unreal::UClass>(record.type.Get());
        Context context{};
        context.pawn = pawn;
        context.save = save;
        context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        context.weapon = type;
        Inventory inventory;
        if (!live(type) || !live(actor) || object(pawn, STR("Save")) != save ||
            object(context.instance, STR("SaveSlot_Ref")) != save || !bind_inventory(context, inventory).empty())
            return false;
        inventory.equipment_index = record.slot;
        if (equipped(context, inventory) != actor) return false;
        auto* array = inventory.equipment->ContainerPtrToValuePtr<void>(save);
        Unreal::FScriptArrayHelper slots(inventory.equipment, array);
        if (record.slot >= slots.Num()) return false;
        auto* row = slots.GetRawPtr(record.slot);
        auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        auto* reference = field<Unreal::FObjectProperty>(pawn, STR("EquipedItem"));
        if (inventory.identity(row) != record.guid || inventory.row_class(row) != type ||
            inventory.ammo->GetPropertyValueInContainer(row) != record.before ||
            !ammo || ammo->GetPropertyValueInContainer(actor) != record.before || !reference) return false;

        auto* method = find<Unreal::UFunction>(
            STR("/Game/Classes/Equipment/Equipment_Master_BP.Equipment_Master_BP_C:Consume"));
        auto* amount = input<Unreal::FIntProperty>(method, STR("AmountToConsume"), 0);
        auto* removed = field<Unreal::FBoolProperty>(method, STR("Remove"));
        const Unreal::FName name{STR("Consume"), Unreal::FNAME_Find};
        alignas(8) std::array<std::byte, 8> params{};
        if (!amount || !removed || actor->GetFunctionByNameInChain(name) != method ||
            method->GetNumParms() != 2 || method->GetParmsSize() < 5 || method->GetParmsSize() > params.size() ||
            method->GetReturnProperty() || method->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) ||
            removed->GetOffset_Internal() != 4 ||
            !removed->HasAllPropertyFlags(Unreal::CPF_Parm | Unreal::CPF_OutParm)) return false;
        amount->SetPropertyValueInContainer(params.data(), 1);
        const auto origin = actor_aim_vector(actor, STR("/Script/Engine.Actor:K2_GetActorLocation"));
        const std::array<Unreal::FWeakObjectPtr, 2> cues{
            object(actor, STR("Sound_Prime")), object(actor, STR("Sound_Throw"))};
        const auto preview = prepare_throw_preview(pawn, actor, type, record.toss, record.pose);
        // Complete the stock release on the next game tick, after SpawnNade's
        // parent graph has returned. The guest need not wait for a network reply.
        actor->ProcessEvent(method, params.data());
        if (!live(pawn) || !live(save) || object(pawn, STR("Save")) != save) return false;
        Unreal::FScriptArrayHelper updated(inventory.equipment, array);
        if (record.slot >= updated.Num()) return false;
        const auto* after = updated.GetRawPtr(record.slot);
        if (record.before == 1)
        {
            if (inventory.identity(after) != Guid{} || inventory.row_class(after)) return false;
            retire_empty_throwable(pawn, actor, reference);
        }
        else if (inventory.identity(after) != record.guid || inventory.row_class(after) != type ||
                 inventory.ammo->GetPropertyValueInContainer(after) != record.before - 1 ||
                 !live(record.actor.Get()) || ammo->GetPropertyValueInContainer(actor) != record.before - 1)
            return false;
        record.consumed = true;
        if (origin)
            for (const auto& cue : cues)
                silverfish::native_weapon_cues::play_throw_sound(static_cast<Unreal::AActor*>(pawn), cue.Get(), *origin);
        if (preview && live(pawn) && object(pawn, STR("Save")) == save)
            silverfish::native_anomaly_fields::begin_ordinary_throw_preview(context.world, static_cast<Unreal::AActor*>(pawn),
                Unreal::Cast<Unreal::UClass>(preview->projectile.Get()), preview->mesh.Get(), record.pose->location,
                preview->velocity, record.pose->rotation, preview->seconds);
        return true;
    }

    int take_flare(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto address = lua.get_integer();
        auto* pawn = address > 0 ? silverfish::native_interaction_input::current_guest_pawn(address) : nullptr;
        auto* equipment = local_flare.equipment.Get();
        if (!pawn || pawn != local_flare.pawn.Get() || object(pawn, STR("Save")) != local_flare.save.Get() ||
            !live(equipment) || HoldClock::now() >= local_flare.deadline) return 0;
        const auto intent = std::exchange(local_flare, {});
        const auto& guid = intent.guid;
        lua.set_integer(intent.sequence);
        lua.set_string(std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]));
        lua.set_bool(intent.toss);
        lua.set_string(RC::to_utf8_string(equipment->GetPathName()));
        if (intent.fuse_ms >= 0)
        {
            lua.set_integer(intent.fuse_ms);
            return 5;
        }
        return 4;
    }

    silverfish::native_guest_item::DetachedThrowable spawn_detached_throwable(
        Context& context, std::string_view guid, std::string_view expected_class, int expected_before, bool toss, int fuse_ms,
        const std::optional<ThrowablePose>& pose = {})
    {
        using Response = silverfish::native_guest_item::DetachedThrowable;
        const auto refuse = [](std::string_view reason) { return Response{false, reason}; };
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || inventory.equipment_index < 0 ||
            inventory.equipment_index >= quick_slots) return refuse("native_guest_flare_refused_slot");
        context.weapon = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        auto* actor = equipped(context, inventory);
        if (!live(context.weapon) || (!expected_class.empty() &&
            RC::to_utf8_string(context.weapon->GetPathName()) != expected_class))
            return refuse("native_guest_flare_refused_equipment");
        if (!actor && expected_before > 0)
        {
            const auto selected = silverfish::native_guest_item::select_detached_equipment(
                context.pawn, context.save, guid);
            if (!selected.accepted) return refuse("native_guest_flare_refused_equipment_selection");
            Inventory selected_inventory;
            if (!locate(context, selected_inventory).empty() || !selected_inventory.item)
                return refuse("native_guest_flare_refused_equipment_selection");
            inventory = std::move(selected_inventory);
            actor = equipped(context, inventory);
        }
        auto* projectile_class = throwable_projectile(context.weapon, actor);
        auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
        const auto before = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        if (!projectile_class || !ammo || before < 1 || (expected_before > 0 && before != expected_before) ||
            ammo->GetPropertyValueInContainer(actor) != before) return refuse("native_guest_flare_refused_equipment");
        const bool carries_fuse = carries_throwable_fuse(actor);
        auto* fuse = carries_fuse ? field<Unreal::FFloatProperty>(actor, STR("FuseTime_Player")) : nullptr;
        auto* cook = carries_fuse ? field<Unreal::FDoubleProperty>(actor, STR("CookTime")) : nullptr;
        if ((fuse_ms >= 0) != carries_fuse || (carries_fuse &&
            (!fuse || !cook || fuse_ms < 0 || fuse_ms > max_throwable_fuse_ms)))
            return refuse("native_guest_flare_refused_fuse");
        ThrowableCall call{grenade_spawn_path};
        auto* equipped_property = field<Unreal::FObjectProperty>(context.pawn, STR("EquipedItem"));
        if (!call.valid() || !equipped_property) return refuse("native_guest_flare_refused_schema");
        const auto slot = inventory.equipment_index;
        auto* previous = object(actor, STR("ThrownNade"));
        const Unreal::FWeakObjectPtr original_receiver{actor};

        using Value = std::unique_ptr<void, PropertyDeleter>;
        auto* host_inventory = inventory.equipment->ContainerPtrToValuePtr<void>(context.stock);
        Value prior_host_inventory(inventory.equipment->AllocateAndInitializeValue(), {inventory.equipment});
        if (!prior_host_inventory) return refuse("native_guest_flare_refused_storage");
        inventory.equipment->CopyCompleteValue(prior_host_inventory.get(), host_inventory);

        ScopedThrowablePose launch;
        if (pose && !launch.apply(throwable_marker(context.pawn, toss), *pose))
            return refuse("native_guest_flare_refused_launch_pose");

        if (fuse)
        {
            const auto stock_fuse = fuse->GetPropertyValueInContainer(actor);
            const auto stock_cook = cook->GetPropertyValueInContainer(actor);
            const Unreal::FWeakObjectPtr equipped_before{actor};
            // SpawnNade uses FuseTime_Player - CookTime. The guest already ran
            // the stock countdown on its own equipped item.
            fuse->SetPropertyValueInContainer(actor, static_cast<float>(fuse_ms) / 1000.0f);
            cook->SetPropertyValueInContainer(actor, 0);
            call.invoke(actor, toss);
            if (auto* equipped_after = equipped_before.Get(); live(equipped_after))
            {
                fuse->SetPropertyValueInContainer(equipped_after, stock_fuse);
                cook->SetPropertyValueInContainer(equipped_after, stock_cook);
            }
        }
        else call.invoke(actor, toss);
        launch.restore();
        auto* spawned = object(original_receiver.Get(true), STR("ThrownNade"));
        Unreal::FScriptArrayHelper slots(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        auto* after = slot < slots.Num() ? slots.GetRawPtr(slot) : nullptr;
        const bool remaining = after && (before > 1
            ? inventory.identity(after) == context.guid && inventory.row_class(after) == context.weapon &&
                inventory.ammo->GetPropertyValueInContainer(after) == before - 1
            : !inventory.row_class(after) && inventory.identity(after) == Guid{});
        if (!ownership_current(context) || !remaining || !inventory.equipment->Identical(prior_host_inventory.get(), host_inventory) ||
            !authority(spawned) || spawned == previous || spawned->GetClassPrivate() != projectile_class ||
            static_cast<Unreal::AActor*>(spawned)->GetWorld() != context.world ||
            object(spawned, STR("Owner")) != context.pawn || object(spawned, STR("Instigator")) != context.pawn)
            return refuse("mutation_unverified_native_guest_flare_throw");
        if (fuse)
        {
            auto* applied_fuse = field<Unreal::FFloatProperty>(spawned, STR("FuseTime"));
            if (!applied_fuse || std::abs(applied_fuse->GetPropertyValueInContainer(spawned) - fuse_ms / 1000.0) > .001)
                return refuse("mutation_unverified_native_guest_flare_fuse");
        }
        if (before == 1) retire_empty_throwable(context.pawn, actor, equipped_property);
        return {true, "thrown", before, before - 1, fuse_ms,
            RC::to_utf8_string(context.weapon->GetPathName()), RC::to_utf8_string(spawned->GetPathName())};
    }

    int throw_flare(const Lua& lua)
    {
        const auto arguments = lua.get_stack_size();
        if (!env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") || !Unreal::IsInGameThreadRaw() ||
            (arguments != 4 && arguments != 5) || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_bool(4) || (arguments == 5 && !lua.is_integer(5)))
            return result(lua, false, "native_guest_flare_refused_scope");
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        const auto guid = lua.get_string();
        Context context{};
        if (pawn <= 0 || save <= 0 || !parse_guid(guid, context.guid) ||
            !resolve_owner(context, pawn, save).empty() || !ready_pawn(context))
            return result(lua, false, "native_guest_flare_refused_owner");
        const bool toss = lua.get_bool();
        const auto fuse_ms = arguments == 5 ? lua.get_integer() : -1;
        if ((arguments == 5 && fuse_ms < 0) || fuse_ms > max_throwable_fuse_ms)
            return result(lua, false, "native_guest_flare_refused_fuse");
        const auto thrown = spawn_detached_throwable(context, guid, {}, 0, toss, static_cast<int>(fuse_ms));
        if (!thrown.accepted) return result(lua, false, thrown.status);
        result(lua, true, thrown.status);
        lua.set_integer(thrown.before);
        lua.set_integer(thrown.after);
        lua.set_string(thrown.item_class);
        lua.set_string(thrown.projectile);
        if (thrown.fuse_ms >= 0)
        {
            lua.set_integer(thrown.fuse_ms);
            return 7;
        }
        return 6;
    }

    auto select_equipment(Context& context) -> silverfish::native_guest_item::DetachedEquipmentSelection
    {
        using Selection = silverfish::native_guest_item::DetachedEquipmentSelection;
        const auto refuse = [](std::string_view reason) { return Selection{false, reason}; };
        if (!ready_pawn(context) ||
            std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return refuse("native_guest_selection_refused_owner");
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item ||
            inventory.equipment_index < 0 || inventory.equipment_index >= quick_slots)
            return refuse("native_guest_selection_refused_slot");
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        auto* base = find<Unreal::UClass>(equipment_base_path);
        auto* defaults = live(type) && base && type != base && type->IsChildOf(base) ? type->GetClassDefaultObject().Get() : nullptr;
        if (!defaults || defaults->GetClassPrivate() != type ||
            !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !supported_stack_equipment(type, defaults))
            return refuse("native_guest_selection_refused_equipment");
        context.weapon = type;
        const auto loaded = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        const auto verifies = [&](const Inventory& selected) {
            auto* actor = equipped(context, selected);
            auto* ammo = field<Unreal::FIntProperty>(actor, STR("Ammo"));
            return ammo && ammo->GetPropertyValueInContainer(actor) == loaded &&
                selected.ammo->GetPropertyValueInContainer(selected.item) == loaded;
        };
        const auto selection = [&](const Inventory& selected) {
            Selection result{true, "equipped", {}, loaded};
            result.actor = equipped(context, selected);
            if (const auto* profile = stock_firearm(context.weapon))
            {
                result.kind = profile->kind;
                if (auto* ammo = mounted_ammo(result.actor))
                    result.ammo_class = RC::to_utf8_string(ammo->GetPathName());
            }
            return result;
        };
        if (verifies(inventory)) return selection(inventory);

        EquipCall call;
        if (!call.valid(context.pawn)) return refuse("native_guest_selection_refused_schema");
        const auto previous = inventory.selected->GetPropertyValueInContainer(context.save);
        const auto target = inventory.equipment_index;
        if (auto* old = object(context.pawn, STR("EquipedItem")); live(old))
        {
            Unreal::FScriptArrayHelper equipment(
                inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
            if (previous == target || previous < 0 || previous >= equipment.Num() || !authority(old) ||
                object(old, STR("Owner")) != context.pawn || object(old, STR("Instigator")) != context.pawn ||
                inventory.row_class(equipment.GetRawPtr(previous)) != old->GetClassPrivate())
                return refuse("native_guest_selection_refused_previous");
        }
        call.invoke(context.pawn, target);
        Inventory after;
        if (!ownership_current(context) || !locate(context, after).empty() || after.equipment_index != target ||
            !verifies(after)) return refuse("mutation_unverified_guest_equipment_selection");
        return selection(after);
    }

    int select_stock_equipment(const Lua& lua)
    {
        Context context;
        if (!resolve(lua, context, nullptr).empty()) return result(lua, false, "native_guest_selection_refused_owner");
        const auto selected = select_equipment(context);
        return selected.accepted ? proof(lua, true, selected.status, selected.rounds, selected.rounds)
                                 : result(lua, false, selected.status);
    }

    struct LocalSelection
    {
        Unreal::FWeakObjectPtr pawn, save, actor;
        Guid guid{};
        std::uint64_t sequence{};
    };
    LocalSelection local_selection;
    std::uint64_t selection_sequence{};

    int read_local_selection(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1)) return 0;
        const auto address = lua.get_integer();
        auto* pawn = address > 0 ? silverfish::native_interaction_input::current_guest_pawn(address) : nullptr;
        const auto selected = silverfish::native_guest_item::observe_local_equipment_selection(pawn, object(pawn, STR("Save")));
        if (!selected) return 0;
        lua.set_integer(selected->sequence);
        lua.set_string(selected->guid);
        return 2;
    }

    bool local_inventory_current(const Context& context)
    {
        return context.pawn && context.save && context.world &&
            silverfish::native_interaction_input::current_guest_pawn(
                reinterpret_cast<std::uintptr_t>(context.pawn)) == context.pawn &&
            object(context.pawn, STR("Save")) == context.save &&
            static_cast<Unreal::AActor*>(context.pawn)->GetWorld() == context.world &&
            object(context.world, STR("OwningGameInstance")) == context.instance &&
            object(context.instance, STR("SaveSlot_Ref")) == context.save;
    }

    bool bind_local_inventory(Context& context, std::int64_t pawn, std::int64_t save, bool require_ready = true)
    {
        if (!Unreal::IsInGameThreadRaw() || pawn <= 0 || save <= 0) return false;
        context.pawn = silverfish::native_interaction_input::current_guest_pawn(static_cast<std::uintptr_t>(pawn));
        if (!live(context.pawn) || context.pawn->GetClassPrivate() != find<Unreal::UClass>(pawn_path)) return false;
        context.save = object(context.pawn, STR("Save"));
        if (!live(context.save) || context.save->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
            reinterpret_cast<std::uintptr_t>(context.save) != static_cast<std::uintptr_t>(save)) return false;
        context.world = static_cast<Unreal::AActor*>(context.pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        return local_inventory_current(context) && (!require_ready || ready_pawn(context));
    }

    template <bool local>
    bool inventory_current(const Context& context)
    {
        if constexpr (local) return local_inventory_current(context);
        return ownership_current(context);
    }

    constexpr std::size_t max_inventory_item_text = 8192;

    std::string inventory_item_text(const Context& context, const Inventory& inventory, const void* row)
    {
        Unreal::FString text;
        inventory.type->ExportTextItem_Direct(text, row, nullptr, context.save, Unreal::PPF_Delimited);
        if (text.Len() <= 0 || static_cast<std::size_t>(text.Len()) > max_inventory_item_text) return {};
        auto encoded = RC::to_utf8_string(*text);
        if (encoded.size() > max_inventory_item_text || encoded.find_first_of("\t\r\n") != std::string::npos) return {};
        return encoded;
    }

    constexpr int max_bootstrap_equipment = 64;
    constexpr std::array<std::string_view, 4> bootstrap_stores{"backpack", "equipment", "armor", "helmet"};
    constexpr std::size_t max_bootstrap_character_text = 8192;
    constexpr std::string_view bootstrap_character_prefix = "character-profile\t";
    constexpr std::string_view bootstrap_character_hex = "0123456789ABCDEF";
    struct BootstrappedInventory
    {
        Unreal::FWeakObjectPtr save;
        bool character{};
    };
    thread_local BootstrappedInventory bootstrapped_inventory;

    Unreal::FStructProperty* bootstrap_character_property(Unreal::UObject* save)
    {
        auto* type = find<Unreal::UScriptStruct>(character_path);
        auto* property = field<Unreal::FStructProperty>(save, STR("Character"));
        return type && property && property->GetStruct().Get() == type &&
            property->GetSize() == type->GetStructureSize() ? property : nullptr;
    }

    std::string bootstrap_character_text(Unreal::UObject* save, Unreal::FStructProperty* property, const void* value)
    {
        Unreal::FString decoded;
        property->ExportTextItem_Direct(decoded, value, nullptr, save, Unreal::PPF_Delimited);
        if (decoded.Len() < 2 || static_cast<std::size_t>(decoded.Len()) > max_bootstrap_character_text) return {};
        const std::wstring_view text{*decoded, static_cast<std::size_t>(decoded.Len())};
        if (!text.starts_with(L'(') || !text.ends_with(L')') || text.find(L'\0') != text.npos) return {};
        auto encoded = RC::to_utf8_string(text);
        return encoded.size() <= max_bootstrap_character_text ? std::move(encoded) : std::string{};
    }

    std::string bootstrap_character_record(Unreal::UObject* save)
    {
        auto* property = bootstrap_character_property(save);
        if (!property) return {};
        const auto text = bootstrap_character_text(save, property, property->ContainerPtrToValuePtr<void>(save));
        if (text.empty()) return {};
        std::string record{bootstrap_character_prefix};
        record.append("1\t");
        record.reserve(record.size() + 2 * text.size() + 1);
        for (const unsigned char byte : text)
        {
            record.push_back(bootstrap_character_hex[byte >> 4]);
            record.push_back(bootstrap_character_hex[byte & 15]);
        }
        record.push_back('\n');
        return record;
    }

    bool import_bootstrap_character(Unreal::UObject* save, Unreal::FStructProperty* property, void* value,
        std::string_view encoded)
    {
        if (encoded.size() < 4 || encoded.size() % 2 || encoded.size() > 2 * max_bootstrap_character_text) return false;
        std::string decoded;
        decoded.reserve(encoded.size() / 2);
        for (std::size_t index = 0; index < encoded.size(); index += 2)
        {
            const auto high = bootstrap_character_hex.find(encoded[index]);
            const auto low = bootstrap_character_hex.find(encoded[index + 1]);
            if (high == encoded.npos || low == encoded.npos || (high == 0 && low == 0)) return false;
            decoded.push_back(static_cast<char>((high << 4) | low));
        }
        if (!decoded.starts_with('(') || !decoded.ends_with(')')) return false;
        const auto text = RC::to_wstring(decoded);
        const auto* tail = property->ImportText_Direct(text.c_str(), value, save, Unreal::PPF_Delimited, nullptr);
        return tail == text.data() + text.size() && bootstrap_character_text(save, property, value) == decoded;
    }

    bool inventory_row_text(std::string_view text)
    {
        return text.size() <= max_inventory_item_text && text.starts_with('(') && text.ends_with(')') &&
            std::ranges::none_of(text, [](unsigned char value) { return value < ' ' || value == 127; });
    }

    template <std::size_t count>
    bool inventory_fields(std::string_view line, std::array<std::string_view, count>& fields, char delimiter = '\t')
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto separator = line.find(delimiter);
            if ((separator == line.npos) != (index == count - 1)) return false;
            fields[index] = line.substr(0, separator);
            if (fields[index].empty()) return false;
            if (separator != line.npos) line.remove_prefix(separator + 1);
        }
        return true;
    }

    bool inventory_integer(std::string_view text, auto& value)
    {
        const auto* end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    constexpr std::size_t max_container_report = 31'600;
    constexpr std::size_t max_container_results = 8;
    constexpr std::size_t max_container_row_text = 1800;

    struct ContainerResultRow
    {
        Guid guid{};
        std::string_view item_class;
        std::optional<int> before;
        int after{};
        std::string text;
    };

    struct ContainerReport
    {
        Guid source{};
        std::string_view source_class;
        int source_before{};
        std::vector<ContainerResultRow> results;
    };

    std::string decode_container_row(std::string_view encoded, std::size_t text_limit = max_container_row_text)
    {
        if (encoded.empty() || encoded.size() % 2 || encoded.size() > text_limit * 2) return {};
        std::string text;
        text.reserve(encoded.size() / 2);
        for (std::size_t index = 0; index < encoded.size(); index += 2)
        {
            const auto high = bootstrap_character_hex.find(encoded[index]);
            const auto low = bootstrap_character_hex.find(encoded[index + 1]);
            if (high == encoded.npos || low == encoded.npos) return {};
            text.push_back(static_cast<char>((high << 4) | low));
        }
        return inventory_row_text(text) ? std::move(text) : std::string{};
    }

    std::optional<ContainerReport> parse_container_report(std::string_view body)
    {
        if (body.size() > max_container_report) return {};
        std::array<std::string_view, 5> fields;
        ContainerReport report;
        if (!inventory_fields(body, fields, '|') || fields[0] != "kit" || !parse_guid(fields[1], report.source) ||
            !silverfish::content_paths::item_class(fields[2], 512) ||
            !inventory_integer(fields[3], report.source_before) || report.source_before < -1 || report.source_before > 1)
            return {};
        report.source_class = fields[2];
        auto rows = fields[4];
        for (;;)
        {
            const auto separator = rows.find(';');
            std::array<std::string_view, 5> fields;
            ContainerResultRow row;
            if (report.results.size() == max_container_results || !inventory_fields(rows.substr(0, separator), fields, ',') ||
                !parse_guid(fields[0], row.guid) || row.guid == report.source ||
                std::ranges::find(report.results, row.guid, &ContainerResultRow::guid) != report.results.end() ||
                !silverfish::content_paths::item_class(fields[1], 512) ||
                !inventory_integer(fields[3], row.after) || row.after < -1) return {};
            if (fields[2] != "-")
            {
                int before{};
                if (!inventory_integer(fields[2], before) || before < 0 || before >= row.after) return {};
                row.before = before;
            }
            row.item_class = fields[1];
            row.text = decode_container_row(fields[4]);
            if (row.text.empty()) return {};
            report.results.push_back(std::move(row));
            if (separator == rows.npos) return report;
            rows.remove_prefix(separator + 1);
        }
    }

    Unreal::UClass* load_inventory_class(std::string_view name, Unreal::UClass* base)
    {
        if (!base || !silverfish::content_paths::item_class(name, 512)) return nullptr;
        const auto path = RC::to_wstring(name);
        auto* type = find<Unreal::UClass>(path.c_str());
        if (!type)
        {
            auto* object = Unreal::UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer;
            auto* registry_type = find<Unreal::UClass>(STR("/Script/AssetRegistry.AssetRegistryImpl"));
            auto* default_registry = find<Unreal::UObject>(STR("/Script/AssetRegistry.Default__AssetRegistryImpl"));
            constexpr auto destroying = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
            if (!object || !registry_type || object->GetClassPrivate() != registry_type ||
                (!live(object) && !(object == default_registry && !object->IsUnreachable() &&
                    object->HasAnyFlags(Unreal::RF_ClassDefaultObject) && !object->HasAnyFlags(destroying)))) return nullptr;
            auto* registry = static_cast<Unreal::UAssetRegistry*>(object);
            auto asset = registry->GetAssetByObjectPath(Unreal::FName{path.c_str(), Unreal::FNAME_Add});
            if (asset.PackageName().IsNone())
            {
                const auto blueprint = path.substr(0, path.size() - 2);
                asset = registry->GetAssetByObjectPath(Unreal::FName{blueprint.c_str(), Unreal::FNAME_Add});
            }
            if (asset.PackageName().IsNone()) return nullptr;
            Unreal::UAssetRegistryHelpers::GetAsset(asset);
            type = find<Unreal::UClass>(path.c_str());
        }
        return live(type) && type != base && type->IsChildOf(base) && type->GetPathName() == path ? type : nullptr;
    }

    bool import_bootstrap_row(const Context& context, const Inventory& inventory,
        void* row, const Guid& guid, Unreal::UClass* type, std::string_view encoded)
    {
        if (!inventory_row_text(encoded)) return false;
        auto* row_type = inventory.type->GetStruct().Get();
        auto* payload = field<Unreal::FStructProperty>(row_type, payload_name);
        auto* weight = field<Unreal::FDoubleProperty>(row_type, weight_name);
        if (!payload || !weight ||
            payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct"))) return false;
        std::wstring text;
        try
        {
            text = RC::to_wstring(encoded);
        }
        catch (const std::exception&)
        {
            return false;
        }
        const auto* tail = inventory.type->ImportText_Direct(text.c_str(), row, context.save, Unreal::PPF_Delimited, nullptr);
        const auto mass = weight->GetPropertyValueInContainer(row);
        return tail == text.data() + text.size() && inventory.row_class(row) == type && inventory.identity(row) == guid &&
            std::isfinite(mass) && mass >= 0 && inventory.ammo->GetPropertyValueInContainer(row) >= -1 &&
            inventory_item_text(context, inventory, row) == encoded;
    }

    bool bind_hydrated_inventory_owner(Context& context, Unreal::UObject* pawn, Unreal::UObject* save)
    {
        if (!silverfish::native_guest_item::inventory_bootstrap_ready(save) || !live(pawn) ||
            pawn->GetClassPrivate() != find<Unreal::UClass>(pawn_path) || !live(save) || object(pawn, STR("Save")) != save)
            return false;
        context.pawn = pawn;
        context.save = save;
        context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
        context.instance = object(context.world, STR("OwningGameInstance"));
        namespace session = silverfish::session_observation;
        const auto map = session::world_package(context.world);
        const auto snapshot = session::observe(context.world, session::Seat::guest, map, false);
        const auto visit = snapshot ? silverfish::native_guest_join::ordinary_visit(*snapshot) : std::nullopt;
        if (!visit || visit->save != save || snapshot->pawns.front().actor != pawn ||
            object(context.instance, STR("SaveSlot_Ref")) != save) return false;
        context.controller = snapshot->controller;
        context.connection = snapshot->server_connection;
        return true;
    }

    template <bool local>
    int export_inventory_item(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3))
            return result(lua, false, "native_inventory_export_refused_arguments");
        Context context;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (pawn <= 0 || save <= 0 || !parse_guid(lua.get_string(), context.guid))
            return result(lua, false, "native_inventory_export_refused_arguments");
        if constexpr (local)
        {
            if (!bind_local_inventory(context, pawn, save, false))
                return result(lua, false, "native_inventory_export_refused_owner");
        }
        else if (!resolve_owner(context, pawn, save).empty())
            return result(lua, false, "native_inventory_export_refused_owner");

        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || !live(inventory.row_class(inventory.item)))
            return result(lua, false, "native_inventory_export_refused_row");
        const auto text = inventory_item_text(context, inventory, inventory.item);
        if (text.empty()) return result(lua, false, "native_inventory_export_refused_serialization");
        return result(lua, true, text);
    }

    struct InventoryGrant
    {
        std::uint64_t sequence{};
        Guid guid{};
        std::string item_class;
        std::string text;
    };

    struct LocalGrantScope
    {
        Unreal::FWeakObjectPtr pawn, save;
        std::array<Unreal::UFunction*, 2> functions{};
        std::map<Guid, std::pair<Unreal::UObject*, int>> before;
        std::deque<InventoryGrant> pending;
        std::set<Guid> granted;
        unsigned depth{};
    };

    LocalGrantScope grant_scope;
    struct StackGrantReceipt
    {
        Unreal::FWeakObjectPtr save;
        Guid guid;
        std::string item_class;
        int units;
    };
    std::map<Guid, StackGrantReceipt> stack_grant_receipts;
    std::uint64_t grant_sequence{};
    std::array grant_hooks{
        Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID, Hook::ERROR_ID};
    constexpr std::size_t max_pending_grants = 64;

    bool grant_function(Unreal::UFunction* function)
    {
        return function && (function == grant_scope.functions[0] || function == grant_scope.functions[1]);
    }

    bool bind_grant_inventory(Context& context, Inventory& inventory)
    {
        return bind_local_inventory(context, reinterpret_cast<std::intptr_t>(grant_scope.pawn.Get()),
            reinterpret_cast<std::intptr_t>(grant_scope.save.Get()), false) && bind_inventory(context, inventory).empty();
    }

    void begin_grant(Unreal::UFunction* function)
    {
        if (!Unreal::IsInGameThreadRaw() || !grant_function(function)) return;
        if (grant_scope.depth++ != 0) return;
        grant_scope.before.clear();
        Context context;
        Inventory inventory;
        if (!bind_grant_inventory(context, inventory)) return;
        const auto remember = [&](const void* row) {
            if (auto* type = inventory.row_class(row))
                grant_scope.before.try_emplace(inventory.identity(row), type, inventory.ammo->GetPropertyValueInContainer(row));
        };
        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(context.save));
            if (rows.Num() > max_inventory)
            {
                grant_scope.before.clear();
                return;
            }
            for (int index = 0; index < rows.Num(); ++index) remember(rows.GetRawPtr(index));
        }
        for (auto* property : {inventory.helmet, inventory.armor})
            remember(property->ContainerPtrToValuePtr<void>(context.save));
        // Count zero is a valid initial backpack. An empty GUID marks a qualified capture.
        grant_scope.before.try_emplace(Guid{});
    }

    void finish_grant(Unreal::UFunction* function)
    {
        if (!Unreal::IsInGameThreadRaw() || !grant_function(function) ||
            grant_scope.depth == 0 || --grant_scope.depth != 0) return;
        auto before = std::exchange(grant_scope.before, {});
        Context context;
        Inventory inventory;
        if (!before.contains(Guid{}) || !bind_grant_inventory(context, inventory)) return;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        if (rows.Num() > max_inventory) return;
        for (int index = 0; index < rows.Num() && grant_scope.pending.size() < max_pending_grants; ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            const auto guid = inventory.identity(row);
            auto* type = inventory.row_class(row);
            if (!live(type) || guid == Guid{}) continue;
            std::string encoded;
            if (const auto old = before.find(guid); old != before.end())
            {
                const auto [old_type, old_count] = old->second;
                const int count = inventory.ammo->GetPropertyValueInContainer(row);
                auto* item = Unreal::Cast<Unreal::UClass>(type);
                if (old_type != type || old_count < 1 || count <= old_count ||
                    !item || !boolean(item->GetClassDefaultObject().Get(), STR("Stacks"), true)) continue;
                encoded = std::format("stack:{}", count - old_count);
            }
            else
            {
                encoded = inventory_item_text(context, inventory, row);
            }
            if (!encoded.empty())
                grant_scope.pending.push_back({++grant_sequence, guid, RC::to_utf8_string(type->GetPathName()), std::move(encoded)});
        }
    }

    void remove_grant_hooks()
    {
        grant_scope = {};
        for (auto& callback : grant_hooks)
        {
            if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
            callback = Hook::ERROR_ID;
        }
    }

    bool install_grant_hooks()
    {
        if (grant_hooks.front() != Hook::ERROR_ID) return true;
        constexpr auto owner = STR("SilverfishCoopNative");
        constexpr auto pre = [](HoldHook&, Unreal::UObject*, Unreal::FFrame& frame, void*) { begin_grant(frame.Node()); };
        constexpr auto post = [](HoldHook&, Unreal::UObject*, Unreal::FFrame& frame, void*) { finish_grant(frame.Node()); };
        grant_hooks[0] = Hook::RegisterProcessLocalScriptFunctionPreCallback(pre, {false, false, owner, STR("Capture stock gear grant input")});
        grant_hooks[1] = Hook::RegisterProcessLocalScriptFunctionPostCallback(post, {false, false, owner, STR("Read stock gear grants")});
        grant_hooks[2] = Hook::RegisterProcessInternalPreCallback(pre, {false, false, owner, STR("Capture reflected gear grant input")});
        grant_hooks[3] = Hook::RegisterProcessInternalPostCallback(post, {false, false, owner, STR("Read reflected gear grants")});
        grant_hooks[4] = Hook::RegisterProcessEventPreCallback(
            [](HoldHook&, Unreal::UObject*, Unreal::UFunction* fn, void*) { begin_grant(fn); },
            {false, false, owner, STR("Capture direct stock gear grants")});
        grant_hooks[5] = Hook::RegisterProcessEventPostCallback(
            [](HoldHook&, Unreal::UObject*, Unreal::UFunction* fn, void*) { finish_grant(fn); },
            {false, false, owner, STR("Read direct stock gear grants")});
        if (std::ranges::find(grant_hooks, Hook::ERROR_ID) == grant_hooks.end()) return true;
        remove_grant_hooks();
        return false;
    }

    int arm_inventory_grants(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2)) return 0;
        Context context;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (!bind_local_inventory(context, pawn, save, false) || !install_grant_hooks()) return 0;
        if (grant_scope.save.Get() != context.save) grant_scope = {};
        grant_scope.save = context.save;
        grant_scope.pawn = context.pawn;
        if (!grant_scope.functions[0])
            grant_scope.functions[0] = find<Unreal::UFunction>(STR("/Game/Classes/GUI/Menu_Cheats_Widget.Menu_Cheats_Widget_C:GiveGear"));
        if (!grant_scope.functions[1])
            grant_scope.functions[1] = find<Unreal::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:SpawnItemForPlayer"));
        if (grant_scope.pending.empty()) return 0;
        lua.set_integer(grant_scope.pending.front().sequence);
        return 1;
    }

    int read_inventory_grant(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            grant_scope.pending.empty() || lua.get_integer() != grant_scope.pending.front().sequence) return 0;
        const auto& grant = grant_scope.pending.front();
        const auto& guid = grant.guid;
        lua.set_string(std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]));
        lua.set_string(grant.item_class);
        lua.set_string(grant.text);
        return 3;
    }

    int acknowledge_inventory_grant(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_bool(2) ||
            grant_scope.pending.empty() || lua.get_integer() != grant_scope.pending.front().sequence)
            return result(lua, false, "native_inventory_grant_ack_refused");
        if (lua.get_bool()) grant_scope.granted.insert(grant_scope.pending.front().guid);
        grant_scope.pending.pop_front();
        return result(lua, true, "native inventory grant acknowledged");
    }

    int preserve_inventory_grant_payloads(const Lua& lua)
    {
        constexpr std::string_view refused = "native_inventory_grant_projection_unavailable";
        if (grant_scope.granted.empty()) return result(lua, true, "no local grant payloads");
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 3 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3)) return result(lua, false, refused);
        Context source;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        const auto path = lua.get_string();
        if (!bind_local_inventory(source, pawn, save, false) || grant_scope.save.Get() != source.save ||
            !path.starts_with("/Engine/Transient.") || path.size() > 256) return result(lua, false, refused);
        Context view = source;
        view.save = find<Unreal::UObject>(RC::to_wstring(path).c_str());
        if (!live(view.save) || view.save == source.save || view.save->GetClassPrivate() != source.save->GetClassPrivate())
            return result(lua, false, refused);
        Inventory actual, staged;
        if (!bind_inventory(source, actual).empty() || !bind_inventory(view, staged).empty() || actual.type != staged.type)
            return result(lua, false, refused);
        auto* payload = field<Unreal::FStructProperty>(actual.type->GetStruct().Get(), payload_name);
        if (!payload || payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, refused);
        const auto index = [](const Context& context, const Inventory& inventory) {
            std::map<Guid, void*> rows;
            for (auto* property : {inventory.backpack, inventory.equipment})
            {
                Unreal::FScriptArrayHelper values(property, property->ContainerPtrToValuePtr<void>(context.save));
                for (int position = 0; position < values.Num(); ++position)
                {
                    auto* row = values.GetRawPtr(position);
                    const auto guid = inventory.identity(row);
                    if (grant_scope.granted.contains(guid)) rows.emplace(guid, row);
                }
            }
            for (auto* property : {inventory.helmet, inventory.armor})
            {
                auto* row = property->ContainerPtrToValuePtr<void>(context.save);
                const auto guid = inventory.identity(row);
                if (grant_scope.granted.contains(guid)) rows.emplace(guid, row);
            }
            return rows;
        };
        const auto previous = index(source, actual);
        const auto upcoming = index(view, staged);
        for (const auto& [guid, row] : upcoming)
        {
            const auto found = previous.find(guid);
            if (found == previous.end() || actual.row_class(found->second) != staged.row_class(row)) continue;
            payload->CopyCompleteValue(payload->ContainerPtrToValuePtr<void>(row),
                                        payload->ContainerPtrToValuePtr<void>(found->second));
        }
        std::erase_if(grant_scope.granted, [&](const Guid& guid) { return !upcoming.contains(guid); });
        return result(lua, true, "native grant payloads preserved");
    }

    int clear_inventory_grants(const Lua&)
    {
        if (Unreal::IsInGameThreadRaw())
        {
            remove_grant_hooks();
            stack_grant_receipts.clear();
        }
        return 0;
    }

    int restore_guest_view_pickup_payload(const Lua& lua)
    {
        constexpr std::string_view refused = "native_pickup_payload_recovery_unavailable";
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 5 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) || !lua.is_string(4) || !lua.is_string(5))
            return result(lua, false, refused);
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        const std::string path{lua.get_string()}, guid{lua.get_string()}, text{lua.get_string()};
        Context context;
        if (!bind_local_inventory(context, pawn, save, false) || grant_scope.save.Get() != context.save ||
            !path.starts_with("/Engine/Transient.") || path.size() > 256 || !parse_guid(guid, context.guid) ||
            text.empty() || text.size() > max_inventory_item_text || text.front() != '(' || text.back() != ')' ||
            !std::ranges::all_of(text, [](unsigned char c) { return 32 <= c && c <= 126; }))
            return result(lua, false, refused);
        auto* view = find<Unreal::UObject>(RC::to_wstring(path).c_str());
        if (!live(view) || view == context.save || view->GetClassPrivate() != context.save->GetClassPrivate())
            return result(lua, false, refused);
        context.save = view;
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || !live(inventory.row_class(inventory.item)))
            return result(lua, false, refused);
        auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        if (!payload || payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, refused);
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value row(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!row) return result(lua, false, refused);
        const auto source = RC::to_wstring(text);
        const auto* tail = inventory.type->ImportText_Direct(source.c_str(), row.get(), view, Unreal::PPF_Delimited, nullptr);
        if (tail != source.data() + source.size() || inventory.identity(row.get()) != context.guid ||
            inventory.row_class(row.get()) != inventory.row_class(inventory.item) ||
            inventory.ammo->GetPropertyValueInContainer(row.get()) != inventory.ammo->GetPropertyValueInContainer(inventory.item) ||
            inventory_item_text(context, inventory, row.get()) != text)
            return result(lua, false, refused);
        auto* from = payload->ContainerPtrToValuePtr<void>(row.get());
        auto* to = payload->ContainerPtrToValuePtr<void>(inventory.item);
        payload->CopyCompleteValue(to, from);
        if (!payload->Identical(to, from)) return result(lua, false, refused);
        grant_scope.granted.insert(context.guid);
        return result(lua, true, "exact pickup payload recovered");
    }

    int fixture_copy_stock_weapon_payload(const Lua& lua)
    {
        constexpr std::string_view refused = "fixture_typed_weapon_payload_unavailable";
        if (!env("SILVERFISH_COOP_HEADLESS") || !env("SILVERFISH_COOP_TITLE_FIXTURES") ||
            lua.get_stack_size() != 3 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3))
            return result(lua, false, refused);
        Context context;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (!parse_guid(lua.get_string(), context.guid) || !bind_local_inventory(context, pawn, save, false))
            return result(lua, false, refused);
        context.weapon = find<Unreal::UClass>(STR("/Game/Classes/Weapons/Wep_SMG_UBGL.Wep_SMG_UBGL_C"));
        Inventory inventory;
        if (!context.weapon || !locate(context, inventory).empty() || inventory.backpack_index < 0)
            return result(lua, false, refused);
        auto* defaults = context.weapon->GetClassDefaultObject().Get();
        auto* source = field<Unreal::FStructProperty>(defaults, STR("DataStruct"));
        auto* target = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        if (!weapon_data(source, defaults).data || !target || target->GetStruct().Get() != source->GetStruct().Get())
            return result(lua, false, refused);
        target->CopyCompleteValue(target->ContainerPtrToValuePtr<void>(inventory.item), source->ContainerPtrToValuePtr<void>(defaults));
        return result(lua, !!weapon_data(target, inventory.item).data, "stock weapon payload copied");
    }

    template <typename Current>
    std::string_view apply_inventory_addition(Context& context, std::string_view class_path, std::string_view reported,
                                              std::optional<int> before, const Current& current_owner, bool loadout_merge = false, bool world_drop = false)
    {
        if (!silverfish::content_paths::item_class(std::string_view{class_path}, 512) ||
            reported.empty() || reported.size() > max_inventory_item_text || reported.front() != '(' ||
            reported.back() != ')' || reported.find_first_of("\t\r\n") != std::string::npos ||
            reported.find('\0') != std::string::npos)
            return "native_inventory_grant_refused_encoding";
        if (!current_owner()) return "native_inventory_grant_refused_owner";

        Inventory inventory;
        auto* expected = find<Unreal::UClass>(RC::to_wstring(class_path).c_str());
        if (!bind_inventory(context, inventory).empty())
            return "native_inventory_grant_refused_guid";
        auto* base = inventory.item_class->GetMetaClass().Get();
        if (!live(expected) || !base || expected == base || !expected->IsChildOf(base))
            return "native_inventory_grant_refused_class";

        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value row(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!row) return "native_inventory_grant_refused_storage";
        std::wstring text;
        try
        {
            text = RC::to_wstring(reported);
        }
        catch (const std::exception&)
        {
            return "native_inventory_grant_refused_encoding";
        }
        const auto* tail = inventory.type->ImportText_Direct(text.c_str(), row.get(), context.save,
                                                             Unreal::PPF_Delimited, nullptr);
        auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        auto* weight = field<Unreal::FDoubleProperty>(inventory.type->GetStruct().Get(), weight_name);
        if (tail != text.data() + text.size() || inventory.row_class(row.get()) != expected ||
            inventory.identity(row.get()) != context.guid || !payload || !weight ||
            !std::isfinite(weight->GetPropertyValueInContainer(row.get())) ||
            inventory.ammo->GetPropertyValueInContainer(row.get()) < -1 ||
            payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")) ||
            inventory_item_text(context, inventory, row.get()) != reported)
            return "native_inventory_grant_refused_serialization";
        if (!current_owner()) return "native_inventory_grant_refused_owner";
        if (!locate(context, inventory, expected).empty()) return "native_inventory_grant_refused_guid";

        const auto same_payload = [&](const void* first, const void* second) {
            return payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        };
        const auto same_row = [&](const void* first, const void* second) {
            return inventory.type->Identical(first, second) && same_payload(first, second);
        };
        // A confirmed drop is a transfer of units. The detached copy may
        // still include rounds already loaded by the guest, or a stack the
        // guest spent entirely. Do not restore those rounds from the mirror.
        if (world_drop && before)
        {
            const auto after = inventory.ammo->GetPropertyValueInContainer(row.get());
            if (*before <= 0 || *before >= after ||
                !boolean(expected->GetClassDefaultObject().Get(), STR("Stacks"), true))
                return "native_inventory_grant_refused_stack";
            if (!inventory.item)
            {
                Value split(inventory.type->AllocateAndInitializeValue(), {inventory.type});
                if (!split || !silverfish::loot_escrow::calculate_stock_stack(context.pawn, inventory.type,
                        row.get(), split.get(), -*before) || !current_owner() ||
                    inventory.row_class(split.get()) != expected || !same_payload(split.get(), row.get()) ||
                    inventory.ammo->GetPropertyValueInContainer(split.get()) != after - *before)
                    return "native_inventory_grant_refused_stack";
                inventory.set_identity(split.get(), context.guid);
                row.swap(split);
                before.reset();
            }
        }
        const auto identical = [&](const void* target) { return same_row(row.get(), target); };
        if (before)
        {
            const auto after = inventory.ammo->GetPropertyValueInContainer(row.get());
            const bool stored = inventory.equipment_index >= 0 && inventory.equipment_index < quick_slots;
            if (!inventory.item || (inventory.backpack_index < 0 && !(loadout_merge && stored)) || *before <= 0 || *before >= after)
                return "native_inventory_grant_refused_stack";

            // The receipt carries the stock export, whose decimal weight can lose binary precision.
            const auto matches_receipt = [&](const void* target) {
                return identical(target) ||
                    (inventory.ammo->GetPropertyValueInContainer(target) == after && same_payload(row.get(), target) &&
                     inventory_item_text(context, inventory, target) == reported);
            };
            if (!matches_receipt(inventory.item))
            {
                const int local = inventory.ammo->GetPropertyValueInContainer(inventory.item);
                const auto delta = after - *before;
                if (local != *before && (!world_drop || local < 1 || local > std::numeric_limits<int>::max() - delta))
                    return "native_inventory_grant_refused_stack";
                Value previous(inventory.type->AllocateAndInitializeValue(), {inventory.type});
                Value calculated(inventory.type->AllocateAndInitializeValue(), {inventory.type});
                if (!previous || !calculated) return "native_inventory_grant_refused_storage";
                inventory.type->CopyCompleteValue(previous.get(), inventory.item);
                if (!silverfish::loot_escrow::calculate_stock_stack(context.pawn, inventory.type,
                        previous.get(), calculated.get(), delta) || !current_owner())
                    return "native_inventory_grant_refused_stack";
                if (world_drop ? inventory.identity(calculated.get()) != context.guid ||
                        inventory.row_class(calculated.get()) != expected || !same_payload(previous.get(), row.get()) ||
                        !same_payload(calculated.get(), previous.get()) ||
                        inventory.ammo->GetPropertyValueInContainer(calculated.get()) != local + delta
                    : !matches_receipt(calculated.get()))
                    return "native_inventory_grant_refused_stack";
                Inventory current;
                if (!locate(context, current, expected).empty() || current.backpack_index != inventory.backpack_index ||
                    current.equipment_index != inventory.equipment_index || !same_row(previous.get(), current.item))
                    return "native_inventory_grant_refused_stack";
                inventory.type->CopyCompleteValue(current.item, calculated.get());
                if (!same_row(calculated.get(), current.item))
                {
                    inventory.type->CopyCompleteValue(current.item, previous.get());
                    return "native_inventory_grant_refused_readback";
                }
            }
        }
        else if (inventory.item)
        {
            if (!identical(inventory.item)) return "native_inventory_grant_refused_guid";
        }
        else
        {
            auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.save);
            Unreal::FScriptArrayHelper current(inventory.backpack, bag);
            if (current.Num() >= max_inventory || !current_owner())
                return "native_inventory_grant_refused_backpack";
            const auto position = current.AddValue();
            inventory.type->CopyCompleteValue(current.GetRawPtr(position), row.get());
            if (!current_owner() || !identical(current.GetRawPtr(position)))
            {
                current.RemoveValues(position, 1);
                return "native_inventory_grant_refused_readback";
            }
        }
        return before ? "merged" : inventory.item ? "present" : "added";
    }

    bool inventory_addition_succeeded(std::string_view outcome)
    {
        return outcome == "added" || outcome == "present" || outcome == "merged";
    }

    template <bool local = false>
    int import_inventory_addition(const Lua& lua)
    {
        const auto argc = lua.get_stack_size();
        if (!Unreal::IsInGameThreadRaw() || (argc != 5 && (!local || argc != 6)) ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_string(4) || !lua.is_string(5) || (argc == 6 && !lua.is_integer(6)))
            return result(lua, false, "native_inventory_grant_refused_arguments");
        Context context;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (pawn <= 0 || save <= 0 || !parse_guid(lua.get_string(), context.guid))
            return result(lua, false, "native_inventory_grant_refused_arguments");
        const std::string class_path{lua.get_string()}, reported{lua.get_string()};
        std::optional<int> before;
        if (argc == 6)
        {
            const auto count = lua.get_integer();
            if (count <= 0 || count > (std::numeric_limits<int>::max)())
                return result(lua, false, "native_inventory_grant_refused_stack");
            before = static_cast<int>(count);
        }
        if constexpr (local)
        {
            if (!bind_local_inventory(context, pawn, save, false) || grant_scope.save.Get() != context.save ||
                !grant_scope.pending.empty())
                return result(lua, false, "native_inventory_grant_refused_owner");
        }
        else if (!resolve_owner(context, pawn, save).empty())
            return result(lua, false, "native_inventory_grant_refused_owner");
        const auto outcome = apply_inventory_addition(context, class_path, reported, before, [&] {
            return inventory_current<local>(context);
        });
        const bool accepted = inventory_addition_succeeded(outcome);
        if constexpr (local)
            if (accepted) grant_scope.granted.insert(context.guid);
        return result(lua, accepted, outcome);
    }

    int increase_inventory_stack(const Lua& lua)
    {
        if (!Unreal::IsInGameThreadRaw() || lua.get_stack_size() != 6 ||
            !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_string(4) || !lua.is_integer(5) || !lua.is_string(6))
            return result(lua, false, "native_inventory_grant_refused_arguments");
        Context context;
        Guid operation;
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (pawn <= 0 || save <= 0 || !parse_guid(lua.get_string(), context.guid))
            return result(lua, false, "native_inventory_grant_refused_arguments");
        const std::string class_path(lua.get_string());
        const auto units = lua.get_integer();
        if (units < 1 || units > INT32_MAX || !parse_guid(lua.get_string(), operation))
            return result(lua, false, "native_inventory_grant_refused_arguments");
        if (!silverfish::content_paths::item_class(std::string_view{class_path}, 512))
            return result(lua, false, "native_inventory_grant_refused_class");
        if (!resolve_owner(context, pawn, save).empty())
            return result(lua, false, "native_inventory_grant_refused_owner");
        if (const auto earlier = stack_grant_receipts.find(operation); earlier != stack_grant_receipts.end())
        {
            const auto& receipt = earlier->second;
            if (receipt.save.Get() != context.save || receipt.guid != context.guid ||
                receipt.item_class != class_path || receipt.units != units)
                return result(lua, false, "native_inventory_grant_refused_guid");
            return result(lua, true, "increased");
        }

        auto* item = find<Unreal::UClass>(RC::to_wstring(class_path).c_str());
        if (!live(item) || !boolean(item->GetClassDefaultObject().Get(), STR("Stacks"), true))
            return result(lua, false, "native_inventory_grant_refused_class");
        Inventory inventory;
        if (!locate(context, inventory, item).empty() || inventory.backpack_index < 0)
            return result(lua, false, "native_inventory_grant_refused_stack");
        const auto count = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        if (count < 1 || count > INT32_MAX - units)
            return result(lua, false, "native_inventory_grant_refused_stack");
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value previous(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        Value changed(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!previous || !changed) return result(lua, false, "native_inventory_grant_refused_storage");
        inventory.type->CopyCompleteValue(previous.get(), inventory.item);
        auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        auto* weight = field<Unreal::FDoubleProperty>(inventory.type->GetStruct().Get(), weight_name);
        auto* price = field<Unreal::FIntProperty>(inventory.type->GetStruct().Get(), value_name);
        const auto same_payload = [&](const void* first, const void* second) {
            return payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        };
        if (!payload || !weight || !price || !silverfish::loot_escrow::calculate_stock_stack(
                context.pawn, inventory.type, previous.get(), changed.get(), static_cast<int>(units)))
            return result(lua, false, "native_inventory_grant_stack_calculation_unavailable");
        const auto mass = weight->GetPropertyValueInContainer(changed.get());
        if (inventory.row_class(changed.get()) != item || inventory.identity(changed.get()) != context.guid ||
            inventory.ammo->GetPropertyValueInContainer(changed.get()) != count + units ||
            !std::isfinite(mass) || mass < 0 || price->GetPropertyValueInContainer(changed.get()) < 0 ||
            !same_payload(previous.get(), changed.get()))
            return result(lua, false, "native_inventory_grant_refused_stack");
        Inventory current;
        if (!ownership_current(context) || !locate(context, current, item).empty() || current.backpack_index < 0 ||
            !inventory.type->Identical(previous.get(), current.item) || !same_payload(previous.get(), current.item))
            return result(lua, false, "native_inventory_grant_refused_owner");
        // Keep the receipt in the active campaign even if bridge readback must be retried.
        const auto receipt = stack_grant_receipts.emplace(operation,
            StackGrantReceipt{context.save, context.guid, class_path, static_cast<int>(units)}).first;
        inventory.type->CopyCompleteValue(current.item, changed.get());
        if (!inventory.type->Identical(changed.get(), current.item) || !same_payload(changed.get(), current.item))
        {
            inventory.type->CopyCompleteValue(current.item, previous.get());
            stack_grant_receipts.erase(receipt);
            return result(lua, false, "native_inventory_grant_refused_readback");
        }
        return result(lua, true, "increased");
    }

    template <bool local>
    int store_stock_equipment(const Lua& lua)
    {
        Context context;
        int requested_slot = -1;
        bool reported = false;
        if constexpr (local)
        {
            const auto count = lua.get_stack_size();
            if (count < 3 || count > 4 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
                (count == 4 && !lua.is_integer(4))) return result(lua, false, "native_inventory_equip_refused_owner");
            const auto pawn = lua.get_integer();
            const auto save = lua.get_integer();
            if (!parse_guid(lua.get_string(), context.guid) || !bind_local_inventory(context, pawn, save))
                return result(lua, false, "native_inventory_equip_refused_owner");
            const auto slot = count == 4 ? lua.get_integer() : -1;
            if (slot < -1 || slot >= quick_slots) return result(lua, false, "native_inventory_equip_refused_slot");
            requested_slot = static_cast<int>(slot);
        }
        else
        {
            reported = lua.get_stack_size() == 5 && lua.is_bool(5) && lua.get_bool(5);
            if (!resolve(lua, context, nullptr, nullptr, nullptr, false, &requested_slot).empty())
                return result(lua, false, "native_inventory_equip_refused_owner");
        }

        // The stock menu already applied a reported layout on the owning PC.
        // Keep the fence for an active native weapon mutation separate from the pawn's animation flags.
        if ((!reported && !ready_pawn(context)) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return result(lua, false, "native_inventory_equip_refused_owner");
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || inventory.backpack_index < 0)
            return result(lua, false, "native_inventory_equip_refused_source");
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        auto* base = inventory.item_class->GetMetaClass().Get();
        auto* defaults = live(type) && base && type != base && type->IsChildOf(base) ? type->GetClassDefaultObject().Get() : nullptr;
        auto* item_type = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
        auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        const bool stock_landmine = defaults && type == find<Unreal::UClass>(landmine_path) &&
            boolean(defaults, STR("Stacks"), true) && boolean(defaults, STR("Armed"), false);
        if (!defaults || !item_type || (!stock_landmine && !supported_stack_equipment(type, defaults)) || !payload ||
            payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, "native_inventory_equip_refused_item");

        auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.save);
        auto* equipped = inventory.equipment->ContainerPtrToValuePtr<void>(context.save);
        Unreal::FScriptArrayHelper equipment(inventory.equipment, equipped);
        if (equipment.Num() < quick_slots || equipment.Num() > max_inventory)
            return result(lua, false, "native_inventory_equip_refused_layout");
        const auto selected = inventory.selected->GetPropertyValueInContainer(context.save);
        const auto item_kind = item_type->GetPropertyValueInContainer(defaults);
        int target = -1;
        int occupied = -1;
        for (int index = 0; index < quick_slots; ++index)
        {
            if ((requested_slot >= 0 && index != requested_slot) ||
                !accepts_stock_quick_slot(index, type, item_kind)) continue;
            const auto* row = equipment.GetRawPtr(index);
            const auto id = inventory.identity(row);
            auto* current_class = inventory.row_class(row);
            const bool empty = !current_class && id == Guid{};
            // A fresh character can select the melee slot before any item is held.
            if (index == selected && (!empty || live(object(context.pawn, STR("EquipedItem"))))) continue;
            if (empty)
            {
                target = index;
                break;
            }
            if (live(current_class) && id != Guid{} && occupied < 0) occupied = index;
        }
        if (target < 0) target = occupied;
        if (target < 0) return result(lua, false, "native_inventory_equip_refused_slot");

        using Value = std::unique_ptr<void, PropertyDeleter>;
        auto* bag_property = inventory.backpack;
        auto* equip_property = inventory.equipment;
        Value original_bag(bag_property->AllocateAndInitializeValue(), {bag_property});
        Value proposed_bag(bag_property->AllocateAndInitializeValue(), {bag_property});
        Value original_equipment(equip_property->AllocateAndInitializeValue(), {equip_property});
        Value proposed_equipment(equip_property->AllocateAndInitializeValue(), {equip_property});
        if (!original_bag || !proposed_bag || !original_equipment || !proposed_equipment)
            return result(lua, false, "native_inventory_equip_refused_storage");
        bag_property->CopyCompleteValue(original_bag.get(), bag);
        bag_property->CopyCompleteValue(proposed_bag.get(), bag);
        equip_property->CopyCompleteValue(original_equipment.get(), equipped);
        equip_property->CopyCompleteValue(proposed_equipment.get(), equipped);
        Unreal::FScriptArrayHelper proposed_items(bag_property, proposed_bag.get());
        Unreal::FScriptArrayHelper proposed_slots(equip_property, proposed_equipment.get());
        auto* source_row = proposed_items.GetRawPtr(inventory.backpack_index);
        auto* target_row = proposed_slots.GetRawPtr(target);
        const auto* old_slot = equipment.GetRawPtr(target);
        const auto old_guid = inventory.identity(old_slot);
        const bool replacing = old_guid != Guid{};
        if (replacing)
        {
            auto displaced = context;
            displaced.guid = old_guid;
            Inventory located;
            if (!locate(displaced, located).empty() || located.equipment_index != target)
                return result(lua, false, "native_inventory_equip_refused_displaced_guid");
        }
        // A replaced row keeps its GUID and full payload in the former source
        // position, so this move cannot create a second copy or lose a gun.
        inventory.type->CopyCompleteValue(target_row, inventory.item);
        if (replacing) inventory.type->CopyCompleteValue(source_row, old_slot);
        else proposed_items.RemoveValues(inventory.backpack_index, 1);

        const auto same_item = [&](const void* first, const void* second) {
            return inventory.type->Identical(first, second) &&
                payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        };
        if (!same_item(target_row, inventory.item) || (replacing && !same_item(source_row, old_slot)) ||
            !inventory_current<local>(context) || !bag_property->Identical(original_bag.get(), bag) ||
            !equip_property->Identical(original_equipment.get(), equipped))
            return result(lua, false, "native_inventory_equip_refused_staging");
        bag_property->CopyCompleteValue(bag, proposed_bag.get());
        equip_property->CopyCompleteValue(equipped, proposed_equipment.get());
        if (!inventory_current<local>(context) || !bag_property->Identical(proposed_bag.get(), bag) ||
            !equip_property->Identical(proposed_equipment.get(), equipped) ||
            inventory.selected->GetPropertyValueInContainer(context.save) != selected)
        {
            if (inventory_current<local>(context))
            {
                bag_property->CopyCompleteValue(bag, original_bag.get());
                equip_property->CopyCompleteValue(equipped, original_equipment.get());
                if (bag_property->Identical(original_bag.get(), bag) && equip_property->Identical(original_equipment.get(), equipped))
                    return result(lua, false, "native_inventory_equip_refused_rolled_back");
            }
            return result(lua, false, "mutation_unverified_native_inventory_equip");
        }
        if (target == selected)
        {
            EquipCall call;
            if (call.valid(context.pawn)) call.invoke(context.pawn, target);
        }
        result(lua, true, "stored");
        lua.set_integer(target);
        lua.set_string(RC::to_utf8_string(type->GetPathName()));
        std::array<char, 32> formatted{};
        constexpr std::string_view digits = "0123456789ABCDEF";
        for (std::size_t word = 0; word < old_guid.size(); ++word)
            for (int part = 0; part < 8; ++part)
                formatted[word * 8 + part] = digits[(old_guid[word] >> ((7 - part) * 4)) & 15];
        lua.set_string(replacing ? std::string_view{formatted.data(), formatted.size()} : std::string_view{"-"});
        return 5;
    }

    int preview_worn_or_unequip(const Lua& lua)
    {
        if (lua.get_stack_size() != 5 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_integer(4) || !lua.is_bool(5)) return 0;
        const auto pawn = lua.get_integer();
        const auto save = lua.get_integer();
        Context context;
        if (!parse_guid(lua.get_string(), context.guid) || !bind_local_inventory(context, pawn, save)) return 0;
        const auto slot = lua.get_integer();
        const bool removing = lua.get_bool();
        if (slot < 0 || slot > 9 || (!removing && slot < quick_slots)) return 0;
        Inventory inventory;
        if (removing ? !bind_inventory(context, inventory).empty() : !locate(context, inventory).empty()) return 0;
        if (slot == inventory.selected->GetPropertyValueInContainer(context.save)) return 0;

        auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.save);
        Unreal::FScriptArrayHelper live_slots(inventory.equipment,
            inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        auto* destination = slot == 8 ? inventory.helmet->ContainerPtrToValuePtr<void>(context.save) :
            slot == 9 ? inventory.armor->ContainerPtrToValuePtr<void>(context.save) :
            slot < live_slots.Num() ? live_slots.GetRawPtr(static_cast<int>(slot)) : nullptr;
        if (!destination) return 0;

        using Value = std::unique_ptr<void, PropertyDeleter>;
        auto* bag_property = inventory.backpack;
        auto* row_property = inventory.type;
        Value prepared_bag(bag_property->AllocateAndInitializeValue(), {bag_property});
        Value prepared_row(row_property->AllocateAndInitializeValue(), {row_property});
        if (!prepared_bag || !prepared_row) return 0;
        bag_property->CopyCompleteValue(prepared_bag.get(), bag);
        Unreal::FScriptArrayHelper items(bag_property, prepared_bag.get());
        const auto prior = inventory.identity(destination);
        auto* old_class = inventory.row_class(destination);
        if (removing)
        {
            if (prior != context.guid || !live(old_class) || items.Num() >= max_inventory ||
                inventory.ammo->GetPropertyValueInContainer(destination) < -1) return 0;
            row_property->CopyCompleteValue(items.GetRawPtr(items.AddValue()), destination);
            if (slot >= quick_slots)
            {
                auto* defaults = context.save->GetClassPrivate()->GetClassDefaultObject().Get();
                auto* worn = slot == 8 ? inventory.helmet : inventory.armor;
                if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
                    defaults->GetClassPrivate() != context.save->GetClassPrivate()) return 0;
                row_property->CopyCompleteValue(prepared_row.get(), worn->ContainerPtrToValuePtr<void>(defaults));
            }
        }
        else
        {
            if (inventory.backpack_index < 0 || !inventory.item || (prior == Guid{}) != (old_class == nullptr)) return 0;
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
            auto* base = find<Unreal::UClass>(slot == 8 ?
                STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C") :
                STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C"));
            if (!live(type) || !base || type == base || !type->IsChildOf(base)) return 0;
            row_property->CopyCompleteValue(prepared_row.get(), inventory.item);
            if (prior == Guid{}) items.RemoveValues(inventory.backpack_index, 1);
            else row_property->CopyCompleteValue(items.GetRawPtr(inventory.backpack_index), destination);
        }
        if (!local_inventory_current(context)) return 0;
        const auto ammo = inventory.ammo->GetPropertyValueInContainer(destination);
        bag_property->CopyCompleteValue(bag, prepared_bag.get());
        row_property->CopyCompleteValue(destination, prepared_row.get());
        lua.set_integer(slot);
        lua.set_string(removing ? std::to_string(ammo) : prior == Guid{} ? "-" :
            std::format("{:08X}{:08X}{:08X}{:08X}", prior[0], prior[1], prior[2], prior[3]));
        return 2;
    }

    int preview_backpack_drop(const Lua& lua)
    {
        if (lua.get_stack_size() != 4 || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_string(3) || !lua.is_integer(4)) return 0;
        const auto pawn = lua.get_integer();
        const auto save = lua.get_integer();
        Context context;
        if (!parse_guid(lua.get_string(), context.guid) || !bind_local_inventory(context, pawn, save)) return 0;
        const auto quantity = lua.get_integer();
        if (quantity < 1 || quantity > 200) return 0;

        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || inventory.backpack_index < 0) return 0;
        auto* item_class = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        const auto stack = silverfish::drop_item_class::stacks(item_class);
        auto* never_drop = field<Unreal::FBoolProperty>(inventory.type->GetStruct().Get(),
            STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
        if (!stack || !never_drop || never_drop->GetPropertyValueInContainer(inventory.item) ||
            quantity != (*stack ? inventory.ammo->GetPropertyValueInContainer(inventory.item) : 1) ||
            !local_inventory_current(context)) return 0;

        const auto class_path = RC::to_utf8_string(item_class->GetPathName());
        Unreal::FScriptArrayHelper bag(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        bag.RemoveValues(inventory.backpack_index, 1);
        lua.set_bool(true);
        lua.set_string(class_path);
        return 2;
    }

    struct RemoveEquipmentCall
    {
        static constexpr int parameters_size = 0x69;
        Unreal::UFunction* function = find<Unreal::UFunction>(
            STR("/Game/Classes/Player/Player_FP.Player_FP_C:RemoveItem"));
        Unreal::FStructProperty* guid = input<Unreal::FStructProperty>(function, STR("ItemGuid"), 0);
        Unreal::FIntProperty* source = input<Unreal::FIntProperty>(function, STR("Inventory"), 0x10);
        Unreal::FStructProperty* item = field<Unreal::FStructProperty>(function, STR("Item"));
        Unreal::FBoolProperty* success = field<Unreal::FBoolProperty>(function, STR("Success"));

        bool valid(const Context& context, const Inventory& inventory) const
        {
            const auto output = [](Unreal::FProperty* property, int offset, int size) {
                return property && property->GetOffset_Internal() == offset && property->GetSize() == size &&
                    property->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                    property->HasAnyPropertyFlags(Unreal::CPF_OutParm) &&
                    !property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm | Unreal::CPF_ReferenceParm);
            };
            return function && function->GetOuterPrivate() == context.pawn->GetClassPrivate() &&
                !function->GetReturnProperty() && !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) &&
                function->GetNumParms() == 4 && function->GetParmsSize() >= parameters_size &&
                function->GetParmsSize() <= 0x70 && guid && source && guid->GetSize() == 0x10 &&
                guid->GetStruct().Get() == inventory.guid->GetStruct().Get() &&
                output(item, 0x18, 0x50) && item->GetStruct().Get() == inventory.type->GetStruct().Get() &&
                output(success, 0x68, 1);
        }

        bool invoke(const Context& context, const Inventory& inventory) const
        {
            alignas(std::max_align_t) std::array<std::byte, 0x70> storage{};
            item->InitializeValue_InContainer(storage.data());
            const auto destroy = [this](std::byte* data) { item->DestroyValue_InContainer(data); };
            const std::unique_ptr<std::byte, decltype(destroy)> cleanup(storage.data(), destroy);
            guid->CopyCompleteValue(guid->ContainerPtrToValuePtr<void>(storage.data()),
                                    inventory.guid->ContainerPtrToValuePtr<void>(inventory.item));
            source->SetPropertyValueInContainer(storage.data(), 0);
            context.pawn->ProcessEvent(function, storage.data());
            return success->GetPropertyValueInContainer(storage.data()) &&
                inventory.identity(item->ContainerPtrToValuePtr<void>(storage.data())) == context.guid &&
                inventory.row_class(item->ContainerPtrToValuePtr<void>(storage.data())) == context.weapon;
        }
    };

    bool held_for_unequip(const Context& context, Unreal::UObject* actor)
    {
        return authority(actor) && actor->GetClassPrivate() == context.weapon &&
            static_cast<Unreal::AActor*>(actor)->GetWorld() == context.world &&
            object(actor, STR("Owner")) == context.pawn && object(actor, STR("Instigator")) == context.pawn &&
            object(actor, STR("User")) == context.pawn && boolean(actor, STR("HeldByPlayer"), true) &&
            boolean(actor, STR("bActorIsBeingDestroyed"), false);
    }

    std::optional<int> equipment_ammo(const Context& context, int slot, int stored)
    {
        auto* selected = field<Unreal::FIntProperty>(context.save, STR("PlayerEquipIndex"));
        if (!selected) return {};
        auto* held = object(context.pawn, STR("EquipedItem"));
        if (selected->GetPropertyValueInContainer(context.save) != slot || !live(held))
            return stored >= -1 ? std::optional{stored} : std::nullopt;
        auto* rounds = field<Unreal::FIntProperty>(held, STR("Ammo"));
        if (!rounds || !held_for_unequip(context, held)) return {};
        const auto loaded = rounds->GetPropertyValueInContainer(held);
        return loaded >= -1 ? std::optional{loaded} : std::nullopt;
    }

    silverfish::native_guest_item::LockpickAccounting settle_stock_lockpick(
        Context& context, std::int64_t reported_units, bool spent)
    {
        const auto refuse = [](std::string_view reason) {
            return silverfish::native_guest_item::LockpickAccounting{false, reason};
        };
        Inventory inventory;
        if (reported_units < 1 || reported_units > INT32_MAX) return refuse("stock_lockpick_refused_arguments");
        if (!locate(context, inventory).empty() || !inventory.item || inventory.equipment_index < 0)
            return refuse("stock_lockpick_refused_stack");
        const auto units = inventory.ammo->GetPropertyValueInContainer(inventory.item);
        if (units < 1) return refuse("stock_lockpick_refused_stack");
        context.weapon = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        if (!live(context.weapon)) return refuse("stock_lockpick_refused_class");
        const auto path = context.weapon->GetPathName();
        if (path != STR("/Game/Classes/Equipment/Eqp_LockPick.Eqp_LockPick_C") &&
            path != STR("/Game/Classes/Equipment/Eqp_LockPick_Hev.Eqp_LockPick_Hev_C")) return refuse("stock_lockpick_refused_class");
        if (!spent)
        {
            return {true, "retained", units};
        }
        // The owning client reports one spent pick. Apply it once to the exact current stack.
        const auto remaining = units - 1;
        const auto slot = inventory.equipment_index;
        auto* held = inventory.selected->GetPropertyValueInContainer(context.save) == slot
            ? object(context.pawn, STR("EquipedItem")) : nullptr;
        if (held && !held_for_unequip(context, held)) return refuse("stock_lockpick_refused_held_item");
        if (units == 1)
        {
            RemoveEquipmentCall remove;
            if (!remove.valid(context, inventory)) return refuse("stock_lockpick_refused_remove_function");
            if (!remove.invoke(context, inventory) || !ownership_current(context))
                return refuse("mutation_unverified_stock_lockpick_depletion");
            Unreal::FScriptArrayHelper slots(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
            if (slots.Num() <= slot || inventory.row_class(slots.GetRawPtr(slot)) || inventory.identity(slots.GetRawPtr(slot)) != Guid{})
                return refuse("mutation_unverified_stock_lockpick_depletion");
            auto* selected = field<Unreal::FObjectProperty>(context.pawn, STR("EquipedItem"));
            if (held && selected && object(context.pawn, STR("EquipedItem")) == held)
                selected->SetObjectPropertyValue(selected->ContainerPtrToValuePtr<void>(context.pawn), nullptr);
        }
        else
        {
            auto* ammo = field<Unreal::FIntProperty>(held, STR("Ammo"));
            auto* weight = field<Unreal::FDoubleProperty>(held, STR("Weight"));
            auto* defaults = context.weapon->GetClassDefaultObject().Get();
            if (held && (!ammo || !weight || !defaults || !std::isfinite(weight->GetPropertyValueInContainer(defaults))))
                return refuse("stock_lockpick_refused_held_schema");
            inventory.ammo->SetPropertyValueInContainer(inventory.item, remaining);
            if (held)
            {
                ammo->SetPropertyValueInContainer(held, remaining);
                weight->SetPropertyValueInContainer(held, weight->GetPropertyValueInContainer(defaults) * remaining);
            }
        }
        return {true, "spent", remaining};
    }

    int settle_lockpick(const Lua& lua)
    {
        if (!env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") || !Unreal::IsInGameThreadRaw() ||
            lua.get_stack_size() != 5 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_integer(4) || !lua.is_bool(5)) return result(lua, false, "stock_lockpick_refused_arguments");
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        Context context;
        if (pawn <= 0 || save <= 0 || !parse_guid(lua.get_string(), context.guid) ||
            !resolve_owner(context, pawn, save).empty() || !ready_pawn(context))
            return result(lua, false, "stock_lockpick_refused_owner");
        const auto outcome = settle_stock_lockpick(context, lua.get_integer(), lua.get_bool());
        if (!outcome.accepted) return result(lua, false, outcome.status);
        result(lua, true, outcome.status);
        lua.set_integer(outcome.remaining);
        return 3;
    }

    template <bool drop>
    int unequip_stock_equipment(const Lua& lua)
    {
        int expected_ammo = -1;
        bool reported = false;
        if constexpr (drop)
        {
            if (lua.get_stack_size() != 5 || !lua.is_integer(5))
                return result(lua, false, "native_inventory_unequip_refused_arguments");
            const auto expected = lua.get_integer(5);
            if (expected < -1 || expected > INT32_MAX)
                return result(lua, false, "native_inventory_unequip_refused_ammo");
            expected_ammo = static_cast<int>(expected);
        }
        else
        {
            reported = lua.get_stack_size() == 5 && lua.is_bool(5) && lua.get_bool(5);
        }
        Context context;
        int slot = -1;
        if (!resolve(lua, context, nullptr, nullptr, nullptr, false, &slot).empty() || slot < 0 ||
            (!reported && !ready_pawn(context)) ||
            std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return result(lua, false, "native_inventory_unequip_refused_owner");
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item || inventory.equipment_index != slot)
            return result(lua, false, "native_inventory_unequip_refused_source");
        context.weapon = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        auto* base = find<Unreal::UClass>(equipment_base_path);
        auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
        if (!live(context.weapon) || !base || context.weapon == base || !context.weapon->IsChildOf(base) ||
            !payload || payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, "native_inventory_unequip_refused_item");

        const auto selected = inventory.selected->GetPropertyValueInContainer(context.save);
        auto* held = object(context.pawn, STR("EquipedItem"));
        auto* held_property = field<Unreal::FObjectProperty>(context.pawn, STR("EquipedItem"));
        const auto ammo = equipment_ammo(context, slot, inventory.ammo->GetPropertyValueInContainer(inventory.item));
        if (!ammo || (drop && *ammo != expected_ammo))
            return result(lua, false, "native_inventory_unequip_refused_ammo");
        auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.save);
        auto* slots = inventory.equipment->ContainerPtrToValuePtr<void>(context.save);
        auto* stock_bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.stock);
        auto* stock_slots = inventory.equipment->ContainerPtrToValuePtr<void>(context.stock);
        Unreal::FScriptArrayHelper items(inventory.backpack, bag), equipment(inventory.equipment, slots);
        if ((!drop && items.Num() >= max_inventory) || equipment.Num() < quick_slots || !held_property ||
            object(context.pawn, STR("As Game Instance FP")) != context.instance)
            return result(lua, false, "native_inventory_unequip_refused_layout");
        RemoveEquipmentCall remove;
        if (!remove.valid(context, inventory)) return result(lua, false, "native_inventory_unequip_refused_schema");
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value previous_bag(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
        Value proposed_bag(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
        Value proposed_slots(inventory.equipment->AllocateAndInitializeValue(), {inventory.equipment});
        Value host_bag(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
        Value host_slots(inventory.equipment->AllocateAndInitializeValue(), {inventory.equipment});
        Value empty(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!previous_bag || !proposed_bag || !proposed_slots || !host_bag || !host_slots || !empty)
            return result(lua, false, "native_inventory_unequip_refused_storage");
        inventory.backpack->CopyCompleteValue(previous_bag.get(), bag);
        inventory.backpack->CopyCompleteValue(proposed_bag.get(), bag);
        inventory.equipment->CopyCompleteValue(proposed_slots.get(), slots);
        inventory.backpack->CopyCompleteValue(host_bag.get(), stock_bag);
        inventory.equipment->CopyCompleteValue(host_slots.get(), stock_slots);
        const auto host_selected = inventory.selected->GetPropertyValueInContainer(context.stock);
        Unreal::FScriptArrayHelper staged_items(inventory.backpack, proposed_bag.get());
        Unreal::FScriptArrayHelper staged_slots(inventory.equipment, proposed_slots.get());
        if constexpr (!drop)
        {
            auto* returned = staged_items.GetRawPtr(staged_items.AddValue());
            inventory.type->CopyCompleteValue(returned, inventory.item);
            if (!inventory.type->Identical(returned, inventory.item) ||
                !payload->Identical(payload->ContainerPtrToValuePtr<void>(returned),
                                    payload->ContainerPtrToValuePtr<void>(inventory.item)))
                return result(lua, false, "native_inventory_unequip_refused_staging");
            inventory.ammo->SetPropertyValueInContainer(returned, *ammo);
        }
        if (!ownership_current(context))
            return result(lua, false, "native_inventory_unequip_refused_staging");
        inventory.type->CopyCompleteValue(staged_slots.GetRawPtr(slot), empty.get());

        const Unreal::FWeakObjectPtr previous_held{held};
        const bool removed = remove.invoke(context, inventory);
        if (!removed || !ownership_current(context) ||
            !inventory.backpack->Identical(previous_bag.get(), bag) ||
            !inventory.equipment->Identical(proposed_slots.get(), slots) ||
            !inventory.backpack->Identical(host_bag.get(), stock_bag) ||
            !inventory.equipment->Identical(host_slots.get(), stock_slots) ||
            inventory.selected->GetPropertyValueInContainer(context.stock) != host_selected ||
            (selected != slot && (object(context.pawn, STR("EquipedItem")) != held ||
                                   inventory.selected->GetPropertyValueInContainer(context.save) != selected)) ||
            (selected == slot && live(previous_held.Get()) &&
             boolean(previous_held.Get(), STR("bActorIsBeingDestroyed"), false)))
            return result(lua, false, "mutation_unverified_native_inventory_unequip");

        // Preserve anything that stock FindNextEquipment installed.
        if (selected == slot && held && object(context.pawn, STR("EquipedItem")) == held)
            held_property->SetObjectPropertyValue(held_property->ContainerPtrToValuePtr<void>(context.pawn), nullptr);
        if constexpr (!drop)
            inventory.backpack->CopyCompleteValue(bag, proposed_bag.get());
        Inventory relocated;
        if (!inventory.backpack->Identical(proposed_bag.get(), bag) || !locate(context, relocated).empty() ||
            (drop ? relocated.item != nullptr : relocated.backpack_index != staged_items.Num() - 1))
            return result(lua, false, "mutation_unverified_native_inventory_unequip_pack");
        result(lua, true, drop ? "debited" : "unequipped");
        lua.set_integer(slot);
        lua.set_string(RC::to_utf8_string(context.weapon->GetPathName()));
        lua.set_integer(*ammo);
        return 5;
    }

    template <bool local>
    int sort_backpack(const Lua& lua)
    {
        if (!env("SILVERFISH_COOP_NATIVE_GUEST_SAVE") || !Unreal::IsInGameThreadRaw() ||
            lua.get_stack_size() != 2 || !lua.is_integer(1) || !lua.is_integer(2))
            return result(lua, false, "native_inventory_sort_refused_scope");
        const auto pawn_address = lua.get_integer();
        const auto save_address = lua.get_integer();
        Context context;
        if constexpr (local)
        {
            if (!bind_local_inventory(context, pawn_address, save_address))
                return result(lua, false, "native_inventory_sort_refused_owner");
        }
        else if (pawn_address <= 0 || save_address <= 0 || !resolve_owner(context, pawn_address, save_address).empty())
            return result(lua, false, "native_inventory_sort_refused_owner");
        if (!ready_pawn(context) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return result(lua, false, "native_inventory_sort_refused_busy");

        Inventory inventory;
        if (!bind_inventory(context, inventory).empty())
            return result(lua, false, "native_inventory_sort_refused_inventory_layout");
        auto* backpack = inventory.backpack;
        auto* current = backpack->ContainerPtrToValuePtr<void>(context.save);
        Unreal::FScriptArrayHelper references(backpack, current);
        const auto count = references.Num();
        if (count < 0 || count > max_inventory)
            return result(lua, false, "native_inventory_sort_refused_backpack_size");

        auto* function = find<Unreal::UFunction>(sort_path);
        auto* library = find<Unreal::UObject>(library_path);
        auto* input = field<Unreal::FArrayProperty>(function, STR("ItemArray"));
        auto* world_context = field<Unreal::FObjectProperty>(function, STR("__WorldContext"));
        auto* output = field<Unreal::FArrayProperty>(function, STR("SortedItemArray"));
        auto* row_type = inventory.type->GetStruct().Get();
        auto* payload = field<Unreal::FStructProperty>(row_type, payload_name);
        const auto matches_array = [row_type](Unreal::FArrayProperty* array, int offset) {
            auto* row = array ? Unreal::CastField<Unreal::FStructProperty>(array->GetInner()) : nullptr;
            return row && row->GetStruct().Get() == row_type && array->GetOffset_Internal() == offset &&
                array->GetSize() == 0x10 && array->HasAnyPropertyFlags(Unreal::CPF_Parm) &&
                array->HasAnyPropertyFlags(Unreal::CPF_OutParm) && !array->HasAnyPropertyFlags(Unreal::CPF_ReturnParm);
        };
        if (!function || !library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            function->GetOuterPrivate() != library->GetClassPrivate() || !function->HasAnyFunctionFlags(Unreal::FUNC_Static) ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) || function->GetNumParms() != 3 ||
            function->GetParmsSize() != 0x28 || function->GetReturnProperty() || !matches_array(input, 0) ||
            !input->HasAnyPropertyFlags(Unreal::CPF_ReferenceParm) || !matches_array(output, 0x18) ||
            output->HasAnyPropertyFlags(Unreal::CPF_ReferenceParm) || !world_context ||
            world_context->GetOffset_Internal() != 0x10 || world_context->GetSize() != sizeof(void*) ||
            !world_context->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            world_context->HasAnyPropertyFlags(Unreal::CPF_OutParm | Unreal::CPF_ReturnParm) ||
            !world_context->GetPropertyClass().Get() || !context.pawn->IsA(world_context->GetPropertyClass().Get()) ||
            !payload || payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, "native_inventory_sort_refused_stock_schema");

        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value original(backpack->AllocateAndInitializeValue(), {backpack});
        if (!original) return result(lua, false, "native_inventory_sort_refused_storage");
        backpack->CopyCompleteValue(original.get(), current);
        Unreal::FScriptArrayHelper before(backpack, original.get());
        auto* base = inventory.item_class->GetMetaClass().Get();
        std::map<Guid, const void*> originals;
        for (int index = 0; index < count; ++index)
        {
            const auto* row = before.GetRawPtr(index);
            const auto id = inventory.identity(row);
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(row));
            if (id == Guid{} || !live(type) || !base || !type->IsChildOf(base) || !originals.emplace(id, row).second)
                return result(lua, false, "native_inventory_sort_refused_source_row");
        }

        alignas(std::max_align_t) std::array<std::byte, 0x28> parameters{};
        auto* storage = parameters.data();
        input->InitializeValue_InContainer(storage);
        output->InitializeValue_InContainer(storage);
        const auto destroy = [input, output](std::byte* data) {
            output->DestroyValue_InContainer(data);
            input->DestroyValue_InContainer(data);
        };
        const std::unique_ptr<std::byte, decltype(destroy)> cleanup(storage, destroy);
        input->CopyCompleteValue(input->ContainerPtrToValuePtr<void>(storage), original.get());
        world_context->SetObjectPropertyValue(world_context->ContainerPtrToValuePtr<void>(storage), context.pawn);
        library->ProcessEvent(function, storage);

        auto* candidate = output->ContainerPtrToValuePtr<void>(storage);
        Unreal::FScriptArrayHelper after(output, candidate);
        if (after.Num() != count)
            return result(lua, false, "native_inventory_sort_refused_stock_count");
        for (int index = 0; index < count; ++index)
        {
            const auto* row = after.GetRawPtr(index);
            auto previous = originals.extract(inventory.identity(row));
            if (previous.empty() || !inventory.type->Identical(previous.mapped(), row) ||
                !payload->Identical(payload->ContainerPtrToValuePtr<void>(previous.mapped()),
                                    payload->ContainerPtrToValuePtr<void>(row)))
                return result(lua, false, "native_inventory_sort_refused_payload");
        }

        if (!inventory_current<local>(context) || !backpack->Identical(original.get(), current))
            return result(lua, false, "mutation_unverified_native_inventory_sort_scope");
        const bool changed = !backpack->Identical(candidate, current);
        if (changed)
        {
            backpack->CopyCompleteValue(current, candidate);
            if (!inventory_current<local>(context) || !backpack->Identical(candidate, current))
            {
                if (inventory_current<local>(context))
                {
                    backpack->CopyCompleteValue(current, original.get());
                    if (backpack->Identical(original.get(), current))
                        return result(lua, false, "native_inventory_sort_refused_rolled_back");
                }
                return result(lua, false, "mutation_unverified_native_inventory_sort");
            }
        }
        result(lua, true, changed ? "sorted" : "already_sorted");
        lua.set_integer(count);
        return 3;
    }

    bool read_local_stack_selection(const Lua& lua, Context& context, StackSplit& split, bool full_split)
    {
        if (lua.get_stack_size() != 5 || !lua.is_integer(1) || !lua.is_integer(2) || !lua.is_string(3) ||
            !lua.is_integer(4) || !lua.is_integer(5)) return false;
        const auto pawn = lua.get_integer();
        const auto save = lua.get_integer();
        if (!parse_guid(lua.get_string(), context.guid) || !bind_local_inventory(context, pawn, save)) return false;
        const auto take = lua.get_integer();
        const auto expected = lua.get_integer();
        if (take < 1 || (full_split ? expected != take : expected <= take) || expected > INT32_MAX) return false;
        split.take = static_cast<std::int32_t>(take);
        split.expected = static_cast<std::int32_t>(expected);
        return true;
    }

    template <bool local>
    int split_backpack_stack(const Lua& lua)
    {
        Context context;
        StackSplit split;
        if constexpr (local)
        {
            if (!read_local_stack_selection(lua, context, split, false))
                return result(lua, false, "native_inventory_split_refused_owner_or_selection");
        }
        else if (const auto error = resolve(lua, context, nullptr, nullptr, &split); !error.empty())
        {
            const auto detail = error.starts_with("native_inventory_split_refused_")
                ? error : std::string_view{"native_inventory_split_refused_owner"};
            return result(lua, false, detail);
        }
        if (!ready_pawn(context) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return result(lua, false, "native_inventory_split_refused_busy");
        Inventory inventory;
        if (!locate(context, inventory).empty() || inventory.backpack_index < 0 || !inventory.item)
            return result(lua, false, "native_inventory_split_refused_source");
        auto* item_class = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
        if (!silverfish::drop_item_class::stacks(item_class).value_or(false))
            return result(lua, false, "native_inventory_split_refused_class");
        if (inventory.ammo->GetPropertyValueInContainer(inventory.item) != split.expected)
            return result(lua, false, "native_inventory_split_refused_stale_quantity");
        auto* row_type = inventory.type->GetStruct().Get();
        auto* never_drop = field<Unreal::FBoolProperty>(row_type,
            STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
        auto* payload = field<Unreal::FStructProperty>(row_type, payload_name);
        auto* value = field<Unreal::FIntProperty>(row_type, value_name);
        auto* weight = field<Unreal::FDoubleProperty>(row_type, weight_name);
        if (!never_drop || never_drop->GetPropertyValueInContainer(inventory.item) || !value || !weight ||
            !payload || payload->GetStruct().Get() != find<Unreal::UScriptStruct>(STR("/Script/StructUtils.InstancedStruct")))
            return result(lua, false, "native_inventory_split_refused_stock_stack");

        auto* property = inventory.backpack;
        auto* live_array = property->ContainerPtrToValuePtr<void>(context.save);
        Unreal::FScriptArrayHelper current(property, live_array);
        const auto count = current.Num();
        if (count >= max_inventory) return result(lua, false, "native_inventory_split_refused_backpack_full");
        auto* host_array = local ? nullptr : property->ContainerPtrToValuePtr<void>(context.stock);
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value original(property->AllocateAndInitializeValue(), {property});
        Value proposed(property->AllocateAndInitializeValue(), {property});
        Value host_before(host_array ? property->AllocateAndInitializeValue() : nullptr, {property});
        if (!original || !proposed || (host_array && !host_before))
            return result(lua, false, "native_inventory_split_refused_storage");
        property->CopyCompleteValue(original.get(), live_array);
        property->CopyCompleteValue(proposed.get(), live_array);
        if (host_array) property->CopyCompleteValue(host_before.get(), host_array);
        Unreal::FScriptArrayHelper original_rows(property, original.get()), staged(property, proposed.get());
        const auto new_index = staged.AddValue();
        auto* remainder = staged.GetRawPtr(inventory.backpack_index);
        auto* created = staged.GetRawPtr(new_index);
        const auto* source = original_rows.GetRawPtr(inventory.backpack_index);
        const bool split_ok = silverfish::native_guest_item::split_stock_stack(
            context.pawn, inventory.type, source, split.take, created, remainder);
        if (!inventory_current<local>(context) || !property->Identical(original.get(), live_array) ||
            (host_array && !property->Identical(host_before.get(), host_array)))
            return result(lua, false, "mutation_unverified_native_inventory_split_stock_call");
        if (!split_ok) return result(lua, false, "native_inventory_split_refused_stock_result");
        const auto* stock_payload = payload->ContainerPtrToValuePtr<void>(source);
        const auto remaining = split.expected - split.take;
        const auto valid_stack = [&](const void* row, int quantity) {
            const double mass = weight->GetPropertyValueInContainer(row);
            return inventory.row_class(row) == item_class && inventory.ammo->GetPropertyValueInContainer(row) == quantity &&
                value->GetPropertyValueInContainer(row) >= 0 && mass >= 0 && mass <= 100000 &&
                never_drop->GetPropertyValueInContainer(row) == false &&
                payload->Identical(stock_payload, payload->ContainerPtrToValuePtr<void>(row));
        };
        const auto stock_guid = inventory.identity(created);
        if constexpr (local) split.created = stock_guid;
        else inventory.set_identity(created, split.created);
        auto distinct = context;
        distinct.guid = split.created;
        Inventory collision;
        if (!locate(distinct, collision).empty() || collision.item)
            return result(lua, false, "native_inventory_split_refused_guid_collision");
        if (staged.Num() != count + 1 || new_index != count || inventory.identity(remainder) != context.guid ||
            stock_guid == Guid{} || stock_guid == context.guid || inventory.identity(created) != split.created ||
            !valid_stack(remainder, remaining) || !valid_stack(created, split.take))
            return result(lua, false, "native_inventory_split_refused_staging");
        property->CopyCompleteValue(live_array, proposed.get());
        if (!inventory_current<local>(context) || !property->Identical(proposed.get(), live_array))
        {
            if (inventory_current<local>(context))
            {
                property->CopyCompleteValue(live_array, original.get());
                if (property->Identical(original.get(), live_array))
                    return result(lua, false, "native_inventory_split_refused_rolled_back");
            }
            return result(lua, false, "mutation_unverified_native_inventory_split");
        }
        proof(lua, true, "split", split.expected, remaining);
        lua.set_integer(split.take);
        lua.set_string(RC::to_utf8_string(item_class->GetPathName()));
        if constexpr (local)
        {
            const auto& guid = split.created;
            lua.set_string(std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]));
            return 7;
        }
        return 6;
    }

    template <bool local>
    int merge_backpack_stacks(const Lua& lua)
    {
        const auto refuse = [&](std::string_view reason) { return result(lua, false, reason); };
        Context context;
        StackSplit move;
        if (lua.get_stack_size() != 6 || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_string(3) || !lua.is_string(4) || !lua.is_integer(5) || !lua.is_integer(6))
            return refuse("native_inventory_merge_refused_arguments");
        const auto pawn = lua.get_integer(), save = lua.get_integer();
        if (!parse_guid(lua.get_string(), context.guid) || !parse_guid(lua.get_string(), move.created) ||
            context.guid == move.created) return refuse("native_inventory_merge_refused_identity");
        const auto take = lua.get_integer(), expected = lua.get_integer();
        if (take < 1 || expected < 1 || take > INT32_MAX || expected > INT32_MAX - take)
            return refuse("native_inventory_merge_refused_quantity");
        const bool qualified = local ? bind_local_inventory(context, pawn, save)
            : Unreal::IsInGameThreadRaw() && resolve_owner(context, pawn, save).empty();
        if (!qualified) return refuse("native_inventory_merge_refused_owner");
        auto target = context;
        target.guid = move.created;
        Inventory source, destination;
        if (!locate(context, source).empty() || source.backpack_index < 0 ||
            !locate(target, destination).empty() || destination.backpack_index < 0 ||
            source.ammo->GetPropertyValueInContainer(source.item) != take ||
            destination.ammo->GetPropertyValueInContainer(destination.item) != expected)
            return refuse("native_inventory_merge_refused_stale_stacks");
        auto* item_class = Unreal::Cast<Unreal::UClass>(source.row_class(source.item));
        auto* row_struct = source.type->GetStruct().Get();
        auto* payload = field<Unreal::FStructProperty>(row_struct, payload_name);
        auto* never_drop = field<Unreal::FBoolProperty>(row_struct, STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
        auto* weight = field<Unreal::FDoubleProperty>(row_struct, weight_name);
        auto* price = field<Unreal::FIntProperty>(row_struct, value_name);
        const auto same_payload = [&](const void* first, const void* second) {
            return payload->Identical(payload->ContainerPtrToValuePtr<void>(first), payload->ContainerPtrToValuePtr<void>(second));
        };
        if (!item_class || source.row_class(destination.item) != item_class ||
            !silverfish::drop_item_class::stacks(item_class).value_or(false) || !payload || !never_drop || !weight || !price ||
            never_drop->GetPropertyValueInContainer(source.item) || never_drop->GetPropertyValueInContainer(destination.item) ||
            !same_payload(source.item, destination.item)) return refuse("native_inventory_merge_refused_incompatible_stacks");

        auto* property = source.backpack;
        auto* live_array = property->ContainerPtrToValuePtr<void>(context.save);
        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value original(property->AllocateAndInitializeValue(), {property});
        Value proposed(property->AllocateAndInitializeValue(), {property});
        Value combined(source.type->AllocateAndInitializeValue(), {source.type});
        if (!original || !proposed || !combined) return refuse("native_inventory_merge_refused_storage");
        property->CopyCompleteValue(original.get(), live_array);
        property->CopyCompleteValue(proposed.get(), live_array);
        Unreal::FScriptArrayHelper staged(property, proposed.get());
        auto* surviving = staged.GetRawPtr(destination.backpack_index);
        const bool calculated = silverfish::loot_escrow::calculate_stock_stack(
            context.pawn, source.type, surviving, combined.get(), static_cast<int>(take));
        if (!inventory_current<local>(context) || !property->Identical(original.get(), live_array))
            return refuse("mutation_unverified_native_inventory_merge_stock_call");
        const auto mass = weight->GetPropertyValueInContainer(combined.get());
        const auto after = expected + take;
        if (!calculated || source.row_class(combined.get()) != item_class || source.identity(combined.get()) != target.guid ||
            source.ammo->GetPropertyValueInContainer(combined.get()) != after ||
            !std::isfinite(mass) || mass < 0 || price->GetPropertyValueInContainer(combined.get()) < 0 ||
            !same_payload(surviving, combined.get())) return refuse("native_inventory_merge_refused_stock_result");
        source.type->CopyCompleteValue(surviving, combined.get());
        staged.RemoveValues(source.backpack_index, 1);
        property->CopyCompleteValue(live_array, proposed.get());
        if (!inventory_current<local>(context) || !property->Identical(proposed.get(), live_array))
        {
            if (inventory_current<local>(context))
            {
                property->CopyCompleteValue(live_array, original.get());
                if (property->Identical(original.get(), live_array)) return refuse("native_inventory_merge_refused_rolled_back");
            }
            return refuse("mutation_unverified_native_inventory_merge_commit");
        }
        proof(lua, true, "merged", static_cast<std::int32_t>(expected), static_cast<std::int32_t>(after));
        lua.set_integer(take);
        lua.set_string(RC::to_utf8_string(item_class->GetPathName()));
        return 6;
    }

    bool can_take_ammo(const ResidentFirearm& firearm, int rounds)
    {
        if (rounds <= 0 || rounds > profiles::max_take_ammo_rounds) return false;
        if (const auto& profile = firearm.magazine) return rounds <= profile->capacity;
        return firearm.bolt && rounds <= bolt_magazine;
    }

    const profiles::StockAmmo* bolt_unload_round(Unreal::UClass* ammo)
    {
        if (ammo == find<Unreal::UClass>(rifle_fmj_path)) return &profiles::thirty_06_fmj;
        if (ammo == find<Unreal::UClass>(rifle_incendiary_path)) return &profiles::thirty_06_incendiary;
        return nullptr;
    }

    template <typename T>
    T* split_parameter(Unreal::UFunction* function, const Unreal::TCHAR* name, int offset, bool output = false)
    {
        auto* property = field<T>(function, name);
        return property && property->HasAnyPropertyFlags(Unreal::CPF_Parm)
            && property->HasAnyPropertyFlags(Unreal::CPF_OutParm) == output
            && !property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm)
            && property->GetOffset_Internal() == offset && offset + property->GetSize() <= function->GetParmsSize()
            ? property : nullptr;
    }

    struct StockSplit
    {
        Unreal::UObject* library{};
        Unreal::UFunction* function{};
        Unreal::FStructProperty* item{};
        Unreal::FIntProperty* amount{};
        Unreal::FObjectProperty* world{};
        Unreal::FStructProperty* portion{};
        Unreal::FStructProperty* remainder{};
        Unreal::FBoolProperty* entire{};
        Unreal::FBoolProperty* success{};
        alignas(std::max_align_t) std::array<std::byte, 0x108> buffer{};
        bool initialized{};

        ~StockSplit()
        {
            if (initialized)
                for (auto* row : {item, portion, remainder}) row->DestroyValue_InContainer(buffer.data());
        }

        bool bind(Unreal::UObject* context, const Unreal::UScriptStruct* row_type)
        {
            library = find<Unreal::UObject>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.Default__FL_Inventory_C"));
            function = find<Unreal::UFunction>(STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Inventory.FL_Inventory_C:SplitStack"));
            if (!library || !library->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !function
                || function->GetOuterPrivate() != library->GetClassPrivate() || function->GetNumParms() != 7
                || function->GetReturnProperty() || function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)
                || function->GetParmsSize() < 0x102 || function->GetParmsSize() > 0x108) return false;
            item = split_parameter<Unreal::FStructProperty>(function, STR("Item"), 0);
            amount = split_parameter<Unreal::FIntProperty>(function, STR("AmountToTake"), 0x50);
            world = split_parameter<Unreal::FObjectProperty>(function, STR("__WorldContext"), 0x58);
            portion = split_parameter<Unreal::FStructProperty>(function, STR("NewItem"), 0x60, true);
            remainder = split_parameter<Unreal::FStructProperty>(function, STR("RemainingStack"), 0xB0, true);
            entire = split_parameter<Unreal::FBoolProperty>(function, STR("EntireStack"), 0x100, true);
            success = split_parameter<Unreal::FBoolProperty>(function, STR("Success"), 0x101, true);
            const auto shape = [row_type](Unreal::FStructProperty* property) {
                return property && property->GetSize() == 0x50 && property->GetStruct().Get() == row_type;
            };
            return shape(item) && shape(portion) && shape(remainder) && amount && world && world->GetPropertyClass().Get()
                && context->IsA(world->GetPropertyClass().Get()) && entire && success;
        }

        bool run(Unreal::UObject* context, const void* source, int count)
        {
            for (auto* row : {item, portion, remainder}) row->InitializeValue_InContainer(buffer.data());
            initialized = true;
            item->CopyCompleteValue(item->ContainerPtrToValuePtr<void>(buffer.data()), source);
            amount->SetPropertyValueInContainer(buffer.data(), count);
            world->SetObjectPropertyValue(world->ContainerPtrToValuePtr<void>(buffer.data()), context);
            library->ProcessEvent(function, buffer.data());
            return success->GetPropertyValueInContainer(buffer.data()) && !entire->GetPropertyValueInContainer(buffer.data());
        }

        void* moved() { return portion->ContainerPtrToValuePtr<void>(buffer.data()); }
        void* left() { return remainder->ContainerPtrToValuePtr<void>(buffer.data()); }
    };

    bool ordinary_inventory_current(const Context& context, const silverfish::native_guest_item::InventoryBootstrapVisit& visit)
    {
        if (!silverfish::native_guest_join::ordinary_visit_matches(context.world, visit.session, visit.visit, visit.map, visit.scope) ||
            !live(context.pawn) || !live(context.save) || !live(context.controller) || !live(context.instance) || !live(context.connection))
            return false;
        auto* driver = object(context.world, STR("NetDriver"));
        return live(driver) && object(driver, STR("World")) == context.world && object(driver, STR("ServerConnection")) == context.connection &&
            object(context.connection, STR("Driver")) == driver &&
            static_cast<Unreal::AActor*>(context.pawn)->GetWorld() == context.world &&
            object(context.pawn, STR("Controller")) == context.controller && object(context.controller, STR("Pawn")) == context.pawn &&
            object(context.pawn, STR("Save")) == context.save && object(context.world, STR("OwningGameInstance")) == context.instance &&
            object(context.instance, STR("SaveSlot_Ref")) == context.save;
    }

    struct TakeAmmoBeforeImage
    {
        Unreal::FWeakObjectPtr pawn, save, weapon, ammo, held;
        std::string session, visit, scope;
        Guid source{}, reserve{};
        int rounds{};
        double loaded_weight{}, empty_weight{}, held_weight{};
    };

    std::array<TakeAmmoBeforeImage, 64> recent_take_ammo;
    std::size_t next_take_ammo_before_image{};

    struct TakeAmmoHeld
    {
        Unreal::UObject* actor{};
        Unreal::FIntProperty* rounds{};
        Unreal::FDoubleProperty* weight{};
        Unreal::UFunction* update{};

        bool bind(const Context& context, const Inventory& inventory,
            const ResidentFirearm& firearm, int expected)
        {
            if (inventory.equipment_index < 0 ||
                inventory.equipment_index != inventory.selected->GetPropertyValueInContainer(context.save)) return true;
            actor = object(context.pawn, STR("EquipedItem"));
            if (!actor) return true;
            rounds = field<Unreal::FIntProperty>(actor, STR("Ammo"));
            weight = field<Unreal::FDoubleProperty>(actor, STR("Weight"));
            update = find<Unreal::UFunction>(update_mag_path);
            if (actor != equipped(context, inventory) || !rounds || !weight || !update ||
                actor->GetFunctionByNameInChain(Unreal::FName(STR("Update_Mag"))) != update ||
                update->GetNumParms() || update->GetParmsSize() || update->GetReturnProperty() ||
                rounds->GetPropertyValueInContainer(actor) != expected || !boolean(actor, STR("Reloading"), false) ||
                !boolean(actor, STR("IsCycling"), false) || !boolean(actor, STR("Holding_Primary"), false)) return false;
            if (const auto* bolt = firearm.bolt)
                return stock_bolt_shape(actor, *bolt) && mounted_payload_matches(actor, inventory);
            const auto& profile = firearm.magazine;
            if (!profile) return false;
            if (saved_magazine_round(*profile, context.weapon, inventory))
                return ordinary_magazine_payload(&*profile, context, inventory, actor);
            const auto saved = resident_saved_round(firearm, inventory);
            const auto loaded = resident_loaded_round(actor, firearm);
            return saved && loaded && saved->ammo == loaded->ammo && mounted_payload_matches(actor, inventory);
        }

        void set(int count, double mass) const
        {
            if (!actor) return;
            rounds->SetPropertyValueInContainer(actor, count);
            weight->SetPropertyValueInContainer(actor, mass);
            actor->ProcessEvent(update, nullptr);
        }
    };

    template <bool local>
    silverfish::native_guest_item::TakeAmmoResult take_ammo_transaction(Context& context, StackSplit selection,
        const silverfish::native_guest_item::InventoryBootstrapVisit* ordinary = nullptr,
        std::string_view requested_weapon_class = {}, std::string_view requested_ammo_class = {})
    {
        const auto refuse = [](std::string_view reason) { return silverfish::native_guest_item::TakeAmmoResult{false, reason}; };
        if (!ready_pawn(context) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return refuse("native_inventory_take_ammo_refused_busy");
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item)
            return refuse("native_inventory_take_ammo_refused_source");
        const auto firearm = resident_firearm(inventory.row_class(inventory.item));
        if (!firearm || !can_take_ammo(*firearm, selection.expected))
            return refuse("native_inventory_take_ammo_refused_loaded_state");
        auto* weapon = firearm->weapon;
        const auto* profile = firearm->magazine ? &*firearm->magazine : nullptr;
        const auto* bolt = firearm->bolt;
        auto* defaults = weapon->GetClassDefaultObject().Get();
        auto* row_type = inventory.type->GetStruct().Get();
        auto* weight = field<Unreal::FDoubleProperty>(row_type, weight_name);
        const auto saved_round = profile ? resident_saved_round(*firearm, inventory) : std::nullopt;
        if (!defaults || !row_type || !weight ||
            inventory.ammo->GetPropertyValueInContainer(inventory.item) != selection.expected ||
            (bolt ? !stock_bolt_shape(defaults, *bolt) : !saved_round))
            return refuse("native_inventory_take_ammo_refused_loaded_state");
        auto weapon_class = RC::to_utf8_string(weapon->GetPathName());
        if (!requested_weapon_class.empty() && weapon_class != requested_weapon_class)
            return refuse("native_inventory_take_ammo_refused_weapon_class");

        context.weapon = weapon;
        const bool stored = inventory.equipment_index >= 0;
        TakeAmmoHeld equipped_weapon;
        if (!equipped_weapon.bind(context, inventory, *firearm, selection.expected))
            return refuse("native_inventory_take_ammo_refused_held_weapon");
        auto* held = equipped_weapon.actor;

        auto* property = inventory.backpack;
        auto* live_array = property->ContainerPtrToValuePtr<void>(context.save);
        auto* host_array = local ? nullptr : property->ContainerPtrToValuePtr<void>(context.stock);
        auto* flags = local ? nullptr : field<Unreal::FMapProperty>(context.stock, STR("Flags"));
        if ((!local && !flags) || Unreal::FScriptArrayHelper(property, live_array).Num() >= max_inventory)
            return refuse("native_inventory_take_ammo_refused_backpack");

        StockSplit split;
        if (!split.bind(context.pawn, row_type))
            return refuse("native_inventory_take_ammo_refused_stock_parameters");

        using Value = std::unique_ptr<void, PropertyDeleter>;
        Value original(property->AllocateAndInitializeValue(), {property});
        Value proposed(property->AllocateAndInitializeValue(), {property});
        Value host_before(host_array ? property->AllocateAndInitializeValue() : nullptr, {property});
        Value flags_before(flags ? flags->AllocateAndInitializeValue() : nullptr, {flags});
        Value expected_weapon(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        Value stored_before(stored ? inventory.type->AllocateAndInitializeValue() : nullptr, {inventory.type});
        if (!original || !proposed || (!local && (!host_before || !flags_before)) ||
            !expected_weapon || (stored && !stored_before))
            return refuse("native_inventory_take_ammo_refused_storage");
        auto* host_flags = flags ? flags->ContainerPtrToValuePtr<void>(context.stock) : nullptr;
        property->CopyCompleteValue(original.get(), live_array);
        property->CopyCompleteValue(proposed.get(), live_array);
        if (host_array) property->CopyCompleteValue(host_before.get(), host_array);
        if (host_flags) flags->CopyCompleteValue(flags_before.get(), host_flags);
        if (stored) inventory.type->CopyCompleteValue(stored_before.get(), inventory.item);
        const auto stored_row = [&] {
            Unreal::FScriptArrayHelper loadout(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
            if (!stored || inventory.equipment_index >= loadout.Num()) return static_cast<void*>(nullptr);
            return static_cast<void*>(loadout.GetRawPtr(inventory.equipment_index));
        };
        const auto scope_unchanged = [&] {
            if constexpr (local) return ordinary ? ordinary_inventory_current(context, *ordinary) : local_inventory_current(context);
            return ownership_current(context) && property->Identical(host_before.get(), host_array) &&
                flags->Identical(flags_before.get(), host_flags);
        };

        const auto did_split = split.run(context.pawn, inventory.item, 1);
        if (!scope_unchanged() || !property->Identical(original.get(), live_array) ||
            (stored && (stored_row() != inventory.item || !inventory.type->Identical(stored_before.get(), inventory.item))))
            return refuse("mutation_unverified_native_inventory_take_ammo_stock_call");
        auto* extracted = split.moved();
        auto* unloaded = split.left();
        const auto stock_guid = inventory.identity(extracted);
        const auto empty_weight = weight->GetPropertyValueInContainer(unloaded);
        auto* ammo_class = Unreal::Cast<Unreal::UClass>(inventory.row_class(extracted));
        const auto* stock_round = bolt ? bolt_unload_round(ammo_class) : stock_ammo_class(ammo_class);
        const bool exact_ammo = (bolt ? stock_round != nullptr : saved_round && saved_round->ammo == ammo_class) &&
            (!stock_round || ammo_item_row_matches(ammo_class, *stock_round));
        AmmoStackSchema stock_ammo;
        // The stock split reads the exact saved ammo row, including a bolt-action's alternate load.
        if (!did_split || !exact_ammo ||
            !stock_ammo.read(ammo_class, inventory) || !stock_ammo.qualifies(selection.expected) ||
            (held && (mounted_ammo(held) != ammo_class || (bolt && !bolt_round(held, ammo_class, stock_projectile(held)))))
            || stock_guid == Guid{} || stock_guid == context.guid
            || inventory.row_class(unloaded) != weapon
            || inventory.ammo->GetPropertyValueInContainer(extracted) != selection.expected
            || inventory.ammo->GetPropertyValueInContainer(unloaded) != 0 || !std::isfinite(empty_weight) || empty_weight < 0
            || !stock_ammo.totals_match(extracted, selection.expected))
            return refuse("native_inventory_take_ammo_refused_stock_result");
        auto ammo_path = RC::to_utf8_string(ammo_class->GetPathName());
        if (!requested_ammo_class.empty() && ammo_path != requested_ammo_class)
            return refuse("native_inventory_take_ammo_refused_ammo_class");
        inventory.type->CopyCompleteValue(expected_weapon.get(), inventory.item);
        inventory.ammo->SetPropertyValueInContainer(expected_weapon.get(), 0);
        weight->SetPropertyValueInContainer(expected_weapon.get(), empty_weight);
        if (!inventory.type->Identical(expected_weapon.get(), unloaded))
            return refuse("native_inventory_take_ammo_refused_weapon_identity");
        if constexpr (local) selection.created = stock_guid;
        auto distinct = context;
        distinct.guid = selection.created;
        Inventory collision;
        if (!locate(distinct, collision).empty() || collision.item)
            return refuse("native_inventory_take_ammo_refused_guid_collision");
        const auto& guid = selection.created;
        silverfish::native_guest_item::TakeAmmoResult receipt{true, "unloaded", selection.expected, 0, selection.expected,
            inventory.equipment_index, std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]),
            std::move(ammo_path), std::move(weapon_class)};
        std::optional<TakeAmmoBeforeImage> rollback;
        if constexpr (local)
        {
            if (ordinary)
            {
                const auto loaded_weight = weight->GetPropertyValueInContainer(inventory.item);
                const auto held_weight = held ? equipped_weapon.weight->GetPropertyValueInContainer(held) : loaded_weight;
                if (!std::isfinite(loaded_weight) || loaded_weight < 0 || !std::isfinite(held_weight) || held_weight < 0)
                    return refuse("native_inventory_take_ammo_refused_weapon_weight");
                rollback.emplace(TakeAmmoBeforeImage{context.pawn, context.save, weapon, ammo_class, held,
                    std::string(ordinary->session), std::string(ordinary->visit), std::string(ordinary->scope),
                    context.guid, selection.created, selection.expected, loaded_weight, empty_weight, held_weight});
            }
        }

        Unreal::FScriptArrayHelper staged(property, proposed.get());
        const auto inserted = staged.AddValue();
        if (!stored) inventory.type->CopyCompleteValue(staged.GetRawPtr(inventory.backpack_index), unloaded);
        inventory.set_identity(extracted, selection.created);
        inventory.type->CopyCompleteValue(staged.GetRawPtr(inserted), extracted);
        if ((!stored && !inventory.type->Identical(staged.GetRawPtr(inventory.backpack_index), unloaded))
            || !inventory.type->Identical(staged.GetRawPtr(inserted), extracted))
            return refuse("native_inventory_take_ammo_refused_staging");
        property->CopyCompleteValue(live_array, proposed.get());
        if (stored) inventory.type->CopyCompleteValue(inventory.item, unloaded);
        if (!scope_unchanged() || !property->Identical(proposed.get(), live_array) ||
            (stored && (stored_row() != inventory.item || !inventory.type->Identical(expected_weapon.get(), inventory.item))))
        {
            if (scope_unchanged() && (!stored || stored_row() == inventory.item))
            {
                property->CopyCompleteValue(live_array, original.get());
                if (stored) inventory.type->CopyCompleteValue(inventory.item, stored_before.get());
                if (property->Identical(original.get(), live_array) &&
                    (!stored || inventory.type->Identical(stored_before.get(), inventory.item)))
                    return refuse("native_inventory_take_ammo_refused_rolled_back");
            }
            return refuse("mutation_unverified_native_inventory_take_ammo_commit");
        }
        const Unreal::FWeakObjectPtr held_actor{held};
        equipped_weapon.set(0, empty_weight);
        if (!scope_unchanged() || !property->Identical(proposed.get(), live_array) ||
            (stored && (!stored_row() || !inventory.type->Identical(expected_weapon.get(), stored_row()))) ||
            (held && (held_actor.Get() != held || object(context.pawn, STR("EquipedItem")) != held ||
                       equipped_weapon.rounds->GetPropertyValueInContainer(held) != 0 ||
                       equipped_weapon.weight->GetPropertyValueInContainer(held) != empty_weight)))
            return refuse("mutation_unverified_native_inventory_take_ammo_commit");
        if (rollback)
        {
            recent_take_ammo[next_take_ammo_before_image] = std::move(*rollback);
            next_take_ammo_before_image = (next_take_ammo_before_image + 1) % recent_take_ammo.size();
        }
        return receipt;
    }

    template <bool local>
    int take_ammo(const Lua& lua)
    {
        Context context;
        StackSplit selection;
        const bool qualified = local ? read_local_stack_selection(lua, context, selection, true)
            : resolve(lua, context, nullptr, nullptr, &selection, true).empty();
        if (!qualified) return result(lua, false, "native_inventory_take_ammo_refused_owner_or_selection");
        const auto receipt = take_ammo_transaction<local>(context, selection);
        if (!receipt.accepted) return result(lua, false, receipt.status);
        proof(lua, true, receipt.status, receipt.before, receipt.remaining);
        lua.set_integer(receipt.taken);
        lua.set_string(receipt.ammo_class);
        lua.set_string(receipt.weapon_class);
        if constexpr (local)
        {
            lua.set_string(receipt.created_guid);
            lua.set_integer(receipt.equipment_index);
            return 9;
        }
        return 7;
    }

    template <Operation operation, bool underbarrel = false>
    int run(const Lua& lua)
    {
        constexpr bool reports_ammo = operation == Operation::Inspect || operation == Operation::Fire ||
                                      operation == Operation::Disarm;
        const auto fail = [&](std::string_view error) {
            if constexpr (operation == Operation::Reload) return reload_proof(lua, false, error);
            return reports_ammo ? proof(lua, false, error, -1, -1, operation == Operation::Fire ? 0 : -1)
                                : result(lua, false, error);
        };
        if constexpr (operation == Operation::Seed || operation == Operation::SeedAmmo || operation == Operation::Disarm)
        {
            if (!env("SILVERFISH_COOP_NATIVE_FIXTURES")) return fail("native_guest_weapon_fixtures_disabled");
        }
        Context context;
        SeedSelection seed_selection;
        ShotView shot_view;
        std::string reload_round;
        if (const auto error = resolve(lua, context, operation == Operation::Seed ? &seed_selection : nullptr,
                                       nullptr, nullptr, false, nullptr, operation == Operation::Fire ? &shot_view : nullptr,
                                       operation == Operation::Reload ? &reload_round : nullptr);
            !error.empty()) return fail(error);
        if constexpr (operation != Operation::Inspect)
            if (std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == context.pawn;
            })) return fail("native_guest_smg_hold_busy");
        Inventory inventory;
        if constexpr (operation == Operation::Seed || operation == Operation::SeedAmmo)
        {
            const profiles::StockAmmo* reserve = nullptr;
            if constexpr (operation == Operation::SeedAmmo)
            {
                reserve = reserve_fixture_profile(context);
                if (!reserve) return fail("stock_guest_ammo_fixture_profile_unqualified");
            }
            const auto path = reserve ? reserve->item : seed_selection.path;
            auto* expected_class = find<Unreal::UClass>(path);
            if (!expected_class || (operation == Operation::Seed && !qualified_weapon(expected_class) &&
                !qualified_blowtorch(expected_class) && !qualified_melee_item(expected_class, crowbar_path) &&
                !throwable_projectile(expected_class, expected_class->GetClassDefaultObject().Get())))
                return fail(operation == Operation::SeedAmmo ? "stock_guest_ammo_fixture_class_unavailable"
                                                             : "stock_guest_weapon_class_unavailable");
            if (const auto error = locate(context, inventory, expected_class); !error.empty()) return fail(error);
            return seed(lua, context, inventory, expected_class, reserve, seed_selection.full_magazine);
        }
        if (const auto error = locate(context, inventory); !error.empty()) return fail(error);
        if (!inventory.item) return fail("owned_guest_weapon_guid_required");
        auto* row_class = inventory.row_class(inventory.item);
        if constexpr (operation == Operation::EquipOldPipe)
        {
            context.weapon = qualified_old_pipe(row_class, context, true);
            return context.weapon ? equip(lua, context, inventory) : fail("stock_guest_old_pipe_class_unqualified");
        }
        context.weapon = qualified_weapon(row_class);
        if constexpr (operation == Operation::Equip || operation == Operation::Inspect)
        {
            if (!context.weapon) context.weapon = qualified_camera(row_class);
            if (!context.weapon) context.weapon = qualified_old_pipe(row_class, context);
            if (!context.weapon) context.weapon = qualified_blowtorch(row_class);
            if (!context.weapon) context.weapon = qualified_melee_item(row_class, crowbar_path);
            if (!context.weapon) context.weapon = qualified_melee_item(row_class, spade_path);
            if constexpr (operation == Operation::Inspect)
            {
                auto* item_type = Unreal::Cast<Unreal::UClass>(row_class);
                if (!context.weapon && item_type && throwable_projectile(item_type, item_type->GetClassDefaultObject().Get()))
                    context.weapon = item_type;
            }
        }
        if (!context.weapon) return fail("guest_weapon_class_unqualified");
        if constexpr (operation == Operation::Equip) return equip(lua, context, inventory);
        if constexpr (operation == Operation::Inspect)
            return underbarrel ? inspect_underbarrel(lua, context, inventory) : inspect(lua, context, inventory);
        if constexpr (operation == Operation::Reload) return reload(lua, context, inventory, underbarrel, reload_round);
        return fire(lua, context, inventory, operation == Operation::Disarm, shot_view, underbarrel);
    }
}

std::optional<silverfish::native_guest_item::EquipmentSelection> silverfish::native_guest_item::observe_local_equipment_selection(
    Unreal::UObject* pawn, const Unreal::UObject* expected_save)
{
    if (!Unreal::IsInGameThreadRaw() || !live(pawn) || !expected_save) return {};
    auto* role = field<Unreal::FByteProperty>(pawn, STR("Role"));
    if (!role || role->GetPropertyValueInContainer(pawn) != 2) return {};
    auto* actor = object(pawn, STR("EquipedItem"));
    if (!authority(actor)) return {};
    Context context;
    context.pawn = pawn;
    context.save = object(pawn, STR("Save"));
    context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
    context.instance = object(context.world, STR("OwningGameInstance"));
    if (context.save != expected_save || !live(context.save) || !live(context.world) ||
        object(context.instance, STR("SaveSlot_Ref")) != context.save ||
        static_cast<Unreal::AActor*>(actor)->GetWorld() != context.world ||
        object(actor, STR("Owner")) != pawn || object(actor, STR("Instigator")) != pawn ||
        object(actor, STR("User")) != pawn || !boolean(actor, STR("HeldByPlayer"), true)) return {};

    // Travel and reconnect can restore the held actor before the co-op pawn
    // is scoped. Read the current stock slot when its pawn or actor changes.
    if (local_selection.pawn.Get() != pawn || local_selection.save.Get() != context.save ||
        local_selection.actor.Get() != actor)
    {
        if (selection_sequence >= (1ULL << 53) - 1) return {};
        Inventory inventory;
        if (!bind_inventory(context, inventory).empty()) return {};
        const auto index = inventory.selected->GetPropertyValueInContainer(context.save);
        Unreal::FScriptArrayHelper slots(
            inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (index < 0 || index >= quick_slots || slots.Num() < quick_slots || slots.Num() > max_inventory) return {};
        auto* row = slots.GetRawPtr(index);
        const auto guid = inventory.identity(row);
        if (guid == Guid{} || inventory.row_class(row) != actor->GetClassPrivate()) return {};
        local_selection = {pawn, context.save, actor, guid, ++selection_sequence};
    }
    const auto& guid = local_selection.guid;
    return EquipmentSelection{
        local_selection.sequence, std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]), actor};
}

silverfish::native_guest_item::DetachedEquipmentSelection silverfish::native_guest_item::select_detached_equipment(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid)
{
    Context context;
    if (!Unreal::IsInGameThreadRaw() || !pawn || !save || !parse_guid(guid, context.guid) ||
        !bind_detached_owner(context, pawn, save).empty()) return {false, "native_guest_selection_refused_owner"};
    return select_equipment(context);
}

silverfish::native_guest_item::DetachedReload silverfish::native_guest_item::reload_detached(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid, bool underbarrel,
    std::string_view requested_round)
{
    Context context;
    if (!Unreal::IsInGameThreadRaw() || !pawn || !save || !parse_guid(guid, context.guid) ||
        !bind_detached_owner(context, pawn, save).empty()) return {false, "guest_weapon_refused_detached_save"};
    if (std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
            return hold.fenced && hold.pawn.Get() == context.pawn;
        })) return {false, "native_guest_smg_hold_busy"};
    Inventory inventory;
    if (!locate(context, inventory).empty() || !inventory.item) return {false, "owned_guest_weapon_guid_required"};
    context.weapon = qualified_weapon(inventory.row_class(inventory.item));
    if (!context.weapon) return {false, "guest_weapon_class_unqualified"};
    return reload_stock(context, inventory, underbarrel, requested_round, true);
}

Unreal::UClass* silverfish::native_guest_item::stock_resident_projectile(Unreal::UObject* receiver, int& expected_births,
    bool& direct_contact)
{
    if (!Unreal::IsInGameThreadRaw() || !live(receiver)) return nullptr;
    const auto firearm = resident_firearm(receiver->GetClassPrivate());
    const auto round = firearm ? resident_loaded_round(receiver, *firearm) : std::nullopt;
    if (!round) return nullptr;
    expected_births = round->projectile_count;
    direct_contact = resident_direct_projectile(round->projectile);
    return round->projectile;
}

// One-based index in the shared build's direct-ammunition table. Never
// resolve a network-supplied class name or invent a missing inventory row.
int silverfish::native_guest_item::direct_round_id(Unreal::UClass* projectile, int count)
{
    if (!Unreal::IsInGameThreadRaw() || !live(projectile)) return 0;
    for (std::size_t i = 0; i < resident_direct_ammo.size(); ++i)
    {
        const auto* round = resident_direct_ammo[i];
        if (round->projectile_count == count && find<Unreal::UClass>(round->projectile) == projectile)
            return static_cast<int>(i + 1);
    }
    return 0;
}

silverfish::native_guest_item::DetachedShot silverfish::native_guest_item::reported_direct_round(
    int id, int before, int after)
{
    if (!Unreal::IsInGameThreadRaw() || id <= 0 || static_cast<std::size_t>(id) > resident_direct_ammo.size() ||
        before < 1 || after != before - 1) return {};
    const auto* round = resident_direct_ammo[id - 1];
    auto* base = find<Unreal::UClass>(projectile_path);
    auto* projectile = find<Unreal::UClass>(round->projectile);
    if (!projectile && base)
        projectile = load_inventory_class(RC::to_utf8_string(round->projectile), base);
    if (!base || !live(projectile) || !projectile->IsChildOf(base)) return {};
    return {true, "reported", before, after, projectile, round->projectile_count};
}

silverfish::native_guest_item::DetachedShot silverfish::native_guest_item::debit_detached_shot(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid, int before, int after)
{
    if (!Unreal::IsInGameThreadRaw() || !pawn || !save || before < 1 || after != before - 1)
        return {false, "native_weapon_shot_invalid_debit"};
    Context context;
    if (!parse_guid(guid, context.guid) || !bind_detached_owner(context, pawn, save).empty())
        return {false, "native_weapon_shot_owner_unavailable"};
    Inventory inventory;
    if (!locate(context, inventory).empty() || !inventory.item)
        return {false, "native_weapon_shot_item_unavailable"};
    const auto firearm = resident_firearm(inventory.row_class(inventory.item));
    if (!firearm) return {false, "native_weapon_shot_receiver_unavailable"};
    context.weapon = firearm->weapon;
    const auto round = resident_saved_round(*firearm, inventory);
    auto* defaults = context.weapon->GetClassDefaultObject().Get();
    auto* magazine = field<Unreal::FIntProperty>(defaults, STR("MagSize"));
    auto* receiver = equipped(context, inventory);
    auto* rounds = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
    const auto mounted = receiver ? resident_loaded_round(receiver, *firearm) : std::nullopt;
    if (!round || !magazine || (receiver && (!rounds || !mounted || mounted->ammo != round->ammo ||
        mounted->projectile != round->projectile || !mounted_payload_matches(receiver, inventory))))
        return {false, "native_weapon_shot_round_unavailable"};
    const int capacity = magazine->GetPropertyValueInContainer(defaults);
    const int stored = inventory.ammo->GetPropertyValueInContainer(inventory.item);
    const int mounted_count = rounds ? rounds->GetPropertyValueInContainer(receiver) : stored;
    if (before > capacity || stored < 0 || stored > capacity || mounted_count < 0 || mounted_count > capacity)
        return {false, "native_weapon_shot_magazine_changed"};

    // The scoped, ordered shot receipt already protects against duplicate input.
    // A missed prior action must not invalidate every subsequent impact until
    // the next reload. Reconcile this same item's two mirrors to the owner's
    // absolute count. Reserve stacks are independent of a shot.
    MagazineMass mass;
    AmmoStackSchema ammunition;
    if (ammunition.read(round->ammo, inventory))
        mass.bind(inventory, receiver, (after - stored) * ammunition.unit_weight);

    const auto commit = [&](bool rollback) {
        const int held_value = rollback ? mounted_count : after;
        const int saved_value = rollback ? stored : after;
        if (rounds) rounds->SetPropertyValueInContainer(receiver, held_value);
        inventory.ammo->SetPropertyValueInContainer(inventory.item, saved_value);
        return mass.apply(inventory, receiver, rollback) &&
            (!rounds || rounds->GetPropertyValueInContainer(receiver) == held_value) &&
            inventory.ammo->GetPropertyValueInContainer(inventory.item) == saved_value;
    };
    if (commit(false))
        return {true, "fired", before, after, round->projectile, round->projectile_count};
    return {false, commit(true) ? "native_weapon_shot_debit_rolled_back" : "mutation_unverified_guest_weapon_shot"};
}

namespace
{
    struct ReloadReserve
    {
        std::int32_t units{};
        std::vector<ReserveStack> stacks;
    };

    struct LocalReload
    {
        Unreal::FWeakObjectPtr pawn, save, receiver, ammo, selected;
        std::string guid;
        int loaded{}, capacity{};
        ReloadReserve reserve, alternate;
    };

    thread_local LocalReload local_reload;

    bool capture_reload_reserve(const Context& context, const Inventory& inventory, Unreal::UClass* ammo,
        ReloadReserve& sample)
    {
        AmmoStackSchema schema;
        if (!schema.read(ammo, inventory) || !snapshot_reserve(context, inventory, ammo, sample.stacks, sample.units))
            return false;
        Unreal::FScriptArrayHelper rows(inventory.backpack,
            inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        return std::ranges::all_of(sample.stacks, [&](const ReserveStack& stack) {
            return schema.qualifies(stack.units) && schema.totals_match(rows.GetRawPtr(stack.index), stack.units);
        });
    }

    std::optional<LocalReload> capture_local_reload(Unreal::UObject* pawn, Unreal::UObject* save,
        std::string_view guid, Inventory& inventory, Unreal::UClass* alternate, bool starting)
    {
        Context context;
        if (!Unreal::IsInGameThreadRaw() || !parse_guid(guid, context.guid) ||
            !bind_hydrated_inventory_owner(context, pawn, save) || (starting && !ready_pawn(context))) return {};
        auto* receiver = object(pawn, STR("EquipedItem"));
        if (!live(receiver)) return {};
        const auto firearm = resident_firearm(receiver->GetClassPrivate());
        if (!firearm || !resident_loaded_round(receiver, *firearm)) return {};
        context.weapon = firearm->weapon;
        if (!locate(context, inventory).empty() || !inventory.item ||
            equipped(context, inventory) != receiver) return {};
        auto* ammo = mounted_ammo(receiver);
        auto* rounds = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
        auto* capacity = field<Unreal::FIntProperty>(receiver, STR("MagSize"));
        if (!live(ammo) || !rounds || !capacity || !mounted_payload_matches(receiver, inventory)) return {};

        const auto loaded = rounds->GetPropertyValueInContainer(receiver);
        const auto size = capacity->GetPropertyValueInContainer(receiver);
        if (size < 1 || size > 4096 || loaded < 0 || loaded > size ||
            inventory.ammo->GetPropertyValueInContainer(inventory.item) != loaded) return {};
        LocalReload sample{pawn, save, receiver, ammo, {}, std::string{guid}, loaded, size};
        if (!capture_reload_reserve(context, inventory, ammo, sample.reserve)) return {};
        if (alternate && alternate != ammo)
        {
            if (starting)
            {
                const auto round = resident_selectable_round(RC::to_utf8_string(alternate->GetPathName()), *firearm);
                if (!round || round->ammo != alternate || !round->row.data) return {};
                auto* payload = field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name);
                if (!weapon_data(payload, inventory.item).data) return {};
            }
            if (!capture_reload_reserve(context, inventory, alternate, sample.alternate)) return {};
        }
        return sample;
    }

    std::string observed_reload_debits(const ReloadReserve& before, const ReloadReserve& after)
    {
        if (before.units == after.units) return "-";
        auto remaining = after.stacks.begin();
        auto debits = before.stacks;
        for (auto& stack : debits)
        {
            if (remaining == after.stacks.end() || remaining->guid != stack.guid)
                stack.debit = stack.units;
            else
            {
                if (remaining->units > stack.units) return {};
                stack.debit = stack.units - remaining->units;
                ++remaining;
            }
        }
        return remaining == after.stacks.end() ? reload_debit_rows(debits) : std::string{};
    }

    std::string observed_reload_credits(Unreal::UObject* save, const Inventory& inventory,
        const ReloadReserve& before, const ReloadReserve& after, int returned)
    {
        if (after.units - before.units != returned) return {};
        auto previous = before.stacks.begin();
        std::string result;
        Unreal::FScriptArrayHelper rows(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(save));
        std::size_t changes{};
        for (const auto& stack : after.stacks)
        {
            int count{};
            if (previous != before.stacks.end() && previous->guid == stack.guid)
            {
                count = previous++->units;
                if (count > stack.units) return {};
                if (count == stack.units) continue;
            }
            if (++changes > max_reload_debits) return {};
            if (!result.empty()) result.push_back(';');
            const auto& [a, b, c, d] = stack.guid;
            result.append(std::format("{:08X}{:08X}{:08X}{:08X},{},{},", a, b, c, d, count, stack.units));
            if (count)
                result.push_back('-');
            else
            {
                const auto row = silverfish::loot_escrow::export_stock_inventory_row(save, inventory.type,
                    rows.GetRawPtr(stack.index));
                if (!row || row->text.size() > max_container_row_text) return {};
                for (const unsigned char byte : row->text)
                {
                    result.push_back(bootstrap_character_hex[byte >> 4]);
                    result.push_back(bootstrap_character_hex[byte & 15]);
                }
            }
            if (result.size() > silverfish::native_guest_item::resident_reload_body_limit) return {};
        }
        if (previous != before.stacks.end()) return {};
        return result.empty() ? "-" : std::move(result);
    }
}

bool silverfish::native_guest_item::begin_local_reload(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid, Unreal::UClass* selected)
{
    Inventory inventory;
    auto before = capture_local_reload(pawn, save, guid, inventory, selected, true);
    if (!before) return false;
    const auto slots = selected ? before->capacity : before->capacity - before->loaded;
    const auto& reserve = selected ? before->alternate : before->reserve;
    if (!reserve.units || slots <= 0 ||
        std::min(reserve.stacks.size(), static_cast<std::size_t>(slots)) > max_reload_debits) return false;
    if (selected)
    {
        if (before->loaded > static_cast<int>(max_reload_debits)) return false;
        before->selected = selected;
    }
    local_reload = std::move(*before);
    return true;
}

std::string silverfish::native_guest_item::read_local_reload(Unreal::UObject* pawn, Unreal::UObject* save)
{
    const auto& before = local_reload;
    auto* receiver = before.receiver.Get();
    auto* ammo = Unreal::Cast<Unreal::UClass>(before.ammo.Get());
    if (!pawn || !save || before.pawn.Get() != pawn || before.save.Get() != save ||
        !receiver || !ammo || object(pawn, STR("EquipedItem")) != receiver) return {};
    auto* selected = Unreal::Cast<Unreal::UClass>(before.selected.Get());
    const auto* expected = selected ? selected : ammo;
    if (mounted_ammo(receiver) != expected) return {};
    auto* count = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
    if (!count || (!selected && count->GetPropertyValueInContainer(receiver) <= before.loaded)) return {};
    Inventory inventory;
    auto after = capture_local_reload(pawn, save, before.guid, inventory, selected ? ammo : nullptr, false);
    const auto loaded = selected ? 0 : before.loaded;
    const auto& reserve = selected ? before.alternate : before.reserve;
    if (!after || after->ammo.Get() != expected || after->receiver.Get() != receiver ||
        after->loaded < loaded || after->loaded - loaded != reserve.units - after->reserve.units) return {};

    const auto rows = observed_reload_debits(reserve, after->reserve);
    if (rows.empty()) return {};
    auto body = std::format("{}|{}|{}|{}|{}|{}|{}", before.guid, RC::to_utf8_string(expected->GetPathName()), loaded,
        after->loaded, reserve.units, after->reserve.units, rows);
    if (selected)
    {
        auto credits = observed_reload_credits(save, inventory, before.reserve, after->alternate, before.loaded);
        if (credits.empty()) return {};
        body.append(std::format("|{}|{}|{}", RC::to_utf8_string(ammo->GetPathName()), before.loaded, credits));
        // The change of type and ejection can precede the stock refill. Publish
        // them immediately so a holster or interruption cannot lose the result.
        after->alternate = {};
    }
    if (body.size() > resident_reload_body_limit) return {};
    local_reload = std::move(*after);
    return body;
}

void silverfish::native_guest_item::clear_local_reload()
{
    local_reload = {};
}

namespace
{
    bool stage_reload_credits(const Context& context, const Inventory& inventory, Unreal::FScriptArrayHelper& staged,
        Unreal::UClass* ammo, std::span<const silverfish::native_guest_item::ReloadAmmoCredit> credits, int returned)
    {
        AmmoStackSchema schema;
        if (credits.size() > max_reload_debits || !schema.read(ammo, inventory)) return false;
        std::set<Guid> used;
        std::int64_t added{};
        for (const auto& credit : credits)
        {
            auto key = context;
            if (!parse_guid(credit.guid, key.guid) || !used.insert(key.guid).second || credit.before < 0 ||
                credit.after <= credit.before || !schema.qualifies(credit.after)) return false;
            Inventory prior;
            if (!locate(key, prior, ammo).empty()) return false;
            if (credit.before > 0)
            {
                if (!credit.row.empty() || prior.backpack_index < 0 ||
                    inventory.ammo->GetPropertyValueInContainer(prior.item) != credit.before ||
                    !schema.totals_match(prior.item, credit.before)) return false;
                auto* row = staged.GetRawPtr(prior.backpack_index);
                inventory.ammo->SetPropertyValueInContainer(row, credit.after);
                schema.set_totals(row, credit.after);
            }
            else
            {
                if (prior.item) return false;
                const auto text = decode_container_row(credit.row);
                auto* row = staged.GetRawPtr(staged.AddValue());
                if (!import_bootstrap_row(context, inventory, row, key.guid, ammo, text) ||
                    inventory.ammo->GetPropertyValueInContainer(row) != credit.after ||
                    !schema.totals_match(row, credit.after)) return false;
            }
            added += credit.after - credit.before;
        }
        return added == returned;
    }
}

std::string_view silverfish::native_guest_item::apply_detached_reload(Unreal::UObject* pawn, Unreal::UObject* save,
    const ReloadTransfer& reload)
{
    const bool switched = !reload.previous_ammo.empty();
    if (!Unreal::IsInGameThreadRaw() || reload.rounds_before < 0 || reload.rounds_after > 4096 ||
        reload.rounds_after < reload.rounds_before || reload.reserve_after < 0 ||
        reload.reserve_after > reload.reserve_before ||
        reload.reserve_before - reload.reserve_after != reload.rounds_after - reload.rounds_before ||
        (switched ? reload.rounds_before != 0 || reload.previous_rounds < 0 || reload.previous_rounds > 4096 ||
                     reload.previous_ammo == reload.ammo_class
                  : reload.rounds_after == reload.rounds_before || !reload.returned.empty()))
        return "native_weapon_reload_payload";

    Context context;
    if (!parse_guid(reload.guid, context.guid) || !bind_detached_owner(context, pawn, save).empty())
        return "native_weapon_shot_owner_unavailable";
    Inventory inventory;
    if (!locate(context, inventory).empty() || !inventory.item)
        return "native_weapon_reload_item_unavailable";
    const auto firearm = resident_firearm(inventory.row_class(inventory.item));
    if (!firearm) return "native_weapon_reload_receiver_unavailable";
    context.weapon = firearm->weapon;
    const auto round = resident_saved_round(*firearm, inventory);
    const auto selected = switched ? resident_selectable_round(reload.ammo_class, *firearm) : round;
    auto* old_ammo = round ? round->ammo : nullptr;
    auto* ammo = selected ? selected->ammo : nullptr;
    const auto old_loaded = switched ? reload.previous_rounds : reload.rounds_before;
    auto* receiver = equipped(context, inventory);
    auto* rounds = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
    auto* defaults = context.weapon->GetClassDefaultObject().Get();
    auto* magazine = receiver ? receiver : defaults;
    auto* capacity = field<Unreal::FIntProperty>(magazine, STR("MagSize"));
    AmmoStackSchema stack_schema;
    if (!old_ammo || RC::to_utf8_string(old_ammo->GetPathName()) != (switched ? reload.previous_ammo : reload.ammo_class) ||
        !selected || !stack_schema.read(ammo, inventory) ||
        !capacity || std::max(old_loaded, reload.rounds_after) > capacity->GetPropertyValueInContainer(magazine) ||
        inventory.ammo->GetPropertyValueInContainer(inventory.item) != old_loaded ||
        (receiver && (!rounds || rounds->GetPropertyValueInContainer(receiver) != old_loaded ||
            mounted_ammo(receiver) != old_ammo || !mounted_payload_matches(receiver, inventory))))
        return "native_weapon_reload_magazine_changed";

    std::vector<ReserveStack> stacks;
    int reserve{};
    if (!snapshot_reserve(context, inventory, ammo, stacks, reserve) || reserve != reload.reserve_before)
        return "native_weapon_reload_reserve_changed";
    const auto debit = reserve - reload.reserve_after;
    if (debit ? !match_reload_debits(stacks, stack_schema, reload.stacks, debit) : !reload.stacks.empty())
        return "native_weapon_reload_reserve_changed";

    // Check both stores before publishing their changes. There are no stock
    // reload, animation, or disk callbacks on the host settlement path.
    auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(save);
    using Value = std::unique_ptr<void, PropertyDeleter>;
    const Value previous(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    const Value staged(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    if (!previous || !staged) return "native_weapon_reload_reserve_unavailable";
    inventory.backpack->CopyCompleteValue(previous.get(), bag);
    inventory.backpack->CopyCompleteValue(staged.get(), bag);
    Unreal::FScriptArrayHelper staged_rows(inventory.backpack, staged.get());
    if (switched && !stage_reload_credits(context, inventory, staged_rows, old_ammo, reload.returned, old_loaded))
        return "native_weapon_reload_return_changed";
    apply_reload_debits(staged_rows, inventory, stack_schema, stacks);
    if (staged_rows.Num() > max_inventory) return "native_weapon_reload_reserve_unavailable";

    auto* type = switched ? field<Unreal::FStructProperty>(inventory.type->GetStruct().Get(), payload_name) : nullptr;
    auto* receiver_data = type ? field<Unreal::FStructProperty>(receiver, STR("DataStruct")) : nullptr;
    auto* receiver_round = type ? field<Unreal::FStructProperty>(receiver, STR("AmmoType")) : nullptr;
    const Value old_item(type ? inventory.type->AllocateAndInitializeValue() : nullptr, {inventory.type});
    const Value new_item(type ? inventory.type->AllocateAndInitializeValue() : nullptr, {inventory.type});
    const Value old_round(receiver_round ? receiver_round->AllocateAndInitializeValue() : nullptr, {receiver_round});
    const void* new_round{};
    if (switched)
    {
        auto* defaults_ammo = ammo->GetClassDefaultObject().Get();
        auto* defaults_handle = field<Unreal::FStructProperty>(defaults_ammo, STR("AmmoType"));
        if (!type || !old_item || !new_item || !selected->row.data || !defaults_handle)
            return "native_weapon_reload_switch_schema";
        inventory.type->CopyCompleteValue(old_item.get(), inventory.item);
        inventory.type->CopyCompleteValue(new_item.get(), inventory.item);
        const auto loaded = weapon_data(type, new_item.get());
        auto* handle = field<Unreal::FStructProperty>(loaded.type, weapon_ammo_handle_name);
        if (!handle || handle->GetStruct().Get() != defaults_handle->GetStruct().Get())
            return "native_weapon_reload_switch_schema";
        handle->CopyCompleteValue(handle->ContainerPtrToValuePtr<void>(loaded.data),
            defaults_handle->ContainerPtrToValuePtr<void>(defaults_ammo));
        if (receiver)
        {
            new_round = selected->row.data;
            if (!old_round || !receiver_data || receiver_data->GetStruct().Get() != type->GetStruct().Get() ||
                receiver_round->GetStruct().Get() != selected->row.table->GetRowStruct().Get()) return "native_weapon_reload_switch_schema";
            receiver_round->CopyCompleteValue(old_round.get(), receiver_round->ContainerPtrToValuePtr<void>(receiver));
        }
    }

    MagazineMass mass;
    AmmoStackSchema replacement_ammo;
    if (!switched || replacement_ammo.read(ammo, inventory))
    {
        const auto loaded_weight = (switched ? replacement_ammo : stack_schema).unit_weight * reload.rounds_after;
        mass.bind(inventory, receiver, loaded_weight - stack_schema.unit_weight * old_loaded);
    }

    const auto write_weapon = [&](const Inventory& target, int value, const void* item, const void* live_round,
                                  Unreal::UClass* expected, bool rollback) {
        if (item)
        {
            type->CopyCompleteValue(type->ContainerPtrToValuePtr<void>(target.item), type->ContainerPtrToValuePtr<void>(item));
            if (receiver)
            {
                receiver_data->CopyCompleteValue(receiver_data->ContainerPtrToValuePtr<void>(receiver),
                    type->ContainerPtrToValuePtr<void>(item));
                receiver_round->CopyCompleteValue(receiver_round->ContainerPtrToValuePtr<void>(receiver), live_round);
            }
        }
        target.ammo->SetPropertyValueInContainer(target.item, value);
        if (rounds) rounds->SetPropertyValueInContainer(receiver, value);
        const auto stored = item ? resident_saved_round(*firearm, target) : std::nullopt;
        const auto mounted = item && receiver ? resident_loaded_round(receiver, *firearm) : std::nullopt;
        return mass.apply(target, receiver, rollback) && target.ammo->GetPropertyValueInContainer(target.item) == value &&
            (!rounds || rounds->GetPropertyValueInContainer(receiver) == value) &&
            (!item || (stored && stored->ammo == expected &&
                (!receiver || (mounted && mounted->ammo == expected &&
                               mounted_payload_matches(receiver, target)))));
    };
    const auto publish_backpack = [&](const void* backpack) {
        inventory.backpack->CopyCompleteValue(bag, backpack);
        return inventory.backpack->Identical(bag, backpack);
    };
    if (inventory.backpack_index >= 0)
    {
        // Reserve debits can shift this row, and publishing the array invalidates its old address.
        Inventory staged_weapon = inventory;
        staged_weapon.item = nullptr;
        for (int index = 0; index < staged_rows.Num(); ++index)
        {
            auto* row = staged_rows.GetRawPtr(index);
            if (staged_weapon.identity(row) != context.guid) continue;
            if (staged_weapon.item || staged_weapon.row_class(row) != firearm->weapon)
                return "native_weapon_reload_item_unavailable";
            staged_weapon.item = row;
        }
        if (!staged_weapon.item || !write_weapon(staged_weapon, reload.rounds_after, new_item.get(), nullptr, ammo, false))
            return "native_weapon_reload_item_unavailable";
        if (publish_backpack(staged.get())) return "applied";
        return publish_backpack(previous.get()) ? "native_weapon_reload_rolled_back" : "mutation_unverified_guest_weapon_reload";
    }
    const auto commit = [&](const void* backpack, int value, const void* item, const void* live_round,
                            Unreal::UClass* expected, bool rollback) {
        const bool stored = publish_backpack(backpack);
        const bool weapon = write_weapon(inventory, value, item, live_round, expected, rollback);
        return stored && weapon;
    };
    if (commit(staged.get(), reload.rounds_after, new_item.get(), new_round, ammo, false)) return "applied";
    return commit(previous.get(), old_loaded, old_item.get(), old_round.get(), old_ammo, true) ? "native_weapon_reload_rolled_back"
                                                                                   : "mutation_unverified_guest_weapon_reload";
}

Unreal::UObject* silverfish::native_guest_item::resident_projectile_mesh(Unreal::UObject* target)
{
    if (!Unreal::IsInGameThreadRaw() || !silverfish::campaign_npc::is_authored_stock_character_npc(target)) return nullptr;
    return stock_owned_skeletal_mesh(target);
}

bool silverfish::native_guest_item::valid_resident_projectile_bone(std::string_view bone)
{
    const bool reserved = std::ranges::equal(bone, std::string_view{"none"}, [](char actual, char lower) {
        return actual == lower || actual == lower - ('a' - 'A');
    });
    return !bone.empty() && !reserved && silverfish::native_guest_melee::valid_contact_bone(bone);
}

std::string_view silverfish::native_guest_item::apply_detached_shot_contact(Unreal::UObject* pawn, Unreal::UObject* save,
    Unreal::UClass* projectile, std::string_view actor, const ShotVector& impact, const ShotVector& velocity,
    std::string_view bone, bool guest_defeat, double guest_loss)
{
    Context context;
    if (!Unreal::IsInGameThreadRaw() || !pawn || !save || !bind_detached_owner(context, pawn, save).empty())
        return "native_weapon_contact_owner_unavailable";
    return apply_resident_contact(context, projectile, actor, impact, velocity, bone, guest_defeat, guest_loss);
}

silverfish::native_guest_item::LockpickAccounting silverfish::native_guest_item::settle_detached_lockpick(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid, int before, bool spent)
{
    Context context;
    if (!Unreal::IsInGameThreadRaw() || !parse_guid(guid, context.guid) ||
        !bind_detached_owner(context, pawn, save).empty() || !ready_pawn(context))
        return {false, "stock_lockpick_refused_owner"};
    return settle_stock_lockpick(context, before, spent);
}

bool silverfish::native_guest_item::still_equipped(Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* actor)
{
    return Unreal::IsInGameThreadRaw() && live(pawn) && live(save) && live(actor) &&
        object(pawn, STR("EquipedItem")) == actor && object(pawn, STR("Save")) == save &&
        boolean(actor, STR("bActorIsBeingDestroyed"), false);
}

silverfish::native_guest_item::InventoryBootstrapCapture silverfish::native_guest_item::capture_inventory_bootstrap(
    Unreal::UObject* pawn, Unreal::UObject* expected_detached_save)
{
    if (!Unreal::IsInGameThreadRaw() || !pawn || !expected_detached_save)
        return {{}, "guest_inventory_bootstrap_host_owner"};
    Context context;
    if (!bind_detached_owner(context, pawn, expected_detached_save).empty())
        return {{}, "guest_inventory_bootstrap_host_owner"};
    Inventory inventory;
    if (!bind_inventory(context, inventory).empty()) return {{}, "guest_inventory_bootstrap_schema"};
    Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
    Unreal::FScriptArrayHelper equipment(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
    const int selected = inventory.selected->GetPropertyValueInContainer(context.save);
    if (backpack.Num() > max_inventory || equipment.Num() < quick_slots || equipment.Num() > max_bootstrap_equipment ||
        selected < -1 || selected >= equipment.Num())
        return {{}, "guest_inventory_bootstrap_layout"};
    std::set<Guid> identities;
    auto rows = bootstrap_character_record(context.save);
    if (rows.empty()) return {{}, "guest_inventory_bootstrap_character_capture"};
    const auto xp = silverfish::stock_board_contract::read_quest_xp(context.save);
    if (!xp) return {{}, "guest_inventory_bootstrap_quest_xp_capture"};
    rows.append(std::format("quest-xp\t1\t{}\t{}\n", xp->balance, xp->earned));
    const auto timed = silverfish::native_guest_consumable::capture_timed_effects(context.save, context.stock);
    if (!timed) return {{}, "guest_inventory_bootstrap_timed_effects_capture"};
    rows.append("timed-effects\t2\t").append(*timed).push_back('\n');
    auto* base = inventory.item_class->GetMetaClass().Get();
    const auto append = [&](std::size_t store, int index, const void* row) {
        const auto guid = inventory.identity(row);
        auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(row));
        if (!type) return !inventory.row_class(row) && guid == Guid{};
        if (!live(type) || !base || type == base || !type->IsChildOf(base) || guid == Guid{} ||
            !identities.insert(guid).second) return false;
        const auto name = RC::to_utf8_string(type->GetPathName());
        const auto text = inventory_item_text(context, inventory, row);
        if (!silverfish::content_paths::item_class(std::string_view{name}, 512) || !inventory_row_text(text)) return false;
        auto line = std::format("item\t{}\t{}\t{:08X}{:08X}{:08X}{:08X}\t{}\t{}\n",
            bootstrap_stores[store], index, guid[0], guid[1], guid[2], guid[3], name, text);
        if (line.size() + rows.size() > inventory_bootstrap_max_bytes) return false;
        rows.append(line);
        return true;
    };
    for (int index = 0; index < backpack.Num(); ++index)
        if (!append(0, index, backpack.GetRawPtr(index))) return {{}, "guest_inventory_bootstrap_backpack_row"};
    for (int index = 0; index < equipment.Num(); ++index)
        if (!append(1, index, equipment.GetRawPtr(index))) return {{}, "guest_inventory_bootstrap_equipment_row"};
    if (!append(2, 0, inventory.armor->ContainerPtrToValuePtr<void>(context.save)) ||
        !append(3, 0, inventory.helmet->ContainerPtrToValuePtr<void>(context.save)))
        return {{}, "guest_inventory_bootstrap_worn_row"};
    const auto carried = identities.size();
    resident_stash::Schema stashes;
    if (!stashes.bind(context.save, inventory.type) || !live(context.stock))
        return {{}, "guest_inventory_bootstrap_stash_schema"};
    Unreal::FScriptArrayHelper sites(stashes.stores, stashes.stores->ContainerPtrToValuePtr<void>(context.save));
    if (sites.Num() < 0 || sites.Num() > max_inventory) return {{}, "guest_inventory_bootstrap_stash_bounds"};
    rows.append(std::format("stash-layout\t1\t{}\t{}\n", stashes.combined->GetPropertyValueInContainer(context.stock) ? 1 : 0,
        sites.Num()));
    for (int site_index = 0; site_index < sites.Num(); ++site_index)
    {
        const auto* site = sites.GetRawPtr(site_index);
        const auto& id = stashes.identity(site);
        auto items = stashes.items(site);
        if (items.Num() < 0 || items.Num() > max_inventory) return {{}, "guest_inventory_bootstrap_stash_bounds"};
        rows.append(std::format("stash\t{:08X}{:08X}{:08X}{:08X}\t{}\n", id[0], id[1], id[2], id[3], items.Num()));
        for (int index = 0; index < items.Num(); ++index)
        {
            const auto* item = items.GetRawPtr(index);
            const auto guid = inventory.identity(item);
            auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(item));
            if (!type && !inventory.row_class(item) && guid == Guid{}) rows.append("stash-item\t-\t-\t-\n");
            else
            {
                if (!live(type) || !base || type == base || !type->IsChildOf(base) || guid == Guid{} ||
                    !identities.insert(guid).second) return {{}, "guest_inventory_bootstrap_stash_row"};
                const auto path = RC::to_utf8_string(type->GetPathName());
                const auto text = inventory_item_text(context, inventory, item);
                if (!silverfish::content_paths::item_class(std::string_view{path}, 512) || !inventory_row_text(text))
                    return {{}, "guest_inventory_bootstrap_stash_row"};
                rows.append(std::format("stash-item\t{:08X}{:08X}{:08X}{:08X}\t{}\t{}\n",
                    guid[0], guid[1], guid[2], guid[3], path, text));
            }
            if (rows.size() > inventory_bootstrap_max_bytes) return {{}, "guest_inventory_bootstrap_stash_bounds"};
        }
    }
    if (!ownership_current(context)) return {{}, "guest_inventory_bootstrap_host_owner"};
    const auto header = std::format("inventory-layout\t{}\t{}\t{}\t{}\n", backpack.Num(), equipment.Num(), selected, carried);
    if (header.size() + rows.size() > inventory_bootstrap_max_bytes) return {{}, "guest_inventory_bootstrap_bounds"};
    rows.insert(0, header);
    return {std::move(rows), {}};
}

bool silverfish::native_guest_item::inventory_bootstrap_ready(const Unreal::UObject* save)
{
    return Unreal::IsInGameThreadRaw() && save && bootstrapped_inventory.save.Get() == save;
}

namespace
{
    std::span<const int> stock_auto_equip_slots(Unreal::UObject* item)
    {
        static constexpr std::array melee{0};
        static constexpr std::array sidearm{1};
        static constexpr std::array longarm{2, 3};
        static constexpr std::array utility{4, 5, 6, 7};
        auto* type = field<Unreal::FByteProperty>(item, STR("ItemType"));
        if (!type) return {};
        switch (type->GetPropertyValueInContainer(item))
        {
        case 2: return melee;
        case 3: return sidearm;
        case 4: return longarm;
        case 5: return utility;
        default: return {};
        }
    }

    struct StockCarryWeight
    {
        Unreal::UFunction* recalculate{};
        Unreal::FDoubleProperty* weight{};

        bool bind(const Context& context)
        {
            constexpr auto name = STR("Calc_CarryWeight");
            recalculate = find<Unreal::UFunction>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"));
            weight = field<Unreal::FDoubleProperty>(context.pawn, STR("Inventory_CarryWeight"));
            return weight && recalculate && context.instance->GetFunctionByNameInChain(Unreal::FName{name}) == recalculate &&
                recalculate->GetOuterPrivate() == context.instance->GetClassPrivate() && !recalculate->GetNumParms() &&
                !recalculate->GetParmsSize() && !recalculate->GetReturnProperty() &&
                !recalculate->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net);
        }

        bool valid(const Context& context) const
        {
            const auto total = weight->GetPropertyValueInContainer(context.pawn);
            return std::isfinite(total) && total >= 0;
        }
    };
}

bool silverfish::native_guest_item::stock_pickup_auto_equip(Unreal::UWorld* world, Unreal::UObject* item)
{
    if (!live(world) || !live(item) || stock_auto_equip_slots(item).empty()) return false;
    auto* instance = object(world, STR("OwningGameInstance"));
    auto* config = object(instance, STR("GamePlay_Config"));
    auto* setting = field<Unreal::FBoolProperty>(config, STR("AutoEquip"));
    return live(config) && setting && setting->GetPropertyValueInContainer(config);
}

std::string_view silverfish::native_guest_item::apply_ordinary_pickup(
    Unreal::UWorld* world, const InventoryBootstrapVisit& visit, std::string_view guid,
    std::string_view item_class, std::string_view text, std::optional<int> previous, bool loadout_merge, std::string_view world_drop)
{
    constexpr auto owner_error = "native_inventory_grant_refused_owner";
    const auto current_visit = [&] {
        return native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope);
    };
    if (!current_visit()) return owner_error;
    const auto seat = native_guest_join::clock_seat(world, visit.visit, visit.map);
    if (!seat || !inventory_bootstrap_ready(seat->save) ||
        RC::to_utf8_string(seat->pawn->GetFullName()) != visit.pawn) return owner_error;
    Context context;
    context.world = world;
    context.pawn = seat->pawn;
    context.save = seat->save;
    context.controller = seat->controller;
    context.connection = seat->connection;
    context.instance = object(world, STR("OwningGameInstance"));
    if (!parse_guid(guid, context.guid)) return "native_inventory_grant_refused_arguments";
    const auto owner_current = [&] {
        return current_visit() && inventory_bootstrap_ready(context.save) &&
            live(context.pawn) && live(context.save) && live(context.controller) && live(context.connection) &&
            live(context.instance) && object(world, STR("OwningGameInstance")) == context.instance &&
            object(world, STR("NetDriver")) == seat->driver &&
            object(seat->driver, STR("ServerConnection")) == context.connection &&
            static_cast<Unreal::AActor*>(context.pawn)->GetWorld() == world &&
            object(context.pawn, STR("Controller")) == context.controller &&
            object(context.controller, STR("Pawn")) == context.pawn &&
            object(context.pawn, STR("Save")) == context.save && object(context.instance, STR("SaveSlot_Ref")) == context.save;
    };
    if (!owner_current()) return owner_error;
    StockCarryWeight carried;
    if (!carried.bind(context)) return "guest_pickup_stock_carry_schema_unavailable";
    // A lost reply or delayed actor retirement must not grant the delta twice.
    struct AppliedDrop
    {
        std::string session, visit, scope, id, guid;
        Unreal::FWeakObjectPtr save;
    };
    static thread_local std::deque<AppliedDrop> applied;
    const bool merge_drop = previous && !world_drop.empty();
    if (merge_drop)
        for (const auto& old : applied)
            if (old.id == world_drop && old.visit == visit.visit && old.session == visit.session &&
                old.scope == visit.scope && old.save.Get() == context.save)
                return old.guid == guid ? "present" : "native_inventory_grant_refused_guid";
    const auto result = apply_inventory_addition(context, item_class, text, previous, owner_current,
        loadout_merge, merge_drop);
    if (!inventory_addition_succeeded(result)) return result;
    if (merge_drop)
    {
        if (applied.size() >= 256) applied.pop_front();
        applied.push_back({std::string{visit.session}, std::string{visit.visit}, std::string{visit.scope},
            std::string{world_drop}, std::string{guid}, Unreal::FWeakObjectPtr{context.save}});
    }
    context.instance->ProcessEvent(carried.recalculate, nullptr);
    if (!owner_current()) return "mutation_unverified_guest_pickup_owner_changed";
    return carried.valid(context) ? result : "mutation_unverified_guest_pickup_carry_readback";
}

std::string_view silverfish::native_guest_item::apply_ordinary_shop_transfer(
    Unreal::UWorld* world, const InventoryBootstrapVisit& visit, std::string_view guid,
    std::string_view item_class, int quantity, std::optional<int> expected_ammo, std::string_view remainder)
{
    constexpr auto wrong_owner = "native_shop_transfer_refused_owner";
    constexpr auto wrong_row = "native_shop_transfer_refused_backpack_row";
    if (!native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope)) return wrong_owner;
    const auto seat = native_guest_join::clock_seat(world, visit.visit, visit.map);
    if (!seat || !inventory_bootstrap_ready(seat->save) || RC::to_utf8_string(seat->pawn->GetFullName()) != visit.pawn)
        return wrong_owner;
    Context context;
    context.world = world;
    context.pawn = seat->pawn;
    context.save = seat->save;
    context.controller = seat->controller;
    context.connection = seat->connection;
    context.instance = object(world, STR("OwningGameInstance"));
    const auto current = [&] {
        return inventory_bootstrap_ready(context.save) && ordinary_inventory_current(context, visit);
    };
    if (!current()) return wrong_owner;
    if (!parse_guid(guid, context.guid) || !content_paths::item_class(item_class, 512) || quantity < 1)
        return "native_shop_transfer_refused_arguments";

    Inventory inventory;
    if (!locate(context, inventory).empty()) return wrong_row;
    if (!inventory.item) return remainder.empty() ? std::string_view{} : wrong_row;
    if (inventory.backpack_index < 0) return wrong_row;
    auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
    auto* base = inventory.item_class->GetMetaClass().Get();
    if (!live(type) || !base || type == base || !type->IsChildOf(base) || RC::to_utf8_string(type->GetPathName()) != item_class)
        return wrong_row;
    auto* defaults = type->GetClassDefaultObject().Get();
    auto* stacks = field<Unreal::FBoolProperty>(defaults, STR("Stacks"));
    const int raw = inventory.ammo->GetPropertyValueInContainer(inventory.item);
    if (!defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
        !stacks) return wrong_row;
    const bool stackable = stacks->GetPropertyValueInContainer(defaults);
    using Value = std::unique_ptr<void, PropertyDeleter>;
    Value retained(nullptr, {inventory.type});
    if (remainder.empty())
    {
        if ((stackable ? raw : 1) != quantity || (expected_ammo && raw != *expected_ammo)) return wrong_row;
    }
    else
    {
        if (!stackable || !expected_ammo || *expected_ammo <= quantity) return wrong_row;
        retained.reset(inventory.type->AllocateAndInitializeValue());
        if (!retained || !import_bootstrap_row(context, inventory, retained.get(), context.guid, type, remainder) ||
            inventory.ammo->GetPropertyValueInContainer(retained.get()) != *expected_ammo - quantity) return wrong_row;
        if (inventory.type->Identical(inventory.item, retained.get())) return {};
        if (raw != *expected_ammo || !silverfish::loot_escrow::stock_stack_matches(context.pawn,
            inventory.type, inventory.item, retained.get(), -quantity)) return wrong_row;
    }
    StockCarryWeight carried;
    if (!carried.bind(context)) return "native_shop_transfer_refused_stock_carry_schema";
    auto* property = inventory.backpack;
    auto* backpack = property->ContainerPtrToValuePtr<void>(context.save);
    Value before(property->AllocateAndInitializeValue(), {property});
    Value after(property->AllocateAndInitializeValue(), {property});
    if (!before || !after) return "native_shop_transfer_refused_staging";
    property->CopyCompleteValue(before.get(), backpack);
    property->CopyCompleteValue(after.get(), backpack);
    Unreal::FScriptArrayHelper staged(property, after.get());
    if (retained) inventory.type->CopyCompleteValue(staged.GetRawPtr(inventory.backpack_index), retained.get());
    else staged.RemoveValues(inventory.backpack_index, 1);
    if (!current() || !property->Identical(before.get(), backpack)) return wrong_row;

    const auto refresh = [&] {
        context.instance->ProcessEvent(carried.recalculate, nullptr);
        return current() && carried.valid(context);
    };
    try
    {
        property->CopyCompleteValue(backpack, after.get());
        if (current() && property->Identical(after.get(), backpack) && refresh() && property->Identical(after.get(), backpack))
            return {};
    }
    catch (const std::exception&) { /* The verified before-image is restored below. */ }

    if (current())
    {
        try
        {
            property->CopyCompleteValue(backpack, before.get());
            if (property->Identical(before.get(), backpack) && refresh() && property->Identical(before.get(), backpack))
                return "native_shop_transfer_refused_rolled_back";
        }
        catch (const std::exception&) {}
    }
    return "mutation_unverified_guest_shop_transfer";
}

std::string_view silverfish::native_guest_item::apply_inventory_bootstrap(
    Unreal::UWorld* world, const InventoryBootstrapVisit& visit, std::string_view body)
{
    constexpr std::string_view wrong_owner = "guest_inventory_bootstrap_guest_owner";
    constexpr std::string_view bad_layout = "guest_inventory_bootstrap_layout";
    constexpr std::string_view bad_row = "guest_inventory_bootstrap_item_row";
    if (!native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope))
        return wrong_owner;
    const auto seat = native_guest_join::clock_seat(world, visit.visit, visit.map);
    if (!seat || RC::to_utf8_string(seat->pawn->GetFullName()) != visit.pawn) return wrong_owner;
    if (inventory_bootstrap_ready(seat->save)) return "guest_inventory_bootstrap_already_applied";
    if (body.empty() || body.size() > inventory_bootstrap_max_bytes || !body.ends_with('\n'))
        return "guest_inventory_bootstrap_bounds";

    Context context;
    context.world = world;
    context.pawn = seat->pawn;
    context.save = seat->save;
    context.instance = object(world, STR("OwningGameInstance"));
    context.controller = seat->controller;
    if (!live(context.save) || context.save->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
        object(context.pawn, STR("Save")) != context.save || object(context.instance, STR("SaveSlot_Ref")) != context.save)
        return wrong_owner;
    Inventory inventory;
    if (!bind_inventory(context, inventory).empty()) return "guest_inventory_bootstrap_schema";
    auto* defaults = context.save->GetClassPrivate()->GetClassDefaultObject().Get();
    if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject)) return "guest_inventory_bootstrap_schema";
    const auto empty = [&](const void* row) {
        return !inventory.row_class(row) && inventory.identity(row) == Guid{};
    };
    const auto seed_inventory = [&] {
        if (live(object(context.pawn, STR("EquipedItem")))) return false;
        for (auto* property : {inventory.backpack, inventory.equipment})
        {
            if (property->Identical_InContainer(context.save, defaults)) continue;
            Unreal::FScriptArrayHelper current(property, property->ContainerPtrToValuePtr<void>(context.save));
            if (current.Num() > max_inventory) return false;
            for (int index = 0; index < current.Num(); ++index)
                if (!empty(current.GetRawPtr(index))) return false;
        }
        return (empty(inventory.armor->ContainerPtrToValuePtr<void>(context.save)) ||
                inventory.armor->Identical_InContainer(context.save, defaults)) &&
               (empty(inventory.helmet->ContainerPtrToValuePtr<void>(context.save)) ||
                inventory.helmet->Identical_InContainer(context.save, defaults));
    };
    if (!seed_inventory()) return "guest_inventory_bootstrap_local_inventory_changed";

    const auto line = [&]() -> std::string_view {
        const auto end = body.find('\n');
        if (end == body.npos) return {};
        const auto row = body.substr(0, end);
        body.remove_prefix(end + 1);
        return row;
    };
    std::array<std::string_view, 5> layout;
    std::array<int, 4> sizes{0, 0, 1, 1};
    int selected{}, populated{};
    if (!inventory_fields(line(), layout) || layout[0] != "inventory-layout" ||
        !inventory_integer(layout[1], sizes[0]) || sizes[0] < 0 || sizes[0] > max_inventory ||
        !inventory_integer(layout[2], sizes[1]) || sizes[1] < quick_slots || sizes[1] > max_bootstrap_equipment ||
        !inventory_integer(layout[3], selected) || selected < -1 || selected >= sizes[1] ||
        !inventory_integer(layout[4], populated) || populated < 0 || populated > sizes[0] + sizes[1] + 2)
        return bad_layout;

    Unreal::FStructProperty* character{};
    std::array<std::string_view, 3> character_record{};
    if (body.starts_with(bootstrap_character_prefix))
    {
        if (!inventory_fields(line(), character_record) || character_record[1] != "1" ||
            !(character = bootstrap_character_property(context.save)))
            return "guest_inventory_bootstrap_character_schema";
    }
    std::optional<silverfish::stock_board_contract::QuestXpState> xp;
    if (body.starts_with("quest-xp\t"))
    {
        std::array<std::string_view, 4> fields;
        silverfish::stock_board_contract::QuestXpState initial;
        if (!inventory_fields(line(), fields) || fields[1] != "1" || !inventory_integer(fields[2], initial.balance) ||
            !inventory_integer(fields[3], initial.earned) || initial.balance < 0 || initial.earned < 0)
            return "guest_inventory_bootstrap_quest_xp_schema";
        xp = initial;
    }
    Unreal::FMapProperty* timed{};
    std::array<std::string_view, 4> timed_record{};
    std::int64_t timed_clock{};
    if (body.starts_with("timed-effects\t"))
    {
        if (!character || !inventory_fields(line(), timed_record) || timed_record[1] != "2" ||
            !inventory_integer(timed_record[2], timed_clock) || timed_clock < 0 ||
            !(timed = field<Unreal::FMapProperty>(context.save, STR("PlayerTempEffects"))))
            return "guest_inventory_bootstrap_timed_effects_schema";
    }
    constexpr std::size_t character_store = bootstrap_stores.size();
    constexpr std::size_t timed_store = character_store + 1;
    const std::array<Unreal::FProperty*, timed_store + 1> properties{
        inventory.backpack, inventory.equipment, inventory.armor, inventory.helmet, character, timed};
    const auto stores = std::span{properties}.first(timed ? properties.size() : character ? timed_store : character_store);
    using Value = std::unique_ptr<void, PropertyDeleter>;
    std::array<Value, timed_store + 1> staged;
    for (std::size_t store = 0; store < stores.size(); ++store)
    {
        auto* property = stores[store];
        staged[store] = Value(property->AllocateAndInitializeValue(), {property});
        if (!staged[store]) return "guest_inventory_bootstrap_staging";
    }
    Unreal::FScriptArrayHelper backpack(inventory.backpack, staged[0].get());
    Unreal::FScriptArrayHelper equipment(inventory.equipment, staged[1].get());
    if (sizes[0] > 0) backpack.AddValues(sizes[0]);
    equipment.AddValues(sizes[1]);
    if (backpack.Num() != sizes[0] || equipment.Num() != sizes[1]) return "guest_inventory_bootstrap_staging";

    auto* base = inventory.item_class->GetMetaClass().Get();
    std::set<Guid> identities;
    const Unreal::FWeakObjectPtr saved{context.save}, pawn_ref{context.pawn};
    for (int index = 0; index < populated; ++index)
    {
        std::array<std::string_view, 6> fields;
        if (!inventory_fields(line(), fields) || fields[0] != "item") return bad_row;
        const auto store = static_cast<std::size_t>(std::ranges::find(bootstrap_stores, fields[1]) - bootstrap_stores.begin());
        int slot{};
        Guid guid{};
        if (store >= sizes.size() || !inventory_integer(fields[2], slot) || slot < 0 || slot >= sizes[store] ||
            !parse_guid(fields[3], guid) || !identities.insert(guid).second) return bad_row;
        void* item = store == 0 ? backpack.GetRawPtr(slot) : store == 1 ? equipment.GetRawPtr(slot) : staged[store].get();
        if (!empty(item)) return bad_row;
        auto* type = load_inventory_class(fields[4], base);
        if (!type) return "guest_inventory_bootstrap_item_class";
        if (saved.Get() != context.save || pawn_ref.Get() != context.pawn) return wrong_owner;
        if (!import_bootstrap_row(context, inventory, item, guid, type, fields[5])) return bad_row;
    }
    resident_stash::Schema stashes;
    Value new_stashes(nullptr, {nullptr}), old_stashes(nullptr, {nullptr});
    bool combined{};
    if (body.starts_with("stash-layout\t"))
    {
        std::array<std::string_view, 4> fields;
        int sites{};
        if (!inventory_fields(line(), fields) || fields[1] != "1" ||
            (fields[2] != "0" && fields[2] != "1") || !inventory_integer(fields[3], sites) || sites < 0 ||
            sites > max_inventory || !stashes.bind(context.save, inventory.type))
            return "guest_inventory_bootstrap_stash_schema";
        combined = fields[2] == "1";
        new_stashes = Value(stashes.stores->AllocateAndInitializeValue(), {stashes.stores});
        old_stashes = Value(stashes.stores->AllocateAndInitializeValue(), {stashes.stores});
        if (!new_stashes || !old_stashes) return "guest_inventory_bootstrap_stash_staging";
        Unreal::FScriptArrayHelper stores(stashes.stores, new_stashes.get());
        stores.AddValues(sites);
        for (int site_index = 0; site_index < sites; ++site_index)
        {
            std::array<std::string_view, 3> entry;
            Guid id{};
            int count{};
            if (!inventory_fields(line(), entry) || entry[0] != "stash" ||
                (entry[1] != "00000000000000000000000000000000" && !parse_guid(entry[1], id)) ||
                !inventory_integer(entry[2], count) || count < 0 || count > max_inventory)
                return "guest_inventory_bootstrap_stash_row";
            auto* stash = stores.GetRawPtr(site_index);
            *stashes.id->ContainerPtrToValuePtr<Guid>(stash) = id;
            auto items = stashes.items(stash);
            items.AddValues(count);
            for (int index = 0; index < count; ++index)
            {
                if (!inventory_fields(line(), fields) || fields[0] != "stash-item") return "guest_inventory_bootstrap_stash_row";
                if (fields[1] == "-" && fields[2] == "-" && fields[3] == "-") continue;
                Guid guid{};
                if (!parse_guid(fields[1], guid) || !identities.insert(guid).second)
                    return "guest_inventory_bootstrap_stash_row";
                auto* type = load_inventory_class(fields[2], base);
                if (!type || saved.Get() != context.save || pawn_ref.Get() != context.pawn ||
                    !import_bootstrap_row(context, inventory, items.GetRawPtr(index), guid, type, fields[3]))
                    return "guest_inventory_bootstrap_stash_row";
            }
        }
    }
    if (!body.empty()) return bad_layout;
    if (saved.Get() != context.save || pawn_ref.Get() != context.pawn) return wrong_owner;
    if (character && !import_bootstrap_character(context.save, character, staged[character_store].get(), character_record[2]))
        return "guest_inventory_bootstrap_character_text";
    if (timed && !silverfish::native_guest_consumable::stage_timed_effects(context.save, timed_record[3], staged[timed_store].get()))
        return "guest_inventory_bootstrap_timed_effects_text";
    if (!native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope) ||
        saved.Get() != context.save || pawn_ref.Get() != context.pawn || object(context.controller, STR("Pawn")) != context.pawn ||
        object(context.pawn, STR("Save")) != context.save || object(context.instance, STR("SaveSlot_Ref")) != context.save)
        return wrong_owner;
    if (!seed_inventory()) return "guest_inventory_bootstrap_local_inventory_changed";

    std::array<Value, timed_store + 1> previous;
    for (std::size_t store = 0; store < stores.size(); ++store)
    {
        auto* property = stores[store];
        previous[store] = Value(property->AllocateAndInitializeValue(), {property});
        if (!previous[store]) return "guest_inventory_bootstrap_staging";
        property->CopyCompleteValue(previous[store].get(), property->ContainerPtrToValuePtr<void>(context.save));
    }
    const auto old_selection = inventory.selected->GetPropertyValueInContainer(context.save);
    bool old_combined{};
    auto* stash_slot = new_stashes ? stashes.stores->ContainerPtrToValuePtr<void>(context.save) : nullptr;
    if (stash_slot)
    {
        stashes.stores->CopyCompleteValue(old_stashes.get(), stash_slot);
        old_combined = stashes.combined->GetPropertyValueInContainer(context.save);
    }
    for (std::size_t store = 0; store < stores.size(); ++store)
        stores[store]->CopyCompleteValue(stores[store]->ContainerPtrToValuePtr<void>(context.save), staged[store].get());
    inventory.selected->SetPropertyValueInContainer(context.save, selected);
    if (stash_slot)
    {
        stashes.stores->CopyCompleteValue(stash_slot, new_stashes.get());
        stashes.combined->SetPropertyValueInContainer(context.save, combined);
    }

    bool verified = inventory.selected->GetPropertyValueInContainer(context.save) == selected;
    for (std::size_t store = 0; store < stores.size(); ++store)
        verified = verified && stores[store]->Identical(stores[store]->ContainerPtrToValuePtr<void>(context.save), staged[store].get());
    if (stash_slot)
        verified = verified && stashes.stores->Identical(stash_slot, new_stashes.get()) &&
            stashes.combined->GetPropertyValueInContainer(context.save) == combined;
    const auto result = !verified ? std::string_view{"guest_inventory_bootstrap_readback"} :
        xp ? silverfish::stock_board_contract::initialize_guest_quest_xp(context.save, *xp) : std::string_view{};
    if (!result.empty())
    {
        for (std::size_t store = 0; store < stores.size(); ++store)
            stores[store]->CopyCompleteValue(stores[store]->ContainerPtrToValuePtr<void>(context.save), previous[store].get());
        inventory.selected->SetPropertyValueInContainer(context.save, old_selection);
        if (stash_slot)
        {
            stashes.stores->CopyCompleteValue(stash_slot, old_stashes.get());
            stashes.combined->SetPropertyValueInContainer(context.save, old_combined);
        }
        return result;
    }
    bootstrapped_inventory = {saved, character != nullptr};
    if (timed) silverfish::native_guest_consumable::bind_timed_effect_clock(context.save, visit.visit, timed_clock);
    return {};
}

namespace
{
    constexpr int layout_slots = quick_slots + 2;
    constexpr std::size_t layout_body_limit = 699;
    using LayoutSlots = std::array<Guid, layout_slots>;

    struct LayoutEdit
    {
        int slot{};
        Guid before{}, after{};
    };

    Unreal::FStructProperty* layout_worn(const Inventory& inventory, int slot)
    {
        return slot == quick_slots ? inventory.helmet : inventory.armor;
    }

    void* layout_row(const Context& context, const Inventory& inventory, Unreal::FScriptArrayHelper& equipment, int slot)
    {
        return slot < quick_slots ? equipment.GetRawPtr(slot)
            : layout_worn(inventory, slot)->ContainerPtrToValuePtr<void>(context.save);
    }

    std::optional<LayoutSlots> inventory_layout_slots(const Context& context, const Inventory& inventory)
    {
        Unreal::FScriptArrayHelper gear(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (gear.Num() < quick_slots || gear.Num() > max_bootstrap_equipment) return {};
        LayoutSlots cells{};
        for (int slot = 0; slot < layout_slots; ++slot)
        {
            const auto* row = layout_row(context, inventory, gear, slot);
            cells[slot] = inventory.identity(row);
            auto* item = inventory.row_class(row);
            if (cells[slot] == Guid{} ? item != nullptr : !live(item)) return {};
        }
        return cells;
    }

    struct LayoutLocation
    {
        const void* row{};
        int slot{-1}; // -1 is backpack
        int index{-1};
    };
    using LayoutLocations = std::map<Guid, LayoutLocation>;

    std::optional<LayoutLocations> layout_locations(const Context& context, const Inventory& inventory,
        std::span<const LayoutEdit> changes, bool after)
    {
        LayoutLocations locations;
        for (const auto& edit : changes)
        {
            if (edit.before != Guid{}) locations.try_emplace(edit.before);
            if (edit.after != Guid{}) locations.try_emplace(edit.after);
        }
        const auto note = [&](const void* row, int slot, int index) {
            const auto found = locations.find(inventory.identity(row));
            if (found == locations.end()) return true;
            if (found->second.row || !live(inventory.row_class(row))) return false;
            found->second = {row, slot, index};
            return true;
        };

        Unreal::FScriptArrayHelper bag(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(context.save));
        Unreal::FScriptArrayHelper gear(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (bag.Num() < 0 || bag.Num() > max_inventory || gear.Num() < quick_slots || gear.Num() > max_bootstrap_equipment)
            return {};
        for (int index = 0; index < bag.Num(); ++index)
            if (!note(bag.GetRawPtr(index), -1, index)) return {};
        for (int index = 0; index < gear.Num(); ++index)
            if (!note(gear.GetRawPtr(index), index < quick_slots ? index : index + 2, index)) return {};
        for (int slot = quick_slots; slot < layout_slots; ++slot)
            if (!note(layout_row(context, inventory, gear, slot), slot, -1)) return {};

        for (const auto& [identity, location] : locations)
        {
            const auto found = std::ranges::find_if(changes, [&](const LayoutEdit& edit) {
                return (after ? edit.after : edit.before) == identity;
            });
            const int expected = found == changes.end() ? -1 : found->slot;
            if (!location.row || location.slot != expected) return {};
        }
        return locations;
    }

    std::optional<std::vector<LayoutEdit>> parse_inventory_layout(std::string_view body)
    {
        if (body.empty() || body.size() > layout_body_limit) return {};
        std::vector<LayoutEdit> edits;
        const auto guid = [](std::string_view text, Guid& value) { return text == "-" || parse_guid(text, value); };
        for (;;)
        {
            const auto comma = body.find(',');
            const auto row = body.substr(0, comma);
            if (row.size() < 5 || row[0] < '0' || row[0] >= '0' + layout_slots || row[1] != ':') return {};
            const auto colon = row.find(':', 2);
            if (colon == row.npos) return {};
            LayoutEdit next{row[0] - '0'};
            if ((!edits.empty() && next.slot <= edits.back().slot) ||
                !guid(row.substr(2, colon - 2), next.before) || !guid(row.substr(colon + 1), next.after) ||
                next.before == next.after || std::ranges::any_of(edits, [&](const LayoutEdit& old) {
                    return (next.before != Guid{} && old.before == next.before) ||
                        (next.after != Guid{} && old.after == next.after);
                })) return {};
            edits.push_back(next);
            if (comma == body.npos) return edits;
            body.remove_prefix(comma + 1);
        }
    }

    std::string layout_guid(const Guid& value)
    {
        if (value == Guid{}) return "-";
        return std::format("{:08X}{:08X}{:08X}{:08X}", value[0], value[1], value[2], value[3]);
    }

    bool layout_item_class(const Inventory& inventory, const void* row, int slot)
    {
        auto* klass = Unreal::Cast<Unreal::UClass>(inventory.row_class(row));
        if (!live(klass)) return false;
        auto* base = find<Unreal::UClass>(slot < quick_slots ? equipment_base_path : slot == quick_slots
            ? STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C")
            : STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C"));
        return base && klass != base && klass->IsChildOf(base);
    }

    struct LocalInventoryLayout
    {
        Unreal::FWeakObjectPtr pawn, save;
        LayoutSlots slots{};
        std::optional<silverfish::native_guest_item::InventoryLayoutDelta> pending;
        bool watching{};
    };
    thread_local LocalInventoryLayout local_inventory_layout;
    thread_local std::uint64_t inventory_layout_sequence{};
}

void silverfish::native_guest_item::auto_equip_received_pickup(Unreal::UWorld* world, Unreal::UObject* pawn,
    Unreal::UObject* save, std::string_view guid, bool report, bool merged)
{
    if (!Unreal::IsInGameThreadRaw() || !live(world) || !live(pawn) || !live(save) ||
        pawn->GetClassPrivate() != find<Unreal::UClass>(pawn_path)) return;
    Context context;
    context.world = world;
    context.pawn = pawn;
    context.save = save;
    context.instance = object(world, STR("OwningGameInstance"));
    context.controller = object(pawn, STR("Controller"));
    const Unreal::FWeakObjectPtr saved_world{world}, saved_pawn{pawn}, saved_save{save};
    const auto current = [&] {
        return saved_world.Get() == world && saved_pawn.Get() == pawn && saved_save.Get() == save &&
            static_cast<Unreal::AActor*>(pawn)->GetWorld() == world && object(pawn, STR("Save")) == save &&
            object(world, STR("OwningGameInstance")) == context.instance &&
            object(context.instance, STR("SaveSlot_Ref")) == save &&
            object(pawn, STR("Controller")) == context.controller && object(context.controller, STR("Pawn")) == pawn;
    };
    Inventory inventory;
    if (!current() || !parse_guid(guid, context.guid) || !locate(context, inventory).empty() || !inventory.item) return;
    if (merged)
    {
        if (inventory.equipment_index < 0 ||
            inventory.selected->GetPropertyValueInContainer(save) != inventory.equipment_index) return;
        auto* held = object(pawn, STR("EquipedItem"));
        if (!live(held) || held->GetClassPrivate() != inventory.row_class(inventory.item) ||
            object(held, STR("Owner")) != pawn || object(held, STR("Instigator")) != pawn) return;
        auto* weight = field<Unreal::FDoubleProperty>(inventory.type->GetStruct().Get(), weight_name);
        auto* value = field<Unreal::FIntProperty>(inventory.type->GetStruct().Get(), value_name);
        auto* held_ammo = field<Unreal::FIntProperty>(held, STR("Ammo"));
        auto* held_weight = field<Unreal::FDoubleProperty>(held, STR("Weight"));
        auto* held_value = field<Unreal::FIntProperty>(held, STR("Value"));
        if (!weight || !value || !held_ammo || !held_weight || !held_value) return;
        held_ammo->SetPropertyValueInContainer(held, inventory.ammo->GetPropertyValueInContainer(inventory.item));
        held_weight->SetPropertyValueInContainer(held, weight->GetPropertyValueInContainer(inventory.item));
        held_value->SetPropertyValueInContainer(held, value->GetPropertyValueInContainer(inventory.item));
        return;
    }
    if (inventory.backpack_index < 0) return;
    auto* type = Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
    auto* defaults = live(type) ? type->GetClassDefaultObject().Get() : nullptr;
    auto* equipment_base = find<Unreal::UClass>(equipment_base_path);
    constexpr auto destroyed = static_cast<Unreal::EObjectFlags>(Unreal::RF_BeginDestroyed | Unreal::RF_FinishDestroyed);
    if (!defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
        defaults->HasAnyFlags(destroyed) || defaults->IsUnreachable() || !equipment_base ||
        type == equipment_base || !type->IsChildOf(equipment_base)) return;
    const auto slots = stock_auto_equip_slots(defaults);
    if (slots.empty()) return;
    Unreal::FScriptArrayHelper gear(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(save));
    Unreal::FScriptArrayHelper bag(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(save));
    if (gear.Num() < quick_slots || gear.Num() > max_bootstrap_equipment) return;
    const auto snapshot = inventory_layout_slots(context, inventory);
    if (!snapshot) return;
    for (const int slot : slots)
    {
        auto* destination = gear.GetRawPtr(slot);
        auto* current_item = inventory.row_class(destination);
        // Stock Try_AutoEquip stops at an occupied slot of the same class.
        if (current_item == type) return;
        if (current_item) continue;

        auto& observed = local_inventory_layout;
        if (report)
        {
            if (observed.pawn.Get() != pawn || observed.save.Get() != save) observed = {pawn, save};
            if (!observed.watching) observed.slots = *snapshot;
            observed.watching = true;
        }
        inventory.type->CopyCompleteValue(destination, inventory.item);
        if (inventory.identity(destination) != context.guid) return;
        bag.RemoveValues(inventory.backpack_index, 1);
        EquipCall equip;
        if (current() && equip.valid(pawn)) equip.invoke(pawn, slot);
        return;
    }
}

namespace
{

    struct BlowtorchFuelObserver
    {
        Unreal::FWeakObjectPtr pawn, save;
        std::deque<silverfish::native_guest_item::InventoryLayoutDelta> pending;
    };
    thread_local BlowtorchFuelObserver blowtorch_fuel_observer;

    std::optional<int> stock_blowtorch_value(Unreal::UClass* torch, int fuel)
    {
        if (fuel < 0 || fuel > blowtorch_capacity) return {};
        auto* defaults = torch->GetClassDefaultObject().Get();
        auto* field_value = field<Unreal::FIntProperty>(defaults, STR("Value"));
        const auto value = field_value ? field_value->GetPropertyValueInContainer(defaults) : 0;
        if (value <= 0) return {};
        return static_cast<int>(static_cast<double>(fuel) / blowtorch_capacity * value);
    }

    std::string_view settle_blowtorch_fuel(Unreal::UObject* pawn, Unreal::UObject* save, std::string_view body)
    {
        if (body.size() != 41 || body[37] != '|' || body[39] != '|' || body[38] < '1' || body[38] > '3' ||
            body[40] != body[38] - 1) return "native_inventory_layout_fuel_format";
        const auto before = body[38] - '0';
        const auto after = before - 1;
        Context context;
        if (!parse_guid(body.substr(5, 32), context.guid)) return "native_inventory_layout_fuel_format";
        if (!bind_detached_owner(context, pawn, save).empty()) return "native_inventory_layout_owner";
        Inventory inventory;
        if (!locate(context, inventory).empty() || !inventory.item ||
            !(context.weapon = qualified_blowtorch(inventory.row_class(inventory.item))))
            return "native_inventory_layout_fuel_item_unavailable";

        const auto after_value = stock_blowtorch_value(context.weapon, after);
        auto* row_value = field<Unreal::FIntProperty>(inventory.type->GetStruct().Get(), value_name);
        auto* receiver = equipped(context, inventory);
        auto* held_ammo = field<Unreal::FIntProperty>(receiver, STR("Ammo"));
        auto* held_value = field<Unreal::FIntProperty>(receiver, STR("Value"));
        if (!after_value || !row_value || (receiver && (!held_ammo || !held_value)))
            return "native_inventory_layout_fuel_schema";
        const auto old_value = row_value->GetPropertyValueInContainer(inventory.item);
        const auto old_held_value = receiver ? held_value->GetPropertyValueInContainer(receiver) : 0;
        const auto matches = [&](int ammo, int value, int mounted_value) {
            return inventory.ammo->GetPropertyValueInContainer(inventory.item) == ammo &&
                row_value->GetPropertyValueInContainer(inventory.item) == value &&
                (!receiver || (held_ammo->GetPropertyValueInContainer(receiver) == ammo &&
                    held_value->GetPropertyValueInContainer(receiver) == mounted_value));
        };
        if (matches(after, *after_value, *after_value)) return "already-applied";
        if (!matches(before, old_value, old_held_value)) return "native_inventory_layout_fuel_preimage";
        const auto write = [&](int ammo, int value, int mounted_value) {
            inventory.ammo->SetPropertyValueInContainer(inventory.item, ammo);
            row_value->SetPropertyValueInContainer(inventory.item, value);
            if (receiver)
            {
                held_ammo->SetPropertyValueInContainer(receiver, ammo);
                held_value->SetPropertyValueInContainer(receiver, mounted_value);
            }
            return matches(ammo, value, mounted_value);
        };
        if (write(after, *after_value, *after_value)) return "applied";
        return write(before, old_value, old_held_value) ? "native_inventory_layout_fuel_rolled_back" :
            "mutation_unverified_native_inventory_layout_fuel";
    }

    #include "resident_stash_capture.inc"
    #include "resident_pack_capture.inc"

    struct ResidentPackObserver
    {
        Unreal::FWeakObjectPtr pawn, save;
        std::optional<StashCapture> before;
        std::optional<silverfish::native_guest_item::InventoryLayoutDelta> pending;
    };
    thread_local ResidentPackObserver pack_observer;
    struct ResidentWorkbenchObserver
    {
        Unreal::FWeakObjectPtr pawn, save;
        std::optional<StashCapture> before;
        std::deque<silverfish::native_guest_item::InventoryLayoutDelta> pending;
    };
    thread_local ResidentWorkbenchObserver workbench_observer;
    constexpr std::size_t workbench_backlog = 16;

    struct ResidentStashObserver
    {
        Unreal::FWeakObjectPtr pawn, save, stash;
        std::optional<StashCapture> before;
        std::optional<silverfish::native_guest_item::InventoryLayoutDelta> pending;
        bool dirty{};
    };
    thread_local ResidentStashObserver stash_observer;
}

std::optional<silverfish::native_guest_item::BlowtorchFuel> silverfish::native_guest_item::read_resident_blowtorch_fuel(
    Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* actor)
{
    if (!Unreal::IsInGameThreadRaw() || !live(actor)) return {};
    Context context;
    context.weapon = qualified_blowtorch(actor->GetClassPrivate());
    const auto current = observe_local_equipment_selection(pawn, save);
    if (!context.weapon || !current || current->receiver != actor || !parse_guid(current->guid, context.guid) ||
        !bind_hydrated_inventory_owner(context, pawn, save)) return {};
    Inventory inventory;
    if (!locate(context, inventory).empty() || !inventory.item || equipped(context, inventory) != actor) return {};
    auto* rounds = field<Unreal::FIntProperty>(actor, STR("Ammo"));
    auto* value = field<Unreal::FIntProperty>(actor, STR("Value"));
    auto* row_value = field<Unreal::FIntProperty>(inventory.type->GetStruct().Get(), value_name);
    const auto stored = inventory.ammo->GetPropertyValueInContainer(inventory.item);
    const auto expected_value = stock_blowtorch_value(context.weapon, stored);
    if (!expected_value || !rounds || !value || !row_value || rounds->GetPropertyValueInContainer(actor) != stored)
        return {};
    return BlowtorchFuel{current->guid, stored, value->GetPropertyValueInContainer(actor) == *expected_value &&
        row_value->GetPropertyValueInContainer(inventory.item) == *expected_value};
}

bool silverfish::native_guest_item::record_resident_blowtorch_debit(Unreal::UObject* pawn, Unreal::UObject* save,
    const BlowtorchFuel& before, const BlowtorchFuel& after)
{
    if (!Unreal::IsInGameThreadRaw() || before.guid != after.guid || before.rounds < 1 ||
        after.rounds != before.rounds - 1 || !after.stock_value || inventory_layout_sequence >= (1ULL << 53) - 1)
        return false;
    auto& report = blowtorch_fuel_observer;
    if (report.pawn.Get() != pawn || report.save.Get() != save) report = {pawn, save, {}};
    if (report.pending.size() >= 16) return false;
    report.pending.push_back({++inventory_layout_sequence, std::format("fuel|{}|{}|{}", before.guid, before.rounds, after.rounds)});
    return true;
}

void silverfish::native_guest_item::begin_resident_backpack(Unreal::UObject* pawn, Unreal::UObject* save)
{
    if (!Unreal::IsInGameThreadRaw() || pack_observer.before) return;
    if (pack_observer.pawn.Get() != pawn || pack_observer.save.Get() != save) pack_observer = {};
    if (auto before = capture_stash(pawn, save, nullptr))
    {
        pack_observer.pawn = pawn;
        pack_observer.save = save;
        pack_observer.before = std::move(before);
    }
}

bool silverfish::native_guest_item::begin_resident_workbench(Unreal::UObject* pawn, Unreal::UObject* save)
{
    if (!Unreal::IsInGameThreadRaw()) return false;
    auto& observed = workbench_observer;
    if (observed.pawn.Get() != pawn || observed.save.Get() != save) observed = {};
    if (observed.before || observed.pending.size() >= workbench_backlog) return false;
    auto before = capture_stash(pawn, save, nullptr);
    if (!before) return false;
    observed.pawn = pawn;
    observed.save = save;
    observed.before = std::move(before);
    return true;
}

void silverfish::native_guest_item::finish_resident_workbench(Unreal::UObject* pawn, Unreal::UObject* save)
{
    if (!Unreal::IsInGameThreadRaw()) return;
    auto& observed = workbench_observer;
    if (observed.pawn.Get() != pawn || observed.save.Get() != save) observed = {};
    if (!observed.before || inventory_layout_sequence >= (1ULL << 53) - 1) return;
    if (const auto after = capture_stash(pawn, save, nullptr, &*observed.before))
        if (auto body = workbench_report(*observed.before, *after))
            observed.pending.push_back({++inventory_layout_sequence, std::move(*body)});
    observed.before.reset();
}

std::optional<silverfish::native_guest_item::InventoryLayoutDelta>
silverfish::native_guest_item::observe_resident_backpack(Unreal::UObject* pawn, Unreal::UObject* save, bool (*stable)())
{
    if (!Unreal::IsInGameThreadRaw()) return {};
    const auto finish = [&](ResidentPackObserver& observed, auto report)
    {
        if (observed.pawn.Get() != pawn || observed.save.Get() != save) observed = {};
        if (observed.pending || !observed.before || !stable || !stable() ||
            inventory_layout_sequence >= (1ULL << 53) - 1) return;
        if (auto after = capture_stash(pawn, save, nullptr, &*observed.before))
            if (auto body = report(*observed.before, *after); body && !body->empty())
                observed.pending = InventoryLayoutDelta{++inventory_layout_sequence, std::move(*body)};
        observed.before.reset();
    };
    finish(pack_observer, pack_report);
    finish_resident_workbench(pawn, save);
    if (blowtorch_fuel_observer.pawn.Get() != pawn || blowtorch_fuel_observer.save.Get() != save)
        blowtorch_fuel_observer = {};
    return peek_resident_backpack();
}

std::optional<silverfish::native_guest_item::InventoryLayoutDelta> silverfish::native_guest_item::peek_resident_backpack()
{
    if (!Unreal::IsInGameThreadRaw()) return {};
    const auto* result = pack_observer.pending ? &*pack_observer.pending : nullptr;
    const auto select_earlier = [&](const auto& reports) {
        if (!reports.empty() && (!result || reports.front().sequence < result->sequence)) result = &reports.front();
    };
    select_earlier(workbench_observer.pending);
    select_earlier(blowtorch_fuel_observer.pending);
    return result ? std::optional{*result} : std::nullopt;
}

void silverfish::native_guest_item::consume_resident_backpack(std::uint64_t sequence)
{
    if (!Unreal::IsInGameThreadRaw()) return;
    if (pack_observer.pending && pack_observer.pending->sequence == sequence) pack_observer.pending.reset();
    if (!workbench_observer.pending.empty() && workbench_observer.pending.front().sequence == sequence)
        workbench_observer.pending.pop_front();
    if (!blowtorch_fuel_observer.pending.empty() && blowtorch_fuel_observer.pending.front().sequence == sequence)
        blowtorch_fuel_observer.pending.pop_front();
}

void silverfish::native_guest_item::open_resident_stash(Unreal::UObject* pawn, Unreal::UObject* save, Unreal::UObject* stash)
{
    if (!Unreal::IsInGameThreadRaw() || stash_observer.pending || stash_observer.dirty) return;
    if (auto before = capture_stash(pawn, save, stash))
        stash_observer = {pawn, save, stash, std::move(before)};
}

void silverfish::native_guest_item::note_resident_stash_save(Unreal::UObject* stash)
{
    if (Unreal::IsInGameThreadRaw() && stash_observer.before && stash_observer.stash.Get() == stash)
        stash_observer.dirty = true;
}

std::optional<silverfish::native_guest_item::InventoryLayoutDelta>
silverfish::native_guest_item::observe_resident_stash(Unreal::UObject* pawn, Unreal::UObject* save, bool (*stable)())
{
    if (!Unreal::IsInGameThreadRaw()) return {};
    auto& observed = stash_observer;
    if (observed.pawn.Get() != pawn || observed.save.Get() != save || !observed.stash.Get())
    {
        observed = {};
        return {};
    }
    if (observed.pending) return observed.pending;
    if (!observed.dirty || !observed.before || !stable || !stable() || inventory_layout_sequence >= (1ULL << 53) - 1) return {};
    observed.dirty = false;
    if (auto after = capture_stash(pawn, save, observed.stash.Get(), &*observed.before))
    {
        auto body = stash_report(*observed.before, *after);
        if (body)
        {
            observed.before = std::move(after);
            if (!body->empty()) observed.pending = InventoryLayoutDelta{++inventory_layout_sequence, std::move(*body)};
        }
    }
    return observed.pending;
}

void silverfish::native_guest_item::consume_resident_stash(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && stash_observer.pending && stash_observer.pending->sequence == sequence)
        stash_observer.pending.reset();
}

std::optional<silverfish::native_guest_item::InventoryLayoutDelta>
silverfish::native_guest_item::observe_inventory_layout(Unreal::UObject* pawn, Unreal::UObject* save, bool inventory_open)
{
    if (!Unreal::IsInGameThreadRaw()) return {};
    auto& observation = local_inventory_layout;
    if (!pawn || !inventory_bootstrap_ready(save))
    {
        observation = {};
        return {};
    }
    if (observation.pawn.Get() != pawn || observation.save.Get() != save)
        observation = {pawn, save};
    if (observation.pending) return observation.pending;
    if (!inventory_open && !observation.watching) return {};

    Context context;
    if (!bind_hydrated_inventory_owner(context, pawn, save))
    {
        observation = {};
        return {};
    }
    Inventory inventory;
    if (!bind_inventory(context, inventory).empty()) return {};
    const auto slots = inventory_layout_slots(context, inventory);
    if (!slots) return {};

    std::array<LayoutEdit, layout_slots> dirty{};
    std::size_t count{};
    if (observation.watching)
    {
        for (int slot = 0; slot < layout_slots; ++slot)
            if (observation.slots[slot] != (*slots)[slot])
                dirty[count++] = {slot, observation.slots[slot], (*slots)[slot]};
    }
    observation.slots = *slots;
    observation.watching = inventory_open;
    const auto edits = std::span{dirty}.first(count);
    if (edits.empty() || !layout_locations(context, inventory, edits, true) ||
        inventory_layout_sequence >= (1ULL << 53) - 1) return {};

    std::string body;
    for (const auto& edit : edits)
    {
        if (!body.empty()) body.push_back(',');
        body.append(std::format("{}:{}:{}", edit.slot, layout_guid(edit.before), layout_guid(edit.after)));
    }
    observation.pending = InventoryLayoutDelta{++inventory_layout_sequence, std::move(body)};
    return observation.pending;
}

void silverfish::native_guest_item::consume_inventory_layout(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && local_inventory_layout.pending &&
        local_inventory_layout.pending->sequence == sequence) local_inventory_layout.pending.reset();
}

void silverfish::native_guest_item::retire_inventory_layout()
{
    if (Unreal::IsInGameThreadRaw())
    {
        local_inventory_layout = {};
        stash_observer = {};
        pack_observer = {};
        workbench_observer = {};
        blowtorch_fuel_observer = {};
    }
}

std::string_view silverfish::native_guest_item::apply_detached_inventory_layout(Unreal::UObject* pawn,
    Unreal::UObject* save, std::string_view body)
{
    if (!Unreal::IsInGameThreadRaw()) return "native_inventory_layout_owner";
    if (body.starts_with("stash|")) return settle_stash(pawn, save, body);
    if (pack_record_prefix(body)) return settle_pack(pawn, save, body);
    if (body.starts_with("fuel|")) return settle_blowtorch_fuel(pawn, save, body);
    const auto edits = parse_inventory_layout(body);
    if (!edits) return "native_inventory_layout_format";

    Context context;
    Inventory inventory;
    if (!bind_detached_owner(context, pawn, save).empty() || !bind_inventory(context, inventory).empty())
        return "native_inventory_layout_owner";
    const auto current = inventory_layout_slots(context, inventory);
    if (!current) return "native_inventory_layout_slots";
    const auto matches = [&](bool after) {
        return std::ranges::all_of(*edits, [&](const LayoutEdit& edit) {
            return (*current)[edit.slot] == (after ? edit.after : edit.before);
        });
    };
    if (matches(true))
        return layout_locations(context, inventory, *edits, true) ? "already-applied" : "native_inventory_layout_conflict";
    if (!matches(false)) return "native_inventory_layout_conflict";
    const auto locations = layout_locations(context, inventory, *edits, false);
    if (!locations) return "native_inventory_layout_conflict";

    const auto selected = inventory.selected->GetPropertyValueInContainer(save);
    auto* held = object(pawn, STR("EquipedItem"));
    const bool retires_held = live(held) && std::ranges::find(*edits, selected, &LayoutEdit::slot) != edits->end();
    auto* held_property = retires_held ? field<Unreal::FObjectProperty>(pawn, STR("EquipedItem")) : nullptr;
    if (retires_held)
    {
        const auto identity = (*current)[selected];
        if (selected < 0 || selected >= quick_slots || identity == Guid{} || !held_property)
            return "native_inventory_layout_held_item";
        context.weapon = Unreal::Cast<Unreal::UClass>(inventory.row_class(locations->at(identity).row));
        if (!held_for_unequip(context, held) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
                return hold.fenced && hold.pawn.Get() == pawn;
            })) return "native_inventory_layout_held_item";
    }

    using Value = std::unique_ptr<void, PropertyDeleter>;
    struct PreparedCell
    {
        int slot;
        Value before, after;
    };
    auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(save);
    auto* gear = inventory.equipment->ContainerPtrToValuePtr<void>(save);
    Value previous_bag(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    Value next_bag(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    if (!previous_bag || !next_bag) return "native_inventory_layout_storage";
    inventory.backpack->CopyCompleteValue(previous_bag.get(), bag);
    inventory.backpack->CopyCompleteValue(next_bag.get(), bag);
    Unreal::FScriptArrayHelper equipment(inventory.equipment, gear);
    Unreal::FScriptArrayHelper staged_bag(inventory.backpack, next_bag.get());
    auto* defaults = save->GetClassPrivate()->GetClassDefaultObject().Get();
    std::vector<PreparedCell> planned;
    std::vector<std::pair<int, const void*>> bag_replacements;
    std::vector<const void*> bag_additions;
    bool worn{};
    for (const auto& edit : *edits)
    {
        Value before(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        Value after(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!before || !after) return "native_inventory_layout_storage";
        inventory.type->CopyCompleteValue(before.get(), layout_row(context, inventory, equipment, edit.slot));
        const bool is_worn = edit.slot >= quick_slots;
        worn |= is_worn;
        const auto incoming = edit.after != Guid{} ? locations->at(edit.after) : LayoutLocation{};
        if (incoming.row)
        {
            if (!layout_item_class(inventory, incoming.row, edit.slot)) return "native_inventory_layout_item_class";
            inventory.type->CopyCompleteValue(after.get(), incoming.row);
        }
        else if (is_worn)
        {
            if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
                defaults->GetClassPrivate() != save->GetClassPrivate()) return "native_inventory_layout_defaults";
            const auto* blank = layout_worn(inventory, edit.slot)->ContainerPtrToValuePtr<void>(defaults);
            if (inventory.row_class(blank) || inventory.identity(blank) != Guid{}) return "native_inventory_layout_defaults";
            inventory.type->CopyCompleteValue(after.get(), blank);
        }
        if (inventory.identity(after.get()) != edit.after ||
            (incoming.row && !inventory.type->Identical(incoming.row, after.get()))) return "native_inventory_layout_storage";

        // A stock swap returns the displaced row to the incoming row's backpack position.
        const auto* returning = edit.before != Guid{} && std::ranges::find(*edits, edit.before, &LayoutEdit::after) == edits->end()
            ? locations->at(edit.before).row : nullptr;
        if (incoming.slot == -1 && incoming.index >= 0) bag_replacements.emplace_back(incoming.index, returning);
        else if (returning) bag_additions.push_back(returning);
        planned.push_back({edit.slot, std::move(before), std::move(after)});
    }

    std::ranges::sort(bag_replacements, std::greater{}, &std::pair<int, const void*>::first);
    for (const auto& [position, replacement] : bag_replacements)
    {
        if (replacement) inventory.type->CopyCompleteValue(staged_bag.GetRawPtr(position), replacement);
        else staged_bag.RemoveValues(position, 1);
    }
    if (staged_bag.Num() + static_cast<int>(bag_additions.size()) > max_inventory) return "native_inventory_layout_capacity";
    for (const auto* addition : bag_additions)
        inventory.type->CopyCompleteValue(staged_bag.GetRawPtr(staged_bag.AddValue()), addition);

    const Unreal::FWeakObjectPtr pawn_ref{pawn}, save_ref{save}, held_ref{held};
    const auto owns = [&] {
        return pawn_ref.Get() == pawn && save_ref.Get() == save && ownership_current(context);
    };
    const auto matches_layout = [&](bool after) {
        if (!owns() || !inventory.backpack->Identical(after ? next_bag.get() : previous_bag.get(), bag)) return false;
        Unreal::FScriptArrayHelper cells(inventory.equipment, gear);
        if (cells.Num() < quick_slots) return false;
        return std::ranges::all_of(planned, [&](const PreparedCell& cell) {
            return inventory.type->Identical(after ? cell.after.get() : cell.before.get(),
                layout_row(context, inventory, cells, cell.slot));
        });
    };
    const auto write = [&](bool after) {
        inventory.backpack->CopyCompleteValue(bag, after ? next_bag.get() : previous_bag.get());
        Unreal::FScriptArrayHelper cells(inventory.equipment, gear);
        for (const auto& cell : planned)
            inventory.type->CopyCompleteValue(layout_row(context, inventory, cells, cell.slot),
                after ? cell.after.get() : cell.before.get());
    };
    const auto rollback = [&](std::string_view refusal) -> std::string_view {
        if (owns())
        {
            Unreal::FScriptArrayHelper cells(inventory.equipment, gear);
            if (cells.Num() >= quick_slots)
            {
                write(false);
                if (matches_layout(false)) return refusal;
            }
        }
        return "mutation_unverified_native_inventory_layout";
    };
    if (!matches_layout(false)) return "native_inventory_layout_conflict";
    write(true);
    if (!matches_layout(true)) return rollback("native_inventory_layout_rolled_back");
    if (worn)
    {
        const auto error = silverfish::native_guest_armor::refresh_detached_worn(pawn, save);
        if (!error.empty()) return rollback(error.starts_with("mutation_unverified_") ? error :
            "native_inventory_layout_worn_unqualified");
        if (!matches_layout(true)) return "mutation_unverified_native_inventory_layout_worn";
    }

    // A later stock quick select is reported separately. Keep an unrelated actor
    // or a stock replacement that the owning pawn installed while settling gear.
    if (retires_held && object(pawn, STR("EquipedItem")) == held)
    {
        if (held_ref.Get() == held && live(held))
        {
            static_cast<Unreal::AActor*>(held)->K2_DestroyActor();
            if (!owns() || (live(held_ref.Get()) && boolean(held_ref.Get(), STR("bActorIsBeingDestroyed"), false)))
                return "mutation_unverified_native_inventory_layout_held_item";
        }
        auto* property = held_property->ContainerPtrToValuePtr<void>(pawn);
        if (held_property->GetObjectPropertyValue(property) == held)
            held_property->SetObjectPropertyValue(property, nullptr);
        if (!matches_layout(true)) return "mutation_unverified_native_inventory_layout_held_item";
    }
    return "applied";
}

std::string_view silverfish::native_guest_item::apply_detached_container_use(Unreal::UObject* pawn,
    Unreal::UObject* save, std::string_view body)
{
    constexpr std::string_view scope_error = "native_personal_consumable_container_scope";
    constexpr std::string_view row_error = "native_personal_consumable_container_row";
    if (!Unreal::IsInGameThreadRaw()) return scope_error;
    const auto report = parse_container_report(body);
    if (!report) return "native_personal_consumable_container_payload";

    Context context;
    Inventory inventory;
    if (!bind_detached_owner(context, pawn, save).empty() || !bind_inventory(context, inventory).empty())
        return scope_error;
    auto* backpack = inventory.backpack;
    auto* bag = backpack->ContainerPtrToValuePtr<void>(save);
    Unreal::FScriptArrayHelper live_bag(backpack, bag);
    std::map<Guid, int> locations;
    locations.emplace(report->source, -1);
    for (const auto& row : report->results)
        locations.emplace(row.guid, -1);
    if (live_bag.Num() < 1 || live_bag.Num() > max_inventory)
        return "native_personal_consumable_container_conflict_backpack_bounds";
    for (int index = 0; index < live_bag.Num(); ++index)
    {
        auto found = locations.find(inventory.identity(live_bag.GetRawPtr(index)));
        if (found != locations.end() && std::exchange(found->second, index) != -1)
            return "native_personal_consumable_container_conflict_duplicate_backpack_guid";
    }
    const auto conflicts_with_array = [&](Unreal::FArrayProperty* property, Unreal::UObject* owner, int limit) {
        Unreal::FScriptArrayHelper rows(property, property->ContainerPtrToValuePtr<void>(owner));
        if (rows.Num() < 0 || rows.Num() > limit) return true;
        for (int index = 0; index < rows.Num(); ++index)
            if (locations.contains(inventory.identity(rows.GetRawPtr(index)))) return true;
        return false;
    };
    for (auto* owner : {save, context.stock})
    {
        if (locations.contains(inventory.identity(inventory.armor->ContainerPtrToValuePtr<void>(owner))) ||
            locations.contains(inventory.identity(inventory.helmet->ContainerPtrToValuePtr<void>(owner))) ||
            conflicts_with_array(inventory.equipment, owner, max_bootstrap_equipment))
            return owner == save ? "native_personal_consumable_container_conflict_guest_equipment"
                                 : "native_personal_consumable_container_conflict_host_equipment";
    }
    if (conflicts_with_array(backpack, context.stock, max_inventory))
        return "native_personal_consumable_container_conflict_host_backpack";
    const auto source_index = locations.at(report->source);
    if (source_index < 0) return "native_personal_consumable_container_conflict_source_missing";
    const auto* source_row = live_bag.GetRawPtr(source_index);
    auto* source_type = Unreal::Cast<Unreal::UClass>(inventory.row_class(source_row));
    const bool starter = silverfish::native_guest_consumable::qualifies_starter_bag(source_type);
    auto* never_drop = field<Unreal::FBoolProperty>(inventory.type->GetStruct().Get(),
        STR("NeverDrop_21_57B44A714ED0B2B1776A5DA7627B4A8D"));
    if (!starter && !silverfish::native_guest_consumable::qualifies_stock_container(source_type))
        return "native_personal_consumable_container_conflict_source_unsupported";
    if (source_type->GetPathName() != RC::to_wstring(report->source_class))
        return "native_personal_consumable_container_conflict_source_class";
    if (!never_drop || (!starter && never_drop->GetPropertyValueInContainer(source_row)))
        return "native_personal_consumable_container_conflict_source_protected";
    if (inventory.ammo->GetPropertyValueInContainer(source_row) != report->source_before)
        return "native_personal_consumable_container_conflict_source_quantity";

    auto* base = inventory.item_class->GetMetaClass().Get();
    std::vector<Unreal::UClass*> rewards;
    if (!starter)
    {
        auto* defaults = source_type->GetClassDefaultObject().Get();
        auto* contents = field<Unreal::FArrayProperty>(source_type, STR("Contents"));
        auto* entry = contents ? Unreal::CastField<Unreal::FClassProperty>(contents->GetInner()) : nullptr;
        if (!defaults || !entry) return row_error;
        Unreal::FScriptArrayHelper choices(contents, contents->ContainerPtrToValuePtr<void>(defaults));
        for (int index = 0; index < choices.Num(); ++index)
        {
            auto* type = Unreal::Cast<Unreal::UClass>(entry->GetObjectPropertyValue(choices.GetRawPtr(index)));
            if (live(type) && base && type != base && type->IsChildOf(base)) rewards.push_back(type);
        }
        if (report->results.size() > rewards.size()) return row_error;
    }

    const auto additions = std::ranges::count_if(report->results, [](const auto& row) { return !row.before; });
    if (live_bag.Num() - 1 + additions > max_inventory) return "native_personal_consumable_container_capacity";
    using Value = std::unique_ptr<void, PropertyDeleter>;
    Value original(backpack->AllocateAndInitializeValue(), {backpack});
    Value staged(backpack->AllocateAndInitializeValue(), {backpack});
    if (!original || !staged) return "native_personal_consumable_container_storage";
    backpack->CopyCompleteValue(original.get(), bag);
    backpack->CopyCompleteValue(staged.get(), bag);
    Unreal::FScriptArrayHelper previous_bag(backpack, original.get());
    Unreal::FScriptArrayHelper next_bag(backpack, staged.get());
    next_bag.RemoveValues(source_index, 1);
    auto* value = field<Unreal::FIntProperty>(inventory.type->GetStruct().Get(), value_name);
    auto* weight = field<Unreal::FDoubleProperty>(inventory.type->GetStruct().Get(), weight_name);
    if (!value || !weight) return row_error;

    for (const auto& row : report->results)
    {
        Unreal::UClass* type{};
        if (starter)
        {
            // The local stock bag rolls its instance contents. Preserve the exact
            // resulting rows and never roll a second starter bag on the host.
            type = load_inventory_class(row.item_class, base);
            if (!type || silverfish::native_guest_consumable::qualifies_starter_bag(type)) return row_error;
        }
        else
        {
            const auto path = RC::to_wstring(row.item_class);
            const auto authored = std::ranges::find_if(rewards, [&](auto* candidate) {
                return candidate && candidate->GetPathName() == path;
            });
            if (authored == rewards.end()) return row_error;
            type = std::exchange(*authored, nullptr);
        }
        Value typed(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (!typed || !import_bootstrap_row(context, inventory, typed.get(), row.guid, type, row.text) ||
            inventory.ammo->GetPropertyValueInContainer(typed.get()) != row.after ||
            value->GetPropertyValueInContainer(typed.get()) < 0) return row_error;
        const int index = locations.at(row.guid);
        if ((index >= 0) != row.before.has_value())
            return index >= 0 ? "native_personal_consumable_container_conflict_reward_already_present"
                              : "native_personal_consumable_container_conflict_reward_stack_missing";
        if (row.before)
        {
            const auto* previous = previous_bag.GetRawPtr(index);
            if (inventory.row_class(previous) != type)
                return "native_personal_consumable_container_conflict_reward_stack_class";
            if (inventory.ammo->GetPropertyValueInContainer(previous) != *row.before)
                return "native_personal_consumable_container_conflict_reward_stack_quantity";
            if (never_drop->GetPropertyValueInContainer(previous) ||
                !silverfish::drop_item_class::stacks(type).value_or(false))
                return "native_personal_consumable_container_conflict_reward_stack_ineligible";

            // The imported wire row already round-tripped through this exporter.
            // Compare the stock calculation at the same precision and retain its
            // host-owned row, including the original stack's typed metadata.
            if (!silverfish::loot_escrow::calculate_stock_stack(
                    pawn, inventory.type, previous, typed.get(), row.after - *row.before))
                return "native_personal_consumable_container_conflict_reward_stack_calculation";
            const auto mass = weight->GetPropertyValueInContainer(typed.get());
            if (inventory.identity(typed.get()) != row.guid || inventory.row_class(typed.get()) != type ||
                inventory.ammo->GetPropertyValueInContainer(typed.get()) != row.after ||
                !std::isfinite(mass) || mass < 0 || value->GetPropertyValueInContainer(typed.get()) < 0)
                return "native_personal_consumable_container_conflict_reward_stack_shape";
            const auto calculated = inventory_item_text(context, inventory, typed.get());
            if (calculated.empty())
                return "native_personal_consumable_container_conflict_reward_stack_export";
            if (calculated != row.text)
                return "native_personal_consumable_container_conflict_reward_stack_result";
        }
        const int destination = index < 0 ? next_bag.AddValue() : index - (index > source_index ? 1 : 0);
        inventory.type->CopyCompleteValue(next_bag.GetRawPtr(destination), typed.get());
    }

    if (!ownership_current(context)) return "native_personal_consumable_container_conflict_owner_changed";
    if (!backpack->Identical(original.get(), bag)) return "native_personal_consumable_container_conflict_backpack_changed";
    backpack->CopyCompleteValue(bag, staged.get());
    if (ownership_current(context))
    {
        if (backpack->Identical(staged.get(), bag)) return "applied";
        backpack->CopyCompleteValue(bag, original.get());
        if (backpack->Identical(original.get(), bag)) return "native_personal_consumable_container_rolled_back";
    }
    return "mutation_unverified_native_personal_consumable_container_commit";
}

std::string_view silverfish::native_guest_item::apply_ordinary_sewer_exchange(Unreal::UWorld* world,
    const InventoryBootstrapVisit& visit, std::span<const borough_barter::SewerInventoryChange> changes)
{
    constexpr std::string_view wrong_owner{"sewer_exchange_projection_owner"};
    constexpr std::string_view changed{"sewer_exchange_projection_backpack_changed"};
    constexpr std::string_view bad_row{"sewer_exchange_projection_row"};
    if (changes.size() < 2 || changes.size() > 33 ||
        !native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope)) return wrong_owner;
    const auto seat = native_guest_join::clock_seat(world, visit.visit, visit.map);
    if (!seat || !seat->pawn || RC::to_utf8_string(seat->pawn->GetFullName()) != visit.pawn) return wrong_owner;
    Context context;
    Inventory inventory;
    StockCarryWeight carry;
    if (!bind_hydrated_inventory_owner(context, seat->pawn, seat->save) ||
        !ordinary_inventory_current(context, visit) || !bind_inventory(context, inventory).empty() || !carry.bind(context))
        return wrong_owner;
    auto* bag = inventory.backpack->ContainerPtrToValuePtr<void>(context.save);
    using Value = std::unique_ptr<void, PropertyDeleter>;
    Value original(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    Value staged(inventory.backpack->AllocateAndInitializeValue(), {inventory.backpack});
    if (!original || !staged) return bad_row;
    inventory.backpack->CopyCompleteValue(original.get(), bag);
    inventory.backpack->CopyCompleteValue(staged.get(), original.get());
    Unreal::FScriptArrayHelper next(inventory.backpack, staged.get());
    if (next.Num() < 0 || next.Num() > max_inventory) return bad_row;

    std::set<Guid> identities;
    auto* base = inventory.item_class->GetMetaClass().Get();
    unsigned payments{}, rewards{};
    bool matching_before = true, matching_after = true;
    for (const auto& item : changes)
    {
        if (item.guid == Guid{} || !identities.insert(item.guid).second || item.before < 0 || item.after < 0 ||
            item.before == item.after || (item.after == 0) != item.row.empty()) return bad_row;
        auto* type = load_inventory_class(item.item_class, base);
        const auto stacks = silverfish::drop_item_class::stacks(type);
        if (!stacks || (!*stacks && (item.before > 1 || item.after > 1))) return bad_row;
        int found{-1};
        for (int index = 0; index < next.Num(); ++index)
        {
            const auto* row = next.GetRawPtr(index);
            if (inventory.identity(row) != item.guid) continue;
            if (found >= 0 || inventory.row_class(row) != type) return changed;
            found = index;
        }
        auto* previous = found < 0 ? nullptr : next.GetRawPtr(found);
        const auto units = [&](const void* row) {
            return *stacks ? inventory.ammo->GetPropertyValueInContainer(row) : 1;
        };
        const int current = previous ? units(previous) : 0;
        const bool preimage = current == item.before;
        matching_before &= preimage;
        item.after > item.before ? ++rewards : ++payments;

        Value exact(inventory.type->AllocateAndInitializeValue(), {inventory.type});
        if (item.after && (!exact || !import_bootstrap_row(context, inventory, exact.get(), item.guid, type, item.row) ||
                           units(exact.get()) != item.after)) return bad_row;
        matching_after &= current == item.after && (!item.after || inventory.type->Identical(previous, exact.get()));
        if (!preimage) continue;
        if (!item.after)
        {
            next.RemoveValues(found, 1);
            continue;
        }
        if (previous && (!*stacks || !silverfish::loot_escrow::stock_stack_matches(context.pawn,
            inventory.type, previous, exact.get(), item.after - item.before))) return changed;
        if (found < 0 && next.Num() >= max_inventory) return bad_row;
        auto* destination = next.GetRawPtr(found < 0 ? next.AddValue() : found);
        inventory.type->CopyCompleteValue(destination, exact.get());
    }
    if (!payments || rewards != 1 || pack_guid_is_carried_elsewhere(context.save, inventory, identities) ||
        !ordinary_inventory_current(context, visit) || !inventory.backpack->Identical(original.get(), bag)) return changed;
    if (matching_after) return "already";
    if (!matching_before) return changed;

    inventory.backpack->CopyCompleteValue(bag, staged.get());
    if (inventory.backpack->Identical(staged.get(), bag))
    {
        context.instance->ProcessEvent(carry.recalculate, nullptr);
        if (ordinary_inventory_current(context, visit) && inventory.backpack->Identical(staged.get(), bag) &&
            carry.valid(context)) return "applied";
    }
    if (ordinary_inventory_current(context, visit))
    {
        inventory.backpack->CopyCompleteValue(bag, original.get());
        context.instance->ProcessEvent(carry.recalculate, nullptr);
        if (ordinary_inventory_current(context, visit) && inventory.backpack->Identical(original.get(), bag) &&
            carry.valid(context)) return "sewer_exchange_projection_rolled_back";
    }
    return "mutation_unverified_sewer_exchange_projection";
}

std::string_view silverfish::native_guest_item::restore_inventory_selection(Unreal::UObject* pawn, Unreal::UObject* save)
{
    constexpr std::string_view wrong_owner = "guest_inventory_selection_owner";
    constexpr std::string_view bad_slot = "guest_inventory_selection_slot";
    Context context;
    if (!bind_hydrated_inventory_owner(context, pawn, save)) return wrong_owner;

    Inventory item;
    if (!bind_inventory(context, item).empty()) return "guest_inventory_selection_schema";
    const auto selected = item.selected->GetPropertyValueInContainer(save);
    Unreal::FScriptArrayHelper slots(item.equipment, item.equipment->ContainerPtrToValuePtr<void>(save));
    if (selected < -1 || selected >= slots.Num()) return bad_slot;
    if (selected == -1) return {};
    auto* row = slots.GetRawPtr(selected);
    auto* target = item.row_class(row);
    if (!target) return item.identity(row) == Guid{} ? "" : bad_slot;
    auto* base = find<Unreal::UClass>(equipment_base_path);
    context.weapon = Unreal::Cast<Unreal::UClass>(target);
    context.guid = item.identity(row);
    if (selected >= quick_slots || !base || !live(context.weapon) || !context.weapon->IsChildOf(base) ||
        context.guid == Guid{} || !locate(context, item).empty() || item.equipment_index != selected) return bad_slot;

    if (auto* held = object(pawn, STR("EquipedItem")))
        return equipped(context, item) == held ? "" : "guest_inventory_selection_already_held";
    if (!ready_pawn(context)) return "guest_inventory_selection_not_ready";
    EquipCall call;
    if (!call.valid(pawn)) return "guest_inventory_selection_stock_equip_unavailable";
    const Unreal::FWeakObjectPtr pawn_ref{pawn}, save_ref{save};
    call.invoke(pawn, selected);

    Inventory after;
    if (pawn_ref.Get() != pawn || save_ref.Get() != save || object(pawn, STR("Save")) != save ||
        object(context.instance, STR("SaveSlot_Ref")) != save) return wrong_owner;
    if (!locate(context, after).empty() || after.equipment_index != selected || !equipped(context, after))
        return "guest_inventory_selection_not_ready";
    return {};
}

std::string_view silverfish::native_guest_item::refresh_inventory_bootstrap_stats(Unreal::UObject* pawn, Unreal::UObject* save)
{
    constexpr std::string_view bad_schema = "guest_inventory_bootstrap_stats_schema";
    constexpr std::string_view not_ready = "guest_inventory_bootstrap_stats_not_ready";
    Context context;
    if (!bind_hydrated_inventory_owner(context, pawn, save)) return not_ready;
    Inventory inventory;
    if (!bind_inventory(context, inventory).empty()) return bad_schema;
    auto* defaults = pawn->GetClassPrivate()->GetClassDefaultObject().Get();
    auto* head = field<Unreal::FStructProperty>(pawn, STR("Helm_Struct"));
    auto* torso = field<Unreal::FStructProperty>(pawn, STR("Armor_Struct"));
    auto* disguise = field<Unreal::FByteProperty>(pawn, STR("Disguise"));
    auto* carry = field<Unreal::FDoubleProperty>(pawn, STR("Inventory_CarryWeight"));
    auto* health = field<Unreal::FDoubleProperty>(save, STR("PlayerHealth"));
    if (!defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) || !head || !torso || !disguise ||
        !carry || !health) return bad_schema;
    const auto hp = health->GetPropertyValueInContainer(save);
    if (!std::isfinite(hp)) return bad_schema;
    if (hp <= 0.0) return not_ready;

    const bool helmet = inventory.row_class(inventory.helmet->ContainerPtrToValuePtr<void>(save)) != nullptr;
    const bool armor = inventory.row_class(inventory.armor->ContainerPtrToValuePtr<void>(save)) != nullptr;
    const bool update_disguise = armor || disguise->GetPropertyValueInContainer(pawn) != 0;
    // Stock dynamic stats use this pawn reference for movement and passives,
    // even when neither armor slot contains an item.
    const auto instance_ready = [&] { return object(pawn, STR("As Game Instance FP")) == context.instance; };
    if (!instance_ready()) return not_ready;

    struct Refresh
    {
        Unreal::UObject* owner;
        const Unreal::TCHAR* path;
        const Unreal::TCHAR* name;
        bool needed;
        bool requires_local_player{};
        Unreal::UFunction* function{};
    };
    std::array actions{
        Refresh{pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Compile_VoxSetup"),
            STR("Compile_VoxSetup"), bootstrapped_inventory.character},
        Refresh{context.instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:UpdateHelmet"),
            STR("UpdateHelmet"), helmet || !head->Identical_InContainer(pawn, defaults)},
        Refresh{context.instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:UpdateArmor"),
            STR("UpdateArmor"), armor || !torso->Identical_InContainer(pawn, defaults)},
        Refresh{pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Configure_Disguise"),
            STR("Configure_Disguise"), update_disguise},
        // Stock Calc_CarryWeight also recompiles passives and applies dynamic stats.
        Refresh{context.instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:Calc_CarryWeight"),
            STR("Calc_CarryWeight"), true},
        // Run the stock jump calculation after the new save and passive cache are in place.
        Refresh{pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Calc_JumpVelocity"),
            STR("Calc_JumpVelocity"), true, true},
    };
    for (auto& action : actions)
    {
        if (!action.needed) continue;
        auto* function = find<Unreal::UFunction>(action.path);
        if (!function || action.owner->GetFunctionByNameInChain(Unreal::FName{action.name}) != function ||
            function->GetOuterPrivate() != action.owner->GetClassPrivate() ||
            function->GetNumParms() != 0 || function->GetParmsSize() != 0 || function->GetReturnProperty() ||
            function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return bad_schema;
        action.function = function;
    }
    const Unreal::FWeakObjectPtr pawn_ref{pawn}, controller_ref{context.controller}, instance_ref{context.instance},
        world_ref{context.world}, connection_ref{context.connection};
    const auto still_current = [&] {
        return inventory_bootstrap_ready(save) && pawn_ref.Get() == pawn && controller_ref.Get() == context.controller &&
            instance_ref.Get() == context.instance && world_ref.Get() == context.world && connection_ref.Get() == context.connection &&
            static_cast<Unreal::AActor*>(pawn)->GetWorld() == context.world &&
            object(pawn, STR("Controller")) == context.controller && object(context.controller, STR("Pawn")) == pawn &&
            object(object(context.world, STR("NetDriver")), STR("ServerConnection")) == context.connection &&
            object(context.world, STR("OwningGameInstance")) == context.instance &&
            object(pawn, STR("Save")) == save && object(context.instance, STR("SaveSlot_Ref")) == save;
    };
    for (const auto& action : actions)
    {
        if (!action.function) continue;
        if (action.requires_local_player && object(context.instance, STR("As Player FP")) != pawn) return not_ready;
        action.owner->ProcessEvent(action.function, nullptr);
        if (!still_current()) return not_ready;
        if (!instance_ready()) return not_ready;
    }
    // Calc_CarryWeight selects the local stock player before compiling passives.
    if (object(context.instance, STR("As Player FP")) != pawn) return not_ready;
    const auto weight = carry->GetPropertyValueInContainer(pawn);
    return std::isfinite(weight) && weight >= 0.0 ? "" : "guest_inventory_bootstrap_stats_readback";
}

std::string_view silverfish::native_guest_item::project_ordinary_reload(
    Unreal::UWorld* world, const ReloadProjection& projection)
{
    constexpr std::string_view invalid = "guest_reload_projection_unavailable";
    constexpr std::string_view wrong_owner = "guest_reload_projection_owner_unavailable";
    constexpr std::string_view wrong_weapon = "guest_reload_projection_weapon_changed";
    constexpr std::string_view wrong_reserve = "guest_reload_projection_reserve_changed";
    const bool switched = !projection.previous_ammo.empty();
    const auto previous_rounds = switched ? projection.previous_rounds : projection.rounds_before;
    if (!Unreal::IsInGameThreadRaw() || projection.revision == 0 || projection.revision >= (1ULL << 53) ||
        projection.receipt_key.empty() || previous_rounds < 0 || previous_rounds > 4096 || projection.rounds_after > 4096 ||
        (switched && (projection.rounds_before != 0 || projection.previous_ammo == projection.ammo_class ||
            (previous_rounds == 0 ? projection.returned_guid != "-" || projection.returned_row != "-"
                                  : projection.returned_guid.empty() || projection.returned_row.empty()))) ||
        (!switched && (projection.previous_rounds != 0 || !projection.returned_guid.empty() ||
                                         !projection.returned_row.empty())) ||
        projection.stacks.empty() || projection.stacks.size() > max_reload_debits ||
        projection.rounds_before < 0 || projection.rounds_after <= projection.rounds_before ||
        projection.reserve_after < 0 || projection.reserve_before <= projection.reserve_after ||
        projection.rounds_after - projection.rounds_before != projection.reserve_before - projection.reserve_after)
        return invalid;

    const auto current_visit = [&] {
        return native_guest_join::ordinary_visit_matches(
            world, projection.session, projection.visit, projection.map, projection.scope);
    };
    if (!current_visit()) return wrong_owner;
    const auto snapshot = session_observation::observe(world, session_observation::Seat::guest, projection.map, false);
    const auto visit = snapshot ? native_guest_join::ordinary_visit(*snapshot) : std::nullopt;
    if (!visit || snapshot->pawns.front().name != projection.pawn) return wrong_owner;
    if (projected_reload.session == projection.session && projected_reload.visit == projection.visit &&
        projected_reload.scope == projection.scope && projected_reload.connection.Get() == snapshot->server_connection &&
        projected_reload.pawn.Get() == snapshot->pawns.front().actor && projected_reload.save.Get() == visit->save &&
        projection.revision <= projected_reload.revision)
    {
        if (projected_reload.verified && projection.revision == projected_reload.revision &&
            projected_reload.receipt_key == projection.receipt_key)
            return reload_projection_replayed;
        return "guest_reload_projection_stale";
    }

    Context context;
    context.world = world;
    context.pawn = snapshot->pawns.front().actor;
    context.controller = snapshot->controller;
    context.instance = object(world, STR("OwningGameInstance"));
    context.save = visit->save;
    if (!live(context.save) || context.save->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
        object(context.pawn, STR("Save")) != context.save || object(context.instance, STR("SaveSlot_Ref")) != context.save)
        return wrong_owner;
    if (!parse_guid(projection.guid, context.guid)) return invalid;

    auto* receiver = object(context.pawn, STR("EquipedItem"));
    context.weapon = live(receiver) ? qualified_weapon(receiver->GetClassPrivate()) : nullptr;
    Inventory view;
    if (!context.weapon || !locate(context, view).empty() || !view.item || equipped(context, view) != receiver)
        return wrong_weapon;
    auto* actor = projection.underbarrel ? active_loki_barrel(context.pawn, receiver) : receiver;
    if (!actor || (!projection.underbarrel && object(receiver, STR("InputIntercept")))) return wrong_weapon;

    const auto* bolt = projection.underbarrel ? nullptr : stock_bolt(context.weapon);
    const auto* receiver_profile = stock_magazine(context.weapon);
    const auto* profile = projection.underbarrel ? &loki_magazine : receiver_profile;
    auto* old_ammo = mounted_ammo(actor);
    const auto* old_round = profile ? magazine_round(*profile, old_ammo) : nullptr;
    auto* ammo = old_ammo;
    const auto* round = old_round;
    const profiles::StockAmmo* restore_round{};
    if (switched)
    {
        round = selectable_round(projection.ammo_class, profile, bolt != nullptr, ammo);
        auto* restore_ammo = old_ammo;
        restore_round = selectable_round(projection.previous_ammo, profile, bolt != nullptr, restore_ammo);
        if (!round || !restore_round || restore_ammo != old_ammo) return wrong_weapon;
    }
    auto* rounds = field<Unreal::FIntProperty>(actor, STR("Ammo"));
    auto* capacity = field<Unreal::FIntProperty>(actor, STR("MagSize"));
    auto* update = find<Unreal::UFunction>(projection.underbarrel ? loki_base_update : update_mag_path);
    AmmoStackSchema stack_schema;
    const auto expected_mounted = switched ? projection.previous_ammo : projection.ammo_class;
    if (!old_ammo || RC::to_utf8_string(old_ammo->GetPathName()) != expected_mounted ||
        !stack_schema.read(ammo, view) ||
        !rounds || !capacity || !update || actor->GetFunctionByNameInChain(Unreal::FName{STR("Update_Mag")}) != update ||
        update->GetNumParms() != 0 || update->GetParmsSize() != 0 || update->GetReturnProperty() ||
        !ordinary_magazine_payload(receiver_profile, context, view, receiver) ||
        (bolt && (!stock_bolt_shape(actor, *bolt) || !bolt_round(actor, old_ammo, stock_projectile(actor)) ||
                  !mounted_payload_matches(receiver, view))) ||
        (profile && (!old_round || !stock_magazine_shape(actor, *profile) ||
            !stock_round_matches(actor, old_ammo, stock_projectile(actor, old_round->projectile_count), old_round))) ||
        (projection.underbarrel && old_round != saved_magazine_round(loki_magazine, context.weapon, view, true)))
        return wrong_weapon;
    const auto stored = [&](const Inventory& current) {
        return projection.underbarrel ? loki_rounds(current) : current.ammo->GetPropertyValueInContainer(current.item);
    };
    if (projection.rounds_after > capacity->GetPropertyValueInContainer(actor) ||
        previous_rounds > capacity->GetPropertyValueInContainer(actor) ||
        rounds->GetPropertyValueInContainer(actor) != previous_rounds || stored(view) != previous_rounds)
        return wrong_weapon;

    std::vector<ReserveStack> stacks;
    std::int32_t reserve{};
    if (!snapshot_reserve(context, view, ammo, stacks, reserve) || reserve != projection.reserve_before)
        return wrong_reserve;
    if (!match_reload_debits(stacks, stack_schema, projection.stacks, reserve - projection.reserve_after))
        return wrong_reserve;

    using Value = std::unique_ptr<void, PropertyDeleter>;
    auto* backpack = view.backpack->ContainerPtrToValuePtr<void>(context.save);
    const Value previous(view.backpack->AllocateAndInitializeValue(), {view.backpack});
    const Value staged(view.backpack->AllocateAndInitializeValue(), {view.backpack});
    const Value selected(view.type->AllocateAndInitializeValue(), {view.type});
    if (!previous || !staged || !selected) return invalid;
    view.backpack->CopyCompleteValue(previous.get(), backpack);
    view.backpack->CopyCompleteValue(staged.get(), backpack);
    view.type->CopyCompleteValue(selected.get(), view.item);
    Unreal::FScriptArrayHelper staged_rows(view.backpack, staged.get());
    apply_reload_debits(staged_rows, view, stack_schema, stacks);

    if (switched && previous_rounds > 0)
    {
        Guid returned_guid{};
        AmmoStackSchema old_schema;
        if (!parse_guid(projection.returned_guid, returned_guid) || !old_schema.read(old_ammo, view) ||
            staged_rows.Num() >= max_inventory) return wrong_reserve;
        auto returned_context = context;
        returned_context.guid = returned_guid;
        Inventory collision;
        if (!locate(returned_context, collision).empty() || collision.item) return wrong_reserve;
        auto* destination = staged_rows.GetRawPtr(staged_rows.AddValue());
        if (!import_bootstrap_row(context, view, destination, returned_guid, old_ammo, projection.returned_row) ||
            view.ammo->GetPropertyValueInContainer(destination) != previous_rounds ||
            !old_schema.totals_match(destination, previous_rounds)) return wrong_reserve;
    }

    const Unreal::FWeakObjectPtr pawn_handle{context.pawn}, save_handle{context.save},
        receiver_handle{receiver}, actor_handle{actor};
    const auto still_selected = [&](Inventory& current) {
        return current_visit() && pawn_handle.Get() == context.pawn && save_handle.Get() == context.save &&
            receiver_handle.Get() == receiver && actor_handle.Get() == actor &&
            object(context.controller, STR("Pawn")) == context.pawn &&
            object(context.pawn, STR("Save")) == context.save && object(context.instance, STR("SaveSlot_Ref")) == context.save &&
            locate(context, current).empty() && current.item && equipped(context, current) == receiver &&
            (projection.underbarrel ? active_loki_barrel(context.pawn, receiver) == actor
                                    : !object(receiver, STR("InputIntercept")));
    };

    // All writes and stock readback run in the same world turn. Retire this
    // revision before stock callbacks so a reentrant submit cannot debit twice.
    projected_reload = {std::string{projection.session}, std::string{projection.visit},
        std::string{projection.scope}, projection.revision, snapshot->server_connection, context.pawn, context.save,
        std::string{projection.receipt_key}};
    if (switched)
    {
        if (!select_stock_round(actor, ammo, *round, projection.underbarrel)) return wrong_weapon;
        Inventory changed;
        if (!still_selected(changed) || !changed.backpack->Identical(backpack, previous.get()))
            return "mutation_unverified_guest_reload_projection";
        if (mounted_ammo(actor) != ammo || rounds->GetPropertyValueInContainer(actor) != previous_rounds ||
            stored(changed) != previous_rounds || projection.rounds_after > capacity->GetPropertyValueInContainer(actor) ||
            !mounted_payload_matches(receiver, changed) ||
            (bolt ? !bolt_round(actor, ammo, stock_projectile(actor))
                  : !stock_round_matches(actor, ammo, stock_projectile(actor, round->projectile_count), round)))
        {
            if (select_stock_round(actor, old_ammo, *restore_round, projection.underbarrel) && still_selected(changed))
            {
                changed.type->CopyCompleteValue(changed.item, selected.get());
                rounds->SetPropertyValueInContainer(actor, previous_rounds);
                actor->ProcessEvent(update, nullptr);
            }
            return "mutation_unverified_guest_reload_projection";
        }
        view = changed;
    }
    view.backpack->CopyCompleteValue(backpack, staged.get());
    if (!projection.underbarrel)
        view.ammo->SetPropertyValueInContainer(view.item, projection.rounds_after);
    rounds->SetPropertyValueInContainer(actor, projection.rounds_after);
    actor->ProcessEvent(update, nullptr);

    Inventory after;
    if (still_selected(after) && after.backpack->Identical(backpack, staged.get()))
    {
        const auto primary_before = view.ammo->GetPropertyValueInContainer(selected.get());
        if (rounds->GetPropertyValueInContainer(actor) == projection.rounds_after && stored(after) == projection.rounds_after &&
            mounted_ammo(actor) == ammo && ordinary_magazine_payload(receiver_profile, context, after, receiver) &&
            (!switched || mounted_payload_matches(receiver, after)) &&
            (!projection.underbarrel || (after.ammo->GetPropertyValueInContainer(after.item) == primary_before &&
                saved_magazine_round(loki_magazine, context.weapon, after, true) == round)))
        {
            if (projected_reload.receipt_key == projection.receipt_key) projected_reload.verified = true;
            return {};
        }

        // Restore both stock stores only while the same detached save and slot
        // still own the staged values. A replacement visit is never touched.
        if (switched && (!select_stock_round(actor, old_ammo, *restore_round, projection.underbarrel) ||
                         !still_selected(after) || !after.backpack->Identical(backpack, staged.get())))
            return "mutation_unverified_guest_reload_projection";
        after.backpack->CopyCompleteValue(backpack, previous.get());
        after.type->CopyCompleteValue(after.item, selected.get());
        rounds->SetPropertyValueInContainer(actor, previous_rounds);
        actor->ProcessEvent(update, nullptr);
    }
    return "mutation_unverified_guest_reload_projection";
}

Unreal::UObject* silverfish::native_guest_item::active_loki_barrel(Unreal::UObject* pawn, Unreal::UObject* receiver)
{
    auto* child = mounted_loki(receiver, pawn);
    return child && boolean(receiver, STR("Tertiary_Mode"), true) && object(receiver, STR("InputIntercept")) == child
        ? child : nullptr;
}

std::string silverfish::native_guest_item::local_equipped_identity(Unreal::UObject* pawn, Unreal::UObject* receiver)
{
    if (!live(pawn) || !live(receiver) || object(pawn, STR("EquipedItem")) != receiver) return {};
    Context context;
    context.save = object(pawn, STR("Save"));
    if (!live(context.save) || context.save->GetClassPrivate() != find<Unreal::UClass>(save_path)) return {};
    Inventory inventory;
    if (!bind_inventory(context, inventory).empty()) return {};
    Unreal::FScriptArrayHelper rows(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(context.save));
    const auto index = inventory.selected->GetPropertyValueInContainer(context.save);
    if (index < 0 || index >= rows.Num() || rows.Num() > max_inventory) return {};
    const auto* row = rows.GetRawPtr(index);
    if (inventory.row_class(row) != receiver->GetClassPrivate()) return {};
    const auto guid = inventory.identity(row);
    return guid != Guid{} ? std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]) : std::string{};
}

Unreal::UClass* silverfish::native_guest_item::carried_item_class(Unreal::UObject* save, std::string_view guid)
{
    Context context;
    context.save = save;
    if (!Unreal::IsInGameThreadRaw() || !live(save) || save->GetClassPrivate() != find<Unreal::UClass>(save_path) ||
        !parse_guid(guid, context.guid)) return nullptr;
    Inventory inventory;
    if (!locate(context, inventory).empty() || !inventory.item) return nullptr;
    return Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item));
}

bool silverfish::native_guest_item::bind_stock_npc_contact_reference(Unreal::UObject* candidate)
{
    if (!Unreal::IsInGameThreadRaw() || !live(candidate) ||
        candidate->GetClassPrivate() != find<Unreal::UClass>(STR("/Script/Engine.TargetPoint"))) return false;
    auto* marker = static_cast<Unreal::AActor*>(candidate);
    auto* target = object(marker, STR("Owner"));
    auto* role = field<Unreal::FByteProperty>(target, STR("Role"));
    const bool replicated = role && role->GetPropertyValueInContainer(target) == 1;
    if (!campaign_npc::is_spawned_stock_npc(target) || !available_projectile_target(target, marker->GetWorld(), replicated))
        return false;
    const auto point = actor_aim_vector(marker, STR("/Script/Engine.Actor:K2_GetActorLocation"));
    if (!point) return false;
    const auto height = (*point)[2] - 262144; // Base height of the stock NPC reference markers.
    const auto id = std::round(height);
    if (!(id >= 1 && id <= 65535 && std::abs(height - id) < .25)) return false;
    contact_references.insert_or_assign(target, ContactReference{Unreal::FWeakObjectPtr(marker), static_cast<unsigned>(id)});
    return true;
}

void silverfish::native_guest_item::clear_stock_npc_contact_references()
{
    if (Unreal::IsInGameThreadRaw()) contact_references.clear();
}

Unreal::UObject* silverfish::native_guest_item::shared_npc_target(std::string_view identity, Unreal::UWorld* world)
{
    return resolve_shared_npc(identity, world);
}

Unreal::UObject* silverfish::native_guest_item::shared_npc_reference(std::string_view identity, Unreal::UWorld* world)
{
    return resolve_npc_reference(identity, world);
}

std::optional<std::string> silverfish::native_guest_item::projectile_world_identity(Unreal::UWorld* world, Unreal::UObject* target,
    Unreal::UObject* component, Unreal::UObject* server)
{
    if (!Unreal::IsInGameThreadRaw() || !live(target) || !live(component) || component->GetOuterPrivate() != target)
        return {};
    namespace props = silverfish::native_stock_prop_motion;
    if (!target->HasAnyFlags(Unreal::RF_WasLoaded))
    {
        if (props::projectile_body(world, target, false) != component) return {};
        const auto reference = props::guest_runtime_reference(world, server, target);
        return reference ? std::format("runtime:{}", reference) : std::string{};
    }
    if (props::projectile_body(world, target, false) != component && !placed_destructible_damage(target, world))
        return {};
    auto identity = shared_contact_identity(target);
    if (identity.empty()) return {};
    return identity;
}

bool silverfish::native_guest_item::is_authored_destructible_contact(Unreal::UObject* target, Unreal::UWorld* world)
{
    return Unreal::IsInGameThreadRaw() && placed_destructible_damage(target, world);
}

std::string silverfish::native_guest_item::shared_contact_identity(Unreal::UObject* target)
{
    if (!live(target)) return {};
    const auto number = contact_reference(target);
    if (number) return std::format("npc:{}", number);
    if (silverfish::campaign_npc::is_spawned_stock_npc(target)) return {};
    auto path = RC::to_utf8_string(target->GetPathName());
    return valid_contact_path(path) ? std::move(path) : std::string{};
}

silverfish::native_guest_item::ShotView silverfish::native_guest_item::capture_shot_view(
    Unreal::UObject* pawn, Unreal::UObject* held, Unreal::UObject* barrel)
{
    ShotView view;
    auto* camera = shot_component(pawn, STR("Camera"), camera_component);
    if (!camera) return view;
    const auto direction = actor_aim_vector(camera, component_forward);
    if (!direction || std::abs(std::hypot((*direction)[0], (*direction)[1], (*direction)[2]) - 1.0) > 0.001)
        return view;
    view.direction = *direction;
    const auto eye = actor_aim_vector(camera, component_location);
    if (!eye) return view;
    const auto aim = guest_aim_point(pawn, held, *eye, view.direction);
    if (auto* muzzle = shot_component(barrel ? barrel : held, STR("Arrow_Muzzle"), muzzle_component))
        view.muzzle = actor_aim_vector(muzzle, component_location);

    const auto range = stock_sight_range(pawn);
    if (!aim && !view.muzzle) return view;
    view.eye = eye;
    // Keep the guest's origin even when its camera trace cannot resolve a target.
    view.target = aim ? aim->point : ahead(*view.muzzle, view.direction, std::max(1.0, range));
    if (!view.muzzle || range <= 0.0) return view;

    const auto axis = shot_axis(*view.muzzle, *view.target, view.direction);
    // A foreground sight obstruction can be behind the muzzle. Trace forward
    // from the muzzle in that case, using the same centerline as the stock launch.
    const auto target_offset = difference(*view.target, *view.muzzle);
    const auto target_distance = target_offset[0] * axis[0] + target_offset[1] * axis[1] + target_offset[2] * axis[2];
    // When the sight hits a capsule, allow another meter to reach its projectile collision.
    const auto distance = target_distance >= 1.0 ? target_distance + 100.0 : range;
    const auto end = ahead(*view.muzzle, axis, distance);
    const auto hit = trace_shot(pawn, *view.muzzle, end, projectile_trace, std::array{held});
    const auto world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
    if (hit && hit->hit && available_projectile_target(hit->actor, world) && takes_projectile_damage(hit->actor))
    {
        if (auto identity = shared_contact_identity(hit->actor); !identity.empty())
        {
            view.contact_actor = std::move(identity);
            view.contact = hit->point;
        }
    }
    return view;
}

bool silverfish::native_guest_item::take_ammo_supported(Unreal::UObject* item_class, int rounds)
{
    if (rounds <= 0) return false;
    const auto firearm = resident_firearm(item_class);
    return firearm && can_take_ammo(*firearm, rounds);
}

silverfish::native_guest_item::TakeAmmoResult silverfish::native_guest_item::take_ammo_ordinary(
    Unreal::UWorld* world, const InventoryBootstrapVisit& visit, Unreal::UObject* pawn, Unreal::UObject* save,
    std::string_view source, int expected)
{
    constexpr std::string_view invalid = "native_inventory_take_ammo_refused_owner_or_selection";
    Context context;
    if (!Unreal::IsInGameThreadRaw() || expected < 1 || !parse_guid(source, context.guid) ||
        !native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope) ||
        !bind_hydrated_inventory_owner(context, pawn, save) || context.world != world ||
        RC::to_utf8_string(pawn->GetFullName()) != visit.pawn || !ordinary_inventory_current(context, visit))
        return {false, invalid};
    return take_ammo_transaction<true>(context, StackSplit{{}, expected, expected}, &visit);
}

std::string_view silverfish::native_guest_item::rollback_take_ammo_ordinary(
    Unreal::UWorld* world, const InventoryBootstrapVisit& visit, std::string_view source_guid,
    std::string_view weapon_class, int rounds, std::string_view ammo_guid, std::string_view ammo_class)
{
    constexpr auto wrong_owner = "native_inventory_take_ammo_rollback_refused_owner";
    constexpr auto changed = "native_inventory_take_ammo_rollback_refused_changed";
    if (!native_guest_join::ordinary_visit_matches(world, visit.session, visit.visit, visit.map, visit.scope)) return wrong_owner;
    const auto seat = native_guest_join::clock_seat(world, visit.visit, visit.map);
    if (!seat || !inventory_bootstrap_ready(seat->save) || RC::to_utf8_string(seat->pawn->GetFullName()) != visit.pawn)
        return wrong_owner;
    Context context;
    context.world = world;
    context.pawn = seat->pawn;
    context.save = seat->save;
    context.controller = seat->controller;
    context.connection = seat->connection;
    context.instance = object(world, STR("OwningGameInstance"));
    const auto current = [&] { return inventory_bootstrap_ready(context.save) && ordinary_inventory_current(context, visit); };
    Guid reserve;
    if (!current()) return wrong_owner;
    if (rounds < 1 || !parse_guid(source_guid, context.guid) || !parse_guid(ammo_guid, reserve) || reserve == context.guid ||
        !content_paths::item_class(weapon_class, 512) || !content_paths::item_class(ammo_class, 512))
        return "native_inventory_take_ammo_rollback_refused_arguments";
    const auto receipt = std::ranges::find_if(recent_take_ammo, [&](const TakeAmmoBeforeImage& row) {
        return row.pawn.Get() == context.pawn && row.save.Get() == context.save && row.session == visit.session &&
            row.visit == visit.visit && row.scope == visit.scope && row.source == context.guid && row.reserve == reserve && row.rounds == rounds;
    });
    if (receipt == recent_take_ammo.end()) return "native_inventory_take_ammo_rollback_refused_receipt";
    auto* expected_weapon = Unreal::Cast<Unreal::UClass>(receipt->weapon.Get());
    auto* expected_ammo = Unreal::Cast<Unreal::UClass>(receipt->ammo.Get());
    const auto firearm = resident_firearm(expected_weapon);
    if (!firearm || !can_take_ammo(*firearm, rounds) || !live(expected_ammo) ||
        RC::to_utf8_string(expected_weapon->GetPathName()) != weapon_class ||
        RC::to_utf8_string(expected_ammo->GetPathName()) != ammo_class ||
        !ready_pawn(context) || std::ranges::any_of(smg_holds, [&](const SmgHold& hold) {
            return hold.fenced && hold.pawn.Get() == context.pawn;
        })) return changed;

    Inventory weapon, ammo;
    auto ammo_context = context;
    ammo_context.guid = reserve;
    context.weapon = expected_weapon;
    if (!locate(context, weapon).empty() || !weapon.item || !locate(ammo_context, ammo, expected_ammo).empty()) return changed;
    auto* weight = field<Unreal::FDoubleProperty>(weapon.type->GetStruct().Get(), weight_name);
    const auto* bolt = firearm->bolt;
    const auto saved_round = resident_saved_round(*firearm, weapon);
    const auto* stock_round = bolt ? bolt_unload_round(expected_ammo) : stock_ammo_class(expected_ammo);
    const bool exact_ammo = (bolt ? stock_round && (!saved_round || saved_round->ammo == expected_ammo)
                                  : saved_round && saved_round->ammo == expected_ammo) &&
        (!stock_round || ammo_item_row_matches(expected_ammo, *stock_round));
    if (!weight || !exact_ammo) return changed;
    const int count = weapon.ammo->GetPropertyValueInContainer(weapon.item);
    const double mass = weight->GetPropertyValueInContainer(weapon.item);
    TakeAmmoHeld held;
    if (!held.bind(context, weapon, *firearm, count) || (held.actor && mounted_ammo(held.actor) != expected_ammo)) return changed;
    const Unreal::FWeakObjectPtr held_identity{held.actor};
    const auto held_in_place = [&] {
        return !held.actor || (held_identity.Get() == held.actor && object(context.pawn, STR("EquipedItem")) == held.actor);
    };
    const double loaded_held = held.actor && held.actor == receipt->held.Get() ? receipt->held_weight : receipt->loaded_weight;
    const auto held_matches = [&](int expected, double expected_weight) {
        return held_in_place() && (!held.actor || (held.rounds->GetPropertyValueInContainer(held.actor) == expected &&
            held.weight->GetPropertyValueInContainer(held.actor) == expected_weight));
    };
    if (!ammo.item && count == rounds && mass == receipt->loaded_weight && held_matches(rounds, loaded_held)) return {};
    AmmoStackSchema stack;
    if (!ammo.item || ammo.backpack_index < 0 || ammo.ammo->GetPropertyValueInContainer(ammo.item) != rounds ||
        count != 0 || mass != receipt->empty_weight || !held_matches(0, receipt->empty_weight) ||
        !stack.read(expected_ammo, ammo) || !stack.qualifies(rounds) ||
        !stack.totals_match(ammo.item, rounds)) return changed;

    StockCarryWeight carried;
    if (!carried.bind(context)) return "native_inventory_take_ammo_rollback_refused_carry_schema";
    using Value = std::unique_ptr<void, PropertyDeleter>;
    auto* property = weapon.backpack;
    auto* bag = property->ContainerPtrToValuePtr<void>(context.save);
    const bool stored = weapon.equipment_index >= 0;
    Value before(property->AllocateAndInitializeValue(), {property});
    Value after(property->AllocateAndInitializeValue(), {property});
    Value empty_weapon(stored ? weapon.type->AllocateAndInitializeValue() : nullptr, {weapon.type});
    Value loaded_weapon(stored ? weapon.type->AllocateAndInitializeValue() : nullptr, {weapon.type});
    if (!before || !after || (stored && (!empty_weapon || !loaded_weapon)))
        return "native_inventory_take_ammo_rollback_refused_storage";
    property->CopyCompleteValue(before.get(), bag);
    property->CopyCompleteValue(after.get(), bag);
    Unreal::FScriptArrayHelper staged(property, after.get());
    auto* restored = stored ? loaded_weapon.get() : staged.GetRawPtr(weapon.backpack_index);
    if (stored)
    {
        weapon.type->CopyCompleteValue(empty_weapon.get(), weapon.item);
        weapon.type->CopyCompleteValue(loaded_weapon.get(), weapon.item);
    }
    weapon.ammo->SetPropertyValueInContainer(restored, rounds);
    weight->SetPropertyValueInContainer(restored, receipt->loaded_weight);
    staged.RemoveValues(ammo.backpack_index, 1);

    const auto equipment_row = [&]() -> void* {
        if (!stored) return nullptr;
        Unreal::FScriptArrayHelper rows(weapon.equipment, weapon.equipment->ContainerPtrToValuePtr<void>(context.save));
        if (weapon.equipment_index >= rows.Num()) return nullptr;
        auto* row = rows.GetRawPtr(weapon.equipment_index);
        return weapon.identity(row) == context.guid ? row : nullptr;
    };
    const auto matches = [&](const Value& backpack, const Value& saved_weapon) {
        if (!current() || !property->Identical(backpack.get(), bag)) return false;
        const auto* equipped = equipment_row();
        return !stored || (equipped && weapon.type->Identical(saved_weapon.get(), equipped));
    };
    const auto refresh = [&] {
        context.instance->ProcessEvent(carried.recalculate, nullptr);
        return current() && carried.valid(context);
    };
    if (!matches(before, empty_weapon)) return changed;
    try
    {
        property->CopyCompleteValue(bag, after.get());
        if (auto* row = equipment_row(); current() && held_in_place() && (!stored || row))
        {
            if (stored) weapon.type->CopyCompleteValue(row, loaded_weapon.get());
            held.set(rounds, loaded_held);
            if (matches(after, loaded_weapon) && held_matches(rounds, loaded_held) &&
                refresh() && matches(after, loaded_weapon) && held_matches(rounds, loaded_held)) return {};
        }
    }
    catch (const std::exception&) { /* Restore the staged before-image while the seat remains current. */ }
    if (current() && (held_matches(0, receipt->empty_weight) || held_matches(rounds, loaded_held)) &&
        (property->Identical(before.get(), bag) || property->Identical(after.get(), bag)))
    {
        try
        {
            auto* row = equipment_row();
            if (!stored || (row && (weapon.type->Identical(empty_weapon.get(), row) || weapon.type->Identical(loaded_weapon.get(), row))))
            {
                property->CopyCompleteValue(bag, before.get());
                if (stored) weapon.type->CopyCompleteValue(row, empty_weapon.get());
                held.set(0, receipt->empty_weight);
                if (matches(before, empty_weapon) && held_matches(0, receipt->empty_weight) &&
                    refresh() && matches(before, empty_weapon) && held_matches(0, receipt->empty_weight))
                    return "native_inventory_take_ammo_rollback_refused_rolled_back";
            }
        }
        catch (const std::exception&) {}
    }
    return "mutation_unverified_native_inventory_take_ammo_rollback";
}

silverfish::native_guest_item::TakeAmmoResult silverfish::native_guest_item::take_ammo_detached(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view source, std::string_view created_guid,
    int expected, std::string_view expected_weapon, std::string_view expected_ammo)
{
    constexpr std::string_view invalid = "native_inventory_take_ammo_refused_owner_or_selection";
    Context context;
    StackSplit selection{{}, expected, expected};
    if (!Unreal::IsInGameThreadRaw() || expected < 1 || !parse_guid(source, context.guid) ||
        !parse_guid(created_guid, selection.created) || selection.created == context.guid ||
        (!expected_weapon.empty() && !content_paths::item_class(expected_weapon, 512)) ||
        (!expected_ammo.empty() && !content_paths::item_class(expected_ammo, 512)) ||
        !bind_detached_owner(context, pawn, save).empty()) return {false, invalid};
    return take_ammo_transaction<false>(context, selection, nullptr, expected_weapon, expected_ammo);
}

std::optional<int> silverfish::native_guest_item::quick_drop_ammo(Unreal::UObject* pawn, Unreal::UObject* save,
                                                                  Unreal::UObject* item_class, int slot, int stored)
{
    Context context;
    context.pawn = pawn;
    context.save = save;
    context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
    context.weapon = Unreal::Cast<Unreal::UClass>(item_class);
    return equipment_ammo(context, slot, stored);
}

static std::string_view finish_verified_local_removal(Unreal::UObject* pawn, Unreal::UObject* save,
    Unreal::UObject* prior_actor, int slot, std::string_view identity, std::optional<int> rounds, bool stock_drop)
{
    if (slot < 0 || slot > 9 || !live(pawn) || !live(save) || object(pawn, STR("Save")) != save)
        return "unequip_local_scope_changed";
    Context context;
    if (!parse_guid(identity, context.guid)) return "unequip_item_identity_unavailable";
    context.pawn = pawn;
    context.save = save;
    context.world = static_cast<Unreal::AActor*>(pawn)->GetWorld();
    context.instance = object(context.world, STR("OwningGameInstance"));
    if (!context.world || object(context.instance, STR("SaveSlot_Ref")) != save) return "unequip_guest_scope_changed";
    Inventory inventory;
    if (const auto error = locate(context, inventory); !error.empty()) return error;
    if (rounds)
    {
        if (!inventory.item || inventory.backpack_index < 0) return "unequip_backpack_item_unavailable";
        if (inventory.ammo->GetPropertyValueInContainer(inventory.item) != *rounds) return "unequip_backpack_ammunition_mismatch";
    }
    else if (inventory.item) return "dropped_equipment_still_owned";
    if (slot >= quick_slots)
    {
        const bool head = slot == 8;
        auto* worn = head ? inventory.helmet : inventory.armor;
        const auto* row = worn->ContainerPtrToValuePtr<void>(save);
        auto* update = find<Unreal::UFunction>(head
            ? STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:UpdateHelmet")
            : STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:UpdateArmor"));
        auto* derived = field<Unreal::FStructProperty>(pawn, head ? STR("Helm_Struct") : STR("Armor_Struct"));
        auto* defaults = pawn->GetClassPrivate()->GetClassDefaultObject().Get();
        if (prior_actor || inventory.row_class(row) || inventory.identity(row) != Guid{} || !update || !derived ||
            !defaults || !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            update->GetOuterPrivate() != context.instance->GetClassPrivate() ||
            update->GetNumParms() != 0 || update->GetParmsSize() != 0 || update->GetReturnProperty() ||
            update->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net)) return "unequip_worn_item_update_unavailable";
        // These stock functions target player zero in this guest process and
        // read only its verified private SaveSlot_Ref.
        context.instance->ProcessEvent(update, nullptr);
        return derived->Identical(derived->ContainerPtrToValuePtr<void>(pawn),
                                  derived->ContainerPtrToValuePtr<void>(defaults)) ? "" : "unequip_worn_stats_mismatch";
    }
    Unreal::FScriptArrayHelper slots(inventory.equipment, inventory.equipment->ContainerPtrToValuePtr<void>(save));
    if (slot >= slots.Num() || inventory.row_class(slots.GetRawPtr(slot)) ||
        inventory.identity(slots.GetRawPtr(slot)) != Guid{}) return "unequip_equipment_slot_not_empty";

    // A later stock input may already have holstered/replaced the actor while the host settled.
    if (!prior_actor || object(pawn, STR("EquipedItem")) != prior_actor) return {};
    context.weapon = rounds ? Unreal::Cast<Unreal::UClass>(inventory.row_class(inventory.item)) : prior_actor->GetClassPrivate();
    auto* held_property = field<Unreal::FObjectProperty>(pawn, STR("EquipedItem"));
    if (!held_property) return "unequip_held_reference_unavailable";
    bool destroying = false;
    if (stock_drop)
    {
        if (!authority(prior_actor)) return "stock_drop_held_actor_authority";
        auto* actor_world = static_cast<Unreal::AActor*>(prior_actor)->GetWorld();
        if (actor_world && actor_world != context.world) return "stock_drop_held_actor_other_world";
        destroying = boolean(prior_actor, STR("bActorIsBeingDestroyed"), true);
        if (!destroying)
        {
            // A first-person item can inherit its world through the pawn attachment.
            silverfish::weather_reflection::Call attachment{prior_actor,
                STR("/Script/Engine.Actor:GetAttachParentActor"), 1, sizeof(void*)};
            if (!attachment.object(STR("ReturnValue"), 0, STR("/Script/Engine.Actor"), true))
                return "stock_drop_attachment_schema_unavailable";
            attachment.invoke(prior_actor);
            if (attachment.output(0) != pawn) return "stock_drop_held_actor_detached";
        }
    }
    else if (!held_for_unequip(context, prior_actor)) return "unequip_held_actor_unqualified";
    const auto next = inventory.selected->GetPropertyValueInContainer(save);
    EquipCall equip;
    auto* base = find<Unreal::UClass>(equipment_base_path);
    auto* fallback = next >= 0 && next < slots.Num() && next != slot
        ? Unreal::Cast<Unreal::UClass>(inventory.row_class(slots.GetRawPtr(next))) : nullptr;
    if (fallback && (!base || !fallback->IsChildOf(base) || !equip.valid(pawn))) return "unequip_fallback_unqualified";
    if (!destroying)
    {
        const Unreal::FWeakObjectPtr old{prior_actor};
        static_cast<Unreal::AActor*>(prior_actor)->K2_DestroyActor();
        if (live(old.Get()) && boolean(old.Get(), STR("bActorIsBeingDestroyed"), false))
            return "unequip_held_actor_still_live";
    }
    if (object(pawn, STR("EquipedItem")) == prior_actor)
        held_property->SetObjectPropertyValue(held_property->ContainerPtrToValuePtr<void>(pawn), nullptr);
    if (fallback && !live(object(pawn, STR("EquipedItem")))) equip.invoke(pawn, next);
    return object(pawn, STR("EquipedItem")) != prior_actor ? "" : "unequip_held_reference_still_active";
}

std::string_view silverfish::native_guest_item::finish_local_removal(Unreal::UObject* pawn, Unreal::UObject* save,
    Unreal::UObject* prior_actor, int slot, std::string_view identity, std::optional<int> rounds)
{
    if (!Unreal::IsInGameThreadRaw() ||
        silverfish::native_interaction_input::current_guest_pawn(reinterpret_cast<std::uintptr_t>(pawn)) != pawn)
        return "unequip_guest_scope_changed";
    return finish_verified_local_removal(pawn, save, prior_actor, slot, identity, rounds, false);
}

std::string_view silverfish::native_guest_item::finish_stock_drop_removal(Unreal::UObject* pawn, Unreal::UObject* save,
    Unreal::UObject* prior_actor, bool host, int slot, std::string_view identity)
{
    if (!Unreal::IsInGameThreadRaw() || slot < 0 || slot >= quick_slots ||
        !silverfish::native_interaction_input::is_resident_pawn(pawn, host))
        return "stock_drop_local_scope_changed";
    return finish_verified_local_removal(pawn, save, prior_actor, slot, identity, std::nullopt, true);
}

bool silverfish::native_guest_item::split_stock_stack(Unreal::UObject* context, Unreal::FStructProperty* row_type,
                                                     const void* input, int amount, void* portion, void* remainder)
{
    StockSplit split;
    if (!split.bind(context, row_type->GetStruct().Get()) || !split.run(context, input, amount)) return false;
    row_type->CopyCompleteValue(portion, split.moved());
    row_type->CopyCompleteValue(remainder, split.left());
    return true;
}

std::optional<silverfish::native_guest_item::ThrowableIntent> silverfish::native_guest_item::observe_resident_throwable(
    Unreal::UObject* pawn, Unreal::UObject* save)
{
    if (!Unreal::IsInGameThreadRaw() || !live(save) || !silverfish::native_interaction_input::is_resident_pawn(pawn, false) ||
        !install_throw_hooks()) return {};
    while (!resident_throws.empty())
    {
        auto& entry = resident_throws.front();
        // Only a throw that has yet to spend its charge can expire. Once spent,
        // keep the report until the bridge accepts it or the player leaves this scope.
        if (entry.pawn.Get() == pawn && entry.save.Get() == save &&
            (entry.consumed || (HoldClock::now() < entry.deadline && consume_local_throwable(entry, pawn, save))))
            return ThrowableIntent{entry.sequence, layout_guid(entry.guid), entry.item_class,
                entry.before, entry.fuse_ms, entry.toss, entry.pose};
        resident_throws.pop_front();
    }
    return {};
}

bool silverfish::native_guest_item::resident_throwable_pending()
{
    return Unreal::IsInGameThreadRaw() && !resident_throws.empty();
}

void silverfish::native_guest_item::consume_resident_throwable(std::uint64_t sequence)
{
    if (Unreal::IsInGameThreadRaw() && !resident_throws.empty() && resident_throws.front().sequence == sequence)
        resident_throws.pop_front();
}

void silverfish::native_guest_item::retire_resident_throwables()
{
    if (Unreal::IsInGameThreadRaw()) resident_throws.clear();
}

silverfish::native_guest_item::DetachedThrowable silverfish::native_guest_item::throw_detached(
    Unreal::UObject* pawn, Unreal::UObject* save, std::string_view guid, std::string_view item_class,
    int before, bool toss, int fuse_ms, const std::optional<ThrowablePose>& pose)
{
    Context context{};
    if (!Unreal::IsInGameThreadRaw() || !parse_guid(guid, context.guid) || before < 1 ||
        fuse_ms < -1 || fuse_ms > max_throwable_fuse_ms || item_class.empty() ||
        !bind_detached_owner(context, pawn, save).empty() || !ready_pawn(context))
        return {false, "native_guest_flare_refused_owner"};
    return spawn_detached_throwable(context, guid, item_class, before, toss, fuse_ms, pose);
}

void silverfish::native_guest_item::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    lua.register_function("SilverfishSettleNativeGuestLockpick", settle_lockpick);
    lua.register_function("SilverfishBindNativeShotTarget", bind_contact_reference);
    if (fixture_shot_contact_enabled())
        lua.register_function("SilverfishReadFixtureShotContact", read_fixture_shot_contact);
    if (env("SILVERFISH_COOP_NATIVE_INTERACT_INPUT"))
    {
        lua.register_function("SilverfishProjectNativeLokiRound", project_loki_round);
        lua.register_function("SilverfishReadLocalGuestEquipmentSelection", read_local_selection);
        lua.register_function("SilverfishTakeLocalGuestFlare", take_flare);
        install_throw_hooks();
    }
    if (!env("SILVERFISH_COOP_NATIVE_GUEST_SAVE")) return;
    lua.register_function("SilverfishEquipNativeGuestWeapon", run<Operation::Equip>);
    lua.register_function("SilverfishInspectNativeGuestWeapon", run<Operation::Inspect>);
    lua.register_function("SilverfishInspectNativeGuestUnderbarrel", run<Operation::Inspect, true>);
    lua.register_function("SilverfishFireNativeGuestWeapon", run<Operation::Fire>);
    lua.register_function("SilverfishFireNativeGuestUnderbarrel", run<Operation::Fire, true>);
    lua.register_function("SilverfishReloadNativeGuestWeapon", run<Operation::Reload>);
    lua.register_function("SilverfishReloadNativeGuestUnderbarrel", run<Operation::Reload, true>);
    lua.register_function("SilverfishSplitNativeGuestAmmoStack", split_backpack_stack<false>);
    lua.register_function("SilverfishSplitLocalGuestStack", split_backpack_stack<true>);
    lua.register_function("SilverfishMergeNativeGuestStacks", merge_backpack_stacks<false>);
    lua.register_function("SilverfishMergeLocalGuestStacks", merge_backpack_stacks<true>);
    lua.register_function("SilverfishTakeNativeGuestWeaponAmmo", take_ammo<false>);
    lua.register_function("SilverfishTakeLocalGuestWeaponAmmo", take_ammo<true>);
    lua.register_function("SilverfishSortNativeGuestBackpack", sort_backpack<false>);
    lua.register_function("SilverfishStoreNativeGuestEquipment", store_stock_equipment<false>);
    lua.register_function("SilverfishSortLocalGuestBackpack", sort_backpack<true>);
    lua.register_function("SilverfishStoreLocalGuestEquipment", store_stock_equipment<true>);
    lua.register_function("SilverfishExportLocalInventoryItem", export_inventory_item<true>);
    lua.register_function("SilverfishExportDetachedInventoryItem", export_inventory_item<false>);
    lua.register_function("SilverfishImportGuestInventoryAddition", import_inventory_addition<false>);
    lua.register_function("SilverfishImportLocalInventoryPickup", import_inventory_addition<true>);
    lua.register_function("SilverfishRestoreGuestViewPickupPayload", restore_guest_view_pickup_payload);
    lua.register_function("SilverfishArmInventoryGrants", arm_inventory_grants);
    lua.register_function("SilverfishReadInventoryGrant", read_inventory_grant);
    lua.register_function("SilverfishAcknowledgeInventoryGrant", acknowledge_inventory_grant);
    lua.register_function("SilverfishPreserveInventoryGrantPayloads", preserve_inventory_grant_payloads);
    lua.register_function("SilverfishClearInventoryGrants", clear_inventory_grants);
    lua.register_function("SilverfishIncreaseGuestInventoryStack", increase_inventory_stack);
    if (env("SILVERFISH_COOP_TITLE_FIXTURES") && env("SILVERFISH_COOP_HEADLESS"))
        lua.register_function("SilverfishFixtureLocalTypedInventory", fixture_copy_stock_weapon_payload);
    lua.register_function("SilverfishPreviewLocalGuestGear", preview_worn_or_unequip);
    lua.register_function("SilverfishPreviewLocalBackpackDrop", preview_backpack_drop);
    lua.register_function("SilverfishUnequipNativeGuestEquipment", unequip_stock_equipment<false>);
    lua.register_function("SilverfishDebitNativeGuestQuickDrop", unequip_stock_equipment<true>);
    lua.register_function("SilverfishSelectNativeGuestEquipment", select_stock_equipment);
    lua.register_function("SilverfishThrowNativeGuestFlare", throw_flare);
    if (env("SILVERFISH_COOP_NATIVE_FIXTURES"))
    {
        if (env("SILVERFISH_COOP_NATIVE_GUEST_MELEE_CANARY") && env("SILVERFISH_COOP_HEADLESS"))
            lua.register_function("SilverfishEquipNativeGuestOldPipe", run<Operation::EquipOldPipe>);
        lua.register_function("SilverfishSeedNativeGuestWeapon", run<Operation::Seed>);
        lua.register_function("SilverfishSeedNativeGuestAmmo", run<Operation::SeedAmmo>);
        lua.register_function("SilverfishDisarmNativeGuestWeapon", run<Operation::Disarm>);
    }
    if (hold_enabled())
    {
        lua.register_function("SilverfishStartNativeGuestSmgHold", start_hold);
        lua.register_function("SilverfishReadNativeGuestSmgHold", read_hold<HoldAction::observe>);
        lua.register_function("SilverfishStopNativeGuestSmgHold", read_hold<HoldAction::stop>);
        lua.register_function("SilverfishRenewNativeGuestSmgHold", read_hold<HoldAction::renew>);
        lua.register_function("SilverfishUpdateNativeGuestSmgAim", update_hold_view);
    }
}

void silverfish::native_guest_item::shutdown()
{
    if (Unreal::IsInGameThreadRaw())
    {
        for (auto& smg_hold : smg_holds)
        {
            hold_stop(smg_hold, "shutdown");
            hold_release(smg_hold);
        }
    }
    remove_hold_hooks();
    remove_grant_hooks();
    stack_grant_receipts.clear();
    if (tap_birth_hook != Hook::ERROR_ID) Hook::UnregisterCallback(tap_birth_hook);
    tap_birth_hook = Hook::ERROR_ID;
    local_selection = {};
    bootstrapped_inventory = {};
    local_inventory_layout = {};
    projected_reload = {};
    recent_take_ammo = {};
    next_take_ammo_before_image = 0;
    for (auto& callback : flare_hooks)
    {
        if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
        callback = Hook::ERROR_ID;
    }
    local_flare = {};
    retire_resident_throwables();
}
